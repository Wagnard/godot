// Light sampling and Next Event Estimation (NEE) for raytracing.
// Requires: raytracing_inc.glsl, brdf_inc.glsl, tlas at binding 1, payload at location 0, bindless_textures[].
// Note: ray_query_alpha_test() still requires GL_EXT_ray_query (the DLSS-RR guides, NRD's occluder distances).

// ============================================================================
// Light Types and Constants
// ============================================================================

#define RT_LIGHT_TYPE_OMNI 0 // Point light with radius (soft shadows)
#define RT_LIGHT_TYPE_DIRECTIONAL 1 // Sun/moon with angular size
#define RT_LIGHT_TYPE_AREA 2 // Rectangle lit on one side (AreaLight3D)
#define RT_LIGHT_TYPE_SPOT 3 // Spot light with cone falloff

// ============================================================================
// Light Data (matches C++ RT_LightData, 128 bytes, std430)
// ============================================================================

struct RTLightData {
	vec3 position; // World pos (omni/spot, an area light's center) or direction (directional).
	uint type; // RT_LIGHT_TYPE_*.
	vec3 emission; // HDR emission color (color * energy).
	float radius; // Light size (omni/spot) or angular radius (directional).
	float attenuation; // Attenuation exponent (2=inverse-square, 1=linear).
	float inv_max_range; // 1/range (-1 = infinite).
	float max_range_squared; // range^2 from the position (0 = infinite); an area light's range starts at its edges.
	float specular_amount; // Godot specular multiplier [0..1].
	float indirect_energy; // Godot indirect energy multiplier.
	float inv_spot_attenuation; // Spot cone softness.
	float cos_spot_angle; // Cosine of spot cone half-angle.
	uint cull_mask; // Layers this light lights (Light3D.light_cull_mask).
	vec3 spot_direction; // The light's -Z (normalized, world space): a spot's cone axis, an area light's lit side, an omni light's with a projector.
	float shadow_opacity; // 0 when the light casts no shadow (no shadow ray), as raster.
	// Directional: world position (w = 1) to the UV of rt_directional_light_projector (raster's projector). Omni and spot
	// with projector_texture: xyz the light's X and Y axes, projector_uv_x.w a spot's cot(spot angle). Area: xyz its X and Y
	// axes, w its width and height.
	vec4 projector_uv_x;
	vec4 projector_uv_y;
	uint projector_enabled;
	uint projector_texture; // The projector (omni, spot) or the area light's texture in bindless_textures (sRGB view), 0 for none.
#ifdef RT_SHADOW_GROUPS
	// Its shadow rays' instance inclusion mask (RTShadowGroups::shadow_ray_masks()): the low byte for every receiver, the
	// next byte added for a SELF_SHADOWING one (rt_light_shadow_mask()).
	uint shadow_ray_masks;
#else
	uint pad1;
#endif
	uint reflected_source;
};

#include "../reflected_source_inc.glsl"

// Light buffer SSBO (binding provided by the including shader via RT_LIGHT_BUFFER_BINDING).
#ifndef RT_LIGHT_BUFFER_BINDING
#define RT_LIGHT_BUFFER_BINDING 13
#endif

layout(set = 0, binding = RT_LIGHT_BUFFER_BINDING, std430) readonly buffer LightBuffer {
	RTLightData rt_lights[];
};

// RenderRaytracing::build_light_grid(): [0] 1 / cell size (float bits), [1] buckets - 1, [2] G, the lights weighed at
// every hit, [3] unused; [4, 4 + G) those lights; [4 + G, 4 + G + buckets] the first entry of each bucket in this buffer
// (the last one ends the previous), then the entries: the lights whose range reaches one of the bucket's cells.
// clang-format off
layout(set = 0, binding = 42, std430) readonly buffer RTLightGrid {
	uint rt_light_grid[];
};
// clang-format on

// Same as _rt_decal_grid_hash() in render_raytracing.cpp, which the light grid shares.
uint rt_light_grid_hash(ivec3 p_cell) {
	return (uint(p_cell.x) * 73856093u) ^ (uint(p_cell.y) * 19349663u) ^ (uint(p_cell.z) * 83492791u);
}

// The projector of the directional light whose projector_enabled is set (white when none): it multiplies the light,
// rgb * a, repeated beyond its size, as raster's directional_light_projector.
layout(set = 0, binding = 38) uniform texture2D rt_directional_light_projector;

vec3 lights_directional_projector(RTLightData light, vec3 hit_pos) {
	if (light.projector_enabled == 0u) {
		return vec3(1.0);
	}
	vec2 uv = vec2(dot(light.projector_uv_x, vec4(hit_pos, 1.0)), dot(light.projector_uv_y, vec4(hit_pos, 1.0)));
	vec4 color = textureLod(sampler2D(rt_directional_light_projector, SAMPLER_LINEAR_WITH_MIPMAPS_REPEAT), uv, 0.0);
	return color.rgb * color.a;
}

// Raster's light_projector_sampler (rendering/textures/light_projectors/filter, no repeat).
layout(set = 0, binding = 45) uniform sampler rt_light_projector_sampler;

// The projector of an omni or spot light (projector_texture, white when none) toward p_dir, the direction from the light's
// position to the point, as raster's light_process_omni() and light_process_spot() map it (scene_forward_lights_inc.glsl,
// through the light's shadow_matrix): rgb * a multiplies the light. Level 0: a ray has no screen derivatives.
vec3 lights_positional_projector(RTLightData p_light, vec3 p_dir) {
	if (p_light.projector_texture == 0u) {
		return vec3(1.0);
	}
	const vec3 local = vec3(dot(p_dir, p_light.projector_uv_x.xyz), dot(p_dir, p_light.projector_uv_y.xyz), -dot(p_dir, p_light.spot_direction));
	vec2 uv;
	if (p_light.type == RT_LIGHT_TYPE_SPOT) {
		// The spot's shadow camera, looking down -Z with a field of view of twice the spot angle, its NDC to [0, 1]
		// (set_light_bias()); the projector rectangle flips v (light_storage.cpp: "flip because shadow is flipped").
		const float w = -local.z >= 0.0 ? max(-local.z, 1e-6) : min(-local.z, -1e-6);
		const vec2 ndc = local.xy * (p_light.projector_uv_x.w / w);
		uv = vec2(ndc.x, -ndc.y) * 0.5 + 0.5;
	} else {
		// The decal atlas holds an omni light's projector as the dual paraboloid copy_to_fb.glsl's MODE_PANORAMA_TO_DP makes
		// of it, the texture read as an equirectangular panorama: the point of that panorama the copy put at the paraboloid
		// texel raster samples for p_dir.
		uv = vec2(fract(atan(-local.x, -local.z) * (0.5 / PI)), acos(clamp(-local.y, -1.0, 1.0)) * (1.0 / PI));
	}
	const vec4 color = textureLod(sampler2D(bindless_textures[nonuniformEXT(p_light.projector_texture)], rt_light_projector_sampler), uv, 0.0);
	return color.rgb * color.a;
}

// ============================================================================
// Unified Cone Sampling (for sphere, directional, spot lights)
// ============================================================================

struct LightSample {
	vec3 cone_axis; // Direction to sample around (normalized).
	float one_minus_cos_theta_max; // 1 minus the cone half-angle's cosine (0.0 = point, 1.0 = hemisphere): the cosine itself rounds a small cone away.
	vec3 emission; // Light radiance.
	float distance_sq; // Squared distance to light (0 = directional).
	float max_distance; // Max shadow ray distance.
};

