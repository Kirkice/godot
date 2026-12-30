#pragma once

#include "scene_watch.h"
#include "viewport_layer.h"

#include "core/math/projection.h"
#include "core/math/transform_3d.h"
#include "core/object/object_id.h"

class CyclesClient;

// One preview at a time. Keep only the latest input while a previous job is in flight.
class CyclesViewport {
	CyclesSceneWatch watch;
	CyclesViewportLayer layer;
	ObjectID root_id;
	Transform3D pose;
	Projection projection;
	Size2i size;
	uint64_t next_check = 0;
	uint64_t last_change = 0;
	uint64_t last_submit = 0;
	bool dirty = true;
	bool scene_dirty = true;
	bool refining = false;
	bool fast = false;
	bool submitted = false;
	uint32_t samples = 0;
	uint32_t bounces = 0;
	float threshold = 0;
	bool denoise = false;
	Ref<Image> displayed;
	float exposure = 0;
	bool filmic = false;

public:
	bool update(CyclesClient &p_client, uint32_t p_device, uint32_t p_samples, uint32_t p_bounces, bool p_denoise, float p_threshold, float p_exposure, bool p_filmic);
};
