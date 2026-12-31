/**************************************************************************/
/*  rust_project.cpp                                                      */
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

#include "rust_project.h"

#include "core/config/engine.h"
#include "core/config/project_settings.h"
#include "core/extension/gdextension_manager.h"
#include "core/io/dir_access.h"
#include "core/io/file_access.h"
#include "core/object/callable_mp.h"
#include "core/object/class_db.h"
#include "core/object/script_language.h"
#include "core/os/os.h"
#include "editor/editor_interface.h"
#include "scene/main/node.h"

namespace RustProject {

static constexpr const char *MANIFEST = "res://rust/Cargo.toml";
static constexpr const char *LIB_RS = "res://rust/src/lib.rs";
static constexpr const char *CARGO_CONFIG = "res://rust/.cargo/config.toml";
static constexpr const char *MARKER = "res://rust/.gdignore";
static constexpr const char *MARKER_TEXT = "# Godot Rust project v1";
static constexpr const char *BIN_DIR = "res://rust_bin";

#if defined(WINDOWS_ENABLED)
static constexpr const char *LIB_NAME = "godot_game.dll";
static constexpr const char *PLATFORM_TAG = "windows";
#elif defined(MACOS_ENABLED)
static constexpr const char *LIB_NAME = "libgodot_game.dylib";
static constexpr const char *PLATFORM_TAG = "macos";
#else
static constexpr const char *LIB_NAME = "libgodot_game.so";
static constexpr const char *PLATFORM_TAG = "linux";
#endif

static constexpr const char *CARGO_TEMPLATE = R"rust([package]
name = "godot_game"
version = "0.1.0"
edition = "2024"
publish = false

[lib]
name = "godot_game"
crate-type = ["cdylib", "rlib"]

[dependencies]
godot = { version = "=0.5.6", features = ["api-custom-json"%s] }

[profile.dev]
debug = 0

[workspace]
)rust";

static constexpr const char *CONFIG_TEMPLATE = R"rust([build]
target-dir = "../.godot/rust/target"

[env]
GDRUST_GODOT_API_JSON = { value = "../.godot/rust/extension_api.json", relative = true }
GDRUST_GODOT_INTERFACE_JSON = { value = "../.godot/rust/gdextension_interface.json", relative = true }
)rust";

static constexpr const char *LIB_TEMPLATE = R"rust(use godot::prelude::*;

struct GameExtension;

#[gdextension(entry_symbol = gdext_rust_init)]
unsafe impl ExtensionLibrary for GameExtension {}

)rust";

static constexpr const char *NODE_TEMPLATE = R"rust(use godot::classes::Input;
use godot::prelude::*;

#[derive(GodotClass)]
#[class(base=Node3D)]
pub struct $CLASS {
    #[export]
    speed: real,
    base: Base<Node3D>,
}

fn displacement(input: Vector2, speed: real, delta: f64) -> Vector3 {
    Vector3::new(input.x, 0.0, input.y) * (speed * delta as real)
}

#[godot_api]
impl INode3D for $CLASS {
    fn init(base: Base<Node3D>) -> Self {
        Self { speed: 5.0, base }
    }

    fn physics_process(&mut self, delta: f64) {
        let input = Input::singleton().get_vector("ui_left", "ui_right", "ui_up", "ui_down");
        let offset = displacement(input, self.speed, delta);
        let position = self.base().get_position();
        self.base_mut().set_position(position + offset);
    }
}

#[godot_api]
impl $CLASS {
    #[func]
    pub fn reset_position(&mut self) {
        self.base_mut().set_position(Vector3::ZERO);
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn movement_scales_with_time_and_preserves_height() {
        let input = Vector2::new(0.5, -0.5);
        let step = displacement(input, 8.0, 0.25);
        assert_eq!(step, Vector3::new(1.0, 0.0, -1.0));
        assert_eq!(step + step, displacement(input, 8.0, 0.5));
        assert_eq!(displacement(Vector2::ZERO, 8.0, 1.0), Vector3::ZERO);
    }
}
)rust";

static constexpr const char *SCRIPT_TEMPLATE = R"rust(use godot::classes::{I$BASE, $BASE};
use godot::prelude::*;

