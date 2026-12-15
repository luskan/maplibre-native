#include <mln/test/util.hpp>
#include <mln/tile/native_geometry_tile_data.hpp>
#include <mln/tile/geojson_tile_data.hpp>
#include <mln/tile/custom_geometry_tile.hpp>
#include <mln/style/custom_tile_conversion.hpp>
#include <mln/style/native_tile_composer.hpp>
#include <mln/style/expression/dsl.hpp>
#include <mln/style/filter.hpp>
#include <algorithm>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <mln/util/rapidjson.hpp>
#include <rapidjson/stringbuffer.h>
#include <rapidjson/writer.h>

#include <array>
#include <bit>
#include <barrier>
#include <future>
#include <limits>
#include <type_traits>

using namespace mln;

namespace
{

using RawFeatures = mapbox::feature::feature_collection<int16_t>;

NativeTileMetadata metadata()
{
  style::CustomGeometrySource::TileOptions options;
  options.tileSize = 512;
  options.buffer = 256;
  options.tolerance = 0.375;
  return {CanonicalTileID(5, 16, 15), nativeTileConversionContract(options)};
}

PropertyMap properties()
{
  return {{"null", NullValue{}},
          {"bool", true},
          {"signed", int64_t{-17}},
          {"unsigned", std::numeric_limits<uint64_t>::max()},
          {"double", 1.25},
          {"string", std::string(100, 's')},
          {"array", Value::array_type{NullValue{}, false, int64_t{-1}, uint64_t{2}, 3.5, "text"}},
          {"object", Value::object_type{{"nested", Value::array_type{Value::object_type{{"key", "value"}}}}}}};
}

RawFeatures rawFeatures()
{
  RawFeatures features;
  features.emplace_back(mapbox::geometry::point<int16_t>{-32768, 32767});
  features.emplace_back(mapbox::geometry::multi_point<int16_t>{{10, 20}, {20, 30}, {20, 30}});
  features.emplace_back(mapbox::geometry::line_string<int16_t>{{0, 0}, {100, 20}, {100, 20}});
  features.emplace_back(mapbox::geometry::multi_line_string<int16_t>{{{0, 0}, {50, 80}}, {{0, 0}}, {}});
  features.emplace_back(mapbox::geometry::polygon<int16_t>{{{0, 0}, {100, 100}, {0, 100}, {100, 0}, {0, 0}}});
  features.emplace_back(mapbox::geometry::polygon<int16_t>{{{0, 0}, {100, 0}, {100, 100}, {0, 100}, {0, 0}},
                                                           {{20, 20}, {20, 80}, {80, 80}, {80, 20}, {20, 20}}});
  features.emplace_back(mapbox::geometry::multi_polygon<int16_t>{{{{0, 0}, {100, 0}, {100, 100}, {0, 0}}},
                                                                 {{{200, 200}, {250, 200}, {250, 250}, {200, 200}}}});
  features.emplace_back(mapbox::geometry::polygon<int16_t>{{{0, 0}, {1, 1}, {0, 0}}});
  features.emplace_back(mapbox::geometry::empty{});
  features.emplace_back(mapbox::geometry::polygon<int16_t>{});
  features.emplace_back(mapbox::geometry::geometry_collection<int16_t>{});
  const std::array<FeatureIdentifier, 5> ids{NullValue{}, std::numeric_limits<uint64_t>::max(),
                                             std::numeric_limits<int64_t>::min(), 7.5, std::string(100, 'i')};
  for (std::size_t i = 0; i < features.size(); ++i)
  {
    features[i].properties = properties();
    features[i].properties["order"] = uint64_t{i};
    features[i].id = ids[i % ids.size()];
  }
  return features;
}

NativeTilePayloadPtr payloadFrom(const GeometryTileData& legacy, NativeTileMetadata info = metadata())
{
  NativeTileBuilder builder(std::move(info));
  auto layer = legacy.getLayer("fixture");
  for (std::size_t i = 0; i < layer->featureCount(); ++i)
  {
    auto feature = layer->getFeature(i);
    builder.appendFinal(feature->getType(), feature->getGeometries().clone(), PropertyMap(feature->getProperties()),
                        feature->getID());
  }
  return std::move(builder).seal();
}

NativeTilePayloadPtr fixturePayload()
{
  return payloadFrom(GeoJSONTileData(rawFeatures()));
}

void expectParity(const GeometryTileData& legacy, const NativeTilePayloadPtr& payload)
{
  NativeGeometryTileData data(payload);
  auto expected = legacy.getLayer("first");
  auto actual = data.getLayer("unrelated-name");
  ASSERT_EQ(expected->featureCount(), actual->featureCount());
  EXPECT_EQ(expected->getName(), actual->getName());
  for (std::size_t i = 0; i < actual->featureCount(); ++i)
  {
    auto a = expected->getFeature(i);
    auto b = actual->getFeature(i);
    EXPECT_EQ(a->getType(), b->getType());
    EXPECT_EQ(a->getID(), b->getID());
    EXPECT_EQ(a->getProperties(), b->getProperties());
    EXPECT_EQ(a->getGeometries(), b->getGeometries());
    for (const auto& [key, value] : a->getProperties())
    {
      EXPECT_EQ(std::optional<Value>(value), b->getValue(key));
    }
    EXPECT_EQ(std::nullopt, b->getValue("absent"));
    if (a->getType() != FeatureType::Unknown)
    {
      EXPECT_EQ(convertFeature(*a, payload->metadata().tileID), convertFeature(*b, payload->metadata().tileID));
    }
  }
}

}  // namespace

TEST(NativeGeometryTileData, MatchesConsumedGeometryPropertiesIDsAndQueries)
{
  GeoJSONTileData legacy(rawFeatures());
  auto payload = payloadFrom(legacy);
  expectParity(legacy, payload);
  EXPECT_EQ(metadata(), payload->metadata());
  static_assert(std::is_const_v<NativeTilePayloadPtr::element_type>);
  static_assert(std::is_same_v<decltype(payload->features()), std::span<const NativeFeatureRecord>>);
  static_assert(!std::is_copy_constructible_v<NativeTilePayload>);
  static_assert(!std::is_copy_constructible_v<NativeTileBuilder>);
}

TEST(NativeGeometryTileData, MatchesVendoredGeographicConversionOutput)
{
  FeatureCollection features;
  features.emplace_back(Point<double>{1.5, 1.5}, properties(), uint64_t{7});
  features.emplace_back(LineString<double>{{0, 0}, {1, 1}, {1, 1}, {3, 2}}, properties(), int64_t{-1});
  features.emplace_back(
      Polygon<double>{{{0, 0}, {3, 0}, {3, 3}, {0, 3}, {0, 0}}, {{1, 1}, {1, 2}, {2, 2}, {2, 1}, {1, 1}}}, properties(),
      std::string("area"));
  style::CustomGeometrySource::TileOptions options;
  options.buffer = 256;
  const auto info = metadata();
  GeoJSONTileData legacy(CustomGeometryTile::processTileData(features, info.tileID, options));
  ASSERT_GT(legacy.getLayer("")->featureCount(), 0u);
  expectParity(legacy, payloadFrom(legacy, info));
}

