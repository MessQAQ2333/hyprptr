#pragma once

#include "hyprptr/config.hpp"

namespace hyprptr {

enum class PinchEventKind { Begin, Update, End };

struct PinchEvent {
    PinchEventKind kind = PinchEventKind::Update;
    uint32_t fingers = 2;
    double scale = 1.0;
    bool cancelled = false;
};

struct MovementDelta {
    // Smooth deltas in logical pixels and optional whole-pixel movement.
    double dx = 0.0, dy = 0.0;
    int64_t pixels_x = 0, pixels_y = 0;
    // Both scroll representations are available. Use high_res to choose at emission.
    double scroll_x = 0.0, scroll_y = 0.0;
    int64_t steps_x = 0, steps_y = 0;
    // Touchpad pinch-to-zoom protocol events (zwp_pointer_gesture_pinch_v1).
    std::vector<PinchEvent> pinch;
};

class MovementEngine {
public:
    // Use distinct source IDs for simultaneously held bindings of the same action.
    // Repeated presses from an already-held source do not change its priority.
    void press(const Action& action, uint64_t source = 0);
    void release(const Action& action, uint64_t source = 0);
    void reset();
    std::string_view active_speed_profile() const;
    bool zoom_held() const;
    bool pinch_active() const { return pinch_active_; }
    std::vector<PinchEvent> end_pinch(bool cancelled = false);

    MovementDelta tick(double elapsed_seconds, const MovementConfig& movement,
                       const ScrollConfig& scroll, const ZoomConfig& zoom,
                       const std::map<std::string, SpeedProfile>& profiles);

private:
    struct HeldAction {
        ActionKind kind;
        std::string profile;
        uint64_t source;
        uint64_t seq;

        bool matches(const Action& action, uint64_t source_id) const;
    };
    const HeldAction* held_speed_profile() const;

    std::vector<HeldAction> held_;
    uint64_t seq_ = 0;
    double move_elapsed_ = 0.0;
    Point movement_remainder_;
    Point scroll_remainder_;
    bool pinch_active_ = false;
    uint32_t pinch_fingers_ = 2;
    double pinch_scale_ = 1.0;
    int64_t last_pinch_fixed_ = 256;
};

} // namespace hyprptr
