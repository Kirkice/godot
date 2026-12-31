#include "cycles_viewport.h"

#include "cycles_client.h"

#include "core/object/callable_mp.h"
#include "core/os/os.h"
#include "editor/editor_interface.h"
#include "editor/editor_string_names.h"
#include "editor/scene/3d/node_3d_editor_viewport.h"
#include "editor/themes/editor_scale.h"
#include "scene/3d/camera_3d.h"
#include "scene/gui/box_container.h"
#include "scene/gui/label.h"
#include "scene/gui/panel_container.h"
#include "scene/gui/progress_bar.h"
#include "scene/main/viewport.h"
#include "scene/resources/style_box_flat.h"

namespace {

class CyclesViewportHUD : public PanelContainer {
	Label *device = nullptr;
	Label *samples = nullptr;
	Label *converged = nullptr;
	ProgressBar *progress = nullptr;
	uint32_t device_id = 0;
	uint32_t current = 0;
	uint32_t target = 0;

	void update_theme() {
		add_theme_style_override(SceneStringName(panel), get_theme_stylebox(SNAME("Information3dViewport"), EditorStringName(EditorStyles)));
		Color text = get_theme_color(SNAME("font_dark_background_color"), EditorStringName(Editor));
		device->add_theme_color_override(SceneStringName(font_color), text);
		samples->add_theme_color_override(SceneStringName(font_color), text);
		converged->add_theme_color_override(SceneStringName(font_color), get_theme_color(SNAME("success_color_dark_background"), EditorStringName(Editor)));

		// The regular ProgressBar theme includes margins for a percentage label.
		Ref<StyleBoxFlat> track;
		track.instantiate();
		text.a *= 0.2f;
		track->set_bg_color(text);
		progress->add_theme_style_override(SNAME("background"), track);
		Ref<StyleBoxFlat> fill;
		fill.instantiate();
		fill->set_bg_color(get_theme_color(SNAME("accent_color"), EditorStringName(Editor)));
		progress->add_theme_style_override(SNAME("fill"), fill);
	}

public:
	CyclesViewportHUD() {
		set_name("CyclesViewportHUD");
		set_h_size_flags(SIZE_SHRINK_BEGIN);
		set_mouse_filter(MOUSE_FILTER_IGNORE);
		set_mouse_behavior_recursive(MOUSE_BEHAVIOR_DISABLED);

		VBoxContainer *column = memnew(VBoxContainer);
		column->add_theme_constant_override("separation", EDSCALE_RND(2));
		add_child(column);
		HBoxContainer *row = memnew(HBoxContainer);
		row->add_theme_constant_override("separation", EDSCALE_RND(8));
		column->add_child(row);

		device = memnew(Label);
		device->set_name("CyclesViewportDevice");
		device->set_theme_type_variation("HeaderSmall");
		row->add_child(device);
		samples = memnew(Label);
		samples->set_name("CyclesViewportSamples");
		row->add_child(samples);
		converged = memnew(Label(TTR("Converged")));
		converged->set_name("CyclesViewportConverged");
		row->add_child(converged);

		progress = memnew(ProgressBar);
		progress->set_name("CyclesViewportProgress");
		progress->set_show_percentage(false);
		progress->set_custom_minimum_size(Size2(0, EDSCALE_RND(3)));
		column->add_child(progress);
	}

	void mount(VBoxContainer *p_parent) {
		p_parent->add_child(this);
		p_parent->connect(SceneStringName(theme_changed), callable_mp(this, &CyclesViewportHUD::update_theme), CONNECT_DEFERRED);
		update_theme();
	}

	void set_metrics(uint32_t p_device, uint32_t p_current, uint32_t p_target, bool p_converged) {
		if (device_id != p_device) {
			device_id = p_device;
			device->set_text(CyclesClient::get_device_backend(device_id));
		}
		if (current != p_current || target != p_target) {
			current = p_current;
			target = p_target;
			samples->set_text(vformat(TTR("%d/%d spp"), current, target));
			progress->set_max(target);
		}
		converged->set_visible(p_converged);
		progress->set_value(p_converged ? target : current);
	}
};

} // namespace

bool CyclesViewport::update(Node3DEditorViewport *p_editor, CyclesClient &p_client, uint32_t p_device, uint32_t p_samples, uint32_t p_bounces, bool p_denoise, float p_threshold, float p_exposure, bool p_filmic) {
	Node *root = EditorInterface::get_singleton()->get_edited_scene_root();
	if (!root || (submitted && p_client.preview_failed())) {
		return false;
	}
	Camera3D *camera = p_editor->get_view_camera_3d();
	const Size2i dimensions = p_editor->get_viewport_node()->get_size();
	if (dimensions.x < 1 || dimensions.y < 1) {
		return true; // A split can have no area during layout.
	}

	const uint64_t now = OS::get_singleton()->get_ticks_msec();
	const bool switched = root_id != root->get_instance_id() || camera_id != camera->get_instance_id();
	if (switched) {
		root_id = root->get_instance_id();
		camera_id = camera->get_instance_id();
		layer.attach(p_editor);
		discard_in_flight = true;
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
	const bool received = incoming.is_valid() && !discard_in_flight && !(dirty && refining) && p_client.get_state() != CyclesClient::CANCELING;
	if (received) {
		displayed = std::move(incoming);
	}
	if (displayed.is_valid() && (received || exposure != p_exposure || filmic != p_filmic)) {
		layer.show_frame(displayed, p_exposure, p_filmic);
		exposure = p_exposure;
		filmic = p_filmic;
	}

	CyclesViewportHUD *hud = hud_id.is_valid() ? static_cast<CyclesViewportHUD *>(ObjectDB::get_instance(hud_id)) : nullptr;
	if (!hud || hud->get_parent() != p_editor->get_top_left_vbox()) {
		if (hud) {
			memdelete(hud);
		}
		hud = memnew(CyclesViewportHUD);
		hud_id = hud->get_instance_id();
		hud->mount(p_editor->get_top_left_vbox());
	}
	// A finished navigation job isn't convergence. Keep the user's refinement
	// target even while the server is rendering a one- or two-sample preview.
	const bool converged = !dirty && refining && p_client.get_state() == CyclesClient::READY && p_client.get_progress() == 1.0f;
	hud->set_metrics(p_device, dirty ? 0 : p_client.get_preview_samples(), p_samples, converged);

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
	discard_in_flight = false;
	dirty = false;
	scene_dirty = false;
	return p_client.get_state() == CyclesClient::RENDERING;
}

CyclesViewport::~CyclesViewport() {
	// The editor viewport may already have destroyed its children on exit.
	if (hud_id.is_valid()) {
		if (Object *hud = ObjectDB::get_instance(hud_id)) {
			memdelete(hud);
		}
	}
}