// Build orthonormal basis from a single direction.
void lights_build_basis(vec3 dir, out vec3 tangent, out vec3 bitangent) {
	vec3 up = abs(dir.z) < 0.999 ? vec3(0.0, 0.0, 1.0) : vec3(1.0, 0.0, 0.0);
	tangent = normalize(cross(up, dir));
	bitangent = cross(dir, tangent);
}

// Transform local direction to world space around axis.
vec3 lights_local_to_world(vec3 local_dir, vec3 axis) {
	vec3 tangent, bitangent;
	lights_build_basis(axis, tangent, bitangent);
	return local_dir.x * tangent + local_dir.y * bitangent + local_dir.z * axis;
}

// Prepare unified cone sample from any light type.
LightSample lights_prepare_sample(vec3 hit_pos, RTLightData light) {
	LightSample s;
	s.emission = light.emission;

	if (light.type == RT_LIGHT_TYPE_DIRECTIONAL) {
		s.cone_axis = -normalize(light.position);
		s.distance_sq = 0.0; // No falloff.
		// 1 - cos(a) = 2 sin^2(a / 2), exact for small angles; 0 for a light without a size: the axis itself, a hard shadow.
		const float sin_half_angle = sin(0.5 * light.radius);
		s.one_minus_cos_theta_max = 2.0 * sin_half_angle * sin_half_angle;
		s.max_distance = 10000.0;
	} else {
		const vec3 to_light = light.position - hit_pos;
		const float dist_sq = dot(to_light, to_light);
		const float inv_dist = inversesqrt(dist_sq + 1e-10);
		s.cone_axis = to_light * inv_dist;
		s.distance_sq = dist_sq;
		// The cone the sphere subtends: 1 - cos(a) = sin^2(a) / (1 + cos(a)).
		const float sin_theta_max = clamp(light.radius * inv_dist, 0.0, 1.0);
		const float sin2_theta_max = sin_theta_max * sin_theta_max;
		s.one_minus_cos_theta_max = sin2_theta_max / (1.0 + sqrt(1.0 - sin2_theta_max));
		s.max_distance = dist_sq * inv_dist + light.radius;
	}

	return s;
}

// Sample a direction within the light's cone.
vec3 lights_sample_cone(LightSample ls, vec2 u, out float pdf) {
	// Uniform in the cone's solid angle; sin^2 = (1 - cos) (1 + cos), without the loss of 1 - cos^2 in a narrow cone.
	float one_minus_cos_theta = u.x * ls.one_minus_cos_theta_max;
	float cos_theta = 1.0 - one_minus_cos_theta;
	float sin_theta = sqrt(max(0.0, one_minus_cos_theta * (2.0 - one_minus_cos_theta)));
	float phi = 2.0 * PI * u.y;

	vec3 local_dir = vec3(sin_theta * cos(phi), sin_theta * sin(phi), cos_theta);
	vec3 L = lights_local_to_world(local_dir, ls.cone_axis);

	float solid_angle = 2.0 * PI * ls.one_minus_cos_theta_max;
	pdf = 1.0 / max(solid_angle, 1e-10);

	return L;
}

// ============================================================================
// Attenuation
// ============================================================================

// Godot-style windowed distance attenuation.
// window = (1 - (d/range)^4)^2, combined with pow(d, -decay).
float lights_get_attenuation(LightSample ls, float inv_max_range, float decay) {
	if (ls.distance_sq <= 0.0) {
		return 1.0; // Directional: no distance attenuation.
	}

	float distance = sqrt(ls.distance_sq);
	// Not clamped to 1, as raster's get_omni_attenuation() (scene_forward_lights_inc.glsl): nearer than 1 m, a light is
	// brighter than at 1 m.
	float atten = pow(max(distance, 0.0001), -decay);

	// Windowed falloff if range is finite (inv_max_range >= 0).
	if (inv_max_range >= 0.0) {
		float nd = distance * inv_max_range;
		nd *= nd;
		nd *= nd; // nd^4
		nd = max(1.0 - nd, 0.0);
		nd *= nd; // nd^2 window
		return atten * nd;
	}

	return atten;
}

// ============================================================================
// Area lights
// ============================================================================

// An area light's rectangle seen from a point: x and y along its axes from the point, z0 < 0 the distance to its plane.
struct LightRect {
	vec2 from;
	vec2 to;
	float z0;
	float solid_angle; // 0 where the light is turned away from the point.
	float attenuation; // Raster's (light_process_area()): from the rectangle's nearest point, without the inverse square the solid angle holds.
};

LightRect lights_area_rect(RTLightData p_light, vec3 p_to_light) {
	LightRect r;
	const vec2 center = vec2(dot(p_to_light, p_light.projector_uv_x.xyz), dot(p_to_light, p_light.projector_uv_y.xyz));
	const vec2 size = vec2(p_light.projector_uv_x.w, p_light.projector_uv_y.w);
	r.from = center - size * 0.5;
	r.to = center + size * 0.5;
	r.z0 = dot(p_to_light, p_light.spot_direction);
	r.solid_angle = 0.0;
	r.attenuation = 0.0;
	if (r.z0 < 0.0) {
		// Two triangles (Van Oosterom and Strackee 1983, "The Solid Angle of a Plane Triangle"): a triple product over a sum, and no
		// difference of nearly equal angles where the light is small or far.
		const vec3 a = vec3(r.from, r.z0);
		const vec3 b = vec3(r.to.x, r.from.y, r.z0);
		const vec3 c = vec3(r.to, r.z0);
		const vec3 d = vec3(r.from.x, r.to.y, r.z0);
		const float la = length(a);
		const float lb = length(b);
		const float lc = length(c);
		const float ld = length(d);
		const float triple = -r.z0 * size.x * size.y;
		const float ac = dot(a, c);
		r.solid_angle = 2.0 * (atan(triple, la * lb * lc + dot(a, b) * lc + dot(b, c) * la + ac * lb) + atan(triple, la * lc * ld + ac * ld + dot(c, d) * la + dot(a, d) * lc));

		const vec3 nearest = vec3(clamp(vec2(0.0), r.from, r.to), r.z0);
		LightSample ls_atten;
		ls_atten.distance_sq = dot(nearest, nearest);
		r.attenuation = lights_get_attenuation(ls_atten, p_light.inv_max_range, p_light.attenuation) * ls_atten.distance_sq;
	}
	return r;
}

