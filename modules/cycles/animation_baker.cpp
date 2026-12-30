#include "cycles_editor_plugin.h"

#include "core/config/project_settings.h"
#include "core/io/dir_access.h"
#include "core/object/callable_mp.h"
#include "core/templates/local_vector.h"
#include "editor/docks/editor_dock.h"
#include "editor/editor_interface.h"
#include "editor/themes/editor_scale.h"
#include "protocol/gcrs.h"
#include "scene/3d/camera_3d.h"
#include "scene/3d/skeleton_3d.h"
#include "scene/animation/animation_player.h"
#include "scene/gui/box_container.h"
#include "scene/gui/button.h"
#include "scene/gui/grid_container.h"
#include "scene/gui/label.h"
#include "scene/gui/line_edit.h"
#include "scene/gui/option_button.h"
#include "scene/gui/progress_bar.h"
#include "scene/gui/spin_box.h"
#include "scene/main/window.h"
#include "scene/resources/3d/world_3d.h"

#include <cstdio>

namespace {
void collect_sources(Node *p_root, Node *p_node, OptionButton *p_players, OptionButton *p_cameras) {
	OptionButton *list = nullptr;
	if (Object::cast_to<AnimationPlayer>(p_node)) {
		list = p_players;
	} else if (Object::cast_to<Camera3D>(p_node)) {
		list = p_cameras;
	}
	if (list) {
		list->add_item(String(p_root->get_path_to(p_node)));
		list->set_item_metadata(list->get_item_count() - 1, p_node->get_instance_id());
	}
	for (int i = 0; i < p_node->get_child_count(); i++) {
		Node *child = p_node->get_child(i);
		if (!Object::cast_to<Viewport>(child)) {
			collect_sources(p_root, child, p_players, p_cameras);
		}
	}
}

template <typename T>
T *selected_node(OptionButton *p_list) {
	Node *root = EditorInterface::get_singleton()->get_edited_scene_root();
	if (!root || p_list->get_selected() < 0) {
		return nullptr;
	}
	T *node = ObjectDB::get_instance<T>(p_list->get_selected_metadata());
	return node && (node == root || root->is_ancestor_of(node)) ? node : nullptr;
}

String selected_clip(OptionButton *p_list) {
	return p_list->get_selected() < 0 ? String() : p_list->get_item_text(p_list->get_selected());
}

String frame_name(int p_frame) {
	return vformat("frame_%06d.exr", p_frame);
}

String write_frame(const String &p_path, const Ref<Image> &p_image) {
	const Vector<uint8_t> bytes = p_image->save_exr_to_buffer();
	if (bytes.is_empty()) {
		return vformat(TTR("Could not encode %s."), p_path);
	}
	// FileAccess::WRITE truncates the destination. Use exclusive creation even after
	// preflight: another render may have started writing this sequence meanwhile.
#ifdef WINDOWS_ENABLED
	FILE *file = _wfopen(reinterpret_cast<const wchar_t *>(p_path.utf16().get_data()), L"wbx");
#else
	FILE *file = std::fopen(p_path.utf8().get_data(), "wbx");
#endif
	if (!file) {
		return vformat(TTR("Cannot create %s. Check permissions and existing files."), p_path);
	}
	const size_t written = std::fwrite(bytes.ptr(), 1, bytes.size(), file);
	if (std::fclose(file) != 0 || written != size_t(bytes.size())) {
		DirAccess::remove_absolute(p_path);
		return vformat(TTR("Could not write %s."), p_path);
	}
	return String();
}

void isolate_scene(Node *p_node, LocalVector<Skeleton3D *> &r_skeletons) {
	p_node->set_process_mode(Node::PROCESS_MODE_DISABLED);
	if (Skeleton3D *skeleton = Object::cast_to<Skeleton3D>(p_node)) {
		r_skeletons.push_back(skeleton);
	}
	for (int i = p_node->get_child_count() - 1; i >= 0; i--) {
		Node *child = p_node->get_child(i);
		if (Object::cast_to<Viewport>(child)) {
			// In particular, never open a copied Window in the editor.
			memdelete(child);
		} else {
			isolate_scene(child, r_skeletons);
		}
	}
}

// Node::duplicate intentionally shares resources. Detach only branches that the
// sampled clip writes through (for example material_override:albedo_color).
bool isolate_property(Node *p_target, const NodePath &p_path, HashMap<Ref<Resource>, Ref<Resource>> &r_copies) {
	Object *owner = p_target;
	for (int i = 0; i < p_path.get_subname_count(); i++) {
		const StringName key = p_path.get_subname(i);
		bool valid = false;
		const Variant value = owner->get(key, &valid);
		if (!valid || key == SNAME("script")) {
			return false;
		}
		if (i + 1 == p_path.get_subname_count() || value.get_type() != Variant::OBJECT) {
			return true;
		}
		const Ref<Resource> source = value;
		if (source.is_null() || !source->get_script().is_null()) {
			return false;
		}
		Ref<Resource> *copy = r_copies.getptr(source);
		if (!copy) {
			Ref<Resource> resource = source->duplicate();
			if (resource.is_null()) {
				return false;
			}
			r_copies.insert(resource, resource);
			copy = &r_copies.insert(source, resource)->value;
		}
		if (*copy != source) {
			owner->set(key, *copy, &valid);
			if (!valid || Ref<Resource>(owner->get(key)) != *copy) {
				return false;
			}
		}
		owner = copy->ptr();
	}
	return false;
}
} // namespace

