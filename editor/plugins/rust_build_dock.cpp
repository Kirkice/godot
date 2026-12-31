/**************************************************************************/
/*  rust_build_dock.cpp                                                   */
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

#include "rust_editor_plugin.h"
#include "rust_build_dock.h"

#include "rust_project.h"

#include "core/object/callable_mp.h"
#include "editor/editor_interface.h"
#include "editor/editor_string_names.h"
#include "editor/inspector/editor_property_name_processor.h"
#include "editor/run/editor_run_bar.h"
#include "editor/script/script_editor_base.h"
#include "editor/script/script_editor_plugin.h"
#include "editor/themes/editor_scale.h"
#include "scene/gui/box_container.h"
#include "scene/gui/button.h"
#include "scene/gui/check_button.h"
#include "scene/gui/item_list.h"
#include "scene/gui/label.h"
#include "scene/gui/split_container.h"
#include "scene/gui/text_edit.h"

RustBuildDock::RustBuildDock(const Callable &p_action, const Callable &p_toggle) {
	set_name("Rust");
	set_layout_key(get_name());
	// Some locales already translate "Build" in the property catalog.
	const String build_title = TTR("Build");
	set_title(build_title == "Build" ? EditorPropertyNameProcessor::get_singleton()->translate_group_name(build_title) : build_title);
	set_default_slot(DOCK_SLOT_BOTTOM);
	set_available_layouts(DOCK_LAYOUT_HORIZONTAL | DOCK_LAYOUT_FLOATING);
	VBoxContainer *layout = memnew(VBoxContainer);
	add_child(layout);
	HBoxContainer *bar = memnew(HBoxContainer);
	layout->add_child(bar);
	auto add_action = [&](const String &p_label, const String &p_id) {
		Button *button = memnew(Button(p_label));
		button->connect(SNAME("pressed"), p_action.bind(p_id));
		bar->add_child(button);
		return button;
	};
	build = add_action(TTR("Build and Reload"), "build");
	check = add_action(TTR("Check"), "check");
	test = add_action(TTR("Test"), "test");
	cancel = add_action(TTR("Cancel"), "cancel");
	reload = memnew(CheckButton(TTR("Reload on Save")));
	reload->connect(SNAME("toggled"), p_toggle);
	bar->add_child(reload);
	game = memnew(Label);
	game->set_h_size_flags(SIZE_EXPAND_FILL);
	game->set_horizontal_alignment(HORIZONTAL_ALIGNMENT_RIGHT);
	game->set_clip_text(true);
	bar->add_child(game);
	status = memnew(Label);
	status->set_clip_text(true);
	status->set_auto_translate_mode(AUTO_TRANSLATE_MODE_DISABLED);
	layout->add_child(status);
	set_status(TTR("Save your Rust files, then build. Double-click a diagnostic to open its source."));

	HSplitContainer *split = memnew(HSplitContainer);
	split->set_v_size_flags(SIZE_EXPAND_FILL);
	split->set_custom_minimum_size(Size2(0, 96) * EDSCALE);
	layout->add_child(split);
	issues = memnew(ItemList);
	issues->set_accessibility_name(TTRC("Rust Diagnostics"));
	issues->set_auto_translate_mode(AUTO_TRANSLATE_MODE_DISABLED);
	issues->set_h_size_flags(SIZE_EXPAND_FILL);
	issues->set_text_overrun_behavior(TextServer::OVERRUN_TRIM_ELLIPSIS);
	issues->connect(SNAME("item_activated"), callable_mp(this, &RustBuildDock::_go_to_issue));
	split->add_child(issues);
	issues->hide();
	log = memnew(TextEdit);
	log->set_accessibility_name(TTRC("Cargo Output"));
	log->set_editable(false);
	log->set_h_size_flags(SIZE_EXPAND_FILL);
	log->set_line_wrapping_mode(TextEdit::LINE_WRAPPING_BOUNDARY);
	split->add_child(log);
	EditorRunBar *run = EditorRunBar::get_singleton();
	run->connect(SNAME("play_pressed"), callable_mp(this, &RustBuildDock::_game_changed));
	run->connect(SNAME("stop_pressed"), callable_mp(this, &RustBuildDock::_game_changed));
	_game_changed();
	set_busy(false, false);
}

void RustBuildDock::_game_changed() {
	EditorRunBar *run = EditorRunBar::get_singleton();
	const ProcessID pid = run->get_current_process();
	game->set_text(pid ? vformat(TTR("Game PID: %d"), pid) : String());
	game->set_tooltip_text(TTR("Attach a native debugger to this game process. Reload applies to the editor; restart the game to run the new library."));
}

