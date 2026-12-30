#include "lightmapper_cycles.h"

#include "core/config/project_settings.h"
#include "core/os/os.h"
#include "cycles_client.h"
#include "cycles_settings.h"
#include "editor/settings/editor_settings.h"
#include "protocol/gcrs.h"
#include "scene_conversion.h"

using cycles_conversion::to_matrix;
using cycles_conversion::to_vec;

namespace {
Basis light_basis(const Vector3 &p_direction) {
	return Basis::looking_at(p_direction, Math::abs(p_direction.y) > 0.99f ? Vector3(1, 0, 0) : Vector3(0, 1, 0));
}

// RenderingServer already baked linear albedo (including metallic attenuation)
// and HDR emission into UV2. Do not apply another sRGB transform.
gcrs::Id add_texture(gcrs::SceneData &r_scene, int64_t &r_remaining, const Ref<Image> &p_image, Color &r_multiplier, bool *r_transparent = nullptr) {
	const int width = p_image->get_width();
	const int height = p_image->get_height();
	const Color first = p_image->get_pixel(0, 0);
	std::shared_ptr<std::vector<gcrs::Vec4>> pixels;
	for (int y = 0; y < height; ++y) {
		for (int x = 0; x < width; ++x) {
			const Color color = p_image->get_pixel(x, y);
			if (r_transparent && color.a < 1) {
				*r_transparent = true;
			}
			if (!pixels) {
				if (color == first) {
					continue;
				}
				r_remaining -= int64_t(width) * height * sizeof(gcrs::Vec4);
				if (r_remaining < 0) {
					return 0;
				}
				pixels = std::make_shared<std::vector<gcrs::Vec4>>(width * height, gcrs::Vec4{ first.r, first.g, first.b, first.a });
			}
			(*pixels)[y * width + x] = { color.r, color.g, color.b, color.a };
		}
	}
	if (!pixels) {
		r_multiplier = first;
		return 0;
	}
	r_multiplier = Color(1, 1, 1, 1);
	const gcrs::Id id = r_scene.textures.size() + 1;
	r_scene.textures.push_back({ id, uint32_t(width), uint32_t(height), std::move(pixels) });
	return id;
}

void export_target(gcrs::SceneData &r_scene, int64_t &r_remaining, const Lightmapper::MeshData &p_mesh) {
	r_remaining -= p_mesh.points.size() * (sizeof(gcrs::Vertex) + sizeof(uint32_t)) + sizeof(gcrs::Instance) + sizeof(gcrs::Material);
	if (r_remaining < 0) {
		return;
	}
	auto geometry = std::make_shared<gcrs::Geometry>();
	geometry->vertices.resize(p_mesh.points.size());
	geometry->indices.resize(p_mesh.points.size());
	for (int i = 0; i < p_mesh.points.size(); ++i) {
		gcrs::Vertex &v = geometry->vertices[i];
		v.position = to_vec(p_mesh.points[i]);
		v.normal = to_vec(p_mesh.normal[i]);
		v.uv = v.uv2 = to_vec(p_mesh.uv2[i]);
		geometry->indices[i] = i;
	}
	// Positions are already transformed, including any mirrored instances.
	for (int i = 0; i < p_mesh.points.size(); i += 3) {
		const Vector3 n = (p_mesh.points[i + 1] - p_mesh.points[i]).cross(p_mesh.points[i + 2] - p_mesh.points[i]);
		if (n.dot(p_mesh.normal[i] + p_mesh.normal[i + 1] + p_mesh.normal[i + 2]) < 0) {
			std::swap(geometry->indices[i + 1], geometry->indices[i + 2]);
		}
	}
	gcrs::Instance obj;
	obj.surface = r_scene.surfaces.size();
	obj.material = r_scene.materials.size();
	obj.object_id = obj.surface + 1;
	r_scene.surfaces.push_back({ obj.object_id, 0, std::move(geometry) });
	r_scene.instances.push_back(obj);
	gcrs::Material material;
	material.repeat = 0;
	bool transparent = false;
	Color base, emission;
	material.base_map = add_texture(r_scene, r_remaining, p_mesh.albedo_on_uv2, base, &transparent);
	material.base = { base.r, base.g, base.b, base.a };
	material.alpha_cutoff = transparent ? 0 : -1;
	material.emission_map = add_texture(r_scene, r_remaining, p_mesh.emission_on_uv2, emission);
	material.emission = { emission.r, emission.g, emission.b };
	r_scene.materials.push_back(material);
}
} // namespace

