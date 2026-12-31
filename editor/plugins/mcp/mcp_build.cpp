/**************************************************************************/
/*  mcp_build.cpp                                                         */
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
/* permit persons to whom the Software is furnished to do so, subject to  */
/* the following conditions:                                              */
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

#include "mcp_build.h"

#include "core/config/project_settings.h"
#include "core/io/dir_access.h"
#include "core/io/file_access.h"
#include "core/io/resource_loader.h"
#include "core/io/resource_uid.h"
#include "core/object/callable_mp.h"
#include "core/object/class_db.h"
#include "editor/plugins/rust_editor_plugin.h"
#include "editor/plugins/rust_project.h"
#include "core/os/os.h"
#include "core/os/thread.h"
#include "editor/editor_node.h"
#include "editor/export/editor_export.h"
#include "editor/export/editor_export_platform.h"
#include "editor/file_system/editor_file_system.h"
#include "scene/resources/packed_scene.h"

namespace {
// Platform exporters can write sidecars and whole application bundles. Keep them
// in an empty directory, not just behind a check on the requested filename.
String prepare_output(const String &p_path) {
	if (!p_path.begins_with("res://build/")) {
		return "Export path must be under res://build/.";
	}
	const Vector<String> parts = p_path.trim_prefix("res://").split("/");
	for (const String &part : parts) {
		if (!part.is_valid_filename() || part.begins_with(".") || part.ends_with(".") || part != part.strip_escapes()) {
			return "Invalid export path component.";
		}
	}

	Ref<DirAccess> dir = DirAccess::open(ProjectSettings::get_singleton()->globalize_path("res://"));
	if (dir.is_null()) {
		return "Cannot access the project directory.";
	}
	for (int i = 0; i < parts.size() - 1; i++) {
		const String child = dir->get_current_dir().path_join(parts[i]);
		if (dir->is_link(child)) {
			return "Export paths may not traverse symbolic links.";
		}
		if ((!dir->dir_exists(child) && dir->make_dir(child) != OK) || dir->change_dir(child) != OK) {
			return "Cannot create or enter the export directory.";
		}
	}
	if (dir->list_dir_begin() != OK) {
		return "Cannot inspect the export directory.";
	}
	for (String entry = dir->get_next(); !entry.is_empty(); entry = dir->get_next()) {
		if (entry != "." && entry != "..") {
			return "Use an empty export directory under res://build/ to avoid overwriting existing files.";
		}
	}
	return String();
}

String build(const String &p_action, const Dictionary &p_arguments, Dictionary &r_result) {
	if (p_action != "status" && p_action != "check" && p_action != "export") {
		return "Expected status, check or export.";
	}
	EditorExport *exports = EditorExport::get_singleton();
	EditorFileSystem *fs = EditorFileSystem::get_singleton();
	const bool busy = EditorNode::get_singleton()->is_project_exporting() || fs->is_scanning() || fs->is_importing();
	r_result["busy"] = busy;
	const String name = p_arguments.get("preset", "");
	Ref<EditorExportPreset> preset;
	Array presets;
	for (int i = 0; i < exports->get_export_preset_count(); i++) {
		Ref<EditorExportPreset> candidate = exports->get_export_preset(i);
		if (p_action == "status") {
			Dictionary info;
			info["name"] = candidate->get_name();
			info["platform"] = candidate->get_platform()->get_name();
			presets.push_back(info);
		} else if (candidate->get_name() == name) {
			preset = candidate;
			break;
		}
	}
	if (p_action == "status") {
		r_result["presets"] = presets;
		r_result["available"] = !busy && !presets.is_empty();
		return String();
	}
	if (name.is_empty() || preset.is_null()) {
		return "Specify the exact name of an export preset listed by status.";
	}
	if (busy) {
		return "The editor is scanning, importing or exporting. Wait for it to finish.";
	}
	if (p_arguments.get("debug", false).get_type() != Variant::BOOL || p_arguments.get("pack", false).get_type() != Variant::BOOL) {
		return "debug and pack must be booleans.";
	}
	const bool debug = p_arguments.get("debug", false);
	const bool pack = p_arguments.get("pack", false);
	Ref<EditorExportPlatform> platform = preset->get_platform();
	preset->update_value_overrides();
	r_result["preset"] = name;
	r_result["platform"] = platform->get_name();
	r_result["debug"] = debug;
	r_result["pack"] = pack;
	PackedStringArray extensions;
	if (pack) {
		extensions.push_back("pck");
		extensions.push_back("zip");
	} else {
		for (const String &ext : platform->get_binary_extensions(preset)) {
			extensions.push_back(ext);
		}
	}
	r_result["extensions"] = extensions;

	// Pack-only export, like the editor's Export PCK/ZIP, doesn't need an SDK,
	// binary template, signing identity or application bundle configuration.
	if (!pack) {
		bool missing_templates = false;
		String diagnostics;
		const bool valid = platform->can_export(preset, diagnostics, missing_templates, debug);
		r_result["missing_templates"] = missing_templates;
		r_result["diagnostics"] = diagnostics;
		if (!valid) {
			return diagnostics.is_empty() ? String("Invalid export configuration.") : diagnostics;
		}
	}
	if (preset->get_export_filter() == EditorExportPreset::EXPORT_SELECTED_SCENES || preset->get_export_filter() == EditorExportPreset::EXPORT_SELECTED_RESOURCES) {
		const Vector<String> files = preset->get_files_to_export();
		if (files.is_empty()) {
			return "The preset has no files selected for export.";
		}
		for (const String &file : files) {
			if (!FileAccess::exists(file)) {
				return "Missing selected file: " + file;
			}
		}
	}
	if (p_action == "check") {
		return String();
	}
	const String path = p_arguments.get("path", "");
	if (!extensions.is_empty() && !extensions.has(path.get_extension())) {
		return "Expected an export path with one of the listed extensions.";
	}
	const String error = prepare_output(path);
	if (!error.is_empty()) {
		return error;
	}
	r_result["path"] = path;
	const String output = ProjectSettings::get_singleton()->globalize_path(path);
	platform->clear_messages();
	Error err;
	if (!pack) {
		err = platform->export_project(preset, debug, output);
	} else if (path.ends_with(".zip")) {
		err = platform->export_zip(preset, debug, output);
	} else {
		err = platform->export_pack(preset, debug, output);
	}
	Array messages;
	for (int i = 0; i < platform->get_message_count(); i++) {
		const EditorExportPlatform::ExportMessage message = platform->get_message(i);
		Dictionary item;
		item["severity"] = int(message.msg_type);
		item["category"] = message.category;
		item["message"] = message.text;
		messages.push_back(item);
	}
	r_result["messages"] = messages;
	r_result["error_code"] = int(err);
	if (err != OK) {
		return vformat("Export failed: %s", error_names[err]);
	}
	if (platform->get_worst_message_type() == EditorExportPlatform::EXPORT_MESSAGE_ERROR) {
		return "The platform reported export errors.";
	}
	if (!FileAccess::exists(output) && !DirAccess::dir_exists_absolute(output)) {
		return "Export did not produce the requested output.";
	}
	return String();
}
} // namespace

