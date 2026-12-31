/**************************************************************************/
/*  rust_editor_plugin.cpp                                                */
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

#include "rust_editor_plugin.h"

#include "rust_build_dock.h"
#include "rust_cargo.gen.h"
#include "rust_project.h"

#include "core/config/engine.h"
#include "core/config/project_settings.h"
#include "core/extension/extension_api_dump.h"
#include "core/extension/gdextension_interface_dump.gen.h"
#include "core/io/dir_access.h"
#include "core/io/json.h"
#include "core/object/callable_mp.h"
#include "core/object/class_db.h"
#include "core/os/os.h"
#include "core/os/time.h"
#include "editor/docks/scene_tree_dock.h"
#include "editor/editor_data.h"
#include "editor/editor_interface.h"
#include "editor/editor_node.h"
#include "editor/file_system/editor_file_system.h"
#include "editor/run/editor_run_bar.h"
#include "editor/script/script_editor_plugin.h"
#include "editor/settings/project_settings_editor.h"
#include "editor/themes/editor_scale.h"
#include "scene/gui/box_container.h"
#include "scene/gui/button.h"
#include "scene/gui/check_box.h"
#include "scene/gui/dialogs.h"
#include "scene/gui/label.h"
#include "scene/gui/line_edit.h"
#include "scene/gui/menu_button.h"
#include "scene/gui/option_button.h"
#include "scene/gui/popup_menu.h"
#include "scene/gui/text_edit.h"
#include "scene/main/timer.h"
#include "scene/resources/packed_scene.h"
#include "servers/display/display_server.h"

#include <iterator>

namespace {
const char *const actions[] = { "status", "toolchain", "create", "add_node", "check", "clippy", "test", "build", "inspect", "reload" };
const char *const labels[] = { TTRC("Project Status"), TTRC("Detect Toolchain"), TTRC("Create Rust Project..."), TTRC("Add Rust Node..."), TTRC("Cargo Check"), TTRC("Cargo Clippy"), TTRC("Cargo Test"), TTRC("Build and Reload"), TTRC("Inspect Rust Nodes"), TTRC("Reload Last Build") };
constexpr int STOP = 100;
constexpr int REVOKE = 101;
constexpr int REPORT = 102;
constexpr int OPEN_TOOL = 103;
constexpr int OUTPUT_LIMIT = 4 * 1024 * 1024;

int get_action_id(const String &p_action) {
	for (unsigned i = 0; i < std::size(actions); i++) {
		if (p_action == actions[i]) {
			return i;
		}
	}
	return -1;
}

bool is_cargo_action(const String &p_action) {
	return p_action == "build" || p_action == "check" || p_action == "test" || p_action == "clippy" || p_action == "reload" || p_action == "export-debug" || p_action == "export-release" || p_action == "editor-tool";
}

bool read_pipe(const Ref<FileAccess> &p_pipe, PackedByteArray &r_output) {
	const uint64_t available = p_pipe->get_length();
	if (available > uint64_t(OUTPUT_LIMIT - r_output.size())) {
		return false;
	}
	if (available) {
		r_output.append_array(p_pipe->get_buffer(available));
	}
	return true;
}

// Replace only complete files, without touching timestamps on a cache hit.
bool save_api(const Ref<DirAccess> &p_dir, const String &p_file, const PackedByteArray &p_bytes) {
	const String temp = p_file + "." + itos(OS::get_singleton()->get_process_id()) + ".tmp";
	if (p_dir->is_link(temp) || p_dir->is_link(p_file) || FileAccess::exists(temp)) {
		return false;
	}
	if (FileAccess::exists(p_file) && FileAccess::get_file_as_bytes(p_file) == p_bytes) {
		return true;
	}
	Ref<FileAccess> file = FileAccess::open(temp, FileAccess::WRITE);
	if (file.is_null()) {
		return false;
	}
	const bool written = file->store_buffer(p_bytes);
	file.unref();
	if (written && p_dir->rename(temp, p_file) == OK) {
		return true;
	}
	p_dir->remove(temp);
	return false;
}
} // namespace

RustEditorPlugin *RustEditorPlugin::singleton = nullptr;

