#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace mln { class GeometryTileFeature; struct NativeRequestBinding; }

namespace mln::linevisibility
{

// A native source can keep one switchable group at one zoom for lines, symbols and feature queries.
struct CategorySwitch
{
  std::atomic<uint32_t> hidden {0};
  uint8_t tileZoom = 0;
  std::string requiredAttribute;
  bool (*acceptTile)(const NativeRequestBinding&) noexcept = nullptr;
};

// An opt-in probe for flat line layers. The client owns the layer whitelist and the stroke margin.
struct Options
{
  bool (*accept)(std::string_view source, std::string_view layer) noexcept = nullptr;
  std::string category;
  uint32_t switchable = 0;
  std::shared_ptr<const CategorySwitch> view {};
  // The client can nominate a pair of solid lines that use the same path, such as a casing and its fill.
  std::array<std::string, 2> sharedLines {};

  bool canShareLines(std::string_view source) const noexcept
  {
    return !sharedLines[0].empty() && !sharedLines[1].empty() &&
           (!accept || (accept(source, sharedLines[0]) && accept(source, sharedLines[1])));
  }

  uint32_t categoryMask(const GeometryTileFeature&) const;
  bool hides(const GeometryTileFeature& feature) const
  {
    auto const hidden = view ? view->hidden.load() : 0u;
    return hidden && (hidden & categoryMask(feature));
  }
};

struct Bounds
{
  int16_t left = INT16_MAX;
  int16_t top = INT16_MAX;
  int16_t right = INT16_MIN;
  int16_t bottom = INT16_MIN;

  void add(int16_t x, int16_t y) noexcept
  {
    left = std::min(left, x);
    top = std::min(top, y);
    right = std::max(right, x);
    bottom = std::max(bottom, y);
  }
};

struct View
{
  double left, top, right, bottom;

  bool intersects(const Bounds& b) const noexcept
  {
    return !(b.right < left || b.left > right || b.bottom < top || b.top > bottom);
  }

  // Invert the same flat tile transform as the line shader. Perspective needs a different visibility test.
  template <class Matrix>
  static bool fromMatrix(const Matrix& m, double padding, View& result) noexcept
  {
    if(m[3] != 0 || m[7] != 0 || !(m[15] > 0) || !std::isfinite(padding) || padding < 0)
      return false;
    const double a = m[0], b = m[4], c = m[1], d = m[5];
    const double det = a * d - b * c;
    if(!std::isfinite(det) || det == 0)
      return false;
    const double x = (b * m[13] - d * m[12]) / det;
    const double y = (c * m[12] - a * m[13]) / det;
    const double dx = (std::abs(d) + std::abs(b)) * m[15] / std::abs(det) + padding;
    const double dy = (std::abs(c) + std::abs(a)) * m[15] / std::abs(det) + padding;
    result = {x - dx, y - dy, x + dx, y + dy};
    return std::isfinite(x) && std::isfinite(y) && std::isfinite(dx) && std::isfinite(dy);
  }
};

struct Segment
{
  static constexpr std::size_t blockSize = 3 * 32;
  std::size_t offset, count;
  std::vector<Bounds> blocks;

  // Drop only the largest invisible gaps to bound the number of draws. Keep the original index order.
  template <class Draw>
  void submit(const View& view, std::size_t budget, Draw&& draw) const
  {
    struct Gap
    {
      std::size_t start, size;
    };
    std::array<Gap, 15> gaps;
    std::size_t used = 0;
    const auto limit = std::min(gaps.size(), budget > 0 ? budget - 1 : 0);
    std::size_t first = count, end = 0;
    for(std::size_t i = 0; i < blocks.size(); ++i)
    {
      if(!view.intersects(blocks[i]))
        continue;
      const auto begin = i * blockSize;
      if(first == count)
        first = begin;
      else if(limit && begin > end)
      {
        const Gap gap {end, begin - end};
        if(used < limit)
          gaps[used++] = gap;
        else
        {
          auto* smallest = &gaps[0];
          for(std::size_t n = 1; n < used; ++n)
            if(gaps[n].size < smallest->size)
              smallest = &gaps[n];
          if(gap.size > smallest->size)
            *smallest = gap;
        }
      }
      end = std::min(begin + blockSize, count);
    }
    if(!end)
      return;
    std::sort(gaps.begin(), gaps.begin() + used, [](Gap a, Gap b) { return a.start < b.start; });
    for(std::size_t i = 0; i < used; ++i)
    {
      draw(offset + first, gaps[i].start - first);
      first = gaps[i].start + gaps[i].size;
    }
    draw(offset + first, end - first);
  }
};

struct Index
{
  struct Run
  {
    std::size_t first, end;
    uint32_t mask;
  };
  std::vector<Run> runs;
  std::shared_ptr<const Options> config;

