#include <mln/util/panel_frame.hpp>
#include <mln/util/tile_trace.hpp>
#include <mln/util/layout_timing.hpp>
#include <ctime>
#include <memory>

#include <algorithm>
#include <atomic>
#include <bitset>
#include <chrono>
#include <mutex>
#include <sstream>
#include <tuple>

#ifndef TILE_TRACE_TEST_HOOK
#define TILE_TRACE_TEST_HOOK(point) ((void)0)
#endif
#ifndef TILE_TRACE_TEST_COUNT
#define TILE_TRACE_TEST_COUNT(point, value) ((void)0)
#endif

namespace mln::featureselection {
namespace {
constexpr uint64_t ModeMask = 3;
constexpr uint64_t CrossingRank = 4;
constexpr uint64_t GenerationStep = 8;
std::atomic<uint64_t> selectionPolicy{CrossingRank};
}
Policy policy() noexcept
{
  const auto value = selectionPolicy.load();
  return {static_cast<Mode>(value & ModeMask), value / GenerationStep, bool(value & CrossingRank)};
}
bool configure(unsigned mode) noexcept
{
  if (mode > 2) return false;
  auto previous = selectionPolicy.load();
  while (!selectionPolicy.compare_exchange_weak(previous, ((previous + GenerationStep) & ~ModeMask) | mode)) {}
  return true;
}
void configureCrossingRank(bool enabled) noexcept
{
  auto previous = selectionPolicy.load();
  while (bool(previous & CrossingRank) != enabled)
  {
    if (selectionPolicy.compare_exchange_weak(previous, (previous + GenerationStep) ^ CrossingRank)) return;
  }
}
} // namespace mln::featureselection

namespace mln::tiletrace {
namespace {
constexpr size_t Capacity = 1024;
constexpr size_t StartupCapacity = 64;
constexpr size_t FrameCapacity = 512;
struct Record
{
  Context context;
  ID frame = 0, surface = 0, drawRequirement = 0;
  uint64_t drawViewSerial = 0;
  ID drawOrder = 0;
  uint32_t failedSwaps = 0;
  int mode = -1;
  bool symbol = false;
  bool historyLost = false;
  bool beforeFirstDraw = false, firstUseComplete = false;
  uint64_t lossBaseline = 0;
  std::array<uint64_t, 2> contributionDraw{}, contributionSubmit{}, contributionGeneration{};
  uint64_t submittedDraw = 0;
  ID observedOrder = 0, bindingOrder = 0, outcomeOrder = 0;
};
struct Activity
{
  ID id = 0, map = 0;
  uint64_t time = 0;
  int type = 0, value = 0;
};
constexpr size_t BatchCapacity = 16;
constexpr size_t BatchMemberCapacity = 256;
struct ScreenUse
{
  ViewTile tile;
  ID generation = 0, frame = 0, requirement = 0, failureOrder = 0, drawOrder = 0;
  uint64_t submittedUs = 0, drawUs = 0, leftUs = 0, failedUs = 0;
  Outcome failure = Outcome::Pending;
  bool noDraw = false, exact = false, failed = false, unknown = false, originalFailed = false;
};
struct BatchMember
{
  ID publication = 0, map = 0, source = 0, view = 0;
  std::array<ID, 8> demands{};
  std::array<ScreenUse, 8> uses{};
  size_t useCount = 0;
  uint64_t lossBaseline = 0, viewGap = 0, cachedUs = 0, cacheEventUs = 0;
  uint64_t retiredUs = 0, failedUs = 0, admittedUs = 0;
  ID retirementOrder = 0, failureOrder = 0, admissionOrder = 0;
  Retirement retirement = Retirement::None;
  Outcome failure = Outcome::Pending;
  ViewTile tile;
  bool viewKnown = false, useOverflow = false;
  bool publicationFailed = false, mlFailed = false, cacheBypassed = false, cacheExact = false;
};
struct View
{
  ID session = 0, map = 0, source = 0, id = 0, style = 0, leftOrder = 0;
  uint64_t gap = 0, captureGeneration = 0;
  size_t count = 0;
  std::array<ViewTile, ViewTileLimit> tiles{};
  std::array<ID, ViewTileLimit> requirements{}, invalidations{};
  std::array<uint64_t, ViewTileLimit> leftTimes{};
  bool retired = false;
};
struct Batch
{
  ID session = 0, id = 0;
  size_t count = 0;
  bool dirty = false;
  std::array<BatchMember, BatchMemberCapacity> members{};
};
struct RecordIndex
{
  static constexpr size_t BucketCount = 2048;
  static_assert(Capacity < UINT16_MAX && BucketCount < UINT16_MAX);
  std::array<uint16_t, BucketCount> heads{};
  std::array<uint16_t, Capacity> next{}, previous{}, buckets{};

