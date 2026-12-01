#include <mln/test/util.hpp>

#include <mln/gfx/backend_scope.hpp>
#include <mln/gfx/context.hpp>
#include <mln/gfx/headless_frontend.hpp>
#include <mln/gl/defines.hpp>
#include <mln/map/map.hpp>
#include <mln/map/map_options.hpp>
#include <mln/platform/gl_functions.hpp>
#include <mln/renderer/line_traffic_code.hpp>
#include <mln/renderer/line_traffic_paint.hpp>
#include <mln/renderer/renderer.hpp>
#include <mln/storage/resource_options.hpp>
#include <mln/style/layer.hpp>
#include <mln/style/sources/geojson_source.hpp>
#include <mln/style/style.hpp>
#include <mln/tile/tile_id.hpp>
#include <mln/util/geo.hpp>
#include <mln/util/image.hpp>
#include <mln/util/io.hpp>
#include <mln/util/projection.hpp>
#include <mln/util/run_loop.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <limits>
#include <memory>
#include <sstream>
#include <string>
#include <thread>

using namespace mln;

namespace {

// Roads of one class drawn with the traffic inputs of the app: the traffic role of each layer, one state key with
// the traffic code, the origin, the paint uniform with the palette and the mark atlas.
constexpr Size imageSize{512, 256};
constexpr uint32_t tileX = 36590;
constexpr uint32_t tileY = 21580;
constexpr std::array<uint32_t, 8> palette{
    0x666666, 0x9f6060, 0xa49155, 0x559666, 0x333333, 0xdd2222, 0xeeb400, 0x00c333};
constexpr uint32_t fillColor = 0xf6c46a;
constexpr uint32_t casingColor = 0xa06a2a;
constexpr uint32_t outlineColor = 0xffffff;
constexpr uint32_t dirMarkColor = 0x2040c0;
constexpr uint32_t laneMarkColor = 0x000000;
constexpr int category = 3;

// The first road has the largest id, so the order of the roads in a tile is not the order of their ids.
constexpr uint64_t firstRoad = uint64_t{1} << 48;
constexpr uint64_t plainRoad = firstRoad + 9;
constexpr uint64_t splitRoad = firstRoad + 2;
constexpr uint64_t laneRoad = firstRoad + 3;
constexpr uint64_t twoPartRoad = firstRoad + 4;
constexpr uint64_t crossRoad = firstRoad + 5;
constexpr uint64_t baseRoad = firstRoad + 6;
constexpr uint64_t forwardPiece = firstRoad + 7;
constexpr uint64_t reversePiece = firstRoad + 8;

struct Traffic {
    uint8_t left;
    uint8_t right;
    uint16_t marker;
};

// Same packing as the road block worker of the app.
uint16_t marker(int dirs, bool multiline, bool split) {
    return static_cast<uint16_t>(1 + dirs + (multiline ? 4 : 0) + (split ? 8 : 0) + category * 16);
}

const std::array<std::pair<uint64_t, Traffic>, 5> states{{
    {splitRoad, {5, 7, marker(0, false, true)}},
    {laneRoad, {6, 6, marker(0, true, false)}},
    {twoPartRoad, {2, 2, marker(1, false, false)}},
    {forwardPiece, {4, 1, marker(1, false, true)}},
    {reversePiece, {3, 0, marker(1, false, true)}},
}};

std::string hex(uint32_t rgb) {
    char text[8];
    std::snprintf(text, sizeof(text), "#%06x", rgb);
    return std::string("\"") + text + "\"";
}

// The app colors roads by feature properties. A constant color takes the shader variant with a color uniform.
std::string baseColor(uint32_t rgb, bool featureColors) {
    return featureColors ? R"(["match",["get","cat"],)" + std::to_string(category) + "," + hex(rgb) + R"(,"#ffffff"])"
                         : hex(rgb);
}

// Without traffic the layers have no role and no origin, like the layers of variant A.
std::string styleJSON(bool featureColors, bool withTraffic = true) {
    const std::string traffic = R"("line-color":)" + baseColor(fillColor, featureColors) +
                                (withTraffic ? R"(,"line-traffic-origin":["number",["get","traffic_offset"],0])" : "");
    const std::string roads = R"("source":"roads","filter":["!",["has","xr"]])";
    const std::string round = R"("line-cap":"round","line-join":"round")";
    const std::string profileRole = withTraffic ? R"(,"line-traffic-role":1)" : "";
    const std::string hideRole = withTraffic ? R"(,"line-traffic-role":2)" : "";
    const std::string profile = R"("line-width":14,"line-road-fill-width":10,"line-road-casing-color":)" +
                                baseColor(casingColor, featureColors);
    return R"({"version":8,"sources":{"roads":{"type":"geojson","data":{"type":"FeatureCollection","features":[]}}},
        "layers":[{"id":"background","type":"background","paint":{"background-color":"#efe9dc"}},
        {"id":"primary-casing","type":"line",)" +
           roads + R"(,"layout":{)" + round + hideRole + R"(},"paint":{"line-width":14,"line-color":)" +
           baseColor(casingColor, featureColors) + R"(}},
        {"id":"primary-fill","type":"line",)" +
           roads + R"(,"layout":{)" + round + profileRole + R"(},"paint":{"line-width":10,)" + traffic + R"(}},
        {"id":"primary-composite","type":"line",)" +
           roads + R"(,"layout":{)" + round + R"(,"line-road-composite":true)" + profileRole + R"(},"paint":{)" +
           profile + R"(,"line-road-guard-width":14,)" + traffic + R"(}},
        {"id":"primary-crossing-fill","type":"line","source":"roads","filter":["==",["get","xr"],1],
        "layout":{"line-cap":"butt","line-join":"round","line-road-composite":true)" +
           profileRole + R"(},"paint":{)" + profile +
           R"(,"line-road-guard-width":0,"line-road-length":["get","__road_profile_length"],
        "line-road-profile-range":["number",["get","xt"],2047],)" +
           traffic + "}}]}";
}

// Screen position of the unpitched view, the view shows the middle half of one z16 tile.
LatLng at(double x, double y) {
    return Projection::unproject({tileX * 512.0 + x, tileY * 512.0 + 128.0 + y}, 65536.0);
}

GeoJSONFeature& addRoad(FeatureCollection& roads,
                        uint64_t id,
                        std::initializer_list<std::pair<double, double>> points) {
    auto& road = roads.emplace_back();
    road.id = id;
    road.properties["cat"] = int64_t{category};
    mapbox::geojson::line_string line;
    for (const auto& [x, y] : points) {
        const auto point = at(x, y);
        line.emplace_back(point.longitude(), point.latitude());
    }
    road.geometry = std::move(line);
    return road;
}

FeatureCollection roads() {
    FeatureCollection roads;
    // The app puts the guard table of a tile on one road per class: the tile rect with a halo of half a tile, then
    // the guard points.
    const auto southWest = at(-256, 640);
    const auto northEast = at(768, -384);
    const auto junction = at(440, 116);
    std::ostringstream guards;
    guards.precision(17);
    guards << '[' << southWest.longitude() << ',' << southWest.latitude() << ',' << northEast.longitude() << ','
           << northEast.latitude() << ',' << junction.longitude() << ',' << junction.latitude() << ']';
    addRoad(roads, plainRoad, {{40, 36}, {472, 36}}).properties["road_composite_guards"] = guards.str();
    addRoad(roads, splitRoad, {{40, 76}, {472, 76}});
    addRoad(roads, laneRoad, {{40, 116}, {472, 116}});
    // One road clipped into two parts. The second part starts 210 px (3360 tile units) from the road origin, which is
    // not a whole number of mark periods, so a lost origin moves its marks.
    addRoad(roads, twoPartRoad, {{40, 156}, {250, 156}});
    addRoad(roads, twoPartRoad, {{250, 156}, {472, 156}}).properties["traffic_offset"] = 3360.0;
    addRoad(roads, baseRoad, {{40, 200}, {472, 200}});
    addRoad(roads, crossRoad, {{440, 16}, {440, 240}});
    // Crossing profiles of one piece: the first half in its own direction, the second half reversed.
    auto& forward = addRoad(roads, forwardPiece, {{150, 200}, {362, 200}});
    forward.properties["xr"] = int64_t{1};
    forward.properties["xt"] = int64_t{1024};
    forward.properties["traffic_offset"] = 1000.0;
    auto& reverse = addRoad(roads, reversePiece, {{150, 200}, {362, 200}});
    reverse.properties["xr"] = int64_t{1};
    reverse.properties["xt"] = int64_t{-1 - (1024 * 2048 + 2047)};
    reverse.properties["traffic_offset"] = 5152.0;
    return roads;
}

LineTrafficPaint trafficPaint() {
    // Insets and outline as the Android defaults of mode 0: base texture 9 texels wide, one texel of outline, white
    // outline. The lane scales differ so that the multi lane width shows.
    LineTrafficPaint paint;
    paint.widths[category] = 12.0f;
    paint.singleLaneScale = 1.0f;
    paint.multiLaneScale = 1.5f;
    paint.enabled = 1.0f;
    paint.outline = Color(1.0f, 1.0f, 1.0f, 1.0f);
    paint.monoInset = 1.0f / 9.0f;
    paint.splitOuterInset = 1.0f / 9.0f;
    paint.splitInnerInset = 0.5f / 9.0f;
    paint.inverseTexelWidth = 9.0f;
    for (std::size_t i = 0; i < palette.size(); ++i) {
        const auto rgb = palette[i];
        paint.setPaletteColor(i, Color((rgb >> 16) / 255.0f, ((rgb >> 8) & 255) / 255.0f, (rgb & 255) / 255.0f, 1.0f));
    }
    return paint;
}

// Eight columns, one per mark slot. Slot 1 has dashes along the road, slot 4 has two lane stripes.
std::shared_ptr<PremultipliedImage> markAtlas() {
    auto atlas = std::make_shared<PremultipliedImage>(Size{128, 32});
    std::fill_n(atlas->data.get(), atlas->bytes(), uint8_t{0});
    const auto paint = [&](uint32_t column, uint32_t x0, uint32_t x1, uint32_t y0, uint32_t y1, uint32_t rgb) {
        for (uint32_t y = y0; y < y1; ++y) {
            for (uint32_t x = x0; x < x1; ++x) {
                auto* pixel = atlas->data.get() + (y * 128 + column * 16 + x) * 4;
                pixel[0] = rgb >> 16;
                pixel[1] = (rgb >> 8) & 255;
                pixel[2] = rgb & 255;
                pixel[3] = 255;
            }
        }
    };
    paint(1, 4, 12, 0, 12, dirMarkColor);
    paint(4, 1, 4, 0, 24, laneMarkColor);
    paint(4, 12, 15, 0, 24, laneMarkColor);
    return atlas;
}

void clearTraffic(Renderer& renderer, uint64_t id) {
    renderer.removeFeatureState("roads", std::nullopt, std::to_string(id), std::string(lineTrafficCodeStateKey));
}

// Palette entries count from 1 in the code, 0 means no color.
void setTraffic(Renderer& renderer, uint64_t id, const Traffic& traffic) {
    const uint64_t code = (traffic.left + 1) + (traffic.right + 1) * 16 + uint64_t{traffic.marker} * 256;
    renderer.setFeatureState("roads", std::nullopt, std::to_string(id), {{lineTrafficCodeStateKey, code}});
}

struct Box {
    uint32_t x0, y0, x1, y1;
};

constexpr Box wholeImage{0, 0, imageSize.width, imageSize.height};

bool isColor(const PremultipliedImage& image, uint32_t x, uint32_t y, uint32_t rgb) {
    const auto* pixel = image.data.get() + (y * image.size.width + x) * 4;
    return pixel[0] == (rgb >> 16) && pixel[1] == ((rgb >> 8) & 255) && pixel[2] == (rgb & 255) && pixel[3] == 255;
}

int count(const PremultipliedImage& image, uint32_t rgb, Box box = wholeImage) {
    int result = 0;
    for (uint32_t y = box.y0; y < box.y1; ++y) {
        for (uint32_t x = box.x0; x < box.x1; ++x) {
            result += isColor(image, x, y, rgb);
        }
    }
    return result;
}

double meanY(const PremultipliedImage& image, uint32_t rgb, Box box) {
    double sum = 0;
    int pixels = 0;
    for (uint32_t y = box.y0; y < box.y1; ++y) {
        for (uint32_t x = box.x0; x < box.x1; ++x) {
            if (isColor(image, x, y, rgb)) {
                sum += y;
                ++pixels;
            }
        }
    }
    return pixels ? sum / pixels : std::numeric_limits<double>::quiet_NaN();
}

int transitions(const PremultipliedImage& image, uint32_t rgb, uint32_t y, uint32_t x0, uint32_t x1) {
    int result = 0;
    for (uint32_t x = x0 + 1; x < x1; ++x) {
        result += isColor(image, x, y, rgb) != isColor(image, x - 1, y, rgb);
    }
    return result;
}

std::size_t differing(const PremultipliedImage& first, const PremultipliedImage& second, Box box = wholeImage) {
    std::size_t result = 0;
    for (uint32_t y = box.y0; y < box.y1; ++y) {
        const auto offset = (y * first.size.width + box.x0) * 4;
        for (uint32_t x = 0; x < box.x1 - box.x0; ++x) {
            const auto* pixel = first.data.get() + offset + x * 4;
            result += !std::equal(pixel, pixel + 4, second.data.get() + offset + x * 4);
        }
    }
    return result;
}

// Exact pixel counts of the palette, then fill, casing, outline, dir mark and lane mark.
using Counts = std::array<int, 13>;

Counts colorCounts(const PremultipliedImage& image) {
    Counts result{};
    for (std::size_t i = 0; i < palette.size(); ++i) {
        result[i] = count(image, palette[i]);
    }
    result[8] = count(image, fillColor);
    result[9] = count(image, casingColor);
    result[10] = count(image, outlineColor);
    result[11] = count(image, dirMarkColor);
    result[12] = count(image, laneMarkColor);
    return result;
}

// Number of pixels that differ from the expected image in any channel. With update the expected image is written.
std::size_t differingPixels(const std::string& name, const PremultipliedImage& image, bool update) {
    const std::string base = "test/fixtures/line_traffic/" + name;
    if (update) {
        std::filesystem::create_directories(base);
        util::write_file(base + "/expected.png", encodePNG(image));
        return 0;
    }
    const auto expected = decodeImage(util::read_file(base + "/expected.png"));
    if (expected.size != image.size) return image.size.area();
    const auto result = differing(image, expected);
    try {
        if (result) util::write_file(base + "/actual.png", encodePNG(image));
    } catch (const std::exception&) {
        // A read only checkout cannot keep the actual image, the count still fails the test.
    }
    return result;
}

void expectImage(const std::string& name, const PremultipliedImage& image, const Counts& expected, bool update) {
    EXPECT_EQ(0u, differingPixels(name, image, update)) << name;
    const auto counts = colorCounts(image);
    EXPECT_EQ(expected, counts) << name;
    if (update) {
        std::cout << name << ":";
        for (const auto value : counts) std::cout << ' ' << value;
        std::cout << '\n';
    }
}

PremultipliedImage drawWithoutTraffic(bool featureColors) {
    util::RunLoop loop;
    HeadlessFrontend frontend{imageSize, 1};
    Map map(frontend,
            MapObserver::nullObserver(),
            MapOptions().withMapMode(MapMode::Static).withSize(imageSize),
            ResourceOptions().withCachePath(":memory:").withAssetPath("test/fixtures/api/assets"));
    map.getStyle().loadJSON(styleJSON(featureColors, false));
    static_cast<style::GeoJSONSource*>(map.getStyle().getSource("roads"))->setGeoJSON(roads());
    map.jumpTo(CameraOptions().withCenter(at(256, 128)).withZoom(16.0));
    return frontend.render(map).image;
}

// UPDATE=1 lets the run with feature colors write the expected images, the other run compares with them.
void drawTrafficProfiles(bool featureColors) {
    const bool update = featureColors && std::getenv("UPDATE");
    const auto variantA = drawWithoutTraffic(featureColors);
    util::RunLoop loop;
    HeadlessFrontend frontend{imageSize, 1};
    Map map(frontend,
            MapObserver::nullObserver(),
            MapOptions().withMapMode(MapMode::Static).withSize(imageSize),
            ResourceOptions().withCachePath(":memory:").withAssetPath("test/fixtures/api/assets"));
    map.getStyle().loadJSON(styleJSON(featureColors));
    static_cast<style::GeoJSONSource*>(map.getStyle().getSource("roads"))->setGeoJSON(roads());
    map.jumpTo(CameraOptions().withCenter(at(256, 128)).withZoom(16.0));
    frontend.render(map);
    std::string gpu;
    {
        gfx::BackendScope scope{*frontend.getBackend()};
        gpu = reinterpret_cast<const char*>(platform::glGetString(GL_RENDERER));
    }
    if (gpu.find("llvmpipe") == std::string::npos) {
        GTEST_SKIP() << "The expected images come from llvmpipe, this GPU is " << gpu;
    }
    auto& renderer = *frontend.getRenderer();
    renderer.setLineTrafficPaint(trafficPaint());

    const Box plainBox{60, 26, 400, 47};
    const Box splitBox{60, 64, 400, 89};
    const Box laneBox{60, 100, 400, 133};
    const Box twoPartBox{60, 144, 400, 169};
    const Box splitRow{0, 64, imageSize.width, 89};
    const Box forwardBox{160, 190, 246, 211};
    const Box reverseBox{268, 190, 352, 211};
    // Inside the split road and the lane road where the cross road passes over or joins them.
    const Box bridgeBox{430, 72, 451, 81};
    const Box junctionBox{430, 110, 451, 123};

    // The paint is on but no road has a state yet. Buckets without codes draw exactly like variant A.
    const Counts plainCounts{0, 0, 0, 0, 0, 0, 0, 0, 23422, 9444, 0, 0, 0};
    const auto plain = frontend.render(map).image;
    expectImage("no-codes", plain, plainCounts, update);
    EXPECT_EQ(0u, differing(plain, variantA));
    EXPECT_GT(count(plain, casingColor, splitBox), 0);

    for (const auto& [id, traffic] : states) setTraffic(renderer, id, traffic);
    const auto profiles = frontend.render(map).image;
    expectImage(
        "profiles", profiles, Counts{306, 306, 3344, 306, 306, 1254, 5032, 1254, 8644, 3852, 844, 0, 0}, update);
    // The casing of a road with a profile hides, the road without state keeps it.
    EXPECT_EQ(0, count(profiles, casingColor, splitBox));
    EXPECT_GT(count(profiles, casingColor, plainBox), 0);
    EXPECT_EQ(0, count(profiles, palette[5], plainBox) + count(profiles, palette[7], plainBox));
    // Left is north on an eastbound road.
    EXPECT_GT(count(profiles, palette[5], splitBox), 0);
    EXPECT_GT(count(profiles, palette[7], splitBox), 0);
    EXPECT_LT(meanY(profiles, palette[5], splitBox), meanY(profiles, palette[7], splitBox));
    // The multi lane profile is wider than the single lane one.
    const Box laneColumn{100, laneBox.y0, 101, laneBox.y1};
    const Box splitColumn{100, splitBox.y0, 101, splitBox.y1};
    EXPECT_GT(count(profiles, palette[6], laneColumn),
              count(profiles, palette[5], splitColumn) + count(profiles, palette[7], splitColumn) + 4);
    EXPECT_GT(count(profiles, palette[2], twoPartBox), 0);
    // The reversed profile range swaps the sides.
    EXPECT_LT(meanY(profiles, palette[4], forwardBox), meanY(profiles, palette[1], forwardBox));
    EXPECT_GT(meanY(profiles, palette[3], reverseBox), meanY(profiles, palette[0], reverseBox));
    // The composite draws the cross road with its casing over the split road, the guard opens the junction.
    EXPECT_GT(count(profiles, casingColor, bridgeBox), 0);
    EXPECT_EQ(0, count(profiles, casingColor, junctionBox));
    EXPECT_EQ(0u, differing(profiles, frontend.render(map).image));

    map.getStyle().getLayer("primary-composite")->setVisibility(style::VisibilityType::None);
    EXPECT_EQ(0, count(frontend.render(map).image, casingColor, bridgeBox));
    map.getStyle().getLayer("primary-composite")->setVisibility(style::VisibilityType::Visible);

    renderer.setLineTrafficAtlas(markAtlas(), true);
    const auto marks = frontend.render(map).image;
    expectImage("marks", marks, Counts{171, 183, 1768, 171, 183, 1254, 3712, 1254, 8644, 3852, 168, 744, 1752}, update);
    // Slot 1 draws dashes on both parts of the clipped road, slot 0 has no marks, slot 4 has lane stripes.
    EXPECT_GT(count(marks, dirMarkColor, Box{60, 144, 244, 169}), 0);
    EXPECT_GT(count(marks, dirMarkColor, Box{256, 144, 400, 169}), 0);
    EXPECT_GT(count(marks, dirMarkColor, forwardBox), 0);
    EXPECT_GT(count(marks, dirMarkColor, reverseBox), 0);
    EXPECT_GE(transitions(marks, dirMarkColor, 156, 60, 400), 20);
    EXPECT_EQ(0, count(marks, dirMarkColor, splitBox) + count(marks, laneMarkColor, splitBox));
    EXPECT_GT(count(marks, laneMarkColor, laneBox), 0);

    // A changed state redraws only its road, a removed state draws the road without traffic.
    setTraffic(renderer, splitRoad, {7, 5, marker(0, false, true)});
    const auto swapped = frontend.render(map).image;
    EXPECT_GT(differing(marks, swapped), 0u);
    EXPECT_EQ(differing(marks, swapped), differing(marks, swapped, splitRow));
    EXPECT_LT(meanY(swapped, palette[7], splitBox), meanY(swapped, palette[5], splitBox));
    setTraffic(renderer, splitRoad, states[0].second);
    EXPECT_EQ(0u, differing(marks, frontend.render(map).image));
    for (const auto& [id, traffic] : states) clearTraffic(renderer, id);
    EXPECT_EQ(0u, differing(plain, frontend.render(map).image));
    for (const auto& [id, traffic] : states) setTraffic(renderer, id, traffic);
    EXPECT_EQ(0u, differing(marks, frontend.render(map).image));
    // A cleared paint with codes still in the buckets draws like roads without traffic in the old drawing, which
    // differs from variant A by one level on some edge pixels.
    renderer.setLineTrafficPaint({});
    expectImage("plain", frontend.render(map).image, plainCounts, update);
    renderer.setLineTrafficPaint(trafficPaint());
    EXPECT_EQ(0u, differing(marks, frontend.render(map).image));

    map.jumpTo(CameraOptions().withPitch(25.0));
    const auto pitched = frontend.render(map).image;
    expectImage(
        "marks-pitch-25", pitched, Counts{232, 302, 1906, 309, 240, 792, 3279, 795, 6974, 1339, 0, 1090, 1188}, update);
    EXPECT_GT(count(pitched, dirMarkColor), 0);
    EXPECT_GT(count(pitched, palette[5]), 0);
}

} // namespace

TEST(LineTrafficImage, FeatureColors) {
    drawTrafficProfiles(true);
}

// The base color is a vertex attribute in one run and a uniform in the other, both draw the same images.
TEST(LineTrafficImage, ConstantColors) {
    drawTrafficProfiles(false);
}

// A straight road part with round caps has 8 vertices, a crossing piece with butt caps 4.
constexpr std::size_t straightRoadVertices = 8;
constexpr std::size_t crossingPieceVertices = 4;

// Vertex bytes and buffers the GL backend uploads and creates while the codes change.
TEST(LineTrafficUpload, OneRoadUploadsItsCodes) {
    util::RunLoop loop;
    HeadlessFrontend frontend{imageSize, 1};
    Map map(frontend,
            MapObserver::nullObserver(),
            MapOptions().withMapMode(MapMode::Static).withSize(imageSize),
            ResourceOptions().withCachePath(":memory:").withAssetPath("test/fixtures/api/assets"));
    map.getStyle().loadJSON(styleJSON(true));
    static_cast<style::GeoJSONSource*>(map.getStyle().getSource("roads"))->setGeoJSON(roads());
    map.jumpTo(CameraOptions().withCenter(at(256, 128)).withZoom(16.0));
    frontend.render(map);
    auto& renderer = *frontend.getRenderer();
    renderer.setLineTrafficPaint(trafficPaint());
    renderer.setLineTrafficAtlas(markAtlas(), true);

    const auto stats = [&] {
        gfx::BackendScope scope{*frontend.getBackend()};
        return frontend.getBackend()->getContext().renderingStats();
    };
    struct Frame {
        PremultipliedImage image;
        std::size_t vertexBytes;
        std::size_t buffers;
        int vertexMemory;
        int vertexBuffers;
    };
    const auto render = [&] {
        const auto before = stats();
        auto image = frontend.render(map).image;
        const auto after = stats();
        return Frame{std::move(image),
                     after.vertexUpdateBytes - before.vertexUpdateBytes,
                     after.totalBuffers - before.totalBuffers,
                     after.memVertexBuffers,
                     after.numVertexBuffers};
    };
    for (const auto& [id, traffic] : states) setTraffic(renderer, id, traffic);
    render();

    const auto idle = render();
    EXPECT_EQ(0u, idle.vertexBytes);
    EXPECT_EQ(0u, idle.buffers);

    // A straight road has the same vertex count in the casing, fill and composite buckets, 4 B each.
    setTraffic(renderer, splitRoad, {7, 5, marker(0, false, true)});
    const auto split = render();
    EXPECT_EQ(3u * 4u * straightRoadVertices, split.vertexBytes);
    EXPECT_EQ(0u, split.buffers);
    setTraffic(renderer, laneRoad, {1, 1, marker(0, true, false)});
    EXPECT_EQ(split.vertexBytes, render().vertexBytes);
    EXPECT_EQ(0u, render().vertexBytes);

    // The palette is a uniform, a new color needs no layout and no vertex data.
    auto paint = trafficPaint();
    paint.setPaletteColor(1, Color(1.0f, 0.0f, 1.0f, 1.0f));
    renderer.setLineTrafficPaint(paint);
    const auto recolored = render();
    EXPECT_EQ(0u, recolored.vertexBytes);
    EXPECT_EQ(0u, recolored.buffers);
    EXPECT_GT(count(recolored.image, 0xff00ff), 0);

    // Without states the buckets drop their codes and the GL buffers go with them: seven straight road parts in the
    // casing, fill and composite buckets and two crossing pieces. Path distances stay with their buckets.
    for (const auto& [id, traffic] : states) clearTraffic(renderer, id);
    const auto cleared = render();
    EXPECT_EQ(idle.vertexBuffers - 4, cleared.vertexBuffers);
    EXPECT_EQ(static_cast<int>(4 * (3 * 7 * straightRoadVertices + 2 * crossingPieceVertices)),
              idle.vertexMemory - cleared.vertexMemory);
    EXPECT_EQ(cleared.vertexMemory, render().vertexMemory);
}

namespace {

// Code and path distance bytes of all buckets, the casing has no path distances.
constexpr int codeBytes = static_cast<int>(4 * (3 * 7 * straightRoadVertices + 2 * crossingPieceVertices));
constexpr int pathBytes = static_cast<int>(4 * (2 * 7 * straightRoadVertices + 2 * crossingPieceVertices));
const std::array<std::string, 4> roadLayers{
    "primary-casing", "primary-fill", "primary-composite", "primary-crossing-fill"};

// Continuous mode as in the app, with frames drawn one by one. A tile that stops being drawn is first held for two
// placements, without placement transitions that is two frames.
class ContinuousTraffic {
public:
    struct Frame {
        PremultipliedImage image;
        int vertexMemory;
        int vertexBuffers;
    };

