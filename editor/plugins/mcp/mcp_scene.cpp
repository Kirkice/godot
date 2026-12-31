/**************************************************************************/
/*  mcp_scene.cpp                                                         */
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

#include "mcp_scene.h"

#include "mcp_service.h"

#include "core/io/file_access.h"
#include "core/io/resource_loader.h"
#include "core/io/resource_uid.h"
#include "core/object/class_db.h"
#include "core/object/script_language.h"
#include "editor/editor_interface.h"
#include "editor/plugins/rust_project.h"
#include "scene/2d/camera_2d.h"
#include "scene/2d/light_2d.h"
#include "scene/2d/sprite_2d.h"
#include "scene/3d/camera_3d.h"
#include "scene/3d/light_3d.h"
#include "scene/3d/mesh_instance_3d.h"
#include "scene/gui/control.h"
#include "scene/resources/3d/primitive_meshes.h"
#include "scene/resources/material.h"
#include "scene/resources/packed_scene.h"
#include "scene/resources/texture.h"

#ifndef PHYSICS_2D_DISABLED
#include "scene/2d/physics/collision_shape_2d.h"
#include "scene/2d/physics/rigid_body_2d.h"
#endif

#ifndef PHYSICS_3D_DISABLED
#include "scene/3d/physics/collision_shape_3d.h"
#include "scene/3d/physics/rigid_body_3d.h"
#include "scene/resources/3d/box_shape_3d.h"
#include "scene/resources/3d/capsule_shape_3d.h"
#include "scene/resources/3d/cylinder_shape_3d.h"
#include "scene/resources/3d/sphere_shape_3d.h"
#endif

namespace {

// SceneState::_parse_node skips whole branches owned by non-editable
// instances. Check ancestors too, even for a locally owned destination.
bool can_store_node(Node *p_root, Node *p_node) {
	for (Node *node = p_node; node; node = node->get_parent()) {
		if (node == p_root) {
			return true;
		}
		Node *owner = node->get_owner();
		if (owner != p_root && !p_root->is_editable_instance(owner)) {
			return false;
		}
	}
	return false;
}

bool can_change_structure(Node *p_root, Node *p_node) {
	if (p_node->get_owner() != p_root) {
		return false;
	}
	const Ref<SceneState> inherited = p_root->get_scene_inherited_state();
	return inherited.is_null() || inherited->find_node_by_path(p_root->get_path_to(p_node)) < 0;
}

Array coordinates(const Vector2 &p_value) {
	return { p_value.x, p_value.y };
}

Array coordinates(const Vector3 &p_value) {
	return { p_value.x, p_value.y, p_value.z };
}

Array rgba(const Color &p_color) {
	return { p_color.r, p_color.g, p_color.b, p_color.a };
}

template <typename T>
Dictionary bounds(const T &p_box) {
	return { { "position", coordinates(p_box.position) }, { "size", coordinates(p_box.size) } };
}

// Detached nodes cannot call Node3D::get_global_transform(). When starting at a
// subtree, compose its ancestors once; descendants reuse their parent's result.
Transform3D world_transform(Node3D *p_node, const Transform3D *p_parent) {
	if (p_node->is_inside_tree()) {
		return p_node->get_global_transform();
	}
	Transform3D transform = p_node->get_transform();
	if (Node3D *parent = p_node->get_parent_node_3d()) {
		transform = (p_parent ? *p_parent : world_transform(parent, nullptr)) * transform;
	}
	if (p_node->is_scale_disabled()) {
		transform.orthonormalize();
	}
	return transform;
}

template <typename RigidBody, typename CollisionObject>
Dictionary physics_info(CollisionObject *p_body) {
	Dictionary result;
	result["collision_layer"] = p_body->get_collision_layer();
	result["collision_mask"] = p_body->get_collision_mask();
	if (RigidBody *rigid = Object::cast_to<RigidBody>(p_body)) {
		result["mass"] = rigid->get_mass();
		result["gravity_scale"] = rigid->get_gravity_scale();
		result["freeze"] = rigid->is_freeze_enabled();
	}
	return result;
}

struct SceneInspection {
	Node *root;
	String scene_path;
	HashSet<String> dependencies;

