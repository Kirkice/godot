/**************************************************************************/
/*  mcp_editor_plugin.cpp                                                 */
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
/* permit persons to do so, subject to the following conditions:          */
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

#include "mcp_editor_plugin.h"

#include "mcp_service.h"

#include "core/config/engine.h"
#include "editor/settings/editor_settings.h"

void MCPBridgeEditorPlugin::_notification(int p_what) {
	if (p_what == NOTIFICATION_EXIT_TREE) {
		if (service) {
			service->stop();
		}
		return;
	}

	if (p_what != NOTIFICATION_ENTER_TREE && p_what != EditorSettings::NOTIFICATION_EDITOR_SETTINGS_CHANGED) {
		return;
	}
	if (Engine::get_singleton()->is_recovery_mode_hint()) {
		return;
	}
	EditorSettings *settings = EditorSettings::get_singleton();
	if (p_what == EditorSettings::NOTIFICATION_EDITOR_SETTINGS_CHANGED && !settings->check_changed_settings_in_group("mcp/bridge/")) {
		return;
	}
	if (!service) {
		service = memnew(MCPService);
		add_child(service);
	}
	service->start(EDITOR_GET("mcp/bridge/bind_address"), EDITOR_GET("mcp/bridge/port"), EDITOR_GET("mcp/bridge/require_confirmation"));
	// Clients need the assigned port before the editor's next layout save.
	if (settings->get_project_metadata("mcp", "endpoint", "") != service->get_endpoint()) {
		settings->set_project_metadata("mcp", "endpoint", service->get_endpoint());
		settings->save_project_metadata();
	}
}
