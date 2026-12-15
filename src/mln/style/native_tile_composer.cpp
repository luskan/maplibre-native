#include <mln/style/custom_tile_conversion.hpp>
#include <mln/style/native_tile_composer.hpp>
#include <mln/style/native_area_projector.hpp>
#include <bit>

#include <mapbox/geojsonvt/convert.hpp>

#include <cmath>
#include <limits>
#include <optional>
#include <stdexcept>

namespace mln
{
namespace
{

namespace vt = mapbox::geojsonvt::detail;

class TileCoordinates
{
protected:
  explicit TileCoordinates(const NativeTileMetadata& metadata, double tolerance)
    : tile_(metadata.tileID), extent_(metadata.conversion.extent), scale_(std::ldexp(1.0, metadata.tileID.z)),
      squaredTolerance_(tolerance * tolerance) {}

  int16_t coordinate(double value) const
  {
    const auto rounded = std::round(value);
    if (!std::isfinite(rounded) || rounded < std::numeric_limits<int16_t>::min() ||
        rounded > std::numeric_limits<int16_t>::max())
    {
      throw std::out_of_range("Native tile coordinate is outside int16 range");
    }
    return static_cast<int16_t>(rounded);
  }

  GeometryCoordinate quantize(const vt::vt_point& point) const
  {
    return {coordinate((point.x * scale_ - tile_.x) * extent_),
            coordinate((point.y * scale_ - tile_.y) * extent_)};
  }

  template<class Line>
  GeometryCoordinates simplify(const Line& line) const
  {
    GeometryCoordinates coordinates;
    coordinates.reserve(line.size());
    for (const auto& point : line)
    {
      if (point.z > squaredTolerance_) coordinates.push_back(quantize(point));
    }
    return coordinates;
  }

  const CanonicalTileID tile_;
  const uint16_t extent_;
  const double scale_;
  const double squaredTolerance_;
};

class PlainLine : private TileCoordinates
{
public:
  explicit PlainLine(const NativeTileMetadata& metadata, double tolerance)
    : TileCoordinates(metadata, tolerance), tolerance_(tolerance) {}

  GeometryCollection convert(const LineString<double>& points) const
  {
    for (const auto& point : points)
      if (!std::isfinite(point.x) || !std::isfinite(point.y))
        throw std::invalid_argument("Native line requires finite geographic coordinates");
    const auto projected = vt::project{tolerance_}(points);
    for (const auto& point : projected)
      if (!std::isfinite(point.x) || !std::isfinite(point.y))
        throw std::out_of_range("Native projected coordinate is not finite");
    if (!(projected.dist > tolerance_)) return {};
    auto line = simplify(projected);
    if (line.empty()) return {};
    GeometryCollection result;
    result.push_back(std::move(line));
    return result;
  }

private:
  double tolerance_;
};

// These output predicates follow geojson-vt tile.hpp for conversion revision 1.
// Projection and simplification use the vendored implementation directly.
class FinalGeometry : private TileCoordinates
{
public:
  FinalGeometry(NativeTileBuilder& builder, const NativeTileMetadata& metadata, GeoJSONFeature& feature,
                double tolerance, bool inspectRoadMetadata)
    : TileCoordinates(metadata, tolerance), builder_(builder), feature_(feature),
      inspectRoadMetadata_(inspectRoadMetadata), tolerance_(tolerance)
  {
  }

  void operator()(const vt::vt_empty&)
  {
    emit(FeatureType::Unknown, {});
  }

  void operator()(const vt::vt_point& point)
  {
    GeometryCollection geometry;
    geometry.emplace_back();
    geometry.back().push_back(quantize(point));
    emit(FeatureType::Point, std::move(geometry));
  }

  void operator()(const vt::vt_multi_point& points)
  {
    if (points.empty()) return;
    GeometryCoordinates coordinates;
    coordinates.reserve(points.size());
    for (const auto& point : points) coordinates.push_back(quantize(point));
    GeometryCollection geometry;
    geometry.push_back(std::move(coordinates));
    emit(FeatureType::Point, std::move(geometry));
  }

  void operator()(const vt::vt_line_string& line)
  {
    if (!(line.dist > tolerance_)) return;
    const auto profile = takeRoadProfile(line.size());
    auto coordinates = profile ? roadProfile(line, *profile) : simplify(line);
    if (coordinates.empty()) return;
    GeometryCollection geometry;
    geometry.push_back(std::move(coordinates));
    emit(FeatureType::LineString, std::move(geometry));
  }

  void operator()(const vt::vt_multi_line_string& lines)
  {
    GeometryCollection geometry;
    geometry.reserve(lines.size());
    for (const auto& line : lines)
    {
      if (line.dist > tolerance_) geometry.push_back(simplify(line));
    }
    if (!geometry.empty()) emit(FeatureType::LineString, std::move(geometry));
  }

