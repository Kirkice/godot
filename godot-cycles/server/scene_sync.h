#pragma once

#include "../protocol/scene.h"

namespace ccl {
class Object;
class Scene;
class Shader;
}  // namespace ccl

namespace gcrs {

void sync_camera(ccl::Scene &scene, const SceneData &data);

/* One binding per Session. Cycles owns the nodes; topology changes start a new Session. */
class SceneSync {
 public:
  SceneSync() = default;
  explicit SceneSync(BakeMode mode) : mode(mode) {}

  void apply(ccl::Scene &scene, const SceneData &data);
  ccl::Object *instance(std::size_t index) const { return instances[index]; }
  void set_bake_lights(ccl::Scene &scene, bool indirect);
  void set_shadow_light(ccl::Scene &scene, Light sun, bool reference);
  void set_bake_axis(ccl::Scene &scene, const SceneData &data, const Vec3 &axis);

 private:
  BakeMode mode = BakeMode::FullCombined;
  bool initialized = false;
  std::vector<ccl::Object *> instances;
  struct Emitter {
    ccl::Object *object;
    Light settings;
  };
  std::vector<Emitter> lights;
  std::vector<ccl::Shader *> shaders;
  std::vector<Material> materials;
  std::vector<Texture> textures;
  World world;
};

}  // namespace gcrs
