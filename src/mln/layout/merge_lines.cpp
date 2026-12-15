#include <mln/layout/merge_lines.hpp>
#include <mln/geometry/anchor.hpp>
#include <mln/layout/symbol_feature.hpp>
#include <mln/util/hash.hpp>
#include <algorithm>
#include <unordered_set>
#include <cmath>
#include <cassert>

namespace mln {
namespace util {

// Map of key -> index into features
using Index = std::unordered_map<size_t, size_t>;
namespace {
size_t mergeFromRight(std::vector<SymbolFeature>& features,
                      Index& rightIndex,
                      Index::iterator left,
                      size_t rightKey,
                      GeometryCollection& geom) {
    const size_t index = left->second;
    rightIndex.erase(left);
    rightIndex[rightKey] = index;
    features[index].geometry[0].pop_back();
    features[index].geometry[0].insert(features[index].geometry[0].end(), geom[0].begin(), geom[0].end());
    geom[0].clear();
    return index;
}

size_t mergeFromLeft(std::vector<SymbolFeature>& features,
                     Index& leftIndex,
                     Index::iterator right,
                     size_t leftKey,
                     GeometryCollection& geom) {
    const size_t index = right->second;
    leftIndex.erase(right);
    leftIndex[leftKey] = index;
    geom[0].pop_back();
    geom[0].insert(geom[0].end(), features[index].geometry[0].begin(), features[index].geometry[0].end());
    features[index].geometry[0].clear();
    std::swap(features[index].geometry[0], geom[0]);
    return index;
}

size_t getKey(const std::u16string& text, const GeometryCoordinate& coord) {
    return util::hash(text, coord.x, coord.y);
}
} // namespace
void mergeLines(std::vector<SymbolFeature>& features) {
    Index leftIndex;
    Index rightIndex;

    for (size_t k = 0; k < features.size(); k++) {
        SymbolFeature& feature = features[k];
        GeometryCollection& geometry = feature.geometry;

        if (!feature.formattedText || geometry.empty() || geometry[0].empty()) {
            continue;
        }

        // TODO: Key should include formatting options (see
        // https://github.com/mapbox/mapbox-gl-js/issues/3645)

        const size_t leftKey = getKey(feature.formattedText->rawText(), geometry[0].front());
        const size_t rightKey = getKey(feature.formattedText->rawText(), geometry[0].back());

        const auto left = rightIndex.find(leftKey);
        const auto right = leftIndex.find(rightKey);

        if (left != rightIndex.end() && right != leftIndex.end() && left->second != right->second) {
            // found lines with the same text adjacent to both ends of the
            // current line, merge all three
            size_t j = mergeFromLeft(features, leftIndex, right, leftKey, geometry);
            size_t i = mergeFromRight(features, rightIndex, left, rightKey, features[j].geometry);

            leftIndex.erase(leftKey);
            rightIndex.erase(rightKey);
            rightIndex[getKey(feature.formattedText->rawText(), features[i].geometry[0].back())] = i;

        } else if (left != rightIndex.end()) {
            // found mergeable line adjacent to the start of the current line, merge
            mergeFromRight(features, rightIndex, left, rightKey, geometry);

        } else if (right != leftIndex.end()) {
            // found mergeable line adjacent to the end of the current line, merge
            mergeFromLeft(features, leftIndex, right, leftKey, geometry);

        } else {
            // no adjacent lines, add as a new item
            leftIndex[leftKey] = k;
            rightIndex[rightKey] = k;
        }
    }
}

uint32_t LineVariantIDs::resolve(const std::u16string& text,
                                 const Anchor& anchor,
                                 uint32_t mask,
                                 bool alternate,
                                 uint32_t id) {
    const auto& p = anchor.point;
    if (!mask || text.empty() || !std::isfinite(p.x) || !std::isfinite(p.y)) return id;
    const auto it = pending.find(Key{text, p.x, p.y, mask, !alternate});
    if (it == pending.end()) {
        pending.emplace(Key{text, p.x, p.y, mask, alternate}, id);
        return id;
    }
    const auto shared = it->second;
    pending.erase(it);
    return shared;
}

void mergeLineVariants(std::vector<SymbolFeature>& features, const GeometryTileLayer& layer) {
    const auto first = std::find_if(features.begin(), features.end(), [](const auto& f) { return f.lineMask; });
    if (first == features.end()) {
        mergeLines(features);
        return;
    }
    // A reference can span both classes. Compute anchors from the merged full and reduced lines independently.
    const auto mask = first->lineMask;
    std::unordered_set<std::u16string> affected;
    for (const auto& feature : features) {
        if (feature.lineMask && feature.formattedText) affected.insert(feature.formattedText->rawText());
    }
    std::vector<SymbolFeature> reduced;
    for (auto& feature : features) {
        if (!feature.formattedText || !affected.contains(feature.formattedText->rawText())) continue;
        if (!feature.lineMask) {
            SymbolFeature& copy = reduced.emplace_back(layer.getFeature(feature.index));
            copy.index = feature.index;
            copy.sortKey = feature.sortKey;
            copy.formattedText = feature.formattedText;
            copy.icon = feature.icon;
            copy.lineMask = mask;
            copy.alternateLine = true;
        }
        feature.lineMask = mask;
    }
    mergeLines(features);
    mergeLines(reduced);
    if (reduced.empty()) return;
    // Keep each variant at the source feature's priority, including ties in the style sort order.
    std::vector<SymbolFeature> ordered;
    ordered.reserve(features.size() + reduced.size());
    auto next = reduced.begin();
    for (auto& feature : features) {
        const auto index = feature.index;
        ordered.push_back(std::move(feature));
        if (next != reduced.end() && next->index == index) {
            ordered.push_back(std::move(*next++));
        }
    }
    assert(next == reduced.end());
    features.swap(ordered);
}

} // end namespace util
} // end namespace mln
