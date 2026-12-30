#pragma once

#include "lightmap.h"

namespace gcrs {
// samples is a ray budget per position. Output is nine consecutive RGB SH
// coefficients per position, in LightmapGI order, with the fourth lane unused.
std::string bake_probes(const SceneData &data,
                        const std::vector<Vec3> &positions,
                        const ccl::DeviceInfo &device,
                        uint32_t samples,
                        Vec4 *output,
                        BakeControl &control);
}  // namespace gcrs
