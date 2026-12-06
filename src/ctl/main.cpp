#include "hyprptr/protocol.hpp"

#include <cerrno>
#include <cstring>
#include <iomanip>
#include <iostream>
#include <poll.h>
#include <stdexcept>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>

namespace {
using namespace hyprptr;
using nlohmann::json;
using namespace std::chrono_literals;

constexpr std::string_view help =
    "Usage: hyprptr-ctl [--socket PATH] COMMAND [OPTIONS]\n"
    "\n"
    "Commands:\n"
    "  status [--json] [--waybar] [--follow]  Show or follow live status\n"
    "  exit                                  Exit pointer mode\n"
    "  reload                                Reload the plugin config\n"
    "  check [--config PATH]                 Validate config and list bindings\n"
    "  bindings [--config PATH]              List running or local bindings\n"
    "  debug-hud [on|off|toggle]              Control the Debug HUD\n"
    "  dispatch <args...>                    Run a Hyprland dispatcher\n"
    "\n"
    "Global options:\n"
    "  --socket PATH                         Override the plugin socket\n"
    "  -h, --help                            Show this help\n";

struct Options {
    std::string command;
    std::string arg;
    std::filesystem::path socket;
    std::filesystem::path config;
    bool json = false;
    bool waybar = false;
    bool follow = false;
    bool show_help = false;
};

void add_arg(std::string& arg, std::string_view value) {
    if (!arg.empty())
        arg += ' ';
    arg += value;
}

Options parse_options(int argc, char** argv) {
    Options options;
    std::vector<std::string_view> args;
    for (int i = 1; i < argc; ++i) {
        const std::string_view value = argv[i];
        if (value == "--" && options.command == "dispatch") {
            while (++i < argc)
                add_arg(options.arg, argv[i]);
            break;
        }
        auto take_path = [&]() -> std::filesystem::path {
            if (++i >= argc || std::string_view(argv[i]).empty())
                throw std::runtime_error(std::string(value) + " requires a path");
            return argv[i];
        };
        if (value == "-h" || value == "--help") {
            options.show_help = true;
            return options;
        }
        if (value == "--socket")
            options.socket = take_path();
        else if (value == "--config" && (options.command == "check" || options.command == "bindings"))
            options.config = take_path();
        else if (value == "--json" && options.command == "status")
            options.json = true;
        else if (value == "--waybar" && options.command == "status")
            options.waybar = true;
        else if (value == "--follow" && options.command == "status")
            options.follow = true;
        else if (options.command == "dispatch")
            add_arg(options.arg, value);
        else if (value.starts_with('-'))
            throw std::runtime_error("unknown option " + std::string(value));
        else if (options.command.empty())
            options.command = value;
        else
            args.push_back(value);
    }
    if (options.command == "debug-hud") {
        if (args.size() > 1 || (!args.empty() && args[0] != "on" && args[0] != "off" && args[0] != "toggle"))
            throw std::runtime_error("debug-hud expects on, off, or toggle");
        options.arg = args.empty() ? "toggle" : args[0];
    } else if (!args.empty()) {
        throw std::runtime_error("unexpected argument " + std::string(args[0]));
    }
    if (options.command == "dispatch" && options.arg.find_first_not_of(" \t\r\n") == std::string::npos)
        throw std::runtime_error("dispatch requires dispatcher arguments");
    return options;
}

class Connection {
public:
    explicit Connection(const std::filesystem::path& path) : fd_(connect_unix_socket(path, true)) {}
    Connection(const Connection&) = delete;
    Connection& operator=(const Connection&) = delete;
    ~Connection() {
        if (fd_ >= 0)
            close(fd_);
    }

    bool connected() const { return fd_ >= 0; }
    bool send(const json& message) { return send_ndjson(fd_, message); }
    std::optional<json> read(bool follow = false);

private:
    int fd_;
    NdjsonBuffer buffer_;
};

std::optional<json> Connection::read(bool follow) {
    using Clock = std::chrono::steady_clock;
    const auto deadline = Clock::now() + 2s;
    while (true) {
        while (auto line = buffer_.next_line()) {
            auto message = json::parse(*line, nullptr, false);
            if (message.is_object())
                return message;
        }
        const auto remaining = std::chrono::ceil<std::chrono::milliseconds>(deadline - Clock::now()).count();
        if (!follow && remaining <= 0)
            return std::nullopt;
        pollfd waiting{fd_, POLLIN, 0};
        const auto ready = poll(&waiting, 1, follow ? -1 : static_cast<int>(remaining));
        if (ready < 0 && errno == EINTR)
            continue;
        if (ready <= 0)
            return std::nullopt;

        char chunk[8192];
        const auto bytes = recv(fd_, chunk, sizeof(chunk), 0);
        if (bytes < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK))
            continue;
        if (bytes <= 0)
            return std::nullopt;
        buffer_.append(chunk, static_cast<size_t>(bytes));
    }
}

