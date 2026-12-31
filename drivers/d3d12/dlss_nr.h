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

#include "servers/rendering/rendering_server_types.h"

#include <nvsdk_ngx.h>
#include <nvsdk_ngx_defs_dlssnr.h>

struct DLSSGPUInfo;

class GodotDLSSNR {
protected:
	using Settings = RenderingServerTypes::DLSSNRSettings;
	// Evaluations are serialized on one command list. Only the feature handles
	// retain temporal history; the parameter block is a shared call argument.
	NVSDK_NGX_Parameter *params = nullptr;
	virtual bool initialize() = 0;

public:
	struct Frame {
		ID3D12GraphicsCommandList *list;
		ID3D12Resource *color;
		ID3D12Resource *depth;
		ID3D12Resource *motion;
		ID3D12Resource *output;
		ID3D12Resource *mask;
		unsigned int width;
		unsigned int height;
		float jitter_x;
		float jitter_y;
		bool reset;
		int index;
		const Settings &settings;
	};

	static GodotDLSSNR *create(const DLSSGPUInfo &p_gpu, ID3D12Device *p_device);
	virtual bool needs_control_mask() const = 0;
	virtual NVSDK_NGX_Result evaluate(const Frame &p_frame) = 0;
	// The queue must be idle before resizing or shutting down.
	virtual void release_features(int p_keep = 0) = 0;
	virtual ~GodotDLSSNR() {
		if (params) {
			NVSDK_NGX_D3D12_DestroyParameters(params);
		}
	}
};

// The official provider uses only NGX core for capability discovery and dispatch.
class OfficialDLSSNR final : public GodotDLSSNR {
	NVSDK_NGX_Handle *features[Settings::MAX_PASSES] = {};
	bool initialize() override;

public:
	bool needs_control_mask() const override { return true; }

	void release_features(int p_keep) override {
		for (int i = Settings::MAX_PASSES - 1; i >= p_keep; i--) {
			if (features[i]) {
				NVSDK_NGX_D3D12_ReleaseFeature(features[i]);
				features[i] = nullptr;
			}
		}
	}

	NVSDK_NGX_Result evaluate(const Frame &p_frame) override {
		const unsigned int width = p_frame.width;
		const unsigned int height = p_frame.height;
		NVSDK_NGX_Handle *&feature = features[p_frame.index];
		const Settings &settings = p_frame.settings;
		const bool reset = p_frame.reset || !feature;
		if (!feature) {
			params->Reset();
			params->Set(NVSDK_NGX_Parameter_CreationNodeMask, 1u);
			params->Set(NVSDK_NGX_Parameter_VisibilityNodeMask, 1u);
			params->Set(NVSDK_NGX_Parameter_DLSSNR_Width, width);
			params->Set(NVSDK_NGX_Parameter_DLSSNR_Height, height);
			params->Set(NVSDK_NGX_Parameter_DLSSNR_Hint_Render_Preset, int(NVSDK_NGX_DLSSNR_Hint_Render_Preset_B));
			NVSDK_NGX_Result result = NVSDK_NGX_D3D12_CreateFeature(p_frame.list, NVSDK_NGX_Feature_DLSSNR, params, &feature);
			if (NVSDK_NGX_FAILED(result)) {
				feature = nullptr;
				return result;
			}
			for (int i = 0; i < p_frame.index; i++) {
				if (features[i] == feature) {
					feature = nullptr;
					return NVSDK_NGX_Result_FAIL_FeatureAlreadyExists;
				}
			}
		}

		// All five textures cover the full viewport at native resolution.
#define SET_NR_TEXTURE(m_slot, m_resource) \
	params->Set(NVSDK_NGX_Parameter_DLSSNR_##m_slot, m_resource); \
	params->Set(NVSDK_NGX_Parameter_DLSSNR_##m_slot##SubrectBaseX, 0u); \
	params->Set(NVSDK_NGX_Parameter_DLSSNR_##m_slot##SubrectBaseY, 0u); \
	params->Set(NVSDK_NGX_Parameter_DLSSNR_##m_slot##SubrectWidth, width); \
	params->Set(NVSDK_NGX_Parameter_DLSSNR_##m_slot##SubrectHeight, height)
		SET_NR_TEXTURE(Color, p_frame.color);
		SET_NR_TEXTURE(Output, p_frame.output);
		SET_NR_TEXTURE(Depth, p_frame.depth);
		SET_NR_TEXTURE(MVec, p_frame.motion);
		SET_NR_TEXTURE(ControlMask, p_frame.mask);
#undef SET_NR_TEXTURE
		params->Set(NVSDK_NGX_Parameter_DLSSNR_Enabled, 1);
		params->Set(NVSDK_NGX_Parameter_DLSSNR_Reset, int(reset));
		params->Set(NVSDK_NGX_Parameter_DLSSNR_DepthInverted, 1);
		params->Set(NVSDK_NGX_Parameter_DLSSNR_MVecScaleX, float(width));
		params->Set(NVSDK_NGX_Parameter_DLSSNR_MVecScaleY, float(height));
		params->Set(NVSDK_NGX_Parameter_Jitter_Offset_X, p_frame.jitter_x);
		params->Set(NVSDK_NGX_Parameter_Jitter_Offset_Y, p_frame.jitter_y);
		params->Set(NVSDK_NGX_Parameter_DLSSNR_Intensity, settings.intensity);
		params->Set(NVSDK_NGX_Parameter_DLSSNR_Style, 0u);
		params->Set(NVSDK_NGX_Parameter_DLSSNR_LocalToneStrength, settings.local_tone);
		params->Set(NVSDK_NGX_Parameter_DLSSNR_LocalStructureStrength, settings.local_structure);
		params->Set(NVSDK_NGX_Parameter_DLSSNR_SkinStructureStrength, settings.skin_structure);
		params->Set(NVSDK_NGX_Parameter_DLSSNR_UseAutoMask, int(settings.auto_mask));
		params->Set(NVSDK_NGX_Parameter_DLSSNR_MaskBlendMode, int(NVSDK_NGX_DLSSNR_Mask_Blend_Mode_Min));
		params->Set(NVSDK_NGX_Parameter_DLSSNR_UICorrection, 0);
		return NVSDK_NGX_D3D12_EvaluateFeature(p_frame.list, feature, params, nullptr);
	}
};