// A point of the rectangle (its direction, its distance, its UV in the light's texture) and 1 / its density over the solid
// angle: uniform in the solid angle (Urena, Fajardo and King 2013, "An Area-Preserving Parametrization for Spherical
// Rectangles", as Cycles' area_light_rect_sample() and pbrt-v4's SampleSphericalRectangle()), and uniform on the rectangle
// where it is small, whose angles have no precision left: there both are nearly the same.
vec3 lights_sample_area(RTLightData p_light, LightRect p_rect, vec2 p_u, out float r_distance, out float r_inv_pdf, out vec2 r_uv) {
	const vec2 size = p_rect.to - p_rect.from;
	vec2 point = p_rect.from + p_u * size;
	// The z of the normals of the planes through the point and each edge.
	const vec4 edges = vec4(-p_rect.from.y, p_rect.to.x, p_rect.to.y, -p_rect.from.x);
	const vec4 nz = edges / sqrt(edges * edges + p_rect.z0 * p_rect.z0);
	const bool spherical = p_rect.solid_angle >= 1e-3;
	if (spherical) {
		const float au = p_u.x * p_rect.solid_angle + asin(clamp(-nz.z * nz.w, -1.0, 1.0)) + asin(clamp(-nz.w * nz.x, -1.0, 1.0));
		const float sin_au = sin(au);
		const float fu = (cos(au) * nz.x + nz.z) / (abs(sin_au) > 1e-7 ? sin_au : 1e-7);
		const float cu = clamp((fu > 0.0 ? 1.0 : -1.0) / sqrt(fu * fu + nz.x * nz.x), -1.0, 1.0);
		point.x = clamp(-(cu * p_rect.z0) / max(sqrt(1.0 - cu * cu), 1e-7), p_rect.from.x, p_rect.to.x);
		const float d2 = point.x * point.x + p_rect.z0 * p_rect.z0;
		const float h0 = p_rect.from.y / sqrt(d2 + p_rect.from.y * p_rect.from.y);
		const float h1 = p_rect.to.y / sqrt(d2 + p_rect.to.y * p_rect.to.y);
		const float hv = mix(h0, h1, p_u.y);
		const float hv2 = hv * hv;
		point.y = hv2 < 1.0 - 1e-6 ? clamp(hv * sqrt(d2 / (1.0 - hv2)), p_rect.from.y, p_rect.to.y) : (hv > 0.0 ? p_rect.to.y : p_rect.from.y);
	}
	r_distance = sqrt(dot(point, point) + p_rect.z0 * p_rect.z0);
	r_inv_pdf = spherical ? p_rect.solid_angle : size.x * size.y * -p_rect.z0 / max(r_distance * r_distance * r_distance, 1e-20);
	// As raster's: upright and not mirrored for who faces the light.
	r_uv = vec2(1.0) - (point - p_rect.from) / size;
	return (point.x * p_light.projector_uv_x.xyz + point.y * p_light.projector_uv_y.xyz + p_rect.z0 * p_light.spot_direction) / max(r_distance, 1e-7);
}

// AreaLight3D.area_texture, white when none, rgb * a as raster's fetch_ltc_lod(). Level 0: the points sampled filter it.
vec3 lights_area_texture(RTLightData p_light, vec2 p_uv) {
	if (p_light.projector_texture == 0u) {
		return vec3(1.0);
	}
	const vec4 color = textureLod(sampler2D(bindless_textures[nonuniformEXT(p_light.projector_texture)], SAMPLER_LINEAR_WITH_MIPMAPS_CLAMP), p_uv, 0.0);
	return color.rgb * color.a;
}

// Per-light specular multiplier.
float lights_get_specular_multiplier(float specular_amount, float roughness) {
	if (specular_amount >= 0.0) {
		return specular_amount;
	} else {
		float r3 = roughness * roughness * roughness;
		return mix(0.0, r3, -specular_amount);
	}
}

#include "raytracing_alpha_test_inc.glsl"

#ifdef RT_SHADOW_GROUPS
// rendering/pathtracing/shadow_groups: whether the receiver is SELF_SHADOWING, a parameter of the light evaluation in this
// variant only, so that the others' code is unchanged.
#define RT_SHADOW_RECEIVER_PARAM , bool p_self_shadowing_receiver
#define RT_SHADOW_RECEIVER_ARG , p_self_shadowing_receiver
#define RT_SHADOW_RECEIVER_OF(m_geometry_idx) , ((geometries[m_geometry_idx].flags & FLAG_SELF_SHADOWING) != 0u)

// The instance inclusion mask of p_light's shadow rays from a receiver that is SELF_SHADOWING or not: RT_MASK_SHADOW and
// the shadow groups whose casters it takes (RenderRaytracing::gather_lights()). The traversal skips the other casters
// (DXR spec, TraceRay() InstanceInclusionMask; Vulkan, "Instance Culling").
uint rt_light_shadow_mask(RTLightData p_light, bool p_self_shadowing_receiver) {
	return (p_light.shadow_ray_masks & 0xFFu) | (p_self_shadowing_receiver ? ((p_light.shadow_ray_masks >> 8u) & 0xFFu) : 0u);
}
// Inside a function with RT_SHADOW_RECEIVER_PARAM.
#define RT_LIGHT_SHADOW_MASK(m_light) rt_light_shadow_mask(m_light, p_self_shadowing_receiver)
// The shadow ray functions take that mask in this variant only, so that the others' code is unchanged.
#define RT_SHADOW_MASK_PARAM , uint p_shadow_mask
#define RT_SHADOW_MASK_ARG(m_mask) , m_mask
#define RT_SHADOW_MASK p_shadow_mask
#else
#define RT_SHADOW_RECEIVER_PARAM
#define RT_SHADOW_RECEIVER_ARG
#define RT_SHADOW_RECEIVER_OF(m_geometry_idx)
#define RT_LIGHT_SHADOW_MASK(m_light) RT_MASK_SHADOW
#define RT_SHADOW_MASK_PARAM
#define RT_SHADOW_MASK_ARG(m_mask)
#define RT_SHADOW_MASK RT_MASK_SHADOW
#endif

// ============================================================================
// Shadow Ray (traceRayEXT pipeline)
// ============================================================================

// The shadow ray functions below take p_ray_flags, added to their own: gl_RayFlagsOpaqueEXT from the hits that
// rendering/pathtracing/quality_preset Performance traces without any-hit shaders (rt_performance_ray_flags()), else 0.

// The shadow ray type, in every variant: the second of the two hit SBT records of each material slot
// (SceneShaderRaytracing::hit_sbt_records_per_slot()),
// the sbtRecordOffset added to the instance's record; the stride stays 0, every geometry of a BLAS takes its instance's
// records. That record holds the shadow hit group: hit group 0's any-hit, the generic alpha test (the material's albedo
// alpha, as ray_query_alpha_test()) and, with transparent shadows, the generic transmittance filter, instead of the
// material's own any-hit, and a closest hit that writes the hit's distance, and for a motion ray (rt_motion_trace()) the
// hit's motion; a procedural slot's holds its own hit group, intersection shader included. Outside use_simple_shadows, a
// cut-out with an any-hit of its own (ALPHA_SCISSOR_THRESHOLD, ALPHA_HASH_SCALE) has that any-hit there instead, with the
// same closest hit (SceneShaderRaytracing::PipelineBundle::slot_shadow_groups): its own cut-out decides what the nearest
// occluder is (PT-SHADOW-HIT-GROUPS).
// Through TraceRay, not inline ray queries in the ray generation shader: Intel's D3D12 driver gave non-finite pixels with
// the queries next to the shader's TraceRay calls (INTEL-D3D12-SIMPLE-SHADOWS-DOTS-DIAG, PT-FAST-SHADOWS-SBT-FIXES).
#define RT_SHADOW_RAY_TYPE 1
#ifdef USE_RAY_QUERY_SHADOWS
// use_simple_shadows: the shadow rays take it.
#define RT_SHADOW_SBT_OFFSET RT_SHADOW_RAY_TYPE
#else
// The material's own hit group (record 0).
#define RT_SHADOW_SBT_OFFSET 0
#endif