struct CyclesEditorPlugin::AnimationJob {
	SubViewport *viewport = nullptr;
	Node *scene = nullptr;
	Camera3D *camera = nullptr;
	AnimationPlayer *player = nullptr;
	LocalVector<Skeleton3D *> skeletons;
	gcrs::RenderSettings settings;
	uint32_t device = 0;
	uint32_t samples = 0;
	int first = 0;
	int current = 0;
	int last = 0;
	double fps = 0;
	bool half = false;
	String directory;
	ObjectID previous_frame;
	String render_status;

	~AnimationJob() {
		if (viewport) {
			memdelete(viewport);
		}
	}

	String prepare(Node *p_root, AnimationPlayer *p_source, const StringName &p_clip, Camera3D *p_camera) {
		if (DirAccess::make_dir_recursive_absolute(directory) != OK) {
			return vformat(TTR("Cannot create %s."), directory);
		}
		Ref<DirAccess> dir = DirAccess::open(directory);
		if (dir.is_null() || dir->list_dir_begin() != OK) {
			return vformat(TTR("Cannot read %s."), directory);
		}
		for (String file = dir->get_next(); !file.is_empty(); file = dir->get_next()) {
			if (file.length() == 16 && file.begins_with("frame_") && file.ends_with(".exr")) {
				const int index = file.substr(6, 6).to_int();
				if (index >= first && index <= last && file == frame_name(index)) {
					return vformat(TTR("Refusing to overwrite %s."), directory.path_join(file));
				}
			}
		}
		dir->list_dir_end();

		// Sample a private tree, not the editor player. No RESET track, playback
		// state, or matching keys at time zero are required to restore the scene.
		Node *base = p_source->get_node_or_null(p_source->get_root_node());
		if (!base || (base != p_root && !p_root->is_ancestor_of(base)) || Object::cast_to<Viewport>(p_root)) {
			return TTR("Choose an AnimationPlayer rooted inside the edited scene.");
		}
		scene = p_root->duplicate(0); // No scripts, signals, groups or scene re-instantiation.
		if (!scene) {
			return TTR("Could not duplicate the edited scene.");
		}
		isolate_scene(scene, skeletons);
		viewport = memnew(SubViewport);
		viewport->set_update_mode(SubViewport::UPDATE_DISABLED);
		viewport->set_disable_input(true);
		Ref<World3D> world;
		world.instantiate();
		world->set_fallback_environment(p_camera->get_world_3d()->get_fallback_environment());
		viewport->set_world_3d(world);
		viewport->add_child(scene);
		camera = Object::cast_to<Camera3D>(scene->get_node_or_null(p_root->get_path_to(p_camera)));
		if (!camera) {
			return TTR("Could not copy the selected camera.");
		}

		Ref<Animation> clip = p_source->get_animation(p_clip)->duplicate();
		HashMap<Ref<Resource>, Ref<Resource>> copies;
		for (int i = 0; i < clip->get_track_count(); i++) {
			const Animation::TrackType type = clip->track_get_type(i);
			if (!clip->track_is_enabled(i) || type == Animation::TYPE_AUDIO || type == Animation::TYPE_METHOD || type == Animation::TYPE_ANIMATION) {
				clip->track_set_enabled(i, false);
				continue;
			}
			const NodePath path = clip->track_get_path(i);
			Node *original = base->get_node_or_null(path);
			if (!original || (original != p_root && !p_root->is_ancestor_of(original))) {
				return vformat(TTR("Track target is outside the edited scene or missing: %s"), path);
			}
			const NodePath relative = p_root->get_path_to(original);
			Node *target = scene->get_node_or_null(relative);
			if (!target || ((type == Animation::TYPE_VALUE || type == Animation::TYPE_BEZIER) && !isolate_property(target, path, copies))) {
				return vformat(TTR("Cannot sample this animation track in isolation: %s"), path);
			}
			clip->track_set_path(i, NodePath(relative.get_names(), path.get_subnames(), false));
		}
		Ref<AnimationLibrary> library;
		library.instantiate();
		library->add_animation(SNAME("clip"), clip);
		player = memnew(AnimationPlayer);
		player->set_callback_mode_process(AnimationMixer::ANIMATION_CALLBACK_MODE_PROCESS_MANUAL);
		player->set_callback_mode_discrete(p_source->get_callback_mode_discrete());
		player->add_animation_library(StringName(), library);
		viewport->add_child(player);
		player->set_root_node(player->get_path_to(scene));
		player->set_assigned_animation(SNAME("clip"));
		return String();
	}

