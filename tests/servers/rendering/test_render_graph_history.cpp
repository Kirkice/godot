/**************************************************************************/
/*  test_render_graph_history.cpp                                         */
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

TEST_FORCE_LINK(test_render_graph_history)

#ifdef RD_ENABLED

#include "servers/rendering/renderer_rd/render_graph_history.h"

namespace TestRenderGraphHistory {

using RendererRD::RG::HistorySlots;

static RD::TextureFormat history_format() {
	RD::TextureFormat format;
	format.width = 159;
	format.height = 93;
	format.usage_bits = RD::TEXTURE_USAGE_SAMPLING_BIT | RD::TEXTURE_USAGE_STORAGE_BIT;
	return format;
}

TEST_CASE("[RenderGraph] Only a successful live history write rotates, once per frame") {
	HistorySlots slots;
	const RD::TextureFormat format = history_format();
	const RID effect = RID::from_uint64(1);
	const auto first = slots.acquire("Shadow", 0, effect, 0, format);
	REQUIRE(first.is_valid());
	CHECK_FALSE(first.has_previous);
	REQUIRE(slots.commit(first, true, true));
	CHECK_FALSE(slots.commit(first, true, true));
	CHECK_FALSE(slots.acquire("Shadow", 0, effect, 0, format).is_valid());

	const auto culled = slots.acquire("Shadow", 0, effect, 1, format);
	REQUIRE(culled.has_previous);
	CHECK_NE(culled.write_index, first.write_index);
	CHECK_FALSE(slots.commit(culled, false, true));
	CHECK_FALSE(slots.commit(culled, true, true));
	const auto failed = slots.acquire("Shadow", 0, effect, 1, format);
	CHECK(failed.has_previous);
	CHECK_EQ(failed.write_index, culled.write_index);
	CHECK_FALSE(slots.commit(failed, true, false));
	CHECK_FALSE(slots.commit(failed, true, true));

	const auto retry = slots.acquire("Shadow", 0, effect, 1, format);
	CHECK(retry.has_previous);
	CHECK_EQ(retry.write_index, failed.write_index);
	REQUIRE(slots.commit(retry, true, true));
	const auto next = slots.acquire("Shadow", 0, effect, 2, format);
	CHECK(next.has_previous);
	CHECK_EQ(next.write_index, first.write_index);
}

TEST_CASE("[RenderGraph] Missed or unpublished frames cannot supply history") {
	HistorySlots slots;
	const RD::TextureFormat format = history_format();
	const RID effect = RID::from_uint64(1);
	REQUIRE(slots.commit(slots.acquire("AO", 0, effect, 3, format), true, true));
	const auto gap = slots.acquire("AO", 0, effect, 5, format);
	CHECK_FALSE(gap.has_previous);
	REQUIRE(slots.commit(gap, true, true));
	const auto failed = slots.acquire("AO", 0, effect, 6, format);
	CHECK(failed.has_previous);
	CHECK_FALSE(slots.commit(failed, true, false));
	const auto skipped = slots.acquire("AO", 0, effect, 7, format);
	CHECK_FALSE(skipped.has_previous);
	CHECK_EQ(skipped.write_index, failed.write_index);
	const auto next = slots.acquire("AO", 0, effect, 8, format);
	CHECK_FALSE(next.has_previous);
	CHECK_EQ(next.write_index, skipped.write_index);
	CHECK_FALSE(slots.commit(skipped, true, true));
	CHECK_FALSE(slots.acquire("AO", 0, effect, 7, format).is_valid());
	CHECK(slots.commit(next, true, true));
}

TEST_CASE("[RenderGraph] History is local to viewport, eye and semantic") {
	HistorySlots viewport;
	HistorySlots other;
	const RD::TextureFormat format = history_format();
	const RID effect = RID::from_uint64(1);
	const auto left = viewport.acquire("AO", 0, effect, 1, format);
	const auto right = viewport.acquire("AO", 1, effect, 1, format);
	const auto shadow = viewport.acquire("Shadow", 0, effect, 1, format);
	const auto independent = other.acquire("AO", 0, effect, 1, format);
	CHECK_NE(left.slot, right.slot);
	CHECK_NE(left.slot, shadow.slot);
	CHECK_FALSE(other.commit(left, true, true));
	CHECK_FALSE(viewport.commit(independent, true, true));
	REQUIRE(viewport.commit(left, true, true));
	CHECK(viewport.acquire("AO", 0, effect, 2, format).has_previous);
	CHECK_FALSE(viewport.commit(right, true, true));
	CHECK_FALSE(viewport.acquire("AO", 1, effect, 2, format).has_previous);
	CHECK_FALSE(viewport.acquire("Shadow", 0, effect, 2, format).has_previous);
	CHECK_FALSE(other.acquire("AO", 0, effect, 2, format).has_previous);
}

TEST_CASE("[RenderGraph] Camera cuts and effect replacement invalidate without growing history") {
	HistorySlots slots;
	const RD::TextureFormat format = history_format();
	const RID effect = RID::from_uint64(1);
	REQUIRE(slots.commit(slots.acquire("Shadow", 0, effect, 1, format), true, true));
	const auto old = slots.acquire("Shadow", 0, effect, 2, format);
	REQUIRE(old.has_previous);
	const auto cut = slots.acquire("Shadow", 0, effect, 2, format, true);
	CHECK_FALSE(cut.has_previous);
	CHECK_FALSE(cut.reallocate);
	CHECK_FALSE(slots.commit(old, true, true));
	REQUIRE(slots.commit(cut, true, true));
	const auto replacement = slots.acquire("Shadow", 0, RID::from_uint64(2), 3, format);
	CHECK_EQ(replacement.slot, old.slot);
	CHECK_FALSE(replacement.reallocate);
	CHECK_FALSE(replacement.has_previous);
	const auto restored = slots.acquire("Shadow", 0, effect, 3, format);
	CHECK_FALSE(restored.has_previous);
	CHECK_FALSE(slots.commit(replacement, true, true));
	REQUIRE(slots.commit(restored, true, true));
	CHECK_FALSE(slots.acquire("Shadow", 0, effect, 3, format, true).is_valid());
	CHECK_FALSE(slots.acquire("Shadow", 0, effect, 4, format).has_previous);
}

TEST_CASE("[RenderGraph] History descriptor changes, invalid requests and clear retire outstanding tokens") {
	HistorySlots slots;
	RD::TextureFormat format = history_format();
	const RID effect = RID::from_uint64(1);
	CHECK_FALSE(slots.commit({}, true, true));
	REQUIRE(slots.commit(slots.acquire("AO", 0, effect, 1, format), true, true));
	format.width++;
	const auto resized = slots.acquire("AO", 0, effect, 2, format);
	CHECK(resized.reallocate);
	CHECK_FALSE(resized.has_previous);
	REQUIRE(slots.commit(resized, true, true));
	format.format = RD::DATA_FORMAT_R16_SFLOAT;
	const auto converted = slots.acquire("AO", 0, effect, 3, format);
	CHECK(converted.reallocate);
	CHECK_FALSE(converted.has_previous);
	REQUIRE(slots.commit(converted, true, true));
	const auto old = slots.acquire("AO", 0, effect, 4, format);
	REQUIRE(old.has_previous);
	RD::TextureFormat invalid = format;
	invalid.width = 0;
	CHECK_FALSE(slots.acquire("AO", 0, effect, 4, invalid).is_valid());
	CHECK_FALSE(slots.commit(old, true, true));
	const auto pending = slots.acquire("AO", 0, effect, 4, format);
	CHECK_FALSE(pending.has_previous);
	slots.clear();
	const auto fresh = slots.acquire("AO", 0, effect, 4, format);
	CHECK_FALSE(fresh.has_previous);
	CHECK_FALSE(slots.commit(pending, true, true));
	CHECK(slots.commit(fresh, true, true));
}

} // namespace TestRenderGraphHistory

#endif // RD_ENABLED
