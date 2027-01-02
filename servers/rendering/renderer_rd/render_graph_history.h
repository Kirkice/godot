/**************************************************************************/
/*  render_graph_history.h                                                */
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

#include "core/templates/local_vector.h"
#include "servers/rendering/rendering_device.h"

namespace RendererRD::RG {

// CPU publication state. A semantic and eye own one slot; replacing the effect
// invalidates its contents without retaining an allocation per old instance.
class HistorySlots {
	struct Slot {
		StringName name;
		uint32_t eye = 0;
		RID effect;
		RD::TextureFormat format;
		uint64_t pending = 0;
		uint64_t published_frame = 0;
		uint32_t write_index = 0;
		bool published = false;
		bool valid = false; // A cut may invalidate a frame that already rotated.
	};
	LocalVector<Slot> slots;
	uint64_t frame = 0;

public:
	struct Access {
		uint32_t slot = UINT32_MAX;
		uint32_t write_index = 0;
		bool has_previous = false;
		bool reallocate = false;

		bool is_valid() const { return serial != 0; }

	private:
		friend class HistorySlots;
		uint64_t serial = 0;
		uint64_t frame = 0;
	};

	HistorySlots() = default;
	HistorySlots(const HistorySlots &) = delete;
	HistorySlots &operator=(const HistorySlots &) = delete;

	Access acquire(const StringName &p_name, uint32_t p_eye, RID p_effect, uint64_t p_frame, const RD::TextureFormat &p_format, bool p_reset = false);
	bool commit(const Access &p_access, bool p_live_write, bool p_success);
	void clear();
};

// One registry per viewport. RD outlives it and defers physical destruction.
class HistoryRegistry {
	struct Pair {
		RID textures[2];
	};
	RD *rd;
	HistorySlots slots;
	LocalVector<Pair> pairs;

	void free_pair(Pair &p_pair);

public:
	struct Access {
		RID previous; // Null on first use, reset, replacement or a gap in frames.
		RID current; // Null if unavailable or already committed this frame.

	private:
		friend class HistoryRegistry;
		HistorySlots::Access token;
	};

	explicit HistoryRegistry(RD *p_rd = RD::get_singleton()) :
			rd(p_rd) {}
	HistoryRegistry(const HistoryRegistry &) = delete;
	HistoryRegistry &operator=(const HistoryRegistry &) = delete;
	~HistoryRegistry() { clear(); }

	Access acquire(const StringName &p_name, uint32_t p_eye, RID p_effect, uint64_t p_frame, const RD::TextureFormat &p_format, bool p_reset = false);
	bool commit(const Access &p_access, bool p_live_write, bool p_success);
	void clear();
};

} // namespace RendererRD::RG
