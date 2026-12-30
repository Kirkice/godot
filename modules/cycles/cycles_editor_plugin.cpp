#include "cycles_editor_plugin.h"
#include "cycles_viewport.h"

#include "core/io/file_access.h"
#include "core/object/callable_mp.h"
#include "core/os/os.h"
#include "editor/docks/editor_dock.h"
#include "editor/editor_interface.h"
#include "editor/gui/editor_file_dialog.h"
#include "editor/settings/editor_settings.h"
#include "editor/themes/editor_scale.h"
#include "scene/3d/camera_3d.h"
#include "scene/gui/box_container.h"
#include "scene/gui/button.h"
#include "scene/gui/check_box.h"
#include "scene/gui/grid_container.h"
#include "scene/gui/label.h"
#include "scene/gui/line_edit.h"
#include "scene/gui/option_button.h"
#include "scene/gui/progress_bar.h"
#include "scene/gui/scroll_container.h"
#include "scene/gui/spin_box.h"
#include "scene/gui/texture_rect.h"
#include "scene/main/window.h"
#include "scene/resources/image_texture.h"

#include "protocol/gcrs.h"
#include "protocol/render.h"

#include "cycles_settings.h"

static String get_default_server_path() {
	String dir = OS::get_singleton()->get_executable_path().get_base_dir();
	if (dir.ends_with(".app/Contents/MacOS")) {
		dir = dir.get_base_dir().get_base_dir().get_base_dir();
	}
	if (dir.get_file() == "bin") {
		dir = dir.get_base_dir();
	}
#ifdef WINDOWS_ENABLED
	const String server = "bin/godot-cycles-server.exe";
#else
	const String server = "bin/godot-cycles-server";
#endif
	const String component = OS::get_singleton()->get_executable_path().get_base_dir().path_join("Cycles").path_join(server);
	return FileAccess::exists(component) ? component : dir.get_base_dir().path_join("build_cycles_release").path_join(server);
}

void CyclesEditorPlugin::_notification(int p_what) {
	switch (p_what) {
		case NOTIFICATION_ENTER_TREE: {
			client = memnew(CyclesClient);
			_create_dock();
			_create_offline_window();
			_create_surface_window();
			_create_animation_window();
			_refresh(true);
			add_dock(dock);
		} break;
		case NOTIFICATION_PROCESS: {
			client->poll();
			if (animation_job) {
				_process_animation();
			}
			_refresh();
			if (live && state != CyclesClient::STARTING) {
				if (state == CyclesClient::FAILED || state == CyclesClient::OFFLINE || state == CyclesClient::STOPPING ||
						!live->update(*client, device->get_selected_id(), samples->get_value(), bounces->get_value(), denoise->is_pressed(), threshold->get_value(), exposure->get_value(), transform->get_selected() == 1)) {
					const bool local_error = client->get_status() != last_status;
					_toggle_live(false);
					if (local_error) {
						_set_status(client->get_status());
					}
				} else {
					_refresh();
				}
			}
		} break;
		case NOTIFICATION_EXIT_TREE: {
			set_process(false);
			if (animation_job) {
				_finish_animation(TTR("Animation canceled."));
			}
			if (live) {
				memdelete(live);
				live = nullptr;
			}
			EditorSettings::get_singleton()->disconnect("settings_changed", callable_mp(this, &CyclesEditorPlugin::_load_path));
			remove_dock(dock);
			memdelete(dock);
			dock = nullptr;
			memdelete(client);
			client = nullptr;
			frame.unref();
			export_frame.unref();
		} break;
	}
}

