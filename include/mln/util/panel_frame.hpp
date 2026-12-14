#pragma once

#include <array>
#include <cstdint>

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

struct Frame
{
  uint64_t source = 0;
  double latitude = 0, longitude = 0, zoom = 0, bearing = 0, pitch = 0;
  Key center{};
  bool hasCenter = false;
  int exact = 0, fallback = 0, partial = 0, missing = 0;
  static constexpr int limit = 256;
  std::array<Key, limit> waiting;
};

// Only the synchronous phone render that installed this target may populate it.
Frame* setTarget(Frame*) noexcept;

struct Timing
{
  Key key{};
  int64_t queueMs = -1, workerMs = -1, dispatchMs = -1, totalMs = -1, submittedMs = -1, ageMs = -1;
};
Timing latestTiming(uint64_t source) noexcept;

} // namespace mln::panel
