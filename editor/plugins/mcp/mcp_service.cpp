/**************************************************************************/
/*  mcp_service.cpp                                                       */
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

#include "mcp_api.h"
#include "mcp_build.h"
#include "mcp_debug.h"
#include "mcp_look.h"
#include "mcp_runtime.h"
#include "mcp_scene.h"
#include "tools.gen.h"
#include "servers/display/display_server.h"

#include "core/crypto/crypto_core.h"
#include "core/io/json.h"
#include "core/object/callable_mp.h"
#include "core/object/class_db.h"
#include "core/io/resource_saver.h"
#include "core/io/resource_loader.h"
#include "core/io/dir_access.h"
#include "core/io/file_access.h"
#include "core/object/script_language.h"
#include "core/config/project_settings.h"
#include "core/os/os.h"
#include "core/os/time.h"
#include "core/string/print_string.h"
#include "editor/file_system/editor_file_system.h"
#include "editor/editor_data.h"
#include "editor/editor_interface.h"
#include "editor/run/editor_run.h"
#include "editor/run/editor_run_bar.h"
#include "editor/debugger/editor_debugger_node.h"
#include "editor/debugger/script_editor_debugger.h"
#include "editor/editor_node.h"
#include "editor/editor_undo_redo_manager.h"
#include "editor/plugins/rust_editor_plugin.h"
#include "editor/plugins/rust_project.h"
#include "scene/main/viewport.h"
#include "scene/resources/texture.h"
#include "scene/resources/packed_scene.h"
#include "scene/resources/curve.h"
#include "scene/resources/gradient.h"
#include "scene/3d/camera_3d.h"

void MCPService::_on_camera_screenshot(int64_t p_width, int64_t p_height, const String &p_embedded_path, const Rect2i &p_rect, const String &p_output_path) {
	if (p_embedded_path.is_empty()) return;
	Ref<Image> image = Image::load_from_file(p_embedded_path);
	DirAccess::remove_absolute(p_embedded_path);
	if (image.is_null() || image->is_empty()) return;
	image->convert(Image::FORMAT_RGBA8);
	if (image->save_png(p_output_path) == OK) _append_audit("godot.run.capture_camera_view", "captured", p_output_path);
}

namespace {
constexpr int MAX_REQUEST_SIZE = 1024 * 1024;

String editor_registration_path() {
	OS *os = OS::get_singleton();
	return os->get_cache_path().path_join("godot-mcp").path_join(itos(os->get_process_id()) + ".url");
}

String jsonrpc_version() {
	return "2.0";
}

String validate_rust_arguments(const Dictionary &p_args) {
	const Variant action_value = p_args.get("action", Variant());
	if (action_value.get_type() != Variant::STRING) {
		return "Expected a Rust action string.";
	}
	const String action = action_value;
	if (action != "status" && action != "inspect" && action != "create" && action != "add_node" &&
			action != "check" && action != "build" && action != "clippy" && action != "test" && action != "reload" && action != "toolchain") {
		return "Unknown Rust action.";
	}
	const bool has_class = p_args.has("class_name");
	if (p_args.size() != (has_class ? 2 : 1)) {
		return "Only action and class_name are accepted.";
	}
	if (action == "add_node" && !has_class) {
		return "add_node requires class_name.";
	}
	if (has_class) {
		if (action != "create" && action != "add_node" && action != "inspect") {
			return "class_name is only valid for create, add_node or inspect.";
		}
		const Variant class_name = p_args["class_name"];
		if (class_name.get_type() != Variant::STRING || !RustProject::is_valid_class_name(class_name)) {
			return "Expected a Rust class name starting with an uppercase ASCII letter.";
		}
	}
	return String();
}
} // namespace

void MCPService::_bind_methods() {
}

bool MCPService::_is_project_path(const String &p_path) const {
	return p_path.begins_with("res://") && !p_path.contains("..") && !p_path.contains("\\") && p_path == p_path.simplify_path();
}

Dictionary MCPService::_tool_response(const Variant &p_id, const Dictionary &p_result) const {
	Dictionary response;
	response["jsonrpc"] = jsonrpc_version();
	response["id"] = p_id;
	response["result"] = p_result;
	return response;
}

String MCPService::_path_key(const String &p_path) const {
	return case_sensitive_paths ? p_path : p_path.to_lower();
}

String MCPService::_project_file_path(const String &p_path) const {
	if (case_sensitive_paths || p_path.is_empty()) {
		return p_path;
	}
	// Preserve the editor's spelling. A tab can exist before the filesystem scan finishes.
	if (p_path.get_extension().nocasecmp_to("tscn") == 0 || p_path.get_extension().nocasecmp_to("scn") == 0) {
		const EditorData &data = EditorNode::get_editor_data();
		for (int i = 0; i < data.get_edited_scene_count(); i++) {
			const String path = data.get_scene_path(i);
			if (path.nocasecmp_to(p_path) == 0) {
				return path;
			}
		}
	}
	int index;
	EditorFileSystemDirectory *dir = EditorFileSystem::get_singleton()->find_file(p_path, &index);
	return dir ? dir->get_file_path(index) : p_path;
}

String MCPService::_scene_write_error(const String &p_scene_path) const {
	EditorData &data = EditorNode::get_editor_data();
	const int tab = data.get_edited_scene_from_path(p_scene_path);
	if (tab < 0) {
		return String();
	}
	if (EditorNode::get_singleton()->is_changing_scene()) {
		return "Wait for the editor to finish changing scenes.";
	}
	if (tab == data.get_edited_scene()) {
		// Flush pending inspector edits before checking the tab's history, not at reload.
		data.apply_changes_in_editors();
	}
	if (EditorNode::get_singleton()->is_scene_unsaved(tab)) {
		return "Save or discard unsaved changes before modifying " + p_scene_path;
	}
	return String();
}

void MCPService::_refresh_files(const Vector<String> &p_paths) {
	if (p_paths.is_empty()) {
		return;
	}
	EditorFileSystem::get_singleton()->update_files(p_paths);
	for (const String &path : p_paths) {
		if (path.get_extension() == "tscn" && EditorNode::get_editor_data().get_edited_scene_from_path(path) >= 0 && FileAccess::exists(path)) {
			EditorInterface::get_singleton()->reload_scene_from_path(path);
		}
	}
}

bool MCPService::TransactionFile::snapshot(const String &p_path) {
	path = p_path;
	existed = FileAccess::exists(path);
	if (existed) {
		Ref<FileAccess> source = FileAccess::open(path, FileAccess::READ);
		if (source.is_null()) {
			return false;
		}
		const uint64_t length = source->get_length();
		backup_data = source->get_buffer(length);
		if (uint64_t(backup_data.size()) != length) {
			return false;
		}
	}
	if (path == "res://project.godot") {
		main_scene = ProjectSettings::get_singleton()->get_setting("application/run/main_scene", "");
	}
	return true;
}

bool MCPService::TransactionFile::matches_write() const {
	return (path != "res://project.godot" || ProjectSettings::get_singleton()->get_setting("application/run/main_scene", "") == written_main_scene) &&
			FileAccess::get_sha256(path) == written_hash;
}

bool MCPService::TransactionFile::restore() const {
	if (!existed) {
		return !FileAccess::exists(path) || DirAccess::remove_absolute(ProjectSettings::get_singleton()->globalize_path(path)) == OK;
	}
	uint8_t digest[32];
	CryptoCore::sha256(backup_data.ptr(), backup_data.size(), digest);
	const String original = String::hex_encode_buffer(digest, sizeof(digest));
	// A failed open may have left a read-only file entirely untouched.
	if (FileAccess::get_sha256(path) != original) {
		Ref<FileAccess> output = FileAccess::open(path, FileAccess::WRITE);
		if (output.is_null() || !output->store_buffer(backup_data)) {
			return false;
		}
		output->close();
		if (FileAccess::get_sha256(path) != original) {
			return false;
		}
	}
	if (path == "res://project.godot") {
		ProjectSettings::get_singleton()->set_setting("application/run/main_scene", main_scene);
	}
	return true;
}

