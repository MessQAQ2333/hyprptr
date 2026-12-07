#include "detector.hpp"

#include "hyprptr/hints.hpp"

#include <algorithm>
#include <array>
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

bool passes_size_filter(const cv::Rect& box, const DetectConfig& cfg, double scale_x, double scale_y) {
    const double width = box.width / scale_x;
    const double height = box.height / scale_y;
    return width >= cfg.min_width && height >= cfg.min_height &&
           width * height >= cfg.min_area && width * height <= cfg.max_area;
}

// Compute tight non-zero edge bounds inside a sub-ROI to trim whitespace after splitting.
cv::Rect tighten_to_edges(const cv::Mat& edges, const cv::Rect& box) {
    const cv::Rect clipped = box & cv::Rect(0, 0, edges.cols, edges.rows);
    if (clipped.empty())
        return {};
    int min_x = clipped.width, max_x = -1, min_y = clipped.height, max_y = -1;
    for (int y = 0; y < clipped.height; ++y) {
        const auto* row = edges.ptr<uint8_t>(clipped.y + y) + clipped.x;
        for (int x = 0; x < clipped.width; ++x) {
            if (row[x]) {
                min_x = std::min(min_x, x);
                max_x = std::max(max_x, x);
                min_y = std::min(min_y, y);
                max_y = std::max(max_y, y);
            }
        }
    }
    if (max_x < min_x || max_y < min_y)
        return {};
    return {clipped.x + min_x, clipped.y + min_y, max_x - min_x + 1, max_y - min_y + 1};
}

// Split an over-wide horizontal strip (e.g. merged toolbar/tab bar) along empty edge columns.
std::vector<cv::Rect> split_horizontal_strip(const cv::Mat& edges, const cv::Rect& box,
                                             int min_gap_px) {
    const cv::Rect clipped = box & cv::Rect(0, 0, edges.cols, edges.rows);
    if (clipped.width <= min_gap_px * 2 || clipped.height <= 0)
        return {box};

    std::vector<uint8_t> occupied(static_cast<size_t>(clipped.width), 0);
    for (int y = 0; y < clipped.height; ++y) {
        const auto* row = edges.ptr<uint8_t>(clipped.y + y) + clipped.x;
        for (int x = 0; x < clipped.width; ++x) {
            if (row[x])
                occupied[static_cast<size_t>(x)] = 1;
        }
    }

    std::vector<cv::Rect> parts;
    int seg_start = -1;
    int gap = 0;
    for (int x = 0; x < clipped.width; ++x) {
        if (occupied[static_cast<size_t>(x)]) {
            if (seg_start < 0)
                seg_start = x;
            gap = 0;
        } else if (seg_start >= 0) {
            ++gap;
            if (gap >= min_gap_px) {
                const int seg_end = x - gap + 1;
                if (seg_end > seg_start) {
                    const auto tight = tighten_to_edges(
                        edges, {clipped.x + seg_start, clipped.y, seg_end - seg_start, clipped.height});
                    if (!tight.empty())
                        parts.push_back(tight);
                }
                seg_start = -1;
                gap = 0;
            }
        }
    }
    if (seg_start >= 0) {
        const int seg_end = clipped.width - gap;
        if (seg_end > seg_start) {
            const auto tight = tighten_to_edges(
                edges, {clipped.x + seg_start, clipped.y, seg_end - seg_start, clipped.height});
            if (!tight.empty())
                parts.push_back(tight);
        }
    }
    return parts.size() >= 2 ? parts : std::vector<cv::Rect>{box};
}

