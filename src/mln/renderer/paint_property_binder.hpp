#pragma once

#include <mln/renderer/paint_property_memo.hpp>
#include <mln/renderer/color_property_memo.hpp>

#include <mln/gfx/attribute.hpp>
#include <mln/gfx/context.hpp>
#include <mln/gfx/uniform.hpp>
#include <mln/gfx/upload_pass.hpp>
#include <mln/layout/pattern_layout.hpp>
#include <mln/shaders/attributes.hpp>
#include <mln/renderer/cross_faded_property_evaluator.hpp>
#include <mln/renderer/paint_property_statistics.hpp>
#include <mln/renderer/possibly_evaluated_property_value.hpp>
#include <mln/renderer/source_state.hpp>
#include <mln/style/expression/is_constant.hpp>
#include <mln/tile/tile_id.hpp>
#include <mln/util/indexed_tuple.hpp>
#include <mln/util/literal.hpp>
#include <mln/util/type_list.hpp>
#include <mln/util/variant.hpp>
#include <mln/util/vectors.hpp>

#include <cstring>
#include <string_view>
#include <type_traits>
#include <unordered_set>

namespace mln {

namespace style {
struct LineWidth;
struct LineRoadFillWidth;
struct LineFloorWidth;
struct LineColor;
} // namespace style

// Maps vertex range to feature index
struct FeatureVertexRange {
    std::size_t featureIndex;
    std::size_t start;
    std::size_t end;
};

using FeatureVertexRangeMap = std::map<std::string, std::vector<FeatureVertexRange>>;

class FeaturePaintRanges {
public:
    void add(std::string id,
             FeatureVertexRange range,
             const CanonicalTileID& canonical_,
             const style::expression::Value& formattedSection) {
        canonical = canonical_;
        using Section = std::unordered_map<std::string, style::expression::Value>;
        if (formattedSection.is<Section>() && !formattedSection.get<Section>().empty()) {
            if (!formattedSections) formattedSections = std::make_unique<FormattedSections>();
            formattedSections->emplace(range.start, formattedSection);
        }
        ranges[std::move(id)].push_back(range);
    }

    style::expression::EvaluationContext context(const GeometryTileFeature& feature,
                                                 const FeatureState& state,
                                                 std::size_t start) const {
        auto result = style::expression::EvaluationContext(&feature).withFeatureState(&state).withCanonicalTileID(&canonical);
        if (formattedSections) {
            const auto section = formattedSections->find(start);
            if (section != formattedSections->end()) result.withFormattedSection(&section->second);
        }
        return result;
    }

    template <class Apply>
    void update(const FeatureStates& states, FeatureStateUpdate update, const Apply& apply) {
        if (ranges.empty()) return;

        if (update == FeatureStateUpdate::Snapshot && applied) {
            std::erase_if(*applied, [&](const auto* entry) {
                if (states.contains(entry->first)) return false;
                apply(entry->second, FeatureState{});
                return true;
            });
        }
        const auto applyState = [&](const FeatureVertexRangeMap::value_type& entry, const FeatureState& state) {
            apply(entry.second, state);
            if (!state.empty()) {
                if (!applied) applied = std::make_unique<Applied>();
                applied->insert(&entry);
            } else if (applied) {
                applied->erase(&entry);
            }
        };
        if (ranges.size() < states.size()) {
            for (const auto& entry : ranges) {
                const auto state = states.find(entry.first);
                if (state != states.end()) applyState(entry, state->second);
            }
        } else {
            for (const auto& [id, state] : states) {
                const auto entry = ranges.find(id);
                if (entry != ranges.end()) applyState(*entry, state);
            }
        }
        if (applied && applied->empty()) applied.reset();
    }

private:
    using Applied = std::unordered_set<const FeatureVertexRangeMap::value_type*>;
    using FormattedSections = std::unordered_map<std::size_t, style::expression::Value>;
    CanonicalTileID canonical{0, 0, 0};
    FeatureVertexRangeMap ranges;
    std::unique_ptr<FormattedSections> formattedSections;
    // Only remember matching IDs. The map owns entries for the life of the binder.
    std::unique_ptr<Applied> applied;
};

inline bool dependsOnFeatureState(const style::PropertyExpressionBase& expression) {
    constexpr std::array<std::string_view, 1> operations{"feature-state"};
    return !style::expression::isGlobalPropertyConstant(expression.getExpression(), operations);
}

struct InterleavedVertexBuffer {
    std::size_t stride = 0;
    std::size_t vertexCount = 0;

    gfx::VertexVectorPtr<uint8_t> sharedVertexVector = std::make_shared<gfx::VertexVector<uint8_t>>();

    template <typename T>
    void set(std::size_t index, std::size_t offset, const T& value) {
        assert(stride * index + offset + sizeof(T) <= sharedVertexVector->bytes());
        const void* data = reinterpret_cast<const void*>(sharedVertexVector->data() + stride * index + offset);
        memcpy(const_cast<void*>(data), &value, sizeof(value));
    }

    template <typename T>
    const T& get(std::size_t index, std::size_t offset) {
        assert(stride * index + offset + sizeof(T) <= sharedVertexVector->bytes());
        return *reinterpret_cast<const T*>(sharedVertexVector->data() + stride * index + offset);
    }

