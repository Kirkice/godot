#include "lightmap_atlas.h"

#include "core/io/image.h"
#include "core/math/geometry_2d.h"
#include "core/templates/hash_map.h"
#include "core/templates/local_vector.h"
#include "core/templates/sort_array.h"

Lightmapper::BakeError CyclesLightmapAtlas::pack(const Vector<Lightmapper::MeshData> &p_meshes, int p_max_size, float p_supersampling) {
	Vector<Size2i> sizes;
	for (const Lightmapper::MeshData &mesh : p_meshes) {
		if (mesh.albedo_on_uv2.is_null() || mesh.albedo_on_uv2->is_empty() || mesh.emission_on_uv2.is_null() ||
				mesh.emission_on_uv2->get_size() != mesh.albedo_on_uv2->get_size()) {
			return Lightmapper::BAKE_ERROR_LIGHTMAP_CANT_PRE_BAKE_MESHES;
		}
		sizes.push_back(mesh.albedo_on_uv2->get_size());
	}
	const auto error = pack_sizes(sizes, p_max_size, p_supersampling);
	if (error != Lightmapper::BAKE_ERROR_ATLAS_TOO_SMALL) {
		return error;
	}

	// Keep mesh indices stable across pages; all slices of a Texture2DArray
	// share the largest occupied extent, not necessarily the requested limit.
	const int limit = int(MIN(double(p_max_size) * p_supersampling, double(Image::MAX_WIDTH)));
	const Size2i border(padding, padding);
	Vector<int> pending;
	rects.resize(sizes.size());
	slices.resize(sizes.size());
	for (int i = 0; i < sizes.size(); i++) {
		sizes.write[i] += border * 2;
		pending.push_back(i);
	}
	while (!pending.is_empty()) {
		const auto offsets = Geometry2D::partial_pack_rects(sizes, Size2i(limit, limit));
		int remaining = 0;
		for (int i = 0; i < pending.size(); i++) {
			const int mesh = pending[i];
			if (offsets[i].z) {
				const Vector2i corner(offsets[i].x, offsets[i].y);
				rects.write[mesh] = Rect2i(corner + border, sizes[i] - border * 2);
				slices.write[mesh] = page_count;
				size = size.max(corner + sizes[i]);
			} else {
				pending.write[remaining] = mesh;
				sizes.write[remaining++] = sizes[i];
			}
		}
		if (remaining == pending.size()) {
			return Lightmapper::BAKE_ERROR_ATLAS_TOO_SMALL;
		}
		pending.resize(remaining);
		sizes.resize(remaining);
		page_count++;
	}
	return Lightmapper::BAKE_OK;
}

Lightmapper::BakeError CyclesLightmapAtlas::pack_sizes(const Vector<Size2i> &p_sizes, int p_max_size, float p_supersampling) {
	size = Size2i();
	rects.clear();
	slices.clear();
	page_count = 0;
	if (p_sizes.is_empty() || !Math::is_finite(p_supersampling) || p_supersampling < 1) {
		return Lightmapper::BAKE_ERROR_LIGHTMAP_CANT_PRE_BAKE_MESHES;
	}

	// LightmapGI has already scaled the material images and will downsample the
	// result. Reserve a private border for bilinear sampling plus the resize filter.
	if (p_max_size <= 0 || p_supersampling > float(Image::MAX_WIDTH)) {
		return Lightmapper::BAKE_ERROR_TEXTURE_EXCEEDS_MAX_SIZE;
	}
	const int limit = int(MIN(double(p_max_size) * p_supersampling, double(Image::MAX_WIDTH)));
	padding = p_supersampling == 1 ? 1 : int(Math::ceil(2 * p_supersampling));
	dilation_radius = int(Math::ceil(4 * p_supersampling));
	const Size2i border(padding, padding);
	Vector<Size2i> padded;
	int widest = 0;
	int64_t area = 0;
	for (const Size2i &dimensions : p_sizes) {
		const Size2i extent = dimensions + border * 2;
		if (extent.x > limit || extent.y > limit) {
			return Lightmapper::BAKE_ERROR_TEXTURE_EXCEEDS_MAX_SIZE;
		}
		widest = MAX(widest, extent.x);
		area += int64_t(extent.x) * extent.y;
		padded.push_back(extent);
	}

	// Try progressively wider bins, including the exact limit. Crop unused
	// rows and columns rather than committing the entire bin to RGBA32F.
	if (area > Image::MAX_PIXELS || area > int64_t(limit) * limit) {
		return Lightmapper::BAKE_ERROR_ATLAS_TOO_SMALL;
	}
	int64_t best = int64_t(Image::MAX_PIXELS) + 1;
	const int start_width = MAX(widest, int(Math::ceil(Math::sqrt(double(area)))));
	for (int width = start_width;; width = MIN(width * 2, limit)) {
		const Vector<Vector3i> offsets = Geometry2D::partial_pack_rects(padded, Size2i(width, limit));
		Size2i used;
		for (int i = 0; i < offsets.size(); i++) {
			if (!offsets[i].z) {
				used = Size2i();
				break;
			}
			used = used.max(Vector2i(offsets[i].x, offsets[i].y) + padded[i]);
		}
		const int64_t cost = int64_t(used.x) * used.y;
		if (cost && cost < best) {
			best = cost;
			size = used;
			rects.resize(offsets.size());
			for (int i = 0; i < offsets.size(); i++) {
				rects.write[i] = Rect2i(Vector2i(offsets[i].x, offsets[i].y) + border, padded[i] - border * 2);
			}
		}
		if (width == limit || best == area) {
			break;
		}
	}
	if (rects.is_empty()) {
		return Lightmapper::BAKE_ERROR_ATLAS_TOO_SMALL;
	}
	page_count = 1;
	slices.resize(rects.size());
	slices.fill(0);
	return Lightmapper::BAKE_OK;
}