#[derive(GodotClass)]
#[class(base=$BASE, init)]
pub struct $CLASS {
    base: Base<$BASE>,
}

#[godot_api]
impl I$BASE for $CLASS {
    fn ready(&mut self) {
        godot_print!("$CLASS ready");
    }
}
)rust";

static constexpr const char *COUNTDOWN_TEMPLATE = R"rust(use godot::classes::{I$BASE, $BASE};
use godot::prelude::*;

#[derive(GodotClass)]
#[class(base=$BASE, init)]
pub struct $CLASS {
    #[export(range = (0.01, 3600.0, 0.01))]
    #[init(val = 1.0)]
    delay_seconds: f64,
    #[export]
    #[init(val = true)]
    start_on_ready: bool,
    #[export]
    use_physics_ticks: bool,
    remaining: f64,
    base: Base<$BASE>,
}

#[godot_api]
impl $CLASS {
    #[signal]
    fn countdown_finished();

    #[func]
    pub fn start_countdown(&mut self) {
        self.remaining = self.delay_seconds.max(0.01);
        let physics = self.use_physics_ticks;
        self.base_mut().set_process(!physics);
        self.base_mut().set_physics_process(physics);
    }

    #[func]
    pub fn stop_countdown(&mut self) {
        self.remaining = 0.0;
        self.base_mut().set_process(false);
        self.base_mut().set_physics_process(false);
    }

    fn tick(&mut self, delta: f64) {
        self.remaining -= delta;
        if self.remaining <= 0.0 {
            // A receiver may restart the countdown synchronously.
            self.stop_countdown();
            self.signals().countdown_finished().emit();
        }
    }
}

#[godot_api]
impl I$BASE for $CLASS {
    fn enter_tree(&mut self) {
        self.base_mut().request_ready();
    }

    fn ready(&mut self) {
        if self.start_on_ready {
            self.start_countdown();
        } else {
            self.stop_countdown();
        }
    }

    fn process(&mut self, delta: f64) {
        self.tick(delta);
    }

    fn physics_process(&mut self, delta: f64) {
        self.tick(delta);
    }

    fn exit_tree(&mut self) {
        self.stop_countdown();
    }
}
)rust";

static bool editor_active() {
	return Engine::get_singleton()->is_editor_hint() && !Engine::get_singleton()->is_recovery_mode_hint();
}

// All callers supply fixed project paths or validated single filename components.
static bool safe_path(const String &p_path) {
	Ref<DirAccess> dir = DirAccess::create(DirAccess::ACCESS_RESOURCES);
	String path = "res://";
	for (const String &part : p_path.trim_prefix("res://").split("/")) {
		path = path.path_join(part);
		if (dir->is_link(path)) {
			return false;
		}
	}
	return true;
}

bool is_source_file(const String &p_path) {
	if (!p_path.begins_with("res://rust/") || (p_path.get_extension() != "rs" && p_path != MANIFEST && p_path != CARGO_CONFIG)) {
		return false;
	}
	return p_path == p_path.simplify_path() && safe_path(p_path) && FileAccess::exists(p_path);
}

bool is_script_path(const String &p_path) {
	if (!p_path.begins_with("res://") || p_path.get_extension() != "rs" || p_path != p_path.simplify_path() || p_path.contains("\\")) {
		return false;
	}
	for (const String &part : p_path.trim_prefix("res://").split("/")) {
		if (part.begins_with(".") || part == "target" || !part.is_valid_filename()) {
			return false;
		}
	}
	return safe_path(p_path);
}

bool is_editor_tool(const String &p_path) {
	return p_path.begins_with("res://rust/tools/") && is_script_path(p_path);
}

static bool vacant(const String &p_path) {
	return safe_path(p_path) && !FileAccess::exists(p_path) && !DirAccess::dir_exists_absolute(p_path);
}

static String unique_suffix() {
	return itos(OS::get_singleton()->get_process_id()) + "_" + itos(OS::get_singleton()->get_ticks_usec());
}

