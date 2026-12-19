// Shared utilities for hit shaders (closest_hit, any_hit)
// Requires: GL_EXT_buffer_reference, GL_ARB_gpu_shader_int64, oct_inc.glsl, raytracing_inc.glsl
// (or raytracing_geometry_consts_inc.glsl). RT_NO_HIT_BUILTINS leaves out what reads the hit shaders' built-ins, for
// the other stages.

#include "raytracing_data_inc.glsl"

/// Whether a ray may be traced: DXR, "Ray extents": "No part of ray origin, direction, T range can be NaN"; Vulkan,
/// VUID-RuntimeSpirv-OpTraceRayKHR-06355 / OpRayQueryInitializeKHR-06348 (origin and direction finite) and -06358 / -06351
/// (no NaN in origin, direction, tmin, tmax). A NaN or Inf from a degenerate sample would otherwise reach the traversal,
/// undefined behavior. Tested on the exponent bits: the D3D12 shaders are fast-math, where a compiler may fold isnan() /
/// isinf() of a computed value. Each caller decides what an untraceable ray means: a shadow ray is blocked, a path ends.
/// Here because every shader that traces includes this file (the path tracer, the raster transparent pass' RT shadows, the
/// volumetric fog's ray queries).
bool rt_ray_is_finite(vec3 p_origin, vec3 p_direction, float p_tmax) {
	const uvec4 exponents_a = floatBitsToUint(vec4(p_origin, p_tmax)) & uvec4(0x7F800000u);
	const uvec3 exponents_b = floatBitsToUint(p_direction) & uvec3(0x7F800000u);
	return all(notEqual(exponents_a, uvec4(0x7F800000u))) && all(notEqual(exponents_b, uvec3(0x7F800000u)));
}

/// Whether no component is NaN or infinite, tested on the exponent bits as rt_ray_is_finite(). On a value a material
/// computed, the common practice under fast-math, not a guarantee (PT-DISPLACE-NAN-BITS-FIXES.md): a test of a value
/// loaded from memory is the reliable one.
bool rt_vec3_is_finite(vec3 p_value) {
	return all(notEqual(floatBitsToUint(p_value) & uvec3(0x7F800000u), uvec3(0x7F800000u)));
}

// ============================================================================
// ALPHA HASH
// ============================================================================
// Raster's alpha hash (TRANSPARENCY_ALPHA_HASH, ALPHA_HASH_SCALE; Wyman and McGuire 2017, "Hashed Alpha Testing") discards a
// fragment whose alpha is under a hashed threshold, uniform over [0, 1]: a surface covered in proportion to its alpha, the
// rest left to the temporal accumulation. A ray keeps such a hit with probability alpha, a threshold drawn for each ray and
// triangle, which the path tracer's own accumulation and denoisers average as raster's TAA does: a stochastic alpha test,
// alpha read as coverage as path tracers read it (Cycles: the Principled BSDF's Alpha, a mix with a transparent BSDF). The
// scale of the hash's cells in object space (ALPHA_HASH_SCALE) has no counterpart: there is no pixel footprint to quantize to.

// PCG's hash of one integer, nested for several (Jarzynski and Olano 2020, "Hash Functions for GPU Rendering", JCGT 9(3):
// pcg, and "nested" hashing, hash(x + hash(y))).
uint rt_alpha_hash_pcg(uint p_value) {
	const uint state = p_value * 747796405u + 2891336453u;
	const uint word = ((state >> ((state >> 28u) + 4u)) ^ state) * 277803737u;
	return (word >> 22u) ^ word;
}

/// A ray's seed for rt_alpha_hash_kept(): its origin and direction (another for each pixel, path vertex and light sample)
/// and the frame (another each frame, for the accumulation).
uint rt_alpha_hash_seed(vec3 p_origin, vec3 p_direction, uint p_frame) {
	const uvec3 origin = floatBitsToUint(p_origin);
	const uvec3 direction = floatBitsToUint(p_direction);
	uint hash = rt_alpha_hash_pcg(p_frame);
	hash = rt_alpha_hash_pcg(origin.x + hash);
	hash = rt_alpha_hash_pcg(origin.y + hash);
	hash = rt_alpha_hash_pcg(origin.z + hash);
	hash = rt_alpha_hash_pcg(direction.x + hash);
	hash = rt_alpha_hash_pcg(direction.y + hash);
	return rt_alpha_hash_pcg(direction.z + hash);
}

/// Whether a hit of alpha p_alpha on triangle p_primitive of geometry p_geometry stays under alpha hash: with probability
/// p_alpha, the threshold uniform in [0, 1) from the ray's seed p_seed (rt_alpha_hash_seed()) and the triangle, the same
/// whenever the traversal tests that triangle again for the ray. Alpha 1 always stays, alpha 0 never: the micromap bake
/// knows those states (raytracing_omm_bake.glsl), the ones in between are unknown.
bool rt_alpha_hash_kept(float p_alpha, uint p_seed, uint p_geometry, uint p_primitive) {
	const uint hash = rt_alpha_hash_pcg(p_seed + rt_alpha_hash_pcg(p_geometry + rt_alpha_hash_pcg(p_primitive)));
	return p_alpha > float(hash >> 8u) * (1.0 / 16777216.0);
}

// ============================================================================
// VERTEX ATTRIBUTES
// ============================================================================
struct VertexAttributes {
	vec2 uv;
	vec3 normal;
	vec3 tangent;
	float bitangent_sign;
	vec4 color;
	bool has_uv;
	bool has_normal;
	bool has_tangent;
	bool has_color;
};

struct TBNResult {
	vec3 normal;
	vec3 tangent;
	vec3 binormal;
	float bitangent_sign;
};

// ============================================================================
// TRIANGLE INDEX FETCHING
// ============================================================================