TEST(NativeGeometryTileData, SharesFinalGeometryAcrossLayersClonesAndAccesses)
{
  auto payload = fixturePayload();
  NativeGeometryTileData data(payload);
  data.trace.map = 11;
  data.trace.source = 22;
  data.trace.publication = 33;
  auto clone = data.clone();
  EXPECT_EQ(data.trace.map, clone->trace.map);
  EXPECT_EQ(data.trace.source, clone->trace.source);
  EXPECT_EQ(data.trace.publication, clone->trace.publication);
  auto first = data.getLayer("fill");
  auto second = clone->getLayer("query");
  EXPECT_EQ("", first->getName());
  EXPECT_EQ("", second->getName());
  for (std::size_t i = 0; i < payload->features().size(); ++i)
  {
    auto a = first->getFeature(i);
    auto b = second->getFeature(i);
    const auto& record = payload->features()[i];
    EXPECT_EQ(&record.geometry, &a->getGeometries());
    EXPECT_EQ(&record.geometry, &b->getGeometries());
    EXPECT_EQ(&payload->properties(record), &b->getProperties());
    for (int access = 0; access < 10; ++access)
    {
      EXPECT_EQ(record.geometry.data(), a->getGeometries().data());
      for (std::size_t part = 0; part < record.geometry.size(); ++part)
      {
        EXPECT_EQ(record.geometry[part].data(), b->getGeometries()[part].data());
      }
    }
  }
}

TEST(NativeGeometryTileData, LayersSurviveDataAndHolderReleaseOrders)
{
  for (bool cacheFirst : {false, true})
  {
    auto payload = fixturePayload();
    std::weak_ptr<const NativeTilePayload> lifetime = payload;
    std::array<NativeTilePayloadPtr, 2> caches{payload, payload};
    auto data = std::make_unique<NativeGeometryTileData>(payload);
    auto clone = data->clone();
    auto anotherClone = clone->clone();
    auto layer = anotherClone->getLayer("");
    auto feature = layer->getFeature(0);
    auto query = convertFeature(*feature, payload->metadata().tileID);
    payload.reset();
    if (cacheFirst) caches = {};
    clone.reset();
    data.reset();
    anotherClone.reset();
    if (!cacheFirst) caches = {};
    ASSERT_FALSE(lifetime.expired());
    EXPECT_EQ(std::numeric_limits<uint64_t>::max(), feature->getProperties().at("unsigned").get<uint64_t>());
    EXPECT_FALSE(feature->getGeometries().empty());
    feature.reset();
    layer.reset();
    EXPECT_TRUE(lifetime.expired());
    EXPECT_EQ(std::string(100, 's'), query.properties.at("string").get<std::string>());
    EXPECT_EQ(properties().at("object"), query.properties.at("object"));
  }
}

TEST(NativeGeometryTileData, ConcurrentConstReadsShareGeometryWithoutInitialization)
{
  auto payload = fixturePayload();
  NativeGeometryTileData data(payload);
  auto layer = data.getLayer("");
  auto sharedFeature = layer->getFeature(5);
  std::barrier start(8);
  std::vector<std::future<bool>> readers;
  for (int thread = 0; thread < 8; ++thread)
  {
    readers.emplace_back(std::async(std::launch::async,
                                    [&]
                                    {
                                      auto clone = data.clone();
                                      auto localLayer = clone->getLayer("thread");
                                      auto localFeature = localLayer->getFeature(5);
                                      start.arrive_and_wait();
                                      bool valid = true;
                                      for (int i = 0; i < 100; ++i)
                                      {
                                        valid &= &sharedFeature->getGeometries() == &payload->features()[5].geometry;
                                        valid &= &localFeature->getGeometries() == &sharedFeature->getGeometries();
                                        valid &= &localFeature->getProperties() == &sharedFeature->getProperties();
                                        valid &= localFeature->getValue("object") == sharedFeature->getValue("object");
                                        valid &= localFeature->getID() == sharedFeature->getID();
                                      }
                                      return valid;
                                    }));
  }
  for (auto& reader : readers) EXPECT_TRUE(reader.get());
}

TEST(NativeGeometryTileData, EmptyPayloadIsValidAndAbsentPayloadIsRejected)
{
  NativeTileBuilder builder(metadata());
  auto payload = std::move(builder).seal();
  NativeGeometryTileData data(payload);
  EXPECT_EQ(0u, data.clone()->getLayer("anything")->featureCount());
  EXPECT_EQ("", data.getLayer("")->getName());
  EXPECT_EQ(0u, payload->statistics().featureCount);
  EXPECT_EQ(0u, payload->statistics().coordinateCount);
  EXPECT_EQ(sizeof(NativeTilePayload), payload->statistics().estimatedRetainedBytes);
  EXPECT_THROW(NativeGeometryTileData{nullptr}, std::invalid_argument);
  EXPECT_THROW(NativeGeometryTileLayer{nullptr}, std::invalid_argument);
}