namespace {

struct Edge {
	int a, b;
};

struct Seam {
	Edge first, second;
};

struct EdgeLess {
	const Vector3 *points;

	bool operator()(Edge p_left, Edge p_right) const {
		if (points[p_left.a] != points[p_right.a]) {
			return points[p_left.a] < points[p_right.a];
		}
		return points[p_left.b] < points[p_right.b];
	}
};

int chart_root(int *p_parents, int p_triangle) {
	while (p_parents[p_triangle] != p_triangle) {
		p_parents[p_triangle] = p_parents[p_parents[p_triangle]];
		p_triangle = p_parents[p_triangle];
	}
	return p_triangle;
}

// MeshData is a triangle soup. As in LightmapperRD, match the positions and
// normals in canonical edge order so that hard edges never become seams.
void build_charts(const Lightmapper::MeshData &p_mesh, int *r_charts, LocalVector<Seam> &r_seams) {
	LocalVector<Edge> edges;
	edges.reserve(p_mesh.points.size());
	for (int i = 0; i < p_mesh.points.size(); i += 3) {
		r_charts[i / 3] = i / 3;
		for (int j = 0; j < 3; j++) {
			int a = i + j;
			int b = i + (j + 1) % 3;
			if (p_mesh.points[a] == p_mesh.points[b]) {
				continue;
			}
			if (p_mesh.points[b] < p_mesh.points[a]) {
				SWAP(a, b);
			}
			edges.push_back({ a, b });
		}
	}
	SortArray<Edge, EdgeLess> sorter;
	sorter.compare.points = p_mesh.points.ptr();
	sorter.sort(edges.ptr(), edges.size());
	for (uint32_t i = 0; i < edges.size();) {
		const Edge a = edges[i++];
		const uint32_t next = i;
		while (i < edges.size() && !sorter.compare(a, edges[i])) {
			i++;
		}
		if (i != next + 1) {
			continue; // Boundary or ambiguous non-manifold edge.
		}
		const Edge b = edges[next];
		if (p_mesh.normal[a.a] != p_mesh.normal[b.a] || p_mesh.normal[a.b] != p_mesh.normal[b.b]) {
			continue;
		}
		if (p_mesh.uv2[a.a] == p_mesh.uv2[b.a] && p_mesh.uv2[a.b] == p_mesh.uv2[b.b]) {
			r_charts[chart_root(r_charts, a.a / 3)] = chart_root(r_charts, b.a / 3);
		} else {
			r_seams.push_back({ a, b });
		}
	}
	for (int i = 0; i < p_mesh.points.size() / 3; i++) {
		r_charts[i] = chart_root(r_charts, i);
	}
}

struct Tile {
	Color *pixels;
	int stride;
	Size2i size;
	int *labels;

