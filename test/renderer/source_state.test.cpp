#include <mln/test/util.hpp>

#include <mln/renderer/buckets/debug_bucket.hpp>
#include <mln/renderer/paint_property_binder.hpp>
#include <mln/renderer/render_tile.hpp>
#include <mln/renderer/source_state.hpp>
#include <mln/renderer/tile_render_data.hpp>
#include <mln/tile/tile.hpp>
#include <mln/style/conversion/json.hpp>
#include <mln/style/conversion/property_value.hpp>
#include <mln/style/layers/line_layer_properties.hpp>
#include <mln/test/stub_geometry_tile_feature.hpp>

#include <cmath>
#include <cstring>
#include <map>

using namespace mln;

namespace {

class StubTile final : public Tile {
public:
    explicit StubTile(const OverscaledTileID& id_)
        : Tile(Kind::Geometry, id_, "source") {}
    std::unique_ptr<TileRenderData> createRenderData() override { return nullptr; }
    void cancel() override {}
    bool layerPropertiesUpdated(const Immutable<style::LayerProperties>&) override { return false; }
    void setFeatureState(const LayerFeatureStates& states, FeatureStateUpdate update) override {
        applied.push_back(states);
        updates.push_back(update);
    }

    std::vector<LayerFeatureStates> applied;
    std::vector<FeatureStateUpdate> updates;
};

template <class T>
style::PropertyExpression<T> lineExpression(const std::string& json) {
    style::conversion::Error error;
    auto value = style::conversion::convertJSON<style::PropertyValue<T>>(json, error, true, false);
    if (!value || !value->isExpression()) throw std::runtime_error(error.message);
    return value->asExpression();
}

class StubLayer final : public GeometryTileLayer {
public:
    std::vector<std::pair<uint64_t, PropertyMap>> features;
    std::size_t featureCount() const override { return features.size(); }
    std::unique_ptr<GeometryTileFeature> getFeature(std::size_t i) const override {
        const auto& [id, properties] = features.at(i);
        return std::make_unique<StubGeometryTileFeature>(FeatureIdentifier(id), FeatureType::LineString,
                                                         GeometryCollection{}, properties);
    }
    std::string getName() const override { return "roads"; }
};

void renderFrame(SourceFeatureState& state, std::initializer_list<StubTile*> tiles) {
    std::vector<RenderTile> renderTiles;
    for (auto* tile : tiles) {
        renderTiles.emplace_back(tile->id.toUnwrapped(), *tile);
    }
    state.coalesceChanges(renderTiles);
}

} // namespace

TEST(SourceFeatureState, CoalesceChanges) {
    SourceFeatureState state;
    StubTile a({1, 0, 0});
    StubTile b({1, 1, 0});
    const std::optional<std::string> layer{"layer"};

    state.updateState(layer, "1", {{"hover", true}});
    renderFrame(state, {&a});
    ASSERT_EQ(1u, a.applied.size());
    EXPECT_EQ(Value(true), a.applied[0]["layer"]["1"]["hover"]);

    // Nothing changed: nothing is applied again.
    renderFrame(state, {&a});
    EXPECT_EQ(1u, a.applied.size());

    // A tile rendered for the first time gets the stored state.
    renderFrame(state, {&a, &b});
    ASSERT_EQ(1u, b.applied.size());
    EXPECT_EQ(Value(true), b.applied[0]["layer"]["1"]["hover"]);
    EXPECT_EQ(1u, a.applied.size());

    // A tile that is up to date gets only the change.
    state.updateState(layer, "2", {{"hover", true}});
    renderFrame(state, {&a});
    ASSERT_EQ(2u, a.applied.size());
    EXPECT_EQ(1u, a.applied[1]["layer"].size());
    EXPECT_EQ(Value(true), a.applied[1]["layer"]["2"]["hover"]);

    // A tile that was not rendered when the state changed gets the whole state.
    renderFrame(state, {&a, &b});
    EXPECT_EQ(2u, a.applied.size());
    ASSERT_EQ(2u, b.applied.size());
    EXPECT_EQ(2u, b.applied[1]["layer"].size());

    // A removal and a change in the same frame both reach the tile.
    state.removeState(layer, std::string("1"), std::nullopt);
    state.updateState(layer, "3", {{"hover", true}});
    renderFrame(state, {&a, &b});
    ASSERT_EQ(3u, a.applied.size());
    EXPECT_TRUE(a.applied[2]["layer"]["1"].empty());
    EXPECT_EQ(Value(true), a.applied[2]["layer"]["3"]["hover"]);
}

