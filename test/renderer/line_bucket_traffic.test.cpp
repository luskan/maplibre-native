#include <mln/test/util.hpp>

#include <mln/renderer/buckets/debug_bucket.hpp>
#include <mln/renderer/buckets/line_bucket.hpp>
#include <mln/renderer/line_traffic_code.hpp>
#include <mln/renderer/render_tile.hpp>
#include <mln/renderer/source_state.hpp>
#include <mln/renderer/tile_render_data.hpp>
#include <mln/tile/tile.hpp>
#include <mln/test/stub_geometry_tile_feature.hpp>

using namespace mln;

namespace {

class EmptyLayer final : public GeometryTileLayer {
public:
    std::size_t featureCount() const override { return 0; }
    std::unique_ptr<GeometryTileFeature> getFeature(std::size_t) const override { return nullptr; }
    std::string getName() const override { return "roads"; }
};

struct Road {
    FeatureIdentifier id;
    GeometryCoordinates line;
};

GeometryCoordinates line(int16_t y) {
    return {{0, y}, {100, y}, {200, static_cast<int16_t>(y + 50)}};
}

std::unique_ptr<LineBucket> makeBucket(float role, const std::vector<Road>& roads) {
    LineBucket::PossiblyEvaluatedLayoutProperties layout;
    layout.get<style::LineTrafficRole>() = role;
    auto bucket = std::make_unique<LineBucket>(
        layout, std::map<std::string, Immutable<style::LayerProperties>>{}, 10.0f, 1);
    std::size_t index = 0;
    for (const auto& road : roads) {
        const GeometryCollection geometry{road.line};
        bucket->addFeature(StubGeometryTileFeature{road.id, FeatureType::LineString, geometry.clone(), {}},
                           geometry,
                           {},
                           PatternLayerMap(),
                           index++,
                           CanonicalTileID(10, 0, 0));
    }
    bucket->layoutDone();
    return bucket;
}

FeatureState code(uint64_t value) {
    return {{lineTrafficCodeStateKey, value}};
}

void apply(LineBucket& bucket, const FeatureStates& states, FeatureStateUpdate update) {
    static const EmptyLayer layer;
    bucket.update(states, layer, "roads", {}, update);
}

// Codes of every vertex, an empty vector when the bucket has no code vector.
std::vector<float> codes(const LineBucket& bucket) {
    return bucket.trafficCodes ? bucket.trafficCodes->vector() : std::vector<float>{};
}

// Expected codes when each entry of `byId` covers its vertex ranges in the table.
std::vector<float> expected(const LineBucket& bucket, const std::map<uint64_t, float>& byId) {
    std::vector<float> result(bucket.vertices.elements(), 0.f);
    for (const auto& [id, value] : byId) {
        for (const auto& entry : bucket.trafficRanges.find(id)) {
            std::fill(result.begin() + entry.start, result.begin() + entry.end, value);
        }
    }
    return result;
}

// Pretends the code vector reached the GPU, so later changes are tracked as byte ranges.
void markUploaded(LineBucket& bucket) {
    ASSERT_TRUE(bucket.trafficCodes);
    if (bucket.trafficCodes->getBuffer()) {
        bucket.trafficCodes->recordBufferUpdate();
    } else {
        bucket.trafficCodes->setBuffer(std::make_unique<gfx::VertexBufferBase>());
    }
}

class ForwardingTile final : public Tile {
public:
    ForwardingTile(const OverscaledTileID& id_, LineBucket& bucket_)
        : Tile(Kind::Geometry, id_, "source"),
          bucket(bucket_) {}
    std::unique_ptr<TileRenderData> createRenderData() override { return nullptr; }
    void cancel() override {}
    bool layerPropertiesUpdated(const Immutable<style::LayerProperties>&) override { return false; }
    void setFeatureState(const LayerFeatureStates& states, FeatureStateUpdate update) override {
        // Same rule as GeometryTile: a delta without the source layer skips the bucket.
        static const FeatureStates empty;
        const auto entry = states.find("");
        if (entry == states.end() && update == FeatureStateUpdate::Delta) return;
        apply(bucket, entry == states.end() ? empty : entry->second, update);
    }

private:
    LineBucket& bucket;
};

void renderFrame(SourceFeatureState& state, Tile& tile) {
    std::vector<RenderTile> renderTiles;
    renderTiles.emplace_back(tile.id.toUnwrapped(), tile);
    state.coalesceChanges(renderTiles);
}

} // namespace