	// Alpha from the integrator is authoritative; the UV pass only assigns
	// ownership to covered texel centers, never invents valid samples.
	void rasterize(const Vector<Vector2> &p_uv, const int *p_charts) {
		const Vector2 scale(size);
		for (int i = 0; i < p_uv.size(); i += 3) {
			const Vector2 a = p_uv[i] * scale;
			const Vector2 b = p_uv[i + 1] * scale;
			const Vector2 c = p_uv[i + 2] * scale;
			const real_t area = (b - a).cross(c - a);
			if (area == 0) {
				continue;
			}
			const Vector2i lo = a.min(b).min(c).floor().max(Vector2());
			const Vector2i hi = a.max(b).max(c).ceil().min(scale);
			const real_t sign = area > 0 ? 1 : -1;
			for (int y = lo.y; y < hi.y; y++) {
				for (int x = lo.x; x < hi.x; x++) {
					const Vector2 p(x + 0.5, y + 0.5);
					if (pixels[y * stride + x].a > 0.5f && sign * (b - a).cross(p - a) >= 0 && sign * (c - b).cross(p - b) >= 0 && sign * (a - c).cross(p - c) >= 0) {
						labels[y * size.x + x] = p_charts[i / 3];
					}
				}
			}
		}
	}

	// Separable bilateral filter, using Godot's range as the half-window
	// and strength as the light bandwidth. Stop at gaps, even within a chart.
	void denoise(float p_strength, int p_range) {
		const int longest = MAX(size.x, size.y);
		const int radius = MIN(p_range, longest - 1);
		LocalVector<float> spatial;
		spatial.resize(radius + 1);
		for (int i = 1; i <= radius; i++) {
			spatial[i] = Math::exp(-0.02f * i * i); // Spatial sigma = 5 texels.
		}
		const float falloff = -0.5f / (p_strength * p_strength);
		LocalVector<Color> line;
		line.resize_uninitialized(longest);
		for (int axis = 0; axis < 2; axis++) {
			const int step = axis ? stride : 1;
			const int label_step = axis ? size.x : 1;
			for (int j = 0; j < size[1 - axis]; j++) {
				Color *dst = pixels + (axis ? j : j * stride);
				const int *ids = labels + (axis ? j : j * size.x);
				for (int i = 0; i < size[axis]; i++) {
					line[i] = dst[i * step];
				}
				for (int i = 0; i < size[axis]; i++) {
					const int chart = ids[i * label_step];
					if (chart < 0) {
						continue;
					}
					Color sum = line[i];
					float weight = 1;
					for (int dir : { -1, 1 }) {
						for (int d = 1; d <= radius; d++) {
							const int k = i + d * dir;
							if (k < 0 || k >= size[axis] || ids[k * label_step] != chart) {
								break;
							}
							const Color delta = line[k] - line[i];
							const float w = spatial[d] * Math::exp(falloff * (delta.r * delta.r + delta.g * delta.g + delta.b * delta.b));
							sum += line[k] * w;
							weight += w;
						}
					}
					dst[i * step] = sum / weight;
				}
			}
		}
	}

	int nearest_sample(const Vector2 &p_position, int p_chart) const {
		const Vector2i center = p_position.floor();
		int result = -1;
		real_t best = 4;
		for (int y = MAX(0, center.y - 1); y <= MIN(size.y - 1, center.y + 1); y++) {
			for (int x = MAX(0, center.x - 1); x <= MIN(size.x - 1, center.x + 1); x++) {
				if (labels[y * size.x + x] == p_chart) {
					const real_t distance = p_position.distance_squared_to(Vector2(x + 0.5, y + 0.5));
					if (distance < best) {
						best = distance;
						result = y * stride + x;
					}
				}
			}
		}
		return result;
	}