    template <typename T>
    bool matches(std::size_t index, std::size_t offset, const T& value) {
        const auto& current = get<T>(index, offset).a1;
        return std::memcmp(current.data(), value.a1.data(), current.size() * sizeof(current[0])) == 0;
    }

    template <typename T>
    size_t extendVertexFormat() {
        constexpr auto alignment = alignof(T);

        size_t offset = stride & (alignment - 1);
        if (offset != 0) {
            offset = alignment - offset;
        }

        size_t vertexOffset = stride + offset;
        stride += sizeof(T) + offset;

        return vertexOffset;
    }
};

/*
   ZoomInterpolatedAttribute<Attr> is a 'compound' attribute, representing two
   values of the the base attribute Attr.  These two values are provided to the
   shader to allow interpolation between zoom levels, without the need to
   repopulate vertex buffers each frame as the map is being zoomed.
*/
template <class AttributeType>
using ZoomInterpolatedAttributeType =
    gfx::AttributeType<typename AttributeType::ElementType, AttributeType::Dimensions * 2>;

template <class A>
using ZoomInterpolatedVertexType = typename gfx::detail::VertexType<ZoomInterpolatedAttributeType<A>>;

inline std::array<float, 1> attributeValue(float v) {
    return {{v}};
}

/*
 * Pack a pair of values, interpreted as uint8's, into a single float.
 * Used to conserve vertex attributes. Values are unpacked in the vertex
 * shader using the `unpack_float()` function, defined in _prelude.vertex.glsl.
 */
template <typename T>
inline uint16_t packUint8Pair(T a, T b) {
    return static_cast<uint16_t>(a) * 256 + static_cast<uint16_t>(b);
}

/*
    Encode a four-component color value into a pair of floats.  Since csscolorparser
    uses 8-bit precision for each color component, for each float we use the upper 8
    bits for one component (e.g. (color.r * 255) * 256), and the lower 8 for another.

    Also note that colors come in as floats 0..1, so we scale by 255.
*/
inline std::array<float, 2> attributeValue(const Color& color) {
    return {{static_cast<float>(packUint8Pair(255 * color.r, 255 * color.g)),
             static_cast<float>(packUint8Pair(255 * color.b, 255 * color.a))}};
}

template <size_t N>
std::array<float, N * 2> zoomInterpolatedAttributeValue(const std::array<float, N>& min,
                                                        const std::array<float, N>& max) {
    std::array<float, N * 2> result;
    for (size_t i = 0; i < N; i++) {
        result[i] = min[i];
        result[i + N] = max[i];
    }
    return result;
}

/*
   PaintPropertyBinder is an abstract class serving as the interface definition
   for the strategy used for constructing, uploading, and binding paint property
   data as GLSL attributes.

   It has three concrete subclasses, one for each of the three strategies we
   use:

   * For _constant_ properties -- those whose value is a constant, or the
   constant result of evaluating a camera function at a particular camera
   position -- we don't need a vertex buffer, and instead use a uniform.
   * For source functions, we use a vertex buffer with a single attribute value,
     the evaluated result of the source function for the given feature.
   * For composite functions, we use a vertex buffer with two attributes: min
   and max values covering the range of zooms at which we expect the tile to be
     displayed. These values are calculated by evaluating the composite function
   for the given feature at strategically chosen zoom levels. In addition to
   this attribute data, we also use a uniform value which the shader uses to
   interpolate between the min and max value at the final displayed zoom level.
   The use of a uniform allows us to cheaply update the value on every frame.

   Note that the shader source varies depending on whether we're using a uniform
   or attribute. Like GL JS, we dynamically compile shaders at runtime to
   accommodate this.
*/

template <class T, class UniformValueType, class PossiblyEvaluatedType, class... As>
class PaintPropertyBinder {
public:
    virtual ~PaintPropertyBinder() = default;

    virtual void populateVertexVector(const GeometryTileFeature& feature,
                                      std::size_t length,
                                      std::size_t index,
                                      const ImagePositions&,
                                      const std::optional<PatternDependency>&,
                                      const CanonicalTileID& canonical,
                                      const style::expression::Value&) = 0;

    virtual void updateVertexVectors(
        const FeatureStates&, const GeometryTileLayer&, const ImagePositions&, FeatureStateUpdate, gfx::VertexUpdateRange&) {}

    virtual bool updateVertexVector(std::size_t, std::size_t, const GeometryTileFeature&, const FeatureState&) = 0;

    virtual void setPatternParameters(const std::optional<ImagePosition>&,
                                      const std::optional<ImagePosition>&,
                                      const CrossfadeParameters&) = 0;
    virtual std::tuple<ExpandToType<As, float>...> interpolationFactor(float currentZoom) const = 0;
    virtual std::tuple<ExpandToType<As, UniformValueType>...> uniformValue(
        const PossiblyEvaluatedType& currentValue) const = 0;

    /// Indicates that the vertex data is duplicated for interpolation
    virtual bool isInterpolated() const { return false; }

    virtual std::tuple<ZoomInterpolatedVertexType<As>...> getVertexValue(std::size_t index) const = 0;