String RustEditorPlugin::_prepare_api() {
	const String root = ProjectSettings::get_singleton()->get_resource_path();
	const String data = root.path_join(".godot");
	const String work = data.path_join("rust");
	Ref<DirAccess> dir = DirAccess::open(root);
	if (dir.is_null() || dir->is_link(data) || dir->is_link(work) || dir->make_dir_recursive(work) != OK) {
		return "Rust requires a writable, non-linked .godot/rust directory.";
	}
	if (!api_hash.is_empty() && !dir->is_link(work.path_join(api_hash)) && FileAccess::exists(work.path_join(api_hash).path_join("extension_api.json")) && FileAccess::exists(work.path_join(api_hash).path_join("gdextension_interface.json"))) {
		return {};
	}

	// The live ClassDB also contains the game's own classes. They must not
	// become engine bindings when reopening an already-built project.
	Dictionary dump = GDExtensionAPIDump::generate_extension_api();
	Array classes = dump["classes"];
	for (int i = classes.size() - 1; i >= 0; i--) {
		const Dictionary entry = classes[i];
		if (String(entry["api_type"]).ends_with("extension")) {
			classes.remove_at(i);
		}
	}
	Array singletons = dump["singletons"];
	for (int i = singletons.size() - 1; i >= 0; i--) {
		const Dictionary entry = singletons[i];
		const StringName type = entry["type"];
		if (!ClassDB::class_exists(type) || ClassDB::get_api_type(type) == ClassDB::API_EXTENSION || ClassDB::get_api_type(type) == ClassDB::API_EDITOR_EXTENSION) {
			singletons.remove_at(i);
		}
	}
	const PackedByteArray api = JSON::stringify(dump, "", false).to_utf8_buffer();
	const PackedByteArray interface_data = GDExtensionInterfaceDump::load_gdextension_interface_file();
	const String api_file = work.path_join("extension_api.json");
	const String interface_file = work.path_join("gdextension_interface.json");
	if (interface_data.is_empty() || !save_api(dir, api_file, api) || !save_api(dir, interface_file, interface_data)) {
		return "Could not write the engine API for Cargo.";
	}
	// Cargo's rerun-if-env-changed tracks the API path, not just the bytes.
	const String fingerprint = (FileAccess::get_sha256(api_file) + FileAccess::get_sha256(interface_file)).sha256_text();
	const String snapshot = work.path_join(fingerprint);
	if (dir->is_link(snapshot) || dir->make_dir_recursive(snapshot) != OK || !save_api(dir, snapshot.path_join("extension_api.json"), api) || !save_api(dir, snapshot.path_join("gdextension_interface.json"), interface_data)) {
		return "Could not cache this engine's Rust API snapshot.";
	}
	api_hash = fingerprint;
	return {};
}

void RustEditorPlugin::_popup_dialog(AcceptDialog *p_dialog, const Size2i &p_size) {
	// Project Settings may already be modal. Parent the next dialog to that window.
	Window *parent = get_last_exclusive_window();
	if (parent != p_dialog && p_dialog->get_parent()->get_window() != parent) {
		p_dialog->reparent(parent == get_window() ? static_cast<Node *>(this) : static_cast<Node *>(parent));
	}
	p_dialog->popup_centered_clamped(p_size * EDSCALE);
}

bool RustEditorPlugin::is_client_trusted(const String &p_token) const {
	return !client_token.is_empty() && p_token == client_token && Time::get_singleton()->get_ticks_msec() < client_deadline;
}

void RustEditorPlugin::run_editor_file(const String &p_path, const String &p_code) {
	ERR_FAIL_COND(!RustProject::is_editor_tool(p_path));
	const Dictionary args{ { "action", "editor-tool" }, { "code", p_code }, { "path", p_path } };
	const String error = request(args, callable_mp(this, &RustEditorPlugin::_show_result));
	if (!error.is_empty()) {
		EditorNode::get_singleton()->show_warning(error);
	}
}

// Called only after the MCP editor-code review, never via godot.rust.
String RustEditorPlugin::compile_reviewed_tool(const String &p_code, const Callable &p_done) {
	if (!action.is_empty() || DisplayServer::get_singleton()->get_name() == "headless") {
		return "Rust is busy or no graphical editor is available.";
	}
	action = "editor-tool";
	tool_code = p_code;
	completion = p_done;
	build_dock->set_busy(true, trusted);
	_start();
	return {};
}

String RustEditorPlugin::request(const Dictionary &p_args, const Callable &p_done, const String &p_client_token) {
	const bool local = p_done.get_object() == this;
	const bool authorized = local ? trusted : is_client_trusted(p_client_token);
	const String requested = p_args["action"];
	const String type = p_args.get("class_name", "");
	if (requested == "status" || requested == "inspect") {
		String error;
		Dictionary result = requested == "status" ? RustProject::status() : RustProject::inspect(type, error);
		result["action"] = requested;
		result["busy"] = action;
		result["trusted"] = authorized;
		result["build_before_play"] = trusted;
		result["api_hash"] = api_hash;
		p_done.call(result, error);
		return {};
	}
	if (!action.is_empty()) {
		return "Rust operation in progress: " + action;
	}
	if (DisplayServer::get_singleton()->get_name() == "headless") {
		return "Native Rust operations require approval in a graphical editor.";
	}
	if (requested == "editor-tool") {
		if (!local || !RustProject::is_editor_tool(p_args.get("path", "")) || !RustProject::exists()) {
			return "Run editor tools from res://rust/tools/ in a managed Rust project.";
		}
		tool_code = p_args["code"];
		tool_path = p_args["path"];
		Node *root = EditorInterface::get_singleton()->get_edited_scene_root();
		tool_scene = root ? root->get_instance_id() : ObjectID();
		build_dock->make_visible();
	}
	if (requested != "toolchain" && requested != "create" && !RustProject::exists()) {
		return "Create a managed Rust project first. Unmanaged or linked manifests are not built.";
	}
	action = requested;
	class_name = type;
	if (local) {
		requested_base = p_args.get("base", "");
		requested_countdown = p_args.get("countdown", false);
	}
	completion = p_done;
	build_dock->set_busy(true, trusted);
	if (authorized) {
		_start();
	} else {
		request_token = p_client_token;
		trust_button->set_visible(local || !request_token.is_empty());
		trust_button->set_text(local ? TTR("Trust Project for Session") : TTR("Trust Client for 15 Minutes"));
		const String scope = local ? TTR("Project trust allows builds before Play and Export until the editor closes. It does not authorize MCP clients.") : TTR("Client trust also enables local builds before Play and Export for this editor session. Revoke both in Project > Tools > Rust.");
		approval->set_text(vformat(TTR("Project: %s\nRequested by: %s\nAction: %s %s\n\nCargo can download dependencies and execute build scripts and tests. Native libraries run without a sandbox in the editor and game, including when this project reopens. Only allow trusted source and dependencies.\n\n%s"), ProjectSettings::get_singleton()->get_resource_path(), local ? "Editor" : "MCP", action, class_name, scope));
		_popup_dialog(approval, Size2i(660, 330));
	}
	return {};
}