TEST(NativeTilePayload, CompactsGeometryAndMovesPropertiesAndLongIDsIntoSealedStorage)
{
  NativeTileBuilder builder(metadata());
  GeometryCollection geometry;
  geometry.reserve(4);
  GeometryCoordinates part;
  part.reserve(20);
  part.emplace_back(1, 2);
  part.emplace_back(3, 4);
  geometry.push_back(std::move(part));
  auto values = properties();
  std::string id(100, 'i');
  const auto* property = &values.at("object");
  const auto* idCharacters = id.data();
  builder.appendFinal(FeatureType::LineString, std::move(geometry), std::move(values), std::move(id));
  for (int i = 0; i < 20; ++i)
  {
    builder.appendFinal(FeatureType::Unknown, {}, {}, NullValue{});
  }
  auto payload = std::move(builder).seal();
  const auto& first = payload->features()[0];
  EXPECT_EQ(1u, first.geometry.capacity());
  EXPECT_EQ(2u, first.geometry[0].capacity());
  EXPECT_EQ(property, &payload->properties(first).at("object"));
  EXPECT_EQ(idCharacters, first.id.get<std::string>().data());
  const auto& stats = payload->statistics();
  const auto geometryBytes = sizeof(GeometryCoordinates) + 2 * sizeof(GeometryCoordinate);
  EXPECT_EQ(21u, stats.featureCount);
  EXPECT_EQ(1u, stats.partCount);
  EXPECT_EQ(2u, stats.coordinateCount);
  EXPECT_EQ(properties().size(), stats.propertyCount);
  EXPECT_EQ(2u, stats.propertySetCount);
  EXPECT_EQ(geometryBytes, stats.geometryBytes);
  EXPECT_EQ(geometryBytes, stats.featureTypeGeometryBytes[static_cast<std::size_t>(FeatureType::LineString)]);
  EXPECT_EQ(0u, stats.featureTypeGeometryBytes[static_cast<std::size_t>(FeatureType::Unknown)]);
  EXPECT_EQ(0u, stats.featureTypeGeometryBytes[static_cast<std::size_t>(FeatureType::Point)]);
  EXPECT_EQ(0u, stats.featureTypeGeometryBytes[static_cast<std::size_t>(FeatureType::Polygon)]);
  EXPECT_GE(stats.recordBytes, 21u * sizeof(NativeFeatureRecord));
  EXPECT_GT(stats.propertyBytes, payload->properties(first).size() * sizeof(PropertyMap::value_type));
  EXPECT_EQ(first.id.get<std::string>().capacity() + 1, stats.identifierBytes);
  EXPECT_EQ(
      sizeof(NativeTilePayload) + stats.recordBytes + stats.geometryBytes + stats.propertyBytes + stats.identifierBytes,
      stats.estimatedRetainedBytes);
}

TEST(NativeTilePayload, RepeatedPropertiesShareOneOwnedMapAndReduceStorage)
{
  auto build = [](bool pooled)
  {
    NativeTileBuildOptions options;
    if(!pooled) options.propertyIndexSlots = 0;
    NativeTileBuilder builder(metadata(), options);
    for(size_t i = 0; i < 10000; ++i)
      builder.appendFinal(FeatureType::Polygon, GeometryCollection{{{0, 0}, {10, 0}, {10, 10}, {0, 0}}},
        PropertyMap{{"rc", int64_t(6)}, {"cat", int64_t(2)}, {"lt", int64_t(3)},
                    {"nm", "common-name"}}, uint64_t(i));
    return std::move(builder).seal();
  };
  const auto pooled = build(true), unique = build(false);
  ASSERT_EQ(pooled->propertySets().size(), 1u);
  ASSERT_EQ(unique->propertySets().size(), 10000u);
  EXPECT_EQ(pooled->statistics().propertyCount, 40000u);
  EXPECT_LT(pooled->statistics().propertyBytes * 100, unique->statistics().propertyBytes);
  EXPECT_LT(pooled->cacheMemoryCharge() * 2, unique->cacheMemoryCharge());
  NativeGeometryTileData data(pooled);
  auto layer = data.getLayer("");
  EXPECT_EQ(&layer->getFeature(0)->getProperties(), &layer->getFeature(9999)->getProperties());
  EXPECT_EQ(layer->getFeature(9999)->getID(), FeatureIdentifier(uint64_t(9999)));
  std::cout << "[compact fixture] features=10000 pooled_charge=" << pooled->cacheMemoryCharge()
            << " unpooled_charge=" << unique->cacheMemoryCharge() << '\n';
}

TEST(NativeTilePayload, PropertyIdentityPreservesTypesSignedZeroAndNaNBits)
{
  const auto nanA = std::bit_cast<double>(uint64_t(0x7ff8000000000001ULL));
  const auto nanB = std::bit_cast<double>(uint64_t(0x7ff8000000000002ULL));
  std::vector<Value> values{int64_t(6), uint64_t(6), 6.0, 0.0, -0.0, nanA, nanA, nanB};
  NativeTileBuilder builder(metadata());
  for(auto& value : values)
    builder.appendFinal(FeatureType::Unknown, {}, PropertyMap{{"v", std::move(value)}}, NullValue{});
  builder.appendFinal(FeatureType::Unknown, {}, {}, NullValue{});
  builder.appendFinal(FeatureType::Unknown, {}, PropertyMap{{"v", NullValue{}}}, NullValue{});
  const auto tile = std::move(builder).seal();
  EXPECT_EQ(tile->propertySets().size(), 9u);
  EXPECT_EQ(tile->features()[5].propertySet, tile->features()[6].propertySet);
  EXPECT_NE(tile->features()[3].propertySet, tile->features()[4].propertySet);
  EXPECT_NE(tile->features()[8].propertySet, tile->features()[9].propertySet);
  EXPECT_TRUE(tile->properties(tile->features()[0]).at("v").is<int64_t>());
  EXPECT_TRUE(tile->properties(tile->features()[1]).at("v").is<uint64_t>());
  EXPECT_EQ(std::bit_cast<uint64_t>(tile->properties(tile->features()[7]).at("v").get<double>()),
            std::bit_cast<uint64_t>(nanB));
}

TEST(NativeTilePayload, InternHitReleasesTransferredDuplicateStorageImmediately)
{
  PropertyMap values;
  values.reserve(1024);
  values.emplace(std::string(100, 'k'), std::string(500, 'v'));
  values.emplace("nested", Value::array_type{PropertyMap{{"zero", -0.0}, {"null", NullValue{}}}});
  PropertyMap duplicate = values;
  const auto* pooledValue = &values.begin()->second;
  NativeTileBuilder builder(metadata());
  builder.appendFinal(FeatureType::Unknown, {}, std::move(values), NullValue{});
  builder.appendFinal(FeatureType::Unknown, {}, std::move(duplicate), NullValue{});
  EXPECT_TRUE(duplicate.empty());
  EXPECT_EQ(duplicate.bucket_count(), PropertyMap{}.bucket_count());
  const auto tile = std::move(builder).seal();
  ASSERT_EQ(tile->propertySets().size(), 1u);
  EXPECT_EQ(&tile->propertySets()[0].begin()->second, pooledValue);
  EXPECT_EQ(tile->properties(tile->features()[1]).at(std::string(100, 'k')).get<std::string>(),
            std::string(500, 'v'));
  const auto& nested = tile->propertySets()[0].at("nested").get<Value::array_type>()[0].get<PropertyMap>();
  EXPECT_EQ(std::bit_cast<uint64_t>(nested.at("zero").get<double>()), std::bit_cast<uint64_t>(-0.0));
}