	void add_dependency(const String &p_path) {
		if (!p_path.begins_with("res://")) {
			return;
		}
		const String file = p_path.get_slice("::", 0);
		if (file != scene_path) {
			dependencies.insert(file);
		}
	}

	Array get_dependencies() {
		// Include file-level references not attached to the inspected subtree,
		// as well as resources collected from unsaved edits during traversal.
		if (scene_path.begins_with("res://") && FileAccess::exists(scene_path)) {
			List<String> saved;
			ResourceLoader::get_dependencies(scene_path, &saved);
			for (const String &entry : saved) {
				if (entry.begins_with("uid://")) {
					ResourceUID *uids = ResourceUID::get_singleton();
					const ResourceUID::ID id = uids->text_to_id(entry.get_slice("::", 0));
					add_dependency(uids->has_id(id) ? uids->get_id_path(id) : entry.get_slice("::", 2));
				} else {
					add_dependency(entry);
				}
			}
		}
		Array paths;
		for (const String &path : dependencies) {
			paths.push_back(path);
		}
		paths.sort();
		return paths;
	}

	Dictionary resource_info(const Resource *p_resource) {
		Dictionary info;
		info["type"] = p_resource->get_class();
		const String path = p_resource->get_path();
		if (path.begins_with("res://")) {
			info["path"] = path;
			add_dependency(path);
		}
		if (!p_resource->get_name().is_empty()) {
			info["name"] = p_resource->get_name();
		}
		return info;
	}

	Dictionary material_info(const Ref<Material> &p_material) {
		Dictionary result = resource_info(p_material.ptr());
		if (const BaseMaterial3D *base = Object::cast_to<BaseMaterial3D>(p_material.ptr())) {
			result["albedo"] = rgba(base->get_albedo());
			result["metallic"] = base->get_metallic();
			result["roughness"] = base->get_roughness();
			const Ref<Texture2D> texture = base->get_texture(BaseMaterial3D::TEXTURE_ALBEDO);
			if (texture.is_valid()) {
				result["albedo_texture"] = resource_info(texture.ptr());
			}
		} else if (const ShaderMaterial *material = Object::cast_to<ShaderMaterial>(p_material.ptr())) {
			const Ref<Shader> shader = material->get_shader();
			if (shader.is_valid()) {
				Dictionary info = resource_info(shader.ptr());
				info["mode"] = int(shader->get_mode());
				List<PropertyInfo> uniforms;
				shader->get_shader_uniform_list(&uniforms);
				Array names;
				for (const PropertyInfo &uniform : uniforms) {
					names.push_back(uniform.name);
				}
				info["uniforms"] = names;
				result["shader"] = info;
			}
		}
		return result;
	}

	Dictionary mesh_info(MeshInstance3D *p_instance, const Ref<Mesh> &p_mesh) {
		Dictionary result = resource_info(p_mesh.ptr());
		const int surfaces = p_mesh->get_surface_count();
		int64_t vertices = 0;
		int64_t indices = 0;
		int64_t triangles = 0;
		Array materials;
		for (int i = 0; i < surfaces; i++) {
			const int vertex_count = p_mesh->surface_get_array_len(i);
			const int index_count = p_mesh->surface_get_array_index_len(i);
			vertices += vertex_count;
			indices += index_count;
			const int elements = index_count > 0 ? index_count : vertex_count;
			const Mesh::PrimitiveType primitive = p_mesh->surface_get_primitive_type(i);
			if (primitive == Mesh::PRIMITIVE_TRIANGLES) {
				triangles += elements / 3;
			} else if (primitive == Mesh::PRIMITIVE_TRIANGLE_STRIP && elements >= 3) {
				triangles += elements - 2;
			}
			const Ref<Material> material = p_instance->get_active_material(i);
			if (material.is_valid()) {
				Dictionary info = material_info(material);
				info["surface"] = i;
				materials.push_back(info);
			}
		}
		result["surface_count"] = surfaces;
		result["vertex_count"] = vertices;
		result["index_count"] = indices;
		result["triangle_count"] = triangles;
		result["materials"] = materials;
		return result;
	}

