#include <mln/test/util.hpp>

#include <mln/gfx/backend_scope.hpp>
#include <mln/gfx/context.hpp>
#include <mln/gfx/headless_frontend.hpp>
#include <mln/map/map.hpp>
#include <mln/map/map_options.hpp>
#include <mln/storage/resource_options.hpp>
#include <mln/style/layers/circle_layer.hpp>
#include <mln/style/layers/fill_extrusion_layer.hpp>
#include <mln/style/layers/fill_layer.hpp>
#include <mln/style/layers/heatmap_layer.hpp>
#include <mln/style/layers/line_layer.hpp>
#include <mln/style/sources/custom_geometry_source.hpp>
#include <mln/style/style.hpp>
#include <mln/util/run_loop.hpp>

#include <chrono>
#include <mutex>
#include <thread>

using namespace mln;
using namespace mln::style;

namespace {

void pump(util::RunLoop& loop, std::chrono::milliseconds time) {
    const auto end = std::chrono::steady_clock::now() + time;
    while (std::chrono::steady_clock::now() < end) {
        loop.runOnce();
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
}

FeatureCollection tileFeatures(const CanonicalTileID& id) {
    const LatLngBounds bounds(id);
    const double west = bounds.west(), east = bounds.east(), south = bounds.south(), north = bounds.north();
    const double dx = (east - west) / 8, dy = (north - south) / 8;
    FeatureCollection features;
    mapbox::geojson::line_string line;
    line.emplace_back(west, (south + north) / 2);
    line.emplace_back(east, (south + north) / 2);
    features.emplace_back(line);
    mapbox::geojson::polygon polygon{{{west + dx, south + dy},
                                      {east - dx, south + dy},
                                      {east - dx, north - dy},
                                      {west + dx, north - dy},
                                      {west + dx, south + dy}}};
    features.emplace_back(polygon);
    return features;
}

} // namespace

// A reused drawable must not keep the tile list it was built with. That list holds the layouts of all tiles of its
// frame, so it would keep old layouts alive.
TEST(RenderTileLifetime, ReusedDrawablesReleaseOldTileLayouts) {
    // The fetch callback runs on another thread, so its data must outlive the map.
    std::mutex mutex;
    std::vector<CanonicalTileID> requested;
    util::RunLoop loop;
    HeadlessFrontend frontend{{512, 256}, 1};
    Map map(frontend,
            MapObserver::nullObserver(),
            MapOptions().withMapMode(MapMode::Continuous).withSize(frontend.getSize()),
            ResourceOptions().withCachePath(":memory:").withAssetPath("test/fixtures/api/assets"));
    map.getStyle().loadJSON(R"({"version": 8, "sources": {}, "layers": []})");
    // The view shows the two upper z1 tiles.
    map.jumpTo(CameraOptions().withCenter(LatLng{66.5, 0.0}).withZoom(1.0));

    CustomGeometrySource::Options options;
    options.fetchTileFunction = [&](const CanonicalTileID& id) {
        std::lock_guard lock(mutex);
        requested.push_back(id);
    };
    auto custom = std::make_unique<CustomGeometrySource>("custom", options);
    custom->setPrefetchZoomDelta(0);
    map.getStyle().addSource(std::move(custom));
    auto line = std::make_unique<LineLayer>("line", "custom");
    line->setLineWidth(4.0f);
    map.getStyle().addLayer(std::move(line));
    map.getStyle().addLayer(std::make_unique<FillLayer>("fill", "custom"));
    map.getStyle().addLayer(std::make_unique<CircleLayer>("circle", "custom"));
    map.getStyle().addLayer(std::make_unique<HeatmapLayer>("heatmap", "custom"));
    auto extrusion = std::make_unique<FillExtrusionLayer>("extrusion", "custom");
    extrusion->setFillExtrusionHeight(1000.0f);
    map.getStyle().addLayer(std::move(extrusion));
    auto* source = static_cast<CustomGeometrySource*>(map.getStyle().getSource("custom"));

    const auto takeRequests = [&] {
        std::vector<CanonicalTileID> result;
        for (int i = 0; i < 400 && result.size() < 2; ++i) {
            pump(loop, std::chrono::milliseconds(5));
            std::lock_guard lock(mutex);
            result = requested;
        }
        std::lock_guard lock(mutex);
        requested.clear();
        return result;
    };
    const auto stats = [&] {
        gfx::BackendScope scope{*frontend.getBackend()};
        return frontend.getBackend()->getContext().renderingStats();
    };
    const auto settle = [&] {
        pump(loop, std::chrono::milliseconds(500));
        map.triggerRepaint();
        pump(loop, std::chrono::milliseconds(200));
    };

    auto tiles = takeRequests();
    ASSERT_EQ(2u, tiles.size());
    for (const auto& id : tiles) source->setTileData(id, tileFeatures(id));
    settle();
    const int buffers = stats().numBuffers;
    const int vertexBytes = stats().memVertexBuffers;
    ASSERT_GT(vertexBytes, 0);

    // New data for both tiles at once.
    source->invalidateRegion(LatLngBounds::world());
    tiles = takeRequests();
    ASSERT_EQ(2u, tiles.size());
    for (const auto& id : tiles) source->setTileData(id, tileFeatures(id));
    settle();
    EXPECT_EQ(vertexBytes, stats().memVertexBuffers);
    EXPECT_EQ(buffers, stats().numBuffers);

    // New data for one tile, then some frames later for the other one.
    source->invalidateRegion(LatLngBounds::world());
    tiles = takeRequests();
    ASSERT_EQ(2u, tiles.size());
    source->setTileData(tiles[0], tileFeatures(tiles[0]));
    pump(loop, std::chrono::milliseconds(500));
    source->setTileData(tiles[1], tileFeatures(tiles[1]));
    settle();
    EXPECT_EQ(vertexBytes, stats().memVertexBuffers);
    EXPECT_EQ(buffers, stats().numBuffers);
}
