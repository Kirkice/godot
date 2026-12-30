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

#include "core/io/file_access.h"
#include "core/io/resource_loader.h"
#include "core/io/resource_uid.h"
#include "core/object/script_language.h"
#include "editor/editor_interface.h"
#include "scene/2d/camera_2d.h"
#include "scene/2d/light_2d.h"
#include "scene/2d/sprite_2d.h"
#include "scene/3d/camera_3d.h"
#include "scene/3d/light_3d.h"
#include "scene/3d/mesh_instance_3d.h"
#include "scene/gui/control.h"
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
