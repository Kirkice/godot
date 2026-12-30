#include "cycles_editor_plugin.h"

#include "core/config/project_settings.h"
#include "core/io/dir_access.h"
#include "core/io/file_access.h"
#include "core/io/resource_saver.h"
#include "core/os/os.h"
#include "editor/editor_data.h"
#include "editor/editor_interface.h"
#include "editor/editor_node.h"
#include "editor/editor_undo_redo_manager.h"
#include "protocol/gcrs.h"
#include "scene/3d/reflection_probe.h"
#include "scene/gui/line_edit.h"
#include "scene/gui/option_button.h"
#include "scene/gui/spin_box.h"
#include "scene/resources/image_texture.h"
#include "scene_conversion.h"
#include "scene_export.h"

namespace {
String capture_faces(ReflectionProbe *p_probe, gcrs::SceneData &p_scene, const String &p_server, uint32_t p_device, int p_samples, Ref<Cubemap> &r_map) {
	const Transform3D world = p_probe->get_global_transform().orthonormalized();
	const Vector3 offset = p_probe->get_origin_offset();
	const Vector3 span = p_probe->get_size() * 0.5 + offset.abs();
	p_scene.camera.fov = Math::PI / 2;
	p_scene.camera.near_clip = 0.01f;
	p_scene.camera.far_clip = MAX(p_probe->get_max_distance(), float(span[span.max_axis_index()]));
	EditorProgress progress("cycles_reflection", TTR("Cycles Reflection Probe"), 600, true);
	CyclesClient worker;
	worker.start(p_server);
	OS *os = OS::get_singleton();
	while (worker.get_state() == CyclesClient::STARTING) {
		if (progress.step(TTR("Starting Cycles"), 0, false)) {
			return TTR("Bake canceled.");
		}
		os->delay_usec(10000);
		worker.poll();
	}
	Vector<Ref<Image>> faces;
	for (int i = 0; i < 6; i++) {
		// Match RendererSceneCull's +X, -X, +Y, -Y, +Z, -Z captures.
		Vector3 direction;
		direction[i / 2] = (i & 1) ? -1 : 1;
		const Vector3 up = direction.y ? Vector3(0, 0, direction.y) : Vector3(0, -1, 0);
		p_scene.camera.transform = cycles_conversion::to_matrix(world * Transform3D(Basis::looking_at(direction, up), offset));
		if (worker.get_state() != CyclesClient::READY || !worker.render_face(p_device, p_samples, p_scene, i == 0)) {
			return worker.get_status();
		}
		const String message = vformat(TTR("Rendering cubemap face %d/6"), i + 1);
		while (worker.get_state() == CyclesClient::RENDERING) {
			if (progress.step(message, int(100 * (i + worker.get_progress())), false)) {
				worker.cancel();
				return TTR("Bake canceled.");
			}
			os->delay_usec(10000);
			worker.poll();
		}
		Ref<Image> face = worker.get_frame();
		if (face.is_null()) {
			return worker.get_status();
		}
		face->flip_y(); // Godot camera images are top-down; samplerCube uses the opposite V.
		face->convert(Image::FORMAT_RGBAH);
		faces.push_back(face);
	}
	worker.stop();
	r_map.instantiate();
	const Error error = r_map->create_from_images(faces);
	while (worker.get_state() == CyclesClient::STOPPING) {
		worker.poll();
		os->delay_usec(1000);
	}
	return error == OK ? String() : TTR("Could not assemble the HDR cubemap.");
}
} // namespace

void CyclesEditorPlugin::_bake_reflection() {
	EditorInterface *editor = EditorInterface::get_singleton();
	Node *root = editor->get_edited_scene_root();
	const List<Node *> selected = editor->get_selection()->get_full_selected_node_list();
	ReflectionProbe *probe = selected.size() == 1 ? Object::cast_to<ReflectionProbe>(selected.front()->get()) : nullptr;
	if (!root || !probe || (probe != root && !root->is_ancestor_of(probe)) || probe->get_update_mode() != ReflectionProbe::UPDATE_ONCE) {
		_set_status(TTR("Select one ReflectionProbe with Update Mode set to Once."));
		return;
	}
	if (probe != root && (!probe->get_owner() || (probe->get_owner() != root && !root->is_editable_instance(probe->get_owner())))) {
		_set_status(TTR("Make the selected probe editable before baking."));
		return;
	}
	_store_path();
	gcrs::SceneData scene;
	scene.settings.width = scene.settings.height = int(GLOBAL_GET("rendering/reflections/reflection_atlas/reflection_size"));
	scene.settings.bounces = bounces->get_value();
	scene.settings.denoise = 0;
	scene.settings.noise_threshold = 0;
	String error, warnings;
	if (!cycles_export_reflection(root, probe, scene, error, warnings)) {
		_set_status(error);
		return;
	}
	if (!warnings.is_empty()) {
		WARN_PRINT("Cycles: " + warnings);
	}
	Ref<Cubemap> map;
	const uint32_t device_id = device->get_selected() < 0 ? gcrs::CPU : uint32_t(device->get_selected_id());
	error = capture_faces(probe, scene, server_path->get_text(), device_id, samples->get_value(), map);
	if (!error.is_empty()) {
		_set_status(error);
		return;
	}
	const String directory = "res://cycles_bakes";
	String path;
	do {
		path = directory.path_join("reflection_" + Resource::generate_scene_unique_id() + ".res");
	} while (FileAccess::exists(path));
	if (DirAccess::make_dir_recursive_absolute(directory) != OK || ResourceSaver::save(map, path, ResourceSaver::FLAG_COMPRESS) != OK) {
		_set_status(vformat(TTR("Could not save %s."), path));
		return;
	}
	map->set_path(path);
	EditorUndoRedoManager *undo = EditorUndoRedoManager::get_singleton();
	undo->create_action(TTR("Bake Cycles Reflection Probe"), UndoRedo::MERGE_DISABLE, root);
	undo->add_do_property(probe, SNAME("baked_cubemap"), map);
	undo->add_undo_property(probe, SNAME("baked_cubemap"), probe->get_baked_cubemap());
	undo->commit_action();
	_set_status(vformat(TTR("Baked reflection. Save the scene to keep %s."), path));
}