static bool write_text(const String &p_path, const String &p_text, String &r_error) {
	const String temp = p_path + "." + unique_suffix() + ".tmp";
	if (!vacant(temp) || !safe_path(p_path)) {
		r_error = vformat("Unsafe Rust project path: %s.", p_path);
		return false;
	}
	Ref<FileAccess> file = FileAccess::open(temp, FileAccess::WRITE_READ);
	if (file.is_valid()) {
		const bool written = file->store_string(p_text);
		file->flush();
		const Error err = file->get_error();
		file->close();
		if (written && err == OK && DirAccess::rename_absolute(temp, p_path) == OK) {
			return true;
		}
		DirAccess::remove_absolute(temp);
	}
	r_error = vformat("Could not save %s.", p_path);
	return false;
}

// Reject invalid UTF-8 or partial reads rather than rewriting a truncated source or extension list.
static bool read_text(const String &p_path, String &r_text, String &r_error) {
	Ref<FileAccess> file = FileAccess::open(p_path, FileAccess::READ);
	if (file.is_valid()) {
		r_text = file->get_as_utf8_string();
		if (uint64_t(r_text.utf8().length()) == file->get_length()) {
			return true;
		}
	}
	r_error = vformat("Cannot safely read %s as UTF-8.", p_path);
	return false;
}

bool is_valid_class_name(const String &p_class) {
	return !p_class.is_empty() && p_class.length() <= 64 && p_class[0] >= 'A' && p_class[0] <= 'Z' && p_class != "Self" && p_class.is_valid_ascii_identifier();
}

String artifact_path(bool p_debug) {
	return String("res://.godot/rust/target/").path_join(p_debug ? "debug" : "release").path_join(LIB_NAME);
}

static bool has_marker() {
	if (!FileAccess::exists(MARKER) || !safe_path(MARKER)) {
		return false;
	}
	Ref<FileAccess> marker = FileAccess::open(MARKER, FileAccess::READ);
	return marker.is_valid() && marker->get_line() == MARKER_TEXT;
}

bool is_managed() {
	if (has_marker()) {
		return true;
	}
	// Missing sources must not silently turn a previous editor build into a release.
	if (!FileAccess::exists(EXTENSION) || !safe_path(EXTENSION)) {
		return false;
	}
	Ref<FileAccess> file = FileAccess::open(EXTENSION, FileAccess::READ);
	return file.is_valid() && file->get_line() == "; Managed by Godot Rust";
}

bool exists() {
	return has_marker() && safe_path(MANIFEST) && FileAccess::exists(MANIFEST) && safe_path(LIB_RS) && FileAccess::exists(LIB_RS) &&
			safe_path(CARGO_CONFIG) && safe_path("res://rust/.cargo/config") && safe_path("res://rust/Cargo.lock") && safe_path(artifact_path());
}

String last_artifact() {
	const String path = artifact_path();
	return exists() && FileAccess::exists(path) ? path : String();
}

static Ref<GDExtension> loaded_extension() {
	GDExtensionManager *manager = GDExtensionManager::get_singleton();
	return manager->is_extension_loaded(EXTENSION) ? manager->get_extension(EXTENSION) : Ref<GDExtension>();
}

bool is_loaded() {
	const Ref<GDExtension> extension = loaded_extension();
	return extension.is_valid() && extension->is_library_open();
}

Dictionary status() {
	const Ref<GDExtension> extension = loaded_extension();
	const bool loaded = extension.is_valid() && extension->is_library_open();
	PackedStringArray names;
	if (loaded) {
		List<StringName> classes;
		ClassDB::get_extension_class_list(extension, &classes);
		for (const StringName &name : classes) {
			names.push_back(name);
		}
		names.sort();
	}
	Dictionary result;
	result["ok"] = true;
	const bool managed = exists();
	result["exists"] = managed;
	result["manifest"] = MANIFEST;
	result["extension"] = EXTENSION;
	result["loaded"] = loaded;
	result["reloadable"] = loaded && extension->is_reloadable();
	const String artifact = artifact_path();
	result["artifact"] = managed && FileAccess::exists(artifact) ? artifact : String();
	result["classes"] = names;
	return result;
}

static bool class_name_taken(const String &p_class) {
	if (ClassDB::class_exists(p_class) || ScriptServer::is_global_class(p_class) || ProjectSettings::get_singleton()->has_autoload(p_class)) {
		return true;
	}
	for (int type = Variant::NIL; type < Variant::VARIANT_MAX; type++) {
		if (Variant::get_type_name(Variant::Type(type)) == p_class) {
			return true;
		}
	}
	return p_class == "Base" || p_class == "INode3D" || p_class == "GodotClass" || p_class == "GameExtension" || p_class == "Variant";
}

