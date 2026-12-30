#include "surface_assets.h"

#include "core/io/dir_access.h"
#include "core/io/file_access.h"
#include "core/io/image.h"
#include "core/io/resource_saver.h"
#include "editor/editor_undo_redo_manager.h"
#include "scene/3d/camera_3d.h"
#include "scene/3d/mesh_instance_3d.h"
#include "scene/property_utils.h"
#include "scene/resources/image_texture.h"
#include "scene/resources/material.h"
#include "scene/resources/shader.h"

namespace {

// RGBH is already linear. Compatibility alone expects sRGB from the spatial shader.
constexpr const char *SURFACE_SHADER = R"(shader_type spatial;
render_mode unshaded, fog_disabled;

uniform sampler2D baked_atlas : filter_linear, repeat_disable;
uniform vec4 uv_rect;

void fragment() {
	vec3 color = texture(baked_atlas, uv_rect.xy + UV2 * uv_rect.zw).rgb;
	if (OUTPUT_IS_SRGB) {
		color = mix(1.055 * pow(max(color, vec3(0.0)), vec3(1.0 / 2.4)) - 0.055,
				12.92 * color, lessThan(color, vec3(0.0031308)));
	}
	ALBEDO = color;
}
)";

// Keep references in the edited scene, not paths: unsaved built-in materials and
// null overrides (which fall through to the shared mesh) must both round-trip.
enum MaterialSlot {
	OVERRIDE,
	OVERLAY,
	FIRST_SURFACE,
};

Array capture_materials(MeshInstance3D *p_mesh) {
	Array materials;
	materials.resize(FIRST_SURFACE + p_mesh->get_surface_override_material_count());
	materials[OVERRIDE] = p_mesh->get_material_override();
	materials[OVERLAY] = p_mesh->get_material_overlay();
	for (int i = 0; i < p_mesh->get_surface_override_material_count(); i++) {
		materials[FIRST_SURFACE + i] = p_mesh->get_surface_override_material(i);
	}
	return materials;
}

void record_materials(EditorUndoRedoManager *p_undo, MeshInstance3D *p_mesh, const Array &p_before, const Array &p_after, const Variant &p_backup) {
	const StringName key = SNAME("metadata/_cycles_surface_materials");
	p_undo->add_do_property(p_mesh, key, p_backup);
	p_undo->add_undo_property(p_mesh, key, p_mesh->get(key));
	p_undo->add_do_property(p_mesh, SNAME("material_override"), p_after[OVERRIDE]);
	p_undo->add_undo_property(p_mesh, SNAME("material_override"), p_before[OVERRIDE]);
	p_undo->add_do_property(p_mesh, SNAME("material_overlay"), p_after[OVERLAY]);
	p_undo->add_undo_property(p_mesh, SNAME("material_overlay"), p_before[OVERLAY]);
	for (int i = FIRST_SURFACE; i < p_after.size(); i++) {
		p_undo->add_do_method(p_mesh, SNAME("set_surface_override_material"), i - FIRST_SURFACE, p_after[i]);
		p_undo->add_undo_method(p_mesh, SNAME("set_surface_override_material"), i - FIRST_SURFACE, p_before[i]);
	}
}

String collect_baked(Node *p_root, Node *p_node, Vector<MeshInstance3D *> &r_meshes) {
	MeshInstance3D *mesh = Object::cast_to<MeshInstance3D>(p_node);
	if (mesh && CyclesSurfaceAssets::is_baked(mesh)) {
		const String error = CyclesSurfaceAssets::validate_target(p_root, mesh);
		if (!error.is_empty()) {
			return error;
		}
		const Array materials = mesh->get_meta(SNAME("_cycles_surface_materials"));
		if (materials.size() != FIRST_SURFACE + mesh->get_surface_override_material_count()) {
			return vformat(TTR("The surface count of '%s' changed. Restore its original mesh first."), mesh->get_name());
		}
		for (const Variant &material : materials) {
			if (material.get_type() != Variant::NIL && (material.get_type() != Variant::OBJECT || (!material.is_null() && !Object::cast_to<Material>(material)))) {
				return vformat(TTR("Invalid Cycles material backup on '%s'."), mesh->get_name());
			}
		}
		r_meshes.push_back(mesh);
	}
	for (int i = 0; i < p_node->get_child_count(); i++) {
		const String error = collect_baked(p_root, p_node->get_child(i), r_meshes);
		if (!error.is_empty()) {
			return error;
		}
	}
	return String();
}

} // namespace