  void record(std::size_t first, std::size_t end, uint32_t mask)
  {
    if(!mask || first == end)
      return;
    if(!runs.empty() && runs.back().mask == mask && runs.back().end == first)
      runs.back().end = end;
    else
      runs.push_back({first, end, mask});
  }

  template <class Draw>
  void visit(std::size_t first, std::size_t count, uint32_t hidden, Draw&& draw) const
  {
    if(!hidden || runs.empty())
    {
      draw(first, count);
      return;
    }
    const auto end = first + count;
    auto it = std::upper_bound(runs.begin(), runs.end(), first,
      [](std::size_t start, const Run& run) { return start < run.end; });
    for(; it != runs.end() && it->first < end; ++it)
    {
      if(!(it->mask & hidden))
        continue;
      if(first < it->first)
        draw(first, it->first - first);
      first = it->end;
    }
    if(first < end)
      draw(first, end - first);
  }

  std::vector<Segment> parts;
  std::vector<Segment> filtered;
  std::size_t bytes = 0;

  // Indices are local to a segment's vertex array. Never join draws across segment boundaries.
  template <class Segments, class Vertices, class Indices>
  bool build(const Segments& segments, const Vertices& vertices, Indices& indices)
  {
    parts.clear();
    filtered.clear();
    parts.reserve(segments.size());
    const auto original = indices.elements();
    const auto indexPart = [&](const auto& s, Segment& part)
    {
      // A category-only switch uses the complete stream of the selected variant.
      if(config && config->view)
        return true;
      part.blocks.resize((part.count + Segment::blockSize - 1) / Segment::blockSize);
      for(std::size_t i = 0; i < part.count; ++i)
      {
        const auto v = indices.data()[part.offset + i];
        if(v >= s.vertexLength)
          return false;
        const auto& p = vertices.data()[s.vertexOffset + v].a1;
        part.blocks[i / Segment::blockSize].add(p[0] >> 1, p[1] >> 1);
      }
      bytes += part.blocks.capacity() * sizeof(Bounds);
      return true;
    };
    bytes = parts.capacity() * sizeof(Segment);
    for(const auto& s : segments)
    {
      if(!s.indexLength)
        continue;
      if(s.indexLength % 3 || s.indexOffset > original || s.indexLength > original - s.indexOffset ||
         s.vertexOffset > vertices.elements() || s.vertexLength > vertices.elements() - s.vertexOffset)
        return false;
      auto& part = parts.emplace_back(Segment{s.indexOffset, s.indexLength, {}});
      if(!indexPart(s, part))
        return false;
    }

    // Precompute one alternate index stream. A category switch must not split every alternating road into a draw.
    if(!runs.empty() && config && config->switchable)
    {
      filtered.reserve(parts.size());
      bytes += filtered.capacity() * sizeof(Segment);
      for(const auto& s : segments)
      {
        if(!s.indexLength)
          continue;
        Segment alt {indices.elements(), 0, {}};
        visit(s.indexOffset, s.indexLength, config->switchable, [&](std::size_t first, std::size_t count)
        {
          if(count == s.indexLength)
          {
            alt.offset = s.indexOffset;
            return;
          }
          const auto pos = indices.elements();
          indices.extend(count, 0);
          std::copy_n(indices.data() + first, count, &indices.at(pos));
          alt.count += count;
        });
        if(alt.offset != s.indexOffset && !indexPart(s, alt))
          return false;
        filtered.push_back(std::move(alt));
      }
      bytes += (indices.elements() - original) * sizeof(uint16_t);
      std::vector<Run>().swap(runs);
    }
    return !parts.empty();
  }
};

struct Counters
{
  uint64_t vertices = 0;
  uint64_t indices = 0;
  uint64_t submitted = 0;
  uint64_t calls = 0;
  uint64_t draws = 0;
  uint64_t blocks = 0;
  uint64_t indexBytes = 0;
  uint64_t fallback = 0;
  unsigned minZoom = 255;
  unsigned maxZoom = 0;
};

class Frame;
// Android clients and the static renderer may use different TLS models. Keep the slot in one translation unit.
Frame*& frameSlot() noexcept;

// A frame never owns tile data. The renderer holds each bucket until its drawables finish drawing.
class Frame
{
  struct Entry
  {
    const Index* index;
    View view;
    bool flat;
    unsigned zoom;
  };
  std::unordered_map<const void*, Entry> drawables;
  std::unordered_set<const Index*> active;
  Frame* previous;
  std::size_t budget;
  uint32_t hidden;
  bool symbols;

public:
  Counters stats;