static String module_name(const String &p_class) {
	// Prefix module names so classes like Type or Match don't generate Rust keywords.
	return "node_" + p_class.to_snake_case();
}

String node_source(const String &p_class) {
	if (!is_valid_class_name(p_class) || !exists()) {
		return {};
	}
	const String path = "res://rust/src/" + module_name(p_class) + ".rs";
	return safe_path(path) && FileAccess::exists(path) ? path : String();
}

static String cargo_manifest() {
#ifdef REAL_T_IS_DOUBLE
	return vformat(CARGO_TEMPLATE, ", \"double-precision\"");
#else
	return vformat(CARGO_TEMPLATE, "");
#endif
}

static Dictionary generate(const String &p_class, const String &p_base, bool p_countdown, bool p_create, String &r_error) {
	r_error = String();
	if (!editor_active()) {
		r_error = "Rust projects require an active editor outside recovery mode.";
		return {};
	}
	if (!is_valid_class_name(p_class)) {
		r_error = "Use an uppercase ASCII letter followed by up to 63 ASCII letters, digits or underscores. Self is reserved.";
		return {};
	}
	if (class_name_taken(p_class)) {
		r_error = vformat("The name %s conflicts with an existing class or a reserved type.", p_class);
		return {};
	}

	const String module = module_name(p_class);
	const String source = "res://rust/src/" + module + ".rs";
	const String declaration = "mod " + module + ";\n";
	String node;
	if (p_base.is_empty()) {
		node = String(NODE_TEMPLATE).replace("$CLASS", p_class);
	} else {
		if (!p_base.is_valid_ascii_identifier() || !ClassDB::class_exists(p_base) || ClassDB::get_api_type(p_base) != ClassDB::API_CORE ||
				!ClassDB::is_parent_class(p_base, "Node") || !ClassDB::can_instantiate(p_base)) {
			r_error = vformat("Expected an instantiable built-in node class, got '%s'.", p_base);
			return {};
		}
		// godot-rust uses PascalCase for acronyms, retaining the 2D/3D suffixes.
		const String base = p_base.to_pascal_case().replace("2d", "2D").replace("3d", "3D");
		if (p_class == base || p_class == "I" + base) {
			r_error = "Choose a name distinct from the Rust base class and its interface.";
			return {};
		}
		node = String(p_countdown ? COUNTDOWN_TEMPLATE : SCRIPT_TEMPLATE).replace("$BASE", base).replace("$CLASS", p_class);
	}
	if (p_create) {
		if (!vacant("res://rust") || !vacant(EXTENSION) || !vacant(BIN_DIR) || !safe_path("res://.godot/rust/target/debug") || loaded_extension().is_valid()) {
			r_error = "Cannot create a Rust project over existing rust/, rust_bin/, rust_game.gdextension, or linked work directories.";
			return {};
		}
		const String manifest = cargo_manifest();
		const String staging = "res://.rust_" + unique_suffix();
		if (!vacant(staging) || DirAccess::make_dir_absolute(staging) != OK) {
			r_error = "Cannot create the Rust project directory.";
			return {};
		}
		const String staged_source = staging.path_join("src").path_join(source.get_file());
		if (DirAccess::make_dir_absolute(staging.path_join("src")) != OK || DirAccess::make_dir_absolute(staging.path_join(".cargo")) != OK ||
				!write_text(staging.path_join(".gdignore"), String(MARKER_TEXT) + "\n", r_error) ||
				!write_text(staging.path_join("Cargo.toml"), manifest, r_error) ||
				!write_text(staging.path_join(".cargo/config.toml"), CONFIG_TEMPLATE, r_error) ||
				!write_text(staged_source, node, r_error) || !write_text(staging.path_join("src/lib.rs"), LIB_TEMPLATE + declaration, r_error) ||
				!vacant("res://rust") || DirAccess::rename_absolute(staging, "res://rust") != OK) {
			DirAccess::remove_absolute(staged_source);
			for (const char *file : { "src/lib.rs", "src", ".cargo/config.toml", ".cargo", "Cargo.toml", ".gdignore" }) {
				DirAccess::remove_absolute(staging.path_join(file));
			}
			DirAccess::remove_absolute(staging);
			if (r_error.is_empty()) {
				r_error = "Cannot install the Rust project directory.";
			}
			return {};
		}
	} else {
		if (!exists() || !vacant(source) || !vacant(source.get_basename())) {
			r_error = "A managed Rust project and an unused, unlinked module path are required.";
			return {};
		}
		String lib;
		if (!read_text(LIB_RS, lib, r_error)) {
			return {};
		}
		if (lib.contains("mod " + module + ";") || lib.contains("struct " + p_class + " ")) {
			r_error = vformat("%s already declares this class or module.", LIB_RS);
			return {};
		}
		if (!write_text(source, node, r_error)) {
			return {};
		}
		if (!write_text(LIB_RS, lib + (lib.ends_with("\n") ? "" : "\n") + declaration, r_error)) {
			DirAccess::remove_absolute(source);
			return {};
		}
	}
	Dictionary result = status();
	result["class_name"] = p_class;
	result["source"] = source;
	return result;
}