	void submit(CyclesClient *p_client) {
		render_status = String();
		const Ref<Image> prior = p_client->get_frame();
		previous_frame = prior.is_valid() ? prior->get_instance_id() : ObjectID();
		player->seek(current / fps, true, true);
		// Scene export reads skin transforms from RenderingServer before the deferred skeleton update.
		for (Skeleton3D *skeleton : skeletons) {
			skeleton->force_update_deferred();
			skeleton->notification(Skeleton3D::NOTIFICATION_UPDATE_SKELETON);
		}
		p_client->render_scene(device, samples, scene, camera, settings);
	}
};

void CyclesEditorPlugin::_create_animation_window() {
	animation_window = memnew(Window);
	animation_window->set_name("AnimationWindow");
	animation_window->set_title(TTR("Cycles - Render Animation"));
	animation_window->set_transient(true);
	animation_window->hide();
	animation_window->connect("close_requested", callable_mp(this, &CyclesEditorPlugin::_close_animation_window));
	dock->add_child(animation_window);
	VBoxContainer *layout = memnew(VBoxContainer);
	animation_window->add_child(layout);
	layout->set_anchors_and_offsets_preset(Control::PRESET_FULL_RECT, Control::PRESET_MODE_MINSIZE, 12 * EDSCALE);
	Label *hint = memnew(Label(TTR("Start the server and choose a device in the dock. Uses Offline settings. Samples scene properties only, without scripts, audio or nested playback.")));
	hint->set_autowrap_mode(TextServer::AUTOWRAP_WORD_SMART);
	layout->add_child(hint);
	GridContainer *grid = memnew(GridContainer);
	grid->set_columns(2);
	layout->add_child(grid);
	auto field = [&](Control *p_control, const String &p_name, const String &p_label) {
		grid->add_child(memnew(Label(p_label)));
		p_control->set_name(p_name);
		p_control->set_accessibility_name(p_label);
		p_control->set_h_size_flags(Control::SIZE_EXPAND_FILL);
		grid->add_child(p_control);
	};
	auto choice = [&](const String &p_name, const String &p_label) {
		OptionButton *option = memnew(OptionButton);
		option->set_fit_to_longest_item(false);
		option->set_clip_text(true);
		field(option, p_name, p_label);
		return option;
	};
	auto number = [&](const String &p_name, const String &p_label, int p_min, int p_max, int p_default) {
		SpinBox *spin = memnew(SpinBox);
		spin->set_min(p_min);
		spin->set_max(p_max);
		spin->set_step(1);
		spin->set_value(p_default);
		spin->get_line_edit()->set_accessibility_name(p_label);
		field(spin, p_name, p_label);
		return spin;
	};
	animation_player = choice("AnimationPlayer", TTR("Animation Player"));
	animation_player->connect("item_selected", callable_mp(this, &CyclesEditorPlugin::_select_animation_player).unbind(1));
	animation_clip = choice("AnimationClip", TTR("Clip"));
	animation_clip->connect("item_selected", callable_mp(this, &CyclesEditorPlugin::_set_animation_range).unbind(1));
	animation_camera = choice("AnimationCamera", TTR("Camera"));
	animation_fps = number("AnimationFPS", TTR("FPS"), 1, 1000, 24);
	animation_fps->connect("value_changed", callable_mp(this, &CyclesEditorPlugin::_set_animation_range).unbind(1));
	animation_start = number("AnimationStart", TTR("First Frame"), 0, 999999, 0);
	animation_end = number("AnimationEnd", TTR("Last Frame (inclusive)"), 0, 999999, 0);
	animation_samples = number("AnimationSamples", TTR("Samples"), 1, gcrs::MAX_SAMPLES, 64);
	animation_directory = memnew(LineEdit);
	animation_directory->set_text("user://cycles_animation");
	field(animation_directory, "AnimationDirectory", TTR("Output Directory"));
	layout->add_child(memnew(Label(TTR("frame_000000.exr, frame_000001.exr, … (never overwrites)"))));
	HBoxContainer *actions = memnew(HBoxContainer);
	layout->add_child(actions);
	animation_render = memnew(Button(TTR("Render Animation")));
	animation_render->set_name("AnimationRender");
	animation_render->set_h_size_flags(Control::SIZE_EXPAND_FILL);
	animation_render->connect("pressed", callable_mp(this, &CyclesEditorPlugin::_render_animation));
	actions->add_child(animation_render);
	animation_cancel = memnew(Button(TTR("Cancel")));
	animation_cancel->set_name("AnimationCancel");
	animation_cancel->connect("pressed", callable_mp(this, &CyclesEditorPlugin::_cancel));
	actions->add_child(animation_cancel);
	animation_progress = memnew(ProgressBar);
	animation_progress->set_name("AnimationProgress");
	animation_progress->set_step(0.01);
	layout->add_child(animation_progress);
	animation_status = memnew(Label);
	animation_status->set_name("AnimationStatus");
	animation_status->set_autowrap_mode(TextServer::AUTOWRAP_WORD_SMART);
	layout->add_child(animation_status);
}

