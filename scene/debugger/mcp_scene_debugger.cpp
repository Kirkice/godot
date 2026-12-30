/**************************************************************************/
/*  mcp_scene_debugger.cpp                                                */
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

#include "mcp_scene_debugger.h"

#if defined(DEBUG_ENABLED) && defined(MCP_BRIDGE_ENABLED)

#include "core/config/engine.h"
#include "core/debugger/engine_debugger.h"
#include "core/input/input.h"
#include "core/input/input_map.h"
#include "core/object/callable_mp.h"
#include "core/os/memory.h"
#include "core/templates/local_vector.h"
#include "scene/main/scene_tree.h"
#include "scene/main/window.h"
#include "servers/rendering/rendering_server.h"
#include "servers/rendering/rendering_server_globals.h"

namespace MCPSceneDebugger {

static void _reply(int64_t p_id, const Dictionary &p_result, const String &p_error = String()) {
	EngineDebugger::get_singleton()->send_message("mcp:result", { p_id, p_result, p_error });
}

// JSON numbers can arrive as either integer or floating-point Variants.
static bool _number(const Variant &p_value, double p_min, double p_max, bool p_integer = false) {
	if (p_value.get_type() != Variant::FLOAT && p_value.get_type() != Variant::INT) {
		return false;
	}
	const double value = p_value;
	return value >= p_min && value <= p_max && (!p_integer || value == Math::floor(value));
}

static String _make_event(const Dictionary &p_event, Ref<InputEvent> &r_event, Vector2 &r_position, BitField<MouseButtonMask> &r_mask) {
	const String type = p_event.get("type", "");
	const Variant device = p_event.get("device", 0);
	if (!_number(device, 0, 15, true)) {
		return "device must be an integer from 0 to 15.";
	}
	if (type != "mouse_motion" && type != "joy_axis" && p_event.get("pressed", Variant()).get_type() != Variant::BOOL) {
		return "pressed must be a boolean.";
	}
	const bool pressed = p_event.get("pressed", false);
	Ref<InputEventWithModifiers> modifiers;
	if (type == "key") {
		const Variant name = p_event.get("key", Variant());
		if (name.get_type() != Variant::STRING || String(name).contains("+")) {
			return "Use one Godot key name and separate modifier flags.";
		}
		const Key code = find_keycode(name);
		if (code == Key::NONE || code == Key::UNKNOWN) {
			return "Unknown Godot key: " + String(name);
		}
		Ref<InputEventKey> key;
		key.instantiate();
		key->set_keycode(code);
		key->set_physical_keycode(code);
		key->set_key_label(code);
		key->set_pressed(pressed);
		if (pressed && keycode_has_unicode(code) && uint32_t(code) <= 0x10ffff) {
			char32_t character = char32_t(code);
			if (code >= Key::A && code <= Key::Z && !bool(p_event.get("shift", false))) {
				character += 'a' - 'A';
			}
			key->set_unicode(character);
		}
		modifiers = key;
	} else if (type == "mouse_motion" || type == "mouse_button") {
		const Variant x = p_event.get("x", Variant());
		const Variant y = p_event.get("y", Variant());
		if (!_number(x, INT32_MIN, INT32_MAX) || !_number(y, INT32_MIN, INT32_MAX)) {
			return "x and y must be window pixel coordinates.";
		}
		const Vector2 position(x, y);
		Ref<InputEventMouse> mouse;
		if (type == "mouse_motion") {
			const Variant dx = p_event.get("dx", position.x - r_position.x);
			const Variant dy = p_event.get("dy", position.y - r_position.y);
			if (!_number(dx, INT32_MIN, INT32_MAX) || !_number(dy, INT32_MIN, INT32_MAX)) {
				return "dx and dy must be pixel distances.";
			}
			Ref<InputEventMouseMotion> motion;
			motion.instantiate();
			motion->set_relative(Vector2(dx, dy));
			motion->set_relative_screen_position(motion->get_relative());
			mouse = motion;
		} else {
			const Variant index = p_event.get("button", Variant());
			if (!_number(index, 1, int(MouseButton::MB_XBUTTON2), true)) {
				return "button must be a mouse button index from 1 to 9.";
			}
			const MouseButton button = MouseButton(int(index));
			if (pressed) {
				r_mask.set_flag(mouse_button_to_mask(button));
			} else {
				r_mask.clear_flag(mouse_button_to_mask(button));
			}
			Ref<InputEventMouseButton> click;
			click.instantiate();
			click->set_button_index(button);
			click->set_pressed(pressed);
			mouse = click;
		}
		r_position = position;
		mouse->set_position(position);
		mouse->set_global_position(position);
		mouse->set_button_mask(r_mask);
		modifiers = mouse;
	} else if (type == "joy_button") {
		const Variant index = p_event.get("button", Variant());
		if (!_number(index, 0, int(JoyButton::MAX) - 1, true)) {
			return "Invalid joypad button index.";
		}
		Ref<InputEventJoypadButton> button;
		button.instantiate();
		button->set_button_index(JoyButton(int(index)));
		button->set_pressed(pressed);
		button->set_pressure(pressed ? 1.0f : 0.0f);
		r_event = button;
	} else if (type == "joy_axis") {
		const Variant axis = p_event.get("axis", Variant());
		const Variant value = p_event.get("value", Variant());
		if (!_number(axis, 0, int(JoyAxis::MAX) - 1, true) || !_number(value, -1, 1)) {
			return "Expected a joypad axis index and a value from -1 to 1.";
		}
		Ref<InputEventJoypadMotion> motion;
		motion.instantiate();
		motion->set_axis(JoyAxis(int(axis)));
		motion->set_axis_value(value);
		r_event = motion;
	} else if (type == "action") {
		const Variant name = p_event.get("action", Variant());
		if (name.get_type() != Variant::STRING || !InputMap::get_singleton()->has_action(name)) {
			return "Unknown InputMap action: " + String(name);
		}
		const Variant strength = p_event.get("strength", 1.0);
		if (!_number(strength, 0, 1)) {
			return "strength must be from 0 to 1.";
		}
		Ref<InputEventAction> action;
		action.instantiate();
		action->set_action(name);
		action->set_pressed(pressed);
		action->set_strength(pressed ? float(strength) : 0.0f);
		r_event = action;
	} else {
		return "Unknown input event type: " + type;
	}

	if (modifiers.is_valid()) {
		for (const char *flag : { "shift", "ctrl", "alt", "meta" }) {
			if (p_event.get(flag, false).get_type() != Variant::BOOL) {
				return "Modifier flags must be booleans.";
			}
		}
		modifiers->set_shift_pressed(p_event.get("shift", false));
		modifiers->set_ctrl_pressed(p_event.get("ctrl", false));
		modifiers->set_alt_pressed(p_event.get("alt", false));
		modifiers->set_meta_pressed(p_event.get("meta", false));
		modifiers->set_window_id(SceneTree::get_singleton()->get_root()->get_window_id());
		r_event = modifiers;
	}
	r_event->set_device(device);
	return String();
}

static int64_t pending_input = 0;

static void _dispatch_input(int64_t p_id, Array p_events) {
	if (pending_input != p_id) {
		return;
	}
	Input *input = Input::get_singleton();
	if (input->is_input_disabled() || SceneTree::get_singleton()->is_suspended() || SceneTree::get_singleton()->get_root()->is_input_disabled()) {
		pending_input = 0;
		_reply(p_id, Dictionary(), "Resume the game and enable game input first.");
		return;
	}

	// Validate the entire batch before changing any input state.
	LocalVector<Ref<InputEvent>> events;
	events.resize(p_events.size());
	Vector2 position = input->get_mouse_position();
	BitField<MouseButtonMask> mask = input->get_mouse_button_mask();
	for (int i = 0; i < p_events.size(); i++) {
		const String error = p_events[i].get_type() == Variant::DICTIONARY ? _make_event(p_events[i], events[i], position, mask) : String("Expected an event object.");
		if (!error.is_empty()) {
			pending_input = 0;
			_reply(p_id, Dictionary(), vformat("events[%d]: %s", i, error));
			return;
		}
	}
	for (const Ref<InputEvent> &event : events) {
		input->parse_input_event(event);
		input->flush_buffered_events(); // Keep adjacent mouse motions distinct, even with accumulated input.
		// A breakpoint in _input can process a cancellation before returning.
		if (pending_input != p_id) {
			return;
		}
	}
	pending_input = 0;
	Dictionary result;
	result["injected"] = events.size();
	result["process_frame"] = Engine::get_singleton()->get_process_frames();
	_reply(p_id, result);
}

Error input(const Array &p_args) {
	ERR_FAIL_COND_V(p_args.size() != 2 || p_args[0].get_type() != Variant::INT || p_args[1].get_type() != Variant::DICTIONARY, ERR_INVALID_DATA);
	const int64_t id = p_args[0];
	const Dictionary args = p_args[1];
	const Variant events = args.get("events", Variant());
	if (events.get_type() != Variant::ARRAY || Array(events).is_empty() || Array(events).size() > 128) {
		_reply(id, Dictionary(), "Expected 1 to 128 events.");
	} else if (pending_input) {
		_reply(id, Dictionary(), "Another input batch is pending.");
	} else {
		// Debugger messages arrive at the end of a frame. Deliver before _process so
		// is_action_just_pressed() also observes the transition in that frame.
		const Error error = SceneTree::get_singleton()->connect(SNAME("process_frame"), callable_mp_static(_dispatch_input).bind(id, events), Object::CONNECT_ONE_SHOT);
		if (error == OK) {
			pending_input = id;
		} else {
			_reply(id, Dictionary(), "Could not schedule input on the game frame.");
		}
	}
	return OK;
}

struct Profile {
	int64_t id = 0;
	int frames = 0;
	int ticks = 0;
	double frame_ms = 0;
	double process_ms = 0;
	double physics_ms = 0;
	double max_frame_ms = 0;
	bool owns_timestamps = false;
	int gpu_samples = 0;
	double gpu_ms = 0;
	double max_gpu_ms = 0;
	Vector<RenderingServerTypes::FrameProfileArea> last_areas;
};

static Profile sample;

static void _toggle(void *, bool p_enable, const Array &) {
	if (!p_enable) {
		if (sample.owns_timestamps && !EngineDebugger::is_profiling("visual")) {
			RenderingServer::get_singleton()->set_frame_profiling_enabled(false);
		}
		sample = Profile();
	}
}

static void _tick(void *, double p_frame_time, double p_process_time, double p_physics_time, double) {
	if (!sample.id) {
		return;
	}
	sample.ticks++;
	if (sample.ticks <= sample.frames) {
		sample.frame_ms += p_frame_time * 1000.0;
		sample.max_frame_ms = MAX(sample.max_frame_ms, p_frame_time * 1000.0);
		sample.process_ms += p_process_time * 1000.0;
		sample.physics_ms += p_physics_time * 1000.0;
	}

	RenderingServer *rs = RenderingServer::get_singleton();
	if (RSG::threaded) {
		rs->sync();
	}
	// The renderer keeps its previous COW vector when there are no new timestamps.
	// Don't double count it, or treat a missing/zero GPU counter as a measurement.
	const Vector<RenderingServerTypes::FrameProfileArea> areas = rs->get_frame_profile();
	if (areas.size() > 1 && areas.ptr() != sample.last_areas.ptr()) {
		const double elapsed = areas[areas.size() - 1].gpu_msec;
		if (elapsed > 0 && elapsed < 10000.0) {
			sample.gpu_samples++;
			sample.gpu_ms += elapsed;
			sample.max_gpu_ms = MAX(sample.max_gpu_ms, elapsed);
		}
		sample.last_areas = areas;
	}
	// Allow for buffered frames in flight, but also finish on headless renderers.
	if (sample.ticks < sample.frames || (sample.gpu_samples < sample.frames && sample.ticks < sample.frames + 8)) {
		return;
	}

	Dictionary result;
	result["frames"] = sample.frames;
	result["fps"] = Engine::get_singleton()->get_frames_per_second();
	result["cpu_frame_ms"] = sample.frame_ms / sample.frames;
	result["cpu_frame_max_ms"] = sample.max_frame_ms;
	result["process_ms"] = sample.process_ms / sample.frames;
	result["physics_ms"] = sample.physics_ms / sample.frames;
	result["gpu_available"] = sample.gpu_samples > 0;
	result["gpu_samples"] = sample.gpu_samples;
	result["gpu_adapter"] = rs->get_video_adapter_name();
	if (sample.gpu_samples) {
		result["gpu_frame_ms"] = sample.gpu_ms / sample.gpu_samples;
		result["gpu_frame_max_ms"] = sample.max_gpu_ms;
	} else {
		result["gpu_unavailable_reason"] = "The renderer returned no usable GPU timestamp intervals during capture.";
	}
	result["static_bytes"] = Memory::get_mem_usage();
	result["static_peak_bytes"] = Memory::get_mem_max_usage();
	result["video_bytes"] = rs->get_rendering_info(RSE::RENDERING_INFO_VIDEO_MEM_USED);
	result["texture_bytes"] = rs->get_rendering_info(RSE::RENDERING_INFO_TEXTURE_MEM_USED);
	result["buffer_bytes"] = rs->get_rendering_info(RSE::RENDERING_INFO_BUFFER_MEM_USED);
	result["draw_calls"] = rs->get_rendering_info(RSE::RENDERING_INFO_TOTAL_DRAW_CALLS_IN_FRAME);
	result["primitives"] = rs->get_rendering_info(RSE::RENDERING_INFO_TOTAL_PRIMITIVES_IN_FRAME);
	result["rendered_objects"] = rs->get_rendering_info(RSE::RENDERING_INFO_TOTAL_OBJECTS_IN_FRAME);
	_reply(sample.id, result);
	EngineDebugger::get_singleton()->profiler_enable("mcp_runtime", false);
}

Error profile(const Array &p_args) {
	ERR_FAIL_COND_V(p_args.size() != 2 || p_args[0].get_type() != Variant::INT || p_args[1].get_type() != Variant::DICTIONARY, ERR_INVALID_DATA);
	const int64_t id = p_args[0];
	const Dictionary args = p_args[1];
	const Variant frames = args.get("frames", 10);
	if (!_number(frames, 1, 120, true)) {
		_reply(id, Dictionary(), "frames must be an integer from 1 to 120.");
	} else if (sample.id) {
		_reply(id, Dictionary(), "Another runtime profile is in progress.");
	} else {
		RenderingServer *rs = RenderingServer::get_singleton();
		if (RSG::threaded) {
			rs->sync();
		}
		sample.id = id;
		sample.frames = frames;
		sample.last_areas = rs->get_frame_profile();
		sample.owns_timestamps = !RSG::utilities->capturing_timestamps;
		if (sample.owns_timestamps) {
			rs->set_frame_profiling_enabled(true);
		}
		EngineDebugger::get_singleton()->profiler_enable("mcp_runtime", true);
	}
	return OK;
}

Error cancel(const Array &p_args) {
	ERR_FAIL_COND_V(p_args.size() != 1 || p_args[0].get_type() != Variant::INT, ERR_INVALID_DATA);
	const int64_t id = p_args[0];
	if (pending_input == id) {
		pending_input = 0;
	}
	if (sample.id == id) {
		EngineDebugger::get_singleton()->profiler_enable("mcp_runtime", false);
	}
	return OK;
}

void initialize() {
	EngineDebugger::register_profiler("mcp_runtime", EngineDebugger::Profiler(nullptr, _toggle, nullptr, _tick));
}

void deinitialize() {
	pending_input = 0;
	EngineDebugger::unregister_profiler("mcp_runtime");
}

} // namespace MCPSceneDebugger

#endif // DEBUG_ENABLED && MCP_BRIDGE_ENABLED
