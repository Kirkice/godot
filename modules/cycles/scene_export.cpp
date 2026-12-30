#include "scene_export.h"

#include "material_export.h"

#include "core/config/project_settings.h"
#include "core/templates/hash_map.h"
#include "core/templates/local_vector.h"
#include "core/templates/pair.h"
#include "scene/3d/camera_3d.h"
#include "scene/3d/light_3d.h"
#include "scene/3d/mesh_instance_3d.h"
#include "scene/3d/multimesh_instance_3d.h"
#include "scene/3d/reflection_probe.h"
#include "scene/3d/skeleton_3d.h"
#include "scene/3d/sprite_3d.h"
#include "scene/resources/3d/sky_material.h"
#include "scene/resources/3d/world_3d.h"
#include "scene/resources/atlas_texture.h"
#include "scene/resources/material.h"
#include "scene/resources/multimesh.h"
#include "scene/resources/sky.h"
#include "servers/rendering/rendering_server.h"

#include "modules/modules_enabled.gen.h"
#ifdef MODULE_CSG_ENABLED
#include "modules/csg/csg_shape.h"
#endif
#ifdef MODULE_GRIDMAP_ENABLED
#include "modules/gridmap/grid_map.h"
#endif

#include "scene_conversion.h"

using cycles_conversion::to_matrix;
using cycles_conversion::to_vec;

namespace {

// Fixed photometric reference for RGB lights without spectral data.
constexpr float LUMENS_PER_WATT = 683.0f;

gcrs::Vec4 to_rgba(const Color &p_color) {
	return { p_color.r, p_color.g, p_color.b, p_color.a };
}

struct Shape {
	PackedVector3Array positions;
	PackedVector3Array normals;
	PackedFloat32Array tangents;
	float weight = 0;

	bool read(const Array &p_arrays, int p_count) {
		if (p_arrays.size() != Mesh::ARRAY_MAX) {
			return false;
		}
		positions = p_arrays[Mesh::ARRAY_VERTEX];
		normals = p_arrays[Mesh::ARRAY_NORMAL];
		tangents = p_arrays[Mesh::ARRAY_TANGENT];
		return positions.size() == p_count && (normals.is_empty() || normals.size() == p_count) && (tangents.is_empty() || tangents.size() == 4 * p_count);
	}

	Vector3 tangent(int p_index) const {
		const float *v = tangents.ptr() + 4 * p_index;
		return Vector3(v[0], v[1], v[2]);
	}
};

class SceneExporter {
	gcrs::SceneData &scene;
	String &error;
	String &warnings;
	CyclesMaterials materials;
	const bool physical = GLOBAL_GET_CACHED(bool, "rendering/lights_and_shadows/use_physical_light_units");
	const Ref<World3D> world;
	const uint32_t layers;
	HashMap<Pair<gcrs::Id, int>, uint32_t> surfaces;
	uint64_t geometry_bytes = 0;
	CyclesMeshOwners *owners;

	void warn(const String &p_message) {
		if (!warnings.contains(p_message)) {
			if (!warnings.is_empty() && !warnings.ends_with("\n")) {
				warnings += "\n";
			}
			warnings += p_message + "\n";
		}
	}

	bool fits(uint64_t p_extra = 0) {
		const uint64_t bytes = geometry_bytes + materials.get_texture_bytes() + scene.materials.size() * sizeof(gcrs::Material) + scene.instances.size() * sizeof(gcrs::Instance) + scene.lights.size() * sizeof(gcrs::Light);
		if (bytes + p_extra > gcrs::MAX_SCENE_BYTES) {
			error = "Scene exceeds the Cycles snapshot size limit. Reduce texture or mesh resolution.";
			return false;
		}
		return true;
	}