void CyclesEditorPlugin::_create_dock() {
	dock = memnew(EditorDock);
	dock->set_name("Cycles");
	dock->set_default_slot(EditorDock::DOCK_SLOT_BOTTOM);
	dock->set_available_layouts(EditorDock::DOCK_LAYOUT_HORIZONTAL | EditorDock::DOCK_LAYOUT_FLOATING);

	HBoxContainer *layout = memnew(HBoxContainer);
	dock->add_child(layout);
	preview = memnew(TextureRect);
	preview->set_name("Preview");
	preview->set_expand_mode(TextureRect::EXPAND_IGNORE_SIZE);
	preview->set_stretch_mode(TextureRect::STRETCH_KEEP_ASPECT_CENTERED);
	preview->set_custom_minimum_size(Size2(128, 128) * EDSCALE);
	preview->set_tooltip_text(TTR("Last completed render. Open Offline for display settings and full resolution."));
	layout->add_child(preview);

	VBoxContainer *controls = memnew(VBoxContainer);
	controls->set_h_size_flags(Control::SIZE_EXPAND_FILL);
	layout->add_child(controls);

	HBoxContainer *connection = memnew(HBoxContainer);
	controls->add_child(connection);
	connection->add_child(memnew(Label(TTR("Server"))));
	server_path = memnew(LineEdit);
	server_path->set_name("ServerPath");
	server_path->set_h_size_flags(Control::SIZE_EXPAND_FILL);
	server_path->set_placeholder(get_default_server_path());
	server_path->connect("focus_exited", callable_mp(this, &CyclesEditorPlugin::_store_path));
	server_path->connect("text_submitted", callable_mp(this, &CyclesEditorPlugin::_store_path).unbind(1));
	connection->add_child(server_path);
	EDITOR_DEF(SERVER_PATH_SETTING, server_path->get_placeholder());
	EditorSettings::get_singleton()->add_property_hint(PropertyInfo(Variant::STRING, SERVER_PATH_SETTING, PROPERTY_HINT_GLOBAL_FILE));
	EditorSettings::get_singleton()->connect("settings_changed", callable_mp(this, &CyclesEditorPlugin::_load_path));
	_load_path();

	server = memnew(Button);
	server->set_name("Server");
	server->connect("pressed", callable_mp(this, &CyclesEditorPlugin::_toggle_server));
	connection->add_child(server);

	live_button = memnew(Button(TTR("Live 3D")));
	live_button->set_name("Live3D");
	live_button->set_toggle_mode(true);
	live_button->set_tooltip_text(TTR("Path trace the first 3D editor view. Uses the selected device, sample limit and Offline quality settings. Exit camera preview before enabling."));
	live_button->connect("toggled", callable_mp(this, &CyclesEditorPlugin::_toggle_live));
	connection->add_child(live_button);

	Button *open = memnew(Button(TTR("Offline...")));
	open->set_name("Offline");
	open->set_tooltip_text(TTR("Configure scene rendering, inspect the result and set EXR precision."));
	open->connect("pressed", callable_mp(this, &CyclesEditorPlugin::_show_offline_window));
	connection->add_child(open);

	animation_button = memnew(Button(TTR("Animation...")));
	animation_button->set_name("AnimationBake");
	animation_button->set_tooltip_text(TTR("Render an AnimationPlayer clip to numbered EXRs using Offline settings."));
	animation_button->connect("pressed", callable_mp(this, &CyclesEditorPlugin::_show_animation_window));
	connection->add_child(animation_button);

	HBoxContainer *options = memnew(HBoxContainer);
	controls->add_child(options);
	options->add_child(memnew(Label(TTR("Device"))));
	device = memnew(OptionButton);
	device->set_name("Device");
	device->set_h_size_flags(Control::SIZE_EXPAND_FILL);
	device->set_fit_to_longest_item(false);
	device->set_clip_text(true);
	options->add_child(device);
	options->add_child(memnew(Label(TTR("Samples"))));
	samples = memnew(SpinBox);
	samples->set_name("Samples");
	samples->set_min(1);
	samples->set_max(gcrs::MAX_SAMPLES);
	samples->set_step(1);
	samples->set_value(64);
	options->add_child(samples);

	HBoxContainer *actions = memnew(HBoxContainer);
	controls->add_child(actions);
	view = memnew(OptionButton);
	view->set_name("View");
	view->add_item(TTR("Scene Camera"));
	view->add_item(TTR("Editor View"));
	view->set_tooltip_text(TTR("Use the current Camera3D (or the first camera) or the first 3D editor viewport."));
	options->add_child(view);
	render_scene = memnew(Button(TTR("Render Scene")));
	render_scene->set_name("RenderScene");
	render_scene->set_tooltip_text(TTR("Render the edited scene with the settings in Offline."));
	render_scene->connect("pressed", callable_mp(this, &CyclesEditorPlugin::_render).bind(false));
	actions->add_child(render_scene);
	render = memnew(Button(TTR("Calibration")));
	render->set_name("Render");
	render->set_tooltip_text(TTR("Render the Cycles calibration scene, not the edited Godot scene."));
	render->connect("pressed", callable_mp(this, &CyclesEditorPlugin::_render).bind(true));
	actions->add_child(render);
	pause = memnew(Button);
	pause->set_name("Pause");
	pause->connect("pressed", callable_mp(this, &CyclesEditorPlugin::_toggle_pause));
	actions->add_child(pause);
	cancel = memnew(Button(TTR("Cancel")));
	cancel->set_name("Cancel");
	cancel->connect("pressed", callable_mp(this, &CyclesEditorPlugin::_cancel));
	actions->add_child(cancel);
	surface_button = memnew(Button(TTR("Surface Bake...")));
	surface_button->set_name("SurfaceBake");
	surface_button->set_tooltip_text(TTR("Bake static mesh colors to UV2 or restore their original materials."));
	surface_button->connect("pressed", callable_mp(this, &CyclesEditorPlugin::_show_surface_window));
	actions->add_child(surface_button);
	reflection_button = memnew(Button(TTR("Bake Reflection")));
	reflection_button->set_name("BakeReflection");
	reflection_button->set_tooltip_text(TTR("Bake the selected ReflectionProbe to a local HDR cubemap using the dock sample count and Offline bounce limit. Save the scene to keep it."));
	reflection_button->connect("pressed", callable_mp(this, &CyclesEditorPlugin::_bake_reflection));
	actions->add_child(reflection_button);
	actions->add_spacer();
	save = memnew(Button(TTR("Save EXR...")));
	save->set_name("SaveEXR");
	save->set_tooltip_text(TTR("Save the linear result using the EXR precision selected in Offline."));
	save->set_disabled(true);
	save->connect("pressed", callable_mp(this, &CyclesEditorPlugin::_choose_file));
	actions->add_child(save);

	progress = memnew(ProgressBar);
	progress->set_name("Progress");
	progress->set_step(0.01);
	controls->add_child(progress);
	status = memnew(Label);
	status->set_name("Status");
	status->set_clip_text(true);
	controls->add_child(status);

	save_dialog = memnew(EditorFileDialog);
	save_dialog->set_name("SaveDialog");
	save_dialog->set_title(TTR("Save Cycles Render"));
	save_dialog->set_access(FileDialog::ACCESS_FILESYSTEM);
	save_dialog->set_file_mode(FileDialog::FILE_MODE_SAVE_FILE);
	save_dialog->add_filter("*.exr", "OpenEXR");
	save_dialog->set_current_file("cycles.exr");
	save_dialog->connect("file_selected", callable_mp(this, &CyclesEditorPlugin::_save_exr));
	save_dialog->connect("canceled", callable_mp(this, &CyclesEditorPlugin::_cancel_save));
	dock->add_child(save_dialog);
}

