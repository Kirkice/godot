#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <iterator>
#include <string_view>
#include <vector>

#include <OpenImageIO/imageio.h>

#include "device/device.h"
#include "integrator/path_trace.h"
#include "preview_display.h"
#include "scene/background.h"
#include "scene/camera.h"
#include "scene/integrator.h"
#include "scene/mesh.h"
#include "scene/object.h"
#include "scene/pass.h"
#include "scene/scene.h"
#include "scene/shader.h"
#include "scene/shader_graph.h"
#include "scene/shader_nodes.h"
#include "session/buffers.h"
#include "session/output_driver.h"
#include "calibration.h"
#include "util/log.h"
#include "util/path.h"
#include "util/transform.h"

namespace {
using namespace ccl;
constexpr int size_px = gcrs::CALIBRATION.width;
constexpr int samples = 128;

// Indexed by the wire Output enum. Film adds the Combined pass and any utility
// passes (e.g. diffuse color for Diffuse Direct) needed to resolve the result.
constexpr PassType pass_types[] = {
    PASS_COMBINED,
    PASS_DIFFUSE_DIRECT, PASS_DIFFUSE_INDIRECT,
    PASS_GLOSSY_DIRECT, PASS_GLOSSY_INDIRECT,
    PASS_TRANSMISSION_DIRECT, PASS_TRANSMISSION_INDIRECT,
    PASS_EMISSION, PASS_BACKGROUND, PASS_AO,
    PASS_DEPTH, PASS_NORMAL, PASS_POSITION, PASS_OBJECT_ID, PASS_MATERIAL_ID,
    PASS_DENOISING_ALBEDO, PASS_DENOISING_NORMAL,
};
static_assert(std::size(pass_types) == static_cast<size_t>(gcrs::Output::Count));

// M0 renders one full-frame tile. Keep the film linear and flip rows once for EXR.
class ExrOutput final : public OutputDriver {
 public:
  explicit ExrOutput(const char *path) : path_(path) {}
  bool written = false;

  void write_render_tile(const Tile &tile) override
  {
    if (!(tile.size == tile.full_size)) {
      return;
    }
    const int width = tile.size.x, height = tile.size.y;
    std::vector<float> pixels(size_t(width) * height * 4);
    if (!tile.get_pass_pixels(gcrs::PASS_NAME, 4, pixels.data())) {
      std::fprintf(stderr, "Missing Combined pass\n");
      return;
    }
    auto file = OIIO::ImageOutput::create(path_);
    if (!file || !file->open(path_, OIIO::ImageSpec(width, height, 4, OIIO::TypeDesc::FLOAT))) {
      std::fprintf(stderr, "Cannot open %s for writing\n", path_);
      return;
    }
    const OIIO::stride_t row = width * 4 * sizeof(float);
    const bool ok = file->write_image(OIIO::TypeDesc::FLOAT,
                                      pixels.data() + (height - 1) * width * 4,
                                      OIIO::AutoStride, -row);
    written = file->close() && ok;
    if (!written) {
      std::fprintf(stderr, "EXR write failed: %s\n", file->geterror().c_str());
    }
  }

