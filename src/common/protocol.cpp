#include "hyprptr/protocol.hpp"

#include <cerrno>
#include <climits>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <poll.h>
#include <stdexcept>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>
#include <utility>

namespace hyprptr {
namespace {

using nlohmann::json;

class FileDescriptor {
public:
    explicit FileDescriptor(int fd) : fd_(fd) {}
    FileDescriptor(const FileDescriptor&) = delete;
    FileDescriptor& operator=(const FileDescriptor&) = delete;
    ~FileDescriptor() {
        if (fd_ >= 0) {
            const int error = errno;
            close(fd_);
            errno = error;
        }
    }

    int get() const { return fd_; }
    int release() { return std::exchange(fd_, -1); }

private:
    int fd_;
};

bool unix_address(const std::filesystem::path& path, sockaddr_un& addr, socklen_t& length) {
    const auto& name = path.native();
    if (name.empty() || name.find('\0') != std::string::npos) {
        errno = EINVAL;
        return false;
    }
    if (name.size() >= sizeof(addr.sun_path)) {
        errno = ENAMETOOLONG;
        return false;
    }
    addr.sun_family = AF_UNIX;
    std::memcpy(addr.sun_path, name.c_str(), name.size() + 1);
    length = static_cast<socklen_t>(offsetof(sockaddr_un, sun_path) + name.size() + 1);
    return true;
}

bool unlink_stale_socket(const std::filesystem::path& path) {
    struct stat original{};
    if (lstat(path.c_str(), &original) < 0)
        return errno == ENOENT;
    if (!S_ISSOCK(original.st_mode)) {
        errno = EADDRINUSE;
        return false;
    }

    const FileDescriptor probe(connect_unix_socket(path, true));
    if (probe.get() >= 0 || errno == EAGAIN || errno == EINPROGRESS) {
        errno = EADDRINUSE;
        return false;
    }
    if (errno != ECONNREFUSED)
        return errno == ENOENT;

    struct stat current{};
    if (lstat(path.c_str(), &current) < 0)
        return errno == ENOENT;
    if (original.st_dev != current.st_dev || original.st_ino != current.st_ino) {
        errno = EADDRINUSE;
        return false;
    }
    return unlink(path.c_str()) == 0 || errno == ENOENT;
}

} // namespace

std::filesystem::path resolve_socket_path() {
    const char* runtime = std::getenv("XDG_RUNTIME_DIR");
    if (!runtime || !*runtime)
        return "/tmp/hyprptr.sock";

    const std::filesystem::path root(runtime);
    if (const char* instance = std::getenv("HYPRLAND_INSTANCE_SIGNATURE"); instance && *instance) {
        const auto dir = root / "hypr" / instance;
        std::error_code error;
        if (std::filesystem::is_directory(dir, error))
            return dir / "hyprptr.sock";
    }
    return root / "hyprptr.sock";
}

void NdjsonBuffer::append(const char* data, size_t len) {
    if (len == 0)
        return;
    std::string_view remaining(data, len);
    while (!remaining.empty()) {
        const auto newline = remaining.find('\n');
        const auto fragment = remaining.substr(0, newline);
        if (!discarding_) {
            if (fragment.size() > max_line_size - partial_.size()) {
                partial_.clear();
                discarding_ = true;
            } else {
                partial_ += fragment;
            }
        }
        if (newline == std::string_view::npos)
            break;

        if (!discarding_) {
            if (partial_.ends_with('\r'))
                partial_.pop_back();
            if (!partial_.empty())
                lines_.push_back(std::move(partial_));
        }
        partial_.clear();
        discarding_ = false;
        remaining.remove_prefix(newline + 1);
    }
}

std::optional<std::string> NdjsonBuffer::next_line() {
    if (lines_.empty())
        return std::nullopt;
    auto line = std::move(lines_.front());
    lines_.pop_front();
    return line;
}

int create_unix_server_socket(const std::filesystem::path& path) {
    sockaddr_un addr{};
    socklen_t length{};
    if (!unix_address(path, addr, length))
        return -1;

    // Serialize server setup in this directory so another starter cannot probe
    // and unlink our socket between bind and listen.
    const auto parent = path.has_parent_path() ? path.parent_path() : std::filesystem::path(".");
    const FileDescriptor directory(open(parent.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC));
    if (directory.get() < 0)
        return -1;
    while (flock(directory.get(), LOCK_EX) < 0) {
        if (errno != EINTR)
            return -1;
    }

    FileDescriptor server(socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0));
    if (server.get() < 0)
        return -1;
    const auto bind_socket = [&] {
        return bind(server.get(), reinterpret_cast<const sockaddr*>(&addr), length);
    };
    if (bind_socket() < 0 && (errno != EADDRINUSE || !unlink_stale_socket(path) || bind_socket() < 0))
        return -1;

