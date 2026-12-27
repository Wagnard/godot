// Shading of a path's hits, in the raygen. The closest hit only evaluates the material into the payload (hit_pack());
// the light, the next direction and the path's state stay here. NVIDIA, "Best Practices for Using NVIDIA RTX Ray Tracing
// (Updated)", Hit shading: "Consider moving common code outside of hit and miss shaders", "Minimize live state across
// ray-trace calls", "Keep the ray payload small".
//
// Required includes (before this file):
//   raytracing_inc.glsl, brdf_inc.glsl, raytracing_hit_inc.glsl, raytracing_lights_inc.glsl, raytracing_environment_inc.glsl
//
// Required bindings (before this file):
//   tlas, payload, scene_data_block, geometries[], materials[], bindless_textures[], SAMPLER_*, rt_params,
//   radiance_octmap_sample(), DLSS-RR images (ifdef DLSS_RR_ENABLED)

// ============================================================================
// ENVIRONMENT FOG (per ray segment)
// ============================================================================

vec3 fog_get_directional_color(uint index) {
	return rt_lights[index].emission;
}

vec3 fog_get_directional_direction(uint index) {
	vec3 world_dir = -normalize(rt_lights[index].position);
	mat3 view_rot = transpose(mat3(
			scene_data_block.data.view_matrix[0].xyz,
			scene_data_block.data.view_matrix[1].xyz,
			scene_data_block.data.view_matrix[2].xyz));
	return view_rot * world_dir;
}

#define FOG_HAS_RADIANCE

vec3 fog_sample_radiance(vec3 vertex, float mip_level) {
	vec3 cube_view = scene_data_block.data.radiance_inverse_xform * vertex;
	vec2 border = vec2(scene_data_block.data.radiance_border_size,
			1.0 - scene_data_block.data.radiance_border_size * 2.0);
	vec2 cube_uv = vec3_to_oct_with_border(cube_view, border);
	// mip_level is a normalized roughness (0..1); radiance_octmap_sample maps it
	// onto the prefiltered roughness array layers.
	return radiance_octmap_sample(cube_uv, mip_level);
}

#include "../fog_inc.glsl"

/// The environment fog over the segment of a path that ends p_segment_t along a ray: it hides that much of what lies
/// beyond (throughput) and adds its own light (radiance).
/// - The camera's own ray (p_camera_segment), from the camera to what it sees: as raster fogs that surface, by its distance
///   to the camera and its height (fog_process()).
/// - Any other segment: the fog along that segment alone, as a medium whose transmittance multiplies over a path's segments
///   (pbrt-v4, section 11.2, "Transmittance"; Unity HDRP's path tracer fogs every segment from its own origin over its own
///   length). The exponential fog over the segment's length. The depth fog is a distance from the camera
///   (fog_depth_begin, fog_depth_end), which no other segment has: none there, as Unreal's path tracer leaves out the
///   fog's camera distance controls. The height fog, which Godot defines by a point's height alone, whatever its distance,
///   at the surface the segment ends on. A hit the ray drops (path_drop_hit()) does not end it.
///   The fog's color (sun scatter, aerial perspective) is the one seen along the segment.
void apply_segment_fog(vec3 p_ray_origin, vec3 p_ray_dir, float p_segment_t, bool p_camera_segment, inout vec3 radiance, inout vec3 throughput) {
	if (!RT_FOG_ENABLED()) {
		return;
	}
	const mat4 view_mat = transpose(mat4(
			scene_data_block.data.view_matrix[0],
			scene_data_block.data.view_matrix[1],
			scene_data_block.data.view_matrix[2],
			vec4(0.0, 0.0, 0.0, 1.0)));
	const vec3 world_hit = p_ray_origin + p_ray_dir * p_segment_t;
	vec4 fog;
	if (p_camera_segment) {
		fog = fog_process(scene_data_block.data, (view_mat * vec4(world_hit, 1.0)).xyz);
	} else {
		// The segment in view space, from its own origin: the color's direction and distance.
		fog = fog_process(scene_data_block.data, mat3(view_mat) * (p_ray_dir * p_segment_t));
		fog.a = 0.0;
		if ((scene_data_block.data.flags & SCENE_DATA_FLAGS_USE_DEPTH_FOG) == 0u) {
			fog.a = 1.0 - exp(min(0.0, -p_segment_t * scene_data_block.data.fog_density));
		}
		if (abs(scene_data_block.data.fog_height_density) >= 0.0001) {
			const float y_dist = world_hit.y - scene_data_block.data.fog_height;
			fog.a = max(fog.a, 1.0 - exp(min(0.0, y_dist * scene_data_block.data.fog_height_density)));
		}
	}
	radiance += throughput * fog.rgb * fog.a;
	throughput *= (1.0 - fog.a);
}

// ============================================================================
// THE PRIMARY SURFACE'S DEPTH AND MOTION
// ============================================================================
#ifndef RT_PROBE_PASS
// Sample 0's camera ray, its last trace at bounce 0 (past the points vertex() removed and the hits a visibility fade
// dropped): the raygen keeps its NDC depth and motion vector in these variables and writes rt_depth_image and
// rt_velocity_image once, at the end of the pixel (rt_primary_outputs_store()). Nothing reads those images back. The
// closest hit wrote them and the raygen read them back across TraceRay until PT-PRIMARY-OUTPUTS-RAYGEN-FIXES: legal with
// RT_PRIMARY_OUTPUT, but not the vendors' shape (NVIDIA, "Best Practices for Using NVIDIA RTX Ray Tracing (Updated)":
// shading and its outputs in the raygen; on Intel's D3D12 driver only values loaded by another pass proved reliable,
// PT-NRD-COMPOSITE-NAN-WA.md).
float rt_primary_depth = 0.0; // 0 where the camera ray left the scene (the far plane, reverse Z), as raster's depth.
vec2 rt_primary_velocity = vec2(0.0); // rt_motion_vector()'s convention.
vec3 rt_primary_point_motion = vec3(0.0); // The hit point's own motion (rt_point_motion()), for the specular motion vectors.

#ifdef USE_SER
// The hit's attributes, from its hit object (hitObjectGetAttributesEXT()): of the type its hit group's shaders declare (HLSL
// SER proposal 0027, HitObject::GetAttributes: "attr_t must match the committed attributes' type"): a triangle's
// barycentrics (BuiltInTriangleIntersectionAttributes), or the structure a procedural hit group's intersection shader
// reports (HitAttribs, raytracing_common_inc.glsl).
struct RTProceduralHitAttribs {
	vec2 bary_or_uv;
	uint packed_normal;
	uint packed_tangent;
	uint prev_pos_delta_yz;
};
layout(location = 0) hitObjectAttributeEXT vec2 rt_hit_object_barycentrics;
layout(location = 1) hitObjectAttributeEXT RTProceduralHitAttribs rt_hit_object_procedural;

/// The motion of the point at camera-relative position p_pos that the hit object p_hit hit (rt_point_motion()), from what
/// the hit object holds: its geometry, primitive, transforms and attributes, what the closest hit reads from its built-ins.
/// r_motion_ray: with RT_SER_MOTION_RAYS (RD::DriverWorkarounds::ser_motion_rays, Intel D3D12), a hit whose motion needs
/// vertex data (rt_motion_reads_vertices()) takes it from a motion ray (rt_motion_trace()), and 0 is returned: this
/// stage then holds no vertex read at a hit object's primitive index, which made Intel's compiler give non-finite radiance
/// (PT-SER-MOTION-RAYS-INTEL-WA.md).
vec3 rt_hit_object_motion(hitObjectEXT p_hit, vec3 p_pos, out bool r_motion_ray) {
	r_motion_ray = false;
	const uint geometry_idx = uint(hitObjectGetInstanceCustomIndexEXT(p_hit));
	if (!rt_geometry_has_motion(geometry_idx)) {
		return vec3(0.0);
	}
#ifdef RT_SER_MOTION_RAYS
	if (rt_motion_reads_vertices(geometries[geometry_idx])) {
		r_motion_ray = true;
		return vec3(0.0);
	}
	// Rigid motion only from here: rt_point_motion() is compiled without its vertex reads.
#endif
	vec2 barycentrics = vec2(0.0);
	vec3 procedural_delta = vec3(0.0);
	if ((geometries[geometry_idx].flags & FLAG_PROCEDURAL) != 0u) {
		hitObjectGetAttributesEXT(p_hit, 1);
		procedural_delta = rt_procedural_prev_delta(rt_hit_object_procedural.packed_normal, rt_hit_object_procedural.packed_tangent, rt_hit_object_procedural.prev_pos_delta_yz);
	} else {
		hitObjectGetAttributesEXT(p_hit, 0);
		barycentrics = rt_hit_object_barycentrics;
	}
	return rt_point_motion(geometry_idx, uint(hitObjectGetPrimitiveIndexEXT(p_hit)), barycentrics, hitObjectGetObjectToWorldEXT(p_hit),
			hitObjectGetWorldToObjectEXT(p_hit), p_pos, procedural_delta);
}
#endif

/// A motion ray through the shadow ray type (RT_SHADOW_RAY_TYPE, SceneShaderRaytracing::hit_sbt_records_per_slot()), for
/// every hit without SER and, with SER, where rt_hit_object_motion() asks for one (a driver workaround). Its closest
/// hit returns the hit's geometry index and motion (payload_write_hit_motion()), what the closest hit of the
/// material, its payload full, cannot return. The ray p_origin + t * p_dir again, kept to a short interval around its hit at
/// p_t on geometry p_geometry_idx, of mask p_mask, and only where that geometry may have moved: a still one is found from
/// its data alone. Opaque (no any-hit), back faces culled as the camera rays: the nearest triangle there, its own unless a
/// coplanar triangle of another geometry lies in front within the interval, then taken as still. A procedural slot's
/// shadow record is its own hit group, whose closest hit returns the same for such a ray.
vec3 rt_motion_trace(vec3 p_origin, vec3 p_dir, float p_t, uint p_mask, uint p_geometry_idx) {
	if (!rt_geometry_has_motion(p_geometry_idx)) {
		return vec3(0.0);
	}
	const float margin = p_t * 1e-3 + 1e-3;
	if (!rt_ray_is_finite(p_origin, p_dir, p_t + margin)) {
		return vec3(0.0); // An untraceable ray (rt_ray_is_finite()): taken as still.
	}
	// A shadow ray for the miss shader, which ends it at once (as nrd_sigma_occluder_distance()).
	payload.packed_bounces_flags = set_shadow_ray(0u);
	traceRayEXT(tlas, RT_RAY_FLAGS | gl_RayFlagsOpaqueEXT, p_mask, RT_SHADOW_RAY_TYPE, 0, 0, p_origin, max(p_t - margin, 0.0), p_dir, p_t + margin, 0);
	if (is_path_terminated(payload.packed_bounces_flags)) {
		return vec3(0.0);
	}
	uint geometry_idx;
	const vec3 motion = hit_unpack_motion(payload, geometry_idx);
	return geometry_idx == p_geometry_idx ? motion : vec3(0.0);
}

/// The images of rt_primary_depth and rt_primary_velocity, once per pixel.
void rt_primary_outputs_store(ivec2 p_pixel) {
	imageStore(rt_depth_image, p_pixel, vec4(rt_primary_depth));
	imageStore(rt_velocity_image, p_pixel, vec4(rt_primary_velocity, 0.0, 0.0));
}

