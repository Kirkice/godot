/**************************************************************************/
/*  mcp_look.cpp                                                          */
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

#include "mcp_look.h"

#include "core/config/project_settings.h"
#include "core/crypto/crypto_core.h"
#include "core/io/dir_access.h"
#include "core/io/image.h"
#include "core/object/callable_mp.h"
#include "core/os/os.h"
#include "editor/editor_interface.h"
#include "editor/run/editor_run.h"
#include "editor/scene/3d/node_3d_editor_plugin.h"
#include "editor/scene/canvas_item_editor_plugin.h"
#include "main/main.h"
#include "scene/3d/camera_3d.h"
#include "scene/main/scene_tree.h"
#include "scene/main/window.h"
#include "scene/resources/3d/world_3d.h"
#include "scene/resources/world_2d.h"
#include "servers/display/display_server.h"
#include "servers/rendering/rendering_server.h"

static Size2i _look_size(Size2i p_size, int p_limit) {
	const int longest = MAX(p_size.x, p_size.y);
	if (longest <= p_limit) {
		return p_size;
	}
	const int width = (int64_t(p_size.x) * p_limit + longest / 2) / longest;
	const int height = (int64_t(p_size.y) * p_limit + longest / 2) / longest;
	return Size2i(MAX(1, width), MAX(1, height));
}

void MCPLook::_finish(const Dictionary &p_result, const String &p_error) {
	Callable callback = done;
	done = Callable();
	if (!is_queued_for_deletion() && callback.is_valid()) {
		callback.call(p_result, p_error);
	}
}

void MCPLook::_encode(const Ref<Image> &p_image, bool p_hdr) {
	if (p_image.is_null() || p_image->is_empty()) {
		_finish(Dictionary(), vformat("No image available from the %s viewport.", source));
		return;
	}
	p_image->clear_mipmaps();
	const Size2i size = _look_size(p_image->get_size(), max_size);
	if (size != p_image->get_size()) {
		p_image->resize(size.x, size.y, Image::INTERPOLATE_BILINEAR);
	}
	if (p_hdr) {
		p_image->linear_to_srgb();
	}
	const Vector<uint8_t> png = p_image->_save_png_to_buffer(true);
	if (png.is_empty()) {
		_finish(Dictionary(), "Unable to encode screenshot as PNG.");
		return;
	}

	Dictionary image;
	image["type"] = "image";
	image["mimeType"] = "image/png";
	image["data"] = CryptoCore::b64_encode_str(png.ptr(), png.size());
	Dictionary metadata;
	metadata["source"] = source;
	metadata["width"] = size.x;
	metadata["height"] = size.y;
	if (!camera_path.is_empty()) {
		metadata["camera_path"] = camera_path;
	}
	Array content;
	content.push_back(image);
	Dictionary result;
	result["content"] = content;
	result["structuredContent"] = metadata;
	_finish(result, String());
}

void MCPLook::_game_screenshot(int64_t p_width, int64_t p_height, const String &p_path, const Rect2i &p_rect, uint64_t p_request_id) {
	// The debugger can reply after timeout, or once per active game instance.
	MCPLook *request = ObjectDB::get_instance<MCPLook>(ObjectID(p_request_id));
	const bool active = request && !request->is_queued_for_deletion() && request->done.is_valid();
	const String temp = OS::get_singleton()->get_temp_path();
	const Ref<DirAccess> dir = DirAccess::open(temp);
	if (dir.is_null() || p_path.get_base_dir() != temp || !p_path.get_file().match("scr-*.png") || dir->is_link(p_path)) {
		if (active) {
			request->_finish(Dictionary(), "The game did not provide a local temporary screenshot.");
		}
		return;
	}
	Ref<Image> image;
	if (active) {
		image = Image::load_from_file(p_path);
	}
	dir->remove(p_path);
	if (active) {
		request->_encode(image, false);
	}
}

void MCPLook::_before_draw() {
	if (is_queued_for_deletion()) {
		return;
	}
	Viewport *viewport = ObjectDB::get_instance<Viewport>(viewport_id);
	if (!viewport || !viewport->is_inside_tree()) {
		_finish(Dictionary(), "The requested viewport is no longer available.");
		return;
	}
	// Hidden editor docks turn off updates. Request a single frame without
	// changing the dock's visibility or the SubViewport's update policy.
	SubViewport *sub = Object::cast_to<SubViewport>(viewport);
	if (sub && sub->get_update_mode() == SubViewport::UPDATE_DISABLED) {
		RS::get_singleton()->viewport_set_update_mode(sub->get_viewport_rid(), RSE::VIEWPORT_UPDATE_ONCE);
	}
	RS::get_singleton()->connect(SNAME("frame_post_draw"), callable_mp(this, &MCPLook::_after_draw), CONNECT_ONE_SHOT);
}

