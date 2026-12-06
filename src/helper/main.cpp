#include "wayland_app.hpp"

#include "hyprptr/protocol.hpp"

#include <cerrno>
#include <csignal>
#include <iostream>
#include <sys/signalfd.h>
#include <system_error>
#include <unistd.h>

namespace {

void usage(std::ostream& out) {
    out << "Usage: hyprptr-helper [--socket PATH] [--log-level LEVEL]\n"
        << "  --socket PATH       Plugin IPC socket (defaults to the Hyprland instance socket)\n"
        << "  --log-level LEVEL   trace, debug, info, warn, or error (default: info)\n"
        << "  -h, --help          Show this help\n";
}

class ShutdownSignal {
public:
    ShutdownSignal() {
        sigset_t mask;
        sigemptyset(&mask);
        sigaddset(&mask, SIGINT);
        sigaddset(&mask, SIGTERM);
        if (sigprocmask(SIG_BLOCK, &mask, nullptr) < 0)
            throw std::system_error(errno, std::generic_category(), "sigprocmask");
        fd = signalfd(-1, &mask, SFD_CLOEXEC | SFD_NONBLOCK);
        if (fd < 0)
            throw std::system_error(errno, std::generic_category(), "signalfd");
    }
    ~ShutdownSignal() { close(fd); }
    int fd = -1;
};

} // namespace

int main(int argc, char** argv) {
    std::filesystem::path socket;
    auto level = hyprptr::LogLevel::Info;
    for (int i = 1; i < argc; ++i) {
        const std::string_view arg(argv[i]);
        if (arg == "--help" || arg == "-h") {
            usage(std::cout);
            return 0;
        }
        if ((arg != "--socket" && arg != "--log-level") || i + 1 == argc) {
            usage(std::cerr);
            return 2;
        }
        const std::string_view value(argv[++i]);
        if (value.empty() || value.starts_with("--")) {
            usage(std::cerr);
            return 2;
        }
        if (arg == "--socket") {
            socket = value;
        } else {
            const auto parsed = hyprptr::log_level_from_string(value);
            if (!parsed) {
                std::cerr << "Invalid log level " << value << '\n';
                return 2;
            }
            level = *parsed;
        }
    }

    try {
        hyprptr::Logger::instance().configure(level, {}, true);
        const ShutdownSignal signal;
        hyprptr::WaylandApp app(socket.empty() ? hyprptr::resolve_socket_path() : socket);
        return app.run(signal.fd);
    } catch (const std::exception& error) {
        hyprptr::log_error("helper", error.what());
        return 1;
    }
}
