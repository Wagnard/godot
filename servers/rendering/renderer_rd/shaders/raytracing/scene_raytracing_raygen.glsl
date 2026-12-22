#[raygen]

#version 460

#extension GL_EXT_control_flow_attributes : enable

#VERSION_DEFINES

// clang-format off
#include "raytracing_inc.glsl"
#include "../scene_data_inc.glsl"
// clang-format on

#pragma shader_stage(raygen)
#extension GL_EXT_ray_tracing : enable
#extension GL_EXT_ray_query : enable
#ifdef RT_OPACITY_MICROMAPS
#extension GL_EXT_opacity_micromap : require
#endif
#extension GL_EXT_buffer_reference : require
#extension GL_EXT_buffer_reference2 : require
#extension GL_ARB_gpu_shader_int64 : require
#extension GL_EXT_nonuniform_qualifier : require
#ifdef USE_SER
#extension GL_EXT_shader_invocation_reorder : enable
#endif
#ifdef RT_TIMING_ENABLED
// Environment.RT_DEBUG_TIMING_HEATMAP (NVIDIA's, 49a825dc52 scene_raytracing_raygen.glsl:9-22), on Vulkan with the device
// clock (VK_KHR_shader_clock shaderDeviceClock) only, DXIL having no shader clock: the device clock ticks each pixel's
// raygen took, overlaid after tone mapping (RenderForwardClusteredPT::_render_scene(), copy_to_fb.glsl MODE_TIMING_HEATMAP).
#extension GL_EXT_shader_realtime_clock : require
layout(set = 0, binding = 46, r32f) uniform image2D timing_image;

void store_path_timing(ivec2 p_pixel, uvec2 p_start_clock) {
	const uvec2 end_clock = clockRealtime2x32EXT();
	// Subtracted before the conversion to float, with the low word's borrow.
	const uvec2 elapsed = uvec2(end_clock.x - p_start_clock.x, end_clock.y - p_start_clock.y - uint(end_clock.x < p_start_clock.x));
	float ticks = float(elapsed.y) * 4294967296.0 + float(elapsed.x);
#ifdef RT_FRONT_LAYER_PASS
	// Added to the camera dispatch's: the heatmap shows the whole pixel.
	ticks += imageLoad(timing_image, p_pixel).x;
#endif
	imageStore(timing_image, p_pixel, vec4(ticks));
}
#endif

#define GLSL 1
#define RT_STAGE_RAYGEN 1
#define RT_NO_HIT_BUILTINS 1
// clang-format off
#include "brdf_inc.glsl"
#include "raytracing_common_inc.glsl"
#include "raytracing_hit_inc.glsl"
// clang-format on

// The path tracer's output, RB_TEX_RAYTRACING: its format, or the writes are undefined on Vulkan (D3D12 converts them).
layout(set = 0, binding = 0, rgba16f) uniform image2D image;
// The reflection of the first transparent surface in front of the opaque ones, and that surface's view depth (0: none).
layout(set = 0, binding = 29, rgba16f) uniform image2D front_layer_image;
// Where the front layer pass (RT_FRONT_LAYER_PASS) traces up to: sample 0's camera ray hit distance (10000 where it missed),
// written by the camera's dispatch where that pass runs (RT_PARAM_FRONT_LAYER_COUNT, outside the peeling variant).
layout(set = 0, binding = 51, r32f) uniform image2D front_layer_opaque_t_image;
// NRD's images, declared in every variant as the other denoisers' (raytracing_common_inc.glsl): written in the NRD ones.
// The light of the primary surfaces NRD denoises (RenderRaytracing::nrd_ensure_buffers()): per lobe, its radiance divided
// by the lobe's albedo guide, and the hit distance of the bounce that took it (0 where the bounce took the other lobe).
// The image above then holds the rest, which is not denoised.
layout(set = 0, binding = 41, rgba16f) uniform image2D nrd_diffuse_image;
layout(set = 0, binding = 43, rgba16f) uniform image2D nrd_specular_image;
// NRD's IN_VIEWZ: rt_guide_depth_image (binding 39, raytracing_common_inc.glsl).
// SIGMA's sun (lights_evaluate_sigma_sun()): rgb its light its shadow can take, without that shadow, a the distance to the
// occluder of its ray, which nrd_sigma_frontend.hlsl packs into SIGMA's penumbra and nrd_sigma_backend.hlsl replaces by the
// denoised shadow (effects/nrd_denoiser.cpp).
layout(set = 0, binding = 48, rgba16f) uniform image2D nrd_sun_image;
// rendering/pathtracing/nrd_direct_light_denoising (NRD_DIRECT_LIGHT): the light choice's diffuse light at the primary hit
// over the diffuse albedo, and its distance to the occluder or the light (NRD's README, "Other": "For direct lighting a
// distance to an occluder or a light source is needed"), which NRD's second ReBLUR denoises (effects/nrd_denoiser.cpp).
// That light then leaves nrd_diffuse_image.
layout(set = 0, binding = 49, rgba16f) uniform image2D nrd_direct_image;
#ifdef NRD_ENABLED
// Past NRD's CommonSettings::denoisingRange (500000 by default, effects/nrd_denoiser.cpp): NRD leaves the pixel out.
#define NRD_SKY_VIEW_Z 1e7
#endif
layout(set = 0, binding = 1) uniform accelerationStructureEXT tlas;

layout(location = 0) rayPayloadEXT PathPayload payload;

layout(set = 1, binding = 0) uniform texture2D bindless_textures[];

#include "raytracing_samplers_inc.glsl"

// clang-format off
layout(set = 0, binding = 3, std430) readonly buffer GeometryBuffer {
	GeometryData geometries[];
};

layout(set = 0, binding = 5, std430) readonly buffer MaterialBuffer {
	MaterialData materials[];
};

// The previous frame's instance transforms, as the closest hit reads them for the velocity: the specular motion vectors
// (DLSS_RR_SPECULAR_MOTION_VECTORS) move the surfaces their ray queries meet (raytracing_shade_inc.glsl). Declared in
// every variant, as the denoisers' images.
layout(set = 0, binding = 4, std430) readonly buffer MotionIndexBuffer {
	int motion_indices[];
};

layout(set = 0, binding = 32, std430) readonly buffer MotionTransforms {
	InstanceMotionData motion_transforms[];
};
// clang-format on

#include "raytracing_lights_inc.glsl"

#ifdef USE_RADIANCE_OCTMAP_ARRAY

layout(set = 0, binding = 7) uniform texture2DArray radiance_octmap;
layout(set = 0, binding = 8) uniform sampler radiance_sampler;

// Array-backed octahedral radiance: roughness selects the prefiltered array
// layer (with a blend between adjacent layers). Ray/hit stages have no
// screen-space derivatives, so the intra-layer mip is fixed at 0.0; roughness is
// represented entirely by the layer selection.
vec3 radiance_octmap_sample(vec2 p_oct_uv, float p_roughness) {
	float layer;
	float blend = modf(clamp(p_roughness, 0.0, 1.0) * MAX_ROUGHNESS_LOD, layer);
	vec3 a = textureLod(sampler2DArray(radiance_octmap, radiance_sampler), vec3(p_oct_uv, layer), 0.0).rgb;
	vec3 b = textureLod(sampler2DArray(radiance_octmap, radiance_sampler), vec3(p_oct_uv, layer + 1.0), 0.0).rgb;
	return mix(a, b, blend);
}

#else

layout(set = 0, binding = 7) uniform texture2D radiance_octmap;
layout(set = 0, binding = 8) uniform sampler radiance_sampler;

// Single-texture octahedral radiance: roughness maps to the mip LOD.
vec3 radiance_octmap_sample(vec2 p_oct_uv, float p_roughness) {
	return textureLod(sampler2D(radiance_octmap, radiance_sampler), p_oct_uv, clamp(p_roughness, 0.0, 1.0) * MAX_ROUGHNESS_LOD).rgb;
}

#endif // USE_RADIANCE_OCTMAP_ARRAY

// clang-format off
#include "raytracing_environment_inc.glsl"
#include "raytracing_motion_inc.glsl"
layout(set = 0, binding = 54, rgba16f) uniform readonly image2D previous_emission;
layout(set = 0, binding = 55, rgba16f) uniform writeonly image2D current_emission;
#ifdef DLSS_RR_ENABLED
vec3 diffuse_emission = vec3(0.0);
#endif
#include "raytracing_shade_inc.glsl"
// clang-format on

// The probes of the instances the raster pass draws (RendererRD::PTProbes, mirrored as its MAX_PROBES and RAYS): per probe
// its position and generation (w: -1 when unused this frame), then per ray its radiance and direction, reduced into SH by
// pt_probe_reduce.glsl.
#define RT_PROBE_MAX 128u
#define RT_PROBE_RAYS 64u
layout(set = 0, binding = 31, std430) restrict buffer RTProbes {
	vec4 probe_data[];
};

// A dispatch of depth 2 (the camera's has depth 1): x the ray, y the probe; its second layer only marks it. Begins the probe
// ray's path in ps, which main()'s path loop traces; false where this invocation traces none.
bool probe_path_begin(out PathState ps, out vec3 r_origin, out vec3 r_dir) {
	const uint ray = gl_LaunchIDEXT.x;
	const uint probe = gl_LaunchIDEXT.y;
	const vec4 position = probe_data[probe];
	if (gl_LaunchIDEXT.z != 0u || ray >= RT_PROBE_RAYS || probe >= RT_PROBE_MAX || position.w < 0.0) {
		return false;
	}

	ps.radiance = vec3(0.0);
	ps.throughput = vec3(1.0);
	// As the ray a traced surface sends after its diffuse bounce, so the probe gets the indirect light such a surface there
	// would: no per pixel writes (they are the primary ray's), and a miss takes the Environment's ambient light.
	ps.source_weight = 1.0;
	ps.packed_bounces_flags = pack_bounces(1u, 1u) | NON_SINGULAR_PATH_FLAG;
	ps.rng_state = init_rng(uvec2(ray, probe), uint(get_rt_param(RT_PARAM_FRAME_INDEX)), 0x5052u);
#ifdef NRD_ENABLED
	nrd_path_init(ps, false);
#endif
#ifdef RT_RAY_CONES
	// A probe has no pixel: no cone, its rays' hits read their textures as without the variant.
	ps.cone_width = 0.0;
	ps.cone_spread = 0.0;
	ps.cone_lobe_scale = 0.0;
#endif

	// Uniform over the sphere, stratified in height.
	const float z = 1.0 - 2.0 * ((float(ray) + rand(ps.rng_state)) / float(RT_PROBE_RAYS));
	const float phi = 2.0 * PI * rand(ps.rng_state);
	const float radius = sqrt(max(1.0 - z * z, 0.0));
	r_origin = position.xyz;
	r_dir = vec3(radius * cos(phi), radius * sin(phi), z);
	// Its direction for pt_probe_reduce.glsl now, its light once traced (probe_path_store()): nothing of it stays live
	// across the path's trace calls.
	probe_data[RT_PROBE_MAX + (probe * RT_PROBE_RAYS + ray) * 2u + 1u] = vec4(r_dir, 0.0);
	return true;
}

// The probe ray's light, which pt_probe_reduce.glsl reduces into the probe's SH with its direction.
void probe_path_store(vec3 p_radiance) {
	probe_data[RT_PROBE_MAX + (gl_LaunchIDEXT.y * RT_PROBE_RAYS + gl_LaunchIDEXT.x) * 2u] = vec4(p_radiance, 0.0);
}

bool inside_front_layer_rect(uvec2 p_pixel) {
	return all(greaterThanEqual(p_pixel, front_layer_rect.xy)) && all(lessThan(p_pixel, front_layer_rect.zw));
}

/// Where the front layer ray of a camera ray starts: raster clips the transparent surfaces at the near plane, so one nearer to
/// a perspective camera is not drawn, and it must not hide the drawn one behind it. front_layer_rect leaves out the same ones
/// (RenderRaytracing::build_tlas()). An orthogonal camera's rays start on that plane (camera_ray()).
float front_layer_tmin(vec3 p_direction) {
	if (scene_data_block.data.projection_matrix[3][3] != 0.0) {
		return 0.001;
	}
	const vec3 camera_back = vec3(scene_data_block.data.inv_view_matrix[0].z, scene_data_block.data.inv_view_matrix[1].z, scene_data_block.data.inv_view_matrix[2].z);
	return max(scene_data_block.data.z_near / dot(p_direction, -normalize(camera_back)), 0.001);
}