#ifdef DLSS_RR_ENABLED
// ============================================================================
// RAY RECONSTRUCTION'S REFLECTION RAY
// ============================================================================

/// The reflection ray of a primary surface, for Ray Reconstruction's specular hit distance and motion vectors: the nearest
/// hit along it, no TerminateOnFirstHit (DXR "Ray flags": with ACCEPT_FIRST_HIT_AND_END_SEARCH "the hit returned may not
/// be the closest"; PT-RR-SPEC-HITDIST-NEAREST-FIXES).
/// - Pipeline ray: the shadow ray type (RT_SHADOW_RAY_TYPE), whose any-hit is the generic alpha test, the test
///   ray_query_alpha_test() ran, or, outside use_simple_shadows, a cut-out's own any-hit (PT-SHADOW-HIT-GROUPS).
/// - Before PT-RR-RAYQUERIES-PIPELINE-FIXES these were inline ray queries next to the raygen's TraceRay calls, the shape
///   Intel's D3D12 driver miscompiled for the shadows (PT-FAST-SHADOWS-SBT-FIXES). Intel: "DXR 1.0 with hit shaders is
///   recommended where possible".
/// - Procedural geometry is now found as the triangles are (its slot's shadow record is its own hit group), not by a
///   second trace.
/// - With SER: the hit object's distance, no shader executed.
/// - Without SER: the shadow hit group's closest hit writes the distance (and, the ray culling back faces as the camera's,
///   the hit's motion), and the miss shader ends a shadow ray at once.
/// - False where the ray reaches the sky.
/// - r_t: the hit's distance.
/// - With p_motion, r_motion: the reflected point's own motion (rt_point_motion()).
bool rt_specular_trace(vec3 p_origin, vec3 p_dir, bool p_motion, out float r_t, out vec3 r_motion) {
	r_t = 10000.0;
	r_motion = vec3(0.0);
#ifdef USE_SER
	// No payload write first: the any-hits (generic or a cut-out's own) read it only for the shadow rays' transparent
	// copies, which this mask leaves out (PT-VK-SER-PAYLOAD-WA.md: NVIDIA's Vulkan driver can hand the raygen's own
	// payload writes back).
	hitObjectEXT hit_object;
	hitObjectTraceRayEXT(hit_object, tlas, RT_RAY_FLAGS, RT_MASK_BOUNCE, RT_SHADOW_RAY_TYPE, 0, 0, p_origin, 0.001, p_dir, 10000.0, 0);
	if (!hitObjectIsHitEXT(hit_object)) {
		return false;
	}
	r_t = hitObjectGetRayTMaxEXT(hit_object);
	if (p_motion) {
		bool motion_ray;
		r_motion = rt_hit_object_motion(hit_object, rt_camera_relative(p_origin, p_dir, r_t), motion_ray);
		if (motion_ray) {
			// Its record's closest hit computes it from the vertex data, as the trace without SER runs it
			// (RT_SHADOW_HIT_GROUP): RD::DriverWorkarounds::ser_motion_rays.
			hitObjectExecuteShaderEXT(hit_object, 0);
			uint geometry_idx;
			r_motion = hit_unpack_motion(payload, geometry_idx);
		}
	}
#else
	payload.packed_bounces_flags = set_shadow_ray(0u);
	traceRayEXT(tlas, RT_RAY_FLAGS, RT_MASK_BOUNCE, RT_SHADOW_RAY_TYPE, 0, 0, p_origin, 0.001, p_dir, 10000.0, 0);
	if (is_path_terminated(payload.packed_bounces_flags)) {
		return false;
	}
	r_t = payload.hit_t;
	if (p_motion) {
		uint geometry_idx;
		r_motion = hit_unpack_motion(payload, geometry_idx);
	}
#endif
	return true;
}
#endif // DLSS_RR_ENABLED

#ifdef DLSS_RR_SPECULAR_MOTION_VECTORS
// ============================================================================
// SPECULAR MOTION VECTORS (DLSS Ray Reconstruction)
// ============================================================================
// NVIDIA, Streamline's ProgrammingGuideDLSS_RR.md, 4.1.8: "DLSS-RR uses Specular Motion Vectors to improve Image Quality of
// Reflections during motion", a "Dense motion vector field for Reflections (Virtually Reflected Geometries)"; the specular
// hit distance (4.1.9) is "Only needed if Specular Motion Vectors are not provided". In rt_velocity_image's convention.
// Required bindings: motion_indices[], motion_transforms[] (the raygen declares them).
// Positions are camera-relative and motions previous minus current (rt_motion_vector(), raytracing_common_inc.glsl).

/// The specular motion vector of the primary hit r of the ray p_ray_origin + t * p_ray_dir, whose own motion vector is
/// p_surface_motion_vector and own motion p_reflector_motion (the camera ray's, rt_primary_point_motion).
/// NVIDIA's design (dlss_rr_specular_motion_vector(), raytracing_closest_hit_common_inc.glsl:703-743 at 49a825dc52): the
/// surface is a mirror plane, whose virtual image of the reflected point lies on the view ray at the reflection's distance
/// and moves with the mirror, plus the reflected point's own motion mirrored through the plane. Past the roughness of
/// MAX_DENOISER_SPECULAR_HIT_THRESHOLD the reflection is too blurred to follow: the surface's own motion. With the
/// geometry normal: the waves of a normal map would scatter the virtual image per pixel. The reflected point is the
/// closest hit of the reflection ray (NVIDIA's query stopped at the first hit found, a farther one at times). r_hit_dist:
/// the reflection's distance as dlss_rr_specular_hit_dist holds it (DLSS_RR_BACKGROUND_HIT_DISTANCE, -1 for none).
vec2 rt_specular_motion_vector(HitRecord r, float p_roughness, vec3 p_ray_origin, vec3 p_ray_dir, vec2 p_surface_motion_vector, vec3 p_reflector_motion, out float r_hit_dist) {
	r_hit_dist = -1.0;
	if (p_roughness >= MAX_DENOISER_SPECULAR_HIT_THRESHOLD) {
		return p_surface_motion_vector;
	}
	const vec3 V = -p_ray_dir;
	// The hit's camera-relative position, for its motion; its absolute one only as the reflection ray's origin.
	const vec3 hit_relative = rt_camera_relative(p_ray_origin, p_ray_dir, r.hit_t);
	const vec3 reflector_motion = p_reflector_motion;
	const vec3 N = r.geometry_normal;
	const vec3 spec_dir = reflect(-V, N);
	const vec3 spec_origin = rt_spawn_point(rt_hit_point(p_ray_origin, p_ray_dir, r.hit_t), r, spec_dir);
	if (!rt_ray_is_finite(spec_origin, spec_dir, 10000.0)) {
		return p_surface_motion_vector; // An untraceable ray (rt_ray_is_finite()): the surface's own motion, as a rough one.
	}

	// The reflected point and its own motion (rt_specular_trace()).
	float spec_t;
	vec3 reflected_motion;
	const bool hit = rt_specular_trace(spec_origin, spec_dir, true, spec_t, reflected_motion);
	if (!hit) {
		// The sky, at infinity: only the camera's rotation moves it (rt_background_motion_t()).
		r_hit_dist = DLSS_RR_BACKGROUND_HIT_DISTANCE;
		return rt_motion_vector(hit_relative - V * rt_background_motion_t(), vec3(0.0));
	}
	r_hit_dist = spec_t;
	const vec3 virtual_pos = hit_relative - V * spec_t;
	return rt_motion_vector(virtual_pos, reflector_motion + reflect(reflected_motion - reflector_motion, N));
}
#endif // DLSS_RR_SPECULAR_MOTION_VECTORS
#endif // !RT_PROBE_PASS

// ============================================================================
// QUALITY PRESET
// ============================================================================
// rendering/pathtracing/quality_preset Performance (RT_PARAM_FLAG_PERFORMANCE): without hardware opacity micromaps, every
// cut-out a ray crosses (foliage) runs an any-hit shader. Performance traces the rays of a path that has left a diffuse
// or rough bounce, and the shadow rays of the hits they reach, with gl_RayFlagsOpaqueEXT (DXR RAY_FLAG_FORCE_OPAQUE): no
// any-hit shader runs, cut-outs block them whole. A path ray that hits a sprite retries with cut-outs (trace_path_ray()).
// Camera rays, near-mirror reflections (singular paths) and shadows on surfaces they reach keep their cut-outs.
// AMD, "Radeon Raytracing Analyzer 1.3", "Reduce number of any-hit shader invocations": RAY_FLAG_FORCE_OPAQUE on all but
// the primary ray. NVIDIA, "Best Practices for Using NVIDIA RTX Ray Tracing (Updated)": opaque wherever possible.

bool rt_performance_preset() {
	return (uint(get_rt_param(RT_PARAM_FLAGS)) & RT_PARAM_FLAG_PERFORMANCE) != 0u;
}

/// The flags Performance adds to the rays of a path whose bounce flags are p_packed: its next ray, and the shadow rays of
/// the hit it reached.
uint rt_performance_ray_flags(uint p_packed) {
	return rt_performance_preset() && !is_singular_path(p_packed) ? gl_RayFlagsOpaqueEXT : 0u;
}

// ============================================================================
// SHADE AND BOUNCE
// ============================================================================

#ifdef RT_RAY_CONES
/// The cone of a path that starts at the camera along p_ray_dir (raytracing_inc.glsl): no width at the eye and one
/// pixel's angle. At the image's center that is Ray Tracing Gems, chapter 20, Eq. 30, without the arctangent (the small
/// angle approximation of its section 20.3.4.1). The chapter keeps that one angle for every pixel (section 20.3.4.3:
/// "we trade a bit of accuracy for faster computation"); a pixel off the view axis by an angle theta subtends less, a
/// solid angle smaller by cos^3(theta), and the one angle read a reflection near the corners of a 60 degree view more
/// than a mip level too coarse. So: the cone of the pixel's own solid angle, the center's angle by cos^1.5(theta).
/// An orthogonal camera's rays are parallel, one pixel apart.
void path_cone_init_camera(inout PathState ps, vec3 p_ray_dir) {
	const float pixel = 2.0 / (float(gl_LaunchSizeEXT.y) * abs(scene_data_block.data.projection_matrix[1][1]));
	const bool orthogonal = scene_data_block.data.projection_matrix[3][3] != 0.0;
	const vec3 view_axis = -vec3(scene_data_block.data.inv_view_matrix[0].z, scene_data_block.data.inv_view_matrix[1].z, scene_data_block.data.inv_view_matrix[2].z);
	const float cos_axis = clamp(dot(p_ray_dir, normalize(view_axis)), 0.0, 1.0);
	ps.cone_width = orthogonal ? pixel : 0.0;
	ps.cone_spread = orthogonal ? 0.0 : pixel * cos_axis * sqrt(cos_axis);
	ps.cone_lobe_scale = RT_CONE_PRIMARY_LOBE_SCALE;
}