	void inspect_3d(Node3D *p_node, const Transform3D &p_world, Dictionary &r_result) {
		const Array origin = coordinates(p_world.origin);
		r_result["global_position"] = origin;
		r_result["global_transform"] = Array{ coordinates(p_world.basis.get_column(0)), coordinates(p_world.basis.get_column(1)), coordinates(p_world.basis.get_column(2)), origin };
		r_result["visible"] = p_node->is_visible();
		if (GeometryInstance3D *geometry = Object::cast_to<GeometryInstance3D>(p_node)) {
			const AABB box = geometry->get_aabb();
			r_result["bounds"] = bounds(box);
			r_result["global_bounds"] = bounds(p_world.xform(box));
			if (MeshInstance3D *instance = Object::cast_to<MeshInstance3D>(geometry)) {
				const Ref<Mesh> mesh = instance->get_mesh();
				if (mesh.is_valid()) {
					r_result["mesh"] = mesh_info(instance, mesh);
				}
			} else if (geometry->get_material_override().is_valid()) {
				r_result["material"] = material_info(geometry->get_material_override());
			}
			if (geometry->get_material_overlay().is_valid()) {
				r_result["material_overlay"] = material_info(geometry->get_material_overlay());
			}
		} else if (Light3D *light = Object::cast_to<Light3D>(p_node)) {
			Dictionary info;
			info["color"] = rgba(light->get_color());
			info["energy"] = light->get_param(Light3D::PARAM_ENERGY);
			info["shadow_enabled"] = light->has_shadow();
			if (!Object::cast_to<DirectionalLight3D>(light)) {
				info["range"] = light->get_param(Light3D::PARAM_RANGE);
				info["attenuation"] = light->get_param(Light3D::PARAM_ATTENUATION);
			}
			if (Object::cast_to<SpotLight3D>(light)) {
				info["spot_angle"] = light->get_param(Light3D::PARAM_SPOT_ANGLE);
			}
			r_result["light"] = info;
		} else if (Camera3D *camera = Object::cast_to<Camera3D>(p_node)) {
			Dictionary info;
			info["current"] = camera->is_current();
			info["near"] = camera->get_near();
			info["far"] = camera->get_far();
			info["cull_mask"] = camera->get_cull_mask();
			if (camera->get_projection() == Camera3D::PROJECTION_PERSPECTIVE) {
				info["projection"] = "perspective";
				info["fov"] = camera->get_fov();
			} else {
				info["projection"] = camera->get_projection() == Camera3D::PROJECTION_ORTHOGONAL ? "orthogonal" : "frustum";
				info["size"] = camera->get_size();
			}
			r_result["camera"] = info;
		}
#ifndef PHYSICS_3D_DISABLED
		if (CollisionObject3D *body = Object::cast_to<CollisionObject3D>(p_node)) {
			r_result["physics"] = physics_info<RigidBody3D>(body);
		} else if (CollisionShape3D *collision = Object::cast_to<CollisionShape3D>(p_node)) {
			const Ref<Shape3D> shape = collision->get_shape();
			Dictionary info;
			if (shape.is_valid()) {
				info = resource_info(shape.ptr());
				info["margin"] = shape->get_margin();
				if (BoxShape3D *box = Object::cast_to<BoxShape3D>(shape.ptr())) {
					info["size"] = coordinates(box->get_size());
				} else if (SphereShape3D *sphere = Object::cast_to<SphereShape3D>(shape.ptr())) {
					info["radius"] = sphere->get_radius();
				} else if (CapsuleShape3D *capsule = Object::cast_to<CapsuleShape3D>(shape.ptr())) {
					info["radius"] = capsule->get_radius();
					info["height"] = capsule->get_height();
				} else if (CylinderShape3D *cylinder = Object::cast_to<CylinderShape3D>(shape.ptr())) {
					info["radius"] = cylinder->get_radius();
					info["height"] = cylinder->get_height();
				}
			}
			info["disabled"] = collision->is_disabled();
			r_result["collision_shape"] = info;
		}
#endif
	}

