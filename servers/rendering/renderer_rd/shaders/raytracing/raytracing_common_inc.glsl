// Shared defines and common bindings for all RT shader stages.
// Include AFTER raytracing_inc.glsl and scene_data_inc.glsl.
// The includer must set exactly one of RT_STAGE_{RAYGEN,MISS,CLOSEST_HIT,ANY_HIT,INTERSECTION}.

// Specialization constant: the flags that change the code (SceneShaderRaytracing::RaytracingFlags), one pipeline each.
layout(constant_id = 0) const uint RT_FLAGS = 0u;

#define RT_FLAG_DLSS_RR_ENABLED (1u << 1)
#define RT_FLAG_NRD_ENABLED (1u << 2) // NRD_ENABLED: the raygen's split for NRD (PT_DENOISER_NRD_REBLUR).
// (1u << 6): DLSS_RR_SPECULAR_MOTION_VECTORS, with RT_FLAG_DLSS_RR_ENABLED only.

// The Environment's fog, from the scene data as raster reads it: uniform across the dispatch, so switching it keeps the
// pipeline and its hit groups.
#define RT_FOG_ENABLED() bool(scene_data_block.data.flags & SCENE_DATA_FLAGS_USE_FOG)

// From the parameters buffer (not in the any-hit stage): changing them does not build another pipeline.
#define RT_GET_SAMPLE_COUNT() max(1u, uint(get_rt_param(RT_PARAM_SAMPLE_COUNT)))
#define RT_GET_MAX_BOUNCES() clamp(uint(get_rt_param(RT_PARAM_MAX_BOUNCES)), 1u, 8u)

// Cull back faces by default; double-sided instances override via CULL_DISABLE flag.
#define RT_RAY_FLAGS gl_RayFlagsCullBackFacingTrianglesEXT
// A shadow ray goes toward the light: the faces raster's shadow pass draws, turned to the light, are hit from behind.
#define RT_SHADOW_RAY_FLAGS gl_RayFlagsCullFrontFacingTrianglesEXT

// TLAS instance masks (RT_INSTANCE_MASK_* in render_raytracing.h).
#define RT_MASK_CAMERA 0x01
#define RT_MASK_SHADOW 0x02
#define RT_MASK_FRONT_LAYER 0x04
// Procedural geometry only, next to SHADOW and CAMERA: what a ray query loop traces apart (RT_PARAM_PROCEDURAL_MASKS).
#define RT_MASK_PROCEDURAL_SHADOW 0x08
#define RT_MASK_PROCEDURAL_CAMERA 0x10
// Seen by every ray but the camera's (render_mode pathtracing_rasterized: drawn by the raster transparent pass instead).
#define RT_MASK_SECONDARY 0x20
// What a ray from a surface sees: the camera's instances and the ones only bounces see.
#define RT_MASK_BOUNCE (RT_MASK_CAMERA | RT_MASK_SECONDARY)
// In place of SHADOW: the casters some lights or receivers do not get the shadow of, one bit per shadow group
// (rendering/pathtracing/shadow_groups, RTShadowGroups): a light's shadow rays take its own (rt_light_shadow_mask()).
#define RT_MASK_SHADOW_GROUPS 0xC0

layout(set = 0, binding = 2, std140) uniform SceneDataBlock {
	SceneData data;
	SceneData prev_data;
}
scene_data_block;

layout(set = 0, binding = 14, std430) readonly buffer GlobalShaderUniformData {
	vec4 data[];
}
global_shader_uniforms;