void CyclesEditorPlugin::_show_animation_window() {
	if (animation_window->is_visible()) {
		animation_window->grab_focus();
		return;
	}
	animation_player->clear();
	animation_camera->clear();
	if (Node *root = EditorInterface::get_singleton()->get_edited_scene_root()) {
		collect_sources(root, root, animation_player, animation_camera);
	}
	animation_samples->set_value(samples->get_value());
	animation_progress->set_value(0);
	_select_animation_player();
	animation_window->popup_centered_clamped(Size2(540, 510) * EDSCALE);
}

void CyclesEditorPlugin::_select_animation_player() {
	animation_clip->clear();
	if (AnimationPlayer *player = selected_node<AnimationPlayer>(animation_player)) {
		for (const StringName &clip : player->get_sorted_animation_list()) {
			animation_clip->add_item(clip);
			if (clip == player->get_assigned_animation() || (animation_clip->get_item_count() == 2 && animation_clip->get_item_text(0) == "RESET")) {
				animation_clip->select(animation_clip->get_item_count() - 1);
			}
		}
	}
	_set_animation_range();
	_refresh_animation();
}

void CyclesEditorPlugin::_set_animation_range() {
	AnimationPlayer *player = selected_node<AnimationPlayer>(animation_player);
	const String clip = selected_clip(animation_clip);
	if (!player || !player->has_animation(clip) || animation_camera->get_selected() < 0) {
		animation_status->set_text(TTR("Open a scene with a Camera3D and an AnimationPlayer with a clip."));
		return;
	}
	const double length = player->get_animation(clip)->get_length();
	animation_start->set_value(0);
	animation_end->set_value(Math::ceil(length * animation_fps->get_value()) - 1);
	animation_status->set_text(vformat(TTR("Clip length: %.3f s. Frame 0 starts at 0 s."), length));
}