 private:
  const char *path_;
};

void add_quad(Scene &scene, const float3 color, const packed_float3 (&vertices)[4])
{
  auto graph = make_unique<ShaderGraph>();
  auto *diffuse = graph->create_node<DiffuseBsdfNode>();
  diffuse->set_color(color);
  graph->connect(diffuse->output("BSDF"), graph->output()->input("Surface"));
  auto *shader = scene.create_node<Shader>();
  shader->set_graph(std::move(graph));
  shader->tag_update(&scene);

  auto *mesh = scene.create_node<Mesh>();
  array<Node *> materials;
  materials.push_back_slow(shader);
  mesh->set_used_shaders(materials);
  mesh->resize_mesh(4, 2);
  std::copy_n(vertices, 4, mesh->get_position_for_write());
  const int indices[] = {0, 1, 2, 0, 2, 3};
  std::copy_n(indices, 6, mesh->get_triangles().data());
  std::ranges::fill(mesh->get_shader(), 0);
  std::ranges::fill(mesh->get_smooth(), false);
  mesh->tag_triangles_modified();
  mesh->tag_shader_modified();
  mesh->tag_smooth_modified();
  auto *object = scene.create_node<Object>();
  object->set_geometry(mesh);
  object->set_tfm(transform_identity());
}

void build_scene(Scene &scene)
{
  auto *camera = scene.camera;
  camera->set_full_width(size_px);
  camera->set_full_height(size_px);
  camera->set_fov(2.0f * std::atan(0.5f));
  // Cycles looks down local +Z, Blender's camera looks down -Z.
  camera->set_matrix(transform_translate(make_float3(0, 0, 4)) *
                     transform_scale(make_float3(1, 1, -1)));
  camera->compute_auto_viewplane();

  auto world = make_unique<ShaderGraph>();
  auto *sky = world->create_node<BackgroundNode>();
  sky->set_color(make_float3(1, 1, 1));
  sky->set_strength(1.0f);
  world->connect(sky->output("Background"), world->output()->input("Surface"));
  scene.default_background->set_graph(std::move(world));
  scene.default_background->tag_update(&scene);

  // An offset tilted card casts a soft shadow and bounces red onto the receiver.
  add_quad(scene, make_float3(0.6f, 0.6f, 0.6f),
           {make_float3(-3, -3, 0), make_float3(3, -3, 0),
            make_float3(3, 3, 0), make_float3(-3, 3, 0)});
  add_quad(scene, make_float3(0.8f, 0.1f, 0.05f),
           {make_float3(-1, -0.4f, 0.25f), make_float3(0.4f, -0.4f, 0.25f),
            make_float3(0.4f, 0.8f, 1), make_float3(-1, 0.8f, 1)});
}

SessionParams render_params(const DeviceInfo &device, uint32_t sample_count, bool viewport)
{
  SessionParams settings;
  settings.device = device;
  settings.denoise_device = device;
  settings.background = !viewport;
  settings.use_resolution_divider = false;
  settings.use_auto_tile = false;
  settings.samples = sample_count;
  return settings;
}
} // namespace

gcrs::RenderSession::RenderSession(const ccl::DeviceInfo &info, uint32_t sample_count,
                                   bool calibration, bool viewport)
    : Session(render_params(info, sample_count, viewport), ccl::SceneParams())
{
  if (calibration) {
    build_scene(*scene);
  }
  if (viewport) {
    auto driver = std::make_unique<PreviewDisplay>(render_scheduler_);
    display = driver.get();
    set_display_driver(std::move(driver));
  }
}

bool gcrs::RenderSession::stop_preview()
{
  // Session::cancel permanently unregisters a Metal device from compilation.
  // Stop only the render loop, never interrupting a scene upload. Wait for the
  // thread to park before changing any scene nodes, progress or display state.
  {
    const ccl::thread_scoped_lock scene_lock(scene->mutex);
    const ccl::thread_scoped_lock reset_lock(delayed_reset_.mutex);
    if (delayed_reset_.do_reset || scene->need_reset(false)) {
      // No committed scene yet, or Cycles released its lock during kernel loading.
      return false;
    }
    path_trace_->cancel();
    progress.set_cancel("Viewport stopped");
    const ccl::thread_scoped_lock pause_lock(pause_mutex_);
    pause_ = false;
  }
  pause_cond_.notify_all();
  wait();
  return !progress.get_error();
}