Dictionary create(const String &p_class, String &r_error, const String &p_base, bool p_countdown) {
	return generate(p_class.is_empty() ? "RustPlayer" : p_class, p_base, p_countdown, true, r_error);
}

Dictionary add_node(const String &p_class, String &r_error, const String &p_base, bool p_countdown) {
	return generate(p_class, p_base, p_countdown, false, r_error);
}

static void collect_instances(Node *p_root, Node *p_node, HashMap<StringName, PackedStringArray> &r_instances) {
	PackedStringArray *paths = r_instances.getptr(p_node->get_class_name());
	if (paths) {
		paths->push_back(String(p_root->get_path_to(p_node)));
	}
	for (int i = 0; i < p_node->get_child_count(); i++) {
		collect_instances(p_root, p_node->get_child(i), r_instances);
	}
}

Dictionary inspect(const String &p_class, String &r_error) {
	r_error = String();
	Dictionary result = status();
	const PackedStringArray names = result["classes"];
	HashMap<StringName, PackedStringArray> instances;
	for (const String &name : names) {
		if (p_class.is_empty() || name == p_class) {
			instances.insert(name, PackedStringArray());
		}
	}
	if (!p_class.is_empty() && instances.is_empty()) {
		r_error = vformat("%s is not registered by the loaded Rust extension.", p_class);
		return {};
	}
	Node *root = EditorInterface::get_singleton()->get_edited_scene_root();
	if (root && !instances.is_empty()) {
		collect_instances(root, root, instances);
	}
	Array classes;
	for (const KeyValue<StringName, PackedStringArray> &entry : instances) {
		List<PropertyInfo> properties;
		ClassDB::get_property_list(entry.key, &properties, true);
		Array property_data;
		for (const PropertyInfo &property : properties) {
			property_data.push_back(Dictionary(property));
		}
		List<MethodInfo> methods;
		ClassDB::get_method_list(entry.key, &methods, true);
		Array method_data;
		for (const MethodInfo &method : methods) {
			method_data.push_back(Dictionary(method));
		}
		Dictionary data;
		data["name"] = String(entry.key);
		data["base"] = String(ClassDB::get_parent_class(entry.key));
		data["properties"] = property_data;
		data["methods"] = method_data;
		List<MethodInfo> signals;
		ClassDB::get_signal_list(entry.key, &signals, true);
		Array signal_data;
		for (const MethodInfo &signal : signals) {
			signal_data.push_back(Dictionary(signal));
		}
		data["signals"] = signal_data;
		data["instances"] = entry.value;
		classes.push_back(data);
	}
	result["classes"] = classes;
	return result;
}

static String extension_config(const String &p_library, bool p_reloadable = true) {
	return vformat("; Managed by Godot Rust\n[configuration]\nentry_symbol = \"gdext_rust_init\"\ncompatibility_minimum = \"4.8\"\nreloadable = %s\n\n[libraries]\n%s = \"%s\"\n", p_reloadable ? "true" : "false", PLATFORM_TAG, p_library);
}