void LightmapperCycles::register_backend() {
	GLOBAL_DEF(PropertyInfo(Variant::INT, LIGHTMAP_DEVICE_SETTING, PROPERTY_HINT_ENUM, "CPU,Metal,CUDA,OptiX"), 0);
	GLOBAL_DEF(PropertyInfo(Variant::INT, BAKE_CACHE_SETTING, PROPERTY_HINT_RANGE, "0,65536,1,suffix:MiB"), 1024);
	Lightmapper::create_cycles = []() -> Ref<Lightmapper> { return memnew(LightmapperCycles); };
}

gcrs::Light &LightmapperCycles::add_light(gcrs::LightKind p_kind, bool p_static, const Transform3D &p_transform, const Color &p_color, float p_energy, float p_indirect_energy) {
	gcrs::Light &light = lights.emplace_back();
	light.kind = p_kind;
	light.transform = to_matrix(p_transform);
	light.color = { p_color.r, p_color.g, p_color.b };
	// LightmapGI supplies a unit diffuse response. Cycles expects irradiance
	// for a sun and radiant power for finite lights.
	light.energy = p_energy * Math::PI;
	if (p_kind == gcrs::LightKind::Area) {
		light.energy *= Math::PI;
	} else if (p_kind != gcrs::LightKind::Sun) {
		light.energy *= 4.0f * Math::PI;
	}
	light.bake_direct = p_static ? 1 : 0;
	light.bake_indirect = p_indirect_energy;
	return light;
}

void LightmapperCycles::add_directional_light(const String &, bool p_static, const Vector3 &p_direction, const Color &p_color, float p_energy, float p_indirect_energy, float p_angular_distance, float) {
	auto &sun = add_light(gcrs::LightKind::Sun, p_static, Transform3D(light_basis(p_direction), Vector3()), p_color, p_energy, p_indirect_energy);
	sun.angle = Math::deg_to_rad(p_angular_distance);
}

void LightmapperCycles::add_omni_light(const String &, bool p_static, const Vector3 &p_position, const Color &p_color, float p_energy, float p_indirect_energy, float, float, float p_size, float) {
	add_light(gcrs::LightKind::Point, p_static, Transform3D(Basis(), p_position), p_color, p_energy, p_indirect_energy).radius = p_size;
}

void LightmapperCycles::add_spot_light(const String &, bool p_static, const Vector3 &p_position, const Vector3 &p_direction, const Color &p_color, float p_energy, float p_indirect_energy, float, float, float p_spot_angle, float p_spot_attenuation, float p_size, float) {
	auto &spot = add_light(gcrs::LightKind::Spot, p_static, Transform3D(light_basis(p_direction), p_position), p_color, p_energy, p_indirect_energy);
	spot.radius = p_size;
	spot.angle = 2 * Math::deg_to_rad(p_spot_angle);
	spot.smooth = p_spot_attenuation / (1 + p_spot_attenuation);
}

void LightmapperCycles::add_area_light(const String &, bool p_static, const Vector3 &p_position, const Vector3 &p_direction, const Color &p_color, float p_energy, float p_indirect_energy, float, float, const Vector3 &p_area_width, const Vector3 &p_area_height, float, float, const Rect2 &, float) {
	const Basis basis(p_area_width.normalized(), p_area_height.normalized(), -p_direction);
	auto &area = add_light(gcrs::LightKind::Area, p_static, Transform3D(basis, p_position), p_color, p_energy, p_indirect_energy);
	area.size = { float(p_area_width.length()), float(p_area_height.length()) };
	area.normalize = 0; // LightmapGI has already applied the area normalization.
}

Rect2 LightmapperCycles::get_bake_mesh_uv_scale(int p_index) const {
	const Rect2i &rect = atlas.rects[p_index];
	return Rect2(Vector2(rect.position) / Vector2(atlas.size), Vector2(rect.size) / Vector2(atlas.size));
}

