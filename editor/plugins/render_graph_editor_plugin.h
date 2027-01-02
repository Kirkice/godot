#pragma once

#include "editor/debugger/editor_debugger_plugin.h"
#include "editor/plugins/editor_plugin.h"

class Label;
class LineEdit;
class OptionButton;
class RenderGraphCanvas;
class RenderGraphInspector;

class RenderGraphEditorPlugin : public EditorPlugin {
	GDCLASS(RenderGraphEditorPlugin, EditorPlugin);

	Ref<EditorDebuggerPlugin> debugger;
	EditorDock *dock = nullptr;
	Button *capture = nullptr;
	Button *live = nullptr;
	OptionButton *views = nullptr;
	LineEdit *search = nullptr;
	Label *status = nullptr;
	RenderGraphCanvas *canvas = nullptr;
	RenderGraphInspector *inspector = nullptr;
	Array snapshots;
	int session = -1;
	int64_t serial = 0;
	int64_t target = 0;
	uint64_t deadline = 0;
	String preview;

	void _notification(int p_what);
	void _refresh();
	void _request(const String &p_preview);
	void _receive(int p_session, const Array &p_data);
	void _view_selected(int p_index);
	void _pass_selected(int p_id);
	void _set_pending(bool p_pending);
	void _session_changed(int p_session);
	void _preview(const String &p_name);

public:
	String get_plugin_name() const override { return "RenderGraph"; }
	RenderGraphEditorPlugin();
};
