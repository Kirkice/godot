#include "material_export.h"

#include "core/config/project_settings.h"
#include "scene/resources/material.h"
#include "scene/resources/texture.h"

CyclesMaterials::CyclesMaterials(gcrs::SceneData &r_scene, String &r_error, String &r_warnings) :
		scene(r_scene), error(r_error), warnings(r_warnings) {
}

bool CyclesMaterials::_fits(int p_width, int p_height) const {
	return p_width > 0 && p_height > 0 && uint64_t(p_width) * p_height <= (gcrs::MAX_SCENE_BYTES - texture_bytes) / sizeof(gcrs::Vec4);
}

gcrs::Id CyclesMaterials::_texture(const Ref<Texture2D> &p_texture, Usage p_usage, float p_energy) {
	if (p_texture.is_null() || !error.is_empty()) {
		return 0;
	}
	return _capture({ p_texture->get_instance_id(), p_usage, p_energy }, p_texture.ptr(), Ref<Image>());
}

gcrs::Id CyclesMaterials::panorama(const Ref<Image> &p_image, uint64_t p_stable_id) {
	return _capture({ p_stable_id, Usage::PANORAMA, 1.0f }, nullptr, p_image);
}

gcrs::Id CyclesMaterials::panorama(const Ref<Texture2D> &p_texture) {
	return _texture(p_texture, Usage::COLOR);
}

gcrs::Id CyclesMaterials::_capture(const TextureKey &p_key, const Texture2D *p_texture, const Ref<Image> &p_image) {
	// A single texture may also be used as packed data, or with distinct additive emission gains.
	// Derive identity from the source resource, never the temporary readback image or capture order.
	const uint64_t variant = hash64_murmur3_64(hash_djb2_one_float_64(p_key.energy), uint64_t(p_key.usage));
	gcrs::Id id = hash64_murmur3_64(p_key.source, variant);
	for (;; id++) {
		if (id == 0) {
			continue;
		}
		const TextureKey *key = textures.getptr(id);
		if (!key) {
			break;
		}
		if (key->source == p_key.source && key->usage == p_key.usage && key->energy == p_key.energy) {
			return id;
		}
	}

	// Check before GPU readback, and again for resources whose logical and stored sizes differ.
	if (scene.textures.size() >= gcrs::MAX_ITEMS || (p_texture && !_fits(p_texture->get_width(), p_texture->get_height()))) {
		error = vformat("Invalid or oversized Cycles texture: %s.", p_texture ? p_texture->get_path() : String("panorama"));
		return 0;
	}
	Ref<Image> image = p_texture ? p_texture->get_image() : p_image;
	if (image.is_null() || image->is_empty() || !_fits(image->get_width(), image->get_height())) {
		error = vformat("Cannot capture image or texture exceeds the Cycles scene size limit: %s.", p_texture ? p_texture->get_path() : String("panorama"));
		return 0;
	}
	if (image->is_compressed()) {
		// A texture implementation may return a shared resource. Never decompress it in place.
		Ref<Image> decoded = image->duplicate();
		if (decoded->decompress() != OK || decoded->is_compressed()) {
			error = vformat("Cannot decompress %s for Cycles (%s).", p_texture ? p_texture->get_path() : String("panorama"), Image::get_format_name(image->get_format()));
			return 0;
		}
		image = decoded;
	}

	const int width = image->get_width();
	const int height = image->get_height();
	const size_t count = size_t(width) * height;
	auto pixels = std::make_shared<std::vector<gcrs::Vec4>>();
	pixels->reserve(count);
	const bool color = p_key.usage == Usage::COLOR || p_key.usage == Usage::FORCE_SRGB;
	const bool normal = p_key.usage == Usage::NORMAL || p_key.usage == Usage::INVERTED_NORMAL;
	// Only source_color samplers decode sRGB. Float/HDR textures and sky captures are linear.
	const bool srgb = color && (image->get_format() == Image::FORMAT_RGB8 || image->get_format() == Image::FORMAT_RGBA8);
	for (int y = 0; y < height; y++) {
		for (int x = 0; x < width; x++) {
			Color c = image->get_pixel(x, y);
			if (normal) {
				// Godot stores tangent X/Y even for two-channel compressed normal maps.
				if (p_key.usage == Usage::INVERTED_NORMAL) {
					c.r = 1.0f - c.r;
					c.g = 1.0f - c.g;
				}
				const float nx = c.r * 2.0f - 1.0f;
				const float ny = c.g * 2.0f - 1.0f;
				c.b = 0.5f + 0.5f * Math::sqrt(MAX(0.0f, 1.0f - nx * nx - ny * ny));
			} else if (color) {
				if (srgb) {
					c = c.srgb_to_linear();
				}
				if (p_key.usage == Usage::FORCE_SRGB) {
					c = c.srgb_to_linear();
				}
				c.r *= p_key.energy;
				c.g *= p_key.energy;
				c.b *= p_key.energy;
			}
			pixels->push_back({ c.r, c.g, c.b, c.a });
		}
	}
	texture_bytes += count * sizeof(gcrs::Vec4);
	scene.textures.push_back({ id, uint32_t(width), uint32_t(height), std::move(pixels) });
	textures.insert(id, p_key);
	return id;
}

