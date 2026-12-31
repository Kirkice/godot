#include "calibration.h"
#include "scene_sync.h"
#include "../protocol/scene_io.h"

#include "device/device.h"
#include "frame_output.h"
#include "lightmap.h"
#include "probes.h"
#include "preview_display.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdio>
#include <future>
#include <memory>
#ifdef _WIN32
#  include <windows.h>
#  undef ERROR
#else
#include <poll.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace gcrs {
namespace {
#ifdef _WIN32
// One outstanding read can span several render updates. Keep a separate event
// for writes so progress notifications cannot wake the read.
class PipeOperation {
 public:
  explicit PipeOperation(HANDLE pipe) : pipe_(pipe)
  {
    io_.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
  }

  ~PipeOperation()
  {
    cancel();
    if (io_.hEvent) {
      CloseHandle(io_.hEvent);
    }
  }

  // Positive byte count, zero on timeout, negative on disconnect/error.
  int read(void *buffer, DWORD size, DWORD timeout)
  {
    if (!io_.hEvent) {
      return -1;
    }
    if (!pending_ && !ReadFile(pipe_, buffer, size, nullptr, &io_) &&
        GetLastError() != ERROR_IO_PENDING) {
      return -1;
    }
    return finish(timeout);
  }

  bool write(const Message &reply)
  {
    if (!io_.hEvent || (!WriteFile(pipe_, &reply, sizeof(reply), nullptr, &io_) &&
                        GetLastError() != ERROR_IO_PENDING)) {
      return false;
    }
    const int bytes = finish(2000);
    cancel(); // Drain a timed-out write before reply dies.
    return bytes == int(sizeof(reply));
  }

 private:
  HANDLE pipe_;
  OVERLAPPED io_{};
  bool pending_ = false;

  int finish(DWORD timeout)
  {
    pending_ = true;
    const DWORD result = WaitForSingleObject(io_.hEvent, timeout);
    if (result != WAIT_OBJECT_0) {
      return result == WAIT_TIMEOUT ? 0 : -1;
    }
    pending_ = false;
    DWORD bytes;
    return GetOverlappedResult(pipe_, &io_, &bytes, FALSE) && bytes ? int(bytes) : -1;
  }

  void cancel()
  {
    if (pending_) {
      CancelIoEx(pipe_, &io_);
      DWORD ignored;
      GetOverlappedResult(pipe_, &io_, &ignored, TRUE);
      pending_ = false;
    }
  }
};
#else
bool send_record(const Message &reply)
{
  const char *data = reinterpret_cast<const char *>(&reply);
  size_t left = sizeof(reply);
  while (left) {
    const ssize_t n = send(CONTROL_FD, data, left, 0);
    if (n < 0 && errno == EINTR) {
      continue;
    }
    if (n <= 0) {
      return false;
    }
    data += n;
    left -= n;
  }
  return true;
}

#endif

uint32_t device_id(const ccl::DeviceInfo &device)
{
  if (!device.meets_driver_requirement) {
    return 0;
  }
  switch (device.type) {
    case ccl::DEVICE_CPU: return CPU;
    case ccl::DEVICE_METAL: return METAL;
    case ccl::DEVICE_CUDA: return CUDA;
    case ccl::DEVICE_OPTIX: return OPTIX;
    default: return 0;
  }
}

bool same_topology(const SceneData &a, const SceneData &b)
{
  if (a.surfaces.size() != b.surfaces.size() || a.instances.size() != b.instances.size() ||
      a.lights.size() != b.lights.size() || a.materials.size() != b.materials.size() ||
      a.textures.size() != b.textures.size()) {
    return false;
  }
  for (size_t i = 0; i < a.surfaces.size(); ++i) {
    if (a.surfaces[i].geometry != b.surfaces[i].geometry) {
      return false;
    }
  }
  for (size_t i = 0; i < a.instances.size(); ++i) {
    if (a.instances[i].surface != b.instances[i].surface ||
        a.instances[i].material != b.instances[i].material) {
      return false;
    }
  }
  for (size_t i = 0; i < a.lights.size(); ++i) {
    if (a.lights[i].kind != b.lights[i].kind) {
      return false;
    }
  }
  return true;
}
// Only this control thread writes the stream. Cycles runs its own render thread.
// A FINISHED record transfers frame ownership until the next RENDER request.
class Service {
 public:
#ifdef _WIN32
  Service(float *frame, HANDLE pipe) : frame_(frame), pipe_(pipe), writer_(pipe) {}
#else
  explicit Service(float *frame) : frame_(frame) {}
#endif