    virtual std::size_t getVertexCount() const {
        return interleavedVertexBuffer ? interleavedVertexBuffer->vertexCount : 0;
    }
    virtual void setInterleavedBuffer(InterleavedVertexBuffer&) {}

    template <typename VertexFormat>
    void setInterleavedBuffer(InterleavedVertexBuffer& buffer) {
        interleavedVertexBuffer = &buffer;

        auto newVertexOffset = interleavedVertexBuffer->extendVertexFormat<VertexFormat>();
        if (vertexOffset == std::numeric_limits<size_t>::max()) {
            vertexOffset = newVertexOffset;
        }
    }

    static std::unique_ptr<PaintPropertyBinder> create(const PossiblyEvaluatedType& value,
                                                       float zoom,
                                                       T defaultValue,
                                                       bool useLineWidthZoomCoveringStops = false,
                                                       bool memoizeWidth = false,
                                                       bool memoizeColor = false);

    PaintPropertyStatistics<T> statistics;
    InterleavedVertexBuffer* interleavedVertexBuffer = nullptr;
    std::size_t vertexOffset = std::numeric_limits<size_t>::max();
};

namespace detail {
const gfx::VertexVectorBasePtr noVector;
}

template <class T, class A>
class ConstantPaintPropertyBinder : public PaintPropertyBinder<T, T, PossiblyEvaluatedPropertyValue<T>, A> {
public:
    ConstantPaintPropertyBinder(T constant_)
        : constant(std::move(constant_)) {}

    void populateVertexVector(const GeometryTileFeature&,
                              std::size_t,
                              std::size_t,
                              const ImagePositions&,
                              const std::optional<PatternDependency>&,
                              const CanonicalTileID&,
                              const style::expression::Value&) override {}
    bool updateVertexVector(std::size_t, std::size_t, const GeometryTileFeature&, const FeatureState&) override {
        return false;
    }

    void setPatternParameters(const std::optional<ImagePosition>&,
                              const std::optional<ImagePosition>&,
                              const CrossfadeParameters&) override {}

    std::tuple<float> interpolationFactor(float) const override { return std::tuple<float>{0.0f}; }

    std::tuple<T> uniformValue(const PossiblyEvaluatedPropertyValue<T>& currentValue) const override {
        return std::tuple<T>{currentValue.constantOr(constant)};
    }

    using BaseAttributeType = A;
    using BaseVertex = gfx::VertexType<BaseAttributeType>;

