#pragma once

#include "scene.h"
#include <algorithm>
#include <cmath>
#include <cstring>
#include <type_traits>
#include <unordered_set>

namespace gcrs {
// A transaction contains a complete descriptor table and only changed bulk data.
// A reference is always to the same slot of the last accepted scene. Insertion or
// reordering may cost an upload, but cannot silently bind an unrelated resource.
struct Transfer {
    uint32_t bytes = 0, meshes = 0, textures = 0;
};

template<class T> inline bool same_array(const std::vector<T> &a, const std::vector<T> &b) {
    static_assert(std::is_trivially_copyable_v<T>);
    return a.size() == b.size() && (a.empty() || !std::memcmp(a.data(), b.data(), a.size() * sizeof(T)));
}

class SceneWriter {
    uint8_t *dst;
    Transfer &tx;
    size_t remaining = MAX_SCENE_BYTES;

    template<class T> bool put(const T *data, size_t count = 1, bool reuse = false) {
        static_assert(std::is_trivially_copyable_v<T>);
        if (count > remaining / sizeof(T)) return false;
        const size_t bytes = count * sizeof(T);
        remaining -= bytes; // bound the reconstructed scene, including cached data
        if (!reuse && bytes) {
            std::memcpy(dst + tx.bytes, data, bytes);
            tx.bytes += bytes;
        }
        return true;
    }
    template<class T> bool array(const std::vector<T> &v, bool reuse = false) {
        const uint32_t count = v.size();
        return count == v.size() && put(&count) && put(v.data(), count, reuse);
    }

public:
    SceneWriter(void *buffer, Transfer &transfer) : dst(static_cast<uint8_t *>(buffer)), tx(transfer) {}
    bool write_camera(const RenderSettings &settings, const Camera &camera) {
        tx = {};
        return put(&settings) && put(&camera);
    }
    template<typename T>
    bool write_bake(const RenderSettings &settings, uint32_t prefix, const std::vector<T> &records) {
        // The first request appends to the staged snapshot. Subsequent requests
        // contain only settings and the receiver table, not even mesh descriptors.
        if (prefix < sizeof(settings) || prefix > MAX_SCENE_BYTES) return false;
        std::memcpy(dst, &settings, sizeof(settings));
        tx.bytes = prefix;
        remaining = MAX_SCENE_BYTES - prefix;
        return array(records);
    }
    bool write(SceneData &s, const SceneData &previous) {
        if (!write_camera(s.settings, s.camera) || !put(&s.world) || !array(s.materials) || !array(s.lights) ||
            !array(s.instances) || s.surfaces.size() > MAX_ITEMS || s.textures.size() > MAX_ITEMS) return false;
        const uint32_t surfaces = s.surfaces.size(), textures = s.textures.size();
        if (!put(&surfaces) || !put(&textures)) return false;
        for (uint32_t i = 0; i < surfaces; ++i) {
            auto &a = s.surfaces[i];
            uint32_t reuse = 0;
            if (i < previous.surfaces.size()) {
                const auto &b = previous.surfaces[i];
                if (a.mesh == b.mesh && a.surface == b.surface &&
                    same_array(a.geometry->vertices, b.geometry->vertices) &&
                    same_array(a.geometry->indices, b.geometry->indices)) {
                    a.geometry = b.geometry;
                    reuse = 1;
                }
            }
            if (!put(&a.mesh) || !put(&a.surface) || !put(&reuse) ||
                !array(a.geometry->vertices, reuse) || !array(a.geometry->indices, reuse)) return false;
            tx.meshes += !reuse;
        }
        for (uint32_t i = 0; i < textures; ++i) {
            auto &a = s.textures[i];
            uint32_t reuse = 0;
            if (i < previous.textures.size()) {
                const auto &b = previous.textures[i];
                if (a.id == b.id && a.width == b.width && a.height == b.height && same_array(*a.pixels, *b.pixels)) {
                    a.pixels = b.pixels;
                    reuse = 1;
                }
            }
            if (!put(&a.id) || !put(&a.width) || !put(&a.height) || !put(&reuse) ||
                !put(a.pixels->data(), a.pixels->size(), reuse)) return false;
            tx.textures += !reuse;
        }
        return true;
    }
};

class SceneReader {
    const uint8_t *src;
    size_t left;
    size_t budget = MAX_SCENE_BYTES;