String CyclesSurfaceAssets::validate_target(Node *p_root, MeshInstance3D *p_mesh) {
	if (!p_root || !p_mesh || (p_mesh != p_root && !p_root->is_ancestor_of(p_mesh))) {
		return TTR("The surface bake target is no longer in the edited scene.");
	}
	// PackedScene skips the entire subtree at the first non-editable owner.
	for (Node *node = p_mesh; node != p_root; node = node->get_parent()) {
		Node *owner = node->get_owner();
		if (!owner || node->is_internal()) {
			return vformat(TTR("'%s' is not saved in the edited scene. Make it a scene-owned node first."), p_mesh->get_name());
		}
		if (owner != p_root && (!p_root->is_ancestor_of(owner) || !p_root->is_editable_instance(owner))) {
			return vformat(TTR("Enable Editable Children on '%s' to change the materials of '%s' in this scene."), owner->get_name(), p_mesh->get_name());
		}
	}
	return String();
}

bool CyclesSurfaceAssets::is_baked(MeshInstance3D *p_mesh) {
	if (!p_mesh || !p_mesh->has_meta(SNAME("_cycles_surface_materials"))) {
		return false;
	}
	const Variant backup = p_mesh->get_meta(SNAME("_cycles_surface_materials"));
	return backup.get_type() == Variant::ARRAY && !Array(backup).is_empty();
}