Lightmapper::BakeError LightmapperCycles::bake(BakeQuality p_quality, bool p_use_denoiser, float p_denoiser_strength, int p_denoiser_range, int p_bounces, float p_bounce_indirect_energy, float, int p_max_texture_size, bool p_bake_sh, bool p_bake_shadowmask, bool, GenerateProbes p_generate_probes, const Ref<Image> &p_environment_panorama, const Basis &p_environment_transform, BakeStepFunc p_step, void *p_userdata, float p_exposure_normalization, float p_supersampling_factor) {
	textures.clear();
	masks.clear();
	coefficients.clear();
	ERR_FAIL_COND_V_MSG(textured_area, BAKE_ERROR_INTERNAL, "Cycles lightmaps do not support textured area lights. Remove the area texture or choose Native.");
	if (p_bake_shadowmask) {
		int suns = 0;
		for (const auto &light : lights) {
			suns += light.kind == gcrs::LightKind::Sun && !light.bake_direct;
		}
		if (!suns) {
			WARN_PRINT("Shadowmask disabled: no directional light with Bake Mode set to Dynamic.");
			p_bake_shadowmask = false;
		} else if (suns > 1) {
			WARN_PRINT("Only the first dynamic directional light is used for the shadowmask.");
		}
	}
	// The four directional planes share one response buffer.
	const int limit = gcrs::MAX_DIMENSION / (p_bake_sh ? 2 : 1);
	const int max_size = MIN(p_max_texture_size, int(limit / p_supersampling_factor));
	const BakeError packed = atlas.pack(meshes, max_size, p_supersampling_factor);
	if (packed != BAKE_OK) {
		if (max_size < p_max_texture_size && (packed == BAKE_ERROR_TEXTURE_EXCEEDS_MAX_SIZE || packed == BAKE_ERROR_ATLAS_TOO_SMALL)) {
			ERR_FAIL_V_MSG(BAKE_ERROR_TEXTURE_EXCEEDS_DEVICE_LIMIT, vformat("Each mesh including padding must fit a %d × %d Cycles page before downsampling. Reduce Texel Scale or supersampling.", limit, limit));
		}
		return packed;
	}
	const auto step = [&](float p_progress, const String &p_message) {
		return p_step && p_step(p_progress, p_message, p_userdata, false);
	};
	gcrs::SceneData scene;
	scene.settings.width = atlas.size.x;
	scene.settings.height = atlas.size.y;
	scene.settings.bounces = p_bounces;
	scene.settings.denoise = 0;
	scene.settings.noise_threshold = 0;
	scene.lights = lights;
	for (auto &light : scene.lights) {
		light.bake_indirect *= p_bounce_indirect_energy;
	}
	int64_t remaining = gcrs::MAX_SCENE_BYTES;
	if (p_environment_panorama.is_valid()) {
		Color multiplier;
		scene.world.panorama = add_texture(scene, remaining, p_environment_panorama, multiplier);
		scene.world.color = { multiplier.r, multiplier.g, multiplier.b };
		scene.world.rotation = to_matrix(Transform3D(p_environment_transform.inverse(), Vector3()));
	}
	for (int i = 0; i < meshes.size(); ++i) {
		if (step(0.1f * i / meshes.size(), RTR("Preparing Cycles lightmap geometry"))) {
			return BAKE_ERROR_USER_ABORTED;
		}
		const MeshData &mesh = meshes[i];
		if (mesh.points.is_empty() || mesh.points.size() % 3 || mesh.points.size() != mesh.normal.size() || mesh.points.size() != mesh.uv2.size()) {
			return BAKE_ERROR_LIGHTMAP_CANT_PRE_BAKE_MESHES;
		}
		export_target(scene, remaining, mesh);
		ERR_FAIL_COND_V_MSG(remaining < 0, BAKE_ERROR_TEXTURE_EXCEEDS_DEVICE_LIMIT, "Cycles bake exceeds 256 MiB. Reduce mesh complexity or texture resolution.");
	}
	OS *os = OS::get_singleton();
	// Start only when we can poll the handshake; scene conversion can exceed its timeout.
	CyclesClient client;
	client.start(EditorSettings::get_singleton()->get(SERVER_PATH_SETTING));
	while (client.get_state() == CyclesClient::STARTING) {
		if (step(0.1f, RTR("Starting Cycles"))) {
			return BAKE_ERROR_USER_ABORTED;
		}
		os->delay_usec(10000);
		client.poll();
	}
	const char *quality[] = { "low", "medium", "high", "ultra" };
	const int defaults[] = { 32, 128, 512, 2048 };
	const int samples = ProjectSettings::get_singleton()->get_setting(vformat("rendering/lightmapping/bake_quality/%s_quality_ray_count", quality[p_quality]), defaults[p_quality]);
	const uint32_t device = 1 + int(GLOBAL_GET(LIGHTMAP_DEVICE_SETTING));
	gcrs::RenderSettings settings = scene.settings;
	ERR_FAIL_COND_V_MSG(client.get_state() != CyclesClient::READY || !client.begin_bake(device, std::move(scene)), BAKE_ERROR_INTERNAL, client.get_status());
	const int probe_defaults[] = { 64, 256, 512, 2048 };
	const int rays = ProjectSettings::get_singleton()->get_setting(vformat("rendering/lightmapping/bake_quality/%s_quality_probe_ray_count", quality[p_quality]), probe_defaults[p_quality]);
	const int batch_size = gcrs::MAX_DIMENSION;
	const int jobs = atlas.page_count * (1 + int(p_bake_shadowmask)) + (probes.size() + batch_size - 1) / batch_size;
	int completed = 0;
	std::vector<gcrs::BakeTarget> targets(meshes.size());
	std::vector<gcrs::Vec3> positions;
	using Mode = gcrs::BakeMode;
	auto trace = [&](Mode p_mode, const String &p_message) -> BakeError {
		const int count = p_mode == Mode::Probes ? rays : samples;
		ERR_FAIL_COND_V_MSG(!client.bake(CLAMP(count, 1, int(gcrs::MAX_SAMPLES)), settings, targets, p_mode, positions), BAKE_ERROR_INTERNAL, client.get_status());
		while (client.get_state() == CyclesClient::RENDERING) {
			if (step(0.1f + 0.9f * (completed + client.get_progress()) / jobs, p_message)) {
				client.cancel();
				return BAKE_ERROR_USER_ABORTED;
			}
			os->delay_usec(10000);
			client.poll();
		}
		ERR_FAIL_COND_V_MSG(client.get_frame().is_null(), BAKE_ERROR_INTERNAL, client.get_status());
		completed++;
		return BAKE_OK;
	};
	for (int page = 0; page < atlas.page_count; page++) {
		for (int i = 0; i < meshes.size(); i++) {
			const Rect2i &r = atlas.rects[i];
			targets[i] = atlas.slices[i] == page ? gcrs::BakeTarget{ uint32_t(r.position.x), uint32_t(r.position.y), uint32_t(r.size.x), uint32_t(r.size.y) } : gcrs::BakeTarget{};
		}
		BakeError error = trace(p_bake_sh ? Mode::Directional : Mode::Lightmap, vformat(RTR("Baking Cycles lightmap %d/%d"), page + 1, atlas.page_count));
		if (error != BAKE_OK) {
			return error;
		}
		Ref<Image> base;
		for (int layer = 0; layer < (p_bake_sh ? 4 : 1); layer++) {
			Ref<Image> image = client.get_frame();
			if (p_bake_sh) {
				image = image->get_region(Rect2i(Point2i(0, layer * atlas.size.y), atlas.size));
			}
			atlas.finish(meshes, image, p_use_denoiser, p_denoiser_strength, p_denoiser_range, page);
			if (!layer) {
				base = image;
				textures.push_back(base);
				continue;
			}
			// Pack after seam blending. Runtime evaluates L0 * (1 + 4 * dot(2 * packed - 1, n)).
			const Color *l0 = reinterpret_cast<const Color *>(base->ptr());
			Color *l1 = reinterpret_cast<Color *>(image->ptrw());
			for (int i = 0; i < atlas.size.x * atlas.size.y; i++) {
				for (int c = 0; c < 3; c++) {
					l1[i][c] = l0[i][c] > 0 ? CLAMP(0.5f + l1[i][c] / (8 * l0[i][c]), 0.0f, 1.0f) : 0.5f;
				}
			}
			image->convert(Image::FORMAT_RGBH);
			textures.push_back(image);
		}
		if (p_exposure_normalization != 1.0f) {
			base->adjust_bcs(p_exposure_normalization, 1, 1);
		}
		base->convert(Image::FORMAT_RGBH);
		if (p_bake_shadowmask) {
			error = trace(Mode::Shadowmask, RTR("Tracing Cycles shadowmask"));
			if (error != BAKE_OK) {
				return error;
			}
			Ref<Image> mask = client.get_frame();
			atlas.finish(meshes, mask, p_use_denoiser, p_denoiser_strength, p_denoiser_range, page);
			mask->convert(Image::FORMAT_R8);
			masks.push_back(mask);
		}
	}
	coefficients.resize(probes.size() * 9);
	for (int start = 0; start < probes.size(); start += batch_size) {
		const int count = MIN(batch_size, int(probes.size()) - start);
		positions.resize(count);
		for (int i = 0; i < count; i++) {
			positions[i] = to_vec(probes[start + i]);
		}
		settings.width = 9;
		settings.height = count;
		const BakeError error = trace(Mode::Probes, RTR("Tracing Cycles light probes"));
		if (error != BAKE_OK) {
			return error;
		}
		memcpy(coefficients.ptrw() + start * 9, client.get_frame()->ptr(), count * 9 * sizeof(Color));
	}
	client.stop();
	while (client.get_state() == CyclesClient::STOPPING) {
		client.poll();
		os->delay_usec(1000);
	}
	return BAKE_OK;
}