    ContinuousTraffic()
        : frontend(imageSize,
                   1,
                   gfx::HeadlessBackend::SwapBehaviour::NoFlush,
                   gfx::ContextMode::Unique,
                   std::nullopt,
                   /*invalidateOnUpdate=*/false),
          map(frontend,
              MapObserver::nullObserver(),
              MapOptions().withMapMode(MapMode::Continuous).withSize(imageSize),
              ResourceOptions().withCachePath(":memory:").withAssetPath("test/fixtures/api/assets")) {
        map.getStyle().loadJSON(styleJSON(true));
        map.getStyle().setTransitionOptions(style::TransitionOptions{std::nullopt, std::nullopt, false});
        static_cast<style::GeoJSONSource*>(map.getStyle().getSource("roads"))->setGeoJSON(roads());
        goHome();
        renderer().setLineTrafficPaint(trafficPaint());
        renderer().setLineTrafficAtlas(markAtlas(), true);
        // States set before the first frame would be lost, the renderer has no source yet.
        settle();
    }

    Renderer& renderer() { return *frontend.getRenderer(); }
    void goHome() { map.jumpTo(CameraOptions().withCenter(at(256, 128)).withZoom(16.0)); }
    // Sixteen tiles to the east, where the roads source has no features.
    void goAway() { map.jumpTo(CameraOptions().withCenter(at(256 + 16 * 512, 128)).withZoom(16.0)); }
    void setStates() {
        for (const auto& [id, traffic] : states) setTraffic(renderer(), id, traffic);
    }

