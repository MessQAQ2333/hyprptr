#include "renderer.hpp"

#include <charconv>
#include <cmath>
#include <format>
#include <numbers>
#include <pango/pangocairo.h>

namespace hyprptr {
namespace {

struct Color {
    double red, green, blue, alpha;
};

Color parse_color(std::string_view text, Color fallback) {
    if ((text.size() != 7 && text.size() != 9) || text.front() != '#')
        return fallback;
    uint32_t rgba = 0;
    const auto [end, error] = std::from_chars(text.data() + 1, text.data() + text.size(), rgba, 16);
    if (error != std::errc{} || end != text.data() + text.size())
        return fallback;
    if (text.size() == 7)
        rgba = (rgba << 8) | 0xff;
    auto channel = [rgba](int shift) { return ((rgba >> shift) & 0xff) / 255.0; };
    return {channel(24), channel(16), channel(8), channel(0)};
}

void source(cairo_t* cr, Color color, double alpha = 1.0) {
    cairo_set_source_rgba(cr, color.red, color.green, color.blue, color.alpha * alpha);
}

void rectangle(cairo_t* cr, const Rect& r) {
    cairo_rectangle(cr, r.x, r.y, r.w, r.h);
}

void rounded(cairo_t* cr, const Rect& r, double radius) {
    const double s = std::min({radius, r.w / 2, r.h / 2});
    constexpr double quarter = std::numbers::pi / 2;
    cairo_new_sub_path(cr);
    cairo_arc(cr, r.x + r.w - s, r.y + s, s, -quarter, 0);
    cairo_arc(cr, r.x + r.w - s, r.y + r.h - s, s, 0, quarter);
    cairo_arc(cr, r.x + s, r.y + r.h - s, s, quarter, 2 * quarter);
    cairo_arc(cr, r.x + s, r.y + s, s, 2 * quarter, 3 * quarter);
    cairo_close_path(cr);
}

Rect local(Rect rect, const MonitorInfo& monitor) {
    rect.x -= monitor.x;
    rect.y -= monitor.y;
    return rect;
}

struct Style {
    explicit Style(const OverlayVisualConfig& cfg)
        : bg(parse_color(cfg.bg_color, {0.07, 0.07, 0.11, 0.8})),
          fg(parse_color(cfg.fg_color, {0.80, 0.84, 0.96, 1})),
          accent(parse_color(cfg.accent_color, {0.54, 0.71, 0.98, 1})),
          matched(parse_color(cfg.matched_color, {0.65, 0.89, 0.63, 1})),
          border(parse_color(cfg.border_color, {0.95, 0.55, 0.66, 1})),
          fill(parse_color(cfg.box_fill_color, {0.12, 0.12, 0.18, 0.53})),
          font(cfg.font_family), size(std::clamp(cfg.font_size, 1.0, 256.0)),
          opacity(std::clamp(cfg.opacity, 0.0, 1.0)),
          line_width(std::clamp(cfg.border_width, 0.0, 64.0)) {}

    Color bg, fg, accent, matched, border, fill;
    const std::string& font;
    double size, opacity, line_width;
};

class Text {
public:
    struct Size { double w, h; };

    Text(cairo_t* cr, const Style& style)
        : cr_(cr), layout_(pango_cairo_create_layout(cr)), font_(pango_font_description_new()),
          style_(style) {
        pango_font_description_set_family(font_, style.font.c_str());
        pango_layout_set_single_paragraph_mode(layout_, true);
    }

    ~Text() {
        pango_font_description_free(font_);
        g_object_unref(layout_);
    }

    Size set(std::string_view value, bool bold = false, double scale = 1.0, double max_width = 0) {
        pango_layout_set_attributes(layout_, nullptr);
        pango_font_description_set_weight(font_, bold ? PANGO_WEIGHT_BOLD : PANGO_WEIGHT_NORMAL);
        pango_font_description_set_absolute_size(font_, style_.size * scale * PANGO_SCALE);
        pango_layout_set_font_description(layout_, font_);
        pango_layout_set_text(layout_, value.empty() ? "" : value.data(), static_cast<int>(value.size()));
        pango_layout_set_width(layout_, max_width > 0 ? std::min(max_width, 100000.0) * PANGO_SCALE : -1);
        pango_layout_set_ellipsize(layout_, max_width > 0 ? PANGO_ELLIPSIZE_END : PANGO_ELLIPSIZE_NONE);
        int width, height;
        pango_layout_get_size(layout_, &width, &height);
        return {width / double(PANGO_SCALE), height / double(PANGO_SCALE)};
    }