TEST(NativeTilePayload, BoundedLookupSurvivesCollisionsSaturationAndPoolGrowth)
{
  NativeTileBuildOptions options;
  options.propertyIndexSlots = 1;
  options.propertyIndexProbes = 1;
  NativeTileBuilder builder(metadata(), options);
  for(size_t i = 0; i < 200; ++i)
    builder.appendFinal(FeatureType::Unknown, {}, PropertyMap{{"n", uint64_t(i)}}, uint64_t(i));
  builder.appendFinal(FeatureType::Unknown, {}, PropertyMap{{"n", uint64_t(199)}}, NullValue{});
  const auto tile = std::move(builder).seal();
  ASSERT_EQ(tile->propertySets().size(), 200u);
  for(size_t i = 0; i < 200; ++i)
    EXPECT_EQ(tile->properties(tile->features()[i]).at("n").get<uint64_t>(), i);
  EXPECT_EQ(tile->features()[199].propertySet, tile->features()[200].propertySet);
}

TEST(NativeTilePayload, SharingPreservesObjectOrderUsedByExpressions)
{
  PropertyMap first, second;
  first.reserve(17);
  second.reserve(17);
  for(int i = 0; i < 8; ++i) first.emplace("key" + std::to_string(i), int64_t(i));
  for(int i = 7; i >= 0; --i) second.emplace("key" + std::to_string(i), int64_t(i));
  auto stringify = [](const PropertyMap& value)
  {
    return style::expression::toString(style::expression::toExpressionValue(Value(value)));
  };
  const auto beforeA = stringify(first), beforeB = stringify(second);
  std::vector<std::string> orderA, orderB;
  for(const auto& [key, value] : first) orderA.push_back(key);
  for(const auto& [key, value] : second) orderB.push_back(key);
  NativeTileBuilder builder(metadata());
  builder.appendFinal(FeatureType::Unknown, {}, std::move(first), NullValue{});
  builder.appendFinal(FeatureType::Unknown, {}, std::move(second), NullValue{});
  const auto tile = std::move(builder).seal();
  EXPECT_EQ(stringify(tile->properties(tile->features()[0])), beforeA);
  EXPECT_EQ(stringify(tile->properties(tile->features()[1])), beforeB);
  if(orderA != orderB) EXPECT_NE(tile->features()[0].propertySet, tile->features()[1].propertySet);
}

TEST(NativeTilePayload, AllocationFailuresCannotPublishPartiallyChangedBuilders)
{
  for(size_t failure = 1; failure <= 4; ++failure)
  {
    size_t calls = 0;
    NativeTileBuildOptions options;
    options.compact = false;
    options.allocationGate = [&] { if(++calls == failure) throw std::bad_alloc(); };
    NativeTileBuilder builder(metadata(), options);
    if(failure < 4)
      EXPECT_THROW(builder.appendFinal(FeatureType::Point, {{{1, 2}}}, PropertyMap{{"v", true}}, NullValue{}),
                   std::bad_alloc);
    else
    {
      builder.appendFinal(FeatureType::Point, {{{1, 2}}}, PropertyMap{{"v", true}}, NullValue{});
      EXPECT_THROW(std::move(builder).seal(), std::bad_alloc);
    }
    EXPECT_THROW(std::move(builder).seal(), std::logic_error);
    EXPECT_THROW(builder.appendFinal(FeatureType::Unknown, {}, {}, NullValue{}), std::logic_error);
  }
}

TEST(NativeTilePayload, OptionalGeometryCompactionFailurePreservesValidData)
{
  size_t calls = 0;
  NativeTileBuildOptions options;
  options.propertyIndexSlots = 0;
  options.allocationGate = [&] { if(++calls == 2) throw std::bad_alloc(); };
  NativeTileBuilder builder(metadata(), options);
  GeometryCoordinates coordinates;
  coordinates.reserve(100);
  coordinates.emplace_back(1, 2);
  GeometryCollection geometry;
  geometry.push_back(std::move(coordinates));
  builder.appendFinal(FeatureType::Point, std::move(geometry), {}, NullValue{});
  const auto tile = std::move(builder).seal();
  EXPECT_EQ(tile->features()[0].geometry[0][0], GeometryCoordinate(1, 2));
  EXPECT_EQ(tile->features()[0].geometry[0].capacity(), 100u);
  EXPECT_GE(tile->statistics().geometryBytes, 100 * sizeof(GeometryCoordinate));
}

TEST(NativeTilePayload, RetainsGenericFeatureTypeCounts)
{
  auto payload = fixturePayload();
  GeoJSONTileData legacy(rawFeatures());
  auto layer = legacy.getLayer("");
  std::array<std::size_t, 4> expected{};
  for (std::size_t i = 0; i < layer->featureCount(); ++i)
    ++expected[static_cast<std::size_t>(layer->getFeature(i)->getType())];
  EXPECT_EQ(expected, payload->statistics().featureTypeCounts);
}

TEST(NativeTilePayload, SealPreventsFurtherMutationOrResealing)
{
  NativeTileBuilder builder(metadata());
  builder.appendFinal(FeatureType::Point, {{{1, 2}}}, {}, uint64_t{1});
  auto payload = std::move(builder).seal();
  EXPECT_THROW(builder.appendFinal(FeatureType::Point, {{{3, 4}}}, {}, uint64_t{2}), std::logic_error);
  EXPECT_THROW(std::move(builder).seal(), std::logic_error);
  ASSERT_EQ(1u, payload->features().size());
  EXPECT_EQ(GeometryCoordinate(1, 2), payload->features()[0].geometry[0][0]);
}

TEST(NativeTilePayload, RejectsUnsupportedGeometryAndReleasesUnusedTriangleOwner)
{
  NativeTileBuilder builder(metadata());
  EXPECT_THROW(builder.appendFinal(static_cast<FeatureType>(255), {}, {}, NullValue{}), std::invalid_argument);
  EXPECT_THROW(builder.appendFinal(FeatureType::Unknown, {{{1, 2}}}, {}, NullValue{}), std::invalid_argument);
  GeometryCollection geometry{{{1, 2}}};
  std::array<uint32_t, 3> triangles{0, 1, 2};
  geometry.setTriangles(nullptr, triangles);
  EXPECT_THROW(builder.appendFinal(FeatureType::Polygon, std::move(geometry), {}, NullValue{}), std::invalid_argument);
  auto owner = std::make_shared<int>(1);
  std::weak_ptr<int> lifetime = owner;
  geometry.setTriangles(std::shared_ptr<const mlt::MapLibreTile>(owner, nullptr), {});
  owner.reset();
  builder.appendFinal(FeatureType::Point, std::move(geometry), {}, NullValue{});
  EXPECT_TRUE(lifetime.expired());
  auto payload = std::move(builder).seal();
  EXPECT_EQ(1u, payload->features().size());
  EXPECT_TRUE(payload->features()[0].geometry.getTriangles().empty());
}