  static size_t bucket(ID session, ID publication)
  {
    auto hash = publication ^ session;
    hash ^= hash >> 30;
    hash *= UINT64_C(0xbf58476d1ce4e5b9);
    hash ^= hash >> 27;
    hash *= UINT64_C(0x94d049bb133111eb);
    return (hash ^ (hash >> 31)) & (BucketCount - 1);
  }
  void clear()
  {
    heads.fill(0); next.fill(0); previous.fill(0); buckets.fill(0);
  }
  void remove(size_t slot)
  {
    if (!buckets[slot]) return;
    TILE_TRACE_TEST_HOOK("record_relink");
    auto& head = heads[buckets[slot] - 1];
    if (head == slot + 1)
    {
      head = next[slot];
      if (head) previous[head - 1] = previous[slot];
    }
    else
    {
      next[previous[slot] - 1] = next[slot];
      if (next[slot]) previous[next[slot] - 1] = previous[slot];
      else previous[head - 1] = previous[slot];
    }
    next[slot] = previous[slot] = buckets[slot] = 0;
  }
  void update(size_t slot, const Context& context)
  {
    const auto target = context.id && (context.kind == Kind::Demand || context.kind == Kind::Publication)
      ? static_cast<uint16_t>(bucket(context.session, context.publication) + 1) : uint16_t{0};
    if (buckets[slot] == target) return;
    remove(slot);
    if (!target) return;
    TILE_TRACE_TEST_HOOK("record_relink");
    const auto link = static_cast<uint16_t>(slot + 1);
    auto& head = heads[target - 1];
    buckets[slot] = target;
    if (!head)
    {
      head = link; previous[slot] = link;
      return;
    }
    // The head's previous link holds the tail, so ordered appends do not scan the bucket.
    const auto tail = previous[head - 1];
    if (link < head)
    {
      next[slot] = head; previous[slot] = tail; previous[head - 1] = link; head = link;
    }
    else if (link > tail)
    {
      next[tail - 1] = link; previous[slot] = tail; previous[head - 1] = link;
    }
    else
    {
      auto predecessor = head;
      while (next[predecessor - 1] < link) predecessor = next[predecessor - 1];
      const auto successor = next[predecessor - 1];
      next[slot] = successor; previous[slot] = predecessor;
      next[predecessor - 1] = link; previous[successor - 1] = link;
    }
  }
};
enum class LossReason : size_t
{
  RecordStoreLock, ActivityLock, BindDemandLock, BindDemandMissing, RetireSourceLock,
  RetainedDrawLock, SwapSurfaceLock, SwapRecordsLock, SurfaceCreateLock, SurfaceCapacity,
  SurfaceDestroyLock, BatchMemberCapacity, BatchUseCapacity, Explicit,
  BatchCache, BatchScreen, BatchOutcome, BatchView, RecordQueueFull, RecordQueueContention, RecordPending, SwapQueueFull, SwapQueueContention, SwapReplayOrder, Count
};
constexpr size_t LossReasonCount = static_cast<size_t>(LossReason::Count);
constexpr std::array<const char*, LossReasonCount> LossReasonNames{{
  "record-store-lock", "activity-lock", "bind-demand-lock", "bind-demand-missing", "retire-source-lock",
  "retained-draw-lock", "swap-surface-lock", "swap-records-lock", "surface-create-lock", "surface-capacity",
  "surface-destroy-lock", "batch-member-capacity", "batch-use-capacity", "explicit",
  "batch-cache", "batch-screen", "batch-outcome", "batch-view",
  "record-queue-full", "record-queue-contention", "record-history-pending", "swap-queue-full", "swap-queue-contention", "swap-replay-order"
}};
enum class ScreenLossSite : size_t
{
  Unspecified, FinishDemandLock, BindDemandLock, BindDemandCapacity, DrawCapacity,
  DrawViewLock, SwapSubmitLock, NoDrawLayoutLock, Count
};
constexpr size_t ScreenLossSiteCount = static_cast<size_t>(ScreenLossSite::Count);
constexpr std::array<const char*, ScreenLossSiteCount> ScreenLossSiteNames{{
  "unspecified", "finish-demand-lock", "bind-demand-lock", "bind-demand-capacity",
  "draw-capacity", "draw-view-lock", "swap-submit-lock", "no-draw-layout-lock"
}};
struct ScreenLossInfo
{
  ScreenLossSite site = ScreenLossSite::Unspecified;
  const Context* context = nullptr;
  uint64_t count = 0, limit = 0, evidenceUs = 0;
  ID evidenceOrder = 0;
};
struct FirstScreenLoss
{
  ScreenLossSite site = ScreenLossSite::Unspecified;
  bool contextAvailable = false;
  Context context;
  ID epoch = 0, collectorEpoch = 0, evidenceOrder = 0;
  uint64_t ordinal = 0, detectedUs = 0, evidenceUs = 0, count = 0, limit = 0;
};
struct LossDiagnostics
{
  std::atomic<uint64_t> active{0}, revision{0};
  std::array<std::atomic<uint64_t>, LossReasonCount> counts{}, foreignEpoch{}, unknownEpoch{}, snapshotOverlap{};
  std::atomic<bool> snapshotCopyActive{false};
  std::array<std::atomic<uint64_t>, ScreenLossSiteCount> screenSites{};
  std::atomic<int> firstScreenState{0};
  FirstScreenLoss firstScreen;
};
struct Frame
{
  ID id = 0, session = 0, surface = 0;
  uint64_t ended = 0, swapStarted = 0, captureGeneration = 0;
  int mode = 0;
  bool swapped = false;
  size_t count = 0;
  std::array<Record, FrameCapacity> draws{};
};
constexpr size_t SwapQueueCapacity = 8;
struct PendingSwap
{
  std::atomic<uint64_t> sequence{0};
  Frame frame;
  uint64_t submittedUs = 0, lossBaseline = 0;
  ID order = 0;
  bool success = false;
  int error = 0;
};
struct SwapQueue
{
  std::array<PendingSwap, SwapQueueCapacity> entries;
  std::atomic<uint64_t> reserved{0}, consumed{0}, active{0}, revision{0}, rejected{0}, contended{0};
  uint64_t applied = 0, discarded = 0, lastTime = 0;
  ID lastOrder = 0;
  size_t drawCursor = 0;
  SwapQueue()
  {
    for (size_t i = 0; i < entries.size(); ++i) entries[i].sequence.store(i);
  }
};
struct SwapMutation
{
  SwapQueue& queue;
  explicit SwapMutation(SwapQueue& value) : queue(value) { ++queue.active; }
  ~SwapMutation() { ++queue.revision; --queue.active; }
};
struct SwapCut
{
  uint64_t revision;
  bool empty;
  explicit SwapCut(const SwapQueue& queue)
    : revision(queue.revision.load()), empty(!queue.active.load() && queue.reserved.load() == queue.consumed.load()) {}
  bool unchanged(const SwapQueue& queue) const
  {
    return empty && !queue.active.load() && queue.reserved.load() == queue.consumed.load()
      && revision == queue.revision.load();
  }
};
constexpr size_t RecordQueueCapacity = 64;
struct PendingRecord
{
  std::atomic<uint64_t> sequence{0};
  Context context;
  uint64_t lossBaseline = 0, observedUs = 0;
  ID observedOrder = 0;
};
struct RecordQueue
{
  std::array<PendingRecord, RecordQueueCapacity> entries;
  std::atomic<uint64_t> reserved{0}, active{0}, revision{0}, rejected{0}, contended{0};
  uint64_t consumed = 0, applied = 0, discarded = 0;
  RecordQueue()
  {
    for (size_t i = 0; i < entries.size(); ++i) entries[i].sequence.store(i);
  }
};
struct RecordProducer
{
  RecordQueue& queue;
  explicit RecordProducer(RecordQueue& value) : queue(value) { ++queue.active; }
  ~RecordProducer() { ++queue.revision; --queue.active; }
  RecordProducer(const RecordProducer&) = delete;
  RecordProducer& operator=(const RecordProducer&) = delete;
};
struct Collector
{
  std::mutex mutex, batchMutex, snapshotMutex, surfaceMutex;
  struct Published
  {
    std::atomic<int> readers{0};
    Batch batch;
  };
  std::array<std::atomic<size_t>, BatchCapacity> publishedIndex{};
  std::array<size_t, 2> publishedSpare{{BatchCapacity, BatchCapacity + 1}};
  std::atomic<ID> serial{1};
  std::atomic<ID> epoch{static_cast<ID>(std::chrono::duration_cast<std::chrono::nanoseconds>(
    std::chrono::system_clock::now().time_since_epoch()).count())};
  std::atomic<bool> capture{true};
  std::atomic<uint64_t> captureGeneration{1};
  std::atomic<ID> viewLossStart{0};
  std::atomic<uint64_t> lost{0}, gaps{0}, viewChanges{1};
  LossDiagnostics lossDiagnostics;
  RecordQueue recordQueue;
  SwapQueue swapQueue;
  std::atomic<ID> rejectedSwapEpoch{0};
  std::atomic<uint64_t> memoryStatsTime{0}, diskStatsTime{0};
  uint64_t evicted = 0, started = 0;
  ID retiredThrough = 0;
  std::array<Record, Capacity> records{};
  RecordIndex recordIndex;
  std::array<Record, StartupCapacity> startup{};
  size_t startupCount = 0;
  std::array<Activity, 128> activity{};
  size_t activityIndex = 0;
  struct DemandOutcome { ID id = 0; Outcome outcome = Outcome::Pending; };
  std::array<DemandOutcome, Capacity> demandOutcomes{};
  ID retiredDemandThrough = 0;
  std::array<Batch, BatchCapacity> batches{};
  size_t nextBatch = 0;
  std::array<View, 16> views{};
  size_t nextView = 0;
  std::array<View, 32> viewHistory{};
  size_t nextViewHistory = 0;
  std::array<std::pair<uintptr_t, ID>, 16> surfaces{};
  std::array<Published, BatchCapacity + 2> published{};
  Collector()
  {
    for (size_t i = 0; i < publishedIndex.size(); ++i) publishedIndex[i].store(i);
  }
};
Collector& collector()
{
  static Collector value;
  return value;
}
struct LossMutation
{
  LossDiagnostics& diagnostics;
  bool active;
  explicit LossMutation(Collector& c, bool enabled = true) : diagnostics(c.lossDiagnostics), active(enabled)
  {
    if (active) ++diagnostics.active;
  }
  ~LossMutation()
  {
    if (active) { ++diagnostics.revision; --diagnostics.active; }
  }
  LossMutation(const LossMutation&) = delete;
  LossMutation& operator=(const LossMutation&) = delete;
};
void noteLoss(LossReason reason, ID epoch = 0, bool recordLock = false, ScreenLossInfo screen = {}) noexcept
{
  auto& c = collector();
  LossMutation change(c);
  ++c.lost;
  const auto index = static_cast<size_t>(reason);
  auto& diagnostics = c.lossDiagnostics;
  const auto ordinal = diagnostics.counts[index].fetch_add(1) + 1;
  const auto detectedEpoch = c.epoch.load();
  if (!epoch) ++diagnostics.unknownEpoch[index];
  else if (epoch != detectedEpoch) ++diagnostics.foreignEpoch[index];
  if (recordLock && diagnostics.snapshotCopyActive.load()) ++diagnostics.snapshotOverlap[index];
  if (reason == LossReason::BatchScreen)
  {
    const auto detectedUs = now();
    ++diagnostics.screenSites[static_cast<size_t>(screen.site)];
    TILE_TRACE_TEST_HOOK("screen_site_counted");
    int empty = 0;
    if (diagnostics.firstScreenState.compare_exchange_strong(empty, 1))
    {
      TILE_TRACE_TEST_HOOK("first_screen_claimed");
      auto& event = diagnostics.firstScreen;
      event.site = screen.site;
      event.contextAvailable = screen.context != nullptr;
      if (screen.context) event.context = *screen.context;
      event.epoch = epoch; event.collectorEpoch = detectedEpoch;
      event.ordinal = ordinal; event.detectedUs = detectedUs;
      event.evidenceUs = screen.evidenceUs; event.evidenceOrder = screen.evidenceOrder;
      event.count = screen.count; event.limit = screen.limit;
      diagnostics.firstScreenState.store(2, std::memory_order_release);
    }
  }
  TILE_TRACE_TEST_HOOK("loss_diagnostic_write");
}
std::string lossDiagnosticsJSON(ID exportedSession, uint64_t exportedLost, bool recordsComplete = true)
{
  auto& c = collector();
  auto& diagnostics = c.lossDiagnostics;
  const auto start = now();
  const auto revision = diagnostics.revision.load();
  const auto active = diagnostics.active.load();
  const auto epoch = c.epoch.load();
  const auto lost = c.lost.load();
  std::array<std::array<uint64_t, LossReasonCount>, 4> values;
  for (size_t i = 0; i < LossReasonCount; ++i)
  {
    values[0][i] = diagnostics.counts[i].load();
    values[1][i] = diagnostics.foreignEpoch[i].load();
    values[2][i] = diagnostics.unknownEpoch[i].load();
    values[3][i] = diagnostics.snapshotOverlap[i].load();
  }
  std::array<uint64_t, ScreenLossSiteCount> screenSites;
  for (size_t i = 0; i < screenSites.size(); ++i) screenSites[i] = diagnostics.screenSites[i].load();
  const auto firstScreenState = diagnostics.firstScreenState.load(std::memory_order_acquire);
  FirstScreenLoss firstScreen;
  if (firstScreenState == 2) firstScreen = diagnostics.firstScreen;
  TILE_TRACE_TEST_HOOK("loss_diagnostic_read");
  const auto consistent = recordsComplete && !active && !diagnostics.active.load() && revision == diagnostics.revision.load()
    && epoch == c.epoch.load() && lost == c.lost.load() && epoch == exportedSession && lost == exportedLost;
  const auto end = now();
  std::ostringstream out;
  out << "{\"version\":1,\"available\":" << (consistent ? "true" : "false")
      << ",\"session\":\"" << epoch << "\",\"aggregateLost\":" << lost
      << ",\"sampleStartUs\":\"" << start << "\",\"sampleEndUs\":\"" << end << "\"";
  constexpr std::array<const char*, 4> names{{"lifetimeCounts", "foreignEpochCounts",
                                            "unknownEpochCounts", "snapshotOverlapCounts"}};
  for (size_t group = 0; group < values.size(); ++group)
  {
    out << ",\"" << names[group] << "\":{";
    for (size_t i = 0; i < LossReasonCount; ++i)
      out << (i ? "," : "") << '"' << LossReasonNames[i] << "\":\"" << values[group][i] << '"';
    out << '}';
  }
  out << ",\"batchScreen\":{\"version\":1,\"lifetimeCounts\":{";
  for (size_t i = 0; i < screenSites.size(); ++i)
    out << (i ? "," : "") << '"' << ScreenLossSiteNames[i] << "\":\"" << screenSites[i] << '"';
  out << "},\"firstEventState\":\"" << (firstScreenState == 2 ? "ready" : firstScreenState ? "writing" : "empty")
      << "\",\"firstRecordedEvent\":";
  if (firstScreenState != 2) out << "null";
  else
  {
    out << "{\"site\":\"" << ScreenLossSiteNames[static_cast<size_t>(firstScreen.site)]
        << "\",\"epoch\":\"" << firstScreen.epoch << "\",\"collectorEpoch\":\"" << firstScreen.collectorEpoch
        << "\",\"ordinal\":\"" << firstScreen.ordinal << "\",\"detectedUs\":\"" << firstScreen.detectedUs
        << "\",\"evidenceUs\":\"" << firstScreen.evidenceUs << "\",\"evidenceOrder\":\"" << firstScreen.evidenceOrder
        << "\",\"count\":" << firstScreen.count << ",\"limit\":" << firstScreen.limit << ",\"context\":";
    if (!firstScreen.contextAvailable) out << "null";
    else
    {
      const auto& ctx = firstScreen.context;
      out << "{\"epoch\":\"" << ctx.session << "\",\"map\":\"" << ctx.map << "\",\"source\":\"" << ctx.source
          << "\",\"id\":\"" << ctx.id << "\",\"publication\":\"" << ctx.publication
          << "\",\"demand\":\"" << ctx.demand << "\",\"generation\":\"" << ctx.generation
          << "\",\"consumer\":\"" << ctx.consumer << "\",\"view\":\"" << ctx.view
          << "\",\"z\":" << unsigned(ctx.z) << ",\"x\":" << ctx.x << ",\"y\":" << ctx.y
          << ",\"overscaledZ\":" << unsigned(ctx.overscaledZ) << ",\"wrap\":" << ctx.wrap
          << ",\"kind\":" << unsigned(ctx.kind) << ",\"role\":" << unsigned(ctx.role)
          << ",\"outcome\":" << unsigned(ctx.outcome) << '}';
    }
    out << '}';
  }
  out << "}}";
  return out.str();
}
enum class LostEvent { Cache, Screen, Outcome, View };
struct EventBoundary
{
  uint64_t time;
  ID order;
};
EventBoundary eventBoundary() { return {now(), nextID()}; }
bool before(EventBoundary a, EventBoundary b)
{
  return std::tie(a.time, a.order) < std::tie(b.time, b.order);
}
bool earlierBoundary(EventBoundary evidence, uint64_t time, ID order)
{
  return !time || before(evidence, {time, order});
}
struct CaptureLoss
{
  std::atomic<bool> ready{false};
  ID publication = 0, source = 0;
  union
  {
    ID viewOrder = 0;
    uint64_t eligibilityUs;
  } boundary;
  uint64_t timestamp = 0;
  LostEvent kind = LostEvent::Screen;
};
struct LossBank
{
  std::atomic<int> readers{0};
  ID epoch = 0;
  std::atomic<size_t> count{0};
  std::atomic<size_t> writers{0};
  std::atomic<uint64_t> overflow{0}, overflowEligibility{0};
  std::array<CaptureLoss, 8192> events{};
  struct Source { std::atomic<ID> key{0}, view{0}; };
  std::array<Source, 512> sources{};
};
std::array<LossBank, 4> lossBanks;
std::atomic<size_t> currentLossBank{0};
std::atomic<ID> unbankedLossEpoch{0};
void firstTime(std::atomic<uint64_t>& slot, uint64_t timestamp)
{
  auto old = slot.load();
  while ((!old || timestamp < old) && !slot.compare_exchange_weak(old, timestamp)) {}
}
void unbankedLoss(ID epoch)
{
  auto old = unbankedLossEpoch.load();
  while (old < epoch && !unbankedLossEpoch.compare_exchange_weak(old, epoch)) {}
}
// Pins keep reset from reusing storage while an event or snapshot still uses it.
struct LossLease
{
  LossBank* bank = nullptr;
  size_t cutoff = 0, count = 0;
  uint64_t overflow = 0, overflowEligibility = 0;
  explicit LossLease(ID epoch)
  {
    for (size_t attempt = 0; attempt < 16; ++attempt)
    {
      const auto index = currentLossBank.load();
      auto& candidate = lossBanks[index];
      auto readers = candidate.readers.load();
      if (readers < 0 || !candidate.readers.compare_exchange_strong(readers, readers + 1)) continue;
      if (currentLossBank.load() == index && candidate.epoch == epoch) { bank = &candidate; return; }
      --candidate.readers;
      if (currentLossBank.load() == index) return;
    }
  }
  ~LossLease() { if (bank) --bank->readers; }
  bool capture()
  {
    if (!bank) return true;
    count = bank->count.load();
    if (bank->writers.load()) return false;
    cutoff = std::min(count, bank->events.size());
    for (size_t i = 0; i < cutoff; ++i)
      if (!bank->events[i].ready.load()) return false;
    overflow = bank->overflow.load();
    overflowEligibility = bank->overflowEligibility.load();
    TILE_TRACE_TEST_HOOK("loss_read");
    // The count detects writers that started and finished between these reads.
    return !bank->writers.load() && count == bank->count.load();
  }
  LossLease(const LossLease&) = delete;
  LossLease& operator=(const LossLease&) = delete;
};
void resetLosses(ID epoch)
{
  const auto current = currentLossBank.load();
  for (size_t offset = 1; offset < lossBanks.size(); ++offset)
  {
    const auto index = (current + offset) % lossBanks.size();
    auto& bank = lossBanks[index];
    int free = 0;
    if (!bank.readers.compare_exchange_strong(free, -1)) continue;
    bank.epoch = epoch;
    bank.count = 0;
    bank.writers = 0;
    bank.overflow = 0;
    bank.overflowEligibility = 0;
    for (auto& event : bank.events) event.ready = false;
    for (auto& source : bank.sources) { source.key = 0; source.view = 0; }
    bank.readers.store(0);
    currentLossBank.store(index);
    return;
  }
  unbankedLoss(epoch);
}
LossBank::Source* sourceSlot(LossBank& bank, ID key, bool create)
{
  if (!key) return nullptr;
  for (size_t i = 0; i < bank.sources.size(); ++i)
  {
    auto& source = bank.sources[(key + i) % bank.sources.size()];
    auto known = source.key.load();
    if (known == key) return &source;
    if (!known && create)
    {
      if (source.key.compare_exchange_strong(known, key) || known == key) return &source;
    }
    if (!known && !create) return nullptr;
  }
  return nullptr;
}
void batchLoss(ID publication, ID source, LostEvent kind, ID epoch, EventBoundary evidence, uint64_t eligibilityUs,
               ScreenLossInfo screen = {})
{
  constexpr std::array<LossReason, 4> reasons{{LossReason::BatchCache, LossReason::BatchScreen,
                                            LossReason::BatchOutcome, LossReason::BatchView}};
  screen.evidenceUs = evidence.time; screen.evidenceOrder = evidence.order;
  noteLoss(reasons[static_cast<size_t>(kind)], epoch, false, screen);
  LossLease lease(epoch);
  if (!lease.bank) { unbankedLoss(epoch); return; }
  auto& bank = *lease.bank;
  struct Writer
  {
    LossBank& bank;
    explicit Writer(LossBank& value) : bank(value) { ++bank.writers; }
    ~Writer() { --bank.writers; }
  } writer(bank);
  const auto timestamp = evidence.time ? evidence.time : 1;
  eligibilityUs = eligibilityUs ? eligibilityUs : 1;
  const auto index = bank.count.fetch_add(1);
  TILE_TRACE_TEST_HOOK("loss_reserved");
  if (index < bank.events.size())
  {
    auto& event = bank.events[index];
    event.publication = publication; event.source = source;
    if (kind == LostEvent::View) event.boundary.viewOrder = evidence.order;
    else event.boundary.eligibilityUs = eligibilityUs;
    event.timestamp = timestamp; event.kind = kind;
    event.ready.store(true);
  }
  else
  {
    firstTime(bank.overflow, timestamp);
    TILE_TRACE_TEST_HOOK("loss_overflow_event");
    firstTime(bank.overflowEligibility, eligibilityUs);
  }
  if (kind == LostEvent::View)
  {
    if (auto* slot = sourceSlot(bank, source, true))
    {
      auto previous = slot->view.load();
      while (previous < evidence.order && !slot->view.compare_exchange_weak(previous, evidence.order)) {}
    }
    else
    {
      firstTime(bank.overflow, timestamp);
      firstTime(bank.overflowEligibility, eligibilityUs);
    }
  }
}
void batchLoss(ID publication, ID source, LostEvent kind, ID epoch, EventBoundary evidence, ScreenLossInfo screen = {})
{
  batchLoss(publication, source, kind, epoch, evidence, evidence.time, screen);
}
#ifdef TILE_TRACE_TESTING
void batchLoss(ID publication, ID source, LostEvent kind, ID epoch = 0)
{
  batchLoss(publication, source, kind, epoch ? epoch : session(), eventBoundary());
}
#endif
uint64_t viewGap(ID source)
{
  LossLease lease(collector().epoch.load());
  if (!lease.bank) return UINT64_MAX;
  auto* slot = sourceSlot(*lease.bank, source, false);
  const auto order = slot ? slot->view.load() : 0;
  // A delayed loss from before capture resumed cannot invalidate the new view.
  return order < collector().viewLossStart.load() ? 0 : order;
}
struct MemberLoss
{
  uint64_t cache = 0, screen = 0, view = 0;
  ID viewOrder = 0;
  uint64_t screenEligibility = 0;
};
void earliest(uint64_t& value, uint64_t timestamp)
{
  if (!value || timestamp < value) value = timestamp;
}
MemberLoss memberLoss(const LossLease& lease, const BatchMember& member)
{
  if (!lease.bank || unbankedLossEpoch.load() == lease.bank->epoch) return {1, 1, 1, 0, 1};
  const auto& bank = *lease.bank;
  MemberLoss result{lease.overflow, lease.overflow, 0, 0, lease.overflowEligibility};
  for (size_t i = 0; i < lease.cutoff; ++i)
  {
    const auto& event = bank.events[i];
    if (event.source != member.source) continue;
    const bool original = event.publication == member.publication;
    const bool demand = event.publication && std::find(member.demands.begin(), member.demands.end(), event.publication) != member.demands.end();
    if (event.publication && !original && !demand) continue;
    if (!event.publication && event.kind != LostEvent::View && event.timestamp < member.admittedUs) continue;
    if (event.kind == LostEvent::View)
    {
      if (event.boundary.viewOrder > member.view && (!result.view || event.timestamp < result.view ||
          (event.timestamp == result.view && event.boundary.viewOrder < result.viewOrder)))
      { result.view = event.timestamp; result.viewOrder = event.boundary.viewOrder; }
    }
    else
    {
      if (!demand && (event.kind == LostEvent::Cache || event.kind == LostEvent::Outcome)) earliest(result.cache, event.timestamp);
      if (event.kind == LostEvent::Screen || event.kind == LostEvent::Outcome)
      {
        earliest(result.screen, event.timestamp);
        earliest(result.screenEligibility, event.boundary.eligibilityUs);
      }
    }
  }
  return result;
}
bool lostBefore(uint64_t timestamp, uint64_t endpoint = 0)
{
  return timestamp && (!endpoint || timestamp <= endpoint);
}
// Only one reader can pin a buffer, so two shared spares let publication continue while it holds an old snapshot.
void publishBatches(Collector& c)
{
  for (size_t i = 0; i < c.batches.size(); ++i)
  {
    auto& batch = c.batches[i];
    if (!batch.dirty) continue;
    const auto current = c.publishedIndex[i].load();
    for (auto& spare : c.publishedSpare)
    {
      const auto index = spare;
      auto& destination = c.published[index];
      int free = 0;
      if (!destination.readers.compare_exchange_strong(free, -1)) continue;
      TILE_TRACE_TEST_HOOK("publication_claimed");
      destination.batch.session = batch.session;
      destination.batch.id = batch.id;
      destination.batch.count = batch.count;
      std::copy_n(batch.members.begin(), batch.count, destination.batch.members.begin());
      TILE_TRACE_TEST_HOOK("batch_published");
      TILE_TRACE_TEST_COUNT("batch_members_copied", batch.count);
      destination.readers.store(0);
      c.publishedIndex[i].store(index);
      spare = current;
      batch.dirty = false;
      break;
    }
  }
}
struct BatchWrite
{
  Collector& c;
  std::unique_lock<std::mutex> lock;
  explicit BatchWrite(Collector& value) : c(value), lock(c.batchMutex, std::try_to_lock) {}
  explicit operator bool() const { return lock.owns_lock(); }
  ~BatchWrite() { if (lock) publishBatches(c); }
};
thread_local Frame frame;
#ifdef TILE_TRACE_TESTING
std::atomic<uint64_t> testTime{0};
std::atomic<bool> testDropViews{false};
#endif
size_t recordSlot(const std::array<Record, Capacity>& records, ID id)
{
  const auto first = id % Capacity;
  // Slots stay occupied until reset, so an empty slot ends the search.
  // A full table keeps the original replacement slot after checking every ID.
  for (size_t offset = 0; offset < Capacity; ++offset)
  {
    TILE_TRACE_TEST_HOOK("record_probe");
    const auto index = (first + offset) % Capacity;
    if (!records[index].context.id || records[index].context.id == id) return index;
  }
  return first;
}
Record& slot(Collector& c, ID id)
{
  const auto index = recordSlot(c.records, id);
  auto& record = c.records[index];
  if (record.context.id != id)
  {
    c.recordIndex.remove(index);
    if (record.context.id) {
      ++c.evicted;
      c.retiredThrough = std::max(c.retiredThrough, record.context.id);
      for (size_t i = 0; i < c.startupCount; ++i)
        if (c.startup[i].context.id == record.context.id && c.startup[i].context.outcome == Outcome::Pending)
        {
          c.startup[i].context.outcome = Outcome::Truncated;
          c.startup[i].historyLost = true;
        }
    }
    record = {};
    record.historyLost = id <= c.retiredThrough;
    for (size_t i = 0; i < c.startupCount; ++i)
      if (c.startup[i].context.id == id) {
        record = c.startup[i];
        break;
      }
  }
  return record;
}
void archive(Collector& c, const Record& record)
{
  for (size_t i = 0; i < c.startupCount; ++i)
  {
    if (c.startup[i].context.id == record.context.id)
    {
      c.startup[i] = record;
      return;
    }
  }
  if (c.startupCount < StartupCapacity) c.startup[c.startupCount++] = record;
}
void merge(Collector& c, Record& record, const Context& context)
{
  auto times = record.context.time;
  const auto previous = record.context;
  const auto outcome = previous.outcome;
  record.context = context;
  if (context.payloadFormat == PayloadFormat::Unknown) record.context.payloadFormat = previous.payloadFormat;
  if (context.kind == Kind::Demand && !context.publication && previous.publication) {
    record.context.publication = previous.publication;
    record.context.generation = previous.generation;
    record.context.fingerprint = previous.fingerprint;
    record.context.origin = previous.origin;
    record.context.payloadSession = previous.payloadSession;
  }
  for (size_t i = 0; i < StageCount; ++i)
    if (times[i]) record.context.time[i] = times[i];
  if (outcome != Outcome::Pending && outcome != Outcome::Truncated) record.context.outcome = outcome;
  if (previous.kind == Kind::Demand && outcome == Outcome::Submitted)
    record.context.generation = previous.generation;
  if (record.historyLost) {
    for (size_t i = Draw; i < StageCount; ++i) record.context.time[i] = 0;
    record.context.outcome = Outcome::Truncated;
  }
  c.recordIndex.update(static_cast<size_t>(&record - c.records.data()), record.context);
}
bool enqueueRecord(Collector& c, const Context& context, uint64_t lossBaseline, uint64_t observedUs, ID observedOrder)
{
  auto& queue = c.recordQueue;
  auto position = queue.reserved.load();
  for (size_t attempt = 0; attempt < 4; ++attempt)
  {
    auto& entry = queue.entries[position % RecordQueueCapacity];
    const auto sequence = entry.sequence.load(std::memory_order_acquire);
    if (sequence == position)
    {
      TILE_TRACE_TEST_HOOK("record_queue_reservation_attempt");
      if (!queue.reserved.compare_exchange_strong(position, position + 1)) continue;
      TILE_TRACE_TEST_HOOK("record_queue_reserved");
      entry.context = context;
      entry.lossBaseline = lossBaseline;
      entry.observedUs = observedUs;
      entry.observedOrder = observedOrder;
      entry.sequence.store(position + 1, std::memory_order_release);
      return true;
    }
    if (sequence < position)
    {
      ++queue.rejected;
      noteLoss(LossReason::RecordQueueFull, context.session);
      return false;
    }
    position = queue.reserved.load();
  }
  ++queue.rejected;
  noteLoss(LossReason::RecordQueueContention, context.session);
  return false;
}
bool drainRecords(Collector& c)
{
  auto& queue = c.recordQueue;
  for (size_t count = 0; count < RecordQueueCapacity; ++count)
  {
    const auto position = queue.consumed;
    auto& entry = queue.entries[position % RecordQueueCapacity];
    if (entry.sequence.load(std::memory_order_acquire) != position + 1)
      return position == queue.reserved.load();
    const auto& context = entry.context;
    if (context.session == c.epoch.load())
    {
      if (!c.started) c.started = entry.observedUs;
      auto& record = slot(c, context.id);
      if (!record.context.id)
      {
        record.lossBaseline = entry.lossBaseline;
        record.beforeFirstDraw = !context.time[Draw];
        record.observedOrder = entry.observedOrder;
      }
      if (record.context.publication != context.publication && context.publication)
        record.bindingOrder = entry.observedOrder;
      if (context.outcome != Outcome::Pending && record.context.outcome != context.outcome)
        record.outcomeOrder = entry.observedOrder;
      merge(c, record, context);
      archive(c, record);
      ++queue.applied;
    }
    else ++queue.discarded;
    ++queue.consumed;
    entry.sequence.store(position + RecordQueueCapacity, std::memory_order_release);
  }
  return queue.consumed == queue.reserved.load();
}
ViewTile viewTile(const Context& context)
{
  return {context.x, context.y, context.wrap, context.z, context.overscaledZ};
}
bool sameMember(const BatchMember& member, const Context& context)
{
  return member.publication == context.publication && member.map == context.map && member.source == context.source;
}
bool resolved(const ScreenUse& use) { return use.submittedUs || use.noDraw; }
bool settled(const ScreenUse& use) { return resolved(use) || use.leftUs; }
size_t viewIndex(const View& view, const ViewTile& tile)
{
  const auto end = view.tiles.begin() + view.count;
  const auto found = std::lower_bound(view.tiles.begin(), end, tile);
  return found != end && *found == tile ? static_cast<size_t>(found - view.tiles.begin()) : view.count;
}
const View* currentView(const Collector& c, ID map, ID source, ID session)
{
  if (!c.capture.load()) return nullptr;
  for (const auto& view : c.views)
    if (view.id && view.map == map && view.source == source && view.session == session &&
        view.captureGeneration == c.captureGeneration.load()) return &view;
  return nullptr;
}
const View* originalView(const Collector& c, const Context& context)
{
  const auto matches = [&](const View& view) {
    return context.view && view.id == context.view && view.map == context.map &&
           view.source == context.source && view.session == context.session;
  };
  for (const auto& view : c.views) if (matches(view)) return &view;
  for (const auto& view : c.viewHistory) if (matches(view)) return &view;
  return nullptr;
}
void rememberView(Collector& c, const View& view)
{
  if (view.id) c.viewHistory[c.nextViewHistory++ % c.viewHistory.size()] = view;
}
bool refreshUse(Collector& c, const BatchMember& member, ScreenUse& use, ID session)
{
  if (settled(use)) return false;
  TILE_TRACE_TEST_HOOK("use_refresh");
  const auto state = [&] { return std::make_tuple(use.unknown, use.failed, use.leftUs, use.drawOrder, use.exact); };
  const auto before = state();
  if (member.viewGap != viewGap(member.source)) use.unknown = true;
  const auto* current = currentView(c, member.map, member.source, session);
  if (current)
  {
    const auto index = viewIndex(*current, use.tile);
    if (index < current->count && current->requirements[index] == use.requirement)
    {
      use.failed |= current->invalidations[index] > member.view;
      return before != state();
    }
  }
  for (const auto& past : c.viewHistory)
  {
    if (past.session != session || past.map != member.map || past.source != member.source) continue;
    const auto index = viewIndex(past, use.tile);
    if (index == past.count || past.requirements[index] != use.requirement || !past.leftTimes[index]) continue;
    use.leftUs = past.leftTimes[index];
    use.drawOrder = past.leftOrder;
    use.failed |= past.retired || past.invalidations[index] > member.view;
    use.exact = !use.unknown && !use.originalFailed && member.lossBaseline == c.gaps.load();
    return before != state();
  }
  use.unknown = true;
  return before != state();
}
void refreshBatch(Collector& c, Batch& batch)
{
  for (size_t i = 0; i < batch.count; ++i)
    for (size_t j = 0; j < batch.members[i].useCount; ++j)
      batch.dirty |= refreshUse(c, batch.members[i], batch.members[i].uses[j], batch.session);
}
void refreshSource(Collector& c, ID map, ID source, const View* changedView = nullptr,
                   const std::bitset<ViewTileLimit>* changedKeys = nullptr)
{
  const bool scoped = changedView && changedKeys && changedKeys->count() < changedView->count;
  const auto gap = scoped ? viewGap(source) : 0;
  const auto captureGap = c.gaps.load();
  constexpr size_t RequiredSlots = ViewTileLimit * 2;
  std::array<uint16_t, RequiredSlots> requirements;
  if (scoped)
  {
    requirements.fill(0);
    for (size_t i = 0; i < changedView->count; ++i)
    {
      auto slot = RecordIndex::bucket(0, changedView->requirements[i]) % RequiredSlots;
      while (requirements[slot]) slot = (slot + 1) % RequiredSlots;
      requirements[slot] = static_cast<uint16_t>(i + 1);
    }
  }
  const auto currentRequirement = [&](const ScreenUse& use)
  {
    auto slot = RecordIndex::bucket(0, use.requirement) % RequiredSlots;
    for (size_t i = 0; i < RequiredSlots && requirements[slot]; ++i)
    {
      const auto index = requirements[slot] - 1;
      if (changedView->requirements[index] == use.requirement && changedView->tiles[index] == use.tile)
        return static_cast<size_t>(index);
      slot = (slot + 1) % RequiredSlots;
    }
    return changedView->count;
  };
  for (auto& batch : c.batches)
    for (size_t i = 0; i < batch.count; ++i)
    {
      auto& member = batch.members[i];
      if (member.map != map || member.source != source) continue;
      for (size_t j = 0; j < member.useCount; ++j)
      {
        auto& use = member.uses[j];
        if (settled(use)) continue;
        if (scoped && batch.session == changedView->session && member.viewKnown && !member.useOverflow &&
            member.viewGap == gap && changedView->gap == gap && member.lossBaseline == captureGap)
        {
          const auto index = currentRequirement(use);
          if (index < changedView->count && !(*changedKeys)[index]) continue;
        }
        batch.dirty |= refreshUse(c, member, use, batch.session);
      }
    }
  if (scoped)
  {
    TILE_TRACE_TEST_HOOK("scoped_refresh");
    // Loss writers do not need batchMutex, so a skipped use may have become uncertain.
    if (gap != viewGap(source) || captureGap != c.gaps.load()) refreshSource(c, map, source);
  }
}
void batchOutcome(Collector& c, const Context& context, EventBoundary evidence)
{
  if (context.kind == Kind::Demand && context.outcome != Outcome::Pending)
  {
    auto& demand = c.demandOutcomes[context.id % Capacity];
    if (demand.id && demand.id != context.id) c.retiredDemandThrough = std::max(c.retiredDemandThrough, demand.id);
    demand = {context.id, context.outcome};
  }
  if ((!context.publication && context.kind != Kind::Demand) || context.outcome == Outcome::Pending ||
      context.outcome == Outcome::Submitted || context.outcome == Outcome::Empty) return;
  for (auto& batch : c.batches)
    if (batch.session == context.session)
      for (size_t i = 0; i < batch.count; ++i)
      {
        auto& member = batch.members[i];
        if (context.kind == Kind::Demand)
        {
          if (context.outcome == Outcome::Cancelled) continue;
          if (std::find(member.demands.begin(), member.demands.end(), context.id) == member.demands.end()) continue;
        }
        else
        {
          if (!sameMember(member, context)) continue;
          if (context.kind == Kind::Publication && context.id == context.publication)
          {
            batch.dirty = true;
            if (context.outcome == Outcome::Cancelled || context.outcome == Outcome::Teardown)
            {
              if (earlierBoundary(evidence, member.retiredUs, member.retirementOrder))
              {
                member.retiredUs = evidence.time;
                member.retirementOrder = evidence.order;
                member.retirement = context.outcome == Outcome::Cancelled ? Retirement::Cancelled : Retirement::Shutdown;
              }
              continue;
            }
            if (member.retiredUs && context.outcome == Outcome::NoReceiver &&
                !before(evidence, {member.retiredUs, member.retirementOrder})) continue;
            if (earlierBoundary(evidence, member.failedUs, member.failureOrder))
            {
              member.failedUs = evidence.time;
              member.failureOrder = evidence.order;
              member.failure = context.outcome;
            }
            member.publicationFailed = true;
            for (size_t j = 0; j < member.useCount; ++j)
              if (!settled(member.uses[j])) member.uses[j].originalFailed = true;
            if (!member.cachedUs && !member.cacheBypassed) member.mlFailed = true;
          }
        }
        batch.dirty = true;
        for (size_t j = 0; j < member.useCount; ++j)
        {
          auto& use = member.uses[j];
          if (!(use.tile == viewTile(context))) continue;
          if (context.outcome == Outcome::Error && earlierBoundary(evidence, use.failedUs, use.failureOrder))
          { use.failedUs = evidence.time; use.failureOrder = evidence.order; use.failure = context.outcome; }
          if (!settled(use)) use.failed = true;
        }
      }
}
void batchUse(Collector& c, const Context& context, uint64_t submittedUs, ID frameID, bool noDraw, ID requirement, ID drawOrder, bool deferred = false)
{
  if (!context.publication || !context.generation || context.outcome == Outcome::Error) return;
  for (auto& batch : c.batches)
    if (batch.session == context.session)
      for (size_t i = 0; i < batch.count; ++i)
      {
        auto& member = batch.members[i];
        if (!sameMember(member, context) || !member.viewKnown
            || (deferred && member.admissionOrder > drawOrder)) continue;
        for (size_t j = 0; j < member.useCount; ++j)
        {
          auto& use = member.uses[j];
          if (resolved(use) || !(use.tile == viewTile(context)) || !requirement || use.requirement != requirement) continue;
          refreshUse(c, member, use, batch.session);
          if (use.leftUs && (noDraw || !context.time[Draw] || context.time[Draw] > use.leftUs)) continue;
          batch.dirty = true;
          use.leftUs = 0;
          use.submittedUs = submittedUs;
          use.drawUs = noDraw ? context.time[Layout] : context.time[Draw];
          use.drawOrder = drawOrder;
          use.generation = context.generation;
          use.frame = frameID;
          use.noDraw = noDraw;
          const bool originalError = use.originalFailed && (!member.failedUs || !use.drawUs || member.failedUs <= use.drawUs);
          // The captured requirement proves this draw's view, even if a later view was lost.
          use.exact = !originalError && member.lossBaseline == c.gaps.load();
        }
      }
}

void uncertainSwap(Collector& c, const PendingSwap& event, const Record& drawn, LossReason reason)
{
  noteLoss(reason, event.frame.session);
  batchLoss(drawn.context.publication, drawn.context.source, LostEvent::Screen, drawn.context.session,
            {event.submittedUs, event.order}, drawn.context.time[Draw],
            ScreenLossInfo{ScreenLossSite::SwapSubmitLock, &drawn.context});
  for (auto& record : c.records)
    if (record.context.session == drawn.context.session && record.context.publication == drawn.context.publication)
    {
      record.firstUseComplete = false;
      record.beforeFirstDraw = false;
      archive(c, record);
    }
  for (size_t i = 0; i < c.startupCount; ++i)
    if (c.startup[i].context.session == drawn.context.session
        && c.startup[i].context.publication == drawn.context.publication)
    {
      c.startup[i].firstUseComplete = false;
      c.startup[i].beforeFirstDraw = false;
    }
  for (auto& batch : c.batches)
    if (batch.session == drawn.context.session)
      for (size_t i = 0; i < batch.count; ++i)
        if (sameMember(batch.members[i], drawn.context))
        {
          batch.dirty = true;
          for (auto& use : batch.members[i].uses) use.exact = false;
        }
}

bool swapOrderKnown(Collector& c, const PendingSwap& event, const Record& drawn)
{
  const auto& context = drawn.context;
  const auto known = [&](const Record& record)
  {
    const auto& candidate = record.context;
    if (candidate.session != context.session || candidate.publication != context.publication
        || candidate.map != context.map || candidate.source != context.source
        || record.observedOrder > drawn.drawOrder || record.bindingOrder > drawn.drawOrder) return true;
    if (candidate.id != context.id && candidate.kind != Kind::Publication
        && (candidate.kind != Kind::Demand || candidate.consumer != context.consumer)) return true;
    return candidate.time[Submitted] <= event.submittedUs
      && (candidate.outcome == Outcome::Pending || candidate.outcome == Outcome::Submitted
          || candidate.outcome == Outcome::Truncated || record.outcomeOrder <= event.order);
  };
  const auto* direct = &c.records[recordSlot(c.records, context.id)];
  if (direct->context.id != context.id)
    for (size_t i = 0; i < c.startupCount; ++i)
      if (c.startup[i].context.id == context.id) { direct = &c.startup[i]; break; }
  if (direct->context.id == context.id && (direct->observedOrder > drawn.drawOrder
      || direct->bindingOrder > drawn.drawOrder)) return false;
  if (!known(*direct)) return false;
  for (auto link = c.recordIndex.heads[RecordIndex::bucket(context.session, context.publication)];
       link; link = c.recordIndex.next[link - 1])
    if (!known(c.records[link - 1])) return false;
  for (const auto& batch : c.batches)
    if (batch.session == context.session)
      for (size_t i = 0; i < batch.count; ++i)
      {
        const auto& member = batch.members[i];
        if (!sameMember(member, context) || member.admissionOrder > drawn.drawOrder) continue;
        for (size_t j = 0; j < member.useCount; ++j)
        {
          const auto& use = member.uses[j];
          if (use.requirement != drawn.drawRequirement || !(use.tile == viewTile(context))) continue;
          const auto endpoint = use.submittedUs ? use.submittedUs : use.noDraw ? use.drawUs : 0;
          if (endpoint > event.submittedUs || (endpoint == event.submittedUs && use.drawOrder > event.order))
            return false;
        }
      }
  return true;
}

void applySwapDraw(Collector& c, const PendingSwap& event, const Record& saved)
{
  const auto& completed = event.frame;
  const auto time = event.submittedUs;
  const bool success = event.success;
  auto drawn = saved;

  drawn.context.time[FrameEnd] = completed.ended;
  drawn.context.time[SwapBegin] = completed.swapStarted;
  if (success)
  {
    drawn.context.time[Submitted] = time;
    drawn.context.outcome = Outcome::Submitted;
  }
  auto& record = slot(c, drawn.context.id);
  const bool alreadySubmitted = record.context.time[Submitted] != 0;
  merge(c, record, drawn.context);
  const auto contribution = drawn.symbol ? 1 : 0;
  if (!record.contributionDraw[contribution]) record.contributionDraw[contribution] = drawn.context.time[Draw];
  if (success && !record.historyLost && !record.contributionSubmit[contribution]) {
    record.contributionSubmit[contribution] = time;
    record.contributionGeneration[contribution] = drawn.context.generation;
  }
  if (success && !record.historyLost && !alreadySubmitted) {
    record.submittedDraw = drawn.context.time[Draw];
    record.firstUseComplete = record.beforeFirstDraw && record.lossBaseline == event.lossBaseline;
  }
  if (!alreadySubmitted)
  {
    record.frame = completed.id; record.surface = completed.surface; record.symbol = drawn.symbol;
    record.mode = completed.mode;
    record.context.time[FrameEnd] = completed.ended;
    record.context.time[SwapBegin] = completed.swapStarted;
  }
  if (!success) ++record.failedSwaps;
  archive(c, record);
  for (auto link = c.recordIndex.heads[RecordIndex::bucket(completed.session, drawn.context.publication)];
       link; link = c.recordIndex.next[link - 1])
  {
    TILE_TRACE_TEST_HOOK("record_candidate");
    auto& demand = c.records[link - 1];
    auto& ctx = demand.context;
    if (ctx.session != completed.session || (ctx.outcome != Outcome::Pending && ctx.outcome != Outcome::Submitted)) continue;
    // Retained layouts can contain buckets from several accepted generations.
    // Reuse takes the generation of the bucket that actually draws.
    const bool receiver = ctx.kind == Kind::Demand && ctx.consumer == drawn.context.consumer &&
      ctx.publication == drawn.context.publication &&
      (ctx.generation == drawn.context.generation || ctx.origin == Origin::Renderer);
    const bool publication = ctx.kind == Kind::Publication && ctx.publication == drawn.context.publication &&
      (ctx.id == ctx.publication || ctx.consumer == drawn.context.consumer);
    if ((!receiver && !publication) || ctx.map != drawn.context.map || ctx.source != drawn.context.source
        || demand.observedOrder > drawn.drawOrder || demand.bindingOrder > drawn.drawOrder) continue;
    if (!demand.contributionDraw[contribution]) demand.contributionDraw[contribution] = drawn.context.time[Draw];
    if (success && !demand.contributionSubmit[contribution]) {
      demand.contributionSubmit[contribution] = time;
      demand.contributionGeneration[contribution] = drawn.context.generation;
    }
    if (ctx.outcome == Outcome::Submitted) { archive(c, demand); continue; }
    if (!ctx.time[Draw]) ctx.time[Draw] = drawn.context.time[Draw];
    if (!success) { ++demand.failedSwaps; archive(c, demand); continue; }
    for (size_t j = FrameEnd; j < StageCount; ++j) ctx.time[j] = drawn.context.time[j];
    ctx.outcome = Outcome::Submitted;
    if (ctx.kind == Kind::Demand && ctx.origin == Origin::Renderer) ctx.generation = drawn.context.generation;
    demand.frame = completed.id; demand.surface = completed.surface; demand.mode = completed.mode;
    demand.submittedDraw = drawn.context.time[Draw];
    demand.firstUseComplete = demand.beforeFirstDraw && demand.lossBaseline == event.lossBaseline && !demand.historyLost;
    archive(c, demand);
  }
}

bool enqueueSwap(Collector& c, const Frame& completed, bool success, EventBoundary evidence, int error = 0)
{
  auto& queue = c.swapQueue;
  const auto lossBaseline = c.lost.load() + c.gaps.load();
  SwapMutation mutation(queue);
  auto position = queue.reserved.load();
  LossReason reason = LossReason::SwapQueueContention;
  for (size_t attempt = 0; attempt < 4; ++attempt)
  {
    auto& entry = queue.entries[position % SwapQueueCapacity];
    const auto sequence = entry.sequence.load(std::memory_order_acquire);
    if (sequence == position)
    {
      TILE_TRACE_TEST_HOOK("swap_queue_reservation_attempt");
      if (!queue.reserved.compare_exchange_strong(position, position + 1)) continue;
      TILE_TRACE_TEST_HOOK("swap_queue_reserved");
      entry.frame.id = completed.id; entry.frame.session = completed.session;
      entry.frame.surface = completed.surface; entry.frame.mode = completed.mode;
      entry.frame.ended = completed.ended; entry.frame.swapStarted = completed.swapStarted;
      entry.frame.captureGeneration = completed.captureGeneration; entry.frame.count = completed.count;
      std::copy_n(completed.draws.begin(), completed.count, entry.frame.draws.begin());
      entry.submittedUs = evidence.time; entry.order = evidence.order; entry.success = success; entry.error = error;
      entry.lossBaseline = lossBaseline;
      entry.sequence.store(position + 1, std::memory_order_release);
      return true;
    }
    if (sequence < position) { reason = LossReason::SwapQueueFull; break; }
    position = queue.reserved.load();
  }
  ++queue.rejected;
  auto rejectedEpoch = c.rejectedSwapEpoch.load();
  while (rejectedEpoch < completed.session
         && !c.rejectedSwapEpoch.compare_exchange_weak(rejectedEpoch, completed.session)) {}
  noteLoss(reason, completed.session);
  for (size_t i = 0; i < completed.count; ++i)
  {
    const auto& drawn = completed.draws[i];
    batchLoss(drawn.context.publication, drawn.context.source, LostEvent::Screen, drawn.context.session,
              evidence, drawn.context.time[Draw], ScreenLossInfo{ScreenLossSite::SwapSubmitLock, &drawn.context});
  }
  return false;
}

bool drainSwaps(Collector& c, size_t drawBudget)
{
  auto& queue = c.swapQueue;
  if (queue.consumed.load() == queue.reserved.load()) return !queue.active.load();
  SwapMutation mutation(queue);
  for (size_t frames = 0; frames < SwapQueueCapacity; ++frames)
  {
    const auto position = queue.consumed.load();
    auto& entry = queue.entries[position % SwapQueueCapacity];
    if (entry.sequence.load(std::memory_order_acquire) != position + 1)
      return position == queue.reserved.load();
    if (!drainRecords(c)) return false;
    const bool stale = entry.frame.session != c.epoch.load()
      || entry.frame.captureGeneration != c.captureGeneration.load();
    const bool ordered = !before({entry.submittedUs, entry.order}, {queue.lastTime, queue.lastOrder});
    if (!stale)
    {
      const auto begin = queue.drawCursor;
      const auto end = std::min(entry.frame.count, begin + drawBudget);
      if (begin != end)
      {
        std::array<bool, FrameCapacity> allowed{};
        {
          BatchWrite batchLock(c);
          if (!batchLock) { ++queue.contended; return false; }
          for (size_t i = begin; i < end; ++i)
          {
            TILE_TRACE_TEST_HOOK("swap_queue_apply");
            const auto& drawn = entry.frame.draws[i];
            allowed[i] = ordered && swapOrderKnown(c, entry, drawn);
            if (!allowed[i]) uncertainSwap(c, entry, drawn, LossReason::SwapReplayOrder);
            else if (entry.success)
              batchUse(c, drawn.context, entry.submittedUs, entry.frame.id, false,
                       drawn.drawRequirement, drawn.drawOrder, true);
          }
        }
        for (size_t i = begin; i < end; ++i)
        {
          TILE_TRACE_TEST_HOOK("swap_records_apply");
          if (allowed[i]) applySwapDraw(c, entry, entry.frame.draws[i]);
          ++queue.drawCursor;
          --drawBudget;
        }
      }
      if (queue.drawCursor != entry.frame.count) return false;
      if (ordered) { queue.lastTime = entry.submittedUs; queue.lastOrder = entry.order; }
      c.activity[c.activityIndex++ % c.activity.size()] =
        {entry.frame.id, 0, entry.submittedUs, entry.success ? 7 : 9, entry.error};
      ++queue.applied;
    }
    else ++queue.discarded;
    queue.drawCursor = 0;
    queue.consumed.store(position + 1);
    entry.sequence.store(position + SwapQueueCapacity, std::memory_order_release);
  }
  return queue.consumed.load() == queue.reserved.load();
}

bool tryDrainSwaps(Collector& c, size_t drawBudget)
{
  if (c.swapQueue.consumed.load() == c.swapQueue.reserved.load()) return !c.swapQueue.active.load();
  std::unique_lock<std::mutex> lock(c.mutex, std::try_to_lock);
  if (!lock) { ++c.swapQueue.contended; return false; }
  return drainSwaps(c, drawBudget);
}

void store(const Context& context, ID observationOrder = 0) noexcept
{
  auto& c = collector();
  RecordProducer producer(c.recordQueue);
  if (!context.id || context.session != c.epoch.load() || !c.capture.load()) return;
  const auto lossBaseline = c.lost.load() + c.gaps.load();
  const auto observedUs = now();
  TILE_TRACE_TEST_HOOK("store_before_lock");
  if (!enqueueRecord(c, context, lossBaseline, observedUs, observationOrder ? observationOrder : nextID())) return;
  std::unique_lock<std::mutex> lock(c.mutex, std::try_to_lock);
  if (!lock) { ++c.recordQueue.contended; return; }
  drainRecords(c);
}
void activity(int type, ID map, int value = 0) noexcept
{
  auto& c = collector();
  if (!c.capture.load()) return;
  std::unique_lock<std::mutex> lock(c.mutex, std::try_to_lock);
  if (!lock) { noteLoss(LossReason::ActivityLock, frame.id ? frame.session : 0, true); return; }
  c.activity[c.activityIndex++ % c.activity.size()] = {frame.id, map, now(), type, value};
}
const char* outcomeName(Outcome value)
{
  static const char* names[] = {"pending", "submitted", "ready-empty", "cancelled", "superseded",
    "no-receiver", "stale-fast", "stale-worker", "stale-submit", "overflow", "stale-drain",
    "error", "teardown", "coalesced", "truncated"};
  return names[static_cast<size_t>(value)];
}
const char* originName(Origin value)
{
  static const char* names[] = {"fresh", "memory", "disk", "processed", "renderer", "unknown"};
  return names[static_cast<size_t>(value)];
}
} // namespace

ID nextID() noexcept { return collector().serial.fetch_add(1); }
#ifdef TILE_TRACE_TESTING
void setTestTime(uint64_t value) noexcept { testTime = value; }
void setTestDropViews(bool value) noexcept { testDropViews = value; }
#endif
uint64_t now() noexcept
{
#ifdef TILE_TRACE_TESTING
  if (testTime.load()) return testTime.load();
#endif
  return std::chrono::duration_cast<std::chrono::microseconds>(
    std::chrono::steady_clock::now().time_since_epoch()).count();
}
ID session() noexcept { return collector().epoch.load(); }
bool enabled() noexcept { return collector().capture.load(); }
void loss() noexcept { noteLoss(LossReason::Explicit); }
void cacheSnapshotTime(bool disk, uint64_t timestamp) noexcept {
  (disk ? collector().diskStatsTime : collector().memoryStatsTime).store(timestamp);
}
void configure(bool capture, bool reset)
{
  auto& c = collector();
  std::lock_guard<std::mutex> lock(c.mutex);
  std::lock_guard<std::mutex> batchLock(c.batchMutex);
  LossMutation resetMutation(c, reset);
  const bool changed = c.capture.load() != capture;
  if (c.capture.load() && !capture && !reset) ++c.gaps;
  if (!reset)
  {
    LossLease lease(c.epoch.load());
    if (!lease.bank) resetLosses(c.epoch.load());
  }
  if (reset)
  {
    const auto nextEpoch = c.epoch.load() + 1;
    for (auto& record : c.records) record = {};
    c.recordIndex.clear();
    for (auto& record : c.startup) record = {};
    c.startupCount = 0;
    for (auto& event : c.activity) event = {};
    c.activityIndex = 0;
    for (auto& batch : c.batches) { batch.id = 0; batch.session = 0; batch.count = 0; batch.dirty = true; }
    c.nextBatch = 0;
    for (auto& view : c.views) { view.id = 0; view.map = 0; view.source = 0; view.count = 0; }
    c.nextView = 0;
    for (auto& view : c.viewHistory) view.id = 0;
    c.nextViewHistory = 0;
    resetLosses(nextEpoch);
    for (auto& demand : c.demandOutcomes) demand = {};
    c.retiredDemandThrough = 0;
    publishBatches(c);
    c.lost = 0;
    c.gaps = 0;
    c.evicted = 0;
    c.retiredThrough = 0;
    c.swapQueue.lastTime = 0; c.swapQueue.lastOrder = 0;
    c.started = now();
    c.epoch.store(nextEpoch);
    TILE_TRACE_TEST_HOOK("loss_reset");
  }
  if (changed || reset)
  {
    c.viewLossStart = c.serial.load();
    ++c.captureGeneration;
    ++c.viewChanges;
  }
  c.capture = capture;
}
Context create(ID map, ID source, ID consumer, uint8_t z, uint32_t x, uint32_t y,
               uint8_t overscaledZ, int16_t wrap, uint8_t role, ID view, PayloadFormat format)
{
  Context context;
  context.payloadFormat = format;
  if (!enabled() || !map || !source) return context;
  context.session = session(); context.map = map; context.source = source; context.view = view;
  context.id = context.demand = nextID(); context.consumer = consumer;
  context.z = z; context.x = x; context.y = y; context.overscaledZ = overscaledZ; context.wrap = wrap; context.role = role;
  mark(context, Request);
  return context;
}
void mark(Context& context, Stage stage) noexcept
{
  if (!context.id) return;
  if (!context.time[stage]) context.time[stage] = now();
  if (context.outcome == Outcome::Error) finish(context, Outcome::Error);
  else store(context);
}
void markNativeReady(Context& context) noexcept
{
  context.payloadFormat = PayloadFormat::NativeGeometry;
  mark(context, Features);
}
void finish(Context& context, Outcome outcome) noexcept
{
  const auto evidence = eventBoundary();
  context.outcome = outcome;
  if (context.id && context.session == session() && enabled() && outcome != Outcome::Pending &&
      outcome != Outcome::Submitted && outcome != Outcome::Empty &&
      !(context.kind == Kind::Demand && outcome == Outcome::Cancelled))
  {
    auto& c = collector();
    TILE_TRACE_TEST_HOOK("finish_boundary");
    BatchWrite lock(c);
    if (lock) batchOutcome(c, context, evidence);
    else batchLoss(context.kind == Kind::Demand ? context.id : context.publication, context.source,
                   context.kind == Kind::Demand ? LostEvent::Screen : LostEvent::Outcome, context.session, evidence,
                   ScreenLossInfo{ScreenLossSite::FinishDemandLock, &context});
  }
  store(context);
}
void bindDemand(const Context& context) noexcept
{
  const auto evidence = eventBoundary();
  auto& c = collector();
  if (!context.demand || context.session != session()) return;
  {
    BatchWrite batchLock(c);
    if (!batchLock) batchLoss(context.publication, context.source, LostEvent::Screen, context.session, evidence,
                             ScreenLossInfo{ScreenLossSite::BindDemandLock, &context});
    else
    {
  for (auto& batch : c.batches)
    if (batch.session == context.session)
      for (size_t i = 0; i < batch.count; ++i)
      {
        auto& member = batch.members[i];
        if (!context.publication || !sameMember(member, context) ||
            std::all_of(member.uses.begin(), member.uses.begin() + member.useCount, settled))
          continue;
        if (std::find(member.demands.begin(), member.demands.end(), context.demand) != member.demands.end()) continue;
        const auto free = std::find(member.demands.begin(), member.demands.end(), 0);
        if (free == member.demands.end())
          batchLoss(context.publication, context.source, LostEvent::Screen, context.session, evidence,
                    ScreenLossInfo{ScreenLossSite::BindDemandCapacity, &context,
                                   member.demands.size(), member.demands.size()});
        else { *free = context.demand; batch.dirty = true; }
      }
    }
  }
  std::unique_lock<std::mutex> lock(c.mutex, std::try_to_lock);
  if (!lock) { noteLoss(LossReason::BindDemandLock, context.session, true); return; }
  if (context.session != c.epoch.load()) return;
  if (!drainRecords(c)) { noteLoss(LossReason::RecordPending, context.session); return; }
  const auto index = recordSlot(c.records, context.demand);
  auto& record = c.records[index];
  if (record.context.id != context.demand) { noteLoss(LossReason::BindDemandMissing, context.session); return; }
  if (record.context.outcome != Outcome::Pending) return;
  record.bindingOrder = evidence.order;
  record.context.publication = context.publication;
  record.context.generation = context.generation;
  record.context.origin = context.origin;
  record.context.fingerprint = context.fingerprint;
  record.context.payloadSession = context.payloadSession;
  if (context.payloadFormat != PayloadFormat::Unknown) record.context.payloadFormat = context.payloadFormat;
  for (size_t i = Producer; i < StageCount; ++i)
    record.context.time[i] = context.time[i];
  if (context.origin == Origin::Renderer && !context.generation) {
    record.context.outcome = Outcome::Truncated;
    record.historyLost = true;
  }
  if (context.outcome == Outcome::Error)
  { record.context.outcome = Outcome::Error; record.outcomeOrder = evidence.order; }
  if (context.empty && context.outcome != Outcome::Error && (context.time[Layout] || (context.origin == Origin::Renderer && context.generation))) {
    record.context.outcome = Outcome::Empty;
    record.outcomeOrder = evidence.order;
    for (auto& artifact : c.records)
      if (artifact.context.kind == Kind::Publication && artifact.context.publication == context.publication &&
          artifact.context.outcome == Outcome::Pending) {
        artifact.context.outcome = Outcome::Empty;
        archive(c, artifact);
      }
  }
  c.recordIndex.update(index, record.context);
  archive(c, record);
}
void retireSource(ID source) noexcept
{
  const auto evidence = eventBoundary();
  auto& c = collector();
  const auto epoch = c.epoch.load();
  {
  BatchWrite lock(c);
  if (!lock)
  {
    batchLoss(0, source, LostEvent::Outcome, epoch, evidence);
    batchLoss(0, source, LostEvent::View, epoch, evidence);
    ++c.viewChanges;
    return;
  }
  for (auto& view : c.views)
    if (view.id && view.source == source)
    {
      view.retired = true;
      view.leftOrder = evidence.order;
      for (size_t i = 0; i < view.count; ++i) view.leftTimes[i] = evidence.time;
      rememberView(c, view);
      view.id = 0;
    }
  for (auto& batch : c.batches)
  {
    for (size_t i = 0; i < batch.count; ++i)
    {
      auto& member = batch.members[i];
      if (member.source != source) continue;
      if (earlierBoundary(evidence, member.retiredUs, member.retirementOrder))
      { member.retiredUs = evidence.time; member.retirementOrder = evidence.order; member.retirement = Retirement::Shutdown; }
      batch.dirty = true;
    }
    refreshBatch(c, batch);
  }
  ++c.viewChanges;
  }
  std::unique_lock<std::mutex> lock(c.mutex, std::try_to_lock);
  if (!lock) { noteLoss(LossReason::RetireSourceLock, epoch, true); return; }
  if (!drainRecords(c)) { noteLoss(LossReason::RecordPending, epoch); return; }
  for (auto& r : c.records)
    if (r.context.source == source && r.context.outcome == Outcome::Pending)
    {
      r.context.outcome = Outcome::Teardown;
      r.outcomeOrder = evidence.order;
      archive(c, r);
    }
}
void pump(ID map, bool begin) noexcept { activity(begin ? 1 : 2, map); }
void frontend(ID map, bool begin) noexcept { activity(begin ? 3 : 4, map); }
FrameScope::FrameScope(int mode) noexcept
{
  // Only entries below count are read, and draw initializes each slot before admitting it.
  frame.id = frame.session = frame.surface = 0;
  frame.ended = frame.swapStarted = frame.captureGeneration = 0;
  frame.mode = 0; frame.swapped = false; frame.count = 0;
  if (!enabled()) return;
  frame.captureGeneration = captureGeneration();
  frame.id = nextID(); frame.session = session(); frame.mode = mode;
  activity(5, 0, mode);
}
FrameScope::~FrameScope()
{
  if (frame.id && !frame.swapped) activity(8, 0);
  frame.id = 0;
}
void draw(const Context& originalTrace, bool symbol, const ViewTile* actualTile) noexcept
{
  const auto generation = captureGeneration();
  const auto evidence = eventBoundary();
  auto original = originalTrace;
  if (actualTile)
  {
    original.x = actualTile->x; original.y = actualTile->y; original.z = actualTile->z;
    original.overscaledZ = actualTile->overscaledZ; original.wrap = actualTile->wrap;
  }
  if (!frame.id || !original.generation || !enabled() || frame.captureGeneration != generation) return;
  for (size_t i = 0; i < frame.count; ++i)
    if (frame.draws[i].context.generation == original.generation &&
        frame.draws[i].context.consumer == original.consumer && frame.draws[i].symbol == symbol &&
        viewTile(frame.draws[i].context) == viewTile(original) &&
        frame.draws[i].drawViewSerial == viewSerial()) return;
  auto context = original;
  if (context.session != frame.session) {
    auto& c = collector();
    std::unique_lock<std::mutex> lock(c.mutex, std::try_to_lock);
    if (!lock) { noteLoss(LossReason::RetainedDrawLock, frame.session, true); return; }
    if (!drainRecords(c)) { noteLoss(LossReason::RecordPending, frame.session); return; }
    bool reused = false;
    for (auto link = c.recordIndex.heads[RecordIndex::bucket(frame.session, original.publication)];
         link; link = c.recordIndex.next[link - 1]) {
      TILE_TRACE_TEST_HOOK("record_candidate");
      const auto& record = c.records[link - 1];
      const auto& demand = record.context;
      if (demand.session == frame.session && demand.kind == Kind::Demand &&
          (demand.outcome == Outcome::Pending || demand.outcome == Outcome::Submitted) &&
          demand.consumer == original.consumer &&
          demand.publication == original.publication &&
          demand.origin == Origin::Renderer) {
        context = demand;
        context.generation = original.generation;
        reused = true;
        break;
      }
    }
    if (!reused) return;
  }
  if (frame.count == FrameCapacity)
  {
    batchLoss(original.publication, original.source, LostEvent::Screen, original.session, evidence,
              ScreenLossInfo{ScreenLossSite::DrawCapacity, &original, frame.count, FrameCapacity});
    return;
  }
  for (size_t i = Draw; i < StageCount; ++i) context.time[i] = 0;
  context.outcome = Outcome::Pending;
  auto& record = frame.draws[frame.count];
  record = {}; record.context = context; record.symbol = symbol; record.frame = frame.id;
  record.context.time[Draw] = evidence.time;
  record.drawOrder = evidence.order;
  TILE_TRACE_TEST_HOOK("draw_view");
  {
    auto& c = collector();
    BatchWrite lock(c);
    if (!lock) batchLoss(context.publication, context.source, LostEvent::Screen, context.session, evidence,
                        ScreenLossInfo{ScreenLossSite::DrawViewLock, &context});
    else if (c.captureGeneration.load() == generation)
    {
      if (const auto* view = currentView(c, context.map, context.source, context.session))
      {
        const auto index = viewIndex(*view, viewTile(context));
        if (index < view->count && view->gap == viewGap(context.source))
          record.drawRequirement = view->requirements[index];
        record.drawViewSerial = c.viewChanges.load();
      }
    }
  }
  store(record.context, evidence.order);
  for (size_t i = 0; i < frame.count; ++i)
    if (frame.draws[i].context.generation == context.generation &&
        frame.draws[i].context.consumer == context.consumer && frame.draws[i].symbol == symbol &&
        viewTile(frame.draws[i].context) == viewTile(context) &&
        frame.draws[i].drawRequirement == record.drawRequirement) return;
  ++frame.count;
}
void frameEnd() noexcept
{
  if (!frame.id) return;
  frame.ended = now();
  activity(6, 0, frame.mode);
}
void swapBegin(uintptr_t surface) noexcept
{
  if (!frame.id) return;
  {
  auto& c = collector();
  std::unique_lock<std::mutex> lock(c.surfaceMutex, std::try_to_lock);
  if (lock)
  {
    for (const auto& entry : c.surfaces)
      if (entry.first == surface) frame.surface = entry.second;
  }
  else noteLoss(LossReason::SwapSurfaceLock, frame.session);
  }
  frameEnd();
  frame.swapStarted = now();
}
void swapEnd(bool success, int error) noexcept
{
  if (!frame.id || frame.session != session() || frame.captureGeneration != captureGeneration() || !enabled()) return;
  const auto evidence = eventBoundary();
  frame.swapped = true;
  auto& c = collector();
  enqueueSwap(c, frame, success, evidence, error);
  tryDrainSwaps(c, FrameCapacity);
}

void surfaceCreated(uintptr_t surface) noexcept
{
  auto& c = collector();
  std::unique_lock<std::mutex> lock(c.surfaceMutex, std::try_to_lock);
  if (!lock) { noteLoss(LossReason::SurfaceCreateLock); return; }
  for (auto& entry : c.surfaces)
    if (entry.first == surface) { entry.second = nextID(); return; }
  for (auto& entry : c.surfaces)
    if (!entry.first)
    {
      entry = {surface, nextID()};
      return;
    }
  noteLoss(LossReason::SurfaceCapacity);
}
void surfaceDestroyed(uintptr_t surface) noexcept
{
  activity(10, surface);
  auto& c = collector();
  std::unique_lock<std::mutex> lock(c.surfaceMutex, std::try_to_lock);
  if (!lock) { noteLoss(LossReason::SurfaceDestroyLock); return; }
  for (auto& entry : c.surfaces) if (entry.first == surface) entry = {};
}

bool ViewTile::operator==(const ViewTile& other) const noexcept
{
  return std::tie(z, x, y, overscaledZ, wrap) == std::tie(other.z, other.x, other.y, other.overscaledZ, other.wrap);
}
bool ViewTile::operator<(const ViewTile& other) const noexcept
{
  return std::tie(z, x, y, overscaledZ, wrap) < std::tie(other.z, other.x, other.y, other.overscaledZ, other.wrap);
}
uint64_t viewSerial() noexcept { return collector().viewChanges.load(); }
uint64_t captureGeneration() noexcept { return collector().captureGeneration.load(); }
ID updateView(ID map, ID source, ID style, const ViewTile* tiles, size_t count,
              uint64_t expectedCaptureGeneration) noexcept
{
  if (!map || !source) return 0;
  auto& c = collector();
  const auto generation = expectedCaptureGeneration ? expectedCaptureGeneration : c.captureGeneration.load();
  const auto epoch = c.epoch.load();
  const auto active = [&] {
    return c.capture.load() && c.captureGeneration.load() == generation && c.epoch.load() == epoch;
  };
  if (!active()) return 0;
  const auto evidence = eventBoundary();
  const auto missing = [&]() -> ID
  {
    if (active()) { batchLoss(0, source, LostEvent::View, epoch, evidence); ++c.viewChanges; }
    return 0;
  };
#ifdef TILE_TRACE_TESTING
  if (testDropViews.load()) return missing();
#endif
  if (count > ViewTileLimit || (count && !tiles)) return missing();
  std::array<ViewTile, ViewTileLimit> sorted{};
  if (count) std::copy_n(tiles, count, sorted.begin());
  std::sort(sorted.begin(), sorted.begin() + count);
  count = std::unique(sorted.begin(), sorted.begin() + count) - sorted.begin();
  TILE_TRACE_TEST_HOOK("view_prepared");
  BatchWrite lock(c);
  if (!lock) return missing();
  if (!active()) return 0;
  View* view = nullptr;
  for (auto& candidate : c.views)
    if (candidate.map == map && candidate.source == source && candidate.session == c.epoch.load()) view = &candidate;
  if (!view)
  {
    for (auto& candidate : c.views) if (!candidate.id) { view = &candidate; break; }
    if (!view)
    {
      missing();
      view = &c.views[c.nextView++ % c.views.size()];
      rememberView(c, *view);
    }
    *view = {};
  }
  const auto gap = viewGap(source);
  if (view->id && view->captureGeneration == generation && view->style == style &&
      view->gap == gap && view->count == count &&
      std::equal(sorted.begin(), sorted.begin() + count, view->tiles.begin())) return view->id;
  auto previous = *view;
  const bool continuous = previous.id && previous.captureGeneration == generation && previous.gap == gap;
  const auto timestamp = evidence.time;
  previous.leftOrder = evidence.order;
  if (continuous)
    for (size_t i = 0; i < previous.count; ++i)
      if (!std::binary_search(sorted.begin(), sorted.begin() + count, previous.tiles[i]))
        previous.leftTimes[i] = timestamp;
  rememberView(c, previous);
  view->session = c.epoch.load(); view->map = map; view->source = source;
  view->id = nextID(); view->style = style; view->gap = gap; view->count = count;
  view->captureGeneration = generation;
  view->tiles = sorted;
  view->leftTimes.fill(0);
  view->leftOrder = 0;
  view->retired = false;
  for (size_t i = 0; i < count; ++i)
  {
    const auto old = viewIndex(previous, sorted[i]);
    const bool retained = continuous && old < previous.count;
    view->requirements[i] = retained ? previous.requirements[old] : nextID();
    view->invalidations[i] = retained ? previous.invalidations[old] : 0;
  }
  refreshSource(c, map, source);
  ++c.viewChanges;
  return view->id;
}
void invalidateView(ID map, ID source, const ViewTileRange* range) noexcept
{
  if (!map || !source) return;
  auto& c = collector();
  const auto generation = c.captureGeneration.load();
  const auto epoch = c.epoch.load();
  const auto active = [&] {
    return c.capture.load() && c.captureGeneration.load() == generation && c.epoch.load() == epoch;
  };
  if (!active()) return;
  const auto evidence = eventBoundary();
  BatchWrite lock(c);
  if (!lock)
  {
    if (active()) { batchLoss(0, source, LostEvent::View, epoch, evidence); ++c.viewChanges; }
    return;
  }
  if (!active()) return;
  for (auto& view : c.views)
  {
    if (!view.id || view.map != map || view.source != source || view.captureGeneration != generation) continue;
    const auto previous = view;
    ID revision = 0;
    std::bitset<ViewTileLimit> changedKeys;
    for (size_t i = 0; i < view.count; ++i)
    {
      bool intersects = !range;
      if (range && range->maxZ < 32)
      {
        const auto& tile = view.tiles[i];
        if (tile.z < range->minZ || tile.z > range->maxZ) continue;
        const auto dz = range->maxZ - tile.z;
        const auto minX = range->minX >> dz, maxX = range->maxX >> dz;
        const bool xInside = range->minX > range->maxX ? tile.x >= minX || tile.x <= maxX :
          tile.x >= minX && tile.x <= maxX;
        intersects = !tile.z || (xInside && tile.y >= (range->minY >> dz) && tile.y <= (range->maxY >> dz));
      }
      if (!intersects) continue;
      if (!revision) revision = nextID();
      view.invalidations[i] = revision;
      changedKeys.set(i);
    }
    if (revision)
    {
      rememberView(c, previous);
      view.id = revision;
      refreshSource(c, map, source, &view, &changedKeys);
      ++c.viewChanges;
    }
  }
}

void trackBatchMember(const BatchInfo& info, const Context& context) noexcept
{
  const auto evidence = eventBoundary();
  auto& c = collector();
  BatchWrite lock(c);
  if (!lock) { batchLoss(context.publication, context.source, LostEvent::Outcome, context.session, evidence); return; }
  Batch* batch = nullptr;
  for (auto& candidate : c.batches)
    if (candidate.id == info.id && candidate.session == info.session) batch = &candidate;
  if (!batch)
  {
    batch = &c.batches[c.nextBatch++ % BatchCapacity];
    batch->count = 0;
    batch->id = info.id;
    batch->session = info.session;
  }
  if (batch->count == BatchMemberCapacity) { noteLoss(LossReason::BatchMemberCapacity, context.session); return; }
  batch->dirty = true;
  auto& member = batch->members[batch->count++];
  member = {};
  member.publication = context.publication;
  member.map = context.map; member.source = context.source; member.view = context.view;
  member.demands[0] = context.demand;
  member.tile = viewTile(context);
  member.admittedUs = evidence.time;
  member.admissionOrder = evidence.order;
  member.lossBaseline = c.gaps.load();
  member.viewGap = viewGap(context.source);
  member.publicationFailed = !c.capture.load() || !context.publication || context.session != info.session;
  member.mlFailed = member.publicationFailed;
  if (const auto* origin = originalView(c, context))
  {
    member.viewKnown = origin->gap == viewGap(context.source) &&
      origin->captureGeneration == c.captureGeneration.load() && !member.publicationFailed;
    member.viewGap = origin->gap;
    for (size_t i = 0; i < origin->count; ++i)
    {
      const auto& tile = origin->tiles[i];
      if (tile.z != context.z || tile.x != context.x || tile.y != context.y) continue;
      if (member.useCount == member.uses.size())
      {
        member.useOverflow = true;
        noteLoss(LossReason::BatchUseCapacity, context.session);
        break;
      }
      auto& use = member.uses[member.useCount++];
      use.tile = tile;
      use.requirement = origin->requirements[i];
      use.unknown = !member.viewKnown;
      use.originalFailed = member.publicationFailed;
      refreshUse(c, member, use, batch->session);
      const auto& demand = c.demandOutcomes[context.demand % Capacity];
      if (demand.id == context.demand && !settled(use) && use.tile == viewTile(context))
        use.failed |= demand.outcome != Outcome::Pending && demand.outcome != Outcome::Submitted &&
          demand.outcome != Outcome::Empty && demand.outcome != Outcome::Cancelled;
      else if (context.demand <= c.retiredDemandThrough) use.unknown = true;
    }
  }
}

void batchCacheAdmission(const Context& context, bool stored, uint64_t timestamp) noexcept
{
  const auto evidence = eventBoundary();
  auto& c = collector();
  if (!context.publication || !c.capture.load() || context.session != c.epoch.load()) return;
  BatchWrite lock(c);
  if (!lock) { batchLoss(context.publication, context.source, LostEvent::Cache, context.session, {timestamp, evidence.order}); return; }
  if (!timestamp) batchLoss(context.publication, context.source, LostEvent::Cache, context.session, {0, evidence.order});
  for (auto& batch : c.batches)
    if (batch.session == context.session)
      for (size_t i = 0; i < batch.count; ++i)
      {
        auto& member = batch.members[i];
        if (!sameMember(member, context) || member.cachedUs || member.cacheBypassed) continue;
        batch.dirty = true;
        if (context.outcome == Outcome::Error || !timestamp)
        {
          member.mlFailed = true;
          if (context.outcome == Outcome::Error) batchOutcome(c, context, evidence);
          continue;
        }
        member.cachedUs = stored ? timestamp : 0;
        member.cacheEventUs = timestamp;
        member.cacheBypassed = !stored;
        member.cacheExact = member.lossBaseline == c.gaps.load();
      }
}
void retireBatchTile(ID map, ID source, uint8_t z, uint32_t x, uint32_t y, Retirement reason) noexcept
{
  if (!enabled() || !map || !source || reason == Retirement::None) return;
  auto& c = collector();
  const auto evidence = eventBoundary();
  const auto epoch = c.epoch.load();
  BatchWrite lock(c);
  if (!lock) { batchLoss(0, source, LostEvent::Outcome, epoch, evidence); return; }
  for (auto& batch : c.batches)
    if (batch.session == c.epoch.load())
      for (size_t i = 0; i < batch.count; ++i)
      {
        auto& member = batch.members[i];
        if (member.map != map || member.source != source || member.tile.z != z || member.tile.x != x ||
            member.tile.y != y || !earlierBoundary(evidence, member.retiredUs, member.retirementOrder)) continue;
        member.retiredUs = evidence.time;
        member.retirementOrder = evidence.order;
        member.retirement = reason;
        batch.dirty = true;
      }
}

void batchLayoutAccepted(const Context& original, bool noDrawNeeded, ID evaluatedView, const ViewTile* actualTile) noexcept
{
  const EventBoundary evidence{original.time[Layout], nextID()};
  auto context = original;
  if (actualTile)
  {
    context.x = actualTile->x; context.y = actualTile->y; context.z = actualTile->z;
    context.overscaledZ = actualTile->overscaledZ; context.wrap = actualTile->wrap;
  }
  auto& c = collector();
  if (!noDrawNeeded || !c.capture.load() || context.session != c.epoch.load()) return;
  BatchWrite lock(c);
  if (!lock)
  {
    batchLoss(context.publication, context.source, LostEvent::Screen, context.session, evidence,
              ScreenLossInfo{ScreenLossSite::NoDrawLayoutLock, &context});
    return;
  }
  const auto* view = currentView(c, context.map, context.source, context.session);
  if (!view || view->id != (evaluatedView ? evaluatedView : context.view) || view->gap != viewGap(context.source)) return;
  const auto index = viewIndex(*view, viewTile(context));
  if (index == view->count || view->invalidations[index] > context.view) return;
  if (context.kind == Kind::Layout && context.time[Layout])
    batchUse(c, context, 0, 0, true, view->requirements[index], evidence.order);
}

std::string batchSnapshotJSON(const BatchInfo& info, bool includeMembers)
{
  auto& c = collector();
  const auto sequence = nextID();
  Batch batch;
  if (!tryDrainSwaps(c, 32)) return {};
  const SwapCut swapCut(c.swapQueue);
  if (!swapCut.empty) return {};
  const auto snapshotGeneration = c.captureGeneration.load();
  const auto currentSession = c.epoch.load();
  const auto losses = c.gaps.load();
  LossLease lossLease(currentSession);
  {
    std::lock_guard<std::mutex> reader(c.snapshotMutex);
    for (size_t i = 0; i < c.publishedIndex.size(); ++i)
    {
      for (;;)
      {
        const auto index = c.publishedIndex[i].load();
        TILE_TRACE_TEST_HOOK("snapshot_index");
        auto& source = c.published[index];
        int free = 0;
        if (!source.readers.compare_exchange_strong(free, 1)) continue;
        if (c.publishedIndex[i].load() != index) { source.readers.store(0); continue; }
        TILE_TRACE_TEST_HOOK("snapshot_pinned");
        if (info.id && source.batch.id == info.id && source.batch.session == info.session)
        {
          batch.id = source.batch.id; batch.session = source.batch.session; batch.count = source.batch.count;
          std::copy_n(source.batch.members.begin(), batch.count, batch.members.begin());
        }
        source.readers.store(0);
        break;
      }
    }
  }
  if (!lossLease.capture()) return {};
  uint64_t visible = 0, drawn = 0, noDraw = 0, left = 0, lastSwap = 0, cached = 0, bypassed = 0, lastCache = 0;
  uint64_t mlExcluded = 0, screenExcluded = 0;
  const bool missing = batch.id != info.id || info.session != currentSession || batch.count != info.total;
  bool screenPartial = missing, mlPartial = missing;
  const char* mlReason = missing ? "membership" : "";
  const char* screenReason = missing ? "membership" : "";
  for (size_t i = 0; i < batch.count; ++i)
  {
    const auto& member = batch.members[i];
    const auto captureLoss = memberLoss(lossLease, member);
    const bool retired = member.retiredUs && (!member.failedUs || member.retiredUs < member.failedUs ||
      (member.retiredUs == member.failedUs && member.retirementOrder < member.failureOrder));
    const bool excludeML = retired && (!member.cacheEventUs || member.retiredUs < member.cacheEventUs) &&
      !lostBefore(captureLoss.cache, member.retiredUs);
    mlExcluded += excludeML;
    if (!excludeML)
    {
      cached += member.cachedUs != 0;
      bypassed += member.cacheBypassed;
      lastCache = std::max(lastCache, member.cachedUs);
      const bool failed = (member.mlFailed && !member.failedUs) || (member.failedUs && (!member.cacheEventUs || member.failedUs <= member.cacheEventUs));
      const bool gap = (member.cachedUs || member.cacheBypassed ? !member.cacheExact : member.lossBaseline != losses) ||
        lostBefore(captureLoss.cache, member.cacheEventUs);
      mlPartial |= failed || gap;
      if (!*mlReason && failed) mlReason = member.failure == Outcome::Pending ? "capture" : outcomeName(member.failure);
      if (!*mlReason && gap) mlReason = "capture";
    }
    if (!member.viewKnown || member.useOverflow)
    {
      screenPartial = true; if (!*screenReason) screenReason = "membership";
    }
    for (size_t j = 0; j < member.useCount; ++j)
    {
      const auto& use = member.uses[j];
      if (retired && (!use.failedUs || member.retiredUs < use.failedUs ||
          (member.retiredUs == use.failedUs && member.retirementOrder < use.failureOrder)) &&
          (!use.drawUs || member.retiredUs < use.drawUs) &&
          !lostBefore(captureLoss.screenEligibility, member.retiredUs) &&
          !lostBefore(captureLoss.view, member.retiredUs))
      { ++screenExcluded; continue; }
      ++visible;
      drawn += use.submittedUs != 0;
      noDraw += use.noDraw;
      left += use.leftUs != 0;
      lastSwap = std::max(lastSwap, use.submittedUs);
      const auto endpoint = use.submittedUs ? use.submittedUs : use.noDraw ? use.drawUs : use.leftUs;
      const auto viewEndpoint = use.drawUs ? use.drawUs : endpoint;
      const bool viewLost = lostBefore(captureLoss.view, viewEndpoint) &&
        (!viewEndpoint || captureLoss.view != viewEndpoint || !use.drawOrder || captureLoss.viewOrder <= use.drawOrder);
      const auto screenLoss = use.leftUs && !resolved(use) ? captureLoss.screenEligibility : captureLoss.screen;
      const bool gap = lostBefore(screenLoss, endpoint) || viewLost ||
        (!settled(use) && (member.viewGap != viewGap(member.source) || member.lossBaseline != losses));
      bool failed = false;
      if (resolved(use)) failed = !use.exact;
      else if (use.leftUs) failed = !use.exact || use.failed;
      else failed = use.unknown || use.failed || member.publicationFailed;
      const auto failureEndpoint = use.drawUs ? use.drawUs : use.leftUs;
      const auto precedesEndpoint = [&](uint64_t time, ID order)
      {
        return time && (!failureEndpoint || time < failureEndpoint ||
          (time == failureEndpoint && (!use.drawOrder || order <= use.drawOrder)));
      };
      // A delayed error can predate a draw that was already recorded as complete.
      failed |= precedesEndpoint(member.failedUs, member.failureOrder) ||
        (!resolved(use) && precedesEndpoint(use.failedUs, use.failureOrder));
      screenPartial |= failed || gap;
      if (!*screenReason && gap) screenReason = "capture";
      if (!*screenReason && failed) screenReason = use.failure != Outcome::Pending ? outcomeName(use.failure) :
        member.failure == Outcome::Pending ? "layout/view" : outcomeName(member.failure);
    }
  }
  const auto mlEligible = info.total - mlExcluded;
  const bool available = info.id && info.endedUs;
  const char* status = !available ? "unavailable" : screenPartial ? "partial" :
    !visible ? (screenExcluded ? "cancelled" : "offscreen") : drawn + noDraw + left < visible ? "waiting" :
    left == visible ? "departed" : !drawn ? "no-draw" : left ? "partial-left" : "complete";
  const char* mlStatus = !available ? "unavailable" : mlPartial ? "partial" : !mlEligible ? "cancelled" :
    bypassed ? "cache-off" : cached < mlEligible ? "waiting" : "complete";
  const auto timestamp = now();
  std::ostringstream out;
  out << "{\"version\":4,\"type\":\"batch\",\"available\":" << (available ? "true" : "false")
      << ",\"sequence\":\"" << sequence << "\",\"session\":\"" << info.session
      << "\",\"id\":\"" << info.id << "\",\"status\":\"" << status
      << "\",\"total\":" << info.total << ",\"cached\":" << info.cached
      << ",\"extracted\":" << info.extracted << ",\"visible\":" << visible
      << ",\"drawn\":" << drawn << ",\"noDraw\":" << noDraw << ",\"left\":" << left
      << ",\"batchMs\":" << info.batchMs
      << ",\"displayUs\":";
  if (available && !screenPartial && drawn && drawn + noDraw + left == visible && lastSwap >= info.startedUs)
    out << lastSwap - info.startedUs;
  else out << "null";
  out << ",\"mlStatus\":\"" << mlStatus << "\",\"mlStored\":" << cached << ",\"mlBypassed\":" << bypassed
      << ",\"mlUs\":";
  if (available && !mlPartial && !bypassed && cached == mlEligible && cached && lastCache >= info.startedUs)
    out << lastCache - info.startedUs;
  else out << "null";
  out << ",\"ageUs\":" << (info.startedUs && timestamp >= info.startedUs ? timestamp - info.startedUs : 0)
      << ",\"minTileMs\":" << info.minTileMs << ",\"maxTileMs\":" << info.maxTileMs
      << ",\"sumTileMs\":" << info.sumTileMs << ",\"z\":" << unsigned(info.z)
      << ",\"minX\":" << info.minX << ",\"maxX\":" << info.maxX
      << ",\"minY\":" << info.minY << ",\"maxY\":" << info.maxY
      << ",\"inFlight\":" << info.inFlight
      << ",\"captureLost\":" << lossLease.count
      << ",\"mlEligible\":" << mlEligible << ",\"mlExcluded\":" << mlExcluded
      << ",\"screenExcluded\":" << screenExcluded
      << ",\"mlReason\":\"" << mlReason << "\",\"screenReason\":\"" << screenReason << "\"";
  if (includeMembers)
  {
    out << ",\"members\":[";
    for (size_t i = 0; i < batch.count; ++i)
    {
      if (i) out << ',';
      const auto& member = batch.members[i];
      out << "{\"publication\":\"" << member.publication << "\",\"map\":\"" << member.map
          << "\",\"source\":\"" << member.source << "\",\"view\":\"" << member.view
          << "\",\"cachedUs\":\"" << member.cachedUs << "\",\"cacheBypassed\":" << member.cacheBypassed
          << ",\"retiredUs\":\"" << member.retiredUs << "\",\"retirement\":" << unsigned(member.retirement)
          << ",\"failure\":\"" << outcomeName(member.failure) << "\""
          << ",\"viewKnown\":" << member.viewKnown
          << ",\"mlFailed\":" << member.mlFailed << ",\"publicationFailed\":" << member.publicationFailed
          << ",\"uses\":[";
      for (size_t j = 0; j < member.useCount; ++j)
      {
        if (j) out << ',';
        const auto& use = member.uses[j];
        out << "{\"z\":" << unsigned(use.tile.z) << ",\"x\":" << use.tile.x << ",\"y\":" << use.tile.y
            << ",\"overscaledZ\":" << unsigned(use.tile.overscaledZ) << ",\"wrap\":" << use.tile.wrap
            << ",\"requirement\":\"" << use.requirement << "\",\"generation\":\"" << use.generation << "\",\"frame\":\"" << use.frame
            << "\",\"submittedUs\":\"" << use.submittedUs << "\",\"noDraw\":" << use.noDraw
            << ",\"leftUs\":\"" << use.leftUs << "\",\"unknown\":" << use.unknown
            << ",\"failure\":\"" << outcomeName(use.failure) << "\""
            << ",\"failed\":" << use.failed << ",\"originalFailed\":" << use.originalFailed
            << ",\"exact\":" << use.exact << '}';
      }
      out << "]}";
    }
    out << ']';
  }
  out << '}';
  if (currentSession != c.epoch.load() || snapshotGeneration != c.captureGeneration.load()
      || !swapCut.unchanged(c.swapQueue)) return {};
  return out.str();
}

std::string snapshotJSON()
{
  auto& c = collector();
  std::array<Record, Capacity> records;
  std::array<Record, StartupCapacity> startup;
  std::array<Activity, 128> events;
  size_t startupCount;
  uint64_t evicted, started, snapshotSession, lost, gaps;
  uint64_t timestamp, reserved, pending, applied, discarded, rejected, contended;
  bool recordsComplete, swapEpochQualified;
  uint64_t swapReserved, swapConsumed, swapApplied, swapDiscarded, swapRejected, swapContended;
  size_t swapCursor;
  bool capture;
  {
    std::lock_guard<std::mutex> lock(c.mutex);
    auto& queue = c.recordQueue;
    const auto queueRevision = queue.revision.load();
    const auto queueActive = queue.active.load();
    const auto drained = drainRecords(c);
    const auto swapsDrained = drainSwaps(c, 32);
    const SwapCut swapCut(c.swapQueue);
    c.lossDiagnostics.snapshotCopyActive.store(true);
    TILE_TRACE_TEST_HOOK("snapshot_copy");
    records = c.records; startup = c.startup; startupCount = c.startupCount;
    events = c.activity; evicted = c.evicted; started = c.started;
    snapshotSession = c.epoch.load(); lost = c.lost.load(); gaps = c.gaps.load(); capture = c.capture.load();
    reserved = queue.reserved.load(); pending = reserved - queue.consumed;
    applied = queue.applied; discarded = queue.discarded;
    rejected = queue.rejected.load(); contended = queue.contended.load();
    swapReserved = c.swapQueue.reserved.load(); swapConsumed = c.swapQueue.consumed.load();
    swapApplied = c.swapQueue.applied; swapDiscarded = c.swapQueue.discarded;
    swapRejected = c.swapQueue.rejected.load(); swapContended = c.swapQueue.contended.load();
    swapCursor = c.swapQueue.drawCursor;
    swapEpochQualified = c.rejectedSwapEpoch.load() < snapshotSession;
    timestamp = now();
    TILE_TRACE_TEST_HOOK("record_snapshot_timestamp");
    recordsComplete = drained && swapsDrained && swapCut.unchanged(c.swapQueue) && !pending && !queueActive && !queue.active.load()
      && queueRevision == queue.revision.load();
    c.lossDiagnostics.snapshotCopyActive.store(false);
  }
  std::ostringstream out;
  out << "{\"version\":1,\"available\":true,\"enabled\":" << (capture ? "true" : "false")
      << ",\"session\":\"" << snapshotSession << "\",\"timestampUs\":\"" << timestamp
      << "\",\"startedUs\":\"" << started << "\",\"lost\":" << lost
      << ",\"memoryStatsTimestampUs\":\"" << c.memoryStatsTime.load()
      << "\",\"diskStatsTimestampUs\":\"" << c.diskStatsTime.load() << "\""
      << ",\"captureGaps\":" << gaps << ",\"evicted\":" << evicted
      << ",\"recordSnapshotComplete\":" << (recordsComplete ? "true" : "false")
      << ",\"pendingRecordUpdates\":" << pending
      << ",\"recordQueue\":{\"version\":1,\"available\":" << (recordsComplete ? "true" : "false")
      << ",\"capacity\":" << RecordQueueCapacity << ",\"reserved\":\"" << reserved
      << "\",\"applied\":\"" << applied << "\",\"discarded\":\"" << discarded
      << "\",\"rejected\":\"" << rejected << "\",\"contended\":\"" << contended << "\"}"
      << ",\"pendingSwapFrames\":" << swapReserved - swapConsumed
      << ",\"swapQueue\":{\"version\":1,\"available\":" << (recordsComplete ? "true" : "false")
      << ",\"epochQualified\":" << (swapEpochQualified ? "true" : "false")
      << ",\"capacity\":" << SwapQueueCapacity << ",\"storageBytes\":" << sizeof(SwapQueue)
      << ",\"reserved\":\"" << swapReserved << "\",\"applied\":\"" << swapApplied
      << "\",\"discarded\":\"" << swapDiscarded << "\",\"rejected\":\"" << swapRejected
      << "\",\"contended\":\"" << swapContended << "\",\"drawCursor\":" << swapCursor << "}"
      << ",\"lossDiagnostics\":" << lossDiagnosticsJSON(snapshotSession, lost, recordsComplete) << ",\"records\":[";
  bool first = true;
  auto emit = [&](const Record& record, bool early)
  {
    const auto& ctx = record.context;
    if (!ctx.id || ctx.session != snapshotSession) return;
    if (!first) out << ',';
    first = false;
    out << "{\"id\":\"" << ctx.id << "\",\"map\":\"" << ctx.map << "\",\"source\":\"" << ctx.source
        << "\",\"demand\":\"" << ctx.demand << "\",\"publication\":\"" << ctx.publication
        << "\",\"consumer\":\"" << ctx.consumer << "\",\"generation\":\"" << ctx.generation
        << "\",\"payloadSession\":\"" << ctx.payloadSession
        << "\",\"fingerprint\":\"" << ctx.fingerprint << "\",\"frame\":\"" << record.frame
        << "\",\"surface\":\"" << record.surface << "\",\"z\":" << unsigned(ctx.z)
        << ",\"mode\":" << record.mode << ",\"x\":" << ctx.x << ",\"y\":" << ctx.y << ",\"wrap\":" << ctx.wrap
        << ",\"overscaledZ\":" << unsigned(ctx.overscaledZ) << ",\"kind\":" << unsigned(ctx.kind) << ",\"role\":" << unsigned(ctx.role)
        << ",\"origin\":\"" << originName(ctx.origin) << "\",\"outcome\":\"" << outcomeName(ctx.outcome)
        << "\",\"early\":" << (early ? "true" : "false") << ",\"failedSwaps\":" << record.failedSwaps
        << ",\"symbol\":" << (record.symbol ? "true" : "false")
        << ",\"payloadFormat\":\"" << (ctx.payloadFormat == PayloadFormat::NativeGeometry ? "native-geometry" :
            ctx.payloadFormat == PayloadFormat::LegacyFeatures ? "legacy-features" : "unknown")
        << "\",\"conversion\":\"" << (!ctx.time[Loader] || !ctx.time[Converted] ? "unavailable" :
            ctx.payloadFormat == PayloadFormat::NativeGeometry ? "bypassed" :
            ctx.payloadFormat == PayloadFormat::LegacyFeatures ? "geojson-vt" : "unavailable")
        << "\",\"timesUs\":[";
    for (size_t i = 0; i < StageCount; ++i) { if (i) out << ','; out << '\"' << ctx.time[i] << '\"'; }
    out << "],\"firstUseComplete\":" << (swapEpochQualified && record.firstUseComplete ? "true" : "false")
        << ",\"firstDrawComplete\":" << ((swapEpochQualified && (record.firstUseComplete ||
            (record.beforeFirstDraw && record.lossBaseline == lost + gaps && !record.historyLost))) ? "true" : "false")
        << ",\"submittedDrawUs\":\"" << record.submittedDraw
        << "\",\"geometrySubmittedUs\":\"" << record.contributionSubmit[0]
        << "\",\"symbolSubmittedUs\":\"" << record.contributionSubmit[1]
        << "\",\"geometryGeneration\":\"" << record.contributionGeneration[0]
        << "\",\"symbolGeneration\":\"" << record.contributionGeneration[1]
        << "\",\"elapsedUs\":[";
    for (const auto start : {Request, Features, Layout, Draw})
    {
      if (start != Request) out << ',';
      if (ctx.time[start] && ctx.time[Submitted] >= ctx.time[start]) out << ctx.time[Submitted] - ctx.time[start];
      else out << "null";
    }
    out << "],\"readyUs\":";
    if (ctx.time[Features] && ctx.time[Layout] >= ctx.time[Features]) out << ctx.time[Layout] - ctx.time[Features];
    else out << "null";
    out << ",\"firstDrawUs\":";
    if (ctx.time[Features] && ctx.time[Draw] >= ctx.time[Features]) out << ctx.time[Draw] - ctx.time[Features];
    else out << "null";
    out << ",\"partitionUs\":[";
    constexpr std::array<Stage, 7> boundaries{Features, Enqueued, Dispatched, Layout, Draw, SwapBegin, Submitted};
    uint64_t known = 0;
    for (size_t i = 1; i < boundaries.size(); ++i) {
      if (i > 1) out << ',';
      const auto a = ctx.time[boundaries[i - 1]], b = ctx.time[boundaries[i]];
      if (a && b >= a && ctx.time[Submitted] >= b && a >= ctx.time[Features]) {
        out << b - a;
        known += b - a;
      } else out << "null";
    }
    out << "],\"unknownUs\":";
    if (ctx.time[Features] && ctx.time[Submitted] >= ctx.time[Features] &&
        ctx.time[Submitted] - ctx.time[Features] >= known)
      out << ctx.time[Submitted] - ctx.time[Features] - known;
    else out << "null";
    out << "}";
  };
  for (const auto& record : records) {
    bool early = false;
    for (size_t i = 0; i < startupCount; ++i) early |= startup[i].context.id == record.context.id;
    emit(record, early);
  }
  for (size_t i = 0; i < startupCount; ++i)
    if (records[recordSlot(records, startup[i].context.id)].context.id != startup[i].context.id) emit(startup[i], true);
  out << "],\"activity\":[";
  first = true;
  for (const auto& event : events)
  {
    if (!event.time) continue;
    if (!first) out << ',';
    first = false;
    out << "[\"" << event.time << "\",\"" << event.id << "\",\"" << event.map << "\","
        << event.type << ',' << event.value << ']';
  }
  out << "],\"layoutTimings\":" << layouttiming::snapshotJSON(snapshotSession) << '}';
  return out.str();
}
panel::Timing latestPanelTiming(ID source) noexcept
{
  auto& c = collector();
  std::unique_lock<std::mutex> lock(c.mutex, std::try_to_lock);
  if(!lock || !source || !c.capture.load()) return {};
  const auto epoch = c.epoch.load();
  const Record* latest = nullptr;
  for(const auto& record : c.records)
  {
    const auto& ctx = record.context;
    if(ctx.session != epoch || ctx.source != source || ctx.kind != Kind::Publication ||
       !ctx.id || ctx.id != ctx.publication || ctx.origin != Origin::Fresh || record.historyLost ||
       !ctx.time[Request] || ctx.time[Request] > ctx.time[Worker] || ctx.time[Worker] > ctx.time[Features] ||
       ctx.time[Features] > ctx.time[Dispatched]) continue;
    if(!latest || ctx.time[Dispatched] > latest->context.time[Dispatched])
      latest = &record;
  }
  if(!latest) return {};
  const auto& ctx = latest->context;
  auto ms = [](uint64_t from, uint64_t to) -> int64_t {
    return from && to >= from ? static_cast<int64_t>((to - from) / 1000) : -1;
  };
  const auto& t = ctx.time;
  return {{ctx.x, ctx.y, ctx.wrap, ctx.z}, ms(t[Request], t[Worker]), ms(t[Worker], t[Features]),
          ms(t[Features], t[Dispatched]), ms(t[Request], t[Dispatched]),
          c.rejectedSwapEpoch.load() < epoch && latest->firstUseComplete ? ms(t[Request], t[Submitted]) : -1,
          ms(t[Request], now())};
}
} // namespace mln::tiletrace

