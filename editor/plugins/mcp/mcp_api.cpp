/**************************************************************************/
/*  mcp_api.cpp                                                           */
/**************************************************************************/
/*                         This file is part of:                          */
/*                             GODOT ENGINE                               */
/*                        https://godotengine.org                         */
/**************************************************************************/
/* Copyright (c) 2014-present Godot Engine contributors (see AUTHORS.md). */
/* Copyright (c) 2007-2014 Juan Linietz, Ariel Manzur.                    */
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

#include "mcp_api.h"

#include "core/config/engine.h"
#include "core/doc_data.h"
#include "core/object/class_db.h"

namespace {
bool matches_name(const String &p_name, const String &p_filter) {
	return p_filter.is_empty() || p_name.findn(p_filter) >= 0;
}

bool is_public_class(const StringName &p_class) {
	return ClassDB::is_class_exposed(p_class) && ClassDB::is_class_enabled(p_class);
}

Array describe_methods(const List<MethodInfo> &p_methods, const String &p_filter) {
	Array result;
	for (const MethodInfo &method : p_methods) {
		if (!matches_name(method.name, p_filter)) {
			continue;
		}
		// Use the editor documentation's type names, qualifiers and default expressions.
		DocData::MethodDoc doc;
		DocData::method_doc_from_methodinfo(doc, method, String());
		result.push_back(DocData::MethodDoc::to_dict(doc));
	}
	return result;
}

Array describe_properties(const StringName &p_class, const String &p_filter, bool p_inherited) {
	List<PropertyInfo> properties;
	ClassDB::get_property_list(p_class, &properties, !p_inherited);
	// ClassDB reads live state rather than constructor defaults for singletons.
	const bool singleton = Engine::get_singleton()->has_singleton(p_class);
	Array result;
	for (const PropertyInfo &property : properties) {
		if (property.usage & (PROPERTY_USAGE_CATEGORY | PROPERTY_USAGE_GROUP | PROPERTY_USAGE_SUBGROUP | PROPERTY_USAGE_INTERNAL | PROPERTY_USAGE_SECRET)) {
			continue;
		}
		if (!matches_name(property.name, p_filter)) {
			continue;
		}
		DocData::ArgumentDoc doc;
		DocData::argument_doc_from_arginfo(doc, property);
		if (!singleton) {
			bool valid = false;
			const Variant value = ClassDB::class_get_default_property_value(p_class, property.name, &valid);
			if (valid && (value.get_type() != Variant::OBJECT || !value.get_validated_object())) {
				doc.default_value = DocData::get_default_value_string(value);
			}
		}
		Dictionary entry = DocData::ArgumentDoc::to_dict(doc);
		if (!property.hint_string.is_empty() && property.hint_string != doc.type) {
			entry["hint_string"] = property.hint_string;
		}
		if ((property.usage & PROPERTY_USAGE_READ_ONLY) || ClassDB::get_property_setter(p_class, property.name) == StringName()) {
			entry["read_only"] = true;
		}
		result.push_back(entry);
	}
	return result;
}

Dictionary describe_enums(const StringName &p_class, const String &p_filter, bool p_inherited) {
	List<StringName> enums;
	ClassDB::get_enum_list(p_class, &enums, !p_inherited);
	Dictionary result;
	for (const StringName &name : enums) {
		if (!matches_name(name, p_filter)) {
			continue;
		}
		List<StringName> constants;
		ClassDB::get_enum_constants(p_class, name, &constants, !p_inherited);
		Dictionary values;
		for (const StringName &constant : constants) {
			values[constant] = ClassDB::get_integer_constant(p_class, constant);
		}
		Dictionary entry;
		entry["is_bitfield"] = ClassDB::is_enum_bitfield(p_class, name, !p_inherited);
		entry["values"] = values;
		result[name] = entry;
	}
	return result;
}
} // namespace

Dictionary mcp_query_api(const Dictionary &p_arguments, String &r_error) {
	r_error = String();
	for (const char *key : { "class_name", "section", "filter" }) {
		const Variant *value = p_arguments.getptr(key);
		if (value && value->get_type() != Variant::STRING) {
			r_error = vformat("%s must be a string.", key);
			return Dictionary();
		}
	}
	const Variant *inherited_arg = p_arguments.getptr("inherited");
	if (inherited_arg && inherited_arg->get_type() != Variant::BOOL) {
		r_error = "inherited must be a boolean.";
		return Dictionary();
	}
	const bool inherited = inherited_arg && bool(*inherited_arg);
	const String section = p_arguments.get("section", "all");
	const bool all = section == "all";
	if (!all && section != "methods" && section != "properties" && section != "signals" && section != "enums" && section != "constants") {
		r_error = "section must be all, methods, properties, signals, enums or constants.";
		return Dictionary();
	}

	const String filter = p_arguments.get("filter", "");
	const String class_name = p_arguments.get("class_name", "");
	Dictionary result;
	result["engine_version"] = Engine::get_singleton()->get_version_info();
	if (class_name.is_empty()) {
		LocalVector<StringName> classes;
		ClassDB::get_class_list(classes);
		Array names;
		for (const StringName &name : classes) {
			if (matches_name(name, filter) && is_public_class(name)) {
				names.push_back(name);
			}
		}
		result["classes"] = names;
		return result;
	}

	const StringName type = class_name;
	if (!ClassDB::class_exists(type) || !is_public_class(type)) {
		r_error = vformat("Unknown or unavailable ClassDB class '%s'.", class_name);
		return Dictionary();
	}
	Array ancestors;
	for (StringName parent = ClassDB::get_parent_class(type); parent != StringName(); parent = ClassDB::get_parent_class(parent)) {
		ancestors.push_back(parent);
	}
	result["class_name"] = class_name;
	result["inheritance"] = ancestors;
	result["can_instantiate"] = ClassDB::can_instantiate(type);
	result["inherited"] = inherited;
	if (all || section == "methods") {
		List<MethodInfo> methods;
		ClassDB::get_method_list(type, &methods, !inherited);
		result["methods"] = describe_methods(methods, filter);
	}
	if (all || section == "properties") {
		result["properties"] = describe_properties(type, filter, inherited);
	}
	if (all || section == "signals") {
		List<MethodInfo> signal_list;
		ClassDB::get_signal_list(type, &signal_list, !inherited);
		result["signals"] = describe_methods(signal_list, filter);
	}
	if (all || section == "enums") {
		result["enums"] = describe_enums(type, filter, inherited);
	}
	if (all || section == "constants") {
		List<String> constants;
		ClassDB::get_integer_constant_list(type, &constants, !inherited);
		Dictionary values;
		for (const String &name : constants) {
			if (matches_name(name, filter)) {
				values[name] = ClassDB::get_integer_constant(type, name);
			}
		}
		result["constants"] = values;
	}
	return result;
}
