#[compute]

#version 460

#VERSION_DEFINES

// The ray traced shadows of a rasterized view's lights (its shadowed directional lights, then its nearest shadowed omni and
// spot lights): after the depth pre-pass, one shadow ray per pixel and per light towards the light, through the path
// tracer's TLAS, into a screen-space mask that the opaque pass reads in place of the shadow maps
// (scene_forward_clustered.glsl and scene_forward_lights_inc.glsl, RT_RASTER_SHADOWS). The usual shape of ray traced shadows in
// a raster pipeline (Unreal, HDRP: "all ray-traced shadows are screen space shadows"). The rays are those of the path
// tracer's transparent pass (rt_shadow_visibility()): its instance mask, face culling and alpha test.

#extension GL_EXT_ray_query : require
#ifdef RT_OPACITY_MICROMAPS
#extension GL_EXT_opacity_micromap : require
#endif
#extension GL_EXT_buffer_reference : require
#extension GL_EXT_buffer_reference2 : require
#extension GL_ARB_gpu_shader_int64 : require
#extension GL_EXT_nonuniform_qualifier : require

layout(local_size_x = 8, local_size_y = 8, local_size_z = 1) in;

#include "../oct_inc.glsl"

#define RT_NO_HIT_BUILTINS
#define PI 3.14159265359
#include "../raytracing/raytracing_geometry_consts_inc.glsl"
#include "../raytracing/raytracing_hit_inc.glsl"

#define MAX_LIGHTS 16 // RTRasterShadows::MAX_LIGHTS.

layout(set = 0, binding = 0) uniform sampler2D depth_buffer;
layout(r8, set = 0, binding = 1) uniform restrict writeonly image2DArray shadow_mask;

layout(set = 0, binding = 2, std140) uniform Params {
	mat4 inv_projection;
	mat4 view_to_world;
	// The camera's motion vectors (denoise): the current view's position to its clip space, and to the previous view's,
	// both without jitter, as the opaque pass' motion vectors (scene_forward_clustered.glsl) but for a still surface.
	mat4 projection_unjittered;
	mat4 reprojection;
	// In mask layer order. Directional: xyz world space, towards the light; w tan() of its angular radius (0 for hard
	// shadows). Omni and spot: w the light's radius (the path tracer's sphere).
	vec4 light_directions[MAX_LIGHTS];
	// Omni and spot: xyz the light's world position, w its range. Directional: w 0.
	vec4 light_positions[MAX_LIGHTS];
	// Spot: xyz the direction it shines, w cos() of its angle. Others: w -2.
	vec4 light_spots[MAX_LIGHTS];
	// Each light's shadow rays' instance inclusion mask, four per row: its Light3D.shadow_caster_mask through the TLAS's
	// shadow groups (RTShadowGroups::shadow_ray_masks()).
	uvec4 light_ray_masks[MAX_LIGHTS / 4];
	ivec2 screen_size;
	uint light_count;
	uint frame;
	// 1: soft shadows denoised by NRD SIGMA (NRDDenoiser::denoise_shadows()): one ray per pixel towards a point of the
	// light's disk, its distance to the occluder and the guides written for SIGMA, which writes the mask. 0: hard shadows,
	// towards the light's center, into the mask.
	uint denoise;
	uint pad0;
	uint pad1;
	uint pad2;
}
params;

// SIGMA's inputs (denoise): per light the distance to the occluder and tan() of its angular radius; the world space normal
// and linear roughness; the view depth.
layout(rg16f, set = 0, binding = 3) uniform restrict writeonly image2DArray penumbra;
layout(rgba16f, set = 0, binding = 4) uniform restrict writeonly image2D normal_roughness;
layout(r32f, set = 0, binding = 5) uniform restrict writeonly image2D view_z;
// SIGMA's motion vectors, previous minus current UV: the raster velocity buffer is only written by the opaque pass, after
// this one. The camera's motion, from the depth: a moving object's shadow is reprojected as if it stood still, and SIGMA's
// own checks (view depth, normal) reject the history that no longer matches.
layout(rg16f, set = 0, binding = 6) uniform restrict writeonly image2D motion_vectors;
// The depth pre-pass' normal (view space, encoded as scene_forward_clustered.glsl's encode24() * 0.5 + 0.5) and roughness:
// the normal the surface was drawn with, which the rays leave along. Rebuilt from the depth, a blade of grass one or two
// pixels wide had the ground behind it for neighbors: its normal, and so the ray's start, changed from frame to frame.
layout(set = 0, binding = 7) uniform sampler2D normal_roughness_buffer;

