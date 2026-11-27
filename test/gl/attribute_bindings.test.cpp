#include <mln/test/util.hpp>
#include <mln/gfx/backend_scope.hpp>
#include <mln/gfx/command_encoder.hpp>
#include <mln/gfx/upload_pass.hpp>
#include <mln/gl/context.hpp>
#include <mln/gl/defines.hpp>
#include <mln/gl/headless_backend.hpp>
#include <mln/gl/vertex_attribute_gl.hpp>
#include <mln/gl/vertex_buffer_resource.hpp>
#include <mln/renderer/paint_property_binder.hpp>
#include <mln/style/conversion/json.hpp>
#include <mln/style/conversion/property_value.hpp>
#include <mln/style/layers/line_layer_properties.hpp>
#include <mln/test/stub_geometry_tile_feature.hpp>

TEST(GLUploadPass, BindsOnlyLocationsUsedByTheProgram) {
    using namespace mln;
    gl::HeadlessBackend backend({32, 32});
    gfx::BackendScope scope{backend};
    gl::Context context{backend};
    auto encoder = context.createCommandEncoder();
    auto upload = encoder->createUploadPass("upload", backend.getDefaultRenderable());
    gl::VertexAttributeArrayGL defaults, overrides;
    std::vector<std::unique_ptr<gfx::VertexBufferResource>> buffers;
    const auto build = [&] {
        return upload->buildAttributeBindings(1, gfx::AttributeDataType::Float, size_t(-1), {}, defaults,
                                              overrides, gfx::BufferUsageType::StaticDraw, std::nullopt, buffers);
    };

    EXPECT_TRUE(build().empty());
    auto& attribute = defaults.set(shaders::idLinePathDistanceVertexAttribute, 2, gfx::AttributeDataType::Float, 1);
    ASSERT_TRUE(attribute);
    static_cast<gl::VertexAttributeGL&>(*attribute).setGLType(GL_FLOAT);
    attribute->set(0, 1.0f);
    const auto bindings = build();
    ASSERT_EQ(3u, bindings.size());
    EXPECT_FALSE(bindings[0]);
    EXPECT_FALSE(bindings[1]);
    EXPECT_TRUE(bindings[2]);
}

TEST(GLUploadPass, SourceFunctionsBindOneValueAtTheirOffset) {
    using namespace mln;
    using namespace mln::style;
    gl::HeadlessBackend backend({32, 32});
    gfx::BackendScope scope{backend};
    gl::Context context{backend};
    auto encoder = context.createCommandEncoder();
    auto upload = encoder->createUploadPass("upload", backend.getDefaultRenderable());

    const auto parse = [](const std::string& json) {
        conversion::Error error;
        auto value = conversion::convertJSON<PropertyValue<float>>(json, error, true, false);
        EXPECT_TRUE(value && value->isExpression()) << error.message;
        return value->asExpression();
    };
    conversion::Error error;
    auto color = conversion::convertJSON<PropertyValue<Color>>(
        R"(["match",["number",["feature-state","right"],-1],1,"#ff0000","#00ff00"])", error, true, false);
    ASSERT_TRUE(color && color->isExpression()) << error.message;
    LinePaintProperties::PossiblyEvaluated properties;
    properties.get<LineColor>() = PossiblyEvaluatedPropertyValue<Color>(color->asExpression());
    properties.get<LineWidth>() = PossiblyEvaluatedPropertyValue<float>(
        parse(R"(["interpolate",["linear"],["zoom"],10,["number",["get","w"],1],12,["*",2,["number",["get","w"],1]]])"));
    properties.get<LineTrafficOrigin>() = PossiblyEvaluatedPropertyValue<float>(
        parse(R"(["number",["feature-state","origin"],0])"));
    PaintPropertyBinders<TypeList<LineColor, LineWidth, LineTrafficOrigin>> binders(properties, 10);
    StubGeometryTileFeature feature(FeatureIdentifier(uint64_t{1}), FeatureType::LineString, {}, {{"w", 2.0}});
    binders.populateVertexVectors(feature, 4, 0, {}, {}, CanonicalTileID{10, 0, 0});

    // The program reads the three paint values at locations 1, 2 and 3.
    const std::size_t first = shaders::idLineColorVertexAttribute;
    gl::VertexAttributeArrayGL defaults, overrides;
    for (std::size_t i = 0; i < 3; ++i) {
        auto& attribute = defaults.set(first + i, static_cast<int>(i + 1), gfx::AttributeDataType::Float4, 1);
        ASSERT_TRUE(attribute);
        static_cast<gl::VertexAttributeGL&>(*attribute).setGLType(GL_FLOAT);
    }
    gfx::StringIDSetsPair uniforms;
    overrides.readDataDrivenPaintProperties<LineColor, LineWidth, LineTrafficOrigin>(
        binders, properties, &uniforms, first);
    EXPECT_TRUE(uniforms.first.empty());

    std::vector<std::unique_ptr<gfx::VertexBufferResource>> buffers;
    const auto bindings = upload->buildAttributeBindings(4, gfx::AttributeDataType::Float, size_t(-1), {}, defaults,
                                                         overrides, gfx::BufferUsageType::StaticDraw, std::nullopt,
                                                         buffers);
    ASSERT_EQ(4u, bindings.size());
    const auto expect = [&](std::size_t location, gfx::AttributeDataType type, uint32_t offset) {
        ASSERT_TRUE(bindings[location]) << location;
        EXPECT_EQ(type, bindings[location]->attribute.dataType) << location;
        EXPECT_EQ(offset, bindings[location]->attribute.offset) << location;
        EXPECT_EQ(20u, bindings[location]->vertexStride) << location;
        EXPECT_EQ(bindings[1]->vertexBufferResource, bindings[location]->vertexBufferResource) << location;
    };
    expect(1, gfx::AttributeDataType::Float2, 0);
    expect(2, gfx::AttributeDataType::Float2, 8);
    expect(3, gfx::AttributeDataType::Float, 16);
    EXPECT_EQ(80, static_cast<const gl::VertexBufferResource*>(bindings[1]->vertexBufferResource)->getByteSize());
}