mln::panel::Timing mln::panel::latestTiming(uint64_t source) noexcept
{
  return tiletrace::latestPanelTiming(source);
}

namespace mln::layouttiming {
namespace {
constexpr size_t TimingCapacity = 128;
#ifdef TILE_TRACE_TESTING
void (*seedTestHook)() = nullptr;
#endif
struct TimingRecord
{
  tiletrace::Context context;
  Profile profile;
  uint64_t sequence = 0, ownerReceived = 0, ownerCorrelation = 0, resultCorrelation = 0;
  Disposition disposition = Disposition::None;
};
struct TimingStore
{
  std::mutex mutex;
  std::atomic<bool> enabled{false};
  std::atomic<uint64_t> generation{1}, lost{0}, stale{0}, revision{0};
  std::array<TimingRecord, TimingCapacity> records{};
  uint64_t sequence = 0, overwritten = 0;
  size_t count = 0;
};
TimingStore& timingStore()
{
  static TimingStore value;
  return value;
}
void addMeasure(Measure& value, Stamp start, Stamp end, bool& valid) noexcept
{
  ++value.calls;
  if (!start.wall || end.wall < start.wall) valid = false;
  else value.wall += end.wall - start.wall;
  if (!start.cpuValid || !end.cpuValid || end.cpu < start.cpu) value.cpuValid = false;
  else value.cpu += end.cpu - start.cpu;
}
const char* dispositionName(Disposition value) noexcept
{
  constexpr const char* names[] = {"accepted", "correlation-rejected", "input-rejected", "replaced",
    "reset", "error", "obsolete", "destroyed", "none"};
  return names[static_cast<unsigned>(value)];
}
void quotedName(std::ostream& out, const std::array<char, 80>& name)
{
  constexpr char hex[] = "0123456789abcdef";
  out << '"';
  for (unsigned char c : name)
  {
    if (!c) break;
    if (c == '"' || c == '\\') out << '\\' << char(c);
    else if (c < 32 || c > 126) out << "\\u00" << hex[c >> 4] << hex[c & 15];
    else out << char(c);
  }
  out << '"';
}
void measureJSON(std::ostream& out, const Measure& value)
{
  out << "{\"wallUs\":\"" << value.wall << "\",\"calls\":\"" << value.calls
      << "\",\"cpuAvailable\":" << (value.cpuValid ? "true" : "false") << ",\"threadCpuUs\":";
  if (value.cpuValid) out << '"' << value.cpu << '"';
  else out << "null";
  out << '}';
}
void groupWorkJSON(std::ostream& out, const GroupWork& values)
{
  constexpr const char* names[] = {"selection", "bucket", "interleaved", "deferredPreparation",
    "deferredBucket", "deferredCallback"};
  out << '{';
  for (size_t i = 0; i < values.size(); ++i)
  {
    if (i) out << ',';
    out << '"' << names[i] << "\":";
    measureJSON(out, values[i]);
  }
  out << '}';
}
void sumMeasure(Measure& total, const Measure& part) noexcept
{
  total.wall += part.wall;
  total.cpu += part.cpu;
  total.calls += part.calls;
  total.cpuValid = total.cpuValid && part.cpuValid;
}
} // namespace

bool enabled() noexcept { return timingStore().enabled.load(std::memory_order_relaxed); }
void configure(bool enable, bool reset) noexcept
{
  auto& store = timingStore();
  std::lock_guard lock(store.mutex);
  if (store.enabled.load() != enable || reset) ++store.generation;
  store.enabled.store(enable);
  ++store.revision;
  if (reset)
  {
    store.count = 0;
    store.sequence = 0;
    store.overwritten = 0;
    store.lost = 0;
    store.stale = 0;
  }
}
Seed makeSeed(const tiletrace::Context& trace, uint64_t correlation) noexcept
{
  const auto generation = timingStore().generation.load();
  const auto captureGeneration = tiletrace::captureGeneration();
  if (!enabled() || !tiletrace::enabled() || !trace.id || trace.session != tiletrace::session()
      || !trace.time[tiletrace::Delivered]) return {};
  const auto queued = tiletrace::now();
#ifdef TILE_TRACE_TESTING
  if (seedTestHook) seedTestHook();
#endif
  if (!enabled() || !tiletrace::enabled() || generation != timingStore().generation.load()
      || captureGeneration != tiletrace::captureGeneration() || trace.session != tiletrace::session()) return {};
  return {generation, trace.session, trace.id, correlation, trace.time[tiletrace::Delivered], queued, captureGeneration};
}
Stamp sample() noexcept
{
  Stamp stamp;
  stamp.wall = tiletrace::now();
#if defined(CLOCK_THREAD_CPUTIME_ID)
  timespec value{};
  if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &value) == 0)
  {
    stamp.cpu = uint64_t(value.tv_sec) * 1000000 + uint64_t(value.tv_nsec) / 1000;
    stamp.cpuValid = true;
  }