/// Core implementation taking an explicit primitive ID (works in any shader stage).
void get_triangle_indices_ex(in GeometryData geom, uint primitive_id, out uint i0, out uint i1, out uint i2) {
	if (geom.index_format == 2u) {
		i0 = primitive_id * 3u;
		i1 = primitive_id * 3u + 1u;
		i2 = primitive_id * 3u + 2u;
	} else if (geom.index_address != 0ul) {
		Uint32Buffer idx = Uint32Buffer(geom.index_address);
		if (geom.index_format == 0u) {
			uint byte_off = primitive_id * 6u;
			uint word0 = idx.v[byte_off >> 2];
			uint word1 = idx.v[(byte_off >> 2) + 1u];
			if ((byte_off & 3u) == 0u) {
				i0 = word0 & 0xFFFFu;
				i1 = word0 >> 16;
				i2 = word1 & 0xFFFFu;
			} else {
				i0 = word0 >> 16;
				i1 = word1 & 0xFFFFu;
				i2 = word1 >> 16;
			}
		} else {
			i0 = idx.v[primitive_id * 3u];
			i1 = idx.v[primitive_id * 3u + 1u];
			i2 = idx.v[primitive_id * 3u + 2u];
		}
	} else {
		i0 = i1 = i2 = 0u;
	}
}

#ifndef RT_NO_HIT_BUILTINS
/// Convenience wrapper using gl_PrimitiveID (hit shaders only).
void get_triangle_indices(in GeometryData geom, out uint i0, out uint i1, out uint i2) {
	get_triangle_indices_ex(geom, gl_PrimitiveID, i0, i1, i2);
}

/// FRONT_FACING of a triangle hit, as raster's gl_FrontFacing (render_raytracing.h rt_triangle_facing()).
bool rt_triangle_front_facing(in GeometryData geom) {
	return (gl_HitKindEXT == gl_HitKindFrontFacingTriangleEXT) != ((geom.flags & FLAG_FACING_INVERTED) != 0u);
}
#endif

/// A triangle's normal on the side raster shades: turned on back faces only where the material does (DO_SIDE_CHECK).
vec3 rt_side_checked_normal(in GeometryData geom, vec3 p_normal, bool p_front_facing) {
	return (!p_front_facing && (geom.flags & FLAG_SIDE_CHECK) != 0u) ? -p_normal : p_normal;
}

/// Displaced geometry: a vertex's position before vertex() moved it (mesh space).
vec3 fetch_rest_vertex(in GeometryData geom, uint index) {
	FloatBuffer rest = FloatBuffer(uint64_t(geom.rest_vertex_address_lo) | (uint64_t(geom.rest_vertex_address_hi) << 32));
	return vec3(rest.v[index * 3u], rest.v[index * 3u + 1u], rest.v[index * 3u + 2u]);
}

/// A vertex position as the BLAS has it: normalized to the surface AABB for a compressed mesh, whose instance
/// transform also scales by that AABB.
vec3 fetch_blas_position(in GeometryData geom, uint index) {
	if ((geom.flags & FLAG_COMPRESSED) != 0u) {
		Uint32Buffer vb = Uint32Buffer(geom.vertex_address);
		uint w0 = vb.v[index * 2u];
		uint w1 = vb.v[index * 2u + 1u];
		return vec3(float(w0 & 0xFFFFu), float(w0 >> 16), float(w1 & 0xFFFFu)) / 65535.0;
	}
	FloatBuffer vb = FloatBuffer(geom.vertex_address);
	uint stride = geom.position_stride >> 2;
	return vec3(vb.v[index * stride], vb.v[index * stride + 1u], stride > 2u ? vb.v[index * stride + 2u] : 0.0);
}

/// A deformed geometry's point at barycentrics p_bary of the triangle (p_i0, p_i1, p_i2), in the float positions at
/// p_address (p_stride_floats apart): its current vertices (vertex_address) or its previous ones (prev_vertex_address).
vec3 interpolate_deformed_position(uint64_t p_address, uint p_stride_floats, uint p_i0, uint p_i1, uint p_i2, vec3 p_bary) {
	FloatBuffer vb = FloatBuffer(p_address);
	const vec3 p0 = vec3(vb.v[p_i0 * p_stride_floats + 0u], vb.v[p_i0 * p_stride_floats + 1u], vb.v[p_i0 * p_stride_floats + 2u]);
	const vec3 p1 = vec3(vb.v[p_i1 * p_stride_floats + 0u], vb.v[p_i1 * p_stride_floats + 1u], vb.v[p_i1 * p_stride_floats + 2u]);
	const vec3 p2 = vec3(vb.v[p_i2 * p_stride_floats + 0u], vb.v[p_i2 * p_stride_floats + 1u], vb.v[p_i2 * p_stride_floats + 2u]);
	return p_bary.x * p0 + p_bary.y * p1 + p_bary.z * p2;
}

/// Whether the float positions at p_address (as interpolate_deformed_position()) hold the triangle's three points: one that
/// the material's vertex() removed is NaN (raytracing_displace.glsl, rt_capture_inc.glsl). Tested on the bits as stored.
bool deformed_triangle_has_positions(uint64_t p_address, uint p_stride_floats, uint p_i0, uint p_i1, uint p_i2) {
	Uint32Buffer vb = Uint32Buffer(p_address);
	const uvec3 x_bits = uvec3(vb.v[p_i0 * p_stride_floats], vb.v[p_i1 * p_stride_floats], vb.v[p_i2 * p_stride_floats]);
	return !any(greaterThan(x_bits & 0x7fffffffu, uvec3(0x7f800000u)));
}

/// A vertex position in mesh space, as vertex() receives it.
vec3 fetch_mesh_position(in GeometryData geom, uint index) {
	vec3 p = fetch_blas_position(geom, index);
	if ((geom.flags & FLAG_COMPRESSED) != 0u) {
		p = p * vec3(geom.aabb_size_x, geom.aabb_size_y, geom.aabb_size_z) + vec3(geom.aabb_pos_x, geom.aabb_pos_y, geom.aabb_pos_z);
	}
	return p;
}

#ifndef RT_NO_HIT_BUILTINS
/// The scale the BLAS holds a mesh's positions at, which its instance's transform undoes: a compressed mesh's AABB size
/// (RTSurfaceData::aabb_transform), 1 otherwise.
vec3 hit_position_scale(in GeometryData geom) {
	return (geom.flags & FLAG_COMPRESSED) != 0u ? vec3(geom.aabb_size_x, geom.aabb_size_y, geom.aabb_size_z) : vec3(1.0);
}

/// A mesh normal in world space, by the inverse transpose of the model's matrix as raster's model_normal_matrix
/// (scene_forward_clustered.glsl): a non-uniform scale tilts it. The model's matrix is the instance's without the
/// compression's AABB scale (hit_position_scale()): (A S^-1)^-T = A^-T S. Not normalized.
vec3 hit_normal_to_world(in GeometryData geom, vec3 p_normal) {
	return transpose(mat3(gl_WorldToObjectEXT)) * (p_normal * hit_position_scale(geom));
}

