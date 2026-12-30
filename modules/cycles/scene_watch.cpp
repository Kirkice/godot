#include "scene_watch.h"
#include "viewport_layer.h"

#include "core/config/project_settings.h"
#include "core/object/callable_mp.h"
#include "core/templates/hash_map.h"
#include "core/templates/local_vector.h"
#include "scene/3d/camera_3d.h"
#include "scene/3d/light_3d.h"
#include "scene/3d/mesh_instance_3d.h"
#include "scene/3d/multimesh_instance_3d.h"
#include "scene/3d/skeleton_3d.h"
#include "scene/3d/sprite_3d.h"
#include "scene/resources/3d/sky_material.h"
#include "scene/resources/3d/world_3d.h"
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

#include <atomic>
#include <type_traits>

// A real Object target lets Godot disconnect all remaining signals on destruction.
// Neither the scene nor its resources are retained between polls.
struct CyclesSceneWatch::State : public Object {
	HashMap<ObjectID, bool> resources;
	LocalVector<Node *> pending;
	LocalVector<GeometryInstance3D *> depth_geometry;
	std::atomic<bool> dirty{ true };
	bool epoch = false;
	uint64_t fingerprint = 0;

	void resource_changed() {
		dirty.store(true);
	}

	template <typename T>
	void add(const T &p_value) {
		if constexpr (std::is_floating_point_v<T>) {
			fingerprint = hash64_murmur3_64(hash_djb2_one_float_64(p_value), fingerprint);
		} else if constexpr (has_hash_method_v<T>) {
			fingerprint = hash64_murmur3_64(p_value.hash(), fingerprint);
		} else {
			fingerprint = hash64_murmur3_64(uint64_t(p_value), fingerprint);
		}
	}

	void add(const Transform3D &p_transform) {
		add(p_transform.basis[0]);
		add(p_transform.basis[1]);
		add(p_transform.basis[2]);
		add(p_transform.origin);
	}

	// Hash every binding, but inspect the contents of a shared resource only once.
	bool watch(Resource *p_resource) {
		if (!p_resource) {
			add(0);
			return false;
		}
		const ObjectID id = p_resource->get_instance_id();
		add(uint64_t(id));
		if (bool *seen = resources.getptr(id)) {
			if (*seen == epoch) {
				return false;
			}
			*seen = epoch;
		} else {
			resources.insert(id, epoch);
			p_resource->connect_changed(callable_mp(this, &State::resource_changed));
		}
		return true;
	}

	void prune() {
		for (auto it = resources.begin(); it;) {
			auto current = it;
			++it;
			if (current->value != epoch) {
				if (Resource *resource = Object::cast_to<Resource>(ObjectDB::get_instance(current->key))) {
					resource->disconnect_changed(callable_mp(this, &State::resource_changed));
				}
				resources.remove(current);
			}
		}
	}

	// BaseMaterial3D setters do not generally emit changed, even when called
	// directly by a tool script. Follow the values consumed by CyclesMaterials.
	void material(const Ref<Material> &p_material) {
		if (!watch(p_material.ptr())) {
			return;
		}
		using M = BaseMaterial3D;
		const M *m = Object::cast_to<M>(p_material.ptr());
		if (!m) {
			return;
		}
		add(m->get_albedo());
		add(m->get_shading_mode());
		add(m->get_flag(M::FLAG_ALBEDO_FROM_VERTEX_COLOR));
		add(m->get_flag(M::FLAG_ALBEDO_TEXTURE_FORCE_SRGB));
		add(m->get_flag(M::FLAG_USE_TEXTURE_REPEAT));
		add(m->get_uv1_scale());
		add(m->get_uv1_offset());
		add(m->get_feature(M::FEATURE_REFRACTION));
		add(m->get_transparency());
		add(m->get_alpha_scissor_threshold());
		add(m->get_specular());
		add(m->get_specular_mode());
		add(m->get_roughness());
		add(m->get_metallic());
		add(m->get_roughness_texture_channel());
		add(m->get_metallic_texture_channel());
		add(m->get_feature(M::FEATURE_NORMAL_MAPPING));
		add(m->get_normal_scale());
		add(m->get_feature(M::FEATURE_EMISSION));
		add(m->get_emission());
		add(m->get_emission_operator());
		add(m->get_emission_energy_multiplier());
		add(m->get_emission_intensity());
		add(m->get_feature(M::FEATURE_CLEARCOAT));
		add(m->get_clearcoat());
		add(m->get_clearcoat_roughness());
		add(m->get_feature(M::FEATURE_ANISOTROPY));
		add(m->get_anisotropy());
		add(m->get_feature(M::FEATURE_SUBSURFACE_SCATTERING));
		add(m->get_subsurface_scattering_strength());
		for (M::TextureParam slot : { M::TEXTURE_ALBEDO, M::TEXTURE_ROUGHNESS, M::TEXTURE_METALLIC, M::TEXTURE_ORM, M::TEXTURE_NORMAL, M::TEXTURE_EMISSION }) {
			watch(m->get_texture(slot).ptr());
		}
	}