// A tile that freed its state data while it was not drawn is back at version 0 and gets the whole state.
TEST(SourceFeatureState, TileAtVersionZeroGetsASnapshot) {
    SourceFeatureState state;
    StubTile a({1, 0, 0});
    const std::optional<std::string> layer{"layer"};

    state.updateState(layer, "1", {{"hover", true}});
    renderFrame(state, {&a});
    renderFrame(state, {&a});
    ASSERT_EQ(1u, a.applied.size());

    // Without changes in the frame.
    a.featureStateVersion = 0;
    renderFrame(state, {&a});
    ASSERT_EQ(2u, a.applied.size());
    EXPECT_EQ(FeatureStateUpdate::Snapshot, a.updates[1]);
    EXPECT_EQ(Value(true), a.applied[1]["layer"]["1"]["hover"]);
    renderFrame(state, {&a});
    EXPECT_EQ(2u, a.applied.size());

    // With a change in the frame.
    a.featureStateVersion = 0;
    state.updateState(layer, "2", {{"hover", true}});
    renderFrame(state, {&a});
    ASSERT_EQ(3u, a.applied.size());
    EXPECT_EQ(FeatureStateUpdate::Snapshot, a.updates[2]);
    EXPECT_EQ(2u, a.applied[2]["layer"].size());
}

TEST(SourceFeatureState, SkipsRepeatedValuesAndPublishesWholeChangedFeature) {
    SourceFeatureState state;
    StubTile a({1, 0, 0});
    StubTile b({1, 1, 0});
    const std::optional<std::string> layer{"roads"};
    state.updateState(layer, "1", {{"along", uint64_t{20}}, {"reverse", uint64_t{30}}});
    state.updateState(layer, "2", {{"along", uint64_t{40}}});
    renderFrame(state, {&a});
    ASSERT_EQ(1u, a.applied.size());

    state.updateState(layer, "1", {{"along", uint64_t{21}}});
    state.updateState(layer, "1", {{"along", uint64_t{20}}});
    renderFrame(state, {&a, &b});
    EXPECT_EQ(1u, a.applied.size());
    ASSERT_EQ(1u, b.applied.size());
    EXPECT_EQ(b.applied.front(), a.applied.front());

    state.updateState(layer, "1", {{"along", uint64_t{21}}});
    state.updateState(layer, "2", {{"along", uint64_t{40}}});
    renderFrame(state, {&a, &b});
    ASSERT_EQ(2u, a.applied.size());
    EXPECT_EQ(1u, a.applied.back().at("roads").size());
    EXPECT_EQ((FeatureState{{"along", uint64_t{21}}, {"reverse", uint64_t{30}}}),
              a.applied.back().at("roads").at("1"));
    EXPECT_EQ(b.applied.back(), a.applied.back());
}

TEST(SourceFeatureState, PreservesTheSignOfZero) {
    SourceFeatureState state;
    StubTile tile({1, 0, 0});
    const std::optional<std::string> layer{"roads"};
    state.updateState(layer, "1", {{"value", 0.0}});
    renderFrame(state, {&tile});
    state.updateState(layer, "1", {{"value", -0.0}});
    renderFrame(state, {&tile});
    ASSERT_EQ(2u, tile.applied.size());
    const auto* value = tile.applied.back().at("roads").at("1").at("value").getDouble();
    ASSERT_NE(nullptr, value);
    EXPECT_TRUE(std::signbit(*value));
}