	void inspect_2d(CanvasItem *p_item, Dictionary &r_result) {
		const Transform2D world = p_item->get_global_transform();
		const Array origin = coordinates(world.columns[2]);
		r_result["global_position"] = origin;
		r_result["global_transform"] = Array{ coordinates(world.columns[0]), coordinates(world.columns[1]), origin };
		r_result["visible"] = p_item->is_visible();
		const Ref<Material> material = p_item->get_material();
		if (material.is_valid()) {
			r_result["material"] = material_info(material);
		}
		Rect2 rect;
		if (Sprite2D *sprite = Object::cast_to<Sprite2D>(p_item)) {
			rect = sprite->get_rect();
			const Ref<Texture2D> texture = sprite->get_texture();
			if (texture.is_valid()) {
				r_result["texture"] = resource_info(texture.ptr());
			}
		} else if (Control *control = Object::cast_to<Control>(p_item)) {
			rect.size = control->get_size();
		} else if (Camera2D *camera = Object::cast_to<Camera2D>(p_item)) {
			r_result["camera"] = Dictionary{ { "enabled", camera->is_enabled() }, { "zoom", coordinates(camera->get_zoom()) } };
		} else if (Light2D *light = Object::cast_to<Light2D>(p_item)) {
			r_result["light"] = Dictionary{ { "enabled", light->is_enabled() }, { "color", rgba(light->get_color()) }, { "energy", light->get_energy() }, { "shadow_enabled", light->is_shadow_enabled() } };
		}
#ifndef PHYSICS_2D_DISABLED
		if (CollisionObject2D *body = Object::cast_to<CollisionObject2D>(p_item)) {
			r_result["physics"] = physics_info<RigidBody2D>(body);
		} else if (CollisionShape2D *collision = Object::cast_to<CollisionShape2D>(p_item)) {
			const Ref<Shape2D> shape = collision->get_shape();
			Dictionary info;
			if (shape.is_valid()) {
				info = resource_info(shape.ptr());
				rect = shape->get_rect();
			}
			info["disabled"] = collision->is_disabled();
			r_result["collision_shape"] = info;
		}
#endif
		if (rect != Rect2()) {
			r_result["bounds"] = bounds(rect);
			r_result["global_bounds"] = bounds(world.xform(rect));
		}
	}

	Dictionary inspect(Node *p_node, bool p_recursive, int p_depth = 0, const Transform3D *p_parent = nullptr) {
		Dictionary result;
		result["name"] = p_node->get_name();
		result["type"] = p_node->get_class();
		result["path"] = p_node->is_inside_tree() ? String(p_node->get_path()) : String(p_node->get_name());
		result["node_path"] = String(root->get_path_to(p_node));
		Node *owner = p_node->get_owner();
		result["owner"] = owner ? String(root->get_path_to(owner)) : String();
		if (p_node != root && !p_node->get_scene_file_path().is_empty()) {
			result["instance_scene"] = p_node->get_scene_file_path();
			add_dependency(p_node->get_scene_file_path());
		}
		const Ref<Script> script = p_node->get_script();
		if (script.is_valid()) {
			result["script"] = resource_info(script.ptr());
		}
		const String source = RustProject::node_source(p_node->get_class());
		if (!source.is_empty()) {
			result["rust_source"] = source;
		}
		Transform3D world;
		Node3D *spatial = Object::cast_to<Node3D>(p_node);
		if (spatial) {
			world = world_transform(spatial, p_parent);
			inspect_3d(spatial, world, result);
		} else if (CanvasItem *item = Object::cast_to<CanvasItem>(p_node)) {
			inspect_2d(item, result);
		}
		if (p_recursive) {
			Array children;
			const int count = p_node->get_child_count();
			if (p_depth == 64 && count > 0) {
				result["truncated"] = true;
			} else {
				for (int i = 0; i < count; i++) {
					children.push_back(inspect(p_node->get_child(i), true, p_depth + 1, spatial ? &world : nullptr));
				}
			}
			result["children"] = children;
		}
		return result;
	}
};

} // namespace