    std::tuple<ZoomInterpolatedVertexType<A>> getVertexValue(std::size_t) const override {
        return {ZoomInterpolatedVertexType<A>{0}};
    }

private:
    T constant;
    mutable BaseVertex convertedValue;
};

template <class T, class... As>
class ConstantCrossFadedPaintPropertyBinder final
    : public PaintPropertyBinder<T, std::array<uint16_t, 4>, PossiblyEvaluatedPropertyValue<Faded<T>>, As...> {
public:
    ConstantCrossFadedPaintPropertyBinder(Faded<T> constant_)
        : constant(std::move(constant_)),
          constantPatternPositions({}) {}

    void populateVertexVector(const GeometryTileFeature&,
                              std::size_t,
                              std::size_t,
                              const ImagePositions&,
                              const std::optional<PatternDependency>&,
                              const CanonicalTileID&,
                              const style::expression::Value&) override {}
    bool updateVertexVector(std::size_t, std::size_t, const GeometryTileFeature&, const FeatureState&) override {
        return false;
    }

    void setPatternParameters(const std::optional<ImagePosition>& posA,
                              const std::optional<ImagePosition>& posB,
                              const CrossfadeParameters&) override {
        if (!posA || !posB) {
            return;
        } else {
            constantPatternPositions = std::tuple<std::array<uint16_t, 4>, std::array<uint16_t, 4>>{posB->tlbr(),
                                                                                                    posA->tlbr()};
        }
    }

    std::tuple<float, float> interpolationFactor(float) const override { return std::tuple<float, float>{0.0f, 0.0f}; }

    std::tuple<std::array<uint16_t, 4>, std::array<uint16_t, 4>> uniformValue(
        const PossiblyEvaluatedPropertyValue<Faded<T>>&) const override {
        return constantPatternPositions;
    }

    std::tuple<ZoomInterpolatedVertexType<As>...> getVertexValue(std::size_t) const override {
        return {ZoomInterpolatedVertexType<As>{0}...};
    }

private:
    Faded<T> constant;
    std::tuple<std::array<uint16_t, 4>, std::array<uint16_t, 4>> constantPatternPositions;
};

namespace detail {
template <class T> struct SourceColorMemo {};
template <> struct SourceColorMemo<Color>
{
  bool trackColor = false;
  std::unique_ptr<colormemo::Cache> colorMemo;
};
} // namespace detail

template <class T, class A>
class SourceFunctionPaintPropertyBinder final : public PaintPropertyBinder<T, T, PossiblyEvaluatedPropertyValue<T>, A>,
                                               private detail::SourceColorMemo<T> {
public:
    using BaseAttributeType = A;
    using BaseVertex = gfx::VertexType<BaseAttributeType>;

    SourceFunctionPaintPropertyBinder(style::PropertyExpression<T> expression_, T defaultValue_, bool memoizeColor = false)
        : expression(std::move(expression_)),
          defaultValue(std::move(defaultValue_)),
          usesFeatureState(dependsOnFeatureState(expression)) {
        if constexpr (std::is_same_v<T, Color>) {
            this->trackColor = memoizeColor && colormemo::current();
            if (this->trackColor) this->colorMemo = colormemo::Cache::create(expression, defaultValue);
        }
    }
    ~SourceFunctionPaintPropertyBinder() override {}

    void setPatternParameters(const std::optional<ImagePosition>&,
                              const std::optional<ImagePosition>&,
                              const CrossfadeParameters&) override {}
    void populateVertexVector(const GeometryTileFeature& feature,
                              std::size_t length,
                              std::size_t index,
                              const ImagePositions&,
                              const std::optional<PatternDependency>&,
                              const CanonicalTileID& canonical,
                              const style::expression::Value& formattedSection) override {
        using style::expression::EvaluationContext;
        auto evaluated = [&] {
            if constexpr (std::is_same_v<T, Color>) {
                if (this->trackColor) {
                    return this->colorMemo ? this->colorMemo->evaluate(feature, canonical, formattedSection)
                        : colormemo::evaluateUncached(expression, defaultValue, feature, canonical, formattedSection);
                }
            }
            return expression.evaluate(
                EvaluationContext(&feature).withFormattedSection(&formattedSection).withCanonicalTileID(&canonical),
                defaultValue);
        }();
        this->statistics.add(evaluated);
        auto value = attributeValue(evaluated);

        const std::size_t elements = this->getVertexCount();

        for (std::size_t i = elements; i < length; ++i) {
            this->interleavedVertexBuffer->set(i, this->vertexOffset, BaseVertex{value});
        }
        if (usesFeatureState && elements < length) {
            if (auto idStr = featureIDtoString(feature.getID())) {
                featureMap.add(std::move(*idStr), {index, elements, length}, canonical, formattedSection);
            }
        }
    }

    void updateVertexVectors(const FeatureStates& states,
                             const GeometryTileLayer& layer,
                             const ImagePositions&,
                             FeatureStateUpdate update,
                             gfx::VertexUpdateRange& modified) override {
        featureMap.update(states, update, [&](const auto& positions, const FeatureState& state) {
            for (const auto& pos : positions) {
                std::unique_ptr<GeometryTileFeature> feature = layer.getFeature(pos.featureIndex);
                if (feature && updateVertexVector(pos.start, pos.end, featureMap.context(*feature, state, pos.start))) {
                    modified.include(pos.start, pos.end);
                }
            }
        });
    }

    bool updateVertexVector(std::size_t start,
                            std::size_t end,
                            const GeometryTileFeature& feature,
                            const FeatureState& state) override {
        return updateVertexVector(start, end, style::expression::EvaluationContext(&feature).withFeatureState(&state));
    }

private:
    bool updateVertexVector(std::size_t start,
                            std::size_t end,
                            const style::expression::EvaluationContext& context) {
        const auto evaluated = expression.evaluate(context, defaultValue);
        this->statistics.add(evaluated);

        const auto value = BaseVertex{attributeValue(evaluated)};
        if (start == end || this->interleavedVertexBuffer->matches(start, this->vertexOffset, value)) {
            return false;
        }
        for (std::size_t i = start; i < end; ++i) {
            this->interleavedVertexBuffer->set(i, this->vertexOffset, value);
        }
        return true;
    }

public:
    std::tuple<float> interpolationFactor(float) const override { return std::tuple<float>{0.0f}; }

    std::tuple<T> uniformValue(const PossiblyEvaluatedPropertyValue<T>& currentValue) const override {
        if (currentValue.isConstant()) {
            return std::tuple<T>{*currentValue.constant()};
        } else {
            // Uniform values for vertex attribute arrays are unused.
            return {};
        }
    }

    std::tuple<ZoomInterpolatedVertexType<A>> getVertexValue(std::size_t index) const override {
        const BaseVertex& value = this->interleavedVertexBuffer->template get<BaseVertex>(index, this->vertexOffset);
        return {ZoomInterpolatedVertexType<A>{concatenate(value.a1, value.a1)}};
    }

    using PaintPropertyBinder<T, T, PossiblyEvaluatedPropertyValue<T>, A>::setInterleavedBuffer;
    void setInterleavedBuffer(InterleavedVertexBuffer& buffer) override {
        // Keep one value per vertex. The shader reads only this value, the zoom pair is for composite functions.
        this->template setInterleavedBuffer<BaseVertex>(buffer);
    }

private:
    style::PropertyExpression<T> expression;
    T defaultValue;
    bool usesFeatureState;
    FeaturePaintRanges featureMap;
};

template <class T, class A>
class CompositeFunctionPaintPropertyBinder final
    : public PaintPropertyBinder<T, T, PossiblyEvaluatedPropertyValue<T>, A> {
public:
    using AttributeType = ZoomInterpolatedAttributeType<A>;
    using AttributeValue = typename AttributeType::Value;
    using Vertex = gfx::VertexType<AttributeType>;

    CompositeFunctionPaintPropertyBinder(style::PropertyExpression<T> expression_,
                                         float zoom,
                                         T defaultValue_,
                                         bool useCoveringStops,
                                         bool memoizeWidth_ = false)
        : expression(std::move(expression_)),
          defaultValue(std::move(defaultValue_)),
          zoomRange(useCoveringStops ? expression.getCoveringStops(zoom, zoom + 1) : Range<float>{zoom, zoom + 1}),
          usesFeatureState(dependsOnFeatureState(expression)),
          memoizeWidth(memoizeWidth_) {
        if constexpr (std::is_same_v<T, float>) {
            if (memoizeWidth) widthMemo = paintmemo::Cache::create(expression, zoomRange, defaultValue);
        }
    }
    ~CompositeFunctionPaintPropertyBinder() override {}

    void setPatternParameters(const std::optional<ImagePosition>&,
                              const std::optional<ImagePosition>&,
                              const CrossfadeParameters&) override {}
    void populateVertexVector(const GeometryTileFeature& feature,
                              std::size_t length,
                              std::size_t index,
                              const ImagePositions&,
                              const std::optional<PatternDependency>&,
                              const CanonicalTileID& canonical,
                              const style::expression::Value& formattedSection) override {
        using style::expression::EvaluationContext;
        const auto evaluate = [&]() {
            if constexpr (std::is_same_v<T, float>) {
                if (memoizeWidth) {
                    return widthMemo ? widthMemo->evaluate(feature, canonical, formattedSection)
                        : paintmemo::evaluateUncached(expression, zoomRange, defaultValue,
                                                     feature, canonical, formattedSection);
                }
            }
            return Range<T>{
            expression.evaluate(EvaluationContext(zoomRange.min, &feature)
                                    .withFormattedSection(&formattedSection)
                                    .withCanonicalTileID(&canonical),
                                defaultValue),
            expression.evaluate(EvaluationContext(zoomRange.max, &feature)
                                    .withFormattedSection(&formattedSection)
                                    .withCanonicalTileID(&canonical),
                                defaultValue),
        };
        };
        const Range<T> range = evaluate();
        this->statistics.add(range.min);
        this->statistics.add(range.max);
        const AttributeValue value = zoomInterpolatedAttributeValue(attributeValue(range.min),
                                                                    attributeValue(range.max));
        const std::size_t elements = this->getVertexCount();

        for (std::size_t i = elements; i < length; ++i) {
            this->interleavedVertexBuffer->set(i, this->vertexOffset, Vertex{value});
        }
        if (usesFeatureState && elements < length) {
            if (auto idStr = featureIDtoString(feature.getID())) {
                featureMap.add(std::move(*idStr), {index, elements, length}, canonical, formattedSection);
            }
        }
    }

    void updateVertexVectors(const FeatureStates& states,
                             const GeometryTileLayer& layer,
                             const ImagePositions&,
                             FeatureStateUpdate update,
                             gfx::VertexUpdateRange& modified) override {
        featureMap.update(states, update, [&](const auto& positions, const FeatureState& state) {
            for (const auto& pos : positions) {
                std::unique_ptr<GeometryTileFeature> feature = layer.getFeature(pos.featureIndex);
                if (feature && updateVertexVector(pos.start, pos.end, featureMap.context(*feature, state, pos.start))) {
                    modified.include(pos.start, pos.end);
                }
            }
        });
    }

    bool updateVertexVector(std::size_t start,
                            std::size_t end,
                            const GeometryTileFeature& feature,
                            const FeatureState& state) override {
        return updateVertexVector(start, end, style::expression::EvaluationContext(&feature).withFeatureState(&state));
    }

private:
    bool updateVertexVector(std::size_t start, std::size_t end, style::expression::EvaluationContext context) {
        context.zoom = zoomRange.min;
        const auto min = expression.evaluate(context, defaultValue);
        context.zoom = zoomRange.max;
        const auto max = expression.evaluate(context, defaultValue);
        const Range<T> range{min, max};
        this->statistics.add(range.min);
        this->statistics.add(range.max);

        const Vertex value = Vertex{
            zoomInterpolatedAttributeValue(attributeValue(range.min), attributeValue(range.max))};

        if (start == end || this->interleavedVertexBuffer->matches(start, this->vertexOffset, value)) {
            return false;
        }
        for (std::size_t i = start; i < end; ++i) {
            this->interleavedVertexBuffer->set(i, this->vertexOffset, value);
        }
        return true;
    }

public:
    std::tuple<float> interpolationFactor(float currentZoom) const override {
        const float possiblyRoundedZoom = expression.getUseIntegerZoom() ? std::floor(currentZoom) : currentZoom;

        return std::tuple<float>{
            std::fmax(0.0f, std::fmin(1.0f, expression.interpolationFactor(zoomRange, possiblyRoundedZoom)))};
    }

    std::tuple<T> uniformValue(const PossiblyEvaluatedPropertyValue<T>& currentValue) const override {
        if (currentValue.isConstant()) {
            return std::tuple<T>{*currentValue.constant()};
        } else {
            // Uniform values for vertex attribute arrays are unused.
            return {};
        }
    }

    bool isInterpolated() const override { return true; }

    using PaintPropertyBinder<T, T, PossiblyEvaluatedPropertyValue<T>, A>::setInterleavedBuffer;
    void setInterleavedBuffer(InterleavedVertexBuffer& buffer) override {
        this->template setInterleavedBuffer<ZoomInterpolatedVertexType<A>>(buffer);
    }

    std::tuple<ZoomInterpolatedVertexType<A>> getVertexValue(std::size_t index) const override {
        return {this->interleavedVertexBuffer->template get<Vertex>(index, this->vertexOffset)};
    }

private:
    style::PropertyExpression<T> expression;
    T defaultValue;
    Range<float> zoomRange;
    bool usesFeatureState;
    FeaturePaintRanges featureMap;
    bool memoizeWidth = false;
    std::unique_ptr<paintmemo::Cache> widthMemo;
};

template <class T, class A1, class A2>
class CompositeCrossFadedPaintPropertyBinder final
    : public PaintPropertyBinder<T, std::array<uint16_t, 4>, PossiblyEvaluatedPropertyValue<Faded<T>>, A1, A2> {
public:
    using BaseAttributeType = A1;
    using BaseAttributeType2 = A2;

    using Vertex = gfx::VertexType<BaseAttributeType>;
    using Vertex2 = gfx::VertexType<BaseAttributeType2>;

    CompositeCrossFadedPaintPropertyBinder(style::PropertyExpression<T> expression_, float zoom, T defaultValue_)
        : expression(std::move(expression_)),
          defaultValue(std::move(defaultValue_)),
          zoomRange({zoom, zoom + 1}) {}
    ~CompositeCrossFadedPaintPropertyBinder() override {}

    void setPatternParameters(const std::optional<ImagePosition>&,
                              const std::optional<ImagePosition>&,
                              const CrossfadeParameters& crossfade_) override {
        crossfade = crossfade_;
    };

    void populateVertexVector(const GeometryTileFeature&,
                              std::size_t length,
                              std::size_t /* index */,
                              const ImagePositions& patternPositions,
                              const std::optional<PatternDependency>& patternDependencies,
                              const CanonicalTileID&,
                              const style::expression::Value&) override {
        if (!patternDependencies || patternDependencies->mid.empty()) {
            // Unlike other properties with expressions that evaluate to null,
            // the default value for `*-pattern` properties is an empty string
            // and will not have a valid entry in patternPositions. We still
            // need to populate the attribute buffers to avoid crashes when we
            // try to draw the layer because we don't know at draw time if all
            // features were evaluated to valid pattern dependencies.
            for (std::size_t i = zoomInVertexVector.elements(); i < length; ++i) {
                const auto value = Vertex{std::array<uint16_t, 4>{{0, 0, 0, 0}}};
                this->interleavedVertexBuffer->set(i, this->vertexOffset, value);
                zoomInVertexVector.emplace_back(Vertex2{std::array<uint16_t, 4>{{0, 0, 0, 0}}});
                zoomOutVertexVector.emplace_back(Vertex2{std::array<uint16_t, 4>{{0, 0, 0, 0}}});
            }
        } else if (!patternPositions.empty()) {
            const auto min = patternPositions.find(patternDependencies->min);
            const auto mid = patternPositions.find(patternDependencies->mid);
            const auto max = patternPositions.find(patternDependencies->max);

            const auto end = patternPositions.end();
            if (min == end || mid == end || max == end) return;

            const ImagePosition imageMin = min->second;
            const ImagePosition imageMid = mid->second;
            const ImagePosition imageMax = max->second;

            for (std::size_t i = zoomInVertexVector.elements(); i < length; ++i) {
                zoomInVertexVector.emplace_back(Vertex2{imageMin.tlbr()});
                zoomOutVertexVector.emplace_back(Vertex2{imageMax.tlbr()});

                const auto& value = Vertex{imageMid.tlbr()};
                this->interleavedVertexBuffer->set(i, this->vertexOffset, value);
            }
        }
    }

    bool updateVertexVector(std::size_t, std::size_t, const GeometryTileFeature&, const FeatureState&) override {
        return false;
    }

    std::tuple<float, float> interpolationFactor(float) const override { return std::tuple<float, float>{0.0f, 0.0f}; }

    std::tuple<std::array<uint16_t, 4>, std::array<uint16_t, 4>> uniformValue(
        const PossiblyEvaluatedPropertyValue<Faded<T>>&) const override {
        // Uniform values for vertex attribute arrays are unused.
        return {};
    }

    std::tuple<ZoomInterpolatedVertexType<A1>, ZoomInterpolatedVertexType<A2>> getVertexValue(
        std::size_t index) const override {
        const Vertex& patternValue = this->interleavedVertexBuffer->template get<Vertex>(index, this->vertexOffset);
        const Vertex2& zoomValue = crossfade.fromScale == 2 ? zoomInVertexVector.at(index)
                                                            : zoomOutVertexVector.at(index);
        return {ZoomInterpolatedVertexType<A1>{concatenate(patternValue.a1, patternValue.a1)},
                ZoomInterpolatedVertexType<A2>{concatenate(zoomValue.a1, zoomValue.a1)}};
    }

    using PaintPropertyBinder<T, std::array<uint16_t, 4>, PossiblyEvaluatedPropertyValue<Faded<T>>, A1, A2>::
        setInterleavedBuffer;
    void setInterleavedBuffer(InterleavedVertexBuffer& buffer) override {
        this->template setInterleavedBuffer<ZoomInterpolatedVertexType<A1>>(buffer);
    }

private:
    style::PropertyExpression<T> expression;
    T defaultValue;
    Range<float> zoomRange;

    gfx::VertexVector<Vertex2> zoomInVertexVector;
    gfx::VertexVector<Vertex2> zoomOutVertexVector;

    CrossfadeParameters crossfade;
};

template <class T, class PossiblyEvaluatedType>
struct CreateBinder {
    template <class A>
    static std::unique_ptr<PaintPropertyBinder<T, T, PossiblyEvaluatedType, A>> create(
        const PossiblyEvaluatedType& value, float zoom, T defaultValue, bool useLineWidthZoomCoveringStops,
        bool memoizeWidth, bool memoizeColor) {
        return value.match(
            [&](const T& constant) -> std::unique_ptr<PaintPropertyBinder<T, T, PossiblyEvaluatedType, A>> {
                return std::make_unique<ConstantPaintPropertyBinder<T, A>>(constant);
            },
            [&](const style::PropertyExpression<T>& expression)
                -> std::unique_ptr<PaintPropertyBinder<T, T, PossiblyEvaluatedType, A>> {
                if (expression.isZoomConstant()) {
                    return std::make_unique<SourceFunctionPaintPropertyBinder<T, A>>(expression, defaultValue, memoizeColor);
                } else {
                    const bool useLineWidthCoveringStops =
                        useLineWidthZoomCoveringStops &&
                        expression.getZoomCurve().template is<const style::expression::Interpolate*>();
                    return std::make_unique<CompositeFunctionPaintPropertyBinder<T, A>>(
                        expression, zoom, defaultValue, useLineWidthCoveringStops, memoizeWidth);
                }
            });
    }
};

template <class T>
struct CreateBinder<T, PossiblyEvaluatedPropertyValue<Faded<T>>> {
    template <class A1, class A2>
    static std::unique_ptr<
        PaintPropertyBinder<T, std::array<uint16_t, 4>, PossiblyEvaluatedPropertyValue<Faded<T>>, A1, A2>>
    create(const PossiblyEvaluatedPropertyValue<Faded<T>>& value,
           float zoom,
           T defaultValue,
           bool /*useLineWidthZoomCoveringStops*/,
           bool /*memoizeWidth*/,
           bool /*memoizeColor*/) {
        return value.match(
            [&](const Faded<T>& constant)
                -> std::unique_ptr<
                    PaintPropertyBinder<T, std::array<uint16_t, 4>, PossiblyEvaluatedPropertyValue<Faded<T>>, A1, A2>> {
                return std::make_unique<ConstantCrossFadedPaintPropertyBinder<T, A1, A2>>(constant);
            },
            [&](const style::PropertyExpression<T>& expression)
                -> std::unique_ptr<
                    PaintPropertyBinder<T, std::array<uint16_t, 4>, PossiblyEvaluatedPropertyValue<Faded<T>>, A1, A2>> {
                return std::make_unique<CompositeCrossFadedPaintPropertyBinder<T, A1, A2>>(
                    expression, zoom, defaultValue);
            });
    }
};

template <class T, class UniformValueType, class PossiblyEvaluatedType, class... As>
std::unique_ptr<PaintPropertyBinder<T, UniformValueType, PossiblyEvaluatedType, As...>>
PaintPropertyBinder<T, UniformValueType, PossiblyEvaluatedType, As...>::create(const PossiblyEvaluatedType& value,
                                                                               float zoom,
                                                                               T defaultValue,
                                                                               bool useLineWidthZoomCoveringStops,
                                                                               bool memoizeWidth,
                                                                               bool memoizeColor) {
    return CreateBinder<T, PossiblyEvaluatedType>::template create<As...>(
        value, zoom, defaultValue, useLineWidthZoomCoveringStops, memoizeWidth, memoizeColor);
}

template <class Attr>
struct ZoomInterpolatedAttribute : public Attr {
    using Type = ZoomInterpolatedAttributeType<typename Attr::Type>;
};

template <class Attr>
struct InterpolationUniform {
    using Value = float;
    static constexpr auto name() { return concat_literals<&Attr::name, &string_literal<'_', 't'>::value>::value(); }
};

class PaintPropertyBindersBase {};

namespace detail {
template <class P>
inline constexpr bool isLineWidthPaintProperty = std::is_same_v<P, style::LineWidth>
    || std::is_same_v<P, style::LineRoadFillWidth>;
} // namespace detail

template <class Ps>
class PaintPropertyBinders;

template <class... Ps>
class PaintPropertyBinders<TypeList<Ps...>> : public PaintPropertyBindersBase {
private:
    template <class T, class PossiblyEvaluatedType, class... As>
    struct Detail;