// ============================================================================
// CAMERA-RELATIVE POSITIONS (motion vectors, depth guides)
// ============================================================================
// A pixel's motion and depth come from positions relative to the current camera, never from absolute world positions
// through matrices holding the camera's translation: a few kilometers from the origin a float steps by about a
// millimeter, the jittered hit point lands on different steps each frame, and a still pixel got up to a pixel of
// motion, which Ray Reconstruction took for noise (PT-CAMERA-RELATIVE-MOTION-FIXES.md; the same defect as raster's
// CAMERA-REPROJECTION-FIXES.md). The common practice of large worlds: Unreal's "Translated World Space" ("Camera
// Relative World Space", Large World Coordinates Rendering in Unreal Engine 5), where "it is safe to use floats".
// Every sum that takes two large origins apart, and every sum a camera-relative position then joins, is `precise`
// (GLSL 4.60, 4.7.1: "done in their stated order and with operator consistency"; SPIR-V NoContraction, HLSL precise):
// NVIDIA's Vulkan compiler regrouped p + ((B' p' - B p) + (o' - o)) around the origins, and still geometry got up to
// 0.4 px of motion at 15 km although the motion added was exactly zero (D3D12 kept the order).
// The helpers that read the scene data alone are here, for every stage (the any-hit's DEPTH_TEXTURE too); those that read
// RaytracingParams follow it.

/// The current camera's origin, as the raygen starts the camera rays from it.
vec3 rt_camera_origin() {
	return vec3(scene_data_block.data.inv_view_matrix[0].w, scene_data_block.data.inv_view_matrix[1].w, scene_data_block.data.inv_view_matrix[2].w);
}

/// The camera-relative position of the point at p_t along the ray p_origin + t * p_dir, from the ray itself: its origin
/// less the camera's, two floats whose difference is exact or correctly rounded, plus the distance along it. A camera
/// ray's origin is the camera's: the position is p_t * p_dir.
vec3 rt_camera_relative(vec3 p_origin, vec3 p_dir, float p_t) {
	precise vec3 origin_offset = p_origin - rt_camera_origin();
	precise vec3 position = origin_offset + p_dir * p_t;
	return position;
}

/// The NDC depth (the jittered projection's, as raster's depth buffer) of a camera-relative point: the view's rotation
/// alone, the camera's translation being already out.
float rt_ndc_depth(vec3 p_camera_relative) {
	const mat3 view_rotation = transpose(mat3(scene_data_block.data.view_matrix[0].xyz, scene_data_block.data.view_matrix[1].xyz, scene_data_block.data.view_matrix[2].xyz));
	const vec4 clip = scene_data_block.data.projection_matrix * vec4(view_rotation * p_camera_relative, 1.0);
	return clip.z / clip.w;
}

#ifndef RT_STAGE_ANY_HIT

layout(set = 0, binding = 6, std140) uniform RaytracingParams {
	vec4 rt_params[4];
	// The motion vectors' unjittered matrices, from the current camera-relative world (rt_camera_relative()) to the
	// previous and the current clip space (RenderRaytracing, camera_relative_view()).
	mat4 prev_clip_from_camera_relative;
	mat4 curr_clip_from_camera_relative;
	// RendererRD::camera_background_reprojection(), for rt_background_motion_vector().
	mat3 background_reprojection;
	// The pixels the front layer surfaces can cover: the first one, and past the last one (RenderRaytracing::front_layer_rect).
	uvec4 front_layer_rect;
};

float get_rt_param(uint idx) {
	return rt_params[idx >> 2u][idx & 3u];
}

/// How far behind a reflector the sky it shows is put for the reflection's motion vector, the rays' own length being too
/// near: there, a camera that moves and does not turn gave it a motion. NVIDIA's RTXPT puts the background at
/// kEnvironmentMapSceneDistance too (PathTracer/Config.h). Under an orthographic camera, whose rays are parallel, the
/// reflection stays on the reflector: a far point would leave the image as soon as the camera turns.
float rt_background_motion_t() {
	return scene_data_block.data.projection_matrix[3][3] != 0.0 ? 0.0 : 5000000.0;
}

/// The UV of a camera-relative point through one of the motion vectors' matrices.
vec2 project_uv(vec3 p_camera_relative, mat4 p_clip_from_camera_relative) {
	vec4 clip = p_clip_from_camera_relative * vec4(p_camera_relative, 1.0);
	return clip.xy / clip.w * 0.5 + 0.5;
}