void CyclesEditorPlugin::_create_offline_window() {
	offline = memnew(Window);
	offline->set_name("OfflineWindow");
	offline->set_title(TTR("Cycles - Offline Render"));
	offline->hide();
	offline->set_transient(true);
	offline->set_min_size(Size2(600, 340) * EDSCALE);
	offline->connect("close_requested", callable_mp(offline, &Window::hide));
	dock->add_child(offline);

	HBoxContainer *layout = memnew(HBoxContainer);
	offline->add_child(layout);
	layout->set_anchors_and_offsets_preset(Control::PRESET_FULL_RECT, Control::PRESET_MODE_MINSIZE, 8 * EDSCALE);
	ScrollContainer *sidebar = memnew(ScrollContainer);
	sidebar->set_custom_minimum_size(Size2(320, 0) * EDSCALE);
	sidebar->set_horizontal_scroll_mode(ScrollContainer::SCROLL_MODE_DISABLED);
	sidebar->set_follow_focus(true);
	layout->add_child(sidebar);
	VBoxContainer *settings = memnew(VBoxContainer);
	settings->set_h_size_flags(Control::SIZE_EXPAND_FILL);
	sidebar->add_child(settings);

	HBoxContainer *connection = memnew(HBoxContainer);
	settings->add_child(connection);
	connection->add_child(memnew(Label(TTR("Cycles Server"))));
	connection->add_spacer();
	offline_server = memnew(Button);
	offline_server->set_name("OfflineServer");
	offline_server->connect("pressed", callable_mp(this, &CyclesEditorPlugin::_toggle_server));
	connection->add_child(offline_server);

	Label *hint = memnew(Label(TTR("Choose device and camera in the Cycles dock.")));
	hint->set_autowrap_mode(TextServer::AUTOWRAP_WORD_SMART);
	settings->add_child(hint);
	GridContainer *grid = memnew(GridContainer);
	grid->set_columns(2);
	settings->add_child(grid);

	auto add_field = [&](Control *p_field, const String &p_name, const String &p_label) {
		grid->add_child(memnew(Label(p_label)));
		p_field->set_name(p_name);
		p_field->set_accessibility_name(p_label);
		p_field->set_h_size_flags(Control::SIZE_EXPAND_FILL);
		grid->add_child(p_field);
	};
	auto add_number = [&](const String &p_name, const String &p_label, double p_min, double p_max, double p_step, double p_value) {
		SpinBox *field = memnew(SpinBox);
		field->set_min(p_min);
		field->set_max(p_max);
		field->set_step(p_step);
		field->set_value(p_value);
		field->get_line_edit()->set_accessibility_name(p_label);
		add_field(field, p_name, p_label);
		return field;
	};
	const gcrs::RenderSettings defaults;
	width = add_number("Width", TTR("Width (px)"), 1, gcrs::MAX_DIMENSION, 1, defaults.width);
	height = add_number("Height", TTR("Height (px)"), 1, gcrs::MAX_DIMENSION, 1, defaults.height);
	offline_samples = memnew(SpinBox);
	samples->share(offline_samples);
	add_field(offline_samples, "OfflineSamples", TTR("Samples"));
	bounces = add_number("Bounces", TTR("Max Bounces"), 0, 128, 1, defaults.bounces);
	threshold = add_number("NoiseThreshold", TTR("Noise Threshold"), 0, 1, 0.0001, defaults.noise_threshold);
	threshold->set_tooltip_text(TTR("Adaptive sampling stops at this noise level. Set to 0 for fixed sampling."));
	output = memnew(OptionButton);
	output->set_fit_to_longest_item(false);
	output->set_clip_text(true);
	const String passes[] = {
		TTR("Combined"), TTR("Diffuse Direct"), TTR("Diffuse Indirect"), TTR("Glossy Direct"), TTR("Glossy Indirect"),
		TTR("Transmission Direct"), TTR("Transmission Indirect"), TTR("Emission"), TTR("Environment"), TTR("AO"),
		TTR("Depth"), TTR("Normal"), TTR("Position"), TTR("Object ID"), TTR("Material ID"), TTR("Denoising Albedo"), TTR("Denoising Normal"),
	};
	static_assert(sizeof(passes) / sizeof(passes[0]) == uint32_t(gcrs::Output::Count));
	for (const String &pass : passes) {
		output->add_item(pass);
	}
	add_field(output, "Output", TTR("Render Pass"));
	denoise = memnew(CheckBox(TTR("Denoise (OIDN)")));
	denoise->set_name("Denoise");
	denoise->set_pressed(defaults.denoise);
	denoise->set_tooltip_text(TTR("Use Open Image Denoise on the Combined pass with albedo and normal guides."));
	output->connect("item_selected", callable_mp(this, &CyclesEditorPlugin::_select_pass));
	settings->add_child(denoise);
	transparent = memnew(CheckBox(TTR("Transparent Background")));
	transparent->set_name("Transparent");
	transparent->set_pressed(defaults.transparent);
	settings->add_child(transparent);

	HBoxContainer *actions = memnew(HBoxContainer);
	settings->add_child(actions);
	offline_render = memnew(Button(TTR("Render Scene")));
	offline_render->set_name("OfflineRender");
	offline_render->set_h_size_flags(Control::SIZE_EXPAND_FILL);
	offline_render->connect("pressed", callable_mp(this, &CyclesEditorPlugin::_render).bind(false));
	actions->add_child(offline_render);
	offline_pause = memnew(Button);
	offline_pause->set_name("OfflinePause");
	offline_pause->connect("pressed", callable_mp(this, &CyclesEditorPlugin::_toggle_pause));
	actions->add_child(offline_pause);
	offline_cancel = memnew(Button(TTR("Cancel")));
	offline_cancel->set_name("OfflineCancel");
	offline_cancel->connect("pressed", callable_mp(this, &CyclesEditorPlugin::_cancel));
	actions->add_child(offline_cancel);
	ProgressBar *offline_progress = memnew(ProgressBar);
	offline_progress->set_name("OfflineProgress");
	progress->share(offline_progress);
	settings->add_child(offline_progress);

	settings->add_child(memnew(Label(TTR("Display (preview only)"))));
	grid = memnew(GridContainer);
	grid->set_columns(2);
	settings->add_child(grid);
	exposure = add_number("Exposure", TTR("Exposure (EV)"), -20, 20, 0.1, 0);
	exposure->connect("value_changed", callable_mp(this, &CyclesEditorPlugin::_apply_display).unbind(1));
	transform = memnew(OptionButton);
	transform->add_item(TTR("Standard sRGB"));
	transform->add_item(TTR("Filmic (ACES fit)"));
	transform->connect("item_selected", callable_mp(this, &CyclesEditorPlugin::_apply_display).unbind(1));
	add_field(transform, "ViewTransform", TTR("View Transform"));
	precision = memnew(OptionButton);
	precision->add_item(TTR("Half (16-bit)"));
	precision->add_item(TTR("Float (32-bit)"));
	precision->set_tooltip_text(TTR("Save raw linear values. Use Float for depth, IDs and high dynamic range data."));
	add_field(precision, "EXRPrecision", TTR("EXR Precision"));
	offline_save = memnew(Button(TTR("Save EXR...")));
	offline_save->set_name("OfflineSaveEXR");
	offline_save->set_disabled(true);
	offline_save->connect("pressed", callable_mp(this, &CyclesEditorPlugin::_choose_file));
	settings->add_child(offline_save);

	VBoxContainer *viewer = memnew(VBoxContainer);
	viewer->set_h_size_flags(Control::SIZE_EXPAND_FILL);
	layout->add_child(viewer);
	HBoxContainer *bar = memnew(HBoxContainer);
	viewer->add_child(bar);
	frame_info = memnew(Label(TTR("No completed render")));
	frame_info->set_name("FrameInfo");
	frame_info->set_h_size_flags(Control::SIZE_EXPAND_FILL);
	frame_info->set_clip_text(true);
	bar->add_child(frame_info);
	zoom = memnew(OptionButton);
	zoom->set_name("Zoom");
	zoom->set_accessibility_name(TTR("Result Zoom"));
	zoom->add_item(TTR("Fit"), 0);
	for (int percent : { 25, 50, 100, 200, 400, 800 }) {
		zoom->add_item(itos(percent) + "%", percent);
	}
	zoom->connect("item_selected", callable_mp(this, &CyclesEditorPlugin::_update_zoom).unbind(1));
	bar->add_child(zoom);
	ScrollContainer *scroll = memnew(ScrollContainer);
	scroll->set_v_size_flags(Control::SIZE_EXPAND_FILL);
	viewer->add_child(scroll);
	result_preview = memnew(TextureRect);
	result_preview->set_name("ResultPreview");
	result_preview->set_expand_mode(TextureRect::EXPAND_IGNORE_SIZE);
	result_preview->set_stretch_mode(TextureRect::STRETCH_KEEP_ASPECT_CENTERED);
	scroll->add_child(result_preview);
	offline_status = memnew(Label);
	offline_status->set_name("OfflineStatus");
	offline_status->set_clip_text(true);
	viewer->add_child(offline_status);
}

