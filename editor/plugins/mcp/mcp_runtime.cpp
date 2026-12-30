/**************************************************************************/
/*  mcp_runtime.cpp                                                       */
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

#include "mcp_runtime.h"

#include "core/object/callable_mp.h"
#include "editor/debugger/editor_debugger_node.h"
#include "editor/debugger/editor_debugger_plugin.h"
#include "editor/debugger/script_editor_debugger.h"

class MCPRuntime::Capture : public EditorDebuggerPlugin {
	MCPRuntime *request;

public:
	explicit Capture(MCPRuntime *p_request) :
			request(p_request) {}

	bool has_capture(const String &p_capture) const override {
		return p_capture == "mcp";
	}

	bool capture(const String &p_message, const Array &p_data, int p_session) override {
		if (p_message != "mcp:result" || p_session != request->session || p_data.size() != 3 || p_data[0].get_type() != Variant::INT || uint64_t(p_data[0]) != uint64_t(request->get_instance_id())) {
			return false;
		}
		if (p_data[1].get_type() != Variant::DICTIONARY || p_data[2].get_type() != Variant::STRING) {
			request->_finish(Dictionary(), "Malformed runtime debugger reply.");
		} else {
			request->_finish(p_data[1], p_data[2]);
		}
		return true;
	}
};

void MCPRuntime::_finish(const Dictionary &p_result, const String &p_error) {
	if (done.is_valid() && !is_queued_for_deletion()) {
		Callable callback = done;
		done = Callable();
		callback.call(p_result, p_error);
	}
}

void MCPRuntime::_stopped() {
	_finish(Dictionary(), "The game disconnected before replying.");
}

void MCPRuntime::_paused(bool p_can_debug) {
	if (done.is_valid() && !is_queued_for_deletion()) {
		plugin->get_session(session)->send_message("scene:mcp_cancel", { uint64_t(get_instance_id()) });
		_finish({}, "Game paused during the request. Input may have been partially applied. Inspect godot.debug before continuing.");
	}
}

void MCPRuntime::start(const String &p_name, const Dictionary &p_arguments, const Callable &p_done) {
	done = p_done;
	EditorDebuggerNode *node = EditorDebuggerNode::get_singleton();
	ScriptEditorDebugger *debugger = node ? node->get_current_debugger() : nullptr;
	if (!debugger || !debugger->is_session_active()) {
		_finish(Dictionary(), "Run a game with the debugger connected first.");
		return;
	}
	if (debugger->is_breaked()) {
		_finish(Dictionary(), "Resume the game in the debugger first.");
		return;
	}

	session = node->get_debugger_id(debugger);
	plugin = Ref<EditorDebuggerPlugin>(memnew(Capture(this)));
	node->add_debugger_plugin(plugin);
	Ref<EditorDebuggerSession> target = plugin->get_session(session);
	target->connect("stopped", callable_mp(this, &MCPRuntime::_stopped));
	target->connect("breaked", callable_mp(this, &MCPRuntime::_paused));
	target->send_message(p_name == "godot.input" ? "scene:mcp_input" : "scene:mcp_profile", { uint64_t(get_instance_id()), p_arguments });
}

MCPRuntime::~MCPRuntime() {
	EditorDebuggerNode *node = EditorDebuggerNode::get_singleton();
	if (node && plugin.is_valid()) {
		Ref<EditorDebuggerSession> target = plugin->get_session(session);
		if (done.is_valid() && target->is_active()) {
			target->send_message("scene:mcp_cancel", { uint64_t(get_instance_id()) });
		}
		node->remove_debugger_plugin(plugin);
	}
}