TEST(NativeTilePayload, ConversionContractUsesEffectiveSourceOptions)
{
  style::CustomGeometrySource::TileOptions options;
  options.tileSize = 512;
  options.buffer = 256;
  options.tolerance = 0.375;
  const auto contract = nativeTileConversionContract(options);
  EXPECT_EQ(8192, contract.extent);
  EXPECT_EQ(4096, contract.buffer);
  EXPECT_DOUBLE_EQ(6, contract.tolerance);
  EXPECT_FALSE(contract.clip);
  EXPECT_FALSE(contract.wrap);
  for (uint8_t z : {0, 5, 12, 22, 31})
  {
    EXPECT_DOUBLE_EQ(style::customTileConversionSpec(options, z).normalizedTolerance, contract.normalizedTolerance(z));
  }
  EXPECT_DOUBLE_EQ(6.0 / (8192.0 * 4294967296.0), contract.normalizedTolerance(32));
  options.tileSize = 1024;
  options.clip = true;
  options.wrap = true;
  auto changed = nativeTileConversionContract(options);
  EXPECT_EQ(2048, changed.buffer);
  EXPECT_DOUBLE_EQ(3, changed.tolerance);
  EXPECT_TRUE(changed.clip);
  EXPECT_TRUE(changed.wrap);
  EXPECT_NE(contract, changed);
  options.memoizeGeometry = true;
  options.traceMap = 123;
  options.traceSource = 456;
  EXPECT_EQ(changed, nativeTileConversionContract(options));
}

TEST(NativeTilePayload, RejectsInvalidConversionOptionsAndMetadata)
{
  style::CustomGeometrySource::TileOptions options;
  for (uint16_t size : {0, 3, 16384})
  {
    options.tileSize = size;
    EXPECT_THROW(nativeTileConversionContract(options), std::invalid_argument);
  }
  options.tileSize = 1;
  EXPECT_THROW(nativeTileConversionContract(options), std::invalid_argument);
  options.tileSize = 512;
  for (double tolerance : {-1.0, std::numeric_limits<double>::infinity(), std::numeric_limits<double>::quiet_NaN()})
  {
    options.tolerance = tolerance;
    EXPECT_THROW(nativeTileConversionContract(options), std::invalid_argument);
  }
  for (int invalid = 0; invalid < 5; ++invalid)
  {
    auto info = metadata();
    if (invalid == 0) info.conversion.extent = 4096;
    if (invalid == 1) info.conversion.conversionRevision = 0;
    if (invalid == 2) info.conversion.normalizationRevision = 0;
    if (invalid == 3) info.conversion.tolerance = std::numeric_limits<double>::quiet_NaN();
    if (invalid == 4) info.tileID.z = 33;
    EXPECT_THROW(NativeTileBuilder{info}, std::invalid_argument);
  }
}

namespace
{
style::Filter selectionFilter(const char* text)
{
  auto expression = style::expression::dsl::createExpression(text);
  if (!expression) throw std::runtime_error("Invalid test filter");
  style::Filter filter;
  filter.expression = std::shared_ptr<const style::expression::Expression>(std::move(expression));
  return filter;
}
NativeTilePayloadPtr selectionPayload()
{
  std::vector<PropertyMap> values{
    {{"rc", int64_t{6}}}, {{"rc", uint64_t{6}}}, {{"rc", 6.0}}, {{"rc", "6"}},
    {{"rc", NullValue{}}}, {}, {{"rc", int64_t{5}}}, {{"rc", int64_t{5}}, {"cat", int64_t{3}}},
    {{"rc", int64_t{5}}, {"cat", NullValue{}}}, {{"rc", int64_t{5}}, {"cat", int64_t{10}}},
    {{"rc", uint64_t{9007199254740993ULL}}}, {{"rc", int64_t{-1}}}, {{"rc", -0.0}},
    {{"rc", std::numeric_limits<double>::infinity()}}, {{"rc", std::numeric_limits<double>::quiet_NaN()}},
    {{"rc", true}}, {{"rc", Value::array_type{int64_t{6}}}}};
  NativeTileBuilder builder(metadata());
  for (size_t i = 0; i < values.size(); ++i)
    builder.appendFinal(FeatureType::Point, {{{100, 100}}}, std::move(values[i]), uint64_t{i});
  return std::move(builder).seal();
}
std::vector<size_t> selectionMatches(const GeometryTileLayer& layer, const style::Filter& filter,
                                    const FeatureCandidates& candidates)
{
  std::vector<size_t> result;
  const auto canonical = metadata().tileID;
  for (size_t position = 0; position < candidates.size(); ++position)
  {
    const auto i = candidates[position];
    auto feature = layer.getFeature(i);
    if (filter(style::expression::EvaluationContext(5.0f, feature.get()).withCanonicalTileID(&canonical)))
      result.push_back(i);
  }
  return result;
}
}

TEST(NativeGeometryTileData, CandidateIndexPreservesOrderedMatchesAndFullQueries)
{
  auto payload = selectionPayload();
  NativeGeometryTileData data(payload);
  auto layer = data.getLayer("");
  const std::vector<const char*> expressions{
    R"(["==",["get","rc"],6])", R"(["==",6,["get","rc"]])",
    R"(["any",["==",["get","cat"],10],["all",["!",["has","cat"]],["==",["get","rc"],5]]])",
    R"(["all",["==",["get","rc"],5],["!",["has","cat"]]])",
    R"(["==",["get","rc"],9007199254740992])", R"(["==",["get","rc"],0])",
    R"(["==",["get","rc"],-1])", R"(["==",["get","rc"],999])",
    R"(["any",["==",["get","rc"],6],["has","cat"]])",
    R"(["==",["get","rc"],null])", R"(["==",["get","rc"],"6"])",
    R"(["==",["get","rc",["literal",{"rc":6}]],6])",
    R"(["all",["==",["get","rc"],6],[">",["zoom"],2]])"};
  std::vector<style::Filter> filters;
  for (const auto* text : expressions) filters.push_back(selectionFilter(text));
  std::vector<const style::Filter*> pointers;
  for (const auto& filter : filters) pointers.push_back(&filter);
  for (const auto mode : {featureselection::Mode::Indexed, featureselection::Mode::Verify})
  {
    featureselection::Statistics statistics;
    statistics.applied.mode = mode;
    auto selection = data.createFeatureSelection(pointers, statistics, false);
    ASSERT_TRUE(selection);
    const auto canonical = metadata().tileID;
    for (size_t f = 0; f < filters.size(); ++f)
    {
      const auto candidates = selection->candidates(filters[f],
        style::expression::EvaluationContext(5.0f).withCanonicalTileID(&canonical));
      if (f < 8 || f == 12) EXPECT_TRUE(candidates.indices.has_value());
      else EXPECT_FALSE(candidates.indices.has_value());
      if (candidates.indices)
      {
        EXPECT_TRUE(std::is_sorted(candidates.indices->begin(), candidates.indices->end()));
        EXPECT_EQ(candidates.indices->end(), std::adjacent_find(candidates.indices->begin(), candidates.indices->end()));
      }
      EXPECT_EQ(selectionMatches(*layer, filters[f], {layer->featureCount(), std::nullopt}),
                selectionMatches(*layer, filters[f], candidates));
    }
    EXPECT_EQ(0u, statistics.verificationFailures);
    EXPECT_GT(statistics.indexedGroups, 0u);
    if (mode == featureselection::Mode::Verify) EXPECT_EQ(statistics.indexedGroups, statistics.verifiedGroups);
    selection.reset();
    auto clone = data.clone();
    auto queried = clone->getLayer("");
    ASSERT_EQ(payload->features().size(), queried->featureCount());
    for (size_t i = 0; i < queried->featureCount(); ++i) EXPECT_EQ(uint64_t{i}, queried->getFeature(i)->getID().get<uint64_t>());
  }
}