/// The screen motion (previous UV minus current, rt_velocity_image's convention) of the point at camera-relative position
/// p_pos that moved by p_motion since the previous frame (previous world position minus current, rt_instance_motion()).
/// Exactly zero for a still point under a still camera: the two matrices are then the same.
vec2 rt_motion_vector(vec3 p_pos, vec3 p_motion) {
	precise vec3 previous_pos = p_pos + p_motion;
	return project_uv(previous_pos, prev_clip_from_camera_relative) - project_uv(p_pos, curr_clip_from_camera_relative);
}

/// The screen motion of the background the raster sky pass draws at the pixel of p_pos, any camera-relative point of the ray
/// that missed (derive_background_motion_vector(), motion_vector_inc.glsl).
vec2 rt_background_motion_vector(vec3 p_pos) {
	const vec2 ndc = project_uv(p_pos, curr_clip_from_camera_relative) * 2.0 - 1.0;
	const vec3 previous_pos = background_reprojection * vec3(ndc, 1.0);
	return (previous_pos.xy / previous_pos.z - ndc) * 0.5;
}

/// The motion (previous world position minus current) of a point of an instance whose current object-to-world transform
/// is p_object_to_world and previous one p_prev_object_to_world, at p_object_pos in its object space now, having moved by
/// p_object_motion in that space since the previous frame (previous object position minus current). The origins are
/// subtracted first, two floats exact or correctly rounded, and only object-space positions and differences go through
/// the bases: no absolute position is formed, and a point that did not move gets exactly zero. As Unreal makes a
/// primitive's matrix camera-relative before any position goes through it (DFFastToTranslatedWorld(), "Translated World
/// Space").
vec3 rt_instance_motion(mat4x3 p_object_to_world, mat4x3 p_prev_object_to_world, vec3 p_object_pos, vec3 p_object_motion) {
	precise vec3 origin_motion = p_prev_object_to_world[3] - p_object_to_world[3];
	precise vec3 motion = ((mat3(p_prev_object_to_world) - mat3(p_object_to_world)) * p_object_pos + mat3(p_prev_object_to_world) * p_object_motion) + origin_motion;
	return motion;
}

/// A camera-relative point's position in the object space of an instance whose world-to-object transform is
/// p_world_to_object and current object-to-world transform p_object_to_world, its origin subtracted first as above.
vec3 rt_camera_relative_to_object(vec3 p_camera_relative, mat4x3 p_object_to_world, mat4x3 p_world_to_object) {
	precise vec3 camera_to_object = rt_camera_origin() - p_object_to_world[3];
	precise vec3 relative_to_object = p_camera_relative + camera_to_object;
	return mat3(p_world_to_object) * relative_to_object;
}

// The images of a pixel's primary surface that the raygen writes and reads back across TraceRay and reorder points (no
// other stage writes them): `coherent` (DXIL globallycoherent), and every stage that writes
// them follows its writes with rt_primary_outputs_barrier(), before its next TraceRay / reorder point. DXR, "Execution and
// memory ordering": memory operations of a callee "can similarly be guaranteed to be visible to the caller [...] with
// similar UAV declaration and writes followed by memory barrier in the writing shader", the UAV [globallycoherent]; DXR,
// "Reorder points - memory coherence and visibility" (Shader Execution Reordering): across a reorder point, including "a
// write performed before MaybeReorderThread or TraceRay and a subsequent read in the same shader" and "data written in the
// closesthit shader and read in the raygeneration shader", a [globallycoherent] UAV whose writer issues a
// DeviceMemoryBarrier "between the write and the reorder point" (the stronger form of [reordercoherent]). Vulkan: a
// Coherent image with a device scope barrier covers the ShaderCallKHR scope. NVIDIA showed the writes without them;
// nothing guaranteed it. Which stage writes each one is said where it is declared; no closest hit writes any
// (PT-PRIMARY-OUTPUTS-RAYGEN-FIXES).
#define RT_PRIMARY_OUTPUT coherent
void rt_primary_outputs_barrier() {
	memoryBarrierImage();
}