    // Each frame gets new update parameters with the current time, as the app does.
    Frame frame() {
        map.triggerRepaint();
        loop.runOnce();
        frontend.renderFrame();
        gfx::BackendScope scope{*frontend.getBackend()};
        const auto& stats = frontend.getBackend()->getContext().renderingStats();
        return {frontend.readStillImage(), stats.memVertexBuffers, stats.numVertexBuffers};
    }

    // Frames until the view is loaded, then two more for the releases of the last frames.
    Frame settle() {
        frame();
        for (int i = 0; i < 2000 && !map.isFullyLoaded(); ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            frame();
        }
        EXPECT_TRUE(map.isFullyLoaded());
        frame();
        return frame();
    }

    util::RunLoop loop;
    HeadlessFrontend frontend;
    Map map;
};

} // namespace

// A tile that is not drawn frees its codes and path distance buffers. Drawn again it gets the whole state back.
TEST(LineTrafficRelease, CameraAwayAndBack) {
    ContinuousTraffic t;
    const auto clean = t.settle();
    t.goAway();
    const auto cleanAway = t.settle();
    t.goHome();
    EXPECT_EQ(clean.vertexMemory, t.settle().vertexMemory);

    t.setStates();
    const auto home = t.settle();
    EXPECT_EQ(codeBytes + pathBytes, home.vertexMemory - clean.vertexMemory);
    EXPECT_EQ(4 + 3, home.vertexBuffers - clean.vertexBuffers);
    EXPECT_GT(differing(clean.image, home.image), 0u);
    setTraffic(t.renderer(), splitRoad, {7, 5, marker(0, false, true)});
    const auto swapped = t.settle();
    EXPECT_GT(differing(home.image, swapped.image), 0u);
    setTraffic(t.renderer(), splitRoad, states[0].second);
    EXPECT_EQ(0u, differing(home.image, t.settle().image));

    // The line layers drop the drawables of the tile while it is held for fading, when the hold ends the tile goes
    // into the cache with its codes and path distance buffers freed.
    t.goAway();
    const auto away = t.settle();
    EXPECT_EQ(cleanAway.vertexMemory, away.vertexMemory);
    EXPECT_EQ(cleanAway.vertexBuffers, away.vertexBuffers);

    t.goHome();
    const auto back = t.settle();
    EXPECT_EQ(0u, differing(home.image, back.image));
    EXPECT_EQ(home.vertexMemory, back.vertexMemory);
    EXPECT_EQ(home.vertexBuffers, back.vertexBuffers);

    // A state that changes while the tile is away arrives when it is drawn again.
    t.goAway();
    t.settle();
    setTraffic(t.renderer(), splitRoad, {7, 5, marker(0, false, true)});
    t.settle();
    t.goHome();
    const auto changed = t.settle();
    EXPECT_EQ(0u, differing(swapped.image, changed.image));
    EXPECT_EQ(home.vertexMemory, changed.vertexMemory);
}

// No layer of the source can draw at this zoom, so the tiles go into the cache. The layers that skip prepare keep
// their drawables and with them the old codes and path distances.
TEST(LineTrafficRelease, SourceOutOfZoomAndBack) {
    ContinuousTraffic t;
    t.setStates();
    const auto home = t.settle();
    setTraffic(t.renderer(), splitRoad, {7, 5, marker(0, false, true)});
    const auto swapped = t.settle();
    setTraffic(t.renderer(), splitRoad, states[0].second);
    EXPECT_EQ(0u, differing(home.image, t.settle().image));

    const auto setMinZoom = [&](float zoom) {
        for (const auto& id : roadLayers) t.map.getStyle().getLayer(id)->setMinZoom(zoom);
    };
    setMinZoom(18.0f);
    const auto hidden = t.settle();
    EXPECT_EQ(0, count(hidden.image, fillColor) + count(hidden.image, casingColor));
    EXPECT_EQ(home.vertexMemory, hidden.vertexMemory);
    setMinZoom(0.0f);
    const auto shown = t.settle();
    EXPECT_EQ(0u, differing(home.image, shown.image));
    EXPECT_EQ(home.vertexMemory, shown.vertexMemory);
    EXPECT_EQ(home.vertexBuffers, shown.vertexBuffers);

    setMinZoom(18.0f);
    t.settle();
    setTraffic(t.renderer(), splitRoad, {7, 5, marker(0, false, true)});
    t.settle();
    setMinZoom(0.0f);
    const auto changed = t.settle();
    EXPECT_EQ(0u, differing(swapped.image, changed.image));
    EXPECT_EQ(home.vertexMemory, changed.vertexMemory);
}

// The source draws nothing while the camera moves, so the tile goes into the cache. When the layers show again
// elsewhere their old drawables go and the codes go with them, the path distance buffer stays in the cached tile.
TEST(LineTrafficRelease, SourceHiddenWhileMoving) {
    ContinuousTraffic t;
    t.goAway();
    const auto cleanAway = t.settle();
    t.goHome();
    t.settle();
    t.setStates();
    t.settle();
    const auto setMinZoom = [&](float zoom) {
        for (const auto& id : roadLayers) t.map.getStyle().getLayer(id)->setMinZoom(zoom);
    };
    setMinZoom(18.0f);
    t.settle();
    t.goAway();
    t.settle();
    setMinZoom(0.0f);
    const auto shown = t.settle();
    EXPECT_EQ(pathBytes, shown.vertexMemory - cleanAway.vertexMemory);
    EXPECT_EQ(3, shown.vertexBuffers - cleanAway.vertexBuffers);
}

// Hidden layers lay the tiles out again, the old tiles are released before they go.
TEST(LineTrafficRelease, HiddenLayersAndBack) {
    ContinuousTraffic t;
    t.setStates();
    const auto home = t.settle();
    setTraffic(t.renderer(), splitRoad, {7, 5, marker(0, false, true)});
    const auto swapped = t.settle();
    setTraffic(t.renderer(), splitRoad, states[0].second);
    EXPECT_EQ(0u, differing(home.image, t.settle().image));

    const auto setVisible = [&](bool visible) {
        for (const auto& id : roadLayers) {
            t.map.getStyle().getLayer(id)->setVisibility(visible ? style::VisibilityType::Visible
                                                                 : style::VisibilityType::None);
        }
    };
    setVisible(false);
    t.settle();
    setVisible(true);
    const auto shown = t.settle();
    EXPECT_EQ(0u, differing(home.image, shown.image));
    EXPECT_EQ(home.vertexMemory, shown.vertexMemory);
    EXPECT_EQ(home.vertexBuffers, shown.vertexBuffers);

    setVisible(false);
    t.settle();
    setTraffic(t.renderer(), splitRoad, {7, 5, marker(0, false, true)});
    t.settle();
    setVisible(true);
    const auto changed = t.settle();
    EXPECT_EQ(0u, differing(swapped.image, changed.image));
    EXPECT_EQ(home.vertexMemory, changed.vertexMemory);
}