void MCPBuild::_report(const String &p_path, const String &p_message, int p_line, int p_column) {
	error_count++;
	if (errors.size() >= 100) {
		return;
	}
	Dictionary issue;
	issue["path"] = p_path;
	issue["message"] = p_message;
	if (p_line > 0) {
		issue["line"] = p_line;
	}
	if (p_column > 0) {
		issue["column"] = p_column;
	}
	errors.push_back(issue);
}

void MCPBuild::_scan_directory(const String &p_path) {
	Ref<DirAccess> dir = DirAccess::open(p_path);
	if (dir.is_null() || dir->list_dir_begin() != OK) {
		_report(p_path, "Cannot read directory.");
		return;
	}
	if (p_path != "res://" && (dir->file_exists(".gdignore") || dir->file_exists("project.godot"))) {
		return;
	}
	for (String name = dir->get_next(); !name.is_empty(); name = dir->get_next()) {
		if (name.begins_with(".")) {
			continue;
		}
		const bool directory = dir->current_is_dir();
		const String ext = name.get_extension().to_lower();
		if (!directory && ext != "tscn" && ext != "scn") {
			continue;
		}
		const String child = p_path.path_join(name);
		if (!dir->is_link(ProjectSettings::get_singleton()->globalize_path(child))) {
			pending.push_back(directory ? child + "/" : child);
		}
	}
}

void MCPBuild::_checked(const Dictionary &p_result, const String &p_error) {
	if (is_queued_for_deletion()) {
		return;
	}
	rust_check = p_result;
	if (!p_error.is_empty()) {
		_report("res://rust/Cargo.toml", p_error);
	}
	set_process_internal(true);
}

