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
#include "servers/rendering/rendering_server.h"

#include <dxgi1_6.h>
#include <nvsdk_ngx_helpers.h>

#include "dlss_gpu_info.h"
#include "dlss_nr.h"

struct RenderingDeviceDriverD3D12::DLSSSession {
	DLSSGPUInfo gpu;
	NVSDK_NGX_Parameter *parameters = nullptr;
	NVSDK_NGX_Handle *dlaa = nullptr;
	GodotDLSSNR *nr = nullptr;
	bool nr_probed = false;
	RenderingServerTypes::DLSSNRSettings nr_settings;
	int nr_pass_limit = RenderingServerTypes::DLSSNRSettings::MAX_PASSES;
	bool nr_reset = false;
	Vector2i size;
	Vector2i nr_size;
	uint32_t last_frame = 0;
	uint32_t last_nr_frame = 0;
	bool failed = false;

	void release_features() {
		if (nr) {
			nr->release_features();
			nr_size = Vector2i();
		}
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
	// Use the adapter passed to CreateDevice, not the initial enumeration
	// index: an XR backend can override the selected adapter.
	DXGI_ADAPTER_DESC desc = {};
	if (FAILED(adapter->GetDesc(&desc))) {
		WARN_PRINT("DLSS: cannot identify the active D3D12 adapter. Keeping TAA.");
		return false;
	}
	const DLSSGPUInfo gpu{ desc.VendorId, desc.DeviceId };
	print_verbose(vformat("D3D12: DLSS adapter: %s (PCI %04X:%04X).", String(desc.Description), gpu.vendor_id, gpu.device_id));
	if (!gpu.is_nvidia()) {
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
	dlss_session->gpu = gpu;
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

bool RenderingDeviceDriverD3D12::dlss_nr_available(Size2i p_native_size, int p_resolution, Size2i &r_work_size, bool &r_needs_control_mask, int &r_passes) {
	if (!dlss_available()) {
		return false;
	}
	DLSSSession &session = *dlss_session;
	if (!session.nr_probed) {
		session.nr_probed = true;
		session.nr = GodotDLSSNR::create(session.gpu, device.Get());
	}
	if (!session.nr || !session.nr_pass_limit) {
		return false;
	}
	r_passes = MIN(r_passes, session.nr_pass_limit);
	r_work_size = session.gpu.work_size(p_native_size, p_resolution);
	r_needs_control_mask = session.nr->needs_control_mask();
	return true;
}

void RenderingDeviceDriverD3D12::_dlss_shutdown() {
	if (!dlss_session) {
		return;
	}
	dlss_session->release_features();
	if (dlss_session->nr) {
		memdelete(dlss_session->nr);
	}
	if (dlss_session->parameters) {
		NVSDK_NGX_D3D12_DestroyParameters(dlss_session->parameters);
	}
	memdelete(dlss_session);
	dlss_session = nullptr;
	NVSDK_NGX_D3D12_Shutdown1(device.Get());
}

void RenderingDeviceDriverD3D12::dlss_evaluate(CommandBufferID p_cmd, ID3D12Resource *p_color, ID3D12Resource *p_depth, ID3D12Resource *p_motion, ID3D12Resource *p_output, Vector2 p_jitter, bool p_reset, int p_pass, ID3D12Resource *p_control_mask, const RenderingServerTypes::DLSSNRSettings &p_settings) {
	if (!dlss_available() || p_pass > dlss_session->nr_pass_limit) {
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
	Vector2i &feature_size = p_pass ? session.nr_size : session.size;
	uint32_t &last_frame = p_pass ? session.last_nr_frame : session.last_frame;
	// The community runtime reads tuning at creation. Growing the chain only
	// adds new handles, but shrinking it must wait for the old GPU work.
	const bool recreate = feature_size != size || (p_pass == 1 && !session.nr_settings.same_model(p_settings));
	if (recreate || (p_pass == 1 && p_settings.passes < session.nr_settings.passes)) {
		if (feature_size != Vector2i()) {
			// The current frame's DLAA may already be recorded when only NR changes size.
			ERR_FAIL_COND_MSG(last_frame == frames_drawn, "DLSS supports one viewport per device.");
			Microsoft::WRL::ComPtr<ID3D12Fence> fence;
			ERR_FAIL_COND(FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(fence.GetAddressOf()))));
			ERR_FAIL_COND(FAILED(dlss_queue->Signal(fence.Get(), 1)));
			ERR_FAIL_COND(FAILED(fence->SetEventOnCompletion(1, nullptr)));
			if (p_pass) {
				session.nr->release_features(recreate ? 0 : p_settings.passes);
			} else {
				session.release_features();
			}
		}
		feature_size = size;
		p_reset = true;
	}
	last_frame = frames_drawn;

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

	if (p_pass) {
		if (p_pass == 1) {
			session.nr_reset = p_reset || session.nr_settings.passes != p_settings.passes;
			session.nr_settings = p_settings;
		}
		const GodotDLSSNR::Frame frame = { cmd->cmd_list.Get(), p_color, p_depth, p_motion, p_output, p_control_mask, uint32_t(size.width), uint32_t(size.height), p_jitter.x, p_jitter.y, session.nr_reset, p_pass - 1, p_settings };
		const NVSDK_NGX_Result result = session.nr->evaluate(frame);
		if (NVSDK_NGX_FAILED(result)) {
			// Each output was seeded with its input. Keep the successful prefix
			// if the runtime cannot allocate another independent history.
			session.nr_pass_limit = p_pass - 1;
			WARN_PRINT(vformat("DLSS Neural Rendering pass %d failed (0x%08x). Keeping DLAA with %d neural passes for this device.", p_pass, uint32_t(result), session.nr_pass_limit));
			return;
		}
		RS::get_singleton()->set_dlss_neural_rendering_status(int(session.gpu.profile().backend), size, p_pass);
		if (session.nr_reset && p_pass == p_settings.passes) {
			print_verbose(vformat("D3D12: DLSS Neural Rendering active at %dx%d. Passes: %d, intensity: %.2f, structure: %.2f, tone: %.2f, skin: %.2f, auto mask: %d.", size.width, size.height, p_pass, p_settings.intensity, p_settings.local_structure, p_settings.local_tone, p_settings.skin_structure, int(p_settings.auto_mask)));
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