/// Returns true if nothing p_mask selects blocks the ray.
/// Uses SkipClosestHitShader so only intersection, any_hit (alpha test) and miss are invoked.
/// TerminateOnFirstHit causes early exit on first confirmed opaque hit.
bool lights_trace_shadow_ray_pipeline(vec3 origin, vec3 direction, float max_dist, uint p_mask, uint p_ray_flags) {
	if (!rt_ray_is_finite(origin, direction, max_dist)) {
		return false; // An untraceable ray: blocked (rt_ray_is_finite()).
	}
#if defined(USE_SER)
	hitObjectEXT hitObject;
	hitObjectTraceRayEXT(hitObject, tlas,
			RT_SHADOW_RAY_FLAGS | p_ray_flags | gl_RayFlagsTerminateOnFirstHitEXT | gl_RayFlagsSkipClosestHitShaderEXT,
			p_mask, RT_SHADOW_SBT_OFFSET, 0, 0,
			origin, 0.001, direction, max_dist - 0.001, 0);

	return !(hitObjectIsHitEXT(hitObject));
#else
	// The miss shader ends a shadow ray (visible); an opaque hit calls no miss, and the flag stays clear. Only the raygen
	// traces, and it reads the payload of a path ray before shading its hit.
	payload.packed_bounces_flags = set_shadow_ray(0u);

	traceRayEXT(tlas,
			RT_SHADOW_RAY_FLAGS | p_ray_flags | gl_RayFlagsTerminateOnFirstHitEXT | gl_RayFlagsSkipClosestHitShaderEXT,
			p_mask, RT_SHADOW_SBT_OFFSET, 0, 0,
			origin, 0.001, direction, max_dist - 0.001, 0);

	return is_path_terminated(payload.packed_bounces_flags);
#endif
}

/// Returns true if light is visible.
bool lights_trace_shadow_ray(vec3 origin, vec3 direction, float max_dist, uint p_ray_flags, inout uint rng_state RT_SHADOW_MASK_PARAM) {
	if (!rt_ray_is_finite(origin, direction, max_dist)) {
		return false; // An untraceable ray: blocked (rt_ray_is_finite()).
	}
	// A light within 2 mm of the surface would give the ray an empty interval (tmax below tmin), which Vulkan leaves
	// undefined: it is visible.
	if (!(max_dist > 0.002)) {
		return true;
	}
	// With use_simple_shadows too: its ray type (RT_SHADOW_SBT_OFFSET) runs the generic alpha test.
	return lights_trace_shadow_ray_pipeline(origin, direction, max_dist, RT_SHADOW_MASK, p_ray_flags);
}

#ifdef RT_TRANSPARENT_SHADOWS
// rendering/pathtracing/transparent_shadows: the light that reaches the end of the ray, 0 when an opaque surface blocks
// it, filtered by the shadow rays' copies of the transparent surfaces in between (RT_GEOM_FLAG_TRANSPARENT_SHADOW), whose
// any-hit multiplies the transmittance the payload carries (shadow_transmittance_filter()) and lets the ray go on. The
// copies are not forced opaque and their BLAS has NO_DUPLICATE_ANY_HIT_INVOCATION: each triangle filters it once.
vec3 lights_trace_shadow_transmittance_pipeline(vec3 origin, vec3 direction, float max_dist, uint p_mask, uint p_ray_flags) {
	if (!rt_ray_is_finite(origin, direction, max_dist)) {
		return vec3(0.0); // An untraceable ray: blocked (rt_ray_is_finite()).
	}
	payload.packed_bounces_flags = set_shadow_ray(0u);
	shadow_transmittance_store(payload, vec3(1.0));
#if defined(USE_SER)
	hitObjectEXT hitObject;
	hitObjectTraceRayEXT(hitObject, tlas,
			RT_SHADOW_RAY_FLAGS | p_ray_flags | gl_RayFlagsTerminateOnFirstHitEXT | gl_RayFlagsSkipClosestHitShaderEXT,
			p_mask, RT_SHADOW_SBT_OFFSET, 0, 0,
			origin, 0.001, direction, max_dist - 0.001, 0);

	return hitObjectIsHitEXT(hitObject) ? vec3(0.0) : shadow_transmittance_load(payload);
#else
	traceRayEXT(tlas,
			RT_SHADOW_RAY_FLAGS | p_ray_flags | gl_RayFlagsTerminateOnFirstHitEXT | gl_RayFlagsSkipClosestHitShaderEXT,
			p_mask, RT_SHADOW_SBT_OFFSET, 0, 0,
			origin, 0.001, direction, max_dist - 0.001, 0);

	return is_path_terminated(payload.packed_bounces_flags) ? shadow_transmittance_load(payload) : vec3(0.0);
#endif
}

vec3 lights_trace_shadow_transmittance(vec3 origin, vec3 direction, float max_dist, uint p_ray_flags, inout uint rng_state RT_SHADOW_MASK_PARAM) {
	if (!rt_ray_is_finite(origin, direction, max_dist)) {
		return vec3(0.0); // An untraceable ray: blocked (rt_ray_is_finite()).
	}
	if (!(max_dist > 0.002)) {
		return vec3(1.0);
	}
	// With use_simple_shadows too: hit group 0's any-hit filters the transparent copies by their albedo for any material.
	return lights_trace_shadow_transmittance_pipeline(origin, direction, max_dist, RT_SHADOW_MASK, p_ray_flags);
}
#endif

// ============================================================================
// Next Event Estimation (NEE) - Direct Light Sampling
// ============================================================================

// Live state: the functions below are inlined in the raygen's path loops, between its trace calls. Each has one exit and
// assigns its locals where it declares them. With early returns, Mesa's SPIR-V to DXIL compiler (D3D12) runs a
// function's tail on every path (if-conversion) and reads the variables that tail assigns on the paths that returned
// first: there, their value from the previous bounce, which it then carries around the bounce and sample loops, live
// across every trace call of the raygen (PT-LIVE-STATE-FIXES: 40 to 48 bytes per thread at each call, light_select_pdf,
// L, shadow_dist and the functions' own results among them; Vulkan's SPIR-V had none of it). NVIDIA, "Best Practices for
// Using NVIDIA RTX Ray Tracing (Updated)", Hit shading > General tips: "Minimize live state across ray-trace calls".

#ifdef RT_TRANSPARENT_SHADOWS
#define RT_SHADOW_VISIBILITY vec3
#define RT_SHADOW_BLOCKED(m_visibility) all(lessThanEqual(m_visibility, vec3(0.0)))

// The light reaching the point, through the transparent surfaces in between (rendering/pathtracing/transparent_shadows):
// no shadow ray for a light without shadows, and its shadow opacity, as raster.
vec3 lights_shadow_visibility(RTLightData p_light, vec3 p_origin, vec3 p_direction, float p_max_dist, uint p_ray_flags, inout uint rng_state RT_SHADOW_RECEIVER_PARAM) {
	if (p_light.shadow_opacity <= 0.0) {
		return vec3(1.0);
	}
	return mix(vec3(1.0), lights_trace_shadow_transmittance(p_origin, p_direction, p_max_dist, p_ray_flags, rng_state RT_SHADOW_MASK_ARG(RT_LIGHT_SHADOW_MASK(p_light))), p_light.shadow_opacity);
}
#else
#define RT_SHADOW_VISIBILITY float
#define RT_SHADOW_BLOCKED(m_visibility) (m_visibility <= 0.0)

// The light reaching the point: no shadow ray for a light without shadows, and its shadow opacity, as raster.
float lights_shadow_visibility(RTLightData p_light, vec3 p_origin, vec3 p_direction, float p_max_dist, uint p_ray_flags, inout uint rng_state RT_SHADOW_RECEIVER_PARAM) {
	if (p_light.shadow_opacity <= 0.0) {
		return 1.0;
	}
	return lights_trace_shadow_ray(p_origin, p_direction, p_max_dist, p_ray_flags, rng_state RT_SHADOW_MASK_ARG(RT_LIGHT_SHADOW_MASK(p_light))) ? 1.0 : 1.0 - p_light.shadow_opacity;
}
#endif