void CyclesEditorPlugin::_show_offline_window() {
	if (offline->is_visible()) {
		offline->grab_focus();
	} else {
		offline->popup_centered_clamped(Size2(1120, 700) * EDSCALE);
	}
}

void CyclesEditorPlugin::_set_status(const String &p_message) {
	for (Label *label : { status, offline_status }) {
		label->set_text(p_message);
		label->set_tooltip_text(p_message);
	}
}

void CyclesEditorPlugin::_select_pass(int p_index) {
	denoise->set_disabled(p_index != int(gcrs::Output::Combined));
}

void CyclesEditorPlugin::_update_zoom() {
	const int percent = zoom->get_selected_id();
	const BitField<Control::SizeFlags> flags = Control::SIZE_EXPAND | (percent ? Control::SIZE_SHRINK_CENTER : Control::SIZE_FILL);
	result_preview->set_h_size_flags(flags);
	result_preview->set_v_size_flags(flags);
	result_preview->set_custom_minimum_size(frame.is_valid() ? Size2(frame->get_size()) * (percent / 100.0f) : Size2());
}

void CyclesEditorPlugin::_load_path() {
	// Executable paths must come from local editor settings, never project overrides.
	if (!server_path->has_focus()) {
		const String path = EditorSettings::get_singleton()->get(SERVER_PATH_SETTING);
		server_path->set_text(path);
		server_path->set_tooltip_text(path);
	}
}

