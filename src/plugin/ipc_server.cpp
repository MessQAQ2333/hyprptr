#include "ipc_server.hpp"

#include <csignal>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <fcntl.h>
#include <fstream>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

namespace hyprptr::plugin {
namespace {
using Hyprutils::OS::CFileDescriptor;
using namespace std::chrono_literals;

constexpr size_t max_clients = 32;
constexpr size_t io_budget = 64 * 1024;

CFileDescriptor duplicate(int fd) {
    return CFileDescriptor(fcntl(fd, F_DUPFD_CLOEXEC, 0));
}

void helper_location_anchor() {}

std::string helper_binary(const GeneralConfig& config) {
    if (!config.helper_binary.empty())
        return config.helper_binary;
    Dl_info info{};
    if (dladdr(reinterpret_cast<const void*>(&helper_location_anchor), &info) && info.dli_fname) {
        const auto dir = std::filesystem::path(info.dli_fname).parent_path();
        for (const auto& candidate : {dir / "hyprptr-helper", dir.parent_path() / "helper" / "hyprptr-helper"}) {
            if (access(candidate.c_str(), X_OK) == 0)
                return candidate.string();
        }
    }
    if (const char* home = std::getenv("HOME"); home && *home) {
        const auto local_bin = std::filesystem::path(home) / ".local" / "bin" / "hyprptr-helper";
        if (access(local_bin.c_str(), X_OK) == 0)
            return local_bin.string();
    }
    return "hyprptr-helper";
}

} // namespace

IpcServer::IpcServer(std::function<Json()> status, std::function<Json(const Json&)> command,
                     std::function<void(const Json&)> helper_message, std::function<void()> helper_ready)
    : status_(std::move(status)), command_(std::move(command)),
      helper_message_(std::move(helper_message)), helper_ready_(std::move(helper_ready)) {}

IpcServer::~IpcServer() {
    while (!clients_.empty())
        disconnect(clients_.begin()->first);
    if (g_pEventLoopManager)
        g_pEventLoopManager->removeReadableWaiter(listener_waiter_);
    if (listener_.isValid())
        unlink(path_.c_str());
}

bool IpcServer::start() {
    path_ = resolve_socket_path();
    listener_ = CFileDescriptor(create_unix_server_socket(path_));
    if (!listener_.isValid()) {
        log_error("ipc", path_.string() + ": " + std::strerror(errno));
        return false;
    }
    service();
    return true;
}

void IpcServer::service() {
    // Readable waiters are one-shot and can invoke inline. Rearm from the tick
    // to keep a busy peer from recursively entering the event loop callback.
    if (listener_.isValid() && !listener_waiter_) {
        auto fd = duplicate(listener_.get());
        if (fd.isValid())
            listener_waiter_ = g_pEventLoopManager->doOnReadable(std::move(fd), [this] { accept_clients(); });
    }
    std::vector<int> sockets;
    for (const auto& [fd, client] : clients_)
        sockets.push_back(fd);

    for (const int fd : sockets) {
        auto it = clients_.find(fd);
        if (it == clients_.end())
            continue;
        if (!flush(it->second)) {
            disconnect(fd);
            continue;
        }
        if (it->second.waiter)
            continue;
        // Hyprland removes the waiter on HUP without running the callback.
        char byte;
        const auto pending = recv(fd, &byte, 1, MSG_PEEK | MSG_DONTWAIT);
        if (pending == 0 || (pending < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) {
            disconnect(fd);
            continue;
        }
        auto watched = duplicate(fd);
        if (!watched.isValid())
            continue;
        auto waiter = g_pEventLoopManager->doOnReadable(std::move(watched), [this, fd] { read_client(fd); });
        if (auto current = clients_.find(fd); current != clients_.end())
            current->second.waiter = std::move(waiter);
    }
}

void IpcServer::accept_clients() {
    for (size_t i = 0; i < max_clients; ++i) {
        const int fd = accept4(listener_.get(), nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC);
        if (fd < 0)
            return;
        ucred peer{};
        socklen_t length = sizeof(peer);
        if (clients_.size() >= max_clients || getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &peer, &length) ||
            peer.uid != geteuid()) {
            close(fd);
            continue;
        }
        clients_.try_emplace(fd, fd);
    }
}

void IpcServer::read_client(int fd) {
    char chunk[8192];
    for (size_t read = 0; read < io_budget;) {
        auto it = clients_.find(fd);
        if (it == clients_.end())
            return;
        const auto count = recv(fd, chunk, sizeof(chunk), MSG_DONTWAIT);
        if (count < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR))
            return;
        if (count <= 0) {
            disconnect(fd);
            return;
        }
        read += static_cast<size_t>(count);
        it->second.input.append(chunk, static_cast<size_t>(count));
        while ((it = clients_.find(fd)) != clients_.end()) {
            auto line = it->second.input.next_line();
            if (!line)
                break;
            const auto message = Json::parse(*line, nullptr, false);
            if (!message.is_object())
                continue;
            try {
                handle(fd, message);
            } catch (const Json::exception&) {
                send(fd, {{"ok", false}, {"error", "invalid IPC message"}});
            }
        }
    }
}

