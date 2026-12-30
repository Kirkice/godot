#pragma once

#include "core/math/rect2i.h"
#include "scene/3d/lightmapper.h"

class CyclesLightmapAtlas {
	int padding = 0;
	int dilation_radius = 0;

public:
	Size2i size;
	Vector<Rect2i> rects;
	Vector<int> slices;
	int page_count = 0;

	Lightmapper::BakeError pack(const Vector<Lightmapper::MeshData> &p_meshes, int p_max_size, float p_supersampling);
	Lightmapper::BakeError pack_sizes(const Vector<Size2i> &p_sizes, int p_max_size, float p_supersampling);
	void finish(const Vector<Lightmapper::MeshData> &p_meshes, const Ref<Image> &p_atlas, bool p_denoise, float p_strength, int p_range, int p_page = 0);
};
