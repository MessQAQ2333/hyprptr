#include "hyprptr/config.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <csignal>
#include <cstdlib>
#include <limits>
#include <system_error>
#include <toml++/toml.hpp>
#include <type_traits>
#include <unordered_map>
#include <xkbcommon/xkbcommon.h>

namespace hyprptr {
namespace {

#include "keysyms_table.inc"

using Severity = ConfigDiagnostic::Severity;
using Diagnostics = std::vector<ConfigDiagnostic>;

enum Category { Movement, Scroll, Buttons, Speed, Submodes, Utility, Forwarding };

constexpr std::array category_names{
    "Movement", "Scroll & Zoom", "Buttons & Drag", "Speed Profiles",
    "Submodes", "Cursor & Utility", "Dispatch & Passthrough"
};

struct ActionInfo {
    ActionKind kind;
    std::string_view name;
    Category category;
    std::string_view description;
};

constexpr ActionInfo actions[]{
    {ActionKind::MoveUp, "move_up", Movement, "Move Up"},
    {ActionKind::MoveDown, "move_down", Movement, "Move Down"},
    {ActionKind::MoveLeft, "move_left", Movement, "Move Left"},
    {ActionKind::MoveRight, "move_right", Movement, "Move Right"},
    {ActionKind::ScrollUp, "scroll_up", Scroll, "Scroll Up"},
    {ActionKind::ScrollDown, "scroll_down", Scroll, "Scroll Down"},
    {ActionKind::ScrollLeft, "scroll_left", Scroll, "Scroll Left"},
    {ActionKind::ScrollRight, "scroll_right", Scroll, "Scroll Right"},
    {ActionKind::ZoomIn, "zoom_in", Scroll, "Pinch Zoom In"},
    {ActionKind::ZoomOut, "zoom_out", Scroll, "Pinch Zoom Out"},
    {ActionKind::MouseButton, "button", Buttons, "Hold to Drag"},
    {ActionKind::SpeedProfile, "speed", Speed, "Hold for Speed Profile"},
    {ActionKind::LocateCursor, "locate_cursor", Utility, "Magnify Cursor"},
    {ActionKind::ModeDetect, "mode_detect", Submodes, "Detect Targets"},
    {ActionKind::ModeDetectWindow, "mode_detect_window", Submodes, "Detect Targets in Window"},
    {ActionKind::ModeBisect, "mode_bisect", Submodes, "Tile and Bisect"},
    {ActionKind::ModeBisectWindow, "mode_bisect_window", Submodes, "Tile and Bisect Window"},
    {ActionKind::Cheatsheet, "cheatsheet", Utility, "Hold for Cheatsheet"},
    {ActionKind::DebugHud, "debug_hud", Utility, "Toggle Debug HUD"},
    {ActionKind::Exit, "exit", Utility, "Exit Pointer Mode"},
    {ActionKind::Dispatch, "dispatch", Forwarding, "Run Hyprland Dispatcher"},
};

const ActionInfo& action_info(ActionKind kind) {
    return actions[static_cast<size_t>(kind)];
}

std::string_view trim(std::string_view input) {
    const auto start = input.find_first_not_of(" \t\r\n");
    if (start == std::string_view::npos)
        return {};
    return input.substr(start, input.find_last_not_of(" \t\r\n") - start + 1);
}

std::string ascii_lower(std::string_view input) {
    std::string lower(input);
    for (auto& ch : lower) {
        if (ch >= 'A' && ch <= 'Z')
            ch += 'a' - 'A';
    }
    return lower;
}

std::optional<Action> parse_action(std::string_view name) {
    if (name.starts_with("click_")) {
        if (auto code = button_name_to_code(name.substr(6)))
            return Action{ActionKind::MouseButton, *code, {}};
    } else if (name.starts_with("button:")) {
        auto number = name.substr(7);
        int base = 10;
        if (number.starts_with("0x") || number.starts_with("0X")) {
            number.remove_prefix(2);
            base = 16;
        }
        uint32_t code{};
        const auto [end, error] = std::from_chars(number.data(), number.data() + number.size(), code, base);
        if (error == std::errc{} && end == number.data() + number.size() && code > 0 && code <= KEY_MAX)
            return Action{ActionKind::MouseButton, code, {}};
    } else if (name.starts_with("speed:") && name.size() > 6) {
        return Action{ActionKind::SpeedProfile, 0, std::string(name.substr(6))};
    } else {
        for (const auto& action : actions) {
            if (action.name == name && action.kind != ActionKind::Dispatch &&
                action.kind != ActionKind::MouseButton && action.kind != ActionKind::SpeedProfile)
                return Action{action.kind, 0, {}};
        }
    }
    return std::nullopt;
}

BindingEntry make_entry(KeyCombo key, Action action) {
    const auto& info = action_info(action.kind);
    std::string description(info.description);
    if (action.kind == ActionKind::MouseButton)
        description = "Press to Click, Hold to Drag";
    if (action.kind == ActionKind::SpeedProfile || action.kind == ActionKind::Dispatch)
        description += " (" + action.param + ")";
    return {std::move(key), std::move(action), category_names[info.category], std::move(description)};
}

struct Section {
    const toml::table* values;
    std::string path;
    Diagnostics& diagnostics;

