#include "render_graph_editor_plugin.h"

#include "render_graph_canvas.h"
#include "render_graph_inspector.h"

#include "core/object/callable_mp.h"
#include "core/os/os.h"
#include "editor/debugger/editor_debugger_node.h"
#include "editor/debugger/script_editor_debugger.h"
#include "editor/docks/editor_dock.h"
#include "editor/themes/editor_scale.h"
#include "scene/gui/box_container.h"
#include "scene/gui/button.h"
#include "scene/gui/label.h"
#include "scene/gui/line_edit.h"
#include "scene/gui/option_button.h"
#include "scene/gui/split_container.h"
#include "scene/main/timer.h"

namespace {
class RenderGraphDebugger : public EditorDebuggerPlugin {
public:
	Callable received;
	Callable changed;

	void setup_session(int p_idx) override {
		Ref<EditorDebuggerSession> target = get_session(p_idx);
		target->connect("started", changed.bind(p_idx));
		target->connect("stopped", changed.bind(p_idx));
	}

	bool has_capture(const String &p_capture) const override { return p_capture == "render_graph"; }

	bool capture(const String &p_message, const Array &p_data, int p_session) override {
		if (p_message != "render_graph:frame" || p_data.size() != 5 || p_data[0].get_type() != Variant::INT || p_data[1].get_type() != Variant::ARRAY || p_data[2].get_type() != Variant::STRING || p_data[3].get_type() != Variant::PACKED_BYTE_ARRAY || p_data[4].get_type() != Variant::STRING) {
			return false;
		}
		if (received.is_valid()) {
			received.call(p_session, p_data);
		}
		return true;
	}
};
} // namespace

void RenderGraphEditorPlugin::_notification(int p_what) {
	if (p_what == NOTIFICATION_ENTER_TREE) {
		add_debugger_plugin(debugger);
	} else if (p_what == NOTIFICATION_EXIT_TREE) {
		remove_debugger_plugin(debugger);
	}
}

void RenderGraphEditorPlugin::_set_pending(bool p_pending) {
	deadline = p_pending ? OS::get_singleton()->get_ticks_msec() + 6000 : 0;
	capture->set_disabled(p_pending);
	views->set_disabled(p_pending && !preview.is_empty());
}

void RenderGraphEditorPlugin::_session_changed(int p_session) {
	if (p_session == session) {
		session = -1;
		_set_pending(false);
		status->set_text(TTR("Session ended. Run the game to capture a new frame."));
		if (!preview.is_empty()) {
			inspector->show_preview(preview, {}, status->get_text());
			preview.clear();
		}
	}
}

void RenderGraphEditorPlugin::_refresh() {
	if (deadline && OS::get_singleton()->get_ticks_msec() >= deadline) {
		_set_pending(false);
		live->set_pressed(false);
		status->set_text(TTR("Capture timed out. Resume the game and check that it supports Render Graph capture."));
		if (!preview.is_empty()) {
			inspector->show_preview(preview, {}, status->get_text());
		}
	} else if (!deadline && dock->is_visible_in_tree() && live->is_pressed()) {
		_request(String());
	}
}

void RenderGraphEditorPlugin::_preview(const String &p_name) {
	// A readback belongs to a fresh frame; freeze it rather than showing it alongside a later graph.
	live->set_pressed(false);
	_request(p_name);
}

void RenderGraphEditorPlugin::_request(const String &p_preview) {
	EditorDebuggerNode *node = EditorDebuggerNode::get_singleton();
	ScriptEditorDebugger *current = node->get_current_debugger();
	if (!current || !current->is_session_active() || current->is_breaked()) {
		status->set_text(TTR("Run or resume a game with the debugger connected to capture its Render Graph."));
		if (!p_preview.is_empty()) {
			inspector->show_preview(p_preview, {}, status->get_text());
		}
		return;
	}
	const int active = node->get_debugger_id(current);
	if (!p_preview.is_empty() && active != session) {
		status->set_text(TTR("Capture a frame from the active session before requesting a texture."));
		inspector->show_preview(p_preview, {}, status->get_text());
		return;
	}
	if (session != active) {
		target = 0;
		session = active;
	}
	preview = p_preview;
	_set_pending(true);
	if (!live->is_pressed() || snapshots.is_empty()) {
		status->set_text(preview.is_empty() ? TTR("Capturing the next rendered frame...") : TTR("Reading texture from the next frame..."));
	}
	debugger->get_session(session)->send_message("servers:render_graph", { ++serial, target, preview });
}