// Split a tall stacked column (e.g. merged vertical menu/list) along empty edge rows.
std::vector<cv::Rect> split_vertical_stack(const cv::Mat& edges, const cv::Rect& box,
                                           int min_gap_px) {
    const cv::Rect clipped = box & cv::Rect(0, 0, edges.cols, edges.rows);
    if (clipped.height <= min_gap_px * 2 || clipped.width <= 0)
        return {box};

    std::vector<uint8_t> occupied(static_cast<size_t>(clipped.height), 0);
    for (int y = 0; y < clipped.height; ++y) {
        const auto* row = edges.ptr<uint8_t>(clipped.y + y) + clipped.x;
        for (int x = 0; x < clipped.width; ++x) {
            if (row[x]) {
                occupied[static_cast<size_t>(y)] = 1;
                break;
            }
        }
    }

    std::vector<cv::Rect> parts;
    int seg_start = -1;
    int gap = 0;
    for (int y = 0; y < clipped.height; ++y) {
        if (occupied[static_cast<size_t>(y)]) {
            if (seg_start < 0)
                seg_start = y;
            gap = 0;
        } else if (seg_start >= 0) {
            ++gap;
            if (gap >= min_gap_px) {
                const int seg_end = y - gap + 1;
                if (seg_end > seg_start) {
                    const auto tight = tighten_to_edges(
                        edges, {clipped.x, clipped.y + seg_start, clipped.width, seg_end - seg_start});
                    if (!tight.empty())
                        parts.push_back(tight);
                }
                seg_start = -1;
                gap = 0;
            }
        }
    }
    if (seg_start >= 0) {
        const int seg_end = clipped.height - gap;
        if (seg_end > seg_start) {
            const auto tight = tighten_to_edges(
                edges, {clipped.x, clipped.y + seg_start, clipped.width, seg_end - seg_start});
            if (!tight.empty())
                parts.push_back(tight);
        }
    }
    return parts.size() >= 2 ? parts : std::vector<cv::Rect>{box};
}

double iou(const cv::Rect& a, const cv::Rect& b) {
    const double inter = area(a & b);
    if (inter <= 0.0)
        return 0.0;
    return inter / (area(a) + area(b) - inter);
}

