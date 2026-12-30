#include "lightmap.h"

#include "scene_sync.h"
#include "shaders.h"

#include "scene/bake.h"
#include "scene/integrator.h"
#include "scene/object.h"
#include "scene/pass.h"
#include "session/buffers.h"
#include "session/output_driver.h"
#include "session/session.h"

#include <algorithm>
#include <bit>
#include <charconv>
#include <cmath>
#include <cstdlib>
#include <memory>
#include <string_view>

namespace gcrs {
namespace {
constexpr char LIGHT_PASS[] = "Lightmap";
constexpr char CANCELLED[] = "Bake cancelled";

// Each pair of opposed Lambert lobes measures a signed projection of the
// incident first moment M: max(t.w, 0) - max(-t.w, 0) = t.w. For t = N x axis
// the three differences give M x N. The ordinary bake supplies M.N, including
// exactly the same direct/indirect energy split as a non-directional bake.
void resolve_directional(Vec4 *pixel, size_t plane, const float *normal)
{
  using namespace ccl;
  const float3 n = safe_normalize(make_float3(normal[0], normal[1], normal[2]));
  Vec4 &y = pixel[plane], &z = pixel[2 * plane], &x = pixel[3 * plane];
  const float bias2 = BAKE_NORMAL_BIAS * BAKE_NORMAL_BIAS;
  const float3 scale = make_float3(std::sqrt(n.y * n.y + n.z * n.z + bias2),
                                   std::sqrt(n.z * n.z + n.x * n.x + bias2),
                                   std::sqrt(n.x * n.x + n.y * n.y + bias2));
  for (int k = 0; k < 3; ++k) {
    const float irradiance = (*pixel)[k];
    const float3 tangent = cross(n, scale * make_float3(x[k], y[k], z[k]));
    const float3 moment = tangent + n * irradiance;
    // Godot packs signed L1 relative to 4*L0. Match its single-light
    // coefficients while enforcing L0 + dot(N, L1) = irradiance for mixtures.
    const float denom = len(moment) + 4.0f * irradiance;
    const float weight = denom > 0 ? 4.0f * irradiance / denom : 0;
    (*pixel)[k] = irradiance * (1.0f - weight);
    x[k] = moment.x * weight;
    y[k] = moment.y * weight;
    z[k] = moment.z * weight;
  }
  x[3] = y[3] = z[3] = 1;
}

uint32_t bake_tile_size()
{
  if (const char *value = std::getenv("GCRS_TILE_SIZE")) {
    const char *end = value + std::string_view(value).size();
    uint32_t size;
    const auto result = std::from_chars(value, end, size);
    if (result.ec == std::errc{} && result.ptr == end && size && size <= MAX_DIMENSION) {
      return size;
    }
  }
  return 512;
}

// Sweep in row-major order. A triangle lives in just one pending bin: the next
// row it intersects, or the next column in this row. Even full-atlas triangles
// need only one link each, not a copy per tile. The first tile walks the mesh
// directly to seed the bins; single-tile targets need no bin storage.
class TileBins {
 public:
  static constexpr uint32_t END = UINT32_MAX;

  void reset(uint32_t side, BakeTarget target, size_t triangles)
  {
    side_ = side;
    if (target.width > side || target.height > side) {
      rows_.assign((target.height + side - 1) / side, END);
      columns_.assign((target.width + side - 1) / side, END);
      if (next_.size() < triangles) {
        next_.resize(triangles);
      }
    }
  }

  uint32_t take(uint32_t x, uint32_t y)
  {
    if (!x && !y) {
      return 0;
    }
    uint32_t &head = x ? columns_[x / side_] : rows_[y / side_];
    const uint32_t first = head;
    head = END;
    return first;
  }

  uint32_t next(uint32_t tri) const { return next_[tri]; }

  // Return true only if the current tile intersects the clipped UV bounds.
  bool schedule(uint32_t tri, uint32_t right, uint32_t bottom,
                uint32_t x0, uint32_t y0, uint32_t x1, uint32_t y1)
  {
    if (x0 >= x1 || y0 >= y1) {
      return false;
    }
    if (y0 >= bottom) {
      push(rows_[y0 / side_], tri);
      return false;
    }
    if (x0 >= right) {
      push(columns_[x0 / side_], tri);
      return false;
    }
    if (x1 > right) {
      push(columns_[right / side_], tri);
    }
    else if (y1 > bottom) {
      push(rows_[bottom / side_], tri);
    }
    return true;
  }

