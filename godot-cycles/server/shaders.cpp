#include "shaders.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <string>
#include <type_traits>

#include "scene/bake.h"
#include "scene/image.h"
#include "scene/scene.h"
#include "scene/shader.h"
#include "scene/shader_graph.h"
#include "scene/shader_nodes.h"

namespace gcrs {
namespace {
using namespace ccl;

class SnapshotImage final : public ImageLoader {
 public:
  explicit SnapshotImage(const Texture &texture) : texture_(texture) {}

  bool load_metadata(ImageMetaData &metadata, const ImageLoaderParams &, Progress &) override
  {
    metadata.width = texture_.width;
    metadata.height = texture_.height;
    metadata.channels = 4;
    metadata.type = IMAGE_DATA_TYPE_FLOAT4;
    return true;
  }

  bool load_pixels(const ImageMetaData &metadata, void *pixels) override
  {
    // UVs and pixels both start at the top left. Do not apply the file loader's row flip.
    static_assert(sizeof(Vec4) == 4 * sizeof(float));
    std::memcpy(pixels, texture_.pixels->data(), metadata.memory_size());
    metadata.conform_pixels(pixels);
    return true;
  }

  string name() const override
  {
    return "Godot texture " + std::to_string(texture_.id);
  }

  bool equals(const ImageLoader &other) const override
  {
    const Texture &rhs = static_cast<const SnapshotImage &>(other).texture_;
    // A resource ID survives edits. Shared immutable storage identifies its actual revision
    // and keeps that revision alive through deferred loads and overlapping graph updates.
    return texture_.pixels == rhs.pixels && texture_.width == rhs.width &&
           texture_.height == rhs.height;
  }

