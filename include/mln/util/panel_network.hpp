#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <optional>

namespace mln::panel {

struct NetworkStats
{
  int64_t active = 0, completed = 0, errors = 0, empty = 0, bytes = 0, cache = 0, lastMs = -1;
};

// One visible session. Keep only a local key for each tile template, never the URL.
class NetworkMonitor
{
public:
  using Clock = std::chrono::steady_clock;
  using Key = std::size_t;
  struct Ticket
  {
    uint64_t session = 0;
    Key key = 0;
    Clock::time_point start{};
  };

  static Key key(const std::string& value) { return std::hash<std::string>{}(value); }

  void configure(bool enabled, bool reset, int64_t until)
  {
    std::lock_guard<std::mutex> lock(guard);
    if(reset || !enabled)
    {
      used = 0;
      ++generation;
    }
    expires.store(enabled ? until : 0, std::memory_order_relaxed);
  }

  Ticket ticket(const std::string& value) const
  {
    const auto session = generation.load(std::memory_order_relaxed);
    const auto deadline = expires.load(std::memory_order_relaxed);
    if(!deadline) return {};
    const auto t = Clock::now();
    if(std::chrono::duration_cast<std::chrono::milliseconds>(t.time_since_epoch()).count() >= deadline) return {};
    return {session, key(value), t};
  }

  void start(Ticket& request)
  {
    if(!request.session) return;
    std::lock_guard<std::mutex> lock(guard);
    if(auto* s = find(request, true))
    {
      request.start = Clock::now();
      ++s->active;
    }
    else
      request.session = 0;
  }

  void finish(const Ticket& request, bool cancelled, bool error, bool empty, std::size_t bytes)
  {
    if(!request.session) return;
    const auto duration = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - request.start);
    std::lock_guard<std::mutex> lock(guard);
    auto* entry = find(request, false);
    if(!entry) return;
    auto& s = *entry;
    --s.active;
    if(cancelled) return;
    ++s.completed;
    s.lastMs = duration.count();
    s.errors += error;
    s.empty += empty;
    s.bytes += bytes;
  }

  void hit(const Ticket& request)
  {
    if(!request.session) return;
    std::lock_guard<std::mutex> lock(guard);
    if(auto* s = find(request, true)) ++s->cache;
  }

  std::optional<NetworkStats> read(Key k)
  {
    std::lock_guard<std::mutex> lock(guard);
    if(auto* s = find({generation.load(), k}, false)) return *s;
    if(used == stats.size()) return std::nullopt;
    return NetworkStats{};
  }

private:
  struct Entry
  {
    Key key;
    NetworkStats stats;
  };

  NetworkStats* find(const Ticket& request, bool create)
  {
    if(request.session != generation) return nullptr;
    for(std::size_t i = 0; i < used; ++i)
      if(stats[i].key == request.key) return &stats[i].stats;
    if(!create || used == stats.size()) return nullptr;
    stats[used] = {request.key, {}};
    return &stats[used++].stats;
  }

  std::atomic<int64_t> expires{};
  std::atomic<uint64_t> generation{1};
  std::mutex guard;
  std::array<Entry, 64> stats{};
  std::size_t used = 0;
};

inline NetworkMonitor network;

} // namespace mln::panel