	void sky_material(const Ref<Material> &p_material) {
		if (!watch(p_material.ptr())) {
			return;
		}
		if (const PanoramaSkyMaterial *panorama = Object::cast_to<PanoramaSkyMaterial>(p_material.ptr())) {
			watch(panorama->get_panorama().ptr());
			add(panorama->get_energy_multiplier());
		} else if (const ProceduralSkyMaterial *sky = Object::cast_to<ProceduralSkyMaterial>(p_material.ptr())) {
			add(sky->get_sky_top_color());
			add(sky->get_sky_horizon_color());
			add(sky->get_sky_curve());
			add(sky->get_sky_energy_multiplier());
			watch(sky->get_sky_cover().ptr());
			add(sky->get_sky_cover_modulate());
			add(sky->get_ground_bottom_color());
			add(sky->get_ground_horizon_color());
			add(sky->get_ground_curve());
			add(sky->get_ground_energy_multiplier());
			add(sky->get_sun_angle_max());
			add(sky->get_sun_curve());
			add(sky->get_use_debanding());
			add(sky->get_energy_multiplier());
		} else if (const PhysicalSkyMaterial *physical = Object::cast_to<PhysicalSkyMaterial>(p_material.ptr())) {
			add(physical->get_rayleigh_coefficient());
			add(physical->get_rayleigh_color());
			add(physical->get_turbidity());
			add(physical->get_mie_coefficient());
			add(physical->get_mie_eccentricity());
			add(physical->get_mie_color());
			add(physical->get_sun_disk_scale());
			add(physical->get_ground_color());
			add(physical->get_energy_multiplier());
			add(physical->get_use_debanding());
			watch(physical->get_night_sky().ptr());
		} else if (const ShaderMaterial *custom = Object::cast_to<ShaderMaterial>(p_material.ptr())) {
			const Ref<Shader> shader = custom->get_shader();
			if (watch(shader.ptr())) {
				List<PropertyInfo> uniforms;
				shader->get_shader_uniform_list(&uniforms);
				for (const PropertyInfo &uniform : uniforms) {
					const Variant value = custom->get_shader_parameter(uniform.name);
					if (value.get_type() == Variant::OBJECT) {
						Object *object = value;
						watch(Object::cast_to<Resource>(object));
					} else {
						add(value.hash());
					}
				}
			}
		}
	}

	void environment(Camera3D *p_camera, const Ref<World3D> &p_world) {
		add(GLOBAL_GET_CACHED(bool, "rendering/lights_and_shadows/use_physical_light_units"));
		Ref<Environment> env = p_camera->get_environment();
		if (env.is_null()) {
			env = p_world->get_environment();
		}
		if (env.is_null()) {
			env = p_world->get_fallback_environment();
		}
		if (watch(env.ptr())) {
			add(env->get_background());
			add(env->get_bg_energy_multiplier());
			add(env->get_bg_intensity());
			if (env->get_background() == Environment::BG_COLOR) {
				add(env->get_bg_color());
				return;
			}
			if (env->get_background() == Environment::BG_SKY) {
				const Ref<Sky> sky = env->get_sky();
				if (watch(sky.ptr())) {
					add(env->get_sky_rotation());
					sky_material(sky->get_material());
					return;
				}
			}
		}
		add(RenderingServer::get_singleton()->get_default_clear_color());
	}

	void light(Light3D *p_light) {
		add(p_light->is_editor_only());
		add(p_light->is_negative());
		add(p_light->has_shadow());
		add(p_light->get_color());
		add(p_light->get_correlated_color());
		add(p_light->get_param(Light3D::PARAM_ENERGY));
		add(p_light->get_param(Light3D::PARAM_INTENSITY));
		add(p_light->get_param(Light3D::PARAM_SIZE));
		if (DirectionalLight3D *sun = Object::cast_to<DirectionalLight3D>(p_light)) {
			add(sun->get_sky_mode());
		} else if (AreaLight3D *area = Object::cast_to<AreaLight3D>(p_light)) {
			add(area->get_area_size());
			add(area->is_area_normalizing_energy());
		} else if (Object::cast_to<SpotLight3D>(p_light)) {
			add(p_light->get_param(Light3D::PARAM_SPOT_ANGLE));
			add(p_light->get_param(Light3D::PARAM_SPOT_ATTENUATION));
		}
	}