/// A mesh tangent or binormal in world space, by the model's matrix as raster transforms TANGENT and BINORMAL. Not
/// normalized.
vec3 hit_tangent_to_world(in GeometryData geom, vec3 p_tangent) {
	return mat3(gl_ObjectToWorldEXT) * (p_tangent / hit_position_scale(geom));
}

/// The barycentrics, in r_bary, of the point where the ray p_origin + t * p_direction meets the plane of the triangle
/// p0, p0 + e1, p0 + e2 (n = cross(e1, e2)); false where the ray runs along the plane. Any point of the plane counts, off
/// the triangle too (barycentrics below 0): a neighboring pixel's ray often misses a small triangle. Solved with cross
/// products over |n|^2, which is the Gram determinant d00 d11 - d01^2 without its cancellation on thin triangles.
bool ray_plane_barycentrics(vec3 p_origin, vec3 p_direction, vec3 p0, vec3 e1, vec3 e2, vec3 n, out vec3 r_bary) {
	r_bary = vec3(0.0);
	const float nn = dot(n, n);
	const float denom = dot(p_direction, n);
	// Grazing beyond about 1e-6 radian (relative to |n|, twice the triangle's area): the point is too far to mean anything.
	if (!(nn > 0.0) || !(abs(denom) > 1e-6 * sqrt(nn) * length(p_direction))) {
		return false;
	}
	const vec3 d = p_origin + p_direction * (dot(p0 - p_origin, n) / denom) - p0;
	const float v = dot(cross(d, e2), n) / nn;
	const float w = dot(cross(e1, d), n) / nn;
	r_bary = vec3(1.0 - v - w, v, w);
	return true;
}

/// The view-space direction of the camera ray through a pixel (as the raygen shader builds it, without jitter), or the
/// view-space point of the near plane where an orthogonal camera's starts (target.xyz / target.w).
vec4 camera_ray_view_target(vec2 p_pixel) {
	vec2 d = (p_pixel + 0.5) / vec2(gl_LaunchSizeEXT.xy) * 2.0 - 1.0;
	return scene_data_block.data.inv_projection_matrix * vec4(d, 1.0, 1.0);
}

/// The camera's rotation, view to world.
mat3 camera_view_rotation() {
	return transpose(mat3(scene_data_block.data.inv_view_matrix[0].xyz, scene_data_block.data.inv_view_matrix[1].xyz, scene_data_block.data.inv_view_matrix[2].xyz));
}

/// The world direction of the camera ray through a pixel (as the raygen shader builds it, without jitter).
vec3 camera_ray_direction(vec2 p_pixel) {
	return normalize(camera_view_rotation() * normalize(camera_ray_view_target(p_pixel).xyz));
}

/// Where an orthogonal camera's ray through a pixel starts on the near plane, as the raygen shader builds it, relative to
/// the camera (no world position is formed: it holds far from the world's origin).
vec3 camera_ray_near_offset(vec2 p_pixel) {
	const vec4 target = camera_ray_view_target(p_pixel);
	return camera_view_rotation() * (target.xyz / target.w);
}

/// Whether p_origin is where an orthogonal camera's ray through p_pixel starts. Compared from the camera: the raygen's
/// origin is that offset plus the camera's position, rounded at the camera's distance from the world's origin (about 2
/// mm at 15 km), which the tolerance allows for.
bool camera_ray_starts_at_near_point(vec3 p_origin, vec2 p_pixel) {
	const vec3 camera = vec3(scene_data_block.data.inv_view_matrix[0].w, scene_data_block.data.inv_view_matrix[1].w, scene_data_block.data.inv_view_matrix[2].w);
	const vec3 a = abs(camera);
	return distance(p_origin - camera, camera_ray_near_offset(p_pixel)) < 1e-3 + 5e-7 * max(a.x, max(a.y, a.z));
}

#ifdef RT_RAY_CONES
// rendering/pathtracing/ray_cones: the cone of the ray that hit (x: its width at the ray's origin, y: its spread angle,
// both signed), which the closest hit's main() takes from the payload (rt_cone_unpack()) before anything else; y is 0
// where the raygen sent none.
vec2 rt_ray_cone = vec2(0.0);

/// Whether the ray that hit left the camera (no other ray starts at the eye, or at the pixel's point of an orthogonal
/// camera's near plane).
bool hit_ray_from_camera() {
	if (scene_data_block.data.projection_matrix[3][3] != 0.0) {
		return camera_ray_starts_at_near_point(gl_WorldRayOriginEXT, vec2(gl_LaunchIDEXT.xy));
	}
	return distance(gl_WorldRayOriginEXT, vec3(scene_data_block.data.inv_view_matrix[0].w, scene_data_block.data.inv_view_matrix[1].w, scene_data_block.data.inv_view_matrix[2].w)) < 1e-3;
}

/// The cone of the camera ray that hit, as the raygen's path_cone_init_camera() starts a path's: for the camera rays
/// that carry none (a front layer ray's payload has the opaque surface's distance in the cone's place).
vec2 hit_camera_cone() {
	const float pixel = 2.0 / (float(gl_LaunchSizeEXT.y) * abs(scene_data_block.data.projection_matrix[1][1]));
	if (scene_data_block.data.projection_matrix[3][3] != 0.0) {
		return vec2(pixel, 0.0);
	}
	const vec3 view_axis = -vec3(scene_data_block.data.inv_view_matrix[0].z, scene_data_block.data.inv_view_matrix[1].z, scene_data_block.data.inv_view_matrix[2].z);
	const float cos_axis = clamp(dot(gl_WorldRayDirectionEXT, normalize(view_axis)), 0.0, 1.0);
	return vec2(0.0, pixel * cos_axis * sqrt(cos_axis));
}

/// The barycentric coordinates' change along p_axis, a vector in the triangle's plane (n = cross(e1, e2), as
/// ray_plane_barycentrics()).
vec3 plane_vector_barycentrics(vec3 p_axis, vec3 e1, vec3 e2, vec3 n) {
	const float nn = dot(n, n);
	const float v = dot(cross(p_axis, e2), n) / nn;
	const float w = dot(cross(e1, p_axis), n) / nn;
	return vec3(-v - w, v, w);
}
#endif