TEST(NativeGeometryTileData, PlainLinesReuseOnlyTheMatchingPropertiesInThisTile)
{
  NativeGeometryComposer control(metadata(), false);
  NativeGeometryComposer batch(metadata(), false);
  const std::vector<LineString<double>> paths{
    {}, {{1, 1}}, {{1, 1}, {1, 1}}, {{1, 1}, {1.00001, 1}},
    {{1, 1}, {1.02, 1.03}, {1.1, 1.1}}, {{1, 1}, {1.1, 1.1}, {1, 1}}};
  unsigned builds = 0;
  for (uint32_t key = 0; key < 600; ++key)
  {
    for (const auto& path : paths)
    {
      const auto make = [key] { return PropertyMap{{"code", uint64_t{key}}}; };
      control.append(GeoJSONFeature{path, make()});
      batch.appendPlainLine(path, key, [&] { ++builds; return make(); });
    }
  }
  EXPECT_EQ(600u, builds);
  auto a = std::move(control).seal();
  auto b = std::move(batch).seal();
  ASSERT_EQ(a->features().size(), b->features().size());
  ASSERT_GT(b->features().size(), builds);
  for (size_t i = 0; i < a->features().size(); ++i)
  {
    const auto& expected = a->features()[i];
    const auto& actual = b->features()[i];
    EXPECT_EQ(expected.type, actual.type);
    EXPECT_EQ(expected.id, actual.id);
    EXPECT_EQ(expected.geometry, actual.geometry);
    EXPECT_EQ(a->properties(expected), b->properties(actual));
  }
}

TEST(NativeGeometryTileData, FailedPlainLineCannotSealAPartialTile)
{
  NativeGeometryComposer composer(metadata(), false);
  const LineString<double> line{{1, 1}, {2, 2}};
  composer.appendPlainLine(line, 1u, properties);
  EXPECT_THROW(composer.appendPlainLine(line, 2u, []() -> PropertyMap { throw std::bad_alloc(); }), std::bad_alloc);
  EXPECT_THROW(std::move(composer).seal(), std::logic_error);
  NativeGeometryComposer other(metadata(), false);
  EXPECT_THROW(other.appendPlainLine({{0, 0}, {0, std::numeric_limits<double>::quiet_NaN()}}, 1u, properties),
               std::invalid_argument);
  EXPECT_THROW(std::move(other).seal(), std::logic_error);
}

TEST(NativeGeometryTileData, SharedPropertiesKeepEveryPostingAcrossRepeatedKeysAndCollisions)
{
  NativeTileBuilder builder(metadata());
  for (int pass = 0; pass < 3; ++pass)
  {
    for (int64_t key = 0; key < 160; ++key)
    {
      PropertyMap values{{"group", key}};
      if (key % 3 != 0)
      {
        values["rc"] = int64_t{6};
        values["cat"] = int64_t{key % 2 + 7};
        if (key % 5 == 0) values["rf"] = "S7";
      }
      for (int n = 0; n < 4; ++n)
        builder.appendFinal(FeatureType::LineString, {{{0, 0}, {20, 20}}}, PropertyMap(values), uint64_t{n + 1u});
    }
  }
  auto payload = std::move(builder).seal();
  ASSERT_LT(payload->propertySets().size(), payload->features().size());
  NativeGeometryTileData data(payload);
  auto layer = data.getLayer("");
  auto roads = selectionFilter(R"(["==",["get","rc"],6])");
  auto numbers = selectionFilter(R"(["has","rf"])");
  auto either = selectionFilter(R"(["any",["==",["get","cat"],7],["has","rf"]])");
  featureselection::Statistics stats;
  stats.applied.mode = featureselection::Mode::Verify;
  auto selection = data.createFeatureSelection({&roads, &numbers, &either}, stats, false);
  ASSERT_TRUE(selection);
  for (const auto* filter : {&roads, &numbers, &either})
  {
    auto candidates = selection->candidates(*filter, style::expression::EvaluationContext(10.0f));
    ASSERT_TRUE(candidates.indices);
    EXPECT_EQ(selectionMatches(*layer, *filter, {layer->featureCount(), std::nullopt}),
              selectionMatches(*layer, *filter, candidates));
  }
  EXPECT_EQ(3u, stats.verifiedGroups);
  EXPECT_EQ(0u, stats.verificationFailures);
}