    template<class T> bool get(T &out) {
        static_assert(std::is_trivially_copyable_v<T>);
        if (sizeof(T) > left || sizeof(T) > budget) return false;
        std::memcpy(&out, src, sizeof(T));
        src += sizeof(T);
        left -= sizeof(T);
        budget -= sizeof(T);
        return true;
    }
    template<class T> bool data(std::vector<T> &out, size_t count) {
        static_assert(std::is_trivially_copyable_v<T>);
        if (count > std::min(left, budget) / sizeof(T)) return false;
        const size_t bytes = count * sizeof(T);
        out.resize(count);
        if (bytes) std::memcpy(out.data(), src, bytes);
        src += bytes;
        left -= bytes;
        budget -= bytes;
        return true;
    }
    template<class T> bool table(std::vector<T> &out) {
        uint32_t count;
        return get(count) && count <= MAX_ITEMS && data(out, count);
    }
    template<size_t N> static bool finite(const std::array<float, N> &v) {
        return std::all_of(v.begin(), v.end(), [](float x) { return std::isfinite(x); });
    }

    bool header(RenderSettings &settings, Camera &c) {
        return left <= MAX_SCENE_BYTES && get(settings) && settings.valid() && get(c) &&
               finite(c.transform) && finite(c.offset) && c.projection <= Projection::Frustum &&
               c.near_clip > 0 && c.far_clip > c.near_clip && std::isfinite(c.far_clip) &&
               c.fov > 0 && c.fov < 3.141593f && c.size > 0 && std::isfinite(c.size);
    }

public:
    SceneReader(const void *buffer, uint32_t bytes) : src(static_cast<const uint8_t *>(buffer)), left(bytes) {}
private:
    bool read_records(const RenderSettings &settings, size_t instances, std::vector<BakeTarget> &targets,
                      BakeMode mode, std::vector<Vec3> *probes) {
        if (settings.output != Output::Combined || settings.denoise) return false;
        if (mode == BakeMode::Probes) {
            if (!probes || settings.width != 9 || !table(*probes) || probes->size() != settings.height) return false;
            for (const auto &position : *probes) if (!finite(position)) return false;
            return true;
        }
        if (mode == BakeMode::Directional && settings.frame_bytes() > SHARED_BYTES / 4) return false;
        if (!table(targets) || targets.empty() || targets.size() != instances) return false;
        const size_t pixels = size_t(settings.width) * settings.height;
        size_t available = pixels;
        for (const auto &t : targets) {
            if (!t.width && !t.height && !t.x && !t.y) continue;
            if (!t.width || !t.height || t.width > settings.width || t.height > settings.height ||
                t.x > settings.width - t.width || t.y > settings.height - t.height ||
                t.width * t.height > available) return false;
            available -= t.width * t.height;
        }
        return available != pixels;
    }
public:
    bool read_bake_update(SceneData &scene, std::vector<BakeTarget> &targets, BakeMode mode,
                          std::vector<Vec3> &probes) {
        RenderSettings settings;
        if (left > MAX_SCENE_BYTES || !get(settings) || !settings.valid() ||
            !read_records(settings, scene.instances.size(), targets, mode, &probes) || left) return false;
        scene.settings = settings;
        return true;
    }
    bool read_camera(SceneData &s) {
        RenderSettings settings;
        Camera camera;
        if (!header(settings, camera) || left || settings.output != Output::Combined) return false;
        s.settings = settings;
        s.camera = camera;
        return true;
    }
    bool read(SceneData &s, const SceneData &previous, std::vector<BakeTarget> *targets = nullptr,
              BakeMode mode = BakeMode::Lightmap, std::vector<Vec3> *probes = nullptr) {
        if (!header(s.settings, s.camera) || !get(s.world) ||
            !finite(s.world.color) || !finite(s.world.rotation) || !table(s.materials) ||
            !table(s.lights) || !table(s.instances)) return false;
        uint32_t surfaces, textures;
        if (!get(surfaces) || !get(textures) || surfaces > MAX_ITEMS || textures > MAX_ITEMS ||
            surfaces * 24 + textures * 20 > left) return false;
        for (const auto &obj : s.instances) {
            if (obj.surface >= surfaces || obj.material >= s.materials.size() || !finite(obj.transform) ||
                !obj.object_id || obj.object_id > MAX_ITEMS || !finite(obj.color)) return false;
        }
        for (const auto &light : s.lights) {
            if (light.kind > LightKind::Area || !finite(light.transform) || !finite(light.color) ||
                !finite(light.size) || !finite(Vec2{light.bake_direct,light.bake_indirect}) ||
                !finite(Vec4{light.energy,light.radius,light.angle,light.smooth})) return false;
        }
        s.surfaces.resize(surfaces);
        for (uint32_t i = 0; i < surfaces; ++i) {
            auto &surface = s.surfaces[i];
            uint32_t reuse, nv, ni;
            if (!get(surface.mesh) || !get(surface.surface) || !get(reuse) || reuse > 1 || !get(nv) || !nv) return false;
            if (reuse) {
                if (i >= previous.surfaces.size() || !get(ni)) return false;
                const auto &old = previous.surfaces[i];
                const size_t bytes = size_t(nv) * sizeof(Vertex) + size_t(ni) * sizeof(uint32_t);
                if (old.mesh != surface.mesh || old.surface != surface.surface || nv != old.geometry->vertices.size() ||
                    ni != old.geometry->indices.size() || bytes > budget) return false;
                budget -= bytes;
                surface.geometry = old.geometry;
            } else {
                auto mesh = std::make_shared<Geometry>();
                if (!data(mesh->vertices, nv) || !get(ni) || !ni || ni % 3 || !data(mesh->indices, ni)) return false;
                for (uint32_t index : mesh->indices) if (index >= nv) return false;
                for (const auto &v : mesh->vertices) {
                    if (!finite(v.position) || !finite(v.normal) || !finite(v.uv) || !finite(v.uv2) ||
                        !finite(v.color) || !finite(v.tangent)) return false;
                }
                surface.geometry = std::move(mesh);
            }
        }
        std::unordered_set<Id> ids;
        s.textures.resize(textures);
        for (uint32_t i = 0; i < textures; ++i) {
            auto &t = s.textures[i];
            uint32_t reuse;
            if (!get(t.id) || !t.id || !ids.insert(t.id).second || !get(t.width) || !get(t.height) ||
                !t.width || !t.height || !get(reuse) || reuse > 1) return false;
            const size_t count = size_t(t.width) * t.height;
            if (count > budget / sizeof(Vec4)) return false;
            if (reuse) {
                if (i >= previous.textures.size()) return false;
                const auto &old = previous.textures[i];
                if (t.id != old.id || t.width != old.width || t.height != old.height) return false;
                budget -= count * sizeof(Vec4);
                t.pixels = old.pixels;
            } else {
                auto pixels = std::make_shared<std::vector<Vec4>>();
                if (!data(*pixels, count)) return false;
                for (const auto &p : *pixels) if (!finite(p)) return false;
                t.pixels = std::move(pixels);
            }
        }
        if (targets && !read_records(s.settings, s.instances.size(), *targets, mode, probes)) return false;
        if (left || (s.world.panorama && !ids.count(s.world.panorama))) return false;
        for (const auto &m : s.materials) {
            if (!finite(m.base) || !finite(m.emission) || !finite(m.uv_scale) || !finite(m.uv_offset) ||
                !finite(Vec4{m.metallic,m.roughness,m.specular,m.normal_strength}) ||
                !finite(Vec4{m.coat,m.coat_roughness,m.anisotropy,m.transmission}) ||
                !finite(Vec3{m.ior,m.subsurface,m.alpha_cutoff}) || m.roughness_channel > 4 || m.metallic_channel > 4) return false;
            for (Id id : {m.base_map, m.normal_map, m.roughness_map, m.metallic_map, m.emission_map}) {
                if (id && !ids.count(id)) return false;
            }
        }
        return true;
    }
};
} // namespace gcrs
