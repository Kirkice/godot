/**************************************************************************/
/*  rust_project.h                                                        */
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

#include "core/string/ustring.h"
#include "core/variant/dictionary.h"

namespace RustProject {

inline constexpr const char *EXTENSION = "res://rust_game.gdextension";

bool is_managed();
bool is_loaded();
String validate_export(bool p_debug);
String register_export_classes(bool p_debug);
String artifact_path(bool p_debug = true);
String export_config();

bool is_valid_class_name(const String &p_class);
bool exists();
bool is_source_file(const String &p_path);
bool is_script_path(const String &p_path);
bool is_editor_tool(const String &p_path);
String open_editor_tool(String &r_error);
String prepare_editor_tool(const String &p_code);
Variant run_editor_tool(const String &p_artifact, String &r_error);
Dictionary status();
String node_source(const String &p_class);
Dictionary create(const String &p_class, String &r_error, const String &p_base = String(), bool p_countdown = false);
Dictionary add_node(const String &p_class, String &r_error, const String &p_base = String(), bool p_countdown = false);
Dictionary inspect(const String &p_class, String &r_error);
Dictionary deploy(const String &p_artifact, String &r_error);
String last_artifact();

} // namespace RustProject
