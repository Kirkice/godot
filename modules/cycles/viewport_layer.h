#pragma once

#include "core/io/image.h"
#include "core/templates/local_vector.h"
#include "scene/resources/material.h"

class GeometryInstance3D;
class Node3DEditorViewport;

class CyclesViewportLayer {
	ObjectID preview_id;
	const uint32_t depth_mask;
	bool scene_camera = false;
	Ref<ShaderMaterial> depth_material;
	struct DepthInstance {
		RID instance;
		RID base;
		RID scenario;
	};
	LocalVector<DepthInstance> depth_instances;

	void clear();

public:
	explicit CyclesViewportLayer(unsigned int p_index);
	CyclesViewportLayer(const CyclesViewportLayer &) = delete;
	CyclesViewportLayer &operator=(const CyclesViewportLayer &) = delete;
	~CyclesViewportLayer();

	void attach(Node3DEditorViewport *p_editor);
	void show_frame(const Ref<Image> &p_frame, float p_exposure, bool p_filmic);
	void sync_depth(const LocalVector<GeometryInstance3D *> &p_geometry);
};