	void blend_seams(const Vector<Vector2> &p_uv, const int *p_charts, const LocalVector<Seam> &p_seams) {
		// Accumulate before writing: several samples (or seams at a corner)
		// can address one texel, especially when the UV scales don't match.
		HashMap<int, Color> sums;
		for (const Seam &seam : p_seams) {
			const Vector2 a = p_uv[seam.first.a] * Vector2(size);
			const Vector2 b = p_uv[seam.first.b] * Vector2(size);
			const Vector2 c = p_uv[seam.second.a] * Vector2(size);
			const Vector2 d = p_uv[seam.second.b] * Vector2(size);
			const int steps = int(Math::ceil(2 * MAX(a.distance_to(b), c.distance_to(d))));
			for (int k = 0; k < steps; k++) {
				const real_t t = (k + 0.5) / steps;
				const int left = nearest_sample(a.lerp(b, t), p_charts[seam.first.a / 3]);
				const int right = nearest_sample(c.lerp(d, t), p_charts[seam.second.a / 3]);
				if (left < 0 || right < 0 || left == right) {
					continue;
				}
				const Color mean = (pixels[left] + pixels[right]) * 0.5f;
				for (int index : { left, right }) {
					Color *sum = sums.getptr(index);
					if (sum) {
						*sum += mean;
					} else {
						sums.insert(index, mean);
					}
				}
			}
		}
		for (const KeyValue<int, Color> &entry : sums) {
			pixels[entry.key] = entry.value / entry.value.a;
		}
	}

	// Reuse the chart buffer for the nearest covered x in each row. The
	// vertical pass only reads these original sources, never newly filled pixels.
	void dilate(int p_radius) {
		for (int y = 0; y < size.y; y++) {
			int *row = labels + y * size.x;
			int left = -1;
			for (int x = 0; x < size.x; x++) {
				if (pixels[y * stride + x].a > 0.5f) {
					left = x;
				}
				row[x] = left;
			}
			int right = -1;
			for (int x = size.x - 1; x >= 0; x--) {
				if (row[x] == x) {
					right = x;
				} else if (right >= 0 && (row[x] < 0 || right - x < x - row[x])) {
					row[x] = right;
				}
			}
		}
		for (int y = 0; y < size.y; y++) {
			for (int x = 0; x < size.x; x++) {
				if (labels[y * size.x + x] == x) {
					continue;
				}
				int best = p_radius * p_radius + 1;
				for (int j = MAX(0, y - p_radius); j <= MIN(size.y - 1, y + p_radius); j++) {
					const int i = labels[j * size.x + x];
					if (i < 0 || Math::abs(i - x) > p_radius) {
						continue;
					}
					const int dist = (i - x) * (i - x) + (j - y) * (j - y);
					if (dist < best) {
						best = dist;
						pixels[y * stride + x] = pixels[j * stride + i];
					}
				}
			}
		}
	}
};

} // namespace

void CyclesLightmapAtlas::finish(const Vector<Lightmapper::MeshData> &p_meshes, const Ref<Image> &p_atlas, bool p_denoise, float p_strength, int p_range, int p_page) {
	ERR_FAIL_COND(p_atlas.is_null() || p_atlas->get_format() != Image::FORMAT_RGBAF || p_atlas->get_size() != size || rects.size() != p_meshes.size());
	Color *pixels = reinterpret_cast<Color *>(p_atlas->ptrw());
	LocalVector<int> labels;
	LocalVector<int> charts;
	const Size2i border(padding, padding);
	const bool filter = p_denoise && p_strength > 0 && p_range > 0;
	for (int i = 0; i < rects.size(); i++) {
		if (slices[i] != p_page) {
			continue;
		}
		const Lightmapper::MeshData &mesh = p_meshes[i];
		const Rect2i &rect = rects[i];
		const Size2i padded = rect.size + border * 2;
		labels.resize(padded.x * padded.y);
		charts.resize(mesh.points.size() / 3);
		LocalVector<Seam> seams;
		build_charts(mesh, charts.ptr(), seams);
		Color *origin = pixels + rect.position.y * size.x + rect.position.x;
		if (filter || !seams.is_empty()) {
			Tile tile{ origin, size.x, rect.size, labels.ptr() };
			memset(tile.labels, 0xff, rect.get_area() * sizeof(int));
			tile.rasterize(mesh.uv2, charts.ptr());
			if (filter) {
				tile.denoise(p_strength, p_range);
			}
			tile.blend_seams(mesh.uv2, charts.ptr(), seams);
		}
		Tile expanded{ origin - padding * size.x - padding, size.x, padded, labels.ptr() };
		expanded.dilate(dilation_radius);
	}
}