/// Screen derivatives of the hit's barycentrics, what raster's dFdx()/dFdy() see on interpolated values. A camera ray
/// is differentiated against its neighboring pixels' rays; any other ray as a cone of one pixel's angle from its origin
/// (RT_RAY_CONES: as the cone the path carried to it). Everything is relative to the ray's origin, and the triangle's
/// edges come from object space: a world position at 15 km is rounded to about 1 mm, as wide as a pixel there at 1 m.
void hit_barycentric_derivatives(in GeometryData geom, uint i0, uint i1, uint i2, vec3 bary, out vec3 r_ddx, out vec3 r_ddy) {
	r_ddx = vec3(0.0);
	r_ddy = vec3(0.0);
	const mat3 object_to_world = mat3(gl_ObjectToWorldEXT);
	const vec3 q0 = fetch_blas_position(geom, i0);
	const vec3 e1 = object_to_world * (fetch_blas_position(geom, i1) - q0);
	const vec3 e2 = object_to_world * (fetch_blas_position(geom, i2) - q0);
	const vec3 n = cross(e1, e2);
	if (dot(n, n) < 1e-24) {
		return;
	}
	const vec3 origin = gl_WorldRayOriginEXT;
	const vec3 direction = gl_WorldRayDirectionEXT;
	// The triangle's first vertex from the ray's origin, through the hit: the hit less its barycentric offset along the edges.
	const vec3 p0 = direction * gl_HitTEXT - (e1 * bary.y + e2 * bary.z);
	vec3 camera_position = vec3(scene_data_block.data.inv_view_matrix[0].w, scene_data_block.data.inv_view_matrix[1].w, scene_data_block.data.inv_view_matrix[2].w);
#ifdef RT_RAY_CONES
	if (rt_ray_cone.y != 0.0) {
		// A camera ray keeps its neighboring pixels' rays below, which the cone only approximates.
		if (!hit_ray_from_camera()) {
			// The cone's footprint on the triangle's plane is an ellipse; its two axes are the steps a neighboring pixel's ray
			// would make there (JCGT 2021, section 5, Eq. 8 and 9): h1, the ray's direction projected on the plane, stretched by
			// one over the cosine of the angle of incidence, and h2 across it. As a camera ray's steps, each is one cone
			// width long before the stretch, so the two branches agree at a path's first hit. The width's absolute value: a
			// cone a concave reflector narrowed has a negative one beyond its focus (rt_cone_pack()).
			const float width = abs(rt_ray_cone.x + rt_ray_cone.y * gl_HitTEXT);
			const vec3 f = normalize(n);
			const float cos_incidence = dot(f, direction);
			vec3 h1 = direction - cos_incidence * f;
			const float sin_incidence2 = dot(h1, h1);
			vec3 a1;
			if (sin_incidence2 < 1e-8) {
				// Along the normal: a circle, any two perpendicular axes.
				h1 = normalize(e1);
				a1 = h1 * width;
			} else {
				h1 *= inversesqrt(sin_incidence2);
				a1 = h1 * (width / max(abs(cos_incidence), 1e-4));
			}
			const vec3 a2 = cross(f, h1) * width;
			r_ddx = plane_vector_barycentrics(a1, e1, e2, n);
			r_ddy = plane_vector_barycentrics(a2, e1, e2, n);
			return;
		}
	}
#endif
	vec3 dir_x, dir_y;
	// The neighboring rays' origins, from this ray's.
	vec3 origin_x = vec3(0.0);
	vec3 origin_y = vec3(0.0);
	if (scene_data_block.data.projection_matrix[3][3] != 0.0) {
		// An orthogonal camera's rays are parallel and start on its near plane (the raygen): its neighbors' rays are this one
		// moved by a pixel. Any other ray (no ray but the camera's starts at the pixel's near plane point) as a cone below.
		vec2 pixel = vec2(gl_LaunchIDEXT.xy);
		if (camera_ray_starts_at_near_point(origin, pixel)) {
			const vec3 center = camera_ray_near_offset(pixel);
			dir_x = direction;
			dir_y = direction;
			origin_x = camera_ray_near_offset(pixel + vec2(1.0, 0.0)) - center;
			origin_y = camera_ray_near_offset(pixel + vec2(0.0, 1.0)) - center;
		} else {
			float pixel_angle = 2.0 / (float(gl_LaunchSizeEXT.y) * abs(scene_data_block.data.projection_matrix[1][1]));
			vec3 u = normalize(cross(direction, abs(direction.y) < 0.99 ? vec3(0.0, 1.0, 0.0) : vec3(1.0, 0.0, 0.0)));
			vec3 v = cross(direction, u);
			dir_x = direction + u * pixel_angle;
			dir_y = direction + v * pixel_angle;
		}
	} else if (distance(origin, camera_position) < 1e-3) {
		vec2 pixel = vec2(gl_LaunchIDEXT.xy);
		vec3 center = camera_ray_direction(pixel);
		dir_x = direction + camera_ray_direction(pixel + vec2(1.0, 0.0)) - center;
		dir_y = direction + camera_ray_direction(pixel + vec2(0.0, 1.0)) - center;
	} else {
		float pixel_angle = 2.0 / (float(gl_LaunchSizeEXT.y) * abs(scene_data_block.data.projection_matrix[1][1]));
		vec3 u = normalize(cross(direction, abs(direction.y) < 0.99 ? vec3(0.0, 1.0, 0.0) : vec3(1.0, 0.0, 0.0)));
		vec3 v = cross(direction, u);
		dir_x = direction + u * pixel_angle;
		dir_y = direction + v * pixel_angle;
	}
	vec3 bx, by;
	if (ray_plane_barycentrics(origin_x, dir_x, p0, e1, e2, n, bx)) {
		r_ddx = bx - bary;
	}
	if (ray_plane_barycentrics(origin_y, dir_y, p0, e1, e2, n, by)) {
		r_ddy = by - bary;
	}
}
#endif

