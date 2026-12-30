#include "probes.h"

#include "scene_sync.h"

#include "scene/background.h"
#include "scene/camera.h"
#include "scene/integrator.h"
#include "scene/light.h"
#include "scene/object.h"
#include "scene/pass.h"
#include "scene/scene.h"
#include "session/buffers.h"
#include "session/output_driver.h"
#include "session/session.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <memory>
#include <numbers>

namespace gcrs {
namespace {
constexpr char PROBE_PASS[] = "Probe";
constexpr char CANCELLED[] = "Bake cancelled";

class ProbeOutput final : public ccl::OutputDriver {
 public:
  ProbeOutput(int width, int height) : width_(width), height_(height), pixels_(4 * width * height)
  {
    // The camera has translation only. Cycles' bottom-up equirectangular
    // raster runs from +pi to -pi in azimuth and pi to 0 in polar angle.
    constexpr double pi = std::numbers::pi;
    weights_.reserve(width * height);
    for (int row = 0; row < height; ++row) {
      const double theta = pi * (1.0 - (row + 0.5) / height);
      const double z = std::cos(theta);
      const double radius = std::sin(theta);
      // Fejer's first quadrature integrates over dz at the pixel centers.
      // Unlike midpoint sin(theta) weights it does not leak constant sky
      // into the second band. Godot stores 4 times the spherical mean.
      double weight = 1.0;
      for (int k = 1; 2 * k < height; ++k) {
        weight -= 2.0 * std::cos(2 * k * theta) / (4 * k * k - 1);
      }
      weight *= 4.0 / (width * height);
      for (int column = 0; column < width; ++column) {
        const double phi = pi * (1.0 - 2.0 * (column + 0.5) / width);
        const double x = radius * std::cos(phi);
        const double y = radius * std::sin(phi);
        // modules/lightmapper_rd/lm_compute.glsl, MODE_LIGHT_PROBES.
        weights_.push_back({float(weight * 0.282095),
                            float(weight * 0.488603 * y),
                            float(weight * 0.488603 * z),
                            float(weight * 0.488603 * x),
                            float(weight * 1.092548 * x * y),
                            float(weight * 1.092548 * y * z),
                            float(weight * 0.315392 * (3.0 * z * z - 1.0)),
                            float(weight * 1.092548 * x * z),
                            float(weight * 0.546274 * (x * x - y * y))});
      }
    }
  }

  void write_render_tile(const Tile &tile) override
  {
    written = tile.size.x == width_ && tile.size.y == height_ &&
              tile.get_pass_pixels(PROBE_PASS, 4, pixels_.data());
  }

  void project(Vec4 *output) const
  {
    double coefficients[9][3]{};
    for (size_t i = 0; i < weights_.size(); ++i) {
      for (int j = 0; j < 9; ++j) {
        for (int c = 0; c < 3; ++c) {
          coefficients[j][c] += double(weights_[i][j]) * pixels_[4 * i + c];
        }
      }
    }
    for (int j = 0; j < 9; ++j) {
      const double *rgb = coefficients[j];
      output[j] = {float(rgb[0]), float(rgb[1]), float(rgb[2]), 0.0f};
    }
  }

  bool written = false;

 private:
  const int width_, height_;
  std::vector<float> pixels_;
  std::vector<std::array<float, 9>> weights_;
};
}  // namespace

std::string bake_probes(const SceneData &data,
                        const std::vector<Vec3> &positions,
                        const ccl::DeviceInfo &device,
                        uint32_t samples,
                        Vec4 *output,
                        BakeControl &control)
{
  control.progress = 0;
  if (control.cancel) {
    return CANCELLED;
  }
  // Spend the ray budget on angular resolution first. Bound the reusable
  // panorama storage and spend any remaining budget on paths per pixel.
  const int height = std::clamp(int(std::ceil(std::sqrt(samples * 0.5))), 8, 128);
  const int width = 2 * height;
  ccl::BufferParams buffer;
  buffer.width = buffer.window_width = buffer.full_width = width;
  buffer.height = buffer.window_height = buffer.full_height = height;
  ccl::SessionParams params;
  params.device = params.denoise_device = device;
  params.background = true;
  params.use_auto_tile = false;
  params.use_resolution_divider = false;
  params.samples = 1 + (std::max(1u, samples) - 1) / (width * height);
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
  auto driver = std::make_unique<ProbeOutput>(width, height);
  ProbeOutput &panorama = *driver;
  session.set_output_driver(std::move(driver));

  auto &scene = *session.scene;
  SceneSync sync(BakeMode::Lightmap);
  sync.apply(scene, data);
  sync.set_bake_lights(scene, true);
  // Dynamic objects still receive direct analytic lighting at runtime. Keep
  // it on bounced paths only; the sky and emissive geometry remain visible.
  for (ccl::Object *object : scene.objects) {
    auto *geometry = object->get_geometry();
    if (geometry->is_light() && !static_cast<ccl::Light *>(geometry)->is_background_light()) {
      object->set_visibility(object->get_visibility() & ~ccl::PATH_RAY_VISIBILITY_CAMERA);
      object->tag_update(&scene);
    }
  }
  scene.background->set_transparent(false);
  const uint32_t bounces = std::max(1u, data.settings.bounces);
  scene.integrator->set_max_bounce(bounces);
  scene.integrator->set_max_diffuse_bounce(bounces);
  scene.integrator->set_use_denoise(false);
  scene.integrator->set_use_adaptive_sampling(false);
  scene.passes[0]->set_name(ccl::ustring(PROBE_PASS));
  scene.passes[0]->set_mode(ccl::PassMode::NOISY);

  auto &camera = *scene.camera;
  camera.set_camera_type(ccl::CAMERA_PANORAMA);
  camera.set_panorama_type(ccl::PANORAMA_EQUIRECTANGULAR);
  camera.set_full_width(width);
  camera.set_full_height(height);
  camera.set_screen_size(width, height);
  camera.compute_auto_viewplane();
  camera.set_nearclip(1e-5f);
  camera.set_farclip(std::numeric_limits<float>::max());

  for (size_t i = 0; i < positions.size(); ++i) {
    if (control.cancel) {
      return CANCELLED;
    }
    const Vec3 &p = positions[i];
    camera.set_matrix(ccl::transform_translate(p[0], p[1], p[2]));
    panorama.written = false;
    progress.reset_sample();
    progress.set_update_callback([&, i] {
      const double fraction = (i + progress.get_progress()) / positions.size();
      control.progress = std::min(9999u, uint32_t(fraction * 10000));
    });
    session.reset(params, buffer);
    session.start();
    session.wait();
    if (progress.get_error()) {
      return progress.get_error_message();
    }
    if (progress.get_cancel()) {
      return progress.get_cancel_message();
    }
    if (!panorama.written) {
      return "Cycles did not return the probe panorama";
    }
    panorama.project(output + 9 * i);
  }
  control.progress = 10000;
  return {};
}
}  // namespace gcrs