void RustEditorPlugin::_approve(bool p_allow, bool p_session) {
	approval->hide();
	if (action.is_empty() || !process.is_empty()) {
		return;
	}
	if (!p_allow) {
		_finish({}, "Rust request rejected.");
		return;
	}
	if (p_session) {
		trusted = true;
		if (!request_token.is_empty()) {
			client_token = request_token;
			client_deadline = Time::get_singleton()->get_ticks_msec() + 900000;
		}
	}
	_start();
}

void RustEditorPlugin::_start() {
	if (is_cargo_action(action)) {
		build_dock->set_status(vformat(TTR("Rust: %s in progress..."), action));
	}
	String error;
	Dictionary result;
	if (action == "create") {
		error = _prepare_api();
		if (error.is_empty()) {
			result = RustProject::create(class_name, error, requested_base, requested_countdown);
		}
	} else if (action == "add_node") {
		result = RustProject::add_node(class_name, error, requested_base, requested_countdown);
	} else if (action == "reload") {
		result = RustProject::deploy(RustProject::last_artifact(), error);
	} else {
		List<String> args;
		args.push_back("-I");
		args.push_back("-c");
		args.push_back(String::utf8(rust_cargo_source));
		args.push_back(ProjectSettings::get_singleton()->get_resource_path());
		args.push_back(action);
		if (action != "toolchain") {
			error = _prepare_api();
			if (error.is_empty() && action == "editor-tool") {
				error = RustProject::prepare_editor_tool(tool_code);
			}
			if (!error.is_empty()) {
				_finish({}, error);
				return;
			}
			args.push_back(api_hash);
		}
#ifdef WINDOWS_ENABLED
		const String python_name = "python.exe";
		const String separator = ";";
#else
		const String python_name = "python3";
		const String separator = ":";
#endif
		// Windows searches the current (project) directory before PATH.
		// Resolve the interpreter ourselves instead of running a project binary.
		String python;
		const String root = ProjectSettings::get_singleton()->get_resource_path().path_join("");
		for (const String &entry : OS::get_singleton()->get_environment("PATH").split(separator, false)) {
			const String path = entry.path_join(python_name).simplify_path();
			if (path.is_absolute_path() && !path.begins_with(root) && FileAccess::exists(path)) {
				python = path;
				break;
			}
		}
		if (python.is_empty()) {
			_finish({}, "Python 3.9+ was not found on the editor's PATH.");
			return;
		}
		started = Time::get_singleton()->get_ticks_msec();
		process = OS::get_singleton()->execute_with_pipe(python, args, false);
		if (!process.is_empty()) {
			set_process(!synchronous);
			print_line("Rust: " + action + "...");
			return;
		}
		error = "Cannot launch Python 3.9+ for Cargo. Check the editor's PATH.";
	}
	_finish(result, error);
}

void RustEditorPlugin::_poll() {
	if (process.is_empty()) {
		return;
	}
	const ProcessID pid = process["pid"];
	const bool running = OS::get_singleton()->is_process_running(pid);
	if (!read_pipe(process["stdio"], output) || !read_pipe(process["stderr"], errors)) {
		_finish({}, "Rust build helper exceeded the output limit.");
		return;
	}
	if (running) {
		if (Time::get_singleton()->get_ticks_msec() - started > 510000) {
			_finish({}, "Rust build helper timed out.");
		}
		return;
	}
	const int exit_code = OS::get_singleton()->get_process_exit_code(pid);
	Ref<JSON> parser;
	parser.instantiate();
	if (output.is_empty() || parser->parse(String::utf8((const char *)output.ptr(), output.size())) != OK || parser->get_data().get_type() != Variant::DICTIONARY) {
		const String details = errors.is_empty() ? String() : String::utf8((const char *)errors.ptr(), errors.size());
		_finish({}, vformat("Cannot run Rust helper (exit %d). Check Python 3.9+ on PATH. %s", exit_code, details.left(2000)));
		return;
	}
	Dictionary result = parser->get_data();
	String error;
	if (!tool_path.is_empty()) {
		const Array diagnostics = result.get("diagnostics", Array());
		for (Dictionary diagnostic : diagnostics) {
			if (String(diagnostic["file"]).ends_with("/src/task.rs")) {
				diagnostic["file"] = tool_path;
			}
		}
	}
	if (exit_code != 0 || !bool(result.get("ok", false))) {
		error = result.get("error", "Cargo " + action + " failed. See diagnostics and output.");
	} else if (!tool_path.is_empty()) {
		Node *root = EditorInterface::get_singleton()->get_edited_scene_root();
		if (tool_scene != (root ? root->get_instance_id() : ObjectID())) {
			error = "The edited scene changed. The Rust tool was not run.";
		} else {
			const Variant value = RustProject::run_editor_tool(result["artifact"], error);
			if (error.is_empty()) {
				result["output"] = String(result["output"]) + "\n" + value.stringify();
			}
		}
	} else if (action == "export-debug" || action == "export-release") {
		const String expected = RustProject::artifact_path(action == "export-debug");
		if (result.get("artifact", "") != expected || !FileAccess::exists(expected)) {
			error = "Cargo did not produce the expected native Rust library: " + expected;
		} else {
			error = RustProject::validate_export(action == "export-debug");
		}
	} else if (action == "build" && !(auto_build && reload_pending)) {
		const String artifact = result.get("artifact", "");
		if (artifact.is_empty()) {
			error = "Cargo did not produce godot_game's native library.";
		} else {
			result.merge(RustProject::deploy(artifact, error), true);
		}
	}
	_finish(result, error);
}