TEST(LineBucketTraffic, EntriesNeedARoleAndAnUnsignedId) {
    const std::vector<Road> roads{{FeatureIdentifier(uint64_t{7}), line(0)},
                                  {FeatureIdentifier(std::string("8")), line(100)},
                                  {FeatureIdentifier(int64_t{-3}), line(200)},
                                  {FeatureIdentifier(9.0), line(300)},
                                  {FeatureIdentifier(), line(400)}};

    const auto none = makeBucket(0, roads);
    EXPECT_TRUE(none->trafficRanges.empty());
    EXPECT_FALSE(none->pathDistances);
    apply(*none, {{"7", code(17)}}, FeatureStateUpdate::Snapshot);
    EXPECT_FALSE(none->trafficCodes);

    const auto profile = makeBucket(1, roads);
    ASSERT_EQ(1u, profile->trafficRanges.size());
    EXPECT_EQ(7u, profile->trafficRanges.all()[0].id);
    EXPECT_TRUE(profile->pathDistances);

    const auto hidden = makeBucket(2, roads);
    EXPECT_EQ(1u, hidden->trafficRanges.size());
    EXPECT_FALSE(hidden->pathDistances);

    // Ids that are not in the table do not create a code vector.
    apply(*profile, {{"8", code(17)}, {"-3", code(17)}, {"9", code(17)}}, FeatureStateUpdate::Delta);
    EXPECT_FALSE(profile->trafficCodes);
}

TEST(LineBucketTraffic, TableIsSortedWithOneEntryPerRoadPart) {
    const auto bucket = makeBucket(1,
                                   {{FeatureIdentifier(uint64_t{30}), line(0)},
                                    {FeatureIdentifier(uint64_t{10}), line(100)},
                                    {FeatureIdentifier(uint64_t{20}), line(200)},
                                    {FeatureIdentifier(uint64_t{10}), line(300)},
                                    {FeatureIdentifier(uint64_t{40}), line(400)}});
    const auto entries = bucket->trafficRanges.all();
    ASSERT_EQ(5u, entries.size());
    // Five entries grow the vector to a capacity of eight, finish() gives back the spare part.
    EXPECT_EQ(16u, sizeof(FeatureRangeTable::Entry));
    EXPECT_EQ(5u * 16u, bucket->trafficRanges.bytes());
    EXPECT_EQ((std::vector<uint64_t>{10, 10, 20, 30, 40}),
              (std::vector<uint64_t>{entries[0].id, entries[1].id, entries[2].id, entries[3].id, entries[4].id}));

    // The two parts of road 10 keep their own ranges, in vertex order. Roads were added as 30, 10, 20, 10, 40.
    const auto parts = bucket->trafficRanges.find(10);
    ASSERT_EQ(2u, parts.size());
    const auto first = bucket->trafficRanges.find(30)[0];
    const auto middle = bucket->trafficRanges.find(20)[0];
    const auto last = bucket->trafficRanges.find(40)[0];
    EXPECT_EQ(0u, first.start);
    EXPECT_EQ(first.end, parts[0].start);
    EXPECT_EQ(parts[0].end, middle.start);
    EXPECT_EQ(middle.end, parts[1].start);
    EXPECT_EQ(parts[1].end, last.start);
    EXPECT_EQ(bucket->vertices.elements(), last.end);
    std::size_t covered = 0;
    for (const auto& entry : entries) {
        EXPECT_LT(entry.start, entry.end);
        covered += entry.end - entry.start;
    }
    EXPECT_EQ(bucket->vertices.elements(), covered);
    EXPECT_TRUE(bucket->trafficRanges.find(15).empty());

    // Layout builds no code vector.
    EXPECT_FALSE(bucket->trafficCodes);
}

