#include <mln/tile/geometry_tile_worker.hpp>
#include <mln/tile/geometry_tile_data.hpp>
#include <mln/tile/geometry_tile.hpp>
#include <mln/tile/tile_observer.hpp>
#include <mln/layermanager/layer_manager.hpp>
#include <mln/layout/layout.hpp>
#include <mln/layout/symbol_layout.hpp>
#include <mln/layout/pattern_layout.hpp>
#include <mln/renderer/bucket_parameters.hpp>
#include <mln/renderer/group_by_layout.hpp>
#include <mln/renderer/line_visibility.hpp>
#include <mln/style/filter.hpp>
#include <mln/style/layers/symbol_layer_impl.hpp>
#include <mln/renderer/layers/render_fill_layer.hpp>
#include <mln/renderer/layers/render_fill_extrusion_layer.hpp>
#include <mln/renderer/layers/render_line_layer.hpp>
#include <mln/renderer/layers/render_symbol_layer.hpp>
#include <mln/renderer/buckets/symbol_bucket.hpp>
#include <mln/util/error_sink.hpp>
#include <mln/util/instrumentation.hpp>
#include <mln/util/logging.hpp>
#include <mln/util/constants.hpp>
#include <mln/util/string.hpp>
#include <mln/util/exception.hpp>
#include <mln/util/stopwatch.hpp>
#include <mln/util/thread_pool.hpp>

#include <unordered_set>
#include <utility>