void RustEditorPlugin::_reset() {
	approval->hide();
	// Closing the helper's stdin cancels its Cargo group. Reap the helper
	// asynchronously, even when the MCP connection disappeared mid-build.
	if (!process.is_empty()) {
		const ProcessID pid = process["pid"];
		process.clear();
		if (OS::get_singleton()->is_process_running(pid)) {
			reaping.push_back(pid);
		}
	}
	set_process(!reaping.is_empty());
	output.clear();
	errors.clear();
	completion = Callable();
	tool_code.clear();
	tool_path.clear();
	tool_scene = ObjectID();
	request_token.clear();
	action.clear();
	class_name.clear();
	requested_base.clear();
	requested_countdown = false;
	auto_build = false;
	build_dock->set_busy(false, trusted);
	if (reload_pending && reload_timer->is_stopped()) {
		reload_timer->start();
	}
}

void RustEditorPlugin::cancel(const Callable &p_done) {
	if (completion == p_done) {
		_reset();
	}
}

void RustEditorPlugin::_finish(Dictionary p_result, const String &p_error) {
	p_result["action"] = action;
	p_result["ok"] = p_error.is_empty();
	if (synchronous) {
		build_error = p_error;
		if (EditorNode::is_cmdline_mode() && !p_error.is_empty()) {
			print_line(String(p_result.get("output", "")));
		}
	}
	if (p_error.is_empty() && p_result.has("library") && !bool(p_result.get("unchanged", false))) {
		EditorFileSystem::get_singleton()->scan();
	}
	if (is_cargo_action(action) && !(auto_build && reload_pending)) {
		last_result_in_dock = true;
		build_dock->show_result(p_result, p_error);
		if (!p_error.is_empty() && !EditorNode::is_cmdline_mode() && (synchronous || completion.get_object() == this)) {
			build_dock->make_visible();
		}
	}
	const Callable done = completion;
	_reset();
	if (done.is_valid()) {
		done.call(p_result, p_error);
	}
}

void RustEditorPlugin::_show_result(const Dictionary &p_result, const String &p_error) {
	const bool build_ok = p_error.is_empty();
	// The dock already presented Cargo results. Post-build attachment errors are separate.
	if (is_cargo_action(p_result.get("action", "")) && bool(p_result.get("ok", false)) == build_ok) {
		return;
	}
	last_result_in_dock = false;
	const String title = "Rust: " + String(p_result.get("action", ""));
	report->set_title(title);
	String text;
	if (!build_ok) {
		text = p_error + "\n\n";
	}
	if (p_result.has("output")) {
		text += vformat(TTR("Elapsed: %d ms"), int(p_result["elapsed_ms"])) + "\n" + String(p_result["isolation"]) + "\n\n" + String(p_result["output"]);
		if (p_result.has("library")) {
			text += "\n" + String(p_result["library"]);
		}
	} else if (!p_result.is_empty()) {
		text += JSON::stringify(p_result, "  ");
	}
	report_text->set_text(text);
	_popup_dialog(report, Size2i(740, 480));
}

bool RustEditorPlugin::build() {
	if (!menu || !RustProject::exists()) {
		return true;
	}
	if (!trusted || !action.is_empty()) {
		EditorNode::get_singleton()->show_warning(!trusted ? TTR("Before Play, select Project > Tools > Rust > Build and Reload and allow this project's Rust builds for the session.") : TTR("Wait for the Rust operation to finish before playing."));
		return false;
	}
	_cancel_pending_reload();
	return _run_build("build").is_empty();
}

String RustEditorPlugin::build_for_export(bool p_debug) {
	if (!action.is_empty()) {
		return "Wait for the current Rust operation to finish before exporting.";
	}
	if (EditorNode::is_cmdline_mode()) {
		// Scope unattended approval to one absolute project path, never all projects.
		const String root = OS::get_singleton()->get_environment("GODOT_RUST_TRUST_PROJECT");
		if (!root.is_absolute_path() || root.simplify_path() != ProjectSettings::get_singleton()->get_resource_path().simplify_path()) {
			return "Cargo can run native build scripts. To authorize this export set GODOT_RUST_TRUST_PROJECT to this trusted project's absolute directory.";
		}
	} else if (!trusted || !RustProject::is_loaded()) {
		return "Before exporting, use Rust > Build and Reload and select Trust Project for Session.";
	}
	const String error = _run_build(p_debug ? "export-debug" : "export-release");
	if (!error.is_empty() || !EditorNode::is_cmdline_mode()) {
		return error;
	}
	return RustProject::register_export_classes(p_debug);
}

