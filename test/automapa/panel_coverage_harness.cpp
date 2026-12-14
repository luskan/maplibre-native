#include <mln/renderer/panel_coverage.hpp>
#include <map>

int main()
{
  using namespace mln;
  struct Tile { OverscaledTileID id; };
  const OverscaledTileID target(3, 0, 3, 3, 4);
  Tile tile{target};
  std::map<UnwrappedTileID, std::reference_wrapper<Tile>> selected;
  auto sample = [&]() {
    panel::Frame frame{};
    panel::count(frame, target, selected);
    return frame;
  };
  auto key = target.toUnwrapped();
  selected.emplace(key.unwrapTo(1), tile);
  assert(sample().missing == 1);
  selected.emplace(key, tile);
  assert(sample().exact == 1);
  tile.id = OverscaledTileID(4, 0, 3, 3, 4);
  assert(sample().fallback == 1);
  selected.clear();
  for(auto child : key.children()) selected.emplace(child.children()[0], tile);
  assert(sample().partial == 1);
  for(auto child : key.children()) selected.emplace(child, tile);
  assert(sample().fallback == 1);
  selected.erase(key.children()[1]);
  assert(sample().partial == 1);
  selected.emplace(UnwrappedTileID(0, key.canonical.scaledTo(2)), tile);
  assert(sample().fallback == 1);
}