void print_status(const StatusSnapshot& status, const Options& options) {
    if (options.waybar) {
        const json waybar{{"text", status.waybar_text()}, {"alt", status.waybar_alt()},
                          {"class", status.waybar_class()}, {"tooltip", status.waybar_tooltip()}};
        std::cout << waybar.dump() << std::endl;
    } else if (options.json) {
        std::cout << json(status).dump() << std::endl;
    } else {
        std::cout << status.waybar_tooltip() << std::endl;
    }
}

int follow_status(const Options& options) {
    while (true) {
        {
            // Resolve again after each disconnect so a restarted instance can be reached.
            Connection connection(options.socket.empty() ? resolve_socket_path() : options.socket);
            if (connection.connected() && connection.send({{"type", "hello"}, {"role", "subscriber"}})) {
                while (const auto message = connection.read(true)) {
                    if (message->value("type", "") != "status")
                        continue;
                    print_status(message->get<StatusSnapshot>(), options);
                    if (!std::cout)
                        return 1;
                }
            }
        }
        if (!options.waybar)
            throw std::runtime_error("status subscription disconnected");
        print_status({}, options);
        if (!std::cout)
            return 1;
        std::this_thread::sleep_for(1s);
    }
}

void print_groups(const std::vector<CheatsheetGroup>& groups) {
    for (const auto& group : groups) {
        std::cout << group.name << '\n';
        for (const auto& entry : group.entries)
            std::cout << "  " << std::left << std::setw(18) << entry.key << entry.action << '\n';
    }
}

int print_local_config(const Options& options) {
    const auto loaded = load_config(options.config);
    for (const auto& diagnostic : loaded.diagnostics) {
        const auto level = diagnostic.severity == ConfigDiagnostic::Severity::Error ? "error" : "warning";
        std::cerr << level << ": " << diagnostic.message << '\n';
    }
    print_groups(build_cheatsheet_groups(loaded.config));
    if (loaded.valid() && options.command == "check")
        std::cout << "Configuration valid\n";
    return loaded.valid() ? 0 : 1;
}

bool is_status(const json& message) {
    return message.value("type", "") == "status" ||
        (message.contains("active") && message.contains("mode"));
}

int run(Options options) {
    if (options.show_help) {
        std::cout << help;
        return 0;
    }
    const auto& command = options.command;
    if (command == "check" || (command == "bindings" && !options.config.empty()))
        return print_local_config(options);
    if (command == "status" && options.follow)
        return follow_status(options);
    if (command != "status" && command != "exit" && command != "reload" && command != "bindings" &&
        command != "debug-hud" && command != "dispatch")
        throw std::runtime_error(command.empty() ? "a command is required (see --help)" :
                                                   "unknown command " + command);

    if (options.socket.empty())
        options.socket = resolve_socket_path();
    Connection connection(options.socket);
    const int connection_error = errno;
    const std::string ipc_command = command == "debug-hud" ? "debug_hud" : command;
    std::optional<json> reply;
    if (connection.connected() && connection.send({{"type", "hello"}, {"role", "ctl"}}) &&
        connection.send({{"type", "cmd"}, {"cmd", ipc_command}, {"arg", options.arg}}))
        reply = connection.read();

    if (!reply) {
        if (command == "bindings")
            return print_local_config(options);
        if (command == "status" && options.waybar) {
            print_status({}, options);
            return 0;
        }
        if (!connection.connected())
            throw std::runtime_error("cannot connect to " + options.socket.string() + ": " + std::strerror(connection_error));
        throw std::runtime_error("no reply to " + command + " from " + options.socket.string());
    }

    if ((reply->contains("ok") && !reply->at("ok").get<bool>()) ||
        reply->value("type", "") == "error")
        throw std::runtime_error(reply->value("error", std::string("plugin rejected ") + command));
    if (command == "status") {
        if (!is_status(*reply))
            throw std::runtime_error("expected a status reply");
        print_status(reply->get<StatusSnapshot>(), options);
    } else if (command == "bindings") {
        print_groups(reply->at("groups").get<std::vector<CheatsheetGroup>>());
    } else if (const auto message = reply->value("message", std::string{}); !message.empty()) {
        std::cout << message << '\n';
    }
    return 0;
}

} // namespace

int main(int argc, char** argv) {
    try {
        return run(parse_options(argc, argv));
    } catch (const std::exception& error) {
        std::cerr << "hyprptr-ctl: " << error.what() << '\n';
        return 1;
    }
}
