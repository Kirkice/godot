#pragma once

#include "core/math/rect2.h"
#include "core/object/ref_counted.h"
#include "core/templates/vector.h"

class Camera3D;
class Image;
class MeshInstance3D;
class Node;

class CyclesSurfaceAssets {
public:
	static String validate_target(Node *p_root, MeshInstance3D *p_mesh);
	static bool is_baked(MeshInstance3D *p_mesh);
	static String apply(Node *p_root, const Vector<MeshInstance3D *> &p_nodes, const Vector<int> &p_surfaces, const Vector<Rect2> &p_rects, const Ref<Image> &p_atlas, const String &p_directory, const String &p_mode, Camera3D *p_camera, String &r_saved_path);
	static String restore(Node *p_root);
};
