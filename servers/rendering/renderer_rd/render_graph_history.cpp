/**************************************************************************/
/*  render_graph_history.cpp                                              */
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

#include "render_graph_history.h"

#include "core/templates/safe_refcount.h"

namespace RendererRD::RG {

HistorySlots::Access HistorySlots::acquire(const StringName &p_name, uint32_t p_eye, RID p_effect, uint64_t p_frame, const RD::TextureFormat &p_format, bool p_reset) {
	if (p_frame < frame || p_name.is_empty()) {
		return {};
	}
	frame = p_frame;
	uint32_t index = 0;
	while (index < slots.size() && (slots[index].eye != p_eye || slots[index].name != p_name)) {
		index++;
	}
	const bool first = index == slots.size();
	if (!p_format.width || !p_format.height || !p_format.depth || !p_format.mipmaps || !p_format.array_layers || !p_format.usage_bits || p_format.format >= RD::DATA_FORMAT_MAX || p_format.is_discardable) {
		if (!first) {
			slots[index].pending = 0;
			slots[index].valid = false;
		}
		return {};
	}
	if (first) {
		slots.resize(index + 1);
		slots[index].name = p_name;
		slots[index].eye = p_eye;
	}
	Slot &slot = slots[index];
	slot.pending = 0;
	const bool changed = first || !(slot.format == p_format) || slot.format.is_subsampled != p_format.is_subsampled;
	if (changed || p_reset || slot.effect != p_effect) {
		slot.valid = false;
	}
	if (slot.published && slot.published_frame == frame) {
		return {};
	}
	if (changed) {
		slot.format = p_format;
	}
	slot.effect = p_effect;

	// Globally unique even after clear(), slot reuse or viewport destruction.
	static SafeNumeric<uint64_t> next_serial;
	slot.pending = next_serial.increment();
	Access access;
	access.serial = slot.pending;
	access.frame = frame;
	access.slot = index;
	access.write_index = slot.write_index;
	access.has_previous = slot.valid && frame - slot.published_frame == 1;
	access.reallocate = changed;
	return access;
}

bool HistorySlots::commit(const Access &p_access, bool p_live_write, bool p_success) {
	if (!p_access.is_valid() || p_access.frame != frame || p_access.slot >= slots.size()) {
		return false;
	}
	Slot &slot = slots[p_access.slot];
	if (slot.pending != p_access.serial) {
		return false;
	}
	slot.pending = 0;
	if (!p_live_write || !p_success) {
		return false;
	}
	slot.write_index ^= 1;
	slot.published_frame = frame;
	slot.published = true;
	slot.valid = true;
	return true;
}

void HistorySlots::clear() {
	slots.clear();
	frame = 0;
}

HistoryRegistry::Access HistoryRegistry::acquire(const StringName &p_name, uint32_t p_eye, RID p_effect, uint64_t p_frame, const RD::TextureFormat &p_format, bool p_reset) {
	const HistorySlots::Access token = slots.acquire(p_name, p_eye, p_effect, p_frame, p_format, p_reset);
	if (!token.is_valid()) {
		return {};
	}
	if (token.slot >= pairs.size()) {
		pairs.resize(token.slot + 1);
	}
	Pair &pair = pairs[token.slot];
	if (token.reallocate) {
		free_pair(pair);
	}
	// Only the write side is needed until the first successful publication.
	RID &current = pair.textures[token.write_index];
	if (current.is_null()) {
		current = rd->texture_create(p_format, RD::TextureView());
		if (current.is_null()) {
			return {};
		}
	}
	Access access;
	access.token = token;
	access.current = current;
	if (token.has_previous) {
		access.previous = pair.textures[token.write_index ^ 1];
	}
	return access;
}

bool HistoryRegistry::commit(const Access &p_access, bool p_live_write, bool p_success) {
	return slots.commit(p_access.token, p_live_write, p_success);
}

void HistoryRegistry::free_pair(Pair &p_pair) {
	for (RID &texture : p_pair.textures) {
		if (texture.is_valid()) {
			rd->free_rid(texture);
			texture = RID();
		}
	}
}

void HistoryRegistry::clear() {
	for (Pair &pair : pairs) {
		free_pair(pair);
	}
	pairs.clear();
	slots.clear();
}

} // namespace RendererRD::RG
