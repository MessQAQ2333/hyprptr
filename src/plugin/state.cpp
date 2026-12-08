#include "state.hpp"

#include "hyprptr/hints.hpp"

#include <cmath>
#include <xkbcommon/xkbcommon-keysyms.h>

namespace hyprptr::plugin {
namespace {
using namespace std::chrono;
constexpr auto quick_tap = 200ms;
}

uint32_t normalize_keysym(uint32_t sym) {
    return sym >= 'A' && sym <= 'Z' ? sym + 'a' - 'A' : sym;
}

double CursorLocate::factor(const CursorLocateConfig& cfg, Clock::time_point now) {
    if (pulse_until_ && now >= *pulse_until_) {
        const auto deadline = *pulse_until_;
        pulse_until_.reset();
        approach(1.0, cfg, deadline);
    }
    const double elapsed = duration<double, std::milli>(now - transition_).count();
    const double t = cfg.fade_ms == 0 ? 1.0 : std::clamp(elapsed / cfg.fade_ms, 0.0, 1.0);
    return std::lerp(start_, target_, t * t * (3.0 - 2.0 * t));
}

void CursorLocate::approach(double target, const CursorLocateConfig& cfg, Clock::time_point now) {
    const double current = factor(cfg, now);
    if (target == target_)
        return;
    start_ = current;
    target_ = target;
    transition_ = now;
}

void CursorLocate::press(const CursorLocateConfig& cfg, Clock::time_point now) {
    pressed_ = now;
    approach(cfg.magnify_scale, cfg, now);
    pulse_until_.reset();
    if (cfg.mode == "pulse")
        pulse_until_ = now + milliseconds(cfg.pulse_duration_ms);
}

void CursorLocate::release(const CursorLocateConfig& cfg, Clock::time_point now) {
    if (!pressed_)
        return;
    if (cfg.mode == "both" && now - *pressed_ < quick_tap)
        pulse_until_ = now + milliseconds(cfg.pulse_duration_ms);
    else if (cfg.mode != "pulse")
        approach(1.0, cfg, now);
    pressed_.reset();
}

State::State(Config config) : config_(std::move(config)), debug_hud_(config_.debug.hud_enabled) {}

void State::activate(Clock::time_point now) {
    mode_ = Mode::Normal;
    entered_ = last_activity_ = now;
    physical_distance_ = 0.0;
    debug_hud_ = debug_hud_ || config_.debug.hud_enabled;
}

Effects State::toggle(Clock::time_point now) {
    if (!active()) {
        activate(now);
        Effects effects;
        effects.notify = true;
        return effects;
    }
    if (now - entered_ < milliseconds(config_.general.toggle_debounce_ms))
        return {};
    return deactivate();
}

void State::normal() {
    mode_ = Mode::Normal;
    typed_.clear();
    targets_.clear();
    labels_.clear();
}

void State::clear_actions(Effects& effects) {
    for (const auto& [code, count] : buttons_)
        effects.buttons.push_back({code, false});
    buttons_.clear();
    if (auto ended = movement_.end_pinch(false); !ended.empty())
        effects.pinch.insert(effects.pinch.end(), ended.begin(), ended.end());
    // Retain press routing through exit/reload so a consumed key never leaks its release.
    for (auto& [source, key] : keys_)
        key.action.reset();
    movement_.reset();
    locate_ = {};
    locate_count_ = cheatsheet_count_ = 0;
    effects.overlay_changed = true;
}

Effects State::deactivate() {
    Effects effects;
    effects.notify = active();
    clear_actions(effects);
    normal();
    mode_ = Mode::Inactive;
    debug_hud_ = false;
    return effects;
}

Effects State::reconfigure(Config config, Clock::time_point now) {
    Effects effects;
    clear_actions(effects);
    if (active())
        normal();
    config_ = std::move(config);
    debug_hud_ = config_.debug.hud_enabled;
    physical_distance_ = 0;
    activity(now);
    return effects;
}

bool State::enter(Mode mode, Rect scope, Clock::time_point now, Effects* effects) {
    if (dragging() || scope.empty() || (mode != Mode::Detect && mode != Mode::Bisect))
        return false;
    if (!active())
        activate(now);

    // Reset movement, scroll, and pinch bindings before consuming letters as hints.
    if (effects) {
        if (auto ended = movement_.end_pinch(false); !ended.empty())
            effects->pinch.insert(effects->pinch.end(), ended.begin(), ended.end());
    }
    movement_.reset();
    for (auto& [source, key] : keys_) {
        if (key.action && (key.action->kind <= ActionKind::ZoomOut || key.action->kind == ActionKind::SpeedProfile))
            key.action.reset();
    }
    normal();
    mode_ = mode;
    activity(now);
    if (mode == Mode::Bisect)
        bisect_.reset(scope, config_.submodes.bisect, config_.submodes.hint_chars);
    return true;
}

bool State::detect_targets(std::vector<HintTarget> targets) {
    if (mode_ != Mode::Detect)
        return false;
    if (targets.empty()) {
        normal();
        return false;
    }
    targets_ = std::move(targets);
    labels_.clear();
    for (const auto& target : targets_)
        labels_.push_back(target.label);
    return true;
}

KeyResult State::key(KeySource source, KeyCombo combo, bool pressed, bool modifier,
                     bool compositor_passthrough, Clock::time_point now) {
    KeyResult result;
    auto previous = keys_.find(source);
    if (!pressed) {
        if (previous == keys_.end()) {
            result.route = KeyRoute::Forward;
            return result;
        }
        const auto held = std::move(previous->second);
        keys_.erase(previous);
        result.route = held.route;
        if (held.action) {
            result.action = held.action->to_string();
            apply(*held.action, source, false, now, result.effects);
        }
        if (active())
            activity(now);
        return result;
    }
    if (previous != keys_.end()) {
        result.route = previous->second.route;
        return result;
    }

    combo.keysym = normalize_keysym(combo.keysym);
    if (active())
        activity(now);
    if (compositor_passthrough || std::ranges::contains(config_.bindings.passthrough, combo) ||
        (combo.keysym >= XKB_KEY_XF86Switch_VT_1 && combo.keysym <= XKB_KEY_XF86Switch_VT_12)) {
        result.route = KeyRoute::Forward;
    } else if (std::ranges::contains(config_.bindings.toggle_keys, combo)) {
        result.action = "toggle";
        result.effects = toggle(now);
    } else if (!active()) {
        result.route = KeyRoute::Forward;
    } else {
        const auto& entries = config_.bindings.entries;
        auto binding = std::ranges::find(entries, combo, &BindingEntry::key);
        // A plain mouse button binding still clicks while Ctrl or Shift is
        // held. An explicitly configured modified binding takes precedence.
        if (binding == entries.end() && !modifier && combo.mods != ModMask::None &&
            (combo.mods & ~(ModMask::Ctrl | ModMask::Shift)) == ModMask::None) {
            const auto plain = std::ranges::find(entries, KeyCombo{ModMask::None, combo.keysym, {}}, &BindingEntry::key);
            if (plain != entries.end() && plain->action.kind == ActionKind::MouseButton)
                binding = plain;
        }
        const bool hint_key = (combo.keysym >= 'a' && combo.keysym <= 'z') ||
            combo.keysym == XKB_KEY_BackSpace || combo.keysym == XKB_KEY_Escape ||
            combo.keysym == XKB_KEY_Return || combo.keysym == XKB_KEY_KP_Enter || combo.keysym == XKB_KEY_space;
        if (mode_ != Mode::Normal && hint_key && (combo.mods & ~ModMask::Shift) == ModMask::None) {
            submode_key(combo.keysym, result.effects);
            result.action = "hint";
        } else if (binding != entries.end() &&
                   (mode_ == Mode::Normal || binding->action.kind >= ActionKind::Cheatsheet)) {
            result.action = binding->action.to_string();
            keys_.emplace(source, HeldKey{KeyRoute::Consume, binding->action});
            apply(binding->action, source, true, now, result.effects);
            return result;
        } else if (modifier) {
            result.route = KeyRoute::Modifier;
        }
    }
    keys_.emplace(source, HeldKey{result.route, {}});
    return result;
}

void State::apply(const Action& action, KeySource source, bool pressed,
                  Clock::time_point now, Effects& effects) {
    if (action.kind <= ActionKind::ZoomOut || action.kind == ActionKind::SpeedProfile) {
        if (pressed) {
            movement_.press(action, source);
        } else {
            movement_.release(action, source);
            if ((action.kind == ActionKind::ZoomIn || action.kind == ActionKind::ZoomOut) &&
                !movement_.zoom_held()) {
                if (auto ended = movement_.end_pinch(false); !ended.empty())
                    effects.pinch.insert(effects.pinch.end(), ended.begin(), ended.end());
            }
        }
        return;
    }

    switch (action.kind) {
        case ActionKind::MouseButton: {
            const auto code = action.button_code;
            if (pressed) {
                if (buttons_[code]++ == 0)
                    effects.buttons.push_back({code, true});
            } else if (auto it = buttons_.find(code); it != buttons_.end() && --it->second == 0) {
                buttons_.erase(it);
                effects.buttons.push_back({code, false});
            }
            break;
        }
        case ActionKind::Cheatsheet:
            if (pressed)
                ++cheatsheet_count_;
            else
                --cheatsheet_count_;
            break;
        case ActionKind::LocateCursor:
            if (pressed) {
                if (locate_count_++ == 0)
                    locate_.press(config_.cursor_locate, now);
            } else if (--locate_count_ == 0) {
                locate_.release(config_.cursor_locate, now);
            }
            break;
        default:
            if (!pressed)
                break;
            switch (action.kind) {
                case ActionKind::Exit: effects = deactivate(); break;
                case ActionKind::DebugHud: debug_hud_ = !debug_hud_; break;
                case ActionKind::Dispatch: effects.dispatch = action.param; break;
                case ActionKind::ModeDetect:
                case ActionKind::ModeDetectWindow: effects.submode = Mode::Detect; break;
                case ActionKind::ModeBisect:
                case ActionKind::ModeBisectWindow: effects.submode = Mode::Bisect; break;
                default: break;
            }
            if (action.kind == ActionKind::ModeDetectWindow || action.kind == ActionKind::ModeBisectWindow)
                effects.scope = Scope::Window;
            break;
    }
}

void State::submode_key(uint32_t sym, Effects& effects) {
    effects.overlay_changed = true;
    if (sym == XKB_KEY_Escape) {
        normal();
        return;
    }
    if (mode_ == Mode::Bisect) {
        BisectResult result;
        if (sym == XKB_KEY_BackSpace)
            result = bisect_.handle_backspace();
        else if (sym == XKB_KEY_Return || sym == XKB_KEY_KP_Enter || sym == XKB_KEY_space)
            result = bisect_.handle_confirm();
        else
            result = bisect_.handle_char(static_cast<char>(sym));
        effects.warp = result.point;
    } else if (sym == XKB_KEY_BackSpace && !typed_.empty()) {
        typed_.pop_back();
    } else if (!labels_.empty() && sym >= 'a' && sym <= 'z' && typed_.size() < 64) {
        typed_ += static_cast<char>(sym);
        if (const auto match = match_hint_input(labels_, typed_); match.exact_index) {
            const auto& target = targets_[*match.exact_index];
            effects.warp = Point{target.cx, target.cy};
        }
    }
    if (effects.warp)
        normal();
}

Effects State::remove_keyboard(uint32_t keyboard, Clock::time_point now) {
    Effects effects;
    const auto first = static_cast<KeySource>(keyboard) << 32;
    for (auto it = keys_.lower_bound(first); it != keys_.end() && (it->first >> 32) == keyboard;) {
        if (it->second.action)
            apply(*it->second.action, it->first, false, now, effects);
        it = keys_.erase(it);
    }
    return effects;
}

bool State::physical_move(double distance) {
    if (!active() || !config_.general.exit_on_physical_mouse || distance <= 0.0)
        return false;
    physical_distance_ += distance;
    return physical_distance_ >= config_.general.physical_mouse_exit_threshold_px;
}

bool State::idle(Clock::time_point now) const {
    return active() && config_.general.idle_timeout_sec > 0 &&
        now - last_activity_ >= seconds(config_.general.idle_timeout_sec);
}

MovementDelta State::move(double elapsed) {
    return mode_ == Mode::Normal
        ? movement_.tick(elapsed, config_.movement, config_.scroll, config_.zoom, config_.speed_profiles)
        : MovementDelta{};
}

double State::magnification(Clock::time_point now) {
    return locate_.factor(config_.cursor_locate, now);
}

StatusSnapshot State::status(Point cursor, bool magnified) const {
    StatusSnapshot snapshot;
    snapshot.active = active();
    snapshot.mode = mode_;
    snapshot.cursor_x = cursor.x;
    snapshot.cursor_y = cursor.y;
    snapshot.speed_profile = movement_.active_speed_profile();
    snapshot.cheatsheet = cheatsheet();
    snapshot.debug_hud = debug_hud_;
    snapshot.magnified = magnified;
    snapshot.dragging = dragging();
    for (const auto& [code, count] : buttons_) {
        const auto name = button_code_to_name(code);
        snapshot.held_buttons.push_back(name.empty() ? "button:" + std::to_string(code) : std::string(name));
    }
    return snapshot;
}

} // namespace hyprptr::plugin
