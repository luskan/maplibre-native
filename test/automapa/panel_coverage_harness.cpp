#include <mln/renderer/panel_coverage.hpp>
#include <map>
#include <mln/util/panel_network.hpp>
#include <limits>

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

  panel::Frame frame{}, raster{}, vector{}, overlay{};
  frame.preferRaster = true;
  overlay.source = 1;
  overlay.hasCenter = true;
  panel::addSource(frame, overlay);
  assert(!frame.source && frame.others.size() == 1);
  raster.source = 2;
  raster.kind = panel::Kind::Raster;
  raster.hasCenter = true;
  raster.partial = 1;
  raster.waiting[0] = {42, 17, 0, 7};
  vector.source = 3;
  vector.kind = panel::Kind::Vector;
  panel::addSource(frame, vector);
  panel::addSource(frame, raster);
  assert(frame.source == 2 && frame.others.size() == 2 && frame.waiting[0] == raster.waiting[0]);
  frame = {};
  panel::addSource(frame, raster);
  panel::addSource(frame, vector);
  assert(frame.source == 2);
  frame = {};
  vector.hasCenter = true;
  vector.missing = 1;
  vector.waiting[0] = {1, 2, 0, 3};
  panel::addSource(frame, raster);
  panel::addSource(frame, vector);
  assert(frame.source == 3 && frame.waiting[0] == vector.waiting[0]);

  panel::NetworkMonitor monitor;
  const auto deadline = std::numeric_limits<int64_t>::max();
  assert(!monitor.ticket("a").session);
  monitor.configure(true, true, deadline);
  auto a = monitor.ticket("a");
  auto b = monitor.ticket("b");
  monitor.start(a);
  monitor.hit(b);
  assert(monitor.read(a.key)->active == 1 && monitor.read(b.key)->cache == 1);
  monitor.finish(a, true, false, false, 50);
  assert(!monitor.read(a.key)->active && !monitor.read(a.key)->completed);
  monitor.start(a);
  monitor.finish(a, false, false, false, 300);
  monitor.start(a);
  monitor.finish(a, false, true, false, 0);
  monitor.start(a);
  monitor.finish(a, false, false, true, 0);
  auto stats = *monitor.read(a.key);
  assert(stats.completed == 3 && stats.errors == 1 && stats.empty == 1 && stats.bytes == 300 && stats.lastMs >= 0);
  monitor.start(a);
  monitor.configure(true, true, deadline);
  monitor.finish(a, false, false, false, 500);
  monitor.hit(b);
  assert(!monitor.read(a.key)->completed && !monitor.read(b.key)->cache);
  for(int i = 0; i < 64; ++i) monitor.hit(monitor.ticket(std::to_string(i)));
  assert(!monitor.read(a.key));
  monitor.configure(true, false, 1);
  assert(!monitor.ticket("a").session);
}
