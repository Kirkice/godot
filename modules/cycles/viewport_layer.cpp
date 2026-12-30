#include "viewport_layer.h"

#include "core/object/callable_mp.h"
#include "editor/editor_interface.h"
#include "editor/scene/3d/node_3d_editor_viewport.h"
#include "scene/3d/mesh_instance_3d.h"
#include "scene/3d/multimesh_instance_3d.h"
#include "scene/3d/skeleton_3d.h"
#include "scene/resources/3d/world_3d.h"
#include "scene/resources/multimesh.h"
#include "scene/3d/camera_3d.h"
#include "scene/gui/subviewport_container.h"
#include "scene/gui/texture_rect.h"
#include "scene/main/viewport.h"
#include "scene/resources/image_texture.h"
#include "scene/resources/material.h"
#include "servers/rendering/rendering_server.h"

namespace {

// Combined is top-down, linear and premultiplied. Match the offline preview's
// straight alpha, Narkowicz filmic fit and sRGB transfer without CPU conversion.
constexpr const char *DISPLAY_SHADER = R"(
shader_type canvas_item;
render_mode unshaded;

uniform float gain;
uniform bool filmic;

void fragment() {
	vec4 pixel = texture(TEXTURE, UV);
	vec3 x = pixel.rgb * gain;
	if (pixel.a > 0.0 && pixel.a < 1.0) {
		x /= pixel.a;
	}
	x = clamp(x, 0.0, 8.0);
	if (filmic) {
		x = x * (2.51 * x + 0.03) / (x * (2.43 * x + 0.59) + 0.14);
	}
	x = min(x, vec3(1.0));
	vec3 srgb = mix(12.92 * x, 1.055 * pow(x, vec3(1.0 / 2.4)) - 0.055, step(vec3(0.0031308), x));
	COLOR = vec4(srgb, clamp(pixel.a, 0.0, 1.0));
}
)";

class CyclesPreviewRect : public TextureRect {
	ObjectID viewport_id;
	ObjectID camera_id;
	ObjectID frame_id;
	bool was_transparent;
	uint32_t last_mask;
	Ref<ShaderMaterial> display;

	void apply_mask(Camera3D *p_camera) {
		// Layers 1-20 belong to the scene. Leave Camera3D unchanged for picking
		// and export, and preserve the editor's own per-viewport layer choices.
		constexpr uint32_t scene_layers = (1u << 20) - 1;
		last_mask = p_camera->get_cull_mask();
		RS::get_singleton()->camera_set_cull_mask(p_camera->get_camera(), last_mask & ~scene_layers);
	}

	void before_draw() {
		// Grid and gizmo menu toggles rewrite the entire RS mask, even after
		// Cycles has converged and there are no more incoming frames.
		Camera3D *camera = ObjectDB::get_instance<Camera3D>(camera_id);
		if (camera && camera->get_cull_mask() != last_mask) {
			apply_mask(camera);
		}
	}

public:
	CyclesPreviewRect(SubViewport *p_viewport, Camera3D *p_camera) :
			viewport_id(p_viewport->get_instance_id()), camera_id(p_camera->get_instance_id()), was_transparent(p_viewport->has_transparent_background()) {
		set_name("CyclesViewportPreview");
		set_mouse_filter(MOUSE_FILTER_IGNORE);
		set_expand_mode(EXPAND_IGNORE_SIZE);
		set_texture_filter(TEXTURE_FILTER_LINEAR);
		Ref<Shader> shader;
		shader.instantiate();
		shader->set_code(DISPLAY_SHADER);
		display.instantiate();
		display->set_shader(shader);
		set_material(display);

		p_viewport->set_transparent_background(true);
		apply_mask(p_camera);
		RS::get_singleton()->connect(SNAME("frame_pre_draw"), callable_mp(this, &CyclesPreviewRect::before_draw));
	}

	bool matches(SubViewport *p_viewport, Camera3D *p_camera) const {
		return viewport_id == p_viewport->get_instance_id() && camera_id == p_camera->get_instance_id();
	}

	void update_frame(const Ref<Image> &p_frame, float p_exposure, bool p_filmic) {
		if (frame_id != p_frame->get_instance_id()) {
			Ref<ImageTexture> texture = get_texture();
			if (texture.is_valid() && texture->get_size() == Size2(p_frame->get_size())) {
				texture->update(p_frame);
			} else {
				set_texture(ImageTexture::create_from_image(p_frame));
			}
			frame_id = p_frame->get_instance_id();
		}
		display->set_shader_parameter(SNAME("gain"), Math::pow(2.0f, p_exposure));
		display->set_shader_parameter(SNAME("filmic"), p_filmic);
	}

	~CyclesPreviewRect() override {
		if (Camera3D *camera = ObjectDB::get_instance<Camera3D>(camera_id)) {
			RS::get_singleton()->camera_set_cull_mask(camera->get_camera(), camera->get_cull_mask());
		}
		if (SubViewport *viewport = ObjectDB::get_instance<SubViewport>(viewport_id)) {
			viewport->set_transparent_background(was_transparent);
		}
	}
};

} // namespace