  int run()
  {
    Message request;
#ifdef _WIN32
    PipeOperation reader(pipe_);
#endif
    size_t used = 0;
    while (true) {
      const int timeout = busy() ? (job_ && job_->display ? 8 : 40) : (!ready_ || used ? 10000 : -1);
#ifdef _WIN32
      const int n = reader.read(reinterpret_cast<char *>(&request) + used,
                                DWORD(sizeof(request) - used), DWORD(timeout));
      if (n < 0 || (!n && !busy())) {
        return 1;
      }
      if (n) {
#else
      pollfd socket{CONTROL_FD, POLLIN, 0};
      const int count = poll(&socket, 1, timeout);
      if (count < 0 && errno == EINTR) {
        continue;
      }
      if (count < 0 || (!count && !busy())) {
        return 1;
      }
      if (count) {
        const ssize_t n = recv(CONTROL_FD, reinterpret_cast<char *>(&request) + used,
                               sizeof(request) - used, 0);
        if (n < 0 && errno == EINTR) {
          continue;
        }
        if (n <= 0) {
          return n == 0 && !used ? 0 : 1;
        }
#endif
        used += n;
        if (used == sizeof(request)) {
          used = 0;
          if (!valid(request, session_ ? session_ : request.session)) {
            send_record(event(Type::ERROR, 0, "Invalid protocol version, session or record"));
            return 1;
          }
          if (request.type == Type::SHUTDOWN && session_) {
            cancel_job();
            return send_record(event(Type::BYE)) ? 0 : 1;
          }
          if (!dispatch(request)) {
            return 1;
          }
        }
      }
      if (busy() && !update()) {
        return 1;
      }
    }
  }

  ~Service() { cancel_job(); }

 private:
  float *frame_;
#ifdef _WIN32
  HANDLE pipe_;
  PipeOperation writer_;

  bool send_record(const Message &reply) { return writer_.write(reply); }
#endif
  uint64_t session_ = 0;
  bool ready_ = false;
  ccl::vector<ccl::DeviceInfo> devices_;
  uint64_t last_id_ = 0;
  uint64_t active_id_ = 0;
  uint32_t progress_ = 0;
  enum class State { Running, Pausing, Paused } state_ = State::Running;
  // Background sessions skip Cycles' viewport pause loop. Park at a progress
  // callback and acknowledge only once the render thread reaches it.
  std::atomic<State> offline_gate_{State::Running};
  uint64_t scene_id_ = 1, revision_ = 1;
  SceneData snapshot_;
  uint32_t bake_bytes_ = 0;
  bool bake_scene_ = false;
  std::unique_ptr<SceneSync> sync_;
  std::unique_ptr<RenderSession> idle_;
  std::unique_ptr<RenderSession> job_;
  FrameOutput *output_ = nullptr; // owned by job_
  bool outstanding_ = false;
  bool published_ = false;
  uint32_t target_samples_ = 0;
  BakeControl control_;
  std::future<std::string> bake_;

  bool busy() const { return job_ || bake_.valid(); }

  Message event(Type type, uint64_t job = 0, const char *reason = "") const
  {
    Message reply;
    reply.session = session_;
    reply.type = type;
    reply.job = job;
    if (job && job == active_id_) {
      reply.scene = scene_id_;
      reply.revision = revision_;
    }
    std::snprintf(reply.text, sizeof(reply.text), "%s", reason);
    return reply;
  }

  void park_preview()
  {
    if (job_->stop_preview()) {
      idle_ = std::move(job_);
    }
    else {
      cancel_job();
    }
  }

  void resume_offline()
  {
    if (offline_gate_.exchange(State::Running) == State::Paused) {
      offline_gate_.notify_all();
    }
  }

  void cancel_job()
  {
    if (bake_.valid()) {
      control_.cancel = true;
      bake_.get(); // Return buffer ownership before CANCELED or unmap.
    }
    if (job_) {
      // PathTrace::cancel may wait for the worker inside the progress callback.
      resume_offline();
      job_->cancel(true);
      job_.reset();
    }
  }

  bool reject(const Message &request, const char *reason)
  {
    Message failure = event(Type::FAILED, request.job, reason);
    failure.scene = request.scene;
    failure.revision = request.revision;
    return send_record(failure);
  }

  bool start_bake(const Message &request, const ccl::DeviceInfo &device)
  {
    SceneData incoming;
    std::vector<BakeTarget> targets;
    std::vector<Vec3> positions;
    const BakeMode mode = BakeMode(uint32_t(request.type) - uint32_t(Type::LIGHTMAP));
    const bool reuse = request.progress == REUSE_BAKE_SCENE;
    SceneReader reader(frame_, request.bytes);
    if (request.scene == 1 || (request.scene == scene_id_ && request.revision <= revision_) ||
        (request.progress && !reuse) ||
        (reuse ? !bake_scene_ || request.scene != scene_id_ || !reader.read_bake_update(snapshot_, targets, mode, positions) :
                 !reader.read(incoming, {}, &targets, mode, &positions))) {
      return reject(request, "Invalid bake scene or atlas rectangles");
    }
    if (!reuse) {
      idle_.reset();
      sync_.reset();
      snapshot_ = std::move(incoming);
      bake_scene_ = true;
    }
    scene_id_ = request.scene;
    revision_ = request.revision;
    active_id_ = request.job;
    progress_ = 0;
    control_.cancel = false;
    control_.progress = 0;
    bake_bytes_ = snapshot_.settings.frame_bytes() * (mode == BakeMode::Directional ? 4 : 1);
    bake_ = std::async(std::launch::async, [this, device, mode, samples = request.samples,
                                          positions = std::move(positions), targets = std::move(targets)] {
      auto *atlas = reinterpret_cast<Vec4 *>(frame_);
      std::fill_n(atlas, bake_bytes_ / sizeof(Vec4), Vec4{});
      if (mode == BakeMode::Probes) {
        return bake_probes(snapshot_, positions, device, samples, atlas, control_);
      }
      return bake_lightmap(snapshot_, targets, device, samples, atlas, control_, mode);
    });
    return send_record(event(Type::STARTED, active_id_, reuse ? "Reused bake scene" : "Uploaded bake scene"));
  }

  bool start_render(const Message &request, const ccl::DeviceInfo &device)
  {
    const bool calibration = request.scene == 1;
    const bool same_scene = !calibration && request.scene == scene_id_;
    const bool still_camera = request.type == Type::STILL_CAMERA;
    const bool camera_only = request.type == Type::VIEW_CAMERA || still_camera;
    const bool viewport = request.type == Type::VIEWPORT || request.type == Type::VIEW_CAMERA;
    if ((calibration && (viewport || request.bytes || request.revision != 1)) ||
        (same_scene && request.revision <= revision_) || (camera_only && !same_scene)) {
      return reject(request, "Invalid or stale scene snapshot");
    }

    SceneData incoming;
    SceneReader reader(frame_, request.bytes);
    if (camera_only) {
      if (!reader.read_camera(incoming) || (still_camera && !(incoming.settings == snapshot_.settings))) {
        return reject(request, "Invalid camera update");
      }
      snapshot_.camera = incoming.camera;
      snapshot_.settings = incoming.settings;
    }
    else if (calibration) {
      incoming.settings = CALIBRATION;
    }
    else {
      const SceneData empty;
      if (!reader.read(incoming, same_scene ? snapshot_ : empty) ||
          (viewport && incoming.settings.output != Output::Combined)) {
        return reject(request, "Invalid scene snapshot or viewport pass");
      }
    }

    bake_scene_ = false;
    // Only stopped sessions may be edited. A viewport reset reapplies all settings;
    // background jobs also depend on the original named output pass.
    const bool reuse = same_scene && idle_ && idle_->params.device == device &&
                       bool(idle_->display) == viewport &&
                       (viewport || snapshot_.settings == incoming.settings) &&
                       (camera_only || same_topology(snapshot_, incoming));
    if (!camera_only) {
      snapshot_ = std::move(incoming);
    }
    if (reuse) {
      job_ = std::move(idle_);
      job_->progress.reset();
    }
    else {
      sync_.reset();
      idle_.reset();
      job_ = std::make_unique<RenderSession>(device, request.samples, calibration, viewport);
      if (!calibration) {
        sync_ = std::make_unique<SceneSync>();
      }
    }
    if (camera_only && reuse) {
      sync_camera(*job_->scene, snapshot_);
    }
    else if (!calibration) {
      sync_->apply(*job_->scene, snapshot_);
    }
    scene_id_ = request.scene;
    revision_ = request.revision;
    active_id_ = request.job;
    progress_ = 0;
    state_ = State::Running;
    if (viewport) {
      job_->display->set_mapping(frame_);
    }
    job_->prepare(request.samples, snapshot_.settings);
    if (viewport) {
      outstanding_ = published_ = false;
      target_samples_ = request.samples;
    }
    else {
      offline_gate_ = State::Running;
      job_->progress.set_update_callback([this] {
        if (offline_gate_ == State::Pausing) {
          State expected = State::Pausing;
          if (offline_gate_.compare_exchange_strong(expected, State::Paused)) {
            offline_gate_.wait(State::Paused);
          }
        }
      });
      auto output = std::make_unique<FrameOutput>(frame_, snapshot_.settings);
      output_ = output.get();
      job_->set_output_driver(std::move(output));
    }
    job_->start();
    return send_record(event(Type::STARTED, active_id_, reuse ? "Updated" : "Built"));
  }
  bool dispatch(const Message &request)
  {
    if (!session_ && request.type == Type::HELLO && !request.job) {
      session_ = request.session;
      return send_record(event(Type::HELLO));
    }
    if (session_ && !ready_ && request.type == Type::CAPABILITIES && !request.job) {
      devices_ = ccl::Device::available_devices();
      // Wire IDs select the first supported adapter per backend, as in --render.
      uint32_t advertised = 0;
      for (const auto &device : devices_) {
        const uint32_t id = device_id(device);
        if (id && !(advertised & (1u << id))) {
          advertised |= 1u << id;
          Message reply = event(Type::DEVICE, 0, device.description.c_str());
          reply.device = id;
          if (!send_record(reply)) {
            return false;
          }
        }
      }
      ready_ = true;
      return send_record(event(Type::READY));
    }
    if (!ready_ || !request.job) {
      send_record(event(Type::ERROR, 0, "Expected HELLO, CAPABILITIES, then a job"));
      return false;
    }
    const bool bake = request.type >= Type::LIGHTMAP && request.type <= Type::PROBES;
    if (request.type == Type::RENDER || request.type == Type::VIEWPORT ||
        request.type == Type::VIEW_CAMERA || request.type == Type::STILL_CAMERA || bake) {
      if (request.job <= last_id_) {
        send_record(event(Type::ERROR, 0, "Job IDs must increase"));
        return false;
      }
      last_id_ = request.job;
      if (busy()) {
        return reject(request, "Renderer busy");
      }
      if (!request.samples || request.samples > MAX_SAMPLES) {
        return reject(request, "Invalid sample count");
      }
      for (const auto &device : devices_) {
        if (request.device && request.device == device_id(device)) {
          return bake ? start_bake(request, device) : start_render(request, device);
        }
      }
      return reject(request, "Device unavailable");
    }
    if (request.type != Type::PAUSE && request.type != Type::RESUME &&
        request.type != Type::CANCEL && request.type != Type::CONSUMED) {
      send_record(event(Type::ERROR, 0, "Unknown command"));
      return false;
    }
    // A command may cross the terminal event of its job on the stream.
    if (!busy() || request.job != active_id_ || request.scene != scene_id_ || request.revision != revision_) {
      return true;
    }
    if (bake_.valid()) {
      if (request.type != Type::CANCEL) {
        return true;
      }
      cancel_job();
      return send_record(event(Type::CANCELED, active_id_));
    }
    if (request.type == Type::CONSUMED) {
      outstanding_ = false;
      return true;
    }
    if (request.type == Type::CANCEL) {
      if (job_->display) {
        park_preview();
      }
      else {
        cancel_job();
      }
      return send_record(event(Type::CANCELED, active_id_));
    }
    if (request.type == Type::PAUSE) {
      if (job_->display) {
        job_->set_pause(true);
      }
      else if (state_ == State::Running) {
        offline_gate_ = State::Pausing;
      }
      state_ = State::Pausing;
      return true;
    }
    if (job_->display) {
      job_->set_pause(false);
    }
    else {
      resume_offline();
    }
    state_ = State::Running;
    return send_record(event(Type::RESUMED, active_id_));
  }

  bool update_preview()
  {
    if (!job_->is_session_thread_rendering() || job_->progress.get_error()) {
      Message failure = event(Type::FAILED, active_id_, job_->progress.get_error() ?
          job_->progress.get_error_message().c_str() : "Viewport render stopped unexpectedly");
      cancel_job();
      return send_record(failure);
    }
    ccl::string status, detail;
    job_->progress.get_status(status, detail);
    if (state_ == State::Pausing && status == "Rendering Paused") {
      state_ = State::Paused;
      return send_record(event(Type::PAUSED, active_id_));
    }
    if (outstanding_) {
      return true;
    }

    const bool done = status == "Rendering Done";
    Message preview = event(Type::PREVIEW, active_id_);
    if (job_->display->publish(preview, done)) {
      preview.progress = done ? 10000 : std::min(10000u, preview.samples * 10000 / target_samples_);
      outstanding_ = published_ = true;
      return send_record(preview);
    }
    if (!done) {
      return true;
    }
    // No newer display update and no borrowed frame: the final image was acknowledged.
    park_preview();
    if (!published_) {
      return send_record(event(Type::FAILED, active_id_, "Cycles returned no viewport image"));
    }
    Message reply = event(Type::FINISHED, active_id_);
    reply.progress = 10000;
    return send_record(reply);
  }

  bool update()
  {
    if (bake_.valid()) {
      if (bake_.wait_for(std::chrono::seconds(0)) != std::future_status::ready) {
        return report_progress(control_.progress.load());
      }
      const std::string error = bake_.get();
      if (!error.empty()) {
        return send_record(event(Type::FAILED, active_id_, error.c_str()));
      }
      Message reply = event(Type::FINISHED, active_id_);
      reply.bytes = bake_bytes_;
      reply.progress = 10000;
      return send_record(reply);
    }
    if (job_->display) {
      return update_preview();
    }
    if (!job_->is_session_thread_rendering()) {
      Message reply = event(Type::FINISHED, active_id_);
      if (job_->progress.get_error()) {
        reply = event(Type::FAILED, active_id_, job_->progress.get_error_message().c_str());
      }
      else if (!output_->complete) {
        reply = event(Type::FAILED, active_id_, "Cycles did not return the selected render pass");
      }
      else {
        reply.bytes = snapshot_.settings.frame_bytes();
        reply.progress = 10000;
        if (scene_id_ != 1) {
          idle_ = std::move(job_);
        }
      }
      job_.reset();
      return send_record(reply);
    }
    if (state_ == State::Paused) {
      return true;
    }
    if (state_ == State::Pausing && offline_gate_ == State::Paused) {
      state_ = State::Paused;
      return send_record(event(Type::PAUSED, active_id_));
    }
    return report_progress(uint32_t(job_->progress.get_progress() * 10000));
  }

  bool report_progress(uint32_t value)
  {
    if (value <= progress_) {
      return true;
    }
    progress_ = value;
    Message reply = event(Type::PROGRESS, active_id_);
    reply.progress = value;
    return send_record(reply);
  }
};
} // namespace

#ifdef _WIN32
int serve(uintptr_t control, uintptr_t mapping)
{
  HANDLE pipe = reinterpret_cast<HANDLE>(control);
  HANDLE shared = reinterpret_cast<HANDLE>(mapping);
  if (GetFileType(pipe) != FILE_TYPE_PIPE ||
      !SetHandleInformation(pipe, HANDLE_FLAG_INHERIT, 0)) {
    return 1;
  }
  void *frame = MapViewOfFile(shared, FILE_MAP_WRITE, 0, 0, SHARED_BYTES);
  CloseHandle(shared);
  if (!frame) {
    CloseHandle(pipe);
    return 1;
  }
  const int result = Service(static_cast<float *>(frame), pipe).run();
  UnmapViewOfFile(frame);
  CloseHandle(pipe);
  return result;
}
#else
int serve()
{
  const int one = 1;
  const timeval timeout{2, 0};
  struct stat info{};
  if (setsockopt(CONTROL_FD, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one)) ||
      setsockopt(CONTROL_FD, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout)) ||
      fstat(FRAME_FD, &info) || info.st_size != SHARED_BYTES) {
    std::fprintf(stderr, "Expected a control socket and shared frame/scene buffer\n");
    return 1;
  }
  void *frame = mmap(nullptr, SHARED_BYTES, PROT_READ | PROT_WRITE, MAP_SHARED, FRAME_FD, 0);
  close(FRAME_FD);
  if (frame == MAP_FAILED) {
    std::perror("mmap");
    return 1;
  }
  const int result = Service(static_cast<float *>(frame)).run();
  munmap(frame, SHARED_BYTES);
  close(CONTROL_FD);
  return result;
}
#endif
} // namespace gcrs