String RustEditorPlugin::_run_build(const String &p_action) {
	// Play and export must wait for Cargo. Only Play deploys into the live editor.
	synchronous = true;
	build_error.clear();
	action = p_action;
	build_dock->set_busy(true, trusted);
	_start();
	if (!process.is_empty()) {
		EditorProgress progress("rust_build", TTR("Building Rust game library"), 510, true);
		const String label = vformat(TTR("Cargo: %s..."), p_action);
		while (!process.is_empty()) {
			if (progress.step(label, (Time::get_singleton()->get_ticks_msec() - started) / 1000, false)) {
				_finish({}, "Rust build cancelled.");
				break;
			}
			_poll();
			if (!process.is_empty()) {
				OS::get_singleton()->delay_usec(10000);
			}
		}
	}
	synchronous = false;
	return build_error;
}

void RustEditorPlugin::source_saved(const String &p_path) {
	if (!trusted || !build_dock->reload_on_save() || !RustProject::is_source_file(p_path) || RustProject::is_editor_tool(p_path)) {
		return;
	}
	// Save All may write several modules. Coalesce them, including saves during Cargo.
	reload_pending = true;
	reload_timer->start();
	build_dock->set_status(TTR("Rust source saved. Reload queued..."));
}

void RustEditorPlugin::_cancel_pending_reload() {
	reload_pending = false;
	reload_timer->stop();
}

void RustEditorPlugin::_toggle_reload(bool p_enabled) {
	if (!p_enabled) {
		_cancel_pending_reload();
	}
	build_dock->set_status(p_enabled ? TTR("Reload on Save enabled for this editor session.") : TTR("Reload on Save disabled."));
}

void RustEditorPlugin::_reload_saved() {
	if (!reload_pending || !action.is_empty()) {
		return;
	}
	_cancel_pending_reload();
	if (!trusted || !build_dock->reload_on_save()) {
		return;
	}
	auto_build = true;
	Dictionary args;
	args["action"] = "build";
	const String error = request(args, callable_mp(this, &RustEditorPlugin::_show_result));
	if (!error.is_empty()) {
		auto_build = false;
		build_dock->set_status(error);
	}
}

void RustEditorPlugin::_dock_action(const String &p_action) {
	_menu_selected(p_action == "cancel" ? STOP : get_action_id(p_action));
}

void RustEditorPlugin::_update_build_menu_icon() {
	build_menu->set_button_icon(build_menu->get_editor_theme_icon(SNAME("GuiDropdown")));
}

void RustEditorPlugin::_refresh_menu(PopupMenu *p_menu) {
	const bool exists = RustProject::exists();
	for (unsigned i = 0; i < std::size(actions); i++) {
		const int index = p_menu->get_item_index(i);
		if (index == -1) {
			continue;
		}
		const String item = actions[i];
		const bool disabled = item == "create" ? exists : (!exists && item != "toolchain");
		p_menu->set_item_disabled(index, item != "status" && (disabled || !action.is_empty()));
	}
	if (p_menu == menu) {
		menu->set_item_disabled(menu->get_item_index(OPEN_TOOL), !exists || !action.is_empty());
		menu->set_item_disabled(menu->get_item_index(REVOKE), !trusted);
	}
	p_menu->set_item_disabled(p_menu->get_item_index(STOP), action.is_empty());
	p_menu->set_item_disabled(p_menu->get_item_index(REPORT), !last_result_in_dock && report_text->get_text().is_empty());
}

static void open_rust_source(const String &p_path);

void RustEditorPlugin::_menu_selected(int p_id) {
	if (p_id == STOP || p_id == REVOKE) {
		_cancel_pending_reload();
		if (p_id == REVOKE) {
			trusted = false;
			client_token.clear();
			build_dock->set_busy(!action.is_empty(), false);
		}
		if (!action.is_empty()) {
			_finish({}, "Rust operation cancelled.");
		}
		return;
	}
	if (p_id == OPEN_TOOL) {
		String error;
		const String path = RustProject::open_editor_tool(error);
		if (!error.is_empty()) {
			EditorNode::get_singleton()->show_warning(error);
		} else {
			open_rust_source(path);
		}
		return;
	}
	if (p_id == REPORT) {
		if (last_result_in_dock) {
			build_dock->make_visible();
		} else {
			_popup_dialog(report, Size2i(740, 480));
		}
		return;
	}
	ERR_FAIL_INDEX(p_id, int(std::size(actions)));
	const String item = actions[p_id];
	if (is_cargo_action(item)) {
		build_dock->make_visible();
		if (item == "build") {
			_cancel_pending_reload();
		}
	}
	if (item == "create" || item == "add_node") {
		ConfirmationDialog *dialog = Object::cast_to<ConfirmationDialog>(node_name->get_parent());
		dialog->set_title(TTR(labels[p_id]));
		dialog->set_meta("action", item);
		node_name->set_text(item == "create" ? "RustPlayer" : "");
		dialog->popup_centered_clamped(Size2i(420, 110) * EDSCALE);
		node_name->grab_focus();
		node_name->select_all();
		return;
	}
	Dictionary args;
	args["action"] = item;
	const String error = request(args, callable_mp(this, &RustEditorPlugin::_show_result));
	if (!error.is_empty()) {
		_show_result({}, error);
	}
}