    void prefix(size_t length) {
        if (!length)
            return;
        auto channel = [](double value) { return static_cast<guint16>(value * 65535); };
        const auto color = style_.matched;
        auto* attrs = pango_attr_list_new();
        auto* fg = pango_attr_foreground_new(channel(color.red), channel(color.green), channel(color.blue));
        auto* alpha = pango_attr_foreground_alpha_new(channel(color.alpha));
        fg->end_index = alpha->end_index = length;
        pango_attr_list_insert(attrs, fg);
        pango_attr_list_insert(attrs, alpha);
        pango_layout_set_attributes(layout_, attrs);
        pango_attr_list_unref(attrs);
    }

    void draw(double x, double y, Color color, double alpha = 1.0) const {
        source(cr_, color, alpha);
        cairo_move_to(cr_, x, y);
        pango_cairo_show_layout(cr_, layout_);
    }

private:
    cairo_t* cr_;
    PangoLayout* layout_;
    PangoFontDescription* font_;
    const Style& style_;
};

void badge(cairo_t* cr, Text& text, const Style& style, std::string_view label,
           Point center, const Rect& bounds, size_t prefix, double alpha, double scale = 1) {
    const auto size = text.set(label, true, scale);
    const double w = size.w + 14;
    const double h = size.h + 6;
    const double x = std::clamp(center.x - w / 2, bounds.x, std::max(bounds.x, bounds.x + bounds.w - w));
    const double y = std::clamp(center.y - h / 2, bounds.y, std::max(bounds.y, bounds.y + bounds.h - h));
    rounded(cr, {x, y, w, h}, h / 2);
    source(cr, style.bg, alpha);
    cairo_fill(cr);
    text.prefix(prefix);
    text.draw(x + 7, y + 3, style.fg, alpha);
}

void draw_bisect(cairo_t* cr, Text& text, const Style& style, const BisectOverlay& overlay,
                 const Rect& bounds) {
    const auto scope = local(overlay.scope_rect, overlay.monitor).clamped_to(bounds);
    const auto active = local(overlay.active_rect, overlay.monitor);
    cairo_set_fill_rule(cr, CAIRO_FILL_RULE_EVEN_ODD);
    rectangle(cr, bounds);
    rectangle(cr, scope);
    source(cr, style.bg, 0.34);
    cairo_fill(cr);
    cairo_set_fill_rule(cr, CAIRO_FILL_RULE_WINDING);

    if (style.line_width > 0) {
        // Draw each shared edge once by stroking one combined grid path.
        cairo_set_line_width(cr, std::max(0.5, style.line_width / 2));
        for (const auto& cell : overlay.cells)
            rectangle(cr, local(cell.rect, overlay.monitor));
        source(cr, style.accent, 0.72);
        cairo_stroke(cr);
        cairo_set_line_width(cr, style.line_width);
        rectangle(cr, active);
        source(cr, style.border);
        cairo_stroke(cr);

        const auto center = active.center();
        const double arm = std::clamp(std::min(active.w, active.h) / 4, 0.0, 9.0);
        cairo_move_to(cr, center.x - arm, center.y);
        cairo_line_to(cr, center.x + arm, center.y);
        cairo_move_to(cr, center.x, center.y - arm);
        cairo_line_to(cr, center.x, center.y + arm);
        cairo_stroke(cr);
    }

    for (const auto& cell : overlay.cells) {
        const auto rect = local(cell.rect, overlay.monitor);
        if (rect.empty())
            continue;
        const bool match = cell.label.starts_with(overlay.typed);
        if (!match) {
            rectangle(cr, rect);
            source(cr, style.bg, 0.45);
            cairo_fill(cr);
        }
        cairo_save(cr);
        const Rect clip = rect.clamped_to(bounds);
        rectangle(cr, clip);
        cairo_clip(cr);
        const double scale = std::clamp((rect.h - 6) / (style.size * 1.4), 0.35, 1.0);
        auto position = rect.center();
        if (overlay.stage == BisectStage::Bisect)
            position.y = rect.y + std::min(rect.h / 2, style.size + 3);
        badge(cr, text, style, cell.label, position, clip, match ? overlay.typed.size() : 0,
              match ? 1.0 : 0.28, scale);
        cairo_restore(cr);
    }
}

void draw_detect(cairo_t* cr, Text& text, const Style& style, const DetectOverlay& overlay,
                 const Rect& bounds) {
    for (const auto& target : overlay.targets) {
        if (!target.label.starts_with(overlay.typed))
            continue;
        const auto box = local({target.x, target.y, target.w, target.h}, overlay.monitor);
        rounded(cr, box, 4);
        source(cr, style.fill, 0.55);
        cairo_fill_preserve(cr);
        if (style.line_width > 0) {
            source(cr, style.accent, 0.84);
            cairo_set_line_width(cr, style.line_width);
            cairo_stroke(cr);
        } else {
            cairo_new_path(cr);
        }
    }
    for (const auto& target : overlay.targets) {
        if (target.label.starts_with(overlay.typed))
            badge(cr, text, style, target.label,
                  {target.cx - overlay.monitor.x, target.cy - overlay.monitor.y},
                  bounds, overlay.typed.size(), 1.0);
    }
}

constexpr double card_padding = 18;
constexpr double column_gap = 20;
constexpr double group_gap = 14;

struct GroupLayout {
    double width, height, key_width, row_height, heading_height;
};

struct Column {
    std::vector<size_t> groups;
    double width = 0, height = 0;
};

void draw_cheatsheet(cairo_t* cr, Text& text, const Style& style, const CheatsheetOverlay& overlay,
                     const Rect& bounds) {
    constexpr std::string_view title = "hyprptr — Keybindings";
    const auto title_size = text.set(title, true, 1.35);
    std::vector<GroupLayout> sizes;
    for (const auto& group : overlay.groups) {
        const auto heading = text.set(group.name, true);
        double key_width = 0, desc_width = 0, row_height = 0;
        for (const auto& entry : group.entries) {
            const auto key = text.set(entry.key, true);
            const auto desc = text.set(entry.desc.empty() ? entry.action : entry.desc);
            key_width = std::max(key_width, key.w + 12);
            desc_width = std::max(desc_width, desc.w + 10);
            row_height = std::max(row_height, std::max(key.h, desc.h) + 6);
        }
        const double heading_height = heading.h + 5;
        sizes.push_back({std::max(heading.w, key_width + desc_width),
                         heading_height + row_height * group.entries.size(),
                         key_width, row_height, heading_height});
    }

    std::vector<Column> columns;
    double width = 0, height = 0, scale = 0;
    const auto max_columns = std::clamp<size_t>(sizes.size(), 1, 4);
    for (size_t count = max_columns; count > 0; --count) {
        std::vector<Column> candidate(count);
        // Keep related bindings together while balancing column heights.
        for (size_t i = 0; i < sizes.size(); ++i) {
            auto& col = *std::ranges::min_element(candidate, {}, &Column::height);
            col.groups.push_back(i);
            col.width = std::max(col.width, sizes[i].width);
            col.height += sizes[i].height + group_gap;
        }
        double content_width = column_gap * (count - 1), content_height = 0;
        for (const auto& col : candidate) {
            content_width += col.width;
            content_height = std::max(content_height, col.height - group_gap);
        }
        const double w = std::max(content_width, title_size.w) + 2 * card_padding;
        const double h = content_height + title_size.h + 2 * card_padding + 10;
        const double fit = std::min({1.0, bounds.w * 0.94 / w, bounds.h * 0.94 / h});
        if (fit > scale) {
            columns = std::move(candidate);
            width = w;
            height = h;
            scale = fit;
        }
    }

    cairo_save(cr);
    cairo_translate(cr, (bounds.w - width * scale) / 2, (bounds.h - height * scale) / 2);
    cairo_scale(cr, scale, scale);
    rounded(cr, {0, 0, width, height}, 14);
    source(cr, style.bg);
    cairo_fill(cr);
    Text scaled_text(cr, style);
    scaled_text.set(title, true, 1.35);
    scaled_text.draw((width - title_size.w) / 2, card_padding, style.fg);
    double x = card_padding;
    for (const auto& col : columns) {
        double y = card_padding + title_size.h + 10;
        for (const auto index : col.groups) {
            const auto& group = overlay.groups[index];
            const auto& size = sizes[index];
            scaled_text.set(group.name, true);
            scaled_text.draw(x, y, style.accent);
            y += size.heading_height;
            for (const auto& entry : group.entries) {
                rounded(cr, {x, y, size.key_width, size.row_height - 3}, 5);
                source(cr, style.fill);
                cairo_fill(cr);
                const auto key = scaled_text.set(entry.key, true);
                scaled_text.draw(x + (size.key_width - key.w) / 2, y + 1, style.fg);
                scaled_text.set(entry.desc.empty() ? entry.action : entry.desc);
                scaled_text.draw(x + size.key_width + 10, y + 1, style.fg);
                y += size.row_height;
            }
            y += group_gap;
        }
        x += col.width + column_gap;
    }
    cairo_restore(cr);
}

void draw_hud(cairo_t* cr, Text& text, const Style& style, const DebugHudOverlay& overlay,
              const Rect& bounds) {
    const auto& state = overlay.hud;
    std::string buttons;
    for (const auto& button : state.held_buttons) {
        if (!buttons.empty())
            buttons += ", ";
        buttons += button;
    }
    const std::vector<std::string> rows{
        std::format("Mode  {}{}", to_string(state.mode), state.dragging ? " [DRAG]" : ""),
        std::format("Cursor logical  {:.1f}, {:.1f}", state.cursor_logical_x, state.cursor_logical_y),
        std::format("Cursor physical  {:.1f}, {:.1f}", state.cursor_physical_x, state.cursor_physical_y),
        std::format("Monitor  {}  {:.2f}×",
                    state.monitor_name.empty() ? overlay.monitor.name : state.monitor_name,
                    state.monitor_scale),
        "Speed  " + state.speed_profile,
        "Held buttons  " + (buttons.empty() ? std::string("—") : buttons),
        std::string("Magnified  ") + (state.magnified ? "yes" : "no"),
        "Last event  " + state.last_event,
    };
    constexpr double margin = 12, padding = 10;
    const double limit = std::max(1.0, std::min(540.0, bounds.w - 2 * (margin + padding)));
    double width = 0, height = 2 * padding;
    for (const auto& row : rows) {
        const auto size = text.set(row, false, 1.0, limit);
        width = std::max(width, size.w);
        height += size.h + 2;
    }
    const Rect card{std::max(0.0, bounds.w - margin - width - 2 * padding), margin,
                    width + 2 * padding, height};
    rounded(cr, card, 10);
    source(cr, style.bg);
    cairo_fill(cr);
    double y = card.y + padding;
    for (const auto& row : rows) {
        const auto size = text.set(row, false, 1.0, limit);
        text.draw(card.x + padding, y, &row == &rows.front() ? style.accent : style.fg);
        y += size.h + 2;
    }
}

} // namespace

void render_overlays(cairo_t* cr, int width, int height, const OverlayLayers& layers) {
    cairo_save(cr);
    cairo_set_operator(cr, CAIRO_OPERATOR_CLEAR);
    cairo_paint(cr);
    cairo_restore(cr);

    const Rect bounds{0, 0, static_cast<double>(width), static_cast<double>(height)};
    auto draw = [&](const auto* layer, auto draw_layer) {
        if (!layer)
            return;
        const Style style(layer->visual);
        if (style.opacity <= 0)
            return;
        cairo_save(cr);
        if (style.opacity < 1)
            cairo_push_group(cr);
        Text text(cr, style);
        draw_layer(cr, text, style, *layer, bounds);
        if (style.opacity < 1) {
            cairo_pop_group_to_source(cr);
            cairo_paint_with_alpha(cr, style.opacity);
        }
        cairo_restore(cr);
    };
    draw(layers.bisect, draw_bisect);
    draw(layers.detect, draw_detect);
    draw(layers.cheatsheet, draw_cheatsheet);
    draw(layers.debug_hud, draw_hud);
}

} // namespace hyprptr