void MCPLook::_after_draw() {
	if (is_queued_for_deletion()) {
		return;
	}
	Viewport *viewport = ObjectDB::get_instance<Viewport>(viewport_id);
	if (!viewport || !viewport->is_inside_tree() || (camera_id.is_valid() && !ObjectDB::get_instance(camera_id))) {
		_finish(Dictionary(), "The requested viewport or camera is no longer available.");
		return;
	}
	_encode(viewport->get_texture()->get_image(), viewport->is_using_hdr_2d());
}

void MCPLook::capture(const Dictionary &p_arguments, const Callable &p_done) {
	done = p_done;
	source = p_arguments.get("source", "editor");
	const Variant limit = p_arguments.get("max_size", 1024);
	if (!limit.is_num() || !(double(limit) >= 64 && double(limit) <= 2048) || double(limit) != int(limit)) {
		_finish(Dictionary(), "max_size must be an integer from 64 to 2048.");
		return;
	}
	max_size = limit;
	if (source == "game") {
		if (!EditorRun::request_screenshot(callable_mp_static(&MCPLook::_game_screenshot).bind(get_instance_id()))) {
			_finish(Dictionary(), "Game capture requires a running, embedded game with an active debugger session.");
		}
		return;
	}
	if (DisplayServer::get_singleton()->get_name() == "headless") {
		_finish(Dictionary(), "Screenshots require an editor with rendering enabled.");
		return;
	}

	EditorInterface *editor = EditorInterface::get_singleton();
	Viewport *viewport = nullptr;
	if (source == "editor") {
		viewport = get_tree()->get_root();
	} else if (source == "2d") {
		CanvasItemEditor *canvas = CanvasItemEditor::get_singleton();
		if (canvas) {
			SubViewport *scene = editor->get_editor_viewport_2d();
			if (canvas->is_visible_in_tree()) {
				viewport = scene;
			} else {
				// Before the 2D tab has been shown its viewport may still be 2x2.
				// Render the same canvas at project size without resizing the live dock.
				const Size2i size(GLOBAL_GET("display/window/size/viewport_width"), GLOBAL_GET("display/window/size/viewport_height"));
				SubViewport *preview = memnew(SubViewport);
				preview->set_disable_3d(true);
				preview->set_size(size);
				preview->set_world_2d(scene->get_world_2d());
				preview->set_canvas_cull_mask(scene->get_canvas_cull_mask());
				preview->set_update_mode(SubViewport::UPDATE_ONCE);
				add_child(preview);
				viewport = preview;
			}
		}
	} else if (source == "3d") {
		if (Node3DEditor::get_singleton()) {
			viewport = editor->get_editor_viewport_3d();
		}
	} else if (source == "camera") {
		Node *root = editor->get_edited_scene_root();
		if (!root) {
			_finish(Dictionary(), "Camera capture requires an open scene.");
			return;
		}
		camera_path = p_arguments.get("camera_path", "");
		const NodePath path(camera_path);
		if (path.is_empty() || path.is_absolute() || path.get_subname_count()) {
			_finish(Dictionary(), "camera_path must be a node path relative to the edited scene root.");
			return;
		}
		Camera3D *camera = Object::cast_to<Camera3D>(root->get_node_or_null(path));
		if (!camera || (camera != root && !root->is_ancestor_of(camera)) || !camera->is_inside_world()) {
			_finish(Dictionary(), vformat("No active Camera3D node at '%s' in the edited scene.", camera_path));
			return;
		}
		const Size2i size = Node3DEditor::get_camera_viewport_size(camera);
		if (size.x < 2 || size.y < 2) {
			_finish(Dictionary(), "The camera's viewport has no renderable size.");
			return;
		}
		camera_id = camera->get_instance_id();
		SubViewport *preview = memnew(SubViewport);
		preview->set_size(_look_size(size, max_size).max(Size2i(2, 2)));
		preview->set_world_3d(camera->get_world_3d());
		preview->set_update_mode(SubViewport::UPDATE_ONCE);
		add_child(preview);
		// Reuse the camera RID as in the inspector preview, without making it current.
		RS::get_singleton()->viewport_attach_camera(preview->get_viewport_rid(), camera->get_camera());
		viewport = preview;
	} else {
		_finish(Dictionary(), "source must be editor, 2d, 3d, camera, or game.");
		return;
	}
	if (!viewport || !viewport->is_inside_tree()) {
		_finish(Dictionary(), vformat("The %s viewport is unavailable.", source));
		return;
	}
	viewport_id = viewport->get_instance_id();
	RS::get_singleton()->connect(SNAME("frame_pre_draw"), callable_mp(this, &MCPLook::_before_draw), CONNECT_ONE_SHOT);
	Main::force_redraw();
}
