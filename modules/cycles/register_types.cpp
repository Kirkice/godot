#include "register_types.h"

#ifdef TOOLS_ENABLED
#include "cycles_editor_plugin.h"
#include "lightmapper_cycles.h"
#endif

void initialize_cycles_module(ModuleInitializationLevel p_level) {
#ifdef TOOLS_ENABLED
	if (p_level == MODULE_INITIALIZATION_LEVEL_EDITOR) {
		LightmapperCycles::register_backend();
		EditorPlugins::add_by_type<CyclesEditorPlugin>();
	}
#endif
}

void uninitialize_cycles_module(ModuleInitializationLevel p_level) {
#ifdef TOOLS_ENABLED
	if (p_level == MODULE_INITIALIZATION_LEVEL_EDITOR) {
		Lightmapper::create_cycles = nullptr;
	}
#endif
}