Dictionary MCPService::_write_files(const Variant &p_id, const Vector<FileWrite> &p_writes) {
	// A failed request restores its own starting point, not the transaction's
	// first snapshot (which may predate several successful requests).
	Vector<TransactionFile> before;
	before.resize(p_writes.size());
	for (int i = 0; i < p_writes.size(); i++) {
		const String &path = p_writes[i].path;
		const TransactionFile *tracked = transaction_files.getptr(_path_key(path));
		if (tracked && !tracked->matches_write()) {
			return _make_error(p_id, -32040, "File changed outside this transaction: " + path);
		}
		if (!before.write[i].snapshot(path)) {
			return _make_error(p_id, -32012, "Could not back up " + path);
		}
	}

	for (int i = 0; i < p_writes.size(); i++) {
		const FileWrite &write = p_writes[i];
		TransactionFile &file = before.write[i];
		bool saved;
		if (write.resource.is_valid()) {
			// Keep the real save path for UIDs, but defer ResourceSaver's res://
			// filesystem callback until the entire batch has succeeded.
			saved = ResourceSaver::save(write.resource, ProjectSettings::get_singleton()->globalize_path(file.path)) == OK;
		} else if (file.path == "res://project.godot") {
			ProjectSettings *settings = ProjectSettings::get_singleton();
			file.written_main_scene = write.text;
			settings->set_setting("application/run/main_scene", write.text);
			saved = settings->save() == OK;
			if (!saved) {
				settings->set_setting("application/run/main_scene", file.main_scene);
			}
		} else {
			Ref<FileAccess> output = FileAccess::open(file.path, FileAccess::WRITE);
			saved = output.is_valid() && output->store_string(write.text);
			if (output.is_valid()) {
				output->close();
			}
		}
		if (saved && !transaction_id.is_empty()) {
			file.written_hash = FileAccess::get_sha256(file.path);
			saved = !file.written_hash.is_empty();
		}
		if (!saved) {
			String failed;
			for (int j = i; j >= 0; j--) {
				if (!before[j].restore()) {
					failed += " " + before[j].path;
				}
			}
			if (!failed.is_empty()) {
				return _make_error(p_id, -32012, "Write failed; could not restore:" + failed);
			}
			return _make_error(p_id, file.path.get_extension() == "rs" ? -32042 : -32030, "Could not save " + file.path);
		}
	}

	Vector<String> paths;
	for (const TransactionFile &file : before) {
		if (!transaction_id.is_empty()) {
			const String key = _path_key(file.path);
			TransactionFile *tracked = transaction_files.getptr(key);
			if (tracked) {
				tracked->written_hash = file.written_hash;
				tracked->written_main_scene = file.written_main_scene;
			} else {
				transaction_files.insert(key, file);
			}
		}
		if (file.path != "res://project.godot") {
			paths.push_back(file.path);
		}
	}
	_refresh_files(paths);
	return {};
}

void MCPService::_append_audit(const String &p_method, const String &p_outcome, const String &p_detail) {
	AuditEntry entry;
	entry.timestamp = Time::get_singleton()->get_time_string_from_system();
	entry.method = p_method;
	entry.outcome = p_outcome;
	entry.detail = p_detail;
	audit_entries.push_back(entry);
	if (audit_entries.size() > 100) {
		audit_entries.remove_at(0);
	}
}

void MCPService::_clear_client() {
	_cancel_operation();
	response_bytes = CharString();
	response_offset = 0;
	client.unref();
	client_buffer.clear();
	header_end = -1;
}

Dictionary MCPService::_make_error(const Variant &p_id, int p_code, const String &p_message) const {
	Dictionary error;
	error["code"] = p_code;
	error["message"] = p_message;

	Dictionary response;
	response["jsonrpc"] = jsonrpc_version();
	response["id"] = p_id;
	response["error"] = error;
	return response;
}

Dictionary MCPService::_make_status_result() const {
	Dictionary result;
	result["state"] = is_running() ? "running" : "disabled";
	result["endpoint"] = get_endpoint();
	result["requests"] = request_count;
	result["audit_entries"] = audit_entries.size();
	result["transaction_active"] = !transaction_id.is_empty();
	result["transaction_id"] = transaction_id;
	result["transaction_label"] = transaction_label;
	int created_files = 0;
	for (const KeyValue<String, TransactionFile> &entry : transaction_files) {
		if (!entry.value.existed) {
			created_files++;
		}
	}
	result["transaction_created_files"] = created_files;
	result["require_confirmation"] = require_confirmation;
	result["pending_confirmation"] = !pending_confirmation_id.is_empty();
	result["pending_confirmation_id"] = pending_confirmation_id;
	result["pending_confirmation_tool"] = pending_confirmation_tool;
	result["confirmation_timeout_seconds"] = 60;
	result["trusted_client_active"] = !session_token.is_empty();
	result["transport"] = "streamable-http";
	result["bind_address"] = bind_address;
	result["port"] = port;
	return result;
}

