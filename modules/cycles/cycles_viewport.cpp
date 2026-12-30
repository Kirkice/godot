#include "cycles_viewport.h"

#include "cycles_client.h"
#include "core/os/os.h"
#include "editor/editor_interface.h"
#include "editor/scene/3d/node_3d_editor_plugin.h"
#include "editor/scene/3d/node_3d_editor_viewport.h"
#include "scene/3d/camera_3d.h"
#include "scene/main/viewport.h"

bool CyclesViewport::update(CyclesClient &p_client, uint32_t p_device, uint32_t p_samples, uint32_t p_bounces, bool p_denoise, float p_threshold, float p_exposure, bool p_filmic) {
	Node *root = EditorInterface::get_singleton()->get_edited_scene_root();
	Node3DEditorViewport *editor = Node3DEditor::get_singleton()->get_editor_viewport(0);
	if (!root || !editor->is_visible_in_tree() || editor->is_previewing_camera() || (submitted && p_client.preview_failed())) {
		return false;
	}
	SubViewport *viewport = editor->get_viewport_node();
	Camera3D *camera = editor->get_camera_3d();
	const Size2i dimensions = viewport->get_size();
	if (!camera || dimensions.x < 1 || dimensions.y < 1) {
		return false;
	}

	const uint64_t now = OS::get_singleton()->get_ticks_msec();
	const bool switched = root_id != root->get_instance_id();
	if (switched) {
		root_id = root->get_instance_id();
		layer.clear();
		displayed.unref();
		watch.clear();
		next_check = 0;
	}
	const Transform3D current = camera->get_camera_transform();
	const Projection lens = camera->get_camera_projection();
	const bool moved = current != pose || lens != projection || size != dimensions;
	bool edited = false;
	if (now >= next_check) {
		edited = watch.changed(root, camera, layer);
		next_check = now + 80;
	}
	const bool quality_changed = samples != p_samples || bounces != p_bounces || denoise != p_denoise || threshold != p_threshold;
	if (moved || edited || switched || quality_changed) {
		samples = p_samples;
		bounces = p_bounces;
		denoise = p_denoise;
		threshold = p_threshold;
		const real_t distance = current.origin.distance_to(pose.origin);
		const real_t turn = current.basis.get_column(2).distance_to(pose.basis.get_column(2));
		fast = moved && (distance > 0.1 || turn > 0.02 || size != dimensions);
		pose = current;
		projection = lens;
		size = dimensions;
		last_change = now;
		dirty = true;
		scene_dirty |= edited || switched;
	}

	// Abort expensive refinement immediately. Let a short navigation job complete so
	// continuous mouse input cannot starve the display. Never cross scene boundaries.
	if (dirty && (refining || switched) && p_client.get_state() == CyclesClient::RENDERING) {
		p_client.cancel();
	}
	Ref<Image> incoming = p_client.take_preview();
	const bool received = incoming.is_valid() && !(dirty && (refining || switched)) && p_client.get_state() != CyclesClient::CANCELING;
	if (received) {
		displayed = std::move(incoming);
	}
	if (displayed.is_valid() && (received || exposure != p_exposure || filmic != p_filmic)) {
		if (!layer.show_frame(viewport, camera, displayed, p_exposure, p_filmic)) {
			return false;
		}
		exposure = p_exposure;
		filmic = p_filmic;
	}
	const bool settled = now - last_change >= 200;
	if (p_client.get_state() != CyclesClient::READY || (!dirty && (refining || !settled)) || now - last_submit < 32) {
		return true;
	}

	refining = settled;
	const int divisor = refining ? 1 : (fast ? 4 : 2);
	const float scale = MIN(1.0f / divisor, float(gcrs::MAX_DIMENSION) / MAX(size.x, size.y));
	gcrs::RenderSettings settings;
	settings.width = MAX(1, int(Math::round(size.x * scale)));
	settings.height = MAX(1, int(Math::round(size.y * scale)));
	settings.denoise = refining && p_denoise;
	settings.noise_threshold = refining ? p_threshold : 0;
	settings.bounces = p_bounces;
	const uint32_t count = refining ? p_samples : MIN(p_samples, fast ? 1u : 2u);
	const auto mode = scene_dirty ? CyclesClient::Mode::VIEWPORT : CyclesClient::Mode::CAMERA_ONLY;
	p_client.render_scene(p_device, count, root, camera, settings, mode);
	last_submit = now;
	submitted = true;
	dirty = false;
	scene_dirty = false;
	return p_client.get_state() == CyclesClient::RENDERING;
}