/// The cone reaches a surface p_hit_t along its ray and leaves it along a direction sampled in a lobe of that surface.
/// Its spread changes by the lobe's width and by the surface's curvature, which the closest hit measured for this cone
/// (p_curvature_spread, hit_cone_curvature_spread()): JCGT 2021, section 4, "the spread change from curvature and the
/// roughness-induced spread change combine into a global spread change", their sum. The curvature's part is negative on
/// a concave surface, and the sum may be: the cone then narrows (rt_cone_pack()).
void path_cone_bounce(inout PathState ps, float p_hit_t, bool p_specular, float p_roughness, float p_curvature_spread) {
	if (ps.cone_lobe_scale != 0.0) {
		ps.cone_width += ps.cone_spread * p_hit_t;
		ps.cone_spread += ps.cone_lobe_scale * rt_cone_lobe_sigma(p_specular, p_roughness) + p_curvature_spread;
		ps.cone_lobe_scale = 1.0;
	}
}
#endif

/// Where the rays toward the lights and the sky leave the hit r from, on p_dir's side: rt_spawn_point(), or from the point
/// the material gave them in LIGHT_VERTEX. Only the next event estimation starts there; the path's next ray leaves the
/// surface, as Cycles moves only the shadow rays off the surface for its shadow terminator offset. The closest hit's error
/// bound is the surface's: the moved point takes the one of raster's ray traced shadows (rt_shadow_visibility(),
/// scene_forward_clustered.glsl; a material often finds the point in the depth buffer), and the fp16 offset's rounding.
vec3 rt_light_spawn_point(vec3 p_hit_pos, HitRecord r, vec3 p_dir) {
	if ((r.flags & HIT_FLAG_LIGHT_VERTEX) == 0u) {
		return rt_spawn_point(p_hit_pos, r, p_dir);
	}
	precise vec3 light_pos = p_hit_pos + r.light_offset;
	const float error = 0.002 + 0.0002 * length(light_pos - rt_camera_origin()) + 0.0005 * length(r.light_offset);
	const float offset = max(r.spawn_offset, error);
	return light_pos + r.geometry_normal * (dot(p_dir, r.geometry_normal) < 0.0 ? -offset : offset);
}