    template <class T, class UniformValueType, class PossiblyEvaluatedType, class... As>
    struct Detail<T, UniformValueType, PossiblyEvaluatedType, TypeList<As...>> {
        using Binder = PaintPropertyBinder<T, UniformValueType, PossiblyEvaluatedType, typename As::Type...>;
        using ZoomInterpolatedAttributeList = TypeList<ZoomInterpolatedAttribute<As>...>;
        using InterpolationUniformList = TypeList<InterpolationUniform<As>...>;
    };

    template <class P>
    using Property = Detail<typename P::Type,
                            typename P::Uniform::Value,
                            typename P::PossiblyEvaluatedType,
                            typename P::AttributeList>;

public:
    template <class P>
    using Binder = typename Property<P>::Binder;

    using Binders = IndexedTuple<TypeList<Ps...>, TypeList<std::unique_ptr<Binder<Ps>>...>>;

    template <class EvaluatedProperties>
    PaintPropertyBinders(const EvaluatedProperties& properties, float z, bool useLineWidthZoomCoveringStops = false)
        : binders(Binder<Ps>::create(properties.template get<Ps>(),
                                     z,
                                     Ps::defaultValue(),
                                     useLineWidthZoomCoveringStops && detail::isLineWidthPaintProperty<Ps>,
                                     detail::isLineWidthPaintProperty<Ps> || std::is_same_v<Ps, style::LineFloorWidth>,
                                     std::is_same_v<Ps, style::LineColor>)...) {
        (void)z; // Workaround for https://gcc.gnu.org/bugzilla/show_bug.cgi?id=56958

        (([&] {
             binders.template get<Ps>()->setInterleavedBuffer(interleavedVertexBuffer);
         }()),
         ...);
    }