void CyclesEditorPlugin::_store_path() {
	String path = server_path->get_text().strip_edges();
	if (path.is_empty()) {
		path = server_path->get_placeholder();
	}
	server_path->set_text(path);
	server_path->set_tooltip_text(path);
	EditorSettings::get_singleton()->set_setting(SERVER_PATH_SETTING, path);
}

void CyclesEditorPlugin::_toggle_live(bool p_enabled) {
	if (p_enabled == bool(live)) {
		return;
	}
	if (p_enabled) {
		if (!EditorInterface::get_singleton()->get_edited_scene_root()) {
			live_button->set_pressed_no_signal(false);
			_set_status(TTR("Open a 3D scene before starting Live 3D."));
			return;
		}
		live = memnew(CyclesViewport);
		if (state == CyclesClient::OFFLINE || state == CyclesClient::FAILED) {
			_store_path();
			client->start(server_path->get_text());
			if (client->get_state() == CyclesClient::FAILED) {
				memdelete(live);
				live = nullptr;
				live_button->set_pressed_no_signal(false);
			}
		}
	} else {
		client->cancel();
		memdelete(live);
		live = nullptr;
		live_button->set_pressed_no_signal(false);
	}
	_refresh(true);
	if (!live && state == CyclesClient::READY && !client->preview_failed()) {
		_set_status(TTR("Live 3D stopped."));
	}
}

