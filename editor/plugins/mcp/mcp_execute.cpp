/**************************************************************************/
/*  mcp_execute.cpp                                                       */
/**************************************************************************/
/*                         This file is part of:                          */
/*                             GODOT ENGINE                               */
/*                        https://godotengine.org                         */
/**************************************************************************/
/* Copyright (c) 2014-present Godot Engine contributors (see AUTHORS.md). */
/* Copyright (c) 2007-2014 Juan Linietz, Ariel Manzur.                    */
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

#include "mcp_service.h"

#include "core/config/project_settings.h"
#include "core/crypto/crypto_core.h"
#include "core/io/json.h"
#include "core/object/callable_mp.h"
#include "core/os/thread.h"
#include "core/os/time.h"
#include "core/string/print_string.h"
#include "editor/editor_interface.h"
#include "editor/editor_node.h"
#include "editor/gui/editor_title_bar.h"
#include "editor/plugins/rust_editor_plugin.h"
#include "editor/plugins/rust_project.h"
#include "editor/themes/editor_scale.h"
#include "scene/gui/box_container.h"
#include "scene/gui/button.h"
#include "scene/gui/dialogs.h"
#include "scene/gui/label.h"
#include "scene/gui/text_edit.h"

namespace {
// Capture only the synchronous call, not unrelated editor output while Cargo is running.
struct ScriptOutput {
	String output;
	String error;
	PrintHandlerList prints;
	ErrorHandlerList errors;

	static void on_print(void *p_data, const String &p_message, bool p_error, bool p_rich) {
		if (!Thread::is_main_thread()) {
			return;
		}
		String &log = static_cast<ScriptOutput *>(p_data)->output;
		if (log.length() < 65536) {
			log += p_message.left(65536 - log.length()) + "\n";
		}
	}

	static void on_error(void *p_data, const char *p_function, const char *p_file, int p_line, const char *p_error, const char *p_message, bool p_notify, ErrorHandlerType p_type) {
		if (!Thread::is_main_thread() || p_type == ERR_HANDLER_WARNING) {
			return;
		}
		String &message = static_cast<ScriptOutput *>(p_data)->error;
		if (message.is_empty()) {
			message = String::utf8(p_message && *p_message ? p_message : p_error);
		}
	}

	ScriptOutput() {
		prints.userdata = this;
		prints.printfunc = on_print;
		errors.userdata = this;
		errors.errfunc = on_error;
		add_print_handler(&prints);
		add_error_handler(&errors);
	}

	~ScriptOutput() {
		remove_error_handler(&errors);
		remove_print_handler(&prints);
	}
};

Dictionary run_code(const String &p_artifact, String &r_error) {
	ScriptOutput log;
	const Variant value = RustProject::run_editor_tool(p_artifact, r_error);
	if (r_error.is_empty()) {
		r_error = log.error;
	}
	Dictionary result;
	result["output"] = log.output;
	result["value"] = value.get_type() == Variant::OBJECT ? Variant(value.stringify()) : value;
	return result;
}
} // namespace

void MCPService::_review_request(const Dictionary &p_request) {
	const Dictionary params = p_request["params"];
	const Dictionary arguments = params.get("arguments", Dictionary());
	const String name = params["name"];
	const bool script = name == "godot.execute";
	pending_review = p_request;
	Node *root = EditorInterface::get_singleton()->get_edited_scene_root();
	reviewed_scene = root ? root->get_instance_id() : ObjectID();
	AcceptDialog *dialog = memnew(AcceptDialog);
	_begin_operation(dialog, p_request["id"], 60000);
	dialog->set_title("MCP: " + name);
	dialog->set_ok_button_text(TTR("Reject"));
	const Callable resolve = callable_mp(this, &MCPService::_resolve_review);
	dialog->connect(SNAME("confirmed"), resolve.bind(false, false));
	dialog->connect(SNAME("canceled"), resolve.bind(false, false));
	dialog->add_button(TTR("Run Once"), true)->connect(SNAME("pressed"), resolve.bind(true, false));
	if (script) {
		dialog->add_button(TTR("Trust Client for 15 Minutes"), true)->connect(SNAME("pressed"), resolve.bind(true, true));
	}
	VBoxContainer *box = memnew(VBoxContainer);
	dialog->add_child(box);
	Label *warning = memnew(Label);
	warning->set_autowrap_mode(TextServer::AUTOWRAP_WORD_SMART);
	warning->set_text(ProjectSettings::get_singleton()->globalize_path("res://") + "\n" +
			(script ? TTR("Cargo compiles this Rust code in the project and can execute build scripts. Native code is unsandboxed. Trust allows more code, game control and undo/redo for 15 minutes. Revoke in the title bar.") : TTR("Review the requested operation. Changes may not be undoable.")));
	box->add_child(warning);
	TextEdit *preview = memnew(TextEdit);
	preview->set_editable(false);
	preview->set_draw_control_chars(true);
	preview->set_line_wrapping_mode(TextEdit::LINE_WRAPPING_BOUNDARY);
	preview->set_text(script ? String(arguments["code"]) : JSON::stringify(arguments, "  "));
	preview->set_v_size_flags(Control::SIZE_EXPAND_FILL);
	box->add_child(preview);
	dialog->popup_centered_clamped(Size2i(720, 460) * EDSCALE);
}

