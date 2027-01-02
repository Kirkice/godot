/**************************************************************************/
/*  render_graph_preview.cpp                                              */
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

#include "render_graph_preview.h"

#ifdef DEBUG_ENABLED

#include "servers/rendering/renderer_rd/shaders/render_graph_preview.glsl.gen.h"
#include "servers/rendering/renderer_rd/storage_rd/material_storage.h"

namespace RendererRD::RG {

namespace {
constexpr uint32_t MAX_EDGE = 384;

struct PreviewMode {
	const char *name;
	RD::DataFormat format;
	const char *define;
	bool needs_surface = false;
};

const PreviewMode *get_mode(const String &p_name, const RD::TextureFormat &p_format) {
	if (p_format.texture_type != RD::TEXTURE_TYPE_2D || p_format.samples != RD::TEXTURE_SAMPLES_1 ||
			p_format.width == 0 || p_format.height == 0 || p_format.is_subsampled ||
			!(p_format.usage_bits & RD::TEXTURE_USAGE_SAMPLING_BIT) || (p_format.usage_bits & RD::TEXTURE_USAGE_TRANSIENT_BIT)) {
		return nullptr;
	}

	static constexpr PreviewMode modes[] = {
		{ "AlbedoVisibility", RD::DATA_FORMAT_R8G8B8A8_SRGB, "VIEW_ALBEDO", true },
		{ "OctNormal", RD::DATA_FORMAT_R16G16_SNORM, "VIEW_NORMAL", true },
		{ "NormalRoughness", RD::DATA_FORMAT_R8G8B8A8_UNORM, "VIEW_NORMAL_ROUGHNESS" },
		{ "VoxelGI", RD::DATA_FORMAT_R8G8_UINT, "VIEW_VOXEL_GI" },
		{ "SurfaceModel", RD::DATA_FORMAT_R8G8B8A8_UNORM, "VIEW_SURFACE" },
		{ "Instance", RD::DATA_FORMAT_R8_UINT, "VIEW_INSTANCE", true },
		{ "Instance", RD::DATA_FORMAT_R16_UINT, "VIEW_INSTANCE", true },
		{ "Instance", RD::DATA_FORMAT_R32_UINT, "VIEW_INSTANCE", true },
		{ "InlineIndexDefault", RD::DATA_FORMAT_R8G8B8A8_UINT, "VIEW_INLINE", true },
		{ "SceneColor", RD::DATA_FORMAT_R16G16B16A16_SFLOAT, "VIEW_HDR" },
		{ "PreviousColor", RD::DATA_FORMAT_R16G16B16A16_SFLOAT, "VIEW_HDR" },
		{ "SSAO", RD::DATA_FORMAT_R8_UNORM, "VIEW_MASK" },
		{ "GIAmbient", RD::DATA_FORMAT_R16G16B16A16_SFLOAT, "VIEW_HDR" },
		{ "GIReflection", RD::DATA_FORMAT_R16G16B16A16_SFLOAT, "VIEW_HDR" },
		{ "SSIL", RD::DATA_FORMAT_R16G16B16A16_SFLOAT, "VIEW_HDR" },
		{ "SSR", RD::DATA_FORMAT_R16G16B16A16_SFLOAT, "VIEW_HDR" },
		{ "SSRMipLevel", RD::DATA_FORMAT_R8_UNORM, "VIEW_MASK" },
		{ "SSSIntermediate", RD::DATA_FORMAT_R16G16B16A16_SFLOAT, "VIEW_HDR" },
		{ "ScreenCopy", RD::DATA_FORMAT_R16G16B16A16_SFLOAT, "VIEW_HDR" },
		{ "DepthCopy", RD::DATA_FORMAT_R32_SFLOAT, "VIEW_DEPTH" },
		{ "Specular", RD::DATA_FORMAT_R16G16B16A16_SFLOAT, "VIEW_HDR" },
		{ "Velocity", RD::DATA_FORMAT_R16G16_SFLOAT, "VIEW_VELOCITY" },
		{ "TAAPreviousVelocity", RD::DATA_FORMAT_R16G16_SFLOAT, "VIEW_VELOCITY" },
		{ "TAAHistory", RD::DATA_FORMAT_R16G16B16A16_SFLOAT, "VIEW_HDR" },
		{ "TAAResolved", RD::DATA_FORMAT_R16G16B16A16_SFLOAT, "VIEW_HDR" },
		{ "DLAAOutput", RD::DATA_FORMAT_R16G16B16A16_SFLOAT, "VIEW_HDR" },
		{ "UpscaledColor", RD::DATA_FORMAT_R16G16B16A16_SFLOAT, "VIEW_HDR" },
		{ "NRInput", RD::DATA_FORMAT_R16G16B16A16_SFLOAT, "VIEW_COLOR" },
		{ "NRDepth", RD::DATA_FORMAT_R32_SFLOAT, "VIEW_DEPTH" },
		{ "NRVelocity", RD::DATA_FORMAT_R16G16_SFLOAT, "VIEW_VELOCITY" },
		{ "NROutput", RD::DATA_FORMAT_R16G16B16A16_SFLOAT, "VIEW_COLOR" },
		{ "NRScratch", RD::DATA_FORMAT_R16G16B16A16_SFLOAT, "VIEW_COLOR" },
		{ "NRResolved", RD::DATA_FORMAT_R16G16B16A16_SFLOAT, "VIEW_COLOR" },
		{ "DisplayColor", RD::DATA_FORMAT_R8G8B8A8_UNORM, "VIEW_COLOR" },
		{ "DisplayColor", RD::DATA_FORMAT_R16G16B16A16_SFLOAT, "VIEW_HDR" },
		{ "TonemappedColor", RD::DATA_FORMAT_R16G16B16A16_SFLOAT, "VIEW_COLOR" },
		{ "SMAAColor", RD::DATA_FORMAT_R16G16B16A16_SFLOAT, "VIEW_COLOR" },
		{ "Glow", RD::DATA_FORMAT_R16G16B16A16_SFLOAT, "VIEW_HDR" },
		{ "Exposure", RD::DATA_FORMAT_R32_SFLOAT, "VIEW_MASK" },
		{ "PreviousExposure", RD::DATA_FORMAT_R32_SFLOAT, "VIEW_MASK" },
		// Only the directional atlas is fully cleared before every update.
		{ "DirectionalShadowAtlas", RD::DATA_FORMAT_D16_UNORM, "VIEW_MASK" },
		{ "DirectionalShadowAtlas", RD::DATA_FORMAT_D32_SFLOAT, "VIEW_MASK" },
		{ "Depth", RD::DATA_FORMAT_D32_SFLOAT_S8_UINT, "VIEW_DEPTH" },
		{ "Depth", RD::DATA_FORMAT_D24_UNORM_S8_UINT, "VIEW_DEPTH" },
		{ "Depth", RD::DATA_FORMAT_R32_SFLOAT, "VIEW_DEPTH" },
		{ "DirectionalShadowMask", RD::DATA_FORMAT_R8_UNORM, "VIEW_MASK" },
		{ "UpsampledShadow", RD::DATA_FORMAT_R8_UNORM, "VIEW_MASK" },
		{ "ShadowHistory", RD::DATA_FORMAT_R16G16_SFLOAT, "VIEW_MASK" },
		{ "ShadowHistoryNext", RD::DATA_FORMAT_R16G16_SFLOAT, "VIEW_MASK" },
	};
	for (const PreviewMode &mode : modes) {
		if (p_format.format == mode.format && p_name == mode.name) {
			return &mode;
		}
	}
	return nullptr;
}
} // namespace

bool GraphPreview::supports(const String &p_name, const RD::TextureFormat &p_format) {
	return get_mode(p_name, p_format) != nullptr;
}

String GraphPreview::capture(RD *p_rd, RID p_texture, const String &p_name, RID p_surface, const Callable &p_ready) {
	if (!p_rd || p_rd != RD::get_singleton() || !MaterialStorage::get_singleton() || !p_rd->texture_is_valid(p_texture)) {
		return "Preview texture is no longer available.";
	}
	RD::TextureFormat source = p_rd->texture_get_format(p_texture);
	const PreviewMode *mode = get_mode(p_name, source);
	if (!mode) {
		return "Unsupported preview texture.";
	}
	const bool inline_index = p_name == "InlineIndexDefault";
	if (mode->needs_surface) {
		if (!p_rd->texture_is_valid(p_surface)) {
			return "SurfaceModel is unavailable for this preview.";
		}
		const RD::TextureFormat surface = p_rd->texture_get_format(p_surface);
		if (!supports("SurfaceModel", surface) || (!inline_index && (source.width != surface.width || source.height != surface.height))) {
			return "Incompatible SurfaceModel texture.";
		}
		if (inline_index) {
			// The bound integer texture is a dummy; all six index bits live in SurfaceModel.
			p_texture = p_surface;
			source = surface;
		}
	}

	const uint32_t edge = MAX(source.width, source.height);
	const uint32_t scaled = MIN(edge, MAX_EDGE);
	RD::TextureFormat target;
	target.width = MAX(1u, source.width * scaled / edge);
	target.height = MAX(1u, source.height * scaled / edge);
	target.format = RD::DATA_FORMAT_R8G8B8A8_UNORM;
	target.usage_bits = RD::TEXTURE_USAGE_STORAGE_BIT | RD::TEXTURE_USAGE_CAN_COPY_FROM_BIT;
	if (!p_rd->texture_is_format_supported_for_usage(target.format, target.usage_bits)) {
		return "The rendering device cannot create a preview target.";
	}
	const RID output = p_rd->texture_create(target, RD::TextureView());
	if (output.is_null()) {
		return "Could not allocate the preview target.";
	}

	RenderGraphPreviewShaderRD shader;
	// Full-resolution SSR stores tone-mapped radiance in a mip chain.
	// Half-resolution SSR has already been resolved to linear HDR.
	const char *define = p_name == "SSR" && source.mipmaps > 1 ? "VIEW_SSR_MIPS" : mode->define;
	shader.initialize(Vector<String>{ String("\n#define ") + define + "\n" });
	const RID version = shader.version_create(false);
	const RID program = shader.version_get_shader(version, 0);
	const RID pipeline = program.is_valid() ? p_rd->compute_pipeline_create(program) : RID();
	Error result = ERR_CANT_CREATE;
	if (pipeline.is_valid()) {
		const RID sampler = MaterialStorage::get_singleton()->sampler_rd_get_default(RSE::CANVAS_ITEM_TEXTURE_FILTER_NEAREST, RSE::CANVAS_ITEM_TEXTURE_REPEAT_DISABLED);
		Vector<RD::Uniform> uniforms = {
			RD::Uniform(RD::UNIFORM_TYPE_SAMPLER_WITH_TEXTURE, 0, Vector<RID>{ sampler, p_texture }),
			RD::Uniform(RD::UNIFORM_TYPE_IMAGE, 1, output),
		};
		if (mode->needs_surface && !inline_index) {
			uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_SAMPLER_WITH_TEXTURE, 2, Vector<RID>{ sampler, p_surface }));
		}
		const RID set = p_rd->uniform_set_create(uniforms, program, 0);
		if (set.is_valid()) {
			const RD::ComputeListID list = p_rd->compute_list_begin();
			if (list != RD::INVALID_ID) {
				p_rd->compute_list_bind_compute_pipeline(list, pipeline);
				p_rd->compute_list_bind_uniform_set(list, set, 0);
				p_rd->compute_list_dispatch_threads(list, target.width, target.height, 1);
				p_rd->compute_list_end();
				// Synchronous readback flushes the frame and loses the associated timestamp queries.
				result = p_rd->texture_get_data_async(output, 0, p_ready.bind(target.width, target.height));
			}
		}
	}
	shader.version_free(version); // Also releases the dependent uniform set and compute pipeline.
	p_rd->free_rid(output);

	return result == OK ? String() : String("Could not render or read back the preview.");
}

} // namespace RendererRD::RG

#endif // DEBUG_ENABLED
