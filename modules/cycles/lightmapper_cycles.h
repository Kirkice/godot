#pragma once

#include "core/io/image.h"
#include "lightmap_atlas.h"
#include "protocol/scene.h"
#include "scene/3d/lightmapper.h"

class LightmapperCycles final : public Lightmapper {
	Vector<MeshData> meshes;
	std::vector<gcrs::Light> lights;
	CyclesLightmapAtlas atlas;
	Vector<Ref<Image>> textures;
	Vector<Ref<Image>> masks;
	Vector<Vector3> probes;
	Vector<Color> coefficients;
	bool textured_area = false;

	gcrs::Light &add_light(gcrs::LightKind p_kind, bool p_static, const Transform3D &p_transform, const Color &p_color, float p_energy, float p_indirect_energy);

public:
	static void register_backend();
	void add_mesh(const MeshData &p_mesh) override { meshes.push_back(p_mesh); }
	void add_directional_light(const String &, bool p_static, const Vector3 &p_direction, const Color &p_color, float p_energy, float p_indirect_energy, float p_angular_distance, float p_shadow_blur) override;
	void add_omni_light(const String &, bool p_static, const Vector3 &p_position, const Color &p_color, float p_energy, float p_indirect_energy, float p_range, float p_attenuation, float p_size, float p_shadow_blur) override;
	void add_spot_light(const String &, bool p_static, const Vector3 &p_position, const Vector3 &p_direction, const Color &p_color, float p_energy, float p_indirect_energy, float p_range, float p_attenuation, float p_spot_angle, float p_spot_attenuation, float p_size, float p_shadow_blur) override;
	void add_area_light(const String &, bool p_static, const Vector3 &p_position, const Vector3 &p_direction, const Color &p_color, float p_energy, float p_indirect_energy, float p_range, float p_attenuation, const Vector3 &p_area_width, const Vector3 &p_area_height, float p_size, float p_shadow_blur, const Rect2 &p_texture_rect, float p_max_mipmap) override;
	void add_area_light_atlas(const Vector2i &, int, const PackedByteArray &p_data) override { textured_area = p_data.size() > 4; }
	void add_probe(const Vector3 &p_position) override { probes.push_back(p_position); }
	BakeError bake(BakeQuality p_quality, bool p_use_denoiser, float p_denoiser_strength, int p_denoiser_range, int p_bounces, float p_bounce_indirect_energy, float p_bias, int p_max_texture_size, bool p_bake_sh, bool p_bake_shadowmask, bool p_texture_for_bounces, GenerateProbes p_generate_probes, const Ref<Image> &p_environment_panorama, const Basis &p_environment_transform, BakeStepFunc p_step, void *p_userdata, float p_exposure_normalization, float p_supersampling_factor) override;

	int get_bake_texture_count() const override { return textures.size(); }
	Ref<Image> get_bake_texture(int p_index) const override { return textures[p_index]; }
	int get_bake_mesh_count() const override { return meshes.size(); }
	Variant get_bake_mesh_userdata(int p_index) const override { return meshes[p_index].userdata; }
	Rect2 get_bake_mesh_uv_scale(int p_index) const override;
	int get_bake_mesh_texture_slice(int p_index) const override { return atlas.slices[p_index]; }
	int get_shadowmask_texture_count() const override { return masks.size(); }
	Ref<Image> get_shadowmask_texture(int p_index) const override { return masks[p_index]; }
	int get_bake_probe_count() const override { return coefficients.size() / 9; }
	Vector3 get_bake_probe_point(int p_index) const override { return probes[p_index]; }
	Vector<Color> get_bake_probe_sh(int p_index) const override { return coefficients.slice(p_index * 9, (p_index + 1) * 9); }
};