TEST(SourceFeatureState, RemovesPairsOfPropertiesFromMultipleFeatures) {
    SourceFeatureState state;
    StubTile tile({1, 0, 0});
    const std::optional<std::string> layer{"roads"};
    for (const std::string id : {"1", "2"}) {
        state.updateState(layer, id, {{"left", 20.0}, {"right", 30.0}, {"keep", true}});
    }
    renderFrame(state, {&tile});
    for (const std::string id : {"1", "2"}) {
        state.removeState(layer, id, "left");
        state.removeState(layer, id, "right");
    }
    renderFrame(state, {&tile});
    ASSERT_EQ(2u, tile.applied.size());
    for (const std::string id : {"1", "2"}) {
        EXPECT_EQ((FeatureState{{"keep", true}}), tile.applied.back().at("roads").at(id));
    }
}

TEST(SourceFeatureState, SnapshotsForgetRemovedFeaturesAndLayers) {
    SourceFeatureState state;
    StubTile cached({1, 0, 0});
    StubTile visible({1, 1, 0});
    const std::optional<std::string> expired{"old"};
    const std::optional<std::string> active{"current"};
    state.updateState(expired, "1", {{"color", true}});
    state.updateState(active, "1", {{"color", false}});
    renderFrame(state, {&cached, &visible});

    state.removeState(expired, std::nullopt, std::nullopt);
    renderFrame(state, {&visible});
    EXPECT_EQ(FeatureStateUpdate::Delta, visible.updates.back());
    EXPECT_TRUE(visible.applied.back().at("old").at("1").empty());
    renderFrame(state, {&cached, &visible});
    EXPECT_EQ(FeatureStateUpdate::Snapshot, cached.updates.back());
    EXPECT_FALSE(cached.applied.back().contains("old"));
    EXPECT_EQ((FeatureState{{"color", false}}), cached.applied.back().at("current").at("1"));

    for (unsigned id = 2; id < 1024; ++id) {
        state.removeState(active, std::to_string(id - 1), "color");
        state.updateState(active, std::to_string(id), {{"color", true}});
        renderFrame(state, {});
    }
    renderFrame(state, {&visible});
    EXPECT_EQ(FeatureStateUpdate::Snapshot, visible.updates.back());
    EXPECT_EQ((FeatureStates{{"1023", {{"color", true}}}}), visible.applied.back().at("current"));

    state.removeState(active, "1023", "color");
    renderFrame(state, {&visible});
    renderFrame(state, {&cached});
    EXPECT_EQ(FeatureStateUpdate::Snapshot, cached.updates.back());
    EXPECT_TRUE(cached.applied.back().empty());
}

TEST(SourceFeatureState, CachedPaintResetsOnlyLocalIdsMissingFromSnapshot) {
    FeaturePaintRanges paint;
    const CanonicalTileID tile{1, 0, 0};
    paint.add("1", {0, 0, 4}, tile, {});
    paint.add("1", {0, 8, 12}, tile, {});
    paint.add("2", {1, 4, 8}, tile, {});
    paint.add("3", {2, 12, 16}, tile, {});
    std::vector<std::pair<std::size_t, bool>> applied;
    const auto assign = [&](const auto& ranges, const FeatureState& state) {
        for (const auto& range : ranges) {
            applied.emplace_back(range.start, !state.empty());
        }
    };
    paint.update({{"1", {{"color", true}}}, {"not-on-tile", {{"color", true}}}}, FeatureStateUpdate::Delta, assign);
    EXPECT_EQ((decltype(applied){{0, true}, {8, true}}), applied);
    applied.clear();

    paint.update({{"2", {{"color", true}}}}, FeatureStateUpdate::Snapshot, assign);
    EXPECT_EQ((decltype(applied){{0, false}, {8, false}, {4, true}}), applied);
    applied.clear();

    paint.update({{"2", {}}}, FeatureStateUpdate::Delta, assign);
    EXPECT_EQ((decltype(applied){{4, false}}), applied);
    applied.clear();

    paint.update({}, FeatureStateUpdate::Snapshot, assign);
    EXPECT_TRUE(applied.empty());
}