void RenderGraphEditorPlugin::_receive(int p_session, const Array &p_data) {
	if (!deadline || session != p_session || serial != int64_t(p_data[0])) {
		return;
	}
	_set_pending(false);
	const Array incoming = p_data[1];
	if (incoming.is_empty()) {
		status->set_text(TTR("No Render Graph executed. Enable Deferred and check the view's Forward+ fallback conditions."));
		canvas->hide();
		inspector->hide();
		views->clear();
		snapshots.clear();
		return;
	}
	int selected = incoming.size() - 1;
	bool rebuild = snapshots.size() != incoming.size();
	for (int i = 0; i < incoming.size(); ++i) {
		const Dictionary view = incoming[i];
		if (!view.has("viewport") || !view.has("passes") || !view.has("slots")) {
			status->set_text(TTR("Invalid Render Graph capture."));
			return;
		}
		if (int64_t(view["viewport"]) == target) {
			selected = i;
		}
		if (!rebuild) {
			const Dictionary old = snapshots[i];
			rebuild = old["viewport"] != view["viewport"] || old["width"] != view["width"] || old["height"] != view["height"];
		}
	}
	snapshots = incoming;
	if (rebuild) {
		views->clear();
		for (int i = 0; i < snapshots.size(); ++i) {
			const Dictionary view = snapshots[i];
			views->add_item(vformat(TTR("View %d: %dx%d"), i + 1, view["width"], view["height"]));
			views->set_item_tooltip(i, vformat(TTR("Render target RID: %d"), view["viewport"]));
		}
	}
	views->select(selected);
	const int64_t requested = target;
	_view_selected(selected);
	if (!preview.is_empty()) {
		if (target == requested) {
			inspector->show_preview(preview, p_data[3], p_data[4]);
		} else {
			status->set_text(TTR("The requested view no longer rendered this frame."));
		}
		preview.clear();
	}
}

void RenderGraphEditorPlugin::_view_selected(int p_index) {
	ERR_FAIL_INDEX(p_index, snapshots.size());
	const Dictionary view = snapshots[p_index];
	target = view["viewport"];
	canvas->show();
	inspector->show();
	canvas->set_snapshot(view);
	_pass_selected(canvas->selected_pass());
	const Array passes = view["passes"];
	status->set_text(vformat(TTR("Frame %d    |    %d/%d passes active    |    %s transient (estimated)"), view["frame"], view["live"], passes.size(), String::humanize_size(view["bytes"])));
}

void RenderGraphEditorPlugin::_pass_selected(int p_id) {
	const int index = views->get_selected();
	if (index >= 0 && index < snapshots.size()) {
		inspector->set_snapshot(snapshots[index], p_id);
	}
}

RenderGraphEditorPlugin::RenderGraphEditorPlugin() {
	dock = memnew(EditorDock);
	dock->set_name("Render Graph");
	dock->set_icon_name("GraphEdit");
	dock->set_default_slot(EditorDock::DOCK_SLOT_BOTTOM);
	dock->set_available_layouts(EditorDock::DOCK_LAYOUT_HORIZONTAL | EditorDock::DOCK_LAYOUT_FLOATING);
	dock->set_custom_minimum_size(Size2(0, 330) * EDSCALE);
	VBoxContainer *column = memnew(VBoxContainer);
	dock->add_child(column);
	HBoxContainer *toolbar = memnew(HBoxContainer);
	column->add_child(toolbar);
	capture = memnew(Button(TTR("Capture Frame")));
	toolbar->add_child(capture);
	capture->connect("pressed", callable_mp(this, &RenderGraphEditorPlugin::_request).bind(String()));
	live = memnew(Button(TTR("Live")));
	live->set_toggle_mode(true);
	live->set_tooltip_text(TTR("Capture up to twice a second while this dock is visible. Texture previews pause live capture."));
	toolbar->add_child(live);
	views = memnew(OptionButton);
	toolbar->add_child(views);
	views->set_custom_minimum_size(Size2(155, 0) * EDSCALE);
	views->connect("item_selected", callable_mp(this, &RenderGraphEditorPlugin::_view_selected));
	search = memnew(LineEdit);
	search->set_h_size_flags(Control::SIZE_EXPAND_FILL);
	search->set_placeholder(TTR("Find pass or resource"));
	search->set_clear_button_enabled(true);
	toolbar->add_child(search);
	Button *layout = memnew(Button(TTR("Auto Layout")));
	toolbar->add_child(layout);
	status = memnew(Label(TTR("Run a game with Deferred enabled, then capture a frame to inspect its passes.")));
	status->set_clip_text(true);
	column->add_child(status);
	HSplitContainer *split = memnew(HSplitContainer);
	split->set_v_size_flags(Control::SIZE_EXPAND_FILL);
	column->add_child(split);
	canvas = memnew(RenderGraphCanvas);
	canvas->set_h_size_flags(Control::SIZE_EXPAND_FILL);
	canvas->pass_selected = callable_mp(this, &RenderGraphEditorPlugin::_pass_selected);
	split->add_child(canvas);
	layout->connect("pressed", callable_mp(canvas, &RenderGraphCanvas::layout_passes));
	search->connect("text_changed", callable_mp(canvas, &RenderGraphCanvas::search));
	inspector = memnew(RenderGraphInspector);
	inspector->set_custom_minimum_size(Size2(400, 0) * EDSCALE);
	inspector->preview_requested = callable_mp(this, &RenderGraphEditorPlugin::_preview);
	split->add_child(inspector);
	inspector->hide();
	Timer *timer = memnew(Timer);
	timer->set_wait_time(0.5);
	timer->set_autostart(true);
	timer->connect("timeout", callable_mp(this, &RenderGraphEditorPlugin::_refresh));
	dock->add_child(timer);
	Ref<RenderGraphDebugger> bridge;
	bridge.instantiate();
	bridge->received = callable_mp(this, &RenderGraphEditorPlugin::_receive);
	bridge->changed = callable_mp(this, &RenderGraphEditorPlugin::_session_changed);
	debugger = bridge;
	add_dock(dock);
}