 private:
  void push(uint32_t &head, uint32_t tri)
  {
    next_[tri] = head;
    head = tri;
  }

  uint32_t side_;
  std::vector<uint32_t> rows_, columns_, next_;
};

// Cycles' kernel adds the active mesh's primitive offset and converts Blender's
// weights (A, B, 1-A-B) to its own convention.
class BakeOutput final : public ccl::OutputDriver {
 public:
  BakeOutput(Vec4 *atlas, const RenderSettings &settings, BakeControl &control, ccl::Progress &progress)
      : atlas_(atlas), stride_(settings.width), plane_(size_t(settings.width) * settings.height),
        control_(control), progress_(progress)
  {
  }

  // Retain UV inputs across lighting/lobe passes only when the complete set
  // fits in one tile's pixel budget. Otherwise recycle differentials for I/O.
  void cache_pixels(size_t count)
  {
    primitives_.resize(3 * count);
    differentials_.resize(4 * count);
  }

  bool prepare(const Geometry &mesh, BakeTarget target, BakeTarget tile,
               TileBins &bins, size_t offset, uint32_t phase)
  {
    target_ = tile;
    mesh_ = &mesh;
    written = false;
    const uint32_t left = tile.x - target.x, top = tile.y - target.y;
    const uint32_t right = left + tile.width, bottom = top + tile.height;
    uint32_t pending = bins.take(left, top);
    if (pending == TileBins::END) {
      return false;
    }
    const uint32_t count = tile.width * tile.height;
    if (differentials_.empty()) {
      if (primitives_.size() < 3 * count) {
        primitives_.resize(3 * count);
        scratch_.resize(4 * count);
      }
      primitive_ = primitives_.data();
      differential_ = scratch_.data();
    }
    else {
      primitive_ = primitives_.data() + 3 * offset;
      differential_ = differentials_.data() + 4 * offset;
      if (scratch_.size() < 3 * count) {
        scratch_.resize(3 * count);
      }
      if (phase) {
        return true;  // All cached targets had coverage in phase zero.
      }
    }
    for (uint32_t p = 0; p < count; ++p) {
      primitive_[3 * p + 2] = std::bit_cast<float>(-1);
    }

    bool covered = false;
    while (pending != TileBins::END) {
      if (control_.cancel) {
        return false;
      }
      const uint32_t tri = pending;
      const size_t i = size_t(tri) * 3;
      // Read the link before schedule() moves this triangle into another bin.
      pending = left || top ? bins.next(tri) :
                i + 3 < mesh.indices.size() ? tri + 1 : TileBins::END;
      const Vec2 &a = mesh.vertices[mesh.indices[i]].uv2;
      const Vec2 &b = mesh.vertices[mesh.indices[i + 1]].uv2;
      const Vec2 &c = mesh.vertices[mesh.indices[i + 2]].uv2;
      const double ax = double(a[0]) * target.width, ay = double(a[1]) * target.height;
      const double bx = double(b[0]) * target.width, by = double(b[1]) * target.height;
      const double cx = double(c[0]) * target.width, cy = double(c[1]) * target.height;
      const double det = (ax - cx) * (by - cy) - (ay - cy) * (bx - cx);
      if (det == 0) {
        continue;
      }
      // Clip in floating point before converting potentially out-of-range UVs.
      const auto bound = [](double edge, uint32_t extent) {
        return uint32_t(std::clamp(edge, 0.0, double(extent)));
      };
      const uint32_t x0 = bound(std::min({ax, bx, cx}), target.width);
      const uint32_t x1 = bound(std::ceil(std::max({ax, bx, cx})), target.width);
      const uint32_t y0 = bound(std::min({ay, by, cy}), target.height);
      const uint32_t y1 = bound(std::ceil(std::max({ay, by, cy})), target.height);
      if (!bins.schedule(tri, right, bottom, x0, y0, x1, y1)) {
        continue;
      }
      // Derivatives and sample centers stay in full target coordinates.
      const double dudx = (by - cy) / det, dudy = (cx - bx) / det;
      const double dvdx = (cy - ay) / det, dvdy = (ax - cx) / det;
      for (uint32_t y = std::max(top, y0); y < std::min(bottom, y1); ++y) {
        if (control_.cancel) {
          return false;
        }
        for (uint32_t x = std::max(left, x0); x < std::min(right, x1); ++x) {
          const double dx = x + 0.5 - cx, dy = y + 0.5 - cy;
          const double u = dx * dudx + dy * dudy;
          const double v = dx * dvdx + dy * dvdy;
          // Include shared edges despite roundoff; a single primitive wins ties.
          if (u < -1e-9 || v < -1e-9 || u + v > 1.0 + 1e-9) {
            continue;
          }
          const uint32_t p = (y - top) * tile.width + (x - left);
          // Bins can change visitation order. Match the original last-triangle
          // winner on shared edges and overlapping UVs.
          if (std::bit_cast<int>(primitive_[3 * p + 2]) > int(tri)) {
            continue;
          }
          primitive_[3 * p] = float(std::max(0.0, u));
          primitive_[3 * p + 1] = float(std::max(0.0, v));
          primitive_[3 * p + 2] = std::bit_cast<float>(tri);
          differential_[4 * p] = float(dudx);
          differential_[4 * p + 1] = float(dudy);
          differential_[4 * p + 2] = float(dvdx);
          differential_[4 * p + 3] = float(dvdy);
          covered = true;
        }
      }
    }
    return covered;
  }

