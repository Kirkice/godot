/**************************************************************************/
/*  dlss_d3d12.cpp                                                        */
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

#ifdef GODOT_NGX_ENABLED

#include "rendering_device_driver_d3d12.h"

#include "core/os/os.h"
#include "core/version.h"

#include <nvsdk_ngx_helpers.h>

#include "dlss_nr.h"

struct RenderingDeviceDriverD3D12::DLSSSession {
	NVSDK_NGX_Parameter *parameters = nullptr;
	NVSDK_NGX_Handle *dlaa = nullptr;
	GodotDLSSNR nr;
	Vector2i size;
	uint32_t last_frame = 0;
	bool failed = false;

	void release_features() {
		nr.release();
		if (dlaa) {
			NVSDK_NGX_D3D12_ReleaseFeature(dlaa);
			dlaa = nullptr;
		}
	}

	NVSDK_NGX_Result evaluate_dlaa(ID3D12GraphicsCommandList *p_list, ID3D12Resource *p_color, ID3D12Resource *p_depth, ID3D12Resource *p_motion, ID3D12Resource *p_output, Vector2 p_jitter, bool p_reset) {
		if (!dlaa) {
			NVSDK_NGX_DLSS_Create_Params create = {};
			create.Feature.InWidth = create.Feature.InTargetWidth = size.width;
			create.Feature.InHeight = create.Feature.InTargetHeight = size.height;
			create.Feature.InPerfQualityValue = NVSDK_NGX_PerfQuality_Value_DLAA;
			create.InFeatureCreateFlags = NVSDK_NGX_DLSS_Feature_Flags_IsHDR | NVSDK_NGX_DLSS_Feature_Flags_DepthInverted |
					NVSDK_NGX_DLSS_Feature_Flags_MVLowRes | NVSDK_NGX_DLSS_Feature_Flags_AutoExposure;
			parameters->Reset();
			NVSDK_NGX_Result result = NGX_D3D12_CREATE_DLSS_EXT(p_list, 1, 1, &dlaa, parameters, &create);
			if (NVSDK_NGX_FAILED(result)) {
				return result;
			}
			print_verbose(vformat("D3D12: Created NVIDIA DLAA at %dx%d.", size.width, size.height));
			p_reset = true;
		}

		NVSDK_NGX_D3D12_DLSS_Eval_Params eval = {};
		eval.Feature.pInColor = p_color;
		eval.Feature.pInOutput = p_output;
		eval.pInDepth = p_depth;
		eval.pInMotionVectors = p_motion;
		eval.InRenderSubrectDimensions.Width = size.width;
		eval.InRenderSubrectDimensions.Height = size.height;
		// Forward+ stores unjittered previous UV minus current UV. NGX expects the same displacement in pixels.
		eval.InMVScaleX = size.width;
		eval.InMVScaleY = size.height;
		eval.InJitterOffsetX = p_jitter.x;
		eval.InJitterOffsetY = p_jitter.y;
		eval.InReset = p_reset;
		return NGX_D3D12_EVALUATE_DLSS_EXT(p_list, dlaa, parameters, &eval);
	}
};

bool RenderingDeviceDriverD3D12::dlss_available() {
	if (dlss_probed) {
		return dlss_session && !dlss_session->failed;
	}
	dlss_probed = true;
	if (context_device.vendor != RenderingContextDriver::Vendor::VENDOR_NVIDIA) {
		return false;
	}

	static constexpr const char *project_id = "89d8852c-b86e-4e0c-8572-124ed59d863a";
	const Char16String data_path = OS::get_singleton()->get_user_data_dir().replace("/", "\\").utf16();
	const Char16String runtime_dir = OS::get_singleton()->get_executable_path().get_base_dir().replace("/", "\\").utf16();
	const wchar_t *path = reinterpret_cast<const wchar_t *>(runtime_dir.get_data());
	NVSDK_NGX_FeatureCommonInfo info = {};
	info.PathListInfo.Path = &path;
	info.PathListInfo.Length = 1;
	NVSDK_NGX_Result result = NVSDK_NGX_D3D12_Init_with_ProjectID(project_id, NVSDK_NGX_ENGINE_TYPE_CUSTOM, GODOT_VERSION_NUMBER, reinterpret_cast<const wchar_t *>(data_path.get_data()), device.Get(), &info);
	if (NVSDK_NGX_FAILED(result)) {
		WARN_PRINT(vformat("NVIDIA NGX initialization failed (0x%08x).", (uint32_t)result));
		return false;
	}

	dlss_session = memnew(DLSSSession);
	result = NVSDK_NGX_D3D12_GetCapabilityParameters(&dlss_session->parameters);
	int available = 0;
	if (NVSDK_NGX_SUCCEED(result)) {
		result = NVSDK_NGX_Parameter_GetI(dlss_session->parameters, NVSDK_NGX_Parameter_SuperSampling_Available, &available);
	}
	if (NVSDK_NGX_FAILED(result) || !available) {
		WARN_PRINT("NVIDIA NGX Super Sampling is unavailable. Check GPU support, the NVIDIA driver and nvngx_dlss.dll.");
		_dlss_shutdown();
		return false;
	}
	return true;
}

