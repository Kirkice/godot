/**************************************************************************/
/*  per_object_shadow_3d.cpp                                              */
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

#include "per_object_shadow_3d.h"

#include "core/object/callable_mp.h"
#include "core/object/class_db.h"
#include "scene/3d/light_3d.h"
#include "scene/main/scene_tree.h"
#include "servers/rendering/per_object_shadow.h"
#include "servers/rendering/rendering_server.h"

// The render command owns a snapshot, including a copy-on-write reference to the
// caster list. Neither the node nor its descendants need to outlive the command.
class SetPerObjectShadowGroup : public CallableCustom {
	uint64_t id;
	PerObjectShadow::Group group;

	static bool compare_equal(const CallableCustom *p_a, const CallableCustom *p_b) { return p_a == p_b; }
	static bool compare_less(const CallableCustom *p_a, const CallableCustom *p_b) { return p_a < p_b; }

public:
	virtual bool is_valid() const override { return true; }
	virtual uint32_t hash() const override { return hash_murmur3_one_64(id); }
	virtual String get_as_text() const override { return "SetPerObjectShadowGroup"; }
	virtual CompareEqualFunc get_compare_equal_func() const override { return compare_equal; }
	virtual CompareLessFunc get_compare_less_func() const override { return compare_less; }
	virtual ObjectID get_object() const override { return ObjectID(); }
	virtual void call(const Variant **p_arguments, int p_argcount, Variant &r_return_value, Callable::CallError &r_call_error) const override {
		PerObjectShadow::set_group(id, group);
		r_call_error.error = Callable::CallError::CALL_OK;
	}

	SetPerObjectShadowGroup(uint64_t p_id, const PerObjectShadow::Group &p_group) :
			id(p_id), group(p_group) {}
};

void PerObjectShadow3D::_node_added(Node *p_node) {
	if (GeometryInstance3D *geometry = Object::cast_to<GeometryInstance3D>(p_node)) {
		// Only the nearest group owns this caster, even if that group is disabled.
		for (Node *parent = geometry->get_parent(); parent; parent = parent->get_parent()) {
			if (parent == this) {
				casters.push_back(geometry->get_instance());
				dirty = true;
				return;
			}
			if (Object::cast_to<PerObjectShadow3D>(parent)) {
				return;
			}
		}
	}
}

void PerObjectShadow3D::_node_removed(Node *p_node) {
	if (GeometryInstance3D *geometry = Object::cast_to<GeometryInstance3D>(p_node)) {
		if (casters.erase(geometry->get_instance())) {
			dirty = true;
		}
	}
}

void PerObjectShadow3D::_update_group() {
	if (!enabled || !is_inside_world() || !is_visible_in_tree() || casters.is_empty()) {
		_remove_group();
		return;
	}

	// Auto selection happens per camera during culling, after light visibility filtering.
	RID light_instance;
	if (!light.is_empty()) {
		DirectionalLight3D *target = Object::cast_to<DirectionalLight3D>(get_node_or_null(light));
		if (!target) {
			_remove_group();
			return;
		}
		light_instance = target->get_instance();
	}
	if (registered && !dirty && registered_light == light_instance) {
		return;
	}

	PerObjectShadow::Group group;
	group.casters = casters;
	group.exclude_from_csm = exclude_from_csm;
	group.light = light_instance;
	group.max_resolution = max_resolution;
	group.padding = padding;
	group.shadow_length = shadow_length;
	group.bias = bias;
	group.max_distance = max_distance;
	RS::get_singleton()->call_on_render_thread(Callable(memnew(SetPerObjectShadowGroup(get_instance_id(), group))));
	registered = true;
	registered_light = light_instance;
	dirty = false;
}

void PerObjectShadow3D::_remove_group() {
	if (registered) {
		registered = false;
		RS::get_singleton()->call_on_render_thread(callable_mp_static(&PerObjectShadow::remove_group).bind(uint64_t(get_instance_id())));
		registered_light = RID();
	}
}