// NRD's README: a miss is NRD_FP16_MAX; a surface facing away from the light 0.
#define NRD_FP16_MAX 65504.0
// The view depth NRD takes for nothing drawn: past its denoising range (as the path tracer's NRD_SKY_VIEW_Z).
#define NRD_SKY_VIEW_Z 1e7

// clang-format off
layout(set = 1, binding = 0) uniform accelerationStructureEXT tlas;

layout(set = 1, binding = 1, std430) readonly buffer GeometryBuffer {
	GeometryData geometries[];
};

layout(set = 1, binding = 2, std430) readonly buffer MaterialBuffer {
	MaterialData materials[];
};
// clang-format on

layout(set = 1, binding = 3) uniform sampler SAMPLER_LINEAR_WITH_MIPMAPS_REPEAT;

layout(set = 2, binding = 0) uniform texture2D bindless_textures[];

#include "../raytracing/raytracing_alpha_test_inc.glsl"

// The path tracer's shadow rays, as rt_shadow_visibility() traces them (scene_forward_clustered.glsl): each light's instance
// mask (params.light_ray_masks) and flags (the faces turned away from the light do not shadow).
#define SHADOW_RAY_FLAGS (gl_RayFlagsCullFrontFacingTrianglesEXT | gl_RayFlagsTerminateOnFirstHitEXT)
// The distance a directional light's shadow rays go, as the path tracer's.
#define DIRECTIONAL_DISTANCE 10000.0

vec3 compute_view_pos(vec2 p_uv, float p_depth) {
	vec4 pos = params.inv_projection * vec4(p_uv * 2.0 - 1.0, p_depth, 1.0);
	return pos.xyz / pos.w;
}

float load_depth(ivec2 p_pixel) {
	return texelFetch(depth_buffer, clamp(p_pixel, ivec2(0), params.screen_size - 1), 0).r;
}

// The geometric normal of the surface seen at the pixel, from the depth buffer: on each axis, the neighbor that best
// continues the surface (the screen space reflections' reconstruction, screen_space_reflection.glsl), so that an edge's
// pixel takes its own surface's slope.
vec3 reconstruct_normal(ivec2 p_pixel, float p_depth, vec3 p_view_pos) {
	const vec4 h = vec4(load_depth(p_pixel + ivec2(-2, 0)), load_depth(p_pixel + ivec2(-1, 0)), load_depth(p_pixel + ivec2(1, 0)), load_depth(p_pixel + ivec2(2, 0)));
	const vec4 v = vec4(load_depth(p_pixel + ivec2(0, -2)), load_depth(p_pixel + ivec2(0, -1)), load_depth(p_pixel + ivec2(0, 1)), load_depth(p_pixel + ivec2(0, 2)));

	const vec2 he = abs((2.0 * h.yz - h.xw) - p_depth);
	const vec2 ve = abs((2.0 * v.yz - v.xw) - p_depth);
	const int h_sign = he.x < he.y ? -1 : 1;
	const int v_sign = ve.x < ve.y ? -1 : 1;

	const vec2 pixel_size = 1.0 / vec2(params.screen_size);
	const vec2 center = (vec2(p_pixel) + 0.5) * pixel_size;
	const vec3 view_h = compute_view_pos(center + vec2(h_sign, 0) * pixel_size, h_sign < 0 ? h.y : h.z);
	const vec3 view_v = compute_view_pos(center + vec2(0, v_sign) * pixel_size, v_sign < 0 ? v.y : v.z);

	const vec3 h_der = float(h_sign) * (view_h - p_view_pos);
	const vec3 v_der = float(v_sign) * (view_v - p_view_pos);
	vec3 normal = cross(v_der, h_der);
	const float len = length(normal);
	if (!(len > 0.0)) {
		return normalize(-p_view_pos);
	}
	normal /= len;
	// Towards the camera, which sees the surface.
	return dot(normal, p_view_pos) > 0.0 ? -normal : normal;
}