TEST(LineBucketTraffic, CodeVectorLivesWhileARangeHasACode) {
    const auto bucket = makeBucket(1,
                                   {{FeatureIdentifier(uint64_t{10}), line(0)},
                                    {FeatureIdentifier(uint64_t{20}), line(100)},
                                    {FeatureIdentifier(uint64_t{10}), line(200)}});

    // Delta: set, change and removal.
    apply(*bucket, {{"10", code(17)}}, FeatureStateUpdate::Delta);
    ASSERT_TRUE(bucket->trafficCodes);
    EXPECT_EQ(bucket->vertices.elements(), bucket->trafficCodes->elements());
    EXPECT_EQ(expected(*bucket, {{10, 17}}), codes(*bucket));
    const auto* vector = bucket->trafficCodes.get();

    apply(*bucket, {{"10", code(273)}, {"20", code(18)}}, FeatureStateUpdate::Delta);
    EXPECT_EQ(vector, bucket->trafficCodes.get());
    EXPECT_EQ(expected(*bucket, {{10, 273}, {20, 18}}), codes(*bucket));

    apply(*bucket, {{"10", {}}}, FeatureStateUpdate::Delta);
    EXPECT_EQ(expected(*bucket, {{20, 18}}), codes(*bucket));

    // A state without the code key counts as no code.
    apply(*bucket, {{"20", {{"other", uint64_t{5}}}}}, FeatureStateUpdate::Delta);
    EXPECT_FALSE(bucket->trafficCodes);

    // Snapshot: stale codes go back to 0, the last one drops the vector.
    apply(*bucket, {{"10", code(17)}}, FeatureStateUpdate::Snapshot);
    EXPECT_EQ(expected(*bucket, {{10, 17}}), codes(*bucket));
    apply(*bucket, {{"20", code(18)}, {"99", code(1)}}, FeatureStateUpdate::Snapshot);
    EXPECT_EQ(expected(*bucket, {{20, 18}}), codes(*bucket));
    apply(*bucket, {}, FeatureStateUpdate::Snapshot);
    EXPECT_FALSE(bucket->trafficCodes);
}

TEST(LineBucketTraffic, LargeStateMapsWalkTheTable) {
    const auto bucket = makeBucket(1,
                                   {{FeatureIdentifier(uint64_t{10}), line(0)},
                                    {FeatureIdentifier(uint64_t{20}), line(100)},
                                    {FeatureIdentifier(uint64_t{10}), line(200)}});
    FeatureStates states;
    for (uint64_t id = 1000; id < 1300; ++id) {
        states.emplace(std::to_string(id), code(1));
    }
    states.emplace("10", code(17));
    apply(*bucket, states, FeatureStateUpdate::Snapshot);
    EXPECT_EQ(expected(*bucket, {{10, 17}}), codes(*bucket));

    states.erase("10");
    states.emplace("20", code(18));
    apply(*bucket, states, FeatureStateUpdate::Delta);
    EXPECT_EQ(expected(*bucket, {{10, 17}, {20, 18}}), codes(*bucket));

    states.erase("20");
    apply(*bucket, states, FeatureStateUpdate::Snapshot);
    EXPECT_FALSE(bucket->trafficCodes);
}

TEST(LineBucketTraffic, HiddenRoleStoresNegativeCodes) {
    const auto bucket = makeBucket(
        2, {{FeatureIdentifier(uint64_t{10}), line(0)}, {FeatureIdentifier(uint64_t{20}), line(100)}});
    apply(*bucket, {{"10", code(17)}}, FeatureStateUpdate::Snapshot);
    EXPECT_EQ(expected(*bucket, {{10, -17}}), codes(*bucket));
    apply(*bucket, {{"10", {}}}, FeatureStateUpdate::Delta);
    EXPECT_FALSE(bucket->trafficCodes);
}

