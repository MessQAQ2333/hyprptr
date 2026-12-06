#pragma once

#include <filesystem>
#include <memory>

namespace hyprptr {

class WaylandApp {
public:
    explicit WaylandApp(std::filesystem::path socket_path);
    ~WaylandApp();
    int run(int signal_fd);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace hyprptr
