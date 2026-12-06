#pragma once

#include <cstddef>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace hyprptr {

// Invalid or repeated characters are ignored. A one-letter alphabet can supply one label.
std::vector<std::string> generate_hint_labels(size_t count, std::string_view charset);

enum class HintMatchKind { None, Prefix, Exact };

struct HintMatch {
    HintMatchKind kind = HintMatchKind::None;
    std::vector<size_t> matching_indices;
    std::optional<size_t> exact_index;
};

HintMatch match_hint_input(std::span<const std::string> labels, std::string_view typed);

} // namespace hyprptr