String export_config() {
	return extension_config(String("res://") + LIB_NAME, false);
}

String open_editor_tool(String &r_error) {
	const String path = "res://rust/tools/editor.rs";
	if (!exists() || !is_editor_tool(path) || DirAccess::make_dir_recursive_absolute(path.get_base_dir()) != OK) {
		r_error = "Create a managed Rust project first. The tools folder must not be linked.";
		return {};
	}
	if (!FileAccess::exists(path) && !write_text(path, R"rust(// Run File: root is Option<Gd<Node>>. Return a Variant.
let count = root.as_ref().map(|node| node.get_child_count()).unwrap_or(0);
godot_print!("Scene children: {}", count);
count.to_variant()
)rust", r_error)) {
		return {};
	}
	return path;
}

// One private crate per editor process. Share the bindings cache, never the game's
// manifest, library, tracked modules or extension list.
static String tool_name() {
	return "godot_editor_task_" + itos(OS::get_singleton()->get_process_id());
}

static String tool_folder() {
	return String("res://.godot/rust/").path_join(tool_name());
}

String prepare_editor_tool(const String &p_code) {
	const String folder = tool_folder();
	const String source = folder.path_join("src");
	if (!safe_path(source) || DirAccess::make_dir_recursive_absolute(source) != OK) {
		return "Cannot create an unlinked Rust editor tool directory.";
	}
	const String module = String(LIB_TEMPLATE) + R"rust(#[allow(unused_imports)]
use godot::classes::{EditorInterface, Node};

#[derive(GodotClass)]
#[class(tool, init, base=RefCounted)]
struct GodotRustEditorTask { base: Base<RefCounted> }

#[godot_api]
impl GodotRustEditorTask {
    #[func]
    #[allow(unused_variables)]
    fn run(&self, root: Option<Gd<Node>>) -> Variant {
        include!("task.rs")
    }
}
)rust";
	String error;
	if (!write_text(folder.path_join("Cargo.toml"), cargo_manifest().replace("godot_game", tool_name()), error) ||
			!write_text(source.path_join("lib.rs"), module, error) ||
			!write_text(source.path_join("task.rs"), "{\n" + p_code + "\n}\n", error)) {
		return error;
	}
	return {};
}

Variant run_editor_tool(const String &p_artifact, String &r_error) {
	const String expected = artifact_path().replace("godot_game", tool_name());
	if (!editor_active() || expected != p_artifact || !safe_path(expected) || !FileAccess::exists(expected)) {
		r_error = "Expected the newly compiled Rust editor tool library.";
		return {};
	}
	const String descriptor = tool_folder().path_join("tool.gdextension");
	GDExtensionManager *manager = GDExtensionManager::get_singleton();
	const bool reload = manager->is_extension_loaded(descriptor);
	if (!reload && ClassDB::class_exists("GodotRustEditorTask")) {
		r_error = "GodotRustEditorTask is reserved for editor tools.";
		return {};
	}
	// The editor watches the loaded DLL for changes on focus. Never point it at
	// Cargo's output: a cancelled or disconnected request must not hot-load.
	const String library = tool_folder().path_join(String(LIB_NAME).replace("godot_game", "active"));
	const String temp = library + "." + unique_suffix() + ".tmp";
	if (!safe_path(library) || !vacant(temp)) {
		r_error = "Unsafe Rust editor library path.";
		return {};
	}
	if (!reload && !write_text(descriptor, extension_config(library), r_error)) {
		return {};
	}
	if (DirAccess::copy_absolute(expected, temp) != OK || DirAccess::rename_absolute(temp, library) != OK) {
		DirAccess::remove_absolute(temp);
		r_error = "Could not stage the approved Rust editor library.";
		return {};
	}
	const auto status = reload ? manager->reload_extension(descriptor) : manager->load_extension(descriptor);
	if (status != GDExtensionManager::LOAD_STATUS_OK || !ClassDB::can_instantiate("GodotRustEditorTask")) {
		r_error = "Could not load the Rust editor tool. Enable extension reloading and check the Output panel.";
		return {};
	}
	Ref<RefCounted> runner = Object::cast_to<RefCounted>(ClassDB::instantiate("GodotRustEditorTask"));
	if (runner.is_null()) {
		r_error = "The Rust editor tool class must extend RefCounted.";
		return {};
	}
	const Variant root = EditorInterface::get_singleton()->get_edited_scene_root();
	const Variant *args[] = { &root };
	Callable::CallError error;
	const Variant value = runner->callp(SNAME("run"), args, 1, error);
	if (error.error != Callable::CallError::CALL_OK) {
		r_error = Variant::get_call_error_text(runner.ptr(), SNAME("run"), args, 1, error);
	}
	return value;
}

