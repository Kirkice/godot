#pragma once

#include "core/io/image.h"
#include "protocol/scene.h"

// Stores unfiltered integrator output. Atlas filtering, exposure and asset
// generation remain local and always use the current editor settings.
class CyclesBakeCache {
	uint8_t scene_hash[32] = {};
	uint64_t limit = 0;
	String directory;
	String pending;

public:
	void begin(const String &p_executable, const String &p_device, const void *p_snapshot, uint32_t p_bytes);
	Ref<Image> lookup(const gcrs::RenderSettings &p_settings, gcrs::BakeMode p_mode, uint32_t p_samples, const void *p_table, uint32_t p_bytes);
	void store(const Ref<Image> &p_image);
	void discard() { pending = String(); }
};