// BACKLIGHT as raster's light_compute() adds it: light_color * (1 / PI - diffuse_brdf_NL) * backlight, times the
// diffuse albedo raster multiplies all its diffuse light by.
vec3 lights_backlight_term(vec3 p_brdf_diffuse, MaterialProperties p_material, vec3 p_backlight) {
	vec3 diffuse_reflectance = baseColorToDiffuseReflectance(p_material.baseColor, p_material.metalness);
	return max(diffuse_reflectance * ONE_OVER_PI - p_brdf_diffuse, vec3(0.0)) * p_backlight;
}

// Whether a light behind the shading normal can light the surface: through BACKLIGHT (m_backlight), and in the
// rendering/pathtracing/raster_brdf variant through the wrap and toon modes too (godotShadesBackfacingLight()). Their shadow
// ray still leaves from the front: the surface shadows such a light as raster's shadow map does.
#ifdef RT_RASTER_BRDF
#define RT_LIT_FROM_BEHIND(m_backlight, m_material) ((m_backlight) || godotShadesBackfacingLight(m_material))
#else
#define RT_LIT_FROM_BEHIND(m_backlight, m_material) m_backlight
#endif

// Whether a direction toward a light leaves above the surface: above the shading normal's horizon, and above that of the normal
// its normal map leans from (p_horizon_normal; p_N itself where that one is not known, HIT_FLAG_NORMAL_FROM_GEOMETRY). A normal
// map turns the shading, it opens no way through the surface: a light below the second horizon lit a wall or a ground without
// thickness through its back, and on a closed object its shadow ray always met the far side. As the sky's light
// (rt_environment_nee()) and the bounces (evalIndirectCombinedBRDF()) already had it, and as Cycles' bsdf_eval(): the
// interpolated normal, not the triangle's, whose horizon would show the facets of a smooth mesh at the shadow's edge.
bool lights_above_horizon(vec3 p_horizon_normal, vec3 p_N, vec3 p_L) {
	return dot(p_N, p_L) > 0.0 && dot(p_horizon_normal, p_L) > 0.0;
}

// The weight a light is picked by (resampled importance sampling, below): its unshadowed contribution at the point,
// estimated from the light's center (luminance of the emission, distance attenuation, spot cone, cosine). It is 0 only
// where the light cannot light the point (other layers, out of range, the whole light outside the spot cone, behind a
// surface without BACKLIGHT), so the estimate stays unbiased; elsewhere a floor on the cosine keeps it above 0 where a
// light with a size can still reach the point while its center cannot.
float lights_target_weight(RTLightData p_light, vec3 p_hit_pos, vec3 p_N, bool p_has_backlight, bool p_is_indirect, uint p_layer_mask) {
	// One exit, every local assigned where it is declared (live state, below).
	float result = 0.0;
	bool lit = (p_light.cull_mask & p_layer_mask) != 0u;
	// A negative light (Light3D.light_negative) takes light away: weighted by its magnitude.
	float weight = abs(dot(p_light.emission, vec3(0.2126, 0.7152, 0.0722))) * (p_is_indirect ? p_light.indirect_energy : 1.0);
	vec3 L = vec3(0.0, 0.0, 1.0);
	float sin_size = 0.0;
	if (!lit) {
		// Another layer.
	} else if (p_light.type == RT_LIGHT_TYPE_DIRECTIONAL) {
		L = -normalize(p_light.position);
		sin_size = sin(p_light.radius);
	} else if (p_light.type == RT_LIGHT_TYPE_AREA) {
		const vec3 to_light = p_light.position - p_hit_pos;
		L = to_light / max(length(to_light), 0.0001);
		sin_size = 1.0;
		// Out of range of every point of the rectangle (max_range_squared is from its center), or every corner behind the surface:
		// a weight of 0 whatever its solid angle, which is not computed then (four lengths and two atan per candidate).
		const float highest = dot(p_N, to_light) + 0.5 * (abs(dot(p_N, p_light.projector_uv_x.xyz)) * p_light.projector_uv_x.w + abs(dot(p_N, p_light.projector_uv_y.xyz)) * p_light.projector_uv_y.w);
		lit = dot(to_light, to_light) <= p_light.max_range_squared && (p_has_backlight || highest > 0.0);
		if (lit) {
			// Turned away from the point, or out of range of the rectangle's nearest point: a weight of 0 too.
			const LightRect rect = lights_area_rect(p_light, to_light);
			weight *= rect.solid_angle * rect.attenuation;
			lit = weight > 0.0;
		}
	} else {
		vec3 to_light = p_light.position - p_hit_pos;
		float dist_sq = dot(to_light, to_light);
		if (p_light.max_range_squared != 0.0 && dist_sq > p_light.max_range_squared) {
			lit = false;
		} else {
			float dist = sqrt(dist_sq);
			L = to_light / max(dist, 0.0001);
			sin_size = p_light.radius > 0.01 ? clamp(p_light.radius / max(dist, 0.0001), 0.0, 1.0) : 0.0;
			LightSample ls_atten;
			ls_atten.distance_sq = dist_sq;
			weight *= lights_get_attenuation(ls_atten, p_light.inv_max_range, p_light.attenuation);
			if (p_light.type == RT_LIGHT_TYPE_SPOT) {
				float scos = dot(-L, p_light.spot_direction);
				if (sin_size == 0.0) {
					if (scos <= p_light.cos_spot_angle) {
						lit = false;
					} else {
						float spot_rim = max(1e-4, (1.0 - scos) / (1.0 - p_light.cos_spot_angle));
						weight *= 1.0 - pow(spot_rim, p_light.inv_spot_attenuation);
					}
				} else if (acos(clamp(scos, -1.0, 1.0)) - asin(sin_size) >= acos(p_light.cos_spot_angle)) {
					lit = false; // Every point of the sphere is outside the cone.
				}
			}
		}
	}
	if (lit) {
		float cos_theta = dot(p_N, L);
		if (p_has_backlight) {
			result = weight * max(abs(cos_theta), 0.05);
		} else if (!(sin_size == 0.0 && cos_theta <= 0.0)) {
			result = weight * max(cos_theta, 0.05);
		}
	}
	return result;
}

vec3 lights_evaluate_light(RTLightData light, vec3 hit_pos, vec3 hit_pos_back, vec3 geometry_normal, vec3 horizon_normal, vec3 N, vec3 V, MaterialProperties material, vec3 backlight, bool specular_disabled, inout uint rng_state, bool is_indirect_bounce, uint p_shadow_ray_flags RT_SHADOW_RECEIVER_PARAM NRD_SPECULAR_PARAM NRD_SHADOW_RAY_PARAM);

