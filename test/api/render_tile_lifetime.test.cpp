#include <mln/test/util.hpp>

#include <mln/gfx/backend_scope.hpp>
#include <mln/gfx/context.hpp>
#include <mln/gfx/headless_frontend.hpp>
#include <mln/map/map.hpp>
#include <mln/map/map_options.hpp>
#include <mln/renderer/line_traffic_code.hpp>
#include <mln/renderer/renderer.hpp>
#include <mln/storage/resource_options.hpp>
#include <mln/style/layers/circle_layer.hpp>
#include <mln/style/layers/fill_extrusion_layer.hpp>
#include <mln/style/layers/fill_layer.hpp>
#include <mln/style/layers/heatmap_layer.hpp>
#include <mln/style/layers/line_layer.hpp>
#include <mln/style/sources/custom_geometry_source.hpp>
#include <mln/style/style.hpp>
#include <mln/util/run_loop.hpp>

#include <algorithm>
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

namespace {

// One road through the view center, across the whole tile.
FeatureCollection roadFeature(const CanonicalTileID& id, uint64_t featureId, double latitude) {
    const LatLngBounds bounds(id);
    mapbox::geojson::line_string line;
    line.emplace_back(bounds.west(), latitude);
    line.emplace_back(bounds.east(), latitude);
    FeatureCollection features;
    features.emplace_back(line);
    features.back().id = featureId;
    return features;
}

struct ParentRun {
    int fallbackBuffers;
    int fallbackMemory;
    int buffers;
    int memory;
};

// The parent is drawn while its child has no data, then the child draws and the parent is only kept for prefetch.
ParentRun drawParentThenChild(bool withCodes) {
    std::mutex mutex;
    std::vector<CanonicalTileID> requested;
    util::RunLoop loop;
    HeadlessFrontend frontend{{512, 256}, 1};
    Map map(frontend,
            MapObserver::nullObserver(),
            MapOptions().withMapMode(MapMode::Continuous).withSize(frontend.getSize()),
            ResourceOptions().withCachePath(":memory:").withAssetPath("test/fixtures/api/assets"));
    map.getStyle().loadJSON(R"({"version": 8, "sources": {}, "layers": []})");
    // The view lies inside the z2 tile 2/1/0, the prefetch tile is its parent 1/0/0.
    const LatLng center{79.17, -45.0};
    map.jumpTo(CameraOptions().withCenter(center).withZoom(2.5));

    CustomGeometrySource::Options options;
    options.fetchTileFunction = [&](const CanonicalTileID& id) {
        std::lock_guard lock(mutex);
        requested.push_back(id);
    };
    auto custom = std::make_unique<CustomGeometrySource>("custom", options);
    custom->setPrefetchZoomDelta(1);
    map.getStyle().addSource(std::move(custom));
    auto line = std::make_unique<LineLayer>("line", "custom");
    line->setLineWidth(4.0f);
    line->setLineTrafficRole(1.0f);
    map.getStyle().addLayer(std::move(line));
    auto* source = static_cast<CustomGeometrySource*>(map.getStyle().getSource("custom"));

    const CanonicalTileID parent{1, 0, 0};
    const CanonicalTileID child{2, 1, 0};
    const auto wasRequested = [&](const CanonicalTileID& id) {
        std::lock_guard lock(mutex);
        return std::find(requested.begin(), requested.end(), id) != requested.end();
    };
    for (int i = 0; i < 400 && !(wasRequested(parent) && wasRequested(child)); ++i) {
        pump(loop, std::chrono::milliseconds(5));
    }
    EXPECT_TRUE(wasRequested(parent));
    EXPECT_TRUE(wasRequested(child));
    const auto stats = [&] {
        gfx::BackendScope scope{*frontend.getBackend()};
        return frontend.getBackend()->getContext().renderingStats();
    };
    const auto settle = [&] {
        pump(loop, std::chrono::milliseconds(500));
        map.triggerRepaint();
        pump(loop, std::chrono::milliseconds(200));
        map.triggerRepaint();
        pump(loop, std::chrono::milliseconds(200));
    };

    source->setTileData(parent, roadFeature(parent, 100, center.latitude()));
    if (withCodes) {
        frontend.getRenderer()->setFeatureState(
            "custom", std::nullopt, "100", {{lineTrafficCodeStateKey, uint64_t{34}}});
    }
    settle();
    ParentRun result{};
    result.fallbackBuffers = stats().numVertexBuffers;
    result.fallbackMemory = stats().memVertexBuffers;

    source->setTileData(child, roadFeature(child, 200, center.latitude()));
    settle();
    result.buffers = stats().numVertexBuffers;
    result.memory = stats().memVertexBuffers;
    return result;
}

} // namespace

// A prefetch parent drawn as a fallback gets traffic codes. Once it is only kept, its codes and path distance
// buffers go, so the memory equals a run without codes.
TEST(RenderTileLifetime, PrefetchParentDropsTrafficCodesWhenNotDrawn) {
    const auto with = drawParentThenChild(true);
    const auto without = drawParentThenChild(false);
    EXPECT_EQ(without.fallbackBuffers + 2, with.fallbackBuffers);
    EXPECT_GT(with.fallbackMemory, without.fallbackMemory);
    EXPECT_EQ(without.buffers, with.buffers);
    EXPECT_EQ(without.memory, with.memory);
}
