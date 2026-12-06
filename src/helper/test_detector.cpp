#include "detector.hpp"

#include <array>
#include <cmath>
#include <cstdlib>
#include <iostream>
#include <opencv2/imgcodecs.hpp>
#include <opencv2/imgproc.hpp>
#include <stdexcept>

namespace {

using namespace hyprptr;
const cv::Scalar background{29, 31, 35};
const cv::Scalar foreground{211, 222, 237};
const cv::Scalar button_fill{70, 89, 123};

void require(bool condition, std::string_view message) {
    if (!condition)
        throw std::runtime_error(std::string(message));
}

Rect monitor_rect(const MonitorInfo& monitor) {
    return {monitor.x, monitor.y, monitor.w, monitor.h};
}

DetectInput input_for(const cv::Mat& image, MonitorInfo monitor) {
    return {image, monitor, monitor_rect(monitor), SubmodesConfig{}.hint_chars, {}, false, {}};
}

void button(cv::Mat& image, const cv::Rect& rect, const std::string& title = "Apply") {
    cv::rectangle(image, rect, button_fill, cv::FILLED);
    cv::rectangle(image, rect, foreground, 1);
    int baseline = 0;
    const auto size = cv::getTextSize(title, cv::FONT_HERSHEY_SIMPLEX, 0.5, 1, &baseline);
    cv::putText(image, title, {rect.x + (rect.width - size.width) / 2,
                              rect.y + (rect.height + size.height) / 2},
                cv::FONT_HERSHEY_SIMPLEX, 0.5, foreground, 1, cv::LINE_AA);
}

bool near(const HintTarget& target, Point point, double tolerance = 4) {
    return std::abs(target.cx - point.x) <= tolerance && std::abs(target.cy - point.y) <= tolerance;
}

bool encloses(const HintTarget& target, Point point) {
    return Rect{target.x, target.y, target.w, target.h}.contains(point);
}

void desktop_controls() {
    cv::Mat desktop(660, 960, CV_8UC3, background);
    // The desktop and menu outlines surround independent controls.
    cv::rectangle(desktop, {15, 18, 930, 622}, foreground, 1);
    button(desktop, {55, 62, 132, 36}, "Open");
    button(desktop, {225, 66, 132, 36}, "Save");
    cv::putText(desktop, "Search tools", {67, 158}, cv::FONT_HERSHEY_SIMPLEX,
                0.6, foreground, 1, cv::LINE_AA);
    cv::rectangle(desktop, {380, 175, 540, 430}, foreground, 2);
    cv::rectangle(desktop, {510, 220, 300, 270}, foreground, 1);
    button(desktop, {555, 255, 195, 34}, "New window");
    button(desktop, {555, 309, 195, 34}, "Preferences");
    button(desktop, {555, 363, 195, 34}, "Quit");

    auto input = input_for(desktop, {"DP-1", 0, 0, 960, 660, 1, 0});
    input.config.max_area = 18000;
    const auto targets = detect_targets(input);
    const std::array<Point, 6> centers{{{121, 80}, {291, 84}, {120, 152},
                                       {652.5, 272}, {652.5, 326}, {652.5, 380}}};
    require(targets.size() == centers.size(), "Expected exactly six independent desktop controls");
    for (size_t i = 0; i < centers.size(); ++i)
        require(near(targets[i], centers[i], 10), "Control center or reading order is incorrect");
}

void scope_and_coordinates() {
    cv::Mat desktop(480, 720, CV_8UC3, background);
    button(desktop, {55, 85, 110, 36});
    button(desktop, {290, 200, 130, 40});
    button(desktop, {540, 220, 100, 36});
    auto input = input_for(desktop, {"DP-2", -720, 135, 720, 480, 1, 0});
    input.scope_rect = {-470, 300, 210, 110};
    const auto targets = detect_targets(input);
    require(targets.size() == 1, "Window crop must exclude controls outside the active window");
    require(near(targets.front(), {-365, 355}), "Window target must use global logical coordinates");
    require(encloses(targets.front(), {-430, 337}) && encloses(targets.front(), {-302, 373}),
            "Mapped box must enclose the captured control");

    input.scope_rect = {-800, 180, 250, 95};
    const auto clipped = detect_targets(input);
    require(clipped.size() == 1 && near(clipped.front(), {-610, 238}),
            "Scope partially off the output must clamp safely");
    input.scope_rect = {10, 10, 100, 100};
    require(detect_targets(input).empty(), "Scope entirely off output must yield no targets");
}

void fractional_scale() {
    cv::Mat desktop(381, 603, CV_8UC3, background);
    const cv::Rect rect{405, 251, 110, 42};
    button(desktop, rect);
    const MonitorInfo monitor{"eDP-1", 640, -380, 603, 381, 1, 0};
    const auto baseline = detect_targets(input_for(desktop, monitor));
    require(baseline.size() == 1, "Baseline target must be found");

    for (const double scale : {1.25, 1.5, 2.0}) {
        cv::Mat scaled;
        cv::resize(desktop, scaled, {static_cast<int>(std::round(desktop.cols * scale)),
                                     static_cast<int>(std::round(desktop.rows * scale))},
                   0, 0, cv::INTER_LINEAR);
        auto input = input_for(scaled, monitor);
        input.monitor.scale = static_cast<float>(scale);
        input.scope_rect = {1000, -165, 200, 130};
        input.config.min_width = 100;
        input.config.max_area = 8000;
        const auto targets = detect_targets(input);
        require(targets.size() == 1, "HiDPI controls must pass logical size and area thresholds");
        const auto& target = targets.front();
        const auto& reference = baseline.front();
        require(near(target, {reference.cx, reference.cy}, 1.5), "Fractional scale shifted the center");
        require(std::abs(target.w - reference.w) < 3 && std::abs(target.h - reference.h) < 3,
                "Fractional scale changed the logical bounding box");
    }
}

void iou_suppression() {
    cv::Mat desktop(250, 280, CV_8UC3, background);
    cv::line(desktop, {40, 170}, {40, 40}, foreground, 3);
    cv::line(desktop, {40, 40}, {180, 40}, foreground, 3);
    cv::line(desktop, {65, 190}, {195, 190}, foreground, 3);
    cv::line(desktop, {195, 190}, {195, 65}, foreground, 3);
    auto input = input_for(desktop, {"", 0, 0, 280, 250, 1, 0});
    input.config.dilate_x = input.config.dilate_y = 5;
    input.config.merge_iou = 0.99;
    require(detect_targets(input).size() == 2, "High IoU threshold must retain both contours");
    input.config.merge_iou = 0.35;
    require(detect_targets(input).size() == 1, "Overlapping contour boxes should suppress a duplicate");
}

void cap_and_labels() {
    cv::Mat desktop(340, 840, CV_8UC3, background);
    for (int row = 0; row < 4; ++row) {
        for (int col = 0; col < 7; ++col)
            button(desktop, {25 + 116 * col, 25 + 78 * row, 75, 34}, "OK");
    }
    auto input = input_for(desktop, {"", 0, 0, 840, 340, 1, 0});
    input.hint_chars = "aoeuaA-";
    auto targets = detect_targets(input);
    require(targets.size() == 28, "All 28 buttons must be detected before capping");
    for (const auto& target : targets) {
        require(!target.label.empty() && target.label.find_first_not_of("aoeu") == std::string::npos,
                "Labels must use the unique lowercase characters from the requested alphabet");
        for (const auto& other : targets) {
            if (&target != &other)
                require(!target.label.starts_with(other.label), "Hint labels must be unique and prefix-free");
        }
    }

    input.config.max_targets = 9;
    targets = detect_targets(input);
    require(targets.size() == 9, "max_targets must cap the vector");
    require(near(targets[0], {62.5, 42}) && near(targets[7], {62.5, 120}) &&
            near(targets[8], {178.5, 120}), "Capping must retain the first controls in reading order");
}

void empty_frames() {
    auto input = input_for({}, {"", 0, 0, 420, 300, 1, 0});
    require(detect_targets(input).empty(), "An empty frame must return zero targets");
    input.bgr_frame = cv::Mat(300, 420, CV_8UC3, background);
    require(detect_targets(input).empty(), "A solid frame must return zero targets");
    input.bgr_frame = cv::Mat(300, 420, CV_8UC1, cv::Scalar{240});
    require(detect_targets(input).empty(), "An invalid input format must return zero targets");
}

void image_dumps() {
    struct TempDirectory {
        TempDirectory() {
            char pattern[] = "/tmp/hyprptr-detector-test-XXXXXX";
            const auto* dir = mkdtemp(pattern);
            if (!dir)
                throw std::runtime_error("Could not create test directory");
            path = dir;
        }
        ~TempDirectory() {
            std::error_code ignored;
            std::filesystem::remove_all(path, ignored);
        }
        std::filesystem::path path;
    } temp;

    cv::Mat desktop(240, 320, CV_8UC3, background);
    button(desktop, {40, 60, 100, 35});
    auto input = input_for(desktop, {"", 0, 0, 320, 240, 1, 0});
    input.scope_rect = {20, 30, 200, 150};
    const auto dir = temp.path / "images";
    input.dump_dir = dir.string();
    require(detect_targets(input).size() == 1 && !std::filesystem::exists(dir),
            "A dump path alone must not create files");
    input.dump_images = true;
    require(detect_targets(input).size() == 1, "Dumping images must preserve detections");

    for (const auto* file : {"raw.png", "edges.png", "dilated.png", "boxes.png"}) {
        const auto image = cv::imread((dir / file).string(), cv::IMREAD_UNCHANGED);
        require(image.cols == 200 && image.rows == 150, std::string("Invalid scoped dump ") + file);
    }
    const auto raw = cv::imread((dir / "raw.png").string());
    const auto boxes = cv::imread((dir / "boxes.png").string());
    require(cv::norm(raw, boxes, cv::NORM_L1) > 0, "Box dump must contain annotations");
}

} // namespace

int main() {
    struct Test { const char* name; void (*run)(); };
    const Test tests[]{{"desktop controls", desktop_controls}, {"scope and coordinates", scope_and_coordinates},
                       {"fractional scale", fractional_scale}, {"IoU suppression", iou_suppression},
                       {"cap and prefix-free labels", cap_and_labels}, {"empty frames", empty_frames},
                       {"image dumps", image_dumps}};
    int failures = 0;
    for (const auto& test : tests) {
        try {
            test.run();
        } catch (const std::exception& error) {
            std::cerr << test.name << ": " << error.what() << '\n';
            ++failures;
        }
    }
    return failures ? 1 : 0;
}