void RustEditorPlugin::_submit_node() {
	Dictionary args;
	args["action"] = node_name->get_parent()->get_meta("action");
	args["class_name"] = node_name->get_text().strip_edges();
	if (!RustProject::is_valid_class_name(args["class_name"])) {
		_show_result({}, TTR("Enter an ASCII class name starting with an uppercase letter."));
		return;
	}
	const String error = request(args, callable_mp(this, &RustEditorPlugin::_show_result));
	if (!error.is_empty()) {
		_show_result({}, error);
	}
}

// Rust behaviors are GDExtension subclasses. Never replace inherited or instanced
// nodes, or a different selection made while Cargo was running.
static bool can_attach_rust(Node *p_node, ObjectID p_scene) {
	EditorInterface *editor = EditorInterface::get_singleton();
	Node *root = editor->get_edited_scene_root();
	if (!root || root->get_instance_id() != p_scene || !p_node || !p_node->is_inside_tree() || p_node->is_queued_for_deletion() ||
			!editor->get_selection()->is_selected(p_node) || editor->get_selection()->get_selection().size() != 1 || !p_node->get_script().is_null()) {
		return false;
	}
	if (p_node != root && (p_node->get_owner() != root || p_node->is_instance())) {
		return false;
	}
	Ref<SceneState> inherited = root->get_scene_inherited_state();
	return inherited.is_null() || (p_node != root && inherited->find_node_by_path(root->get_path_to(p_node)) < 0);
}

static void open_rust_source(const String &p_path) {
	if (!p_path.is_empty() && ScriptEditor::get_singleton()->open_file(p_path).is_valid()) {
		EditorInterface::get_singleton()->set_main_screen_editor("Script");
	}
}

void RustEditorPlugin::open_script_dialog(Node *p_target, const String &p_base, bool p_autoload) {
	RustEditorPlugin *plugin = get_singleton();
	if (!plugin || !plugin->action.is_empty()) {
		EditorNode::get_singleton()->show_warning(TTR("Rust is unavailable in recovery mode or another Rust operation is in progress."));
		return;
	}
	const String base = p_target ? p_target->get_class() : p_base;
	const PackedStringArray classes = RustProject::status()["classes"];
	if (p_target && classes.has(base)) {
		const String source = RustProject::node_source(base);
		if (source.is_empty()) {
			EditorNode::get_singleton()->show_warning(TTR("This Rust node does not have a generated source file."));
		} else {
			open_rust_source(source);
		}
		return;
	}
	Node *root = EditorInterface::get_singleton()->get_edited_scene_root();
	plugin->script_scene = root ? root->get_instance_id() : ObjectID();
	if (p_target && (!can_attach_rust(p_target, plugin->script_scene) || ClassDB::get_api_type(base) != ClassDB::API_CORE)) {
		EditorNode::get_singleton()->show_warning(TTR("Select a single local, built-in node to attach Rust. Inherited and instantiated nodes cannot change type."));
		return;
	}
	plugin->script_target = p_target ? p_target->get_instance_id() : ObjectID();
	plugin->script_base->set_text(base);
	plugin->creating_autoload = p_autoload;
	plugin->autoload_label->set_visible(p_autoload);
	plugin->autoload_name->set_visible(p_autoload);
	plugin->autoload_name->set_text("GameState");
	plugin->script_base->set_editable(!p_target && !p_autoload);
	plugin->countdown_template->set_pressed(false);
	const String suggestion = p_target ? String(p_target->get_name()).to_pascal_case() + "Behavior" : String(p_autoload ? "GameStateService" : "RustPlayer");
	plugin->script_name->set_text(RustProject::is_valid_class_name(suggestion) ? suggestion : String("RustBehavior"));
	plugin->script_hint->set_visible(p_target != nullptr);
	OptionButton *choice = plugin->script_choice;
	choice->clear();
	choice->set_visible((p_target || p_autoload) && RustProject::exists());
	choice->add_item(TTR("Create a new Rust class"));
	if (p_target || p_autoload) {
		choice->add_item(TTR("Build an existing class by name"));
		for (const String &type : classes) {
			if (ClassDB::get_parent_class(type) == StringName(base)) {
				choice->add_item(type);
			}
		}
	}
	plugin->_select_script(0);
	if (p_autoload) {
		plugin->script_dialog->set_title(TTR("Create Rust Autoload"));
		plugin->script_dialog->set_ok_button_text(TTR("Build and Register"));
	} else {
		plugin->script_dialog->set_title(p_target ? vformat(TTR("Attach Rust to %s"), p_target->get_name()) : TTR("New Rust Script"));
		plugin->script_dialog->set_ok_button_text(p_target ? TTR("Build and Attach") : TTR("Create"));
	}
	plugin->_popup_dialog(plugin->script_dialog, Size2i(480, 0));
	plugin->script_name->grab_focus();
	plugin->script_name->select_all();
}

void RustEditorPlugin::_select_script(int p_index) {
	script_name->set_editable(p_index < 2);
	countdown_template->set_visible(p_index == 0);
	if (p_index >= 2) {
		script_name->set_text(script_choice->get_item_text(p_index));
	}
}

