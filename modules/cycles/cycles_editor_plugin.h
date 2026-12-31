#pragma once

#include "cycles_client.h"

#include "editor/plugins/editor_plugin.h"

class Button;
class CheckButton;
struct CyclesLivePreview;
class EditorDock;
class EditorFileDialog;
class Label;
class LineEdit;
class OptionButton;
class ProgressBar;
class SpinBox;
class TextureRect;
class VBoxContainer;
class Window;

class CyclesEditorPlugin : public EditorPlugin {
	GDCLASS(CyclesEditorPlugin, EditorPlugin);

	CyclesClient *client = nullptr;
	CyclesLivePreview *live = nullptr;
	Button *live_button = nullptr;
	CyclesClient::State state = CyclesClient::OFFLINE;
	String last_status;
	float last_progress = 0;
	Ref<Image> frame;
	Ref<Image> export_frame;

	EditorDock *dock = nullptr;
	VBoxContainer *pages[3] = {};
	Button *tabs[3] = {};
	VBoxContainer *diagnostics = nullptr;
	LineEdit *server_path = nullptr;
	Label *device_name = nullptr;
	Button *lightmap_button = nullptr;
	void _bake_lightmap();
	OptionButton *device = nullptr;
	SpinBox *samples = nullptr;
	Button *render = nullptr;
	Button *render_scene = nullptr;
	OptionButton *view = nullptr;
	Button *pause = nullptr;
	Button *cancel = nullptr;
	Button *save = nullptr;
	Label *status = nullptr;
	ProgressBar *progress = nullptr;
	TextureRect *preview = nullptr;
	EditorFileDialog *save_dialog = nullptr;

	Window *surface_window = nullptr;
	Button *surface_button = nullptr;
	Button *reflection_button = nullptr;
	void _bake_reflection();
	OptionButton *surface_mode = nullptr;
	OptionButton *surface_camera = nullptr;
	OptionButton *surface_device = nullptr;
	OptionButton *surface_scope = nullptr;
	SpinBox *surface_resolution = nullptr;
	SpinBox *surface_samples = nullptr;
	SpinBox *surface_bounces = nullptr;
	LineEdit *surface_directory = nullptr;
	Label *surface_status = nullptr;
	void _create_surface_window();
	void _show_surface_window();
	void _bake_surface();
	void _restore_surface();

	struct AnimationJob;
	AnimationJob *animation_job = nullptr;
	Window *animation_window = nullptr;
	Button *animation_button = nullptr;
	OptionButton *animation_player = nullptr;
	OptionButton *animation_clip = nullptr;
	OptionButton *animation_camera = nullptr;
	SpinBox *animation_fps = nullptr;
	SpinBox *animation_start = nullptr;
	SpinBox *animation_end = nullptr;
	SpinBox *animation_samples = nullptr;
	LineEdit *animation_directory = nullptr;
	Button *animation_render = nullptr;
	Button *animation_cancel = nullptr;
	ProgressBar *animation_progress = nullptr;
	Label *animation_status = nullptr;
	void _create_animation_window();
	void _show_animation_window();
	void _select_animation_player();
	void _set_animation_range();
	void _render_animation();
	void _process_animation();
	void _finish_animation(const String &p_message);
	void _close_animation_window();
	void _refresh_animation();

	Window *offline = nullptr;
	SpinBox *width = nullptr;
	SpinBox *height = nullptr;
	SpinBox *offline_samples = nullptr;
	SpinBox *bounces = nullptr;
	SpinBox *threshold = nullptr;
	CheckButton *denoise = nullptr;
	CheckButton *render_denoise = nullptr;
	CheckButton *transparent = nullptr;
	OptionButton *output = nullptr;
	SpinBox *exposure = nullptr;
	OptionButton *transform = nullptr;
	OptionButton *precision = nullptr;
	OptionButton *zoom = nullptr;
	Button *offline_render = nullptr;
	Button *offline_pause = nullptr;
	Button *offline_cancel = nullptr;
	Button *offline_save = nullptr;
	Label *offline_status = nullptr;
	Label *frame_info = nullptr;
	TextureRect *result_preview = nullptr;
	bool export_half = false;

	void _create_toolbar();
	void _update_toolbar_theme();
	void _select_page(int p_page);
	void _on_dock_visibility_changed();
	void _device_selected(int p_index);
	void _create_dock();
	void _create_offline_window();
	void _show_offline_window();
	void _set_status(const String &p_message);
	void _update_zoom();
	void _select_pass(int p_index);
	void _apply_display();
	void _load_path();
	void _store_path();
	void _start_server();
	void _toggle_live(bool p_enabled);
	void _update_live();
	gcrs::RenderSettings _get_render_settings() const;
	static bool _requires_float(gcrs::Output p_output);
	static Ref<Image> _exr_image(const Ref<Image> &p_image, bool p_half);
	void _render(bool p_calibration);
	void _toggle_pause();
	void _cancel();
	void _refresh(bool p_force = false);
	void _update_preview();
	void _choose_file();
	void _save_exr(const String &p_path);
	void _cancel_save();

protected:
	void _notification(int p_what);

public:
	virtual String get_plugin_name() const override { return "Cycles"; }
};