#ifdef RT_DEBUG_ENABLED
/// View 23: what transparency costs the camera ray, as NVIDIA's heatmap draws its peeled layers (49a825dc52
/// scene_raytracing_raygen.glsl:406-413), green (none) to yellow (2) to red (4 or more): its pass-through hits (points a
/// material's vertex() removed) and the front layer surface (the first transparent surface before the opaque one, whose
/// reflection is traced). The raster transparent pass draws the transparent surfaces.
void debug_transparency_layers(uvec2 p_pixel, vec3 p_origin, vec3 p_direction) {
	float layers = 0.0;
	float opaque_t = 10000.0;
	vec3 ray_origin = p_origin;
	for (uint i = 0u; i < 16u; i++) {
		if (!rt_ray_is_finite(ray_origin, p_direction, 10000.0)) {
			break; // An untraceable ray (rt_ray_is_finite()).
		}
		// As the camera ray of sample 0: its miss writes the primary guides. Its depth and motion vector are kept here, the
		// motion of the surfaces left out (a debug view).
		payload.packed_bounces_flags = set_sample_zero(0u);
		payload.hit_t = 0.0;
		traceRayEXT(tlas, RT_RAY_FLAGS, RT_MASK_CAMERA, 0, 0, 0, ray_origin, 0.001, p_direction, 10000.0, 0);
		const bool missed = is_path_terminated(payload.packed_bounces_flags);
		const HitRecord r = hit_unpack(payload);
		const vec3 primary_pos = rt_camera_relative(ray_origin, p_direction, missed ? 1.0 : r.hit_t);
		rt_primary_depth = missed ? 0.0 : rt_ndc_depth(primary_pos);
		rt_primary_velocity = missed ? rt_background_motion_vector(primary_pos) : rt_motion_vector(primary_pos, vec3(0.0));
		if (missed) {
			break;
		}
		const vec3 hit_pos = rt_hit_point(ray_origin, p_direction, r.hit_t);
		if ((r.flags & HIT_FLAG_PASS_THROUGH) == 0u) {
			opaque_t = distance(p_origin, hit_pos);
			break;
		}
		layers += 1.0;
		ray_origin = rt_spawn_point(hit_pos, r, p_direction);
	}
#ifdef RT_TRANSPARENCY_PEELING
	// rendering/pathtracing/max_transparency_layers: the layers the camera rays peel (peel_camera_segment()).
	const uint peel_budget = peel_layer_budget();
	if (peel_budget > 0u) {
		vec3 transmittance = vec3(1.0);
		float tmin = 0.001;
		for (uint l = 0u; l < peel_budget && tmin < opaque_t && max(transmittance.r, max(transmittance.g, transmittance.b)) > 1.0 / 256.0; l++) {
			HitRecord r;
			float alpha;
			if (!peel_trace_layer(p_origin, p_direction, tmin, opaque_t, r, alpha)) {
				break;
			}
			tmin = peel_next_tmin(r.hit_t);
			if ((r.flags & HIT_FLAG_PASS_THROUGH) == 0u) {
				layers += 1.0;
				transmittance *= peel_layer_transmittance(r, peel_blend(r), alpha);
			}
		}
	} else
#endif
			if (get_rt_param(RT_PARAM_FRONT_LAYER_COUNT) > 0.0 && rt_ray_is_finite(p_origin, p_direction, max(opaque_t, front_layer_tmin(p_direction)))) {
		const float front_tmin = front_layer_tmin(p_direction);
		payload.packed_bounces_flags = set_front_layer_ray(0u);
		payload.hit_t = opaque_t;
		traceRayEXT(tlas, RT_RAY_FLAGS, RT_MASK_FRONT_LAYER, 0, 0, 0, p_origin, front_tmin, p_direction, max(opaque_t, front_tmin), 0);
		if (!is_path_terminated(payload.packed_bounces_flags) && (hit_unpack(payload).flags & HIT_FLAG_PASS_THROUGH) == 0u) {
			layers += 1.0;
		}
	}
	const float heat_x = clamp(layers * 0.25, 0.0, 1.0);
	const vec3 heat = heat_x < 0.5 ? mix(vec3(0.0, 1.0, 0.0), vec3(1.0, 1.0, 0.0), heat_x * 2.0) : mix(vec3(1.0, 1.0, 0.0), vec3(1.0, 0.0, 0.0), heat_x * 2.0 - 1.0);
	const ivec2 pixel = ivec2(p_pixel);
	imageStore(image, pixel, vec4(heat, 1.0));
#ifndef RT_TRANSPARENCY_PEELING
	if (get_rt_param(RT_PARAM_FRONT_LAYER_COUNT) > 0.0) {
		imageStore(front_layer_image, pixel, vec4(0.0));
	}
#endif
#ifdef NRD_ENABLED
	// Nothing for NRD to add back (raytracing_nrd_composite.glsl).
	imageStore(nrd_diffuse_image, pixel, vec4(0.0));
	imageStore(nrd_specular_image, pixel, vec4(0.0));
	imageStore(rt_guide_depth_image, pixel, vec4(NRD_SKY_VIEW_Z));
	imageStore(nrd_sun_image, pixel, vec4(0.0, 0.0, 0.0, NRD_MISS_HIT_T));
#ifdef NRD_DIRECT_LIGHT
	imageStore(nrd_direct_image, pixel, vec4(0.0));
#endif
#endif
#ifdef DLSS_RR_ENABLED
	imageStore(rt_guide_depth_image, pixel, vec4(rt_primary_depth));
#endif
	rt_primary_outputs_store(pixel);
}
#endif // RT_DEBUG_ENABLED

#ifdef RT_TRANSPARENCY_PEELING
#ifdef DLSS_RR_ENABLED
// The coverage from which the nearest peeled layer is the pixel's surface for Ray Reconstruction: the default of NVIDIA's
// rendering/pathtracing/transparency_dominant_layer_alpha (not a setting here).
#define PEEL_DOMINANT_ALPHA 0.5

/// Ray Reconstruction's guides where the nearest peeled layer r covers p_alpha >= PEEL_DOMINANT_ALPHA of what is behind it,
/// as NVIDIA's dlss_rr_composite_peel_guides() (49a825dc52 raytracing_closest_hit_common_inc.glsl:784-811): the albedos
/// composited over the opaque surface's by its coverage, the normal and roughness blended by it, and the specular hit
/// distance (or specular motion vectors), motion and depth the layer's, consistent with its normal (DLSS-RR Integration
/// Guide, 3.4.1). Returns its NDC depth, for the depth guide.
float peel_write_dominant_guides(HitRecord r, float p_alpha, vec3 p_origin, vec3 p_dir) {
	const ivec2 pixel = ivec2(gl_LaunchIDEXT.xy);
	const vec3 hit_pos = rt_hit_point(p_origin, p_dir, r.hit_t);
	const vec3 camera_relative = rt_camera_relative(p_origin, p_dir, r.hit_t);
	const vec3 V = -p_dir;
	const vec3 N = consistentShadingNormal(r.normal, r.geometry_normal, V); // The shading's (shade_and_bounce()).
	const float NdotV = max(dot(N, V), 0.0001);
	const float behind = 1.0 - p_alpha;
	// The layer's own motion: a motion ray, only where it may have moved.
	const vec3 layer_motion = rt_motion_trace(p_origin, p_dir, r.hit_t, RT_MASK_FRONT_LAYER, r.geometry_idx);
	const vec2 layer_motion_vector = rt_motion_vector(camera_relative, layer_motion);

	const vec3 diffuse = imageLoad(dlss_rr_diffuse_albedo, pixel).rgb * behind + DLSSRR_encodeDiffuseAlbedo(DLSSRR_computeDiffuseAlbedo(r.albedo, r.metalness)) * p_alpha;
	imageStore(dlss_rr_diffuse_albedo, pixel, vec4(diffuse, 1.0));
	const vec3 layer_specular = DLSSRR_computeSpecularAlbedo(r.albedo, r.metalness, specular_to_f0(r.specular), r.roughness, NdotV);
	const vec3 specular = imageLoad(dlss_rr_specular_albedo, pixel).rgb * behind + layer_specular * p_alpha;
	// The layer's motion replaces that of what is behind, and so does its history mark (motion_vector_history_rejection.glsl).
	const float history_mark = (geometries[r.geometry_idx].flags & FLAG_PICTURE_CHANGED) != 0u ? 2.0 : 1.0;
	imageStore(dlss_rr_specular_albedo, pixel, vec4(clamp(specular, vec3(0.04), vec3(1.0)), history_mark));
	const vec4 normal_roughness = imageLoad(dlss_rr_normal_roughness, pixel);
	vec3 normal = mix(normal_roughness.xyz, N, p_alpha);
	normal = dot(normal, normal) > 0.0 ? normalize(normal) : N;
	imageStore(dlss_rr_normal_roughness, pixel, vec4(normal, mix(normal_roughness.w, r.roughness, p_alpha)));

#ifdef DLSS_RR_SPECULAR_MOTION_VECTORS
	float spec_hit_dist;
	const vec2 specular_motion_vector = rt_specular_motion_vector(r, r.roughness, p_origin, p_dir, layer_motion_vector, layer_motion, spec_hit_dist);
	imageStore(dlss_rr_specular_motion_vectors, pixel, vec4(specular_motion_vector, 0.0, 0.0));
#else
	// As shade_and_bounce()'s: the reflection ray's nearest hit (rt_specular_trace()).
	float spec_hit_dist = -1.0;
	const vec3 spec_dir = reflect(-V, N);
	const vec3 spec_origin = rt_spawn_point(hit_pos, r, spec_dir);
	// An untraceable ray (rt_ray_is_finite()): no reflection distance, as a rough surface.
	if (r.roughness < MAX_DENOISER_SPECULAR_HIT_THRESHOLD && rt_ray_is_finite(spec_origin, spec_dir, 10000.0)) {
		float spec_t;
		vec3 unused_motion;
		spec_hit_dist = rt_specular_trace(spec_origin, spec_dir, false, spec_t, unused_motion) ? spec_t : DLSS_RR_BACKGROUND_HIT_DISTANCE;
	}
#endif
	imageStore(dlss_rr_specular_hit_dist, pixel, vec4(spec_hit_dist));
	// Its motion, with its depth (NVIDIA's dominant layer writes both, raytracing_closest_hit_common_inc.glsl:892-895).
	rt_primary_velocity = layer_motion_vector;
	rt_primary_outputs_barrier(); // The specular guides, before the path's later traces (RT_PRIMARY_OUTPUT).
	return rt_ndc_depth(camera_relative);
}
#endif // DLSS_RR_ENABLED
#endif // RT_TRANSPARENCY_PEELING

#ifdef RT_LAYOUT_STUB
// A custom hit group's binary holds this stage for its declarations only, never in a pipeline
// (SceneShaderRaytracing::_variant_stage_sources()): its reflection must be the real stage's. An unsized descriptor array
// is runtime-sized only where a non-constant index reads it (glslang sizes an unread one to 1), so the stub reads the
// bindless textures once, as the real stage does.
void main() {
	const vec4 unused = textureLod(sampler2D(bindless_textures[nonuniformEXT(gl_LaunchIDEXT.x)], SAMPLER_LINEAR_CLAMP), vec2(0.0), 0.0);
}
#else
mat4 camera_inv_view() {
	return transpose(mat4(scene_data_block.data.inv_view_matrix[0],
			scene_data_block.data.inv_view_matrix[1],
			scene_data_block.data.inv_view_matrix[2],
			vec4(0.0, 0.0, 0.0, 1.0)));
}

bool camera_orthogonal() {
	return scene_data_block.data.projection_matrix[3][3] != 0.0;
}

// The pixel's camera ray, as both ray generation shaders (the camera's and the front layer pass's) trace it.
void camera_ray(uvec2 p_pixel, out vec4 r_origin, out vec4 r_direction) {
	const vec2 pixel_center = vec2(p_pixel) + vec2(0.5);
	const vec2 in_uv = pixel_center / vec2(gl_LaunchSizeEXT.xy);
	vec2 d = in_uv * 2.0 - 1.0;

	const mat4 inv_view = camera_inv_view();
	vec4 target = scene_data_block.data.inv_projection_matrix * vec4(d.x, d.y, 1.0, 1.0);
	if (camera_orthogonal()) {
		// An orthogonal projection: parallel rays from the pixel's point on the near plane (NDC z = 1, reverse Z), where
		// raster clips, as NVIDIA (49a825dc52 scene_raytracing_raygen.glsl:166-171, which starts them at the camera plane).
		r_origin = inv_view * vec4(target.xyz / target.w, 1.0);
		r_direction = vec4(normalize((inv_view * vec4(0.0, 0.0, -1.0, 0.0)).xyz), 0.0);
	} else {
		r_origin = inv_view * vec4(0.0, 0.0, 0.0, 1.0);
		r_direction = inv_view * vec4(normalize(target.xyz), 0);
	}
}

