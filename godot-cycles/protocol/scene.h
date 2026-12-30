#pragma once

#include "render.h"
#include <array>
#include <cstdint>
#include <memory>
#include <vector>

namespace gcrs {
using Id = uint64_t;
using Vec2 = std::array<float, 2>;
using Vec3 = std::array<float, 3>;
using Vec4 = std::array<float, 4>;
// Godot right-handed, Y up. Row-major affine matrix, last column translation.
using Matrix = std::array<float, 12>;
constexpr Matrix IDENTITY = {1,0,0,0, 0,1,0,0, 0,0,1,0};
constexpr uint32_t MAX_SCENE_BYTES = MAX_FRAME_BYTES; // Reuse the full 256 MiB mapping before rendering.
// SceneReader owns all decoded data before Cycles writes the first pixel.
constexpr uint32_t SHARED_BYTES = MAX_FRAME_BYTES > MAX_SCENE_BYTES ? MAX_FRAME_BYTES : MAX_SCENE_BYTES;
constexpr uint32_t MAX_ITEMS = 1u << 20;

struct Vertex {
    Vec3 position{}, normal{};
    Vec2 uv{}, uv2{}; // Godot texture convention: top left (0,0).
    Vec4 tangent{}, color{1,1,1,1};
};
struct Geometry {
    std::vector<Vertex> vertices;
    std::vector<uint32_t> indices; // Counterclockwise triangles for Cycles.
};
struct Surface {
    Id mesh = 0;
    uint32_t surface = 0;
    std::shared_ptr<const Geometry> geometry;
};
struct Instance {
    Matrix transform = IDENTITY;
    Vec4 color{1,1,1,1};
    uint32_t surface = 0, material = 0; // indices into SceneData arrays
    uint32_t object_id = 1; // one-based mask, shared across a mesh's surfaces
};
struct Texture {
    Id id = 0; // stable, unique; zero is reserved for absent texture
    uint32_t width = 0, height = 0;
    std::shared_ptr<const std::vector<Vec4>> pixels; // top down, linear RGBA, non-color data left raw
};
struct Material {
    Vec4 base{1,1,1,1};
    Vec3 emission{}; // linear radiance including energy
    float metallic = 0, roughness = 1, specular = 0.5f, normal_strength = 1;
    float coat = 0, coat_roughness = 0, anisotropy = 0, transmission = 0, ior = 1.5f, subsurface = 0;
    Vec2 uv_scale{1,1}, uv_offset{};
    uint32_t reserved = 0; // Explicit ABI padding keeps the serialized cache identity deterministic.
    Id base_map = 0, roughness_map = 0, metallic_map = 0, emission_map = 0, normal_map = 0;
    uint32_t roughness_channel = 0, metallic_channel = 0; // RGBA 0..3, gray 4
    uint32_t vertex_color = 0, unshaded = 0, repeat = 1, emission_add = 0;
    float alpha_cutoff = -1; // -1 opaque, 0 blend, positive scissor
    uint32_t reserved_tail = 0;
};
enum class Projection : uint32_t { Perspective, Orthogonal, Frustum };
struct Camera {
    Matrix transform = IDENTITY; // local -Z forward
    Projection projection = Projection::Perspective;
    float fov = 1.0f, size = 1, near_clip = 0.05f, far_clip = 4000; // radians on the kept axis
    Vec2 offset{}; // frustum offset in world units at the near plane
};
enum class LightKind : uint32_t { Sun, Point, Spot, Area };
struct Light {
    Matrix transform = IDENTITY; // local -Z forward
    Vec3 color{1,1,1}; // scene linear
    float energy = 1; // Cycles radiant energy (sun irradiance, others power)
    LightKind kind = LightKind::Point;
    float radius = 0, angle = 0, smooth = 0; // angular diameter / full cone in radians
    Vec2 size{1,1};
    uint32_t shadow = 1, normalize = 1;
    float bake_direct = 1, bake_indirect = 1; // Per-pass energy multipliers for lightmaps.
};
enum class BakeMode : uint32_t { Lightmap, FullDiffuse, FullCombined, Directional, Shadowmask, Probes };
struct BakeTarget {
    uint32_t x, y, width, height; // All zeros = participates in transport but receives no texels on this page.
};
struct World {
    Vec3 color{}; // solid color or panorama multiplier including energy
    Matrix rotation = IDENTITY;
    uint32_t reserved = 0;
    Id panorama = 0; // Godot equirectangular map, linear
};
struct SceneData {
    RenderSettings settings;
    Camera camera;
    World world;
    std::vector<Surface> surfaces;
    std::vector<Instance> instances;
    std::vector<Material> materials;
    std::vector<Texture> textures;
    std::vector<Light> lights;
};
} // namespace gcrs