	void environment(Ref<Environment> p_env) {
		if (p_env.is_null()) {
			p_env = world->get_environment();
		}
		if (p_env.is_null()) {
			p_env = world->get_fallback_environment();
		}
		RenderingServer *rs = RenderingServer::get_singleton();
		Color background = rs->get_default_clear_color().srgb_to_linear();
		float energy = 1.0f;
		if (p_env.is_valid()) {
			energy = p_env->get_bg_energy_multiplier();
			if (physical) {
				energy *= p_env->get_bg_intensity() / LUMENS_PER_WATT;
			}
			if (p_env->get_ambient_source() != Environment::AMBIENT_SOURCE_BG || p_env->get_ambient_light_energy() != 1.0f) {
				warn("Cycles uses the background for illumination; separate ambient lighting is ignored.");
			}
			if (p_env->is_fog_enabled() || p_env->is_volumetric_fog_enabled()) {
				warn("Environment fog is not exported to Cycles.");
			}
			switch (p_env->get_background()) {
				case Environment::BG_CLEAR_COLOR:
					break;
				case Environment::BG_COLOR:
					background = p_env->get_bg_color().srgb_to_linear();
					break;
				case Environment::BG_SKY: {
					const Ref<Sky> sky = p_env->get_sky();
					if (sky.is_null()) {
						warn("Environment has no sky; using the clear color.");
						break;
					}
					const Ref<PanoramaSkyMaterial> panorama = sky->get_material();
					if (panorama.is_valid() && panorama->get_panorama().is_valid()) {
						scene.world.panorama = materials.panorama(panorama->get_panorama());
						energy *= panorama->get_energy_multiplier();
					} else {
						// Bake the sky alone, not the environment's orientation or energy.
						const Ref<Image> image = rs->sky_bake_panorama(sky->get_rid(), 1.0f, false, Size2i(1024, 512));
						if (image.is_null() || image->is_empty()) {
							warn("Sky panorama is unavailable; using the clear color.");
							break;
						}
						scene.world.panorama = materials.panorama(image, sky->get_instance_id());
					}
					if (!error.is_empty()) {
						return;
					}
					scene.world.rotation = to_matrix(Transform3D(Basis::from_euler(p_env->get_sky_rotation()), Vector3()));
					background = Color(1, 1, 1);
					if (p_env->get_sky_custom_fov() != 0) {
						warn("Cycles uses the camera FOV for the sky instead of a custom sky FOV.");
					}
				} break;
				default:
					warn("Canvas, camera feed and preserved backgrounds are unsupported; using the clear color.");
					break;
			}
		}
		scene.world.color = { background.r * energy, background.g * energy, background.b * energy };
	}