bool RenderingDeviceDriverD3D12::dlss_nr_available() {
	if (!dlss_available()) {
		return false;
	}
	if (!dlss_session->nr.available()) {
		WARN_PRINT_ONCE(vformat("DLSS Neural Rendering unavailable (NGX capability query: 0x%08x). Check the NVIDIA driver and nvngx_dlssnr.dll. Keeping DLAA.", (uint32_t)dlss_session->nr.get_probe_result()));
		return false;
	}
	return true;
}

void RenderingDeviceDriverD3D12::_dlss_shutdown() {
	if (!dlss_session) {
		return;
	}
	dlss_session->release_features();
	if (dlss_session->parameters) {
		NVSDK_NGX_D3D12_DestroyParameters(dlss_session->parameters);
	}
	memdelete(dlss_session);
	dlss_session = nullptr;
	NVSDK_NGX_D3D12_Shutdown1(device.Get());
}

void RenderingDeviceDriverD3D12::dlss_evaluate(CommandBufferID p_cmd, ID3D12Resource *p_color, ID3D12Resource *p_depth, ID3D12Resource *p_motion, ID3D12Resource *p_output, Vector2 p_jitter, bool p_reset, ID3D12Resource *p_control_mask) {
	if (!dlss_available() || (p_control_mask && !dlss_session->nr.available())) {
		return;
	}

	ID3D12Resource *resources[] = { p_color, p_depth, p_motion, p_output, p_control_mask };
	const uint32_t resource_count = p_control_mask ? 5 : 4;
	Vector2i size;
	for (uint32_t i = 0; i < resource_count; i++) {
		ID3D12Resource *resource = resources[i];
		ERR_FAIL_NULL(resource);
		const D3D12_RESOURCE_DESC desc = resource->GetDesc();
		ERR_FAIL_COND(desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || desc.DepthOrArraySize != 1 || desc.SampleDesc.Count != 1);
		const Vector2i resource_size(desc.Width, desc.Height);
		if (resource == p_color) {
			size = resource_size;
		}
		ERR_FAIL_COND(resource_size != size);
	}

	DLSSSession &session = *dlss_session;
	if (session.size != size) {
		if (session.size != Vector2i()) {
			// A queue fence covers submitted frames, but not another viewport still being recorded.
			ERR_FAIL_COND_MSG(session.last_frame == frames_drawn, "DLSS supports one viewport per device.");
			Microsoft::WRL::ComPtr<ID3D12Fence> fence;
			ERR_FAIL_COND(FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(fence.GetAddressOf()))));
			ERR_FAIL_COND(FAILED(dlss_queue->Signal(fence.Get(), 1)));
			ERR_FAIL_COND(FAILED(fence->SetEventOnCompletion(1, nullptr)));
			session.release_features();
		}
		session.size = size;
		p_reset = true;
	}
	session.last_frame = frames_drawn;

	CommandBufferInfo *cmd = (CommandBufferInfo *)p_cmd.id;
	// Enhanced barriers come from the callback's declared RD graph usages. Legacy transitions
	// normally happen while preparing uniform sets, which a native callback does not bind.
	if (!barrier_capabilities.enhanced_barriers_supported) {
		TextureInfo *textures[std_size(resources)];
		{
			MutexLock lock(dlss_textures_mutex);
			for (uint32_t i = 0; i < resource_count; i++) {
				TextureInfo **texture = dlss_legacy_textures.getptr(resources[i]);
				ERR_FAIL_NULL(texture);
				textures[i] = *texture;
			}
		}
		for (uint32_t i = 0; i < resource_count; i++) {
			TextureInfo *texture = textures[i];
			const uint32_t planes = (texture->desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) ? format_get_plane_count(texture->format) : 1;
			_resource_transition_batch(cmd, texture, 0, planes, texture->resource == p_output ? D3D12_RESOURCE_STATE_UNORDERED_ACCESS : D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
		}
		_resource_transitions_flush(cmd);
	}

	// Both creation and evaluation may overwrite command list state, including on failure.
	cmd->graphics_pso = nullptr;
	cmd->graphics_root_signature_crc = 0;
	cmd->compute_pso = nullptr;
	cmd->compute_root_signature_crc = 0;
	cmd->pending_dyn_params = true;
	cmd->descriptor_heaps_set = false;

	if (p_control_mask) {
		const NVSDK_NGX_Result result = session.nr.evaluate(cmd->cmd_list.Get(), p_color, p_depth, p_motion, p_output, p_jitter.x, p_jitter.y, p_reset, p_control_mask);
		if (NVSDK_NGX_FAILED(result)) {
			WARN_PRINT(vformat("DLSS neural rendering failed (0x%08x). Keeping the DLAA image.", (uint32_t)result));
		} else if (p_reset) {
			print_verbose(vformat("D3D12: DLSS Neural Rendering active at %dx%d.", size.width, size.height));
		}
	} else {
		NVSDK_NGX_Result result = session.evaluate_dlaa(cmd->cmd_list.Get(), p_color, p_depth, p_motion, p_output, p_jitter, p_reset);
		if (NVSDK_NGX_FAILED(result)) {
			session.failed = true;
			WARN_PRINT(vformat("DLAA failed (0x%08x). Disabling DLSS for this device.", (uint32_t)result));
		}
	}
}

#endif // GODOT_NGX_ENABLED