// Evaluate direct lighting using NEE: one light, picked among those that can light the point in proportion to
// lights_target_weight() (resampled importance sampling with each of them as a candidate: Talbot et al. 2005, "Importance
// Resampling for Global Illumination"; Bitterli et al. 2020, "Spatiotemporal reservoir resampling", section 3), and one
// shadow ray toward it. The estimate f(y) * sum(w) / w(y) is unbiased: the weight is above 0 wherever the light's
// contribution can be (measured: the mean matches every light summed, each with its shadow ray, within the noise). Without
// rendering/pathtracing/light_sampling_ris (RT_PARAM_FLAG_LIGHT_SAMPLING_RIS), the light is picked uniformly among those
// in range, as before: a strong light among many weak ones is then sampled now and then, and its light is noise (and
// that choice came out 0.6 % darker than every light summed on a sunlit wall, a cause not looked into).
// A light behind the surface reaches it only through BACKLIGHT, and its shadow ray then leaves from hit_pos_back, on
// that side of the surface. With NRD, r_specular: the part of the returned light the specular lobe reflects; p_skip_light
// is left out of the choice (SIGMA's sun, lit apart at a primary hit: the choice among the others estimates their sum,
// unbiased as before); with NRD_DIRECT_LIGHT, r_shadow_ray: the sampled light's shadow ray (lights_evaluate_light()), 0
// when none was picked.
vec3 lights_evaluate_direct_lighting(
		vec3 hit_pos,
		vec3 hit_pos_back,
		vec3 geometry_normal,
		vec3 horizon_normal,
		vec3 N,
		vec3 V,
		MaterialProperties material,
		vec3 backlight,
		bool specular_disabled,
		inout uint rng_state,
		bool is_indirect_bounce,
		uint light_count,
		uint layer_mask,
		uint p_shadow_ray_flags RT_SHADOW_RECEIVER_PARAM NRD_DIRECT_LIGHTING_PARAMS NRD_SHADOW_RAY_PARAM) {
#ifdef NRD_ENABLED
	r_specular = vec3(0.0);
#endif
#ifdef NRD_DIRECT_LIGHT
	r_shadow_ray = vec4(0.0);
#endif
	// Wrap and toon materials take lights behind the shading normal too: weighed as for BACKLIGHT, so that the light choice
	// stays unbiased.
	bool has_backlight = RT_LIT_FROM_BEHIND(any(greaterThan(backlight, vec3(0.0))), material);

	// One exit, every local assigned where it is declared (live state, above).
	vec3 light = vec3(0.0);
	uint selected_idx = 0u;
	float light_select_pdf = 0.0; // The probability the light was picked with; 0: none was.
	if (light_count == 0u) {
		// No light.
	} else if ((uint(get_rt_param(RT_PARAM_FLAGS)) & RT_PARAM_FLAG_LIGHT_SAMPLING_RIS) != 0u) {
		// One reservoir (weighted reservoir sampling, Bitterli et al. 2020, algorithm 2; one random number per candidate)
		// over the lights that can light the point (RenderRaytracing::build_light_grid()): the global ones, then those of
		// its cell's bucket. Any other light weighs 0 here, so the choice is the one over every light, at every bounce, for
		// the cost of the few lights of a cell: every light at every bounce without the grid cost 3 ms more with 64 lights
		// at 3 bounces (godot3d's Drowned Ossuary), with it 1 ms less than the uniform choice below.
		// The cell is looked up even when every light is global (a sun alone, every bucket empty): skipping it gained nothing
		// measurable (RTX 5070, 1440p, 1 sample, 2026-12-17).
		const ivec3 cell = ivec3(floor(hit_pos * uintBitsToFloat(rt_light_grid[0])));
		const uint global_count = rt_light_grid[2];
		const uint bucket = 4u + global_count + (rt_light_grid_hash(cell) & rt_light_grid[1]);
		const uint bucket_start = rt_light_grid[bucket];
		const uint candidates = global_count + rt_light_grid[bucket + 1u] - bucket_start;
		float weight_sum = 0.0;
		float selected_weight = 0.0;
		for (uint i = 0u; i < candidates; i++) {
			uint idx = i < global_count ? rt_light_grid[4u + i] : rt_light_grid[bucket_start + i - global_count];
#ifdef NRD_ENABLED
			if (idx == p_skip_light) {
				continue;
			}
#endif
			float w = lights_target_weight(rt_lights[idx], hit_pos, N, has_backlight, is_indirect_bounce, layer_mask);
			if (w <= 0.0) {
				continue;
			}
			weight_sum += w;
			if (rand(rng_state) * weight_sum < w) {
				selected_idx = idx;
				selected_weight = w;
			}
		}
		if (selected_weight > 0.0) {
			light_select_pdf = selected_weight / weight_sum;
		}
	} else {
		// rendering/pathtracing/light_sampling_ris off (for comparison): k lights drawn uniformly, one of those in range
		// kept uniformly, the count of lights in range estimated from the draws.
		const uint k = min(16u, light_count);
		uint valid_found = 0u;
		for (uint i = 0u; i < k; i++) {
			uint idx = min(uint(rand(rng_state) * float(light_count)), light_count - 1u);
#ifdef NRD_ENABLED
			// Drawn but left out: the count of the others in range is still estimated over all the draws.
			if (idx == p_skip_light) {
				continue;
			}
#endif
			RTLightData test_light = rt_lights[idx];

			// Range check for positional lights; a light lights only the layers of its cull mask.
			bool is_positional = test_light.type != RT_LIGHT_TYPE_DIRECTIONAL;
			bool is_valid = !is_positional;
			if ((test_light.cull_mask & layer_mask) == 0u) {
				continue;
			}
			if (!is_valid) {
				vec3 to_l = test_light.position - hit_pos;
				float d2 = dot(to_l, to_l);
				is_valid = (test_light.max_range_squared == 0.0 || d2 <= test_light.max_range_squared);
			}

			if (is_valid) {
				valid_found++;
				if (rand(rng_state) < 1.0 / float(valid_found)) {
					selected_idx = idx;
				}
			}
		}
		if (valid_found > 0u) {
			light_select_pdf = 1.0 / max(float(light_count) * (float(valid_found) / float(k)), 1.0);
		}
	}

	if (light_select_pdf > 0.0) {
#ifdef NRD_ENABLED
		light = lights_evaluate_light(rt_lights[selected_idx], hit_pos, hit_pos_back, geometry_normal, horizon_normal, N, V, material, backlight, specular_disabled, rng_state, is_indirect_bounce, p_shadow_ray_flags RT_SHADOW_RECEIVER_ARG, r_specular NRD_SHADOW_RAY_ARG);
		r_specular /= max(light_select_pdf, 1e-10);
		light /= max(light_select_pdf, 1e-10);
#else
		light = lights_evaluate_light(rt_lights[selected_idx], hit_pos, hit_pos_back, geometry_normal, horizon_normal, N, V, material, backlight, specular_disabled, rng_state, is_indirect_bounce, p_shadow_ray_flags RT_SHADOW_RECEIVER_ARG) / max(light_select_pdf, 1e-10);
#endif
	}
	return light;
}