TEST(NativeGeometryTileData, RoadNumberPresenceKeepsAllTypesAndChecksTheOriginalFilter)
{
  NativeTileBuilder builder(metadata());
  std::vector<PropertyMap> values{
    {{"rc", int64_t{6}}}, {{"rf", "7"}, {"rc", int64_t{6}}}, {{"rf", "S7;E77"}},
    {{"rf", NullValue{}}}, {{"rf", ""}}, {{"rf", int64_t{6}}}, {{"rf", false}},
    {{"rf", "S7;E77"}, {"rc", int64_t{8}}}, {{"name", "rf"}}};
  for (auto& properties : values)
    builder.appendFinal(FeatureType::LineString, {{{0, 0}, {100, 100}}}, std::move(properties), {});
  NativeGeometryTileData data(std::move(builder).seal());
  auto layer = data.getLayer("");
  auto has = selectionFilter(R"(["has","rf"])");
  auto refs = selectionFilter(R"(["all",["has","rc"],["has","rf"],["in",";",["get","rf"]]])");
  auto either = selectionFilter(R"(["any",["has","rf"],["==",["get","rc"],6]])");
  auto object = selectionFilter(R"(["has","rf",["literal",{"rf":true}]])");
  auto dynamic = selectionFilter(R"(["has",["string",["get","name"],"other"]])");
  auto number = selectionFilter(R"(["==",["get","rf"],6])");
  auto inverted = selectionFilter(R"(["!",["has","rf"]])");
  std::vector<const style::Filter*> filters{&has, &refs, &either, &object, &dynamic, &number, &inverted};
  for (auto mode : {featureselection::Mode::Indexed, featureselection::Mode::Verify})
  {
    featureselection::Statistics stats;
    stats.applied.mode = mode;
    auto selection = data.createFeatureSelection(filters, stats, false);
    ASSERT_TRUE(selection);
    for (auto const* filter : filters)
    {
      auto candidates = selection->candidates(*filter, style::expression::EvaluationContext(10.0f));
      if (filter == &has || filter == &refs || filter == &either)
      {
        ASSERT_TRUE(candidates.indices);
        const std::vector<uint32_t> present{1, 2, 3, 4, 5, 6, 7};
        const std::vector<uint32_t> combined{0, 1, 2, 3, 4, 5, 6, 7};
        EXPECT_EQ(filter == &either ? combined : present, *candidates.indices);
      }
      else EXPECT_FALSE(candidates.indices.has_value());
      EXPECT_EQ(selectionMatches(*layer, *filter, {layer->featureCount(), std::nullopt}),
                selectionMatches(*layer, *filter, candidates));
    }
    EXPECT_EQ(0u, stats.verificationFailures);
  }
  FeatureCandidateLimits limits;
  limits.postingBytes = 1;
  featureselection::Statistics stats;
  stats.applied.mode = featureselection::Mode::Indexed;
  EXPECT_FALSE(data.createFeatureSelection({&has, &refs}, stats, false, limits));
  EXPECT_EQ(1u, stats.limitFallbacks);
}

TEST(NativeGeometryTileData, RoadNumberPresenceSkipsTilesWithoutReferences)
{
  NativeGeometryTileData data(selectionPayload());
  auto filter = selectionFilter(R"(["all",["has","rc"],["has","rf"]])");
  featureselection::Statistics stats;
  stats.applied.mode = featureselection::Mode::Verify;
  auto selection = data.createFeatureSelection({&filter, &filter}, stats, false);
  ASSERT_TRUE(selection);
  auto candidates = selection->candidates(filter, style::expression::EvaluationContext(10.0f));
  ASSERT_TRUE(candidates.indices);
  EXPECT_EQ(0u, candidates.size());
  EXPECT_EQ(0u, stats.postingCapacityBytes);
  EXPECT_EQ(0u, stats.verificationFailures);
}

TEST(NativeGeometryTileData, CrossingRankSwitchKeepsOtherCandidateKeysAndPinnedLayouts)
{
  const auto original = featureselection::policy();
  featureselection::configureCrossingRank(false);
  featureselection::configure(1);
  const auto off = featureselection::policy();
  featureselection::configureCrossingRank(true);
  const auto on = featureselection::policy();
  featureselection::configureCrossingRank(original.crossingRank);
  featureselection::configure(static_cast<unsigned>(original.mode));
  EXPECT_FALSE(off.crossingRank);
  EXPECT_TRUE(on.crossingRank);
  EXPECT_EQ(off.mode, on.mode);
  EXPECT_GT(on.generation, off.generation);

  NativeGeometryTileData data(selectionPayload());
  auto rank = selectionFilter(R"(["==",["get","xr"],3])");
  auto either = selectionFilter(R"(["any",["==",3,["get","xr"]],["==",["get","rc"],6]])");
  auto both = selectionFilter(R"(["all",["==",["get","xr"],3],["==",["get","rc"],6]])");
  auto regular = selectionFilter(R"(["==",["get","rc"],6])");
  auto category = selectionFilter(R"(["==",["get","cat"],3])");
  for (const auto& policy : {off, on})
  {
    featureselection::Statistics stats;
    stats.applied = policy;
    auto selection = data.createFeatureSelection({&rank, &either, &both, &regular, &category}, stats, false);
    ASSERT_TRUE(selection);
    const auto context = style::expression::EvaluationContext(6.0f);
    EXPECT_EQ(policy.crossingRank, selection->candidates(rank, context).indices.has_value());
    EXPECT_EQ(policy.crossingRank, selection->candidates(either, context).indices.has_value());
    EXPECT_TRUE(selection->candidates(both, context).indices.has_value());
    EXPECT_TRUE(selection->candidates(regular, context).indices.has_value());
    EXPECT_TRUE(selection->candidates(category, context).indices.has_value());
  }
}

TEST(NativeGeometryTileData, MissingCrossingRanksDoNotScanOrdinaryFeatures)
{
  NativeGeometryTileData data(selectionPayload());
  std::vector<style::Filter> ranks;
  for (int rank = 1; rank <= 11; ++rank)
  {
    const auto text = R"(["==",["get","xr"],)" + std::to_string(rank) + "]";
    ranks.push_back(selectionFilter(text.c_str()));
  }
  std::vector<const style::Filter*> filters;
  for (const auto& filter : ranks) filters.push_back(&filter);
  featureselection::Statistics stats;
  stats.applied.mode = featureselection::Mode::Indexed;
  auto selection = data.createFeatureSelection(filters, stats, false);
  ASSERT_TRUE(selection);
  for (const auto& filter : ranks)
  {
    const auto candidates = selection->candidates(filter, style::expression::EvaluationContext(6.0f));
    ASSERT_TRUE(candidates.indices);
    EXPECT_EQ(0u, candidates.size());
  }
  EXPECT_EQ(ranks.size(), stats.indexedGroups);
  EXPECT_EQ(0u, stats.fallbackGroups);
  EXPECT_EQ(0u, stats.postingCapacityBytes);
}

TEST(NativeGeometryTileData, CrossingRanksPreserveNumericMatchesInSourceOrder)
{
  auto meta = metadata();
  meta.tileID = CanonicalTileID(15, 18277, 10798);
  NativeTileBuilder builder(meta);
  std::vector<PropertyMap> values{
    {{"xr", int64_t{3}}}, {{"xr", "3"}}, {}, {{"xr", uint64_t{3}}}, {{"xr", int64_t{11}}},
    {{"xr", NullValue{}}}, {{"xr", 3.0}}, {{"xr", true}}, {{"xr", 3.5}}};
  for (auto& properties : values)
    builder.appendFinal(FeatureType::LineString, {{{0, 0}, {100, 100}}}, std::move(properties), {});

  NativeGeometryTileData data(std::move(builder).seal());
  auto rank = selectionFilter(R"(["==",["get","xr"],3])");
  auto other = selectionFilter(R"(["==",["get","xr"],11])");
  featureselection::Statistics stats;
  stats.applied.mode = featureselection::Mode::Verify;
  auto selection = data.createFeatureSelection({&rank, &other}, stats, false);
  ASSERT_TRUE(selection);
  const auto context = style::expression::EvaluationContext(16.0f).withCanonicalTileID(&meta.tileID);
  const auto matches = selection->candidates(rank, context);
  const auto remaining = selection->candidates(other, context);
  ASSERT_TRUE(matches.indices);
  ASSERT_TRUE(remaining.indices);
  EXPECT_EQ((std::vector<uint32_t>{0, 3, 6}), *matches.indices);
  EXPECT_EQ((std::vector<uint32_t>{4}), *remaining.indices);
  EXPECT_EQ(2u, stats.verifiedGroups);
  EXPECT_EQ(0u, stats.verificationFailures);
}

