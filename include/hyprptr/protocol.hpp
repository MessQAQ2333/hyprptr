#pragma once

#include "hyprptr/config.hpp"

#include <chrono>
#include <deque>
#include <nlohmann/json.hpp>

namespace hyprptr {

std::filesystem::path resolve_socket_path();

class NdjsonBuffer {
public:
    static constexpr size_t max_line_size = 4 * 1024 * 1024;

    // Oversized lines are discarded through their next newline.
    void append(const char* data, size_t len);
    std::optional<std::string> next_line();

private:
    std::string partial_;
    std::deque<std::string> lines_;
    bool discarding_ = false;
};

// Socket helpers return -1 on failure and leave the reason in errno.
int create_unix_server_socket(const std::filesystem::path& path);
int connect_unix_socket(const std::filesystem::path& path, bool nonblock = false);

// On failure, close the connection because a partial message may have been sent.
bool write_all_nonblocking(int fd, std::string_view data,
                           std::chrono::milliseconds timeout = std::chrono::seconds(1));
bool send_ndjson(int fd, const nlohmann::json& message,
                 std::chrono::milliseconds timeout = std::chrono::seconds(1));

void to_json(nlohmann::json& json, Mode value);
void from_json(const nlohmann::json& json, Mode& value);
void to_json(nlohmann::json& json, const BisectCell& value);
void from_json(const nlohmann::json& json, BisectCell& value);
void to_json(nlohmann::json& json, const StatusSnapshot& value);
void from_json(const nlohmann::json& json, StatusSnapshot& value);

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(Rect, x, y, w, h)
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(MonitorInfo, name, x, y, w, h, scale, transform)
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(HintTarget, label, cx, cy, x, y, w, h)
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(CheatsheetEntry, key, action, desc)
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(CheatsheetGroup, name, entries)
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(OverlayVisualConfig, font_family, font_size,
    bg_color, fg_color, accent_color, matched_color, border_color, box_fill_color, opacity, border_width)
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(DetectConfig, canny_low, canny_high,
    dilate_x, dilate_y, min_area, max_area, min_width, min_height, merge_iou, max_targets, fallback_to_normal)

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(DebugHudState, cursor_logical_x, cursor_logical_y,
    cursor_physical_x, cursor_physical_y, monitor_name, monitor_scale, mode, speed_profile,
    held_buttons, dragging, magnified, last_event)

} // namespace hyprptr
