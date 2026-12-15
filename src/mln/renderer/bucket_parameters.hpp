#pragma once

#include <mln/map/mode.hpp>
#include <mln/tile/tile_id.hpp>
#include <memory>

namespace mln {
namespace linevisibility { struct Options; }
namespace style {
struct LayerTypeInfo;
} // namespace style

class BucketParameters {
public:
    const OverscaledTileID tileID;
    const MapMode mode;
    const float pixelRatio;
    const style::LayerTypeInfo* layerType;
    const float paintZoomBias = 0;
    const bool useLineWidthZoomCoveringStops = false;
    std::shared_ptr<const linevisibility::Options> lineVisibility = nullptr;
};

} // namespace mln
