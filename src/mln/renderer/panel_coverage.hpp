#pragma once

#include <mln/tile/tile_id.hpp>
#include <mln/util/panel_frame.hpp>

namespace mln::panel {

template <typename Rendered>
void count(Frame& frame, const OverscaledTileID& id, const Rendered& rendered)
{
  const auto ideal = id.toUnwrapped();
  const auto selected = rendered.find(ideal);
  if(selected != rendered.end() && selected->second.get().id == id)
  {
    ++frame.exact;
    return;
  }

  const auto z = ideal.canonical.z;
  double area = 0;
  for(const auto& entry : rendered)
  {
    const auto& key = entry.first;
    if(key == ideal || ideal.isChildOf(key))
    {
      area = 1;
      break;
    }
    if(!key.isChildOf(ideal)) continue;
    // Descendants can overlap. Only count the largest selected tile on each branch.
    bool overlap = false;
    for(int level = key.canonical.z - 1; level > z; --level)
    {
      if(rendered.find(UnwrappedTileID(key.wrap, key.canonical.scaledTo(level))) != rendered.end())
      {
        overlap = true;
        break;
      }
    }
    if(!overlap)
      area += std::ldexp(1.0, -2 * (key.canonical.z - z));
  }
  const int index = frame.missing + frame.partial + frame.fallback;
  if(index < Frame::limit) frame.waiting[index] = {ideal.canonical.x, ideal.canonical.y, ideal.wrap, z};
  if(area >= 1) ++frame.fallback;
  else if(area > 0) ++frame.partial;
  else ++frame.missing;
}

} // namespace mln::panel