	void light(Light3D *p_light) {
		DirectionalLight3D *sun = Object::cast_to<DirectionalLight3D>(p_light);
		if (p_light->is_editor_only() || (sun && sun->get_sky_mode() == DirectionalLight3D::SKY_MODE_SKY_ONLY)) {
			return;
		}
		if (p_light->is_negative()) {
			warn("Negative lights are not supported and were skipped.");
			return;
		}
		if (scene.lights.size() >= gcrs::MAX_ITEMS) {
			error = "Too many lights for a Cycles snapshot.";
			return;
		}
		if (!fits(sizeof(gcrs::Light))) {
			return;
		}
		gcrs::Light out;
		out.transform = to_matrix(p_light->get_global_transform().orthonormalized());
		out.shadow = p_light->has_shadow();
		Color color = p_light->get_color().srgb_to_linear();
		out.energy = p_light->get_param(Light3D::PARAM_ENERGY);
		if (physical) {
			color *= p_light->get_correlated_color().srgb_to_linear();
			out.energy *= p_light->get_param(Light3D::PARAM_INTENSITY) / LUMENS_PER_WATT;
		} else {
			// Legacy energy 1 gives unit diffuse response at normal incidence.
			// Irradiance is pi; convert unit-distance intensity to emitter power.
			out.energy *= Math::PI;
		}
		out.color = { color.r, color.g, color.b };
		if (sun) {
			out.kind = gcrs::LightKind::Sun;
			out.angle = Math::deg_to_rad(p_light->get_param(Light3D::PARAM_SIZE));
		} else if (AreaLight3D *area = Object::cast_to<AreaLight3D>(p_light)) {
			out.kind = gcrs::LightKind::Area;
			out.size = to_vec(area->get_area_size());
			out.normalize = area->is_area_normalizing_energy();
			if (!physical) {
				out.energy *= Math::PI;
			}
			if (area->get_area_texture().is_valid()) {
				warn("Area light textures are unsupported; using uniform emission.");
			}
		} else {
			out.radius = p_light->get_param(Light3D::PARAM_SIZE);
			if (!physical) {
				out.energy *= 4.0f * Math::PI;
			}
			if (Object::cast_to<SpotLight3D>(p_light)) {
				out.kind = gcrs::LightKind::Spot;
				out.angle = 2.0f * Math::deg_to_rad(p_light->get_param(Light3D::PARAM_SPOT_ANGLE));
				const float attenuation = MAX(0.0f, float(p_light->get_param(Light3D::PARAM_SPOT_ATTENUATION)));
				out.smooth = attenuation / (1.0f + attenuation);
			} else {
				out.kind = gcrs::LightKind::Point;
			}
		}
		if (!sun) {
			warn("Cycles uses physical light falloff without Godot range cutoffs or custom attenuation curves.");
		}
		if (p_light->get_projector().is_valid() || p_light->get_cull_mask() != UINT32_MAX || p_light->get_shadow_caster_mask() != UINT32_MAX || p_light->get_param(Light3D::PARAM_INDIRECT_ENERGY) != 1) {
			warn("Light projectors, light linking masks and separate indirect energy are ignored.");
		}
		scene.lights.push_back(out);
	}

	bool read_shapes(MeshInstance3D *p_node, int p_surface, int p_count, LocalVector<Shape> &r_shapes, float &r_base_weight) {
		Ref<ArrayMesh> mesh = p_node->get_mesh();
		if (mesh.is_null()) {
			warn("Only ArrayMesh blend shapes can be exported; using the undeformed mesh.");
			return true;
		}
		const int count = p_node->get_blend_shape_count();
		if (uint64_t(count) * p_count * (sizeof(Vector3) * 2 + 4 * sizeof(float)) > gcrs::MAX_SCENE_BYTES) {
			error = "Blend shape data exceeds the Cycles snapshot size limit.";
			return false;
		}
		const TypedArray<Array> arrays = mesh->surface_get_blend_shape_arrays(p_surface);
		if (arrays.size() != count) {
			error = "Mesh blend shape count does not match the active pose.";
			return false;
		}
		for (int i = 0; i < count; i++) {
			const float weight = p_node->get_blend_shape_value(i);
			if (weight == 0) {
				continue;
			}
			Shape shape;
			if (!shape.read(arrays[i], p_count)) {
				error = "Invalid mesh blend shape arrays.";
				return false;
			}
			shape.weight = weight;
			r_shapes.push_back(shape);
			if (mesh->get_blend_shape_mode() == Mesh::BLEND_SHAPE_MODE_NORMALIZED) {
				r_base_weight -= weight;
			}
		}
		return true;
	}