#ifdef RT_FRONT_LAYER_PASS
// The front layer pass: the first transparent surface before the camera ray's opaque hit, and one path along its
// reflection, for the raster transparent pass (RenderForwardClustered::front_layer_reflection). A ray generation shader and
// a dispatch of its own, after the camera's (RenderForwardClusteredPT::_render_scene()), as RTXGI traces its probes: in the
// camera's shader, its path loop was a second copy of the whole shading (trace_path_ray()), which Intel's driver took
// seconds more to compile (Arc Pro B50). The camera's dispatch leaves it the opaque hit's distance
// (front_layer_opaque_t_image) and Ray Reconstruction's guides. Not a primary ray: no depth or motion; it adjusts those
// guides where the surface's reflection matters (below). Not in the peeling variant, whose camera rays peel the transparent
// surfaces into the image (SceneShaderRaytracing::has_front_layer_pass()).
#ifdef RT_TRANSPARENCY_PEELING
#error "The front layer pass is not built for the peeling variant."
#endif
void main() {
#ifdef RT_TIMING_ENABLED
	const uvec2 start_clock = clockRealtime2x32EXT();
#endif
	const uvec2 pixel = gl_LaunchIDEXT.xy;
#ifdef RT_DEBUG_ENABLED
	// The camera's dispatch drew this view alone (debug_transparency_layers()).
	if (int(get_rt_param(RT_PARAM_VIS_MODE)) == RT_VIS_TRANSPARENCY_LAYERS) {
		return;
	}
#endif
	if (!inside_front_layer_rect(pixel)) {
		imageStore(front_layer_image, ivec2(pixel), vec4(0.0)); // No such surface there: no ray.
		return;
	}
	vec4 origin;
	vec4 direction;
	camera_ray(pixel, origin, direction);
	const uint samples_per_pixel = RT_GET_SAMPLE_COUNT();
	const uint frame_index = uint(get_rt_param(RT_PARAM_FRAME_INDEX));
	const uint max_bounces = RT_GET_MAX_BOUNCES();
	const float opaque_t = imageLoad(front_layer_opaque_t_image, ivec2(pixel)).x;
	const float front_tmin = front_layer_tmin(direction.xyz);

	vec4 front_layer = vec4(0.0);
	if (get_rt_param(RT_PARAM_FRONT_LAYER_COUNT) > 0.0 && rt_ray_is_finite(origin.xyz, direction.xyz, max(opaque_t, front_tmin))) {
		uint front_rng_state = init_rng(pixel, frame_index, samples_per_pixel);
		payload.packed_bounces_flags = set_front_layer_ray(0u);
		payload.hit_t = opaque_t; // Read by the hit shaders as DEPTH_TEXTURE (rt_depth_buffer_value()).
#ifdef USE_SER
		// Whether the ray hit, and where, from the hit object, as trace_path_ray() and peel_trace_layer() read them, not from
		// the two payload fields written above: NVIDIA's Vulkan driver handed them back to the raygen as written before the
		// call, for every pixel, depending on unrelated code after it (PT-VK-FRONT-LAYER-PAYLOAD-WA.md, the defect of
		// PT-VK-SER-PAYLOAD-WA.md). A miss runs no shader.
		hitObjectEXT front_hit_object;
		hitObjectTraceRayEXT(front_hit_object, tlas, RT_RAY_FLAGS, RT_MASK_FRONT_LAYER, 0, 0, 0, origin.xyz, front_tmin, direction.xyz, max(opaque_t, front_tmin), 0);
		const bool front_hit = hitObjectIsHitEXT(front_hit_object);
		if (front_hit) {
			hitObjectExecuteShaderEXT(front_hit_object, 0);
		}
		HitRecord fr = hit_unpack(payload);
		fr.hit_t = front_hit ? hitObjectGetRayTMaxEXT(front_hit_object) : 0.0;
#else
		traceRayEXT(tlas, RT_RAY_FLAGS, RT_MASK_FRONT_LAYER, 0, 0, 0, origin.xyz, front_tmin, direction.xyz, max(opaque_t, front_tmin), 0);
		const bool front_hit = !is_path_terminated(payload.packed_bounces_flags);
		const HitRecord fr = hit_unpack(payload);
#endif

		if (front_hit && (fr.flags & (HIT_FLAG_PASS_THROUGH | HIT_FLAG_DEBUG)) == 0u) {
			const mat4 inv_view = camera_inv_view();
			float view_depth = fr.hit_t * dot(direction.xyz, -normalize(inv_view[2].xyz));
			if (camera_orthogonal()) {
				// From the camera plane: an orthogonal camera's rays start on its near plane (a perspective camera's at the eye).
				view_depth += dot(origin.xyz - inv_view[3].xyz, -normalize(inv_view[2].xyz));
			}
			const vec3 front_dir = front_layer_reflection_dir(fr, direction.xyz, front_rng_state);
#ifdef DLSS_RR_ENABLED
			// Ray Reconstruction's albedo and roughness guides blend toward this surface where its reflection dominates
			// (DLSS-RR Integration Guide, 3.4.1): its specular albedo (with the geometry normal, so the waves of a normal map
			// do not make the guides noisy) and roughness, and its diffuse albedo.
			const float front_NdotV = max(dot(fr.geometry_normal, -direction.xyz), 0.0001);
			const vec3 front_specular_albedo = DLSSRR_computeSpecularAlbedo(fr.albedo, fr.metalness, specular_to_f0(fr.specular), fr.roughness, front_NdotV);
			const float front_reflectance = clamp(dot(front_specular_albedo, vec3(1.0 / 3.0)), 0.0, 1.0);
			const float front_roughness = fr.roughness;
			const vec3 front_diffuse_albedo = DLSSRR_computeDiffuseAlbedo(fr.albedo, fr.metalness);
			const vec3 front_normal = fr.geometry_normal;
			// Where its reflection dominates, the motion vector is this surface's too (below). Before the reflection's path, while
			// the hit object is at hand; a surface that cannot have moved costs nothing more than its data's tests.
			const vec3 front_relative = rt_camera_relative(origin.xyz, direction.xyz, fr.hit_t);
			vec3 front_motion = vec3(0.0);
			if (front_reflectance >= 0.5) {
#ifdef USE_SER
				bool front_motion_ray;
				front_motion = rt_hit_object_motion(front_hit_object, front_relative, front_motion_ray);
#else
				const bool front_motion_ray = true;
#endif
				if (front_motion_ray) {
					front_motion = rt_motion_trace(origin.xyz, direction.xyz, fr.hit_t, RT_MASK_FRONT_LAYER, fr.geometry_idx);
				}
			}
#endif

			PathState rs;
			rs.radiance = vec3(0.0);
			rs.throughput = vec3(1.0);
			// As deep as a camera path; not sample zero: no primary writes. Along the transparent surface's specular lobe:
			// a miss takes the reflected light, as the raster transparent pass reflects.
			rs.source_weight = reflected_source_weight(fr.roughness);
			rs.packed_bounces_flags = set_specular_lobe(pack_bounces(0u, 0u), true);
			if (fr.roughness > SINGULAR_ROUGHNESS_MAX) {
				rs.packed_bounces_flags |= NON_SINGULAR_PATH_FLAG;
			}
			rs.rng_state = front_rng_state;
#ifdef NRD_ENABLED
			nrd_path_init(rs, false);
#endif
#ifdef RT_RAY_CONES
			// The camera's cone, reflected in the front layer surface's specular lobe.
			path_cone_init_camera(rs, direction.xyz);
			path_cone_bounce(rs, fr.hit_t, true, fr.roughness, fr.cone_curvature_spread);
#endif
			vec3 ray_origin = rt_spawn_point(rt_hit_point(origin.xyz, direction.xyz, fr.hit_t), fr, front_dir);
			vec3 ray_dir = front_dir;
			// The reflected point's direct light and one indirect bounce, as Lumen's front layer reflections: a full path
			// for every pixel of a window close to the camera doubled the cost of the trace.
			uint front_layer_bounces = min(max_bounces, 1u);
			float front_reflection_t = -1.0; // -1 when the reflection reaches the sky.
			[[dont_unroll]] for (uint bounce = 0u; bounce <= front_layer_bounces; bounce++) {
				if (bounce == front_layer_bounces) {
					rs.packed_bounces_flags = set_unextended(rs.packed_bounces_flags);
				}
				// Reflections off a window diverge as much as camera bounces: regrouped by what they hit (with SER).
				float hit_t;
				const bool reflected_ray = get_total_bounces(rs.packed_bounces_flags) == 0u;
				const bool goes_on = trace_path_ray(rs, ray_origin, ray_dir, hit_t, false);
				if (path_retry_cutouts || path_drop_count != 0u) {
					bounce--;
					continue;
				}
				if (reflected_ray) {
					// The distance of what is reflected, whether the path goes on from it or ends there (an unshaded surface, the
					// last bounce); 0 for a miss.
					front_reflection_t = hit_t > 0.0 ? hit_t : -1.0;
				}
				if (!goes_on) {
					break;
				}
			}
			front_layer = vec4(rs.radiance, view_depth);

#ifdef DLSS_RR_ENABLED
			// Ray Reconstruction's guides describe the opaque surface behind, and it took the reflection of a transparent
			// surface in front (water, a window) for noise on that surface and smeared it. As the DLSS-RR Integration Guide
			// recommends (3.4.1, 3.4.8): the albedo and roughness guides blend toward the transparent surface's by its
			// reflectance, and where its reflection dominates, depth, normal and specular hit distance are all the
			// transparent surface's, consistent with each other as the guide requires without specular motion vectors.
			// The reflectance comes from the geometry normal, so the switch follows the view angle, not a normal map's waves.
			// The camera's dispatch wrote them for the opaque surface, the depth guide included (rt_guide_depth_image).
			{
				const ivec2 guide_pixel = ivec2(pixel);
				const vec3 diffuse_albedo = imageLoad(dlss_rr_diffuse_albedo, guide_pixel).rgb;
				const vec4 specular_albedo = imageLoad(dlss_rr_specular_albedo, guide_pixel);
				const vec4 normal_roughness = imageLoad(dlss_rr_normal_roughness, guide_pixel);
				// The mark of a picture that just changed behind it (motion_vector_history_rejection.glsl) stays while the pixel keeps
				// the motion of what is behind; below, a dominating reflection takes its own.
				const float history_mark = front_reflectance >= 0.5 ? 1.0 : max(specular_albedo.a, 1.0);
				// The floor of DLSSRR_encodeDiffuseAlbedo() (brdf_inc.glsl, not included in the raygen).
				imageStore(dlss_rr_diffuse_albedo, guide_pixel, vec4(max(mix(diffuse_albedo, front_diffuse_albedo, front_reflectance), vec3(0.001)), 1.0));
				imageStore(dlss_rr_specular_albedo, guide_pixel, vec4(clamp(mix(specular_albedo.rgb, vec3(front_reflectance), front_reflectance), vec3(0.04), vec3(1.0)), history_mark));
				const float roughness = mix(normal_roughness.w, front_roughness, front_reflectance);
				if (front_reflectance >= 0.5) {
					imageStore(dlss_rr_normal_roughness, guide_pixel, vec4(front_normal, roughness));
					imageStore(dlss_rr_specular_hit_dist, guide_pixel, vec4(front_reflection_t < 0.0 ? DLSS_RR_BACKGROUND_HIT_DISTANCE : front_reflection_t));
#ifdef DLSS_RR_SPECULAR_MOTION_VECTORS
					// The motion of the reflection, as the hit distance tells it: the virtual point behind the surface along
					// the view ray, which moves with the surface as rt_specular_motion_vector()'s; what it reflects is taken as still
					// (the path traced through it leaves no ray to find its motion).
					const float front_virtual_t = fr.hit_t + (front_reflection_t < 0.0 ? rt_background_motion_t() : front_reflection_t);
					const vec3 front_virtual_motion = front_reflection_t < 0.0 ? vec3(0.0) : front_motion + reflect(-front_motion, front_normal);
					imageStore(dlss_rr_specular_motion_vectors, guide_pixel, vec4(rt_motion_vector(rt_camera_relative(origin.xyz, direction.xyz, front_virtual_t), front_virtual_motion), 0.0, 0.0));
#endif
					// NDC, as rt_primary_depth, and the motion of the same surface (DLSS-RR Integration Guide, 3.4.7: the "same depth
					// data used to generate motion vector data"), as NVIDIA's dominant peeled layer (peel_write_dominant_guides()).
					imageStore(rt_guide_depth_image, guide_pixel, vec4(rt_ndc_depth(front_relative)));
					imageStore(rt_velocity_image, guide_pixel, vec4(rt_motion_vector(front_relative, front_motion), 0.0, 0.0));
				} else {
					imageStore(dlss_rr_normal_roughness, guide_pixel, vec4(normal_roughness.xyz, roughness));
				}
			}
#endif
		}
	}
	imageStore(front_layer_image, ivec2(pixel), front_layer);
#ifdef RT_TIMING_ENABLED
	store_path_timing(ivec2(pixel), start_clock);
#endif
}
#else
// A probe dispatch (depth 2: probe_path_begin()) and the bounce its path starts at.
#define RT_PROBE_DISPATCH (gl_LaunchSizeEXT.z == 2u)
#define RT_PATH_FIRST_BOUNCE (RT_PROBE_DISPATCH ? 1u : 0u)