void MCPBuild::_validate_scene(const String &p_path) {
	scenes++;
	// The editor can recover a PackedScene even when an external reference is
	// missing. Check its recorded dependencies without changing global loader policy.
	List<String> dependencies;
	ResourceLoader::get_dependencies(p_path, &dependencies);
	for (const String &dependency : dependencies) {
		String path = ResourceUID::ensure_path_nocheck(dependency.get_slice("::", 0));
		if (path.is_empty() && dependency.get_slice_count("::") >= 3) {
			path = dependency.get_slice("::", 2);
			if (path.is_relative_path()) {
				path = p_path.get_base_dir().path_join(path).simplify_path();
			}
		}
		if (path.is_empty() || !FileAccess::exists(path)) {
			_report(p_path, "Missing scene dependency: " + dependency);
		}
	}
	String message;
	ErrorHandlerList handler;
	handler.userdata = &message;
	handler.errfunc = [](void *p_data, const char *p_function, const char *p_file, int p_line, const char *p_error, const char *p_message, bool p_notify, ErrorHandlerType p_type) {
		if (Thread::is_main_thread() && p_type != ERR_HANDLER_WARNING) {
			String &first_error = *static_cast<String *>(p_data);
			if (first_error.is_empty()) {
				first_error = String::utf8(p_message && *p_message ? p_message : p_error);
			}
		}
	};
	add_error_handler(&handler);
	Error err;
	Ref<PackedScene> scene = ResourceLoader::load(p_path, "PackedScene", ResourceLoader::CACHE_MODE_IGNORE_DEEP, &err);
	remove_error_handler(&handler);
	if (!message.is_empty() || err != OK || scene.is_null() || !scene->can_instantiate()) {
		_report(p_path, message.is_empty() ? String("Invalid or empty PackedScene.") : message);
		return;
	}
	const Ref<SceneState> state = scene->get_state();
	for (int i = 0; i < state->get_node_count(); i++) {
		const StringName type = state->get_node_type(i);
		if (type != StringName() && !ClassDB::class_exists(type)) {
			_report(p_path, "Unregistered node type: " + String(type));
		}
	}
}

void MCPBuild::_notification(int p_what) {
	if (p_what == NOTIFICATION_EXIT_TREE) {
		if (RustEditorPlugin *rust = RustEditorPlugin::get_singleton()) {
			rust->cancel(callable_mp(this, &MCPBuild::_checked));
		}
	}
	if (p_what != NOTIFICATION_INTERNAL_PROCESS) {
		return;
	}
	const uint64_t deadline = OS::get_singleton()->get_ticks_usec() + 8000;
	while (!pending.is_empty()) {
		const String path = pending[pending.size() - 1];
		pending.remove_at(pending.size() - 1);
		if (path.ends_with("/")) {
			_scan_directory(path);
		} else {
			_validate_scene(path);
		}
		if (OS::get_singleton()->get_ticks_usec() >= deadline) {
			return;
		}
	}
	set_process_internal(false);
	Dictionary result;
	result["action"] = "project_scan";
	result["passed"] = error_count == 0;
	result["ok"] = error_count == 0;
	result["rust"] = rust_check;
	result["scenes"] = scenes;
	result["errors"] = errors;
	result["error_count"] = error_count;
	result["truncated"] = error_count > errors.size();
	done.call(result, error_count ? vformat("Project validation found %d errors.", error_count) : String());
}

void MCPBuild::start(const String &p_name, const Dictionary &p_arguments, const Callable &p_done, const String &p_rust_token) {
	const bool test = p_name == "godot.test";
	const String action = p_arguments.get("action", test ? "project_scan" : "status");
	if (test && action == "project_scan") {
		done = p_done;
		pending.push_back("res://");
		if (RustProject::is_managed()) {
			RustEditorPlugin *rust = RustEditorPlugin::get_singleton();
			const String error = rust ? rust->request({ { "action", "check" } }, callable_mp(this, &MCPBuild::_checked), p_rust_token) : String("Rust integration unavailable.");
			if (!error.is_empty()) {
				_checked({}, error);
			}
		} else {
			set_process_internal(true);
		}
		return;
	}
	Dictionary result;
	result["action"] = action;
	const String error = test ? String("Expected project_scan.") : build(action, p_arguments, result);
	result["ok"] = error.is_empty();
	p_done.call(result, error);
}
