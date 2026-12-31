/**************************************************************************/
/*  dlss_nr.cpp                                                           */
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

#include "core/config/project_settings.h"
#include "core/io/file_access.h"
#include "core/os/os.h"
#include "drivers/d3d12/godot_d3dx12.h"

#include "dlss_gpu_info.h"
#include "dlss_nr.h"

#ifdef GODOT_DLSS_COMMUNITY_ENABLED
#include "dlss_community.gen.h"

namespace {

// Optional OptiScaler_DLSSNR D3D12 forwarder ABI, revision 97376162. It owns
// the model module. Never put its directory on the NGX or process search path.
class CommunityDLSSNR final : public GodotDLSSNR {
	using SetFloatSlot = void (*)(int);
	using ProbeFloat = void (*)(void *, const char *, float, int);
	using Evaluate = int (*)(const wchar_t *, const wchar_t *, ID3D12Device *, ID3D12GraphicsCommandList *, void *, void **, ID3D12Resource *, ID3D12Resource *, ID3D12Resource *, ID3D12Resource *, unsigned int, unsigned int, int, int, float, float, float, float, int);
	using Shutdown = int (*)(ID3D12Device *);
	using Release = void (*)(void *);

	ID3D12Device *device = nullptr;
	HMODULE module = nullptr;
	Evaluate evaluate_feature = nullptr;
	Release free_feature = nullptr;
	Shutdown shutdown = nullptr;
	void *features[Settings::MAX_PASSES] = {};
	Char16String model_path;
	Char16String data_path;