void main() {
	const bool probe_dispatch = RT_PROBE_DISPATCH;
#ifdef RT_TIMING_ENABLED
	const uvec2 start_clock = clockRealtime2x32EXT();
#endif

	uvec2 pixel = gl_LaunchIDEXT.xy;
	vec4 origin;
	vec4 direction;
	camera_ray(pixel, origin, direction);
#ifdef RT_DEBUG_ENABLED
	if (!probe_dispatch && int(get_rt_param(RT_PARAM_VIS_MODE)) == RT_VIS_TRANSPARENCY_LAYERS) {
		debug_transparency_layers(pixel, origin.xyz, direction.xyz);
		return;
	}
#endif

	// Sample count from specialization constant, frame index from uniform
	const uint samples_per_pixel = RT_GET_SAMPLE_COUNT();
	uint frame_index = uint(get_rt_param(RT_PARAM_FRAME_INDEX));

	// Accumulate multiple samples per pixel
	vec3 total_radiance = vec3(0.0);
	float opaque_t = 10000.0;
#ifdef NRD_ENABLED
	// The samples' light split for NRD (PathState::nrd_*): what is not denoised, each lobe's light, and per lobe the sum and
	// count of the hit distances of the samples whose bounce took it. Every sample's camera ray is the same, so they share
	// the primary hit and its lobe threshold: with several samples per pixel, they all take its lobe.
	vec3 nrd_emission = vec3(0.0);
	vec3 nrd_diffuse = vec3(0.0);
	vec3 nrd_specular = vec3(0.0);
	vec2 nrd_hit_t_sum = vec2(0.0);
	vec2 nrd_hit_t_count = vec2(0.0);
	// SIGMA's sun: its light summed over the samples, and the first sample's distance to the occluder (SIGMA takes one
	// visibility ray's).
	vec3 nrd_sun = vec3(0.0);
	float nrd_sun_occluder_t = NRD_MISS_HIT_T;
#ifdef NRD_DIRECT_LIGHT
	// The direct light signal: the samples' sum, the first sample's hit distance (its light choice and shadow ray).
	vec3 nrd_direct = vec3(0.0);
	float nrd_direct_hit_t = 0.0;
#endif
#endif

	const uint max_bounces = RT_GET_MAX_BOUNCES();
#ifdef RT_TRANSPARENCY_PEELING
	uint peel_budget = peel_layer_budget();
#ifdef RT_DEBUG_ENABLED
	// The other debug views show the opaque surfaces, as without the variant.
	if (int(get_rt_param(RT_PARAM_VIS_MODE)) != 0) {
		peel_budget = 0u;
	}
#endif
	// Sample 0's nearest peeled layer (its distance, -1: none), and its coverage when it covers what is behind (-1: not).
	HitRecord peel_first;
	float peel_first_t = -1.0;
	float peel_first_alpha = -1.0;
	// Sample 0's reactive alpha of the peeled layers (peel_camera_segment()), returned to copy_output_texture() as 1 minus it.
	float peel_reactive_alpha = 0.0;
#endif

	// A probe dispatch traces its probe ray as the one sample of this loop: the same trace_path_ray() call as the camera's
	// samples. That call holds the whole shading (shade_and_bounce()), and a loop of its own for the probe ray was a second
	// copy of it in the DXIL, which Intel's driver took seconds to compile (Arc Pro B50).
	[[dont_unroll]] for (uint sample_idx = 0u; sample_idx < (probe_dispatch ? 1u : samples_per_pixel); sample_idx++) {
		PathState ps;
		vec3 ray_origin;
		vec3 ray_dir;
		if (probe_dispatch) {
			if (!probe_path_begin(ps, ray_origin, ray_dir)) {
				return;
			}
		} else {
			ps.radiance = vec3(0.0);
			ps.throughput = vec3(1.0);
			ps.source_weight = 1.0;
			ps.packed_bounces_flags = (sample_idx == 0u) ? set_sample_zero(0u) : 0u;
			ps.rng_state = init_rng(pixel, frame_index, sample_idx);
#ifdef NRD_ENABLED
			nrd_path_init(ps, true);
#endif
#ifdef RT_RAY_CONES
			path_cone_init_camera(ps, direction.xyz);
#endif
			ray_origin = origin.xyz;
			ray_dir = direction.xyz;
		}

		// The probe's path starts as the ray a traced surface sends after its diffuse bounce (probe_path_begin()): at bounce 1.
		// Derived from the launch size where it is needed, so that nothing more stays live across the trace calls.
		[[dont_unroll]] for (uint bounce = RT_PATH_FIRST_BOUNCE; bounce <= max_bounces; bounce++) {
			float hit_t;
			// The first ray leaves the rasterized instances out (a probe's own sprite among them).
			const bool goes_on = trace_path_ray(ps, ray_origin, ray_dir, hit_t, bounce == RT_PATH_FIRST_BOUNCE);
			if (path_retry_cutouts || path_drop_count != 0u) {
				// Retry the same bounce. At zero the unsigned decrement wraps and the loop increment restores zero.
				bounce--;
				continue;
			}
			// Whether the path goes on from that surface or ends there (unshaded, a rejected bounce): it hides the front layers
			// behind it all the same. 0: the ray missed.
			if (sample_idx == 0u && bounce == 0u && hit_t > 0.0) {
				opaque_t = hit_t;
			}
#ifdef RT_TRANSPARENCY_PEELING
			// The transparent layers in front of the camera ray's hit (its distance: 0 where it missed).
			if (bounce == 0u && peel_budget > 0u) {
				uint layers;
				HitRecord first;
				float first_alpha;
				float reactive_alpha;
				const bool peeled_goes_on = peel_camera_segment(ps, ray_origin, ray_dir, goes_on, origin.xyz, direction.xyz, hit_t > 0.0 ? hit_t : 10000.0, peel_budget, layers, first, first_alpha, reactive_alpha);
				if (sample_idx == 0u && layers > 0u) {
					peel_first = first;
					peel_first_t = first.hit_t;
					peel_first_alpha = first_alpha;
					peel_reactive_alpha = reactive_alpha;
				}
				if (!peeled_goes_on) {
					break;
				}
				continue;
			}
#endif
			if (!goes_on) {
				break;
			}
		}
		total_radiance += ps.radiance;
#ifdef NRD_ENABLED
		const uint nrd_stage = nrd_path_stage(ps);
		if (nrd_stage == NRD_PATH_PRIMARY) {
			// No surface was shaded (the camera ray left the scene, or a debug view): nothing to denoise.
			nrd_emission += ps.radiance;
		} else {
			// What came after the primary hit's direct light is the indirect light of the lobe its bounce took.
			const vec3 indirect = ps.radiance - ps.nrd_emission - ps.nrd_diffuse_direct - ps.nrd_specular_direct;
			const bool specular = (ps.nrd_state & NRD_PATH_SPECULAR) != 0u;
			// Each lobe keeps its direct light whichever lobe the bounce took: less noise than giving the skipped lobe
			// nothing and the chosen one its direct light over its chance (NRD's README), and less of ReBLUR's darkening
			// (denoiser study, 2026-10-30); the skipped lobe's hit distance stays 0, which NRD rebuilds.
			nrd_emission += ps.nrd_emission;
#ifdef NRD_DIRECT_LIGHT
			nrd_diffuse += ps.nrd_diffuse_direct - ps.nrd_direct_light;
			nrd_direct += ps.nrd_direct_light;
			if (sample_idx == 0u) {
				nrd_direct_hit_t = ps.nrd_direct_hit_t;
			}
#else
			nrd_diffuse += ps.nrd_diffuse_direct;
#endif
			nrd_specular += ps.nrd_specular_direct;
			nrd_sun += ps.nrd_sun_light;
			if (sample_idx == 0u) {
				nrd_sun_occluder_t = ps.nrd_sun_occluder_t;
			}
			if (nrd_stage == NRD_PATH_SHADED) {
				nrd_emission += indirect; // No bounce: only the rounding of the sums above.
			} else if (specular) {
				nrd_specular += indirect;
			} else {
				nrd_diffuse += indirect;
			}
			if (nrd_stage == NRD_PATH_DONE) {
				nrd_hit_t_sum += specular ? vec2(0.0, ps.nrd_hit_t) : vec2(ps.nrd_hit_t, 0.0);
				nrd_hit_t_count += specular ? vec2(0.0, 1.0) : vec2(1.0, 0.0);
			}
		}
#endif
	}
	if (probe_dispatch) {
		// The probe ray's light (its one sample); a probe dispatch writes none of the camera's outputs. Stored here, after
		// the loop, rather than inside it: an exit of its own in the camera's loop cost NVIDIA D3D12 + SER ~3 %.
		probe_path_store(total_radiance);
		return;
	}

	vec3 final_radiance = total_radiance / float(samples_per_pixel);

#ifdef RT_TRANSPARENCY_PEELING
	// Where the camera ray left the scene behind peeled layers, the depth is the nearest layer's: the raster sky pass draws
	// where it is the far plane, which would hide them. The sky through them is then the miss shader's (the radiance map), as
	// NVIDIA's without Environment.pathtracing_sky_shader_enabled.
	if (peel_first_t > 0.0 && rt_primary_depth == 0.0) {
		rt_primary_depth = rt_ndc_depth(rt_camera_relative(origin.xyz, direction.xyz, peel_first_t));
	}
#endif

	// The image's alpha: 1 minus the reactive alpha of what the camera ray crossed before its hit. copy_output_texture()
	// keeps 1 for opaque pixels, and under an upscaler that reads a reactive mask writes the reactive alpha (0 without
	// peeled layers), as raster's transparent pass leaves it over the opaque pass' 0.
#ifdef RT_TRANSPARENCY_PEELING
	const float image_alpha = 1.0 - peel_reactive_alpha;
#else
	const float image_alpha = 1.0;
#endif

#ifdef NRD_ENABLED
	{
		// The image keeps what is not denoised; each lobe's light goes divided by its albedo guide (the primary hit's, or
		// the miss shader's), floored as raytracing_nrd_composite.glsl floors it to multiply the denoised light back.
		const ivec2 nrd_pixel = ivec2(pixel);
		const float inv_samples = 1.0 / float(samples_per_pixel);
		const vec3 diffuse_albedo = max(imageLoad(dlss_rr_diffuse_albedo, nrd_pixel).rgb, vec3(NRD_ALBEDO_MIN));
		const vec3 specular_albedo = max(imageLoad(dlss_rr_specular_albedo, nrd_pixel).rgb, vec3(NRD_ALBEDO_MIN));
		const vec2 hit_t = nrd_hit_t_sum / max(nrd_hit_t_count, vec2(1.0));
		// The primary hit's view depth, from its NDC depth (rt_primary_depth; 0 where the camera ray missed: what the
		// composite and copy_output_texture() take for the background too).
		const float ndc_depth = rt_primary_depth;
		const vec4 view_position = scene_data_block.data.inv_projection_matrix * vec4(0.0, 0.0, ndc_depth, 1.0);
		const float view_z = ndc_depth == 0.0 ? NRD_SKY_VIEW_Z : -view_position.z / view_position.w;
		imageStore(rt_guide_depth_image, nrd_pixel, vec4(view_z));
		imageStore(image, nrd_pixel, vec4(nrd_emission * inv_samples, image_alpha));
		imageStore(nrd_diffuse_image, nrd_pixel, vec4(nrd_diffuse * inv_samples / diffuse_albedo, hit_t.x));
		imageStore(nrd_specular_image, nrd_pixel, vec4(nrd_specular * inv_samples / specular_albedo, hit_t.y));
		imageStore(nrd_sun_image, nrd_pixel, vec4(nrd_sun * inv_samples, nrd_sun_occluder_t));
#ifdef NRD_DIRECT_LIGHT
		imageStore(nrd_direct_image, nrd_pixel, vec4(nrd_direct * inv_samples / diffuse_albedo, nrd_direct_hit_t));
#endif
	}
#else
#ifdef DLSS_RR_ENABLED
	// Reproject the first diffuse bounce's emission only. A single nearest sample avoids
	// spreading a bright path onto neighboring receivers. Zero depth rejects the history.
	ivec2 history_size = imageSize(current_emission);
	if (history_size.x > 1) {
		float depth = rt_primary_depth;
#ifdef RT_TRANSPARENCY_PEELING
		if (peel_first_t > 0.0) {
			depth = 0.0;
		}
#endif
		vec3 signal = clamp(diffuse_emission, vec3(0.0), max(final_radiance, vec3(0.0)));
		vec2 prev_pixel = vec2(pixel) + 0.5 + rt_primary_velocity * vec2(history_size);
		if (depth > 0.0 && all(greaterThanEqual(prev_pixel, vec2(0.0))) && all(lessThan(prev_pixel, vec2(history_size)))) {
			vec4 previous = imageLoad(previous_emission, ivec2(prev_pixel));
			vec3 relative = rt_camera_relative(origin.xyz, direction.xyz, opaque_t);
			vec4 clip = prev_clip_from_camera_relative * vec4(relative + rt_primary_point_motion, 1.0);
			if (clip.w > 0.0 && abs(previous.a * clip.w - clip.z) < 0.005 * clip.z) {
				vec3 averaged = mix(previous.rgb, signal, 0.25);
				final_radiance += averaged - signal;
				signal = averaged;
			}
		}
		imageStore(current_emission, ivec2(pixel), vec4(signal, depth));
	}
#endif
	imageStore(image, ivec2(pixel), vec4(final_radiance, image_alpha));
#endif

#ifdef DLSS_RR_ENABLED
	// Ray Reconstruction's depth guide: the opaque surface's (rt_primary_depth, sample 0's camera ray), unless a transparent
	// surface in front dominates (below, or the front layer pass).
	float rr_depth = rt_primary_depth;
#endif
#ifdef RT_TRANSPARENCY_PEELING
	// The peeled layers are in the image: no front layer for the raster transparent pass, which leaves them out. The debug
	// views peel nothing (peel_budget 0) and have none either: the front layer pass is not in this variant.
#ifdef DLSS_RR_ENABLED
	if (peel_budget > 0u && peel_first_alpha >= PEEL_DOMINANT_ALPHA) {
		rr_depth = peel_write_dominant_guides(peel_first, peel_first_alpha, origin.xyz, direction.xyz);
	}
#endif
#else
	if (get_rt_param(RT_PARAM_FRONT_LAYER_COUNT) > 0.0 && inside_front_layer_rect(pixel)) {
		// The front layer pass (RT_FRONT_LAYER_PASS, a dispatch of its own after this one) writes the front layer.
		imageStore(front_layer_opaque_t_image, ivec2(pixel), vec4(opaque_t));
	}
#endif
	// Without front layer surfaces (RT_PARAM_FRONT_LAYER_COUNT 0) nothing reads the front layer, left as it is
	// (RenderForwardClustered::front_layer_reflection).
#ifdef DLSS_RR_ENABLED
	imageStore(rt_guide_depth_image, ivec2(pixel), vec4(rr_depth));
#endif
	rt_primary_outputs_store(ivec2(pixel));
#ifdef RT_TIMING_ENABLED
	store_path_timing(ivec2(pixel), start_clock);
#endif
}
#endif // RT_FRONT_LAYER_PASS
#endif // RT_LAYOUT_STUB

