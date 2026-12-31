#pragma once

#include "core/io/image.h"
#include "core/templates/vector.h"
#include "protocol/scene.h"

class Camera3D;
class Node;

class CyclesClient {
public:
	enum State { OFFLINE, STARTING, READY, RENDERING, PAUSING, PAUSED, RESUMING, CANCELING, STOPPING, FAILED };
	enum class Mode { STILL, VIEWPORT, CAMERA_ONLY };
	struct Device {
		uint32_t id;
		String name;
	};

	CyclesClient();
	~CyclesClient();
	CyclesClient(const CyclesClient &) = delete;
	CyclesClient &operator=(const CyclesClient &) = delete;
	void start(const String &p_executable);
	void stop();
	void poll();
	void render(uint32_t p_device, uint32_t p_samples);
	bool render_face(uint32_t p_device, uint32_t p_samples, gcrs::SceneData &p_scene, bool p_first);
	void render_scene(uint32_t p_device, uint32_t p_samples, Node *p_root, Camera3D *p_camera, const gcrs::RenderSettings &p_settings, Mode p_mode = Mode::STILL);
	// A dedicated connection owns one immutable bake scene until stop().
	bool begin_bake(uint32_t p_device, gcrs::SceneData &&p_scene);
	bool bake(uint32_t p_samples, const gcrs::RenderSettings &p_settings, const std::vector<gcrs::BakeTarget> &p_targets, gcrs::BakeMode p_mode, const std::vector<gcrs::Vec3> &p_probes = {});
	Ref<Image> take_preview();
	uint32_t get_preview_samples() const;
	bool preview_failed() const;
	const gcrs::RenderSettings &get_frame_settings() const;
	void pause();
	void resume();
	void cancel();
	State get_state() const;
	const Vector<Device> &get_devices() const;
	static const char *get_device_backend(uint32_t p_device);
	float get_progress() const; // 0..1
	String get_status() const;
	Ref<Image> get_frame() const; // Linear RGBAF, retained until next successful render.

private:
	struct Impl;
	Impl *impl;
};
