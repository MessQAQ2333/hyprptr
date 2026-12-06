#pragma once

#include <hyprland/src/pointer/PointerManager.hpp>

namespace hyprptr::plugin {

class CursorMagnifier {
public:
    ~CursorMagnifier();
    void update(double factor, PHLMONITOR monitor);
    void restore();
    bool active() const { return locked_; }

private:
    void capture(const Pointer::CPointerManager::SCursorImage& image);
    bool owns(const Pointer::CPointerManager::SCursorImage& image) const;

    SP<Aquamarine::IBuffer> base_buffer_;
    SP<Aquamarine::IBuffer> fallback_;
    WP<Desktop::View::CWLSurface> base_surface_;
    Vector2D base_hotspot_;
    float base_scale_ = 1.F;
    Vector2D applied_hotspot_;
    float applied_scale_ = 1.F;
    bool locked_ = false;
};

} // namespace hyprptr::plugin