  void operator()(const vt::vt_polygon& polygon)
  {
    auto geometry = rings(polygon);
    if (!geometry.empty()) emit(FeatureType::Polygon, fixupPolygons(geometry));
  }

  void operator()(const vt::vt_multi_polygon& polygons)
  {
    GeometryCollection geometry;
    for (const auto& polygon : polygons)
    {
      for (const auto& ring : polygon)
      {
        if (ring.area > squaredTolerance_) geometry.push_back(simplify(ring));
      }
    }
    if (!geometry.empty()) emit(FeatureType::Polygon, fixupPolygons(geometry));
  }

  void operator()(const vt::vt_geometry_collection& collection)
  {
    for (const auto& geometry : collection)
    {
      vt::vt_geometry::visit(geometry, [this](const auto& value) { (*this)(value); });
    }
  }

  void finish()
  {
    if (pending_)
    {
      builder_.appendFinal(pending_->type, std::move(pending_->geometry),
                           std::move(feature_.properties), std::move(feature_.id));
    }
  }

private:
  struct RoadProfileVertices {
    std::size_t first;
    std::size_t last;
    bool reversed;
  };

  std::optional<RoadProfileVertices> takeRoadProfile(std::size_t points)
  {
    if (!inspectRoadMetadata_ || !feature_.properties.contains("xr")) return std::nullopt;
    static const std::string key = "__automapa_mvt_crossing_profile_vertices";
    const auto vertexRange = feature_.properties.find(key);
    if (vertexRange == feature_.properties.end()) return std::nullopt;
    if (!vertexRange->second.is<int64_t>()) return std::nullopt;
    const auto range = vertexRange->second.get<int64_t>();
    const bool reversed = range < 0;
    const uint64_t packed = reversed ? static_cast<uint64_t>(-(range + 1)) : static_cast<uint64_t>(range);
    const auto first = packed >> 32;
    const auto last = packed & 0xffffffffu;
    if (first >= last || last >= points) return std::nullopt;
    feature_.properties.erase(vertexRange);
    return RoadProfileVertices{static_cast<std::size_t>(first), static_cast<std::size_t>(last), reversed};
  }

  GeometryCoordinates roadProfile(const vt::vt_line_string& line, const RoadProfileVertices& range)
  {
    // All copies of the same profile retain the junction vertices and the same path.
    GeometryCoordinates coordinates;
    coordinates.reserve(line.size());
    double distance = 0, start = 0, end = 0;
    for (std::size_t i = 0; i < line.size(); ++i) {
      const auto point = quantize(line[i]);
      if (!coordinates.empty()) {
        const auto& previous = coordinates.back();
        distance += std::hypot(double(point.x) - previous.x, double(point.y) - previous.y);
      }
      coordinates.push_back(point);
      if (i == range.first) start = std::floor(distance * 0.5);
      if (i == range.last) end = std::floor(distance * 0.5);
    }
    const auto length = std::floor(distance * 0.5);
    if (length > 0) {
      const int64_t bounds = std::lround(start / length * 2047) * 2048 + std::lround(end / length * 2047);
      feature_.properties["xt"] = range.reversed ? -1 - bounds : bounds;
    }
    return coordinates;
  }

  GeometryCollection rings(const vt::vt_polygon& polygon) const
  {
    GeometryCollection geometry;
    geometry.reserve(polygon.size());
    for (const auto& ring : polygon)
    {
      if (ring.area > squaredTolerance_) geometry.push_back(simplify(ring));
    }
    return geometry;
  }

  void emit(FeatureType type, GeometryCollection&& geometry)
  {
    // Collection expansion copies properties only for additional output records.
    if (pending_)
    {
      builder_.appendFinal(pending_->type, std::move(pending_->geometry),
                           PropertyMap(feature_.properties), feature_.id);
    }
    pending_.emplace(Pending{type, std::move(geometry)});
  }

  struct Pending
  {
    FeatureType type;
    GeometryCollection geometry;
  };

  NativeTileBuilder& builder_;
  GeoJSONFeature& feature_;
  const bool inspectRoadMetadata_;
  const double tolerance_;
  std::optional<Pending> pending_;
};

} // namespace

struct NativeAreaProjector::Impl : TileCoordinates
{
  struct Latitude
  {
    double degrees = std::numeric_limits<double>::infinity();
    double y = 0;
  };

  explicit Impl(const NativeTileMetadata& metadata)
    : TileCoordinates(metadata, metadata.conversion.normalizedTolerance(metadata.tileID.z)),
      tolerance(metadata.conversion.normalizedTolerance(metadata.tileID.z))
  {
    if (metadata.conversion.clip || metadata.conversion.wrap)
      throw std::invalid_argument("Area projection needs clipped, unwrapped input");
  }

  double tolerance;
  std::array<Latitude, 8192> rows;
  vt::vt_linear_ring projected;