    PaintPropertyBinders(PaintPropertyBinders&& other) noexcept {
        binders = std::move(other.binders);
        interleavedVertexBuffer = std::move(other.interleavedVertexBuffer);

        (([&] {
             binders.template get<Ps>()->interleavedVertexBuffer = &interleavedVertexBuffer;
         }()),
         ...);
    }

    PaintPropertyBinders(const PaintPropertyBinders&) = delete;
    ~PaintPropertyBinders() = default;

    void populateVertexVectors(const GeometryTileFeature& feature,
                               std::size_t length,
                               std::size_t index,
                               const ImagePositions& patternPositions,
                               const std::optional<PatternDependency>& patternDependencies,
                               const CanonicalTileID& canonical,
                               const style::expression::Value& formattedSection = {}) {
        interleavedVertexBuffer.sharedVertexVector->extend(
            (length - interleavedVertexBuffer.vertexCount) * interleavedVertexBuffer.stride, {});

        util::ignore({(binders.template get<Ps>()->populateVertexVector(
                           feature, length, index, patternPositions, patternDependencies, canonical, formattedSection),
                       0)...});

        interleavedVertexBuffer.vertexCount += length - interleavedVertexBuffer.vertexCount;
        interleavedVertexBuffer.sharedVertexVector->updateModified(true);
    }

