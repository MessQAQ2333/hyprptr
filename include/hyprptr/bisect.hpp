#pragma once

#include "hyprptr/config.hpp"

namespace hyprptr {

enum class BisectStage { Tile, Bisect };
enum class BisectResultKind { NoMatch, Updated, Selected, Cancelled };

struct BisectResult {
    BisectResultKind kind = BisectResultKind::Updated;
    std::optional<Point> point;
};

class BisectEngine {
public:
    void reset(Rect scope_rect, const BisectConfig& config, std::string_view hint_chars);

    BisectStage stage() const { return history_.empty() ? BisectStage::Tile : BisectStage::Bisect; }
    const Rect& scope_rect() const { return scope_rect_; }
    const Rect& active_rect() const { return active_rect_; }
    const std::string& typed() const { return typed_; }
    const std::vector<BisectCell>& cells() const { return cells_; }

    BisectResult handle_char(char ch);
    BisectResult handle_backspace();
    BisectResult handle_confirm() const;
    BisectResult handle_cancel() const;

private:
    void rebuild_cells();

    Rect scope_rect_;
    Rect active_rect_;
    BisectConfig config_;
    std::string alphabet_;
    std::string typed_;
    std::vector<Rect> history_;
    std::vector<std::string> labels_;
    std::vector<BisectCell> cells_;
};

} // namespace hyprptr
