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
#include "editor/editor_node.h"
#include "editor/file_system/editor_file_system.h"
#include "editor/themes/editor_scale.h"
#include "scene/gui/button.h"
#include "scene/gui/dialogs.h"
#include "scene/gui/line_edit.h"
#include "scene/gui/popup_menu.h"
#include "scene/gui/text_edit.h"
#include "servers/display/display_server.h"

#include <iterator>

namespace {
const char *const actions[] = { "status", "toolchain", "create", "add_node", "check", "clippy", "test", "build", "inspect", "reload" };
const char *const labels[] = { TTRC("Project Status"), TTRC("Detect Toolchain"), TTRC("Create Rust Project..."), TTRC("Add Rust Node..."), TTRC("Cargo Check"), TTRC("Cargo Clippy"), TTRC("Cargo Test"), TTRC("Build and Reload"), TTRC("Inspect Rust Nodes"), TTRC("Reload Last Build") };
constexpr int STOP = 100;
constexpr int REVOKE = 101;
constexpr int REPORT = 102;
constexpr int OUTPUT_LIMIT = 4 * 1024 * 1024;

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

String RustEditorPlugin::request(const Dictionary &p_args, const Callable &p_done, const String &p_client_token) {
	const bool local = p_done.get_object() == this;
	const bool authorized = local ? trusted : !client_token.is_empty() && p_client_token == client_token && Time::get_singleton()->get_ticks_msec() < client_deadline;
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
	if (requested != "toolchain" && requested != "create" && !RustProject::exists()) {
		return "Create a managed Rust project first. Unmanaged or linked manifests are not built.";
	}
	action = requested;
	class_name = type;
	completion = p_done;
	if (authorized) {
		_start();
	} else {
		request_token = p_client_token;
		trust_button->set_visible(local || !request_token.is_empty());
		trust_button->set_text(local ? TTR("Trust Project for Session") : TTR("Trust Client for 15 Minutes"));
		const String scope = local ? TTR("Project trust allows builds before Play until the editor closes. It does not authorize MCP clients.") : TTR("Client trust also enables local builds before Play for this editor session. Revoke both in Project > Tools > Rust.");
		approval->set_text(vformat(TTR("Project: %s\nRequested by: %s\nAction: %s %s\n\nCargo can download dependencies and execute build scripts and tests. Native libraries run without a sandbox in the editor and game, including when this project reopens. Only allow trusted source and dependencies.\n\n%s"), ProjectSettings::get_singleton()->get_resource_path(), local ? "Editor" : "MCP", action, class_name, scope));
		approval->popup_centered_clamped(Size2i(660, 330) * EDSCALE);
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
	String error;
	Dictionary result;
	if (action == "create") {
		error = _prepare_api();
		if (error.is_empty()) {
			result = RustProject::create(class_name.is_empty() ? String("RustPlayer") : class_name, error);
		}
	} else if (action == "add_node") {
		result = RustProject::add_node(class_name, error);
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
			set_process(!before_play);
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
	if (exit_code != 0 || !bool(result.get("ok", false))) {
		error = result.get("error", "Cargo " + action + " failed. See diagnostics and output.");
	} else if (action == "build") {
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
	request_token.clear();
	action.clear();
	class_name.clear();
}

void RustEditorPlugin::cancel(const Callable &p_done) {
	if (completion == p_done) {
		_reset();
	}
}

void RustEditorPlugin::_finish(Dictionary p_result, const String &p_error) {
	p_result["action"] = action;
	p_result["ok"] = p_error.is_empty();
	if (p_error.is_empty() && (action == "build" || action == "reload") && !bool(p_result.get("unchanged", false))) {
		EditorFileSystem::get_singleton()->scan();
	}
	const Callable done = completion;
	_reset();
	if (done.is_valid()) {
		done.call(p_result, p_error);
	}
}

void RustEditorPlugin::_show_result(const Dictionary &p_result, const String &p_error) {
	build_ok = p_error.is_empty();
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
	if (!before_play || !build_ok) {
		report->popup_centered_clamped(Size2i(740, 480) * EDSCALE);
	}
}

bool RustEditorPlugin::build() {
	if (!menu || !RustProject::exists()) {
		return true;
	}
	if (!trusted || !action.is_empty()) {
		EditorNode::get_singleton()->show_warning(!trusted ? TTR("Before Play, select Project > Tools > Rust > Build and Reload and allow this project's Rust builds for the session.") : TTR("Wait for the Rust operation to finish before playing."));
		return false;
	}
	// EditorPlugin::build() is synchronous. Use the same runner and deployment
	// as the menu, with a cancellable progress dialog instead of a second build.
	before_play = true;
	build_ok = false;
	Dictionary args;
	args["action"] = "build";
	const String error = request(args, callable_mp(this, &RustEditorPlugin::_show_result));
	if (!error.is_empty()) {
		_show_result({}, error);
	} else if (!process.is_empty()) {
		EditorProgress progress("rust_build", TTR("Building Rust game library"), 510, true);
		while (!process.is_empty()) {
			if (progress.step(TTR("Cargo build..."), (Time::get_singleton()->get_ticks_msec() - started) / 1000, false)) {
				_finish({}, "Rust build cancelled.");
				break;
			}
			_poll();
			if (!process.is_empty()) {
				OS::get_singleton()->delay_usec(10000);
			}
		}
	}
	before_play = false;
	return build_ok;
}

void RustEditorPlugin::_refresh_menu() {
	const bool exists = RustProject::exists();
	for (unsigned i = 0; i < std::size(actions); i++) {
		const String item = actions[i];
		const bool disabled = item == "create" ? exists : (!exists && item != "toolchain");
		menu->set_item_disabled(menu->get_item_index(i), item != "status" && (disabled || !action.is_empty()));
	}
	menu->set_item_disabled(menu->get_item_index(STOP), action.is_empty());
	menu->set_item_disabled(menu->get_item_index(REVOKE), !trusted);
	menu->set_item_disabled(menu->get_item_index(REPORT), report_text->get_text().is_empty());
}

void RustEditorPlugin::_menu_selected(int p_id) {
	if (p_id == STOP || p_id == REVOKE) {
		if (p_id == REVOKE) {
			trusted = false;
			client_token.clear();
		}
		if (!action.is_empty()) {
			_finish({}, "Rust operation cancelled.");
		}
		return;
	}
	if (p_id == REPORT) {
		report->popup_centered_clamped(Size2i(740, 480) * EDSCALE);
		return;
	}
	ERR_FAIL_INDEX(p_id, int(std::size(actions)));
	const String item = actions[p_id];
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

void RustEditorPlugin::_notification(int p_what) {
	switch (p_what) {
		case NOTIFICATION_ENTER_TREE: {
			if (Engine::get_singleton()->is_recovery_mode_hint()) {
				return;
			}
			singleton = this;
			menu = memnew(PopupMenu);
			menu->set_name("RustTools");
			static_assert(std::size(labels) == std::size(actions));
			for (unsigned i = 0; i < std::size(actions); i++) {
				menu->add_item(TTR(labels[i]), i);
			}
			menu->add_separator();
			menu->add_item(TTR("Last Result"), REPORT);
			menu->add_item(TTR("Cancel Operation"), STOP);
			menu->add_item(TTR("Revoke Session Trust"), REVOKE);
			menu->connect(SNAME("about_to_popup"), callable_mp(this, &RustEditorPlugin::_refresh_menu));
			menu->connect(SNAME("id_pressed"), callable_mp(this, &RustEditorPlugin::_menu_selected));
			add_tool_submenu_item("Rust", menu);

			ConfirmationDialog *dialog = memnew(ConfirmationDialog);
			add_child(dialog);
			node_name = memnew(LineEdit);
			node_name->set_placeholder(TTR("Rust node class name (e.g. PlayerController)"));
			dialog->add_child(node_name);
			dialog->register_text_enter(node_name);
			dialog->connect(SNAME("confirmed"), callable_mp(this, &RustEditorPlugin::_submit_node));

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
				_reset();
				trusted = false;
				client_token.clear();
				singleton = nullptr;
				remove_tool_menu_item("Rust");
				menu = nullptr;
			}
		} break;
	}
}
