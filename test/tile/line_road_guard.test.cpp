#include <mln/test/util.hpp>
#include <mln/test/fake_file_source.hpp>

#include <mln/actor/scheduler.hpp>
#include <mln/annotation/annotation_manager.hpp>
#include <mln/gfx/backend_scope.hpp>
#include <mln/gfx/headless_backend.hpp>
#include <mln/map/transform.hpp>
#include <mln/renderer/bucket.hpp>
#include <mln/renderer/buckets/line_bucket.hpp>
#include <mln/renderer/image_manager.hpp>
#include <mln/renderer/tile_parameters.hpp>
#include <mln/style/custom_tile_loader.hpp>
#include <mln/style/expression/dsl.hpp>
#include <mln/style/layers/line_layer.hpp>
#include <mln/style/layers/line_layer_impl.hpp>
#include <mln/style/style.hpp>
#include <mln/text/glyph_manager.hpp>
#include <mln/tile/custom_geometry_tile.hpp>
#include <mln/util/geo.hpp>
#include <mln/util/run_loop.hpp>
#include <mln/util/timer.hpp>

#include <map>
#include <memory>
#include <sstream>
#include <string>
#include <vector>

using namespace mln;
using namespace mln::style;

namespace {

class GuardTileTest {
public:
    util::SimpleIdentity uniqueID;
    std::shared_ptr<FileSource> fileSource = std::make_shared<FakeFileSource>();
    TransformState transformState;
    util::RunLoop loop;
    AnnotationManager annotationManager{style};
    std::shared_ptr<ImageManager> imageManager = ImageManager::create();
    std::shared_ptr<GlyphManager> glyphManager = std::make_shared<GlyphManager>();

    TileParameters tileParameters;
    style::Style style;

    GuardTileTest()
        : tileParameters{.pixelRatio = 1.0,
                         .debugOptions = MapDebugOptions(),
                         .transformState = transformState,
                         .fileSource = fileSource,
                         .mode = MapMode::Continuous,
                         .annotationManager = annotationManager.makeWeakPtr(),
                         .imageManager = imageManager,
                         .glyphManager = glyphManager,
                         .prefetchZoomDelta = 0,
                         .threadPool = {Scheduler::GetBackground(), uniqueID},
                         .dynamicTextureAtlas = nullptr,
                         .geometryTileZoomState = {},
                         .traceEvaluationZoom = {}},
          style{fileSource, 1, tileParameters.threadPool} {}

    template <class Predicate>
    bool waitUntil(const Predicate& complete) {
        if (complete()) return true;
        util::Timer timeout;
        timeout.start(Seconds(5), Duration::zero(), [&] { loop.stop(); });
        util::Timer poll;
        poll.start(Milliseconds(1), Milliseconds(1), [&] {
            if (complete()) {
                loop.stop();
                poll.stop();
            }
        });
        loop.run();
        return complete();
    }
};

struct InspectableTile : CustomGeometryTile {
    using CustomGeometryTile::CustomGeometryTile;
    using GeometryTile::getLayerRenderData;
};

const CanonicalTileID tileID(13, 4573, 2697);

// A guard table like the app writes it: the tile rect with a halo of half a tile, then one guard point.
std::string guardTable() {
    const LatLngBounds bounds(tileID);
    const double halfWidth = (bounds.east() - bounds.west()) / 2;
    const double halfHeight = (bounds.north() - bounds.south()) / 2;
    std::ostringstream table;
    table.precision(17);
    table << '[' << bounds.west() - halfWidth << ',' << bounds.south() - halfHeight << ',' << bounds.east() + halfWidth
          << ',' << bounds.north() + halfHeight << ',' << bounds.center().longitude() << ','
          << bounds.center().latitude() << ']';
    return table.str();
}

FeatureCollection roads() {
    const LatLngBounds bounds(tileID);
    const double width = bounds.east() - bounds.west();
    const double lat = bounds.center().latitude();
    FeatureCollection features;
    const auto add = [&](const char* kind, double y, const std::string& table) {
        auto& road = features.emplace_back(mapbox::geometry::line_string<double>{{bounds.west() + width / 4, lat + y},
                                                                                 {bounds.east() - width / 4, lat + y}});
        road.properties["kind"] = std::string(kind);
        if (!table.empty()) road.properties["road_composite_guards"] = table;
    };
    add("plain", 0.0, "");
    add("tabled", 0.001, guardTable());
    add("tabled", 0.002, "");
    add("broken", 0.003, "[1,2,3]");
    return features;
}

// One filter object per kind, two filters built apart do not compare equal.
const Filter& kindFilter(const std::string& kind) {
    static std::map<std::string, Filter> filters;
    auto it = filters.find(kind);
    if (it == filters.end()) {
        using namespace expression::dsl;
        it = filters.emplace(kind, Filter(eq(get("kind"), literal(kind.c_str())))).first;
    }
    return it->second;
}

std::unique_ptr<LineLayer> roadLayer(const char* id, const char* kind, bool composite) {
    auto layer = std::make_unique<LineLayer>(id, "source");
    layer->setFilter(kindFilter(kind));
    layer->setLineRoadComposite(composite);
    return layer;
}

// The app guard width: a zoom curve that never reaches 0.
PropertyValue<float> appGuardWidth() {
    using namespace expression::dsl;
    return PropertyExpression<float>(interpolate(linear(), zoom(), 5.0, literal(2.0), 18.0, literal(40.0)));
}

} // namespace

