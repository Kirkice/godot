/**************************************************************************/
/*  test_dlss_gpu_info.cpp                                                */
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

#include "tests/test_macros.h"

TEST_FORCE_LINK(test_dlss_gpu_info)

#include "drivers/d3d12/dlss_gpu_info.h"

namespace TestDLSSGPUInfo {

using Backend = DLSSGPUInfo::Backend;
using Vendor = RenderingContextDriver::Vendor;

TEST_CASE("[DLSSGPUInfo] GeForce desktop and laptop variants only allow their own backend") {
	// 4070 Ti SUPER on both dies, 4070, 4050 Laptop and 4090 Laptop.
	for (uint32_t id : { 0x2689, 0x2705, 0x2786, 0x28A1, 0x2757 }) {
		const DLSSGPUInfo gpu{ Vendor::VENDOR_NVIDIA, id };
		CHECK_EQ(gpu.select_backend(0), Backend::COMMUNITY);
		CHECK_EQ(gpu.select_backend(1), Backend::UNAVAILABLE);
		CHECK_EQ(gpu.select_backend(2), Backend::COMMUNITY);
	}

	// 5090 D v2, 5090 Laptop, 5050 Laptop and both 5070 desktop IDs.
	for (uint32_t id : { 0x2B8C, 0x2C18, 0x2DD8, 0x2C09, 0x2F04 }) {
		const DLSSGPUInfo gpu{ Vendor::VENDOR_NVIDIA, id };
		CHECK_EQ(gpu.select_backend(0), Backend::OFFICIAL);
		CHECK_EQ(gpu.select_backend(1), Backend::OFFICIAL);
		CHECK_EQ(gpu.select_backend(2), Backend::UNAVAILABLE);
	}
}

TEST_CASE("[DLSSGPUInfo] Unknown and non-GeForce devices cannot opt in via a manual setting") {
	const DLSSGPUInfo unsupported[] = {
		{ Vendor::VENDOR_NVIDIA, 0x2204 }, // RTX 3090
		{ Vendor::VENDOR_NVIDIA, 0x28A3 }, // RTX 3050 A Laptop (Ada)
		{ Vendor::VENDOR_NVIDIA, 0x27B2 }, // RTX 4000 Ada
		{ Vendor::VENDOR_NVIDIA, 0x2BB3 }, // RTX PRO 5000 Blackwell
		{ Vendor::VENDOR_NVIDIA, 0x2B86 }, // Unlisted ID adjacent to RTX 5090
		{ Vendor::VENDOR_AMD, 0x2786 },
		{ Vendor::VENDOR_INTEL, 0x2B85 },
		{},
	};
	for (const DLSSGPUInfo &gpu : unsupported) {
		for (int setting : { 0, 1, 2 }) {
			CHECK_EQ(gpu.select_backend(setting), Backend::UNAVAILABLE);
		}
	}
}

TEST_CASE("[DLSSGPUInfo] Neural processing scales independently of the display") {
	const Size2i display(2560, 1440);
	for (uint32_t id : { 0x2684, 0x2757, 0x2B85, 0x2C59 }) {
		const DLSSGPUInfo gpu{ Vendor::VENDOR_NVIDIA, id };
		CHECK_EQ(gpu.work_size(display, 0), display);
	}
	for (uint32_t id : { 0x2702, 0x2786, 0x2820, 0x2C05, 0x2D58 }) {
		const DLSSGPUInfo gpu{ Vendor::VENDOR_NVIDIA, id };
		CHECK_EQ(gpu.work_size(display, 0), Size2i(1920, 1080));
	}
	for (uint32_t id : { 0x2788, 0x28E1, 0x2D04, 0x2DD8 }) {
		const DLSSGPUInfo gpu{ Vendor::VENDOR_NVIDIA, id };
		CHECK_EQ(gpu.work_size(display, 0), Size2i(1280, 720));
	}
	const DLSSGPUInfo gpu{ Vendor::VENDOR_NVIDIA, 0x2786 };
	CHECK_EQ(gpu.work_size(display, 1), display);
	CHECK_EQ(gpu.work_size(Size2i(1281, 721), 2), Size2i(961, 541));
	CHECK_EQ(gpu.work_size(Size2i(1281, 721), 3), Size2i(641, 361));
}

TEST_CASE("[DLSSGPUInfo] Invalid project values never select a runtime") {
	const DLSSGPUInfo ada{ Vendor::VENDOR_NVIDIA, 0x2786 };
	const DLSSGPUInfo blackwell{ Vendor::VENDOR_NVIDIA, 0x2B85 };
	CHECK_EQ(ada.select_backend(-1), Backend::UNAVAILABLE);
	CHECK_EQ(blackwell.select_backend(3), Backend::UNAVAILABLE);
	CHECK_EQ(ada.select_backend(0x100000002LL), Backend::UNAVAILABLE);
}

} // namespace TestDLSSGPUInfo
