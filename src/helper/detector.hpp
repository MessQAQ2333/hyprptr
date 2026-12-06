#pragma once

#include "hyprptr/config.hpp"

#include <opencv2/core.hpp>

namespace hyprptr {

struct DetectInput {
    cv::Mat bgr_frame; // Upright, full-output BGR image in physical pixels.
    MonitorInfo monitor;
    Rect scope_rect;
    std::string hint_chars;
    DetectConfig config;
    bool dump_images = false;
    std::string dump_dir;
};

std::vector<HintTarget> detect_targets(const DetectInput& input);

} // namespace hyprptr