static String version_prefix() {
	return String(BIN_DIR).path_join(String(LIB_NAME).get_basename()) + "_";
}

// Never overwrite a hand-authored descriptor or use it to delete arbitrary files.
static String managed_library(const String &p_config) {
	const String library = p_config.get_slice("\"", 5);
	const String prefix = version_prefix();
	const String suffix = "." + String(LIB_NAME).get_extension();
	if (!library.begins_with(prefix) || !library.ends_with(suffix) || extension_config(library) != p_config) {
		return String();
	}
	const String version = library.trim_prefix(prefix).trim_suffix(suffix);
	if (version.get_slice_count("_") != 2 || !version.get_slice("_", 0).is_valid_int() || !version.get_slice("_", 1).is_valid_int()) {
		return String();
	}
	return library;
}

String validate_export(bool p_debug) {
	if (!exists() || !safe_path(artifact_path(p_debug)) || !safe_path(EXTENSION)) {
		return "Incomplete or linked Rust project. Check rust/, rust_game.gdextension and .godot/rust/target.";
	}
	if (FileAccess::exists(EXTENSION)) {
		String config;
		String error;
		if (!read_text(EXTENSION, config, error)) {
			return error;
		}
		if (managed_library(config).is_empty()) {
			return "Cannot export a modified or unmanaged rust_game.gdextension.";
		}
	}
	return {};
}

String register_export_classes(bool p_debug) {
	if (is_loaded()) {
		return {};
	}
	// Scene conversion instantiates native classes. A clean command-line checkout
	// has no editor descriptor; register its freshly built library for this process
	// only. Keep it loaded until shutdown, as converted scenes may still be alive.
	const String descriptor = "res://.godot/rust/export_" + unique_suffix() + ".gdextension";
	String error;
	if (!vacant(descriptor)) {
		return "Cannot create a temporary Rust export descriptor.";
	}
	if (!write_text(descriptor, extension_config(artifact_path(p_debug), false), error)) {
		return error;
	}
	const GDExtensionManager::LoadStatus status = GDExtensionManager::get_singleton()->load_extension(descriptor);
	if (DirAccess::remove_absolute(descriptor) != OK) {
		return "Cannot remove temporary Rust export descriptor: " + descriptor;
	}
	if (status != GDExtensionManager::LOAD_STATUS_OK) {
		return vformat("Cannot register Rust classes for scene conversion (status %d).", int(status));
	}
	return {};
}

static void notify_reloaded() {
	GDExtensionManager::get_singleton()->emit_signal("extensions_reloaded");
	for (int i = 0; i < ScriptServer::get_language_count(); i++) {
		callable_mp(ScriptServer::get_language(i), &ScriptLanguage::reload_all_scripts).call_deferred();
	}
}

static bool restore_file(const String &p_path, bool p_existed, const String &p_previous, String &r_error) {
	String error;
	if (p_existed ? !write_text(p_path, p_previous, error) : DirAccess::remove_absolute(p_path) != OK) {
		r_error += vformat(" Could not restore %s.", p_path);
		return false;
	}
	return true;
}