void CyclesEditorPlugin::_toggle_server() {
	if (state == CyclesClient::OFFLINE || state == CyclesClient::FAILED) {
		_store_path();
		client->start(server_path->get_text());
	} else {
		client->stop();
		if (animation_job) {
			_finish_animation(TTR("Animation canceled."));
		}
	}
	_refresh();
}

static Camera3D *find_scene_camera(Node *p_node) {
	Camera3D *first = Object::cast_to<Camera3D>(p_node);
	for (int i = 0; i < p_node->get_child_count(); i++) {
		Node *child = p_node->get_child(i);
		if (Object::cast_to<Viewport>(child)) {
			continue;
		}
		Camera3D *camera = find_scene_camera(child);
		if (camera && camera->is_current()) {
			return camera;
		}
		if (!first) {
			first = camera;
		}
	}
	return first;
}

gcrs::RenderSettings CyclesEditorPlugin::_get_render_settings() const {
	gcrs::RenderSettings settings;
	settings.width = width->get_value();
	settings.height = height->get_value();
	settings.bounces = bounces->get_value();
	settings.noise_threshold = threshold->get_value();
	settings.output = gcrs::Output(output->get_selected());
	settings.denoise = settings.output == gcrs::Output::Combined && denoise->is_pressed();
	settings.transparent = transparent->is_pressed();
	return settings;
}
void CyclesEditorPlugin::_render(bool p_calibration) {
	for (SpinBox *field : { samples, offline_samples, width, height, bounces, threshold }) {
		if (field->get_line_edit()->is_editing()) {
			field->apply();
		}
	}
	if (p_calibration) {
		client->render(device->get_selected_id(), samples->get_value());
	} else {
		EditorInterface *editor = EditorInterface::get_singleton();
		Node *root = editor->get_edited_scene_root();
		if (!root) {
			_set_status(TTR("Open a 3D scene before rendering."));
			return;
		}
		Camera3D *camera = nullptr;
		if (view->get_selected() == 0) {
			camera = find_scene_camera(root);
		} else if (SubViewport *viewport = editor->get_editor_viewport_3d()) {
			camera = viewport->get_camera_3d();
		}
		if (!camera) {
			_set_status(TTR("Add a Camera3D or choose Editor View."));
			return;
		}
		client->render_scene(device->get_selected_id(), samples->get_value(), root, camera, _get_render_settings());
	}
	_refresh();
}

void CyclesEditorPlugin::_toggle_pause() {
	if (state == CyclesClient::PAUSED) {
		client->resume();
	} else {
		client->pause();
	}
	_refresh();
}

void CyclesEditorPlugin::_cancel() {
	client->cancel();
	if (animation_job) {
		_finish_animation(TTR("Animation canceled."));
	}
	_refresh();
}