void MCPService::_revoke_session() {
	if (session_token.is_empty()) {
		return;
	}
	session_token.clear();
	session_deadline = 0;
	if (Button *button = ObjectDB::get_instance<Button>(revoke_button)) {
		button->queue_free();
	}
	revoke_button = ObjectID();
	_append_audit("godot.execute", "revoked", "Client authorization ended.");
}

void MCPService::_execute(const Variant &p_id, const String &p_code, bool p_grant, bool p_trusted) {
	Node *root = EditorInterface::get_singleton()->get_edited_scene_root();
	reviewed_scene = root ? root->get_instance_id() : ObjectID();
	_append_audit("godot.execute", p_grant || p_trusted ? "session" : "once", p_code.sha256_text());
	const Callable done = callable_mp(this, &MCPService::_tool_compiled).bind(connection_generation, p_grant, p_trusted);
	_begin_operation(nullptr, p_id, 540000);
	pending_rust_done = done;
	RustEditorPlugin *rust = RustEditorPlugin::get_singleton();
	const String error = rust ? rust->compile_reviewed_tool(p_code, done) : String("Rust editor integration is unavailable.");
	if (!error.is_empty()) {
		_finish_operation({}, error);
	}
}

void MCPService::_resolve_review(bool p_approved, bool p_trust) {
	if (pending_review.is_empty() || client.is_null()) {
		return;
	}
	client->poll();
	Node *root = EditorInterface::get_singleton()->get_edited_scene_root();
	if (client->get_status() != StreamPeerTCP::STATUS_CONNECTED || Time::get_singleton()->get_ticks_msec() >= pending_deadline ||
			reviewed_scene != (root ? root->get_instance_id() : ObjectID())) {
		_finish_operation({}, "Request expired, disconnected or the edited scene changed.");
		return;
	}
	Dictionary request = pending_review;
	Dictionary params = request["params"];
	const String name = params["name"];
	if (!p_approved) {
		_append_audit(name, "rejected", "Rejected in the editor.");
		_finish_operation({}, "Request rejected in the editor.");
		return;
	}
	Object::cast_to<AcceptDialog>(pending_operation)->hide();
	_cancel_operation();
	if (name != "godot.execute") {
		_append_audit(name, "approved", "Approved once in the editor.");
		params["_internal_compat"] = true;
		const Dictionary response = _handle_rpc(request);
		if (!response.is_empty()) {
			_respond(response, "tools/call");
		}
		return;
	}

	const Dictionary args = params["arguments"];
	_execute(request["id"], args["code"], p_trust);
}

void MCPService::_tool_compiled(const Dictionary &p_result, const String &p_error, uint64_t p_connection, bool p_grant, bool p_trusted) {
	if (p_connection != connection_generation || pending_rust_done.is_null()) {
		return;
	}
	pending_rust_done = Callable();
	if (!p_error.is_empty()) {
		_finish_operation(p_result, p_error);
		return;
	}
	client->poll();
	Node *root = EditorInterface::get_singleton()->get_edited_scene_root();
	const uint64_t now = Time::get_singleton()->get_ticks_msec();
	if (client->get_status() != StreamPeerTCP::STATUS_CONNECTED || now >= pending_deadline ||
			(p_trusted && (session_token.is_empty() || now >= session_deadline)) ||
			reviewed_scene != (root ? root->get_instance_id() : ObjectID())) {
		_finish_operation({}, "Rust execution cancelled: approval expired, client disconnected or scene changed.");
		return;
	}
	String error;
	Dictionary result = run_code(p_result["artifact"], error);
	if (!error.is_empty()) {
		_finish_operation(result, error);
		return;
	}
	result["authorization"] = p_grant || p_trusted ? "session" : "once";
	Dictionary response = _tool_response(pending_request_id, result);
	_cancel_operation();
	// Issue a bearer capability only after local consent and a successful first run.
	if (p_grant) {
		uint8_t secret[32];
		if (CryptoCore::generate_random(secret, sizeof(secret)) == OK) {
			_revoke_session();
			session_token = String::hex_encode_buffer(secret, sizeof(secret));
			session_deadline = Time::get_singleton()->get_ticks_msec() + 900000;
			Dictionary metadata;
			metadata["godotSession"] = session_token;
			response["_meta"] = metadata;
			Button *button = memnew(Button);
			button->set_text(TTR("Revoke MCP Trust"));
			button->connect(SNAME("pressed"), callable_mp(this, &MCPService::_revoke_session));
			EditorNode::get_title_bar()->add_child(button);
			revoke_button = button->get_instance_id();
		} else {
			Dictionary data = response["result"];
			data["authorization"] = "once";
		}
	}
	_respond(response, "tools/call");
}
