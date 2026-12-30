#pragma once

#include "../protocol/scene.h"
#include <atomic>
#include <string>

namespace ccl {
class DeviceInfo;
}

namespace gcrs {
struct BakeControl {
  std::atomic<bool> cancel{false};
  std::atomic<uint32_t> progress{0};
};

std::string bake_lightmap(const SceneData &data,
                          const std::vector<BakeTarget> &targets,
                          const ccl::DeviceInfo &device,
                          uint32_t samples,
                          Vec4 *atlas,
                          BakeControl &control,
                          BakeMode mode);
}  // namespace gcrs