void IpcServer::handle(int fd, const Json& message) {
    auto& role = clients_.at(fd).role;
    const auto type = message.value("type", "");
    if (role == Role::Unknown && type == "hello") {
        const auto name = message.value("role", "");
        if (name == "ctl") {
            role = Role::Ctl;
        } else if (name == "subscriber") {
            role = Role::Subscriber;
            send(fd, status_());
        } else if (name == "helper") {
            if (helper_connected())
                disconnect(helper_);
            role = Role::Helper;
            helper_ = fd;
            helper_ready_();
        }
    } else if ((role == Role::Unknown || role == Role::Ctl) && type == "cmd") {
        role = Role::Ctl;
        send(fd, command_(message));
    } else if (role == Role::Helper && type == "detect_result") {
        helper_message_(message);
    }
}

bool IpcServer::flush(Client& client) {
    if (client.output.empty())
        return true;
    const auto count = ::send(client.fd.get(), client.output.data(),
                              std::min(client.output.size(), io_budget), MSG_NOSIGNAL | MSG_DONTWAIT);
    if (count > 0) {
        client.output.erase(0, static_cast<size_t>(count));
        return true;
    }
    return count < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR);
}

void IpcServer::send(int fd, const Json& message) {
    auto it = clients_.find(fd);
    if (it == clients_.end())
        return;
    auto line = message.dump(-1, ' ', false, Json::error_handler_t::replace);
    auto& client = it->second;
    if (line.size() > NdjsonBuffer::max_line_size ||
        client.output.size() + line.size() + 1 > 2 * NdjsonBuffer::max_line_size) {
        disconnect(fd);
        return;
    }
    client.output += line;
    client.output += '\n';
    if (!flush(client))
        disconnect(fd);
}

void IpcServer::disconnect(int fd) {
    const auto it = clients_.find(fd);
    if (it == clients_.end())
        return;
    if (g_pEventLoopManager)
        g_pEventLoopManager->removeReadableWaiter(it->second.waiter);
    clients_.erase(it);
    if (fd == helper_)
        helper_ = -1;
}

void IpcServer::publish(const Json& status) {
    for (auto it = clients_.begin(); it != clients_.end();) {
        const auto& [fd, client] = *it++;
        if (client.role == Role::Subscriber)
            send(fd, status);
    }
}

bool IpcServer::send_helper(const Json& message) {
    if (helper_connected())
        send(helper_, message);
    return helper_connected();
}

void IpcServer::ensure_helper(const GeneralConfig& config) {
    const auto now = std::chrono::steady_clock::now();
    if (helper_connected() || !config.auto_spawn_helper || !listener_.isValid() ||
        now - last_spawn_ < 2s)
        return;
    last_spawn_ = now;

    const auto binary = helper_binary(config);
    const auto socket_arg = path_.string();
    const auto child = fork();
    if (child == 0) {
        if (setsid() < 0)
            _exit(126);
        const auto detached = fork();
        if (detached < 0)
            _exit(126);
        if (detached != 0)
            _exit(0);

        const int null = open("/dev/null", O_RDWR);
        if (null >= 0) {
            dup2(null, STDIN_FILENO);
            dup2(null, STDOUT_FILENO);
            dup2(null, STDERR_FILENO);
            if (null > STDERR_FILENO)
                close(null);
        }
        execlp(binary.c_str(), binary.c_str(), "--socket", socket_arg.c_str(), static_cast<char*>(nullptr));
        _exit(127);
    }
    if (child < 0) {
        log_warn("ipc", std::string("cannot spawn helper: ") + std::strerror(errno));
        return;
    }
    int status = 0;
    while (waitpid(child, &status, 0) < 0 && errno == EINTR) {}
    if (status != 0)
        log_warn("ipc", "could not detach helper");
}

void IpcServer::signal_waybar(int offset) {
    if (offset <= 0 || offset > SIGRTMAX - SIGRTMIN)
        return;
    std::error_code error;
    auto it = std::filesystem::directory_iterator("/proc", error);
    const auto end = std::filesystem::directory_iterator();
    for (; !error && it != end; it.increment(error)) {
        const auto name = it->path().filename().string();
        char* rest = nullptr;
        const auto pid = std::strtol(name.c_str(), &rest, 10);
        if (*rest || pid <= 0)
            continue;
        struct stat owner{};
        if (stat(it->path().c_str(), &owner) != 0 || owner.st_uid != geteuid())
            continue;
        std::ifstream comm(it->path() / "comm");
        std::string process;
        if (std::getline(comm, process) && process == "waybar")
            kill(static_cast<pid_t>(pid), SIGRTMIN + offset);
    }
}

} // namespace hyprptr::plugin
