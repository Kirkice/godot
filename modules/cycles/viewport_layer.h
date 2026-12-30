#pragma once

#include "core/io/image.h"
#include "core/templates/local_vector.h"
#include "scene/resources/material.h"

class Camera3D;
class SubViewport;
class GeometryInstance3D;

class CyclesViewportLayer {
	ObjectID preview_id;
	Ref<ShaderMaterial> depth_material;
	struct DepthInstance {
		RID instance;
		RID base;
		RID scenario;
	};
	LocalVector<DepthInstance> depth_instances;

public:
	CyclesViewportLayer() = default;
	CyclesViewportLayer(const CyclesViewportLayer &) = delete;
	CyclesViewportLayer &operator=(const CyclesViewportLayer &) = delete;
	~CyclesViewportLayer();

	bool show_frame(SubViewport *p_viewport, Camera3D *p_camera, const Ref<Image> &p_frame, float p_exposure, bool p_filmic);
	void sync_depth(const LocalVector<GeometryInstance3D *> &p_geometry);
	void clear();
};
