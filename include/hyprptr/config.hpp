#pragma once

#include "hyprptr/log.hpp"
#include "hyprptr/types.hpp"

#include <filesystem>
#include <map>
#include <span>

namespace hyprptr {

struct GeneralConfig {
    int toggle_debounce_ms = 250;
    int idle_timeout_sec = 0;
    bool exit_on_physical_mouse = true;
    double physical_mouse_exit_threshold_px = 5.0;
    std::string helper_binary;
    bool auto_spawn_helper = true;
    int waybar_signal = 0;
    bool notify_on_toggle = true;
};

struct MovementConfig {
    double speed_x = 900.0;
    double speed_y = 900.0;
    bool normalize_diagonal = false;
    double acceleration = 1.0;
    int accel_ramp_ms = 0;
    int tick_hz = 120;
};

struct ScrollConfig {
    double speed_x = 400.0;
    double speed_y = 400.0;
    bool natural_scroll = false;
    bool high_res = true;
    double pixels_per_step = 15.0;
};

struct ZoomConfig {
    // Exponential pinch zoom speed in octaves per second (1.0 = 2.0x or 0.5x per second).
    double speed = 1.0;
    bool natural_zoom = false;
    int fingers = 2;
};

struct SpeedProfile {
    double move_multiplier = 1.0;
    double scroll_multiplier = 1.0;
    double zoom_multiplier = 1.0;
};

struct CursorLocateConfig {
    std::string mode = "both";
    double magnify_scale = 3.0;
    int pulse_duration_ms = 600;
    int fade_ms = 120;
};

struct BisectConfig {
    static constexpr int max_grid_cells = 4096;

    int tile_cols = 4;
    int tile_rows = 4;
    int bisect_cols = 2;
    int bisect_rows = 2;
    double min_box_size_px = 8.0;
};

struct DetectConfig {
    double canny_low = 25.0;
    double canny_high = 65.0;
    int dilate_x = 8;
    int dilate_y = 2;
    int min_area = 36;
    int max_area = 80000;
    int min_width = 8;
    int min_height = 8;
    double merge_iou = 0.45;
    int max_targets = 400;
    bool fallback_to_normal = true;
};

struct SubmodesConfig {
    Scope default_scope = Scope::Screen;
    std::string hint_chars = "aoeuidhtnspyfgcrlqjkxbmwvz";
    BisectConfig bisect;
    DetectConfig detect;
};

struct OverlayVisualConfig {
    std::string font_family = "monospace";
    double font_size = 13.0;
    std::string bg_color = "#11111bcc";
    std::string fg_color = "#cdd6f4ff";
    std::string accent_color = "#89b4faff";
    std::string matched_color = "#a6e3a1ff";
    std::string border_color = "#f38ba8ff";
    std::string box_fill_color = "#1e1e2e88";
    double opacity = 0.92;
    double border_width = 2.0;
};

struct DebugConfig {
    LogLevel log_level = LogLevel::Info;
    std::string log_file;
    bool trace_input = false;
    bool hud_enabled = false;
    bool dump_detect_images = false;
    std::string dump_dir = "/tmp/hyprptr-debug";
};

struct BindingsConfig {
    std::vector<BindingEntry> entries;
    std::vector<KeyCombo> passthrough;
    std::vector<KeyCombo> toggle_keys;
};

struct Config {
    GeneralConfig general;
    MovementConfig movement;
    ScrollConfig scroll;
    ZoomConfig zoom;
    std::map<std::string, SpeedProfile> speed_profiles{
        {"fast", {2.5, 2.0, 2.0}}, {"slow", {0.3, 0.4, 0.4}}, {"precision", {0.12, 0.25, 0.25}}
    };
    CursorLocateConfig cursor_locate;
    SubmodesConfig submodes;
    OverlayVisualConfig overlay;
    DebugConfig debug;
    BindingsConfig bindings;
};

struct ConfigDiagnostic {
    enum class Severity { Warning, Error };
    Severity severity;
    std::string message;
};

struct ConfigLoadResult {
    Config config;
    std::vector<ConfigDiagnostic> diagnostics;

    bool valid() const;
};

struct KeyAliasInfo {
    std::string_view alias;
    std::string_view canonical;
};

struct KeysymInfo {
    std::string_view name;
    uint32_t sym;
    std::string_view category;
};

std::optional<KeyCombo> parse_key_combo(std::string_view input);
std::span<const KeyAliasInfo> key_modifiers();
std::span<const KeyAliasInfo> key_aliases();
std::span<const KeysymInfo> all_bindable_keys();
Config default_config();
std::filesystem::path default_config_path();
// With no explicit path, an absent user config falls back to default_config().
ConfigLoadResult load_config(const std::filesystem::path& path = {});
ConfigLoadResult parse_config(std::string_view toml_text);
std::vector<ConfigDiagnostic> validate_config(const Config& config);
std::vector<CheatsheetGroup> build_cheatsheet_groups(const Config& config);

} // namespace hyprptr