String CyclesSurfaceAssets::apply(Node *p_root, const Vector<MeshInstance3D *> &p_nodes, const Vector<int> &p_surfaces, const Vector<Rect2> &p_rects, const Ref<Image> &p_atlas, const String &p_directory, const String &p_mode, Camera3D *p_camera, String &r_saved_path) {
	r_saved_path = String();
	if (p_atlas.is_null() || p_atlas->is_empty() || p_atlas->get_format() != Image::FORMAT_RGBH || p_nodes.is_empty() || p_nodes.size() != p_surfaces.size() || p_nodes.size() != p_rects.size()) {
		return TTR("Invalid Cycles surface atlas or surface mapping.");
	}
	HashMap<MeshInstance3D *, Vector<Rect2>> targets;
	int expected_count = 0;
	for (int i = 0; i < p_nodes.size(); i++) {
		MeshInstance3D *mesh = p_nodes[i];
		Vector<Rect2> &rects = targets[mesh];
		if (rects.is_empty()) {
			const String error = validate_target(p_root, mesh);
			if (!error.is_empty()) {
				return error;
			}
			if (is_baked(mesh)) {
				return vformat(TTR("Restore the original materials on '%s' before baking again."), mesh->get_name());
			}
			rects.resize(mesh->get_surface_override_material_count());
			expected_count += rects.size();
		}
		const int surface = p_surfaces[i];
		const Rect2 &rect = p_rects[i];
		if (surface < 0 || surface >= rects.size() || rects[surface].has_area() || !rect.is_finite() || !rect.has_area() || !Rect2(0, 0, 1, 1).encloses(rect)) {
			return vformat(TTR("Invalid Cycles surface mapping for '%s'."), mesh->get_name());
		}
		rects.write[surface] = rect;
	}
	if (expected_count != p_nodes.size()) {
		return TTR("The mesh surfaces changed during the bake. Bake again.");
	}

	if (!p_directory.begins_with("res://")) {
		return TTR("Choose a surface bake directory inside res://.");
	}
	for (const String &part : p_directory.trim_prefix("res://").split("/", false)) {
		if (!part.is_valid_filename() || part.begins_with(".")) {
			return TTR("Choose a valid, non-hidden surface bake directory inside res://.");
		}
	}
	const Error mkdir_error = DirAccess::make_dir_recursive_absolute(p_directory);
	if (mkdir_error != OK) {
		return vformat(TTR("Could not create %s: %s"), p_directory, error_names[mkdir_error]);
	}

	// Keep the large linear texture external; the shared shader and per-surface
	// materials are subresources saved with the scene. Undo never deletes files.
	const Ref<ImageTexture> atlas = ImageTexture::create_from_image(p_atlas);
	atlas->set_name("Cycles " + p_mode);
	atlas->set_meta(SNAME("cycles_mode"), p_mode);
	if (p_camera) {
		atlas->set_meta(SNAME("cycles_camera"), p_camera->get_path());
		atlas->set_meta(SNAME("cycles_camera_transform"), p_camera->get_camera_transform());
	}
	String path;
	do {
		path = p_directory.path_join("cycles_surface_" + Resource::generate_scene_unique_id() + ".res");
	} while (FileAccess::exists(path) || DirAccess::dir_exists_absolute(path) || ResourceCache::has(path));
	const Error save_error = ResourceSaver::save(atlas, path, ResourceSaver::FLAG_COMPRESS);
	if (save_error != OK) {
		return vformat(TTR("Could not save %s: %s"), path, error_names[save_error]);
	}
	atlas->set_path(path);
	r_saved_path = path;

	Ref<Shader> shader;
	shader.instantiate();
	shader->set_code(SURFACE_SHADER);
	EditorUndoRedoManager *undo = EditorUndoRedoManager::get_singleton();
	undo->create_action(TTR("Apply Cycles Surface Bake"), UndoRedo::MERGE_DISABLE, p_root);
	for (const KeyValue<MeshInstance3D *, Vector<Rect2>> &target : targets) {
		const Array original = capture_materials(target.key);
		Array baked;
		baked.resize(original.size());
		for (int i = 0; i < target.value.size(); i++) {
			const Rect2 &rect = target.value[i];
			Ref<ShaderMaterial> material;
			material.instantiate();
			material->set_shader(shader);
			material->set_shader_parameter(SNAME("baked_atlas"), atlas);
			material->set_shader_parameter(SNAME("uv_rect"), Vector4(rect.position.x, rect.position.y, rect.size.x, rect.size.y));
			baked[FIRST_SURFACE + i] = material;
		}
		record_materials(undo, target.key, original, baked, original);
	}
	undo->commit_action();
	return String();
}

String CyclesSurfaceAssets::restore(Node *p_root) {
	if (!p_root) {
		return TTR("Open a scene to restore Cycles materials.");
	}
	Vector<MeshInstance3D *> meshes;
	const String error = collect_baked(p_root, p_root, meshes);
	if (!error.is_empty()) {
		return error;
	}
	if (meshes.is_empty()) {
		return TTR("No Cycles surface materials to restore in this scene.");
	}
	EditorUndoRedoManager *undo = EditorUndoRedoManager::get_singleton();
	undo->create_action(TTR("Restore Cycles Surface Materials"), UndoRedo::MERGE_DISABLE, p_root);
	for (MeshInstance3D *mesh : meshes) {
		const Array original = mesh->get_meta(SNAME("_cycles_surface_materials"));
		// Removing inherited metadata would bring it back on reload. Mask it
		// locally instead, without modifying the source scene.
		const Variant inherited = PropertyUtils::get_property_default_value(mesh, SNAME("metadata/_cycles_surface_materials"), nullptr, nullptr, false, p_root);
		record_materials(undo, mesh, capture_materials(mesh), original, inherited.get_type() == Variant::ARRAY ? Variant(Array()) : Variant());
	}
	undo->commit_action();
	return String();
}