TEST(SourceFeatureState, LargeSnapshotAndSmallDeltaUpdateAllLocalRanges) {
    FeaturePaintRanges paint;
    const CanonicalTileID tile{1, 0, 0};
    paint.add("road", {0, 0, 4}, tile, {});
    paint.add("other", {1, 4, 8}, tile, {});
    paint.add("road", {2, 8, 12}, tile, {});

    FeatureStates snapshot;
    for (unsigned i = 0; i < 256; ++i) {
        snapshot.emplace(std::to_string(i), FeatureState{{"speed", 10.0}});
    }
    const FeatureState slow{{"speed", 20.0}};
    const FeatureState fast{{"speed", 80.0}};
    snapshot.emplace("road", slow);
    snapshot.emplace("other", fast);
    std::multimap<std::size_t, FeatureState> writes;
    const auto record = [&](const auto& ranges, const FeatureState& state) {
        for (const auto& range : ranges) writes.emplace(range.start, state);
    };

    paint.update(snapshot, FeatureStateUpdate::Snapshot, record);
    EXPECT_EQ((decltype(writes){{0, slow}, {4, fast}, {8, slow}}), writes);
    writes.clear();

    paint.update({{"road", fast}}, FeatureStateUpdate::Delta, record);
    EXPECT_EQ((decltype(writes){{0, fast}, {8, fast}}), writes);
    writes.clear();

    paint.update({}, FeatureStateUpdate::Snapshot, record);
    EXPECT_EQ((decltype(writes){{0, {}}, {4, {}}, {8, {}}}), writes);
}

TEST(SourceFeatureState, LargeUpdatesClearExplicitAndMissingLocalIds) {
    FeaturePaintRanges paint;
    const CanonicalTileID tile{1, 0, 0};
    paint.add("removed", {0, 0, 4}, tile, {});
    paint.add("empty", {1, 4, 8}, tile, {});
    const FeatureState active{{"color", true}};
    std::multimap<std::size_t, FeatureState> writes;
    const auto record = [&](const auto& ranges, const FeatureState& state) {
        for (const auto& range : ranges) writes.emplace(range.start, state);
    };
    paint.update({{"removed", active}, {"empty", active}}, FeatureStateUpdate::Delta, record);
    writes.clear();

    FeatureStates states{{"empty", {}}, {"away1", active}, {"away2", active}};
    paint.update(states, FeatureStateUpdate::Delta, record);
    EXPECT_EQ((decltype(writes){{4, {}}}), writes);
    writes.clear();

    states.erase("empty");
    states.emplace("away3", active);
    paint.update(states, FeatureStateUpdate::Snapshot, record);
    EXPECT_EQ((decltype(writes){{0, {}}}), writes);
    writes.clear();

    paint.update({}, FeatureStateUpdate::Snapshot, record);
    EXPECT_TRUE(writes.empty());
}

