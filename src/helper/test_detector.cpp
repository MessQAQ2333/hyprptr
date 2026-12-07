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

void tight_toolbar_and_dividers() {
    cv::Mat desktop(460, 760, CV_8UC3, background);
    // Full-width toolbar divider and full-height sidebar divider should NOT weld controls.
    cv::line(desktop, {0, 52}, {759, 52}, foreground, 1);
    cv::line(desktop, {210, 52}, {210, 459}, foreground, 1);

    // 6 toolbar buttons separated by only 10px horizontally.
    for (int i = 0; i < 6; ++i)
        button(desktop, {16 + i * 74, 12, 64, 28}, "B" + std::to_string(i));

    // 5 vertical sidebar items separated by only 6px vertically.
    for (int i = 0; i < 5; ++i)
        button(desktop, {18, 70 + i * 34, 170, 28}, "Item " + std::to_string(i));

    const auto targets = detect_targets(input_for(desktop, {"DP-1", 0, 0, 760, 460, 1, 0}));
    require(targets.size() == 11, "Expected 6 toolbar + 5 sidebar items detected separately, got " +
                                      std::to_string(targets.size()));
}

void isoluminant_and_low_contrast() {
    // Neutral gray background (120, 120, 120) with isoluminant colored buttons
    // whose grayscale luminance is ~120 (invisible to grayscale-only Canny!).
    cv::Mat gray_bg(240, 520, CV_8UC3, cv::Scalar{120, 120, 120});
    cv::rectangle(gray_bg, {30, 60, 100, 36}, cv::Scalar{210, 120, 60}, cv::FILLED);
    cv::rectangle(gray_bg, {180, 60, 100, 36}, cv::Scalar{60, 148, 100}, cv::FILLED);
    cv::rectangle(gray_bg, {330, 60, 100, 36}, cv::Scalar{160, 95, 165}, cv::FILLED);
    const auto colored = detect_targets(input_for(gray_bg, {"DP-1", 0, 0, 520, 240, 1, 0}));
    require(colored.size() == 3, "All 3 isoluminant colored buttons must be detected, got " +
                                     std::to_string(colored.size()));

    // Light-theme subtle gray buttons (#e6e8eb on #ffffff).
    cv::Mat light_bg(220, 420, CV_8UC3, cv::Scalar{255, 255, 255});
    cv::rectangle(light_bg, {30, 70, 120, 36}, cv::Scalar{235, 232, 230}, cv::FILLED);
    cv::rectangle(light_bg, {200, 70, 120, 36}, cv::Scalar{235, 232, 230}, cv::FILLED);
    const auto subtle = detect_targets(input_for(light_bg, {"DP-1", 0, 0, 420, 220, 1, 0}));
    require(subtle.size() == 2, "Low-contrast light-theme buttons must be detected, got " +
                                    std::to_string(subtle.size()));
}

void card_container_preserves_buttons() {
    cv::Mat desktop(260, 480, CV_8UC3, background);
    // Outlined card containing 3 buttons inside it.
    cv::rectangle(desktop, {30, 40, 400, 110}, foreground, 1);
    button(desktop, {50, 75, 100, 36}, "Cancel");
    button(desktop, {180, 75, 100, 36}, "Retry");
    button(desktop, {310, 75, 100, 36}, "Save");
    const auto targets = detect_targets(input_for(desktop, {"DP-1", 0, 0, 480, 260, 1, 0}));
    require(targets.size() == 3, "Card outline must not swallow its 3 inner buttons, got " +
                                     std::to_string(targets.size()));
}

void dense_horizontal_tabs() {
    cv::Mat desktop(120, 560, CV_8UC3, background);
    // 5 tightly packed horizontal tabs with only 6px gaps (smaller than dilate_x=8).
    for (int i = 0; i < 5; ++i)
        button(desktop, {20 + i * 96, 36, 90, 28}, "Tab" + std::to_string(i));
    const auto targets = detect_targets(input_for(desktop, {"DP-1", 0, 0, 560, 120, 1, 0}));
    require(targets.size() == 5, "Dense 6px-gap tabs must be split into 5 targets, got " +
                                     std::to_string(targets.size()));
}