    if (chmod(path.c_str(), S_IRUSR | S_IWUSR) < 0 || listen(server.get(), SOMAXCONN) < 0) {
        const int error = errno;
        unlink(path.c_str());
        errno = error;
        return -1;
    }
    return server.release();
}

int connect_unix_socket(const std::filesystem::path& path, bool nonblock) {
    sockaddr_un addr{};
    socklen_t length{};
    if (!unix_address(path, addr, length))
        return -1;
    const int flags = SOCK_STREAM | SOCK_CLOEXEC | (nonblock ? SOCK_NONBLOCK : 0);
    FileDescriptor client(socket(AF_UNIX, flags, 0));
    if (client.get() < 0)
        return -1;
    if (connect(client.get(), reinterpret_cast<const sockaddr*>(&addr), length) < 0)
        return -1;
    return client.release();
}

bool write_all_nonblocking(int fd, std::string_view data, std::chrono::milliseconds timeout) {
    using Clock = std::chrono::steady_clock;
    const auto deadline = Clock::now() + timeout;
    while (!data.empty()) {
        const auto written = send(fd, data.data(), data.size(), MSG_NOSIGNAL | MSG_DONTWAIT);
        if (written > 0) {
            data.remove_prefix(static_cast<size_t>(written));
            continue;
        }
        if (written == 0) {
            errno = EPIPE;
            return false;
        }
        if (errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK)
            return false;

        const auto remaining = std::chrono::ceil<std::chrono::milliseconds>(deadline - Clock::now()).count();
        if (remaining <= 0) {
            errno = ETIMEDOUT;
            return false;
        }
        pollfd waiting{fd, POLLOUT, 0};
        const auto ready = poll(&waiting, 1, static_cast<int>(std::min<int64_t>(remaining, INT_MAX)));
        if (ready == 0) {
            errno = ETIMEDOUT;
            return false;
        }
        if (ready < 0 && errno != EINTR)
            return false;
    }
    return true;
}

bool send_ndjson(int fd, const json& message, std::chrono::milliseconds timeout) {
    auto line = message.dump();
    if (line.size() > NdjsonBuffer::max_line_size) {
        errno = EMSGSIZE;
        return false;
    }
    line += '\n';
    return write_all_nonblocking(fd, line, timeout);
}

void to_json(json& j, const BisectCell& cell) {
    j = cell.rect;
    j["label"] = cell.label;
}

void from_json(const json& j, BisectCell& cell) {
    cell = {j.at("label").get<std::string>(), j.get<Rect>()};
}

void to_json(json& j, Mode mode) {
    j = to_string(mode);
}

void from_json(const json& j, Mode& mode) {
    const auto& text = j.get_ref<const std::string&>();
    const auto parsed = mode_from_string(text);
    if (!parsed)
        throw std::invalid_argument("invalid mode '" + text + "'");
    mode = *parsed;
}

void to_json(json& j, const StatusSnapshot& s) {
    j = {
        {"type", "status"}, {"active", s.active}, {"mode", s.mode}, {"dragging", s.dragging},
        {"held_buttons", s.held_buttons}, {"speed_profile", s.speed_profile}, {"magnified", s.magnified},
        {"cheatsheet", s.cheatsheet}, {"debug_hud", s.debug_hud}, {"cursor_x", s.cursor_x},
        {"cursor_y", s.cursor_y}, {"text", s.waybar_text()}, {"alt", s.waybar_alt()},
        {"class", s.waybar_class()}, {"tooltip", s.waybar_tooltip()}
    };
}

void from_json(const json& j, StatusSnapshot& s) {
    s = {
        j.value("active", false), j.value("mode", Mode::Inactive), j.value("dragging", false),
        j.value("held_buttons", std::vector<std::string>{}), j.value("speed_profile", std::string("normal")),
        j.value("magnified", false), j.value("cheatsheet", false), j.value("debug_hud", false),
        j.value("cursor_x", 0.0), j.value("cursor_y", 0.0)
    };
}

} // namespace hyprptr