#endif
  return stamp;
}
void Tracker::start(Seed seed, uint64_t received) noexcept
{
  if (!seed.generation)
  {
    if (value.seed.generation) clear();
    return;
  }
  clear();
  value.seed = seed;
  value.received = received;
  if (active() && (!seed.delivered || seed.queued < seed.delivered || received < seed.queued)) value.valid = false;
}
bool Tracker::active() const noexcept
{
  return value.seed.generation && enabled() && value.seed.generation == timingStore().generation.load()
    && tiletrace::enabled() && value.seed.session == tiletrace::session()
    && value.seed.captureGeneration == tiletrace::captureGeneration();
}
void Tracker::closeGap(uint64_t at) noexcept
{
  if (!gapStart) return;
  if (at < gapStart) value.valid = false;
  else value.gaps[static_cast<size_t>(gap)].wall += at - gapStart;
  gapStart = 0;
}
void Tracker::enter(uint64_t at) noexcept
{
  if (active() && depth++ == 0) closeGap(at);
}
void Tracker::leave(uint64_t at, Gap next, unsigned state, bool pending) noexcept
{
  if (!active()) return;
  if (!depth) { value.valid = false; return; }
  if (--depth) return;
  gap = next;
  gapStart = at;
  auto& measure = value.gaps[static_cast<size_t>(gap)];
  ++measure.intervals;
  measure.pendingIntervals += pending;
  if (state < 32) measure.stateMask |= uint32_t{1} << state;
}
void Tracker::add(Phase phase, Stamp start, Stamp end) noexcept
{
  if (active()) addMeasure(value.work[static_cast<size_t>(phase)], start, end, value.valid);
}
void Tracker::measure(Measure& target, Stamp start, Stamp end) noexcept
{
  if (active()) addMeasure(target, start, end, value.valid);
}
GroupKey Tracker::groupKey() const noexcept
{
  if (!active()) return {};
  return {value.seed.inputId, value.seed.generation, value.seed.captureGeneration,
          nextParseOrdinal(), value.groupsSeen + 1};
}
bool Tracker::acceptsDeferred(const GroupKey& key) const noexcept
{
  return active() && key.generation == value.seed.generation && key.inputId == value.seed.inputId
    && key.captureGeneration == value.seed.captureGeneration && key.parseOrdinal == value.work[0].calls
    && key.ordinal && key.ordinal <= value.groupsSeen;
}
bool Tracker::beginDeferred(const GroupKey& key) noexcept
{
  if (!active() || !key.generation) return false;
  if (acceptsDeferred(key)) return true;
  ++value.groupTotals.rejectedDeferred;
  return false;
}
void Tracker::addDeferred(const GroupKey& key, GroupPhase phase, Stamp start, Stamp end) noexcept
{
  if (!active() || !key.generation) return;
  if (!acceptsDeferred(key)) { ++value.groupTotals.rejectedDeferred; return; }
  Measure part;
  addMeasure(part, start, end, value.valid);
  const auto index = static_cast<size_t>(phase);
  sumMeasure(value.groupTotals.phases[index], part);
  for (size_t i = 0; i < value.groupCount; ++i)
    if (value.groups[i].ordinal == key.ordinal) sumMeasure(value.groups[i].phases[index], part);
}
void Tracker::addGroup(Group group) noexcept
{
  if (!active()) return;
  ++value.groupsSeen;
  if (!group.ordinal) group.ordinal = value.groupsSeen;
  auto& total = value.groupTotals;
  total.inputFeatures += group.features;
  total.deferredGroups += group.bucketDeferred;
  if (group.counts.available)
  {
    ++total.countedGroups;
    total.examined += group.counts.examined;
    total.matched += group.counts.matched;
    if (group.counts.matched > group.counts.examined || group.counts.examined > group.features) value.valid = false;
  }
  else ++total.uncountedGroups;
  for (size_t i = 0; i < group.phases.size(); ++i) sumMeasure(total.phases[i], group.phases[i]);
  if (value.groupCount < value.groups.size()) value.groups[value.groupCount++] = group;
  else
  {
    auto found = std::min_element(value.groups.begin(), value.groups.end(),
      [](const Group& a, const Group& b) { return a.work.wall < b.work.wall; });
    if (found->work.wall < group.work.wall) *found = group;
  }
}
void Tracker::addSelection(const featureselection::Statistics& source) noexcept
{
  if (!active()) return;
  auto& target = value.candidates;
  if (target.applied.mode != source.applied.mode || target.applied.generation != source.applied.generation)
    value.valid = false;
  target.parses += source.parses;
  target.builds += source.builds;
  target.eligibleGroups += source.eligibleGroups;
  target.indexedGroups += source.indexedGroups;
  target.fallbackGroups += source.fallbackGroups;
  target.verifiedGroups += source.verifiedGroups;
  target.verificationFailures += source.verificationFailures;
  target.limitFallbacks += source.limitFallbacks;
  target.buildUs += source.buildUs;
  target.buildCpuUs += source.buildCpuUs;
  target.queryUs += source.queryUs;
  target.queryCpuUs += source.queryCpuUs;
  target.verifyUs += source.verifyUs;
  target.verifyCpuUs += source.verifyCpuUs;
  target.postingCapacityBytes = std::max(target.postingCapacityBytes, source.postingCapacityBytes);
  target.scratchCapacityBytes = std::max(target.scratchCapacityBytes, source.scratchCapacityBytes);
  target.cpuAvailable = target.cpuAvailable && source.cpuAvailable;
}
void Tracker::addPaint(const paintmemo::Statistics& source) noexcept
{
  if (!active()) return;
  auto& target = value.paint;
  if (!(target.applied == source.applied)) value.valid = false;
  target.scopes += source.scopes;
  target.binders += source.binders;
  target.eligible += source.eligible;
  target.admitted += source.admitted;
  target.calls += source.calls;
  target.hits += source.hits;
  target.misses += source.misses;
  target.bypasses += source.bypasses;
  target.endpointEvaluations += source.endpointEvaluations;
  target.verifiedHits += source.verifiedHits;
  target.mismatches += source.mismatches;
  target.capacityFallbacks += source.capacityFallbacks;
  target.budgetFallbacks += source.budgetFallbacks;
  target.allocationFallbacks += source.allocationFallbacks;
  target.allocatedBytes += source.allocatedBytes;
}
void Tracker::addColor(const colormemo::Statistics& source) noexcept
{
  if (!active()) return;
  auto& target = value.color;
  if (!(target.applied == source.applied)) value.valid = false;
  target.scopes += source.scopes;
  target.binders += source.binders;
  target.eligible += source.eligible;
  target.admitted += source.admitted;
  target.calls += source.calls;
  target.hits += source.hits;
  target.misses += source.misses;
  target.bypasses += source.bypasses;
  target.evaluations += source.evaluations;
  target.verifiedHits += source.verifiedHits;
  target.mismatches += source.mismatches;
  target.capacityFallbacks += source.capacityFallbacks;
  target.budgetFallbacks += source.budgetFallbacks;
  target.allocationFallbacks += source.allocationFallbacks;
  target.allocatedBytes += source.allocatedBytes;
}
Profile Tracker::result(uint64_t posted) noexcept
{
  auto result = value;
  result.posted = posted;
  result.resultsBefore = resultCount++;
  result.resultOrdinal = resultCount;
  if (posted < value.received) result.valid = false;
  return result;
}
Profile Tracker::finish(uint64_t ended) noexcept
{
  closeGap(ended);
  auto result = value;
  result.ended = ended;
  result.resultsBefore = resultCount;
  if (depth || ended < value.received) result.valid = false;
  clear();
  return result;
}
WorkScope::WorkScope(Tracker& value, Phase phase_) noexcept
  : tracker(value.active() ? &value : nullptr), phase(phase_), start(tracker ? sample() : Stamp{}),
    exceptions(std::uncaught_exceptions()) {}