    bool updateVertexVectors(const FeatureStates& states,
                             const GeometryTileLayer& layer,
                             const ImagePositions& imagePositions,
                             FeatureStateUpdate update) {
        gfx::VertexUpdateRange modified;
        (binders.template get<Ps>()->updateVertexVectors(states, layer, imagePositions, update, modified), ...);
        if (modified.empty()) return false;
        const auto stride = interleavedVertexBuffer.stride;
        interleavedVertexBuffer.sharedVertexVector->updateModifiedRange(modified.begin * stride, modified.end * stride);
        return true;
    }

    void setPatternParameters(const std::optional<ImagePosition>& posA,
                              const std::optional<ImagePosition>& posB,
                              const CrossfadeParameters& crossfade) {
        util::ignore({(binders.template get<Ps>()->setPatternParameters(posA, posB, crossfade), 0)...});
        // Binders only store pattern positions and crossfade here, they never write vertex
        // data, so forcing a bump would re-upload the whole buffer every frame for nothing.
        interleavedVertexBuffer.sharedVertexVector->updateModified();
    }

    template <class P>
    using ZoomInterpolatedAttributeList = typename Property<P>::ZoomInterpolatedAttributeList;
    template <class P>
    using InterpolationUniformList = typename Property<P>::InterpolationUniformList;

