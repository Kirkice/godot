#include "render_graph_capture.h"

#if defined(DEBUG_ENABLED) && defined(RD_ENABLED)
#include "render_graph_preview.h"
#include "core/debugger/engine_debugger.h"
#include "core/io/image.h"
#include "core/object/callable_mp.h"
#include "core/templates/hash_map.h"
#include "core/variant/variant_internal.h"
#include "servers/rendering/rendering_device.h"

namespace RendererRD::RG {

GraphCapture *GraphCapture::pending = nullptr;

static void send_capture(const Array &p_data) {
	if (EngineDebugger::is_active()) {
		EngineDebugger::get_singleton()->send_message("render_graph:frame", p_data);
	}
}

void GraphCapture::request(int64_t p_id, int64_t p_view, const String &p_preview) {
	clear();
	pending = memnew(GraphCapture);
	pending->request_id = p_id;
	pending->preview_view = p_view;
	pending->preview_name = p_preview;
	if (!p_preview.is_empty()) {
		pending->preview_error = "The requested texture is no longer available in this view.";
	}
}

void GraphCapture::clear() {
	if (pending) {
		memdelete(pending);
		pending = nullptr;
	}
}

void GraphCapture::preview_ready(const PackedByteArray &p_pixels, int p_width, int p_height, int64_t p_graph) {
	// A second request or shutdown may supersede this read before its GPU fence signals.
	if (!pending || pending->preview_graph != uint64_t(p_graph)) {
		return;
	}
	pending->preview_graph = 0;
	if (p_pixels.size() == p_width * p_height * 4) {
		const Ref<Image> image = Image::create_from_data(p_width, p_height, false, Image::FORMAT_RGBA8, p_pixels);
		pending->preview_png = image->save_png_to_buffer();
	}
	if (pending->preview_png.is_empty()) {
		pending->preview_error = "Could not encode the preview.";
	}
}

void GraphCapture::finish_view(RID p_target) {
	GraphCapture &capture = *current();
	if (capture.final_texture.is_null() || capture.preview_view != p_target.get_id()) {
		return;
	}
	capture.preview_graph = capture.final_graph;
	capture.preview_error = GraphPreview::capture(RD::get_singleton(), capture.final_texture, capture.preview_name, RID(), callable_mp_static(&GraphCapture::preview_ready).bind(capture.final_graph));
	capture.final_texture = RID();
	if (!capture.preview_error.is_empty()) {
		capture.preview_graph = 0;
	}
}

void GraphCapture::compiled(const RenderingDeviceFrame &p_frame) {
	if (!pending) {
		return;
	}
	// Translate the device compiler's actual edges to viewer-local pass IDs.
	// GPU timing lookup still needs the original segment-local IDs.
	struct Segment {
		int index;
		int base;
		int group;
	};
	HashMap<uint64_t, Segment> segments;
	int base = 0;
	int group = 0;
	for (int i = 0; i < pending->views.size(); ++i) {
		const Dictionary view = pending->views[i];
		if (i) {
			const Dictionary previous = pending->views[i - 1];
			if (previous["frame"] != view["frame"] || previous["viewport"] != view["viewport"]) {
				base = 0;
				group = i;
			}
		}
		segments.insert(uint64_t(view["graph"]), { i, base, group });
		base += Array(view["passes"]).size();
	}
	for (const auto &edge : p_frame.get_edges()) {
		const auto &from = p_frame.get_passes()[edge.from];
		const auto &to = p_frame.get_passes()[edge.to];
		const Segment *src = segments.getptr(from.graph);
		const Segment *dst = segments.getptr(to.graph);
		if (!src || !dst || src->group != dst->group) {
			continue;
		}
		const Dictionary view = pending->views[dst->index];
		const Array nodes = view["passes"];
		Dictionary node = nodes[to.local];
		PackedInt32Array &after = *VariantInternal::get_int32_array(&node["after"]);
		// join_segments adds the destination segment's base after timestamps resolve.
		const int relative = src->base + int(from.local) - dst->base;
		if (!after.has(relative)) {
			after.push_back(relative);
		}
	}
}

namespace {
struct ImportedVersion {
	int version = -1;
	int parent = -1;
	int position = -1;
};

struct SlotMapping {
	int slot;
	ImportedVersion input;
	int root = -1;
};

// Timestamp markers and pass names refer to segment-local IDs. Join only
// after resolving them, retaining the first snapshot's arrays in place.
void join_segments(const Array &p_views, int p_begin, int p_end) {
	Dictionary view = p_views[p_begin];
	Array nodes = view["passes"];
	Array slots = view["slots"];
	HashMap<int64_t, int> imports;
	LocalVector<ImportedVersion> latest;
	LocalVector<SlotMapping> mapping;
	int version_base = 0;
	int live = 0;
	int64_t bytes = 0;

	for (int i = p_begin; i < p_end; ++i) {
		const Dictionary segment = p_views[i];
		const bool first = i == p_begin;
		const bool last = i + 1 == p_end;
		const int pass_base = first ? 0 : nodes.size();
		const Array physical = segment["slots"];
		mapping.clear();
		mapping.reserve(physical.size());
		for (int j = 0; j < physical.size(); ++j) {
			Dictionary slot = physical[j];
			const int64_t rid = slot["rid"];
			if (bool(slot["imported"])) {
				const int *prior = imports.getptr(rid);
				if (prior) {
					Dictionary existing = slots[*prior];
					existing["last"] = live + int(slot["last"]);
					// Keep the incoming version fixed even if this segment
					// also writes the texture before declaring another reader.
					mapping.push_back({ *prior, latest[*prior] });
					continue;
				}
				if (!last) {
					imports.insert(rid, first ? j : slots.size());
				}
			}
			mapping.push_back({ first ? j : slots.size(), {} });
			if (!first) {
				slot["first"] = live + int(slot["first"]);
				slot["last"] = live + int(slot["last"]);
				slots.push_back(slot);
			}
		}
		if (!last) {
			latest.resize(slots.size());
		}

		const Array passes = segment["passes"];
		for (int j = 0; j < passes.size(); ++j) {
			Dictionary pass = passes[j];
			const int id = pass_base + j;
			const int position = pass["position"];
			PackedInt32Array &edges = *VariantInternal::get_int32_array(&pass["after"]);
			if (!first) {
				pass["id"] = id;
				if (position >= 0) {
					pass["position"] = live + position;
				}
				for (int32_t &edge : edges) {
					edge += pass_base;
				}
				nodes.push_back(pass);
			}

			const Array accesses = pass["accesses"];
			for (int k = 0; k < accesses.size(); ++k) {
				Dictionary access = accesses[k];
				const int slot = access["slot"];
				int version = version_base + int(access["version"]);
				int parent = access["parent"];
				if (parent >= 0) {
					parent += version_base;
				}
				if (slot >= 0) {
					SlotMapping &entry = mapping[slot];
					const bool read = String(access["mode"]) == "read";
					const ImportedVersion &input = entry.input;
					if (input.version >= 0) {
						// In declaration order the first access either reads
						// the import or creates a child of it.
						if (entry.root < 0) {
							entry.root = read ? version : parent;
						}
						if (version == entry.root) {
							version = input.version;
							parent = input.parent;
						} else if (parent == entry.root) {
							// The same child version can appear on its write
							// and on subsequent reads. Keep its parent consistent.
							parent = input.version;
						}
					}
					if (!last && position >= 0) {
						ImportedVersion &output = latest[entry.slot];
						if (!read && live + position >= output.position) {
							output = { version, parent, live + position };
						} else if (read && parent < 0 && output.version < 0) {
							// Shared history can have many readers but no writer.
							output.version = version;
						}
					}
					if (entry.slot != slot) {
						access["slot"] = entry.slot;
					}
				}
				if (!first) {
					access["version"] = version;
					access["parent"] = parent;
				}
			}
		}
		version_base += int(segment["versions"]);
		live += int(segment["live"]);
		bytes += int64_t(segment["bytes"]);
	}
	view["live"] = live;
	view["bytes"] = bytes;
}
} // namespace

void GraphCapture::finish_frame() {
	if (!pending) {
		return;
	}
	GraphCapture &capture = *pending;
	RD *rd = RD::get_singleton();
	capture.waited++;
	if (rd && capture.outstanding) {
		// Queries can arrive several frames later. Match the unique graph end
		// marker, never the latest frame or a pass name shared by two views.
		for (uint32_t i = 0; i < rd->get_captured_timestamps_count(); ++i) {
			const String marker = rd->get_captured_timestamp_name(i);
			if (!marker.begins_with("RG End @")) {
				continue;
			}
			for (int j = 0; j < capture.views.size(); ++j) {
				Dictionary view = capture.views[j];
				if (String(view.get("marker", String())) != marker) {
					continue;
				}
				view.erase("marker");
				capture.outstanding--;
				const Array passes = view["passes"];
				// Opaque recorders (e.g. cluster rasterization and packing) may
				// emit their own profiling markers. Only RG markers delimit passes.
				LocalVector<int> order;
				order.resize(int(view["live"]));
				for (int k = 0; k < passes.size(); ++k) {
					const Dictionary pass = passes[k];
					const int position = pass["position"];
					if (position >= 0) {
						order[position] = k;
					}
				}
				uint32_t start = i;
				for (uint32_t k = order.size(); k > 0; --k) {
					const int id = order[k - 1];
					Dictionary pass = passes[id];
					const uint32_t end = start;
					while (start && !rd->get_captured_timestamp_name(start - 1).begins_with("RG ")) {
						--start;
					}
					if (!start || rd->get_captured_timestamp_name(--start) != vformat("RG %s #%d", pass["name"], id)) {
						break;
					}
					const uint64_t from = rd->get_captured_timestamp_gpu_time(start);
					const uint64_t to = rd->get_captured_timestamp_gpu_time(end);
					if (to > from) {
						pass["gpu_ms"] = double(to - from) / 1000000.0;
					}
				}
				break;
			}
		}
	}
	if (rd && (capture.outstanding || capture.preview_graph) && capture.waited <= rd->get_frame_delay() + 1) {
		return;
	}
	if (capture.preview_graph) {
		capture.preview_error = "The texture readback did not complete.";
	}
	int count = 0;
	for (int i = 0; i < capture.views.size();) {
		Dictionary view = capture.views[i];
		int end = i + 1;
		while (end < capture.views.size()) {
			const Dictionary next = capture.views[end];
			if (next["viewport"] != view["viewport"] || next["frame"] != view["frame"]) {
				break;
			}
			++end;
		}
		if (end > i + 1) {
			join_segments(capture.views, i, end);
		}
		view.erase("graph");
		view.erase("versions");
		view.erase("marker");
		if (count != i) {
			capture.views[count] = view;
		}
		++count;
		i = end;
	}
	capture.views.resize(count);
	const Array data = { capture.request_id, capture.views, capture.preview_name, capture.preview_png, capture.preview_error };
	callable_mp_static(&send_capture).call_deferred(data);
	clear();
}

} // namespace RendererRD::RG
#endif