// The distance from the point to what the path tracer's shadow rays see first towards the light, NRD_FP16_MAX when nothing
// is in the way (0 for an untraceable ray: blocked, rt_ray_is_finite(), raytracing_hit_inc.glsl). As
// rt_shadow_visibility(): the ray leaves the surface on the light's side, far enough for the depth's reconstruction error,
// which grows with the distance to the camera, and goes p_distance (to the light). p_closest: the nearest occluder (SIGMA
// needs its distance: NRD's README, "ACCEPT_FIRST_HIT_AND_END_SEARCH ray flag can't be used"), otherwise any (a binary
// mask: the first hit ends the search).
float shadow_occluder_distance(vec3 p_view_pos, vec3 p_view_normal, vec3 p_world_direction, float p_distance, uint p_mask, bool p_closest) {
	const vec3 view_direction = mat3(transpose(mat3(params.view_to_world))) * p_world_direction;
	const vec3 offset = p_view_normal * ((dot(p_view_normal, view_direction) >= 0.0 ? 1.0 : -1.0) * (0.002 + 0.0002 * length(p_view_pos)));
	const vec3 world_origin = (params.view_to_world * vec4(p_view_pos + offset, 1.0)).xyz;
	const float t_max = p_distance - length(offset);
	if (!(t_max > 0.002)) {
		// The surface touches the light: nothing can stand between them.
		return NRD_FP16_MAX;
	}
	if (!rt_ray_is_finite(world_origin, p_world_direction, t_max)) {
		return 0.0;
	}

	rayQueryEXT rq;
	const uint flags = p_closest ? gl_RayFlagsCullFrontFacingTrianglesEXT : SHADOW_RAY_FLAGS;
	rayQueryInitializeEXT(rq, tlas, flags, p_mask, world_origin, 0.001, p_world_direction, t_max - 0.001);
	// The instances that are not opaque (alpha clip) are tested as the path tracer's ray queries test them.
	const uint alpha_hash_seed = rt_alpha_hash_seed(world_origin, p_world_direction, params.frame);
	while (rayQueryProceedEXT(rq)) {
		if (rayQueryGetIntersectionTypeEXT(rq, false) == gl_RayQueryCandidateIntersectionTriangleEXT &&
				ray_query_alpha_test(rayQueryGetIntersectionInstanceCustomIndexEXT(rq, false), rayQueryGetIntersectionPrimitiveIndexEXT(rq, false), rayQueryGetIntersectionBarycentricsEXT(rq, false), alpha_hash_seed)) {
			rayQueryConfirmIntersectionEXT(rq);
		}
	}
	if (rayQueryGetIntersectionTypeEXT(rq, true) == gl_RayQueryCommittedIntersectionNoneEXT) {
		return NRD_FP16_MAX;
	}
	return rayQueryGetIntersectionTEXT(rq, true);
}

// https://www.iryoku.com/next-generation-post-processing-in-call-of-duty-advanced-warfare (as Godot's soft shadows use it).
float interleaved_gradient_noise(vec2 p_pos) {
	const vec3 magic = vec3(0.06711056, 0.00583715, 52.9829189);
	return fract(magic.z * fract(dot(p_pos, magic.xy)));
}

// A direction towards a point of the light's disk, uniform over it: p_tan_radius is tan() of its angular radius. Each frame
// and pixel takes another point (interleaved gradient noise with a golden ratio offset per frame and per light), which
// SIGMA accumulates.
vec3 sample_light_disk(vec3 p_direction, float p_tan_radius, ivec2 p_pixel, uint p_light) {
	if (!(p_tan_radius > 0.0)) {
		return p_direction;
	}
	const vec2 pos = vec2(p_pixel) + vec2(float(params.frame % 64u) * 5.588238, float(p_light) * 3.7);
	const float u = fract(interleaved_gradient_noise(pos) + float(params.frame) * 0.618034);
	const float v = fract(interleaved_gradient_noise(pos.yx + 17.0) + float(params.frame) * 0.7548777);
	const float r = sqrt(u) * p_tan_radius;
	const float phi = 2.0 * PI * v;
	const vec3 up = abs(p_direction.y) < 0.999 ? vec3(0.0, 1.0, 0.0) : vec3(1.0, 0.0, 0.0);
	const vec3 tangent = normalize(cross(up, p_direction));
	const vec3 bitangent = cross(p_direction, tangent);
	return normalize(p_direction + (tangent * cos(phi) + bitangent * sin(phi)) * r);
}

