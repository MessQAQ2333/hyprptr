#include "cursor_magnifier.hpp"

#include <hyprland/src/pointer/cursor/CursorManager.hpp>

#include <memory>

namespace hyprptr::plugin {
namespace {

SP<Aquamarine::IBuffer> make_arrow() {
    constexpr int size = 48;
    std::unique_ptr<cairo_surface_t, decltype(&cairo_surface_destroy)> surface(
        cairo_image_surface_create(CAIRO_FORMAT_ARGB32, size, size), cairo_surface_destroy);
    std::unique_ptr<cairo_t, decltype(&cairo_destroy)> context(cairo_create(surface.get()), cairo_destroy);
    auto* cr = context.get();
    cairo_move_to(cr, 3, 3);
    cairo_line_to(cr, 3, 39);
    cairo_line_to(cr, 12, 31);
    cairo_line_to(cr, 19, 44);
    cairo_line_to(cr, 25, 41);
    cairo_line_to(cr, 18, 28);
    cairo_line_to(cr, 32, 26);
    cairo_close_path(cr);
    cairo_set_source_rgb(cr, 0, 0, 0);
    cairo_fill_preserve(cr);
    cairo_set_source_rgb(cr, 1, 1, 1);
    cairo_set_line_width(cr, 2.5);
    cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
    cairo_stroke(cr);
    cairo_surface_flush(surface.get());
    return makeShared<Pointer::Cursor::CCursorBuffer>(surface.get(), Vector2D{size, size}, Vector2D{3, 3});
}

} // namespace

CursorMagnifier::~CursorMagnifier() {
    restore();
}

void CursorMagnifier::capture(const Pointer::CPointerManager::SCursorImage& image) {
    base_buffer_ = image.pBuffer;
    base_surface_ = image.surface;
    base_hotspot_ = image.hotspot;
    base_scale_ = image.scale;
    if (!base_buffer_ && !fallback_)
        fallback_ = make_arrow();
}

bool CursorMagnifier::owns(const Pointer::CPointerManager::SCursorImage& image) const {
    return image.pBuffer && image.pBuffer == (base_buffer_ ? base_buffer_ : fallback_) &&
        image.scale == applied_scale_ && image.hotspot == applied_hotspot_;
}

void CursorMagnifier::update(double factor, PHLMONITOR monitor) {
    if (factor <= 1.0) {
        restore();
        return;
    }
    auto& pointer = Pointer::mgr();
    if (!pointer)
        return;
    const auto& image = pointer->currentCursorImage();
    // The focused client can change its cursor while the animation is running.
    if (!locked_ || !owns(image))
        capture(image);
    if (!locked_) {
        pointer->lockSoftwareAll();
        locked_ = true;
    }

    const auto hotspot = (base_buffer_ ? base_hotspot_ : Vector2D{1.5, 1.5}) * factor;
    const auto scale = static_cast<float>((base_buffer_ ? base_scale_ : 2.F) / factor);
    if (!owns(image) || hotspot != applied_hotspot_ || scale != applied_scale_) {
        applied_hotspot_ = hotspot;
        applied_scale_ = scale;
        pointer->setCursorBuffer(base_buffer_ ? base_buffer_ : fallback_, hotspot, scale);
        if (monitor)
            pointer->damageCursor(monitor);
    }
}

void CursorMagnifier::restore() {
    if (!locked_)
        return;
    locked_ = false;
    if (auto& pointer = Pointer::mgr(); pointer) {
        if (owns(pointer->currentCursorImage())) {
            if (const auto surface = base_surface_.lock(); surface && surface->resource()) {
                pointer->setCursorSurface(surface, base_hotspot_);
            } else if (base_buffer_) {
                pointer->setCursorBuffer(base_buffer_, base_hotspot_, base_scale_);
                if (Pointer::Cursor::mgr())
                    Pointer::Cursor::mgr()->updateTheme();
            } else {
                pointer->resetCursorImage();
            }
        }
        pointer->unlockSoftwareAll();
    }
    base_buffer_.reset();
    base_surface_.reset();
    fallback_.reset();
}

} // namespace hyprptr::plugin