TEST(LineRoadGuard, GuardedCompositeWithoutTableHasNoBucket) {
    auto backend = gfx::HeadlessBackend::Create();
    gfx::BackendScope backendScope{*backend->getRendererBackend()};
    GuardTileTest test;
    CustomTileLoader loader(nullptr, nullptr);
    auto mailbox = std::make_shared<Mailbox>(*Scheduler::GetCurrent());
    ActorRef<CustomTileLoader> loaderActor(loader, mailbox);
    InspectableTile tile(OverscaledTileID(tileID.z, tileID.x, tileID.y),
                         "source",
                         test.tileParameters,
                         makeMutable<CustomGeometrySource::TileOptions>(),
                         loaderActor);

    auto guarded = roadLayer("guarded", "plain", true);
    guarded->setLineRoadGuardWidth(appGuardWidth());
    // Same layout and filter as `guarded`, but no guard, so the two never share a bucket.
    auto unguarded = roadLayer("unguarded", "plain", true);
    unguarded->setLineRoadGuardWidth(0.0f);
    auto tabled = roadLayer("tabled", "tabled", true);
    tabled->setLineRoadGuardWidth(14.0f);
    auto broken = roadLayer("broken", "broken", true);
    broken->setLineRoadGuardWidth(14.0f);
    // A curve that reaches 0 still counts as a guard, the app never uses one.
    auto zeroCurve = roadLayer("zero-curve", "broken", true);
    zeroCurve->setLineRoadGuardWidth(
        PropertyExpression<float>(expression::dsl::interpolate(expression::dsl::linear(),
                                                               expression::dsl::zoom(),
                                                               5.0,
                                                               expression::dsl::literal(0.0),
                                                               18.0,
                                                               expression::dsl::literal(40.0))));
    // Without the property the guard width is 0.
    auto defaulted = roadLayer("defaulted", "broken", true);
    auto line = roadLayer("line", "plain", false);
    line->setLineRoadGuardWidth(14.0f);

    std::vector<Immutable<LayerProperties>> layers;
    for (const auto* layer :
         {guarded.get(), unguarded.get(), tabled.get(), broken.get(), zeroCurve.get(), defaulted.get(), line.get()}) {
        layers.push_back(makeMutable<LineLayerProperties>(staticImmutableCast<LineLayer::Impl>(layer->baseImpl)));
    }
    tile.setLayers(layers);
    tile.setTileData(CustomGeometryTile::processTileData(roads(), tileID, {}));
    ASSERT_TRUE(test.waitUntil([&] { return tile.isComplete(); }));

    EXPECT_EQ(nullptr, tile.getLayerRenderData(*guarded->baseImpl));
    EXPECT_EQ(nullptr, tile.getLayerRenderData(*broken->baseImpl));
    EXPECT_EQ(nullptr, tile.getLayerRenderData(*zeroCurve->baseImpl));

    auto& context = backend->getRendererBackend()->getContext();
    const auto bucketOf = [&](const LineLayer& layer) -> LineBucket* {
        auto* data = tile.getLayerRenderData(*layer.baseImpl);
        return data && data->bucket && data->bucket->hasData() ? static_cast<LineBucket*>(data->bucket.get()) : nullptr;
    };
    // The table is on one of the two tabled roads, the bucket draws both.
    auto* withTable = bucketOf(*tabled);
    ASSERT_TRUE(withTable);
    EXPECT_TRUE(withTable->hasRoadGuardTable());
    EXPECT_TRUE(withTable->prepareRoadGuardImage(context));
    for (const auto* layer : {unguarded.get(), defaulted.get(), line.get()}) {
        auto* bucket = bucketOf(*layer);
        ASSERT_TRUE(bucket) << layer->getID();
        EXPECT_FALSE(bucket->hasRoadGuardTable()) << layer->getID();
    }
}

TEST(LineRoadGuard, GuardIsPartOfTheLayoutDifference) {
    auto guarded = roadLayer("road", "plain", true);
    guarded->setLineRoadGuardWidth(appGuardWidth());
    auto wider = roadLayer("road", "plain", true);
    wider->setLineRoadGuardWidth(30.0f);
    auto unguarded = roadLayer("road", "plain", true);
    unguarded->setLineRoadGuardWidth(0.0f);
    auto defaulted = roadLayer("road", "plain", true);

    const auto& guardedImpl = static_cast<const LineLayer::Impl&>(*guarded->baseImpl);
    EXPECT_TRUE(guardedImpl.hasRoadGuard());
    EXPECT_FALSE(static_cast<const LineLayer::Impl&>(*unguarded->baseImpl).hasRoadGuard());
    EXPECT_FALSE(static_cast<const LineLayer::Impl&>(*defaulted->baseImpl).hasRoadGuard());
    EXPECT_FALSE(guardedImpl.hasLayoutDifference(*wider->baseImpl));
    EXPECT_TRUE(guardedImpl.hasLayoutDifference(*unguarded->baseImpl));
    EXPECT_FALSE(unguarded->baseImpl->hasLayoutDifference(*defaulted->baseImpl));
}