TEST(LineBucketTraffic, UnchangedOrUnknownStatesWriteNothing) {
    const auto bucket = makeBucket(1,
                                   {{FeatureIdentifier(uint64_t{10}), line(0)},
                                    {FeatureIdentifier(uint64_t{20}), line(100)},
                                    {FeatureIdentifier(uint64_t{30}), line(200)}});
    const FeatureStates states{{"10", code(17)}, {"20", code(18)}};
    apply(*bucket, states, FeatureStateUpdate::Snapshot);
    markUploaded(*bucket);
    const auto* vector = bucket->trafficCodes.get();
    const auto modified = bucket->trafficCodes->getLastModified();

    // The same values again, also once per layer of a shared bucket, and ids that are not on the tile.
    apply(*bucket, states, FeatureStateUpdate::Snapshot);
    apply(*bucket, states, FeatureStateUpdate::Delta);
    apply(*bucket, {{"99", code(5)}, {"abc", code(5)}, {"", code(5)}, {"40", code(5)}}, FeatureStateUpdate::Delta);
    // One state against three entries goes through the id parser, only the plain decimal form matches.
    for (const std::string id : {"010", "+10", " 10", "10 ", "-10", "1e1", "18446744073709551626"}) {
        apply(*bucket, {{id, code(5)}}, FeatureStateUpdate::Delta);
    }
    // Codes out of range and negative codes count as no code.
    apply(*bucket, {{"30", code(uint64_t{1} << 40)}}, FeatureStateUpdate::Delta);
    apply(*bucket, {{"30", {{lineTrafficCodeStateKey, int64_t{-4}}}}}, FeatureStateUpdate::Delta);
    EXPECT_EQ(vector, bucket->trafficCodes.get());
    EXPECT_EQ(modified, bucket->trafficCodes->getLastModified());
    EXPECT_TRUE(bucket->trafficCodes->getModifiedBytes().empty());
    EXPECT_EQ(expected(*bucket, {{10, 17}, {20, 18}}), codes(*bucket));
}

TEST(LineBucketTraffic, ChangesMarkTheBytesOfTheirRanges) {
    const auto bucket = makeBucket(1,
                                   {{FeatureIdentifier(uint64_t{10}), line(0)},
                                    {FeatureIdentifier(uint64_t{20}), line(100)},
                                    {FeatureIdentifier(uint64_t{30}), line(200)},
                                    {FeatureIdentifier(uint64_t{40}), line(300)}});
    apply(*bucket, {{"10", code(1)}, {"20", code(1)}, {"30", code(1)}, {"40", code(1)}}, FeatureStateUpdate::Snapshot);
    markUploaded(*bucket);

    const auto range = [&](uint64_t id) {
        return bucket->trafficRanges.find(id)[0];
    };
    apply(*bucket, {{"20", code(2)}}, FeatureStateUpdate::Delta);
    auto bytes = bucket->trafficCodes->getModifiedBytes();
    EXPECT_EQ(range(20).start * sizeof(float), bytes.begin);
    EXPECT_EQ(range(20).end * sizeof(float), bytes.end);

    markUploaded(*bucket);
    apply(*bucket, {{"10", code(3)}, {"40", code(3)}}, FeatureStateUpdate::Delta);
    bytes = bucket->trafficCodes->getModifiedBytes();
    EXPECT_EQ(range(10).start * sizeof(float), bytes.begin);
    EXPECT_EQ(range(40).end * sizeof(float), bytes.end);
    EXPECT_EQ(expected(*bucket, {{10, 3}, {20, 2}, {30, 1}, {40, 3}}), codes(*bucket));
}

// Removals are applied after changes, so a removal and a new value before one render lose the value.
// The app waits one frame after removals, upstream #4835 would fix it.
TEST(LineBucketTraffic, RemovalAndSetBeforeOneRenderLoseTheSet) {
    const auto bucket = makeBucket(
        1, {{FeatureIdentifier(uint64_t{10}), line(0)}, {FeatureIdentifier(uint64_t{20}), line(100)}});
    SourceFeatureState state;
    ForwardingTile tile({10, 0, 0}, *bucket);
    state.updateState(std::nullopt, "10", code(17));
    renderFrame(state, tile);
    EXPECT_EQ(expected(*bucket, {{10, 17}}), codes(*bucket));

    state.removeState(std::nullopt, std::string("10"), std::string(lineTrafficCodeStateKey));
    state.updateState(std::nullopt, "10", code(18));
    renderFrame(state, tile);
    EXPECT_FALSE(bucket->trafficCodes);

    // With a render between the removal and the new value the value arrives.
    state.updateState(std::nullopt, "10", code(18));
    renderFrame(state, tile);
    EXPECT_EQ(expected(*bucket, {{10, 18}}), codes(*bucket));
    state.removeState(std::nullopt, std::string("10"), std::string(lineTrafficCodeStateKey));
    renderFrame(state, tile);
    EXPECT_FALSE(bucket->trafficCodes);
    state.updateState(std::nullopt, "10", code(19));
    renderFrame(state, tile);
    EXPECT_EQ(expected(*bucket, {{10, 19}}), codes(*bucket));
}