Dictionary MCPService::_handle_rpc(const Dictionary &p_request) {
	const Variant request_id = p_request.get("id", Variant());
	if (p_request.get("jsonrpc", "") != jsonrpc_version()) {
		return _make_error(request_id, -32600, "Invalid JSON-RPC version.");
	}

	const String method = p_request.get("method", "");
	if (method == "initialize") {
		Dictionary capabilities;
		capabilities["tools"] = Dictionary();

		Dictionary server_info;
		server_info["name"] = "godot-editor-mcp";
		server_info["version"] = "0.1.0";

		Dictionary result;
		result["protocolVersion"] = "2025-03-26";
		result["capabilities"] = capabilities;
		result["serverInfo"] = server_info;

		Dictionary response;
		response["jsonrpc"] = jsonrpc_version();
		response["id"] = request_id;
		response["result"] = result;
		return response;
	}

	if (method == "tools/list") {
		Dictionary result;
		result["tools"] = public_tools;

		Dictionary response;
		response["jsonrpc"] = jsonrpc_version();
		response["id"] = request_id;
		response["result"] = result;
		return response;
	}

	if (method == "godot.transaction.begin") {
		if (!transaction_id.is_empty()) {
			return _make_error(request_id, -32010, "A transaction is already active.");
		}
		const Dictionary params = p_request.get("params", Dictionary());
		transaction_label = params.get("label", "MCP transaction");
		transaction_id = vformat("txn-%d", Time::get_singleton()->get_ticks_msec());
		_append_audit(method, "started", transaction_id);
		Dictionary result;
		result["transactionId"] = transaction_id;
		result["label"] = transaction_label;
		Dictionary response;
		response["jsonrpc"] = jsonrpc_version();
		response["id"] = request_id;
		response["result"] = result;
		return response;
	}

	if (method == "godot.transaction.commit" || method == "godot.transaction.rollback") {
		if (transaction_id.is_empty()) {
			return _make_error(request_id, -32011, "No active transaction.");
		}
		const String completed_id = transaction_id;
		const String outcome = method == "godot.transaction.commit" ? "committed" : "rolled_back";
		if (outcome == "committed") {
			_append_audit(method, "files_committed", itos(transaction_files.size()));
		}
		if (outcome == "rolled_back") {
			// Check every conflict before restoring even one file. Saving a tab
			// clears its dirty flag but does not make the new contents ours.
			for (const KeyValue<String, TransactionFile> &entry : transaction_files) {
				const TransactionFile &file = entry.value;
				if (file.path.get_extension() == "tscn") {
					const String error = _scene_write_error(_project_file_path(file.path));
					if (!error.is_empty()) {
						return _make_error(request_id, -32040, error);
					}
				}
				if (!file.matches_write()) {
					return _make_error(request_id, -32040, "File changed outside this transaction: " + file.path);
				}
			}
			Vector<String> paths;
			while (!transaction_files.is_empty()) {
				auto last = transaction_files.last();
				const TransactionFile &file = last->value;
				if (!file.restore()) {
					_append_audit(method, "restore_failed", file.path);
					_refresh_files(paths);
					return _make_error(request_id, -32012, "Could not roll back " + file.path);
				}
				_append_audit(method, file.existed ? "file_restored" : "file_removed", file.path);
				if (file.path != "res://project.godot") {
					paths.push_back(_project_file_path(file.path));
				}
				transaction_files.remove(last);
			}
			_refresh_files(paths);
		}
		_append_audit(method, outcome, completed_id);
		transaction_id.clear();
		transaction_label.clear();
		transaction_files.clear();
		Dictionary result;
		result["transactionId"] = completed_id;
		result["outcome"] = outcome;
		Dictionary response;
		response["jsonrpc"] = jsonrpc_version();
		response["id"] = request_id;
		response["result"] = result;
		return response;
	}

	if (method == "godot.audit.clear") {
		const int previous_count = audit_entries.size();
		audit_entries.clear();
		_append_audit(method, "cleared", itos(previous_count));
		Dictionary result;
		result["cleared"] = true;
		result["previousCount"] = previous_count;
		Dictionary response;
		response["jsonrpc"] = jsonrpc_version();
		response["id"] = request_id;
		response["result"] = result;
		return response;
	}

	if (method == "godot.audit.export") {
		Array entries;
		for (const AuditEntry &entry : audit_entries) {
			Dictionary item;
			item["timestamp"] = entry.timestamp;
			item["method"] = entry.method;
			item["outcome"] = entry.outcome;
			item["detail"] = entry.detail;
			entries.push_back(item);
		}
		Dictionary result;
		result["entries"] = entries;
		Dictionary response;
		response["jsonrpc"] = jsonrpc_version();
		response["id"] = request_id;
		response["result"] = result;
		return response;
	}

	if (method == "godot.confirmation.approve" || method == "godot.confirmation.reject") {
		const Dictionary params = p_request.get("params", Dictionary());
		const String confirmation_id = params.get("confirmationId", "");
		if (pending_confirmation_id.is_empty() || confirmation_id != pending_confirmation_id) {
			return _make_error(request_id, -32021, "Confirmation request is not active.");
		}
		const String confirmed_tool = pending_confirmation_tool;
		const bool approved = method == "godot.confirmation.approve";
		pending_confirmation_id.clear();
		pending_confirmation_tool.clear();
		pending_confirmation_started_msec = 0;
		approved_confirmation_tool = approved ? confirmed_tool : String();
		_append_audit(confirmed_tool, approved ? "approved" : "rejected", confirmation_id);
		Dictionary result;
		result["confirmationId"] = confirmation_id;
		result["tool"] = confirmed_tool;
		result["outcome"] = approved ? "approved" : "rejected";
		Dictionary response;
		response["jsonrpc"] = jsonrpc_version();
		response["id"] = request_id;
		response["result"] = result;
		return response;
	}

	if (method == "tools/call") {
		const Dictionary params = p_request.get("params", Dictionary());
		const String name = params.get("name", "");
		const bool *needs_confirmation = tool_requires_confirmation.getptr(name);
		if (!needs_confirmation) {
			_append_audit(name, "rejected", "Tool is not registered.");
			return _make_error(request_id, -32601, "Tool is not available.");
		}
		if (params.has("arguments") && params["arguments"].get_type() != Variant::DICTIONARY) {
			return _make_error(request_id, -32602, "Expected an object for arguments.");
		}
		const Dictionary args = params.get("arguments", Dictionary());
		if (name == "godot.debug" || name == "godot.run.get_output" || name == "godot.run.get_errors" || name == "godot.run.get_stack_trace") {
			Dictionary query = args;
			if (name == "godot.run.get_output" || name == "godot.run.get_errors") {
				query["level"] = name == "godot.run.get_output" ? "output" : "error";
			}
			String error;
			const Dictionary data = mcp_query_debug(query, error);
			return error.is_empty() ? _tool_response(request_id, data) : _make_error(request_id, -32602, error);
		}
		if (name == "godot.api") {
			String error;
			const Dictionary data = mcp_query_api(params.get("arguments", Dictionary()), error);
			return error.is_empty() ? _tool_response(request_id, data) : _make_error(request_id, -32602, error);
		}
		if (name == "godot.look") {
			MCPLook *look = memnew(MCPLook);
			_begin_operation(look, request_id, 10000);
			look->capture(args, callable_mp(this, &MCPService::_finish_operation));
			return {};
		}
		if (name == "godot.rust" || name == "godot.script.validate") {
			// Only the Rust plugin may authorize native code. Never consult MCP trust or confirmation tokens.
			Dictionary rust_args = args;
			if (name == "godot.script.validate") {
				const String path = args.get("script_path", "");
				if (!path.begins_with("res://rust/src/") || !RustProject::is_script_path(path) || !FileAccess::exists(path)) {
					return _make_error(request_id, -32602, "Provide an existing Rust game source under res://rust/src/. Validation checks the crate, not isolated files.");
				}
				rust_args = Dictionary{ { "action", "check" } };
			}
			const String validation_error = validate_rust_arguments(rust_args);
			if (!validation_error.is_empty()) {
				return _make_error(request_id, -32602, validation_error);
			}
			RustEditorPlugin *rust = RustEditorPlugin::get_singleton();
			if (!rust) {
				return _make_error(request_id, -32040, "Rust editor integration is unavailable.");
			}
			_append_audit(name, "requested", rust_args["action"]);
			// request() may complete synchronously. Keep the callable alive across that call.
			const Callable done = callable_mp(this, &MCPService::_finish_rust_operation).bind(connection_generation);
			_begin_operation(nullptr, request_id, 600000);
			pending_rust_done = done;
			// A private per-bridge nonce identifies the local client. Unlike a
			// confirmation flag, the nonce grants nothing until approved in the UI.
			const Variant metadata = params.get("_meta", Variant());
			const Variant nonce = metadata.get_type() == Variant::DICTIONARY ? Dictionary(metadata).get("rustClient", Variant()) : Variant();
			const String token = nonce.get_type() == Variant::STRING ? String(nonce) : String();
			const String error = rust->request(rust_args, done, token.length() == 64 && token.is_valid_hex_number(false) ? token : String());
			if (!error.is_empty()) {
				_finish_rust_operation({}, error, connection_generation);
			}
			return {};
		}
		const Variant meta = params.get("_meta", Variant());
		const bool trusted = !session_token.is_empty() && Time::get_singleton()->get_ticks_msec() < session_deadline &&
				meta.get_type() == Variant::DICTIONARY && Dictionary(meta).get("godotSession", Variant()) == session_token;
		if (name == "godot.execute") {
			const Variant code = args.get("code", Variant());
			if (args.size() != 1 || code.get_type() != Variant::STRING || String(code).strip_edges().is_empty() || String(code).length() > 32768) {
				return _make_error(request_id, -32602, "Provide a Rust function body returning Variant (1 to 32768 characters).");
			}
			if (DisplayServer::get_singleton()->get_name() == "headless") {
				return _make_error(request_id, -32020, "Execution requires interactive approval in a graphical Godot editor.");
			}
			if (trusted) {
				_execute(request_id, code, false, true);
				return {};
			}
			_review_request(p_request);
			return {};
		}
		const bool session_control = name == "godot.run" || name == "godot.input" || name == "godot.undo";
		const bool status_only = (name == "godot.run" || name == "godot.undo" || name == "godot.build") && args.get("action", "status") == "status";
		const bool interactive = params.get("interactive", false);
		const bool rpc_approved = !interactive && approved_confirmation_tool == name;
		const bool has_approval = rpc_approved || bool(params.get("_internal_compat", false)) || (trusted && session_control);
		if (rpc_approved && !status_only) {
			approved_confirmation_tool.clear();
		}
		if (require_confirmation && *needs_confirmation && !status_only && !has_approval) {
			if (interactive) {
				if (DisplayServer::get_singleton()->get_name() == "headless") {
					return _make_error(request_id, -32020, "Interactive approval requires a graphical Godot editor.");
				}
				_review_request(p_request);
				return {};
			}
			if (!pending_confirmation_id.is_empty()) {
				return _make_error(request_id, -32022, "Another confirmation request is already pending.");
			}
			pending_confirmation_id = vformat("confirm-%d", Time::get_singleton()->get_ticks_msec());
			pending_confirmation_started_msec = Time::get_singleton()->get_ticks_msec();
			pending_confirmation_tool = name;
			_append_audit(name, "confirmation_required", pending_confirmation_id);
			Dictionary error_response = _make_error(request_id, -32020, "Tool confirmation is required.");
			Dictionary error = error_response["error"];
			Dictionary confirmation_data;
			confirmation_data["confirmationId"] = pending_confirmation_id;
			confirmation_data["tool"] = name;
			error["data"] = confirmation_data;
			error_response["error"] = error;
			return error_response;
		}
		if (name == "godot.undo") {
			const String action = args.get("action", "status");
			if (action != "status" && action != "undo" && action != "redo") {
				return _make_error(request_id, -32602, "Expected status, undo or redo.");
			}
			EditorUndoRedoManager *history = EditorUndoRedoManager::get_singleton();
			if (history->is_committing_action()) {
				return _make_error(request_id, -32040, "Editor history is busy.");
			}
			Dictionary result;
			result["action"] = action;
			if (action != "status") {
				const String previous = history->get_current_action_name();
				if (!(action == "undo" ? history->undo() : history->redo())) {
					return _make_error(request_id, -32040, "No editor action could be applied: " + action);
				}
				const String changed = action == "undo" ? previous : history->get_current_action_name();
				result["applied"] = changed;
				_append_audit(name, action, changed);
			}
			result["can_undo"] = history->has_undo();
			result["can_redo"] = history->has_redo();
			result["current_action"] = history->get_current_action_name();
			return _tool_response(request_id, result);
		}
		if (name == "godot.input" || name == "godot.profile") {
			MCPRuntime *runtime = memnew(MCPRuntime);
			_begin_operation(runtime, request_id, 10000);
			runtime->start(name, args, callable_mp(this, &MCPService::_finish_operation));
			return {};
		}
		if (name == "godot.project.inspect") {
			Dictionary result = _make_status_result();
			result["project_path"] = "res://";
			result["project_root"] = ProjectSettings::get_singleton()->globalize_path("res://");
			result["editor_pid"] = OS::get_singleton()->get_process_id();
			result["main_scene"] = ProjectSettings::get_singleton()->get_setting("application/run/main_scene", "");
			return _tool_response(request_id, result);
		}
		if (name == "godot.project.scan") {
			if (EditorFileSystem::get_singleton() != nullptr) EditorFileSystem::get_singleton()->scan();
			Dictionary result; result["scanned"] = true; result["project_path"] = "res://";
			return _tool_response(request_id, result);
		}
		if (name == "godot.scene.inspect" || name == "godot.scene.list_nodes") {
			const String path = args.get("scene_path", "");
			if (!path.is_empty() && (!_is_project_path(path) || (path.get_extension() != "tscn" && path.get_extension() != "scn"))) {
				return _make_error(request_id, -32602, "Invalid project scene path.");
			}
			Dictionary query = args.duplicate();
			query["scene_path"] = _project_file_path(path);
			if (name == "godot.scene.list_nodes" && !query.has("recursive")) {
				query["recursive"] = true;
			}
			String error;
			const Dictionary data = mcp_inspect_scene(query, error);
			return error.is_empty() ? _tool_response(request_id, data) : _make_error(request_id, -32034, error);
		}
		if (name == "godot.scene.get_property") {
			const Dictionary arguments = params.get("arguments", Dictionary());
			const String scene_path = arguments.get("scene_path", "");
			const String node_path = arguments.get("node_path", ".");
			const String property = arguments.get("property", "");
			if (!_is_project_path(scene_path) || scene_path.get_extension() != "tscn" || property.is_empty()) return _make_error(request_id, -32602, "Invalid scene property request.");
			Ref<PackedScene> packed_scene = ResourceLoader::load(scene_path, "PackedScene", ResourceLoader::CACHE_MODE_IGNORE);
			if (packed_scene.is_null()) return _make_error(request_id, -32033, "Scene could not be loaded.");
			Node *root = packed_scene->instantiate();
			Node *target = node_path == "." ? root : root->get_node_or_null(NodePath(node_path));
			if (target == nullptr) { memdelete(root); return _make_error(request_id, -32034, "Scene node path was not found."); }
			Dictionary result;
			result["scene_path"] = scene_path;
			result["node_path"] = node_path;
			result["property"] = property;
			result["value"] = target->get(property);
			memdelete(root);
			return _tool_response(request_id, result);
		}
		if (name == "godot.script.inspect" || name == "godot.script.read") {
			const String path = args.get("script_path", "");
			if (!RustProject::is_script_path(path)) {
				return _make_error(request_id, -32602, "Expected an unlinked project .rs path.");
			}
			const Ref<FileAccess> file = FileAccess::open(path, FileAccess::READ);
			if (file.is_null() || file->get_length() > MAX_REQUEST_SIZE) {
				return _make_error(request_id, -32040, "Cannot read Rust source or file exceeds 1 MiB.");
			}
			return _tool_response(request_id, { { "script_path", path }, { "content", file->get_as_text() }, { "editor_tool", RustProject::is_editor_tool(path) } });
		}
		if (name.begins_with("godot.scene.") || name == "godot.script.attach") {
			return _mutate_scene(request_id, name, args);
		}
		if (name == "godot.script.edit" || name == "godot.script.create" || name == "godot.script.write") {
			const String action = name == "godot.script.edit" ? String(args.get("action", "")) : (name == "godot.script.create" ? "create" : "update");
			if (action == "attach") {
				return _mutate_scene(request_id, "godot.script.attach", args);
			}
			if (action != "create" && action != "update") {
				return _make_error(request_id, -32602, "Expected create, update or attach.");
			}
			const String requested = args.get("script_path", "");
			const Variant content = args.get("content", Variant());
			if (!RustProject::is_script_path(requested) || content.get_type() != Variant::STRING ||
					String(content).strip_edges().is_empty() || String(content).utf8().length() > MAX_REQUEST_SIZE) {
				return _make_error(request_id, -32602, "Provide a project .rs path and non-empty Rust source up to 1 MiB.");
			}
			const String script_path = _project_file_path(requested);
			const bool exists = FileAccess::exists(script_path);
			if (action == "create" && exists) {
				return _make_error(request_id, -32041, "Script file already exists.");
			}
			if (action == "update" && !exists && name == "godot.script.edit") {
				return _make_error(request_id, -32040, "Script file does not exist.");
			}
			const Dictionary error = _write_files(request_id, { { script_path, {}, content } });
			if (!error.is_empty()) {
				return error;
			}
			return _tool_response(request_id, { { "script_path", script_path }, { "written", true } });
		}
		if (name == "godot.resource.inspect") {
			const Dictionary arguments = params.get("arguments", Dictionary());
			const String resource_path = arguments.get("resource_path", "");
			if (!_is_project_path(resource_path)) return _make_error(request_id, -32602, "Invalid resource path.");
			Ref<Resource> resource = ResourceLoader::load(resource_path);
			if (resource.is_null()) return _make_error(request_id, -32033, "Resource could not be loaded.");
			Dictionary result; result["resource_path"] = resource_path; result["type"] = resource->get_class();
			return _tool_response(request_id, result);
		}
		if (name == "godot.resource.mutate") {
			Dictionary forwarded = params;
			forwarded["name"] = "godot.resource.create";
			forwarded["_internal_compat"] = true;
			Dictionary request_copy = p_request; request_copy["params"] = forwarded;
			return _handle_rpc(request_copy);
		}
		if (name == "godot.visual.capture") {
			const Dictionary arguments = params.get("arguments", Dictionary());
			const String source = arguments.get("source", "camera");
			Dictionary forwarded = params; forwarded["_internal_compat"] = true;
			if (source == "camera") forwarded["name"] = "godot.run.capture_camera_view";
			else if (source == "editor") forwarded["name"] = "godot.capture.editor_view";
			else forwarded["name"] = "godot.run.capture_view";
			Dictionary request_copy = p_request; request_copy["params"] = forwarded;
			return _handle_rpc(request_copy);
		}
		if (name == "godot.test" || name == "godot.build") {
			const bool rust_export = name == "godot.build" && args.get("action", "") == "export" && !bool(args.get("pack", false)) && RustProject::is_managed();
			if (rust_export) {
				RustEditorPlugin *rust = RustEditorPlugin::get_singleton();
				const Variant nonce = meta.get_type() == Variant::DICTIONARY ? Dictionary(meta).get("rustClient", Variant()) : Variant();
				if (!rust || nonce.get_type() != Variant::STRING || !rust->is_client_trusted(nonce)) {
					return _make_error(request_id, -32040, "Export runs Cargo. First approve this client's godot.rust build with Trust Client for 15 Minutes.");
				}
			}
			MCPBuild *build = memnew(MCPBuild);
			const Variant nonce = meta.get_type() == Variant::DICTIONARY ? Dictionary(meta).get("rustClient", Variant()) : Variant();
			const String token = nonce.get_type() == Variant::STRING ? String(nonce) : String();
			_begin_operation(build, request_id, rust_export || name == "godot.test" ? 600000 : 180000);
			build->start(name, args, callable_mp(this, &MCPService::_finish_operation), token.length() == 64 && token.is_valid_hex_number(false) ? token : String());
			return {};
		}
		if (name == "godot.script.search") {
			const Dictionary arguments = params.get("arguments", Dictionary());
			const String query = arguments.get("query", "");
			if (query.is_empty()) return _make_error(request_id, -32602, "Search query is empty.");
			Array matches;
			Vector<String> folders{ "res://" };
			int remaining = 20000;
			while (!folders.is_empty() && remaining > 0 && matches.size() < 256) {
				const String folder = folders[folders.size() - 1];
				folders.remove_at(folders.size() - 1);
				Ref<DirAccess> dir = DirAccess::open(folder);
				if (dir.is_null() || (folder != "res://" && dir->file_exists("project.godot"))) {
					continue;
				}
				dir->list_dir_begin();
				for (String file = dir->get_next(); !file.is_empty() && remaining-- > 0 && matches.size() < 256; file = dir->get_next()) {
					const String path = folder.path_join(file);
					if (file.begins_with(".") || file == "target" || dir->is_link(path)) {
						continue;
					}
					if (dir->current_is_dir()) {
						folders.push_back(path);
					} else if (RustProject::is_script_path(path)) {
						Ref<FileAccess> source = FileAccess::open(path, FileAccess::READ);
						if (source.is_valid() && source->get_length() <= MAX_REQUEST_SIZE) {
							const int count = source->get_as_text().count(query);
							if (count > 0) {
								matches.push_back(Dictionary{ { "path", path }, { "matches", count } });
							}
						}
					}
				}
			}
			Dictionary result{ { "query", query }, { "matches", matches }, { "truncated", remaining <= 0 || matches.size() == 256 } };
			return _tool_response(request_id, result);
		}
		if (name == "godot.project.set_main_scene") {
			const Dictionary arguments = params.get("arguments", Dictionary());
			const String scene_path = arguments.get("scene_path", "");
			if (!scene_path.begins_with("res://") || scene_path.get_extension() != "tscn" || ResourceLoader::load(scene_path).is_null()) return _make_error(request_id, -32602, "scene_path must be an existing res:// .tscn scene.");
			const Dictionary error = _write_files(request_id, { { "res://project.godot", {}, ResourceUID::path_to_uid(scene_path) } });
			if (!error.is_empty()) {
				return error;
			}
			_append_audit(name, "updated", scene_path);
			Dictionary result; result["updated"] = true; result["scene_path"] = scene_path;
			Dictionary response; response["jsonrpc"] = jsonrpc_version(); response["id"] = request_id; response["result"] = result; return response;
		}
		if (name == "godot.run.capture_camera_view") {
			const Dictionary arguments = params.get("arguments", Dictionary());
			const String scene_path = arguments.get("scene_path", "");
			const String camera_path = arguments.get("camera_path", "Camera");
			const String output_path = arguments.get("output_path", "user://mcp_camera_capture.png");
			if (!scene_path.begins_with("res://") || scene_path.get_extension() != "tscn" || !output_path.begins_with("user://") || output_path.get_extension().to_lower() != "png") return _make_error(request_id, -32602, "Invalid scene, camera or output path.");
			Node *root = EditorInterface::get_singleton() != nullptr ? EditorInterface::get_singleton()->get_edited_scene_root() : nullptr;
			Camera3D *camera = root != nullptr && root->get_scene_file_path() == scene_path ? Object::cast_to<Camera3D>(root->get_node_or_null(NodePath(camera_path))) : nullptr;
			if (camera == nullptr) return _make_error(request_id, -32034, "Target Camera3D must be open in the editor.");
			if (EditorRunBar::get_singleton() == nullptr || !EditorRunBar::get_singleton()->is_playing() || !EditorRun::request_screenshot(callable_mp(this, &MCPService::_on_camera_screenshot).bind(output_path))) return _make_error(request_id, -32040, "Running embedded game viewport is unavailable.");
			pending_camera_capture_path = output_path; pending_camera_capture_camera_path = camera_path; pending_camera_capture_scene_path = scene_path;
			Dictionary result; result["capture_requested"] = true; result["camera_path"] = camera_path; result["path"] = output_path; result["mime_type"] = "image/png"; result["note"] = "Capture is completed asynchronously after the running game viewport delivers its rendered buffer.";
			Dictionary response; response["jsonrpc"] = jsonrpc_version(); response["id"] = request_id; response["result"] = result; return response;
		}
		if (name == "godot.editor.open_scene") {
			const Dictionary arguments = params.get("arguments", Dictionary());
			const String scene_path = arguments.get("scene_path", "");
			if (!scene_path.begins_with("res://") || scene_path.get_extension() != "tscn") return _make_error(request_id, -32602, "scene_path must be a res:// .tscn path.");
			if (EditorInterface::get_singleton() == nullptr) return _make_error(request_id, -32031, "Editor interface is unavailable.");
			EditorInterface::get_singleton()->open_scene_from_path(scene_path);
			_append_audit(name, "opened", scene_path);
			Dictionary result; result["opened"] = true; result["scene_path"] = scene_path;
			Dictionary response; response["jsonrpc"] = jsonrpc_version(); response["id"] = request_id; response["result"] = result; return response;
		}
		if (name == "godot.run.capture_view") {
			const Dictionary capture_arguments = params.get("arguments", Dictionary());
			const String output_path = capture_arguments.get("output_path", "user://mcp_run_capture.png");
			if (!output_path.begins_with("user://") || output_path.get_extension().to_lower() != "png") return _make_error(request_id, -32602, "output_path must be a user:// .png path.");
			EditorNode *editor_node = EditorNode::get_singleton(); if (editor_node == nullptr || editor_node->get_viewport() == nullptr) return _make_error(request_id, -32040, "Editor viewport is unavailable.");
			Ref<ViewportTexture> texture = editor_node->get_viewport()->get_texture(); if (texture.is_null()) return _make_error(request_id, -32040, "Viewport texture is unavailable.");
			Ref<Image> image = texture->get_image(); if (image.is_null()) return _make_error(request_id, -32040, "Viewport image is unavailable."); image->convert(Image::FORMAT_RGBA8); if (image->save_png(output_path) != OK) return _make_error(request_id, -32040, "Viewport capture could not be saved.");
			Dictionary result; result["captured"] = true; result["path"] = output_path; result["absolute_path"] = ProjectSettings::get_singleton()->globalize_path(output_path); result["mime_type"] = "image/png"; result["width"] = image->get_width(); result["height"] = image->get_height(); Dictionary response; response["jsonrpc"] = jsonrpc_version(); response["id"] = request_id; response["result"] = result; return response;
		}
		if (name == "godot.capture.editor_view") {
			const Dictionary arguments = params.get("arguments", Dictionary());
			const String requested_path = arguments.get("output_path", "user://mcp_editor_capture.png");
			if (!requested_path.begins_with("user://") || requested_path.get_extension().to_lower() != "png") {
				return _make_error(request_id, -32602, "output_path must be a user:// .png path.");
			}
			EditorNode *editor_node = EditorNode::get_singleton();
			if (editor_node == nullptr || editor_node->get_viewport() == nullptr) {
				return _make_error(request_id, -32040, "Editor viewport is unavailable.");
			}
			Ref<ViewportTexture> texture = editor_node->get_viewport()->get_texture();
			if (texture.is_null()) {
				return _make_error(request_id, -32040, "Editor viewport texture is unavailable.");
			}
			Ref<Image> image = texture->get_image();
			if (image.is_null() || image->is_empty()) {
				return _make_error(request_id, -32040, "Editor viewport image is unavailable.");
			}
			image->convert(Image::FORMAT_RGBA8);
			const Error save_error = image->save_png(requested_path);
			if (save_error != OK) {
				return _make_error(request_id, -32040, "Editor screenshot could not be saved.");
			}
			_append_audit(name, "captured", requested_path);
			Dictionary result;
			result["captured"] = true;
			result["path"] = requested_path;
			result["absolute_path"] = ProjectSettings::get_singleton()->globalize_path(requested_path);
			result["mime_type"] = "image/png";
			result["width"] = image->get_width();
			result["height"] = image->get_height();
			Dictionary response;
			response["jsonrpc"] = jsonrpc_version();
			response["id"] = request_id;
			response["result"] = result;
			return response;
		}
		if (name == "godot.resource.create") {
			const Dictionary arguments = params.get("arguments", Dictionary());
			const String resource_path = arguments.get("resource_path", "");
			const String resource_type = arguments.get("resource_type", "Resource");
			const bool allow_overwrite = arguments.get("allow_overwrite", false);
			const bool approved_resource_type = resource_type == "Resource" || resource_type == "Curve" || resource_type == "Gradient";
			const String resource_absolute_path = ProjectSettings::get_singleton()->globalize_path(resource_path);
			if (!_is_project_path(resource_path) || !(resource_path.get_extension() == "tres" || resource_path.get_extension() == "res") || !approved_resource_type) {
				_append_audit(name, "rejected", "Invalid resource_path or resource_type.");
				return _make_error(request_id, -32602, "resource_path must be res:// .tres/.res and resource_type must be approved.");
			}
			if (FileAccess::exists(resource_absolute_path) && !allow_overwrite) {
				_append_audit(name, "rejected", "Refused to overwrite an existing resource.");
				return _make_error(request_id, -32036, "Resource already exists; set allow_overwrite=true after confirmation.");
			}
			Ref<Resource> resource;
			if (resource_type == "Curve") {
				Ref<Curve> curve;
				curve.instantiate();
				const Array points = arguments.get("points", Array());
				for (const Variant &point_value : points) {
					Vector2 point;
					if (point_value.get_type() == Variant::VECTOR2) {
						point = point_value;
					} else if (point_value.get_type() == Variant::ARRAY) {
						const Array components = point_value;
						if (components.size() != 2) return _make_error(request_id, -32602, "Curve point arrays must contain two components.");
						point = Vector2((float)components[0], (float)components[1]);
					} else {
						return _make_error(request_id, -32602, "Curve points must be Vector2 values or two-component arrays.");
					}
					curve->add_point(point);
				}
				resource = curve;
			} else if (resource_type == "Gradient") {
				Ref<Gradient> gradient;
				gradient.instantiate();
				const Variant colors_variant = arguments.get("colors", Array());
				const Array colors = colors_variant;
				if (!colors.is_empty()) {
					gradient->set_offsets(PackedFloat32Array({ 0.0, 1.0 }));
					PackedColorArray gradient_colors;
					for (const Variant &color_value : colors) {
						Color color;
						if (color_value.get_type() == Variant::COLOR) {
							color = color_value;
						} else if (color_value.get_type() == Variant::ARRAY) {
							const Array components = color_value;
							if (components.size() < 3 || components.size() > 4) {
								return _make_error(request_id, -32602, "Gradient color arrays need 3 or 4 components.");
							}
							color = Color((float)components[0], (float)components[1], (float)components[2], components.size() == 4 ? (float)components[3] : 1.0f);
						} else {
							return _make_error(request_id, -32602, "Gradient colors must be Color values or arrays.");
						}
						gradient_colors.push_back(color);
					}
					gradient->set_colors(gradient_colors);
				}
				resource = gradient;
			} else {
				resource.instantiate();
			}
			const Dictionary error = _write_files(request_id, { { _project_file_path(resource_path), resource, {} } });
			if (!error.is_empty()) {
				_append_audit(name, "failed", resource_path);
				return error;
			}
			Dictionary result;
			result["created"] = true;
			result["resource_path"] = resource_path;
			result["resource_type"] = resource_type;
			_append_audit(name, "created", resource_path);
			Dictionary response;
			response["jsonrpc"] = jsonrpc_version();
			response["id"] = request_id;
			response["result"] = result;
			return response;
		}
		if (name == "godot.run.stop") {
			if (EditorInterface::get_singleton() == nullptr || !EditorInterface::get_singleton()->is_playing_scene()) {
				return _make_error(request_id, -32035, "No scene is currently running.");
			}
			EditorInterface::get_singleton()->stop_playing_scene();
			_append_audit(name, "stopped", EditorInterface::get_singleton()->get_playing_scene());
			Dictionary result;
			result["stopped"] = true;
			result["scene"] = EditorInterface::get_singleton()->get_playing_scene();
			Dictionary response;
			response["jsonrpc"] = jsonrpc_version();
			response["id"] = request_id;
			response["result"] = result;
			return response;
		}
		if (name == "godot.run") {
			const Dictionary arguments = params.get("arguments", Dictionary());
			const String action = arguments.get("action", "status");
			Dictionary request_copy = p_request;
			Dictionary forwarded = params;
			if (action == "start") forwarded["name"] = "godot.run.current_scene";
			else if (action == "stop") forwarded["name"] = "godot.run.stop";
			else {
				Dictionary result; result["running"] = EditorInterface::get_singleton() != nullptr && EditorInterface::get_singleton()->is_playing_scene();
				return _tool_response(request_id, result);
			}
			forwarded["_internal_compat"] = true;
			request_copy["params"] = forwarded;
			return _handle_rpc(request_copy);
		}
		if (name == "godot.run.diagnostics") {
			Dictionary result;
			ScriptEditorDebugger *debugger = EditorDebuggerNode::get_singleton() != nullptr ? EditorDebuggerNode::get_singleton()->get_current_debugger() : nullptr;
			result["available"] = debugger != nullptr;
			result["session_active"] = debugger != nullptr && debugger->is_session_active();
			result["breaked"] = debugger != nullptr && debugger->is_breaked();
			result["error_count"] = debugger != nullptr ? debugger->get_error_count() : 0;
			result["warning_count"] = debugger != nullptr ? debugger->get_warning_count() : 0;
			result["stack_file"] = debugger != nullptr ? debugger->get_stack_script_file() : String();
			result["stack_line"] = debugger != nullptr ? debugger->get_stack_script_line() : -1;
			result["stack_frame"] = debugger != nullptr ? debugger->get_stack_script_frame() : -1;
			result["message"] = debugger != nullptr ? String("Runtime debugger state queried.") : String("Runtime debugger is unavailable.");
			return _tool_response(request_id, result);
		}
		if (name == "godot.run.current_scene") {
			if (EditorInterface::get_singleton() == nullptr) {
				return _make_error(request_id, -32031, "Editor interface is unavailable.");
			}
			if (EditorInterface::get_singleton()->is_playing_scene()) {
				return _make_error(request_id, -32032, "A scene is already running.");
			}
			EditorInterface::get_singleton()->play_current_scene();
			_append_audit(name, "started", EditorInterface::get_singleton()->get_edited_scene_root() != nullptr ? EditorInterface::get_singleton()->get_edited_scene_root()->get_scene_file_path() : String());
			Dictionary result;
			result["started"] = true;
			result["scene"] = EditorInterface::get_singleton()->get_edited_scene_root() != nullptr ? EditorInterface::get_singleton()->get_edited_scene_root()->get_scene_file_path() : String();
			Dictionary response;
			response["jsonrpc"] = jsonrpc_version();
			response["id"] = request_id;
			response["result"] = result;
			return response;
		}
		if (name == "godot.editor.status") {
			Dictionary content;
			content["type"] = "text";
			content["text"] = JSON::stringify(_make_status_result(), "  ");
			Array contents;
			contents.push_back(content);
			Dictionary result;
			result["content"] = contents;
			result["structuredContent"] = _make_status_result();
			Dictionary response;
			response["jsonrpc"] = jsonrpc_version();
			response["id"] = request_id;
			response["result"] = result;
			return response;
		}
		return _make_error(request_id, -32601, "Tool execution is not implemented.");
	}

	return _make_error(request_id, -32601, "Method not found.");
}