  vt::vt_point project(const Point<double>& point)
  {
    // The grid repeats latitudes. Never merge nearby coordinates introduced by clipping.
    auto bits = std::bit_cast<uint64_t>(point.y);
    bits ^= bits >> 32;
    bits ^= bits >> 16;
    auto& row = rows[bits % rows.size()];
    if (row.degrees == point.y)
      return {point.x / 360.0 + 0.5, row.y};
    const auto p = vt::project{tolerance}(point);
    row = {point.y, p.y};
    return p;
  }

  std::optional<GeometryCollection> convert(std::span<const Point<double>> ring)
  {
    if (ring.size() < 4 || ring.front() != ring.back())
      throw std::invalid_argument("Expected a closed area ring");
    projected.clear();
    projected.reserve(ring.size());
    for (const auto& point : ring)
    {
      if (!std::isfinite(point.x) || !std::isfinite(point.y))
        throw std::invalid_argument("Area projection requires finite geographic coordinates");
      projected.push_back(project(point));
    }

    // Use the same sum and strict comparison as geojson-vt before spending time on simplification.
    double area = 0;
    for (std::size_t i = 1; i < projected.size(); ++i)
    {
      const auto& a = projected[i - 1];
      const auto& b = projected[i];
      area += a.x * b.y - b.x * a.y;
    }
    if (!(std::abs(area / 2) > squaredTolerance_))
      return std::nullopt;
    vt::simplify(projected, tolerance);
    GeometryCollection result;
    result.push_back(simplify(projected));
    return fixupPolygons(result);
  }
};

NativeAreaProjector::NativeAreaProjector(const NativeTileMetadata& metadata)
  : impl_(std::make_unique<Impl>(metadata)) {}

NativeAreaProjector::~NativeAreaProjector() = default;

std::optional<GeometryCollection> NativeAreaProjector::convert(std::span<const Point<double>> ring)
{
  return impl_->convert(ring);
}

NativeGeometryComposer::NativeGeometryComposer(NativeTileMetadata metadata)
  : NativeGeometryComposer(std::move(metadata), true) {}

NativeGeometryComposer::NativeGeometryComposer(NativeTileMetadata metadata, bool inspectRoadMetadata)
  : metadata_(std::move(metadata)), builder_(metadata_), inspectRoadMetadata_(inspectRoadMetadata)
{
  if (metadata_.conversion.clip || metadata_.conversion.wrap)
  {
    throw std::invalid_argument("Native composer requires producer-clipped, unwrapped input");
  }
}

void NativeGeometryComposer::checkOpen() const
{
  if (closed_) throw std::logic_error("Native composer is closed");
}

void NativeGeometryComposer::append(GeoJSONFeature&& feature)
{
  checkOpen();
  try
  {
    mapbox::geometry::for_each_point(feature.geometry, [](const auto& point)
    {
      if (!std::isfinite(point.x) || !std::isfinite(point.y))
      {
        throw std::invalid_argument("Native composer requires finite geographic coordinates");
      }
    });
    const double tolerance = inspectRoadMetadata_ && style::retainShortTileLine(feature)
        ? 0.0 : metadata_.conversion.normalizedTolerance(metadata_.tileID.z);
    auto projected = vt::project{tolerance}(feature.geometry);
    mapbox::geometry::for_each_point(projected, [](const auto& point)
    {
      if (!std::isfinite(point.x) || !std::isfinite(point.y))
      {
        throw std::out_of_range("Native projected coordinate is not finite");
      }
    });
    FinalGeometry final(builder_, metadata_, feature, tolerance, inspectRoadMetadata_);
    vt::vt_geometry::visit(projected, [&final](const auto& value) { final(value); });
    final.finish();
  }
  catch (...)
  {
    closed_ = true;
    throw;
  }
}

void NativeGeometryComposer::appendPlainLine(const LineString<double>& points, uint32_t key,
                                             const std::function<PropertyMap()>& makeProperties)
{
  checkOpen();
  try
  {
    const auto tolerance = metadata_.conversion.normalizedTolerance(metadata_.tileID.z);
    auto geometry = PlainLine(metadata_, tolerance).convert(points);
    if (geometry.empty()) return;
    if (lineProperties_.empty()) lineProperties_.resize(256);
    // A collision only replaces a shortcut. Property sets already referenced by other lines stay in the builder.
    auto& slot = lineProperties_[(key * 2654435761u) >> 24];
    if (slot.index == UINT32_MAX || slot.key != key)
      slot = {key, builder_.internProperties(makeProperties())};
    builder_.appendIndexed(FeatureType::LineString, std::move(geometry), slot.index, NullValue{});
  }
  catch (...)
  {
    closed_ = true;
    throw;
  }
}

NativeTilePayloadPtr NativeGeometryComposer::seal() &&
{
  checkOpen();
  closed_ = true;
  return std::move(builder_).seal();
}

} // namespace mln
