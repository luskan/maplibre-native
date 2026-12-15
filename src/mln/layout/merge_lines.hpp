#pragma once

#include <mln/tile/geometry_tile_data.hpp>

#include <unordered_map>
#include <string>
#include <vector>
#include <map>
#include <tuple>

namespace mln {

class SymbolFeature;
class Anchor;

namespace util {

unsigned int mergeFromRight(std::vector<SymbolFeature> &features,
                            std::unordered_map<std::string, unsigned int> &rightIndex,
                            std::unordered_map<std::string, unsigned int>::iterator left,
                            std::string &rightKey,
                            GeometryCollection &geom);

unsigned int mergeFromLeft(std::vector<SymbolFeature> &features,
                           std::unordered_map<std::string, unsigned int> &leftIndex,
                           std::string &leftKey,
                           std::unordered_map<std::string, unsigned int>::iterator right,
                           GeometryCollection &geom);

void mergeLines(std::vector<SymbolFeature> &features);
void mergeLineVariants(std::vector<SymbolFeature>&, const GeometryTileLayer&);

// Viewport-aligned labels at the same point share fading, even when merging chose a different feature.
class LineVariantIDs {
public:
    uint32_t resolve(const std::u16string&, const Anchor&, uint32_t mask, bool alternate, uint32_t id);

private:
    using Key = std::tuple<std::u16string, float, float, uint32_t, bool>;
    std::multimap<Key, uint32_t> pending;
};

} // end namespace util
} // end namespace mln
