#pragma once

#include <algorithm>

#include "calibration.h"
#include "session/output_driver.h"

namespace gcrs {
class FrameOutput final : public ccl::OutputDriver {
 public:
  FrameOutput(float *pixels, const RenderSettings &settings)
      : pixels_(pixels), width_(settings.width), height_(settings.height) {}
  bool complete = false;

  void write_render_tile(const Tile &tile) override
  {
    if (!(tile.size == tile.full_size) || tile.size.x != width_ || tile.size.y != height_) {
      return;
    }
    // The channel count is the destination stride. Cycles' PassAccessor expands
    // scalars to grayscale and pads RGB/vector data with alpha 1 in place.
    if (!tile.get_pass_pixels(PASS_NAME, 4, pixels_)) {
      return;
    }
    const int stride = width_ * 4;
    for (int y = 0; y < height_ / 2; ++y) {
      float *row = pixels_ + y * stride;
      std::swap_ranges(row, row + stride, pixels_ + (height_ - y - 1) * stride);
    }
    complete = true;
  }

 private:
  float *const pixels_;
  const int width_, height_;
};
} // namespace gcrs