  static uint32_t hiddenSymbols() noexcept
  {
    const auto* frame = frameSlot();
    return frame && frame->symbols ? frame->hidden : 0;
  }

  explicit Frame(std::size_t maxCalls, uint32_t hiddenMask = 0, bool filterSymbols = false)
    : previous(frameSlot()), budget(maxCalls), hidden(hiddenMask), symbols(filterSymbols)
  {
    frameSlot() = this;
  }
  ~Frame() { frameSlot() = previous; }
  Frame(const Frame&) = delete;
  Frame& operator=(const Frame&) = delete;

  template <class Matrix>
  void track(const void* drawable, const Index& index, const Matrix& matrix, double padding, unsigned zoom = 0)
  {
    View view {};
    const bool flat = View::fromMatrix(matrix, padding, view);
    drawables.insert_or_assign(drawable, Entry{&index, view, flat, zoom});
    if(active.insert(&index).second)
      stats.indexBytes += index.bytes;
  }

  template <class Draw>
  bool submit(const void* drawable, std::size_t offset, std::size_t count, std::size_t vertices, Draw&& draw)
  {
    const auto it = drawables.find(drawable);
    if(it == drawables.end())
    {
      draw(offset, count);
      return true;
    }
    stats.vertices += vertices;
    stats.indices += count;
    ++stats.calls;
    const auto& entry = it->second;
    stats.minZoom = std::min(stats.minZoom, entry.zoom);
    stats.maxZoom = std::max(stats.maxZoom, entry.zoom);
    const auto& parts = entry.index->parts;
    const auto part = std::lower_bound(parts.begin(), parts.end(), offset,
      [](const Segment& p, std::size_t value) { return p.offset < value; });
    bool drawn = false;
    const auto issue = [&](std::size_t begin, std::size_t size)
    {
      draw(begin, size);
      stats.submitted += size;
      ++stats.draws;
      drawn = true;
    };
    if(part == parts.end() || part->offset != offset || part->count != count)
    {
      ++stats.fallback;
      issue(offset, count);
      return drawn;
    }
    const auto& filtered = entry.index->filtered;
    const auto& selected = hidden && !filtered.empty() && (hidden & entry.index->config->switchable)
      ? filtered[static_cast<std::size_t>(part - parts.begin())] : *part;
    const auto& ranges = selected.offset == offset ? *part : selected;
    if(!ranges.count)
      return false;
    stats.blocks += ranges.blocks.size();
    if(!entry.flat)
      ++stats.fallback;
    if(budget && entry.flat && !ranges.blocks.empty())
      ranges.submit(entry.view, budget, issue);
    else
      issue(ranges.offset, ranges.count);
    return drawn;
  }
};

} // namespace mln::linevisibility
