#pragma once

#include <algorithm>
#include <cstdint>
#include <functional>
#include <linux/input-event-codes.h>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace hyprptr {

struct Point {
    double x = 0.0;
    double y = 0.0;
};

struct Rect {
    double x = 0.0;
    double y = 0.0;
    double w = 0.0;
    double h = 0.0;

    Point center() const { return {x + w / 2, y + h / 2}; }
    bool empty() const { return w <= 0 || h <= 0; }
    bool contains(Point p) const {
        return !empty() && p.x >= x && p.x < x + w && p.y >= y && p.y < y + h;
    }
    Rect clamped_to(const Rect &bounds) const {
        const double right = bounds.x + std::max(0.0, bounds.w);
        const double bottom = bounds.y + std::max(0.0, bounds.h);
        const double left = std::clamp(x, bounds.x, right);
        const double top = std::clamp(y, bounds.y, bottom);
        return {left, top, std::clamp(x + w, left, right) - left,
                std::clamp(y + h, top, bottom) - top};
    }
};

struct MonitorInfo {
    std::string name;
    double x = 0.0;
    double y = 0.0;
    double w = 1920.0;
    double h = 1080.0;
    float scale = 1.0f;
    int transform = 0;
};

enum class Mode { Inactive, Normal, Detect, Bisect };
constexpr std::string_view to_string(Mode mode) {
    switch (mode) {
    case Mode::Inactive:
        return "inactive";
    case Mode::Normal:
        return "normal";
    case Mode::Detect:
        return "detect";
    case Mode::Bisect:
        return "bisect";
    }
    return "inactive";
}
constexpr std::optional<Mode> mode_from_string(std::string_view name) {
    for (auto mode :
         {Mode::Inactive, Mode::Normal, Mode::Detect, Mode::Bisect}) {
        if (to_string(mode) == name)
            return mode;
    }
    return std::nullopt;
}

enum class Scope { Screen, Window };
constexpr std::string_view to_string(Scope scope) {
    return scope == Scope::Window ? "window" : "screen";
}
constexpr std::optional<Scope> scope_from_string(std::string_view name) {
    if (name == "screen")
        return Scope::Screen;
    if (name == "window")
        return Scope::Window;
    return std::nullopt;
}

enum class ModMask : uint32_t {
    None = 0,
    Shift = 1u << 0,
    Ctrl = 1u << 1,
    Alt = 1u << 2,
    Super = 1u << 3
};
constexpr ModMask operator|(ModMask lhs, ModMask rhs) {
    return static_cast<ModMask>(static_cast<uint32_t>(lhs) |
                                static_cast<uint32_t>(rhs));
}
constexpr ModMask operator&(ModMask lhs, ModMask rhs) {
    return static_cast<ModMask>(static_cast<uint32_t>(lhs) &
                                static_cast<uint32_t>(rhs));
}
constexpr ModMask operator~(ModMask mask) {
    return static_cast<ModMask>(~static_cast<uint32_t>(mask));
}
constexpr bool has_mod(ModMask mask, ModMask mod) {
    return (mask & mod) == mod;
}

struct KeyCombo {
    ModMask mods = ModMask::None;
    uint32_t keysym = 0;
    std::string raw;

    bool operator==(const KeyCombo &other) const {
        return mods == other.mods && keysym == other.keysym;
    }
};

struct KeyComboHash {
    size_t operator()(const KeyCombo &key) const noexcept {
        return std::hash<uint64_t>{}((uint64_t{key.keysym} << 4) |
                                     static_cast<uint32_t>(key.mods));
    }
};

enum class ActionKind {
    MoveUp,
    MoveDown,
    MoveLeft,
    MoveRight,
    ScrollUp,
    ScrollDown,
    ScrollLeft,
    ScrollRight,
    ZoomIn,
    ZoomOut,
    MouseButton,
    SpeedProfile,
    LocateCursor,
    ModeDetect,
    ModeDetectWindow,
    ModeBisect,
    ModeBisectWindow,
    Cheatsheet,
    DebugHud,
    Exit,
    Dispatch
};

// BTN_* are provided by the Linux evdev header, which compositor callers also
// use.
constexpr std::string_view button_code_to_name(uint32_t code) {
    switch (code) {
    case BTN_LEFT:
        return "left";
    case BTN_RIGHT:
        return "right";
    case BTN_MIDDLE:
        return "middle";
    case BTN_SIDE:
        return "side";
    case BTN_EXTRA:
        return "extra";
    case BTN_FORWARD:
        return "forward";
    case BTN_BACK:
        return "back";
    default:
        return {};
    }
}
constexpr std::optional<uint32_t> button_name_to_code(std::string_view name) {
    for (uint32_t code = BTN_LEFT; code <= BTN_BACK; ++code) {
        if (button_code_to_name(code) == name)
            return code;
    }
    return std::nullopt;
}

struct Action {
    ActionKind kind = ActionKind::Exit;
    uint32_t button_code = 0;
    std::string param;

    std::string to_string() const;
};

struct BindingEntry {
    KeyCombo key;
    Action action;
    std::string category;
    std::string description;
};

struct HintTarget {
    std::string label;
    double cx = 0.0;
    double cy = 0.0;
    double x = 0.0;
    double y = 0.0;
    double w = 0.0;
    double h = 0.0;
};

struct BisectCell {
    std::string label;
    Rect rect;
};

struct CheatsheetEntry {
    std::string key;
    std::string action;
    std::string desc;
};

struct CheatsheetGroup {
    std::string name;
    std::vector<CheatsheetEntry> entries;
};

struct StatusSnapshot {
    bool active = false;
    Mode mode = Mode::Inactive;
    bool dragging = false;
    std::vector<std::string> held_buttons;
    std::string speed_profile = "normal";
    bool magnified = false;
    bool cheatsheet = false;
    bool debug_hud = false;
    double cursor_x = 0.0;
    double cursor_y = 0.0;

    std::string_view waybar_text() const {
        if (!active)
            return " KBD";
        if (dragging)
            return " PTR [DRAG]";
        if (mode == Mode::Detect)
            return " PTR [DETECT]";
        if (mode == Mode::Bisect)
            return " PTR [BISECT]";
        return " PTR";
    }

    std::string_view waybar_alt() const {
        if (!active)
            return "inactive";
        return dragging ? "dragging" : to_string(mode);
    }

    std::vector<std::string> waybar_class() const {
        if (!active)
            return {"inactive"};
        std::vector<std::string> classes{"active",
                                         std::string(to_string(mode))};
        if (dragging)
            classes.emplace_back("dragging");
        if (magnified)
            classes.emplace_back("magnified");
        return classes;
    }

    std::string waybar_tooltip() const {
        if (!active)
            return "hyprptr: inactive";
        std::string tooltip = "hyprptr: ";
        tooltip += to_string(mode);
        tooltip += " (speed: " + speed_profile + ")";
        if (dragging) {
            tooltip += "\nDragging";
            for (const auto &button : held_buttons)
                tooltip += " " + button;
        }
        if (magnified)
            tooltip += "\nCursor magnified";
        return tooltip;
    }
};

struct DebugHudState {
    double cursor_logical_x = 0.0, cursor_logical_y = 0.0;
    double cursor_physical_x = 0.0, cursor_physical_y = 0.0;
    std::string monitor_name;
    float monitor_scale = 1.0f;
    Mode mode = Mode::Inactive;
    std::string speed_profile = "normal";
    std::vector<std::string> held_buttons;
    bool dragging = false;
    bool magnified = false;
    std::string last_event;
};

} // namespace hyprptr