bool RustBuildDock::reload_on_save() const {
	return reload->is_pressed();
}

void RustBuildDock::set_busy(bool p_busy, bool p_trusted) {
	build->set_disabled(p_busy);
	check->set_disabled(p_busy);
	test->set_disabled(p_busy);
	cancel->set_disabled(!p_busy);
	if (!p_trusted) {
		reload->set_pressed(false);
	}
	reload->set_disabled(!p_trusted);
	reload->set_tooltip_text(p_trusted ? TTR("Build and reload the editor extension after saving managed Rust files in this editor. Session only.") : TTR("Choose Build and Reload, then Trust Project for Session to enable automatic builds."));
}

void RustBuildDock::set_status(const String &p_status) {
	status->set_text(p_status);
	status->set_tooltip_text(p_status);
}

void RustBuildDock::show_result(const Dictionary &p_result, const String &p_error) {
	issues->clear();
	int errors = 0;
	int warnings = 0;
	const Array diagnostics = p_result.get("diagnostics", Array());
	for (const Dictionary diagnostic : diagnostics) {
		const String level = diagnostic["level"];
		const String code = diagnostic["code"];
		const String file = diagnostic["file"];
		const int line = diagnostic["line"];
		const int column = diagnostic["column"];
		const String message = diagnostic["message"];
		String label = code.is_empty() ? level : code;
		if (!file.is_empty()) {
			label += vformat("  %s:%d:%d", file.trim_prefix("res://rust/"), line, column);
		}
		label += "  " + message;
		const int idx = issues->add_item(label);
		issues->set_item_tooltip(idx, label);
		issues->set_item_metadata(idx, diagnostic);
		if (level == "error" || level == "warning") {
			const bool error = level == "error";
			errors += error;
			warnings += !error;
			issues->set_item_custom_fg_color(idx, get_theme_color(error ? SNAME("error_color") : SNAME("warning_color"), EditorStringName(Editor)));
		}
	}
	issues->set_visible(!diagnostics.is_empty());
	String output = p_result.get("output", "");
	if (!p_error.is_empty() && !output.contains(p_error)) {
		output += "\n" + p_error;
	}
	log->set_text(output);
	// Keep the full log available, but start at the compiler message or final result,
	// not at the helper's toolchain probes.
	if (!output.is_empty()) {
		const int error_start = output.find("\nerror[");
		if (error_start >= 0) {
			log->set_line_as_first_visible(output.count("\n", 0, error_start + 1));
		} else {
			log->set_line_as_last_visible(log->get_line_count() - 1);
		}
	}
	String summary = "Cargo " + String(p_result["action"]) + "  |  ";
	if (!p_error.is_empty()) {
		summary += p_error.get_slicec('\n', 0);
	} else if (p_result.get("unchanged", false)) {
		summary += TTR("Up to date");
	} else if (p_result.has("library")) {
		summary += bool(p_result.get("reloaded", false)) ? TTR("Editor reloaded") : TTR("Library loaded");
		if (EditorRunBar::get_singleton()->is_playing()) {
			summary += "  |  " + TTR("Restart the game to apply changes");
		}
	} else {
		summary += TTR("Succeeded");
	}
	if (p_result.has("elapsed_ms")) {
		summary += vformat(TTR("  |  %d ms  |  Errors: %d  Warnings: %d"), int(p_result["elapsed_ms"]), errors, warnings);
	}
	set_status(summary);
	set_title(p_error.is_empty() ? String() : TTR("Rust (failed)"));
	set_title_color(p_error.is_empty() ? Color(0, 0, 0, 0) : get_theme_color(SNAME("error_color"), EditorStringName(Editor)));
}

void RustBuildDock::_go_to_issue(int p_index) {
	const Dictionary diagnostic = issues->get_item_metadata(p_index);
	const String file = diagnostic["file"];
	const int line = diagnostic["line"];
	const int column = diagnostic["column"];
	if (line <= 0 || !RustProject::is_source_file(file)) {
		set_status(TTR("No local Rust source for this diagnostic. See Cargo output."));
		return;
	}
	ScriptEditor *editor = ScriptEditor::get_singleton();
	if (editor->open_file(file).is_null()) {
		return;
	}
	EditorInterface::get_singleton()->set_main_screen_editor("Script");
	TextEditorBase *tab = Object::cast_to<TextEditorBase>(editor->get_current_editor());
	if (tab && tab->get_edited_resource()->get_path() == file) {
		tab->goto_line_centered(line - 1, MAX(0, column - 1));
		tab->get_base_editor()->grab_focus();
	}
}
