#pragma once

#include "../protocol/scene.h"

namespace ccl {
class Scene;
class Shader;
} // namespace ccl

namespace gcrs {
constexpr float BAKE_NORMAL_BIAS = 0.001f;
void set_material(ccl::Scene &scene,
                  ccl::Shader *shader,
                  const Material &material,
                  const SceneData &data,
                  BakeMode mode,
                  const Vec3 &axis = {});
void set_world(ccl::Scene &scene, const SceneData &data);
} // namespace gcrs