	void geometry(const Array &p_arrays, int p_count, bool p_strip, bool p_sprite, MeshInstance3D *p_blend, int p_surface, const LocalVector<Transform3D> &p_pose, gcrs::Geometry &r_geometry) {
		Shape base;
		if (!base.read(p_arrays, p_count)) {
			error = "Invalid mesh vertex, normal or tangent arrays.";
			return;
		}
		const PackedVector2Array uv = p_arrays[Mesh::ARRAY_TEX_UV];
		const PackedVector2Array uv2 = p_arrays[Mesh::ARRAY_TEX_UV2];
		const PackedColorArray colors = p_arrays[Mesh::ARRAY_COLOR];
		const PackedInt32Array indices = p_arrays[Mesh::ARRAY_INDEX];
		if ((!uv.is_empty() && uv.size() != p_count) || (!uv2.is_empty() && uv2.size() != p_count) || (!colors.is_empty() && colors.size() != p_count)) {
			error = "Invalid mesh UV or vertex color arrays.";
			return;
		}
		const int64_t count = indices.is_empty() ? p_count : indices.size();
		if (count < 3 || (!p_strip && count % 3 != 0)) {
			error = "Incomplete triangle surface in Cycles snapshot.";
			return;
		}
		const uint64_t num_indices = p_strip ? (count - 2) * 3 : count;
		const uint64_t bytes = sizeof(gcrs::Surface) + sizeof(gcrs::Vertex) * p_count + sizeof(uint32_t) * num_indices;
		if (!fits(bytes)) {
			return;
		}
		geometry_bytes += bytes;
		LocalVector<Shape> shapes;
		float base_weight = 1.0f;
		if (p_blend && !read_shapes(p_blend, p_surface, p_count, shapes, base_weight)) {
			return;
		}
		const PackedInt32Array bones = p_arrays[Mesh::ARRAY_BONES];
		const PackedFloat32Array weights = p_arrays[Mesh::ARRAY_WEIGHTS];
		const bool skin = !bones.is_empty() && !p_pose.is_empty();
		const int stride = bones.size() / p_count;
		if (skin && ((stride != 4 && stride != 8) || bones.size() != p_count * stride || weights.size() != bones.size())) {
			error = "Invalid skin weights in Cycles snapshot.";
			return;
		}
		r_geometry.vertices.resize(p_count);
		for (int i = 0; i < p_count; i++) {
			Vector3 pos = base.positions[i] * base_weight;
			Vector3 normal = base.normals.is_empty() ? Vector3() : base.normals[i] * base_weight;
			Vector3 tangent = base.tangents.is_empty() ? Vector3() : base.tangent(i) * base_weight;
			// Godot applies morphs before the bind-to-current-pose transforms.
			for (const Shape &shape : shapes) {
				pos += shape.positions[i] * shape.weight;
				if (!shape.normals.is_empty()) {
					normal += shape.normals[i] * shape.weight;
				}
				if (!shape.tangents.is_empty()) {
					tangent += shape.tangent(i) * shape.weight;
				}
			}
			if (skin) {
				Vector3 skinned_pos, skinned_normal, skinned_tangent;
				float total = 0;
				for (int j = i * stride; j < (i + 1) * stride; j++) {
					if (weights[j] == 0) {
						continue;
					}
					if (uint32_t(bones[j]) >= p_pose.size()) {
						error = "Mesh references a missing skeleton bind.";
						return;
					}
					const Transform3D &bind = p_pose[bones[j]];
					skinned_pos += bind.xform(pos) * weights[j];
					skinned_normal += bind.basis.xform(normal) * weights[j];
					skinned_tangent += bind.basis.xform(tangent) * weights[j];
					total += weights[j];
				}
				if (total > 0) {
					pos = skinned_pos / total;
					normal = skinned_normal;
					tangent = skinned_tangent;
				}
			}
			if (skin || !shapes.is_empty()) {
				normal.normalize();
				tangent.normalize();
			}
			gcrs::Vertex &vertex = r_geometry.vertices[i];
			vertex.position = to_vec(pos);
			vertex.normal = to_vec(normal);
			if (!base.tangents.is_empty()) {
				vertex.tangent = { float(tangent.x), float(tangent.y), float(tangent.z), base.tangents[4 * i + 3] };
			}
			if (!uv.is_empty()) {
				vertex.uv = to_vec(uv[i]);
			}
			if (!uv2.is_empty()) {
				vertex.uv2 = to_vec(uv2[i]);
			}
			if (!colors.is_empty()) {
				vertex.color = to_rgba(p_sprite ? colors[i].srgb_to_linear() : colors[i]);
			}
		}
		r_geometry.indices.reserve(num_indices);
		for (int i = 0; i + 2 < count; i += p_strip ? 1 : 3) {
			const int a = indices.is_empty() ? i : indices[i];
			const int b = indices.is_empty() ? i + 1 : indices[i + 1];
			const int c = indices.is_empty() ? i + 2 : indices[i + 2];
			if (a < 0 || b < 0 || c < 0 || a >= p_count || b >= p_count || c >= p_count) {
				error = "Mesh triangle index is outside its vertex array.";
				return;
			}
			// Godot's front faces are clockwise. Strips also alternate winding.
			const bool odd = p_strip && (i & 1);
			r_geometry.indices.push_back(a);
			r_geometry.indices.push_back(odd ? b : c);
			r_geometry.indices.push_back(odd ? c : b);
		}
	}