	void mesh(const Ref<Mesh> &p_mesh, MeshInstance3D *p_single = nullptr) {
		const bool first = watch(p_mesh.ptr());
		if (p_mesh.is_null() || (!first && !p_single)) {
			return;
		}
		const int surfaces = p_mesh->get_surface_count();
		add(surfaces);
		for (int i = 0; i < surfaces; ++i) {
			if (first) {
				material(p_mesh->surface_get_material(i));
			}
			if (p_single) {
				material(p_single->get_surface_override_material(i));
			}
		}
		if (!p_single) {
			return;
		}
		const int shapes = p_single->get_blend_shape_count();
		add(shapes);
		if (shapes) {
			if (ArrayMesh *array = Object::cast_to<ArrayMesh>(p_mesh.ptr())) {
				add(array->get_blend_shape_mode());
			}
			for (int i = 0; i < shapes; ++i) {
				add(p_single->get_blend_shape_value(i));
			}
		}
		const Ref<SkinReference> skin = p_single->get_skin_reference();
		if (skin.is_valid() && skin->get_skeleton().is_valid()) {
			const RID skeleton = skin->get_skeleton();
			add(skeleton.get_id());
			RenderingServer *rs = RenderingServer::get_singleton();
			const int bones = rs->skeleton_get_bone_count(skeleton);
			add(bones);
			for (int i = 0; i < bones; ++i) {
				add(rs->skeleton_bone_get_transform(skeleton, i));
			}
		}
	}

	void multimesh(const Ref<MultiMesh> &p_multi) {
		if (!watch(p_multi.ptr())) {
			return;
		}
		const Ref<Mesh> source = p_multi->get_mesh();
		mesh(source);
		add(p_multi->get_transform_format());
		if (source.is_null() || p_multi->get_transform_format() != MultiMesh::TRANSFORM_3D) {
			return;
		}
		// 3D instance setters don't emit changed. Only inspect visible instance
		// metadata, never the source vertex/index arrays or texture pixels.
		int count = p_multi->get_visible_instance_count();
		if (count < 0) {
			count = p_multi->get_instance_count();
		}
		add(count);
		const bool colors = p_multi->is_using_colors();
		add(colors);
		for (int i = 0; i < count; ++i) {
			add(p_multi->get_instance_transform(i));
			if (colors) {
				add(p_multi->get_instance_color(i));
			}
		}
	}

	void sprite(SpriteBase3D *p_sprite) {
		add(p_sprite->get_base().get_id());
		add(p_sprite->get_axis());
		add(p_sprite->get_pixel_size());
		add(p_sprite->get_offset());
		add(p_sprite->is_centered());
		add(p_sprite->is_flipped_h());
		add(p_sprite->is_flipped_v());
		add(p_sprite->get_modulate());
		add(p_sprite->get_draw_flag(SpriteBase3D::FLAG_SHADED));
		add(p_sprite->get_draw_flag(SpriteBase3D::FLAG_TRANSPARENT));
		add(p_sprite->get_alpha_cut_mode());
		add(p_sprite->get_alpha_scissor_threshold());
		Ref<Texture2D> texture;
		if (Sprite3D *still = Object::cast_to<Sprite3D>(p_sprite)) {
			add(still->get_frame());
			add(still->get_hframes());
			add(still->get_vframes());
			add(still->is_region_enabled());
			add(still->get_region_rect());
			texture = still->get_texture();
		} else if (AnimatedSprite3D *animated = Object::cast_to<AnimatedSprite3D>(p_sprite)) {
			const Ref<SpriteFrames> frames = animated->get_sprite_frames();
			watch(frames.ptr());
			if (frames.is_valid() && frames->has_animation(animated->get_animation())) {
				texture = frames->get_frame_texture(animated->get_animation(), animated->get_frame());
			}
		}
		watch(texture.ptr());
	}

#ifdef MODULE_GRIDMAP_ENABLED
	void grid_map(GridMap *p_grid) {
		const Ref<MeshLibrary> library = p_grid->get_mesh_library();
		if (watch(library.ptr())) {
			for (int item : library->get_item_list()) {
				add(item);
				add(library->get_item_mesh_transform(item));
				mesh(library->get_item_mesh(item));
			}
		}
		add(p_grid->get_cell_size());
		add(p_grid->get_cell_scale());
		add(p_grid->get_center_x());
		add(p_grid->get_center_y());
		add(p_grid->get_center_z());
		// GridMap's changed signal covers library replacement, not cell edits.
		const TypedArray<Vector3i> cells = p_grid->get_used_cells();
		for (int i = 0; i < cells.size(); ++i) {
			const Vector3i position = cells[i];
			add(position);
			add(p_grid->get_cell_item(position));
			add(p_grid->get_cell_item_orientation(position));
		}
	}
#endif