Dictionary mcp_inspect_scene(const Dictionary &p_arguments, String &r_error) {
	r_error = String();
	const String scene_path = p_arguments.get("scene_path", "");
	const String node_path = p_arguments.get("node_path", ".");
	if (node_path.is_empty() || node_path.begins_with("/") || node_path.contains(":") || node_path.contains("\\")) {
		r_error = "node_path must be a relative node path within the scene.";
		return {};
	}
	const NodePath path(node_path);
	for (int i = 0; i < path.get_name_count(); i++) {
		if (path.get_name(i) == SNAME("..")) {
			r_error = "node_path cannot traverse parent nodes.";
			return {};
		}
	}

	Node *root = EditorInterface::get_singleton()->get_edited_scene_root();
	const bool live = root && (scene_path.is_empty() || root->get_scene_file_path() == scene_path);
	if (!live) {
		if (scene_path.is_empty()) {
			r_error = "No scene is being edited. Specify scene_path.";
			return {};
		}
		const Ref<PackedScene> packed = ResourceLoader::load(scene_path, "PackedScene", ResourceLoader::CACHE_MODE_IGNORE);
		if (packed.is_null() || !packed->can_instantiate()) {
			r_error = "Scene could not be loaded.";
			return {};
		}
		root = packed->instantiate();
		if (!root) {
			r_error = "Scene could not be instantiated.";
			return {};
		}
	}

	Dictionary result;
	Node *target = root->get_node_or_null(path);
	if (!target || (target != root && !root->is_ancestor_of(target))) {
		r_error = "Scene node path was not found.";
	} else {
		SceneInspection inspection{ root, live ? root->get_scene_file_path() : scene_path, {} };
		result = inspection.inspect(target, p_arguments.get("recursive", false));
		result["scene_path"] = inspection.scene_path;
		result["source"] = live ? "editor" : "disk";
		result["dependencies"] = inspection.get_dependencies();
	}
	if (!live) {
		memdelete(root);
	}
	return result;
}