void PerObjectShadow3D::_notification(int p_what) {
	switch (p_what) {
		case NOTIFICATION_ENTER_TREE: {
			// Descendants enter after their parent, so node_added also populates
			// the initial caster list. No geometry traversal is needed on draw.
			get_tree()->connect(SNAME("node_added"), callable_mp(this, &PerObjectShadow3D::_node_added));
			get_tree()->connect(SNAME("node_removed"), callable_mp(this, &PerObjectShadow3D::_node_removed));
			RS::get_singleton()->connect(SNAME("frame_pre_draw"), callable_mp(this, &PerObjectShadow3D::_update_group));
		} break;

		case NOTIFICATION_VISIBILITY_CHANGED: {
			if (!is_visible_in_tree()) {
				_remove_group();
			}
		} break;

		case NOTIFICATION_EXIT_TREE: {
			get_tree()->disconnect(SNAME("node_added"), callable_mp(this, &PerObjectShadow3D::_node_added));
			get_tree()->disconnect(SNAME("node_removed"), callable_mp(this, &PerObjectShadow3D::_node_removed));
			RS::get_singleton()->disconnect(SNAME("frame_pre_draw"), callable_mp(this, &PerObjectShadow3D::_update_group));
			_remove_group();
			casters.clear();
		} break;
	}
}

void PerObjectShadow3D::set_enabled(bool p_enabled) {
	if (enabled == p_enabled) {
		return;
	}
	enabled = p_enabled;
	if (!enabled) {
		_remove_group();
	}
}

bool PerObjectShadow3D::is_enabled() const {
	return enabled;
}

void PerObjectShadow3D::set_exclude_from_csm(bool p_exclude) {
	if (exclude_from_csm == p_exclude) {
		return;
	}
	exclude_from_csm = p_exclude;
	dirty = true;
}

bool PerObjectShadow3D::is_excluded_from_csm() const {
	return exclude_from_csm;
}

void PerObjectShadow3D::set_light(const NodePath &p_light) {
	if (light == p_light) {
		return;
	}
	light = p_light;
}

NodePath PerObjectShadow3D::get_light() const {
	return light;
}

void PerObjectShadow3D::set_max_resolution(Resolution p_resolution) {
	ERR_FAIL_COND(p_resolution != RESOLUTION_128 && p_resolution != RESOLUTION_256 && p_resolution != RESOLUTION_512 && p_resolution != RESOLUTION_1024);
	if (max_resolution == p_resolution) {
		return;
	}
	max_resolution = p_resolution;
	dirty = true;
}

PerObjectShadow3D::Resolution PerObjectShadow3D::get_max_resolution() const {
	return max_resolution;
}

void PerObjectShadow3D::set_padding(float p_padding) {
	ERR_FAIL_COND(!Math::is_finite(p_padding) || p_padding < 0.0f);
	if (padding == p_padding) {
		return;
	}
	padding = p_padding;
	dirty = true;
}

float PerObjectShadow3D::get_padding() const {
	return padding;
}

void PerObjectShadow3D::set_shadow_length(float p_length) {
	ERR_FAIL_COND(!Math::is_finite(p_length) || p_length < 0.0f);
	if (shadow_length == p_length) {
		return;
	}
	shadow_length = p_length;
	dirty = true;
}

float PerObjectShadow3D::get_shadow_length() const {
	return shadow_length;
}

void PerObjectShadow3D::set_bias(float p_bias) {
	ERR_FAIL_COND(!Math::is_finite(p_bias) || p_bias < 0.0f);
	if (bias == p_bias) {
		return;
	}
	bias = p_bias;
	dirty = true;
}

float PerObjectShadow3D::get_bias() const {
	return bias;
}

void PerObjectShadow3D::set_max_distance(float p_distance) {
	ERR_FAIL_COND(!Math::is_finite(p_distance) || p_distance < 0.0f);
	if (max_distance == p_distance) {
		return;
	}
	max_distance = p_distance;
	dirty = true;
}