    void error(std::string message) const {
        diagnostics.push_back({Severity::Error, std::move(message)});
    }

    Section section(std::string_view name) const {
        const auto* node = values ? values->get(name) : nullptr;
        auto child_path = path.empty() ? std::string(name) : path + "." + std::string(name);
        if (node && !node->is_table())
            error(child_path + " must be a table");
        return {node ? node->as_table() : nullptr, std::move(child_path), diagnostics};
    }

    template<typename T>
    void read(std::string_view name, T& dest) const {
        const auto* node = values ? values->get(name) : nullptr;
        if (!node)
            return;
        if constexpr (std::is_same_v<T, int>) {
            if (const auto v = node->value_exact<int64_t>(); v &&
                *v >= std::numeric_limits<int>::min() && *v <= std::numeric_limits<int>::max()) {
                dest = static_cast<int>(*v);
                return;
            }
        } else {
            auto value = node->value_exact<T>();
            if constexpr (std::is_same_v<T, double>) {
                if (const auto integer = node->value_exact<int64_t>())
                    value = static_cast<double>(*integer);
            }
            if (value) {
                dest = std::move(*value);
                return;
            }
        }
        error(path + "." + std::string(name) + " has an invalid type or value");
    }
};

template<typename Callback>
void read_keys(const toml::node& node, const Section& section, std::string_view name,
               bool allow_single, Callback add_key) {
    const auto field = section.path + "." + std::string(name);
    auto read_key = [&](const toml::node& item) {
        if (auto value = item.value_exact<std::string>()) {
            if (auto key = parse_key_combo(*value)) {
                add_key(std::move(*key));
                return;
            }
            section.error(field + " has an invalid key combo '" + *value + "'");
        } else {
            section.error(field + " expects key combo strings");
        }
    };
    if (const auto* array = node.as_array()) {
        for (const auto& item : *array)
            read_key(item);
    } else if (allow_single) {
        read_key(node);
    } else {
        section.error(field + " must be an array of key combos");
    }
}

void read_bindings(const Section& section, BindingsConfig& bindings) {
    if (!section.values)
        return;
    bindings = {};
    for (const auto& [key, node] : *section.values) {
        const auto name = key.str();
        if (name == "dispatch")
            continue;
        if (name == "passthrough" || name == "toggle_keys") {
            auto& target = name == "passthrough" ? bindings.passthrough : bindings.toggle_keys;
            read_keys(node, section, name, false, [&](KeyCombo combo) {
                target.push_back(std::move(combo));
            });
        } else if (auto action = parse_action(name)) {
            read_keys(node, section, name, true, [&](KeyCombo combo) {
                bindings.entries.push_back(make_entry(std::move(combo), *action));
            });
        } else {
            section.error("bindings has an unknown action '" + std::string(name) + "'");
        }
    }
    if (const auto dispatch = section.section("dispatch"); dispatch.values) {
        for (const auto& [name, node] : *dispatch.values) {
            auto combo = parse_key_combo(name.str());
            auto args = node.value_exact<std::string>();
            if (!combo || !args || trim(*args).empty() || args->find('\0') != std::string::npos) {
                dispatch.error("bindings.dispatch has an invalid mapping for '" + std::string(name.str()) + "'");
                continue;
            }
            bindings.entries.push_back(make_entry(std::move(*combo),
                {ActionKind::Dispatch, 0, std::move(*args)}));
        }
    }
}

ConfigLoadResult read_config(const toml::table& document) {
    ConfigLoadResult result{default_config(), {}};
    auto& cfg = result.config;
    const Section root{&document, {}, result.diagnostics};

#define READ(section, config, member) section.read(#member, config.member)
    const auto general = root.section("general");
    READ(general, cfg.general, toggle_debounce_ms);
    READ(general, cfg.general, idle_timeout_sec);
    READ(general, cfg.general, exit_on_physical_mouse);
    READ(general, cfg.general, physical_mouse_exit_threshold_px);
    READ(general, cfg.general, helper_binary);
    READ(general, cfg.general, auto_spawn_helper);
    READ(general, cfg.general, waybar_signal);
    READ(general, cfg.general, notify_on_toggle);

    const auto movement = root.section("movement");
    READ(movement, cfg.movement, speed_x);
    READ(movement, cfg.movement, speed_y);
    READ(movement, cfg.movement, normalize_diagonal);
    READ(movement, cfg.movement, acceleration);
    READ(movement, cfg.movement, accel_ramp_ms);
    READ(movement, cfg.movement, tick_hz);

    const auto scroll = root.section("scroll");
    READ(scroll, cfg.scroll, speed_x);
    READ(scroll, cfg.scroll, speed_y);
    READ(scroll, cfg.scroll, natural_scroll);
    READ(scroll, cfg.scroll, high_res);
    READ(scroll, cfg.scroll, pixels_per_step);

    const auto zoom = root.section("zoom");
    READ(zoom, cfg.zoom, speed);
    READ(zoom, cfg.zoom, natural_zoom);
    READ(zoom, cfg.zoom, fingers);

    if (const auto profiles = root.section("speed_profiles"); profiles.values) {
        for (const auto& [name, node] : *profiles.values) {
            const auto profile = profiles.section(name.str());
            if (!node.is_table())
                continue;
            auto& values = cfg.speed_profiles[std::string(name.str())];
            READ(profile, values, move_multiplier);
            READ(profile, values, scroll_multiplier);
            READ(profile, values, zoom_multiplier);
        }
    }

    const auto cursor = root.section("cursor_locate");
    READ(cursor, cfg.cursor_locate, mode);
    READ(cursor, cfg.cursor_locate, magnify_scale);
    READ(cursor, cfg.cursor_locate, pulse_duration_ms);
    READ(cursor, cfg.cursor_locate, fade_ms);

    const auto submodes = root.section("submodes");
    std::string scope(to_string(cfg.submodes.default_scope));
    submodes.read("default_scope", scope);
    if (const auto parsed = scope_from_string(scope))
        cfg.submodes.default_scope = *parsed;
    else
        submodes.error("submodes.default_scope must be screen or window");
    READ(submodes, cfg.submodes, hint_chars);

    const auto bisect = submodes.section("bisect");
    READ(bisect, cfg.submodes.bisect, tile_cols);
    READ(bisect, cfg.submodes.bisect, tile_rows);
    READ(bisect, cfg.submodes.bisect, bisect_cols);
    READ(bisect, cfg.submodes.bisect, bisect_rows);
    READ(bisect, cfg.submodes.bisect, min_box_size_px);

    const auto detect = submodes.section("detect");
    READ(detect, cfg.submodes.detect, canny_low);
    READ(detect, cfg.submodes.detect, canny_high);
    READ(detect, cfg.submodes.detect, dilate_x);
    READ(detect, cfg.submodes.detect, dilate_y);
    READ(detect, cfg.submodes.detect, min_area);
    READ(detect, cfg.submodes.detect, max_area);
    READ(detect, cfg.submodes.detect, min_width);
    READ(detect, cfg.submodes.detect, min_height);
    READ(detect, cfg.submodes.detect, merge_iou);
    READ(detect, cfg.submodes.detect, max_targets);
    READ(detect, cfg.submodes.detect, fallback_to_normal);

    const auto overlay = root.section("overlay");
    READ(overlay, cfg.overlay, font_family);
    READ(overlay, cfg.overlay, font_size);
    READ(overlay, cfg.overlay, bg_color);
    READ(overlay, cfg.overlay, fg_color);
    READ(overlay, cfg.overlay, accent_color);
    READ(overlay, cfg.overlay, matched_color);
    READ(overlay, cfg.overlay, border_color);
    READ(overlay, cfg.overlay, box_fill_color);
    READ(overlay, cfg.overlay, opacity);
    READ(overlay, cfg.overlay, border_width);

    const auto debug = root.section("debug");
    std::string level(to_string(cfg.debug.log_level));
    debug.read("log_level", level);
    if (const auto parsed = log_level_from_string(ascii_lower(level)))
        cfg.debug.log_level = *parsed;
    else
        debug.error("debug.log_level must be trace, debug, info, warn, or error");
    READ(debug, cfg.debug, log_file);
    READ(debug, cfg.debug, trace_input);
    READ(debug, cfg.debug, hud_enabled);
    READ(debug, cfg.debug, dump_detect_images);
    READ(debug, cfg.debug, dump_dir);
#undef READ

    read_bindings(root.section("bindings"), cfg.bindings);
    auto diagnostics = validate_config(cfg);
    result.diagnostics.append_range(std::move(diagnostics));
    return result;
}

constexpr KeyAliasInfo modifier_list[]{
    {"shift", "Shift"}, {"ctrl", "Ctrl"}, {"control", "Ctrl"},
    {"alt", "Alt"}, {"mod1", "Alt"}, {"super", "Super"}, {"meta", "Super"}, {"mod4", "Super"},
};

constexpr KeyAliasInfo alias_list[]{
    {"enter", "Return"}, {"return", "Return"}, {"esc", "Escape"}, {"bs", "BackSpace"},
    {"del", "Delete"}, {"ins", "Insert"}, {"pgup", "Prior"}, {"pageup", "Prior"},
    {"pgdn", "Next"}, {"pagedown", "Next"}, {"prtsc", "Print"}, {"prtscr", "Print"},
    {"printscreen", "Print"}, {"sysrq", "Print"}, {"space", "space"},
    {"shift", "Shift_L"}, {"ctrl", "Control_L"}, {"control", "Control_L"},
    {"alt", "Alt_L"}, {"mod1", "Alt_L"}, {"super", "Super_L"}, {"mod4", "Super_L"},
    {"meta", "Meta_L"},
    {",", "comma"}, {".", "period"}, {"/", "slash"}, {";", "semicolon"},
    {"-", "minus"}, {"=", "equal"}, {"'", "apostrophe"}, {"[", "bracketleft"},
    {"]", "bracketright"}, {"\\", "backslash"}, {"`", "grave"},
};

} // namespace

std::span<const KeyAliasInfo> key_modifiers() { return modifier_list; }
std::span<const KeyAliasInfo> key_aliases() { return alias_list; }
std::span<const KeysymInfo> all_bindable_keys() { return generated_keysyms; }

std::string Action::to_string() const {
    const auto name = action_info(kind).name;
    if (kind == ActionKind::MouseButton) {
        const auto button = button_code_to_name(button_code);
        return button.empty() ? "button:" + std::to_string(button_code) : "click_" + std::string(button);
    }
    if (kind == ActionKind::SpeedProfile)
        return "speed:" + param;
    if (kind == ActionKind::Dispatch)
        return "dispatch " + param;
    return std::string(name);
}

std::optional<KeyCombo> parse_key_combo(std::string_view input) {
    const auto raw = trim(input);
    auto key = raw;
    ModMask mods = ModMask::None;
    for (auto split = key.find('+'); split != std::string_view::npos; split = key.find('+')) {
        const auto mod = ascii_lower(trim(key.substr(0, split)));
        if (mod == "shift")
            mods = mods | ModMask::Shift;
        else if (mod == "ctrl" || mod == "control")
            mods = mods | ModMask::Ctrl;
        else if (mod == "alt" || mod == "mod1")
            mods = mods | ModMask::Alt;
        else if (mod == "super" || mod == "meta" || mod == "mod4")
            mods = mods | ModMask::Super;
        else
            return std::nullopt;
        key.remove_prefix(split + 1);
    }
    key = trim(key);
    if (key.empty() || key.find('\0') != std::string_view::npos)
        return std::nullopt;

    std::string name(key);
    const auto lower = ascii_lower(key);
    for (const auto& [alias, canonical] : alias_list) {
        if (lower == alias) {
            name = canonical;
            break;
        }
    }
    auto sym = xkb_keysym_from_name(name.c_str(), XKB_KEYSYM_NO_FLAGS);
    if (sym == XKB_KEY_NoSymbol)
        sym = xkb_keysym_from_name(name.c_str(), XKB_KEYSYM_CASE_INSENSITIVE);
    if (sym == XKB_KEY_NoSymbol)
        return std::nullopt;
    if (sym >= XKB_KEY_A && sym <= XKB_KEY_Z)
        sym = xkb_keysym_to_lower(sym);
    return KeyCombo{mods, sym, std::string(raw)};
}

Config default_config() {
    Config config;
    // Keep these defaults in sync with config/default.toml.
    constexpr std::pair<std::string_view, std::string_view> bindings[]{
        {"move_up", "c"}, {"move_up", "Up"}, {"move_down", "t"}, {"move_down", "Down"},
        {"move_left", "h"}, {"move_left", "Left"}, {"move_right", "n"}, {"move_right", "Right"},
        {"scroll_up", "u"}, {"scroll_down", "e"}, {"scroll_left", "o"}, {"scroll_right", "i"},
        {"zoom_in", "equal"}, {"zoom_in", "plus"}, {"zoom_in", "KP_Add"},
        {"zoom_out", "minus"}, {"zoom_out", "KP_Subtract"},
        {"click_left", "a"}, {"click_right", "s"}, {"click_middle", "m"}, {"click_side", "b"},
        {"click_extra", "w"}, {"click_back", "x"}, {"button:0x115", "v"},
        {"speed:fast", "f"}, {"speed:slow", "d"}, {"speed:precision", "p"},
        {"locate_cursor", "l"}, {"mode_detect", "r"}, {"mode_detect_window", "shift+r"},
        {"mode_bisect", "g"}, {"mode_bisect_window", "shift+g"},
        {"cheatsheet", "Tab"}, {"debug_hud", "F12"}, {"exit", "Escape"},
    };
    for (const auto& [action, key] : bindings)
        config.bindings.entries.push_back(make_entry(*parse_key_combo(key), *parse_action(action)));
    config.bindings.passthrough.push_back(*parse_key_combo("super+Tab"));
    config.bindings.passthrough.push_back(*parse_key_combo("Print"));
    config.bindings.passthrough.push_back(*parse_key_combo("super+Print"));
    config.bindings.entries.push_back(make_entry(*parse_key_combo("super+1"),
        {ActionKind::Dispatch, 0, "workspace 1"}));
    return config;
}

std::filesystem::path default_config_path() {
    if (const char* xdg = std::getenv("XDG_CONFIG_HOME"); xdg && *xdg)
        return std::filesystem::path(xdg) / "hypr/hyprptr/config.toml";
    if (const char* home = std::getenv("HOME"); home && *home)
        return std::filesystem::path(home) / ".config/hypr/hyprptr/config.toml";
    return {};
}

ConfigLoadResult load_config(const std::filesystem::path& path) {
    const auto resolved = path.empty() ? default_config_path() : path;
    if (path.empty()) {
        std::error_code error;
        if (resolved.empty() || (!std::filesystem::exists(resolved, error) && !error))
            return {default_config(), {}};
    }
    try {
        return read_config(toml::parse_file(resolved.string()));
    } catch (const toml::parse_error& error) {
        return {Config{}, {{Severity::Error, resolved.string() + ":" +
            std::to_string(error.source().begin.line) + ": " + std::string(error.description())}}};
    }
}

ConfigLoadResult parse_config(std::string_view toml_text) {
    try {
        return read_config(toml::parse(toml_text));
    } catch (const toml::parse_error& error) {
        return {Config{}, {{Severity::Error, "line " + std::to_string(error.source().begin.line) +
            ": " + std::string(error.description())}}};
    }
}

bool ConfigLoadResult::valid() const {
    return std::ranges::none_of(diagnostics, [](const auto& diagnostic) {
        return diagnostic.severity == Severity::Error;
    });
}

std::vector<ConfigDiagnostic> validate_config(const Config& cfg) {
    Diagnostics result;
    auto require = [&](bool ok, std::string message) {
        if (!ok)
            result.push_back({Severity::Error, std::move(message)});
    };
    auto positive = [](double n) { return std::isfinite(n) && n > 0; };
    auto nonnegative = [](double n) { return std::isfinite(n) && n >= 0; };
    auto unit_interval = [](double n) { return n >= 0 && n <= 1; };
    auto grid_size = [](int cols, int rows) {
        return cols >= 2 && rows >= 2 && static_cast<int64_t>(cols) * rows <= BisectConfig::max_grid_cells;
    };

    require(cfg.general.toggle_debounce_ms >= 0, "general.toggle_debounce_ms must be nonnegative");
    require(cfg.general.idle_timeout_sec >= 0, "general.idle_timeout_sec must be nonnegative");
    require(nonnegative(cfg.general.physical_mouse_exit_threshold_px),
        "general.physical_mouse_exit_threshold_px must be finite and nonnegative");
    require(cfg.general.waybar_signal >= 0 && cfg.general.waybar_signal <= SIGRTMAX - SIGRTMIN,
        "general.waybar_signal must be a valid real-time signal offset");
    require(positive(cfg.movement.speed_x) && positive(cfg.movement.speed_y),
        "movement speeds must be finite and positive");
    require(std::isfinite(cfg.movement.acceleration) && cfg.movement.acceleration >= 1,
        "movement.acceleration must be finite and at least 1");
    require(cfg.movement.accel_ramp_ms >= 0, "movement.accel_ramp_ms must be nonnegative");
    require(cfg.movement.tick_hz >= 15 && cfg.movement.tick_hz <= 500,
        "movement.tick_hz must be between 15 and 500");
    require(positive(cfg.scroll.speed_x) && positive(cfg.scroll.speed_y),
        "scroll speeds must be finite and positive");
    require(positive(cfg.scroll.pixels_per_step), "scroll.pixels_per_step must be finite and positive");
    require(positive(cfg.zoom.speed), "zoom.speed must be finite and positive");
    require(cfg.zoom.fingers >= 2 && cfg.zoom.fingers <= 5, "zoom.fingers must be between 2 and 5");
    for (const auto& [name, profile] : cfg.speed_profiles) {
        require(!trim(name).empty() && positive(profile.move_multiplier) &&
                    positive(profile.scroll_multiplier) && positive(profile.zoom_multiplier),
            "speed profile '" + name + "' needs a name and finite, positive multipliers");
    }
    const auto& cursor = cfg.cursor_locate;
    require(cursor.mode == "hold" || cursor.mode == "pulse" || cursor.mode == "both",
        "cursor_locate.mode must be hold, pulse, or both");
    require(cursor.magnify_scale >= 1 && cursor.magnify_scale <= 10,
        "cursor_locate.magnify_scale must be between 1 and 10");
    require(cursor.pulse_duration_ms >= 0 && cursor.fade_ms >= 0,
        "cursor locate durations must be nonnegative");

    std::array<bool, 26> used{};
    const auto& chars = cfg.submodes.hint_chars;
    const bool valid_chars = std::ranges::all_of(chars, [&](char ch) {
        if (ch < 'a' || ch > 'z' || used[ch - 'a'])
            return false;
        used[ch - 'a'] = true;
        return true;
    });
    require(chars.size() >= 4 && valid_chars,
        "submodes.hint_chars needs at least four unique lowercase ASCII letters");
    const auto& bisect = cfg.submodes.bisect;
    const auto grid_limits = " grid must have at least two rows and columns and at most " +
        std::to_string(BisectConfig::max_grid_cells) + " cells";
    require(grid_size(bisect.tile_cols, bisect.tile_rows),
        "tile" + grid_limits);
    require(grid_size(bisect.bisect_cols, bisect.bisect_rows),
        "bisect" + grid_limits);
    require(positive(bisect.min_box_size_px), "submodes.bisect.min_box_size_px must be finite and positive");
    const auto& detect = cfg.submodes.detect;
    require(nonnegative(detect.canny_low) && std::isfinite(detect.canny_high) && detect.canny_high >= detect.canny_low,
        "detect Canny thresholds must be finite, nonnegative, and ordered");
    require(detect.dilate_x > 0 && detect.dilate_y > 0, "detect dilation sizes must be positive");
    require(detect.min_area >= 0 && detect.max_area > 0 && detect.max_area >= detect.min_area,
        "detect area limits must be nonnegative and ordered with a positive maximum");
    require(detect.min_width > 0 && detect.min_height > 0 && detect.max_targets > 0,
        "detect minimum dimensions and max_targets must be positive");
    require(unit_interval(detect.merge_iou), "submodes.detect.merge_iou must be between 0 and 1");

    require(positive(cfg.overlay.font_size), "overlay.font_size must be finite and positive");
    require(nonnegative(cfg.overlay.border_width), "overlay.border_width must be finite and nonnegative");
    require(unit_interval(cfg.overlay.opacity), "overlay.opacity must be between 0 and 1");

    std::unordered_map<KeyCombo, std::string, KeyComboHash> seen;
    auto register_key = [&](const KeyCombo& key, const std::string& action) {
        const auto [it, inserted] = seen.try_emplace(key, action);
        if (!inserted)
            result.push_back({Severity::Warning, "key combo '" + key.raw + "' is shared by " +
                it->second + " and " + action});
    };
    for (const auto& entry : cfg.bindings.entries) {
        if (entry.action.kind == ActionKind::SpeedProfile)
            require(cfg.speed_profiles.contains(entry.action.param),
                "unknown speed profile '" + entry.action.param + "' for key '" + entry.key.raw + "'");
        register_key(entry.key, entry.action.to_string());
    }
    for (const auto& key : cfg.bindings.passthrough)
        register_key(key, "passthrough");
    for (const auto& key : cfg.bindings.toggle_keys)
        register_key(key, "toggle_keys");

    return result;
}

std::vector<CheatsheetGroup> build_cheatsheet_groups(const Config& config) {
    std::vector<CheatsheetGroup> groups;
    for (auto name : category_names)
        groups.push_back({name, {}});
    for (const auto& entry : config.bindings.entries) {
        const auto category = action_info(entry.action.kind).category;
        groups[category].entries.push_back({entry.key.raw, entry.action.to_string(), entry.description});
    }
    for (const auto& key : config.bindings.passthrough)
        groups[Forwarding].entries.push_back({key.raw, "passthrough", "Pass Through to Hyprland and Clients"});
    for (const auto& key : config.bindings.toggle_keys)
        groups[Utility].entries.push_back({key.raw, "toggle", "Toggle Pointer Mode"});
    std::erase_if(groups, [](const auto& group) { return group.entries.empty(); });
    return groups;
}

} // namespace hyprptr