void jittered_borders_and_sidebar_stack() {
    cv::Mat desktop(400, 720, CV_8UC3, background);
    // Simulate a translucent bar border that jitters vertically by 1px and has 1px dropouts.
    for (int x = 0; x < 720; ++x) {
        if (x % 37 == 0)
            continue;
        const int y = 38 + ((x / 19) % 2);
        desktop.at<cv::Vec3b>(y, x) = cv::Vec3b{200, 210, 225};
    }
    // Status bar items right above the jittered border.
    for (int i = 0; i < 4; ++i)
        cv::putText(desktop, "S" + std::to_string(i) + "%", {24 + i * 110, 26},
                    cv::FONT_HERSHEY_SIMPLEX, 0.55, foreground, 1, cv::LINE_AA);

    // Outlined card with headline text above an inner button (like an announcement banner).
    cv::rectangle(desktop, {30, 70, 210, 76}, cv::Scalar{235, 220, 200}, cv::FILLED);
    cv::rectangle(desktop, {30, 70, 210, 76}, cv::Scalar{140, 180, 230}, 1);
    cv::putText(desktop, "Notice banner", {62, 98}, cv::FONT_HERSHEY_SIMPLEX, 0.55,
                cv::Scalar{40, 40, 40}, 1, cv::LINE_AA);
    cv::rectangle(desktop, {105, 114, 60, 22}, cv::Scalar{110, 110, 110}, 1);
    cv::putText(desktop, "Open", {116, 130}, cv::FONT_HERSHEY_SIMPLEX, 0.45,
                cv::Scalar{40, 40, 40}, 1, cv::LINE_AA);

    // Three stacked sidebar text items sitting next to a vertical floating-pill edge.
    cv::line(desktop, {62, 180}, {62, 244}, foreground, 1);
    cv::putText(desktop, "Alpha", {74, 196}, cv::FONT_HERSHEY_SIMPLEX, 0.5, foreground, 1, cv::LINE_AA);
    cv::putText(desktop, "Beta", {74, 218}, cv::FONT_HERSHEY_SIMPLEX, 0.5, foreground, 1, cv::LINE_AA);
    cv::putText(desktop, "Gamma", {74, 240}, cv::FONT_HERSHEY_SIMPLEX, 0.5, foreground, 1, cv::LINE_AA);

    // Giant hollow L-shaped border remnant that must be rejected.
    cv::line(desktop, {420, 120}, {660, 120}, foreground, 1);
    cv::line(desktop, {660, 120}, {660, 340}, foreground, 1);

    const auto targets = detect_targets(input_for(desktop, {"DP-1", 0, 0, 720, 400, 1, 0}));
    auto has_target_near = [&](Point p, double tol = 18.0) {
        return std::ranges::any_of(targets, [&](const HintTarget& t) { return near(t, p, tol); });
    };
    for (int i = 0; i < 4; ++i)
        require(has_target_near({40.0 + i * 110.0, 20.0}, 20.0),
                "Status bar item above jittered border must be detected");
    require(has_target_near({135.0, 125.0}, 14.0),
            "Button inside outlined announcement card must be detected");
    require(has_target_near({96.0, 191.0}, 14.0) && has_target_near({93.0, 213.0}, 14.0) &&
                has_target_near({100.0, 235.0}, 14.0),
            "Stacked sidebar items next to a floating pill edge must all split separately");
    for (const auto& t : targets) {
        require(!(t.w > 180.0 && t.h > 150.0),
                "Giant hollow L-shaped border remnant must not survive as a target");
    }
}

} // namespace

int main() {
    struct Test { const char* name; void (*run)(); };
    const Test tests[]{{"desktop controls", desktop_controls}, {"scope and coordinates", scope_and_coordinates},
                       {"fractional scale", fractional_scale}, {"IoU suppression", iou_suppression},
                       {"cap and prefix-free labels", cap_and_labels}, {"empty frames", empty_frames},
                       {"image dumps", image_dumps}, {"tight toolbar and dividers", tight_toolbar_and_dividers},
                       {"isoluminant and low contrast", isoluminant_and_low_contrast},
                       {"card container preserves buttons", card_container_preserves_buttons},
                       {"dense horizontal tabs", dense_horizontal_tabs},
                       {"jittered borders and sidebar stack", jittered_borders_and_sidebar_stack}};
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