bool CyclesViewportLayer::show_frame(SubViewport *p_viewport, Camera3D *p_camera, const Ref<Image> &p_frame, float p_exposure, bool p_filmic) {
	// A scene camera being previewed is not a child of the editor viewport.
	if (!p_viewport || !p_camera || p_viewport != EditorInterface::get_singleton()->get_editor_viewport_3d(0) ||
			p_camera->get_parent() != p_viewport || p_viewport->get_camera_3d() != p_camera ||
			p_frame.is_null() || p_frame->is_empty() || p_frame->get_format() != Image::FORMAT_RGBAH) {
		clear();
		return false;
	}

	CyclesPreviewRect *preview = preview_id.is_valid() ? static_cast<CyclesPreviewRect *>(ObjectDB::get_instance(preview_id)) : nullptr;
	if (!preview || !preview->matches(p_viewport, p_camera)) {
		clear();
		SubViewportContainer *container = Object::cast_to<SubViewportContainer>(p_viewport->get_parent());
		if (!container || !container->get_parent()) {
			return false;
		}
		// Keep both the transparent 3D editor layers and the input surface above us.
		Node *parent = container->get_parent();
		preview = memnew(CyclesPreviewRect(p_viewport, p_camera));
		preview_id = preview->get_instance_id();
		parent->add_child(preview);
		parent->move_child(preview, container->get_index());
		preview->set_anchors_and_offsets_preset(Control::PRESET_FULL_RECT);
	}
	preview->update_frame(p_frame, p_exposure, p_filmic);
	return true;
}

// Draw depth before the grid and translucent helper lines. Reuse Godot's vertex
// buffers and skinning, never modify the source instances or their materials.
// Alpha-cut and blended geometry cannot be reproduced by a solid depth pass.
static bool is_opaque(const Ref<Material> &p_material) {
	if (p_material.is_null()) {
		return true;
	}
	const BaseMaterial3D *material = Object::cast_to<BaseMaterial3D>(p_material.ptr());
	return material && material->get_transparency() == BaseMaterial3D::TRANSPARENCY_DISABLED && !material->get_feature(BaseMaterial3D::FEATURE_REFRACTION);
}

void CyclesViewportLayer::sync_depth(const LocalVector<GeometryInstance3D *> &p_geometry) {
	RenderingServer *rs = RenderingServer::get_singleton();
	uint32_t used = 0;
	for (GeometryInstance3D *geometry : p_geometry) {
		MeshInstance3D *single = Object::cast_to<MeshInstance3D>(geometry);
		MultiMeshInstance3D *multi = Object::cast_to<MultiMeshInstance3D>(geometry);
		if (!geometry->get_base().is_valid() || geometry->get_transparency() > 0) {
			continue;
		}
		Ref<Mesh> mesh;
		if (single) {
			mesh = single->get_mesh();
		} else if (multi && multi->get_multimesh().is_valid()) {
			mesh = multi->get_multimesh()->get_mesh();
		}
		if (mesh.is_null()) {
			continue;
		}
		bool opaque = true;
		for (int i = 0; i < mesh->get_surface_count() && opaque; ++i) {
			Ref<Material> material = single ? single->get_active_material(i) : multi->get_material_override();
			opaque = is_opaque(material.is_valid() ? material : mesh->surface_get_material(i));
		}
		if (!opaque) {
			continue;
		}
		if (depth_material.is_null()) {
			Ref<Shader> shader;
			shader.instantiate();
			shader->set_code(R"(
shader_type spatial;
render_mode unshaded, fog_disabled, depth_draw_always, cull_disabled, shadows_disabled;
void fragment() {
	ALPHA = 0.0;
}
)");
			depth_material.instantiate();
			depth_material->set_shader(shader);
			depth_material->set_render_priority(Material::RENDER_PRIORITY_MIN);
		}
		if (used == depth_instances.size()) {
			RID instance = rs->instance_create();
			rs->instance_set_layer_mask(instance, 1u << Node3DEditorViewport::GIZMO_BASE_LAYER);
			rs->instance_geometry_set_cast_shadows_setting(instance, RSE::SHADOW_CASTING_SETTING_OFF);
			rs->instance_geometry_set_material_override(instance, depth_material->get_rid());
			depth_instances.push_back({ instance, RID(), RID() });
		}
		DepthInstance &proxy = depth_instances[used++];
		const RID instance = proxy.instance;
		if (proxy.base != geometry->get_base()) {
			proxy.base = geometry->get_base();
			rs->instance_set_base(instance, proxy.base);
		}
		const RID scenario = geometry->get_world_3d()->get_scenario();
		if (proxy.scenario != scenario) {
			proxy.scenario = scenario;
			rs->instance_set_scenario(instance, scenario);
		}
		rs->instance_set_transform(instance, geometry->get_global_transform());
		const Ref<SkinReference> skin = single ? single->get_skin_reference() : Ref<SkinReference>();
		rs->instance_attach_skeleton(instance, skin.is_valid() ? skin->get_skeleton() : RID());
		if (single) {
			for (int i = 0; i < single->get_blend_shape_count(); ++i) {
				rs->instance_set_blend_shape_weight(instance, i, single->get_blend_shape_value(i));
			}
		}
	}
	while (depth_instances.size() > used) {
		rs->free_rid(depth_instances[depth_instances.size() - 1].instance);
		depth_instances.resize(depth_instances.size() - 1);
	}
}

void CyclesViewportLayer::clear() {
	if (preview_id.is_null()) {
		return;
	}
	if (Object *preview = ObjectDB::get_instance(preview_id)) {
		memdelete(preview);
	}
	preview_id = ObjectID();
}

CyclesViewportLayer::~CyclesViewportLayer() {
	sync_depth({});
	clear();
}
