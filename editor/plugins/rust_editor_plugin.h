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
class LineEdit;
class TextEdit;

class RustEditorPlugin : public EditorPlugin {
	GDCLASS(RustEditorPlugin, EditorPlugin);

	static RustEditorPlugin *singleton;
	PopupMenu *menu = nullptr;
	AcceptDialog *approval = nullptr;
	AcceptDialog *report = nullptr;
	TextEdit *report_text = nullptr;
	LineEdit *node_name = nullptr;
	bool trusted = false;
	Button *trust_button = nullptr;
	String client_token;
	String request_token;
	uint64_t client_deadline = 0;
	bool before_play = false;
	bool build_ok = false;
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
	void _menu_selected(int p_id);
	void _submit_node();
	void _refresh_menu();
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
	String request(const Dictionary &p_args, const Callable &p_done, const String &p_client_token = String());
	void cancel(const Callable &p_done);
	bool build() override;
};