#[miss]

#version 460

#VERSION_DEFINES

#pragma shader_stage(miss)
#extension GL_EXT_ray_tracing : enable

#define GLSL 1
#define RT_STAGE_MISS 1

// clang-format off
#include "raytracing_inc.glsl"
#include "../scene_data_inc.glsl"
#include "brdf_inc.glsl"
#include "raytracing_common_inc.glsl"
// clang-format on

layout(location = 0) rayPayloadInEXT PathPayload payload;

#ifdef USE_RADIANCE_OCTMAP_ARRAY

layout(set = 0, binding = 7) uniform texture2DArray radiance_octmap;
layout(set = 0, binding = 8) uniform sampler radiance_sampler;

// Array-backed octahedral radiance: roughness selects the prefiltered array
// layer (with a blend between adjacent layers). Ray/hit stages have no
// screen-space derivatives, so the intra-layer mip is fixed at 0.0; roughness is
// represented entirely by the layer selection.
vec3 radiance_octmap_sample(vec2 p_oct_uv, float p_roughness) {
	float layer;
	float blend = modf(clamp(p_roughness, 0.0, 1.0) * MAX_ROUGHNESS_LOD, layer);
	vec3 a = textureLod(sampler2DArray(radiance_octmap, radiance_sampler), vec3(p_oct_uv, layer), 0.0).rgb;
	vec3 b = textureLod(sampler2DArray(radiance_octmap, radiance_sampler), vec3(p_oct_uv, layer + 1.0), 0.0).rgb;
	return mix(a, b, blend);
}

#else

layout(set = 0, binding = 7) uniform texture2D radiance_octmap;
layout(set = 0, binding = 8) uniform sampler radiance_sampler;

// Single-texture octahedral radiance: roughness maps to the mip LOD.
vec3 radiance_octmap_sample(vec2 p_oct_uv, float p_roughness) {
	return textureLod(sampler2D(radiance_octmap, radiance_sampler), p_oct_uv, clamp(p_roughness, 0.0, 1.0) * MAX_ROUGHNESS_LOD).rgb;
}

#endif // USE_RADIANCE_OCTMAP_ARRAY

#include "raytracing_environment_inc.glsl"

#ifdef RT_LAYOUT_STUB
// Its declarations only, as the ray generation stage's stub above (no unsized descriptor array here).
void main() {
}
#else
void main() {
	PathState ps;
	ps.packed_bounces_flags = payload.packed_bounces_flags;

	// Miss always ends the path; a shadow ray that misses means the light is visible (no occluder).
	payload.packed_bounces_flags = set_path_terminated(ps.packed_bounces_flags);
	payload_write_light(payload, vec3(0.0), 0u);
	// A shadow ray type's ray traced through TraceRay: a motion ray (rt_motion_trace(), with SER too) or, without SER, a
	// shadow or occluder ray. With SER the others are hit objects that run no miss shader.
	if (is_shadow_ray(ps.packed_bounces_flags)) {
		return;
	}

	// A camera ray that misses: its depth, motion vectors and denoiser guides are the raygen's (trace_path_ray()), from the
	// light returned here.

	const vec3 sky_dir = rt_world_to_sky() * gl_WorldRayDirectionEXT;

	// A camera ray sees the background. Any other ray takes the light the Environment gives the scene by the lobe it left
	// its last surface along (rt_environment_light()), less the share next event estimation of the sky took for this
	// direction at that surface (multiple importance sampling, raytracing_environment_inc.glsl).
	vec3 sky_color = vec3(0.0);
	float mis_weight = 1.0;
	if (get_total_bounces(ps.packed_bounces_flags) == 0u && !is_specular_lobe(ps.packed_bounces_flags)) {
		// Camera ray: the clear color where the raster clears to it, else the sky (the raster sky pass draws over it).
		const vec2 sky_uv = rt_sky_uv(sky_dir);
		if (get_rt_param(RT_PARAM_BACKGROUND_COLOR_USED) != 0.0) {
			sky_color = vec3(get_rt_param(RT_PARAM_BACKGROUND_COLOR), get_rt_param(RT_PARAM_BACKGROUND_COLOR + 1), get_rt_param(RT_PARAM_BACKGROUND_COLOR + 2));
		} else {
			// Whatever the ambient and reflected light come from: transparent surfaces the path tracer peels show it.
			sky_color = radiance_octmap_sample(sky_uv, 0.0) * scene_data_block.data.radiance_normalization;
		}
		sky_color = rt_environment_fog(sky_color, sky_uv);
	} else {
		sky_color = rt_environment_light(sky_dir, is_specular_lobe(ps.packed_bounces_flags));
		mis_weight = get_env_mis_weight(ps.packed_bounces_flags);
	}

	// The light this ray brings; the raygen weighs it by the path's throughput.
	vec3 light = sky_color * mis_weight;
	uint light_flags = 0u;
#ifdef RT_DEBUG_ENABLED
	{
		int VIS_MODE = int(get_rt_param(RT_PARAM_VIS_MODE));
		if (VIS_MODE != 0) {
			light = VIS_MODE == 20 ? vec3(1.0) : sky_color;
			light_flags = HIT_FLAG_DEBUG;
		}
	}
#endif // RT_DEBUG_ENABLED
	payload_write_light(payload, light, light_flags);
}
#endif // RT_LAYOUT_STUB

#[closest_hit]

#version 460

#VERSION_DEFINES

#pragma shader_stage(closest_hit)
#extension GL_EXT_ray_tracing : enable
#extension GL_EXT_ray_query : enable
#ifdef RT_OPACITY_MICROMAPS
#extension GL_EXT_opacity_micromap : require
#endif
#extension GL_EXT_buffer_reference : require
#extension GL_EXT_buffer_reference2 : require
#extension GL_ARB_gpu_shader_int64 : require
#extension GL_EXT_nonuniform_qualifier : require
#ifdef USE_SER
#extension GL_EXT_shader_invocation_reorder : enable
#endif
#ifdef TEXTURE_STREAMING
#extension GL_KHR_memory_scope_semantics : require
#endif

#define GLSL 1
#define RT_STAGE_CLOSEST_HIT 1

// clang-format off
#include "raytracing_inc.glsl"
#include "../scene_data_inc.glsl"
#include "brdf_inc.glsl"
#include "raytracing_common_inc.glsl"
// clang-format on

#define attribs hit_attribs.bary_or_uv
#define RT_HIT_ATTRIBS_DECLARED

#include "raytracing_hit_inc.glsl"

layout(set = 0, binding = 1) uniform accelerationStructureEXT tlas;
layout(location = 0) rayPayloadInEXT PathPayload payload;

layout(set = 1, binding = 0) uniform texture2D bindless_textures[];
layout(set = 2, binding = 0) uniform texture2DArray bindless_texture_arrays[];

#ifdef TEXTURE_STREAMING
// rendering/textures/streaming/enabled: the closest hits report the UV footprint they sample textures at, as raster's
// color passes do (scene_forward_clustered.glsl, binding 38): without it, a view the path tracer draws left every
// streamed texture at its coarsest level. Same buffer, same encoding (atomicMax of ~floatBitsToUint(footprint²)), and
// every closest hit writes (camera and bounce rays: a surface seen only in a mirror needs its texture too).
#include "../scene_forward_streaming_inc.glsl"

layout(set = 0, binding = 50, std430) buffer RTMaterialFeedback {
	uint data[];
}
rt_material_feedback;

void rt_streaming_feedback(GeometryData p_geom, float p_footprint_sq) {
	if (p_geom.material_feedback == 0u) {
		return;
	}
	const uint slot = p_geom.material_feedback - 1u;
	// The level the view's samplers read (bindings 16-27 are raster's, with the mipmap bias), as raster's feedback.
	const uint required = ~floatBitsToUint(streaming_footprint_sq_biased(p_footprint_sq));
	// A read first: most hits repeat a value already stored, and read-modify-writes on a few hot slots serialize. An atomic one,
	// as other hits write the slot meanwhile (Vulkan, "Memory Model", "Data Race").
	if (atomicLoad(rt_material_feedback.data[slot], gl_ScopeDevice, gl_StorageSemanticsNone, gl_SemanticsRelaxed) < required) {
		atomicMax(rt_material_feedback.data[slot], required);
	}
}
#endif

#include "raytracing_samplers_inc.glsl"

// clang-format off
layout(set = 0, binding = 3, std430) readonly buffer GeometryBuffer {
	GeometryData geometries[];
};

layout(set = 0, binding = 4, std430) readonly buffer MotionIndexBuffer {
	int motion_indices[];
};

layout(set = 0, binding = 5, std430) readonly buffer MaterialBuffer {
	MaterialData materials[];
};
// clang-format on

#include "raytracing_lights_inc.glsl"

// clang-format off
layout(set = 0, binding = 32, std430) readonly buffer MotionTransforms {
	InstanceMotionData motion_transforms[];
};
// clang-format on

#ifdef USE_RADIANCE_OCTMAP_ARRAY

layout(set = 0, binding = 7) uniform texture2DArray radiance_octmap;
layout(set = 0, binding = 8) uniform sampler radiance_sampler;

// Array-backed octahedral radiance: roughness selects the prefiltered array
// layer (with a blend between adjacent layers). Ray/hit stages have no
// screen-space derivatives, so the intra-layer mip is fixed at 0.0; roughness is
// represented entirely by the layer selection.
vec3 radiance_octmap_sample(vec2 p_oct_uv, float p_roughness) {
	float layer;
	float blend = modf(clamp(p_roughness, 0.0, 1.0) * MAX_ROUGHNESS_LOD, layer);
	vec3 a = textureLod(sampler2DArray(radiance_octmap, radiance_sampler), vec3(p_oct_uv, layer), 0.0).rgb;
	vec3 b = textureLod(sampler2DArray(radiance_octmap, radiance_sampler), vec3(p_oct_uv, layer + 1.0), 0.0).rgb;
	return mix(a, b, blend);
}

#else

layout(set = 0, binding = 7) uniform texture2D radiance_octmap;
layout(set = 0, binding = 8) uniform sampler radiance_sampler;

// Single-texture octahedral radiance: roughness maps to the mip LOD.
vec3 radiance_octmap_sample(vec2 p_oct_uv, float p_roughness) {
	return textureLod(sampler2D(radiance_octmap, radiance_sampler), p_oct_uv, clamp(p_roughness, 0.0, 1.0) * MAX_ROUGHNESS_LOD).rgb;
}

#endif // USE_RADIANCE_OCTMAP_ARRAY

// clang-format off
#include "raytracing_environment_inc.glsl"
#include "raytracing_material_eval_inc.glsl"
#include "raytracing_closest_hit_common_inc.glsl"
#include "raytracing_decals_inc.glsl"
// clang-format on

// ============================================================================
// CUSTOM SHADER GLOBALS (injected by ShaderCompiler for HG1+)
// ============================================================================
#ifdef RT_CUSTOM_HIT_GROUP
// vertex()'s outputs interpolated at the hit and at its neighboring pixels in x and y (raytracing_custom_globals_inc.glsl).
#define RT_INTERPOLATE_AT_POINTS
#define RT_INTERP_POINTS 3
#ifdef RT_DEBUG_ENABLED
// Environment.RT_DEBUG_TEXTURE_MIP: the material's texture reads report their mip level (rt_debug_record_mip()). Not
// expanded again inside its own expansion: the inner textureGrad() is the built-in.
#define textureGrad(m_sampler, m_coord, m_dx, m_dy) textureGrad(m_sampler, m_coord, rt_debug_record_mip(textureSize(m_sampler, 0), textureQueryLevels(m_sampler), m_dx, m_dy), m_dy)
#endif
#include "raytracing_custom_globals_inc.glsl"
#endif

// ============================================================================
// MAIN
// ============================================================================
#if defined(RT_SHADOW_HIT_GROUP) || defined(ENABLE_INTERSECTION_SHADERS)
// Once for both mains below: the shader builder expands an #include at its first occurrence only, in an inactive block too.
#include "raytracing_motion_inc.glsl"
#endif

