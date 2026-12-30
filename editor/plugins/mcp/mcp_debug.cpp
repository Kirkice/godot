/**************************************************************************/
/*  mcp_debug.cpp                                                         */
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

#include "mcp_debug.h"

#include "editor/debugger/editor_debugger_node.h"
#include "editor/debugger/script_editor_debugger.h"

namespace {
Dictionary source_location(const String &p_file, const String &p_function, int p_line) {
	Dictionary source;
	source["file"] = p_file;
	source["function"] = p_function;
	source["line"] = p_line;
	return source;
}

// Keep the debugger's COW strings and stack vectors. Only materialize dictionaries for the requested page.
struct DebugEntry {
	int64_t id;
	const char *level;
	DebuggerMarshalls::OutputError data;
	String time;
	int64_t bytes = 0;

	bool matches(const String &p_filter) const {
		if (p_filter.is_empty() || data.error.findn(p_filter) >= 0 || data.error_descr.findn(p_filter) >= 0 ||
				data.source_file.findn(p_filter) >= 0 || data.source_func.findn(p_filter) >= 0) {
			return true;
		}
		for (const ScriptLanguage::StackInfo &frame : data.callstack) {
			if (frame.file.findn(p_filter) >= 0 || frame.func.findn(p_filter) >= 0) {
				return true;
			}
		}
		return false;
	}

	Dictionary describe() const {
		Dictionary entry;
		entry["id"] = id;
		entry["level"] = level;
		entry["message"] = data.error_descr.is_empty() ? data.error : data.error_descr;
		if (!time.is_empty()) {
			entry["time"] = time;
			entry["error"] = data.error;
			entry["description"] = data.error_descr;
			entry["source"] = source_location(data.source_file, data.source_func, data.source_line);
			Array stack;
			for (const ScriptLanguage::StackInfo &frame : data.callstack) {
				stack.push_back(source_location(frame.file, frame.func, frame.line));
			}
			entry["callstack"] = stack;
		}
		return entry;
	}
};

struct DebugSession {
	List<DebugEntry> entries;
	int64_t bytes = 0;
	int64_t dropped = 0;
	String reason;
	Array frames;

	void append(DebugEntry &p_entry) {
		constexpr int MAX_ENTRIES = 1024;
		constexpr int MAX_BYTES = 4 * 1024 * 1024;
		const DebuggerMarshalls::OutputError &data = p_entry.data;
		int64_t chars = data.error.length() + data.error_descr.length() + data.source_file.length() + data.source_func.length() + p_entry.time.length();
		for (const ScriptLanguage::StackInfo &frame : data.callstack) {
			chars += frame.file.length() + frame.func.length();
		}
		p_entry.bytes = sizeof(DebugEntry) + chars * sizeof(char32_t) + data.callstack.size() * sizeof(ScriptLanguage::StackInfo);
		if (p_entry.bytes > MAX_BYTES) {
			dropped++;
			return;
		}
		while (entries.size() >= MAX_ENTRIES || bytes + p_entry.bytes > MAX_BYTES) {
			bytes -= entries.front()->get().bytes;
			entries.pop_front();
			dropped++;
		}
		bytes += p_entry.bytes;
		entries.push_back(p_entry);
	}
};

// Both message dispatch and MCP queries run on the editor main thread.
HashMap<ScriptEditorDebugger *, DebugSession> sessions;
int64_t next_id = 1;

bool valid_integer(const Variant &p_value, int64_t p_min, int64_t p_max) {
	// JSON numbers may arrive as floats.
	if (p_value.get_type() != Variant::INT && p_value.get_type() != Variant::FLOAT) {
		return false;
	}
	const double value = p_value;
	return value >= p_min && value <= p_max && value == int64_t(value);
}
} // namespace

void mcp_debug_start(ScriptEditorDebugger *p_debugger) {
	sessions.erase(p_debugger);
	sessions.insert(p_debugger, DebugSession());
}

void mcp_debug_remove(ScriptEditorDebugger *p_debugger) {
	sessions.erase(p_debugger);
}

void mcp_debug_pause(ScriptEditorDebugger *p_debugger, const String &p_reason) {
	if (DebugSession *session = sessions.getptr(p_debugger)) {
		session->reason = p_reason;
		session->frames = Array();
	}
}

void mcp_debug_stack(ScriptEditorDebugger *p_debugger, const Array &p_frames) {
	sessions[p_debugger].frames = p_frames;
}

void mcp_debug_output(ScriptEditorDebugger *p_debugger, const String &p_message, bool p_error) {
	DebugEntry entry{ next_id++, p_error ? "error" : "output", {}, {} };
	entry.data.error = p_message;
	sessions[p_debugger].append(entry);
}

void mcp_debug_error(ScriptEditorDebugger *p_debugger, const DebuggerMarshalls::OutputError &p_error, const String &p_time) {
	DebugEntry entry{ next_id++, p_error.warning ? "warning" : "error", p_error, p_time };
	sessions[p_debugger].append(entry);
}

Dictionary mcp_query_debug(const Dictionary &p_arguments, String &r_error) {
	EditorDebuggerNode *node = EditorDebuggerNode::get_singleton();
	ScriptEditorDebugger *debugger = node ? node->get_current_debugger() : nullptr;
	if (!debugger) {
		r_error = "Editor debugger unavailable.";
		return {};
	}
	const int current = node->get_debugger_id(debugger);
	const Variant session_arg = p_arguments.get("session", current);
	const Variant limit_arg = p_arguments.get("limit", 50);
	const Variant after_arg = p_arguments.get("after", 0);
	if (!valid_integer(session_arg, 0, INT32_MAX) || !valid_integer(limit_arg, 1, 200) || !valid_integer(after_arg, 0, 9007199254740991LL)) {
		r_error = "Expected non-negative integer session and after, and integer limit from 1 to 200.";
		return {};
	}
	const int id = session_arg;
	const int limit = limit_arg;
	int64_t cursor = after_arg;
	const Variant filter_arg = p_arguments.get("filter", "");
	const Variant level_arg = p_arguments.get("level", "all");
	if (filter_arg.get_type() != Variant::STRING || level_arg.get_type() != Variant::STRING) {
		r_error = "filter and level must be strings.";
		return {};
	}
	const String filter = filter_arg;
	const String level = level_arg;
	if (level != "all" && level != "output" && level != "warning" && level != "error") {
		r_error = "level must be all, output, warning or error.";
		return {};
	}
	if (id != current) {
		debugger = nullptr;
		for (const KeyValue<ScriptEditorDebugger *, DebugSession> &E : sessions) {
			if (node->get_debugger_id(E.key) == id) {
				debugger = E.key;
				break;
			}
		}
		if (!debugger) {
			r_error = "Unknown debugger session.";
			return {};
		}
	}

	const DebugSession &session = sessions[debugger];
	Array entries;
	bool has_more = false;
	for (const DebugEntry &entry : session.entries) {
		if (entry.id <= cursor) {
			continue;
		}
		if ((level == "all" || level == entry.level) && entry.matches(filter)) {
			if (entries.size() == limit) {
				has_more = true;
				break;
			}
			entries.push_back(entry.describe());
		}
		cursor = entry.id;
	}

	const bool active = debugger->is_session_active();
	const bool paused = active && debugger->is_breaked();
	Dictionary result;
	result["session"] = id;
	result["active"] = active;
	result["paused"] = paused;
	result["reason"] = paused ? session.reason : String();
	result["frames"] = paused ? session.frames : Array();
	result["entries"] = entries;
	result["next_after"] = cursor;
	result["has_more"] = has_more;
	result["dropped"] = session.dropped;
	return result;
}
