#pragma once

#if defined(DEBUG_ENABLED) && defined(RD_ENABLED)
#include "core/variant/variant.h"

class RenderingDeviceFrame;

namespace RendererRD::RG {

// Render-thread only. One debugger request spans all views of one rendered frame.
class GraphCapture {
	static GraphCapture *pending;
	int64_t request_id = 0;
	uint64_t preview_view = 0;
	String preview_name;
	String preview_error;
	PackedByteArray preview_png;
	Array views;
	uint32_t waited = 0;
	uint32_t outstanding = 0;
	uint64_t preview_graph = 0;
	RID final_texture;
	uint64_t final_graph = 0;
	static void preview_ready(const PackedByteArray &p_pixels, int p_width, int p_height, int64_t p_graph);

public:
	static void request(int64_t p_id, int64_t p_view, const String &p_preview);
	static void finish_view(RID p_target);
	static void compiled(const RenderingDeviceFrame &p_frame);
	static void finish_frame();
	static void clear();
	static GraphCapture *current() { return pending && !pending->waited ? pending : nullptr; }
	friend class RenderGraph;
};

} // namespace RendererRD::RG
#endif