	bool room_for_instances(int p_count) {
		if (scene.instances.size() + p_count > gcrs::MAX_ITEMS) {
			error = "Too many mesh instances for a Cycles snapshot.";
			return false;
		}
		return fits(sizeof(gcrs::Instance) * p_count);
	}

	void mesh(const Ref<Mesh> &p_mesh, const Transform3D &p_transform, GeometryInstance3D *p_owner, const Ref<MultiMesh> &p_multi = Ref<MultiMesh>()) {
		if (p_mesh.is_null()) {
			return;
		}
		int count = 1;
		if (p_multi.is_valid()) {
			count = p_multi->get_visible_instance_count();
			if (count < 0) {
				count = p_multi->get_instance_count();
			}
			if (count == 0) {
				return;
			}
			if (p_multi->get_transform_format() != MultiMesh::TRANSFORM_3D) {
				warn("Skipped a MultiMesh without 3D transforms.");
				return;
			}
			if (p_multi->is_using_custom_data()) {
				warn("MultiMesh shader custom data is ignored.");
			}
		}
		MeshInstance3D *node = Object::cast_to<MeshInstance3D>(p_owner);
		MeshInstance3D *blend = nullptr;
		LocalVector<Transform3D> pose;
		if (node) {
			for (int i = 0; i < node->get_blend_shape_count(); i++) {
				if (node->get_blend_shape_value(i) != 0) {
					blend = node;
					break;
				}
			}
			const Ref<SkinReference> skin = node->get_skin_reference();
			if (skin.is_valid() && skin->get_skeleton().is_valid()) {
				RenderingServer *rs = RenderingServer::get_singleton();
				const RID skeleton = skin->get_skeleton();
				const int bone_count = rs->skeleton_get_bone_count(skeleton);
				if (bone_count > int(gcrs::MAX_ITEMS)) {
					error = "Skeleton exceeds the Cycles snapshot size limit.";
					return;
				}
				for (int i = 0; i < bone_count; i++) {
					pose.push_back(rs->skeleton_bone_get_transform(skeleton, i));
				}
			}
		}
		const uint32_t first_object_id = scene.instances.size() + 1;
		const int surface_count = p_mesh->get_surface_count();
		for (int i = 0; i < surface_count; i++) {
			const Mesh::PrimitiveType primitive = p_mesh->surface_get_primitive_type(i);
			const bool strip = primitive == Mesh::PRIMITIVE_TRIANGLE_STRIP;
			if (!strip && primitive != Mesh::PRIMITIVE_TRIANGLES) {
				warn("Skipped non-triangle mesh surfaces.");
				continue;
			}
			const uint64_t format = p_mesh->surface_get_format(i);
			if ((format & Mesh::ARRAY_FLAG_USE_2D_VERTICES) || !(format & Mesh::ARRAY_FORMAT_VERTEX)) {
				warn("Skipped a mesh surface without 3D vertices.");
				continue;
			}
			const bool skinned = format & Mesh::ARRAY_FORMAT_BONES;
			if (skinned && pose.is_empty()) {
				warn("A mesh has no active skeleton; exporting its bind pose.");
			}
			// Deformed surfaces belong to the node, not to its shared source mesh.
			const gcrs::Id id = (blend || (skinned && !pose.is_empty())) ? node->get_instance_id() : p_mesh->get_instance_id();
			const Pair<gcrs::Id, int> key(id, i);
			gcrs::Instance instance;
			if (const uint32_t *existing = surfaces.getptr(key)) {
				instance.surface = *existing;
			} else {
				const int vertices = p_mesh->surface_get_array_len(i);
				const int indices = p_mesh->surface_get_array_index_len(i);
				if (vertices <= 0) {
					warn("Skipped an empty mesh surface.");
					continue;
				}
				if (!fits(sizeof(gcrs::Vertex) * vertices + sizeof(uint32_t) * MAX(0, indices))) {
					return;
				}
				auto data = std::make_shared<gcrs::Geometry>();
				geometry(p_mesh->surface_get_arrays(i), vertices, strip, false, blend, i, pose, *data);
				if (!error.is_empty()) {
					return;
				}
				instance.surface = scene.surfaces.size();
				surfaces.insert(key, instance.surface);
				scene.surfaces.push_back({ id, uint32_t(i), data });
			}
			Ref<Material> material;
			if (node) {
				material = node->get_active_material(i);
			} else {
				if (p_owner) {
					material = p_owner->get_material_override();
				}
				if (material.is_null()) {
					material = p_mesh->surface_get_material(i);
				}
			}
			instance.object_id = first_object_id;
			instance.material = materials.add(material);
			if (!error.is_empty() || !room_for_instances(count)) {
				return;
			}
			if (p_multi.is_null()) {
				instance.transform = to_matrix(p_transform);
				if (owners && node) {
					owners->insert(scene.instances.size(), node);
				}
				scene.instances.push_back(instance);
			} else {
				const bool has_colors = p_multi->is_using_colors();
				for (int j = 0; j < count; j++) {
					instance.object_id = first_object_id + j;
					instance.transform = to_matrix(p_transform * p_multi->get_instance_transform(j));
					if (has_colors) {
						instance.color = to_rgba(p_multi->get_instance_color(j));
					}
					scene.instances.push_back(instance);
				}
			}
		}
	}

