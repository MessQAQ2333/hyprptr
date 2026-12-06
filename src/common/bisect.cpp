#include "hyprptr/bisect.hpp"
#include "hyprptr/hints.hpp"

namespace hyprptr {

void BisectEngine::reset(Rect scope_rect, const BisectConfig& config, std::string_view hint_chars) {
    alphabet_ = hint_chars;
    scope_rect_ = active_rect_ = scope_rect;
    config_ = config;
    typed_.clear();
    history_.clear();
    rebuild_cells();
}

void BisectEngine::rebuild_cells() {
    cells_.clear();
    labels_.clear();
    const bool tile = stage() == BisectStage::Tile;
    const int cols = tile ? config_.tile_cols : config_.bisect_cols;
    const int rows = tile ? config_.tile_rows : config_.bisect_rows;
    const auto count = static_cast<int64_t>(cols) * rows;
    if (active_rect_.empty() || cols < 2 || rows < 2 || count > BisectConfig::max_grid_cells)
        return;

    labels_ = generate_hint_labels(static_cast<size_t>(count), alphabet_);
    if (labels_.size() != static_cast<size_t>(count)) {
        labels_.clear();
        return;
    }
    cells_.reserve(labels_.size());
    const double w = active_rect_.w / cols;
    const double h = active_rect_.h / rows;
    for (int row = 0; row < rows; ++row) {
        for (int col = 0; col < cols; ++col) {
            const size_t i = static_cast<size_t>(row) * cols + col;
            cells_.push_back({labels_[i], {active_rect_.x + col * w, active_rect_.y + row * h, w, h}});
        }
    }
}

BisectResult BisectEngine::handle_char(char ch) {
    auto input = typed_ + ch;
    const auto match = match_hint_input(labels_, input);
    if (match.kind == HintMatchKind::None)
        return {BisectResultKind::NoMatch, std::nullopt};
    if (match.kind == HintMatchKind::Prefix) {
        typed_ = std::move(input);
        return {};
    }
    history_.push_back(active_rect_);
    active_rect_ = cells_[*match.exact_index].rect;
    typed_.clear();
    rebuild_cells();
    if (std::max(active_rect_.w, active_rect_.h) <= config_.min_box_size_px)
        return handle_confirm();
    return {};
}

BisectResult BisectEngine::handle_backspace() {
    if (!typed_.empty()) {
        typed_.pop_back();
    } else if (!history_.empty()) {
        active_rect_ = history_.back();
        history_.pop_back();
        rebuild_cells();
    }
    return {};
}

BisectResult BisectEngine::handle_confirm() const {
    if (active_rect_.empty())
        return {BisectResultKind::NoMatch, std::nullopt};
    return {BisectResultKind::Selected, active_rect_.center()};
}

BisectResult BisectEngine::handle_cancel() const {
    return {BisectResultKind::Cancelled, std::nullopt};
}

} // namespace hyprptr
