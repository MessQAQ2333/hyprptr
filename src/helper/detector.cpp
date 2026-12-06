#include "detector.hpp"

#include "hyprptr/hints.hpp"

#include <cmath>
#include <opencv2/imgcodecs.hpp>
#include <opencv2/imgproc.hpp>
#include <tuple>

namespace hyprptr {
namespace {

bool valid_rect(const Rect& rect) {
    return !rect.empty() && std::isfinite(rect.x) && std::isfinite(rect.y) &&
           std::isfinite(rect.x + rect.w) && std::isfinite(rect.y + rect.h);
}

cv::Rect pixel_roi(const Rect& scope, const Rect& monitor, const cv::Mat& frame,
                   double scale_x, double scale_y) {
    const Rect clipped = scope.clamped_to(monitor);
    if (clipped.empty())
        return {};
    auto edge = [](double pixel, int limit, bool round_up) {
        return static_cast<int>(std::clamp(round_up ? std::ceil(pixel) : std::floor(pixel),
                                           0.0, static_cast<double>(limit)));
    };
    const double x = clipped.x - monitor.x;
    const double y = clipped.y - monitor.y;
    const int left = edge(x * scale_x, frame.cols, false);
    const int top = edge(y * scale_y, frame.rows, false);
    const int right = edge((x + clipped.w) * scale_x, frame.cols, true);
    const int bottom = edge((y + clipped.h) * scale_y, frame.rows, true);
    return {left, top, right - left, bottom - top};
}

double area(const cv::Rect& box) {
    return static_cast<double>(box.width) * box.height;
}

cv::Rect contour_bounds(const std::vector<cv::Point>& contour) {
    // OpenCV 5 places cv::boundingRect in the optional geometry module.
    auto [left, right] = std::ranges::minmax_element(contour, {}, &cv::Point::x);
    auto [top, bottom] = std::ranges::minmax_element(contour, {}, &cv::Point::y);
    return {left->x, top->y, right->x - left->x + 1, bottom->y - top->y + 1};
}

void merge_overlaps(std::vector<cv::Rect>& boxes, double threshold) {
    // Keep the most complete contour among boxes covering the same control.
    auto order = [](const cv::Rect& box) {
        return std::tuple{-area(box), box.y, box.x, box.width, box.height};
    };
    std::ranges::sort(boxes, {}, order);
    boxes.erase(std::unique(boxes.begin(), boxes.end()), boxes.end());
    std::vector<cv::Rect> kept;
    for (const auto& box : boxes) {
        const bool overlaps = std::ranges::any_of(kept, [&](const cv::Rect& previous) {
            const double intersection = area(box & previous);
            // A single line of text centered vertically inside an outlined control
            // is part of that control. Keep the smaller controls inside tall panels.
            if (intersection == area(box) && box.height >= previous.height * 0.30 &&
                std::abs((box.y + box.height / 2.0) - (previous.y + previous.height / 2.0)) <=
                    previous.height * 0.15)
                return true;
            return intersection > 0 &&
                   intersection / (area(box) + area(previous) - intersection) >= threshold;
        });
        if (!overlaps)
            kept.push_back(box);
    }
    boxes = std::move(kept);
}

void sort_in_reading_order(std::vector<cv::Rect>& boxes, double row_tolerance) {
    auto by_top = [](const cv::Rect& box) { return std::tuple{box.y, box.x, box.height, box.width}; };
    std::ranges::sort(boxes, {}, by_top);
    for (auto first = boxes.begin(); first != boxes.end();) {
        const auto next = std::find_if(first, boxes.end(), [&](const cv::Rect& box) {
            return box.y - first->y > row_tolerance;
        });
        std::sort(first, next, [](const cv::Rect& lhs, const cv::Rect& rhs) {
            return std::tie(lhs.x, lhs.y, lhs.width, lhs.height) <
                   std::tie(rhs.x, rhs.y, rhs.width, rhs.height);
        });
        first = next;
    }
}

void dump_images(const std::filesystem::path& dir, const cv::Mat& raw, const cv::Mat& edges,
                 const cv::Mat& dilated, const std::vector<cv::Rect>& boxes,
                 const std::vector<std::string>& labels) {
    try {
        std::filesystem::create_directories(dir);
        cv::Mat annotated = raw.clone();
        for (size_t i = 0; i < labels.size(); ++i) {
            cv::rectangle(annotated, boxes[i], {64, 240, 128}, 2);
            const cv::Point text{boxes[i].x + 2, std::min(raw.rows - 1, boxes[i].y + 14)};
            cv::putText(annotated, labels[i], text, cv::FONT_HERSHEY_SIMPLEX, 0.5,
                        {64, 240, 128}, 1, cv::LINE_AA);
        }
        for (const auto& [filename, image] :
             {std::pair{"raw.png", &raw}, {"edges.png", &edges}, {"dilated.png", &dilated},
              {"boxes.png", static_cast<const cv::Mat*>(&annotated)}}) {
            if (!cv::imwrite((dir / filename).string(), *image))
                log_warn("detector", "Could not write " + (dir / filename).string());
        }
    } catch (const std::exception& error) {
        log_warn("detector", error.what());
    }
}

} // namespace

std::vector<HintTarget> detect_targets(const DetectInput& input) {
    const auto& frame = input.bgr_frame;
    const auto& cfg = input.config;
    const Rect monitor{input.monitor.x, input.monitor.y, input.monitor.w, input.monitor.h};
    if (frame.empty() || frame.type() != CV_8UC3 || cfg.max_targets <= 0 ||
        !valid_rect(monitor) || !valid_rect(input.scope_rect))
        return {};

    const double scale_x = frame.cols / monitor.w;
    const double scale_y = frame.rows / monitor.h;
    if (!std::isfinite(scale_x) || !std::isfinite(scale_y))
        return {};
    const cv::Rect roi = pixel_roi(input.scope_rect, monitor, frame, scale_x, scale_y);
    if (roi.empty())
        return {};
    const cv::Mat raw = frame(roi);

    cv::Mat gray, edges, dilated;
    cv::cvtColor(raw, gray, cv::COLOR_BGR2GRAY);
    cv::GaussianBlur(gray, gray, {3, 3}, 0);
    cv::Canny(gray, edges, cfg.canny_low, cfg.canny_high);
    auto dimension = [](int logical, double scale, int limit) {
        // Use an odd kernel so the expansion is centered on the original edges.
        return static_cast<int>(std::clamp(std::round(logical * scale), 1.0,
                                           static_cast<double>(limit))) | 1;
    };
    const auto kernel = cv::getStructuringElement(cv::MORPH_RECT,
        {dimension(cfg.dilate_x, scale_x, raw.cols), dimension(cfg.dilate_y, scale_y, raw.rows)});
    cv::dilate(edges, dilated, kernel);

    std::vector<std::vector<cv::Point>> contours;
    std::vector<cv::Rect> boxes;
    auto add_box = [&](const std::vector<cv::Point>& contour) {
        const auto box = contour_bounds(contour);
        const double width = box.width / scale_x;
        const double height = box.height / scale_y;
        if (width >= cfg.min_width && height >= cfg.min_height &&
            width * height >= cfg.min_area && width * height <= cfg.max_area)
            boxes.push_back(box);
    };
    cv::findContours(dilated, contours, cv::RETR_EXTERNAL, cv::CHAIN_APPROX_SIMPLE);
    for (const auto& contour : contours)
        add_box(contour);

    // A panel or window outline can enclose independent foreground components.
    // CCOMP promotes those components to top level and keeps holes as children.
    if (!contours.empty()) {
        std::vector<cv::Vec4i> hierarchy;
        cv::findContours(dilated, contours, hierarchy, cv::RETR_CCOMP, cv::CHAIN_APPROX_SIMPLE);
        for (size_t i = 0; i < contours.size(); ++i) {
            if (hierarchy[i][3] == -1)
                add_box(contours[i]);
        }
    }

    merge_overlaps(boxes, cfg.merge_iou);
    sort_in_reading_order(boxes, std::clamp(cfg.min_height * 0.6, 3.0, 12.0) * scale_y);
    const size_t count = std::min(boxes.size(), static_cast<size_t>(cfg.max_targets));
    const auto labels = generate_hint_labels(count, input.hint_chars);

    std::vector<HintTarget> targets;
    targets.reserve(labels.size());
    const Rect scope = input.scope_rect.clamped_to(monitor);
    for (size_t i = 0; i < labels.size(); ++i) {
        const auto& box = boxes[i];
        const Rect mapped{monitor.x + (roi.x + box.x) / scale_x,
                          monitor.y + (roi.y + box.y) / scale_y,
                          box.width / scale_x, box.height / scale_y};
        const Rect rect = mapped.clamped_to(scope);
        const Point center = rect.center();
        targets.push_back({labels[i], center.x, center.y, rect.x, rect.y, rect.w, rect.h});
    }
    if (input.dump_images && !input.dump_dir.empty())
        dump_images(input.dump_dir, raw, edges, dilated, boxes, labels);
    return targets;
}

} // namespace hyprptr