  bool read_render_tile(const Tile &tile) override
  {
    if (tile.size.x != int(target_.width) || tile.size.y != int(target_.height) ||
        !tile.set_pass_pixels("BakePrimitive", 3, primitive_) ||
        !tile.set_pass_pixels("BakeDifferential", 4, differential_)) {
      progress_.set_error("Cycles could not load bake primitives and differentials");
      return false;
    }
    // Pass setters copy their input. Absolute atlas indices keep samples
    // distinct across meshes and independent of tile size.
    for (uint32_t y = 0; y < target_.height; ++y) {
      const uint32_t row = (target_.y + y) * stride_ + target_.x;
      for (uint32_t x = 0; x < target_.width; ++x) {
        scratch_[y * target_.width + x] = std::bit_cast<float>(row + x);
      }
    }
    if (!tile.set_pass_pixels("BakeSeed", 1, scratch_.data())) {
      progress_.set_error("Cycles could not load bake seeds");
      return false;
    }
    return true;
  }

  void write_render_tile(const Tile &tile) override
  {
    if (progress_.get_cancel()) {
      return;
    }
    if (!tile.get_pass_pixels(LIGHT_PASS, 3, scratch_.data())) {
      progress_.set_error("Cycles could not read the bake pass");
      return;
    }
    for (uint32_t y = 0; y < target_.height; ++y) {
      if (control_.cancel) {
        return;
      }
      Vec4 *row = atlas_ + plane_ * layer + (target_.y + y) * stride_ + target_.x;
      for (uint32_t x = 0; x < target_.width; ++x) {
        const uint32_t index = 3 * (y * target_.width + x);
        if (std::bit_cast<int>(primitive_[index + 2]) == -1) {
          continue;
        }
        if (visibility) {
          // Identical sun disk and texel samples with/without occlusion cancel
          // the cosine response, MIS weights and normalization of the emitter.
          const float reference = row[x][0];
          const float value = reference > 0 ?
                                  std::clamp(scratch_[index] / reference, 0.0f, 1.0f) : 0.0f;
          row[x][0] = row[x][1] = row[x][2] = value;
        }
        else {
          for (uint32_t k = 0; k < 3; ++k) {
            row[x][k] += sign * scratch_[index + k];
          }
        }
        row[x][3] = 1.0f;
        if (resolve) {
          // PASS_NORMAL includes the tilted BSDF lobe. Use the original
          // interpolated receiver normal at this texel, not the last lobe.
          const uint32_t tri = 3 * std::bit_cast<uint32_t>(primitive_[index + 2]);
          const float u = primitive_[index], v = primitive_[index + 1];
          const Vec3 &a = mesh_->vertices[mesh_->indices[tri]].normal;
          const Vec3 &b = mesh_->vertices[mesh_->indices[tri + 1]].normal;
          const Vec3 &c = mesh_->vertices[mesh_->indices[tri + 2]].normal;
          Vec3 normal;
          for (int k = 0; k < 3; ++k) {
            normal[k] = u * a[k] + v * b[k] + (1 - u - v) * c[k];
          }
          resolve_directional(row + x - plane_ * layer, plane_, normal.data());
        }
      }
    }
    written = true;
  }