#ifdef RT_SHADOW_HIT_GROUP
// The shadow ray type's closest hit (SceneShaderRaytracing::hit_sbt_records_per_slot(), with hit group 0's any-hit or a
// cut-out's own): the
// hit's distance, for the rays that ask for the nearest occluder (nrd_sigma_occluder_distance()); the shadow rays skip it
// (gl_RayFlagsSkipClosestHitShaderEXT). A motion ray (rt_motion_trace(), traced without SER) also gets the hit's geometry
// index and motion (rt_point_motion()). The motion rays cull back faces, as the camera's and the reflections' rays
// (RT_RAY_FLAGS); the shadow rays cull front faces (RT_SHADOW_RAY_FLAGS): DXR "Ray flags" / Vulkan "Ray Flags", the
// incoming flags tell them apart, not the payload, which a hit shader must not read (PT-VK-SER-HG0-PAYLOAD-READ-WA.md).
// Triangles only: a procedural slot's shadow record is its own hit group (SceneShaderRaytracing::_hit_sbt_write()), whose closest
// hit answers these rays itself (below).
void main() {
	payload.hit_t = gl_HitTEXT;
	if ((gl_IncomingRayFlagsEXT & gl_RayFlagsCullBackFacingTrianglesEXT) != 0u) {
		const uint geometry_idx = gl_InstanceCustomIndexEXT;
		const vec3 motion = rt_point_motion(geometry_idx, uint(gl_PrimitiveID), attribs, gl_ObjectToWorldEXT, gl_WorldToObjectEXT, hit_camera_relative_position(), vec3(0.0));
		payload_write_hit_motion(payload, geometry_idx, motion);
	}
}
#else
void main() {
#ifdef ENABLE_INTERSECTION_SHADERS
	// A procedural hit group is its slot's shadow record too (an AABB needs its intersection shader): for that ray type it gives
	// what RT_SHADOW_HIT_GROUP gives for the triangles, the hit's distance and motion, not the material.
	if (is_shadow_ray(payload.packed_bounces_flags)) {
		payload.hit_t = gl_HitTEXT;
		const uint motion_geometry_idx = gl_InstanceCustomIndexEXT;
		const vec3 procedural_delta = rt_procedural_prev_delta(hit_attribs.packed_normal, hit_attribs.packed_tangent, hit_attribs.prev_pos_delta_yz);
		const vec3 motion = rt_point_motion(motion_geometry_idx, uint(gl_PrimitiveID), hit_attribs.bary_or_uv, gl_ObjectToWorldEXT, gl_WorldToObjectEXT, hit_camera_relative_position(), procedural_delta);
		payload_write_hit_motion(payload, motion_geometry_idx, motion);
		return;
	}
#endif
#ifdef RT_RAY_CONES
	// The path's cone (trace_path_ray()), before the hit's distance is written over it. A front layer ray carries the
	// distance of the opaque surface behind there instead; it is a camera ray, which needs none.
	rt_ray_cone = is_front_layer_ray(payload.packed_bounces_flags) ? vec2(0.0) : rt_cone_unpack(payload.hit_t);
#endif
	HitData h = compute_hit_data();
	// Every variant indexes the texture array table dynamically, so the descriptor stays unbounded in each layout.
	if (h.geometry_idx == 0xFFFFFFFFu) {
		h.hit_pos.x += textureLod(sampler2DArray(bindless_texture_arrays[nonuniformEXT(h.geometry_idx)], SAMPLER_LINEAR_REPEAT), vec3(0.0), 0.0).r;
	}

#ifdef RT_CUSTOM_HIT_GROUP
	uint rt_geometry_idx = h.geometry_idx;
	vec3 rt_hit_pos = h.hit_pos;
	uint rt_i0, rt_i1, rt_i2;
	get_triangle_indices(geometries[h.geometry_idx], rt_i0, rt_i1, rt_i2);
	vec3 rt_bary = vec3(1.0 - attribs.x - attribs.y, attribs.x, attribs.y);
	vec2 rt_uv = h.uv;
	vec4 rt_color = h.color;
	vec3 rt_normal = h.geometry_normal;
	vec3 rt_tangent = h.tangent;
	vec3 rt_bitangent = h.bitangent;
	bool rt_front_face = h.is_front_face;

	// A point vertex() removed (NaN position) lets the ray pass through, as raster draws nothing there.
#define RT_CUSTOM_REMOVED_POINT \
	{ \
		payload.hit_t = gl_HitTEXT; \
		payload_write_pass_through(payload, h.geometry_normal, hit_spawn_offset(h.geometry_normal)); \
		return; \
	}
#include "raytracing_custom_fragment_inc.glsl"

#ifdef MODE_UNSHADED
	if ((rt_geom.flags & FLAG_REFLECTED_EFFECT) != 0u) {
		// Raster's unshaded color is ALBEDO, including values above one. Add uses SRC_ALPHA, ONE,
		// premultiplied alpha uses ONE, ONE_MINUS_SRC_ALPHA. Return the layer in the existing payload.
		const uint blend = (rt_geom.flags >> FLAG_PEEL_BLEND_SHIFT) & FLAG_PEEL_BLEND_MASK;
		if (!rt_vec3_is_finite(albedo) || (floatBitsToUint(alpha) & 0x7F800000u) == 0x7F800000u) {
			RT_CUSTOM_REMOVED_POINT
		}
		// Raster's alpha scissor, which an additive or premultiplied effect may have: no any-hit runs for it.
		if (alpha_scissor_threshold > 0.0 && alpha < alpha_scissor_threshold) {
			RT_CUSTOM_REMOVED_POINT
		}
		const float coverage = clamp(alpha, 0.0, 1.0);
		const vec3 color = max(albedo, vec3(0.0)) * (blend == PEEL_BLEND_PREMUL_ALPHA ? 1.0 : coverage);
		if (!rt_vec3_is_finite(color)) {
			RT_CUSTOM_REMOVED_POINT
		}
		payload.hit_t = gl_HitTEXT;
		payload_write_light(payload, color, HIT_FLAG_PASS_THROUGH | HIT_FLAG_UNSHADED);
		// These hits have no albedo. Carry transmittance and the layer's two switches in the same word.
		uint layer_flags = (rt_geom.flags & FLAG_REFLECTED_SOURCE) != 0u ? 1u : 0u;
#ifdef FOG_DISABLED
		layer_flags |= 2u;
#endif
		payload.albedo_rg = packHalf2x16(vec2(blend == PEEL_BLEND_ADD ? 1.0 : 1.0 - coverage, float(layer_flags)));
		return;
	}
#endif

	// Build MaterialResult from fragment outputs.
	MaterialResult m;
	m.albedo = albedo;
	m.alpha = alpha;
	m.roughness = roughness;
	m.metalness = metallic;
	m.specular = specular;
	m.emissive = emission * scene_data_block.data.emissive_exposure_normalization;
	// EMISSION_INDIRECT, as Light3D.light_indirect_energy weighs a light: after the path's first diffuse bounce.
	if (get_diffuse_bounces(payload.packed_bounces_flags) != 0u) {
		m.emissive *= emission_indirect;
	}
#ifdef MODE_UNSHADED
	m.unshaded = true;
#else
	m.unshaded = false;
#endif
	m.ao = clamp(ao, 0.0, 1.0);
	m.ao_light_affect = clamp(ao_light_affect, 0.0, 1.0);
	m.backlight = max(backlight, vec3(0.0));
#ifdef SPECULAR_DISABLED
	m.specular_disabled = true;
#else
	m.specular_disabled = false;
#endif
	m.normal = normalize(mat3(inv_view_matrix) * normal); // view space -> world space
	if (!rt_vec3_is_finite(m.normal)) {
		m.normal = h.geometry_normal; // Material code can leave NaN normals (screen derivatives are zero here).
	}
	vec3 rt_geo_normal = m.normal; // Raster's: the fragment's NORMAL, before NORMAL_MAP.

	// NORMAL_MAP as raster applies it: in the fragment's own TANGENT, BINORMAL and NORMAL, which a material can compute
	// itself (Terrain3D derives them from its heightmap; the mesh's tangent frame would turn its relief inside out).
	if (normal_map != vec3(0.5, 0.5, 1.0)) {
		vec3 ts_normal;
		ts_normal.xy = normal_map.xy * 2.0 - 1.0;
		ts_normal.z = sqrt(max(0.0, 1.0 - dot(ts_normal.xy, ts_normal.xy)));
		vec3 mapped = normalize(mix(normal, tangent * ts_normal.x + binormal * ts_normal.y + normal * ts_normal.z, normal_map_depth));
		m.normal = normalize(mat3(inv_view_matrix) * mapped);
		if (!rt_vec3_is_finite(m.normal)) {
			m.normal = h.geometry_normal;
		}
	}

#ifdef RT_DEBUG_ENABLED
	if (int(get_rt_param(RT_PARAM_VIS_MODE)) == RT_VIS_DECAL_OVERLAP) {
		rt_decal_debug_overlap(h, rt_geo_normal);
		return;
	}
#endif
	rt_apply_decals(h, rt_geo_normal, m);

#ifdef RT_DEBUG_ENABLED
	{
		int VIS_MODE = int(get_rt_param(RT_PARAM_VIS_MODE));
		// 1, 13, 23, 27 and 30: the material, for the views the raygen draws.
		if (VIS_MODE == RT_VIS_TEXTURE_MIP) {
			// The first texture with mipmaps the fragment code read (rt_debug_record_mip()), in the emission's red.
			m.emissive = vec3(rt_debug_texture_mip, 0.0, 0.0);
		} else if (VIS_MODE != 0 && VIS_MODE != 1 && VIS_MODE != 13 && VIS_MODE != RT_VIS_TRANSPARENCY_LAYERS && VIS_MODE != RT_VIS_DIRECTIONAL_SHADOW_BLOCKER) {
			vec3 V = -gl_WorldRayDirectionEXT;
			float NdotV = max(dot(m.normal, V), 0.0001);
			vec3 orm = vec3(1.0, m.roughness, m.metalness);
			debug_visualize(VIS_MODE, h.geometry_normal, m.normal, normal_map,
					h.tangent, h.bitangent, h.uv, m.albedo, orm, m.metalness, m.roughness, m.specular, m.emissive, V, NdotV);
			return;
		}
	}
#endif // RT_DEBUG_ENABLED
	const uint normal_flag = hit_normal_flag(h, rt_geo_normal);
	hit_pack(h, m, normal_flag);
#if defined(LIGHT_VERTEX_USED) && !defined(MODE_UNSHADED)
#ifdef RT_DEBUG_ENABLED
	// That view lights nothing, and its level in the emission is -1 without mipmaps, which RGB9E5 cannot hold.
	if (int(get_rt_param(RT_PARAM_VIS_MODE)) != RT_VIS_TEXTURE_MIP)
#endif
	{
		// As raster (scene_forward_clustered.glsl), which lights light_vertex in place of vertex.
		vec3 light_offset = mat3(inv_view_matrix) * (light_vertex - vertex);
		if (!rt_vec3_is_finite(light_offset)) {
			light_offset = vec3(0.0);
		}
		payload_write_light_vertex(payload, m.albedo, m.roughness, m.emissive, m.backlight, h.geometry_idx, (m.specular_disabled ? HIT_FLAG_SPECULAR_DISABLED : 0u) | normal_flag, light_offset);
	}
#endif
#else
	// HG0: StandardMaterial3D evaluation.
	MaterialData mat = materials[h.geometry_idx];
	vec2 uv = h.uv * mat.uv1_scale + mat.uv1_offset;

	// Screen derivatives of the UVs, for the mip level raster picks.
	GeometryData geom = geometries[h.geometry_idx];
	uint i0, i1, i2;
	get_triangle_indices(geom, i0, i1, i2);
	vec3 bary = vec3(1.0 - attribs.x - attribs.y, attribs.x, attribs.y);
	vec3 bary_ddx, bary_ddy;
	hit_barycentric_derivatives(geom, i0, i1, i2, bary, bary_ddx, bary_ddy);
	vec2 uv0 = fetch_uv(geom, i0, i0, i0, vec3(1.0, 0.0, 0.0));
	vec2 uv1 = fetch_uv(geom, i1, i1, i1, vec3(1.0, 0.0, 0.0));
	vec2 uv2 = fetch_uv(geom, i2, i2, i2, vec3(1.0, 0.0, 0.0));
	vec2 uv_ddx = (uv0 * bary_ddx.x + uv1 * bary_ddx.y + uv2 * bary_ddx.z) * mat.uv1_scale;
	vec2 uv_ddy = (uv0 * bary_ddy.x + uv1 * bary_ddy.y + uv2 * bary_ddy.z) * mat.uv1_scale;
#ifdef TEXTURE_STREAMING
	// BaseMaterial3D's UV after its vertex() (UV * uv1_scale + uv1_offset), whose derivatives raster's feedback takes.
	rt_streaming_feedback(geom, streaming_footprint_sq(uv_ddx, uv_ddy));
#endif

	// Triplanar mapping, set up as BaseMaterial3D's vertex() does: object space unless world triplanar.
	bool triplanar = (mat.flags & MAT_FLAG_UV1_TRIPLANAR) != 0u;
	vec3 triplanar_weights = vec3(0.0);
	vec3 triplanar_pos = vec3(0.0);
	vec3 triplanar_ddx = vec3(0.0);
	vec3 triplanar_ddy = vec3(0.0);
	HitData nh = h;
	if (triplanar) {
		bool world = (mat.flags & MAT_FLAG_UV1_WORLD_TRIPLANAR) != 0u;
		// A merged MultiMesh: object space is the instance's, as raster's, not the MultiMesh's of its BLAS.
		bool mm_merged = !world && is_merged_multimesh(geom);
		mat4 mm_instance = mm_merged ? merged_multimesh_instance_transform(geom, i0) : mat4(1.0);
		mat4 inv_mm_instance = mm_merged ? inverse(mm_instance) : mat4(1.0);
		vec3 n = world ? h.geometry_normal : normalize(transpose(mat3(mm_instance)) * h.mesh_normal);
		vec3 pos = world ? h.hit_pos : (inv_mm_instance * vec4(h.mesh_pos, 1.0)).xyz;
		triplanar_weights = pow(abs(n), vec3(mat.uv1_blend_sharpness));
		triplanar_weights /= dot(triplanar_weights, vec3(1.0));
		triplanar_pos = pos * vec3(mat.uv1_scale, mat.uv1_scale_z) + vec3(mat.uv1_offset, mat.uv1_offset_z);
		triplanar_pos *= vec3(1.0, -1.0, 1.0);
		vec3 p0 = (inv_mm_instance * vec4(fetch_mesh_position(geom, i0), 1.0)).xyz;
		vec3 p1 = (inv_mm_instance * vec4(fetch_mesh_position(geom, i1), 1.0)).xyz;
		vec3 p2 = (inv_mm_instance * vec4(fetch_mesh_position(geom, i2), 1.0)).xyz;
		if (world) {
			mat4 mesh_to_world = mat4(gl_ObjectToWorldEXT);
			if ((geom.flags & FLAG_COMPRESSED) != 0u) {
				mat4 aabb_xform, inv_aabb_xform;
				get_aabb_compression_xforms(geom, aabb_xform, inv_aabb_xform);
				mesh_to_world = mesh_to_world * inv_aabb_xform;
			}
			p0 = (mesh_to_world * vec4(p0, 1.0)).xyz;
			p1 = (mesh_to_world * vec4(p1, 1.0)).xyz;
			p2 = (mesh_to_world * vec4(p2, 1.0)).xyz;
		}
		vec3 scale = vec3(mat.uv1_scale, mat.uv1_scale_z) * vec3(1.0, -1.0, 1.0);
		triplanar_ddx = (p0 * bary_ddx.x + p1 * bary_ddx.y + p2 * bary_ddx.z) * scale;
		triplanar_ddy = (p0 * bary_ddy.x + p1 * bary_ddy.y + p2 * bary_ddy.z) * scale;

		vec3 an = abs(n);
		vec3 tangent = normalize(vec3(0.0, 0.0, -1.0) * an.x + vec3(1.0, 0.0, 0.0) * (an.y + an.z));
		vec3 binormal = normalize(vec3(0.0, 1.0, 0.0) * (an.x + an.z) + vec3(0.0, 0.0, -1.0) * an.y);
		if (!world) {
			// By the model's matrix, as raster's vertex() hands them on and compute_hit_data() the mesh's, from the instance's
			// space.
			tangent = hit_tangent_to_world(geom, mat3(mm_instance) * tangent);
			binormal = hit_tangent_to_world(geom, mat3(mm_instance) * binormal);
		}
		nh.tangent = normalize(tangent);
		nh.bitangent = normalize(binormal);
	}

	// Normal mapping.
	vec3 tangent_space_normal = vec3(0.0, 0.0, 1.0);
	vec3 final_normal = h.geometry_normal;
	if ((mat.flags & 1u) != 0u) {
		// With the material's filter, as raster samples every texture of a BaseMaterial3D.
		vec3 normal_sample = triplanar ? sample_material_triplanar(mat.normal_texture_idx, triplanar_weights, triplanar_pos, triplanar_ddx, triplanar_ddy, mat.flags).rgb : sample_material_texture_grad(mat.normal_texture_idx, uv, uv_ddx, uv_ddy, mat.flags).rgb;
		tangent_space_normal.xy = normal_sample.xy * 2.0 - 1.0;
		tangent_space_normal.z = sqrt(max(0.0, 1.0 - dot(tangent_space_normal.xy, tangent_space_normal.xy)));
		final_normal = apply_normal_map(nh, tangent_space_normal, mat.normal_map_depth);
	}

	// Texture sampling.
	vec4 albedo_tex = triplanar ? sample_material_triplanar(mat.albedo_texture_idx, triplanar_weights, triplanar_pos, triplanar_ddx, triplanar_ddy, mat.flags) : sample_material_texture_grad(mat.albedo_texture_idx, uv, uv_ddx, uv_ddy, mat.flags);
	if ((mat.flags & MAT_FLAG_VERTEX_COLOR_ALBEDO) != 0u) {
		albedo_tex *= material_vertex_color(fetch_color(geom, i0, i1, i2, bary), mat.flags); // HitData skips the color here.
	}
	vec3 albedo = albedo_tex.rgb * mat.albedo_color.rgb;
	// Roughness and metallic in the channels BaseMaterial3D reads: the ORM texture's green and blue, or a texture each.
	vec4 roughness_tex = triplanar ? sample_material_triplanar(mat.orm_texture_idx, triplanar_weights, triplanar_pos, triplanar_ddx, triplanar_ddy, mat.flags) : sample_material_texture_grad(mat.orm_texture_idx, uv, uv_ddx, uv_ddy, mat.flags);
	vec4 metallic_tex = roughness_tex;
	if (mat.metallic_texture_idx != mat.orm_texture_idx) {
		metallic_tex = triplanar ? sample_material_triplanar(mat.metallic_texture_idx, triplanar_weights, triplanar_pos, triplanar_ddx, triplanar_ddy, mat.flags) : sample_material_texture_grad(mat.metallic_texture_idx, uv, uv_ddx, uv_ddy, mat.flags);
	}
	// The ORM texture's red channel is its ambient occlusion (MAT_FLAG_AO_ORM).
	vec3 orm = vec3(roughness_tex.r, material_texture_channel(roughness_tex, (mat.flags >> MAT_ROUGHNESS_CHANNEL_SHIFT) & 7u), material_texture_channel(metallic_tex, (mat.flags >> MAT_METALLIC_CHANNEL_SHIFT) & 7u));
	float roughness = saturate(orm.g * mat.roughness);
	float metalness = saturate(orm.b * mat.metallic);

	// BaseMaterial3D: (emission + texture) or (emission * texture), times the energy; the texture defaults to black.
	vec3 emissive = vec3(0.0);
	if ((mat.flags & MAT_FLAG_EMISSION) != 0u) {
		vec3 emission_tex = vec3(0.0);
		if ((mat.flags & 2u) != 0u) {
			emission_tex = (triplanar ? sample_material_triplanar(mat.emission_texture_idx, triplanar_weights, triplanar_pos, triplanar_ddx, triplanar_ddy, mat.flags) : sample_material_texture_grad(mat.emission_texture_idx, uv, uv_ddx, uv_ddy, mat.flags)).rgb;
		}
		emissive = ((mat.flags & MAT_FLAG_EMISSION_ADD) != 0u ? mat.emission_color + emission_tex : mat.emission_color * emission_tex) * mat.emission_strength;
		emissive *= scene_data_block.data.emissive_exposure_normalization;
		// No emission_indirect_energy: this hit group reads nothing from the payload (PT-VK-SER-HG0-PAYLOAD-READ-WA.md), and the
		// materials that have one run their own code (RenderRaytracing::is_base_material()).
	}

	// Build MaterialResult.
	MaterialResult m;
	m.albedo = albedo;
	m.alpha = albedo_tex.a * mat.albedo_color.a;
	m.roughness = roughness;
	m.metalness = metalness;
	m.specular = mat.specular;
	m.emissive = emissive;
	m.normal = final_normal;
	m.unshaded = (mat.flags & MAT_FLAG_UNSHADED) != 0u;
	m.ao = 1.0;
	m.ao_light_affect = 0.0;
	if ((mat.flags & MAT_FLAG_AO_TEXTURE) != 0u) {
		vec4 ao_tex = triplanar ? sample_material_triplanar(mat.ao_texture_idx, triplanar_weights, triplanar_pos, triplanar_ddx, triplanar_ddy, mat.flags) : sample_material_texture_grad(mat.ao_texture_idx, uv, uv_ddx, uv_ddy, mat.flags);
		m.ao = clamp(ao_tex[mat.ao_channel], 0.0, 1.0);
		m.ao_light_affect = mat.ao_light_affect;
	} else if ((mat.flags & MAT_FLAG_AO_ORM) != 0u) {
		m.ao = clamp(orm.r, 0.0, 1.0);
		m.ao_light_affect = mat.ao_light_affect;
	}
	m.backlight = vec3(0.0);
	if ((mat.flags & MAT_FLAG_BACKLIGHT) != 0u) {
		m.backlight = mat.backlight;
		if ((mat.flags & MAT_FLAG_HAS_BACKLIGHT_TEX) != 0u) {
			m.backlight += (triplanar ? sample_material_triplanar(mat.backlight_texture_idx, triplanar_weights, triplanar_pos, triplanar_ddx, triplanar_ddy, mat.flags) : sample_material_texture_grad(mat.backlight_texture_idx, uv, uv_ddx, uv_ddy, mat.flags)).rgb;
		}
	}
	m.specular_disabled = (mat.flags & MAT_FLAG_SPECULAR_DISABLED) != 0u;

#ifdef RT_DEBUG_ENABLED
	if (int(get_rt_param(RT_PARAM_VIS_MODE)) == RT_VIS_DECAL_OVERLAP) {
		rt_decal_debug_overlap(h, h.geometry_normal);
		return;
	}
#endif
	rt_apply_decals(h, h.geometry_normal, m);

#ifdef RT_DEBUG_ENABLED
	{
		int VIS_MODE = int(get_rt_param(RT_PARAM_VIS_MODE));
		// 1, 13, 23, 27 and 30: the material, for the views the raygen draws.
		if (VIS_MODE == RT_VIS_TEXTURE_MIP) {
			// The albedo texture's mip level, in the emission's red; a triplanar material's along its strongest axis.
			vec2 mip_ddx = uv_ddx;
			vec2 mip_ddy = uv_ddy;
			if (triplanar) {
				if (triplanar_weights.z >= max(triplanar_weights.x, triplanar_weights.y)) {
					mip_ddx = triplanar_ddx.xy;
					mip_ddy = triplanar_ddy.xy;
				} else if (triplanar_weights.y >= triplanar_weights.x) {
					mip_ddx = triplanar_ddx.xz;
					mip_ddy = triplanar_ddy.xz;
				} else {
					mip_ddx = triplanar_ddx.zy;
					mip_ddy = triplanar_ddy.zy;
				}
			}
			m.emissive = vec3(rt_debug_mip_level(textureSize(sampler2D(bindless_textures[nonuniformEXT(mat.albedo_texture_idx)], SAMPLER_LINEAR_WITH_MIPMAPS_REPEAT), 0),
									  textureQueryLevels(sampler2D(bindless_textures[nonuniformEXT(mat.albedo_texture_idx)], SAMPLER_LINEAR_WITH_MIPMAPS_REPEAT)), mip_ddx, mip_ddy),
					0.0, 0.0);
		} else if (VIS_MODE != 0 && VIS_MODE != 1 && VIS_MODE != 13 && VIS_MODE != RT_VIS_TRANSPARENCY_LAYERS && VIS_MODE != RT_VIS_DIRECTIONAL_SHADOW_BLOCKER) {
			vec3 V = -gl_WorldRayDirectionEXT;
			float NdotV = max(dot(m.normal, V), 0.0001);
			debug_visualize(VIS_MODE, h.geometry_normal, m.normal, tangent_space_normal,
					h.tangent, h.bitangent, uv, m.albedo, orm, m.metalness, m.roughness, mat.specular, m.emissive, V, NdotV);
			return;
		}
	}
#endif // RT_DEBUG_ENABLED
	hit_pack(h, m, hit_normal_flag(h, h.geometry_normal));
#endif
}
#endif // RT_SHADOW_HIT_GROUP