void MCPService::_send_response(int p_status, const Dictionary &p_body) {
	if (client.is_null()) {
		return;
	}

	const String body = p_status == 202 ? String() : JSON::stringify(p_body);
	const char *status_text = p_status == 200 ? "OK" : p_status == 202 ? "Accepted" : p_status == 403 ? "Forbidden" : p_status == 405 ? "Method Not Allowed" : "Bad Request";
	const String response = vformat("HTTP/1.1 %d %s\r\nAllow: POST\r\nContent-Type: application/json\r\nContent-Length: %d\r\nConnection: close\r\n\r\n%s", p_status, status_text, body.utf8().length(), body);
	response_bytes = response.utf8();
	_flush_response();
}

void MCPService::_flush_response() {
	// Large inline PNGs can exceed a socket buffer. Don't block the editor on a slow reader.
	int sent = 0;
	const int remaining = response_bytes.length() - response_offset;
	const Error err = client->put_partial_data(reinterpret_cast<const uint8_t *>(response_bytes.get_data()) + response_offset, remaining, sent);
	if (err != OK || sent == remaining) {
		_clear_client();
	} else {
		response_offset += sent;
	}
}

void MCPService::_begin_operation(Node *p_operation, const Variant &p_id, uint64_t p_timeout_ms) {
	pending_operation = p_operation;
	pending_request_id = p_id;
	pending_deadline = Time::get_singleton()->get_ticks_msec() + p_timeout_ms;
	if (p_operation) {
		add_child(p_operation);
	}
}