void CyclesEditorPlugin::_refresh(bool p_force) {
	if (p_force || state != client->get_state()) {
		state = client->get_state();
		const bool inactive = state == CyclesClient::OFFLINE || state == CyclesClient::FAILED;
		const bool ready = state == CyclesClient::READY;
		const bool can_pause = state == CyclesClient::RENDERING || state == CyclesClient::PAUSED;
		set_process(!inactive);
		server_path->set_editable(inactive);
		server->set_text(state == CyclesClient::FAILED ? TTR("Restart") : (inactive ? TTR("Start") : TTR("Stop")));
		server->set_disabled(state == CyclesClient::STOPPING);
		offline_server->set_text(server->get_text());
		offline_server->set_disabled(server->is_disabled());
		if (inactive) {
			device->clear();
		} else if (ready && device->get_item_count() == 0) {
			for (const CyclesClient::Device &entry : client->get_devices()) {
				const String backend = entry.id == gcrs::METAL ? "Metal" : entry.id == gcrs::CUDA ? "CUDA" : entry.id == gcrs::OPTIX ? "OptiX" : "CPU";
				device->add_item(backend + ": " + entry.name, entry.id);
			}
		}
		live_button->set_disabled(!live && !inactive && !ready);
		surface_button->set_disabled(live || (!inactive && !ready));
		reflection_button->set_disabled(surface_button->is_disabled());
		device->set_disabled(!ready || live);
		samples->set_editable(inactive || ready || live);
		offline_samples->set_editable(inactive || ready || live);
		render->set_disabled(live || !ready || device->get_selected() < 0);
		render_scene->set_disabled(render->is_disabled());
		view->set_disabled(!ready || live);
		pause->set_text(state == CyclesClient::PAUSED ? TTR("Resume") : TTR("Pause"));
		pause->set_disabled(live || !can_pause);
		cancel->set_disabled(live || (!can_pause && state != CyclesClient::PAUSING && state != CyclesClient::RESUMING));
		offline_render->set_disabled(render_scene->is_disabled());
		offline_pause->set_text(pause->get_text());
		offline_pause->set_disabled(pause->is_disabled());
		offline_cancel->set_disabled(cancel->is_disabled());
		_refresh_animation();
		_update_preview();
	}

	const String message = client->get_status();
	if (p_force || last_status != message) {
		last_status = message;
		_set_status(message);
	}
	const float current_progress = client->get_progress();
	if (p_force || !Math::is_equal_approx(last_progress, current_progress)) {
		last_progress = current_progress;
		progress->set_value(current_progress * 100.0);
	}
}

bool CyclesEditorPlugin::_requires_float(gcrs::Output p_output) {
	// Half cannot represent the depth miss sentinel (1e10) or all integer mask IDs.
	return p_output == gcrs::Output::Depth || p_output == gcrs::Output::ObjectID || p_output == gcrs::Output::MaterialID;
}
void CyclesEditorPlugin::_update_preview() {
	const Ref<Image> result = client->get_frame();
	if (result.is_null() || result == frame || device->get_selected() < 0) {
		return;
	}
	frame = result;
	const gcrs::Output pass = client->get_frame_settings().output;
	const String description = vformat("%s | %d x %d | %s", output->get_item_text(int(pass)), frame->get_width(), frame->get_height(), device->get_item_text(device->get_selected()));
	frame_info->set_text(description);
	frame_info->set_tooltip_text(description);
	const bool require_float = _requires_float(pass);
	precision->set_item_disabled(0, require_float);
	if (require_float) {
		precision->select(1);
	}
	const bool color_pass = pass < gcrs::Output::AO;
	exposure->set_editable(color_pass);
	transform->set_disabled(!color_pass);
	_apply_display();
	_update_zoom();
	save->set_disabled(false);
	offline_save->set_disabled(false);
}

// Quantize only the preview. A shared lookup avoids three power functions per pixel.
struct CyclesDisplayTransfer {
	static constexpr int STEPS = 8192;
	uint8_t srgb[STEPS + 1];

	CyclesDisplayTransfer() {
		for (int i = 0; i <= STEPS; i++) {
			srgb[i] = uint8_t(Color(float(i) / STEPS, 0, 0).linear_to_srgb().r * 255 + 0.5f);
		}
	}

