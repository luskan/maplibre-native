#pragma once

#include <mln/tile/native_tile_payload.hpp>
#include <utility>

namespace mln
{

// Composes producer-clipped geographic features with clip and wrap disabled.
// A failed append or seal permanently closes the composer.
class NativeGeometryComposer
{
public:
  explicit NativeGeometryComposer(NativeTileMetadata);
  // Producers of ordinary roads can skip the lookup of traffic-specific properties.
  NativeGeometryComposer(NativeTileMetadata, bool inspectRoadMetadata);

  // Properties and IDs are moved into final records, so mutable aliases must be relinquished.
  void append(GeoJSONFeature&&);
  // Plain lines have no ID or traffic profile. A key must describe the same properties throughout this tile.
  void appendPlainLine(const LineString<double>&, uint32_t key, const std::function<PropertyMap()>&);
  // The geometry must already use this tile's conversion and normalization contract.
  void appendFinal(FeatureType type, GeometryCollection&& geometry, PropertyMap&& properties, FeatureIdentifier id)
  {
    checkOpen();
    try
    {
      builder_.appendFinal(type, std::move(geometry), std::move(properties), std::move(id));
    }
    catch (...)
    {
      closed_ = true;
      throw;
    }
  }

  NativeTilePayloadPtr seal() &&;

private:
  void checkOpen() const;

  const NativeTileMetadata metadata_;
  NativeTileBuilder builder_;
  struct LineProperties
  {
    uint32_t key = 0;
    uint32_t index = UINT32_MAX;
  };
  std::vector<LineProperties> lineProperties_;
  bool closed_ = false;
  const bool inspectRoadMetadata_;
};

} // namespace mln
