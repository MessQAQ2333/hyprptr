#pragma once

#include "hyprptr/bisect.hpp"
#include "hyprptr/movement.hpp"

#include <chrono>
#include <map>

namespace hyprptr::plugin {

using Clock = std::chrono::steady_clock;
// One source per keyboard/key pair, with the keyboard ID in the high word.
using KeySource = uint64_t;

enum class KeyRoute { Forward, Consume, Modifier };

struct ButtonEvent {
    uint32_t code;
    bool pressed;
};

struct Effects {
    std::vector<ButtonEvent> buttons;
    std::vector<PinchEvent> pinch;
    std::optional<Point> warp;
    std::optional<Mode> submode;
    std::optional<Scope> scope;
    std::string dispatch;
    bool overlay_changed = false;
    bool notify = false;
};

struct KeyResult {
    KeyRoute route = KeyRoute::Consume;
    Effects effects;
    std::string action;
};

uint32_t normalize_keysym(uint32_t sym);

class CursorLocate {
public:
    void press(const CursorLocateConfig& config, Clock::time_point now);
    void release(const CursorLocateConfig& config, Clock::time_point now);
    double factor(const CursorLocateConfig& config, Clock::time_point now);

private:
    void approach(double target, const CursorLocateConfig& config, Clock::time_point now);

    std::optional<Clock::time_point> pressed_;
    std::optional<Clock::time_point> pulse_until_;
    Clock::time_point transition_{};
    double start_ = 1.0;
    double target_ = 1.0;
};

class State {
public:
    explicit State(Config config);
    const Config& config() const { return config_; }
    Mode mode() const { return mode_; }
    bool active() const { return mode_ != Mode::Inactive; }
    bool dragging() const { return !buttons_.empty(); }
    bool debug_hud() const { return debug_hud_; }
    bool cheatsheet() const { return cheatsheet_count_ != 0; }
    const BisectEngine& bisect() const { return bisect_; }
    const std::string& typed() const { return typed_; }

    Effects toggle(Clock::time_point now);
    Effects deactivate();
    Effects reconfigure(Config config, Clock::time_point now);
    bool enter(Mode mode, Rect scope, Clock::time_point now, Effects* effects = nullptr);
    void normal();
    bool detect_targets(std::vector<HintTarget> targets);
    void set_debug_hud(bool visible) { debug_hud_ = visible; }
    void activity(Clock::time_point now) { last_activity_ = now; }

    KeyResult key(KeySource source, KeyCombo combo, bool pressed, bool modifier,
                  bool compositor_passthrough, Clock::time_point now);
    Effects remove_keyboard(uint32_t keyboard, Clock::time_point now);
    bool physical_move(double distance);
    bool idle(Clock::time_point now) const;
    MovementDelta move(double elapsed);
    double magnification(Clock::time_point now);
    StatusSnapshot status(Point cursor, bool magnified) const;

private:
    struct HeldKey {
        KeyRoute route;
        std::optional<Action> action;
    };

    void activate(Clock::time_point now);
    void clear_actions(Effects& effects);
    void apply(const Action& action, KeySource source, bool pressed, Clock::time_point now, Effects& effects);
    void submode_key(uint32_t sym, Effects& effects);

    Config config_;
    Mode mode_ = Mode::Inactive;
    Clock::time_point entered_{};
    Clock::time_point last_activity_{};
    double physical_distance_ = 0.0;
    std::map<KeySource, HeldKey> keys_;
    std::map<uint32_t, size_t> buttons_;
    size_t cheatsheet_count_ = 0;
    size_t locate_count_ = 0;
    bool debug_hud_ = false;
    MovementEngine movement_;
    CursorLocate locate_;
    BisectEngine bisect_;
    std::vector<HintTarget> targets_;
    std::vector<std::string> labels_;
    std::string typed_;
};

} // namespace hyprptr::plugin