void main() {
	const ivec2 pixel = ivec2(gl_GlobalInvocationID.xy);
	if (any(greaterThanEqual(pixel, params.screen_size))) {
		return;
	}

	const float depth = texelFetch(depth_buffer, pixel, 0).r;
	const bool denoise = params.denoise != 0u;
	// Reverse Z: the far plane (the sky, nothing drawn) is 0.
	if (depth <= 0.0) {
		for (uint i = 0u; i < params.light_count; i++) {
			if (denoise) {
				imageStore(penumbra, ivec3(pixel, int(i)), vec4(NRD_FP16_MAX, params.light_directions[i].w, 0.0, 0.0));
			} else {
				imageStore(shadow_mask, ivec3(pixel, int(i)), vec4(1.0));
			}
		}
		if (denoise) {
			imageStore(normal_roughness, pixel, vec4(0.0, 0.0, 1.0, 1.0));
			imageStore(view_z, pixel, vec4(NRD_SKY_VIEW_Z));
			imageStore(motion_vectors, pixel, vec4(0.0));
		}
		return;
	}

	const vec3 view_pos = compute_view_pos((vec2(pixel) + 0.5) / vec2(params.screen_size), depth);
	vec3 view_normal = texelFetch(normal_roughness_buffer, pixel, 0).xyz * 2.0 - 1.0;
	if (dot(view_normal, view_normal) < 0.01) {
		// Nothing written there (the pre-pass clears to 0): the depth's own slope.
		view_normal = reconstruct_normal(pixel, depth, view_pos);
	} else {
		view_normal = normalize(view_normal);
	}
	const vec3 world_normal = normalize(mat3(params.view_to_world) * view_normal);

	if (denoise) {
		// The guides SIGMA reads: the surface's normal (the geometric one this pass has; roughness does not matter to
		// SIGMA) and its view depth (positive, as the path tracer gives it).
		imageStore(normal_roughness, pixel, vec4(world_normal, 1.0));
		imageStore(view_z, pixel, vec4(-view_pos.z));
		const vec4 clip = params.projection_unjittered * vec4(view_pos, 1.0);
		const vec4 prev_clip = params.reprojection * vec4(view_pos, 1.0);
		imageStore(motion_vectors, pixel, vec4((prev_clip.xy / prev_clip.w - clip.xy / clip.w) * 0.5, 0.0, 0.0));
	}

	const vec3 world_pos = (params.view_to_world * vec4(view_pos, 1.0)).xyz;
	for (uint i = 0u; i < params.light_count; i++) {
		vec3 to_light = params.light_directions[i].xyz;
		float tan_radius = params.light_directions[i].w;
		float light_distance = DIRECTIONAL_DISTANCE;
		const uint ray_mask = params.light_ray_masks[i / 4u][i % 4u];
		// Whether the light reaches the point at all (omni and spot: within its range and its cone).
		bool lit = true;
		const vec4 light_position = params.light_positions[i];
		if (light_position.w > 0.0) {
			const vec3 to_center = light_position.xyz - world_pos;
			const float center_distance = length(to_center);
			to_light = center_distance > 0.0 ? to_center / center_distance : world_normal;
			const vec4 spot = params.light_spots[i];
			lit = center_distance < light_position.w && (spot.w < -1.0 || dot(-to_light, spot.xyz) > spot.w);
			// The rays go to the light's sphere (as the path tracer's: rt_shadow_visibility()), not its center: a fixture
			// around the light does not shadow it.
			const float radius = params.light_directions[i].w;
			light_distance = max(center_distance - radius, 0.0);
			tan_radius = radius / max(center_distance, 0.0001);
		}

		if (denoise) {
			// NRD's README: 0 where the light does not reach (the surface faces away from it, or is out of its range or
			// cone: no shadow to denoise there).
			float distance = 0.0;
			if (lit && dot(world_normal, to_light) > 0.0) {
				distance = shadow_occluder_distance(view_pos, view_normal, sample_light_disk(to_light, tan_radius, pixel, i), light_distance, ray_mask, true);
			}
			// The front end takes the directional form (distance * tan): a local light's (NRD.hlsli, SIGMA_FrontEnd_PackPenumbra(
			// distanceToOccluder, distanceToLight, lightSize) = lightSize * distance / (distanceToLight - distance)) is the
			// same with tan = lightSize / (distanceToLight - distance), lightSize the sphere's diameter.
			float penumbra_tan = tan_radius;
			if (light_position.w > 0.0) {
				penumbra_tan = 2.0 * params.light_directions[i].w / max(light_distance + params.light_directions[i].w - distance, 0.0001);
			}
			imageStore(penumbra, ivec3(pixel, int(i)), vec4(distance, penumbra_tan, 0.0, 0.0));
		} else {
			const float visibility = lit && shadow_occluder_distance(view_pos, view_normal, to_light, light_distance, ray_mask, false) >= NRD_FP16_MAX ? 1.0 : 0.0;
			imageStore(shadow_mask, ivec3(pixel, int(i)), vec4(visibility));
		}
	}
}