// The denoisers' images are declared in every variant, whichever denoiser it writes for (RenderRaytracing binds a
// placeholder to those it does not): every variant then has the same layout, and the hit groups, whose code does not
// depend on the denoiser, are compiled once for all of them (SceneShaderRaytracing's RT_RAYGEN_ONLY_FLAGS). Only the
// code that writes them is under DLSS_RR_ENABLED / NRD_ENABLED.

// The guides of the primary surfaces: DLSS Ray Reconstruction's, which NRD (NRD_ENABLED) also takes: its normal and
// roughness, and the albedos the diffuse and specular light were divided by (raytracing_nrd_composite.glsl). Written by the
// raygen (trace_path_ray() where the camera ray misses, shade_and_bounce(), the front layer, the peeled layers), which
// reads them back across later traces: RT_PRIMARY_OUTPUT.
layout(set = 0, binding = 9, rgba16f) RT_PRIMARY_OUTPUT uniform image2D dlss_rr_diffuse_albedo;
layout(set = 0, binding = 10, rgba16f) RT_PRIMARY_OUTPUT uniform image2D dlss_rr_specular_albedo;
layout(set = 0, binding = 11, rgba16f) RT_PRIMARY_OUTPUT uniform image2D dlss_rr_normal_roughness;

// Ray Reconstruction's specular hit distance: the raygen writes it, and again over the front layer or a peeled layer:
// RT_PRIMARY_OUTPUT.
layout(set = 0, binding = 12, r16f) RT_PRIMARY_OUTPUT uniform image2D dlss_rr_specular_hit_dist;
// The primary hit's depth guide, written by the raygen: NDC depth for Ray Reconstruction (RenderRaytracing::
// dlss_rr_get_depth()); NRD's IN_VIEWZ in the NRD variants, the view depth, NRD_SKY_VIEW_Z where the camera ray missed.
layout(set = 0, binding = 39, r32f) uniform image2D rt_guide_depth_image;
// Ray Reconstruction's specular motion vectors (rendering/pathtracing/specular_motion_vectors), in rt_velocity_image's
// convention: written by the raygen (rt_specular_motion_vector(); where the camera ray misses, trace_path_ray()).
layout(set = 0, binding = 44, rg16f) RT_PRIMARY_OUTPUT uniform image2D dlss_rr_specular_motion_vectors;

// Binding 14 is reserved for GlobalShaderUniformData (declared above).
// Samplers occupy 16-27 (see raytracing_samplers_inc.glsl); velocity sits at
// the first free slot past them so we do not collide with either.
// The primary surface's motion vectors and NDC depth: written once per pixel by the raygen alone, from sample 0's camera
// ray (rt_primary_depth / rt_primary_velocity, raytracing_shade_inc.glsl), and never read back by the path tracer: no
// coherence needed. The closest hit wrote them, and the raygen read them back, until PT-PRIMARY-OUTPUTS-RAYGEN-FIXES.
layout(set = 0, binding = 28, rg16f) uniform image2D rt_velocity_image;
layout(set = 0, binding = 15, r32f) uniform image2D rt_depth_image;

#endif // !RT_STAGE_ANY_HIT

// Hit attributes: a triangle's barycentrics (BuiltInTriangleIntersectionAttributes, required in triangle hit groups by
// the DXR spec, "Intersection attributes structure"), or with ENABLE_INTERSECTION_SHADERS, which only procedural hit
// groups' shaders get, the structure their intersection shader reports. Every shader of a hit group uses the same one.
#if defined(RT_STAGE_CLOSEST_HIT) || defined(RT_STAGE_ANY_HIT) || defined(RT_STAGE_INTERSECTION)
struct HitAttribs {
	vec2 bary_or_uv;
#ifdef ENABLE_INTERSECTION_SHADERS
	uint packed_normal; // xyz: snorm8 normal,  w: delta.x FP16 low byte.
	uint packed_tangent; // xyz: snorm8 tangent, w: delta.x FP16 high byte.
	uint prev_pos_delta_yz; // packHalf2x16(delta.y, delta.z).
#endif
};
hitAttributeEXT HitAttribs hit_attribs;
#endif
