#pragma once

#include <mln/tile/native_tile_payload.hpp>

#include <memory>
#include <optional>
#include <span>

namespace mln
{

// Reuse projection work for closed, single-ring areas already clipped to the producer's tile bounds.
class NativeAreaProjector
{
public:
  explicit NativeAreaProjector(const NativeTileMetadata&);
  ~NativeAreaProjector();

  // An absent result means the ring was too small. An empty collection still represents a feature.
  std::optional<GeometryCollection> convert(std::span<const Point<double>> ring);

private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

} // namespace mln
