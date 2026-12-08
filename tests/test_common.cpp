#include "hyprptr/bisect.hpp"
#include "hyprptr/hints.hpp"
#include "hyprptr/movement.hpp"
#include "hyprptr/protocol.hpp"

#include <array>
#include <cerrno>
#include <cmath>
#include <cstdlib>
#include <fcntl.h>
#include <fstream>
#include <iostream>
#include <iterator>
#include <source_location>
#include <stdexcept>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/un.h>
#include <thread>
#include <unordered_set>
#include <unistd.h>
#include <utility>
#include <xkbcommon/xkbcommon.h>

namespace {
using namespace hyprptr;
using nlohmann::json;
using namespace std::chrono_literals;

void check(bool ok, std::string_view expression,
           const std::source_location loc = std::source_location::current()) {
    if (!ok)
        throw std::runtime_error(std::string(loc.file_name()) + ":" + std::to_string(loc.line()) +
            ": " + std::string(expression));
}

#define CHECK(...) check(static_cast<bool>((__VA_ARGS__)), #__VA_ARGS__)

bool near(double got, double expected) {
    return std::abs(got - expected) < 1e-9;
}

struct TempDir {
    TempDir() {
        auto name = (std::filesystem::temp_directory_path() / "hyprptr-XXXXXX").string();
        CHECK(mkdtemp(name.data()) != nullptr);
        path = name;
    }
    ~TempDir() {
        std::error_code error;
        std::filesystem::remove_all(path, error);
    }
    std::filesystem::path path;
};

struct EnvVar {
    explicit EnvVar(const char* key) : name(key) {
        if (auto value = std::getenv(name))
            prior = value;
    }
    ~EnvVar() {
        if (prior)
            setenv(name, prior->c_str(), 1);
        else
            unsetenv(name);
    }
    void set(const std::filesystem::path& value) const { CHECK(setenv(name, value.c_str(), 1) == 0); }
    void clear() const { CHECK(unsetenv(name) == 0); }
    const char* name;
    std::optional<std::string> prior;
};

struct Fd {
    explicit Fd(int acquired) : value(acquired) { CHECK(value >= 0); }
    Fd(const Fd&) = delete;
    Fd& operator=(const Fd&) = delete;
    ~Fd() { close(value); }
    int value;
};

void test_types() {
    const Rect box{-5, -4, 10, 6};
    CHECK(box.center().x == 0 && box.center().y == -1);
    CHECK(box.contains({-5, -4}));
    CHECK(!box.contains({5, 2}));
    CHECK(Rect{}.empty());
    const Rect intersection = box.clamped_to({-2, -3, 10, 2});
    CHECK(intersection.x == -2 && intersection.y == -3 && intersection.w == 7 && intersection.h == 2);
    CHECK(box.clamped_to({20, 20, 1, 1}).empty());
    for (const auto mode : {Mode::Normal, Mode::Detect, Mode::Bisect, Mode::Inactive})
        CHECK(mode_from_string(to_string(mode)) == mode);
    CHECK(!mode_from_string("unknown"));
    CHECK(scope_from_string(to_string(Scope::Window)) == Scope::Window);
    CHECK(scope_from_string(to_string(Scope::Screen)) == Scope::Screen);
    CHECK(!scope_from_string("desktop"));
    const auto mods = ModMask::Ctrl | ModMask::Shift;
    CHECK(has_mod(mods, ModMask::Ctrl));
    CHECK(!has_mod(mods, ModMask::Super));
    CHECK((mods & ~ModMask::Shift) == ModMask::Ctrl);
    const std::unordered_set<KeyCombo, KeyComboHash> keys{{mods, XKB_KEY_c, "Ctrl+Shift+c"}};
    CHECK(keys.contains({mods, XKB_KEY_c, "shift+ctrl+C"}));
    CHECK(!keys.contains({ModMask::Shift, XKB_KEY_c, "shift+c"}));
    for (uint32_t code = 0x110; code <= 0x116; ++code)
        CHECK(button_name_to_code(button_code_to_name(code)) == code);
    CHECK(!button_name_to_code("unknown"));
    CHECK(button_code_to_name(0x117).empty());
    CHECK(Action{ActionKind::MouseButton, BTN_RIGHT, {}}.to_string() == "click_right");
    CHECK(Action{ActionKind::MouseButton, 0x117, {}}.to_string() == "button:279");
    CHECK(Action{ActionKind::Dispatch, 0, "workspace 1"}.to_string() == "dispatch workspace 1");
}

void test_logger() {
    TempDir temp;
    const auto path = temp.path / "test.log";
    auto& logger = Logger::instance();
    for (auto level : {LogLevel::Trace, LogLevel::Debug, LogLevel::Info, LogLevel::Warn, LogLevel::Error})
        CHECK(log_level_from_string(to_string(level)) == level);
    CHECK(!log_level_from_string("notice"));
    logger.configure(LogLevel::Warn, path.string());
    log_trace("log-test", "filtered");
    log_debug("log-test", "filtered");
    log_info("log-test", "filtered");
    log_warn("log-test", "written");
    CHECK(logger.last_line().ends_with("[warn] [log-test] written"));
    {
        std::jthread writer([] {
            for (int i = 0; i < 150; ++i)
                log_error("log-test", "worker");
        });
        for (int i = 0; i < 150; ++i)
            log_warn("log-test", "main");
    }
    CHECK(logger.recent_lines().size() == 256);
    CHECK(logger.recent_lines(0).empty());
    CHECK(logger.recent_lines(1).front() == logger.last_line());
    std::ifstream file(path);
    const std::string written{std::istreambuf_iterator<char>(file), {}};
    CHECK(std::ranges::count(written, '\n') == 301);
    CHECK(written.find("filtered") == std::string::npos);
    logger.configure(LogLevel::Info, {});
}

void test_config() {
    CHECK(parse_key_combo("Shift+C") == parse_key_combo("shift+c"));
    const auto chord = parse_key_combo(" CoNtRoL + mod1 + Meta + Shift + C ");
    CHECK(chord && chord->keysym == XKB_KEY_c);
    CHECK(chord->mods == (ModMask::Ctrl | ModMask::Alt | ModMask::Super | ModMask::Shift));
    constexpr std::pair<std::string_view, xkb_keysym_t> aliases[]{
        {"enter", XKB_KEY_Return}, {"return", XKB_KEY_Return}, {"esc", XKB_KEY_Escape},
        {"backspace", XKB_KEY_BackSpace}, {"bs", XKB_KEY_BackSpace}, {"space", XKB_KEY_space},
        {"tab", XKB_KEY_Tab}, {"left", XKB_KEY_Left}, {",", XKB_KEY_comma}, {";", XKB_KEY_semicolon},
        {"period", XKB_KEY_period}, {"slash", XKB_KEY_slash}, {"minus", XKB_KEY_minus},
        {"equal", XKB_KEY_equal}, {"Shift", XKB_KEY_Shift_L}, {"Control_R", XKB_KEY_Control_R}
    };
    for (const auto& [name, sym] : aliases) {
        const auto key = parse_key_combo(name);
        CHECK(key && key->keysym == sym);
    }
    for (auto input : {"", "super+", "super++c", "hyper+c", "fn+F12", "ctrl+made_up_key"})
        CHECK(!parse_key_combo(input));

    const auto prtsc = parse_key_combo("prtsc");
    const auto print = parse_key_combo("Print");
    CHECK(prtsc && print && *prtsc == *print && print->keysym == XKB_KEY_Print);
    const auto super_print = parse_key_combo("super+printscreen");
    CHECK(super_print && super_print->mods == ModMask::Super && super_print->keysym == XKB_KEY_Print);
    CHECK(!key_modifiers().empty() && !key_aliases().empty() && all_bindable_keys().size() > 1000);
    bool found_print = false, found_f12 = false;
    for (const auto& k : all_bindable_keys()) {
        if (k.name == "Print") found_print = true;
        if (k.name == "F12") found_f12 = true;
    }
    CHECK(found_print && found_f12);

    const auto resolved = load_config(HYPRPTR_TEST_CONFIG);
    CHECK(resolved.valid() && resolved.diagnostics.empty());
    const auto baseline = default_config();
    CHECK(validate_config(baseline).empty());
    const auto groups = build_cheatsheet_groups(resolved.config);
    CHECK(groups.size() == 7 && groups.front().name == "Movement");
    CHECK(groups.back().name == "Dispatch & Passthrough");
    const auto baseline_groups = build_cheatsheet_groups(baseline);
    for (size_t i = 0; i < groups.size(); ++i) {
        auto list = [](const auto& group) {
            std::map<std::string, std::string> entries;
            for (const auto& entry : group.entries)
                entries.emplace(entry.key, entry.action);
            return entries;
        };
        CHECK(list(baseline_groups[i]) == list(groups[i]));
    }

    const auto partial = parse_config(R"(
[general]
toggle_debounce_ms = 25
[movement]
speed_x = 300
[scroll]
natural_scroll = true
[zoom]
speed = 1.5
natural_zoom = true
fingers = 3
[speed_profiles.custom]
move_multiplier = 0.5
[cursor_locate]
mode = "pulse"
[submodes]
default_scope = "window"
[submodes.bisect]
tile_rows = 3
[submodes.detect]
canny_low = 20
[overlay]
font_size = 18
[debug]
log_level = "DEBUG"
[bindings]
move_left = ["a", "Left"]
"speed:custom" = ["Control_L", "Q"]
"button:280" = "shift+a"
click_forward = "p"
passthrough = ["SHIFT+A"]
toggle_keys = ["ctrl+q"]
[bindings.dispatch]
"super+1" = "workspace 1"
)");
    CHECK(partial.valid() && partial.diagnostics.size() == 1);
    CHECK(partial.diagnostics[0].severity == ConfigDiagnostic::Severity::Warning);
    const auto& cfg = partial.config;
    CHECK(cfg.general.toggle_debounce_ms == 25 && cfg.general.auto_spawn_helper);
    CHECK(cfg.movement.speed_x == 300 && cfg.scroll.natural_scroll);
    CHECK(cfg.zoom.speed == 1.5 && cfg.zoom.natural_zoom && cfg.zoom.fingers == 3);
    CHECK(cfg.speed_profiles.at("custom").scroll_multiplier == 1 &&
          cfg.speed_profiles.at("custom").zoom_multiplier == 1);
    CHECK(cfg.cursor_locate.mode == "pulse" && cfg.submodes.default_scope == Scope::Window);
    CHECK(cfg.submodes.bisect.tile_rows == 3 && cfg.submodes.detect.canny_low == 20);
    CHECK(cfg.overlay.font_size == 18 && cfg.debug.log_level == LogLevel::Debug);
    CHECK(cfg.bindings.entries.size() == 7 && cfg.bindings.toggle_keys.size() == 1);
    CHECK(std::ranges::any_of(cfg.bindings.entries, [](const auto& entry) {
        return entry.action.kind == ActionKind::Dispatch && entry.action.param == "workspace 1";
    }));

    for (const auto invalid : {
        "[general]\ntoggle_debounce_ms = -1", "[general]\nwaybar_signal = 200",
        "[movement]\ntick_hz = 14", "[movement]\ntick_hz = 501",
        "[movement]\ntick_hz = 60.5", "[movement]\nspeed_x = inf",
        "[scroll]\npixels_per_step = 0", "[zoom]\nspeed = 0",
        "[zoom]\nfingers = 1", "[zoom]\nfingers = 6",
        "[speed_profiles.bad]\nzoom_multiplier = 0",
        "[cursor_locate]\nmagnify_scale = 10.01",
        "[cursor_locate]\nmode = 'zoom'", "[submodes]\ndefault_scope = 'desktop'",
        "[submodes]\nhint_chars = 'aaaa'", "[submodes]\nhint_chars = 'abCd'",
        "[submodes]\nhint_chars = 'abc'", "[submodes.bisect]\nbisect_rows = 1",
        "[submodes.detect]\nmax_area = 1", "[overlay]\nopacity = -0.5",
        "[debug]\nlog_level = 'not_a_level'", "[bindings]\n'speed:unknown' = 'a'",
        "[bindings]\n'button:0x10000' = 'a'", "[bindings]\nmove_up = [false]",
        "[bindings]\npassthrough = 'a'", "[bindings]\nunknown = 'a'",
        "[bindings.dispatch]\n'ctrl+a' = ''", "bindings = 42", "[invalid"
    })
        CHECK(!parse_config(invalid).valid());

    TempDir temp;
    EnvVar xdg("XDG_CONFIG_HOME");
    xdg.set(temp.path);
    CHECK(default_config_path() == temp.path / "hypr/hyprptr/config.toml");
    CHECK(load_config().valid());
    CHECK(!load_config(temp.path / "absent").valid());
    std::filesystem::create_directories(default_config_path().parent_path());
    std::ofstream(default_config_path()) << "[movement]\ntick_hz = 60\n";
    CHECK(load_config().config.movement.tick_hz == 60);
}

void test_hints() {
    CHECK(generate_hint_labels(0, "abcd").empty());
    CHECK(generate_hint_labels(3, "!?").empty());
    CHECK(generate_hint_labels(5, "a!a") == std::vector<std::string>{"a"});
    CHECK(generate_hint_labels(1, "zabc") == std::vector<std::string>{"z"});
    CHECK(generate_hint_labels(6, "aabcd!") == std::vector<std::string>{"a", "b", "c", "da", "db", "dc"});
    for (const auto charset : {"ab", "aoeu", "aoeuidhtnspyfgcrlqjkxbmwvz"}) {
        for (size_t count = 1; count <= 260; ++count) {
            auto labels = generate_hint_labels(count, charset);
            CHECK(labels.size() == count);
            CHECK(labels == generate_hint_labels(count, charset));
            std::ranges::sort(labels);
            for (size_t i = 0; i < count; ++i) {
                CHECK(labels[i].find_first_not_of(charset) == std::string::npos);
                if (i > 0)
                    CHECK(!labels[i].starts_with(labels[i - 1]));
            }
        }
    }
    const auto balanced = generate_hint_labels(4, "ab");
    CHECK(std::ranges::all_of(balanced, [](const auto& label) { return label.size() == 2; }));
    const auto labels = generate_hint_labels(6, "abcd");
    CHECK(match_hint_input(labels, "").matching_indices.size() == 6);
    const auto prefix = match_hint_input(labels, "d");
    CHECK(prefix.kind == HintMatchKind::Prefix && prefix.matching_indices == std::vector<size_t>{3, 4, 5});
    const auto exact = match_hint_input(labels, "db");
    CHECK(exact.kind == HintMatchKind::Exact && exact.exact_index == 4);
    CHECK(match_hint_input(labels, "!").kind == HintMatchKind::None);
}

void test_bisect() {
    BisectEngine engine;
    engine.reset({-80, 0, 160, 80}, {}, "abcd");
    CHECK(engine.stage() == BisectStage::Tile && engine.cells().size() == 16);
    const auto label = engine.cells().back().label;
    CHECK(label.size() > 1);
    CHECK(engine.handle_char(label[0]).kind == BisectResultKind::Updated && engine.typed().size() == 1);
    CHECK(engine.handle_char('!').kind == BisectResultKind::NoMatch && engine.typed().size() == 1);
    engine.handle_backspace();
    CHECK(engine.typed().empty() && engine.stage() == BisectStage::Tile);
    for (char ch : label)
        engine.handle_char(ch);
    CHECK(engine.stage() == BisectStage::Bisect && engine.cells().size() == 4);
    CHECK(json(engine.active_rect()) == json(Rect{40, 60, 40, 20}));
    CHECK(engine.handle_confirm().point->x == 60);
    CHECK(engine.handle_cancel().kind == BisectResultKind::Cancelled);
    CHECK(engine.handle_char('a').kind == BisectResultKind::Updated);
    CHECK(engine.handle_char('a').kind == BisectResultKind::Updated);
    const auto selected = engine.handle_char('a');
    CHECK(selected.kind == BisectResultKind::Selected && selected.point->x == 42.5);
    engine.handle_backspace();
    engine.handle_backspace();
    engine.handle_backspace();
    CHECK(engine.stage() == BisectStage::Bisect && engine.active_rect().w == 40);
    engine.handle_backspace();
    CHECK(engine.stage() == BisectStage::Tile && engine.active_rect().w == 160);
    engine.reset({}, {}, "abcd");
    CHECK(engine.cells().empty() && !engine.handle_confirm().point);
}

void test_movement() {
    MovementEngine engine;
    MovementConfig movement;
    ScrollConfig scroll;
    ZoomConfig zoom;
    const auto profiles = Config{}.speed_profiles;
    const Action left{ActionKind::MoveLeft, 0, {}}, right{ActionKind::MoveRight, 0, {}};
    const Action up{ActionKind::MoveUp, 0, {}}, down{ActionKind::MoveDown, 0, {}};
    const Action scroll_left{ActionKind::ScrollLeft, 0, {}}, scroll_right{ActionKind::ScrollRight, 0, {}};
    const Action scroll_up{ActionKind::ScrollUp, 0, {}}, scroll_down{ActionKind::ScrollDown, 0, {}};
    const Action zoom_in{ActionKind::ZoomIn, 0, {}}, zoom_out{ActionKind::ZoomOut, 0, {}};
    const Action slow{ActionKind::SpeedProfile, 0, "slow"}, fast{ActionKind::SpeedProfile, 0, "fast"};
    auto tick = [&](double seconds) { return engine.tick(seconds, movement, scroll, zoom, profiles); };
    engine.press(left, 1);
    engine.press(left, 2);
    engine.press(right);
    engine.press(left, 1); // An autorepeat must keep the existing priority.
    engine.press(up);
    engine.press(down);
    CHECK(tick(0.01).dx == 9 && tick(0.01).dy == 9);
    engine.release(right);
    engine.release(down);
    engine.release(left, 2);
    CHECK(tick(0.01).dx == -9 && tick(0.01).dy == -9);
    movement.normalize_diagonal = true;
    CHECK(near(tick(0.01).dx, -9 / std::sqrt(2.0)));
    engine.press(slow);
    engine.press(fast);
    CHECK(engine.active_speed_profile() == "fast");
    CHECK(near(tick(0.01).dx, -22.5 / std::sqrt(2.0)));
    engine.release(fast);
    CHECK(engine.active_speed_profile() == "slow");
    CHECK(near(tick(0.01).dy, -2.7 / std::sqrt(2.0)));
    engine.release(slow);
    CHECK(engine.active_speed_profile() == "normal");

    engine.reset();
    engine.press(right);
    auto delta = tick(0.0005);
    CHECK(near(delta.dx, 0.45) && delta.pixels_x == 0);
    CHECK(tick(0.0005).pixels_x == 0);
    CHECK(tick(0.0005).pixels_x == 1);
    engine.reset();
    engine.press(right);
    movement.accel_ramp_ms = 1000;
    movement.acceleration = 2;
    CHECK(near(tick(0.5).dx, 562.5));
    CHECK(near(tick(1.0).dx, 1687.5));
    engine.release(right);
    engine.press(right);
    CHECK(near(tick(0.5).dx, 562.5));
    CHECK(tick(-1).dx == 0);

    engine.reset();
    engine.press(scroll_left);
    engine.press(scroll_right);
    engine.press(scroll_up);
    engine.press(scroll_down);
    engine.press(fast);
    delta = tick(0.01);
    CHECK(delta.scroll_x == 8 && delta.scroll_y == 8 && delta.steps_y == 0);
    delta = tick(0.01);
    CHECK(delta.steps_x == 1 && delta.steps_y == 1);
    engine.release(scroll_right);
    engine.release(scroll_down);
    CHECK(tick(0.01).scroll_x == -8 && tick(0.01).scroll_y == -8);
    scroll.natural_scroll = true;
    scroll.high_res = false;
    CHECK(tick(0.01).scroll_x == 8 && tick(0.01).scroll_y == 8);

    // Touchpad pinch-to-zoom: exponential scale, SOCD reversal, speed profile, re-anchor, and end.
    engine.reset();
    engine.press(zoom_in, 1);
    delta = tick(0.5);
    CHECK(delta.pinch.size() == 2 &&
          delta.pinch[0].kind == PinchEventKind::Begin && delta.pinch[0].fingers == 2 &&
          delta.pinch[1].kind == PinchEventKind::Update && near(delta.pinch[1].scale, std::sqrt(2.0)));
    // SOCD override: pressing zoom_out while zoom_in is held reverses direction smoothly.
    engine.press(zoom_out, 2);
    delta = tick(0.5);
    CHECK(delta.pinch.size() == 1 &&
          delta.pinch[0].kind == PinchEventKind::Update && near(delta.pinch[0].scale, 1.0));
    engine.release(zoom_out, 2);
    // Speed profile scales zoom rate (fast = 2.0x -> 0.5s gives 2^(1.0*2.0*0.5) = 2.0x).
    engine.press(fast);
    delta = tick(0.5);
    CHECK(delta.pinch.size() == 1 && near(delta.pinch[0].scale, 2.0));
    // Re-anchor smoothly when exceeding 10.0x boundary (2.0 * 2^(1*2*2.0) = 32.0 -> re-anchor at 10.0 -> 3.2).
    delta = tick(2.0);
    CHECK(delta.pinch.size() == 4 &&
          delta.pinch[0].kind == PinchEventKind::Update && near(delta.pinch[0].scale, 10.0) &&
          delta.pinch[1].kind == PinchEventKind::End && !delta.pinch[1].cancelled &&
          delta.pinch[2].kind == PinchEventKind::Begin &&
          delta.pinch[3].kind == PinchEventKind::Update && near(delta.pinch[3].scale, 3.2));
    engine.release(fast);
    engine.release(zoom_in, 1);
    delta = tick(0.01);
    CHECK(delta.pinch.size() == 1 && delta.pinch[0].kind == PinchEventKind::End && !delta.pinch[0].cancelled);
    CHECK(tick(0.01).pinch.empty());

    // natural_zoom inverts zoom_in / zoom_out direction.
    zoom.natural_zoom = true;
    engine.press(zoom_in, 1);
    delta = tick(1.0);
    CHECK(delta.pinch.size() == 2 && near(delta.pinch[1].scale, 0.5));
    CHECK(engine.end_pinch(false).size() == 1 && !engine.pinch_active());
}

void test_serialization() {
    auto round_trip = []<typename T>(const T& original) {
        const json encoded = original;
        CHECK(json(encoded.get<T>()) == encoded);
    };
    round_trip(Rect{-5, 1, 10, 20});
    round_trip(MonitorInfo{"DP-1", -400, -250, 1600, 900, 1.25F, 2});
    round_trip(HintTarget{"oe", 5, 6, 1, 2, 8, 8});
    const BisectCell cell{"a", {-20, 10, 15, 25}};
    round_trip(cell);
    CHECK(json(cell).at("x") == -20 && !json(cell).contains("rect"));
    round_trip(CheatsheetEntry{"a", "click_left", "Hold to drag"});
    round_trip(CheatsheetGroup{"Movement", {{"c", "move_up", "Move Up"}}});
    round_trip(OverlayVisualConfig{"serif", 25, "#101010ff", "#101010ff", "#101010ff",
        "#101010ff", "#101010ff", "#101010ff", 0.6, 3});
    round_trip(DetectConfig{20, 90, 10, 3, 30, 4000, 5, 6, 0.6, 10, false});
    round_trip(DebugHudState{1, 2, 3, 4, "DP-1", 1.5F, Mode::Detect, "slow", {"left"}, true, true, "event"});
    StatusSnapshot status;
    CHECK(status.waybar_text() == " KBD" && status.waybar_alt() == "inactive");
    CHECK(status.waybar_class() == std::vector<std::string>{"inactive"});
    status.active = true;
    status.mode = Mode::Normal;
    CHECK(status.waybar_text() == " PTR");
    CHECK(status.waybar_tooltip() == "hyprptr: normal (speed: normal)");
    status.mode = Mode::Bisect;
    CHECK(status.waybar_alt() == "bisect" && status.waybar_text() == " PTR [BISECT]");
    status.mode = Mode::Detect;
    CHECK(status.waybar_text() == " PTR [DETECT]");
    status.dragging = true;
    status.magnified = true;
    status.held_buttons = {"right"};
    status.cursor_x = 7.5;
    status.cursor_y = 12;
    status.cheatsheet = status.debug_hud = true;
    CHECK(status.waybar_alt() == "dragging" && status.waybar_text() == " PTR [DRAG]");
    CHECK(status.waybar_class() == std::vector<std::string>{"active", "detect", "dragging", "magnified"});
    CHECK(status.waybar_tooltip().find("right") != std::string::npos);
    CHECK(json(status).at("type") == "status" && json(status).at("mode") == "detect");
    round_trip(status);
}

void test_ndjson() {
    NdjsonBuffer buffer;
    auto append = [&](std::string_view chunk) { buffer.append(chunk.data(), chunk.size()); };
    append("{\"type\":");
    CHECK(!buffer.next_line());
    append("\"hello\"}\r\n\n{}\n{");
    CHECK(buffer.next_line() == R"({"type":"hello"})");
    CHECK(buffer.next_line() == "{}");
    CHECK(!buffer.next_line());
    append("}\n");
    CHECK(buffer.next_line() == "{}");
    const std::string max(NdjsonBuffer::max_line_size, 'a');
    append(max);
    append("\n");
    CHECK(buffer.next_line() == max);
    append(max);
    append("a");
    append("still too long\n{}\n");
    CHECK(buffer.next_line() == "{}" && !buffer.next_line());
}

void test_sockets() {
    TempDir temp;
    EnvVar runtime("XDG_RUNTIME_DIR"), instance("HYPRLAND_INSTANCE_SIGNATURE");
    runtime.clear();
    CHECK(resolve_socket_path() == "/tmp/hyprptr.sock");
    runtime.set(temp.path);
    instance.set("sample");
    CHECK(resolve_socket_path() == temp.path / "hyprptr.sock");
    std::filesystem::create_directories(temp.path / "hypr/sample");
    const auto path = temp.path / "hypr/sample/hyprptr.sock";
    CHECK(resolve_socket_path() == path);

    {
        const Fd initial(create_unix_server_socket(path));
    }
    const Fd server(create_unix_server_socket(path));
    struct stat info{};
    CHECK(stat(path.c_str(), &info) == 0 && (info.st_mode & 0777) == 0600);
    CHECK((fcntl(server.value, F_GETFL) & O_NONBLOCK) != 0);
    CHECK((fcntl(server.value, F_GETFD) & FD_CLOEXEC) != 0);
    CHECK(create_unix_server_socket(path) == -1 && errno == EADDRINUSE);
    const Fd probe(accept4(server.value, nullptr, nullptr, SOCK_CLOEXEC));
    const Fd client(connect_unix_socket(path, true));
    const Fd peer(accept4(server.value, nullptr, nullptr, SOCK_CLOEXEC));
    CHECK((fcntl(client.value, F_GETFL) & O_NONBLOCK) != 0);
    const json message{{"type", "hello"}, {"role", "ctl"}};
    CHECK(send_ndjson(client.value, message));
    timeval timeout{1, 0};
    CHECK(setsockopt(peer.value, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) == 0);
    char bytes[4096];
    NdjsonBuffer framing;
    std::optional<std::string> line;
    while (!line) {
        const auto len = recv(peer.value, bytes, sizeof(bytes), 0);
        CHECK(len > 0);
        framing.append(bytes, static_cast<size_t>(len));
        line = framing.next_line();
    }
    CHECK(json::parse(*line) == message);
    const auto occupied = temp.path / "regular";
    std::ofstream(occupied) << "keep";
    CHECK(create_unix_server_socket(occupied) == -1 && std::filesystem::file_size(occupied) == 4);
    CHECK(connect_unix_socket(std::string(200, 'x')) == -1 && errno == ENAMETOOLONG);

    int pair[2];
    CHECK(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pair) == 0);
    const Fd writer(pair[0]);
    {
        const Fd reader(pair[1]);
        const std::string large(NdjsonBuffer::max_line_size, 'x');
        CHECK(!write_all_nonblocking(writer.value, large, 5ms) && errno == ETIMEDOUT);
    }
    CHECK(!send_ndjson(writer.value, message));
}

#undef CHECK

} // namespace

int main() {
    const std::pair<std::string_view, void(*)()> tests[]{
        {"shared types", test_types}, {"logger", test_logger}, {"config", test_config},
        {"hints", test_hints}, {"bisect", test_bisect}, {"movement", test_movement},
        {"serialization", test_serialization}, {"NDJSON", test_ndjson}, {"sockets", test_sockets}
    };
    int failures = 0;
    for (const auto& [name, test] : tests) {
        try {
            test();
            std::cout << "PASS " << name << '\n';
        } catch (const std::exception& error) {
            std::cerr << "FAIL " << name << " (" << error.what() << ")\n";
            ++failures;
        }
    }
    return failures != 0;
}
