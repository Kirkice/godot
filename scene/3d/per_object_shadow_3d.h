/**************************************************************************/
/*  per_object_shadow_3d.h                                                */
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

#include "scene/3d/node_3d.h"

class PerObjectShadow3D : public Node3D {
	GDCLASS(PerObjectShadow3D, Node3D);

public:
	enum Resolution {
		RESOLUTION_128 = 128,
		RESOLUTION_256 = 256,
		RESOLUTION_512 = 512,
		RESOLUTION_1024 = 1024,
	};

private:
	bool enabled = true;
	bool exclude_from_csm = true;
	NodePath light;
	Resolution max_resolution = RESOLUTION_512;
	float padding = 0.05f;
	float shadow_length = 5.0f;
	float bias = 0.005f;
	float max_distance = 50.0f;

	Vector<RID> casters;
	bool registered = false;
	bool dirty = true;
	RID registered_light;

	void _node_added(Node *p_node);
	void _node_removed(Node *p_node);
	void _update_group();
	void _remove_group();

protected:
	static void _bind_methods();
	void _notification(int p_what);

public:
	void set_enabled(bool p_enabled);
	bool is_enabled() const;

	void set_exclude_from_csm(bool p_exclude);
	bool is_excluded_from_csm() const;

	void set_light(const NodePath &p_light);
	NodePath get_light() const;

	void set_max_resolution(Resolution p_resolution);
	Resolution get_max_resolution() const;

	void set_padding(float p_padding);
	float get_padding() const;

	void set_shadow_length(float p_length);
	float get_shadow_length() const;

	void set_bias(float p_bias);
	float get_bias() const;

	void set_max_distance(float p_distance);
	float get_max_distance() const;
};

VARIANT_ENUM_CAST(PerObjectShadow3D::Resolution)