// Drop containers that enclose >= 2 genuinely distinct inner controls; collapse single
// centered labels inside an outlined button; then apply IoU deduplication.
void deduplicate_hierarchy(std::vector<cv::Rect>& boxes, double merge_iou,
                           double scale_x, double scale_y, int dilate_x) {
    if (boxes.empty())
        return;

    auto order_large = [](const cv::Rect& box) {
        return std::tuple{-area(box), box.y, box.x, box.width, box.height};
    };
    std::ranges::sort(boxes, {}, order_large);
    boxes.erase(std::unique(boxes.begin(), boxes.end()), boxes.end());

    // First remove near-identical duplicates so child counts aren't inflated by double contours
    // of the exact same border/text.
    std::vector<cv::Rect> unique_boxes;
    unique_boxes.reserve(boxes.size());
    for (const auto& box : boxes) {
        const bool dup = std::ranges::any_of(unique_boxes, [&](const cv::Rect& prev) {
            return iou(box, prev) >= 0.80;
        });
        if (!dup)
            unique_boxes.push_back(box);
    }

    const double word_gap_px = (dilate_x + 4.0) * scale_x;
    auto are_distinct_controls = [&](const cv::Rect& a, const cv::Rect& b) {
        if (iou(a, b) >= 0.25)
            return false;
        const int horiz_gap = std::max(a.x - (b.x + b.width), b.x - (a.x + a.width));
        const int vert_gap = std::max(a.y - (b.y + b.height), b.y - (a.y + a.height));
        // Separate vertical rows or wider-than-word horizontal spacing indicate distinct controls.
        return vert_gap > 0 || horiz_gap > word_gap_px;
    };

    // Identify containers that enclose >= 2 distinct inner controls (panels, toolbars, cards)
    // and discard the outer wrapper so each inner control gets its own hint.
    std::vector<bool> drop(unique_boxes.size(), false);
    for (size_t i = 0; i < unique_boxes.size(); ++i) {
        const auto& outer = unique_boxes[i];
        const double outer_area = area(outer);
        const double outer_h_logical = outer.height / scale_y;
        const double outer_w_logical = outer.width / scale_x;
        std::vector<size_t> all_children;
        std::vector<size_t> distinct_children;
        for (size_t j = i + 1; j < unique_boxes.size(); ++j) {
            const auto& inner = unique_boxes[j];
            const double inner_area = area(inner);
            if (inner_area >= outer_area * 0.75)
                continue;
            const double inter = area(outer & inner);
            if (inter < inner_area * 0.85)
                continue;
            all_children.push_back(j);
            const bool distinct = std::ranges::all_of(distinct_children, [&](size_t idx) {
                return are_distinct_controls(inner, unique_boxes[idx]);
            });
            if (distinct)
                distinct_children.push_back(j);
        }
        if (distinct_children.size() >= 2 && (outer_h_logical > 48.0 || outer_w_logical > 220.0)) {
            drop[i] = true;
        } else if (!all_children.empty()) {
            // Single button/control enclosing centered text/icon fragments: keep the outer
            // control box and suppress redundant inner fragments.
            const bool single_row_control = outer_h_logical <= 56.0 && outer_w_logical <= 260.0;
            for (const size_t child_idx : all_children) {
                const auto& inner = unique_boxes[child_idx];
                const bool centered_y = std::abs((inner.y + inner.height / 2.0) -
                                                 (outer.y + outer.height / 2.0)) <= outer.height * 0.25;
                if (single_row_control || (all_children.size() == 1 && centered_y &&
                                           outer_area <= area(inner) * 14.0 &&
                                           inner.height >= outer.height * 0.22))
                    drop[child_idx] = true;
            }
        }
    }

    std::vector<cv::Rect> kept;
    kept.reserve(unique_boxes.size());
    for (size_t i = 0; i < unique_boxes.size(); ++i) {
        if (drop[i])
            continue;
        const auto& box = unique_boxes[i];
        const bool overlaps = std::ranges::any_of(kept, [&](const cv::Rect& prev) {
            return iou(box, prev) >= merge_iou;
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
                 const cv::Mat& grouped, const std::vector<cv::Rect>& boxes,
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
             {std::pair{"raw.png", &raw}, {"edges.png", &edges}, {"dilated.png", &grouped},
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

    // 1. Color-aware edge detection across all BGR channels so colored/low-contrast
    //    UI elements with equal grayscale luminance remain visible.
    std::array<cv::Mat, 3> channels;
    cv::split(raw, channels.data());
    cv::Mat edges = cv::Mat::zeros(raw.size(), CV_8UC1);
    for (auto& ch : channels) {
        cv::Mat smooth, ch_edges;
        cv::GaussianBlur(ch, smooth, {3, 3}, 0.5);
        cv::Canny(smooth, ch_edges, cfg.canny_low, cfg.canny_high);
        cv::bitwise_or(edges, ch_edges, edges);
    }

    // 2. Strip long straight structural lines (window frames, panel dividers, splitters,
    //    scrollbars) before morphological grouping so they cannot weld unrelated controls.
    cv::Mat clean_edges = edges.clone();
    const int min_hline = std::max(3, static_cast<int>(std::round(240.0 * scale_x)));
    const int min_vline = std::max(3, static_cast<int>(std::round(160.0 * scale_y)));
    if (raw.cols >= min_hline) {
        cv::Mat h_lines;
        const auto h_kernel = cv::getStructuringElement(cv::MORPH_RECT, {min_hline, 1});
        cv::morphologyEx(edges, h_lines, cv::MORPH_OPEN, h_kernel);
        cv::subtract(clean_edges, h_lines, clean_edges);
    }
    if (raw.rows >= min_vline) {
        cv::Mat v_lines;
        const auto v_kernel = cv::getStructuringElement(cv::MORPH_RECT, {1, min_vline});
        cv::morphologyEx(edges, v_lines, cv::MORPH_OPEN, v_kernel);
        cv::subtract(clean_edges, v_lines, clean_edges);
    }

    // 3. Tight morphological closing bridges letter spacing inside a label/icon without
    //    inflating outer bounds into neighboring buttons or adjacent menu rows.
    auto odd_dim = [](int logical, double scale, int limit) {
        return static_cast<int>(std::clamp(std::round(logical * scale), 1.0,
                                           static_cast<double>(limit))) | 1;
    };
    cv::Mat grouped;
    const auto close_kernel = cv::getStructuringElement(
        cv::MORPH_RECT,
        {odd_dim(cfg.dilate_x, scale_x, raw.cols), odd_dim(cfg.dilate_y, scale_y, raw.rows)});
    cv::morphologyEx(clean_edges, grouped, cv::MORPH_CLOSE, close_kernel);

    // 4. Extract hierarchical contours (RETR_TREE) so controls nested inside bordered cards,
    //    toolbars, or menus are all discovered.
    std::vector<std::vector<cv::Point>> contours;
    std::vector<cv::Vec4i> hierarchy;
    cv::findContours(grouped, contours, hierarchy, cv::RETR_TREE, cv::CHAIN_APPROX_SIMPLE);

    std::vector<cv::Rect> raw_boxes;
    raw_boxes.reserve(contours.size());
    const int h_split_gap = std::max(4, static_cast<int>(std::round(std::max(5.0, cfg.dilate_x * 0.65) * scale_x)));
    const int v_split_gap = std::max(3, static_cast<int>(std::round(std::max(4.0, cfg.dilate_y + 1.5) * scale_y)));

    auto collect_candidate = [&](const cv::Rect& candidate) {
        const double w = candidate.width / scale_x;
        const double h = candidate.height / scale_y;
        // Skip full-ROI or giant layout wrappers before splitting unless they look like
        // a merged horizontal bar or vertical list.
        const bool merged_strip = (w > 180.0 && h >= cfg.min_height && h <= 64.0 && w / h > 4.2);
        const bool merged_stack = (h > 90.0 && w >= cfg.min_width && w <= 420.0 && h / w > 2.2);

        if (merged_strip) {
            const auto parts = split_horizontal_strip(clean_edges, candidate, h_split_gap);
            if (parts.size() >= 2) {
                for (const auto& part : parts) {
                    if (passes_size_filter(part, cfg, scale_x, scale_y))
                        raw_boxes.push_back(part);
                }
                return;
            }
        }
        if (merged_stack) {
            const auto parts = split_vertical_stack(clean_edges, candidate, v_split_gap);
            if (parts.size() >= 2) {
                for (const auto& part : parts) {
                    if (passes_size_filter(part, cfg, scale_x, scale_y))
                        raw_boxes.push_back(part);
                }
                return;
            }
        }
        if (passes_size_filter(candidate, cfg, scale_x, scale_y))
            raw_boxes.push_back(candidate);
    };

    for (size_t i = 0; i < contours.size(); ++i) {
        // Skip hollow background holes inside solid shapes (odd tree depth with parent) while
        // keeping top-level contours and inner foreground controls inside panels.
        int depth = 0;
        for (int parent = hierarchy[i][3]; parent != -1; parent = hierarchy[parent][3])
            ++depth;
        if (depth % 2 == 1)
            continue;
        collect_candidate(contour_bounds(contours[i]));
    }

    deduplicate_hierarchy(raw_boxes, cfg.merge_iou, scale_x, scale_y, cfg.dilate_x);
    sort_in_reading_order(raw_boxes, std::clamp(cfg.min_height * 0.75, 4.0, 12.0) * scale_y);
    const size_t count = std::min(raw_boxes.size(), static_cast<size_t>(cfg.max_targets));
    const auto labels = generate_hint_labels(count, input.hint_chars);

    std::vector<HintTarget> targets;
    targets.reserve(labels.size());
    const Rect scope = input.scope_rect.clamped_to(monitor);
    for (size_t i = 0; i < labels.size(); ++i) {
        const auto& box = raw_boxes[i];
        const Rect mapped{monitor.x + (roi.x + box.x) / scale_x,
                          monitor.y + (roi.y + box.y) / scale_y,
                          box.width / scale_x, box.height / scale_y};
        const Rect rect = mapped.clamped_to(scope);
        const Point center = rect.center();
        targets.push_back({labels[i], center.x, center.y, rect.x, rect.y, rect.w, rect.h});
    }
    if (input.dump_images && !input.dump_dir.empty())
        dump_images(input.dump_dir, raw, clean_edges, grouped, raw_boxes, labels);
    return targets;
}

} // namespace hyprptr