Dictionary deploy(const String &p_artifact, String &r_error) {
	r_error = String();
	const String artifact = artifact_path();
	if (!editor_active() || (p_artifact != artifact && p_artifact != ProjectSettings::get_singleton()->globalize_path(artifact)) || last_artifact().is_empty()) {
		r_error = "Build the managed Rust project first. Only its unlinked debug library can be deployed in the editor.";
		return {};
	}
	const String list_path = GDExtension::get_extension_list_config_file();
	if (!safe_path(BIN_DIR) || !safe_path(EXTENSION) || !safe_path(list_path)) {
		r_error = "Rust deployment paths must not contain symbolic links.";
		return {};
	}
	const Ref<GDExtension> extension = loaded_extension();
	const bool reload = extension.is_valid();
	const bool had_config = FileAccess::exists(EXTENSION);
	String old_config;
	String previous;
	if (had_config) {
		if (!read_text(EXTENSION, old_config, r_error)) {
			return {};
		}
		previous = managed_library(old_config);
		if (previous.is_empty() || !safe_path(previous)) {
			r_error = "Refusing to replace a modified, unmanaged or linked Rust extension.";
			return {};
		}
	} else if (reload || !vacant(EXTENSION)) {
		r_error = "Cannot safely replace the current Rust extension.";
		return {};
	}

	const bool had_list = FileAccess::exists(list_path);
	String old_list;
	if (had_list && !read_text(list_path, old_list, r_error)) {
		return {};
	}
	bool listed = false;
	for (const String &line : old_list.split("\n", false)) {
		if (line.strip_edges() == EXTENSION) {
			listed = true;
			break;
		}
	}
	const String hash = FileAccess::get_sha256(artifact);
	if (hash.is_empty()) {
		r_error = "Cannot read the Rust build artifact.";
		return {};
	}
	const bool unchanged = reload && extension->is_library_open() && !extension->has_library_changed() && FileAccess::exists(previous) && hash == FileAccess::get_sha256(previous);
	String library = previous;
	if (!unchanged) {
		if (reload && (!extension->is_reloadable() || !Engine::get_singleton()->is_extension_reloading_enabled())) {
			r_error = "The Rust extension cannot be hot-reloaded. Enable extension reloading and restart the editor.";
			return {};
		}
		library = version_prefix() + unique_suffix() + "." + String(LIB_NAME).get_extension();
		if ((!DirAccess::dir_exists_absolute(BIN_DIR) && DirAccess::make_dir_absolute(BIN_DIR) != OK) || !vacant(library)) {
			r_error = "Cannot create a fresh Rust library path.";
			return {};
		}
		if (DirAccess::copy_absolute(artifact, library) != OK || FileAccess::get_sha256(library) != hash) {
			DirAccess::remove_absolute(library);
			r_error = "Could not copy the Rust library intact.";
			return {};
		}
		if (!write_text(EXTENSION, extension_config(library), r_error)) {
			DirAccess::remove_absolute(library);
			return {};
		}
	}

	// A manual load makes ensure_extensions_loaded() see no additions. Persist discovery
	// ourselves, retaining even entries not currently loaded by this editor session.
	if (!listed && !write_text(list_path, old_list + (old_list.is_empty() || old_list.ends_with("\n") ? "" : "\n") + EXTENSION + "\n", r_error)) {
		if (!unchanged && restore_file(EXTENSION, had_config, old_config, r_error)) {
			DirAccess::remove_absolute(library);
		}
		return {};
	}
	if (!unchanged) {
		GDExtensionManager *manager = GDExtensionManager::get_singleton();
		const GDExtensionManager::LoadStatus load_status = reload ? manager->reload_extension(EXTENSION) : manager->load_extension(EXTENSION);
		if (load_status != GDExtensionManager::LOAD_STATUS_OK) {
			r_error = vformat("Rust extension load failed (status %d).", int(load_status));
			if (!listed) {
				restore_file(list_path, had_list, old_list, r_error);
			}
			if (restore_file(EXTENSION, had_config, old_config, r_error)) {
				if (reload) {
					if (load_status == GDExtensionManager::LOAD_STATUS_NEEDS_RESTART || manager->reload_extension(EXTENSION) != GDExtensionManager::LOAD_STATUS_OK) {
						r_error += " Restart the editor to recover the previous library.";
					} else {
						notify_reloaded();
					}
				}
				DirAccess::remove_absolute(library);
			}
			return {};
		}
		notify_reloaded();
		if (!previous.is_empty() && FileAccess::exists(previous) && DirAccess::remove_absolute(previous) != OK) {
			WARN_PRINT(vformat("Could not remove the previous Rust library %s.", previous));
		}
	}
	Dictionary result = inspect(String(), r_error);
	result["library"] = library;
	result["reloaded"] = reload && !unchanged;
	result["unchanged"] = unchanged;
	return result;
}

} // namespace RustProject