	void visit(Node3D *p_node, const Ref<World3D> &p_world, uint32_t p_layers) {
		if (!p_node->is_visible_in_tree() || p_node->get_world_3d() != p_world) {
			return;
		}
#ifdef MODULE_GRIDMAP_ENABLED
		if (GridMap *grid = Object::cast_to<GridMap>(p_node)) {
			if (p_layers & 1) {
				add(uint64_t(grid->get_instance_id()));
				add(grid->get_global_transform());
				grid_map(grid);
			}
			return;
		}
#endif
		VisualInstance3D *visual = Object::cast_to<VisualInstance3D>(p_node);
		if (!visual || !(visual->get_layer_mask() & p_layers)) {
			return;
		}
		if (Light3D *source = Object::cast_to<Light3D>(visual)) {
			add(uint64_t(source->get_instance_id()));
			add(source->get_global_transform());
			light(source);
			return;
		}
		GeometryInstance3D *owner = Object::cast_to<GeometryInstance3D>(visual);
		if (!owner || owner->get_cast_shadows_setting() == GeometryInstance3D::SHADOW_CASTING_SETTING_SHADOWS_ONLY || owner->get_transparency() >= 1.0f) {
			return;
		}
		if (MeshInstance3D *single = Object::cast_to<MeshInstance3D>(owner)) {
			mesh(single->get_mesh(), single);
			depth_geometry.push_back(single);
		} else if (MultiMeshInstance3D *multi = Object::cast_to<MultiMeshInstance3D>(owner)) {
			multimesh(multi->get_multimesh());
			depth_geometry.push_back(multi);
		} else if (SpriteBase3D *quad = Object::cast_to<SpriteBase3D>(owner)) {
			sprite(quad);
#ifdef MODULE_CSG_ENABLED
		} else if (CSGShape3D *csg = Object::cast_to<CSGShape3D>(owner)) {
			if (!csg->is_root_shape()) {
				return;
			}
			// Returns the cached root mesh, replaced when the CSG tree rebuilds.
			mesh(csg->bake_static_mesh());
#endif
		} else {
			return;
		}
		add(uint64_t(owner->get_instance_id()));
		add(owner->get_global_transform());
		material(owner->get_material_override());
	}

	bool poll(Node *p_root, Camera3D *p_camera, CyclesViewportLayer &p_layer) {
		const uint64_t previous = fingerprint;
		fingerprint = HASH_MURMUR3_SEED;
		epoch = !epoch;
		if (p_root && p_camera && p_root->is_inside_tree() && p_camera->is_inside_tree()) {
			const Ref<World3D> world = p_camera->get_world_3d();
			if (world.is_valid()) {
				add(uint64_t(p_root->get_instance_id()));
				add(uint64_t(world->get_instance_id()));
				environment(p_camera, world);
				const uint32_t layers = p_camera->get_cull_mask();
				pending.push_back(p_root);
				while (!pending.is_empty()) {
					Node *node = pending[pending.size() - 1];
					pending.resize(pending.size() - 1);
					if (Node3D *spatial = Object::cast_to<Node3D>(node)) {
						visit(spatial, world, layers);
					}
					for (int i = node->get_child_count(true) - 1; i >= 0; --i) {
						pending.push_back(node->get_child(i, true));
					}
				}
			}
		}
		prune();
		const bool changed = dirty.exchange(false) || fingerprint != previous;
		if (changed) {
			p_layer.sync_depth(depth_geometry);
		}
		depth_geometry.clear();
		return changed;
	}
};

bool CyclesSceneWatch::changed(Node *p_root, Camera3D *p_camera, CyclesViewportLayer &p_layer) {
	if (!state) {
		state = memnew(State);
	}
	return state->poll(p_root, p_camera, p_layer);
}

void CyclesSceneWatch::clear() {
	if (state) {
		memdelete(state);
		state = nullptr;
	}
}

CyclesSceneWatch::~CyclesSceneWatch() {
	clear();
}
