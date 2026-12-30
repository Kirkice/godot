/**************************************************************************/
/*  dlss_nr.h                                                             */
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

#pragma once

#include <nvsdk_ngx.h>
#include <nvsdk_ngx_defs_dlssnr.h>

// The RTX Remix SDK supplies the feature definitions, but not the D3D12
// convenience wrapper. Use the NGX core API, never load the snippet directly.
class GodotDLSSNR {
	NVSDK_NGX_Parameter *params = nullptr;
	NVSDK_NGX_Handle *feature = nullptr;
	bool probed = false;
	bool supported = false;
	NVSDK_NGX_Result probe_result = NVSDK_NGX_Result_Fail;

public:
	bool available() {
		if (!probed) {
			probed = true;
			int value = 0;
			probe_result = NVSDK_NGX_D3D12_GetCapabilityParameters(&params);
			if (NVSDK_NGX_SUCCEED(probe_result)) {
				probe_result = params->Get(NVSDK_NGX_Parameter_DLSSNR_Available, &value);
			}
			supported = NVSDK_NGX_SUCCEED(probe_result) && value != 0;
		}
		return supported;
	}

	NVSDK_NGX_Result get_probe_result() const { return probe_result; }

	// Called after the queue has drained, before NGX shutdown or a size change.
	void release() {
		if (feature) {
			NVSDK_NGX_D3D12_ReleaseFeature(feature);
			feature = nullptr;
		}
		if (params) {
			NVSDK_NGX_D3D12_DestroyParameters(params);
			params = nullptr;
		}
		probed = false;
		supported = false;
	}

	NVSDK_NGX_Result evaluate(ID3D12GraphicsCommandList *p_list, ID3D12Resource *p_color, ID3D12Resource *p_depth, ID3D12Resource *p_motion, ID3D12Resource *p_output, float p_jitter_x, float p_jitter_y, bool p_reset, ID3D12Resource *p_mask) {
		if (!available()) {
			return NVSDK_NGX_Result_FAIL_FeatureNotSupported;
		}
		const D3D12_RESOURCE_DESC desc = p_color->GetDesc();
		const unsigned int width = (unsigned int)desc.Width;
		const unsigned int height = desc.Height;
		if (!feature) {
			params->Reset();
			params->Set(NVSDK_NGX_Parameter_CreationNodeMask, 1u);
			params->Set(NVSDK_NGX_Parameter_VisibilityNodeMask, 1u);
			params->Set(NVSDK_NGX_Parameter_DLSSNR_Width, width);
			params->Set(NVSDK_NGX_Parameter_DLSSNR_Height, height);
			params->Set(NVSDK_NGX_Parameter_DLSSNR_Hint_Render_Preset, int(NVSDK_NGX_DLSSNR_Hint_Render_Preset_B));
			NVSDK_NGX_Result result = NVSDK_NGX_D3D12_CreateFeature(p_list, NVSDK_NGX_Feature_DLSSNR, params, &feature);
			if (NVSDK_NGX_FAILED(result)) {
				supported = false;
				return result;
			}
			p_reset = true;
		}

		// All five textures cover the full viewport at native resolution.
#define SET_NR_TEXTURE(m_slot, m_resource) \
	params->Set(NVSDK_NGX_Parameter_DLSSNR_##m_slot, m_resource); \
	params->Set(NVSDK_NGX_Parameter_DLSSNR_##m_slot##SubrectBaseX, 0u); \
	params->Set(NVSDK_NGX_Parameter_DLSSNR_##m_slot##SubrectBaseY, 0u); \
	params->Set(NVSDK_NGX_Parameter_DLSSNR_##m_slot##SubrectWidth, width); \
	params->Set(NVSDK_NGX_Parameter_DLSSNR_##m_slot##SubrectHeight, height)
		SET_NR_TEXTURE(Color, p_color);
		SET_NR_TEXTURE(Output, p_output);
		SET_NR_TEXTURE(Depth, p_depth);
		SET_NR_TEXTURE(MVec, p_motion);
		SET_NR_TEXTURE(ControlMask, p_mask);
#undef SET_NR_TEXTURE
		params->Set(NVSDK_NGX_Parameter_DLSSNR_Enabled, 1);
		params->Set(NVSDK_NGX_Parameter_DLSSNR_Reset, int(p_reset));
		params->Set(NVSDK_NGX_Parameter_DLSSNR_DepthInverted, 1);
		params->Set(NVSDK_NGX_Parameter_DLSSNR_MVecScaleX, float(width));
		params->Set(NVSDK_NGX_Parameter_DLSSNR_MVecScaleY, float(height));
		params->Set(NVSDK_NGX_Parameter_Jitter_Offset_X, p_jitter_x);
		params->Set(NVSDK_NGX_Parameter_Jitter_Offset_Y, p_jitter_y);
		params->Set(NVSDK_NGX_Parameter_DLSSNR_Intensity, 1.0f);
		params->Set(NVSDK_NGX_Parameter_DLSSNR_Style, 0u);
		params->Set(NVSDK_NGX_Parameter_DLSSNR_LocalToneStrength, 0.3f);
		params->Set(NVSDK_NGX_Parameter_DLSSNR_LocalStructureStrength, 0.7f);
		params->Set(NVSDK_NGX_Parameter_DLSSNR_SkinStructureStrength, 0.5f);
		params->Set(NVSDK_NGX_Parameter_DLSSNR_UseAutoMask, 1);
		params->Set(NVSDK_NGX_Parameter_DLSSNR_MaskBlendMode, int(NVSDK_NGX_DLSSNR_Mask_Blend_Mode_Min));
		params->Set(NVSDK_NGX_Parameter_DLSSNR_UICorrection, 0);
		const NVSDK_NGX_Result result = NVSDK_NGX_D3D12_EvaluateFeature(p_list, feature, params, nullptr);
		supported = NVSDK_NGX_SUCCEED(result);
		return result;
	}
};
