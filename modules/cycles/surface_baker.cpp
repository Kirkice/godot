#include "cycles_editor_plugin.h"

#include "core/object/callable_mp.h"
#include "core/os/os.h"
#include "editor/docks/editor_dock.h"
#include "editor/editor_data.h"
#include "editor/editor_interface.h"
#include "editor/editor_node.h"
#include "editor/themes/editor_scale.h"
#include "lightmap_atlas.h"
#include "protocol/gcrs.h"
#include "scene/3d/camera_3d.h"
#include "scene/3d/mesh_instance_3d.h"
#include "scene/gui/box_container.h"
#include "scene/gui/button.h"
#include "scene/gui/grid_container.h"
#include "scene/gui/label.h"
#include "scene/gui/line_edit.h"
#include "scene/gui/option_button.h"
#include "scene/gui/spin_box.h"
#include "scene/main/window.h"
#include "scene_export.h"
#include "surface_assets.h"

namespace {
struct SurfaceJob {
	gcrs::SceneData scene;
	std::vector<gcrs::BakeTarget> targets;
	CyclesLightmapAtlas atlas;
	Vector<Lightmapper::MeshData> meshes;
	Vector<MeshInstance3D *> nodes;
	Vector<int> surfaces;
	Vector<Rect2> rects;

	String prepare(Node *p_root, Camera3D *p_camera, int p_resolution, bool p_selected) {
		CyclesMeshOwners owners;
		String error, warnings;
		if (!cycles_export_scene(p_root, p_camera, scene, error, warnings, &owners)) {
			return error;
		}
		EditorSelection *selection = EditorInterface::get_singleton()->get_selection();
		Vector<Size2i> sizes;
		Vector<uint32_t> indices;
		// Keep all non-receivers in the scene for shadows, reflections and GI.
		targets.resize(scene.instances.size());
		for (uint32_t i = 0; i < scene.instances.size(); ++i) {
			MeshInstance3D **owner = owners.getptr(i);
			if (!owner) {
				continue;
			}
			MeshInstance3D *node = *owner;
			if (CyclesSurfaceAssets::is_baked(node)) {
				return TTR("Restore original materials before baking this scene again.");
			}
			if (node->get_gi_mode() != GeometryInstance3D::GI_MODE_STATIC || (p_selected && !selection->is_selected(node))) {
				continue;
			}
			const gcrs::Surface &surface = scene.surfaces[scene.instances[i].surface];
			const Ref<Mesh> mesh = node->get_mesh();
			if (nodes.is_empty() || nodes[nodes.size() - 1] != node) {
				error = CyclesSurfaceAssets::validate_target(p_root, node);
				if (!error.is_empty()) {
					return error;
				}
				if (node->get_material_overlay().is_valid() || node->get_transparency() > 0) {
					return vformat(TTR("Remove the material overlay or instance transparency on %s before baking."), node->get_name());
				}
				for (int s = 0; s < mesh->get_surface_count(); ++s) {
					const auto primitive = mesh->surface_get_primitive_type(s);
					if ((primitive != Mesh::PRIMITIVE_TRIANGLES && primitive != Mesh::PRIMITIVE_TRIANGLE_STRIP) || !(mesh->surface_get_format(s) & Mesh::ARRAY_FORMAT_TEX_UV2)) {
						return vformat(TTR("%s needs triangle surfaces with unwrapped UV2. Enable Add UV2 or generate a lightmap unwrap."), node->get_name());
					}
				}
			}
			const Ref<Material> material = node->get_active_material(surface.surface);
			if (material.is_valid() && (!Object::cast_to<BaseMaterial3D>(material.ptr()) || material->get_next_pass().is_valid())) {
				return vformat(TTR("%s needs a single-pass StandardMaterial3D or ORMMaterial3D."), node->get_name());
			}
			if (scene.materials[scene.instances[i].material].alpha_cutoff >= 0) {
				return vformat(TTR("%s uses alpha blending or cutout. Bake opaque surfaces only."), node->get_name());
			}
			const gcrs::Geometry &geometry = *surface.geometry;
			Lightmapper::MeshData data;
			data.points.resize(geometry.indices.size());
			data.normal.resize(geometry.indices.size());
			data.uv2.resize(geometry.indices.size());
			for (uint32_t j = 0; j < geometry.indices.size(); ++j) {
				const auto &v = geometry.vertices[geometry.indices[j]];
				if (v.uv2[0] < 0 || v.uv2[1] < 0 || v.uv2[0] > 1 || v.uv2[1] > 1) {
					return vformat(TTR("%s has UV2 coordinates outside the 0–1 range."), node->get_name());
				}
				data.points.write[j] = Vector3(v.position[0], v.position[1], v.position[2]);
				data.normal.write[j] = Vector3(v.normal[0], v.normal[1], v.normal[2]);
				data.uv2.write[j] = Vector2(v.uv2[0], v.uv2[1]);
			}
			meshes.push_back(data);
			nodes.push_back(node);
			surfaces.push_back(surface.surface);
			indices.push_back(i);
			sizes.push_back(Size2i(p_resolution, p_resolution));
		}
		if (nodes.is_empty()) {
			return TTR("No matching static MeshInstance3D. Check GI Mode, selection and camera layers.");
		}
		if (!warnings.is_empty()) {
			WARN_PRINT("Cycles: " + warnings);
		}
		if (atlas.pack_sizes(sizes, gcrs::MAX_DIMENSION, 1) != Lightmapper::BAKE_OK) {
			return TTR("The surfaces do not fit a 4096 × 4096 atlas. Lower the resolution or select fewer meshes.");
		}
		scene.settings.width = atlas.size.x;
		scene.settings.height = atlas.size.y;
		scene.settings.denoise = 0;
		scene.settings.noise_threshold = 0;
		for (int j = 0; j < indices.size(); ++j) {
			const Rect2i &r = atlas.rects[j];
			targets[indices[j]] = { uint32_t(r.position.x), uint32_t(r.position.y), uint32_t(r.size.x), uint32_t(r.size.y) };
			rects.push_back(Rect2(Vector2(r.position) / Vector2(atlas.size), Vector2(r.size) / Vector2(atlas.size)));
		}
		return String();
	}