void CyclesEditorPlugin::_refresh_animation() {
	animation_button->set_disabled(live || (state != CyclesClient::READY && state != CyclesClient::OFFLINE && state != CyclesClient::FAILED && !animation_job));
	for (OptionButton *list : { animation_player, animation_clip, animation_camera }) {
		list->set_disabled(animation_job != nullptr);
	}
	for (SpinBox *field : { animation_samples, animation_fps, animation_start, animation_end }) {
		field->set_editable(!animation_job);
	}
	animation_directory->set_editable(!animation_job);
	animation_render->set_disabled(animation_job || render_scene->is_disabled() || animation_clip->get_selected() < 0 || animation_camera->get_selected() < 0);
	animation_cancel->set_disabled(!animation_job || cancel->is_disabled());
}

void CyclesEditorPlugin::_render_animation() {
	if (animation_job || live || client->get_state() != CyclesClient::READY) {
		return;
	}
	for (SpinBox *field : { animation_fps, animation_start, animation_end, animation_samples, width, height, bounces, threshold }) {
		if (field->get_line_edit()->is_editing()) {
			field->apply();
		}
	}
	animation_progress->set_value(0);
	AnimationPlayer *player = selected_node<AnimationPlayer>(animation_player);
	Camera3D *camera = selected_node<Camera3D>(animation_camera);
	const String clip = selected_clip(animation_clip);
	if (!player || !player->has_animation(clip) || !camera) {
		animation_status->set_text(TTR("Scene or clip changed. Reopen Animation to refresh the list."));
		return;
	}
	const String path = animation_directory->get_text().strip_edges();
	if (!path.is_absolute_path()) {
		animation_status->set_text(TTR("Enter an absolute output directory, res:// or user:// path."));
		return;
	}
	const int first = animation_start->get_value();
	const int last = animation_end->get_value();
	const double fps = animation_fps->get_value();
	if (first > last || last / fps > player->get_animation(clip)->get_length() + CMP_EPSILON) {
		animation_status->set_text(TTR("Choose an increasing frame range within the clip length."));
		return;
	}
	animation_job = memnew(AnimationJob);
	AnimationJob &job = *animation_job;
	job.directory = ProjectSettings::get_singleton()->globalize_path(path);
	job.device = device->get_selected_id();
	job.samples = animation_samples->get_value();
	job.settings = _get_render_settings();
	job.half = precision->get_selected() == 0 && !_requires_float(job.settings.output);
	job.first = job.current = first;
	job.last = last;
	job.fps = fps;
	const String error = job.prepare(EditorInterface::get_singleton()->get_edited_scene_root(), player, clip, camera);
	if (!error.is_empty()) {
		_finish_animation(error);
		return;
	}
	add_child(job.viewport);
	job.submit(client);
	_process_animation();
	_refresh(true);
}

void CyclesEditorPlugin::_process_animation() {
	AnimationJob &job = *animation_job;
	const int count = job.last - job.first + 1;
	if (client->get_state() == CyclesClient::READY) {
		// A rejected job returns to READY with the last good frame still retained.
		const Ref<Image> result = client->get_frame();
		if (result.is_null() || result->get_instance_id() == job.previous_frame) {
			_finish_animation(client->get_status());
			return;
		}
		const String error = write_frame(job.directory.path_join(frame_name(job.current)), _exr_image(result, job.half));
		if (!error.is_empty()) {
			_finish_animation(error);
			return;
		}
		if (job.current == job.last) {
			animation_progress->set_value(100);
			_finish_animation(vformat(TTR("Saved %d frame(s) to %s."), count, job.directory));
			return;
		}
		job.current++;
		job.submit(client);
	}
	switch (client->get_state()) {
		case CyclesClient::RENDERING:
		case CyclesClient::PAUSING:
		case CyclesClient::PAUSED:
		case CyclesClient::RESUMING:
			animation_progress->set_value(100.0 * (job.current - job.first + client->get_progress()) / count);
			if (job.render_status != client->get_status()) {
				job.render_status = client->get_status();
				animation_status->set_text(vformat(TTR("Frame %d (%d/%d) - %s"), job.current, job.current - job.first + 1, count, job.render_status));
			}
			break;
		default:
			_finish_animation(client->get_status());
	}
}

void CyclesEditorPlugin::_finish_animation(const String &p_message) {
	memdelete(animation_job);
	animation_job = nullptr;
	animation_status->set_text(p_message);
	_refresh_animation();
}

void CyclesEditorPlugin::_close_animation_window() {
	if (animation_job) {
		_cancel();
	}
	animation_window->hide();
}
