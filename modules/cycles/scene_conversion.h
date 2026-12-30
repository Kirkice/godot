#pragma once

#include "core/math/transform_3d.h"
#include "protocol/scene.h"

namespace cycles_conversion {
inline gcrs::Matrix to_matrix(const Transform3D &p_transform) {
	gcrs::Matrix matrix;
	for (int i = 0; i < 3; i++) {
		for (int j = 0; j < 3; j++) {
			matrix[4 * i + j] = p_transform.basis[i][j];
		}
		matrix[4 * i + 3] = p_transform.origin[i];
	}
	return matrix;
}

inline gcrs::Vec3 to_vec(const Vector3 &p_v) {
	return { float(p_v.x), float(p_v.y), float(p_v.z) };
}

inline gcrs::Vec2 to_vec(const Vector2 &p_v) {
	return { float(p_v.x), float(p_v.y) };
}
} // namespace cycles_conversion
