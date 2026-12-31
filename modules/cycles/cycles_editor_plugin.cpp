#include "cycles_editor_plugin.h"
#include "cycles_viewport.h"

#include "core/config/engine.h"
#include "core/io/file_access.h"
#include "core/object/callable_mp.h"
#include "core/os/os.h"
#include "editor/docks/editor_dock.h"
#include "editor/editor_interface.h"
#include "editor/editor_node.h"
#include "editor/editor_string_names.h"
#include "editor/gui/editor_file_dialog.h"
#include "editor/run/editor_run_bar.h"
#include "editor/scene/3d/lightmap_gi_editor_plugin.h"
#include "editor/scene/3d/node_3d_editor_plugin.h"
#include "editor/scene/3d/node_3d_editor_viewport.h"
#include "editor/settings/editor_settings.h"
#include "editor/themes/editor_scale.h"
#include "scene/3d/camera_3d.h"
#include "scene/3d/lightmap_gi.h"
#include "scene/gui/box_container.h"
#include "scene/gui/button.h"
#include "scene/gui/check_button.h"
#include "scene/gui/foldable_container.h"
#include "scene/gui/label.h"
#include "scene/gui/line_edit.h"
#include "scene/gui/option_button.h"
#include "scene/gui/progress_bar.h"
#include "scene/gui/scroll_container.h"
#include "scene/gui/spin_box.h"
#include "scene/gui/texture_rect.h"
#include "scene/main/window.h"
#include "scene/resources/image_texture.h"
#include "scene/resources/style_box_flat.h"

#include "protocol/gcrs.h"
#include "protocol/render.h"

#include "cycles_settings.h"

// A server session owns a single scene snapshot, active job and preview buffer.
// Reuse the dock's session for view 0; only visible splits need extra workers.
struct CyclesLivePreview {
	struct View {
		CyclesViewport preview;
		CyclesClient *worker = nullptr;

		explicit View(unsigned int p_index) :
				preview(p_index) {}
		~View() {
			if (worker) {
				memdelete(worker);
			}
		}
	};

	View *views[Node3DEditor::VIEWPORTS_COUNT] = {};