Dictionary MCPService::_mutate_scene(const Variant &p_id, const String &p_name, const Dictionary &p_args) {
	const bool batch = p_name == "godot.scene.mutate";
	const bool create = p_name == "godot.scene.create";
	const Array operations = batch ? Array(p_args.get("operations", Array())) : Array{ p_args };
	if (operations.is_empty()) {
		return _make_error(p_id, -32602, "At least one scene operation is required.");
	}

	// Work on detached instances. A failed operation must not write an earlier
	// operation in the batch or leave an edited tab half reloaded.
	struct SceneEdits {
		struct Scene {
			String path;
			Node *root;
		};
		HashMap<String, Scene> roots;

		~SceneEdits() {
			for (const KeyValue<String, Scene> &entry : roots) {
				memdelete(entry.value.root);
			}
		}
	} edits;

	Array results;
	for (const Variant &op : operations) {
		if (op.get_type() != Variant::DICTIONARY) {
			return _make_error(p_id, -32602, "Expected a scene operation object.");
		}
		const Dictionary args = op;
		const String requested = p_args.get("scene_path", args.get("scene_path", ""));
		if (!_is_project_path(requested) || requested.get_extension() != "tscn") {
			return _make_error(p_id, -32602, "Expected a project .tscn scene path.");
		}
		const String action = batch ? String(args.get("action", "")) : p_name.get_slice(".", 2);
		if (batch && (action == "create" || action == "attach")) {
			return _make_error(p_id, -32602, "Unsupported scene operation.");
		}

		const String key = _path_key(requested);
		const SceneEdits::Scene *existing = edits.roots.getptr(key);
		const String path = existing ? existing->path : _project_file_path(requested);
		Node *root = existing ? existing->root : nullptr;
		if (!root) {
			const String error = _scene_write_error(path);
			if (!error.is_empty()) {
				return _make_error(p_id, -32040, error);
			}
			if (p_name == "godot.script.attach") {
				const String type = args.get("class_name", "");
				const String source = args.get("script_path", "");
				const String target = args.get("node_path", ".");
				const PackedStringArray classes = RustProject::status()["classes"];
				if (source.is_empty() || !classes.has(type) || RustProject::node_source(type) != source || !ClassDB::can_instantiate(type)) {
					return _make_error(p_id, -32602, "Expected a built Rust node class and its matching project source.");
				}
				// Change only the type in an uncached scene. No constructors, reparenting or lost connections.
				const Ref<PackedScene> packed = ResourceLoader::load(path, "PackedScene", ResourceLoader::CACHE_MODE_IGNORE);
				if (packed.is_null()) {
					return _make_error(p_id, -32033, "Scene could not be loaded.");
				}
				Ref<SceneState> state = packed->get_state();
				for (int i = 0; i < state->get_node_count(); i++) {
					if (String(state->get_node_path(i)).trim_prefix("./") != target.trim_prefix("./")) {
						continue;
					}
					if (state->get_node_type(i) != ClassDB::get_parent_class(type)) {
						return _make_error(p_id, -32602, "Only a local node of the exact Rust base type can be converted.");
					}
					for (int j = 0; j < state->get_node_property_count(i); j++) {
						if (state->get_node_property_name(i, j) == SNAME("script")) {
							return _make_error(p_id, -32602, "Cannot replace an existing script.");
						}
					}
					state->set_node_type(i, type);
					const Dictionary failure = _write_files(p_id, { { path, packed, {} } });
					return failure.is_empty() ? _tool_response(p_id, { { "attached", true }, { "class_name", type }, { "scene_path", path }, { "node_path", target }, { "script_path", source } }) : failure;
				}
				return _make_error(p_id, -32034, "Scene node path was not found.");
			}
			if (create) {
				const String type = args.get("root_type", "Node");
				if (type != "Node" && type != "Node2D" && type != "Node3D" && type != "Control") {
					return _make_error(p_id, -32602, "Invalid scene root type.");
				}
				if (FileAccess::exists(path) && !bool(args.get("allow_overwrite", false))) {
					return _make_error(p_id, -32036, "Scene already exists; set allow_overwrite=true after confirmation.");
				}
				root = Object::cast_to<Node>(ClassDB::instantiate(type));
				if (!root) {
					return _make_error(p_id, -32602, "Scene root could not be instantiated.");
				}
				root->set_name("MCPRoot");
			} else {
				const Ref<PackedScene> packed = ResourceLoader::load(path, "PackedScene", ResourceLoader::CACHE_MODE_IGNORE);
				if (packed.is_valid() && packed->can_instantiate()) {
					root = packed->instantiate(PackedScene::GEN_EDIT_STATE_MAIN);
				}
				if (!root) {
					return _make_error(p_id, -32033, "Scene could not be loaded.");
				}
				root->set_scene_instance_state(Ref<SceneState>());
			}
			edits.roots.insert(key, { path, root });
		}
		Dictionary result;
		if (create) {
			result["created"] = true;
			result["root_type"] = root->get_class();
			result["transaction_active"] = !transaction_id.is_empty();
		} else {
			result = _apply_scene_operation(p_id, root, action, args);
			if (result.has("error")) {
				return result;
			}
		}
		result["scene_path"] = path;
		results.push_back(result);
	}

	Vector<FileWrite> writes;
	for (const KeyValue<String, SceneEdits::Scene> &entry : edits.roots) {
		Ref<PackedScene> packed;
		packed.instantiate();
		if (packed->pack(entry.value.root) != OK) {
			return _make_error(p_id, -32030, "Scene could not be packed: " + entry.value.path);
		}
		writes.push_back({ entry.value.path, packed, {} });
	}
	const Dictionary error = _write_files(p_id, writes);
	if (!error.is_empty()) {
		return error;
	}
	for (const FileWrite &write : writes) {
		_append_audit(p_name, create ? "created" : "updated", write.path);
	}
	if (!batch) {
		return _tool_response(p_id, results[0]);
	}
	return _tool_response(p_id, { { "updated", true }, { "operation_count", results.size() }, { "results", results } });
}