float PerObjectShadow3D::get_max_distance() const {
	return max_distance;
}

void PerObjectShadow3D::_bind_methods() {
	ClassDB::bind_method(D_METHOD("set_enabled", "enabled"), &PerObjectShadow3D::set_enabled);
	ClassDB::bind_method(D_METHOD("is_enabled"), &PerObjectShadow3D::is_enabled);
	ClassDB::bind_method(D_METHOD("set_exclude_from_csm", "exclude"), &PerObjectShadow3D::set_exclude_from_csm);
	ClassDB::bind_method(D_METHOD("is_excluded_from_csm"), &PerObjectShadow3D::is_excluded_from_csm);
	ClassDB::bind_method(D_METHOD("set_light", "light"), &PerObjectShadow3D::set_light);
	ClassDB::bind_method(D_METHOD("get_light"), &PerObjectShadow3D::get_light);
	ClassDB::bind_method(D_METHOD("set_max_resolution", "resolution"), &PerObjectShadow3D::set_max_resolution);
	ClassDB::bind_method(D_METHOD("get_max_resolution"), &PerObjectShadow3D::get_max_resolution);
	ClassDB::bind_method(D_METHOD("set_padding", "padding"), &PerObjectShadow3D::set_padding);
	ClassDB::bind_method(D_METHOD("get_padding"), &PerObjectShadow3D::get_padding);
	ClassDB::bind_method(D_METHOD("set_shadow_length", "length"), &PerObjectShadow3D::set_shadow_length);
	ClassDB::bind_method(D_METHOD("get_shadow_length"), &PerObjectShadow3D::get_shadow_length);
	ClassDB::bind_method(D_METHOD("set_bias", "bias"), &PerObjectShadow3D::set_bias);
	ClassDB::bind_method(D_METHOD("get_bias"), &PerObjectShadow3D::get_bias);
	ClassDB::bind_method(D_METHOD("set_max_distance", "distance"), &PerObjectShadow3D::set_max_distance);
	ClassDB::bind_method(D_METHOD("get_max_distance"), &PerObjectShadow3D::get_max_distance);

	ADD_PROPERTY(PropertyInfo(Variant::BOOL, "enabled"), "set_enabled", "is_enabled");
	ADD_PROPERTY(PropertyInfo(Variant::BOOL, "exclude_from_csm"), "set_exclude_from_csm", "is_excluded_from_csm");
	ADD_PROPERTY(PropertyInfo(Variant::NODE_PATH, "light", PROPERTY_HINT_NODE_PATH_VALID_TYPES, "DirectionalLight3D"), "set_light", "get_light");
	ADD_PROPERTY(PropertyInfo(Variant::INT, "max_resolution", PROPERTY_HINT_ENUM, "128:128,256:256,512:512,1024:1024"), "set_max_resolution", "get_max_resolution");
	ADD_PROPERTY(PropertyInfo(Variant::FLOAT, "padding", PROPERTY_HINT_RANGE, "0,1,0.001,or_greater,suffix:m"), "set_padding", "get_padding");
	ADD_PROPERTY(PropertyInfo(Variant::FLOAT, "shadow_length", PROPERTY_HINT_RANGE, "0,100,0.01,or_greater,suffix:m"), "set_shadow_length", "get_shadow_length");
	ADD_PROPERTY(PropertyInfo(Variant::FLOAT, "bias", PROPERTY_HINT_RANGE, "0,0.1,0.0001,or_greater,suffix:m"), "set_bias", "get_bias");
	ADD_PROPERTY(PropertyInfo(Variant::FLOAT, "max_distance", PROPERTY_HINT_RANGE, "0,1000,0.1,or_greater,suffix:m"), "set_max_distance", "get_max_distance");

	BIND_ENUM_CONSTANT(RESOLUTION_128);
	BIND_ENUM_CONSTANT(RESOLUTION_256);
	BIND_ENUM_CONSTANT(RESOLUTION_512);
	BIND_ENUM_CONSTANT(RESOLUTION_1024);
}