	~CyclesLivePreview() {
		for (View *view : views) {
			if (view) {
				memdelete(view);
			}
		}
	}
};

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
			if (Engine::get_singleton()->is_recovery_mode_hint()) {
				return;
			}
			client = memnew(CyclesClient);
			_create_dock();
			_create_toolbar();
			_create_offline_window();
			_create_surface_window();
			_create_animation_window();
			_refresh(true);
			add_dock(dock);
			dock->connect("visibility_changed", callable_mp(this, &CyclesEditorPlugin::_on_dock_visibility_changed), CONNECT_DEFERRED);
			callable_mp(this, &CyclesEditorPlugin::_on_dock_visibility_changed).call_deferred();
		} break;
		case NOTIFICATION_PROCESS: {
			client->poll();
			if (animation_job) {
				_process_animation();
			}
			_refresh();
			if (live && state != CyclesClient::STARTING) {
				_update_live();
			}
		} break;
		case NOTIFICATION_EXIT_TREE: {
			if (!client) {
				return;
			}
			set_process(false);
			if (animation_job) {
				_finish_animation(TTR("Animation canceled."));
			}
			if (live) {
				memdelete(live);
				live = nullptr;
			}
			EditorRunBar::get_singleton()->disconnect("theme_changed", callable_mp(this, &CyclesEditorPlugin::_update_toolbar_theme));
			memdelete(live_button);
			live_button = nullptr;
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

void CyclesEditorPlugin::_create_toolbar() {
	EditorRunBar *run_bar = EditorRunBar::get_singleton();
	HBoxContainer *buttons = run_bar->get_buttons_container();
	live_button = memnew(Button);
	live_button->set_name("Live3D");
	live_button->set_theme_type_variation("RunBarButton");
	live_button->set_focus_mode(Control::FOCUS_ACCESSIBILITY);
	live_button->set_accessibility_name(TTR("Cycles Preview"));
	live_button->set_tooltip_text(TTR("Toggle Cycles path tracing in all 3D viewports."));
	live_button->set_toggle_mode(true);
	live_button->set_button_mask(MouseButtonMask::LEFT);
	live_button->connect("toggled", callable_mp(this, &CyclesEditorPlugin::_toggle_live));
	buttons->add_child(live_button);
	buttons->move_child(live_button, buttons->get_child(0)->get_name() == SNAME("RustBuildMenu") ? 1 : 0);
	run_bar->connect("theme_changed", callable_mp(this, &CyclesEditorPlugin::_update_toolbar_theme));
	_update_toolbar_theme();
}

void CyclesEditorPlugin::_update_toolbar_theme() {
	live_button->set_button_icon(live_button->get_editor_theme_icon(SNAME("Cycles")));
	const Color accent = live_button->get_theme_color(SNAME("accent_color"), EditorStringName(Editor));
	Ref<StyleBoxFlat> active;
	active.instantiate();
	active->set_corner_radius_all(4 * EDSCALE);
	active->set_content_margin_all(0);
	active->set_bg_color(accent * Color(1, 1, 1, 0.2f));
	live_button->add_theme_style_override("pressed", active);
	live_button->add_theme_style_override("hover_pressed", active);
	live_button->add_theme_color_override("icon_pressed_color", accent);
	live_button->add_theme_color_override("icon_hover_pressed_color", accent);
	for (Button *tab : tabs) {
		tab->add_theme_style_override("pressed", active);
		tab->add_theme_style_override("hover_pressed", active);
		tab->add_theme_color_override("font_pressed_color", accent);
		tab->add_theme_color_override("font_hover_pressed_color", accent);
	}
}
namespace {
VBoxContainer *cycles_section(VBoxContainer *p_parent, const String &p_title, const StringName &p_icon) {
	FoldableContainer *section = memnew(FoldableContainer(p_title));
	p_parent->add_child(section);
	const Ref<Theme> theme = EditorNode::get_singleton()->get_editor_theme();
	section->add_theme_font_override("font", theme->get_font(SNAME("bold"), EditorStringName(EditorFonts)));
	TextureRect *icon = memnew(TextureRect);
	icon->set_texture(theme->get_icon(p_icon, EditorStringName(EditorIcons)));
	icon->set_mouse_filter(Control::MOUSE_FILTER_IGNORE);
	icon->set_stretch_mode(TextureRect::STRETCH_KEEP_CENTERED);
	section->add_title_bar_control(icon);
	VBoxContainer *body = memnew(VBoxContainer);
	section->add_child(body);
	return body;
}

void cycles_field(VBoxContainer *p_parent, Control *p_control, const String &p_name, const String &p_title) {
	HBoxContainer *row = memnew(HBoxContainer);
	p_parent->add_child(row);
	Label *label = memnew(Label(p_title));
	label->set_text_overrun_behavior(TextServer::OVERRUN_TRIM_ELLIPSIS);
	label->set_tooltip_text(p_title);
	label->set_h_size_flags(Control::SIZE_EXPAND_FILL);
	label->set_stretch_ratio(0.8);
	row->add_child(label);
	p_control->set_name(p_name);
	p_control->set_accessibility_name(p_title);
	p_control->set_h_size_flags(Control::SIZE_EXPAND_FILL);
	row->add_child(p_control);
}

OptionButton *cycles_choice(VBoxContainer *p_parent, const String &p_name, const String &p_title) {
	OptionButton *choice = memnew(OptionButton);
	choice->set_fit_to_longest_item(false);
	choice->set_clip_text(true);
	cycles_field(p_parent, choice, p_name, p_title);
	return choice;
}

SpinBox *cycles_number(VBoxContainer *p_parent, const String &p_name, const String &p_title, double p_min, double p_max, double p_step, double p_value) {
	SpinBox *field = memnew(SpinBox);
	field->set_min(p_min);
	field->set_max(p_max);
	field->set_step(p_step);
	field->set_value(p_value);
	field->get_line_edit()->set_accessibility_name(p_title);
	cycles_field(p_parent, field, p_name, p_title);
	return field;
}

Button *cycles_action(Control *p_parent, const String &p_name, const String &p_title, const Callable &p_action) {
	Button *button = memnew(Button(p_title));
	button->set_name(p_name);
	button->set_h_size_flags(Control::SIZE_EXPAND_FILL);
	button->connect("pressed", p_action);
	p_parent->add_child(button);
	return button;
}
} // namespace

void CyclesEditorPlugin::_create_dock() {
	dock = memnew(EditorDock);
	dock->set_name("Cycles");
	// Do not restore the previous horizontal control strip into the bottom panel.
	dock->set_layout_key("CyclesInspector");
	dock->set_default_slot(EditorDock::DOCK_SLOT_RIGHT_UL);
	dock->set_icon_name("Cycles");
	dock->set_force_show_icon(true);
	VBoxContainer *layout = memnew(VBoxContainer);
	dock->add_child(layout);
	HBoxContainer *bar = memnew(HBoxContainer);
	bar->add_theme_constant_override("separation", EDSCALE);
	layout->add_child(bar);
	const String titles[] = { TTR("Preview"), TTR("Render"), TTR("Bake") };
	const String names[] = { "PreviewTab", "RenderTab", "BakeTab" };
	Ref<ButtonGroup> group;
	group.instantiate();
	ScrollContainer *scroll = memnew(ScrollContainer);
	scroll->set_v_size_flags(Control::SIZE_EXPAND_FILL);
	scroll->set_horizontal_scroll_mode(ScrollContainer::SCROLL_MODE_DISABLED);
	scroll->set_follow_focus(true);
	layout->add_child(scroll);
	VBoxContainer *settings = memnew(VBoxContainer);
	settings->set_h_size_flags(Control::SIZE_EXPAND_FILL);
	scroll->add_child(settings);
	VBoxContainer *hardware = cycles_section(settings, TTR("Render Device"), SNAME("Cycles"));
	device = cycles_choice(hardware, "Device", TTR("Backend"));
	device->connect("item_selected", callable_mp(this, &CyclesEditorPlugin::_device_selected));
	device_name = memnew(Label);
	device_name->set_name("DeviceName");
	device_name->set_theme_type_variation("SmallHeader");
	device_name->set_text_overrun_behavior(TextServer::OVERRUN_TRIM_ELLIPSIS);
	hardware->add_child(device_name);

	for (int i = 0; i < 3; i++) {
		tabs[i] = cycles_action(bar, names[i], titles[i], callable_mp(this, &CyclesEditorPlugin::_select_page).bind(i));
		tabs[i]->set_toggle_mode(true);
		tabs[i]->set_button_group(group);
		tabs[i]->set_custom_minimum_size(Size2(0, 32) * EDSCALE);
		pages[i] = memnew(VBoxContainer);
		settings->add_child(pages[i]);
	}
	_select_page(0);
	const gcrs::RenderSettings defaults;
	VBoxContainer *sampling = cycles_section(pages[0], TTR("Sampling"), SNAME("Curve"));
	samples = cycles_number(sampling, "Samples", TTR("Max Samples"), 1, gcrs::MAX_SAMPLES, 1, 64);
	threshold = cycles_number(sampling, "NoiseThreshold", TTR("Noise Threshold"), 0, 1, 0.0001, defaults.noise_threshold);
	threshold->set_tooltip_text(TTR("Adaptive sampling stops at this noise level. Set to 0 for fixed sampling."));
	denoise = memnew(CheckButton);
	denoise->set_pressed(defaults.denoise);
	cycles_field(sampling, denoise, "Denoise", TTR("Denoise (OIDN)"));
	VBoxContainer *paths = cycles_section(pages[0], TTR("Light Paths"), SNAME("CurveLinear"));
	bounces = cycles_number(paths, "Bounces", TTR("Max Bounces"), 0, 128, 1, defaults.bounces);
	VBoxContainer *display = cycles_section(pages[0], TTR("Color Management"), SNAME("ColorPicker"));
	exposure = cycles_number(display, "Exposure", TTR("Exposure (EV)"), -20, 20, 0.1, 0);
	exposure->connect("value_changed", callable_mp(this, &CyclesEditorPlugin::_apply_display).unbind(1));
	transform = cycles_choice(display, "ViewTransform", TTR("View Transform"));
	transform->add_item(TTR("Standard sRGB"));
	transform->add_item(TTR("Filmic (ACES fit)"));
	transform->connect("item_selected", callable_mp(this, &CyclesEditorPlugin::_apply_display).unbind(1));

	VBoxContainer *camera = cycles_section(pages[1], TTR("Camera"), SNAME("Camera3D"));
	view = cycles_choice(camera, "View", TTR("View"));
	view->add_item(TTR("Scene Camera"));
	view->add_item(TTR("Editor View"));
	width = cycles_number(camera, "Width", TTR("Width (px)"), 1, gcrs::MAX_DIMENSION, 1, defaults.width);
	height = cycles_number(camera, "Height", TTR("Height (px)"), 1, gcrs::MAX_DIMENSION, 1, defaults.height);
	VBoxContainer *quality = cycles_section(pages[1], TTR("Sampling"), SNAME("Curve"));
	auto shared_number = [quality](SpinBox *p_source, const String &p_name, const String &p_title) {
		SpinBox *field = memnew(SpinBox);
		p_source->share(field);
		field->get_line_edit()->set_accessibility_name(p_title);
		cycles_field(quality, field, p_name, p_title);
		return field;
	};
	offline_samples = shared_number(samples, "OfflineSamples", TTR("Max Samples"));
	shared_number(threshold, "OfflineThreshold", TTR("Noise Threshold"));
	shared_number(bounces, "OfflineBounces", TTR("Max Bounces"));
	render_denoise = memnew(CheckButton);
	render_denoise->set_pressed(denoise->is_pressed());
	denoise->connect("toggled", callable_mp(static_cast<BaseButton *>(render_denoise), &BaseButton::set_pressed_no_signal));
	render_denoise->connect("toggled", callable_mp(static_cast<BaseButton *>(denoise), &BaseButton::set_pressed_no_signal));
	cycles_field(quality, render_denoise, "OfflineDenoise", TTR("Denoise (OIDN)"));
	VBoxContainer *result = cycles_section(pages[1], TTR("Output"), SNAME("Image"));
	output = cycles_choice(result, "Output", TTR("Render Pass"));
	const String passes[] = {
		TTR("Combined"), TTR("Diffuse Direct"), TTR("Diffuse Indirect"), TTR("Glossy Direct"), TTR("Glossy Indirect"),
		TTR("Transmission Direct"), TTR("Transmission Indirect"), TTR("Emission"), TTR("Environment"), TTR("AO"),
		TTR("Depth"), TTR("Normal"), TTR("Position"), TTR("Object ID"), TTR("Material ID"), TTR("Denoising Albedo"), TTR("Denoising Normal"),
	};
	static_assert(sizeof(passes) / sizeof(passes[0]) == uint32_t(gcrs::Output::Count));
	for (const String &pass : passes) {
		output->add_item(pass);
	}
	output->connect("item_selected", callable_mp(this, &CyclesEditorPlugin::_select_pass));
	transparent = memnew(CheckButton);
	transparent->set_pressed(defaults.transparent);
	cycles_field(result, transparent, "Transparent", TTR("Transparent Background"));
	precision = cycles_choice(result, "EXRPrecision", TTR("EXR Precision"));
	precision->add_item(TTR("Half (16-bit)"));
	precision->add_item(TTR("Float (32-bit)"));
	precision->set_tooltip_text(TTR("Save raw linear values. Use Float for depth, IDs and high dynamic range data."));
	render_scene = cycles_action(pages[1], "RenderScene", TTR("Render Scene"), callable_mp(this, &CyclesEditorPlugin::_render).bind(false));
	animation_button = cycles_action(pages[1], "AnimationBake", TTR("Render Animation..."), callable_mp(this, &CyclesEditorPlugin::_show_animation_window));
	HBoxContainer *controls = memnew(HBoxContainer);
	pages[1]->add_child(controls);
	pause = cycles_action(controls, "Pause", TTR("Pause"), callable_mp(this, &CyclesEditorPlugin::_toggle_pause));
	cancel = cycles_action(controls, "Cancel", TTR("Cancel"), callable_mp(this, &CyclesEditorPlugin::_cancel));
	preview = memnew(TextureRect);
	preview->set_name("Preview");
	preview->set_expand_mode(TextureRect::EXPAND_IGNORE_SIZE);
	preview->set_stretch_mode(TextureRect::STRETCH_KEEP_ASPECT_CENTERED);
	preview->set_custom_minimum_size(Size2(0, 128) * EDSCALE);
	preview->hide();
	pages[1]->add_child(preview);
	cycles_action(pages[1], "Offline", TTR("Render Result..."), callable_mp(this, &CyclesEditorPlugin::_show_offline_window));
	save = cycles_action(pages[1], "SaveEXR", TTR("Save EXR..."), callable_mp(this, &CyclesEditorPlugin::_choose_file));
	save->set_disabled(true);
	VBoxContainer *tools = cycles_section(pages[1], TTR("Diagnostics"), SNAME("Debug"));
	Object::cast_to<FoldableContainer>(tools->get_parent())->fold();
	render = cycles_action(tools, "Render", TTR("Calibration"), callable_mp(this, &CyclesEditorPlugin::_render).bind(true));
	render->set_tooltip_text(TTR("Render the Cycles calibration scene, not the edited Godot scene."));

	VBoxContainer *surface = cycles_section(pages[2], TTR("Surface Bake"), SNAME("Bake"));
	surface_button = cycles_action(surface, "SurfaceBake", TTR("Surface Bake..."), callable_mp(this, &CyclesEditorPlugin::_show_surface_window));
	surface_button->set_tooltip_text(TTR("Bake static mesh colors to UV2 or restore their original materials."));
	VBoxContainer *lightmaps = cycles_section(pages[2], TTR("Lightmaps"), SNAME("LightmapGI"));
	lightmap_button = cycles_action(lightmaps, "BakeLightmaps", TTR("Bake Lightmaps"), callable_mp(this, &CyclesEditorPlugin::_bake_lightmap));
	lightmap_button->set_tooltip_text(TTR("Select a LightmapGI with Bake Backend set to Cycles."));
	VBoxContainer *reflection = cycles_section(pages[2], TTR("Reflection Probe"), SNAME("ReflectionProbe"));
	reflection_button = cycles_action(reflection, "BakeReflection", TTR("Bake Reflection"), callable_mp(this, &CyclesEditorPlugin::_bake_reflection));
	reflection_button->set_tooltip_text(TTR("Select one ReflectionProbe with Update Mode set to Once."));

	diagnostics = memnew(VBoxContainer);
	layout->add_child(diagnostics);
	server_path = memnew(LineEdit);
	server_path->set_name("ServerPath");
	server_path->set_accessibility_name(TTR("Cycles Server"));
	server_path->set_placeholder(get_default_server_path());
	server_path->connect("focus_exited", callable_mp(this, &CyclesEditorPlugin::_store_path));
	server_path->connect("text_submitted", callable_mp(this, &CyclesEditorPlugin::_store_path).unbind(1));
	diagnostics->add_child(server_path);
	cycles_action(diagnostics, "Server", TTR("Retry"), callable_mp(this, &CyclesEditorPlugin::_start_server));
	EDITOR_DEF(SERVER_PATH_SETTING, server_path->get_placeholder());
	EditorSettings::get_singleton()->add_property_hint(PropertyInfo(Variant::STRING, SERVER_PATH_SETTING, PROPERTY_HINT_GLOBAL_FILE));
	EditorSettings::get_singleton()->connect("settings_changed", callable_mp(this, &CyclesEditorPlugin::_load_path));
	_load_path();
	progress = memnew(ProgressBar);
	progress->set_name("Progress");
	progress->set_step(0.01);
	layout->add_child(progress);
	status = memnew(Label);
	status->set_name("Status");
	status->set_text_overrun_behavior(TextServer::OVERRUN_TRIM_ELLIPSIS);
	layout->add_child(status);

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

void CyclesEditorPlugin::_select_page(int p_page) {
	for (int i = 0; i < 3; i++) {
		pages[i]->set_visible(p_page == i);
	}
	tabs[p_page]->set_pressed(true);
	if (live) {
		_set_status(last_status);
	}
}

void CyclesEditorPlugin::_on_dock_visibility_changed() {
	if (dock && dock->is_visible_in_tree() && state == CyclesClient::OFFLINE) {
		_start_server();
	}
}

void CyclesEditorPlugin::_device_selected(int p_index) {
	const CyclesClient::Device &entry = client->get_devices()[p_index];
	device_name->set_text(entry.name);
	device_name->show();
	device_name->set_tooltip_text(entry.name);
	const int bake_index = surface_device->get_item_index(entry.id);
	if (bake_index >= 0) {
		surface_device->select(bake_index);
	}
}

void CyclesEditorPlugin::_bake_lightmap() {
	const List<Node *> selected = EditorInterface::get_singleton()->get_selection()->get_full_selected_node_list();
	LightmapGI *lightmap = selected.size() == 1 ? Object::cast_to<LightmapGI>(selected.front()->get()) : nullptr;
	auto *plugin = Object::cast_to<LightmapGIEditorPlugin>(EditorNode::get_editor_data().get_editor_by_name("LightmapGI"));
	if (!lightmap || lightmap->get_bake_backend() != LightmapGI::BAKE_BACKEND_CYCLES || !plugin || !plugin->bake_selected(lightmap)) {
		_set_status(TTR("Select a LightmapGI with Bake Backend set to Cycles."));
	}
}

void CyclesEditorPlugin::_create_offline_window() {
	offline = memnew(Window);
	offline->set_name("OfflineWindow");
	offline->set_title(TTR("Cycles - Offline Render"));
	offline->hide();
	offline->set_transient(true);
	offline->set_min_size(Size2(540, 320) * EDSCALE);
	offline->connect("close_requested", callable_mp(offline, &Window::hide));
	dock->add_child(offline);

	VBoxContainer *viewer = memnew(VBoxContainer);
	offline->add_child(viewer);
	viewer->set_anchors_and_offsets_preset(Control::PRESET_FULL_RECT, Control::PRESET_MODE_MINSIZE, 8 * EDSCALE);
	HBoxContainer *actions = memnew(HBoxContainer);
	viewer->add_child(actions);
	offline_render = cycles_action(actions, "OfflineRender", TTR("Render Scene"), callable_mp(this, &CyclesEditorPlugin::_render).bind(false));
	offline_pause = cycles_action(actions, "OfflinePause", TTR("Pause"), callable_mp(this, &CyclesEditorPlugin::_toggle_pause));
	offline_cancel = cycles_action(actions, "OfflineCancel", TTR("Cancel"), callable_mp(this, &CyclesEditorPlugin::_cancel));
	offline_save = cycles_action(actions, "OfflineSaveEXR", TTR("Save EXR..."), callable_mp(this, &CyclesEditorPlugin::_choose_file));
	offline_save->set_disabled(true);
	ProgressBar *offline_progress = memnew(ProgressBar);
	offline_progress->set_name("OfflineProgress");
	progress->share(offline_progress);
	viewer->add_child(offline_progress);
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
	String summary = p_message;
	if (state == CyclesClient::STARTING) {
		summary = TTR("Starting Cycles");
	} else if (live && state != CyclesClient::FAILED) {
		summary = pages[0]->is_visible() ? TTR("Cycles preview active") : TTR("Turn off Cycles preview before rendering or baking.");
	} else if (p_message == "Ready") {
		summary = TTR("Ready");
	} else if (p_message.begins_with("Render finished")) {
		summary = TTR("Render finished");
	} else if (p_message == "Render canceled") {
		summary = TTR("Render canceled");
	} else if (state == CyclesClient::PAUSED) {
		summary = TTR("Paused");
	} else if (state == CyclesClient::RENDERING) {
		summary = TTR("Rendering");
	}
	for (Label *label : { status, offline_status }) {
		label->set_text(summary);
		label->set_tooltip_text(p_message);
	}
}

void CyclesEditorPlugin::_select_pass(int p_index) {
	render_denoise->set_disabled(p_index != int(gcrs::Output::Combined));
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
		dock->make_visible();
		_select_page(0);
		if (!EditorInterface::get_singleton()->get_edited_scene_root()) {
			live_button->set_pressed_no_signal(false);
			_set_status(TTR("Open a 3D scene before starting Live 3D."));
			return;
		}
		Node3DEditor::get_singleton()->make_visible();
		live = memnew(CyclesLivePreview);
		if (state == CyclesClient::OFFLINE || state == CyclesClient::FAILED) {
			_start_server();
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

void CyclesEditorPlugin::_update_live() {
	if (!EditorInterface::get_singleton()->get_edited_scene_root() || state == CyclesClient::FAILED || state == CyclesClient::OFFLINE || state == CyclesClient::STOPPING) {
		_toggle_live(false);
		return;
	}

	for (unsigned int i = 0; i < Node3DEditor::VIEWPORTS_COUNT; ++i) {
		Node3DEditorViewport *editor = Node3DEditor::get_singleton()->get_editor_viewport(i);
		CyclesLivePreview::View *&view = live->views[i];
		if (!editor->is_visible_in_tree()) {
			if (view) {
				if (i == 0) {
					client->cancel();
				}
				memdelete(view);
				view = nullptr;
			}
			continue;
		}

		if (!view) {
			view = memnew(CyclesLivePreview::View(i));
			if (i != 0) {
				view->worker = memnew(CyclesClient);
				view->worker->start(server_path->get_text());
			}
		}
		if (view->worker) {
			view->worker->poll();
		}
		CyclesClient &session = view->worker ? *view->worker : *client;
		if (session.get_state() == CyclesClient::FAILED ||
				!view->preview.update(editor, session, device->get_selected_id(), samples->get_value(), bounces->get_value(), denoise->is_pressed(), threshold->get_value(), exposure->get_value(), transform->get_selected() == 1)) {
			// Never silently leave one split in native rendering.
			const String message = vformat(TTR("Cycles stopped in all views. View %d: %s"), i + 1, session.get_status());
			_toggle_live(false);
			_set_status(message);
			return;
		}
	}
	_refresh();
}

void CyclesEditorPlugin::_start_server() {
	client->start(server_path->get_text());
	_refresh(true);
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
		diagnostics->set_visible(state == CyclesClient::FAILED);
		progress->set_visible(!live && (can_pause || state == CyclesClient::PAUSING || state == CyclesClient::RESUMING));
		if (inactive) {
			device->clear();
			device_name->set_text(String());
			device_name->hide();
		} else if (ready && device->get_item_count() == 0) {
			for (const CyclesClient::Device &entry : client->get_devices()) {
				device->add_item(CyclesClient::get_device_backend(entry.id), entry.id);
			}
			const int optix = device->get_item_index(gcrs::OPTIX);
			if (optix >= 0) {
				device->select(optix);
			}
			if (device->get_selected() >= 0) {
				_device_selected(device->get_selected());
			}
		}
		live_button->set_disabled(!live && !inactive && !ready && state != CyclesClient::STARTING);
		surface_button->set_disabled(live || (!inactive && !ready));
		reflection_button->set_disabled(surface_button->is_disabled());
		lightmap_button->set_disabled(surface_button->is_disabled());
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
	preview->show();
	const gcrs::Output pass = client->get_frame_settings().output;
	const String description = vformat("%s | %d x %d | %s", output->get_item_text(int(pass)), frame->get_width(), frame->get_height(), device->get_item_text(device->get_selected()));
	frame_info->set_text(description);
	frame_info->set_tooltip_text(description);
	const bool require_float = _requires_float(pass);
	precision->set_item_disabled(0, require_float);
	if (require_float) {
		precision->select(1);
	}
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