void gcrs::RenderSession::prepare(uint32_t sample_count, const RenderSettings &settings)
{
  scene->background->set_transparent(settings.transparent != 0);
  auto *integrator = scene->integrator;
  integrator->set_max_bounce(settings.bounces);
  integrator->set_max_diffuse_bounce(settings.bounces);
  integrator->set_max_glossy_bounce(settings.bounces);
  integrator->set_max_transmission_bounce(settings.bounces);
  integrator->set_max_volume_bounce(settings.bounces);
  integrator->set_use_adaptive_sampling(settings.noise_threshold > 0);
  integrator->set_adaptive_threshold(settings.noise_threshold);

  // Cycles always denoises the last sample, even below denoise_start_sample.
  constexpr uint32_t start_sample = 3;
  const bool denoise = settings.denoise && settings.output == Output::Combined &&
                       (!display || sample_count >= start_sample);
  integrator->set_use_denoise(denoise);
  if (denoise) {
    integrator->set_denoiser_type(ccl::DENOISER_OPENIMAGEDENOISE);
    integrator->set_denoise_use_gpu(params.device.type != ccl::DEVICE_CPU);
    if (display) {
      integrator->set_denoise_start_sample(start_sample);
    }
    integrator->set_denoiser_passes(ccl::DENOISER_PASS_ALBEDO | ccl::DENOISER_PASS_NORMAL);
  }

  if (display) {
    // Film manages the viewport Combined pass and its denoised variant.
    display->prepare(settings);
  }
  else if (!ccl::Pass::find(scene->passes, PASS_NAME)) {
    auto *pass = scene->create_node<ccl::Pass>();
    pass->set_type(pass_types[static_cast<size_t>(settings.output)]);
    pass->set_mode(denoise ? ccl::PassMode::DENOISED : ccl::PassMode::NOISY);
    pass->set_name(ccl::ustring(PASS_NAME));
  }

  auto session_params = params;
  session_params.samples = sample_count;
  ccl::BufferParams buffer;
  buffer.width = buffer.full_width = settings.width;
  buffer.height = buffer.full_height = settings.height;
  reset(session_params, buffer);
}

namespace {
int render(const DeviceInfo &device, const char *path)
{
  gcrs::RenderSession session(device, samples, true, false);
  session.prepare(samples, gcrs::CALIBRATION);
  auto output = make_unique<ExrOutput>(path);
  const auto *result = output.get();
  session.set_output_driver(std::move(output));
  session.start();
  session.wait();
  if (session.progress.get_error()) {
    std::fprintf(stderr, "%s\n", session.progress.get_error_message().c_str());
    return 1;
  }
  if (!result->written) {
    std::fprintf(stderr, "No complete frame written\n");
    return 1;
  }
  std::printf("%s: %s, %d x %d, %d spp -> %s\n", ccl::Device::string_from_type(device.type).c_str(),
              device.description.c_str(), size_px, size_px, samples, path);
  return 0;
}
}  // namespace

int main(int argc, char **argv)
{
  using namespace ccl;
  log_init(nullptr);
  path_init();
#ifdef _WIN32
  if (argc == 4 && std::string_view(argv[1]) == "--serve") {
    uintptr_t handles[2];
    for (int i = 0; i < 2; ++i) {
      const std::string_view value(argv[i + 2]);
      const char *end = value.data() + value.size();
      const auto parsed = std::from_chars(value.data(), end, handles[i]);
      if (parsed.ec != std::errc{} || parsed.ptr != end || !handles[i]) {
        return 2;
      }
    }
    return gcrs::serve(handles[0], handles[1]);
  }
#else
  if (argc == 2 && std::string_view(argv[1]) == "--serve") {
    return gcrs::serve();
  }
#endif
  const bool list = argc == 2 && std::string_view(argv[1]) == "--list-devices";
  if (!list && (argc != 4 || std::string_view(argv[1]) != "--render" ||
                std::filesystem::path(argv[3]).extension() != ".exr")) {
    std::fprintf(stderr, "Usage: %s --list-devices | --render CPU|METAL|CUDA|OPTIX output.exr\n", argv[0]);
    return 2;
  }
  for (const auto &device : ccl::Device::available_devices()) {
    const auto type = ccl::Device::string_from_type(device.type);
    if (list) {
      std::printf("%s\t%s%s\n", type.c_str(), device.description.c_str(),
                  device.meets_driver_requirement ? "" : " (unsupported driver)");
    }
    else if (type == argv[2] && device.meets_driver_requirement) {
      return render(device, argv[3]);
    }
  }
  if (!list) {
    std::fprintf(stderr, "No supported device: %s\n", argv[2]);
    return 1;
  }
  return 0;
}