void CyclesMaterials::_warn(const Material &p_material, const String &p_message) {
	String name = p_material.get_name();
	if (name.is_empty()) {
		name = p_material.get_path();
	}
	if (name.is_empty()) {
		name = vformat("Material #%s", uint64_t(p_material.get_instance_id()));
	}
	warnings += vformat("%s (%s): %s\n", name, p_material.get_class(), p_message);
}

uint32_t CyclesMaterials::add(const Ref<Material> &p_material) {
	const ObjectID id = p_material.is_valid() ? p_material->get_instance_id() : ObjectID();
	if (const uint32_t *index = materials.getptr(id)) {
		return *index;
	}
	if (scene.materials.size() >= gcrs::MAX_ITEMS) {
		error = "Too many materials for a Cycles scene.";
		return 0;
	}
	const uint32_t index = scene.materials.size();
	gcrs::Material &material = scene.materials.emplace_back();
	if (p_material.is_valid()) {
		if (const BaseMaterial3D *base = Object::cast_to<BaseMaterial3D>(p_material.ptr())) {
			_convert(*base, material);
		} else {
			_warn(*p_material.ptr(), "Unsupported shader; using the default Cycles material.");
		}
	}
	materials.insert(id, index);
	return index;
}

void CyclesMaterials::_convert(const BaseMaterial3D &p_material, gcrs::Material &r_material) {
	using M = BaseMaterial3D;
	const Color base = p_material.get_albedo().srgb_to_linear();
	r_material.base = { base.r, base.g, base.b, base.a };
	r_material.vertex_color = p_material.get_flag(M::FLAG_ALBEDO_FROM_VERTEX_COLOR);
	r_material.unshaded = p_material.get_shading_mode() == M::SHADING_MODE_UNSHADED;
	r_material.repeat = p_material.get_flag(M::FLAG_USE_TEXTURE_REPEAT);
	const Vector3 scale = p_material.get_uv1_scale();
	const Vector3 offset = p_material.get_uv1_offset();
	r_material.uv_scale = { float(scale.x), float(scale.y) };
	r_material.uv_offset = { float(offset.x), float(offset.y) };
	r_material.base_map = _texture(p_material.get_texture(M::TEXTURE_ALBEDO), p_material.get_flag(M::FLAG_ALBEDO_TEXTURE_FORCE_SRGB) ? Usage::FORCE_SRGB : Usage::COLOR);

	Vector<String> unsupported;
	if (p_material.get_feature(M::FEATURE_REFRACTION)) {
		// Godot uses (1 - albedo alpha) for the refracted fraction and a screen-space UV offset,
		// not a physical IOR. Use the protocol's glass IOR and avoid applying alpha twice.
		r_material.transmission = CLAMP(1.0f - base.a, 0.0f, 1.0f);
		unsupported.push_back("screen-space refraction (using constant transmission and IOR 1.5)");
	} else if (p_material.get_transparency() == M::TRANSPARENCY_ALPHA_SCISSOR) {
		const float cutoff = p_material.get_alpha_scissor_threshold();
		r_material.alpha_cutoff = cutoff > 0.0f ? cutoff : -1.0f;
	} else if (p_material.get_transparency() != M::TRANSPARENCY_DISABLED) {
		r_material.alpha_cutoff = 0.0f;
		if (p_material.get_transparency() == M::TRANSPARENCY_ALPHA_HASH) {
			unsupported.push_back("alpha hash (using alpha blending)");
		}
	}

	if (!r_material.unshaded) {
		if (Object::cast_to<ORMMaterial3D>(&p_material)) {
			// ORM replaces the individual scalar multipliers, not just their samplers.
			r_material.roughness = 1.0f;
			r_material.metallic = 1.0f;
			r_material.roughness_map = _texture(p_material.get_texture(M::TEXTURE_ORM), Usage::DATA);
			r_material.metallic_map = r_material.roughness_map;
			r_material.roughness_channel = M::TEXTURE_CHANNEL_GREEN;
			r_material.metallic_channel = M::TEXTURE_CHANNEL_BLUE;
		} else {
			r_material.specular = p_material.get_specular();
			r_material.roughness = p_material.get_roughness();
			r_material.metallic = p_material.get_metallic();
			r_material.roughness_map = _texture(p_material.get_texture(M::TEXTURE_ROUGHNESS), Usage::DATA);
			r_material.metallic_map = _texture(p_material.get_texture(M::TEXTURE_METALLIC), Usage::DATA);
			r_material.roughness_channel = p_material.get_roughness_texture_channel();
			r_material.metallic_channel = p_material.get_metallic_texture_channel();
		}
		if (p_material.get_specular_mode() == M::SPECULAR_DISABLED) {
			r_material.specular = 0.0f;
		}
		if (p_material.get_feature(M::FEATURE_NORMAL_MAPPING)) {
			const float strength = p_material.get_normal_scale();
			r_material.normal_strength = Math::abs(strength);
			r_material.normal_map = _texture(p_material.get_texture(M::TEXTURE_NORMAL), strength < 0 ? Usage::INVERTED_NORMAL : Usage::NORMAL);
		}
		if (p_material.get_feature(M::FEATURE_EMISSION)) {
			float energy = p_material.get_emission_energy_multiplier();
			if (GLOBAL_GET_CACHED(bool, "rendering/lights_and_shadows/use_physical_light_units")) {
				energy *= p_material.get_emission_intensity();
			}
			const Color emission = p_material.get_emission().srgb_to_linear() * energy;
			r_material.emission_add = p_material.get_emission_operator() == M::EMISSION_OP_ADD;
			// (constant + map) * energy requires scaling both terms, unlike multiplication.
			r_material.emission_map = _texture(p_material.get_texture(M::TEXTURE_EMISSION), Usage::COLOR, r_material.emission_add ? energy : 1.0f);
			if (r_material.emission_add || r_material.emission_map) {
				r_material.emission = { emission.r, emission.g, emission.b };
			}
			if (r_material.emission_map && p_material.get_flag(M::FLAG_EMISSION_ON_UV2)) {
				unsupported.push_back("UV2 emission (using UV1)");
			}
		}
		if (p_material.get_feature(M::FEATURE_CLEARCOAT)) {
			r_material.coat = p_material.get_clearcoat();
			r_material.coat_roughness = p_material.get_clearcoat_roughness();
			if (p_material.get_texture(M::TEXTURE_CLEARCOAT).is_valid()) {
				unsupported.push_back("clearcoat map");
			}
		}
		if (p_material.get_feature(M::FEATURE_ANISOTROPY)) {
			r_material.anisotropy = Math::abs(p_material.get_anisotropy());
			if (p_material.get_texture(M::TEXTURE_FLOWMAP).is_valid() || p_material.get_anisotropy() < 0) {
				unsupported.push_back("anisotropy direction");
			}
		}
		if (p_material.get_feature(M::FEATURE_SUBSURFACE_SCATTERING)) {
			r_material.subsurface = p_material.get_subsurface_scattering_strength();
			if (p_material.get_texture(M::TEXTURE_SUBSURFACE_SCATTERING).is_valid()) {
				unsupported.push_back("subsurface scattering map");
			}
		}
		if (p_material.get_diffuse_mode() != M::DIFFUSE_BURLEY || p_material.get_specular_mode() == M::SPECULAR_TOON || p_material.get_shading_mode() == M::SHADING_MODE_PER_VERTEX) {
			unsupported.push_back("custom shading model (using Principled BSDF)");
		}
	}

	if (r_material.vertex_color && p_material.get_flag(M::FLAG_SRGB_VERTEX_COLOR)) {
		unsupported.push_back("sRGB vertex colors (assuming linear)");
	}
	if (p_material.get_flag(M::FLAG_UV1_USE_TRIPLANAR)) {
		unsupported.push_back("triplanar mapping (using UV1)");
	}
	if (p_material.get_next_pass().is_valid()) {
		unsupported.push_back("additional material passes");
	}
	if (p_material.get_blend_mode() != M::BLEND_MODE_MIX) {
		unsupported.push_back("custom blending");
	}
	if (p_material.get_billboard_mode() != M::BILLBOARD_DISABLED || p_material.is_grow_enabled() || p_material.get_flag(M::FLAG_FIXED_SIZE)) {
		unsupported.push_back("shader vertex transforms");
	}
	if (p_material.is_proximity_fade_enabled() || p_material.get_distance_fade() != M::DISTANCE_FADE_DISABLED) {
		unsupported.push_back("proximity/distance fade");
	}
	if (p_material.get_flag(M::FLAG_ALBEDO_TEXTURE_MSDF)) {
		unsupported.push_back("MSDF");
	}
	static constexpr struct {
		M::Feature feature;
		const char *name;
	} skipped[] = {
		{ M::FEATURE_RIM, "rim lighting" },
		{ M::FEATURE_AMBIENT_OCCLUSION, "baked occlusion" },
		{ M::FEATURE_HEIGHT_MAPPING, "height mapping" },
		{ M::FEATURE_SUBSURFACE_TRANSMITTANCE, "subsurface transmittance" },
		{ M::FEATURE_BACKLIGHT, "backlighting" },
		{ M::FEATURE_DETAIL, "detail maps" },
		{ M::FEATURE_BENT_NORMAL_MAPPING, "bent normals" },
		{ M::FEATURE_PARTICLES_ANIMATION, "particle animation" },
	};
	for (const auto &entry : skipped) {
		if (p_material.get_feature(entry.feature)) {
			unsupported.push_back(entry.name);
		}
	}
	if (!unsupported.is_empty()) {
		_warn(p_material, "Unsupported in Cycles: " + String(", ").join(unsupported) + ".");
	}
}
