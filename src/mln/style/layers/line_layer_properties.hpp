// clang-format off

// This file is generated. Edit scripts/generate-style-code.js, then run `make style-code`.

#pragma once

#include <mln/style/types.hpp>
#include <mln/style/layer_properties.hpp>
#include <mln/style/layers/line_layer.hpp>
#include <mln/style/layout_property.hpp>
#include <mln/style/paint_property.hpp>
#include <mln/style/properties.hpp>
#include <mln/shaders/attributes.hpp>
#include <mln/shaders/uniforms.hpp>

namespace mln {
namespace style {

struct LineCap : LayoutProperty<LineCapType> {
    static constexpr const char *name() { return "line-cap"; }
    static LineCapType defaultValue() { return LineCapType::Butt; }
};

struct LineJoin : DataDrivenLayoutProperty<LineJoinType> {
    static constexpr const char *name() { return "line-join"; }
    static LineJoinType defaultValue() { return LineJoinType::Miter; }
};

struct LineMiterLimit : LayoutProperty<float> {
    static constexpr const char *name() { return "line-miter-limit"; }
    static float defaultValue() { return 2.f; }
};

struct LineRoadComposite : LayoutProperty<bool> {
    static constexpr const char *name() { return "line-road-composite"; }
    static bool defaultValue() { return false; }
};

struct LineRoundLimit : LayoutProperty<float> {
    static constexpr const char *name() { return "line-round-limit"; }
    static float defaultValue() { return 1; }
};

struct LineSortKey : DataDrivenLayoutProperty<float> {
    static constexpr const char *name() { return "line-sort-key"; }
    static float defaultValue() { return 0.f; }
};

struct LineTrafficRole : LayoutProperty<float> {
    static constexpr const char *name() { return "line-traffic-role"; }
    static float defaultValue() { return 0.f; }
};

struct LineBlur : DataDrivenPaintProperty<float, attributes::blur, uniforms::blur> {
    static float defaultValue() { return 0.f; }
};

struct LineColor : DataDrivenPaintProperty<Color, attributes::color, uniforms::color> {
    static Color defaultValue() { return Color::black(); }
};

struct LineDasharray : CrossFadedPaintProperty<std::vector<float>> {
    static std::vector<float> defaultValue() { return {}; }
};

struct LineFloorWidth : DataDrivenPaintProperty<float, attributes::floorwidth, uniforms::floorwidth> {
    static float defaultValue() { return 1.f; }
    using EvaluatorType = DataDrivenPropertyEvaluator<float, true>;
};

struct LineGapWidth : DataDrivenPaintProperty<float, attributes::gapwidth, uniforms::gapwidth> {
    static float defaultValue() { return 0.f; }
};

struct LineGradient : ColorRampProperty {
};

struct LineOffset : DataDrivenPaintProperty<float, attributes::offset, uniforms::offset> {
    static float defaultValue() { return 0.f; }
};

struct LineOpacity : DataDrivenPaintProperty<float, attributes::opacity, uniforms::opacity> {
    static float defaultValue() { return 1.f; }
};

struct LinePattern : CrossFadedDataDrivenPaintProperty<expression::Image, attributes::pattern_to, uniforms::pattern_to, attributes::pattern_from, uniforms::pattern_from> {
    static expression::Image defaultValue() { return {}; }
};

struct LineRoadCasingColor : DataDrivenPaintProperty<Color, attributes::road_casing_color, uniforms::road_casing_color> {
    static Color defaultValue() { return {}; }
};

struct LineRoadFillWidth : DataDrivenPaintProperty<float, attributes::road_fill_width, uniforms::road_fill_width> {
    static float defaultValue() { return 0.f; }
};

struct LineRoadGuardWidth : PaintProperty<float> {
    static float defaultValue() { return 0.f; }
};

struct LineRoadLength : DataDrivenPaintProperty<float, attributes::road_length, uniforms::road_length> {
    static float defaultValue() { return 0.f; }
};

struct LineRoadProfileRange : DataDrivenPaintProperty<float, attributes::road_profile_range, uniforms::road_profile_range> {
    static float defaultValue() { return 2047.f; }
};

struct LineTrafficLeftColor : DataDrivenPaintProperty<Color, attributes::traffic_left_color, uniforms::traffic_left_color> {
    static Color defaultValue() { return {}; }
};

struct LineTrafficMarker : DataDrivenPaintProperty<float, attributes::traffic_marker, uniforms::traffic_marker> {
    static float defaultValue() { return 0.f; }
};

struct LineTrafficOrigin : DataDrivenPaintProperty<float, attributes::traffic_origin, uniforms::traffic_origin> {
    static float defaultValue() { return 0.f; }
};

struct LineTranslate : PaintProperty<std::array<float, 2>> {
    static std::array<float, 2> defaultValue() { return {{0.f, 0.f}}; }
};

struct LineTranslateAnchor : PaintProperty<TranslateAnchorType> {
    static TranslateAnchorType defaultValue() { return TranslateAnchorType::Map; }
};

struct LineWidth : DataDrivenPaintProperty<float, attributes::width, uniforms::width> {
    static float defaultValue() { return 1.f; }
};

class LineLayoutProperties : public Properties<
    LineCap,
    LineJoin,
    LineMiterLimit,
    LineRoadComposite,
    LineRoundLimit,
    LineSortKey,
    LineTrafficRole
> {};

class LinePaintProperties : public Properties<
    LineBlur,
    LineColor,
    LineDasharray,
    LineFloorWidth,
    LineGapWidth,
    LineGradient,
    LineOffset,
    LineOpacity,
    LinePattern,
    LineRoadCasingColor,
    LineRoadFillWidth,
    LineRoadGuardWidth,
    LineRoadLength,
    LineRoadProfileRange,
    LineTrafficLeftColor,
    LineTrafficMarker,
    LineTrafficOrigin,
    LineTranslate,
    LineTranslateAnchor,
    LineWidth
> {};

class LineLayerProperties final : public LayerProperties {
public:
    explicit LineLayerProperties(Immutable<LineLayer::Impl>);
    LineLayerProperties(
        Immutable<LineLayer::Impl>,
        CrossfadeParameters,
        LinePaintProperties::PossiblyEvaluated);
    ~LineLayerProperties() override;

    unsigned long constantsMask() const override;

    expression::Dependency getDependencies() const noexcept override;

    const LineLayer::Impl& layerImpl() const noexcept;
    // Data members.
    CrossfadeParameters crossfade;
    LinePaintProperties::PossiblyEvaluated evaluated;
};

} // namespace style
} // namespace mln

// clang-format on
