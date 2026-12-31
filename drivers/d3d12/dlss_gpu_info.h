/**************************************************************************/
/*  dlss_gpu_info.h                                                       */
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

#include "core/math/vector2i.h"
#include "servers/rendering/rendering_context_driver.h"

struct DLSSGPUInfo {
	uint32_t vendor_id = 0;
	uint32_t device_id = 0;

	// The first three values match the nvidia_dlss_backend project setting.
	enum class Backend {
		AUTO,
		OFFICIAL,
		COMMUNITY,
		UNAVAILABLE,
	};

	constexpr bool is_nvidia() const {
		return vendor_id == RenderingContextDriver::Vendor::VENDOR_NVIDIA;
	}

	struct Profile {
		Backend backend;
		int quarters;
	};

	constexpr Profile profile() const {
		if (!is_nvidia()) {
			return { Backend::UNAVAILABLE, 0 };
		}

		// GeForce PCI IDs from NVIDIA/open-gpu-kernel-modules README.md (f6913565).
		// Architecture ranges also contain workstation GPUs and the RTX 3050 A.
		switch (device_id) {
			case 0x2684: // RTX 4090 / D
			case 0x2685:
			case 0x2717: // RTX 4090 Laptop
			case 0x2757:
				return { Backend::COMMUNITY, 4 };

			case 0x2689: // RTX 4070 Ti SUPER
			case 0x2702: // RTX 4080 SUPER
			case 0x2704: // RTX 4080
			case 0x2705: // RTX 4070 Ti SUPER
			case 0x2709: // RTX 4070
			case 0x2782: // RTX 4070 Ti
			case 0x2783: // RTX 4070 SUPER
			case 0x2786: // RTX 4070
			case 0x27A0: // RTX 4080 Laptop
			case 0x27E0:
			case 0x2820: // RTX 4070 Laptop
			case 0x2860:
				return { Backend::COMMUNITY, 3 };

			case 0x2788: // RTX 4060 Ti
			case 0x2803: // RTX 4060 Ti
			case 0x2805:
			case 0x2808: // RTX 4060
			case 0x2882: // RTX 4060
			case 0x28A0: // RTX 4060 Laptop
			case 0x28A1: // RTX 4050 Laptop
			case 0x28E0: // RTX 4060 Laptop
			case 0x28E1: // RTX 4050 Laptop
				return { Backend::COMMUNITY, 2 };

			case 0x2B85: // RTX 5090 / D / D v2
			case 0x2B87:
			case 0x2B8C:
			case 0x2C02: // RTX 5080
			case 0x2C18: // RTX 5090 Laptop
			case 0x2C19: // RTX 5080 Laptop
			case 0x2C58: // RTX 5090 Laptop
			case 0x2C59: // RTX 5080 Laptop
				return { Backend::OFFICIAL, 4 };

			case 0x2C05: // RTX 5070 Ti
			case 0x2C09: // RTX 5070
			case 0x2D18: // RTX 5070 Laptop
			case 0x2D58:
			case 0x2F04: // RTX 5070
			case 0x2F18: // RTX 5070 Ti Laptop
			case 0x2F58:
				return { Backend::OFFICIAL, 3 };

			case 0x2D04: // RTX 5060 Ti
			case 0x2D05: // RTX 5060
			case 0x2D19: // RTX 5060 Laptop
			case 0x2D59:
			case 0x2D83: // RTX 5050
			case 0x2D98: // RTX 5050 Laptop
			case 0x2DD8:
			case 0x2F06: // RTX 5060
				return { Backend::OFFICIAL, 2 };

			default:
				return { Backend::UNAVAILABLE, 0 };
		}
	}

	constexpr Backend select_backend(int64_t p_requested) const {
		const Backend backend = profile().backend;
		return p_requested == int(Backend::AUTO) || p_requested == int(backend) ? backend : Backend::UNAVAILABLE;
	}

	Size2i work_size(Size2i p_native, int p_preset) const {
		// Auto, Native, 75%, 50%. Round up so an odd final row or column is covered.
		const int quarters = p_preset == 0 ? profile().quarters : 5 - p_preset;
		return Size2i((p_native.x * quarters + 3) / 4, (p_native.y * quarters + 3) / 4);
	}
};