namespace mln {

using namespace style;

namespace {
class SelectionStatisticsScope
{
public:
  SelectionStatisticsScope(layouttiming::Tracker& tracker_, featureselection::Policy policy) : tracker(tracker_)
  {
    value.applied = policy;
    value.parses = 1;
  }
  ~SelectionStatisticsScope() { finish(); }
  void finish()
  {
    if (pending) tracker.addSelection(value);
    pending = false;
  }
  featureselection::Statistics value;
private:
  layouttiming::Tracker& tracker;
  bool pending = true;
};
class PaintStatisticsScope
{
public:
  PaintStatisticsScope(layouttiming::Tracker& tracker_, paintmemo::Policy policy)
    : value{policy}, scope(value), tracker(tracker_) { value.scopes = 1; }
  ~PaintStatisticsScope() { finish(); }
  void finish()
  {
    if (pending) tracker.addPaint(value);
    pending = false;
  }
private:
  paintmemo::Statistics value;
  paintmemo::Scope scope;
  layouttiming::Tracker& tracker;
  bool pending = true;
};
class ColorStatisticsScope
{
public:
  ColorStatisticsScope(layouttiming::Tracker& tracker_, colormemo::Policy policy)
    : value{policy}, scope(policy.generation && policy.mode != colormemo::Mode::Off ? &value : nullptr), tracker(tracker_) { value.scopes = 1; }
  ~ColorStatisticsScope() { finish(); }
  void finish()
  {
    if (pending) tracker.addColor(value);
    pending = false;
  }
private:
  colormemo::Statistics value;
  colormemo::Scope scope;
  layouttiming::Tracker& tracker;
  bool pending = true;
};
} // namespace

GeometryTileWorker::GeometryTileWorker(OptionalActorRef<GeometryTileWorker> self_,
                                       OptionalActorRef<GeometryTile> parent_,
                                       const TaggedScheduler& scheduler_,
                                       OverscaledTileID id_,
                                       std::string sourceID_,
                                       const std::atomic<bool>& obsolete_,
                                       const MapMode mode_,
                                       const float pixelRatio_,
                                       const float paintZoomBias_,
                                       const bool useLineWidthZoomCoveringStops_,
                                       const bool showCollisionBoxes_,
                                       gfx::DynamicTextureAtlasPtr dynamicTextureAtlas_,
                                       std::shared_ptr<FontFaces> fontFaces_,
                                       TileObserver* observer_)
    : self(std::move(self_)),
      parent(std::move(parent_)),
      scheduler(scheduler_),
      id(id_),
      sourceID(std::move(sourceID_)),
      obsolete(obsolete_),
      mode(mode_),
      pixelRatio(pixelRatio_),
      paintZoomBias(paintZoomBias_),
      useLineWidthZoomCoveringStops(useLineWidthZoomCoveringStops_),
      showCollisionBoxes(showCollisionBoxes_),
      dynamicTextureAtlas(dynamicTextureAtlas_),
      fontFaces(fontFaces_),
      observer(observer_) {}

GeometryTileWorker::~GeometryTileWorker() {
    MLN_TRACE_FUNC();

    retireTiming(layouttiming::Disposition::Destroyed);
    scheduler.runOnRenderThread([renderData_{std::move(renderData)}]() {});
}

GeometryTileWorker::TimingHandler::TimingHandler(GeometryTileWorker& value) noexcept
  : worker(value), active(value.layoutTiming.active())
{
  if (active) worker.layoutTiming.enter(tiletrace::now());
}

GeometryTileWorker::TimingHandler::~TimingHandler()
{
  if (!active || !worker.layoutTiming.active()) return;
  const bool pending = worker.hasPendingDependencies();
  const auto gap = !worker.data || !worker.layers ? layouttiming::Gap::Inputs
    : worker.state != Idle ? layouttiming::Gap::Coalescing
    : worker.hasPendingParseResult() && pending ? layouttiming::Gap::Dependencies : layouttiming::Gap::Idle;
  worker.layoutTiming.leave(tiletrace::now(), gap, static_cast<unsigned>(worker.state), pending);
  if (worker.layoutTiming.terminalReason() != layouttiming::Disposition::None)
    worker.retireTiming(worker.layoutTiming.terminalReason());
}

void GeometryTileWorker::retireTiming(layouttiming::Disposition reason) noexcept
{
  if (!layoutTiming.active()) return;
  const auto trace = data && *data ? (*data)->trace : tiletrace::Context{};
  layouttiming::publish(trace, layoutTiming.finish(tiletrace::now()), reason);
}

/*
   GeometryTileWorker is a state machine. This is its transition diagram.
   States are indicated by [state], lines are transitions triggered by
   messages, (parentheses) are actions taken on transition.

                         [Idle] <-------------------------.
                            |                             |
        set{Data,Layers}, symbolDependenciesChanged,      |
                    setShowCollisionBoxes                 |
                            |                             |
   (do parse and/or symbol layout; self-send "coalesced") |
                            v                             |
                      [Coalescing] --- coalesced ---------.
                         |   |
             .-----------.   .---------------------.
             |                                     |
   .--- set{Data,Layers}                setShowCollisionBoxes,
   |         |                         symbolDependenciesChanged --.
   |         |                                     |               |
   |         v                                     v               |
   .-- [NeedsParse] <-- set{Data,Layers} -- [NeedsSymbolLayout] ---.
             |                                     |
         coalesced                             coalesced
             |                                     |
             v                                     v
   (do parse or symbol layout; self-send "coalesced"; goto [coalescing])

   The idea is that in the [idle] state, parsing happens immediately in response
   to a "set" message, and symbol layout happens once all symbol dependencies
   are met. During this processing, multiple "set" messages might get queued in
   the mailbox. At the end of processing, we self-send "coalesced", read all the
   queued messages until we get to "coalesced", and then re-parse if there were
   one or more "set"s or return to the [idle] state if not.

   One important goal of the design is to prevent starvation. Under heavy load
   new requests for tiles should not prevent in progress request from
   completing. It is nevertheless possible to restart an in-progress request:

    - [Idle] setData -> parse()
        sends getGlyphs, hasPendingDependencies() is true
        enters [Coalescing], sends coalesced
    - [Coalescing] coalesced -> [Idle]
    - [Idle] setData -> new parse(), interrupts old parse()
        sends getGlyphs, hasPendingDependencies() is true
        enters [Coalescing], sends coalesced
    - [Coalescing] onGlyphsAvailable -> [NeedsSymbolLayout]
           hasPendingDependencies() may or may not be true
    - [NeedsSymbolLayout] coalesced -> finalizeLayout()
           Generates result depending on whether dependencies are met
           -> [Idle]

   In this situation, we are counting on the idea that even with rapid changes
   to the tile's data, the set of glyphs/images it requires will not keep
   growing without limit.

   Although parsing (which populates all non-symbol buckets and requests
   dependencies for symbol buckets) is internally separate from symbol layout,
   we only return results to the foreground when we have completed both steps.
   Because we _move_ the result buckets to the foreground, it is necessary to
   re-generate all buckets from scratch for `setShowCollisionBoxes`, even though
   it only affects symbol layers.

   The GL JS equivalent (in worker_tile.js and vector_tile_worker_source.js)
   is somewhat simpler because it relies on getGlyphs/getImages calls that
   transfer an entire set of glyphs/images on every tile load, while the native
   logic maintains a local state that can be incrementally updated. Because each
   tile load call becomes self-contained, the equivalent of the coalescing logic
   is handled by 'reloadTile' queueing a single extra 'reloadTile' callback to
   run after the next completed parse.
*/

void GeometryTileWorker::setData(std::unique_ptr<const GeometryTileData> data_,
                                 std::set<std::string> availableImages_,
                                 uint64_t correlationID_) {
    setDataTraced(std::move(data_), std::move(availableImages_), correlationID_, {});
}

void GeometryTileWorker::setDataTraced(std::unique_ptr<const GeometryTileData> data_,
                                      std::set<std::string> availableImages_,
                                      uint64_t correlationID_, layouttiming::Seed seed) {
    setDataSelected(std::move(data_), std::move(availableImages_), correlationID_, seed, {});
}

void GeometryTileWorker::setDataSelected(std::unique_ptr<const GeometryTileData> data_,
                                        std::set<std::string> availableImages_, uint64_t correlationID_,
                                        layouttiming::Seed seed, featureselection::Policy policy, paintmemo::Policy paintPolicy_,
                                        colormemo::Policy colorPolicy_) {
    const auto received = seed.generation ? tiletrace::now() : 0;
    retireTiming(layouttiming::Disposition::Replaced);
    layoutTiming.start(seed, received);
    selectionPolicy = policy;
    layoutTiming.selectionPolicy(policy);
    paintPolicy = paintPolicy_;
    layoutTiming.paintPolicy(paintPolicy);
    colorPolicy = colorPolicy_;
    layoutTiming.colorPolicy(colorPolicy);
    TimingHandler timingHandler(*this);
    MLN_TRACE_FUNC();

    try {
        data = std::move(data_);
        correlationID = correlationID_;
        availableImages = std::move(availableImages_);

        switch (state) {
            case Idle:
                parse();
                coalesce();
                break;

            case Coalescing:
            case NeedsParse:
            case NeedsSymbolLayout:
                state = NeedsParse;
                break;
        }
    } catch (...) {
        layoutTiming.terminate(layouttiming::Disposition::Error);
        parent.invoke(&GeometryTile::onError, std::current_exception(), correlationID);
    }
}

void GeometryTileWorker::setLayers(std::vector<Immutable<LayerProperties>> layers_,
                                   std::set<std::string> availableImages_,
                                   const float paintZoomBias_,
                                   const bool useLineWidthZoomCoveringStops_,
                                   uint64_t correlationID_) {
    TimingHandler timingHandler(*this);
    MLN_TRACE_FUNC();

    try {
        layers = std::move(layers_);
        correlationID = correlationID_;
        availableImages = std::move(availableImages_);
        paintZoomBias = paintZoomBias_;
        useLineWidthZoomCoveringStops = useLineWidthZoomCoveringStops_;

        switch (state) {
            case Idle:
                parse();
                coalesce();
                break;

            case Coalescing:
            case NeedsSymbolLayout:
                state = NeedsParse;
                break;

            case NeedsParse:
                break;
        }
    } catch (...) {
        layoutTiming.terminate(layouttiming::Disposition::Error);
        parent.invoke(&GeometryTile::onError, std::current_exception(), correlationID);
    }
}

void GeometryTileWorker::reset(uint64_t correlationID_) {
    retireTiming(layouttiming::Disposition::Reset);
    layers = std::nullopt;
    data = std::nullopt;
    correlationID = correlationID_;

    switch (state) {
        case Idle:
        case NeedsParse:
            break;
        case Coalescing:
        case NeedsSymbolLayout:
            state = NeedsParse;
            break;
    }
}

void GeometryTileWorker::setShowCollisionBoxes(bool showCollisionBoxes_, uint64_t correlationID_) {
    TimingHandler timingHandler(*this);
    MLN_TRACE_FUNC();

    try {
        showCollisionBoxes = showCollisionBoxes_;
        correlationID = correlationID_;

        switch (state) {
            case Idle:
                if (!hasPendingParseResult()) {
                    // Trigger parse if nothing is in flight, otherwise symbol
                    // layout will automatically pick up the change
                    parse();
                    coalesce();
                }
                break;

            case Coalescing:
                state = NeedsSymbolLayout;
                break;

            case NeedsSymbolLayout:
            case NeedsParse:
                break;
        }
    } catch (...) {
        layoutTiming.terminate(layouttiming::Disposition::Error);
        parent.invoke(&GeometryTile::onError, std::current_exception(), correlationID);
    }
}

void GeometryTileWorker::symbolDependenciesChanged() {
    MLN_TRACE_FUNC();

    try {
        switch (state) {
            case Idle:
                if (!layouts.empty()) {
                    // Layouts are created only by parsing and the parse result can only be
                    // cleared by performLayout, which also clears the layouts.
                    assert(hasPendingParseResult());
                    finalizeLayout();
                    coalesce();
                }
                break;

            case Coalescing:
                if (!layouts.empty()) {
                    state = NeedsSymbolLayout;
                }
                break;

            case NeedsSymbolLayout:
            case NeedsParse:
                break;
        }
    } catch (...) {
        layoutTiming.terminate(layouttiming::Disposition::Error);
        parent.invoke(&GeometryTile::onError, std::current_exception(), correlationID);
    }
}

void GeometryTileWorker::coalesced() {
    TimingHandler timingHandler(*this);
    MLN_TRACE_FUNC();

    try {
        switch (state) {
            case Idle:
                assert(false);
                break;

            case Coalescing:
                state = Idle;
                break;

            case NeedsParse:
                parse();
                coalesce();
                break;

            case NeedsSymbolLayout:
                // We may have entered NeedsSymbolLayout while coalescing
                // after a performLayout. In that case, we need to
                // start over with parsing in order to do another layout.
                hasPendingParseResult() ? finalizeLayout() : parse();
                coalesce();
                break;
        }
    } catch (...) {
        layoutTiming.terminate(layouttiming::Disposition::Error);
        parent.invoke(&GeometryTile::onError, std::current_exception(), correlationID);
    }
}

void GeometryTileWorker::coalesce() {
    MLN_TRACE_FUNC();

    state = Coalescing;
    self.invoke(&GeometryTileWorker::coalesced);
}

void GeometryTileWorker::onGlyphsAvailable(GlyphMap newGlyphMap, HBShapeResults results) {
    TimingHandler timingHandler(*this);
    onGlyphsAvailableImpl(std::move(newGlyphMap), std::move(results));
}

void GeometryTileWorker::onGlyphsAvailableImpl(GlyphMap newGlyphMap, HBShapeResults results) {
    layouttiming::WorkScope callbackWork(layoutTiming, layouttiming::Phase::Callback);
    MLN_TRACE_FUNC();

    for (auto& newFontGlyphs : newGlyphMap) {
        FontStackHash fontStack = newFontGlyphs.first;
        Glyphs& newGlyphs = newFontGlyphs.second;

        Glyphs& glyphs = glyphMap[fontStack];
        for (auto& pendingGlyphDependency : pendingGlyphDependencies.glyphs) {
            // Linear lookup here to handle reverse of FontStackHash -> FontStack,
            // since dependencies need the full font stack name to make a request
            // There should not be many fontstacks to look through
            if (FontStackHasher()(pendingGlyphDependency.first) == fontStack) {
                GlyphIDs& pendingGlyphIDs = pendingGlyphDependency.second;
                for (auto& newGlyph : newGlyphs) {
                    const GlyphID& glyphID = newGlyph.first;
                    std::optional<Immutable<Glyph>>& glyph = newGlyph.second;

                    if (pendingGlyphIDs.erase(glyphID)) {
                        if (!(glyphID.complex.code == 0 && glyphID.complex.type != GlyphIDType::FontPBF)) {
                            glyphs.emplace(glyphID, std::move(glyph));
                        }
                    }
                }
            }
        }
    }

    if (!results.empty()) {
        pendingGlyphDependencies.shapes.clear();

        for (auto& newFontGlyphs : newGlyphMap) {
            FontStackHash fontStack = newFontGlyphs.first;
            Glyphs& newGlyphs = newFontGlyphs.second;

            Glyphs& glyphs = glyphMap[fontStack];
            for (auto& newGlyph : newGlyphs) {
                const GlyphID& glyphID = newGlyph.first;
                std::optional<Immutable<Glyph>>& glyph = newGlyph.second;

                if (!(glyphID.complex.code == 0 && glyphID.complex.type != GlyphIDType::FontPBF))
                    glyphs.emplace(glyphID, std::move(glyph));
            }
        }

        for (auto& layout : layouts) {
            if (layout && layout->needFinalizeSymbols()) {
                layouttiming::GroupWorkScope timing(layoutTiming, layout->timingKey,
                                                    layouttiming::GroupPhase::DeferredCallback);
                layout->finalizeSymbols(results);
            }
        }
    }

    callbackWork.finish();
    symbolDependenciesChanged();
}

void GeometryTileWorker::onImagesAvailable(ImageMap newIconMap,
                                           ImageMap newPatternMap,
                                           ImageVersionMap newVersionMap,
                                           uint64_t imageCorrelationID_) {
    TimingHandler timingHandler(*this);
    onImagesAvailableImpl(std::move(newIconMap), std::move(newPatternMap), std::move(newVersionMap), imageCorrelationID_);
}

void GeometryTileWorker::onImagesAvailableImpl(ImageMap newIconMap, ImageMap newPatternMap,
                                              ImageVersionMap newVersionMap, uint64_t imageCorrelationID_) {
    layouttiming::WorkScope callbackWork(layoutTiming, layouttiming::Phase::Callback);
    MLN_TRACE_FUNC();

    if (imageCorrelationID != imageCorrelationID_) {
        return; // Ignore outdated image request replies.
    }
    iconMap = std::move(newIconMap);
    patternMap = std::move(newPatternMap);
    versionMap = std::move(newVersionMap);
    pendingImageDependencies.clear();
    callbackWork.finish();
    symbolDependenciesChanged();
}

void GeometryTileWorker::requestNewGlyphs(const GlyphDependencies& glyphDependencies) {
    MLN_TRACE_FUNC();

    for (auto& fontDependencies : glyphDependencies.glyphs) {
        auto fontGlyphs = glyphMap.find(FontStackHasher()(fontDependencies.first));
        for (auto glyphID : fontDependencies.second) {
            if (fontGlyphs == glyphMap.end() || !fontGlyphs->second.contains(glyphID)) {
                pendingGlyphDependencies.glyphs[fontDependencies.first].insert(glyphID);
            }
        }
    }
    for (auto& fontDependencies : glyphDependencies.shapes) {
        auto& fontStack = fontDependencies.first;
        for (const auto& typeDependencies : fontDependencies.second) {
            auto& type = typeDependencies.first;
            auto& strs = typeDependencies.second;
            for (auto& str : strs) {
                pendingGlyphDependencies.shapes[fontStack][type].insert(str);
            }
        }
    }
    if (!pendingGlyphDependencies.glyphs.empty()) {
        parent.invoke(&GeometryTile::getGlyphs, pendingGlyphDependencies);
    }
}

void GeometryTileWorker::requestNewImages(const ImageDependencies& imageDependencies) {
    MLN_TRACE_FUNC();

    pendingImageDependencies = imageDependencies;

    if (!pendingImageDependencies.empty()) {
        parent.invoke(&GeometryTile::getImages, std::make_pair(pendingImageDependencies, ++imageCorrelationID));
    }
}

void GeometryTileWorker::setObserver(TileObserver* observer_) {
    observer = observer_;
}

void GeometryTileWorker::parse() {
    MLN_TRACE_FUNC();

    if (!data || !layers) {
        return;
    }

    layouttiming::WorkScope parseWork(layoutTiming, layouttiming::Phase::Parse);
    SelectionStatisticsScope candidateStatistics(layoutTiming, selectionPolicy);
    PaintStatisticsScope paintStatistics(layoutTiming, paintPolicy);
    ColorStatisticsScope colorStatistics(layoutTiming, colorPolicy);

    // The layouts created below check the symbols they build; report through the tile's observer,
    // called on this worker thread.
    const ErrorScope errorScope{observer};

    MBGL_TIMING_START(watch)

    std::unordered_map<std::string, std::unique_ptr<SymbolLayout>> symbolLayoutMap;

    renderData.clear();
    layouts.clear();

    featureIndex = std::make_unique<FeatureIndex>(*data ? (*data)->clone() : nullptr);

    // Avoid small reallocations for populated cells.
    // If we had a total feature count, this could be based on that and the cell count.
    constexpr auto estimatedElementsPerCell = 8;
    featureIndex->reserve(estimatedElementsPerCell);

    GlyphDependencies glyphDependencies;
    ImageDependencies imageDependencies;

    // Create render layers and group by layout
    GroupMap groupMap = groupLayers(*layers);
    if (*data && (*data)->lineVisibility)
    {
        const auto& lines = *(*data)->lineVisibility;
        if (lines.canShareLines(sourceID))
            shareLineGeometry(groupMap, lines.sharedLines[0], lines.sharedLines[1]);
    }
    std::unique_ptr<FeatureSelection> selection;
    if (*data && selectionPolicy.mode != featureselection::Mode::FullScan)
    {
        try
        {
            std::vector<const Filter*> filters;
            filters.reserve(groupMap.size());
            for (const auto& entry : groupMap) filters.push_back(&entry.second.front()->baseImpl->filter);
            selection = (*data)->createFeatureSelection(filters, candidateStatistics.value, layoutTiming.active());
        }
        catch (const std::bad_alloc&) { ++candidateStatistics.value.limitFallbacks; }
    }

    for (auto& pair : groupMap) {
        const auto& group = pair.second;
        if (obsolete) {
            layoutTiming.terminate(layouttiming::Disposition::Obsolete);
            return;
        }

        if (!*data) {
            continue; // Tile has no data.
        }

        const style::Layer::Impl& leaderImpl = *(group.at(0)->baseImpl);
        BucketParameters parameters{
            .tileID = id,
            .mode = mode,
            .pixelRatio = pixelRatio,
            .layerType = leaderImpl.getTypeInfo(),
            .paintZoomBias = paintZoomBias,
            .useLineWidthZoomCoveringStops = useLineWidthZoomCoveringStops,
            .lineVisibility = (*data)->lineVisibility};

        auto geometryLayer = (*data)->getLayer(leaderImpl.sourceLayer);
        if (!geometryLayer) {
            continue;
        }

        std::optional<layouttiming::GroupScope> groupTiming;
        if (layoutTiming.active())
          groupTiming.emplace(layoutTiming, leaderImpl.id, geometryLayer->featureCount(),
                              leaderImpl.getTypeInfo()->layout == LayerTypeInfo::Layout::Required);

        std::vector<std::string> layerIDs;
        layerIDs.reserve(group.size());
        for (const auto& layer : group) {
            layerIDs.push_back(layer->baseImpl->id);
        }

        featureIndex->setBucketLayerIDs(leaderImpl.id, layerIDs);

        // Symbol layers and layers that support pattern properties have an
        // extra step at layout time to figure out what images/glyphs are needed
        // to render the layer. They use the intermediate Layout data structure
        // to accomplish this, and either immediately create a bucket if no
        // images/glyphs are used, or the Layout is stored until the
        // images/glyphs are available to add the features to the buckets.
        if (leaderImpl.getTypeInfo()->layout == LayerTypeInfo::Layout::Required) {
            std::unique_ptr<Layout> layout;
            {
                layouttiming::GroupWorkScope selectionWork(layoutTiming, groupTiming
                  ? groupTiming->phase(layouttiming::GroupPhase::Selection) : nullptr);
                layout = LayerManager::get()->createLayout({.bucketParameters = parameters,
                                                                                .fontFaces = fontFaces,
                                                                                .glyphDependencies = glyphDependencies,
                                                                                .imageDependencies = imageDependencies,
                                                                                .availableImages = availableImages,
                                                                                .timingCounts = groupTiming ? groupTiming->counts() : nullptr,
                                                                                .featureSelection = selection.get(),
                                                                                .selectionStatistics = &candidateStatistics.value},
                                                                               std::move(geometryLayer),
                                                                               group);
            }
            if (layout->hasDependencies()) {
                if (groupTiming) {
                    groupTiming->deferBucket();
                    layout->timingKey = groupTiming->key();
                }
                layouts.push_back(std::move(layout));
            } else {
                layouttiming::GroupWorkScope bucket(layoutTiming, groupTiming
                  ? groupTiming->phase(layouttiming::GroupPhase::Bucket) : nullptr);
                layout->createBucket({}, featureIndex, renderData, firstLoad, showCollisionBoxes, id.canonical);
            }
        } else {
            layouttiming::GroupWorkScope interleaved(layoutTiming, groupTiming
              ? groupTiming->phase(layouttiming::GroupPhase::Interleaved) : nullptr);
            const Filter& filter = leaderImpl.filter;
            const std::string& sourceLayerID = leaderImpl.sourceLayer;
            std::shared_ptr<Bucket> bucket = LayerManager::get()->createBucket(parameters, group);

            uint64_t matchedFeatures = 0;
            const auto candidates = selectFeatureCandidates(selection.get(), geometryLayer->featureCount(), filter,
              expression::EvaluationContext(static_cast<float>(id.overscaledZ)).withCanonicalTileID(&id.canonical),
              &candidateStatistics.value);
            std::size_t examined = 0;
            for (; !obsolete && examined < candidates.size(); ++examined) {
                const auto i = candidates[examined];
                std::unique_ptr<GeometryTileFeature> feature = geometryLayer->getFeature(i);

                if (!filter(expression::EvaluationContext(static_cast<float>(this->id.overscaledZ), feature.get())
                                .withCanonicalTileID(&id.canonical)))
                    continue;

                if (groupTiming) ++matchedFeatures;
                const GeometryCollection& geometries = feature->getGeometries();
                bucket->addFeature(*feature, geometries, {}, PatternLayerMap(), i, id.canonical);
                featureIndex->insert(geometries, i, sourceLayerID, leaderImpl.id);
            }
            if (groupTiming) *groupTiming->counts() = {examined, matchedFeatures, !obsolete};

            if (!bucket->hasData()) {
                continue;
            }

            for (const auto& layer : group) {
                renderData.emplace(layer->baseImpl->id, LayerRenderData{.bucket = bucket, .layerProperties = layer});
            }
        }
    }

    requestNewGlyphs(glyphDependencies);
    requestNewImages(imageDependencies);

    MBGL_TIMING_FINISH(watch,
                       " Action: " << "Parsing,"
                                   << " SourceID: " << sourceID.c_str()
                                   << " Canonical: " << static_cast<int>(id.canonical.z) << "/" << id.canonical.x << "/"
                                   << id.canonical.y << " Time");
    selection.reset();
    candidateStatistics.finish();
    paintStatistics.finish();
    colorStatistics.finish();
    parseWork.finish();
    finalizeLayout();
}

bool GeometryTileWorker::hasPendingDependencies() const {
    for (auto& glyphDependency : pendingGlyphDependencies.glyphs) {
        if (!glyphDependency.second.empty()) {
            return true;
        }
    }
    return !pendingImageDependencies.empty();
}

bool GeometryTileWorker::hasPendingParseResult() const {
    return bool(featureIndex);
}

void GeometryTileWorker::finalizeLayout() {
    MLN_TRACE_FUNC();

    if (!data || !layers || !hasPendingParseResult() || hasPendingDependencies()) {
        return;
    }

    layouttiming::WorkScope finalizeWork(layoutTiming, layouttiming::Phase::Finalize);
    PaintStatisticsScope paintStatistics(layoutTiming, paintPolicy);
    ColorStatisticsScope colorStatistics(layoutTiming, colorPolicy);

    // The layouts check the symbols they build below; report through the tile's observer,
    // called on this worker thread.
    const ErrorScope errorScope{observer};

    MBGL_TIMING_START(watch);
    gfx::ImageAtlas imageAtlas;
    gfx::GlyphAtlas glyphAtlas;
    if (dynamicTextureAtlas) {
        imageAtlas = dynamicTextureAtlas->uploadIconsAndPatterns(iconMap, patternMap, versionMap);
    }
    if (!layouts.empty()) {
        if (dynamicTextureAtlas) {
            glyphAtlas = dynamicTextureAtlas->uploadGlyphs(glyphMap);
        }

        for (auto& layout : layouts) {
            if (obsolete) {
                layoutTiming.terminate(layouttiming::Disposition::Obsolete);
                dynamicTextureAtlas->removeTextures(glyphAtlas.textureHandles, glyphAtlas.dynamicTexture);
                dynamicTextureAtlas->removeTextures(imageAtlas.textureHandles, imageAtlas.dynamicTexture);
                return;
            }

            {
                layouttiming::GroupWorkScope preparation(layoutTiming, layout->timingKey,
                                                        layouttiming::GroupPhase::DeferredPreparation);
                layout->prepareSymbols(glyphMap, glyphAtlas.glyphPositions, iconMap, imageAtlas.iconPositions);
            }

            if (!layout->hasSymbolInstances()) {
                continue;
            }

            // layout adds the bucket to buckets
            layouttiming::GroupWorkScope bucket(layoutTiming, layout->timingKey,
                                               layouttiming::GroupPhase::DeferredBucket);
            layout->createBucket(
                imageAtlas.patternPositions, featureIndex, renderData, firstLoad, showCollisionBoxes, id.canonical);
        }
    }

    layouts.clear();

    firstLoad = false;

    MBGL_TIMING_FINISH(watch,
                       " Action: " << "SymbolLayout,"
                                   << " SourceID: " << sourceID.c_str()
                                   << " Canonical: " << static_cast<int>(id.canonical.z) << "/" << id.canonical.x << "/"
                                   << id.canonical.y << " Time");

    auto result = std::make_shared<GeometryTile::LayoutResult>(std::move(renderData),
                                                               std::move(featureIndex),
                                                               std::move(glyphAtlas),
                                                               std::move(imageAtlas),
                                                               dynamicTextureAtlas);
    if (data && *data && (*data)->trace.id) {
        result->trace = (*data)->trace;
        result->trace.id = tiletrace::nextID();
        result->trace.kind = tiletrace::Kind::Layout;
        result->trace.generation = result->trace.id;
    }
    paintStatistics.finish();
    colorStatistics.finish();
    finalizeWork.finish();
    result->optimizations = {selectionPolicy, paintPolicy, colorPolicy};
    if (layoutTiming.active()) result->timing = layoutTiming.result(tiletrace::now());
    parent.invoke(&GeometryTile::onLayout, std::move(result), correlationID);
}

} // namespace mln