#[any_hit]

#version 460

#VERSION_DEFINES

#pragma shader_stage(any_hit)
#extension GL_EXT_ray_tracing : enable
#extension GL_EXT_buffer_reference : require
#extension GL_EXT_buffer_reference2 : require
#extension GL_ARB_gpu_shader_int64 : require
#extension GL_EXT_nonuniform_qualifier : require

#define GLSL 1
#define RT_STAGE_ANY_HIT 1

// clang-format off
#include "raytracing_inc.glsl"
#include "../scene_data_inc.glsl"
#include "raytracing_common_inc.glsl"
// clang-format on

#define attribs hit_attribs.bary_or_uv
#define RT_HIT_ATTRIBS_DECLARED

#include "raytracing_hit_inc.glsl"

layout(location = 0) rayPayloadInEXT PathPayload payload;

// clang-format off
layout(set = 0, binding = 3, std430) readonly buffer GeometryBuffer {
	GeometryData geometries[];
};

layout(set = 0, binding = 4, std430) readonly buffer MotionIndexBuffer {
	int motion_indices[];
};

layout(set = 0, binding = 5, std430) readonly buffer MaterialBuffer {
	MaterialData materials[];
};
// clang-format on

layout(set = 1, binding = 0) uniform texture2D bindless_textures[];
layout(set = 2, binding = 0) uniform texture2DArray bindless_texture_arrays[];

#include "raytracing_samplers_inc.glsl"

// clang-format off
layout(set = 0, binding = 32, std430) readonly buffer MotionTransforms {
	InstanceMotionData motion_transforms[];
};
// clang-format on

// ============================================================================
// CUSTOM SHADER GLOBALS (injected for per-HG any-hit)
// ============================================================================
#ifdef RT_CUSTOM_HIT_GROUP
// vertex()'s outputs interpolated at the hit only: the alpha test has no screen derivatives.
#define RT_INTERPOLATE_AT_POINTS
#define RT_INTERP_POINTS 1
#include "raytracing_custom_globals_inc.glsl"
#endif