void MCPService::_cancel_operation() {
	pending_deadline = 0;
	pending_request_id = Variant();
	if (pending_operation) {
		pending_operation->queue_free();
		pending_operation = nullptr;
		pending_review = Dictionary();
	}
	if (!pending_rust_done.is_null()) {
		const Callable done = pending_rust_done;
		pending_rust_done = Callable();
		if (RustEditorPlugin *rust = RustEditorPlugin::get_singleton()) {
			rust->cancel(done);
		}
	}
}

void MCPService::_finish_rust_operation(const Dictionary &p_result, const String &p_error, uint64_t p_connection) {
	if (p_connection != connection_generation || pending_rust_done.is_null()) {
		return;
	}
	pending_rust_done = Callable();
	_finish_operation(p_result, p_error);
}

void MCPService::_finish_operation(const Dictionary &p_result, const String &p_error) {
	if (!pending_deadline) {
		return;
	}
	const Variant id = pending_request_id;
	_cancel_operation();
	Dictionary response = p_error.is_empty() ? _tool_response(id, p_result) : _make_error(id, -32040, p_error);
	if (!p_error.is_empty() && !p_result.is_empty()) {
		Dictionary detail = response["error"];
		detail["data"] = p_result;
	}
	_respond(response, "tools/call");
}