TEST(NativeGeometryTileData, CandidateLimitsFallBackWithoutPartialResults)
{
  NativeGeometryTileData data(selectionPayload());
  auto layer = data.getLayer("");
  auto filter = selectionFilter(R"(["==",["get","rc"],6])");
  const std::vector<const style::Filter*> filters{&filter, &filter};
  for (unsigned restriction = 0; restriction < 4; ++restriction)
  {
    FeatureCandidateLimits limits;
    if (restriction == 0) limits.features = 0;
    if (restriction == 1) limits.postingBytes = 1;
    if (restriction == 2) limits.atoms = 0;
    if (restriction == 3) limits.nodes = 0;
    featureselection::Statistics statistics;
    statistics.applied.mode = featureselection::Mode::Indexed;
    auto selection = data.createFeatureSelection(filters, statistics, false, limits);
    EXPECT_FALSE(selection);
    EXPECT_GT(statistics.limitFallbacks, 0u);
  }
  FeatureCandidateLimits limits;
  limits.scratchBytes = 1;
  featureselection::Statistics statistics;
  statistics.applied.mode = featureselection::Mode::Verify;
  auto selection = data.createFeatureSelection(filters, statistics, false, limits);
  ASSERT_TRUE(selection);
  const auto result = selection->candidates(filter, style::expression::EvaluationContext(5.0f));
  EXPECT_FALSE(result.indices);
  EXPECT_EQ(layer->featureCount(), result.size());
  EXPECT_EQ(0u, statistics.indexedGroups);
  EXPECT_EQ(0u, statistics.verifiedGroups);
  EXPECT_EQ(1u, statistics.limitFallbacks);

  auto unionFilter = selectionFilter(R"(["any",["==",["get","rc"],6],["==",["get","rc"],5]])");
  statistics = {};
  statistics.applied.mode = featureselection::Mode::Verify;
  limits.scratchBytes = 16;
  selection = data.createFeatureSelection({&unionFilter, &unionFilter}, statistics, false, limits);
  ASSERT_TRUE(selection);
  EXPECT_FALSE(selection->candidates(unionFilter, style::expression::EvaluationContext(5.0f)).indices);
  EXPECT_EQ(12u, statistics.scratchCapacityBytes);
  EXPECT_EQ(1u, statistics.limitFallbacks);
  EXPECT_EQ(0u, statistics.verifiedGroups);
}

TEST(NativeGeometryTileData, CandidateAdmissionAndEmptyResultsAreDistinct)
{
  NativeGeometryTileData data(selectionPayload());
  auto absent = selectionFilter(R"(["==",["get","rc"],999])");
  auto present = selectionFilter(R"(["==",["get","rc"],6])");
  featureselection::Statistics statistics;
  statistics.applied.mode = featureselection::Mode::Indexed;
  EXPECT_FALSE(data.createFeatureSelection({&absent}, statistics, false));
  statistics = {};
  statistics.applied.mode = featureselection::Mode::Verify;
  auto selection = data.createFeatureSelection({&absent, &present}, statistics, false);
  ASSERT_TRUE(selection);
  const auto empty = selection->candidates(absent, style::expression::EvaluationContext(5.0f));
  ASSERT_TRUE(empty.indices);
  EXPECT_EQ(0u, empty.size());
  EXPECT_EQ(1u, statistics.verifiedGroups);
  EXPECT_EQ(0u, statistics.verificationFailures);
}

TEST(NativeGeometryTileData, CandidateIndexMatchesShippedStyleFilters)
{
  auto root = std::filesystem::path(__FILE__).parent_path();
  for (unsigned i = 0; i < 4; ++i) root = root.parent_path();
  root /= "fam/assets/maplibre_styles";
  ASSERT_TRUE(std::filesystem::exists(root));
  NativeTileBuilder builder(metadata());
  for (uint64_t i = 0; i < 100; ++i)
  {
    PropertyMap p;
    for (const auto* key : {"rc", "cat", "lt", "pc", "mt"})
      if (i % 7) p[key] = int64_t(i % 20);
    if (i % 3) p["nm"] = std::string("name");
    if (i % 5) p["rf"] = std::string("ref");
    builder.appendFinal(FeatureType::Point, {{{100, 100}}}, std::move(p), i);
  }
  NativeGeometryTileData data(std::move(builder).seal());
  auto layer = data.getLayer("");
  for (const auto* name : {"mvt_day.json", "mvt_night.json", "mvt_overlay_day.json", "mvt_overlay_night.json"})
  {
    std::ifstream input(root / name);
    std::stringstream contents;
    contents << input.rdbuf();
    rapidjson::Document style;
    style.Parse(contents.str().c_str());
    ASSERT_FALSE(style.HasParseError());
    std::vector<style::Filter> filters;
    for (const auto& item : style["layers"].GetArray())
    {
      if (!item.HasMember("source") || std::string(item["source"].GetString()) != "automapa-roads"
          || !item.HasMember("filter")) continue;
      rapidjson::StringBuffer buffer;
      rapidjson::Writer<rapidjson::StringBuffer> writer(buffer);
      item["filter"].Accept(writer);
      filters.push_back(selectionFilter(buffer.GetString()));
    }
    std::vector<const style::Filter*> pointers;
    for (const auto& filter : filters) pointers.push_back(&filter);
    featureselection::Statistics statistics;
    statistics.applied.mode = featureselection::Mode::Verify;
    auto selection = data.createFeatureSelection(pointers, statistics, false);
    ASSERT_TRUE(selection);
    const auto canonical = metadata().tileID;
    for (const auto& filter : filters)
    {
      const auto candidates = selection->candidates(filter,
        style::expression::EvaluationContext(5.0f).withCanonicalTileID(&canonical));
      EXPECT_EQ(selectionMatches(*layer, filter, {layer->featureCount(), std::nullopt}),
                selectionMatches(*layer, filter, candidates));
    }
    EXPECT_EQ(0u, statistics.verificationFailures);
    EXPECT_GT(statistics.verifiedGroups, 0u);
  }
}
