#pragma once

#include "integrator/render_scheduler.h"
#include "session/display_driver.h"
#include "../protocol/gcrs.h"
#include "../protocol/render.h"

#include <mutex>

namespace gcrs {
// The mapping fits two half-float frames. Cycles writes directly into the free
// slot while the editor holds the other. Only publication exchanges ownership.
class PreviewDisplay final : public ccl::DisplayDriver {
 public:
  explicit PreviewDisplay(const ccl::RenderScheduler &scheduler) : scheduler_(scheduler) {}

  // Called only between jobs, while the session thread is stopped.
  void set_mapping(void *frame) { pixels_ = static_cast<ccl::half4 *>(frame); }
  void prepare(const RenderSettings &settings)
  {
    width_ = settings.width;
    height_ = settings.height;
    static_assert(sizeof(ccl::half4) == 8);
    slot_ = 0;
    pending_ = false;
  }

  bool update_begin(const Params &, int width, int height) override
  {
    if (width != width_ || height != height_) {
      return false;
    }
    mutex_.lock();
    pending_ = false;
    return true;
  }

  ccl::half4 *map_texture_buffer() override { return pixels_ + slot_ * width_ * height_; }
  void unmap_texture_buffer() override { pending_ = true; }

  void update_end() override
  {
    // Progress is advanced *after* the display callback. Read the scheduler on
    // the render thread to capture the sample count of this exact update.
    samples_ = scheduler_.get_num_rendered_samples();
    mutex_.unlock();
  }

  // Never wait for GPU readback while handling commands.
  bool publish(Message &reply, bool done)
  {
    std::unique_lock lock(mutex_, std::defer_lock);
    if (done) {
      lock.lock();
    }
    else if (!lock.try_lock()) {
      return false;
    }
    if (!pending_) {
      return false;
    }
    reply.device = slot_;
    reply.bytes = width_ * height_ * sizeof(ccl::half4);
    slot_ ^= 1;
    reply.samples = samples_;
    pending_ = false;
    return true;
  }

  // No native window or partial tiles: the next update replaces every pixel.
  void draw(const Params &) override {}
  void next_tile_begin() override {}
  void zero() override
  {
    std::lock_guard lock(mutex_);
    pending_ = false;
  }

 private:
  const ccl::RenderScheduler &scheduler_;
  ccl::half4 *pixels_ = nullptr;
  uint32_t slot_ = 0;
  int width_ = 0, height_ = 0;
  std::mutex mutex_;
  uint32_t samples_ = 0;
  bool pending_ = false;
};
} // namespace gcrs