// ============================================================================
// UV FETCHING
// ============================================================================
// UV or UV2 at byte offset p_offset, with the compression scale packed in p_scale_packed.
vec2 fetch_uv_attribute(in GeometryData geom, uint p_offset, uint p_scale_packed, uint i0, uint i1, uint i2, vec3 bary) {
	if (p_offset == OFFSET_NONE || geom.attribute_address == 0ul) {
		return vec2(0.0);
	}

	uint stride_words = geom.attribute_stride >> 2;
	uint uv_word_off = p_offset >> 2;
	bool compressed = (geom.flags & (FLAG_COMPRESSED | FLAG_COMPRESSED_ATTRIBUTES)) != 0u;

	vec2 uv0, uv1, uv2;

	if (compressed) {
		Uint32Buffer attr = Uint32Buffer(geom.attribute_address);
		uint p0 = attr.v[i0 * stride_words + uv_word_off];
		uint p1 = attr.v[i1 * stride_words + uv_word_off];
		uint p2 = attr.v[i2 * stride_words + uv_word_off];

		uv0 = vec2(float(p0 & 0xFFFFu), float(p0 >> 16)) / 65535.0;
		uv1 = vec2(float(p1 & 0xFFFFu), float(p1 >> 16)) / 65535.0;
		uv2 = vec2(float(p2 & 0xFFFFu), float(p2 >> 16)) / 65535.0;

		vec2 scale = unpackHalf2x16(p_scale_packed);
		if (scale.x != 0.0 || scale.y != 0.0) {
			uv0 = (uv0 - 0.5) * scale;
			uv1 = (uv1 - 0.5) * scale;
			uv2 = (uv2 - 0.5) * scale;
		}
	} else {
		FloatBuffer attr_f = FloatBuffer(geom.attribute_address);
		uint stride_floats = geom.attribute_stride >> 2;
		uint uv_float_off = p_offset >> 2;

		uv0 = vec2(attr_f.v[i0 * stride_floats + uv_float_off],
				attr_f.v[i0 * stride_floats + uv_float_off + 1u]);
		uv1 = vec2(attr_f.v[i1 * stride_floats + uv_float_off],
				attr_f.v[i1 * stride_floats + uv_float_off + 1u]);
		uv2 = vec2(attr_f.v[i2 * stride_floats + uv_float_off],
				attr_f.v[i2 * stride_floats + uv_float_off + 1u]);
	}

	return bary.x * uv0 + bary.y * uv1 + bary.z * uv2;
}

vec2 fetch_uv(in GeometryData geom, uint i0, uint i1, uint i2, vec3 bary) {
	return fetch_uv_attribute(geom, geom.uv_byte_offset, geom.uv_scale_packed, i0, i1, i2, bary);
}

vec2 fetch_uv2(in GeometryData geom, uint i0, uint i1, uint i2, vec3 bary) {
	return fetch_uv_attribute(geom, geom.uv2_byte_offset, geom.uv2_scale_packed, i0, i1, i2, bary);
}

// ============================================================================
// MULTIMESH INSTANCE DATA (COLOR and INSTANCE_CUSTOM, as raster reads them)
// ============================================================================
// The 4 floats at p_float_offset in the instance drawing vertex p_index, or p_default without them.
vec4 fetch_multimesh_data(in GeometryData geom, uint p_index, uint p_float_offset, vec4 p_default) {
	if (geom.multimesh_address_lo == 0u && geom.multimesh_address_hi == 0u) {
		return p_default;
	}
	if (p_float_offset == 0xFFFFu) {
		return p_default;
	}
	// A merged BLAS's vertices are its instances' copies, one after the other. No branch around the division: DXIL's
	// udiv by 0 gives 0xFFFFFFFF where NIR's gives 0, and the branch flattened into the previous instance on D3D12.
	uint instance = geom.multimesh_offset + p_index / geom.multimesh_vertex_count;
	FloatBuffer mm = FloatBuffer(packUint2x32(uvec2(geom.multimesh_address_lo, geom.multimesh_address_hi)));
	uint o = instance * geom.multimesh_stride + p_float_offset;
	return vec4(mm.v[o], mm.v[o + 1u], mm.v[o + 2u], mm.v[o + 3u]);
}

// An instance's transform, as raster reads it (three rows).
mat4 fetch_multimesh_transform(in GeometryData geom, uint p_instance) {
	FloatBuffer mm = FloatBuffer(packUint2x32(uvec2(geom.multimesh_address_lo, geom.multimesh_address_hi)));
	uint o = p_instance * geom.multimesh_stride;
	return transpose(mat4(vec4(mm.v[o], mm.v[o + 1u], mm.v[o + 2u], mm.v[o + 3u]),
			vec4(mm.v[o + 4u], mm.v[o + 5u], mm.v[o + 6u], mm.v[o + 7u]),
			vec4(mm.v[o + 8u], mm.v[o + 9u], mm.v[o + 10u], mm.v[o + 11u]),
			vec4(0.0, 0.0, 0.0, 1.0)));
}

// A merged MultiMesh: how far p_position (in the MultiMesh's space, on vertex p_index's instance) moved since the previous
// frame (previous position minus current), from the differences of the instance's two transforms, as rt_instance_motion():
// the instance's origin is subtracted first and only the bases turn positions. An instance that did not move gets exactly
// zero however far its transform puts it from the MultiMesh's origin, where previous * inverse(current) * p_position rounds
// at that distance (about 1 mm at 15 km).
vec3 multimesh_motion(in GeometryData geom, uint p_index, vec3 p_position) {
	uint instance = p_index / geom.multimesh_vertex_count;
	mat4 current = fetch_multimesh_transform(geom, geom.multimesh_offset + instance);
	mat4 previous = fetch_multimesh_transform(geom, geom.multimesh_previous_offset + instance);
	precise vec3 relative = p_position - current[3].xyz;
	vec3 local = inverse(mat3(current)) * relative;
	precise vec3 motion = (mat3(previous) - mat3(current)) * local + (previous[3].xyz - current[3].xyz);
	return motion;
}

// A merged MultiMesh's BLAS holds its instances' vertices in the MultiMesh's space, where raster's object space (VERTEX,
// MODEL_MATRIX, object triplanar mapping) is each instance's: the transform of vertex p_index's instance; identity otherwise.
bool is_merged_multimesh(in GeometryData geom) {
	return (geom.multimesh_address_lo | geom.multimesh_address_hi) != 0u && geom.multimesh_vertex_count != 0xFFFFFFFFu;
}

mat4 merged_multimesh_instance_transform(in GeometryData geom, uint p_index) {
	if (!is_merged_multimesh(geom)) {
		return mat4(1.0);
	}
	return fetch_multimesh_transform(geom, geom.multimesh_offset + p_index / max(geom.multimesh_vertex_count, 1u));
}