	String render(const String &p_server, uint32_t p_device, int p_samples, gcrs::BakeMode p_mode, Ref<Image> &r_image) {
		EditorProgress progress("cycles_surface", TTR("Cycles Surface Bake"), 1000, true);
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
		const gcrs::RenderSettings settings = scene.settings;
		if (worker.get_state() != CyclesClient::READY || !worker.begin_bake(p_device, std::move(scene)) || !worker.bake(p_samples, settings, targets, p_mode)) {
			return worker.get_status();
		}
		while (worker.get_state() == CyclesClient::RENDERING) {
			if (progress.step(TTR("Tracing UV2 surfaces"), int(worker.get_progress() * 950), false)) {
				worker.cancel();
				return TTR("Bake canceled.");
			}
			os->delay_usec(20000);
			worker.poll();
		}
		r_image = worker.get_frame();
		if (r_image.is_null()) {
			return worker.get_status();
		}
		worker.stop();
		if (progress.step(TTR("Blending seams and padding UV islands"), 960)) {
			return TTR("Bake canceled.");
		}
		atlas.finish(meshes, r_image, false, 0, 0);
		r_image->convert(Image::FORMAT_RGBH);
		while (worker.get_state() == CyclesClient::STOPPING) {
			worker.poll();
			os->delay_usec(1000);
		}
		return String();
	}
};
} // namespace

void CyclesEditorPlugin::_create_surface_window() {
	surface_window = memnew(Window);
	surface_window->set_name("SurfaceWindow");
	surface_window->set_title(TTR("Cycles - Surface Bake"));
	surface_window->hide();
	surface_window->set_transient(true);
	surface_window->set_exclusive(true);
	surface_window->set_min_size(Size2(490, 430) * EDSCALE);
	surface_window->connect("close_requested", callable_mp(surface_window, &Window::hide));
	dock->add_child(surface_window);
	auto *layout = memnew(VBoxContainer);
	surface_window->add_child(layout);
	layout->set_anchors_and_offsets_preset(Control::PRESET_FULL_RECT, Control::PRESET_MODE_MINSIZE, 14 * EDSCALE);
	auto *hint = memnew(Label(TTR("Full Diffuse stores diffuse color and emission. Full Combined also freezes reflections and highlights for the selected camera. Use non-overlapping UV2 on static meshes.")));
	hint->set_autowrap_mode(TextServer::AUTOWRAP_WORD_SMART);
	layout->add_child(hint);
	auto *grid = memnew(GridContainer);
	grid->set_columns(2);
	layout->add_child(grid);
	auto field = [&](Control *p_control, const String &p_name, const String &p_title) {
		grid->add_child(memnew(Label(p_title)));
		p_control->set_name(p_name);
		p_control->set_accessibility_name(p_title);
		p_control->set_h_size_flags(Control::SIZE_EXPAND_FILL);
		grid->add_child(p_control);
	};
	surface_mode = memnew(OptionButton);
	surface_mode->add_item(TTR("Full Diffuse"));
	surface_mode->add_item(TTR("Full Combined"));
	field(surface_mode, "SurfaceMode", TTR("Mode"));
	surface_camera = memnew(OptionButton);
	surface_camera->set_fit_to_longest_item(false);
	surface_camera->set_clip_text(true);
	field(surface_camera, "SurfaceCamera", TTR("Fixed camera"));
	surface_scope = memnew(OptionButton);
	surface_scope->add_item(TTR("All visible static meshes"));
	surface_scope->add_item(TTR("Selected static meshes"));
	field(surface_scope, "SurfaceScope", TTR("Targets"));
	surface_device = memnew(OptionButton);
	surface_device->add_item("CPU", gcrs::CPU);
#ifdef WINDOWS_ENABLED
	surface_device->add_item("CUDA", gcrs::CUDA);
	surface_device->add_item("OptiX", gcrs::OPTIX);
#else
	surface_device->add_item("Metal", gcrs::METAL);
#endif
	field(surface_device, "SurfaceDevice", TTR("Device"));
	auto number = [&](const String &p_name, const String &p_label, int p_min, int p_max, int p_default) {
		auto *spin = memnew(SpinBox);
		spin->set_min(p_min);
		spin->set_max(p_max);
		spin->set_value(p_default);
		field(spin, p_name, p_label);
		return spin;
	};
	surface_resolution = number("SurfaceResolution", TTR("Pixels per side / surface"), 16, gcrs::MAX_DIMENSION - 2, 512);
	surface_samples = number("SurfaceSamples", TTR("Samples"), 1, gcrs::MAX_SAMPLES, 64);
	surface_bounces = number("SurfaceBounces", TTR("Bounces"), 0, 128, 6);
	surface_directory = memnew(LineEdit);
	surface_directory->set_text("res://cycles_bakes");
	field(surface_directory, "SurfaceDirectory", TTR("Output folder"));
	surface_status = memnew(Label);
	surface_status->set_name("SurfaceStatus");
	surface_status->set_autowrap_mode(TextServer::AUTOWRAP_WORD_SMART);
	surface_status->set_v_size_flags(Control::SIZE_EXPAND_FILL);
	layout->add_child(surface_status);
	auto *actions = memnew(HBoxContainer);
	layout->add_child(actions);
	auto *restore = memnew(Button(TTR("Restore Originals")));
	restore->set_name("RestoreOriginals");
	restore->set_tooltip_text(TTR("Restore all Cycles surface materials in this scene. Generated assets are kept."));
	restore->connect("pressed", callable_mp(this, &CyclesEditorPlugin::_restore_surface));
	actions->add_child(restore);
	actions->add_spacer();
	auto *bake = memnew(Button(TTR("Bake and Apply")));
	bake->set_name("BakeSurface");
	bake->connect("pressed", callable_mp(this, &CyclesEditorPlugin::_bake_surface));
	actions->add_child(bake);
}

