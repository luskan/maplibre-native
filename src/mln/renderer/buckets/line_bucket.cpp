#include <mln/renderer/buckets/line_bucket.hpp>
#include <mln/renderer/buckets/line_road_length.hpp>
#include <mln/renderer/bucket_parameters.hpp>
#include <mln/renderer/line_traffic_code.hpp>
#include <mln/renderer/line_visibility.hpp>
#include <mln/style/layers/line_layer_impl.hpp>
#include <mln/util/math.hpp>
#include <mln/util/constants.hpp>
#include <mln/gfx/polyline_generator.hpp>

#include <cassert>
#include <utility>
#include <cmath>
#include <rapidjson/document.h>
#include <mutex>
#include <charconv>
#include <vector>

namespace mln {

using namespace style;

uint32_t linevisibility::Options::categoryMask(const GeometryTileFeature& feature) const {
    if (!switchable || (view && !view->requiredAttribute.empty() && !feature.getValue(view->requiredAttribute))) {
        return 0;
    }
    const auto value = feature.getValue(category);
    if (!value) return 0;
    const auto cls = numericValue<double>(*value);
    if (!cls || !(*cls >= 0 && *cls < 32) || *cls != std::floor(*cls)) return 0;
    return (1u << static_cast<unsigned>(*cls)) & switchable;
}

linevisibility::Frame*& linevisibility::frameSlot() noexcept {
    static thread_local Frame* current = nullptr;
    return current;
}

LineBucket::LineBucket(LineBucket::PossiblyEvaluatedLayoutProperties layout_,
                       const std::map<std::string, Immutable<LayerProperties>>& layerPaintProperties,
                       const float zoom_,
                       const uint32_t overscaling_,
                       const float paintZoomBias,
                       const bool useLineWidthZoomCoveringStops,
                       std::shared_ptr<const linevisibility::Options> config)
    : layout(std::move(layout_)),
      zoom(zoom_),
      overscaling(overscaling_) {
#if MLN_RENDER_BACKEND_OPENGL
    const float role = layout.get<LineTrafficRole>();
    trafficRole = role == 1.f ? 1 : role == 2.f ? 2 : 0;
    if (trafficRole == 1) pathDistances = std::make_shared<gfx::VertexVector<float>>();
    if (config && config->accept) {
        for (const auto& pair : layerPaintProperties) {
            const auto& layer = static_cast<const LineLayerProperties&>(*pair.second).layerImpl();
            if (config->accept(layer.source, layer.id)) {
                visibility = std::make_unique<linevisibility::Index>();
                visibility->config = std::move(config);
                break;
            }
        }
    }
    // Layers of one bucket agree on the guard, it is part of their layout difference.
    roadGuardRequired =
        layout.get<LineRoadComposite>() && !layerPaintProperties.empty() &&
        static_cast<const LineLayerProperties&>(*layerPaintProperties.begin()->second).layerImpl().hasRoadGuard();
#endif
    for (const auto& pair : layerPaintProperties) {
        paintPropertyBinders.emplace(
            std::piecewise_construct,
            std::forward_as_tuple(pair.first),
            std::forward_as_tuple(
                getEvaluated<LineLayerProperties>(pair.second), zoom + paintZoomBias, useLineWidthZoomCoveringStops));
    }
}

LineBucket::~LineBucket() {
    sharedVertices->release();
}

void LineBucket::addFeature(const GeometryTileFeature& feature,
                            const GeometryCollection& geometryCollection,
                            const ImagePositions& patternPositions,
                            const PatternLayerMap& patternDependencies,
                            std::size_t index,
                            const CanonicalTileID& canonical) {
    if (layout.get<LineRoadComposite>()) {
        if (auto value = feature.getValue("road_composite_guards")) {
            auto const* encoded = value->getString();
            rapidjson::Document table;
            if (encoded && encoded->size() <= 131072) table.Parse(encoded->c_str());
            if (encoded && !table.HasParseError() && table.IsArray() && table.Size() >= 4
                && table.Size() <= 2052 && table.Size() % 2 == 0) {
                if (roadGuardTableSeen && roadGuardKey != *encoded) roadGuardTableInvalid = true;
                std::vector<Point<double>> points;
                auto project = [&](double lon, double lat) {
                    double const scale = std::ldexp(8192.0, canonical.z);
                    double const y = (0.5 - std::log(std::tan(0.7853981633974483
                        + lat * 0.008726646259971648)) / 6.283185307179586) * scale;
                    return Point<double>{(lon / 360.0 + 0.5) * scale - canonical.x * 8192.0,
                        y - canonical.y * 8192.0};
                };
                for (rapidjson::SizeType i = 0; i < table.Size(); i += 2) {
                    if (!table[i].IsNumber() || !table[i + 1].IsNumber()) {
                        roadGuardTableInvalid = true;
                        break;
                    }
                    double const lon = table[i].GetDouble(), lat = table[i + 1].GetDouble();
                    if (!std::isfinite(lon) || !std::isfinite(lat) || std::abs(lat) > 85.0 || std::abs(lon) > 180.0) {
                        roadGuardTableInvalid = true;
                        break;
                    }
                    points.push_back(project(lon, lat));
                }
                if (!roadGuardTableInvalid) {
                    std::array<float, 4> rect = {static_cast<float>(points[0].x), static_cast<float>(points[1].y),
                        static_cast<float>(points[1].x - points[0].x),
                        static_cast<float>(points[0].y - points[1].y)};
                    if (rect[2] <= 0 || rect[3] <= 0 || rect[2] > 32768 || rect[3] > 32768
                        || (roadGuardTableSeen && rect != roadGuardRect)) {
                        roadGuardTableInvalid = true;
                    } else if (!roadGuardTableSeen) {
                        roadGuardRect = rect;
                        roadGuardKey = *encoded;
                        roadGuardTile = canonical;
                        roadGuards.assign(points.begin() + 2, points.end());
                        roadGuardTableSeen = true;
                    }
                }
            } else {
                roadGuardTableInvalid = true;
            }
        }
    }
    auto const vertexStart = vertices.elements();
    const auto indexStart = triangles.elements();
    for (auto& line : geometryCollection) {
        addGeometry(line, feature, canonical);
    }
    if (visibility && visibility->config->switchable && triangles.elements() > indexStart) {
        visibility->record(indexStart, triangles.elements(), visibility->config->categoryMask(feature));
    }
    if (trafficRole != 0 && vertices.elements() > vertexStart) {
        const auto id = feature.getID();
        if (id.is<uint64_t>()) {
            trafficRanges.add(
                id.get<uint64_t>(), static_cast<uint32_t>(vertexStart), static_cast<uint32_t>(vertices.elements()));
        }
    }
    LineRoadLengthFeature profile(feature, geometryCollection, vertices, vertexStart, vertices.elements());
    auto const& paintFeature = layout.get<LineRoadComposite>() ? static_cast<GeometryTileFeature const&>(profile) : feature;

    for (auto& pair : paintPropertyBinders) {
        const auto it = patternDependencies.find(pair.first);
        if (it != patternDependencies.end()) {
            pair.second.populateVertexVectors(
                paintFeature, vertices.elements(), index, patternPositions, it->second, canonical);
        } else {
            pair.second.populateVertexVectors(paintFeature, vertices.elements(), index, patternPositions, {}, canonical);
        }
    }
}

bool LineBucket::prepareRoadGuardImage(gfx::Context& context) {
    using Key = std::tuple<gfx::Context*, CanonicalTileID, std::string>;
    static std::mutex mutex;
    static std::map<Key, std::weak_ptr<RoadGuardField>> fields;
    std::lock_guard lock(mutex);
    if (!hasRoadGuardTable()) return false;
    if (roadGuardField) return true;
    for (auto it = fields.begin(); it != fields.end();) {
        if (it->second.expired()) it = fields.erase(it);
        else ++it;
    }
    Key const key{&context, roadGuardTile, roadGuardKey};
    if (auto shared = fields[key].lock()) {
        roadGuardField = std::move(shared);
        return true;
    }
    roadGuardField = std::make_shared<RoadGuardField>();
    fields[key] = roadGuardField;
    constexpr int size = 256;
    roadGuardField->image = std::make_shared<PremultipliedImage>(Size{size, size});
    double const dx = roadGuardRect[2] / size;
    double const dy = roadGuardRect[3] / size;
    double const margin = std::hypot(dx, dy) * 0.5;
    std::vector<double> distances(size * size, maxRoadGuardDistance);
    for (auto const& point : roadGuards) {
        int const minX = std::max(0, static_cast<int>(std::floor(
            (point.x - maxRoadGuardDistance - margin - roadGuardRect[0]) / dx)));
        int const maxX = std::min(size - 1, static_cast<int>(std::ceil(
            (point.x + maxRoadGuardDistance + margin - roadGuardRect[0]) / dx)));
        int const minY = std::max(0, static_cast<int>(std::floor(
            (point.y - maxRoadGuardDistance - margin - roadGuardRect[1]) / dy)));
        int const maxY = std::min(size - 1, static_cast<int>(std::ceil(
            (point.y + maxRoadGuardDistance + margin - roadGuardRect[1]) / dy)));
        for (int y = minY; y <= maxY; ++y) {
            for (int x = minX; x <= maxX; ++x) {
                double const distance = std::max(0.0, std::hypot(
                    roadGuardRect[0] + (x + 0.5) * dx - point.x,
                    roadGuardRect[1] + (y + 0.5) * dy - point.y) - margin);
                auto& current = distances[y * size + x];
                current = std::min(current, distance);
            }
        }
    }
    for (std::size_t i = 0; i < distances.size(); ++i) {
        auto const distance = static_cast<uint16_t>(std::floor(distances[i]));
        roadGuardField->image->data[i * 4] = distance >> 8;
        roadGuardField->image->data[i * 4 + 1] = distance & 255;
        roadGuardField->image->data[i * 4 + 2] = 0;
        roadGuardField->image->data[i * 4 + 3] = 255;
    }
    return true;
}

void LineBucket::addGeometry(const GeometryCoordinates& coordinates,
                             const GeometryTileFeature& feature,
                             const CanonicalTileID& canonical) {
    // Ignore empty coordinates.
    if (coordinates.empty()) {
        return;
    }
    gfx::PolylineGenerator<LineLayoutVertex, SegmentBase> generator(
        vertices,
        LineBucket::layoutVertex,
        segments,
        [](std::size_t vertexOffset, std::size_t indexOffset) -> SegmentBase {
            return SegmentBase(vertexOffset, indexOffset);
        },
        [](auto& seg) -> SegmentBase& { return seg; },
        triangles);

    gfx::PolylineGeneratorOptions options;
    options.pathDistances = pathDistances.get();

    options.type = feature.getType();
    const std::size_t len = [&coordinates] {
        std::size_t l = coordinates.size();
        // If the line has duplicate vertices at the end, adjust length to remove them.
        while (l >= 2 && coordinates[l - 1] == coordinates[l - 2]) {
            l--;
        }
        return l;
    }();

    const std::size_t first = [&coordinates, &len] {
        std::size_t i = 0;
        // If the line has duplicate vertices at the start, adjust index to remove them.
        while (i + 1 < len && coordinates[i] == coordinates[i + 1]) {
            i++;
        }
        return i;
    }();

    // Ignore invalid geometry.
    const std::size_t minLen = (options.type == FeatureType::Polygon ? 3 : 2);
    if (len < minLen) {
        // Warn once, but only if the source geometry is invalid, not if de-duplication made it invalid.
        // This happens, e.g., when attempting to use a GeoJSON `MultiPoint`
        // or `MLNPointCollectionFeature` as the source for a line layer.
        // Unfortunately, we cannot show the layer or source name from here.
        if (coordinates.size() < minLen) {
            static bool warned = false; // not thread-safe, there's a small chance of warning more than once
            if (!warned) {
                warned = true;
                Log::Warning(Event::General, "Invalid geometry in line layer");
            }
        }
        return;
    }

    const auto clip_start = feature.getValue("mapbox_clip_start");
    const auto clip_end = feature.getValue("mapbox_clip_end");
    if (clip_start && clip_end) {
        double total_length = 0.0;
        for (std::size_t i = first; i < len - 1; ++i) {
            total_length += util::dist<double>(coordinates[i], coordinates[i + 1]);
        }

        options.clipDistances = gfx::PolylineGeneratorDistances{
            *numericValue<double>(*clip_start), *numericValue<double>(*clip_end), total_length};
    }

    options.joinType = layout.evaluate<LineJoin>(zoom, feature, canonical);
    options.miterLimit = options.joinType == LineJoinType::Bevel ? 1.05f
                                                                 : static_cast<float>(layout.get<LineMiterLimit>());
    options.beginCap = layout.get<LineCap>();
    options.endCap = options.type == FeatureType::Polygon ? LineCapType::Butt : LineCapType(layout.get<LineCap>());
    options.roundLimit = layout.get<LineRoundLimit>();
    options.overscaling = overscaling;

    generator.generate(coordinates, options);
}

void LineBucket::upload([[maybe_unused]] gfx::UploadPass& uploadPass) {
    uploaded = true;
}

bool LineBucket::hasData() const {
    // A guarded road composite is never drawn without its table, so the layout drops its bucket.
    return !segments.empty() && (!roadGuardRequired || hasRoadGuardTable());
}

namespace {
template <class Property>
float get(const LinePaintProperties::PossiblyEvaluated& evaluated,
          const std::string& id,
          const std::map<std::string, LineBinders>& paintPropertyBinders) {
    auto it = paintPropertyBinders.find(id);
    if (it == paintPropertyBinders.end() || !it->second.statistics<Property>().max()) {
        return evaluated.get<Property>().constantOr(Property::defaultValue());
    } else {
        return *it->second.statistics<Property>().max();
    }
}

// Only the canonical decimal form matches, as with the string ids of the paint binders.
std::optional<uint64_t> numericFeatureId(const std::string& id) {
    if (id.empty() || (id.size() > 1 && id[0] == '0')) return std::nullopt;
    uint64_t value = 0;
    const char* end = id.data() + id.size();
    const auto [last, error] = std::from_chars(id.data(), end, value);
    if (error != std::errc{} || last != end) return std::nullopt;
    return value;
}

float trafficCodeOf(const FeatureState& state) {
    static const std::string key{lineTrafficCodeStateKey};
    const auto entry = state.find(key);
    if (entry == state.end()) return 0.f;
    // Codes are small non negative integers, the sign belongs to the bucket role.
    const auto code = numericValue<double>(entry->second);
    return code && *code >= 0 && *code < 16777216.0 ? static_cast<float>(*code) : 0.f;
}
} // namespace

float LineBucket::getQueryRadius(const RenderLayer& layer) const {
    const auto& evaluated = getEvaluated<LineLayerProperties>(layer.evaluatedProperties);
    const std::array<float, 2>& translate = evaluated.get<LineTranslate>();
    float offset = get<LineOffset>(evaluated, layer.getID(), paintPropertyBinders);
    float lineWidth = get<LineWidth>(evaluated, layer.getID(), paintPropertyBinders);
    float gapWidth = get<LineGapWidth>(evaluated, layer.getID(), paintPropertyBinders);
    if (gapWidth) {
        lineWidth = gapWidth + 2 * lineWidth;
    }

    return lineWidth / 2.0f + std::abs(offset) + util::length(translate[0], translate[1]);
}

void LineBucket::update(const FeatureStates& states,
                        const GeometryTileLayer& layer,
                        const std::string& layerID,
                        const ImagePositions& imagePositions,
                        FeatureStateUpdate update) {
    auto it = paintPropertyBinders.find(layerID);
    if (it != paintPropertyBinders.end() && it->second.updateVertexVectors(states, layer, imagePositions, update)) {
        uploaded = false;
    }
    if (updateTrafficCodes(states, update)) {
        uploaded = false;
    }
}

bool LineBucket::releaseFeatureStateData() {
    // A GL drawable keeps a raw pointer to the buffer, so it can go only when no drawable holds the vector.
    // The CPU copy stays and builds the buffer again.
    if (pathDistances && pathDistances.use_count() == 1 && pathDistances->getBuffer()) {
        pathDistances->setBuffer({});
    }
    if (!trafficCodes) {
        return false;
    }
    // Drawables that still hold the codes keep them until they are removed.
    trafficCodes.reset();
    trafficNonZeroRanges = 0;
    return true;
}

void LineBucket::layoutDone() {
    if (visibility && !visibility->build(segments, vertices, triangles)) visibility.reset();
    trafficRanges.finish();
    trafficVertexCount = static_cast<uint32_t>(vertices.elements());
}

// Reads only the range table, never the layout vertices, so those can be freed after upload.
bool LineBucket::updateTrafficCodes(const FeatureStates& states, FeatureStateUpdate update) {
    if (trafficRanges.empty() || trafficVertexCount == 0 || (!trafficCodes && states.empty())) {
        return false;
    }
    const bool snapshot = update == FeatureStateUpdate::Snapshot;
    const auto entries = trafficRanges.all();
    gfx::VertexUpdateRange modified;
    bool created = false;
    const auto write = [&](const FeatureRangeTable::Entry& entry, float code) {
        const float value = code == 0.f ? 0.f : (trafficRole == 2 ? -code : code);
        const float current = trafficCodes ? trafficCodes->data()[entry.start] : 0.f;
        if (value == current) return;
        if (!trafficCodes) {
            trafficCodes = std::make_shared<gfx::VertexVector<float>>();
            trafficCodes->extend(trafficVertexCount, 0.f);
            created = true;
        }
        // Writes go through data() as in the paint binders, at() would force a full upload.
        auto* data = const_cast<float*>(trafficCodes->data());
        std::fill(data + entry.start, data + entry.end, value);
        if (current == 0.f) {
            ++trafficNonZeroRanges;
        } else if (value == 0.f) {
            --trafficNonZeroRanges;
        }
        modified.include(entry.start, entry.end);
    };

    if (entries.size() <= states.size()) {
        for (std::size_t i = 0; i < entries.size();) {
            std::size_t next = i + 1;
            while (next < entries.size() && entries[next].id == entries[i].id) ++next;
            const auto state = states.find(util::toString(entries[i].id));
            if (state != states.end() || snapshot) {
                const float code = state != states.end() ? trafficCodeOf(state->second) : 0.f;
                for (; i < next; ++i) write(entries[i], code);
            }
            i = next;
        }
    } else {
        // A snapshot resets every range with a code whose id is not in the states.
        std::vector<bool> seen(snapshot && trafficNonZeroRanges > 0 ? entries.size() : 0);
        for (const auto& [id, state] : states) {
            const auto number = numericFeatureId(id);
            if (!number) continue;
            const float code = trafficCodeOf(state);
            for (const auto& entry : trafficRanges.find(*number)) {
                write(entry, code);
                if (!seen.empty()) seen[&entry - entries.data()] = true;
            }
        }
        for (std::size_t i = 0; i < seen.size(); ++i) {
            if (!seen[i]) write(entries[i], 0.f);
        }
    }

    if (modified.empty()) return false;
    if (trafficNonZeroRanges == 0) {
        trafficCodes.reset();
    } else if (created) {
        trafficCodes->updateModified();
    } else {
        trafficCodes->updateModifiedRange(modified.begin * sizeof(float), modified.end * sizeof(float));
    }
    return true;
}

} // namespace mln