// A tile that is not drawn drops its codes. The tile then gets a snapshot, which builds them again.
TEST(LineBucketTraffic, ReleaseDropsTheCodesUntilTheNextSnapshot) {
    const auto bucket = makeBucket(1,
                                   {{FeatureIdentifier(uint64_t{10}), line(0)},
                                    {FeatureIdentifier(uint64_t{20}), line(100)},
                                    {FeatureIdentifier(uint64_t{10}), line(200)}});
    EXPECT_FALSE(bucket->releaseFeatureStateData());

    const FeatureStates states{{"10", code(17)}, {"20", code(18)}};
    apply(*bucket, states, FeatureStateUpdate::Snapshot);
    ASSERT_TRUE(bucket->trafficCodes);
    // A drawable that still holds the codes keeps drawing them until it is removed.
    const auto drawable = bucket->trafficCodes;
    EXPECT_TRUE(bucket->releaseFeatureStateData());
    EXPECT_FALSE(bucket->trafficCodes);
    EXPECT_EQ(expected(*bucket, {{10, 17}, {20, 18}}), drawable->vector());
    // A second release, for example by the other layer of a shared bucket, finds nothing.
    EXPECT_FALSE(bucket->releaseFeatureStateData());

    apply(*bucket, states, FeatureStateUpdate::Snapshot);
    ASSERT_TRUE(bucket->trafficCodes);
    EXPECT_NE(drawable.get(), bucket->trafficCodes.get());
    EXPECT_EQ(expected(*bucket, {{10, 17}, {20, 18}}), codes(*bucket));
    // The count of ranges with a code starts again from 0, so removing all codes drops the vector.
    apply(*bucket, {{"10", {}}, {"20", {}}}, FeatureStateUpdate::Delta);
    EXPECT_FALSE(bucket->trafficCodes);

    const auto hidden = makeBucket(2, {{FeatureIdentifier(uint64_t{10}), line(0)}});
    apply(*hidden, {{"10", code(17)}}, FeatureStateUpdate::Snapshot);
    EXPECT_TRUE(hidden->releaseFeatureStateData());
    EXPECT_FALSE(hidden->trafficCodes);
}

// The path distances stay on the CPU, their GL buffer goes only when no drawable uses the vector.
TEST(LineBucketTraffic, ReleaseFreesThePathDistanceBufferWithoutOtherHolders) {
    const auto bucket = makeBucket(1, {{FeatureIdentifier(uint64_t{10}), line(0)}});
    ASSERT_TRUE(bucket->pathDistances);
    const auto distances = bucket->pathDistances->vector();
    ASSERT_EQ(bucket->vertices.elements(), distances.size());
    EXPECT_FALSE(bucket->releaseFeatureStateData());

    bucket->pathDistances->setBuffer(std::make_unique<gfx::VertexBufferBase>());
    {
        const auto drawable = bucket->pathDistances;
        EXPECT_FALSE(bucket->releaseFeatureStateData());
        EXPECT_TRUE(bucket->pathDistances->getBuffer());
    }
    // Freeing the buffer is not a release of state data, the tile needs no snapshot for it.
    EXPECT_FALSE(bucket->releaseFeatureStateData());
    EXPECT_FALSE(bucket->pathDistances->getBuffer());
    EXPECT_EQ(distances, bucket->pathDistances->vector());
}