WorkScope::~WorkScope() { finish(); }
void WorkScope::finish() noexcept
{
  if (!tracker) return;
  tracker->add(phase, start, sample());
  if (std::uncaught_exceptions() > exceptions) tracker->terminate(Disposition::Error);
  tracker = nullptr;
}
GroupScope::GroupScope(Tracker& value, std::string_view name, uint64_t features, bool required) noexcept
  : tracker(value.active() ? &value : nullptr), start(tracker ? sample() : Stamp{})
{
  if (!tracker) return;
  const auto count = std::min(name.size(), group.name.size() - 1);
  std::copy_n(name.data(), count, group.name.data());
  group.nameTruncated = count != name.size();
  group.features = features;
  group.layoutRequired = required;
  group.parseOrdinal = tracker->nextParseOrdinal();
  identity = tracker->groupKey();
  group.ordinal = identity.ordinal;
}
GroupScope::~GroupScope()
{
  if (!tracker) return;
  bool valid = true;
  addMeasure(group.work, start, sample(), valid);
  if (!valid) tracker->invalidate();
  tracker->addGroup(group);
}
GroupWorkScope::GroupWorkScope(Tracker& value, Measure* target) noexcept
  : tracker(target && value.active() ? &value : nullptr), measure(target), start(tracker ? sample() : Stamp{}) {}
