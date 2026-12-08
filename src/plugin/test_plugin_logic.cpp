#include "state.hpp"

#include <iostream>
#include <stdexcept>
#include <xkbcommon/xkbcommon-keysyms.h>

using namespace hyprptr;
using namespace hyprptr::plugin;
using namespace std::chrono_literals;

namespace {
constexpr Clock::time_point start{};
constexpr KeySource first = 1ULL << 32;
constexpr KeySource second = 2ULL << 32;

void check(bool condition, std::string_view message) {
    if (!condition)
        throw std::runtime_error(std::string(message));
}

Config config() {
    Config cfg;
    cfg.general.idle_timeout_sec = 1;
    cfg.submodes.hint_chars = "abcdefghijklmnopqrstuvwxyz";
    cfg.bindings.toggle_keys.push_back(*parse_key_combo("super+Tab"));
    cfg.bindings.passthrough.push_back(*parse_key_combo("super+1"));
    cfg.bindings.entries = {
        {*parse_key_combo("c"), {ActionKind::MouseButton, BTN_LEFT, {}}, {}, {}},
        {*parse_key_combo("shift+c"), {ActionKind::MouseButton, BTN_RIGHT, {}}, {}, {}},
        {*parse_key_combo("h"), {ActionKind::Cheatsheet, 0, {}}, {}, {}},
        {*parse_key_combo("l"), {ActionKind::LocateCursor, 0, {}}, {}, {}},
        {*parse_key_combo("a"), {ActionKind::MoveLeft, 0, {}}, {}, {}},
        {*parse_key_combo("d"), {ActionKind::MoveRight, 0, {}}, {}, {}},
        {*parse_key_combo("equal"), {ActionKind::ZoomIn, 0, {}}, {}, {}},
        {*parse_key_combo("minus"), {ActionKind::ZoomOut, 0, {}}, {}, {}},
    };
    return cfg;
}

KeyResult key(State& state, KeySource id, uint32_t sym, bool pressed = true,
              ModMask mods = ModMask::None, Clock::time_point now = start) {
    return state.key(id, {mods, sym, {}}, pressed, sym == XKB_KEY_Super_L, false, now);
}

void routing() {
    State state(config());
    check(key(state, first, XKB_KEY_Super_L).route == KeyRoute::Forward, "inactive modifier press");
    check(key(state, first + 1, XKB_KEY_Tab, true, ModMask::Super).effects.notify, "configured toggle enters");
    check(!state.toggle(start + 249ms).notify && state.active(), "toggle debounce");
    check(key(state, first, XKB_KEY_Super_L, false).route == KeyRoute::Forward, "pre-existing modifier release");
    check(key(state, first + 1, XKB_KEY_Tab, false).route == KeyRoute::Consume, "consumed toggle release");
    check(key(state, first + 2, '1', true, ModMask::Super).route == KeyRoute::Forward, "passthrough press");
    check(key(state, first + 2, '1', false).route == KeyRoute::Forward, "passthrough release after modifier change");
    check(key(state, first + 3, XKB_KEY_XF86Switch_VT_12).route == KeyRoute::Forward, "VT press");
    check(key(state, first + 4, XKB_KEY_Super_L).route == KeyRoute::Modifier, "active modifier sync");
    check(key(state, first + 5, 'z').route == KeyRoute::Consume, "unbound key swallowed");
    check(key(state, first + 6, 'q', false).route == KeyRoute::Forward, "untracked release forwarded");
    check(state.toggle(start + 250ms).notify && !state.active(), "toggle exits after debounce");
    check(key(state, first + 5, 'z', false).route == KeyRoute::Consume, "consumed release after exit");
    state.toggle(start);
    check(state.deactivate().notify && !state.active(), "force exit ignores debounce");
}

void actions() {
    State state(config());
    state.toggle(start);
    check(key(state, first, 'C').effects.buttons.size() == 1 && state.dragging(), "uppercase base click");
    check(key(state, second, 'c').effects.buttons.empty(), "second source does not send duplicate down");
    check(key(state, first, 'c', false).effects.buttons.empty() && state.dragging(), "first source release keeps drag");
    check(!state.enter(Mode::Detect, {0, 0, 300, 200}, start), "detect blocked during drag");
    check(!state.enter(Mode::Bisect, {0, 0, 300, 200}, start), "bisect blocked during drag");
    const auto removed = state.remove_keyboard(2, start);
    check(removed.buttons.size() == 1 && !removed.buttons[0].pressed && !state.dragging(), "disconnect releases drag");
    const auto shifted = key(state, first, 'C', true, ModMask::Shift);
    check(shifted.effects.buttons.size() == 1 && shifted.effects.buttons[0].code == BTN_RIGHT, "shift and base keysym");
    check(state.status({}, false).held_buttons == std::vector<std::string>{"right"}, "drag subscriber state");
    const auto controlled = key(state, second, 'c', true, ModMask::Ctrl);
    check(controlled.effects.buttons.size() == 1 && controlled.effects.buttons[0].code == BTN_LEFT, "Ctrl preserves the plain click binding");
    key(state, second, 'c', false, ModMask::None);
    check(state.deactivate().buttons.size() == 1, "force-exit releases buttons");

    state.toggle(start);
    key(state, first + 1, 'a');
    key(state, second + 1, 'd');
    check(state.move(0.01).dx > 0, "last held direction wins");
    key(state, second + 1, 'd', false);
    check(state.move(0.01).dx < 0, "release falls back to opposite direction");
    key(state, first + 2, 'h');
    key(state, second + 2, 'h');
    key(state, first + 2, 'h', false);
    check(state.cheatsheet(), "second keyboard holds cheatsheet");
    key(state, second + 2, 'h', false);
    check(!state.cheatsheet(), "release hides cheatsheet");
    check(!state.physical_move(2) && state.physical_move(3), "physical movement threshold inclusive");
    check(!state.idle(start + 999ms) && state.idle(start + 1s), "idle deadline inclusive");

    // Touchpad pinch-to-zoom release, submode entry, disconnect, and deactivate must always emit PinchEnd.
    key(state, first + 3, XKB_KEY_equal);
    const auto zoom_tick = state.move(0.25);
    check(zoom_tick.pinch.size() == 2 && zoom_tick.pinch[0].kind == PinchEventKind::Begin &&
          zoom_tick.pinch[1].kind == PinchEventKind::Update && zoom_tick.pinch[1].scale > 1.0,
          "zoom_in emits pinch begin and update");
    const auto zoom_rel = key(state, first + 3, XKB_KEY_equal, false);
    check(zoom_rel.effects.pinch.size() == 1 && zoom_rel.effects.pinch[0].kind == PinchEventKind::End,
          "releasing zoom_in ends pinch immediately");

    key(state, first + 4, XKB_KEY_minus);
    check(state.move(0.25).pinch.size() == 2, "zoom_out starts pinch");
    Effects submode_effects;
    check(state.enter(Mode::Detect, {0, 0, 300, 200}, start, &submode_effects), "detect entry allowed during zoom");
    check(submode_effects.pinch.size() == 1 && submode_effects.pinch[0].kind == PinchEventKind::End,
          "entering submode ends active pinch");
    state.normal();

    key(state, second + 4, XKB_KEY_equal);
    check(state.move(0.25).pinch.size() == 2, "second keyboard starts pinch");
    const auto kb_removed = state.remove_keyboard(2, start);
    check(kb_removed.pinch.size() == 1 && kb_removed.pinch[0].kind == PinchEventKind::End,
          "disconnecting keyboard ends active pinch");

    key(state, first + 5, XKB_KEY_equal);
    check(state.move(0.25).pinch.size() == 2, "zoom before deactivate");
    const auto deact = state.deactivate();
    check(deact.pinch.size() == 1 && deact.pinch[0].kind == PinchEventKind::End,
          "deactivate ends active pinch");
}

void submodes() {
    State state(config());
    const Rect rect{100, 50, 400, 200};
    check(state.enter(Mode::Detect, rect, start) && state.active(), "detect direct entry");
    check(!state.detect_targets({}) && state.mode() == Mode::Normal, "empty detect returns to normal");
    state.enter(Mode::Detect, rect, start);
    check(state.detect_targets({{"ab", 201, 101}, {"ac", 301, 151}}), "detect targets");
    check(!key(state, first, 'A').effects.warp && state.typed() == "a", "detect prefix");
    key(state, first + 1, XKB_KEY_BackSpace);
    check(state.typed().empty(), "detect backspace");
    key(state, first, 'a', false);
    key(state, first, 'a');
    const auto selected = key(state, first + 2, 'c').effects;
    check(selected.warp && selected.warp->x == 301 && selected.warp->y == 151 &&
          selected.buttons.empty() && state.mode() == Mode::Normal, "detect match moves cursor only");

    check(state.enter(Mode::Bisect, rect, start), "bisect entry");
    key(state, first, 'a', false);
    key(state, first, 'a');
    check(state.bisect().stage() == BisectStage::Bisect, "tile enters refinement");
    key(state, first + 1, XKB_KEY_BackSpace, false);
    key(state, first + 1, XKB_KEY_BackSpace);
    check(state.bisect().stage() == BisectStage::Tile, "undo returns to tile");
    const auto confirm = key(state, first + 3, XKB_KEY_space).effects;
    check(confirm.warp && confirm.warp->x == 300 && confirm.buttons.empty(), "bisect confirm moves cursor only");
    state.enter(Mode::Bisect, rect, start);
    key(state, first + 4, XKB_KEY_Escape);
    check(state.mode() == Mode::Normal, "escape cancels submode");
}

void magnification() {
    CursorLocateConfig cfg;
    for (const std::string mode : {"hold", "pulse", "both"}) {
        cfg.mode = mode;
        CursorLocate locate;
        locate.press(cfg, start);
        const auto midpoint = locate.factor(cfg, start + 60ms);
        check(midpoint > 1 && midpoint < cfg.magnify_scale, "cursor eases in");
        check(locate.factor(cfg, start + 150ms) == cfg.magnify_scale, "cursor reaches configured scale");
        locate.release(cfg, start + 160ms);
        if (mode == "hold") {
            check(locate.factor(cfg, start + 280ms) == 1, "hold fades on release");
        } else {
            check(locate.factor(cfg, start + 300ms) == cfg.magnify_scale, "pulse outlasts quick release");
            check(locate.factor(cfg, start + 900ms) == 1, "pulse fades to normal");
        }
    }
    CursorLocate locate;
    cfg.mode = "both";
    locate.press(cfg, start);
    check(locate.factor(cfg, start + 1s) == cfg.magnify_scale, "long hold outlasts pulse duration");
    locate.release(cfg, start + 1s);
    check(locate.factor(cfg, start + 1120ms) == 1, "long hold fades on release");
}
} // namespace

int main() {
    try {
        routing();
        actions();
        submodes();
        magnification();
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