Dictionary MCPService::_apply_scene_operation(const Variant &p_id, Node *p_root, const String &p_action, const Dictionary &p_args) const {
	if (p_action == "add_node" || p_action == "add_3d_node") {
		const bool spatial = p_action == "add_3d_node";
		const String type = p_args.get("node_type", spatial ? "Node3D" : "Node");
		const String name = p_args.get("node_name", spatial ? "MCPNode3D" : "MCPNode");
		const bool approved = spatial ? (type == "Node3D" || type == "MeshInstance3D" || type == "Camera3D" || type == "DirectionalLight3D" || type == "OmniLight3D" || type == "SpotLight3D") :
										(type == "Node" || type == "Node2D" || type == "Node3D" || type == "Control");
		if (!approved || name.is_empty()) {
			return _make_error(p_id, -32602, "Invalid node type or name.");
		}
		const String parent_path = p_args.get("parent_path", ".");
		Node *parent = p_root->get_node_or_null(NodePath(parent_path));
		if (!can_store_node(p_root, parent)) {
			return _make_error(p_id, -32034, "Scene parent is missing or not editable.");
		}
		Node *node = Object::cast_to<Node>(ClassDB::instantiate(type));
		if (!node) {
			return _make_error(p_id, -32602, "Node type could not be instantiated.");
		}
		node->set_name(name);
		parent->add_child(node);
		node->set_owner(p_root);
		return { { "updated", true }, { "node_type", type }, { "node_name", node->get_name() }, { "parent_path", parent_path } };
	}

	const String path = p_args.get("node_path", "");
	if (path.is_empty()) {
		return _make_error(p_id, -32602, "Expected a scene operation and node_path.");
	}
	Node *node = p_root->get_node_or_null(NodePath(path));
	const bool structural = p_action == "remove_node" || p_action == "rename_node" || p_action == "reparent_node";
	if (!can_store_node(p_root, node) || (structural && !can_change_structure(p_root, node))) {
		return _make_error(p_id, -32034, "Node is missing or this operation cannot be saved in the current scene.");
	}
	Dictionary result{ { "updated", true }, { "node_path", path } };
	if (p_action == "remove_node") {
		result["removed_name"] = node->get_name();
		node->get_parent()->remove_child(node);
		memdelete(node);
	} else if (p_action == "rename_node") {
		const String name = p_args.get("new_name", "");
		if (name.is_empty() || name.contains("/")) {
			return _make_error(p_id, -32602, "Invalid node name.");
		}
		result["old_name"] = node->get_name();
		node->set_name(name);
		result["new_name"] = node->get_name();
	} else if (p_action == "reparent_node") {
		const String new_parent_path = p_args.get("new_parent_path", ".");
		Node *parent = p_root->get_node_or_null(NodePath(new_parent_path));
		if (!can_store_node(p_root, parent) || parent == node || node->is_ancestor_of(parent)) {
			return _make_error(p_id, -32034, "Invalid new parent path.");
		}
		// Detached nodes retain their owner when removed from their parent.
		node->set_owner(nullptr);
		node->reparent(parent, false);
		node->set_owner(p_root);
		result["old_path"] = path;
		result["new_parent_path"] = new_parent_path;
	} else if (p_action == "set_transform") {
		const Array position = p_args.get("position", Array());
		const Array rotation = p_args.get("rotation_degrees", Array());
		const Array scale = p_args.get("scale", Array());
		if (position.size() != 3 || rotation.size() != 3 || scale.size() != 3) {
			return _make_error(p_id, -32602, "Transform requires 3-component position, rotation_degrees and scale.");
		}
		Node3D *spatial = Object::cast_to<Node3D>(node);
		if (!spatial) {
			return _make_error(p_id, -32034, "Expected a 3D node.");
		}
		spatial->set_position(Vector3(position[0], position[1], position[2]));
		spatial->set_rotation_degrees(Vector3(rotation[0], rotation[1], rotation[2]));
		spatial->set_scale(Vector3(scale[0], scale[1], scale[2]));
	} else if (p_action == "set_property") {
		const String property = p_args.get("property", "");
		const bool allowed = property == "visible" || property == "omni_range" || property == "spot_range" || property == "spot_angle" || property == "light_energy" || property == "light_color" || property == "shadow_enabled" || property == "current" || property == "fov" || property == "near" || property == "far";
		if (!allowed || !p_args.has("value")) {
			return _make_error(p_id, -32602, "Invalid property or missing value.");
		}
		Variant value = p_args["value"];
		if (property == "light_color" && value.get_type() == Variant::ARRAY) {
			const Array components = value;
			if (components.size() < 3 || components.size() > 4) {
				return _make_error(p_id, -32602, "light_color requires RGB or RGBA components.");
			}
			value = Color(components[0], components[1], components[2], components.size() == 4 ? float(components[3]) : 1.0f);
		}
		bool valid = false;
		node->set(property, value, &valid);
		if (!valid) {
			return _make_error(p_id, -32602, "Invalid property for target node.");
		}
		result["property"] = property;
	} else if (p_action == "set_mesh" || p_action == "set_material") {
		MeshInstance3D *mesh_node = Object::cast_to<MeshInstance3D>(node);
		if (!mesh_node) {
			return _make_error(p_id, -32034, "Expected a MeshInstance3D node.");
		}
		if (p_action == "set_mesh") {
			const String type = p_args.get("mesh_type", "BoxMesh");
			if (type != "BoxMesh" && type != "SphereMesh" && type != "PlaneMesh") {
				return _make_error(p_id, -32602, "Invalid mesh type.");
			}
			Ref<Mesh> mesh = Object::cast_to<Mesh>(ClassDB::instantiate(type));
			mesh_node->set_mesh(mesh);
			result["mesh_type"] = type;
		} else {
			const Array components = p_args.get("color", Array());
			if (components.size() != 3 && components.size() != 4) {
				return _make_error(p_id, -32602, "Material color must contain 3 or 4 components.");
			}
			Ref<StandardMaterial3D> material;
			material.instantiate();
			material->set_albedo(Color(components[0], components[1], components[2], components.size() == 4 ? float(components[3]) : 1.0f));
			material->set_metallic(CLAMP(float(p_args.get("metallic", 0.0)), 0.0f, 1.0f));
			material->set_roughness(CLAMP(float(p_args.get("roughness", 0.5)), 0.0f, 1.0f));
			mesh_node->set_material_override(material);
			result["metallic"] = material->get_metallic();
			result["roughness"] = material->get_roughness();
		}
	} else {
		return _make_error(p_id, -32602, "Unsupported scene operation.");
	}
	return result;
}
