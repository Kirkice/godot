#include "scene_sync.h"

#include "shaders.h"

#include "scene/attribute.h"
#include "scene/background.h"
#include "scene/camera.h"
#include "scene/light.h"
#include "scene/mesh.h"
#include "scene/object.h"
#include "scene/scene.h"
#include "scene/shader.h"
#include "scene/shader_graph.h"
#include "scene/shader_nodes.h"

#include <cmath>
#include <tuple>
#include <unordered_map>
#include <unordered_set>

namespace gcrs {
namespace {

ccl::Transform transform(const Matrix &m)
{
  return {ccl::make_float4(m[0], m[1], m[2], m[3]),
          ccl::make_float4(m[4], m[5], m[6], m[7]),
          ccl::make_float4(m[8], m[9], m[10], m[11])};
}

template<size_t N> ccl::float3 xyz(const std::array<float, N> &v)
{
  return ccl::make_float3(v[0], v[1], v[2]);
}

}  // namespace

void sync_camera(ccl::Scene &scene, const SceneData &data)
{
  auto &camera = *scene.camera;
  const Camera &src = data.camera;
  const RenderSettings &settings = data.settings;
  /* Cycles cameras look along +Z; both systems use local +Y as up. */
  camera.set_matrix(transform(src.transform) * ccl::transform_scale(1, 1, -1));
  camera.set_full_width(settings.width);
  camera.set_full_height(settings.height);
  camera.set_screen_size(settings.width, settings.height);
  camera.set_nearclip(src.near_clip);
  camera.set_farclip(src.far_clip);

  const bool ortho = src.projection == Projection::Orthogonal;
  camera.set_camera_type(ortho ? ccl::CAMERA_ORTHOGRAPHIC : ccl::CAMERA_PERSPECTIVE);
  const float half = ortho ? 0.5f * src.size : 1.0f;
  float x = 0, y = 0;
  if (src.projection == Projection::Frustum) {
    /* Viewplane coordinates are in half-extents along the kept axis. */
    camera.set_fov(2.0f * std::atan2(0.5f * src.size, src.near_clip));
    x = 2.0f * src.offset[0] / src.size;
    y = 2.0f * src.offset[1] / src.size;
  }
  else if (!ortho) {
    camera.set_fov(src.fov);
  }
  const float aspect = float(settings.width) / settings.height;
  const float half_width = settings.keep_width ? half : half * aspect;
  const float half_height = settings.keep_width ? half / aspect : half;
  camera.set_viewplane_left(x - half_width);
  camera.set_viewplane_right(x + half_width);
  camera.set_viewplane_bottom(y - half_height);
  camera.set_viewplane_top(y + half_height);
}

namespace {
void bind_shader(ccl::Geometry &geometry, ccl::Shader *shader)
{
  ccl::array<ccl::Node *> slots(1);
  slots[0] = shader;
  geometry.set_used_shaders(slots);
}

/* Godot already splits vertices at seams. Store these attributes per vertex rather than
 * expanding to Cycles' default corner domain or quantizing linear colors to bytes. */
template<typename T>
T *vertex_attribute(ccl::Mesh &mesh, ccl::AttributeStandard standard, ccl::TypeDesc type)
{
  const ccl::ustring name(ccl::Attribute::standard_name(standard));
  ccl::Attribute *attr = mesh.attributes.add(name, type, ccl::ATTR_ELEMENT_VERTEX);
  attr->std = standard;
  return attr->data_for_write<T>();
}

ccl::Mesh *create_mesh(ccl::Scene &scene, const Geometry &src, ccl::Shader *shader)
{
  ccl::Mesh *mesh = scene.create_node<ccl::Mesh>();
  bind_shader(*mesh, shader);
  mesh->resize_mesh(int(src.vertices.size()), int(src.indices.size() / 3));
  auto *positions = mesh->get_position_for_write();
  auto *uv = vertex_attribute<ccl::float2>(*mesh, ccl::ATTR_STD_UV, ccl::TypeFloat2);
  auto *uv2 = mesh->attributes.add(ccl::ustring("UV2"), ccl::TypeFloat2, ccl::ATTR_ELEMENT_VERTEX)
                  ->data_for_write<ccl::float2>();
  auto *colors = vertex_attribute<ccl::float4>(*mesh, ccl::ATTR_STD_VERTEX_COLOR, ccl::TypeRGBA);
  bool has_normals = false;
  bool has_tangents = true;
  for (size_t i = 0; i < src.vertices.size(); ++i) {
    const Vertex &v = src.vertices[i];
    positions[i] = xyz(v.position);
    /* Texture rows and UVs both start at the top. No V or bitangent sign flip. */
    uv[i] = ccl::make_float2(v.uv[0], v.uv[1]);
    uv2[i] = ccl::make_float2(v.uv2[0], v.uv2[1]);
    colors[i] = ccl::make_float4(v.color[0], v.color[1], v.color[2], v.color[3]);
    has_normals |= v.normal != Vec3{};
    has_tangents &= v.tangent[3] != 0 && !ccl::is_zero(xyz(v.tangent));
  }
  if (has_normals) {
    auto *normals = mesh->attributes.add(ccl::ATTR_STD_VERTEX_NORMAL)
                        ->data_for_write<ccl::packed_normal>();
    for (size_t i = 0; i < src.vertices.size(); ++i) {
      const Vec3 &n = src.vertices[i].normal;
      normals[i] = ccl::packed_normal(n == Vec3{} ? ccl::make_float3(0, 0, 1) :
                                                    ccl::normalize(xyz(n)));
    }
  }
  /* Leave missing tangent frames to Cycles' on-demand MikkTSpace generator. */
  if (has_tangents) {
    auto *tangent = vertex_attribute<ccl::packed_float3>(
        *mesh, ccl::ATTR_STD_UV_TANGENT, ccl::TypeVector);
    auto *sign = vertex_attribute<float>(*mesh, ccl::ATTR_STD_UV_TANGENT_SIGN, ccl::TypeFloat);
    for (size_t i = 0; i < src.vertices.size(); ++i) {
      tangent[i] = ccl::normalize(xyz(src.vertices[i].tangent));
      sign[i] = src.vertices[i].tangent[3];
    }
  }

  auto &triangles = mesh->get_triangles();
  auto &slots = mesh->get_shader();
  auto &smooth = mesh->get_smooth();
  for (size_t i = 0; i < mesh->num_triangles(); ++i) {
    bool use_normals = has_normals;
    for (size_t j = 3 * i; j < 3 * i + 3; ++j) {
      const uint32_t index = src.indices[j];
      triangles[j] = int(index);
      use_normals = use_normals && src.vertices[index].normal != Vec3{};
    }
    slots[i] = 0;
    smooth[i] = use_normals;
  }
  mesh->tag_update(&scene, true);
  return mesh;
}

ccl::Object *create_object(ccl::Scene &scene, ccl::Geometry *geometry)
{
  ccl::Object *object = scene.create_node<ccl::Object>();
  object->set_geometry(geometry);
  return object;
}

void sync_light(ccl::Scene &scene, ccl::Object *&object, const Light &src)
{
  ccl::Light *light = object ? static_cast<ccl::Light *>(object->get_geometry()) : nullptr;
  switch (src.kind) {
    case LightKind::Sun: {
      auto *sun = light ? static_cast<ccl::SunLight *>(light) : scene.create_node<ccl::SunLight>();
      sun->set_angle(src.angle);
      light = sun;
      break;
    }
    case LightKind::Point: {
      auto *point = light ? static_cast<ccl::PointLight *>(light) :
                            scene.create_node<ccl::PointLight>();
      point->set_radius(src.radius);
      light = point;
      break;
    }
    case LightKind::Spot: {
      auto *spot = light ? static_cast<ccl::SpotLight *>(light) : scene.create_node<ccl::SpotLight>();
      spot->set_radius(src.radius);
      spot->set_angle(src.angle);
      spot->set_smooth(src.smooth);
      light = spot;
      break;
    }
    case LightKind::Area: {
      auto *area = light ? static_cast<ccl::AreaLight *>(light) : scene.create_node<ccl::AreaLight>();
      area->set_sizeu(src.size[0]);
      area->set_sizev(src.size[1]);
      light = area;
      break;
    }
  }
  if (!object) {
    bind_shader(*light, scene.default_light);
    object = create_object(scene, light);
    light->set_use_mis(true);
  }
  light->set_strength(xyz(src.color) * src.energy);
  light->set_cast_shadow(src.shadow != 0);
  light->set_normalize(src.normalize != 0);
  object->set_tfm(transform(src.transform));
  if (object->is_modified()) {
    object->tag_update(&scene);
  }
  /* Moving a light also changes the sampling distribution, even if its sockets didn't change. */
  light->tag_update(&scene);
  scene.light_manager->tag_update(&scene, ccl::LightManager::LIGHT_MODIFIED);
}

auto light_fields(const Light &l)
{
  return std::tie(l.transform, l.color, l.energy, l.kind, l.radius, l.angle, l.smooth, l.size,
                  l.shadow, l.normalize);
}

auto material_fields(const Material &m)
{
  return std::tie(m.base, m.emission, m.metallic, m.roughness, m.specular, m.normal_strength,
                  m.coat, m.coat_roughness, m.anisotropy, m.transmission, m.ior, m.subsurface,
                  m.uv_scale, m.uv_offset, m.base_map, m.roughness_map, m.metallic_map,
                  m.emission_map, m.normal_map, m.roughness_channel, m.metallic_channel,
                  m.vertex_color, m.unshaded, m.repeat, m.emission_add, m.alpha_cutoff);
}

}  // namespace

void SceneSync::set_bake_lights(ccl::Scene &scene, bool indirect)
{
  for (const Emitter &emitter : lights) {
    const Light &src = emitter.settings;
    auto *light = static_cast<ccl::Light *>(emitter.object->get_geometry());
    const float scale = indirect ? src.bake_indirect : src.bake_direct;
    light->set_strength(xyz(src.color) * (src.energy * scale));
    if (light->is_modified()) {
      light->tag_update(&scene);
      scene.light_manager->tag_update(&scene, ccl::LightManager::LIGHT_MODIFIED);
    }
  }
}

void SceneSync::set_shadow_light(ccl::Scene &scene, Light sun, bool reference)
{
  // Visibility is independent of tint, energy and bake multipliers.
  sun.color = {1, 1, 1};
  sun.energy = 1;
  sun.normalize = 1;
  if (reference) {
    sun.shadow = 0;
  }
  sync_light(scene, lights.front().object, sun);
}

void SceneSync::set_bake_axis(ccl::Scene &scene, const SceneData &data, const Vec3 &axis)
{
  for (size_t i = 0; i < shaders.size(); ++i) {
    set_material(scene, shaders[i], data.materials[i], data, mode, axis);
  }
}

void SceneSync::apply(ccl::Scene &scene, const SceneData &data)
{
  sync_camera(scene, data);
  const bool mask = mode == BakeMode::Shadowmask;

  std::unordered_set<Id> changed;
  if (!initialized) {
    textures = data.textures;
    shaders.resize(data.materials.size());
    materials.resize(data.materials.size());
    lights.resize(mask ? 1 : data.lights.size());
  }
  else {
    for (size_t i = 0; i < textures.size(); ++i) {
      const Texture &src = data.textures[i];
      Texture &prev = textures[i];
      if (src.pixels != prev.pixels || src.id != prev.id || src.width != prev.width ||
          src.height != prev.height) {
        changed.insert(src.id);
        prev = src;
      }
    }
  }
  for (size_t i = 0; i < shaders.size(); ++i) {
    const Material &m = data.materials[i];
    if (!initialized) {
      shaders[i] = scene.create_node<ccl::Shader>();
      shaders[i]->set_pass_id(int(i + 1));
    }
    if (!initialized || material_fields(m) != material_fields(materials[i]) ||
        changed.count(m.base_map) || changed.count(m.roughness_map) || changed.count(m.metallic_map) ||
        changed.count(m.emission_map) || changed.count(m.normal_map)) {
      set_material(scene, shaders[i], m, data, mode);
      materials[i] = m;
    }
  }
  if (!mask && (!initialized || world.color != data.world.color ||
                world.rotation != data.world.rotation || world.panorama != data.world.panorama ||
                changed.count(data.world.panorama))) {
    set_world(scene, data);
    world = data.world;
    scene.light_manager->need_update_background = true;
    scene.light_manager->tag_update(&scene, ccl::LightManager::SHADER_MODIFIED);
  }

  if (!initialized) {
    if (!lights.empty()) {
      // Cycles' default light has zero emission. Power and tint live on each Light.
      auto graph = ccl::make_unique<ccl::ShaderGraph>();
      auto *emission = graph->create_node<ccl::EmissionNode>();
      emission->set_color(ccl::one_float3());
      emission->set_strength(1.0f);
      graph->connect(emission->output("Emission"), graph->output()->input("Surface"));
      scene.default_light->set_graph(std::move(graph));
      scene.default_light->tag_update(&scene);
    }
    if (!mask) {
      auto *background = scene.create_node<ccl::BackgroundLight>();
      background->set_use_mis(true);
      bind_shader(*background, scene.background->get_shader(&scene));
      create_object(scene, background)->tag_update(&scene);
    }

    /* Cycles stores shader slots on geometry, not on instances. */
    std::unordered_map<uint64_t, ccl::Mesh *> meshes;
    instances.reserve(data.instances.size());
    for (const Instance &src : data.instances) {
      const uint64_t key = (uint64_t(src.surface) << 32) | src.material;
      ccl::Mesh *&mesh = meshes[key];
      if (!mesh) {
        mesh = create_mesh(scene, *data.surfaces[src.surface].geometry, shaders[src.material]);
      }
      instances.push_back(create_object(scene, mesh));
    }
  }
  for (size_t i = 0; i < instances.size(); ++i) {
    const Instance &src = data.instances[i];
    ccl::Object *object = instances[i];
    object->set_tfm(transform(src.transform));
    object->set_pass_id(src.object_id);
    object->set_color(xyz(src.color));
    object->set_alpha(src.color[3]);
    if (object->is_modified()) {
      object->tag_update(&scene);
    }
  }
  // Shadowmask installs just its selected sun, once with and once without shadows.
  for (size_t i = 0; !mask && i < lights.size(); ++i) {
    Emitter &light = lights[i];
    const Light &src = data.lights[i];
    if (!initialized || light_fields(light.settings) != light_fields(src)) {
      sync_light(scene, light.object, src);
      light.settings = src;
    }
  }
  initialized = true;
}

}  // namespace gcrs