// INSTANCE_ID as raster's: the instance drawing vertex p_index, counted from the MultiMesh's first (the buffer may hold the
// previous frame's instances before them); 0 for anything else.
int fetch_instance_id(in GeometryData geom, uint p_index) {
	return int(is_merged_multimesh(geom) ? p_index / max(geom.multimesh_vertex_count, 1u) : geom.multimesh_offset - geom.multimesh_first_instance);
}

// VERTEX_ID as raster's: vertex p_index in its mesh. A merged BLAS holds a copy of the vertices per instance, and at a LOD
// only those its triangles use, which the remap table gives back.
uint fetch_source_vertex(in GeometryData geom, uint p_index) {
	const bool merged = is_merged_multimesh(geom);
	const uint vertex_index = merged ? p_index % max(geom.multimesh_vertex_count, 1u) : p_index;
	// Always a valid address, the vertices' own without a table: a driver may load from it ahead of the test.
	const uint64_t remap_address = merged ? packUint2x32(uvec2(geom.multimesh_vertex_remap_address_lo, geom.multimesh_vertex_remap_address_hi)) : geom.vertex_address;
	if (remap_address == geom.vertex_address) {
		return vertex_index;
	}
	return Uint32Buffer(remap_address).v[vertex_index];
}

vec4 fetch_instance_color(in GeometryData geom, uint p_index) {
	return fetch_multimesh_data(geom, p_index, geom.multimesh_data_offsets & 0xFFFFu, vec4(1.0));
}

vec4 fetch_instance_custom(in GeometryData geom, uint p_index) {
	return fetch_multimesh_data(geom, p_index, geom.multimesh_data_offsets >> 16u, vec4(0.0));
}

// ============================================================================
// VERTEX COLOR FETCHING (RGBA8 packed in uint32), times the MultiMesh instance's color
// ============================================================================
vec4 fetch_color(in GeometryData geom, uint i0, uint i1, uint i2, vec3 bary) {
	// The three vertices belong to the same instance.
	vec4 instance_color = fetch_instance_color(geom, i0);
	if (geom.color_byte_offset == OFFSET_NONE || geom.attribute_address == 0ul) {
		return instance_color;
	}

	Uint32Buffer attr = Uint32Buffer(geom.attribute_address);
	uint stride_words = geom.attribute_stride >> 2;
	uint color_word_off = geom.color_byte_offset >> 2;

	vec4 col0 = unpackUnorm4x8(attr.v[i0 * stride_words + color_word_off]);
	vec4 col1 = unpackUnorm4x8(attr.v[i1 * stride_words + color_word_off]);
	vec4 col2 = unpackUnorm4x8(attr.v[i2 * stride_words + color_word_off]);

	return (bary.x * col0 + bary.y * col1 + bary.z * col2) * instance_color;
}

// ============================================================================
// CUSTOM0-3 FETCHING, as the vertex input gives them to raster (missing components 0, alpha 1)
// ============================================================================
vec4 fetch_custom(in GeometryData geom, uint p_custom, uint p_index) {
	uint format = (geom.custom_formats >> (p_custom * 4u)) & 0xFu;
	if ((format & CUSTOM_FORMAT_PRESENT) == 0u || geom.attribute_address == 0ul) {
		return vec4(0.0);
	}
	Uint32Buffer attr = Uint32Buffer(geom.attribute_address);
	uint w = p_index * (geom.attribute_stride >> 2u) + (((geom.custom_byte_offsets >> (p_custom * 8u)) & 0xFFu) >> 2u);
	switch (format & 7u) {
		case 0u: // RGBA8 unorm.
			return unpackUnorm4x8(attr.v[w]);
		case 1u: // RGBA8 snorm.
			return unpackSnorm4x8(attr.v[w]);
		case 2u: // RG half.
			return vec4(unpackHalf2x16(attr.v[w]), 0.0, 1.0);
		case 3u: // RGBA half.
			return vec4(unpackHalf2x16(attr.v[w]), unpackHalf2x16(attr.v[w + 1u]));
		case 4u: // R float.
			return vec4(uintBitsToFloat(attr.v[w]), 0.0, 0.0, 1.0);
		case 5u: // RG float.
			return vec4(uintBitsToFloat(attr.v[w]), uintBitsToFloat(attr.v[w + 1u]), 0.0, 1.0);
		case 6u: // RGB float.
			return vec4(uintBitsToFloat(attr.v[w]), uintBitsToFloat(attr.v[w + 1u]), uintBitsToFloat(attr.v[w + 2u]), 1.0);
		default: // RGBA float.
			return uintBitsToFloat(uvec4(attr.v[w], attr.v[w + 1u], attr.v[w + 2u], attr.v[w + 3u]));
	}
}

// ============================================================================
// TBN FETCHING
// ============================================================================
void axis_angle_to_tbn(vec3 axis, float angle, out vec3 tangent, out vec3 binormal, out vec3 normal) {
	float c = cos(angle);
	float s = sin(angle);
	vec3 omc_axis = (1.0 - c) * axis;
	vec3 s_axis = s * axis;
	tangent = omc_axis.xxx * axis + vec3(c, -s_axis.z, s_axis.y);
	binormal = omc_axis.yyy * axis + vec3(s_axis.z, c, -s_axis.x);
	normal = omc_axis.zzz * axis + vec3(-s_axis.y, s_axis.x, c);
}

TBNResult fetch_tbn_compressed_vertex(in GeometryData geom, uint idx) {
	TBNResult result;
	Uint32Buffer vb = Uint32Buffer(geom.vertex_address);

	uint norm_base = geom.normal_byte_offset >> 2;
	uint norm_stride = geom.normal_stride >> 2;
	uint n_packed = vb.v[norm_base + idx * norm_stride];
	vec2 axis_oct = vec2(float(n_packed & 0xFFFFu), float(n_packed >> 16)) / 65535.0 * 2.0 - 1.0;
	vec3 axis = oct_to_vec3(axis_oct);

	uint pos_word1 = vb.v[idx * 2u + 1u];
	float angle_raw = float(pos_word1 >> 16) / 65535.0;

	result.bitangent_sign = angle_raw > 0.5 ? 1.0 : -1.0;
	float angle = abs(angle_raw * 2.0 - 1.0) * PI;

	axis_angle_to_tbn(axis, angle, result.tangent, result.binormal, result.normal);
	result.binormal *= result.bitangent_sign;

	return result;
}