    using AttributeList = TypeListConcat<ZoomInterpolatedAttributeList<Ps>...>;
    using AttributeBindings = gfx::AttributeBindings<AttributeList>;

    template <class EvaluatedProperties>
    AttributeBindings attributeBindings(const EvaluatedProperties& currentProperties) const {
        return AttributeBindings{
            std::tuple_cat(binders.template get<Ps>()->attributeBinding(currentProperties.template get<Ps>())...)};
    }

    using UniformList = TypeListConcat<InterpolationUniformList<Ps>..., typename Ps::UniformList...>;
    using UniformValues = gfx::UniformValues<UniformList>;

    template <class EvaluatedProperties>
    UniformValues uniformValues(float currentZoom, EvaluatedProperties& currentProperties) const {
        (void)currentZoom; // Workaround for https://gcc.gnu.org/bugzilla/show_bug.cgi?id=56958
        return UniformValues(std::tuple_cat(
            // interpolation uniform values
            binders.template get<Ps>()->interpolationFactor(currentZoom)...,
            // uniform values
            binders.template get<Ps>()->uniformValue(currentProperties.template get<Ps>())...));
    }

    template <class P>
    const auto& get() const {
        return binders.template get<P>();
    }

    template <class P>
    const auto& statistics() const {
        return binders.template get<P>()->statistics;
    }

    InterleavedVertexBuffer interleavedVertexBuffer;

private:
    Binders binders;
};

} // namespace mln