void RustEditorPlugin::_submit_script() {
	const String type = script_name->get_text().strip_edges();
	const String base = script_base->get_text().strip_edges();
	if (!RustProject::is_valid_class_name(type) || base.is_empty()) {
		EditorNode::get_singleton()->show_warning(TTR("Enter a built-in base type and a Rust class name starting with an uppercase ASCII letter."));
		return;
	}
	const String singleton_name = creating_autoload ? autoload_name->get_text().strip_edges() : String();
	if (creating_autoload) {
		const String validation = ProjectSettingsEditor::get_singleton()->get_autoload_settings()->validate_rust_autoload(singleton_name, type);
		if (!validation.is_empty()) {
			_show_result({}, validation);
			return;
		}
	}
	if (script_choice->get_selected() > 0) {
		_build_script(script_target, script_scene, type, singleton_name);
		return;
	}
	Dictionary args;
	args["action"] = RustProject::exists() ? "add_node" : "create";
	args["class_name"] = type;
	args["base"] = base;
	args["countdown"] = countdown_template->is_pressed();
	const String error = request(args, callable_mp(this, &RustEditorPlugin::_script_created).bind(script_target, script_scene, singleton_name));
	if (!error.is_empty()) {
		_show_result({}, error);
	}
}

void RustEditorPlugin::_script_created(const Dictionary &p_result, const String &p_error, ObjectID p_target, ObjectID p_scene, const String &p_autoload) {
	if (!p_error.is_empty()) {
		_show_result(p_result, p_error);
	} else if (p_target.is_null() && p_autoload.is_empty()) {
		open_rust_source(p_result["source"]);
	} else {
		// Let the creation approval close before requesting permission for Cargo.
		callable_mp(this, &RustEditorPlugin::_build_script).call_deferred(p_target, p_scene, p_result["class_name"], p_autoload);
	}
}

void RustEditorPlugin::_build_script(ObjectID p_target, ObjectID p_scene, const String &p_class, const String &p_autoload) {
	if (p_autoload.is_empty() && !can_attach_rust(ObjectDB::get_instance<Node>(p_target), p_scene)) {
		EditorNode::get_singleton()->show_warning(TTR("The target node changed. No Rust class was attached."));
		return;
	}
	Dictionary args;
	args["action"] = "build";
	const String error = request(args, callable_mp(this, &RustEditorPlugin::_script_built).bind(p_target, p_scene, p_class, p_autoload));
	if (!error.is_empty()) {
		_show_result({}, error);
	}
}

void RustEditorPlugin::_script_built(const Dictionary &p_result, const String &p_error, ObjectID p_target, ObjectID p_scene, const String &p_class, const String &p_autoload) {
	if (!p_error.is_empty()) {
		_show_result(p_result, p_error);
		return;
	}
	Node *target = ObjectDB::get_instance<Node>(p_target);
	if (p_autoload.is_empty() && !can_attach_rust(target, p_scene)) {
		EditorNode::get_singleton()->show_warning(TTR("The target node changed. No Rust class was attached."));
		return;
	}
	const PackedStringArray classes = RustProject::status()["classes"];
	const StringName base = p_autoload.is_empty() ? target->get_class_name() : Node::get_class_static();
	if (!classes.has(p_class) || !ClassDB::can_instantiate(p_class) || ClassDB::get_parent_class(p_class) != base) {
		_show_result(p_result, vformat(TTR("The project's Rust class %s must directly extend %s."), p_class, base));
		return;
	}
	if (!p_autoload.is_empty()) {
		const String error = ProjectSettingsEditor::get_singleton()->get_autoload_settings()->register_rust_autoload(p_autoload, p_class);
		if (!error.is_empty()) {
			_show_result(p_result, error);
		} else {
			open_rust_source(RustProject::node_source(p_class));
		}
		return;
	}
	Node *replacement = Object::cast_to<Node>(ClassDB::instantiate(p_class));
	ERR_FAIL_NULL(replacement);
	SceneTreeDock::get_singleton()->replace_node(target, replacement);
	open_rust_source(RustProject::node_source(p_class));
}

