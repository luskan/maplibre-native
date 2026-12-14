#pragma once

#include <array>
#include <cstdint>
#include <vector>

namespace mln::panel {

struct Key
{
  uint32_t x, y;
  int16_t wrap;
  uint8_t z;
  bool operator==(const Key& other) const noexcept
  {
    return x == other.x && y == other.y && z == other.z && wrap == other.wrap;
  }
};

enum class Kind { Offline, Raster, Vector };

struct Selection
{
  uint64_t source = 0;
  Kind kind = Kind::Offline;
  std::size_t networkKey = 0;
  bool hasNetwork = false;
  Key center{};
  bool hasCenter = false;
  int exact = 0, fallback = 0, partial = 0, missing = 0;
};

struct Frame : Selection
{
  std::vector<Selection> others;
  bool preferRaster = false, camera = false;
  double latitude = 0, longitude = 0, zoom = 0, bearing = 0, pitch = 0, mpp = 0;
  static constexpr int limit = 256;
  std::array<Key, limit> waiting;
};

// Only the synchronous phone render that installed this target may populate it.
Frame* setTarget(Frame*) noexcept;
Frame* currentTarget() noexcept;

struct Timing
{
  Key key{};
  int64_t queueMs = -1, workerMs = -1, dispatchMs = -1, totalMs = -1, submittedMs = -1, ageMs = -1;
};
Timing latestTiming(uint64_t source) noexcept;

} // namespace mln::panel