	bool initialize() override {
		const String dir = OS::get_singleton()->get_executable_path().get_base_dir();
		for (const DLSSCommunity::File &file : { DLSSCommunity::ADAPTER, DLSSCommunity::MODEL }) {
			const String file_path = dir.path_join(file.path);
			if (!FileAccess::exists(file_path)) {
				WARN_PRINT("DLSS Neural Rendering: missing community runtime " + file_path + ". Keeping DLAA.");
				return false;
			}
			if (FileAccess::get_sha256(file_path) != file.sha256) {
				WARN_PRINT("DLSS Neural Rendering: SHA-256 mismatch for " + file_path + ". Use the adapter and 310.8.SF-v2 model from this build. Keeping DLAA.");
				return false;
			}
			print_verbose("D3D12: DLSS community SHA-256 verified: " + file_path);
		}
		const String adapter = dir.path_join(DLSSCommunity::ADAPTER.path);
		const String model = dir.path_join(DLSSCommunity::MODEL.path);
		const Char16String path = adapter.replace("/", "\\").utf16();
		module = LoadLibraryExW(reinterpret_cast<const wchar_t *>(path.get_data()), nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
		if (!module) {
			WARN_PRINT(vformat("DLSS Neural Rendering: cannot load community forwarder (Windows error %d). Keeping DLAA.", GetLastError()));
			return false;
		}
		const auto set_float_slot = reinterpret_cast<SetFloatSlot>(GetProcAddress(module, "dlssnr_call_set_float_slot"));
		const auto probe_float = reinterpret_cast<ProbeFloat>(GetProcAddress(module, "dlssnr_call_probe_float"));
		evaluate_feature = reinterpret_cast<Evaluate>(GetProcAddress(module, "godot_dlssnr_evaluate_v2"));
		free_feature = reinterpret_cast<Release>(GetProcAddress(module, "dlssnr_call_release"));
		shutdown = reinterpret_cast<Shutdown>(GetProcAddress(module, "godot_dlssnr_shutdown_v1"));
		if (!set_float_slot || !probe_float || !evaluate_feature || !free_feature || !shutdown) {
			WARN_PRINT("DLSS Neural Rendering: incompatible community forwarder exports. Keeping DLAA.");
			return false;
		}
		// This build is restricted to MSVC x64. Verify its NGX float setter once.
		constexpr int float_slot = 6;
		float value = 0.0f;
		probe_float(params, "Godot.NR.Float", 0.625f, float_slot);
		if (NVSDK_NGX_FAILED(params->Get("Godot.NR.Float", &value)) || value != 0.625f) {
			WARN_PRINT("DLSS Neural Rendering: incompatible community NGX parameter ABI. Keeping DLAA.");
			return false;
		}
		set_float_slot(float_slot);
		model_path = model.replace("/", "\\").utf16();
		data_path = OS::get_singleton()->get_user_data_dir().replace("/", "\\").utf16();
		return true;
	}

public:
	explicit CommunityDLSSNR(ID3D12Device *p_device) : device(p_device) {}
	bool needs_control_mask() const override { return false; }

	NVSDK_NGX_Result evaluate(const Frame &p_frame) override {
		params->Set(NVSDK_NGX_Parameter_Jitter_Offset_X, p_frame.jitter_x);
		params->Set(NVSDK_NGX_Parameter_Jitter_Offset_Y, p_frame.jitter_y);
		const Settings &settings = p_frame.settings;
		const bool creating = !features[p_frame.index];
		const int result = evaluate_feature(reinterpret_cast<const wchar_t *>(model_path.get_data()), reinterpret_cast<const wchar_t *>(data_path.get_data()), device, p_frame.list, params, features, p_frame.color, p_frame.depth, p_frame.motion, p_frame.output, p_frame.width, p_frame.height, int(p_frame.reset), p_frame.index, settings.intensity, settings.local_structure, settings.local_tone, settings.skin_structure, int(settings.auto_mask));
		if (creating || result != NVSDK_NGX_Result_Success) {
			print_verbose(vformat("D3D12: DLSS community 310.8.SF-v2 pass %d: %s returned 0x%08x.", p_frame.index + 1, features[p_frame.index] ? "Evaluate" : "Init/Create", uint32_t(result)));
		}
		return result == 0 ? NVSDK_NGX_Result_Fail : NVSDK_NGX_Result(result);
	}

	void release_features(int p_keep) override {
		for (int i = Settings::MAX_PASSES - 1; i >= p_keep; i--) {
			if (features[i]) {
				free_feature(features[i]);
				features[i] = nullptr;
			}
		}
	}

	~CommunityDLSSNR() override {
		if (shutdown && shutdown(device) != NVSDK_NGX_Result_Success) {
			WARN_PRINT("DLSS Neural Rendering: community model shutdown failed.");
		}
		if (module) {
			FreeLibrary(module);
		}
	}
};

} // namespace
#endif // GODOT_DLSS_COMMUNITY_ENABLED

bool OfficialDLSSNR::initialize() {
	int needs_driver = 0;
	if (NVSDK_NGX_SUCCEED(params->Get(NVSDK_NGX_Parameter_DLSSNR_NeedsUpdatedDriver, &needs_driver)) && needs_driver) {
		WARN_PRINT("DLSS Neural Rendering: official NGX requires a newer NVIDIA driver. Keeping DLAA.");
		return false;
	}
	int available = 0;
	const NVSDK_NGX_Result result = params->Get(NVSDK_NGX_Parameter_DLSSNR_Available, &available);
	if (NVSDK_NGX_FAILED(result) || !available) {
		int reason = int(result);
		params->Get(NVSDK_NGX_Parameter_DLSSNR_FeatureInitResult, &reason);
		WARN_PRINT(vformat("DLSS Neural Rendering: official NGX unavailable (0x%08x). Check GPU support and nvngx_dlssnr.dll. Keeping DLAA.", uint32_t(reason)));
		return false;
	}
	return true;
}

GodotDLSSNR *GodotDLSSNR::create(const DLSSGPUInfo &p_gpu, ID3D12Device *p_device) {
	using Backend = DLSSGPUInfo::Backend;
	const int64_t requested = GLOBAL_GET("rendering/anti_aliasing/quality/nvidia_dlss_backend");
	const Backend backend = p_gpu.select_backend(requested);
	if (backend == Backend::UNAVAILABLE) {
		if (requested < int(Backend::AUTO) || requested > int(Backend::COMMUNITY)) {
			WARN_PRINT(vformat("DLSS Neural Rendering: invalid backend setting %d. Keeping DLAA.", requested));
		} else {
			const char *name = requested == int(Backend::AUTO) ? "Auto" : (requested == int(Backend::OFFICIAL) ? "Official" : "Community");
			WARN_PRINT(vformat("DLSS Neural Rendering: %s is not supported on PCI %04X:%04X. Keeping DLAA.", name, p_gpu.vendor_id, p_gpu.device_id));
		}
		return nullptr;
	}
	GodotDLSSNR *provider = nullptr;
	if (backend == Backend::OFFICIAL) {
		provider = memnew(OfficialDLSSNR);
	} else {
#ifdef GODOT_DLSS_COMMUNITY_ENABLED
		provider = memnew(CommunityDLSSNR(p_device));
#else
		WARN_PRINT("DLSS Neural Rendering: this build does not include community support. Rebuild with dlss_community=yes. Keeping DLAA.");
		return nullptr;
#endif
	}
	// Neither provider may mutate the capability block used by DLAA.
	const NVSDK_NGX_Result result = NVSDK_NGX_D3D12_GetCapabilityParameters(&provider->params);
	if (NVSDK_NGX_FAILED(result)) {
		WARN_PRINT(vformat("DLSS Neural Rendering: NGX parameters unavailable (0x%08x). Keeping DLAA.", uint32_t(result)));
		memdelete(provider);
		return nullptr;
	}
	if (!provider->initialize()) {
		memdelete(provider);
		return nullptr;
	}
	print_verbose(vformat("D3D12: DLSS Neural Rendering backend: %s (%s).", backend == Backend::OFFICIAL ? "Official NGX" : "Community SF-v2", requested == int(Backend::AUTO) ? "Auto" : "Manual"));
	return provider;
}

#endif // GODOT_NGX_ENABLED