// The light one light brings to the point, before the probability of having picked it: one shadow ray toward it.
// With NRD, r_specular: the part of it the specular lobe reflects; with NRD_DIRECT_LIGHT, r_shadow_ray: the shadow ray's
// direction and length (NRD_MISS_HIT_T for a directional light that reaches the point), the length negative when the ray is
// blocked; the distance to the light where an omni or spot light's sample is below the horizon (no ray); 0 where
// nothing else was traced. NRD's direct light signal takes its hit distance from it: the distance to the light, or to the nearest
// occluder (shade_and_bounce(): NRD's README, "Other": "For direct lighting a distance to an occluder or a light source is
// needed"). The occluder search is not here: this function is inlined at every bounce.
vec3 lights_evaluate_light(
		RTLightData light,
		vec3 hit_pos,
		vec3 hit_pos_back,
		vec3 geometry_normal,
		vec3 horizon_normal,
		vec3 N,
		vec3 V,
		MaterialProperties material,
		vec3 backlight,
		bool specular_disabled,
		inout uint rng_state,
		bool is_indirect_bounce, uint p_shadow_ray_flags RT_SHADOW_RECEIVER_PARAM NRD_SPECULAR_PARAM NRD_SHADOW_RAY_PARAM) {
#ifdef NRD_ENABLED
	r_specular = vec3(0.0);
#endif
#ifdef NRD_DIRECT_LIGHT
	r_shadow_ray = vec4(0.0);
#endif
	bool has_backlight = any(greaterThan(backlight, vec3(0.0)));
	vec2 u = rand2(rng_state);

	// One exit, every local assigned where it is declared (live state, above).
	vec3 result = vec3(0.0);
	vec3 L = vec3(0.0, 0.0, 1.0);
	float shadow_dist = 0.0; // The shadow ray's length.
	float atten = 1.0; // Distance attenuation and spot cone (positional lights), times 1 / the sample's density (area).
	vec3 projector = vec3(0.0);
	bool lit = false; // Whether the light can reach the point before its shadow ray.

	// === POSITIONAL LIGHT PATH (omni + spot) ===
	if (light.type == RT_LIGHT_TYPE_OMNI || light.type == RT_LIGHT_TYPE_SPOT) {
		vec3 to_light = light.position - hit_pos;
		float dist_sq = dot(to_light, to_light);

		// Early out: outside max range.
		if (!(light.max_range_squared != 0.0 && dist_sq > light.max_range_squared)) {
			float dist = sqrt(dist_sq);

			if (light.radius <= 0.01) {
				// True point light: exact direction.
				L = to_light / max(dist, 0.0001);
				shadow_dist = dist;
			} else {
				// Sphere light: cone sampling for soft shadows.
				LightSample ls = lights_prepare_sample(hit_pos, light);
				float light_pdf = 0.0;
				L = lights_sample_cone(ls, u, light_pdf);
				float t_center = dot(to_light, L);
				vec3 perp = to_light - t_center * L;
				float perp_sq = dot(perp, perp);
				float dt = sqrt(max(0.0, light.radius * light.radius - perp_sq));
				shadow_dist = max(0.0, t_center - dt);
			}

			// Below the horizon, the point sampled on the light brings nothing: no shadow ray.
			float spot_atten = 1.0;
			lit = RT_LIT_FROM_BEHIND(has_backlight, material) || lights_above_horizon(horizon_normal, N, L);
#ifdef NRD_DIRECT_LIGHT
			if (!lit) {
				r_shadow_ray = vec4(L, shadow_dist); // The distance to the light is still this sample's hit distance.
			}
#endif
			// Spot cone early-out.
			if (light.type == RT_LIGHT_TYPE_SPOT && lit) {
				float scos = dot(-L, light.spot_direction);
				if (scos <= light.cos_spot_angle) {
					lit = false;
				} else {
					float spot_rim = max(1e-4, (1.0 - scos) / (1.0 - light.cos_spot_angle));
					spot_atten = 1.0 - pow(spot_rim, light.inv_spot_attenuation);
				}
			}

			if (lit) {
				// From the light's center, as raster (a light with a size keeps a sharp projection); before the shadow ray,
				// which has nothing to find where the projector is black.
				projector = lights_positional_projector(light, -to_light / max(dist, 0.0001));
				lit = !all(lessThanEqual(projector, vec3(0.0)));

				// Distance attenuation.
				LightSample ls_atten;
				ls_atten.distance_sq = dist_sq;
				atten = lights_get_attenuation(ls_atten, light.inv_max_range, light.attenuation) * spot_atten;
			}
		}
	}
	// === RECTANGLE LIGHT PATH (area) ===
	else if (light.type == RT_LIGHT_TYPE_AREA) {
		const LightRect rect = lights_area_rect(light, light.position - hit_pos);
		if (rect.solid_angle > 0.0 && rect.attenuation > 0.0) {
			float inv_pdf = 0.0;
			vec2 uv = vec2(0.0);
			L = lights_sample_area(light, rect, u, shadow_dist, inv_pdf, uv);
			atten = rect.attenuation * inv_pdf;
			if (RT_LIT_FROM_BEHIND(has_backlight, material) || lights_above_horizon(horizon_normal, N, L)) {
				projector = lights_area_texture(light, uv);
				lit = !all(lessThanEqual(projector, vec3(0.0)));
			}
#ifdef NRD_DIRECT_LIGHT
			if (!lit) {
				r_shadow_ray = vec4(L, shadow_dist); // As above.
			}
#endif
		}
	}
	// === CONE LIGHT PATH (directional) ===
	else {
		LightSample ls = lights_prepare_sample(hit_pos, light);
		float light_pdf = 0.0;
		L = lights_sample_cone(ls, u, light_pdf);
		shadow_dist = ls.max_distance;

		if (RT_LIT_FROM_BEHIND(has_backlight, material) || lights_above_horizon(horizon_normal, N, L)) {
			// Before the shadow ray: where the projector is black (a cloud's full shadow) there is nothing to trace.
			projector = lights_directional_projector(light, hit_pos);
			lit = !all(lessThanEqual(projector, vec3(0.0)));
		}
	}

	if (lit) {
		const bool positional = light.type != RT_LIGHT_TYPE_DIRECTIONAL;
		bool through = has_backlight && dot(geometry_normal, L) < 0.0;
		RT_SHADOW_VISIBILITY visibility = lights_shadow_visibility(light, through ? hit_pos_back : hit_pos, L, shadow_dist, p_shadow_ray_flags, rng_state RT_SHADOW_RECEIVER_ARG);
#ifdef NRD_DIRECT_LIGHT
		// A directional light reached: NRD_MISS_HIT_T.
		r_shadow_ray = vec4(L, RT_SHADOW_BLOCKED(visibility) ? -shadow_dist : (positional ? shadow_dist : NRD_MISS_HIT_T));
#endif
		if (!RT_SHADOW_BLOCKED(visibility)) {
			// Evaluate BRDF (diffuse + specular separately for specular_amount control).
			vec3 brdf_diffuse = vec3(0.0);
			vec3 brdf_specular = vec3(0.0);
			evalCombinedBRDFSeparate(N, L, V, material, brdf_diffuse, brdf_specular);

			float spec_mul = specular_disabled ? 0.0 : lights_get_specular_multiplier(light.specular_amount, material.roughness);
			if (light.reflected_source != 0u && !is_indirect_bounce) {
				spec_mul *= 1.0 - reflected_source_weight(material.roughness);
			}
			vec3 brdf_value = brdf_diffuse + brdf_specular * spec_mul;
			if (has_backlight) {
				brdf_value += lights_backlight_term(brdf_diffuse, material, backlight);
			}

			float indirect_mul = is_indirect_bounce ? light.indirect_energy : 1.0;

			// NdotL is already included in brdf_value (evalLambertian/evalMicrofacet bake it in). A directional light has no
			// distance attenuation: its factor is left out, not multiplied by 1, so its light is the same float as before.
			if (positional) {
#ifdef NRD_ENABLED
				r_specular = brdf_specular * spec_mul * light.emission * projector * atten * indirect_mul * visibility;
#endif
				result = brdf_value * light.emission * projector * atten * indirect_mul * visibility;
			} else {
#ifdef NRD_ENABLED
				r_specular = brdf_specular * spec_mul * light.emission * projector * indirect_mul * visibility;
#endif
				result = brdf_value * light.emission * projector * indirect_mul * visibility;
			}
		}
	}
	return result;
}

#if defined(NRD_ENABLED) && defined(RT_STAGE_RAYGEN)
// SIGMA's sun (RenderRaytracing::update_uniform_set()): its index in rt_lights, NRD_NO_LIGHT when none.
uint nrd_sigma_sun_index() {
	return ((uint(get_rt_param(RT_PARAM_FLAGS)) >> RT_PARAM_FLAG_NRD_SUN_SHIFT) & RT_PARAM_FLAG_NRD_SUN_MASK) - 1u;
}