TBNResult fetch_tbn_uncompressed_vertex(in GeometryData geom, uint idx) {
	TBNResult result;
	Uint32Buffer vb = Uint32Buffer(geom.vertex_address);

	uint norm_base = geom.normal_byte_offset >> 2;
	uint norm_stride = geom.normal_stride >> 2;

	uint n_packed = vb.v[norm_base + idx * norm_stride];
	vec2 n_oct = vec2(float(n_packed & 0xFFFFu), float(n_packed >> 16)) / 65535.0 * 2.0 - 1.0;
	result.normal = oct_to_vec3(n_oct);

	if (geom.normal_stride >= 8u) {
		uint t_packed = vb.v[norm_base + idx * norm_stride + 1u];
		vec2 t_raw = vec2(float(t_packed & 0xFFFFu), float(t_packed >> 16)) / 65535.0 * 2.0 - 1.0;

		vec2 t_oct = vec2(t_raw.x, abs(t_raw.y) * 2.0 - 1.0);
		result.tangent = oct_to_vec3(t_oct);
		result.bitangent_sign = sign(t_raw.y);
		result.binormal = normalize(cross(result.normal, result.tangent) * result.bitangent_sign);
	} else {
		result.tangent = vec3(1.0, 0.0, 0.0);
		result.binormal = vec3(0.0, 0.0, 1.0);
		result.bitangent_sign = 1.0;
	}

	return result;
}

TBNResult fetch_tbn(in GeometryData geom, uint i0, uint i1, uint i2, vec3 bary) {
	TBNResult result;
	result.normal = vec3(0.0, 1.0, 0.0);
	result.tangent = vec3(1.0, 0.0, 0.0);
	result.binormal = vec3(0.0, 0.0, 1.0);
	result.bitangent_sign = 1.0;

	if (geom.normal_byte_offset == OFFSET_NONE || geom.vertex_address == 0ul) {
		return result;
	}

	bool compressed = (geom.flags & FLAG_COMPRESSED) != 0u;

	TBNResult t0, t1, t2;
	if (compressed) {
		t0 = fetch_tbn_compressed_vertex(geom, i0);
		t1 = fetch_tbn_compressed_vertex(geom, i1);
		t2 = fetch_tbn_compressed_vertex(geom, i2);
	} else {
		t0 = fetch_tbn_uncompressed_vertex(geom, i0);
		t1 = fetch_tbn_uncompressed_vertex(geom, i1);
		t2 = fetch_tbn_uncompressed_vertex(geom, i2);
	}

	result.normal = normalize(bary.x * t0.normal + bary.y * t1.normal + bary.z * t2.normal);
	result.tangent = normalize(bary.x * t0.tangent + bary.y * t1.tangent + bary.z * t2.tangent);
	result.binormal = normalize(bary.x * t0.binormal + bary.y * t1.binormal + bary.z * t2.binormal);
	result.bitangent_sign = sign(bary.x * t0.bitangent_sign + bary.y * t1.bitangent_sign + bary.z * t2.bitangent_sign);

	return result;
}

#if defined(RT_RAY_CONES) && !defined(RT_NO_HIT_BUILTINS)
// ============================================================================
// RAY CONES: THE SPREAD A CURVED SURFACE ADDS
// ============================================================================
/// The curvature of a mesh along the edge from pa to pb, from its vertex normals there: JCGT 2021, section 3.3, Eq. 6,
/// one over the radius of the circle the edge is a chord of. Positive where the surface bulges toward its normals.
float hit_edge_curvature(vec3 pa, vec3 pb, vec3 na, vec3 nb) {
	const vec3 edge = pb - pa;
	return dot(nb - na, edge) / max(dot(edge, edge), 1e-20);
}