void MCPService::_handle_request(const String &p_request) {
	const int separator = p_request.find("\r\n\r\n");
	const Vector<String> lines = p_request.substr(0, separator).split("\r\n");
	if (lines.is_empty()) {
		_send_response(400, _make_error(Variant(), -32600, "Malformed HTTP request."));
		return;
	}

	const Vector<String> request_line = lines[0].split(" ", false);
	if (request_line.size() != 3 || request_line[0] != "POST" || request_line[1] != "/mcp") {
		_send_response(405, _make_error(Variant(), -32600, "Only POST /mcp is supported."));
		return;
	}

	// This endpoint is for native clients, not requests initiated by web pages.
	const String expected_host = get_endpoint().trim_prefix("http://").trim_suffix("/mcp");
	bool valid_host = false;
	for (int i = 1; i < lines.size(); i++) {
		const String key = lines[i].get_slice(":", 0).strip_edges().to_lower();
		if (key == "origin") {
			_send_response(403, _make_error(Variant(), -32600, "Browser origins are not allowed."));
			return;
		}
		if (key == "host") {
			valid_host = lines[i].substr(lines[i].find(":") + 1).strip_edges() == expected_host;
		}
	}
	if (!valid_host) {
		_send_response(403, _make_error(Variant(), -32600, "Expected the local MCP host."));
		return;
	}

	const String body = p_request.substr(separator + 4).strip_edges();
	JSON json;
	if (json.parse(body) != OK || json.get_data().get_type() != Variant::DICTIONARY) {
		_send_response(400, _make_error(Variant(), -32700, "Invalid JSON payload."));
		return;
	}

	request_count++;
	const Dictionary request_dictionary = json.get_data();
	// Only recursive dispatch inside the bridge may reuse a confirmed operation.
	Dictionary params = request_dictionary.get("params", Dictionary());
	params.erase("_internal_compat");
	// A port may be reassigned between bridge discovery and the actual call.
	if (params.has("target_project") && params["target_project"] != ProjectSettings::get_singleton()->globalize_path("res://")) {
		_send_response(200, _make_error(request_dictionary.get("id", Variant()), -32001, "The target project has changed."));
		return;
	}
	const String method = request_dictionary.get("method", "");
	if (!request_dictionary.has("id") && method.begins_with("notifications/")) {
		_send_response(202, Dictionary());
		return;
	}
	const Dictionary response = _handle_rpc(request_dictionary);
	if (!response.is_empty()) {
		_respond(response, method);
	}
}

