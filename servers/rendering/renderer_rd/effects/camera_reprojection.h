/**************************************************************************/
/*  camera_reprojection.h                                                 */
/**************************************************************************/
/*                         This file is part of:                          */
/*                             GODOT ENGINE                               */
/*                        https://godotengine.org                         */
/**************************************************************************/
/* Copyright (c) 2014-present Godot Engine contributors (see AUTHORS.md). */
/* Copyright (c) 2007-2014 Juan Linietsky, Ariel Manzur.                  */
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

#pragma once

#include "core/math/projection.h"
#include "core/math/transform_3d.h"

namespace RendererRD {

// Transform from the current view space to the previous one, for `prev_proj * (...) * cur_proj.inverse()`.
// The origins are subtracted first: chaining the world transforms into the projection loses precision far
// from the origin and gives static pixels a non-zero motion vector.
_FORCE_INLINE_ Transform3D camera_view_delta(const Transform3D &p_previous, const Transform3D &p_current) {
	const Basis previous_inverse = p_previous.basis.inverse();
	return Transform3D(previous_inverse * p_current.basis, previous_inverse.xform(p_current.origin - p_previous.origin));
}

// The view transform of p_camera for camera-relative positions: a world position minus p_relative_to's origin (the
// "translated world" of camera-relative rendering, Unreal's TranslatedWorldSpace). It is camera_view_delta(p_camera,
// p_relative_to) * p_relative_to's own camera-relative view, with the origins subtracted first in the same way, and
// written so that camera_relative_view(previous, current) is bit for bit camera_relative_view(current, current) (the
// current view's rotation alone) when the camera did not move: a shader that projects one camera-relative position
// through both gets an exactly zero motion for a still pixel.
_FORCE_INLINE_ Transform3D camera_relative_view(const Transform3D &p_camera, const Transform3D &p_relative_to) {
	const Basis inverse = p_camera.basis.inverse();
	return Transform3D(inverse, inverse.xform(p_relative_to.origin - p_camera.origin));
}

// The (x, y, w) of a view space direction in clip space, Y down as the UVs, as sky.glsl draws the sky: an orthographic
// projection is taken there as a perspective one of the same scale, and p_sky_custom_fov (Environment.sky_custom_fov, 0 when
// unused) replaces the camera's.
_FORCE_INLINE_ Basis camera_background_clip_from_view(const Projection &p_projection, float p_sky_custom_fov) {
	Projection projection = p_projection;
	if (p_sky_custom_fov > 0.0f) {
		projection.set_perspective(p_sky_custom_fov, p_projection.get_aspect(), p_projection.get_z_near(), p_projection.get_z_far());
	}
	Basis clip_from_view;
	clip_from_view.rows[0] = Vector3(projection.columns[0][0], projection.columns[1][0], projection.columns[2][0]);
	clip_from_view.rows[1] = -Vector3(projection.columns[0][1], projection.columns[1][1], projection.columns[2][1]);
	clip_from_view.rows[2] = projection.is_orthogonal() ? Vector3(0, 0, -1) : Vector3(projection.columns[0][3], projection.columns[1][3], projection.columns[2][3]);
	return clip_from_view;
}

// From the current NDC (x, y, 1) of the background to its previous (x, y, w), for derive_background_motion_vector()
// (motion_vector_inc.glsl) and the path tracer's rays that miss. The background is at infinity: only the camera's rotation
// moves it, where a point at the far plane's distance also followed its translation. The identity, so exactly no motion, when
// the camera did not turn.
_FORCE_INLINE_ Basis camera_background_reprojection(const Projection &p_previous_projection, const Transform3D &p_previous_transform, const Projection &p_current_projection, const Transform3D &p_current_transform, float p_sky_custom_fov) {
	if (p_previous_projection == p_current_projection && p_previous_transform.basis == p_current_transform.basis) {
		return Basis();
	}
	return camera_background_clip_from_view(p_previous_projection, p_sky_custom_fov) * camera_view_delta(p_previous_transform, p_current_transform).basis * camera_background_clip_from_view(p_current_projection, p_sky_custom_fov).inverse();
}

} // namespace RendererRD
