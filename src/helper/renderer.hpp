#pragma once

#include "hyprptr/bisect.hpp"

#include <cairo.h>

namespace hyprptr {

struct BisectOverlay {
    MonitorInfo monitor;
    Rect scope_rect;
    Rect active_rect;
    BisectStage stage = BisectStage::Tile;
    std::vector<BisectCell> cells;
    std::string typed;
    OverlayVisualConfig visual;
};

struct DetectOverlay {
    MonitorInfo monitor;
    uint64_t request_id = 0;
    std::vector<HintTarget> targets;
    std::string typed;
    OverlayVisualConfig visual;
};

struct CheatsheetOverlay {
    MonitorInfo monitor;
    std::vector<CheatsheetGroup> groups;
    OverlayVisualConfig visual;
};

struct DebugHudOverlay {
    MonitorInfo monitor;
    DebugHudState hud;
    OverlayVisualConfig visual;
};

struct OverlayLayers {
    const BisectOverlay* bisect = nullptr;
    const DetectOverlay* detect = nullptr;
    const CheatsheetOverlay* cheatsheet = nullptr;
    const DebugHudOverlay* debug_hud = nullptr;

    bool visible() const { return bisect || detect || cheatsheet || debug_hud; }
};

void render_overlays(cairo_t* cr, int width, int height, const OverlayLayers& layers);

} // namespace hyprptr
