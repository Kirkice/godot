/**************************************************************************/
/*  dlssnr_community.cpp                                                  */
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

// Standalone DLL only. The external OptiScaler_DLSSNR source and the resulting
// combined binary are subject to upstream's GPL-3.0 license. Not part of SCons.
// From an x64 MSVC prompt, with OptiScaler/dlssnr/forwarder at 97376162:
// cl /std:c++17 /O2 /MD /LD /I<forwarder-dir> dlssnr_community.cpp d3d12.lib /Fe:nvngx.dll_dlssnr.dll
#include <dlssnr_forwarder.cpp>

// Keep the version-specific positional ABI and tuning on the adapter side.
extern "C" __declspec(dllexport) int godot_dlssnr_evaluate_v2(const wchar_t *p_model, const wchar_t *p_data, ID3D12Device *p_device, ID3D12GraphicsCommandList *p_list, void *p_params, void **p_features, ID3D12Resource *p_color, ID3D12Resource *p_depth, ID3D12Resource *p_motion, ID3D12Resource *p_output, unsigned int p_width, unsigned int p_height, int p_reset, int p_index, float p_intensity, float p_structure, float p_tone, float p_skin, int p_auto_mask) {
	void *&feature = p_features[p_index];
	if (!feature) {
		feature = dlssnr_call_create(p_model, p_data, p_device, p_list, p_params, p_width, p_height, 0, p_intensity, 0, p_structure, p_tone, p_skin, p_auto_mask, 0);
		if (!feature) {
			return dlssnr_call_last_init == 1 ? dlssnr_call_last_create : dlssnr_call_last_init;
		}
		for (int i = 0; i < p_index; i++) {
			if (feature == p_features[i]) {
				feature = nullptr;
				return 0; // Reusing a temporal history twice in one frame is invalid.
			}
		}
		p_reset = 1;
	}
	return dlssnr_call_evaluate(p_list, feature, p_params, p_color, p_depth, p_motion, p_output, p_width, p_height, p_width, p_height, 1, p_reset, p_intensity, 0, p_structure, p_tone, p_skin, p_auto_mask, float(p_width), float(p_height));
}

// Upstream releases features but retains the model until process detach. Pair
// its Init_Ext and LoadLibrary here while the owning D3D12 device is still live.
extern "C" __declspec(dllexport) int godot_dlssnr_shutdown_v1(ID3D12Device *p_device) {
	int result = 1;
	if (g_snip.initialised) {
		using Shutdown = int (*)(ID3D12Device *);
		const auto shutdown = reinterpret_cast<Shutdown>(GetProcAddress(g_snip.module, "NVSDK_NGX_D3D12_Shutdown1"));
		result = shutdown ? shutdown(p_device) : 0;
	}
	if (g_snip.module) {
		FreeLibrary(g_snip.module);
		g_snip = {};
	}
	return result;
}