  bool written = false;
  uint32_t layer = 0;
  float sign = 1;
  bool resolve = false;
  bool visibility = false;

 private:
  Vec4 *atlas_;
  uint32_t stride_;
  size_t plane_;
  BakeControl &control_;
  ccl::Progress &progress_;
  BakeTarget target_{};
  const Geometry *mesh_ = nullptr;
  std::vector<float> primitives_, differentials_, scratch_;
  float *primitive_ = nullptr;
  float *differential_ = nullptr;
};
}  // namespace

std::string bake_lightmap(const SceneData &data,
                          const std::vector<BakeTarget> &targets,
                          const ccl::DeviceInfo &device,
                          uint32_t samples,
                          Vec4 *atlas,
                          BakeControl &control,
                          BakeMode mode)
{
  control.progress = 0;
  if (control.cancel) {
    return CANCELLED;
  }
  const bool directional = mode == BakeMode::Directional;
  const bool mask = mode == BakeMode::Shadowmask;
  const Light *sun = nullptr;
  if (mask) {
    for (const Light &light : data.lights) {
      if (light.kind == LightKind::Sun && light.bake_direct == 0) {
        sun = &light;
        break;
      }
    }
    if (!sun) {
      return "Shadowmask requires a non-static directional light";
    }
  }
  ccl::SessionParams params;
  params.device = params.denoise_device = device;
  params.background = true;
  params.use_auto_tile = false;
  params.use_resolution_divider = false;
  params.samples = samples;
  ccl::Session session(params, ccl::SceneParams());
  auto &progress = session.progress;
  if (progress.get_error()) {
    return progress.get_error_message();
  }
  progress.set_cancel_callback([&] {
    if (control.cancel) {
      progress.set_cancel(CANCELLED);
    }
  });
  auto driver = std::make_unique<BakeOutput>(atlas, data.settings, control, progress);
  BakeOutput &output = *driver;
  session.set_output_driver(std::move(driver));

  const bool lightmap = mode == BakeMode::Lightmap || directional || mask;
  const bool combined = mode == BakeMode::FullCombined;
  auto &scene = *session.scene;
  scene.bake_manager->set_baking(&scene, true);
  scene.bake_manager->set_use_seed(true);
  // Cycles derives the outgoing direction from the camera position for
  // perspective and from its axis for orthographic, without projecting an image.
  scene.bake_manager->set_use_camera(combined);
  SceneSync sync(mode);
  sync.apply(scene, data);
  const uint32_t bounces = mask ? 0 : data.settings.bounces;
  auto *integrator = scene.integrator;
  integrator->set_max_bounce(bounces);
  integrator->set_max_diffuse_bounce(bounces);
  integrator->set_use_denoise(false);
  integrator->set_use_adaptive_sampling(false);
  if (!lightmap) {
    integrator->set_max_glossy_bounce(bounces);
    integrator->set_max_transmission_bounce(bounces);
    integrator->set_max_volume_bounce(bounces);
  }
  // Both surface modes use the film's default Combined pass to retain
  // emission. Cycles filters glossy/transmission only at the first hit, so
  // even FullDiffuse keeps the original materials on indirect paths.
  integrator->set_use_glossy(combined);
  integrator->set_use_transmission(combined);
  integrator->set_use_emission(true);
  auto *pass = lightmap ? scene.create_node<ccl::Pass>() : scene.passes[0];
  pass->set_name(ccl::ustring(LIGHT_PASS));
  pass->set_mode(ccl::PassMode::NOISY);
  pass->set_include_albedo(true);

  // When light powers agree, Cycles can sum both diffuse passes in one trace.
  // Otherwise batch all targets by light configuration to avoid rebuilding the
  // light distribution for each mesh. Never request indirect at zero bounces.
  const bool split = lightmap && bounces &&
                     std::ranges::any_of(data.lights, [](const Light &light) {
                       return light.bake_direct != light.bake_indirect;
                     });
  const uint32_t side = bake_tile_size();
  bool single_tiles = true;
  uint64_t total = 0;
  for (const BakeTarget &target : targets) {
    total += target.width * target.height;
    single_tiles &= target.width <= side && target.height <= side;
  }
  const uint32_t lighting_passes = split ? 2 : 1;
  // Ordinary response and six signed tangent lobes, accumulated in-place.
  const uint32_t phases = directional ? 7 * lighting_passes : mask ? 2 : lighting_passes;
  if (phases > 1 && single_tiles && total <= size_t(side) * side) {
    output.cache_pixels(total);
  }
  total *= phases;
  uint64_t done = 0;
  TileBins bins;
  ccl::Object *active = nullptr;
  for (uint32_t phase = 0; phase < phases; ++phase) {
    if (control.cancel) {
      return CANCELLED;
    }
    const uint64_t phase_start = done;
    const bool direct = phase % lighting_passes == 0;
    const bool indirect = bounces && (!split || !direct);
    if (mask) {
      output.visibility = phase == 1;
      sync.set_shadow_light(scene, *sun, !output.visibility);
      pass->set_type(ccl::PASS_DIFFUSE_DIRECT);
    }
    else if (lightmap) {
      output.resolve = directional && phase + 1 == phases;
      const uint32_t lobe = phase / lighting_passes;
      if (lobe && direct) {
        // Storage order is Y, Z, X, as in Godot's lightmap shader.
        output.layer = 1 + (lobe - 1) / 2;
        output.sign = lobe % 2 ? 1.0f : -1.0f;
        Vec3 axis{};
        axis[output.layer % 3] = output.sign;
        sync.set_bake_axis(scene, data, axis);
      }
      if (split || phase == 0) {
        sync.set_bake_lights(scene, !direct);
      }
      pass->set_type(!direct ? ccl::PASS_DIFFUSE_INDIRECT :
                     indirect ? ccl::PASS_DIFFUSE : ccl::PASS_DIFFUSE_DIRECT);
    }
    scene.film->tag_modified();
    integrator->set_use_direct_light(direct);
    integrator->set_use_indirect_light(indirect);
    integrator->tag_update(&scene, ccl::Integrator::UPDATE_ALL);
    for (size_t i = 0; i < targets.size(); ++i) {
      const BakeTarget &target = targets[i];
      if (!target.width) {
        continue;  // Non-receiver; still present for shadows and bounces.
      }
      const Geometry &mesh = *data.surfaces[data.instances[i].surface].geometry;
      if (active != sync.instance(i)) {
        if (active) {
          active->set_is_bake_target(false);
        }
        active = sync.instance(i);
        active->set_is_bake_target(true);
        scene.bake_manager->tag_update();
      }

      bins.reset(side, target, mesh.indices.size() / 3);
      bool covered = false;
      ccl::BufferParams buffer;
      buffer.full_width = target.width;
      buffer.full_height = target.height;
      for (uint32_t y = 0; y < target.height; y += side) {
        for (uint32_t x = 0; x < target.width; x += side) {
          if (control.cancel) {
            return CANCELLED;
          }
          const BakeTarget tile{target.x + x, target.y + y,
                                std::min(side, target.width - x),
                                std::min(side, target.height - y)};
          const uint32_t area = tile.width * tile.height;
          if (!output.prepare(mesh, target, tile, bins, done - phase_start, phase)) {
            if (control.cancel) {
              return CANCELLED;
            }
            done += area;  // Empty tile: leave the cleared atlas untouched.
            continue;
          }
          covered = true;
          buffer.full_x = x;
          buffer.full_y = y;
          buffer.width = buffer.window_width = tile.width;
          buffer.height = buffer.window_height = tile.height;
          progress.reset_sample();
          progress.set_update_callback([&, done, area, total] {
            const double fraction = (done + area * progress.get_progress()) / total;
            control.progress = std::min(9999u, uint32_t(fraction * 10000));
          });
          session.reset(params, buffer);
          session.start();
          session.wait();
          if (control.cancel) {
            return CANCELLED;
          }
          if (progress.get_error()) {
            return progress.get_error_message();
          }
          if (progress.get_cancel()) {
            return progress.get_cancel_message();
          }
          if (!output.written) {
            return "Cycles did not return a bake tile";
          }
          done += area;
        }
      }
      if (!covered) {
        return "No UV2 texel centers covered on bake target " + std::to_string(i);
      }
    }
  }
  control.progress = 10000;
  return {};
}
}  // namespace gcrs