void RustEditorPlugin::_notification(int p_what) {
	switch (p_what) {
		case NOTIFICATION_ENTER_TREE: {
			if (Engine::get_singleton()->is_recovery_mode_hint()) {
				return;
			}
			singleton = this;
			build_dock = memnew(RustBuildDock(callable_mp(this, &RustEditorPlugin::_dock_action), callable_mp(this, &RustEditorPlugin::_toggle_reload)));
			add_dock(build_dock);
			reload_timer = memnew(Timer);
			reload_timer->set_one_shot(true);
			reload_timer->set_wait_time(0.5);
			reload_timer->connect(SNAME("timeout"), callable_mp(this, &RustEditorPlugin::_reload_saved));
			add_child(reload_timer);
			menu = memnew(PopupMenu);
			menu->set_name("RustTools");
			static_assert(std::size(labels) == std::size(actions));
			for (unsigned i = 0; i < std::size(actions); i++) {
				menu->add_item(TTR(labels[i]), i);
			}
			menu->add_separator();
			menu->add_item(TTR("Open Rust Editor Tool..."), OPEN_TOOL);

			build_menu = memnew(MenuButton(build_dock->get_title()));
			build_menu->set_name("RustBuildMenu");
			build_menu->set_theme_type_variation("RunBarButton");
			build_menu->set_icon_alignment(HORIZONTAL_ALIGNMENT_RIGHT);
			build_menu->set_tooltip_text(TTR("Rust build actions"));
			build_menu->connect(SNAME("theme_changed"), callable_mp(this, &RustEditorPlugin::_update_build_menu_icon));
			PopupMenu *build_popup = build_menu->get_popup();
			for (const char *name : { "build", "check", "clippy", "test", "reload", "create" }) {
				const int id = get_action_id(name);
				build_popup->add_item(menu->get_item_text(menu->get_item_index(id)), id);
			}
			build_popup->add_separator();
			for (PopupMenu *popup : { menu, build_popup }) {
				popup->add_item(TTR("Last Result"), REPORT);
				popup->add_item(TTR("Cancel Operation"), STOP);
				popup->connect(SNAME("about_to_popup"), callable_mp(this, &RustEditorPlugin::_refresh_menu).bind(popup));
				popup->connect(SNAME("id_pressed"), callable_mp(this, &RustEditorPlugin::_menu_selected));
			}
			menu->add_item(TTR("Revoke Session Trust"), REVOKE);
			add_tool_submenu_item("Rust", menu);
			HBoxContainer *buttons = EditorRunBar::get_singleton()->get_buttons_container();
			buttons->add_child(build_menu);
			buttons->move_child(build_menu, 0);

			ConfirmationDialog *dialog = memnew(ConfirmationDialog);
			add_child(dialog);
			node_name = memnew(LineEdit);
			node_name->set_placeholder(TTR("Rust node class name (e.g. PlayerController)"));
			dialog->add_child(node_name);
			dialog->register_text_enter(node_name);
			dialog->connect(SNAME("confirmed"), callable_mp(this, &RustEditorPlugin::_submit_node));

			script_dialog = memnew(ConfirmationDialog);
			add_child(script_dialog);
			VBoxContainer *fields = memnew(VBoxContainer);
			script_dialog->add_child(fields);
			script_choice = memnew(OptionButton);
			script_choice->set_auto_translate_mode(AUTO_TRANSLATE_MODE_DISABLED);
			fields->add_child(script_choice);
			script_choice->connect(SceneStringName(item_selected), callable_mp(this, &RustEditorPlugin::_select_script));
			fields->add_child(memnew(Label(TTR("Class name:"))));
			script_name = memnew(LineEdit);
			fields->add_child(script_name);
			fields->add_child(memnew(Label(TTR("Base node type:"))));
			script_base = memnew(LineEdit);
			fields->add_child(script_base);
			autoload_label = memnew(Label(TTR("Autoload name (/root/<name>):")));
			fields->add_child(autoload_label);
			autoload_name = memnew(LineEdit);
			autoload_name->set_placeholder(TTR("Autoload name"));
			autoload_name->set_tooltip_text(TTR("Autoload name. Access this node from Rust at /root/<name>."));
			fields->add_child(autoload_name);
			script_dialog->register_text_enter(autoload_name);
			countdown_template = memnew(CheckBox(TTR("Countdown example: properties, signal and lifecycle")));
			fields->add_child(countdown_template);
			fields->add_child(memnew(Label(TTR("Rust source: res://rust/src/"))));
			script_hint = memnew(Label(TTR("A successful build changes this node to a Rust subclass. You can undo the type change in the scene.")));
			script_hint->set_custom_minimum_size(Size2(400, 0) * EDSCALE);
			script_hint->set_size(script_hint->get_custom_minimum_size());
			script_hint->set_autowrap_mode(TextServer::AUTOWRAP_WORD_SMART);
			fields->add_child(script_hint);
			script_dialog->register_text_enter(script_name);
			script_dialog->register_text_enter(script_base);
			script_dialog->connect(SNAME("confirmed"), callable_mp(this, &RustEditorPlugin::_submit_script));

			approval = memnew(AcceptDialog);
			add_child(approval);
			approval->set_title(TTR("Allow Native Rust Code?"));
			approval->set_autowrap(true);
			approval->set_ok_button_text(TTR("Reject"));
			const Callable resolve = callable_mp(this, &RustEditorPlugin::_approve);
			approval->connect(SNAME("confirmed"), resolve.bind(false, false));
			approval->connect(SNAME("canceled"), resolve.bind(false, false));
			approval->add_button(TTR("Allow Once"), true)->connect(SNAME("pressed"), resolve.bind(true, false));
			trust_button = approval->add_button(TTR("Trust Project for Session"), true);
			trust_button->connect(SNAME("pressed"), resolve.bind(true, true));

			report = memnew(AcceptDialog);
			add_child(report);
			report_text = memnew(TextEdit);
			report_text->set_editable(false);
			report_text->set_line_wrapping_mode(TextEdit::LINE_WRAPPING_BOUNDARY);
			report->add_child(report_text);
		} break;
		case NOTIFICATION_PROCESS: {
			for (int i = reaping.size() - 1; i >= 0; i--) {
				if (!OS::get_singleton()->is_process_running(reaping[i])) {
					reaping.remove_at(i);
				}
			}
			if (process.is_empty() && reaping.is_empty()) {
				set_process(false);
			}
			_poll();
		} break;
		case NOTIFICATION_EXIT_TREE: {
			if (menu) {
				_cancel_pending_reload();
				_reset();
				remove_dock(build_dock);
				memdelete(build_dock);
				build_dock = nullptr;
				trusted = false;
				client_token.clear();
				singleton = nullptr;
				remove_tool_menu_item("Rust");
				menu = nullptr;
				memdelete(build_menu);
				build_menu = nullptr;
			}
		} break;
	}
}
