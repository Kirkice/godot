#pragma once

#include "core/io/image.h"
#include "core/templates/hash_map.h"
#include "protocol/scene.h"

class BaseMaterial3D;
class Material;
class Texture2D;

class CyclesMaterials {
	enum class Usage { COLOR, FORCE_SRGB, DATA, NORMAL, INVERTED_NORMAL, PANORAMA };
	struct TextureKey {
		uint64_t source;
		Usage usage;
		float energy;
	};

	gcrs::SceneData &scene;
	String &error;
	String &warnings;
	HashMap<ObjectID, uint32_t> materials;
	HashMap<gcrs::Id, TextureKey> textures;
	uint64_t texture_bytes = 0;

	bool _fits(int p_width, int p_height) const;
	gcrs::Id _texture(const Ref<Texture2D> &p_texture, Usage p_usage, float p_energy = 1.0f);
	gcrs::Id _capture(const TextureKey &p_key, const Texture2D *p_texture, const Ref<Image> &p_image);
	void _convert(const BaseMaterial3D &p_material, gcrs::Material &r_material);
	void _warn(const Material &p_material, const String &p_message);

public:
	CyclesMaterials(gcrs::SceneData &r_scene, String &r_error, String &r_warnings);
	uint32_t add(const Ref<Material> &p_material);
	gcrs::Id panorama(const Ref<Image> &p_image, uint64_t p_stable_id); // Linear sky capture.
	gcrs::Id panorama(const Ref<Texture2D> &p_texture); // PanoramaSkyMaterial source_color.
	uint64_t get_texture_bytes() const { return texture_bytes; }
};
