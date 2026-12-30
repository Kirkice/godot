#pragma once

#include "core/templates/hash_map.h"

class MeshInstance3D;
class Camera3D;
class ReflectionProbe;
class Node;
class String;

namespace gcrs {
struct SceneData;
}

void cycles_export_camera(Camera3D *p_camera, gcrs::SceneData &r_scene);
bool cycles_export_reflection(Node *p_root, ReflectionProbe *p_probe, gcrs::SceneData &r_scene, String &r_error, String &r_warnings);
// Optional map from exported instance index to source node for per-surface baking.
using CyclesMeshOwners = HashMap<uint32_t, MeshInstance3D *>;
bool cycles_export_scene(Node *p_root, Camera3D *p_camera, gcrs::SceneData &r_scene, String &r_error, String &r_warnings, CyclesMeshOwners *r_owners = nullptr);