void CyclesEditorPlugin::_show_surface_window() {
	surface_camera->clear();
	Node *root = EditorInterface::get_singleton()->get_edited_scene_root();
	if (root) {
		TypedArray<Node> cameras = root->find_children("*", "Camera3D", true, false);
		if (Object::cast_to<Camera3D>(root)) {
			cameras.push_front(root);
		}
		for (int i = 0; i < cameras.size(); ++i) {
			Camera3D *camera = Object::cast_to<Camera3D>(cameras[i]);
			const NodePath path = root->get_path_to(camera);
			surface_camera->add_item(String(path));
			surface_camera->set_item_metadata(i, path);
			if (camera->is_current()) {
				surface_camera->select(i);
			}
		}
	}
	surface_status->set_text(surface_camera->get_item_count() ? TTR("Bake applies unshaded materials. Save the scene to persist them.") : TTR("Add a Camera3D to the scene before baking."));
	surface_window->popup_centered_clamped(Size2(560, 500) * EDSCALE);
}

void CyclesEditorPlugin::_bake_surface() {
	Node *root = EditorInterface::get_singleton()->get_edited_scene_root();
	if (!root || surface_camera->get_selected() < 0) {
		surface_status->set_text(TTR("Open a scene containing a Camera3D."));
		return;
	}
	const NodePath camera_path = surface_camera->get_item_metadata(surface_camera->get_selected());
	Camera3D *camera = Object::cast_to<Camera3D>(root->get_node_or_null(camera_path));
	for (SpinBox *spin : { surface_resolution, surface_samples, surface_bounces }) {
		if (spin->get_line_edit()->is_editing()) {
			spin->apply();
		}
	}
	SurfaceJob job;
	job.scene.settings.bounces = surface_bounces->get_value();
	String message = job.prepare(root, camera, surface_resolution->get_value(), surface_scope->get_selected() == 1);
	if (message.is_empty()) {
		_store_path();
		const auto mode = surface_mode->get_selected() == 1 ? gcrs::BakeMode::FullCombined : gcrs::BakeMode::FullDiffuse;
		Ref<Image> image;
		surface_window->hide();
		message = job.render(server_path->get_text(), surface_device->get_selected_id(), surface_samples->get_value(), mode, image);
		if (message.is_empty()) {
			String path;
			message = CyclesSurfaceAssets::apply(root, job.nodes, job.surfaces, job.rects, image, surface_directory->get_text().strip_edges(), surface_mode->get_text(), camera, path);
			if (message.is_empty()) {
				message = vformat(TTR("Baked %d surfaces. Save the scene to keep the materials. %s"), job.nodes.size(), path);
			}
		}
		surface_window->popup_centered_clamped(Size2(560, 500) * EDSCALE);
	}
	surface_status->set_text(message);
	surface_status->set_tooltip_text(message);
}

void CyclesEditorPlugin::_restore_surface() {
	Node *root = EditorInterface::get_singleton()->get_edited_scene_root();
	const String error = root ? CyclesSurfaceAssets::restore(root) : TTR("Open a scene before restoring materials.");
	const String message = error.is_empty() ? TTR("Original materials restored. Save the scene to keep the change.") : error;
	surface_status->set_text(message);
	surface_status->set_tooltip_text(message);
}
