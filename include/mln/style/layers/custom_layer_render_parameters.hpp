#pragma once

#include <mln/renderer/tile_layer_coverage.hpp>
#include <memory>
#include <array>

namespace mln {

class PaintParameters;

namespace style {

/**
 * Parameters that define the current camera position for a
 * `CustomLayerHost::render()` function.
 */
struct CustomLayerRenderParameters {
    double width;
    double height;
    double latitude;
    double longitude;
    double zoom;
    double bearing;
    double pitch;
    double fieldOfView;
    double maxGroundViewDistanceMeters;
    double maxGroundViewDistanceScreenY;

    /// Standard projection matrix (nearZ = 1 tile unit).
    /// Use this for 2D/flat custom geometry.
    std::array<double, 16> projectionMatrix;

    /// A 4×4 matrix representing the map view’s current near clip projection state.
    std::array<double, 16> nearClippedProjectionMatrix;

    // Set only after a successful in-order GL draw. Leaving this empty keeps the regular tile draws.
    mutable TileLayerCoverage::Selection renderedTileLayers;

    CustomLayerRenderParameters(const PaintParameters&);
};

} // namespace style
} // namespace mln