TEST(SourceFeatureState, SourceFunctionsKeepOneValuePerVertex) {
    using namespace style;
    LinePaintProperties::PossiblyEvaluated properties;
    properties.get<LineColor>() = PossiblyEvaluatedPropertyValue<Color>(
        lineExpression<Color>(R"(["match",["number",["feature-state","right"],-1],1,"#ff0000","#00ff00"])"));
    properties.get<LineWidth>() = PossiblyEvaluatedPropertyValue<float>(lineExpression<float>(
        R"(["interpolate",["linear"],["zoom"],10,["number",["get","w"],1],12,["*",2,["number",["get","w"],1]]])"));
    properties.get<LineTrafficOrigin>() = PossiblyEvaluatedPropertyValue<float>(
        lineExpression<float>(R"(["number",["feature-state","origin"],0])"));
    PaintPropertyBinders<TypeList<LineColor, LineWidth, LineTrafficOrigin>> binders(properties, 10);
    const auto& buffer = binders.interleavedVertexBuffer;

    // Color and origin are source functions with one value. The width keeps its zoom pair.
    EXPECT_FALSE(binders.get<LineColor>()->isInterpolated());
    EXPECT_TRUE(binders.get<LineWidth>()->isInterpolated());
    EXPECT_FALSE(binders.get<LineTrafficOrigin>()->isInterpolated());
    EXPECT_EQ(0u, binders.get<LineColor>()->vertexOffset);
    EXPECT_EQ(8u, binders.get<LineWidth>()->vertexOffset);
    EXPECT_EQ(16u, binders.get<LineTrafficOrigin>()->vertexOffset);
    EXPECT_EQ(20u, buffer.stride);

    StubLayer layer;
    const CanonicalTileID tile{10, 0, 0};
    layer.features.emplace_back(1, PropertyMap{{"w", 2.0}});
    layer.features.emplace_back(2, PropertyMap{{"w", 4.0}});
    binders.populateVertexVectors(*layer.getFeature(0), 3, 0, {}, {}, tile);
    binders.populateVertexVectors(*layer.getFeature(1), 6, 1, {}, {}, tile);
    ASSERT_EQ(6u, buffer.vertexCount);
    ASSERT_EQ(6u * 20u, buffer.sharedVertexVector->bytes());

    const auto read = [&](std::size_t vertex, std::size_t offset, std::size_t count) {
        std::vector<float> values(count);
        std::memcpy(values.data(), buffer.sharedVertexVector->data() + vertex * buffer.stride + offset,
                    count * sizeof(float));
        return values;
    };
    const auto pair = [](const std::array<float, 2>& value) { return std::vector<float>{value[0], value[1]}; };
    const auto green = pair(attributeValue(Color{0, 1, 0, 1}));
    const auto red = pair(attributeValue(Color{1, 0, 0, 1}));
    for (std::size_t i = 0; i < 6; ++i) {
        const float w = i < 3 ? 2.0f : 4.0f;
        EXPECT_EQ(green, read(i, 0, 2)) << i;
        EXPECT_EQ((std::vector<float>{w, 1.5f * w}), read(i, 8, 2)) << i;
        EXPECT_EQ(std::vector<float>{0.0f}, read(i, 16, 1)) << i;
    }

    // A state on feature 2 changes only its own color and origin values.
    std::vector<std::vector<float>> widths;
    for (std::size_t i = 0; i < 6; ++i) widths.push_back(read(i, 8, 2));
    EXPECT_TRUE(binders.updateVertexVectors(
        {{"2", {{"right", 1.0}, {"origin", 1.0}}}}, layer, {}, FeatureStateUpdate::Snapshot));
    for (std::size_t i = 0; i < 6; ++i) {
        EXPECT_EQ(i < 3 ? green : red, read(i, 0, 2)) << i;
        EXPECT_EQ(widths[i], read(i, 8, 2)) << i;
        EXPECT_EQ(std::vector<float>{i < 3 ? 0.0f : 1.0f}, read(i, 16, 1)) << i;
    }
    const auto color = std::get<0>(binders.get<LineColor>()->getVertexValue(4)).a1;
    EXPECT_EQ((std::array<float, 4>{red[0], red[1], red[0], red[1]}), color);

    // A snapshot without the feature brings back the base values.
    EXPECT_TRUE(binders.updateVertexVectors({}, layer, {}, FeatureStateUpdate::Snapshot));
    for (std::size_t i = 0; i < 6; ++i) {
        EXPECT_EQ(green, read(i, 0, 2)) << i;
        EXPECT_EQ(widths[i], read(i, 8, 2)) << i;
        EXPECT_EQ(std::vector<float>{0.0f}, read(i, 16, 1)) << i;
    }
}
