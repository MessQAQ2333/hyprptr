#pragma once

#include "hyprptr/protocol.hpp"

#include <hyprland/src/managers/eventLoop/EventLoopManager.hpp>

#include <map>

namespace hyprptr::plugin {

class IpcServer {
public:
    using Json = nlohmann::json;

    IpcServer(std::function<Json()> status, std::function<Json(const Json&)> command,
              std::function<void(const Json&)> helper_message, std::function<void()> helper_ready);
    ~IpcServer();

    bool start();
    void service();
    void publish(const Json& status);
    bool send_helper(const Json& message);
    bool helper_connected() const { return helper_ >= 0; }
    void ensure_helper(const GeneralConfig& config);
    static void signal_waybar(int offset);

private:
    enum class Role { Unknown, Ctl, Subscriber, Helper };

    struct Client {
        explicit Client(int socket) : fd(socket) {}
        Hyprutils::OS::CFileDescriptor fd;
        WP<SReadableWaiter> waiter;
        NdjsonBuffer input;
        std::string output;
        Role role = Role::Unknown;
    };

    void accept_clients();
    void read_client(int fd);
    void handle(int fd, const Json& message);
    void send(int fd, const Json& message);
    bool flush(Client& client);
    void disconnect(int fd);

    std::function<Json()> status_;
    std::function<Json(const Json&)> command_;
    std::function<void(const Json&)> helper_message_;
    std::function<void()> helper_ready_;
    std::filesystem::path path_;
    Hyprutils::OS::CFileDescriptor listener_;
    WP<SReadableWaiter> listener_waiter_;
    std::map<int, Client> clients_;
    int helper_ = -1;
    std::chrono::steady_clock::time_point last_spawn_{};
};

} // namespace hyprptr::plugin