void MCPService::_respond(const Dictionary &p_response, const String &p_method) {
	Dictionary rpc_response = p_response;
	if (p_method == "tools/call" && rpc_response.has("result")) {
		// Keep internal calls structured; encode only at the MCP transport boundary.
		const Dictionary data = rpc_response["result"];
		if (!data.has("structuredContent")) {
			Dictionary text;
			text["type"] = "text";
			text["text"] = JSON::stringify(data);
			Dictionary result;
			Array content;
			content.push_back(text);
			result["content"] = content;
			result["structuredContent"] = data;
			rpc_response["result"] = result;
		}
	}
	_append_audit(p_method, rpc_response.has("error") ? "failed" : "completed", "Request completed.");
	_send_response(200, rpc_response);
}

void MCPService::_notification(int p_what) {
	if (p_what != NOTIFICATION_PROCESS || !is_running()) {
		return;
	}

	if (!pending_confirmation_id.is_empty() && Time::get_singleton()->get_ticks_msec() - pending_confirmation_started_msec >= 60000) {
		_append_audit("confirmation", "expired", pending_confirmation_id);
		pending_confirmation_id.clear();
		pending_confirmation_tool.clear();
		pending_confirmation_started_msec = 0;
	}
	if (!session_token.is_empty() && Time::get_singleton()->get_ticks_msec() >= session_deadline) {
		_revoke_session();
	}

	if (client.is_null() && server->is_connection_available()) {
		client = server->take_connection();
		connection_generation++;
		client->set_no_delay(true);
	}

	if (client.is_null()) {
		return;
	}
	client->poll();
	if (client->get_status() != StreamPeerTCP::STATUS_CONNECTED) {
		_clear_client();
		return;
	}

	if (response_bytes.length() > 0) {
		_flush_response();
		return;
	}
	if (pending_deadline) {
		if (Time::get_singleton()->get_ticks_msec() >= pending_deadline) {
			_finish_operation({}, "Editor operation timed out.");
		}
		return;
	}

	const int available = client->get_available_bytes();
	if (available <= 0) {
		return;
	}

	// HTTP lengths count bytes. A TCP read can also split a UTF-8 character.
	const int offset = client_buffer.size();
	if (available > MAX_REQUEST_SIZE - offset) {
		_send_response(400, _make_error(Variant(), -32600, "Request is too large."));
		return;
	}
	client_buffer.resize(offset + available);
	if (client->get_data(client_buffer.ptrw() + offset, available) != OK) {
		_clear_client();
		return;
	}
	const char *data = reinterpret_cast<const char *>(client_buffer.ptr());
	if (header_end < 0) {
		for (int i = MAX(0, offset - 3); i + 3 < client_buffer.size(); i++) {
			if (memcmp(data + i, "\r\n\r\n", 4) == 0) {
				header_end = i;
				break;
			}
		}
		if (header_end < 0) {
			return;
		}
	}

	int64_t content_length = 0;
	const Vector<String> headers = String::utf8(data, header_end).split("\r\n");
	for (int i = 1; i < headers.size(); i++) {
		if (headers[i].to_lower().begins_with("content-length:")) {
			content_length = headers[i].substr(headers[i].find(":") + 1).strip_edges().to_int();
		}
	}

	if (content_length < 0 || content_length > MAX_REQUEST_SIZE - header_end - 4) {
		_send_response(400, _make_error(Variant(), -32600, "Invalid Content-Length."));
		return;
	}
	if (client_buffer.size() < header_end + 4 + content_length) {
		return;
	}

	_handle_request(String::utf8(data, header_end + 4 + content_length));
}