// The distance to the nearest opaque occluder along a ray toward a light, as NRD's README asks of SIGMA's input ("Distance
// to occluder (SIGMA)": cast from the point toward the light, and "ACCEPT_FIRST_HIT_AND_END_SEARCH ray flag can't be used",
// so the search runs to the nearest hit) and of the direct light signal's hit distance: no TerminateOnFirstHit. Through
// the shadow ray type (RT_SHADOW_RAY_TYPE): cut-outs through the generic alpha test or their own any-hit, procedural
// geometry through its own hit group. With SER, the hit object's distance (hitObjectGetRayTMaxEXT(), no shader
// executed); without, the shadow hit group's closest hit writes it into the payload, and the miss shader ends a shadow
// ray at once. 0 when nothing is hit.
float nrd_sigma_occluder_distance(vec3 p_origin, vec3 p_direction, float p_max_dist RT_SHADOW_MASK_PARAM) {
	if (!rt_ray_is_finite(p_origin, p_direction, p_max_dist) || !(p_max_dist > 0.002)) {
		return 0.0; // Untraceable or empty (tmin 0.001 must not exceed tmax): an occluder at the point.
	}
	// A shadow ray for the miss shader and, with transparent shadows, for the any-hit (the copies filter it, as
	// the shadow rays' own). With SER no miss runs and the payload is written only where the any-hit reads it, as
	// lights_trace_shadow_ray_pipeline() / lights_trace_shadow_transmittance_pipeline() do (PT-VK-SER-PAYLOAD-WA: NVIDIA's
	// Vulkan driver can hand the raygen's own payload writes back after a later call).
#if !defined(USE_SER) || defined(RT_TRANSPARENT_SHADOWS)
	payload.packed_bounces_flags = set_shadow_ray(0u);
#endif
#ifdef RT_TRANSPARENT_SHADOWS
	shadow_transmittance_store(payload, vec3(1.0));
#endif
#if defined(USE_SER)
	hitObjectEXT hit_object;
	hitObjectTraceRayEXT(hit_object, tlas, RT_SHADOW_RAY_FLAGS, RT_SHADOW_MASK, RT_SHADOW_RAY_TYPE, 0, 0, p_origin, 0.001, p_direction, p_max_dist - 0.001, 0);
	return hitObjectIsHitEXT(hit_object) ? hitObjectGetRayTMaxEXT(hit_object) : 0.0;
#else
	traceRayEXT(tlas, RT_SHADOW_RAY_FLAGS, RT_SHADOW_MASK, RT_SHADOW_RAY_TYPE, 0, 0, p_origin, 0.001, p_direction, p_max_dist - 0.001, 0);
	return is_path_terminated(payload.packed_bounces_flags) ? 0.0 : payload.hit_t;
#endif
}

// SIGMA's sun at a camera path's primary hit, lit apart from the other lights (NRD's README: "SIGMA - per-light shadow-only
// denoiser"): one direction in its cone, as lights_evaluate_light() takes it, and one shadow ray along it, as
// lights_shadow_visibility() traces it, its opacity apart. r_shadowable: the light its shadow can take, without that
// shadow (raytracing_nrd_composite.glsl multiplies it by SIGMA's denoised shadow). r_occluder_t: SIGMA's distance to the
// occluder ("NoL <= 0 - 0", "hit - hit distance", "miss - >= NRD_FP16_MAX"); where the light has no size the penumbra is 0
// whatever the distance (SIGMA_FrontEnd_PackPenumbra()), so no search for it. Returned, r_specular its specular part: what
// the shadow cannot take (shadow_opacity below 1), into the lobes as the other lights' light.
// Through transparent surfaces (rendering/pathtracing/transparent_shadows) the sun counts as reached, their transmittance
// stays in r_shadowable: SIGMA denoises the opaque occluders' shadow only.
vec3 lights_evaluate_sigma_sun(
		RTLightData light,
		vec3 hit_pos,
		vec3 hit_pos_back,
		vec3 geometry_normal,
		vec3 horizon_normal,
		vec3 N,
		vec3 V,
		MaterialProperties material,
		vec3 backlight,
		bool specular_disabled,
		inout uint rng_state RT_SHADOW_RECEIVER_PARAM,
		out vec3 r_specular,
		out vec3 r_shadowable,
		out float r_occluder_t) {
	r_specular = vec3(0.0);
	r_shadowable = vec3(0.0);
	r_occluder_t = 0.0;
	bool has_backlight = any(greaterThan(backlight, vec3(0.0)));
	vec2 u = rand2(rng_state);

	// One exit, every local assigned where it is declared (live state, NEE above).
	vec3 result = vec3(0.0);
	LightSample ls = lights_prepare_sample(hit_pos, light);
	float light_pdf = 0.0;
	vec3 L = lights_sample_cone(ls, u, light_pdf);
	vec3 projector = vec3(0.0);
	bool lit = false;
	if (RT_LIT_FROM_BEHIND(has_backlight, material) || lights_above_horizon(horizon_normal, N, L)) {
		projector = lights_directional_projector(light, hit_pos);
		lit = !all(lessThanEqual(projector, vec3(0.0)));
		if (!lit) {
			r_occluder_t = NRD_MISS_HIT_T; // No light to shadow.
		}
	}

	if (lit) {
		vec3 brdf_diffuse = vec3(0.0);
		vec3 brdf_specular = vec3(0.0);
		evalCombinedBRDFSeparate(N, L, V, material, brdf_diffuse, brdf_specular);
		float spec_mul = specular_disabled ? 0.0 : lights_get_specular_multiplier(light.specular_amount, material.roughness);
		vec3 brdf_value = brdf_diffuse + brdf_specular * spec_mul;
		if (has_backlight) {
			brdf_value += lights_backlight_term(brdf_diffuse, material, backlight);
		}
		const vec3 light_value = brdf_value * light.emission * projector;
		const vec3 specular_value = brdf_specular * spec_mul * light.emission * projector;

		bool through = has_backlight && dot(geometry_normal, L) < 0.0;
		const vec3 origin = through ? hit_pos_back : hit_pos;
		// A primary hit: its shadow keeps the cut-outs, Performance preset or not (no ray flags added).
#ifdef RT_TRANSPARENT_SHADOWS
		vec3 transmittance = lights_trace_shadow_transmittance(origin, L, ls.max_distance, 0u, rng_state RT_SHADOW_MASK_ARG(RT_LIGHT_SHADOW_MASK(light)));
#else
		bool visible = lights_trace_shadow_ray(origin, L, ls.max_distance, 0u, rng_state RT_SHADOW_MASK_ARG(RT_LIGHT_SHADOW_MASK(light)));
		const vec3 transmittance = vec3(visible ? 1.0 : 0.0);
#endif

		const float opacity = light.shadow_opacity;
		if (all(lessThanEqual(transmittance, vec3(0.0)))) {
			r_shadowable = light_value * opacity;
			r_occluder_t = light.radius > 0.0 ? nrd_sigma_occluder_distance(origin, L, ls.max_distance RT_SHADOW_MASK_ARG(RT_LIGHT_SHADOW_MASK(light))) : 1.0;
		} else {
			r_shadowable = light_value * opacity * transmittance;
			r_occluder_t = NRD_MISS_HIT_T;
		}
		r_specular = specular_value * (1.0 - opacity);
		result = light_value * (1.0 - opacity);
	}
	return result;
}
#endif