/// Production shading: emissive + NEE direct lighting + BRDF importance sampling + next bounce.
/// Also handles DLSS-RR G-buffer output on primary ray. False when the path ends here; else the next ray leaves the hit
/// along r_next_dir, from the hit offset along r_offset_normal. p_camera_segment: the hit is what the camera's own ray sees
/// (apply_segment_fog()).
bool shade_and_bounce(inout PathState ps, HitRecord r, vec3 p_ray_origin, vec3 p_ray_dir, bool p_camera_segment, out vec3 r_offset_normal, out vec3 r_next_dir) {
	r_offset_normal = r.geometry_normal;
	r_next_dir = p_ray_dir;
	const vec3 hit_pos = rt_hit_point(p_ray_origin, p_ray_dir, r.hit_t);
	const bool unshaded = (r.flags & HIT_FLAG_UNSHADED) != 0u;
	float metalness = r.metalness;
	float roughness = r.roughness;

	vec3 V = -p_ray_dir;

	// The material's normal, turned toward the geometry only where its reflection of V would leave below the surface
	// (consistentShadingNormal()): one normal for sampling, evaluation, next event estimation and the denoisers' guides.
	vec3 N = consistentShadingNormal(r.normal, r.geometry_normal, V);
	float NdotV = max(dot(N, V), 0.0001);

	uint total_bounces = get_total_bounces(ps.packed_bounces_flags);
	uint diffuse_bounces = get_diffuse_bounces(ps.packed_bounces_flags);

	// Environment fog for this ray segment (before surface contribution), unless the material asks for none (render_mode
	// fog_disabled): raster leaves its surface unfogged, the path tracer the segments that reach it.
	if ((materials[r.geometry_idx].flags & MAT_FLAG_FOG_DISABLED) == 0u) {
		apply_segment_fog(p_ray_origin, p_ray_dir, r.hit_t, p_camera_segment, ps.radiance, ps.throughput);
	}

	// Emissive contribution; raster's unshaded output is the albedo alone. An unshaded surface is seen, in reflections too,
	// but lights nothing, as in raster: its albedo after a diffuse bounce made small unshaded shapes (candle flames) into
	// lights only rare paths reach, noise the denoiser turned into a shimmer.
	// Only split the emission at a linked specular hit. Primary visibility and diffuse GI stay intact.
	float emission_weight = 1.0;
	if (ps.source_weight < 1.0 && (geometries[r.geometry_idx].flags & FLAG_REFLECTED_SOURCE) != 0u) {
		emission_weight = ps.source_weight;
	}
	const vec3 emission = ps.throughput * emission_weight * (unshaded ? (diffuse_bounces == 0u ? r.albedo : vec3(0.0)) : r.emissive);
	ps.radiance += emission;
#ifdef DLSS_RR_ENABLED
	if (total_bounces == 1u && diffuse_bounces == 1u) {
		diffuse_emission = emission;
	}
#endif
	if (unshaded) {
		metalness = 0.0;
		roughness = 1.0;
	}
#ifdef NRD_ENABLED
	// The camera path's primary hit: what came so far, its own emission included, stays out of the denoised light (NRD's
	// README, "Noisy inputs": "Direct emission from primary surfaces should be decoupled from incoming radiance").
	const bool nrd_primary = nrd_path_stage(ps) == NRD_PATH_PRIMARY;
	if (nrd_primary) {
		ps.nrd_emission = ps.radiance;
		ps.nrd_state = NRD_PATH_SHADED;
	}
#endif

	// Bounce limit check.
	if (total_bounces >= RT_GET_MAX_BOUNCES() || diffuse_bounces >= MAX_DIFFUSE_BOUNCES) {
		return false;
	}

	// BRDF material setup.
#ifdef RT_PROBE_PASS
	// Probe paths already have a diffuse bounce. Regularize narrow GGX lobes as in PBRT v4
	// (TrowbridgeReitzDistribution::Regularize) so one sun reflection cannot dominate a probe.
	// Use the same roughness for light evaluation and sampling. GGX alpha is roughness squared here.
	float probe_alpha = roughness * roughness;
	if (probe_alpha < 0.3) {
		roughness = sqrt(clamp(2.0 * probe_alpha, 0.1, 0.3));
	}
#endif
	MaterialProperties brdf_mat;
	brdf_mat.baseColor = r.albedo;
	brdf_mat.metalness = metalness;
	brdf_mat.roughness = roughness;
	brdf_mat.dielectricF0 = specular_to_f0(r.specular);
	brdf_mat.emissive = r.emissive;
	brdf_mat.transmissivness = 0.0;
	brdf_mat.opacity = 1.0;
#ifdef RT_RASTER_BRDF
	// rendering/pathtracing/raster_brdf: the material's modes, from its record (RT_MAT_DIFFUSE_MODE_SHIFT), not the payload:
	// the hit groups read and write nothing more than without the variant (PT-VK-SER-HG0-PAYLOAD-READ-WA.md).
	{
		const uint mat_flags = materials[r.geometry_idx].flags;
		brdf_mat.diffuseMode = (mat_flags >> MAT_DIFFUSE_MODE_SHIFT) & MAT_SHADING_MODE_MASK;
		brdf_mat.specularMode = (mat_flags >> MAT_SPECULAR_MODE_SHIFT) & MAT_SHADING_MODE_MASK;
	}
#endif

	vec3 specularF0 = baseColorToSpecularF0(brdf_mat.baseColor, brdf_mat.metalness, brdf_mat.dielectricF0);
	vec3 diffuseReflectance = baseColorToDiffuseReflectance(brdf_mat.baseColor, brdf_mat.metalness);

	// =================================================================
	// DLSS Ray Reconstruction output (primary ray, sample 0 only); NRD takes its albedos, normal and roughness
	// =================================================================
#if defined(DLSS_RR_ENABLED) || defined(NRD_ENABLED)
	if (total_bounces == 0u && is_sample_zero(ps.packed_bounces_flags)) {
		ivec2 pixel = ivec2(gl_LaunchIDEXT.xy);

		vec3 diffuse_albedo = DLSSRR_encodeDiffuseAlbedo(DLSSRR_computeDiffuseAlbedo(r.albedo, metalness));
		imageStore(dlss_rr_diffuse_albedo, pixel, vec4(diffuse_albedo, 1.0));

		vec3 specular_albedo = DLSSRR_computeSpecularAlbedo(r.albedo, metalness, brdf_mat.dielectricF0, roughness, NdotV);
		// The alpha, which Ray Reconstruction does not read: 2 where its history shows another picture (motion_vector_history_rejection.glsl).
		const float history_mark = (geometries[r.geometry_idx].flags & FLAG_PICTURE_CHANGED) != 0u ? 2.0 : 1.0;
		imageStore(dlss_rr_specular_albedo, pixel, vec4(clamp(specular_albedo, vec3(0.04), vec3(1.0)), history_mark)); // match UNORM8 like before - fixes some issues with garbling..

		imageStore(dlss_rr_normal_roughness, pixel, vec4(N, roughness));
		// Before the reorder points below and the later traces of the path (RT_PRIMARY_OUTPUT): the raygen reads these back.
		rt_primary_outputs_barrier();

#ifdef DLSS_RR_SPECULAR_MOTION_VECTORS
		// Ray Reconstruction takes the specular motion vectors instead of the hit distance (dlss.cpp), which stays written
		// for its debug view, from the same reflection ray.
		float spec_hit_dist;
		// The surface's own motion vector and motion, from this sample's camera ray (rt_primary_velocity, trace_path_ray()).
		const vec2 specular_motion_vector = rt_specular_motion_vector(r, roughness, p_ray_origin, p_ray_dir, rt_primary_velocity, rt_primary_point_motion, spec_hit_dist);
		imageStore(dlss_rr_specular_motion_vectors, pixel, vec4(specular_motion_vector, 0.0, 0.0));
		imageStore(dlss_rr_specular_hit_dist, pixel, vec4(spec_hit_dist));
#elif defined(DLSS_RR_ENABLED)
		// The specular hit distance (only for smooth surfaces): the reflection ray's nearest hit (rt_specular_trace()).
		float spec_hit_dist = -1.0;
		vec3 spec_dir = reflect(-V, N);
		vec3 spec_origin = rt_spawn_point(hit_pos, r, spec_dir);
		// An untraceable ray (rt_ray_is_finite()): no reflection distance, as a rough surface.
		if (roughness < MAX_DENOISER_SPECULAR_HIT_THRESHOLD && rt_ray_is_finite(spec_origin, spec_dir, 10000.0)) {
			float spec_t;
			vec3 unused_motion;
			spec_hit_dist = rt_specular_trace(spec_origin, spec_dir, false, spec_t, unused_motion) ? spec_t : DLSS_RR_BACKGROUND_HIT_DISTANCE;
		}
		imageStore(dlss_rr_specular_hit_dist, pixel, vec4(spec_hit_dist));
#endif
#ifdef DLSS_RR_ENABLED
		rt_primary_outputs_barrier(); // The specular guides, written again by the front layer or a peeled layer (RT_PRIMARY_OUTPUT).
#endif
	}
#endif

	if (unshaded) {
		return false;
	}

	// =================================================================
	// NEE: Next Event Estimation (direct light sampling)
	// =================================================================
	// The shadow rays of a hit a non-singular path reached: opaque with the Performance preset (rt_performance_ray_flags()).
	const uint shadow_ray_flags = rt_performance_ray_flags(ps.packed_bounces_flags);
	uint rt_light_count = uint(get_rt_param(RT_PARAM_LIGHT_COUNT));
	if (rt_light_count > 0u) {
		vec3 hit_pos_offset = rt_light_spawn_point(hit_pos, r, r.geometry_normal);
		vec3 hit_pos_back = rt_light_spawn_point(hit_pos, r, -r.geometry_normal);
		bool is_indirect = (diffuse_bounces > 0u);
		// The normal whose horizon hides the lights below it, besides the shading normal's (lights_above_horizon()).
		const vec3 horizon_normal = (r.flags & HIT_FLAG_NORMAL_FROM_GEOMETRY) != 0u ? r.geometry_normal : N;
#ifdef NRD_ENABLED
		// SIGMA's sun at the primary hit: lit apart, its shadow denoised by SIGMA (lights_evaluate_sigma_sun()), and left out
		// of the light choice below. What its shadow cannot take joins the lobes' direct light.
		const uint nrd_sun = nrd_primary ? nrd_sigma_sun_index() : NRD_NO_LIGHT;
		if (nrd_sun < rt_light_count && (rt_lights[nrd_sun].cull_mask & geometries[r.geometry_idx].layer_mask) != 0u) {
			vec3 sun_specular;
			vec3 sun_shadowable;
			const vec3 sun_light = lights_evaluate_sigma_sun(rt_lights[nrd_sun], hit_pos_offset, hit_pos_back, r.geometry_normal, horizon_normal, N, V, brdf_mat, r.backlight, (r.flags & HIT_FLAG_SPECULAR_DISABLED) != 0u, ps.rng_state RT_SHADOW_RECEIVER_OF(r.geometry_idx), sun_specular, sun_shadowable, ps.nrd_sun_occluder_t);
			const vec3 scale = ps.throughput * mix(1.0, r.ao, r.ao_light_affect);
			ps.radiance += sun_light * scale;
			ps.nrd_diffuse_direct += (sun_light - sun_specular) * scale;
			ps.nrd_specular_direct += sun_specular * scale;
			ps.nrd_sun_light += sun_shadowable * scale;
		}
		vec3 direct_specular;
#ifdef NRD_DIRECT_LIGHT
		vec4 direct_shadow_ray;
#endif
		vec3 direct_light = lights_evaluate_direct_lighting(
				hit_pos_offset, hit_pos_back, r.geometry_normal, horizon_normal, N, V, brdf_mat, r.backlight, (r.flags & HIT_FLAG_SPECULAR_DISABLED) != 0u, ps.rng_state, is_indirect, rt_light_count, geometries[r.geometry_idx].layer_mask, shadow_ray_flags RT_SHADOW_RECEIVER_OF(r.geometry_idx), nrd_sun, direct_specular NRD_SHADOW_RAY_ARG_OF(direct_shadow_ray));
#else
		vec3 direct_light = lights_evaluate_direct_lighting(
				hit_pos_offset, hit_pos_back, r.geometry_normal, horizon_normal, N, V, brdf_mat, r.backlight, (r.flags & HIT_FLAG_SPECULAR_DISABLED) != 0u, ps.rng_state, is_indirect, rt_light_count, geometries[r.geometry_idx].layer_mask, shadow_ray_flags RT_SHADOW_RECEIVER_OF(r.geometry_idx));
#endif
		ps.radiance += ps.throughput * direct_light * mix(1.0, r.ao, r.ao_light_affect);
#ifdef NRD_ENABLED
		if (nrd_primary) {
			const vec3 scale = ps.throughput * mix(1.0, r.ao, r.ao_light_affect);
			ps.nrd_diffuse_direct += (direct_light - direct_specular) * scale;
			ps.nrd_specular_direct += direct_specular * scale;
#ifdef NRD_DIRECT_LIGHT
			// rendering/pathtracing/nrd_direct_light_denoising: the light choice's diffuse light goes to a signal of its own
			// (also kept in nrd_diffuse_direct, which the raygen needs to find the indirect light; it moves it out of the
			// ReBLUR diffuse signal into nrd_direct_image), with the distance to the light, or to the nearest occluder where
			// its shadow ray was blocked: one search, at the primary hit only.
			ps.nrd_direct_light += (direct_light - direct_specular) * scale;
			float direct_hit_t = direct_shadow_ray.w;
			if (direct_hit_t < 0.0) {
				const bool through = any(greaterThan(r.backlight, vec3(0.0))) && dot(r.geometry_normal, direct_shadow_ray.xyz) < 0.0;
				// The light the ray was traced toward is not known here: every shadow caster, a distance to the nearest of
				// them (a guide of the denoiser, not the visibility).
				direct_hit_t = nrd_sigma_occluder_distance(through ? hit_pos_back : hit_pos_offset, direct_shadow_ray.xyz, -direct_hit_t RT_SHADOW_MASK_ARG(RT_MASK_SHADOW | RT_MASK_SHADOW_GROUPS));
			}
			ps.nrd_direct_hit_t = direct_hit_t;
#endif
		}
#endif
	}

	// =================================================================
	// BRDF importance sampling for next bounce
	// =================================================================
	float specularLum = luminance(specularF0);
	float diffuseLum = luminance(diffuseReflectance);
	// The chance of sampling the specular lobe, as picked below. NRD's choice at the primary hit clamps it to [1/4, 3/4] (see
	// nrd_lobe_threshold()); the sky's sampling below weighs its directions with this same chance.
#ifdef NRD_ENABLED
	const vec2 lobe_probability_range = nrd_primary ? vec2(0.25, 0.75) : vec2(0.01, 0.99);
	const float specular_probability = diffuseLum < 0.0001 ? 1.0 : (specularLum < 0.0001 ? 0.0 : clamp(specularLum / (specularLum + diffuseLum), lobe_probability_range.x, lobe_probability_range.y));
#else
	const float specular_probability = diffuseLum < 0.0001 ? 1.0 : (specularLum < 0.0001 ? 0.0 : clamp(specularLum / (specularLum + diffuseLum), 0.01, 0.99));
#endif

	// =================================================================
	// NEE of the Environment: one direction from the sky's distribution, combined with the BRDF sampling below by
	// multiple importance sampling (raytracing_environment_inc.glsl)
	// =================================================================
	RTEnvSampling env_sampling = rt_env_sampling_setup(specular_probability, roughness, !is_unextended(ps.packed_bounces_flags), dot(N, V));
	// These lobes are diffuse or rough (RT_ENV_SAMPLING_MIN_ROUGHNESS). Like direct shadows on non-singular paths,
	// Performance sky visibility rays keep the opaque approximation even for sprites.
	env_sampling.ray_flags = rt_performance_preset() ? gl_RayFlagsOpaqueEXT : 0u;
	if (env_sampling.diffuse || env_sampling.specular) {
#ifdef NRD_ENABLED
		vec3 env_specular;
		vec3 env_light = rt_environment_nee(env_sampling, rt_light_spawn_point(hit_pos, r, r.geometry_normal), r.geometry_normal, N, V, brdf_mat, r.ao, ps.rng_state, env_specular);
#else
		vec3 env_light = rt_environment_nee(env_sampling, rt_light_spawn_point(hit_pos, r, r.geometry_normal), r.geometry_normal, N, V, brdf_mat, r.ao, ps.rng_state);
#endif
		ps.radiance += ps.throughput * env_light;
#ifdef NRD_ENABLED
		if (nrd_primary) {
			ps.nrd_diffuse_direct += (env_light - env_specular) * ps.throughput;
			ps.nrd_specular_direct += env_specular * ps.throughput;
		}
#endif
	}

	int brdfType;
	if (diffuseLum < 0.0001) {
		brdfType = SPECULAR_TYPE;
	} else if (specularLum < 0.0001) {
		brdfType = DIFFUSE_TYPE;
	} else {
		float brdfProbability = specular_probability;
#ifdef NRD_ENABLED
		// NRD's lobe choice at the primary hit: against a Bayer threshold (nrd_lobe_threshold()), so that the hit distance
		// NRD rebuilds for the skipped lobe has neighbors to come from.
		const float lobe_random = nrd_primary ? nrd_lobe_threshold(gl_LaunchIDEXT.xy, uint(get_rt_param(RT_PARAM_FRAME_INDEX))) : rand(ps.rng_state);
		if (lobe_random < brdfProbability) {
#else
		if (rand(ps.rng_state) < brdfProbability) {
#endif
			brdfType = SPECULAR_TYPE;
			ps.throughput /= brdfProbability;
		} else {
			brdfType = DIFFUSE_TYPE;
			ps.throughput /= (1.0 - brdfProbability);
		}
	}

	vec2 u = rand2(ps.rng_state);
#if COMBINE_BRDFS_WITH_FRESNEL
	// The diffuse lobe's Fresnel half vector: the next pair of the path's sequence, independent of the direction's.
	const vec2 u_fresnel = brdfType == DIFFUSE_TYPE ? rand2(ps.rng_state) : u;
#else
	const vec2 u_fresnel = u;
#endif
	vec3 next_dir;
	vec3 brdf_weight;
	if (!evalIndirectCombinedBRDF(u, u_fresnel, N, r.geometry_normal, V, brdf_mat, brdfType, next_dir, brdf_weight, vec4(0.0))) {
		// No contribution, or a direction below the geometric surface (rare with the consistent normal N): the path ends,
		// as pbrt-v4, Cycles and Unity HDRP's path tracer end it (see consistentShadingNormal()).
		return false;
	}

	ps.throughput *= brdf_weight;
	if (brdfType == DIFFUSE_TYPE) {
		ps.throughput *= r.ao; // As raster's AO on the ambient (indirect diffuse) light.
	}

	// Russian roulette, as pbrt-v4's PathIntegrator::Li: from the path's second vertex on, a path whose throughput has
	// fallen below 1 goes on with a probability equal to its largest component and is divided by it; the others end here.
	// Unbiased: what the surviving paths bring is scaled by one over the probability they had to survive. The paths that
	// would bring little are the ones that end. rendering/pathtracing/russian_roulette.
	if (total_bounces >= 1u && (uint(get_rt_param(RT_PARAM_FLAGS)) & RT_PARAM_FLAG_RUSSIAN_ROULETTE) != 0u) {
		const float survival = max(ps.throughput.r, max(ps.throughput.g, ps.throughput.b));
		if (survival < 1.0) {
			if (rand(ps.rng_state) >= survival) {
				return false;
			}
			ps.throughput /= survival;
		}
	}

	if (brdfType == DIFFUSE_TYPE) {
		ps.packed_bounces_flags = inc_diffuse_bounce(ps.packed_bounces_flags);
	} else {
		ps.packed_bounces_flags = inc_total_bounce(ps.packed_bounces_flags);
	}
	if (brdfType == DIFFUSE_TYPE || r.roughness > SINGULAR_ROUGHNESS_MAX) {
		ps.packed_bounces_flags |= NON_SINGULAR_PATH_FLAG;
	}
	// If the next ray leaves the scene, it takes the Environment's light by this lobe: as raster's ambient_light for the
	// diffuse lobe and indirect_specular_light for the specular one (scene_forward_clustered.glsl).
	ps.source_weight = brdfType == SPECULAR_TYPE && diffuse_bounces == 0u ? reflected_source_weight(roughness) : 1.0;
	ps.packed_bounces_flags = set_specular_lobe(ps.packed_bounces_flags, brdfType == SPECULAR_TYPE);
	// The share of that light next event estimation of the sky took for this direction, which the miss leaves to it.
	ps.packed_bounces_flags = set_env_mis_share(ps.packed_bounces_flags, rt_env_bounce_share(env_sampling, brdfType == SPECULAR_TYPE, N, V, next_dir));
#ifdef NRD_ENABLED
	// The rest of the camera path's light is this lobe's, and the next ray's hit distance its hit distance.
	if (nrd_primary) {
		ps.nrd_state = NRD_PATH_BOUNCE | (brdfType == SPECULAR_TYPE ? NRD_PATH_SPECULAR : 0u);
	}
#endif
#ifdef RT_RAY_CONES
	path_cone_bounce(ps, r.hit_t, brdfType == SPECULAR_TYPE, roughness, r.cone_curvature_spread);
#endif

	r_next_dir = next_dir;
	return true;
}

// ============================================================================
// FRONT LAYER
// ============================================================================

/// A front layer hit (a transparent surface before the opaque ones): a direction in its specular lobe, for its
/// reflection. The raster transparent pass shades the surface.
vec3 front_layer_reflection_dir(HitRecord r, vec3 p_ray_dir, inout uint r_rng_state) {
	const vec3 V = -p_ray_dir;
	MaterialProperties front_mat;
	front_mat.baseColor = r.albedo;
	front_mat.metalness = r.metalness;
	front_mat.roughness = r.roughness;
	front_mat.dielectricF0 = specular_to_f0(r.specular);
	front_mat.emissive = vec3(0.0);
	front_mat.transmissivness = 0.0;
	front_mat.opacity = 1.0;
#ifdef RT_RASTER_BRDF
	// Only its specular lobe's direction is sampled: GGX in every mode.
	front_mat.diffuseMode = GODOT_DIFFUSE_LAMBERT;
	front_mat.specularMode = GODOT_SPECULAR_SCHLICK_GGX;
#endif
	// The material's normal as raster reflects on it: clamping it toward the faceted geometry at grazing angles
	// would reflect the triangles of a displaced surface (waves) instead of its smooth normal.
	vec3 front_dir;
	vec3 front_weight;
	const vec2 front_u = rand2(r_rng_state);
	if (!evalIndirectCombinedBRDF(front_u, front_u, r.normal, r.normal, V, front_mat, SPECULAR_TYPE, front_dir, front_weight, vec4(0.0))) {
		front_dir = reflect(-V, r.normal);
	}
	// Below the surface, the ray would cross it: mirror it back above.
	front_dir -= 2.0 * min(dot(front_dir, r.geometry_normal), 0.0) * r.geometry_normal;
	return front_dir;
}

// ============================================================================
// DEBUG VIEWS THAT TRACE A REFLECTION
// ============================================================================

#ifdef RT_DEBUG_ENABLED
/// View 1: the geometry normals seen in a mirror (the first hit reflects the ray about its geometry normal). View 13: the
/// specular hit distance Ray Reconstruction is given, as a heat map, on the surfaces smooth enough to get one; blue where
/// none. The closest hit returns the material as for shading. False when the view's color is final.
bool debug_reflection_view(int p_mode, inout PathState ps, HitRecord r, bool p_missed, inout vec3 ray_origin, inout vec3 ray_dir) {
	const bool first = get_total_bounces(ps.packed_bounces_flags) == 0u;
	if (p_missed) {
		// The miss gives the sky. View 13: a reflection that leaves the scene keeps the color its surface set.
		if (!(p_mode == 13 && !first)) {
			ps.radiance = r.emissive;
		}
		return false;
	}
	const vec3 hit_pos = rt_hit_point(ray_origin, ray_dir, r.hit_t);
	if (p_mode == 1) {
		if (first) {
			ps.packed_bounces_flags = inc_total_bounce(ps.packed_bounces_flags);
			ray_origin = rt_spawn_point(hit_pos, r, r.geometry_normal);
			ray_dir = reflect(ray_dir, r.geometry_normal);
			return true;
		}
		ps.radiance = r.geometry_normal * 0.5 + 0.5;
		return false;
	}
	if (first) {
		ps.radiance = vec3(0.1, 0.1, 0.4);
		if (r.roughness < MAX_DENOISER_SPECULAR_HIT_THRESHOLD) {
			ps.packed_bounces_flags = inc_total_bounce(ps.packed_bounces_flags);
			ray_dir = reflect(ray_dir, r.normal);
			ray_origin = rt_spawn_point(hit_pos, r, ray_dir);
			return true;
		}
		return false;
	}
	const float v = clamp(log(r.hit_t + 1.0) / log(1000.0), 0.0, 1.0);
	if (v < 0.33) {
		ps.radiance = mix(vec3(0.0, 0.0, 0.0), vec3(1.0, 0.0, 0.0), v * 3.0);
	} else if (v < 0.66) {
		ps.radiance = mix(vec3(1.0, 0.0, 0.0), vec3(1.0, 1.0, 0.0), (v - 0.33) * 3.0);
	} else {
		ps.radiance = mix(vec3(1.0, 1.0, 0.0), vec3(1.0, 1.0, 1.0), (v - 0.66) * 3.0);
	}
	return false;
}

/// Whether a camera ray sees the triangle p_primitive of the geometry p_geometry_idx that a shadow ray met p_t along
/// p_direction: an instance the camera rays see, of the same triangles (the shadow rays' own copies, for double-sided
/// casters and transparent shadows, have their own records over the same vertices), at that distance. NVIDIA's test
/// (49a825dc52 raytracing_closest_hit_common_inc.glsl:319-327) compared the geometry index, which those copies change.
bool debug_camera_sees(uint p_geometry_idx, uint p_primitive, vec3 p_origin, vec3 p_direction, float p_t) {
	const uint64_t vertices = geometries[p_geometry_idx].vertex_address;
	if (!rt_ray_is_finite(p_origin, p_direction, p_t + 0.01)) {
		return false; // An untraceable ray (rt_ray_is_finite()).
	}
	rayQueryEXT rq;
	rayQueryInitializeEXT(rq, tlas, gl_RayFlagsNoOpaqueEXT, RT_MASK_CAMERA | RT_MASK_SECONDARY, p_origin, max(p_t - 0.01, 0.0), p_direction, p_t + 0.01);
	while (rayQueryProceedEXT(rq)) {
		if (rayQueryGetIntersectionTypeEXT(rq, false) == gl_RayQueryCandidateIntersectionTriangleEXT &&
				rayQueryGetIntersectionPrimitiveIndexEXT(rq, false) == p_primitive &&
				geometries[rayQueryGetIntersectionInstanceCustomIndexEXT(rq, false)].vertex_address == vertices) {
			rayQueryConfirmIntersectionEXT(rq);
		}
	}
	return rayQueryGetIntersectionTypeEXT(rq, true) != gl_RayQueryCommittedIntersectionNoneEXT;
}

/// View 27 (NVIDIA's, 49a825dc52 raytracing_closest_hit_common_inc.glsl:329-379): from the primary hit toward the first
/// directional light, against the shadow casters as the shadow rays see them (faces turned to the light culled, cut-outs
/// alpha tested; procedural geometry, which only its hit group can intersect, left out). White: the light is visible.
/// Yellow: only transparent casters (rendering/pathtracing/transparent_shadows) in the way, darker with less light through.
/// Red: an opaque caster the camera rays do not see blocks it. Blue: one they see. Darker: farther. Dark gray: the surface
/// faces away from the light. Magenta: no directional light.
vec3 debug_directional_shadow_blocker(vec3 p_hit_pos, HitRecord r) {
	const vec3 p_geometry_normal = r.geometry_normal;
	const uint light_count = uint(get_rt_param(RT_PARAM_LIGHT_COUNT));
	int sun = -1;
	for (uint i = 0u; i < light_count; i++) {
		if (rt_lights[i].type == RT_LIGHT_TYPE_DIRECTIONAL) {
			sun = int(i);
			break;
		}
	}
	if (sun < 0) {
		return vec3(1.0, 0.0, 1.0);
	}
	const vec3 to_sun = -normalize(rt_lights[sun].position);
	if (dot(p_geometry_normal, to_sun) <= 0.0) {
		return vec3(0.1);
	}

	const vec3 origin = rt_light_spawn_point(p_hit_pos, r, to_sun);
	if (!rt_ray_is_finite(origin, to_sun, 10000.0)) {
		return vec3(0.1); // An untraceable ray (rt_ray_is_finite()): as a surface facing away.
	}
	vec3 transmittance = vec3(1.0);
	rayQueryEXT rq;
#ifdef RT_SHADOW_GROUPS
	// The sun's casters (rendering/pathtracing/shadow_groups), as seen from a receiver that is not SELF_SHADOWING.
	rayQueryInitializeEXT(rq, tlas, RT_SHADOW_RAY_FLAGS, rt_light_shadow_mask(rt_lights[sun], false), origin, 0.001, to_sun, 10000.0);
#else
	rayQueryInitializeEXT(rq, tlas, RT_SHADOW_RAY_FLAGS, RT_MASK_SHADOW, origin, 0.001, to_sun, 10000.0);
#endif
	while (rayQueryProceedEXT(rq)) {
		if (rayQueryGetIntersectionTypeEXT(rq, false) != gl_RayQueryCandidateIntersectionTriangleEXT) {
			continue;
		}
		const uint geometry_idx = rayQueryGetIntersectionInstanceCustomIndexEXT(rq, false);
		const uint primitive_id = rayQueryGetIntersectionPrimitiveIndexEXT(rq, false);
		const vec2 bary = rayQueryGetIntersectionBarycentricsEXT(rq, false);
#ifdef RT_TRANSPARENT_SHADOWS
		if ((geometries[geometry_idx].flags & FLAG_TRANSPARENT_SHADOW) != 0u) {
			// Every transparent caster on the way filters the light (shadow_transmittance_filter()), none ends the query.
			const vec4 color = ray_query_shadow_color(geometry_idx, primitive_id, bary);
			shadow_transmittance_filter(transmittance, color.rgb, color.a);
			continue;
		}
#endif
		if (ray_query_alpha_test(geometry_idx, primitive_id, bary, rt_alpha_hash_seed(origin, to_sun, scene_data_block.data.frame_number))) {
			rayQueryConfirmIntersectionEXT(rq);
		}
	}

	if (rayQueryGetIntersectionTypeEXT(rq, true) == gl_RayQueryCommittedIntersectionNoneEXT) {
		return transmittance == vec3(1.0) ? vec3(1.0) : vec3(1.0, 1.0, 0.0) * luminance(transmittance);
	}
	const float t = rayQueryGetIntersectionTEXT(rq, true);
	const uint blocker = rayQueryGetIntersectionInstanceCustomIndexEXT(rq, true);
	const uint blocker_primitive = rayQueryGetIntersectionPrimitiveIndexEXT(rq, true);
	const float brightness = clamp(1.0 - log2(1.0 + t) / 8.0, 0.25, 1.0);
	const vec3 color = debug_camera_sees(blocker, blocker_primitive, origin, to_sun, t) ? vec3(0.0, 0.3, 1.0) : vec3(1.0, 0.0, 0.0);
	return color * brightness;
}

/// View 27 at the camera ray's hit; its miss shows the sky. False when the view's color is final.
bool debug_shadow_blocker_view(inout PathState ps, HitRecord r, bool p_missed, inout vec3 ray_origin, vec3 ray_dir) {
	if (p_missed) {
		ps.radiance = r.emissive;
		return false;
	}
	const vec3 hit_pos = rt_hit_point(ray_origin, ray_dir, r.hit_t);
	ps.radiance = debug_directional_shadow_blocker(hit_pos, r);
	return false;
}

/// View 30 (Environment.RT_DEBUG_TEXTURE_MIP): the mip level the hit's texture is read at, which its closest hit returns
/// in the emission's red (below 0: no texture with mipmaps), as NVIDIA's view colors it (964ff0ecba
/// raytracing_closest_hit_common_inc.glsl, debug_texture_mip_color()): red (mip 0), orange, yellow, green, cyan, blue,
/// purple, magenta (7 and coarser), blended between levels, gray without mipmaps, over the albedo's luminance. A metal
/// shows the level of what it reflects, along its mirror direction, up to the path's bounce limit; with ray cones, as
/// wide as its roughness makes the cone. False when the view's color is final.
bool debug_texture_mip_view(inout PathState ps, HitRecord r, bool p_missed, inout vec3 ray_origin, inout vec3 ray_dir) {
	if (p_missed) {
		// The sky as it is at the camera's rays; a reflection of the sky is black.
		ps.radiance = get_total_bounces(ps.packed_bounces_flags) == 0u ? r.emissive : vec3(0.0);
		return false;
	}
	const vec3 hit_pos = rt_hit_point(ray_origin, ray_dir, r.hit_t);
	if (r.metalness >= 0.5 && get_total_bounces(ps.packed_bounces_flags) < RT_GET_MAX_BOUNCES()) {
		ps.packed_bounces_flags = inc_total_bounce(ps.packed_bounces_flags);
#ifdef RT_RAY_CONES
		path_cone_bounce(ps, r.hit_t, true, r.roughness, r.cone_curvature_spread);
#endif
		ray_origin = rt_spawn_point(hit_pos, r, r.geometry_normal);
		ray_dir = reflect(ray_dir, r.geometry_normal);
		return true;
	}
	const vec3 palette[8] = vec3[](vec3(1.0, 0.0, 0.0), vec3(1.0, 0.5, 0.0), vec3(1.0, 1.0, 0.0), vec3(0.0, 1.0, 0.0), vec3(0.0, 1.0, 1.0), vec3(0.0, 0.25, 1.0), vec3(0.5, 0.0, 1.0), vec3(1.0, 0.0, 1.0));
	const float shade = mix(0.3, 1.0, clamp(luminance(r.albedo), 0.0, 1.0));
	const float mip = r.emissive.r;
	if (mip < 0.0) {
		ps.radiance = vec3(0.5) * shade;
	} else {
		const int level = min(int(mip), 7);
		ps.radiance = mix(palette[level], palette[min(level + 1, 7)], mip - float(level)) * shade;
	}
	return false;
}
#endif // RT_DEBUG_ENABLED

// ============================================================================
// DROPPED HITS
// ============================================================================
// A hit on a point vertex() removed (HIT_FLAG_PASS_THROUGH), or on an instance a camera ray fades out, shows what is
// behind it. trace_path_ray() records it and returns; its caller calls it again for the same bounce while path_drop_count is
// not 0. The same ray, from one representable float past the hit (as peel_next_tmin()): its origin, direction, cone and
// instance mask stay, so the next hit's distance, fog, depth and motion are those of a ray that never met the dropped one.

// The hits one ray may drop. Past them a fading instance is kept, and a removed point ends the path as the background.
const uint PATH_MAX_DROPS = 32u;
// The reflected effect layers among them (RT_MASK_REFLECTED_EFFECT). Past them the ray no longer sees effects: it still
// finds the background behind them, where running out of drops would show black.
const uint PATH_MAX_EFFECT_LAYERS = 16u;

// Where the path's ray starts, and the hits it dropped: 0 again once a hit or a miss is kept.
float path_ray_tmin = 0.001;
uint path_drop_count = 0u;
// Each of the PATH_MAX_DROPS + 1 intervals can retry once. RT_RAY_FLAGS alone never forces opacity.
bool path_retry_cutouts = false;

// Where the path's ray ends.
const float PATH_RAY_TMAX = 10000.0;

/// Whether the ray may drop a hit at p_t and go on. Not from a hit at the ray's very end, which an intersection shader can
/// report: the next ray would start past its end, which no API allows (Vulkan, VUID-RuntimeSpirv-OpTraceRayKHR-06357; DXR
/// specification, "Ray extents").
bool path_can_drop_hit(float p_t) {
	return path_drop_count < PATH_MAX_DROPS && p_t < PATH_RAY_TMAX;
}

/// The ray drops its hit at p_t: only after path_can_drop_hit().
void path_drop_hit(float p_t) {
	path_ray_tmin = uintBitsToFloat(floatBitsToUint(p_t) + 1u);
	path_drop_count++;
}

#if defined(VISIBILITY_RANGE_DITHERED_FADE) && !defined(RT_PROBE_PASS)
#define RT_PATH_VISIBILITY_FADE
// ============================================================================
// VISIBILITY RANGE FADES (rendering/visibility_range/dithered_fade)
// ============================================================================
// An instance fading through its visibility range (GeometryInstance3D's fade modes) in a view whose raster passes dither
// such fades: the camera ray keeps or drops its hit on the instance against the noise threshold those passes discard its
// pixels with (visibility_range_fade_inc.glsl), and a ray that drops it goes on to what is behind. Every sample of a
// pixel takes the same decision, and so do all the triangles of the instance along the ray: the pixel's depth, motion
// vector and denoiser guides are those of the surface that is shaded. Only the camera rays do: shadows and reflections
// see the instance whole until it leaves its range, as raster's shadow passes draw it.
//
// The same number for the rasterizer and the rays is what Ray Tracing Gems II recommends for such transitions (ch. 26,
// "Ray Traced Level of Detail Cross-Fades Made Easy", 26.3).
//
// trace_path_ray() drops the hit and returns; its caller traces the camera ray again (path_drop_count != 0u), from
// past that hit, by the same trace call. Not a loop around that call: with hit objects, NVIDIA's Vulkan driver hung the
// GPU on every form of one in the raygen (a second trace into the hit object, a loop of probe hit objects, of ray
// queries), and on D3D12 a hit object read after a conditional second trace would be two values, which Mesa's
// nir_to_dxil refuses (godot-nir-static's 03_ser.patch: a hit object is one value there, without phis).
#include "../visibility_range_fade_inc.glsl"

#define VISIBILITY_FADE_DITHERED 0x100u // RT_VISIBILITY_FADE_DITHERED: GeometryData.visibility_fade holds a fade.
/// Whether this pixel's camera ray drops its hit at p_t on the instance of the geometry record p_geometry_idx.
bool visibility_fade_drops(uint p_geometry_idx, float p_t) {
	const uint fade = geometries[p_geometry_idx].visibility_fade;
	if ((fade & VISIBILITY_FADE_DITHERED) == 0u || !path_can_drop_hit(p_t)) {
		return false;
	}
	// As the rasterizer's fragment shader: the fade in the 8 bits of its instance flags, at the pixel's center.
	return float(fade & 0xFFu) / 255.0 <= visibility_range_fade_threshold(vec2(gl_LaunchIDEXT.xy) + vec2(0.5), scene_data_block.data.taa_jitter, scene_data_block.data.frame_number);
}

#endif // VISIBILITY_RANGE_DITHERED_FADE

// ============================================================================
// ONE RAY OF A PATH
// ============================================================================

/// Traces the path's next ray and shades its hit. False when the path ends there (a miss, a debug view, or the shading
/// ended it); else the ray to trace next, from the hit's spawn point (rt_spawn_point()). r_hit_t: the hit's distance.
bool trace_path_ray(inout PathState ps, inout vec3 ray_origin, inout vec3 ray_dir, out float r_hit_t, bool p_camera_ray) {
	if (!rt_ray_is_finite(ray_origin, ray_dir, PATH_RAY_TMAX)) {
		// An untraceable ray (rt_ray_is_finite(), a degenerate sample): the path ends here and brings nothing more.
		path_retry_cutouts = false;
		path_drop_count = 0u;
		path_ray_tmin = 0.001;
		r_hit_t = 0.0;
		return false;
	}
	payload.packed_bounces_flags = ps.packed_bounces_flags;
#ifdef RT_RAY_CONES
	// The path's cone, for the closest hit (hit_barycentric_derivatives()). The raygen never reads it back: the closest
	// hit writes the hit's distance over it, and with SER that distance comes from the hit object (below).
	payload.hit_t = ps.cone_lobe_scale == 0.0 ? 0.0 : rt_cone_pack(ps.cone_width, ps.cone_spread);
#else
	payload.hit_t = 0.0;
#endif
	// The camera ray leaves out what the raster pass draws over the traced image (RT_MASK_SECONDARY); every other ray sees
	// it, the first ray of a front layer reflection included (it starts at bounce 0 too).
	// The first front layer reflection starts at bounce zero too. Probe paths start with a diffuse bounce.
	const bool reflected = is_specular_lobe(ps.packed_bounces_flags) && get_diffuse_bounces(ps.packed_bounces_flags) == 0u && path_drop_count < PATH_MAX_EFFECT_LAYERS;
	const uint mask = p_camera_ray ? RT_MASK_CAMERA : (RT_MASK_BOUNCE | (reflected ? RT_MASK_REFLECTED_EFFECT : 0));
	// After a diffuse or rough bounce, opaque with the Performance preset (rt_performance_ray_flags()).
	const uint ray_flags = RT_RAY_FLAGS | (path_retry_cutouts ? 0u : rt_performance_ray_flags(ps.packed_bounces_flags));
	path_retry_cutouts = false;
#ifdef RT_PATH_VISIBILITY_FADE
	const bool fade_ray = p_camera_ray && get_total_bounces(ps.packed_bounces_flags) == 0u;
#endif
#ifdef USE_SER
	hitObjectEXT hitObject;
	hitObjectTraceRayEXT(hitObject, tlas, ray_flags, mask, 0, 0, 0, ray_origin, path_ray_tmin, ray_dir, PATH_RAY_TMAX, 0);
#ifdef RT_PATH_VISIBILITY_FADE
	if (fade_ray) {
		// Read from the hit object, before any hit shader runs: a dropped hit costs its traversal only.
		if (hitObjectIsHitEXT(hitObject) && visibility_fade_drops(uint(hitObjectGetInstanceCustomIndexEXT(hitObject)), hitObjectGetRayTMaxEXT(hitObject))) {
			path_drop_hit(hitObjectGetRayTMaxEXT(hitObject));
			r_hit_t = 0.0;
			return true;
		}
	}
#endif

	// Reorder with a coherence hint that has 8 bits
	uint hint = 0;
	if (hitObjectIsHitEXT(hitObject)) {
		// Neither no hint, nor one from the material's features or the geometry's index, changed the frame time beyond the noise (RTX 5070,
		// D3D12, 1440p, 1 sample, 2026-12-16).
		hint = hitObjectGetInstanceIdEXT(hitObject);
	}
	reorderThreadEXT(hitObject, hint, 8);

	hitObjectExecuteShaderEXT(hitObject, 0);

	// Whether the ray hit, and where, come from the hit object, not from the payload fields this shader wrote before the
	// call (packed_bounces_flags, hit_t): NVIDIA's Vulkan driver gave the raygen those fields back as it had written them,
	// in most runs, instead of what the closest hit and miss shaders wrote; the rest of the payload, which only they
	// write, came back right. The haze of PT-VK-SER-PAYLOAD-WA.md: hit_t 0, every bounce left from the camera.
	bool missed = !hitObjectIsHitEXT(hitObject);
	HitRecord r = hit_unpack(payload);
	r.hit_t = missed ? 0.0 : hitObjectGetRayTMaxEXT(hitObject);
#else
	traceRayEXT(tlas, ray_flags, mask, 0, 0, 0, ray_origin, path_ray_tmin, ray_dir, PATH_RAY_TMAX, 0);

	bool missed = is_path_terminated(payload.packed_bounces_flags);
	HitRecord r = hit_unpack(payload);
#ifdef RT_RAY_CONES
	// The miss shader leaves hit_t as the raygen wrote it: the cone, where it was 0.
	if (missed) {
		r.hit_t = 0.0;
	}
#endif
#ifdef RT_PATH_VISIBILITY_FADE
	if (fade_ray) {
		// Without hit objects the instance is known once its closest hit has run: a dropped hit costs its material too,
		// as nothing was written for the pixel yet. A debug view's color returns no geometry index: kept. Nor does a point
		// vertex() removed: dropped below.
		if (!missed && (r.flags & (HIT_FLAG_PASS_THROUGH | HIT_FLAG_DEBUG)) == 0u && visibility_fade_drops(r.geometry_idx, r.hit_t)) {
			path_drop_hit(r.hit_t);
			r_hit_t = 0.0;
			return true;
		}
	}
#endif
#endif
	// FORCE_OPAQUE overrides instance opacity (DXR Ray flags, Vulkan Ray Opacity Culling). A sprite's empty
	// texels may even emit light. Retry only rays that reached one, with the original interval and the regular
	// any-hit shader (including its mip level, alpha hash and discard). No bounce or random number is spent.
	if ((ray_flags & gl_RayFlagsOpaqueEXT) != 0u && !missed && (r.flags & (HIT_FLAG_PASS_THROUGH | HIT_FLAG_DEBUG)) == 0u &&
			(geometries[r.geometry_idx].flags & FLAG_PICTURE_CUTOUT) != 0u) {
		path_retry_cutouts = true;
		r_hit_t = 0.0;
		return true;
	}
	// A closest hit can still reject a point after traversal. Retry before writing any primary outputs.
	if (!missed && (r.flags & HIT_FLAG_PASS_THROUGH) != 0u) {
		// Composite nearest first, without consuming a bounce, moving the origin or altering the
		// sampling sequence. The ray's ordinary hit (or sky) supplies the background and its distance.
		if ((r.flags & HIT_FLAG_UNSHADED) != 0u) {
			const uint layer_flags = uint(r.albedo.g);
			const float weight = (layer_flags & 1u) != 0u ? ps.source_weight : 1.0;
			const float opacity = (1.0 - r.albedo.r) * weight;
			// Fog the layer independently. The background still travels the whole segment on retry.
			// Additive layers absorb no background and therefore add no extra in-scattering.
			vec3 scatter = vec3(0.0);
			vec3 transmission = vec3(1.0);
			if ((layer_flags & 2u) == 0u) {
				apply_segment_fog(ray_origin, ray_dir, r.hit_t, false, scatter, transmission);
			}
			ps.radiance += ps.throughput * (transmission * r.emissive * weight + scatter * opacity);
			ps.throughput *= 1.0 - opacity;
		}
		if (path_can_drop_hit(r.hit_t)) {
			path_drop_hit(r.hit_t);
			r_hit_t = 0.0;
			return true;
		}
		// Too many dropped hits, or the ray's very end: a miss that brings no light, with the background's guides.
		missed = true;
		r.hit_t = 0.0;
		r.flags = 0u;
		r.emissive = vec3(0.0);
	}
	path_drop_count = 0u;
	path_ray_tmin = 0.001;
	r_hit_t = r.hit_t;
#ifndef RT_PROBE_PASS
	// Probes have no primary hit. Even unreachable hit-object vertex reads can trigger Intel's SER driver bug.
	if (get_total_bounces(ps.packed_bounces_flags) == 0u && is_sample_zero(ps.packed_bounces_flags)) {
		// Sample 0's camera ray (rt_primary_depth): its depth and motion, as the closest hit and the miss shader computed them
		// from the same ray (rt_camera_relative() of the ray and the hit's distance; a miss, a far point along the ray).
		const vec3 primary_pos = rt_camera_relative(ray_origin, ray_dir, missed ? 1.0 : r.hit_t);
		rt_primary_depth = missed ? 0.0 : rt_ndc_depth(primary_pos);
		rt_primary_point_motion = vec3(0.0);
		if (!missed) {
#ifdef USE_SER
			// From the hit object or, with RD::DriverWorkarounds::ser_motion_rays where it needs vertex data, from a motion
			// ray as without SER.
			bool motion_ray;
			rt_primary_point_motion = rt_hit_object_motion(hitObject, primary_pos, motion_ray);
#else
			const bool motion_ray = true;
#endif
			// A debug color returns no geometry index and is taken as still.
			if (motion_ray && (r.flags & HIT_FLAG_DEBUG) == 0u) {
				rt_primary_point_motion = rt_motion_trace(ray_origin, ray_dir, r.hit_t, mask, r.geometry_idx);
			}
		}
		rt_primary_velocity = missed ? rt_background_motion_vector(primary_pos) : rt_motion_vector(primary_pos, rt_primary_point_motion);
#if defined(DLSS_RR_ENABLED) || defined(NRD_ENABLED)
		if (missed) {
			// The background's guides, written here as a hit's are (shade_and_bounce()), from what the miss shader returned:
			// no image is written by a called stage. The background shows no surface: its light is the diffuse albedo
			// (raytracing_sky_guide.glsl writes the drawn background over it for Ray Reconstruction), no specular, the normal
			// faces the camera; the specular motion is the background's own (rt_primary_velocity).
			const ivec2 pixel = ivec2(gl_LaunchIDEXT.xy);
			imageStore(dlss_rr_diffuse_albedo, pixel, vec4(DLSSRR_encodeDiffuseAlbedo(r.emissive), 1.0));
			imageStore(dlss_rr_specular_albedo, pixel, vec4(0.0));
			imageStore(dlss_rr_normal_roughness, pixel, vec4(-ray_dir, 0.0));
#ifdef DLSS_RR_ENABLED
			imageStore(dlss_rr_specular_hit_dist, pixel, vec4(DLSS_RR_BACKGROUND_HIT_DISTANCE));
#endif
#ifdef DLSS_RR_SPECULAR_MOTION_VECTORS
			imageStore(dlss_rr_specular_motion_vectors, pixel, vec4(rt_primary_velocity, 0.0, 0.0));
#endif
			// Read back by this raygen, written again over a front layer or a peeled layer (RT_PRIMARY_OUTPUT).
			rt_primary_outputs_barrier();
		}
#endif
	}
#endif // !RT_PROBE_PASS
#ifdef RT_DEBUG_ENABLED
	{
		const int vis_mode = int(get_rt_param(RT_PARAM_VIS_MODE));
		if (vis_mode == 1 || vis_mode == 13) {
			return debug_reflection_view(vis_mode, ps, r, missed, ray_origin, ray_dir);
		}
		if (vis_mode == RT_VIS_TEXTURE_MIP) {
			return debug_texture_mip_view(ps, r, missed, ray_origin, ray_dir);
		}
		if (vis_mode == RT_VIS_DIRECTIONAL_SHADOW_BLOCKER) {
			return debug_shadow_blocker_view(ps, r, missed, ray_origin, ray_dir);
		}
	}
#endif
	if ((r.flags & HIT_FLAG_DEBUG) != 0u) {
		ps.radiance = r.emissive;
		return false;
	}
#ifdef NRD_ENABLED
	// The hit distance of the ray the primary hit's bounce traced, NRD's "hitT for 1st bounce (recommended baseline)", in
	// its lobe.
	if (nrd_path_stage(ps) == NRD_PATH_BOUNCE) {
		ps.nrd_hit_t = missed ? NRD_MISS_HIT_T : r.hit_t;
		ps.nrd_state = (ps.nrd_state & ~NRD_PATH_STAGE_MASK) | NRD_PATH_DONE;
	}
#endif
	if (missed) {
		// A miss: the light the Environment brings along this ray.
		ps.radiance += ps.throughput * r.emissive;
		return false;
	}
	const vec3 hit_pos = rt_hit_point(ray_origin, ray_dir, r.hit_t);
	// The camera's own ray, as far as the surface it sees: the fog to it is raster's (apply_segment_fog()).
	const bool camera_segment = p_camera_ray && get_total_bounces(ps.packed_bounces_flags) == 0u;
	vec3 offset_normal;
	vec3 next_dir;
	if (!shade_and_bounce(ps, r, ray_origin, ray_dir, camera_segment, offset_normal, next_dir)) {
		return false;
	}
	ray_origin = rt_spawn_point(hit_pos, r, offset_normal);
	ray_dir = next_dir;
	return true;
}

#if defined(RT_TRANSPARENCY_PEELING) && !defined(RT_PROBE_PASS)
// ============================================================================
// TRANSPARENCY PEELING (rendering/pathtracing/max_transparency_layers)
// ============================================================================
// NVIDIA's transparency peeling (49a825dc52 scene_raytracing_raygen.glsl:258-386, its peel hit
// raytracing_closest_hit_common_inc.glsl:843-915) on this raygen's shading: the camera ray's transparent surfaces, the front
// layer ones (RT_MASK_FRONT_LAYER), are traced front to back as the closest hits of rays that each start one float step past
// the last layer (the instances are opaque to traversal unless they cut out). Each layer is lit as an opaque hit is
// (shade_and_bounce(): emission, direct light, the sky's next event estimation), weighed by its coverage and the light the
// layers in front let through; one bounce goes on, among the layers' and the opaque hit's, picked in proportion to its
// throughput (NVIDIA's continuation reservoir), so a pixel still traces one path. The raster transparent pass leaves these
// surfaces out (RenderForwardClusteredPT).

/// The layers the camera rays peel; 0: none (the front layer is traced for its reflection, as without the variant).
uint peel_layer_budget() {
	if (get_rt_param(RT_PARAM_FRONT_LAYER_COUNT) <= 0.0) {
		return 0u;
	}
	return min((uint(get_rt_param(RT_PARAM_FLAGS)) >> RT_PARAM_FLAG_PEEL_LAYERS_SHIFT) & RT_PARAM_FLAG_PEEL_LAYERS_MASK, 64u);
}

/// The nearest front layer surface along p_dir from p_origin between p_tmin and p_tmax (the opaque surface behind, which the
/// hit shaders read as DEPTH_TEXTURE). False where there is none.
bool peel_trace_layer(vec3 p_origin, vec3 p_dir, float p_tmin, float p_tmax, out HitRecord r_layer, out float r_alpha) {
	payload.packed_bounces_flags = set_front_layer_ray(0u);
	payload.hit_t = p_tmax;
	r_alpha = 0.0;
	if (!rt_ray_is_finite(p_origin, p_dir, p_tmax) || !rt_ray_is_finite(p_origin, p_dir, p_tmin)) {
		r_layer = hit_unpack(payload); // An untraceable ray (rt_ray_is_finite()): no layer, as a miss.
		return false;
	}
#ifdef USE_SER
	// Whether the ray hit, and where, from the hit object, as trace_path_ray() reads them: NVIDIA's Vulkan driver gave the
	// raygen back the payload fields it wrote before the call (PT-VK-SER-PAYLOAD-WA.md), and the layers flickered in and
	// out between frames. A miss runs no shader.
	hitObjectEXT hit_object;
	hitObjectTraceRayEXT(hit_object, tlas, RT_RAY_FLAGS, RT_MASK_FRONT_LAYER, 0, 0, 0, p_origin, p_tmin, p_dir, p_tmax, 0);
	if (!hitObjectIsHitEXT(hit_object)) {
		r_layer = hit_unpack(payload);
		return false;
	}
	hitObjectExecuteShaderEXT(hit_object, 0);
	r_layer = hit_unpack(payload);
	r_layer.hit_t = hitObjectGetRayTMaxEXT(hit_object);
#else
	traceRayEXT(tlas, RT_RAY_FLAGS, RT_MASK_FRONT_LAYER, 0, 0, 0, p_origin, p_tmin, p_dir, p_tmax, 0);
	r_layer = hit_unpack(payload);
	if (is_path_terminated(payload.packed_bounces_flags)) {
		return false;
	}
#endif
	r_alpha = clamp(hit_unpack_peel_alpha(payload, r_layer), 0.0, 1.0);
	return true;
}

/// Where the next peel ray starts: one representable float past the layer, which it would hit again otherwise (NVIDIA's step,
/// scene_raytracing_raygen.glsl:332-334).
float peel_next_tmin(float p_t) {
	return uintBitsToFloat(floatBitsToUint(p_t) + 1u);
}

/// The blend mode the layer r was put in the TLAS with (build_tlas()).
uint peel_blend(HitRecord r) {
	return (geometries[r.geometry_idx].flags >> FLAG_PEEL_BLEND_SHIFT) & FLAG_PEEL_BLEND_MASK;
}

/// How much the layer r of alpha p_alpha lets through of what is behind it: Mix (and OIT) and premultiplied alpha cover by
/// their alpha, Add and Subtract cover nothing, Multiply filters by its color (NVIDIA's luminance, per channel here).
vec3 peel_layer_transmittance(HitRecord r, uint p_blend, float p_alpha) {
	if (p_blend == PEEL_BLEND_MUL) {
		return clamp(r.albedo, vec3(0.0), vec3(1.0));
	}
	return vec3(p_blend == PEEL_BLEND_ADD || p_blend == PEEL_BLEND_SUB ? 1.0 : 1.0 - p_alpha);
}

/// Peels the camera ray's transparent layers in front of its first hit, p_opaque_t away (10000 where it missed). ps is the
/// camera path with that hit shaded (at full throughput), r_origin and r_dir its next ray where p_goes_on; on return, ps holds
/// the layers' light over the hit's, attenuated by what they cover, and r_origin / r_dir the ray the path goes on with, if it
/// does (the return value). r_layers: the layers peeled; r_first, r_first_alpha: the nearest one and its coverage (-1: none).
/// r_reactive_alpha: the alpha raster's transparent pass would leave over an opaque surface's 0 when it blends these layers,
/// which FSR2 and FSR 3.1 read as their reactive mask (copy_output_texture()).
bool peel_camera_segment(inout PathState ps, inout vec3 r_origin, inout vec3 r_dir, bool p_goes_on, vec3 p_camera_origin, vec3 p_camera_dir, float p_opaque_t, uint p_budget, out uint r_layers, out HitRecord r_first, out float r_first_alpha, out float r_reactive_alpha) {
	r_layers = 0u;
	r_first_alpha = -1.0;
	r_reactive_alpha = 0.0;
	// Raster blends back to front, each layer's alpha over what is behind it: alpha = s + alpha_behind * m, with s and m its
	// blend state's alpha factors (MaterialStorage::ShaderData::blend_mode_to_blend_attachment()). Front to back, a layer's
	// s counts weighed by the m of the layers in front of it (reactive_through).
	float reactive_through = 1.0;
	vec3 transmittance = vec3(1.0);
	vec3 layers_light = vec3(0.0);
	// The continuation: one of the bounces offered, kept with a chance proportional to its throughput's largest component;
	// the kept one's throughput is then divided by that chance (total_weight / chosen_weight).
	vec3 chosen_throughput = vec3(0.0);
	uint chosen_flags = 0u;
	vec3 chosen_origin = r_origin;
	vec3 chosen_dir = r_dir;
	float chosen_weight = 0.0;
	float chosen_source_weight = 1.0;
	float total_weight = 0.0;
	bool layer_chosen = false;
#ifdef RT_RAY_CONES
	vec3 chosen_cone = vec3(0.0); // A layer's bounce: its cone_width, cone_spread and cone_lobe_scale.
#endif

	float tmin = 0.001;
	for (uint l = 0u; l < p_budget && tmin < p_opaque_t && max(transmittance.r, max(transmittance.g, transmittance.b)) > 1.0 / 256.0; l++) {
		HitRecord r;
		float alpha;
		if (!peel_trace_layer(p_camera_origin, p_camera_dir, tmin, p_opaque_t, r, alpha)) {
			break;
		}
		tmin = peel_next_tmin(r.hit_t);
		if ((r.flags & HIT_FLAG_PASS_THROUGH) != 0u) {
			continue; // vertex() removed the point.
		}
		const uint blend = peel_blend(r);
		if (r_layers == 0u) {
			r_first = r;
			r_first_alpha = blend == PEEL_BLEND_MIX || blend == PEEL_BLEND_PREMUL_ALPHA ? alpha : 0.0;
		}
		r_layers++;
		if ((geometries[r.geometry_idx].flags & FLAG_REACTIVE_MASK_DISABLED) == 0u) {
			// Mix and premultiplied alpha: ONE, ONE_MINUS_SRC_ALPHA. Add: SRC_ALPHA, ONE. Subtract: the same, reverse subtracted.
			// Multiply: DST_ALPHA, ZERO. render_mode reactive_mask_disabled writes no alpha: left out.
			const float s = blend == PEEL_BLEND_ADD ? alpha * alpha : (blend == PEEL_BLEND_SUB ? -alpha * alpha : (blend == PEEL_BLEND_MUL ? 0.0 : alpha));
			const float m = blend == PEEL_BLEND_ADD || blend == PEEL_BLEND_SUB ? 1.0 : (blend == PEEL_BLEND_MUL ? alpha : 1.0 - alpha);
			r_reactive_alpha += s * reactive_through;
			reactive_through *= m;
		}
		if (blend != PEEL_BLEND_MUL) {
			// Its light as raster blends it: by its alpha (Mix, Add, Subtract), whole (premultiplied alpha).
			PathState ls;
			ls.radiance = vec3(0.0);
			ls.source_weight = 1.0;
			ls.throughput = transmittance * (blend == PEEL_BLEND_PREMUL_ALPHA ? 1.0 : alpha);
			// Not sample zero: the per pixel writes are the opaque hit's.
			ls.packed_bounces_flags = pack_bounces(0u, 0u);
			ls.rng_state = ps.rng_state;
#ifdef NRD_ENABLED
			nrd_path_init(ls, false);
#endif
#ifdef RT_RAY_CONES
			path_cone_init_camera(ls, p_camera_dir); // The layer is on the camera ray.
#endif
			vec3 offset_normal;
			vec3 next_dir;
			const bool bounced = shade_and_bounce(ls, r, p_camera_origin, p_camera_dir, true, offset_normal, next_dir);
			ps.rng_state = ls.rng_state;
			layers_light += blend == PEEL_BLEND_SUB ? -ls.radiance : ls.radiance;
			// Subtract takes light away: its bounce is not a continuation.
			const float weight = max(ls.throughput.r, max(ls.throughput.g, ls.throughput.b));
			if (bounced && blend != PEEL_BLEND_SUB && weight > 1e-6) {
				total_weight += weight;
				if (rand(ps.rng_state) * total_weight < weight) {
					chosen_throughput = ls.throughput;
					chosen_flags = ls.packed_bounces_flags;
					chosen_source_weight = ls.source_weight;
					chosen_origin = rt_spawn_point(rt_hit_point(p_camera_origin, p_camera_dir, r.hit_t), r, offset_normal);
					chosen_dir = next_dir;
					chosen_weight = weight;
					layer_chosen = true;
#ifdef RT_RAY_CONES
					chosen_cone = vec3(ls.cone_width, ls.cone_spread, ls.cone_lobe_scale);
#endif
				}
			}
		}
		transmittance *= peel_layer_transmittance(r, blend, alpha);
	}
	// A reactive mask is a weight: Subtract's negative alpha (a float color buffer keeps it in raster) counts as none.
	r_reactive_alpha = clamp(r_reactive_alpha, 0.0, 1.0);
	if (r_layers == 0u) {
		return p_goes_on;
	}

	// The opaque hit, behind the layers.
	ps.radiance = layers_light + transmittance * ps.radiance;
#ifdef NRD_ENABLED
	// What NRD denoises is the opaque hit's light; the layers' is not denoised.
	ps.nrd_emission = layers_light + transmittance * ps.nrd_emission;
	ps.nrd_diffuse_direct *= transmittance;
	ps.nrd_specular_direct *= transmittance;
#endif
	if (p_goes_on) {
		const vec3 throughput = ps.throughput * transmittance;
		const float weight = max(throughput.r, max(throughput.g, throughput.b));
		if (weight > 1e-6) {
			total_weight += weight;
			if (rand(ps.rng_state) * total_weight < weight) {
				chosen_throughput = throughput;
				chosen_flags = ps.packed_bounces_flags;
				chosen_origin = r_origin;
				chosen_dir = r_dir;
				chosen_weight = weight;
				layer_chosen = false;
			}
		}
	}
	if (chosen_weight <= 0.0) {
		return false;
	}
	ps.throughput = chosen_throughput * (total_weight / chosen_weight);
	if (layer_chosen) {
		ps.packed_bounces_flags = chosen_flags | (ps.packed_bounces_flags & SAMPLE_ZERO_FLAG);
		ps.source_weight = chosen_source_weight;
#ifdef RT_RAY_CONES
		ps.cone_width = chosen_cone.x;
		ps.cone_spread = chosen_cone.y;
		ps.cone_lobe_scale = chosen_cone.z;
#endif
#ifdef NRD_ENABLED
		// The rest of the path is a layer's light: not denoised.
		if (nrd_path_stage(ps) != NRD_PATH_PRIMARY) {
			ps.nrd_state = NRD_PATH_SHADED;
		}
#endif
	}
	r_origin = chosen_origin;
	r_dir = chosen_dir;
	return true;
}
#endif // RT_TRANSPARENCY_PEELING