	void sprite(SpriteBase3D *p_sprite) {
		const RID rid = p_sprite->get_base();
		if (rid.is_null()) {
			return;
		}
		Ref<Material> material = p_sprite->get_material_override();
		if (material.is_null()) {
			Ref<Texture2D> texture;
			if (Sprite3D *still = Object::cast_to<Sprite3D>(p_sprite)) {
				texture = still->get_texture();
			} else if (AnimatedSprite3D *animated = Object::cast_to<AnimatedSprite3D>(p_sprite)) {
				const Ref<SpriteFrames> frames = animated->get_sprite_frames();
				if (frames.is_valid() && frames->has_animation(animated->get_animation())) {
					texture = frames->get_frame_texture(animated->get_animation(), animated->get_frame());
				}
			}
			const Ref<AtlasTexture> atlas = texture;
			if (atlas.is_valid()) {
				texture = atlas->get_atlas();
			}
			if (texture.is_null()) {
				return;
			}
			Ref<StandardMaterial3D> sprite_material;
			sprite_material.instantiate();
			sprite_material->set_texture(BaseMaterial3D::TEXTURE_ALBEDO, texture);
			sprite_material->set_flag(BaseMaterial3D::FLAG_ALBEDO_FROM_VERTEX_COLOR, true);
			if (!p_sprite->get_draw_flag(SpriteBase3D::FLAG_SHADED)) {
				sprite_material->set_shading_mode(BaseMaterial3D::SHADING_MODE_UNSHADED);
			}
			if (p_sprite->get_alpha_cut_mode() == SpriteBase3D::ALPHA_CUT_DISCARD) {
				sprite_material->set_transparency(BaseMaterial3D::TRANSPARENCY_ALPHA_SCISSOR);
				sprite_material->set_alpha_scissor_threshold(p_sprite->get_alpha_scissor_threshold());
			} else if (p_sprite->get_draw_flag(SpriteBase3D::FLAG_TRANSPARENT)) {
				sprite_material->set_transparency(BaseMaterial3D::TRANSPARENCY_ALPHA);
			}
			material = sprite_material;
		}
		if (p_sprite->get_billboard_mode() != BaseMaterial3D::BILLBOARD_DISABLED || p_sprite->get_draw_flag(SpriteBase3D::FLAG_FIXED_SIZE)) {
			warn("Sprite billboarding and fixed screen size are unsupported; using the node transform.");
		}
		// The live quad includes its frame, axis, flips, offsets, atlas UVs and inherited modulate.
		auto data = std::make_shared<gcrs::Geometry>();
		geometry(RenderingServer::get_singleton()->mesh_surface_get_arrays(rid, 0), 4, false, true, nullptr, 0, {}, *data);
		if (!error.is_empty()) {
			return;
		}
		gcrs::Instance instance;
		instance.material = materials.add(material);
		if (!error.is_empty() || !room_for_instances(1)) {
			return;
		}
		instance.object_id = scene.instances.size() + 1;
		instance.transform = to_matrix(p_sprite->get_global_transform());
		instance.surface = scene.surfaces.size();
		scene.surfaces.push_back({ p_sprite->get_instance_id(), 0, data });
		scene.instances.push_back(instance);
	}