GroupWorkScope::GroupWorkScope(Tracker& value, GroupKey key_, GroupPhase phase_) noexcept
  : tracker(value.beginDeferred(key_) ? &value : nullptr), key(key_), phase(phase_),
    start(tracker ? sample() : Stamp{}) {}
GroupWorkScope::~GroupWorkScope()
{
  if (!tracker) return;
  if (measure) tracker->measure(*measure, start, sample());
  else tracker->addDeferred(key, phase, start, sample());
}
void publish(const tiletrace::Context& context, const Profile& profile, Disposition disposition,
             uint64_t ownerReceived, uint64_t ownerCorrelation, uint64_t resultCorrelation) noexcept
{
  if (!profile.seed.generation) return;
  auto& store = timingStore();
  if (!store.enabled.load() || profile.seed.generation != store.generation.load()
      || profile.seed.session != tiletrace::session() || context.session != profile.seed.session
      || !tiletrace::enabled() || profile.seed.captureGeneration != tiletrace::captureGeneration())
  { ++store.stale; return; }
  std::unique_lock lock(store.mutex, std::try_to_lock);
  if (!lock) { ++store.lost; return; }
  if (!store.enabled.load() || profile.seed.generation != store.generation.load()
      || profile.seed.session != tiletrace::session()
      || profile.seed.captureGeneration != tiletrace::captureGeneration()) { ++store.stale; return; }
  const auto sequence = ++store.sequence;
  if (store.count == store.records.size()) ++store.overwritten;
  else ++store.count;
  store.records[(sequence - 1) % store.records.size()] =
    {context, profile, sequence, ownerReceived, ownerCorrelation, resultCorrelation, disposition};
  ++store.revision;
}
std::string snapshotJSON(uint64_t captureSession)
{
  auto& store = timingStore();
  const auto captureGeneration = tiletrace::captureGeneration();
  const auto requestedSelection = featureselection::policy();
  const auto requestedPaint = paintmemo::policy();
  const auto requestedColor = colormemo::policy();
  auto records = std::make_unique<std::array<TimingRecord, TimingCapacity>>();
  uint64_t generation, sequence, overwritten, lost, stale, revision;
  size_t count;
  bool recording;
  {
    std::unique_lock lock(store.mutex, std::try_to_lock);
    if (!lock) return "{\"version\":1,\"available\":false}";
    generation = store.generation.load(); recording = store.enabled.load();
    sequence = store.sequence; overwritten = store.overwritten; count = store.count;
    lost = store.lost.load(); stale = store.stale.load(); revision = store.revision.load();
    for (size_t i = 0; i < count; ++i) (*records)[i] = store.records[(sequence - count + i) % TimingCapacity];
  }
  const bool coherent = revision == store.revision.load() && generation == store.generation.load()
    && lost == store.lost.load() && stale == store.stale.load() && captureSession == tiletrace::session()
    && captureGeneration == tiletrace::captureGeneration()
    && requestedSelection.generation == featureselection::policy().generation
    && requestedPaint == paintmemo::policy() && requestedColor == colormemo::policy();
  std::ostringstream out;
  out << "{\"version\":1,\"available\":" << (coherent ? "true" : "false")
      << ",\"enabled\":" << (recording ? "true" : "false")
      << ",\"paintModeRequested\":" << unsigned(requestedPaint.mode)
      << ",\"paintGenerationRequested\":\"" << requestedPaint.generation << "\""
      << ",\"paintCacheLiveBytes\":\"" << paintmemo::liveBytes() << "\""
      << ",\"paintCachePeakBytes\":\"" << paintmemo::peakBytes() << "\""
      << ",\"paintCacheLimitBytes\":\"" << paintmemo::MemoryLimit << "\""
      << ",\"colorModeRequested\":" << unsigned(requestedColor.mode)
      << ",\"colorGenerationRequested\":\"" << requestedColor.generation << "\""
      << ",\"colorCacheLiveBytes\":\"" << colormemo::liveBytes() << "\""
      << ",\"colorCachePeakBytes\":\"" << colormemo::peakBytes() << "\""
      << ",\"colorCacheLimitBytes\":\"" << colormemo::MemoryLimit << "\""
      << ",\"candidateModeRequested\":" << unsigned(requestedSelection.mode)
      << ",\"crossingRankRequested\":" << (requestedSelection.crossingRank ? "true" : "false")
      << ",\"candidateGenerationRequested\":\"" << requestedSelection.generation
      << "\",\"generation\":\"" << generation << "\",\"captureGeneration\":\"" << captureGeneration
      << "\",\"capacity\":" << TimingCapacity
      << ",\"sequence\":\"" << sequence << "\",\"overwritten\":\"" << overwritten
      << "\",\"lost\":\"" << lost << "\",\"stale\":\"" << stale << "\",\"records\":[";
  bool first = true;
  for (size_t i = 0; i < count; ++i)
  {
    const auto& r = (*records)[i]; const auto& p = r.profile; const auto& c = r.context;
    if (c.session != captureSession) continue;
    if (!first) out << ',';
    first = false;
    out << "{\"sequence\":\"" << r.sequence << "\",\"observerGeneration\":\"" << p.seed.generation
        << "\",\"captureGeneration\":\"" << p.seed.captureGeneration
        << "\",\"session\":\"" << c.session << "\",\"map\":\"" << c.map << "\",\"source\":\"" << c.source
        << "\",\"publication\":\"" << c.publication << "\",\"consumer\":\"" << c.consumer
        << "\",\"inputId\":\"" << p.seed.inputId << "\",\"layoutId\":\""
        << (c.kind == tiletrace::Kind::Layout ? c.id : 0) << "\",\"disposition\":\"" << dispositionName(r.disposition)
        << "\",\"valid\":" << (p.valid ? "true" : "false")
        << ",\"dataCorrelation\":\"" << p.seed.correlation << "\",\"resultCorrelation\":\"" << r.resultCorrelation
        << "\",\"ownerCorrelation\":\"" << r.ownerCorrelation << "\",\"deliveredUs\":\"" << p.seed.delivered
        << "\",\"ownerQueuedUs\":\"" << p.seed.queued << "\",\"workerReceivedUs\":\"" << p.received
        << "\",\"resultPostedUs\":\"" << p.posted << "\",\"ownerReceivedUs\":\"" << r.ownerReceived
        << "\",\"ownerAcceptedUs\":\"" << (r.disposition == Disposition::Accepted ? c.time[tiletrace::Layout] : 0)
        << "\",\"terminalUs\":\"" << p.ended << "\",\"resultOrdinal\":\"" << p.resultOrdinal
        << "\",\"resultsBefore\":\"" << p.resultsBefore << "\",\"work\":{";
    constexpr const char* phases[] = {"parse", "finalize", "callback"};
    for (size_t j = 0; j < p.work.size(); ++j)
    {
      if (j) out << ',';
      out << '"' << phases[j] << "\":"; measureJSON(out, p.work[j]);
    }
    out << "},\"gaps\":{";
    constexpr const char* gaps[] = {"inputs", "coalescing", "dependencies", "idle"};
    for (size_t j = 0; j < p.gaps.size(); ++j)
    {
      const auto& gap = p.gaps[j];
      if (j) out << ',';
      out << '"' << gaps[j] << "\":{\"wallUs\":\"" << gap.wall << "\",\"intervals\":\"" << gap.intervals
          << "\",\"pendingIntervals\":\"" << gap.pendingIntervals << "\",\"stateMask\":" << gap.stateMask << '}';
    }
    const auto& paint = p.paint;
    out << "},\"paintMemo\":{\"version\":1,\"mode\":" << unsigned(paint.applied.mode)
        << ",\"generation\":\"" << paint.applied.generation;
    out << "\",\"scopes\":\"" << paint.scopes;
    out << "\",\"binders\":\"" << paint.binders;
    out << "\",\"eligible\":\"" << paint.eligible;
    out << "\",\"admitted\":\"" << paint.admitted;
    out << "\",\"calls\":\"" << paint.calls;
    out << "\",\"hits\":\"" << paint.hits;
    out << "\",\"misses\":\"" << paint.misses;
    out << "\",\"bypasses\":\"" << paint.bypasses;
    out << "\",\"endpointEvaluations\":\"" << paint.endpointEvaluations;
    out << "\",\"verifiedHits\":\"" << paint.verifiedHits;
    out << "\",\"mismatches\":\"" << paint.mismatches;
    out << "\",\"capacityFallbacks\":\"" << paint.capacityFallbacks;
    out << "\",\"budgetFallbacks\":\"" << paint.budgetFallbacks;
    out << "\",\"allocationFallbacks\":\"" << paint.allocationFallbacks;
    out << "\",\"allocatedBytes\":\"" << paint.allocatedBytes;
    out << "\"";
    const auto& color = p.color;
    out << "},\"colorMemo\":{\"version\":1,\"mode\":" << unsigned(color.applied.mode)
        << ",\"generation\":\"" << color.applied.generation;
    out << "\",\"scopes\":\"" << color.scopes;
    out << "\",\"binders\":\"" << color.binders;
    out << "\",\"eligible\":\"" << color.eligible;
    out << "\",\"admitted\":\"" << color.admitted;
    out << "\",\"calls\":\"" << color.calls;
    out << "\",\"hits\":\"" << color.hits;
    out << "\",\"misses\":\"" << color.misses;
    out << "\",\"bypasses\":\"" << color.bypasses;
    out << "\",\"evaluations\":\"" << color.evaluations;
    out << "\",\"verifiedHits\":\"" << color.verifiedHits;
    out << "\",\"mismatches\":\"" << color.mismatches;
    out << "\",\"capacityFallbacks\":\"" << color.capacityFallbacks;
    out << "\",\"budgetFallbacks\":\"" << color.budgetFallbacks;
    out << "\",\"allocationFallbacks\":\"" << color.allocationFallbacks;
    out << "\",\"allocatedBytes\":\"" << color.allocatedBytes;
    out << "\",\"countersEnabled\":" << (color.applied.mode != colormemo::Mode::Off ? "true" : "false");
    const auto& candidate = p.candidates;
    out << "},\"candidateSelection\":{\"version\":1,\"mode\":" << unsigned(candidate.applied.mode)
        << ",\"generation\":\"" << candidate.applied.generation << "\",\"parses\":\"" << candidate.parses
        << "\",\"builds\":\"" << candidate.builds << "\",\"eligibleGroups\":\"" << candidate.eligibleGroups
        << "\",\"indexedGroups\":\"" << candidate.indexedGroups << "\",\"fallbackGroups\":\"" << candidate.fallbackGroups
        << "\",\"verifiedGroups\":\"" << candidate.verifiedGroups
        << "\",\"verificationFailures\":\"" << candidate.verificationFailures
        << "\",\"limitFallbacks\":\"" << candidate.limitFallbacks
        << "\",\"buildUs\":\"" << candidate.buildUs << "\",\"buildCpuUs\":\"" << candidate.buildCpuUs
        << "\",\"queryUs\":\"" << candidate.queryUs << "\",\"queryCpuUs\":\"" << candidate.queryCpuUs
        << "\",\"verifyUs\":\"" << candidate.verifyUs << "\",\"verifyCpuUs\":\"" << candidate.verifyCpuUs
        << "\",\"postingCapacityBytes\":\"" << candidate.postingCapacityBytes
        << "\",\"scratchCapacityBytes\":\"" << candidate.scratchCapacityBytes
        << "\",\"cpuAvailable\":" << (candidate.cpuAvailable ? "true" : "false")
        << "},\"groupSplit\":{\"version\":1,\"inputFeatures\":\"" << p.groupTotals.inputFeatures
        << "\",\"examined\":\"" << p.groupTotals.examined << "\",\"matched\":\"" << p.groupTotals.matched
        << "\",\"countedGroups\":\"" << p.groupTotals.countedGroups
        << "\",\"uncountedGroups\":\"" << p.groupTotals.uncountedGroups
        << "\",\"deferredGroups\":\"" << p.groupTotals.deferredGroups
        << "\",\"rejectedDeferred\":\"" << p.groupTotals.rejectedDeferred << "\",\"work\":";
    groupWorkJSON(out, p.groupTotals.phases);
    out << "},\"groupsSeen\":\"" << p.groupsSeen << "\",\"topGroups\":[";
    for (size_t j = 0; j < p.groupCount; ++j)
    {
      const auto& group = p.groups[j];
      if (j) out << ',';
      out << "{\"name\":"; quotedName(out, group.name);
      out << ",\"nameTruncated\":" << (group.nameTruncated ? "true" : "false")
          << ",\"parseOrdinal\":\"" << group.parseOrdinal << "\",\"ordinal\":\"" << group.ordinal
          << "\",\"features\":\"" << group.features
          << "\",\"layoutRequired\":" << (group.layoutRequired ? "true" : "false") << ",\"work\":";
      measureJSON(out, group.work);
      out << ",\"split\":{\"countsAvailable\":" << (group.counts.available ? "true" : "false")
          << ",\"examined\":\"" << group.counts.examined << "\",\"matched\":\"" << group.counts.matched
          << "\",\"bucketDeferred\":" << (group.bucketDeferred ? "true" : "false") << ",\"work\":";
      groupWorkJSON(out, group.phases); out << "}}";
    }
    out << "]}";
  }
  out << "]}";
  return out.str();
}
} // namespace mln::layouttiming