/// What a reflection at this hit adds to the spread of the cone that reached it (rt_ray_cone), in radians: positive on a
/// convex surface, negative on a concave one, 0 on a flat one (JCGT 2021, "Improved Shader and Texture Level of Detail
/// Using Ray Cones", section 3.2, Eq. 5: 2 k w / cos, k the curvature, w the cone's width at the hit and cos the cosine
/// of the angle of incidence; a turn of the normal turns the reflected ray twice as much). k comes from the triangle's
/// vertex normals (section 3.3): at a path's first hit, of the edges with the smallest and the largest curvature, each
/// weighted by how much of the cone's footprint lies along it, the one that leaves the widest cone (the "ray-cones
/// unified" method: an isotropic cone that bounds an anisotropic curvature); at the later hits their mean (Eq. 7).
/// Mesh curvature only: the normals of a normal map, or of fragment(), are not seen (section 3.4: "Our new methods do
/// not take perturbed normals into account"), nor is a surface vertex() displaced, whose normals are its rest shape's.
float hit_cone_curvature_spread(in GeometryData geom, uint i0, uint i1, uint i2, vec3 bary) {
	if (geom.normal_byte_offset == OFFSET_NONE || geom.vertex_address == 0ul || (geom.flags & (FLAG_DISPLACED | FLAG_PROCEDURAL)) != 0u) {
		return 0.0;
	}
	const bool first_hit = hit_ray_from_camera();
	vec2 cone = rt_ray_cone;
	if (cone.y == 0.0) {
		if (!first_hit) {
			return 0.0; // A ray without a cone (the probes').
		}
		cone = hit_camera_cone();
	}

	vec3 n0, n1, n2;
	if ((geom.flags & FLAG_COMPRESSED) != 0u) {
		n0 = fetch_tbn_compressed_vertex(geom, i0).normal;
		n1 = fetch_tbn_compressed_vertex(geom, i1).normal;
		n2 = fetch_tbn_compressed_vertex(geom, i2).normal;
	} else {
		n0 = fetch_tbn_uncompressed_vertex(geom, i0).normal;
		n1 = fetch_tbn_uncompressed_vertex(geom, i1).normal;
		n2 = fetch_tbn_uncompressed_vertex(geom, i2).normal;
	}
	if (n0 == n1 && n0 == n2) {
		return 0.0; // A flat face.
	}
	// To world space as compute_hit_data() takes the hit's normal there.
	n0 = normalize(hit_normal_to_world(geom, n0));
	n1 = normalize(hit_normal_to_world(geom, n1));
	n2 = normalize(hit_normal_to_world(geom, n2));
	// The vertices from the first one (only their differences count): no world position, rounded far from the origin.
	const mat3 object_to_world = mat3(gl_ObjectToWorldEXT);
	const vec3 q0 = fetch_blas_position(geom, i0);
	const vec3 p0 = vec3(0.0);
	const vec3 p1 = object_to_world * (fetch_blas_position(geom, i1) - q0);
	const vec3 p2 = object_to_world * (fetch_blas_position(geom, i2) - q0);
	vec3 f = cross(p1 - p0, p2 - p0);
	if (dot(f, f) < 1e-24) {
		return 0.0;
	}
	f = normalize(f);

	const float k01 = hit_edge_curvature(p0, p1, n0, n1);
	const float k12 = hit_edge_curvature(p1, p2, n1, n2);
	const float k20 = hit_edge_curvature(p2, p0, n2, n0);

	const vec3 direction = gl_WorldRayDirectionEXT;
	// The cosine of the angle of incidence, on the side the vertex normals point to: from the other side a bulge is a hollow.
	float cos_side = -dot(direction, normalize(n0 * bary.x + n1 * bary.y + n2 * bary.z));
	cos_side = abs(cos_side) < 1e-4 ? (cos_side < 0.0 ? -1e-4 : 1e-4) : cos_side;
	// Signed, as the cone is: beyond its focus a narrowed cone is turned inside out, and a bulge narrows it again.
	const float spread_per_curvature = 2.0 * (cone.x + cone.y * gl_HitTEXT) / cos_side;

	if (!first_hit) {
		return (k01 + k12 + k20) * (1.0 / 3.0) * spread_per_curvature;
	}

	// The edges of the smallest and of the largest curvature, in the frame of the footprint's ellipse (section 5: one
	// axis along the ray's direction projected on the triangle's plane, longer by one over the cosine of incidence).
	vec3 edge_min = p1 - p0;
	vec3 edge_max = edge_min;
	float k_min = k01;
	float k_max = k01;
	if (k12 < k_min) {
		k_min = k12;
		edge_min = p2 - p1;
	}
	if (k20 < k_min) {
		k_min = k20;
		edge_min = p0 - p2;
	}
	if (k12 > k_max) {
		k_max = k12;
		edge_max = p2 - p1;
	}
	if (k20 > k_max) {
		k_max = k20;
		edge_max = p0 - p2;
	}
	const float cos_incidence = dot(f, direction);
	vec3 h1 = direction - cos_incidence * f;
	const float sin_incidence2 = dot(h1, h1);
	float axis1 = 1.0; // Over the other axis.
	if (sin_incidence2 < 1e-8) {
		h1 = normalize(p1 - p0); // Along the normal: a circle.
	} else {
		h1 *= inversesqrt(sin_incidence2);
		axis1 = 1.0 / max(abs(cos_incidence), 1e-4);
	}
	const vec3 h2 = cross(f, h1);
	// How far the ellipse reaches along each edge (section 3.3): the longer reach counts whole, the other in proportion.
	vec2 along_min = vec2(dot(edge_min, h1), dot(edge_min, h2));
	vec2 along_max = vec2(dot(edge_max, h1), dot(edge_max, h2));
	along_min *= inversesqrt(max(dot(along_min, along_min), 1e-30));
	along_max *= inversesqrt(max(dot(along_max, along_max), 1e-30));
	const float reach_min = axis1 * inversesqrt(axis1 * axis1 * along_min.y * along_min.y + along_min.x * along_min.x);
	const float reach_max = axis1 * inversesqrt(axis1 * axis1 * along_max.y * along_max.y + along_max.x * along_max.x);
	const float reach = max(reach_min, reach_max);
	const float spread_min = k_min * (reach_min / reach) * spread_per_curvature;
	const float spread_max = k_max * (reach_max / reach) * spread_per_curvature;
	return abs(cone.y + spread_min) > abs(cone.y + spread_max) ? spread_min : spread_max;
}
#endif

// ============================================================================
// VERTEX ATTRIBUTE FETCHING (requires hitAttributeEXT vec2 attribs to be declared)
// ============================================================================
#define FETCH_UV (1u << 0)
#define FETCH_TBN (1u << 1)
#define FETCH_COLOR (1u << 2)
#define FETCH_ALL (FETCH_UV | FETCH_TBN | FETCH_COLOR)

#ifdef RT_HIT_ATTRIBS_DECLARED
VertexAttributes fetch_vertex_attributes(in GeometryData geom, vec2 hit_attribs, uint fetch_flags) {
	VertexAttributes attrs;
	attrs.uv = vec2(0.0);
	attrs.normal = vec3(0.0, 1.0, 0.0);
	attrs.tangent = vec3(1.0, 0.0, 0.0);
	attrs.bitangent_sign = 1.0;
	attrs.color = vec4(1.0);
	attrs.has_uv = false;
	attrs.has_normal = false;
	attrs.has_tangent = false;
	attrs.has_color = false;

	uint i0, i1, i2;
	get_triangle_indices(geom, i0, i1, i2);

	vec3 bary = vec3(1.0 - hit_attribs.x - hit_attribs.y, hit_attribs.x, hit_attribs.y);

	if ((fetch_flags & FETCH_UV) != 0u && geom.uv_byte_offset != OFFSET_NONE) {
		attrs.uv = fetch_uv(geom, i0, i1, i2, bary);
		attrs.has_uv = true;
	}

	// A MultiMesh's instance colors count without vertex colors too, as raster's white default attribute.
	if ((fetch_flags & FETCH_COLOR) != 0u && (geom.color_byte_offset != OFFSET_NONE || (geom.multimesh_address_lo | geom.multimesh_address_hi) != 0u)) {
		attrs.color = fetch_color(geom, i0, i1, i2, bary);
		attrs.has_color = true;
	}

	if ((fetch_flags & FETCH_TBN) != 0u && geom.normal_byte_offset != OFFSET_NONE) {
		TBNResult tbn = fetch_tbn(geom, i0, i1, i2, bary);
		attrs.normal = tbn.normal;
		attrs.tangent = tbn.tangent;
		attrs.bitangent_sign = tbn.bitangent_sign;
		attrs.has_normal = true;
		attrs.has_tangent = true;
	}

	return attrs;
}
#endif