	void visit(Node3D *p_node) {
		if (!p_node->is_visible_in_tree() || p_node->get_world_3d() != world) {
			return;
		}
#ifdef MODULE_GRIDMAP_ENABLED
		if (GridMap *grid = Object::cast_to<GridMap>(p_node)) {
			// GridMap's rendering instances use the default visual layer.
			if (layers & 1) {
				const Array meshes = grid->get_meshes();
				const Transform3D transform = grid->get_global_transform();
				for (int i = 0; i < meshes.size() && error.is_empty(); i += 2) {
					const Transform3D local = meshes[i];
					mesh(meshes[i + 1], transform * local, nullptr);
				}
			}
			return;
		}
#endif
		VisualInstance3D *visual = Object::cast_to<VisualInstance3D>(p_node);
		if (!visual || !(visual->get_layer_mask() & layers)) {
			return;
		}
		if (Light3D *source = Object::cast_to<Light3D>(visual)) {
			light(source);
			return;
		}
		GeometryInstance3D *owner = Object::cast_to<GeometryInstance3D>(visual);
		if (owner) {
			if (owner->get_cast_shadows_setting() == GeometryInstance3D::SHADOW_CASTING_SETTING_SHADOWS_ONLY || owner->get_transparency() >= 1.0f) {
				warn("Skipped shadow-only or fully transparent geometry.");
				return;
			}
			if (owner->get_material_overlay().is_valid() || owner->get_transparency() > 0 || owner->get_visibility_range_begin() > 0 || owner->get_visibility_range_end() > 0) {
				warn("Material overlays, partial instance transparency and visibility ranges are ignored.");
			}
		}
		if (MeshInstance3D *single = Object::cast_to<MeshInstance3D>(visual)) {
			mesh(single->get_mesh(), single->get_global_transform(), single);
		} else if (MultiMeshInstance3D *multi = Object::cast_to<MultiMeshInstance3D>(visual)) {
			const Ref<MultiMesh> resource = multi->get_multimesh();
			if (resource.is_valid()) {
				mesh(resource->get_mesh(), multi->get_global_transform(), multi, resource);
			}
		} else if (SpriteBase3D *quad = Object::cast_to<SpriteBase3D>(visual)) {
			sprite(quad);
#ifdef MODULE_CSG_ENABLED
		} else if (CSGShape3D *csg = Object::cast_to<CSGShape3D>(visual)) {
			if (csg->is_root_shape()) {
				const Ref<ArrayMesh> baked = csg->bake_static_mesh();
				if (baked.is_null()) {
					warn("Skipped a CSG shape without a generated mesh.");
				} else {
					mesh(baked, csg->get_global_transform(), csg);
				}
			}
#endif
		} else {
			warn(vformat("Cycles does not export %s nodes.", visual->get_class()));
		}
	}

public:
	SceneExporter(Node3D *p_view, uint32_t p_layers, gcrs::SceneData &r_scene, String &r_error, String &r_warnings, CyclesMeshOwners *r_owners) :
			scene(r_scene), error(r_error), warnings(r_warnings), materials(r_scene, r_error, r_warnings), world(p_view->get_world_3d()), layers(p_layers), owners(r_owners) {}

