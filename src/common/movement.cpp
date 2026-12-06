#include "hyprptr/movement.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <numbers>

namespace hyprptr {
namespace {

bool is_movement(ActionKind kind) {
    return kind >= ActionKind::MoveUp && kind <= ActionKind::MoveRight;
}

bool is_scroll(ActionKind kind) {
    return kind >= ActionKind::ScrollUp && kind <= ActionKind::ScrollRight;
}

int direction(uint64_t negative, uint64_t positive) {
    return (positive > negative) - (negative > positive);
}

int64_t extract_steps(double delta, double unit, double& remainder) {
    const auto total = delta + remainder;
    if (!std::isfinite(total) || !std::isfinite(unit) || unit <= 0.0) {
        remainder = 0.0;
        return 0;
    }
    const auto steps = std::trunc(total / unit);
    remainder = std::fmod(total, unit);
    if (steps >= static_cast<double>(std::numeric_limits<int64_t>::max()))
        return std::numeric_limits<int64_t>::max();
    if (steps <= static_cast<double>(std::numeric_limits<int64_t>::min()))
        return std::numeric_limits<int64_t>::min();
    return static_cast<int64_t>(steps);
}

} // namespace

bool MovementEngine::HeldAction::matches(const Action& action, uint64_t source_id) const {
    return kind == action.kind && source == source_id &&
        (kind != ActionKind::SpeedProfile || profile == action.param);
}

void MovementEngine::press(const Action& action, uint64_t source) {
    if (!is_movement(action.kind) && !is_scroll(action.kind) && action.kind != ActionKind::SpeedProfile)
        return;
    if (std::ranges::any_of(held_, [&](const auto& key) { return key.matches(action, source); }))
        return;
    held_.push_back({action.kind, action.param, source, ++seq_});
}

void MovementEngine::release(const Action& action, uint64_t source) {
    std::erase_if(held_, [&](const auto& key) { return key.matches(action, source); });
    if (is_movement(action.kind) &&
        std::ranges::none_of(held_, [](const auto& key) { return is_movement(key.kind); }))
        move_elapsed_ = 0.0;
}

void MovementEngine::reset() {
    held_.clear();
    seq_ = 0;
    move_elapsed_ = 0.0;
    movement_remainder_ = {};
    scroll_remainder_ = {};
}

const MovementEngine::HeldAction* MovementEngine::held_speed_profile() const {
    for (auto it = held_.rbegin(); it != held_.rend(); ++it) {
        if (it->kind == ActionKind::SpeedProfile)
            return &*it;
    }
    return nullptr;
}

std::string_view MovementEngine::active_speed_profile() const {
    const auto* held = held_speed_profile();
    return held ? std::string_view(held->profile) : "normal";
}

MovementDelta MovementEngine::tick(double elapsed_seconds, const MovementConfig& movement,
                                   const ScrollConfig& scroll,
                                   const std::map<std::string, SpeedProfile>& profiles) {
    if (!std::isfinite(elapsed_seconds) || elapsed_seconds <= 0)
        return {};

    std::array<uint64_t, static_cast<size_t>(ActionKind::ScrollRight) + 1> presses{};
    for (const auto& key : held_) {
        if (is_movement(key.kind) || is_scroll(key.kind))
            presses[static_cast<size_t>(key.kind)] = key.seq;
    }
    auto axis = [&](ActionKind negative, ActionKind positive) {
        return direction(presses[static_cast<size_t>(negative)], presses[static_cast<size_t>(positive)]);
    };
    const int x = axis(ActionKind::MoveLeft, ActionKind::MoveRight);
    const int y = axis(ActionKind::MoveUp, ActionKind::MoveDown);
    const int sx = axis(ActionKind::ScrollLeft, ActionKind::ScrollRight);
    const int sy = axis(ActionKind::ScrollUp, ActionKind::ScrollDown);

    SpeedProfile speed;
    if (const auto* held = held_speed_profile()) {
        if (const auto profile = profiles.find(held->profile); profile != profiles.end())
            speed = profile->second;
    }

    double move_time = elapsed_seconds;
    if ((x != 0 || y != 0) && movement.accel_ramp_ms > 0 && movement.acceleration > 1.0) {
        const double ramp = movement.accel_ramp_ms / 1000.0;
        const double ramp_time = std::clamp(ramp - move_elapsed_, 0.0, elapsed_seconds);
        const double average_progress = (move_elapsed_ + ramp_time / 2.0) / ramp;
        move_time += (movement.acceleration - 1.0) *
            (ramp_time * average_progress + (elapsed_seconds - ramp_time));
        move_elapsed_ = std::min(ramp, move_elapsed_ + elapsed_seconds);
    }
    if (movement.normalize_diagonal && x != 0 && y != 0)
        move_time /= std::numbers::sqrt2;

    MovementDelta delta;
    delta.dx = x * movement.speed_x * speed.move_multiplier * move_time;
    delta.dy = y * movement.speed_y * speed.move_multiplier * move_time;
    delta.pixels_x = extract_steps(delta.dx, 1.0, movement_remainder_.x);
    delta.pixels_y = extract_steps(delta.dy, 1.0, movement_remainder_.y);
    const double scroll_time = elapsed_seconds * speed.scroll_multiplier * (scroll.natural_scroll ? -1.0 : 1.0);
    delta.scroll_x = sx * scroll.speed_x * scroll_time;
    delta.scroll_y = sy * scroll.speed_y * scroll_time;
    delta.steps_x = extract_steps(delta.scroll_x, scroll.pixels_per_step, scroll_remainder_.x);
    delta.steps_y = extract_steps(delta.scroll_y, scroll.pixels_per_step, scroll_remainder_.y);
    return delta;
}

} // namespace hyprptr