void main() {
	uint geometry_idx = gl_InstanceCustomIndexEXT;
	GeometryData geom = geometries[geometry_idx];
	if (geometry_idx == 0xFFFFFFFFu && textureLod(sampler2DArray(bindless_texture_arrays[nonuniformEXT(geometry_idx)], SAMPLER_LINEAR_REPEAT), vec3(0.0), 0.0).r > 0.0) {
		ignoreIntersectionEXT;
	}

	uint i0, i1, i2;
	get_triangle_indices(geom, i0, i1, i2);
	vec3 bary = vec3(1.0 - attribs.x - attribs.y, attribs.x, attribs.y);

#ifdef RT_CUSTOM_HIT_GROUP
	// Compute hit data inline (cannot include closest_hit_common_inc here).
	uint rt_geometry_idx = geometry_idx;

	vec2 rt_uv;
	vec3 rt_normal;
	vec3 rt_tangent;
	vec3 rt_bitangent;
	bool rt_front_face;
#ifdef ENABLE_INTERSECTION_SHADERS
	if ((geom.flags & FLAG_PROCEDURAL) != 0u) {
		// As compute_hit_data(): the HIT_UV, HIT_NORMAL and HIT_TANGENT the intersection shader reported, which the
		// cut-out reads, not a triangle's (an AABB has no vertices).
		rt_uv = hit_attribs.bary_or_uv;
		rt_normal = normalize(hit_normal_to_world(geom, normalize(unpackSnorm4x8(hit_attribs.packed_normal).xyz)));
		rt_tangent = normalize(hit_tangent_to_world(geom, normalize(unpackSnorm4x8(hit_attribs.packed_tangent).xyz)));
		rt_bitangent = cross(rt_normal, rt_tangent);
		rt_front_face = (dot(rt_normal, -gl_WorldRayDirectionEXT) > 0.0);
	} else
#endif
	{
		rt_uv = fetch_uv(geom, i0, i1, i2, bary);
		TBNResult ah_tbn = fetch_tbn(geom, i0, i1, i2, bary);
		rt_normal = normalize(hit_normal_to_world(geom, ah_tbn.normal));
		rt_tangent = normalize(hit_tangent_to_world(geom, ah_tbn.tangent));
		rt_bitangent = cross(rt_normal, rt_tangent) * ah_tbn.bitangent_sign;
		// As compute_hit_data(): FRONT_FACING and the normal's side as raster has them.
		rt_front_face = rt_triangle_front_facing(geom);
		rt_normal = rt_side_checked_normal(geom, rt_normal, rt_front_face);
	}
#ifdef ENABLE_INTERSECTION_SHADERS
	if ((geom.flags & FLAG_PROCEDURAL) != 0u && !rt_front_face) {
		rt_normal = -rt_normal;
	}
#endif

	vec3 rt_hit_pos = gl_WorldRayOriginEXT + gl_WorldRayDirectionEXT * gl_HitTEXT;
	vec4 rt_color = fetch_color(geom, i0, i1, i2, bary);
	uint rt_i0 = i0;
	uint rt_i1 = i1;
	uint rt_i2 = i2;
	vec3 rt_bary = bary;

#define RT_CUSTOM_REMOVED_POINT ignoreIntersectionEXT;
#include "raytracing_custom_fragment_inc.glsl"

	// Raster's alpha tests, in its order (scene_forward_clustered.glsl): the alpha hash (rt_alpha_hash_kept()), then the scissor.
#ifdef ALPHA_HASH_USED
	if (!rt_alpha_hash_kept(alpha, rt_alpha_hash_seed(gl_WorldRayOriginEXT, gl_WorldRayDirectionEXT, scene_data_block.data.frame_number), geometry_idx, gl_PrimitiveID)) {
		ignoreIntersectionEXT;
	}
#endif
	if (alpha_scissor_threshold > 0.0 && alpha < alpha_scissor_threshold) {
		ignoreIntersectionEXT;
	}
#ifdef RT_TRANSPARENT_SHADOWS
	// The shadow rays' copy of a transparent surface (build_tlas()): its color and alpha filter the light, and the ray goes on.
	if ((geom.flags & FLAG_TRANSPARENT_SHADOW) != 0u && is_shadow_ray(payload.packed_bounces_flags)) {
		vec3 transmittance = shadow_transmittance_load(payload);
		if (shadow_transmittance_filter(transmittance, albedo, alpha)) {
			shadow_transmittance_store(payload, transmittance);
			ignoreIntersectionEXT;
		}
	}
#endif
#else
	// HG0: Standard material alpha test.
	vec2 uv = fetch_uv(geom, i0, i1, i2, bary);
	MaterialData mat = materials[geometry_idx];
	uv = uv * mat.uv1_scale + mat.uv1_offset;
	// The base level, as the opacity micromap is baked (raytracing_omm_bake.glsl): zero gradients take level 0 whatever
	// the sampler's mip bias. A mip following the ray's footprint would disagree with the micromap's known states at a
	// distance (NVIDIA OMM SDK integration guide: "Pick a texture mip and always use that version").
#ifdef RT_TRANSPARENT_SHADOWS
	vec4 albedo = textureGrad(sampler2D(bindless_textures[nonuniformEXT(mat.albedo_texture_idx)], SAMPLER_LINEAR_WITH_MIPMAPS_REPEAT), uv, vec2(0.0), vec2(0.0)) * mat.albedo_color;
	if ((mat.flags & MAT_FLAG_VERTEX_COLOR_ALBEDO) != 0u) {
		albedo *= material_vertex_color(fetch_color(geom, i0, i1, i2, bary), mat.flags);
	}
	float alpha = albedo.a;
	// The shadow rays' copy of a transparent surface (build_tlas()): its color and alpha filter the light, and the ray goes on.
	if ((geom.flags & FLAG_TRANSPARENT_SHADOW) != 0u && is_shadow_ray(payload.packed_bounces_flags)) {
		vec3 transmittance = shadow_transmittance_load(payload);
		if (shadow_transmittance_filter(transmittance, albedo.rgb, alpha)) {
			shadow_transmittance_store(payload, transmittance);
			ignoreIntersectionEXT;
		}
		alpha = 1.0;
	}
#else
	float alpha = textureGrad(sampler2D(bindless_textures[nonuniformEXT(mat.albedo_texture_idx)], SAMPLER_LINEAR_WITH_MIPMAPS_REPEAT), uv, vec2(0.0), vec2(0.0)).a;
	alpha *= mat.albedo_color.a;
	if ((mat.flags & MAT_FLAG_VERTEX_COLOR_ALBEDO) != 0u) {
		alpha *= fetch_color(geom, i0, i1, i2, bary).a;
	}
#endif

	// As ray_query_alpha_test(): the material's threshold, or its alpha hash.
	if ((mat.flags & MAT_FLAG_ALPHA_HASH) != 0u) {
		if (!rt_alpha_hash_kept(alpha, rt_alpha_hash_seed(gl_WorldRayOriginEXT, gl_WorldRayDirectionEXT, scene_data_block.data.frame_number), geometry_idx, gl_PrimitiveID)) {
			ignoreIntersectionEXT;
		}
	} else if (alpha < mat.alpha_threshold) {
		ignoreIntersectionEXT;
	}
#endif
}

#[intersection]

#version 460

#VERSION_DEFINES

#pragma shader_stage(intersection)
#extension GL_EXT_ray_tracing : enable
#extension GL_EXT_buffer_reference : require
#extension GL_EXT_buffer_reference2 : require
#extension GL_ARB_gpu_shader_int64 : require
#extension GL_EXT_nonuniform_qualifier : require

#define GLSL 1
#define RT_STAGE_INTERSECTION 1

// clang-format off
#include "raytracing_inc.glsl"
#include "../scene_data_inc.glsl"
#include "raytracing_data_inc.glsl"
#include "raytracing_common_inc.glsl"
// clang-format on

// Write all attributes and report the intersection. Transparently delta-compresses
// PREV_POSITION into spare .w bytes of packed_normal/tangent + prev_pos_delta_yz.
#define report_intersection(t_hit, kind) \
	{ \
		vec3 _obj_hit = gl_ObjectRayOriginEXT + gl_ObjectRayDirectionEXT * (t_hit); \
		vec3 _delta = any(isnan(m_PREV_POSITION)) ? vec3(0.0) : (m_PREV_POSITION - _obj_hit); \
		uint _n4 = packSnorm4x8(vec4(m_HIT_NORMAL, 0.0)); \
		uint _t4 = packSnorm4x8(vec4(m_HIT_TANGENT, 0.0)); \
		uint _dx = packHalf2x16(vec2(_delta.x, 0.0)); \
		hit_attribs.bary_or_uv = m_HIT_UV; \
		hit_attribs.packed_normal = (_n4 & 0x00FFFFFFu) | ((_dx & 0xFFu) << 24u); \
		hit_attribs.packed_tangent = (_t4 & 0x00FFFFFFu) | (((_dx >> 8u) & 0xFFu) << 24u); \
		hit_attribs.prev_pos_delta_yz = packHalf2x16(vec2(_delta.y, _delta.z)); \
		reportIntersectionEXT(t_hit, kind); \
	}

#ifdef RT_CUSTOM_HIT_GROUP

// clang-format off
layout(set = 0, binding = 3, std430) readonly buffer GeometryBuffer {
	GeometryData geometries[];
};

layout(set = 0, binding = 5, std430) readonly buffer MaterialBuffer {
	MaterialData materials[];
};
// clang-format on

layout(set = 1, binding = 0) uniform texture2D bindless_textures[];
layout(set = 2, binding = 0) uniform texture2DArray bindless_texture_arrays[];

#include "raytracing_samplers_inc.glsl"

layout(buffer_reference, std140) readonly buffer CustomMaterialUniforms{
	/* RT_CUSTOM_UNIFORM_MEMBERS */
};

/* RT_CUSTOM_TEXTURE_DEFINES */

// File-scope built-ins accessible from user helper functions in globals.
float global_time = scene_data_block.data.time;
float global_prev_time = scene_data_block.data.prev_time;
mat4 read_model_matrix = mat4(0.0);
mat4 m_INV_MODEL_MATRIX = mat4(0.0);
mat4 read_view_matrix = transpose(mat4(scene_data_block.data.view_matrix[0], scene_data_block.data.view_matrix[1], scene_data_block.data.view_matrix[2], vec4(0.0, 0.0, 0.0, 1.0)));
mat4 inv_view_matrix = transpose(mat4(scene_data_block.data.inv_view_matrix[0], scene_data_block.data.inv_view_matrix[1], scene_data_block.data.inv_view_matrix[2], vec4(0.0, 0.0, 0.0, 1.0)));
mat4 projection_matrix = scene_data_block.data.projection_matrix;
mat4 inv_projection_matrix = scene_data_block.data.inv_projection_matrix;
vec2 read_viewport_size = scene_data_block.data.viewport_size;
float m_Z_NEAR = scene_data_block.data.z_near;
float m_Z_FAR = scene_data_block.data.z_far;

uint64_t _rt_material_address;
#define material CustomMaterialUniforms(_rt_material_address)

/* RT_CUSTOM_INTERSECTION_GLOBALS */

#endif

void main() {
#ifdef RT_CUSTOM_HIT_GROUP
	// Keeps the texture array table (set 2) in the intersection stage's layout; the arrays only exist in custom hit groups.
	if (gl_InstanceCustomIndexEXT == -1 && textureLod(sampler2DArray(bindless_texture_arrays[nonuniformEXT(0)], SAMPLER_LINEAR_REPEAT), vec3(0.0), 0.0).r > 0.0) {
		return;
	}
	// Writable outputs.
	vec2 m_HIT_UV = vec2(0.0);
	vec3 m_HIT_NORMAL = vec3(0.0, 1.0, 0.0);
	vec3 m_HIT_TANGENT = vec3(1.0, 0.0, 0.0);
	vec3 m_PREV_POSITION = vec3(uintBitsToFloat(0x7FC00000u)); // NaN sentinel = not set.

	// Per-invocation built-ins (require RT intrinsics, only available in main).
	vec3 m_ORIGIN = gl_ObjectRayOriginEXT;
	vec3 m_DIRECTION = gl_ObjectRayDirectionEXT;
	vec3 m_WORLD_ORIGIN = gl_WorldRayOriginEXT;
	vec3 m_WORLD_DIRECTION = gl_WorldRayDirectionEXT;
	float m_T_MIN = gl_RayTminEXT;
	float m_T_MAX = gl_RayTmaxEXT;

	// Resolve custom material uniforms via BDA (assigns file-scope address).
	uint rt_geometry_idx = gl_InstanceCustomIndexEXT;
	MaterialData rt_mat = materials[rt_geometry_idx];
	_rt_material_address = rt_mat.uniform_address;

	// Per-primitive AABB bounds (available when expose_aabb_bounds is enabled).
	GeometryData rt_geom = geometries[rt_geometry_idx];
	vec3 m_AABB_MIN = vec3(0.0);
	vec3 m_AABB_MAX = vec3(0.0);
	if (rt_geom.vertex_address != 0ul) {
		FloatBuffer aabb_buf = FloatBuffer(rt_geom.vertex_address);
		int base = int(gl_PrimitiveID) * 6;
		m_AABB_MIN = vec3(aabb_buf.v[base + 0], aabb_buf.v[base + 1], aabb_buf.v[base + 2]);
		m_AABB_MAX = vec3(aabb_buf.v[base + 3], aabb_buf.v[base + 4], aabb_buf.v[base + 5]);
	}

	mat4 rt_aabb_xform;
	mat4 rt_inv_aabb_xform;
	get_aabb_compression_xforms(rt_geom, rt_aabb_xform, rt_inv_aabb_xform);
	read_model_matrix = mat4(gl_ObjectToWorldEXT) * rt_inv_aabb_xform;
	m_INV_MODEL_MATRIX = rt_aabb_xform * mat4(gl_WorldToObjectEXT);

	/* RT_CUSTOM_INTERSECTION_CODE */

#else
	// Base-variant fallback: never executed at runtime (the intersection
	// stage is always rebuilt per-HG with RT_CUSTOM_HIT_GROUP defined).
	// Only touch unconditional HitAttribs fields so the base variant parses.
	hit_attribs.bary_or_uv = vec2(0.0);
	reportIntersectionEXT(gl_RayTminEXT, 0u);
#endif
}
