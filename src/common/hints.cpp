#include "hyprptr/hints.hpp"

#include <algorithm>
#include <array>

namespace hyprptr {

std::vector<std::string> generate_hint_labels(size_t count, std::string_view charset) {
    std::array<bool, 26> seen{};
    std::string alphabet;
    for (const char ch : charset) {
        if (ch >= 'a' && ch <= 'z' && !seen[ch - 'a']) {
            seen[ch - 'a'] = true;
            alphabet += ch;
        }
    }

    std::vector<std::string> labels;
    if (count <= alphabet.size() || alphabet.size() < 2) {
        for (const char ch : std::string_view(alphabet).substr(0, count))
            labels.emplace_back(1, ch);
        return labels;
    }

    // Expand the shortest leaves first, from right to left within each depth.
    // Once only one expansion remains, grow just enough children to reach count.
    struct Node {
        size_t first_child = 0;
        size_t child_count = 0;
    };
    const size_t radix = alphabet.size();
    std::vector<Node> nodes(radix);
    for (size_t leaf_count = radix, i = 0; leaf_count < count; ++i) {
        const auto children = std::min(radix, count - leaf_count + 1);
        nodes[i] = {nodes.size(), children};
        nodes.resize(nodes.size() + children);
        leaf_count += children - 1;
    }

    labels.reserve(count);
    std::string prefix;
    auto collect = [&](auto&& visit, size_t start, size_t siblings) -> void {
        for (size_t i = 0; i < siblings; ++i) {
            const auto& node = nodes[start + siblings - 1 - i];
            prefix += alphabet[i];
            if (node.child_count == 0)
                labels.push_back(prefix);
            else
                visit(visit, node.first_child, node.child_count);
            prefix.pop_back();
        }
    };
    collect(collect, 0, radix);
    return labels;
}

HintMatch match_hint_input(std::span<const std::string> labels, std::string_view typed) {
    HintMatch match;
    for (size_t i = 0; i < labels.size(); ++i) {
        if (labels[i] == typed)
            return {HintMatchKind::Exact, {i}, i};
        if (labels[i].starts_with(typed))
            match.matching_indices.push_back(i);
    }
    if (!match.matching_indices.empty())
        match.kind = HintMatchKind::Prefix;
    return match;
}

} // namespace hyprptr