	uint8_t encode(float p_linear, bool p_filmic) const {
		if (!(p_linear > 0)) {
			return 0;
		}
		if (p_filmic) {
			// Narkowicz filmic fit, followed by the same sRGB display transfer.
			float x = MIN(p_linear, 8.0f);
			p_linear = x * (2.51f * x + 0.03f) / (x * (2.43f * x + 0.59f) + 0.14f);
		}
		return srgb[int(MIN(p_linear, 1.0f) * STEPS + 0.5f)];
	}
};

static uint8_t display_byte(float p_value) {
	return uint8_t(CLAMP(p_value, 0.0f, 1.0f) * 255 + 0.5f);
}

void CyclesEditorPlugin::_apply_display() {
	if (frame.is_null()) {
		return;
	}
	using gcrs::Output;
	static const CyclesDisplayTransfer transfer;
	const Output pass = client->get_frame_settings().output;
	const float gain = pass < Output::AO ? Math::pow(2.0f, float(exposure->get_value())) : 1.0f;
	const bool filmic = pass < Output::AO && transform->get_selected() == 1;
	const int count = frame->get_width() * frame->get_height();
	Ref<Image> display = Image::create_empty(frame->get_width(), frame->get_height(), false, Image::FORMAT_RGBA8);
	const float *src = reinterpret_cast<const float *>(frame->ptr());
	uint8_t *dst = display->ptrw();
	for (int i = 0; i < count; i++, src += 4, dst += 4) {
		dst[3] = 255;
		switch (pass) {
			case Output::Depth: {
				// Near is white; background and distant points approach black.
				dst[0] = dst[1] = dst[2] = src[0] > 0 ? display_byte(1.0f / (1.0f + src[0])) : 0;
			} break;
			case Output::Normal:
			case Output::DenoisingNormal:
			case Output::Position: {
				for (int c = 0; c < 3; c++) {
					float x = src[c];
					if (pass == Output::Position) {
						x /= 1.0f + Math::abs(x);
					}
					dst[c] = display_byte(0.5f * x + 0.5f);
				}
			} break;
			case Output::ObjectID:
			case Output::MaterialID: {
				// Spread consecutive IDs across the color wheel; leave ID 0 black.
				const uint32_t id = uint32_t(src[0]);
				const uint32_t hash = id * 2654435769U;
				dst[0] = uint8_t(hash >> 24);
				dst[1] = uint8_t(hash >> 16);
				dst[2] = uint8_t(hash >> 8);
			} break;
			default: {
				float scale = gain;
				if (pass == Output::Combined) {
					// Cycles film is premultiplied; TextureRect expects straight alpha.
					dst[3] = display_byte(src[3]);
					if (src[3] > 0 && src[3] < 1) {
						scale /= src[3];
					}
				}
				for (int c = 0; c < 3; c++) {
					dst[c] = transfer.encode(src[c] * scale, filmic);
				}
			} break;
		}
	}
	Ref<ImageTexture> texture = preview->get_texture();
	if (texture.is_valid() && texture->get_size() == Size2(frame->get_size())) {
		texture->update(display);
	} else {
		texture = ImageTexture::create_from_image(display);
		preview->set_texture(texture);
		result_preview->set_texture(texture);
	}
}

void CyclesEditorPlugin::_choose_file() {
	// Keep the selected frame even if a new render finishes while the dialog is open.
	export_frame = frame;
	export_half = precision->get_selected() == 0;
	Node *parent = offline->is_visible() ? static_cast<Node *>(offline) : static_cast<Node *>(dock);
	if (save_dialog->get_parent() != parent) {
		save_dialog->reparent(parent);
	}
	save_dialog->popup_file_dialog();
}

Ref<Image> CyclesEditorPlugin::_exr_image(const Ref<Image> &p_image, bool p_half) {
	if (!p_half) {
		return p_image;
	}
	// Share the source buffer until conversion; never mutate the retained RGBAF frame.
	Ref<Image> half = Image::create_from_data(p_image->get_width(), p_image->get_height(), false, Image::FORMAT_RGBAF, p_image->get_data());
	half->convert(Image::FORMAT_RGBAH);
	return half;
}

void CyclesEditorPlugin::_save_exr(const String &p_path) {
	const Error err = _exr_image(export_frame, export_half)->save_exr(p_path);
	export_frame.unref();
	_set_status(err == OK ? vformat(TTR("Saved %s"), p_path) : vformat(TTR("Could not save %s: %s"), p_path, error_names[err]));
}

void CyclesEditorPlugin::_cancel_save() {
	export_frame.unref();
}
