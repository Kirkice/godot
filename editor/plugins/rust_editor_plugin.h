/**************************************************************************/
/*  rust_editor_plugin.h                                                  */
/**************************************************************************/
/*                         This file is part of:                          */
/*                             GODOT ENGINE                               */
/*                        https://godotengine.org                         */
/**************************************************************************/
/* Copyright (c) 2014-present Godot Engine contributors (see AUTHORS.md). */
/* Copyright (c) 2007-2014 Juan Linietsky, Ariel Manzur.                  */
/*                                                                        */
/* Permission is hereby granted, free of charge, to any person obtaining  */
/* a copy of this software and associated documentation files (the        */
/* "Software"), to deal in the Software without restriction, including    */
/* without limitation the rights to use, copy, modify, merge, publish,    */
/* distribute, sublicense, and/or sell copies of the Software, and to     */
/* permit persons to do so, subject to the following conditions:          */
/*                                                                        */
/* The above copyright notice and this permission notice shall be         */
/* included in all copies or substantial portions of the Software.        */
/*                                                                        */
/* THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND,        */
/* EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF     */
/* MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. */
/* IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY   */
/* CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT,   */
/* TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE      */
/* SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.                 */
/**************************************************************************/

#pragma once

#include "editor/plugins/editor_plugin.h"

class AcceptDialog;
class CheckBox;
class ConfirmationDialog;
class Label;
class LineEdit;
class MenuButton;
class OptionButton;
class RustBuildDock;
class TextEdit;
class Timer;

class RustEditorPlugin : public EditorPlugin {
	GDCLASS(RustEditorPlugin, EditorPlugin);

	static RustEditorPlugin *singleton;
	PopupMenu *menu = nullptr;
	MenuButton *build_menu = nullptr;
	RustBuildDock *build_dock = nullptr;
	Timer *reload_timer = nullptr;
	bool reload_pending = false;
	bool auto_build = false;
	bool last_result_in_dock = false;
	AcceptDialog *approval = nullptr;
	AcceptDialog *report = nullptr;
	TextEdit *report_text = nullptr;
	LineEdit *node_name = nullptr;
	ConfirmationDialog *script_dialog = nullptr;
	LineEdit *script_name = nullptr;
	LineEdit *script_base = nullptr;
	OptionButton *script_choice = nullptr;
	Label *script_hint = nullptr;
	CheckBox *countdown_template = nullptr;
	Label *autoload_label = nullptr;
	LineEdit *autoload_name = nullptr;
	bool creating_autoload = false;
	bool requested_countdown = false;
	ObjectID script_target;
	ObjectID script_scene;
	String requested_base;
	bool trusted = false;
	Button *trust_button = nullptr;
	String client_token;
	String request_token;
	uint64_t client_deadline = 0;
	bool synchronous = false;
	String build_error;
	String tool_code;
	String tool_path;
	ObjectID tool_scene;
	String api_hash;
	String action;
	String class_name;
	Callable completion;
	Dictionary process;
	Vector<int64_t> reaping;
	PackedByteArray output;
	PackedByteArray errors;
	uint64_t started = 0;

	String _prepare_api();
	String _run_build(const String &p_action);
	void _menu_selected(int p_id);
	void _submit_node();
	void _select_script(int p_index);
	void _submit_script();
	void _script_created(const Dictionary &p_result, const String &p_error, ObjectID p_target, ObjectID p_scene, const String &p_autoload);
	void _build_script(ObjectID p_target, ObjectID p_scene, const String &p_class, const String &p_autoload);
	void _script_built(const Dictionary &p_result, const String &p_error, ObjectID p_target, ObjectID p_scene, const String &p_class, const String &p_autoload);
	void _popup_dialog(AcceptDialog *p_dialog, const Size2i &p_size);
	void _update_build_menu_icon();
	void _refresh_menu(PopupMenu *p_menu);
	void _dock_action(const String &p_action);
	void _toggle_reload(bool p_enabled);
	void _reload_saved();
	void _cancel_pending_reload();
	void _show_result(const Dictionary &p_result, const String &p_error);
	void _approve(bool p_allow, bool p_session);
	void _start();
	void _poll();
	void _finish(Dictionary p_result, const String &p_error);
	void _reset();

protected:
	void _notification(int p_what);

public:
	static RustEditorPlugin *get_singleton() { return singleton; }
	static void open_script_dialog(Node *p_target = nullptr, const String &p_base = "Node3D", bool p_autoload = false);
	String request(const Dictionary &p_args, const Callable &p_done, const String &p_client_token = String());
	void cancel(const Callable &p_done);
	void source_saved(const String &p_path);
	void run_editor_file(const String &p_path, const String &p_code);
	String compile_reviewed_tool(const String &p_code, const Callable &p_done);
	bool is_client_trusted(const String &p_token) const;
	String build_for_export(bool p_debug);
	bool build() override;
};
