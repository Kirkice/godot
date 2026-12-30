#pragma once

class Camera3D;
class Node;
class CyclesViewportLayer;

class CyclesSceneWatch {
	struct State;
	State *state = nullptr;

public:
	CyclesSceneWatch() = default;
	CyclesSceneWatch(const CyclesSceneWatch &) = delete;
	CyclesSceneWatch &operator=(const CyclesSceneWatch &) = delete;
	~CyclesSceneWatch();

	bool changed(Node *p_root, Camera3D *p_camera, CyclesViewportLayer &p_layer);
	void clear();
};