void MCPService::start(const String &p_bind_address, int p_port, bool p_require_confirmation) {
	require_confirmation = p_require_confirmation;
	case_sensitive_paths = DirAccess::create_for_path("res://")->is_case_sensitive("res://");
	// Preserve pending transactions and the assigned port on policy-only changes.
	if (is_running() && bind_address == p_bind_address && requested_port == p_port) {
		return;
	}
	stop();
	ERR_FAIL_COND_MSG(p_bind_address != "127.0.0.1" && p_bind_address != "::1", "MCP only accepts loopback addresses.");
	ERR_FAIL_COND_MSG(p_port < 0 || p_port > 65535, "Invalid MCP port.");

	server.instantiate();
	Error err = server->listen(p_port, IPAddress(p_bind_address));
	if (err != OK && p_port != 0) {
		// A second editor must not take over the first project's endpoint.
		server->stop();
		err = server->listen(0, IPAddress(p_bind_address));
	}
	ERR_FAIL_COND_MSG(err != OK, vformat("Failed to start MCP on %s:%d: %s", p_bind_address, p_port, error_names[err]));

	bind_address = p_bind_address;
	requested_port = p_port;
	port = server->get_local_port();
	set_process(true);
	print_line("MCP server listening at " + get_endpoint());

	const String registration = editor_registration_path();
	const Error mkdir_error = DirAccess::make_dir_recursive_absolute(registration.get_base_dir());
	ERR_FAIL_COND_MSG(mkdir_error != OK, "Unable to create the MCP discovery directory.");
	Ref<FileAccess> file = FileAccess::open(registration, FileAccess::WRITE);
	ERR_FAIL_COND_MSG(file.is_null(), "Unable to publish the MCP editor endpoint.");
	file->store_string(get_endpoint());
}

void MCPService::stop() {
	_revoke_session();
	pending_confirmation_id.clear();
	pending_confirmation_tool.clear();
	pending_confirmation_started_msec = 0;
	approved_confirmation_tool.clear();
	if (!transaction_id.is_empty()) {
		_append_audit("godot.transaction", "aborted_on_stop", transaction_id);
		transaction_id.clear();
		transaction_label.clear();
		transaction_files.clear();
	}
	if (is_running()) {
		DirAccess::remove_absolute(editor_registration_path());
		server->stop();
		print_line("MCP server stopped.");
	}
	_clear_client();
	set_process(false);
}

String MCPService::get_endpoint() const {
	if (!is_running()) {
		return String();
	}
	return vformat("http://%s:%d/mcp", bind_address == "::1" ? "[::1]" : bind_address, port);
}

MCPService::MCPService() {
	set_process(false);

	public_tools = JSON::parse_string(mcp_tools_json);
	for (const Variant &entry : public_tools) {
		const Dictionary tool = entry;
		tool_requires_confirmation.insert(tool["name"], tool["x-godot-requires-confirmation"]);
	}

	// Internal operations used by aggregate tools and existing HTTP clients.
	for (const char *name : { "godot.editor.status", "godot.capture.editor_view", "godot.run.capture_view", "godot.run.capture_camera_view", "godot.scene.list_nodes", "godot.scene.get_property", "godot.script.read", "godot.run.get_output", "godot.run.get_errors", "godot.run.get_stack_trace" }) {
		tool_requires_confirmation.insert(name, false);
	}
	for (const char *name : { "godot.scene.add_3d_node", "godot.scene.set_transform", "godot.scene.set_property", "godot.scene.set_mesh", "godot.scene.set_material", "godot.editor.open_scene", "godot.project.set_main_scene", "godot.scene.create", "godot.scene.add_node", "godot.scene.remove_node", "godot.scene.rename_node", "godot.scene.reparent_node", "godot.resource.create", "godot.run.current_scene", "godot.run.stop", "godot.script.create", "godot.script.write", "godot.script.attach" }) {
		tool_requires_confirmation.insert(name, true);
	}
}

MCPService::~MCPService() {
	stop();
}