 private:
  const Texture texture_;
};

template<typename NodeT>
void bind_image(Scene &scene, NodeT *node, const SceneData &data, const Id id)
{
  // Scene validation resolves all nonzero texture references before graph construction.
  const auto texture = std::ranges::find(data.textures, id, &Texture::id);
  node->set_colorspace(u_colorspace_scene_linear);
  // Godot samples straight RGB independently of A, including packed material channels.
  node->set_alpha_type(IMAGE_ALPHA_CHANNEL_PACKED);
  ImageParams params = node->image_params();
  if constexpr (std::is_same_v<NodeT, EnvironmentTextureNode>) {
    params.extension_t = EXTENSION_EXTEND;
  }
  node->handle = scene.image_manager->add_image(make_unique<SnapshotImage>(*texture), params);
}

template<size_t N> float3 rgb(const std::array<float, N> &color)
{
  return make_float3(color[0], color[1], color[2]);
}

ShaderOutput *vector_op(ShaderGraph &graph,
                        NodeVectorMathType operation,
                        ShaderOutput *first,
                        const float3 second)
{
  auto *node = graph.create_node<VectorMathNode>();
  node->set_math_type(operation);
  graph.connect(first, node->input("Vector1"));
  node->set_vector2(second);
  return node->output(operation == NODE_VECTOR_MATH_DOT_PRODUCT ? "Value" : "Vector");
}

ShaderOutput *multiply(ShaderGraph &graph, ShaderOutput *a, ShaderOutput *b)
{
  auto *node = graph.create_node<VectorMathNode>();
  node->set_math_type(NODE_VECTOR_MATH_MULTIPLY);
  graph.connect(a, node->input("Vector1"));
  graph.connect(b, node->input("Vector2"));
  return node->output("Vector");
}

ShaderOutput *scale_value(ShaderGraph &graph, ShaderOutput *value, const float factor)
{
  if (factor == 1.0f) {
    return value;
  }
  auto *node = graph.create_node<MathNode>();
  node->set_math_type(NODE_MATH_MULTIPLY);
  graph.connect(value, node->input("Value1"));
  node->set_value2(factor);
  return node->output("Value");
}

ShaderOutput *opacity(ShaderGraph &graph,
                      const Material &material,
                      ObjectInfoNode *object,
                      VertexColorNode *vertex,
                      ImageTextureNode *base)
{
  ShaderOutput *alpha = scale_value(graph, object->output("Alpha"), material.base[3]);
  for (ShaderNode *source : {static_cast<ShaderNode *>(vertex), static_cast<ShaderNode *>(base)}) {
    if (source) {
      auto *product = graph.create_node<MathNode>();
      product->set_math_type(NODE_MATH_MULTIPLY);
      graph.connect(alpha, product->input("Value1"));
      graph.connect(source->output("Alpha"), product->input("Value2"));
      alpha = product->output("Value");
    }
  }
  if (material.alpha_cutoff > 0.0f) {
    // Godot discards strictly below the threshold, not at equality.
    auto *discard = graph.create_node<MathNode>();
    discard->set_math_type(NODE_MATH_LESS_THAN);
    graph.connect(alpha, discard->input("Value1"));
    discard->set_value2(material.alpha_cutoff);
    auto *keep = graph.create_node<MathNode>();
    keep->set_math_type(NODE_MATH_SUBTRACT);
    keep->set_value1(1.0f);
    graph.connect(discard->output("Value"), keep->input("Value2"));
    alpha = keep->output("Value");
  }
  return alpha;
}

void scalar_map(ShaderGraph &graph,
                ShaderInput *input,
                ImageTextureNode *image,
                const uint32_t channel,
                const float factor)
{
  if (!image) {
    input->set(factor);
    return;
  }
  ShaderOutput *value;
  if (channel == 3) {
    value = scale_value(graph, image->output("Alpha"), factor);
  }
  else {
    // Godot's grayscale channel is the arithmetic mean, not luminance.
    float3 weights = zero_float3();
    if (channel == 4) {
      weights = make_float3(factor / 3.0f);
    }
    else {
      weights[channel] = factor;
    }
    value = vector_op(graph, NODE_VECTOR_MATH_DOT_PRODUCT, image->output("Color"), weights);
  }
  graph.connect(value, input);
}
} // namespace

void set_material(ccl::Scene &scene,
                  ccl::Shader *shader,
                  const Material &m,
                  const SceneData &data,
                  BakeMode mode,
                  const Vec3 &axis)
{
  using namespace ccl;
  const bool mask = mode == BakeMode::Shadowmask;
  const bool lightmap = mode == BakeMode::Lightmap || mode == BakeMode::Directional || mask;
  auto graph = make_unique<ShaderGraph>();
  ShaderOutput *uv = nullptr;
  auto image = [&](Id id) -> ImageTextureNode * {
    if (!id) {
      return nullptr;
    }
    if (!uv) {
      auto *map = graph->create_node<UVMapNode>();
      // Only the lightmapper supplies atlas-space textures. Surface bakes
      // rasterize UV2 but evaluate the original material at UV1.
      if (lightmap) {
        map->set_attribute(ustring("UV2"));
      }
      uv = map->output("UV");
      if (m.uv_scale != Vec2{1, 1} || m.uv_offset != Vec2{}) {
        auto *mapping = graph->create_node<VectorMathNode>();
        mapping->set_math_type(NODE_VECTOR_MATH_MULTIPLY_ADD);
        graph->connect(uv, mapping->input("Vector1"));
        mapping->set_vector2(make_float3(m.uv_scale[0], m.uv_scale[1], 1));
        mapping->set_vector3(make_float3(m.uv_offset[0], m.uv_offset[1], 0));
        uv = mapping->output("Vector");
      }
    }
    auto *node = graph->create_node<ImageTextureNode>();
    node->set_extension(m.repeat ? EXTENSION_REPEAT : EXTENSION_EXTEND);
    bind_image(scene, node, data, id);
    graph->connect(uv, node->input("Vector"));
    return node;
  };

  auto *object = graph->create_node<ObjectInfoNode>();
  auto *vertex = m.vertex_color ? graph->create_node<VertexColorNode>() : nullptr;
  auto *base = image(m.base_map);
  ShaderOutput *color = object->output("Color");
  if (m.base[0] != 1 || m.base[1] != 1 || m.base[2] != 1) {
    color = vector_op(*graph, NODE_VECTOR_MATH_MULTIPLY, color, rgb(m.base));
  }
  if (vertex) {
    color = multiply(*graph, color, vertex->output("Color"));
  }
  if (base) {
    color = multiply(*graph, color, base->output("Color"));
  }
  ShaderOutput *alpha = m.alpha_cutoff < 0 ? nullptr : opacity(*graph, m, object, vertex, base);
  ShaderOutput *surface;
  if (mask || m.unshaded) {
    if (mask) {
      // No mesh emitters compete with the sun; preserve the complete opacity path.
      surface = graph->create_node<DiffuseBsdfNode>()->output("BSDF");
    }
    else {
      auto *emission = graph->create_node<EmissionNode>();
      emission->set_strength(1.0f);
      graph->connect(color, emission->input("Color"));
      surface = emission->output("Emission");
    }
    if (alpha) {
      auto *transparent = graph->create_node<TransparentBsdfNode>();
      auto *mix = graph->create_node<MixClosureNode>();
      graph->connect(alpha, mix->input("Fac"));
      graph->connect(transparent->output("BSDF"), mix->input("Closure1"));
      graph->connect(surface, mix->input("Closure2"));
      surface = mix->output("Closure");
    }
  }
  else {
    auto *bsdf = graph->create_node<PrincipledBsdfNode>();
    graph->connect(color, bsdf->input("Base Color"));
    if (alpha) {
      graph->connect(alpha, bsdf->input("Alpha"));
    }
    bsdf->set_specular_ior_level(lightmap ? 0.0f : m.specular);
    bsdf->set_ior(m.ior);
    bsdf->set_transmission_weight(m.transmission);
    bsdf->set_coat_weight(m.coat);
    bsdf->set_coat_roughness(m.coat_roughness);
    bsdf->set_subsurface_weight(m.subsurface);
    if (m.anisotropy != 0.0f) {
      bsdf->set_anisotropic(std::abs(m.anisotropy));
      bsdf->set_anisotropic_rotation(m.anisotropy < 0 ? 0.25f : 0.0f);
      auto *tangent = graph->create_node<TangentNode>();
      tangent->set_direction_type(NODE_TANGENT_UVMAP);
      graph->connect(tangent->output("Tangent"), bsdf->input("Tangent"));
    }
    auto *roughness = image(m.roughness_map);
    auto *metallic = m.metallic_map == m.roughness_map ? roughness : image(m.metallic_map);
    scalar_map(*graph, bsdf->input("Roughness"), roughness, m.roughness_channel, m.roughness);
    scalar_map(*graph, bsdf->input("Metallic"), metallic, m.metallic_channel, m.metallic);
    if (m.normal_map && m.normal_strength != 0.0f) {
      auto *normal = graph->create_node<NormalMapNode>();
      // Use the mesh's actual tangent/sign pair, not Blender's pre-displacement attributes.
      normal->set_base(NODE_NORMAL_MAP_BASE_DISPLACED);
      normal->set_strength(m.normal_strength);
      graph->connect(image(m.normal_map)->output("Color"), normal->input("Color"));
      graph->connect(normal->output("Normal"), bsdf->input("Normal"));
      if (m.coat > 0) {
        graph->connect(normal->output("Normal"), bsdf->input("Coat Normal"));
      }
    }
    if (m.emission_map) {
      auto *radiance = vector_op(*graph,
                                 m.emission_add ? NODE_VECTOR_MATH_ADD : NODE_VECTOR_MATH_MULTIPLY,
                                 image(m.emission_map)->output("Color"),
                                 rgb(m.emission));
      graph->connect(radiance, bsdf->input("Emission Color"));
      bsdf->set_emission_strength(1.0f);
    }
    else if (m.emission != Vec3{}) {
      bsdf->set_emission_color(rgb(m.emission));
      bsdf->set_emission_strength(1.0f);
    }
    surface = bsdf->output("BSDF");
  }
  if (lightmap && scene.bake_manager->get_baking()) {
    // Cycles starts a bake path with camera visibility. A unit Lambertian here
    // measures irradiance / pi even on black receivers, where dividing by the
    // diffuse-color pass loses information. Secondary and shadow rays still
    // see the real albedo, emission and transparency, including on this mesh.
    auto *path = graph->create_node<LightPathNode>();
    auto *receiver = graph->create_node<DiffuseBsdfNode>();
    receiver->set_color(one_float3());
    if (axis != Vec3{}) {
      // Keep the tilted lobe strictly on the front side of the smooth normal.
      // Cycles normalizes its direction; undo that scale in BakeOutput.
      auto *normal = graph->create_node<GeometryNode>()->output("Normal");
      auto *tangent = vector_op(*graph, NODE_VECTOR_MATH_CROSS_PRODUCT, normal, rgb(axis));
      auto *tilt = graph->create_node<VectorMathNode>();
      tilt->set_math_type(NODE_VECTOR_MATH_ADD);
      graph->connect(tangent, tilt->input("Vector1"));
      graph->connect(vector_op(*graph, NODE_VECTOR_MATH_MULTIPLY, normal,
                               make_float3(BAKE_NORMAL_BIAS)),
                     tilt->input("Vector2"));
      graph->connect(tilt->output("Vector"), receiver->input("Normal"));
      shader->set_use_bump_map_correction(false);
    }
    auto *mix = graph->create_node<MixClosureNode>();
    graph->connect(path->output("Is Camera Ray"), mix->input("Fac"));
    graph->connect(surface, mix->input("Closure1"));
    graph->connect(receiver->output("BSDF"), mix->input("Closure2"));
    surface = mix->output("Closure");
  }
  graph->connect(surface, graph->output()->input("Surface"));
  shader->set_graph(std::move(graph));
  shader->tag_update(&scene);
}

void set_world(ccl::Scene &scene, const SceneData &data)
{
  using namespace ccl;
  const World &world = data.world;
  auto graph = make_unique<ShaderGraph>();
  auto *background = graph->create_node<BackgroundNode>();
  background->set_strength(1.0f);
  if (world.panorama) {
    auto *panorama = graph->create_node<EnvironmentTextureNode>();
    bind_image(scene, panorama, data, world.panorama);
    auto *direction = graph->create_node<TextureCoordinateNode>()->output("Generated");
    auto *coords = graph->create_node<CombineXYZNode>();
    // Inverse sky rotation is the transpose. For local direction d Godot samples
    // atan2(d.x, -d.z) / tau, acos(d.y) / pi. Cycles gets the same top-down UV
    // from (d.z, d.x, -d.y) with its Z-up, bottom-left equirectangular projection.
    const Matrix &r = world.rotation;
    auto project = [&](const char *axis, const float3 row) {
      graph->connect(vector_op(*graph, NODE_VECTOR_MATH_DOT_PRODUCT, direction, row),
                     coords->input(axis));
    };
    project("X", make_float3(r[2], r[6], r[10]));
    project("Y", make_float3(r[0], r[4], r[8]));
    project("Z", make_float3(-r[1], -r[5], -r[9]));
    graph->connect(coords->output("Vector"), panorama->input("Vector"));
    graph->connect(vector_op(*graph, NODE_VECTOR_MATH_MULTIPLY, panorama->output("Color"),
                             rgb(world.color)),
                   background->input("Color"));
  }
  else {
    background->set_color(rgb(world.color));
  }
  graph->connect(background->output("Background"), graph->output()->input("Surface"));
  scene.default_background->set_graph(std::move(graph));
  scene.default_background->tag_update(&scene);
}
} // namespace gcrs