	bool capture(Node *p_root, Camera3D *p_camera) {
		if (world.is_null()) {
			error = "The selected camera has no 3D world.";
			return false;
		}
		if (p_camera) {
			cycles_export_camera(p_camera, scene);
			if (p_camera->get_attributes().is_valid() || world->get_camera_attributes().is_valid()) {
				warn("CameraAttributes exposure and depth of field are not imported. Use Cycles preview exposure for display.");
			}
		}
		environment(p_camera ? p_camera->get_environment() : Ref<Environment>());
		LocalVector<Node *> pending;
		pending.push_back(p_root);
		while (!pending.is_empty() && error.is_empty()) {
			Node *node = pending[pending.size() - 1];
			pending.resize(pending.size() - 1);
			if (Node3D *spatial = Object::cast_to<Node3D>(node)) {
				visit(spatial);
				if (!error.is_empty()) {
					return false;
				}
			}
			for (int i = node->get_child_count(true) - 1; i >= 0; i--) {
				pending.push_back(node->get_child(i, true));
			}
		}
		return error.is_empty() && fits();
	}
};

} // namespace

void cycles_export_camera(Camera3D *p_camera, gcrs::SceneData &r_scene) {
	gcrs::Camera &out = r_scene.camera;
	out = {};
	out.transform = to_matrix(p_camera->get_camera_transform());
	out.near_clip = p_camera->get_near();
	out.far_clip = p_camera->get_far();
	r_scene.settings.keep_width = p_camera->get_keep_aspect_mode() == Camera3D::KEEP_WIDTH;
	switch (p_camera->get_projection()) {
		case Camera3D::PROJECTION_PERSPECTIVE:
			out.projection = gcrs::Projection::Perspective;
			out.fov = Math::deg_to_rad(p_camera->get_fov());
			break;
		case Camera3D::PROJECTION_ORTHOGONAL:
			out.projection = gcrs::Projection::Orthogonal;
			out.size = p_camera->get_size();
			break;
		case Camera3D::PROJECTION_FRUSTUM:
			out.projection = gcrs::Projection::Frustum;
			out.size = p_camera->get_size();
			out.offset = to_vec(p_camera->get_frustum_offset());
			break;
	}
}

bool cycles_export_scene(Node *p_root, Camera3D *p_camera, gcrs::SceneData &r_scene, String &r_error, String &r_warnings, CyclesMeshOwners *r_owners) {
	if (!p_root || !p_camera || !p_root->is_inside_tree() || !p_camera->is_inside_tree()) {
		r_error = "Select a scene and a camera in the active scene tree.";
		return false;
	}
	SceneExporter exporter(p_camera, p_camera->get_cull_mask(), r_scene, r_error, r_warnings, r_owners);
	return exporter.capture(p_root, p_camera);
}

bool cycles_export_reflection(Node *p_root, ReflectionProbe *p_probe, gcrs::SceneData &r_scene, String &r_error, String &r_warnings) {
	SceneExporter exporter(p_probe, p_probe->get_cull_mask(), r_scene, r_error, r_warnings, nullptr);
	if (!exporter.capture(p_root, nullptr)) {
		return false;
	}
	if (p_probe->is_set_as_interior()) {
		r_scene.world = {};
	}
	if (!p_probe->are_shadows_enabled()) {
		for (auto &light : r_scene.lights) {
			light.shadow = 0;
		}
	}
	return true;
}
