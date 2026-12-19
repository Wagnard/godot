// Shared definitions for raytracing shaders (raygen, miss, closest_hit, any_hit).
// Must be included before scene_data_inc.glsl since it defines MAX_VIEWS.
#include "../oct_inc.glsl"

#define MAX_VIEWS 2

#ifndef PI
#define PI 3.141592653589f
#endif

// ============================================================================
// RT_PARAMS INDICES - Must match RT_PARAM_* in scene_shader_raytracing.h
// ============================================================================
// rt_params is a vec4[4] uniform buffer (16 floats total)
// Access: rt_params[idx >> 2][idx & 3] or get_rt_param(idx)
#define RT_PARAM_VIS_MODE 0 // rt_params[0].x - Debug visualization mode (0 = disabled)
#define RT_PARAM_SAMPLE_COUNT 1 // rt_params[0].y - Samples per pixel
#define RT_PARAM_MAX_BOUNCES 2 // rt_params[0].z - Maximum ray bounces
#define RT_PARAM_DENOISER 3 // rt_params[0].w - Denoiser selection (0=none, 1=DLSS RR, 2=NRD ReBLUR)
#define RT_PARAM_FRONT_LAYER_COUNT 4 // rt_params[1].x - Transparent surfaces in the TLAS (front layer reflections)
#define RT_PARAM_DECAL_COUNT 5 // rt_params[1].y - Decals in the decal buffer (raytracing_decals_inc.glsl)
#define RT_PARAM_PROCEDURAL_MASKS 6 // rt_params[1].z - RT_MASK_PROCEDURAL_* bits held by this frame's TLAS
#define RT_PARAM_ENV_SAMPLING 7 // rt_params[1].w - 1 when the sky sampling distribution was built this frame (raytracing_environment_inc.glsl)
#define RT_PARAM_BACKGROUND_COLOR 8 // rt_params[2].xyz - Background color seen by camera rays (linear, with its energy)
#define RT_PARAM_BACKGROUND_COLOR_USED 11 // rt_params[2].w - 1 where the raster clears to the background color (no sky drawn)
#define RT_PARAM_REFLECTION_BACKGROUND 12 // rt_params[3].x - 1 when reflections show the background color (REFLECTION_SOURCE_BG)
#define RT_PARAM_FLAGS 13 // rt_params[3].y - RT_PARAM_FLAG_* bits, runtime switches (a later one takes the next bit)
#define RT_PARAM_FLAG_LIGHT_SAMPLING_RIS 1u // Bit 0: rendering/pathtracing/light_sampling_ris
#define RT_PARAM_FLAG_RUSSIAN_ROULETTE 2u // Bit 1: rendering/pathtracing/russian_roulette
#define RT_PARAM_FLAG_DECALS_SINGULAR_ONLY 4u // Bit 2: rendering/pathtracing/decals Singular Only (RT_DECAL_MODE variant)
#define RT_PARAM_FLAG_PERFORMANCE 8u // Bit 3: rendering/pathtracing/quality_preset Performance (raygen only)
// Bits 4-7: the light index + 1 of the sun whose shadow NRD's SIGMA denoises, 0: none (NRD_ENABLED variant)
#define RT_PARAM_FLAG_NRD_SUN_SHIFT 4u
#define RT_PARAM_FLAG_NRD_SUN_MASK 0xFu
// Bits 8-14: rendering/pathtracing/max_transparency_layers, the layers a camera ray peels (RT_TRANSPARENCY_PEELING variant)
#define RT_PARAM_FLAG_PEEL_LAYERS_SHIFT 8u
#define RT_PARAM_FLAG_PEEL_LAYERS_MASK 0x7Fu
#define RT_PARAM_LIGHT_COUNT 14 // rt_params[3].z - Number of active lights in light buffer
#define RT_PARAM_FRAME_INDEX 15 // rt_params[3].w - Frame counter for temporal variation

// RT_PARAM_VIS_MODE values (Environment.PathtracingDebugMode) of debug views the raygen draws: the closest hit returns the
// material for them, as for 1 and 13 (debug_reflection_view()).
#define RT_VIS_TRANSPARENCY_LAYERS 23
#define RT_VIS_DIRECTIONAL_SHADOW_BLOCKER 27
#define RT_VIS_TEXTURE_MIP 30 // The closest hit returns the material, its texture's mip level in the emission's red.

// ============================================================================
// PATHTRACING PAYLOAD: the hit's material (48 bytes, fp16/unorm-packed; 40 with PT_PAYLOAD_COMPACT)
// ============================================================================
// The closest hit evaluates the material and returns it here (hit_pack()); the raygen shades the hit and keeps the path's
// state (raytracing_shade_inc.glsl). NVIDIA, "Best Practices for Using NVIDIA RTX Ray Tracing (Updated)", Hit shading:
// "Consider moving common code outside of hit and miss shaders", and "Minimize live state across ray-trace calls": no hit
// shader traces a ray. In: packed_bounces_flags (the path's flags, read by the primary writes and the front layer) and
// hit_t (a front layer ray: the opaque surface's distance behind). Normals are 16-bit unorm octahedral pairs. The spawn
// offset (rt_spawn_offset_encode(), hit_spawn_offset()) takes 8 bits of the metalness / specular word.

// PT_PAYLOAD_COMPACT: 40 bytes: albedo fp16 and normals 16-bit octahedral as in the 48-byte layout, roughness / AO / AO
// light affect 10-12-bit unorm (finer than the 8-bit textures they come from), metalness and specular 7-bit unorm (the
// spawn offset takes the rest of their word), emissive and backlight in the shared exponent format RGB9E5 (9-bit mantissas,
// the range of fp16), at most 2^22 geometries.
// Measured on 2026-10-25: no gain over 48 bytes in the forest (PT-SHADE-IN-RAYGEN-STUDY.md, 2d). Off.
//#define PT_PAYLOAD_COMPACT

uint pack_unorm_bits(float p_value, uint p_bits) {
	return uint(round(clamp(p_value, 0.0, 1.0) * float((1u << p_bits) - 1u)));
}

float unpack_unorm_bits(uint p_value, uint p_bits) {
	return float(p_value & ((1u << p_bits) - 1u)) / float((1u << p_bits) - 1u);
}

// The hit's spawn offset (hit_spawn_offset()) in 8 bits: a power of two in eighths of an octave, rounded up (at most 9 %
// more than the bound), from 2^-26 m (15 nm, code 1; smaller offsets round up to it) to 16 m (code 240); code 0 is no
// offset.
#define RT_SPAWN_OFFSET_LOG2_MIN -26.0
#define RT_SPAWN_OFFSET_CODE_MAX 240.0

uint rt_spawn_offset_encode(float p_offset) {
	if (!(p_offset > 0.0)) {
		return 0u;
	}
	const float code = ceil((log2(p_offset) - RT_SPAWN_OFFSET_LOG2_MIN) * 8.0);
	return uint(clamp(code, 1.0, RT_SPAWN_OFFSET_CODE_MAX));
}

float rt_spawn_offset_decode(uint p_code) {
	return p_code == 0u ? 0.0 : exp2(float(p_code) * 0.125 + RT_SPAWN_OFFSET_LOG2_MIN);
}

/// The point p_t along the ray p_origin + t * p_dir, as the closest hit (hit_spawn_offset()) and the raygen
/// (rt_spawn_point()) both compute it: not contracted, so the two stages get the same floats (a multiply and an add, each
/// correctly rounded in Vulkan's and D3D's float32 rules), and the spawn offset measured in one holds in the other.
vec3 rt_hit_point(vec3 p_origin, vec3 p_dir, float p_t) {
	precise vec3 p = p_origin + p_dir * p_t;
	return p;
}

// HIT_FLAG_NORMAL_FROM_GEOMETRY (bit 26, with the layouts below): the normal the material's normal map leans from is the hit's
// geometry_normal, whose horizon then hides the lights below it (lights_evaluate_light()).
#define HIT_FLAG_UNSHADED (1u << 28u)
#define HIT_FLAG_SPECULAR_DISABLED (1u << 29u)
#define HIT_FLAG_PASS_THROUGH (1u << 30u) // vertex() removed the point: the same ray goes on past the hit (path_drop_hit()).
#define HIT_FLAG_DEBUG (1u << 31u) // A debug view: emissive is the pixel's color.

// The shared exponent format of GL_EXT_texture_shared_exponent (N = 9, B = 15), as the extension's specification encodes it.
uint pack_rgb9e5(vec3 p_c) {
	const vec3 c = clamp(p_c, vec3(0.0), vec3(65408.0));
	const float max_c = max(max(c.r, c.g), max(c.b, 1e-30));
	int exp_shared = max(-16, int(floor(log2(max_c)))) + 1 + 15;
	if (floor(max_c / exp2(float(exp_shared - 15 - 9)) + 0.5) >= 512.0) {
		exp_shared++;
	}
	const uvec3 m = uvec3(min(floor(c / exp2(float(exp_shared - 15 - 9)) + 0.5), vec3(511.0)));
	return m.r | (m.g << 9u) | (m.b << 18u) | (uint(exp_shared) << 27u);
}

vec3 unpack_rgb9e5(uint p_v) {
	return vec3(uvec3(p_v & 0x1FFu, (p_v >> 9u) & 0x1FFu, (p_v >> 18u) & 0x1FFu)) * exp2(float(int(p_v >> 27u) - 15 - 9));
}

#ifdef PT_PAYLOAD_COMPACT

#define HIT_FLAGS_MASK 0xF0000000u
#define HIT_FLAG_LIGHT_VERTEX 0u // No room for it: the lights shade the hit itself.
#define HIT_FLAG_NORMAL_FROM_GEOMETRY 0u // No room for it: the shading normal's horizon alone hides the lights.

struct PathPayload {
	uint packed_bounces_flags; // [flags:8][environment MIS:16][diffuse:4][total:4]; a miss sets PATH_TERMINATED_FLAG.
	float hit_t;
	uint oct_geometry_normal; // World space, flipped for back-face hits.
	uint oct_normal; // The material's shading normal, world space.
	uint albedo_rg; // fp16 pair.
	uint albedo_b_ao_light_affect_flags; // fp16 albedo b, 12-bit AO light affect, HIT_FLAG_* in bits 28-31.
	uint roughness_metalness_specular_spawn; // unorm 10 / 7 / 7 bits, the spawn offset's 8-bit code.
	uint emissive; // RGB9E5. A miss: the light it brings, by the multiple importance sampling weight.
	uint backlight; // RGB9E5.
	uint geometry_idx_ao; // Bits 0-21: the geometry index; 22-31: AO (unorm10).
};

#define HIT_GEOMETRY_IDX_MASK 0x003FFFFFu

#else

// The material wrote LIGHT_VERTEX: its colors are packed tighter, to make room for the shift of the point its lights shade
// (payload_write_light_vertex()).
#define HIT_FLAG_LIGHT_VERTEX (1u << 27u)
#define HIT_FLAG_NORMAL_FROM_GEOMETRY (1u << 26u)
#define HIT_FLAGS_MASK 0xFC000000u

struct PathPayload {
	uint packed_bounces_flags; // [flags:8][environment MIS:16][diffuse:4][total:4]; a miss sets PATH_TERMINATED_FLAG.
	float hit_t;
	uint oct_geometry_normal; // World space, flipped for back-face hits.
	uint oct_normal; // The material's shading normal, world space.
	uint albedo_rg; // fp16 pairs from here.
	uint albedo_b_roughness;
	uint emissive_rg; // A miss: the light it brings, by the multiple importance sampling weight.
	uint emissive_b_backlight_r;
	uint backlight_gb;
	uint metalness_specular_spawn; // unorm12 pair (finer than the 8-bit textures they come from), the spawn offset's 8-bit code.
	uint ao_ao_light_affect; // RT_RAY_CONES: unorm12 pair, and in bits 24-31 the hit's curvature spread (rt_cone_curvature_pack()).
	uint geometry_idx_flags; // Bits 0-25: the geometry index (an instance custom index, 24 bits); 26-31: HIT_FLAG_*.
};

#define HIT_GEOMETRY_IDX_MASK 0x03FFFFFFu

#endif

/// The payload unpacked, in the raygen.
struct HitRecord {
	float hit_t;
	vec3 geometry_normal;
	vec3 normal;
	vec3 albedo;
	float roughness;
	float metalness;
	float specular;
	vec3 emissive;
	vec3 backlight;
	float ao;
	float ao_light_affect;
	uint geometry_idx;
	uint flags;
	// How far along geometry_normal a ray leaving the hit starts from origin + hit_t * direction (rt_spawn_point()).
	float spawn_offset;
	// HIT_FLAG_LIGHT_VERTEX: from the hit to the point its lights shade, world space (rt_light_spawn_point()). Else 0.
	vec3 light_offset;
#ifdef RT_RAY_CONES
	float cone_curvature_spread; // What a reflection at the hit adds to the cone's spread (hit_cone_curvature_spread()).
#endif
};

/// fp16 with the range clamped, as the radiance always was.
uint pack_half2_clamped(vec2 p_value) {
	return packHalf2x16(clamp(p_value, vec2(-65504.0), vec2(65504.0)));
}

#ifdef RT_RAY_CONES
// The spread, in radians, that the curvature of the surface at a hit adds to the cone reflected there
// (hit_cone_curvature_spread(), raytracing_hit_inc.glsl), in 8 bits of the payload: 0 for a flat surface, else the sign
// (set: concave, the cone narrows) and the magnitude's logarithm in 7 bits, from 2^-17 (a hundredth of a 4K pixel's
// angle) to 2^2 radians in steps of 0.15 octave: 5 % of the spread at most, 0.08 mip level. The 8 bits are those the
// AO and the AO light affect give up, 12 bits each here instead of 16 (PathPayload): their 0 and 1 stay exact, and the
// rest moves by 1 / 8190 at most, a sixteenth of the step of the 8-bit textures AO comes from.
#define RT_CONE_CURVATURE_LOG2_MIN -17.0
#define RT_CONE_CURVATURE_LOG2_STEP (19.0 / 126.0)

uint rt_cone_curvature_pack(float p_spread) {
	const float magnitude = abs(p_spread);
	if (!(magnitude >= exp2(RT_CONE_CURVATURE_LOG2_MIN))) {
		return 0u; // Flat, or not a number.
	}
	const float level = clamp((log2(magnitude) - RT_CONE_CURVATURE_LOG2_MIN) / RT_CONE_CURVATURE_LOG2_STEP, 0.0, 126.0);
	return (uint(level + 0.5) + 1u) | (p_spread < 0.0 ? 0x80u : 0u);
}

float rt_cone_curvature_unpack(uint p_packed) {
	const uint level = p_packed & 0x7Fu;
	if (level == 0u) {
		return 0.0;
	}
	const float magnitude = exp2(RT_CONE_CURVATURE_LOG2_MIN + float(level - 1u) * RT_CONE_CURVATURE_LOG2_STEP);
	return (p_packed & 0x80u) != 0u ? -magnitude : magnitude;
}

// The closest hit's (hit_pack()), packed, for payload_write_material(): a global rather than a second write of the
// payload's word, which would read the payload back in the hit shader (PT-VK-SER-HG0-PAYLOAD-READ-WA.md).
uint rt_payload_cone_curvature = 0u;
#endif // RT_RAY_CONES

/// What the closest hit returns (hit_t aside). p_spawn_offset: hit_spawn_offset().
void payload_write_material(inout PathPayload p, vec3 p_geometry_normal, vec3 p_normal, vec3 p_albedo, float p_roughness, float p_metalness, float p_specular, vec3 p_emissive, vec3 p_backlight, float p_ao, float p_ao_light_affect, uint p_geometry_idx, uint p_flags, float p_spawn_offset) {
#ifdef PT_PAYLOAD_COMPACT
	p.oct_geometry_normal = packUnorm2x16(vec3_to_oct(p_geometry_normal));
	p.oct_normal = packUnorm2x16(vec3_to_oct(p_normal));
	p.albedo_rg = pack_half2_clamped(p_albedo.rg);
	p.albedo_b_ao_light_affect_flags = (pack_half2_clamped(vec2(p_albedo.b, 0.0)) & 0xFFFFu) | (pack_unorm_bits(p_ao_light_affect, 12u) << 16u) | p_flags;
	p.roughness_metalness_specular_spawn = pack_unorm_bits(p_roughness, 10u) | (pack_unorm_bits(p_metalness, 7u) << 10u) | (pack_unorm_bits(p_specular, 7u) << 17u) | (rt_spawn_offset_encode(p_spawn_offset) << 24u);
	p.emissive = pack_rgb9e5(p_emissive);
	p.backlight = pack_rgb9e5(p_backlight);
	p.geometry_idx_ao = (p_geometry_idx & HIT_GEOMETRY_IDX_MASK) | (pack_unorm_bits(p_ao, 10u) << 22u);
#else
	p.oct_geometry_normal = packUnorm2x16(vec3_to_oct(p_geometry_normal));
	p.oct_normal = packUnorm2x16(vec3_to_oct(p_normal));
	p.albedo_rg = pack_half2_clamped(p_albedo.rg);
	p.albedo_b_roughness = pack_half2_clamped(vec2(p_albedo.b, p_roughness));
	p.emissive_rg = pack_half2_clamped(p_emissive.rg);
	p.emissive_b_backlight_r = pack_half2_clamped(vec2(p_emissive.b, p_backlight.r));
	p.backlight_gb = pack_half2_clamped(p_backlight.gb);
	p.metalness_specular_spawn = pack_unorm_bits(p_metalness, 12u) | (pack_unorm_bits(p_specular, 12u) << 12u) | (rt_spawn_offset_encode(p_spawn_offset) << 24u);
#ifdef RT_RAY_CONES
	p.ao_ao_light_affect = pack_unorm_bits(p_ao, 12u) | (pack_unorm_bits(p_ao_light_affect, 12u) << 12u) | (rt_payload_cone_curvature << 24u);
#else
	p.ao_ao_light_affect = packUnorm2x16(vec2(p_ao, p_ao_light_affect));
#endif
	p.geometry_idx_flags = (p_geometry_idx & HIT_GEOMETRY_IDX_MASK) | p_flags;
#endif
}

/// After payload_write_material(), for a material that writes LIGHT_VERTEX: the same material and p_light_offset, from the
/// hit to the point its lights shade, in world space. In the same 48 bytes: the albedo, the emission and the backlight take
/// the shared exponent format (9-bit mantissas, fp16's range without its negative values), 48 bits fewer, which hold the
/// offset as fp16 (within 1 / 2048 of each component). Every word is written whole, none read back
/// (PT-VK-SER-HG0-PAYLOAD-READ-WA.md).
void payload_write_light_vertex(inout PathPayload p, vec3 p_albedo, float p_roughness, vec3 p_emissive, vec3 p_backlight, uint p_geometry_idx, uint p_flags, vec3 p_light_offset) {
#ifndef PT_PAYLOAD_COMPACT
	p.albedo_rg = pack_rgb9e5(p_albedo);
	p.albedo_b_roughness = pack_half2_clamped(vec2(p_light_offset.x, p_roughness));
	p.emissive_rg = pack_rgb9e5(p_emissive);
	p.emissive_b_backlight_r = pack_half2_clamped(p_light_offset.yz);
	p.backlight_gb = pack_rgb9e5(p_backlight);
	p.geometry_idx_flags = (p_geometry_idx & HIT_GEOMETRY_IDX_MASK) | p_flags | HIT_FLAG_LIGHT_VERTEX;
#endif
}

/// A miss or a debug view: only the light (the color) and the flags.
void payload_write_light(inout PathPayload p, vec3 p_light, uint p_flags) {
#ifdef PT_PAYLOAD_COMPACT
	p.emissive = pack_rgb9e5(p_light);
	p.albedo_b_ao_light_affect_flags = p_flags;
#else
	p.emissive_rg = pack_half2_clamped(p_light.rg);
	p.emissive_b_backlight_r = pack_half2_clamped(vec2(p_light.b, 0.0));
	p.geometry_idx_flags = p_flags;
#endif
}

/// A point vertex() removed (HIT_FLAG_PASS_THROUGH): a path's ray goes on past the hit's distance (path_drop_hit()). The
/// triangle's normal and spawn offset are for debug_transparency_layers(), which starts a new ray there (rt_spawn_point()).
void payload_write_pass_through(inout PathPayload p, vec3 p_geometry_normal, float p_spawn_offset) {
	payload_write_light(p, vec3(0.0), HIT_FLAG_PASS_THROUGH);
	p.oct_geometry_normal = packUnorm2x16(vec3_to_oct(p_geometry_normal));
#ifdef PT_PAYLOAD_COMPACT
	p.roughness_metalness_specular_spawn = rt_spawn_offset_encode(p_spawn_offset) << 24u;
#else
	p.metalness_specular_spawn = rt_spawn_offset_encode(p_spawn_offset) << 24u;
#endif
}

/// A motion ray's hit (the shadow ray type's closest hit, raytracing_motion_inc.glsl), without SER: the hit's geometry index
/// and the motion of its point (rt_point_motion()), hit_t aside. In words the material's hit writes too: NVIDIA's Vulkan
/// driver broke the image when the closest hits wrote more payload fields (PT-VK-SER-PAYLOAD-WA.md).
void payload_write_hit_motion(inout PathPayload p, uint p_geometry_idx, vec3 p_motion) {
	p.oct_geometry_normal = floatBitsToUint(p_motion.x);
	p.oct_normal = floatBitsToUint(p_motion.y);
	p.albedo_rg = floatBitsToUint(p_motion.z);
#ifdef PT_PAYLOAD_COMPACT
	p.geometry_idx_ao = p_geometry_idx & HIT_GEOMETRY_IDX_MASK;
#else
	p.geometry_idx_flags = p_geometry_idx & HIT_GEOMETRY_IDX_MASK;
#endif
}

/// payload_write_hit_motion()'s motion; r_geometry_idx its geometry index.
vec3 hit_unpack_motion(PathPayload p, out uint r_geometry_idx) {
#ifdef PT_PAYLOAD_COMPACT
	r_geometry_idx = p.geometry_idx_ao & HIT_GEOMETRY_IDX_MASK;
#else
	r_geometry_idx = p.geometry_idx_flags & HIT_GEOMETRY_IDX_MASK;
#endif
	return vec3(uintBitsToFloat(p.oct_geometry_normal), uintBitsToFloat(p.oct_normal), uintBitsToFloat(p.albedo_rg));
}

HitRecord hit_unpack(PathPayload p) {
	HitRecord r;
	r.hit_t = p.hit_t;
#ifdef PT_PAYLOAD_COMPACT
	r.geometry_normal = oct_to_vec3(unpackUnorm2x16(p.oct_geometry_normal) * 2.0 - 1.0);
	r.normal = oct_to_vec3(unpackUnorm2x16(p.oct_normal) * 2.0 - 1.0);
	r.albedo = vec3(unpackHalf2x16(p.albedo_rg), unpackHalf2x16(p.albedo_b_ao_light_affect_flags & 0xFFFFu).x);
	r.ao_light_affect = unpack_unorm_bits(p.albedo_b_ao_light_affect_flags >> 16u, 12u);
	r.roughness = unpack_unorm_bits(p.roughness_metalness_specular_spawn, 10u);
	r.metalness = unpack_unorm_bits(p.roughness_metalness_specular_spawn >> 10u, 7u);
	r.specular = unpack_unorm_bits(p.roughness_metalness_specular_spawn >> 17u, 7u);
	r.spawn_offset = rt_spawn_offset_decode(p.roughness_metalness_specular_spawn >> 24u);
	r.emissive = unpack_rgb9e5(p.emissive);
	r.backlight = unpack_rgb9e5(p.backlight);
	r.ao = unpack_unorm_bits(p.geometry_idx_ao >> 22u, 10u);
	r.geometry_idx = p.geometry_idx_ao & HIT_GEOMETRY_IDX_MASK;
	r.flags = p.albedo_b_ao_light_affect_flags & HIT_FLAGS_MASK;
	r.light_offset = vec3(0.0);
#else
	r.geometry_normal = oct_to_vec3(unpackUnorm2x16(p.oct_geometry_normal) * 2.0 - 1.0);
	r.normal = oct_to_vec3(unpackUnorm2x16(p.oct_normal) * 2.0 - 1.0);
	const vec2 b_roughness = unpackHalf2x16(p.albedo_b_roughness);
	const vec2 e_b_bl_r = unpackHalf2x16(p.emissive_b_backlight_r);
	r.roughness = b_roughness.y;
	if ((p.geometry_idx_flags & HIT_FLAG_LIGHT_VERTEX) != 0u) {
		// payload_write_light_vertex().
		r.albedo = unpack_rgb9e5(p.albedo_rg);
		r.emissive = unpack_rgb9e5(p.emissive_rg);
		r.backlight = unpack_rgb9e5(p.backlight_gb);
		r.light_offset = vec3(b_roughness.x, e_b_bl_r);
	} else {
		r.albedo = vec3(unpackHalf2x16(p.albedo_rg), b_roughness.x);
		r.emissive = vec3(unpackHalf2x16(p.emissive_rg), e_b_bl_r.x);
		r.backlight = vec3(e_b_bl_r.y, unpackHalf2x16(p.backlight_gb));
		r.light_offset = vec3(0.0);
	}
	r.metalness = unpack_unorm_bits(p.metalness_specular_spawn, 12u);
	r.specular = unpack_unorm_bits(p.metalness_specular_spawn >> 12u, 12u);
	r.spawn_offset = rt_spawn_offset_decode(p.metalness_specular_spawn >> 24u);
#ifdef RT_RAY_CONES
	r.ao = unpack_unorm_bits(p.ao_ao_light_affect, 12u);
	r.ao_light_affect = unpack_unorm_bits(p.ao_ao_light_affect >> 12u, 12u);
#else
	const vec2 ao = unpackUnorm2x16(p.ao_ao_light_affect);
	r.ao = ao.x;
	r.ao_light_affect = ao.y;
#endif
	r.geometry_idx = p.geometry_idx_flags & HIT_GEOMETRY_IDX_MASK;
	r.flags = p.geometry_idx_flags & HIT_FLAGS_MASK;
#endif
#ifdef RT_RAY_CONES
#ifdef PT_PAYLOAD_COMPACT
	r.cone_curvature_spread = 0.0; // The 40-byte layout has no room for it.
#else
	r.cone_curvature_spread = rt_cone_curvature_unpack(p.ao_ao_light_affect >> 24u);
#endif
#endif
	return r;
}

#ifdef RT_TRANSPARENCY_PEELING
// rendering/pathtracing/max_transparency_layers: a front layer ray's hit also returns its alpha, with which the raygen peels
// it (peel_camera_segment()). In the AO word: the AO and the AO light affect in 8 bits each, the alpha in 16 bits
// (PT_PAYLOAD_COMPACT: the alpha in the AO's 10 bits, the AO taken as 1). The word then has no room for the curvature
// spread of RT_RAY_CONES: a peeled layer reflects its cone as a flat surface does.
void payload_write_peel_alpha(inout PathPayload p, float p_ao, float p_ao_light_affect, float p_alpha) {
#ifdef PT_PAYLOAD_COMPACT
	p.geometry_idx_ao = (p.geometry_idx_ao & HIT_GEOMETRY_IDX_MASK) | (pack_unorm_bits(p_alpha, 10u) << 22u);
#else
	p.ao_ao_light_affect = (packUnorm4x8(vec4(p_ao, p_ao_light_affect, 0.0, 0.0)) & 0xFFFFu) | (packUnorm2x16(vec2(0.0, p_alpha)) & 0xFFFF0000u);
#endif
}

/// A front layer hit's alpha; r_layer's AO is read back from the same word.
float hit_unpack_peel_alpha(PathPayload p, inout HitRecord r_layer) {
#ifdef PT_PAYLOAD_COMPACT
	r_layer.ao = 1.0;
	return unpack_unorm_bits(p.geometry_idx_ao >> 22u, 10u);
#else
	const vec4 ao = unpackUnorm4x8(p.ao_ao_light_affect);
	r_layer.ao = ao.x;
	r_layer.ao_light_affect = ao.y;
#ifdef RT_RAY_CONES
	r_layer.cone_curvature_spread = 0.0;
#endif
	return unpackUnorm2x16(p.ao_ao_light_affect).y;
#endif
}
#endif

/// Converts specular parameter [0..1] to dielectric F0.
float specular_to_f0(float specular) {
	return 0.16 * specular * specular;
}

#ifdef RT_RAY_CONES
// ============================================================================
// RAY CONES (rendering/pathtracing/ray_cones)
// ============================================================================
// The footprint of a pixel carried along its path, for the mip level of the textures read at each hit (Akenine-Moller
// et al., "Texture Level of Detail Strategies for Real-Time Ray Tracing", Ray Tracing Gems, chapter 20, section 20.3.4;
// "Improved Shader and Texture Level of Detail Using Ray Cones", JCGT vol. 10 no. 1, 2021). A cone is its width at the
// ray's origin and its spread angle (the whole angle, in radians); at a hit t away its width is width + spread * t
// (Ray Tracing Gems Eq. 35). The raygen keeps it (PathState) and sends it to the closest hit in the payload's hit_t,
// which the raygen writes before every trace anyway and the closest hit overwrites with the hit's distance: two half
// floats, as the chapter's implementation section finds enough ("16-bit precision gives good quality"). 0.0: no cone,
// the hit takes a cone of one pixel's angle from the ray's origin, as without the variant.
//
// Both are signed. A concave reflector gives the cone a negative spread (section 20.3.4.4, Eq. 33; JCGT 2021 Eq. 5 with
// a negative curvature): it narrows to a focus, where its width changes sign, and widens again beyond. The footprint is
// the width's absolute value (Eq. 34: "The absolute value for the distance term is there because [the spread] can be
// negative, e.g., for concave surface points").

// The spread's magnitude is kept a normal half float, so that the packed pair is a normal float whatever the width
// (never 0, a denormal, an infinity or a NaN), and below the angle where a cone stops meaning anything.
#define RT_CONE_SPREAD_MIN 6.2e-5
#define RT_CONE_SPREAD_MAX 4.0
#define RT_CONE_WIDTH_MAX 60000.0

float rt_cone_pack(float p_width, float p_spread) {
	const float spread = clamp(abs(p_spread), RT_CONE_SPREAD_MIN, RT_CONE_SPREAD_MAX);
	return uintBitsToFloat(packHalf2x16(vec2(clamp(p_width, -RT_CONE_WIDTH_MAX, RT_CONE_WIDTH_MAX), p_spread < 0.0 ? -spread : spread)));
}

/// x: the width at the ray's origin, y: the spread angle; y is 0 where no cone was sent.
vec2 rt_cone_unpack(float p_packed) {
	return unpackHalf2x16(floatBitsToUint(p_packed));
}

/// The standard deviation, in radians, of the lobe a bounce sampled, which widens the cone (JCGT 2021, section 4 and
/// appendix A: sigma^2 = alpha^2 / (2 (1 - alpha^2)), alpha the GGX width, the roughness squared here as in
/// prepareBRDFData()). The section takes a diffuse lobe as a roughness of 1, where the expression has no value: the
/// width is bounded by a cosine lobe's, which the appendix's own Eq. 10 (alpha = sqrt(2 / (m + 2)), m the Phong exponent)
/// gives for m = 1: alpha^2 = 2/3, sigma = 1.
float rt_cone_lobe_sigma(bool p_specular, float p_roughness) {
	const float alpha = p_roughness * p_roughness;
	const float alpha2 = p_specular ? min(alpha * alpha, 2.0 / 3.0) : 2.0 / 3.0;
	return sqrt(0.5 * alpha2 / (1.0 - alpha2));
}
// Section 4: in a path tracer, which samples the lobe itself, "the actual spread needs to be reduced below the bounding
// angle of the specular lobe in order to avoid overblurring": sigma / 4 at the primary hit, sigma at the later ones.
#define RT_CONE_PRIMARY_LOBE_SCALE 0.25
#endif // RT_RAY_CONES

/// The raygen's path state (fp32).
struct PathState {
	float source_weight; // Previous receiver's share of a linked emitter at the next specular hit.
	vec3 radiance;
	vec3 throughput;
	uint packed_bounces_flags;
	uint rng_state;
#ifdef RT_RAY_CONES
	// The path's cone at the origin of its next ray, both signed (rt_cone_pack()). cone_lobe_scale: the share of the next
	// bounce's lobe that widens it (RT_CONE_PRIMARY_LOBE_SCALE until the path's first bounce, then 1); 0: no cone (the
	// probes' rays).
	float cone_width;
	float cone_spread;
	float cone_lobe_scale;
#endif
#ifdef NRD_ENABLED
	// A camera path's light split for NRD (shade_and_bounce()): what it gathered up to its primary hit's own emission (not
	// denoised), the direct light the hit's diffuse and specular lobes reflect, the hit distance of the ray its bounce
	// traced, and NRD_PATH_* with the lobe that bounce took. The rest of the path's light is that lobe's indirect light.
	// nrd_sun_light: SIGMA's sun's light at the primary hit that its shadow can take, without that shadow
	// (raytracing_nrd_composite.glsl multiplies it by SIGMA's), and nrd_sun_occluder_t the distance to the occluder of its
	// ray (lights_evaluate_sigma_sun()).
	vec3 nrd_emission;
	vec3 nrd_diffuse_direct;
	vec3 nrd_specular_direct;
	vec3 nrd_sun_light;
	float nrd_sun_occluder_t;
#ifdef NRD_DIRECT_LIGHT
	// rendering/pathtracing/nrd_direct_light_denoising: the light choice's diffuse light at the primary hit (also in
	// nrd_diffuse_direct, which the raygen needs to find the indirect light), and its hit distance.
	vec3 nrd_direct_light;
	float nrd_direct_hit_t;
#endif
	float nrd_hit_t;
	uint nrd_state;
#endif
};

#ifdef NRD_ENABLED
#define NRD_PATH_NONE 0u // Not a camera path: nothing to split.
#define NRD_PATH_PRIMARY 1u // A camera path before its primary hit is shaded.
#define NRD_PATH_SHADED 2u // Its primary hit shaded, no bounce (the path ends there).
#define NRD_PATH_BOUNCE 3u // Its bounce's ray leaves along the lobe, its hit distance still to come.
#define NRD_PATH_DONE 4u // The bounce's hit distance is known.
#define NRD_PATH_STAGE_MASK 0xFu
#define NRD_PATH_SPECULAR 0x10u // The bounce took the specular lobe.
// The hit distance of a ray that leaves the scene: NRD's NRD_FP16_MAX (NRD.hlsli, "distance to occluder").
#define NRD_MISS_HIT_T 65504.0
// The floor of the albedo guides each lobe's light is divided by, and multiplied back by (raytracing_nrd_composite.glsl).
#define NRD_ALBEDO_MIN 0.001
// The specular part of the direct light, which the split needs: a parameter of lights_evaluate_direct_lighting(),
// lights_evaluate_light() and rt_environment_nee() in this variant only, so that the others' code is unchanged.
#define NRD_SPECULAR_PARAM , out vec3 r_specular
// lights_evaluate_direct_lighting() also leaves out p_skip_light (SIGMA's sun at a primary hit, lit apart; NRD_NO_LIGHT:
// none).
#define NRD_DIRECT_LIGHTING_PARAMS , uint p_skip_light, out vec3 r_specular
#define NRD_NO_LIGHT 0xFFFFFFFFu
#ifdef NRD_DIRECT_LIGHT
// rendering/pathtracing/nrd_direct_light_denoising (raygen only, SceneShaderRaytracing's RT_FLAG_NRD_DIRECT_LIGHT): the light
// choice's diffuse light at the primary hits goes to a signal of its own, nrd_direct_image. lights_evaluate_light() and
// lights_evaluate_direct_lighting() then also give the sampled light's shadow ray (r_shadow_ray: direction, and length,
// negative when an occluder blocked it, NRD_MISS_HIT_T for a directional light that reached the point, 0 without a ray),
// from which that signal takes its hit distance.
#define NRD_SHADOW_RAY_PARAM , out vec4 r_shadow_ray
#define NRD_SHADOW_RAY_ARG , r_shadow_ray
#define NRD_SHADOW_RAY_ARG_OF(m_ray) , m_ray
#else
#define NRD_SHADOW_RAY_PARAM
#define NRD_SHADOW_RAY_ARG
#define NRD_SHADOW_RAY_ARG_OF(m_ray)
#endif

void nrd_path_init(inout PathState ps, bool p_camera_path) {
	ps.nrd_emission = vec3(0.0);
	ps.nrd_diffuse_direct = vec3(0.0);
	ps.nrd_specular_direct = vec3(0.0);
	ps.nrd_sun_light = vec3(0.0);
	ps.nrd_sun_occluder_t = NRD_MISS_HIT_T; // No sun light here: nothing for SIGMA to shadow.
#ifdef NRD_DIRECT_LIGHT
	ps.nrd_direct_light = vec3(0.0);
	ps.nrd_direct_hit_t = 0.0;
#endif
	ps.nrd_hit_t = 0.0;
	ps.nrd_state = p_camera_path ? NRD_PATH_PRIMARY : NRD_PATH_NONE;
}

uint nrd_path_stage(PathState ps) {
	return ps.nrd_state & NRD_PATH_STAGE_MASK;
}

// The threshold the primary hit's lobe choice compares its probability with: a 4x4 Bayer matrix, its values shifted each
// frame. NRD's HitDistanceReconstructionMode::AREA_3X3 rebuilds the skipped lobe's hit distance from a 3x3 area, which must
// hold a sample of each lobe: NRDSettings.h asks for a probability clamped to [1/4, 3/4] and "White noise must be
// replaced with Bayer dithering".
float nrd_lobe_threshold(uvec2 p_pixel, uint p_frame) {
	const uint bayer[16] = uint[16](0u, 8u, 2u, 10u, 12u, 4u, 14u, 6u, 3u, 11u, 1u, 9u, 15u, 7u, 13u, 5u);
	const float value = (float(bayer[(p_pixel.y & 3u) * 4u + (p_pixel.x & 3u)]) + 0.5) / 16.0;
	return fract(value + float(p_frame) * 0.61803398875);
}
#else
#define NRD_SPECULAR_PARAM
#define NRD_DIRECT_LIGHTING_PARAMS
#define NRD_SHADOW_RAY_PARAM
#define NRD_SHADOW_RAY_ARG
#define NRD_SHADOW_RAY_ARG_OF(m_ray)
#endif

// Bounce count helpers (bits 0-3: total, bits 4-7: diffuse). A path ends at RT_MAX_BOUNCES (8) and MAX_DIFFUSE_BOUNCES.
uint get_total_bounces(uint packed) {
	return packed & 0xFu;
}
uint get_diffuse_bounces(uint packed) {
	return (packed >> 4u) & 0xFu;
}
uint pack_bounces(uint total, uint diffuse) {
	return total | (diffuse << 4u);
}
uint inc_total_bounce(uint packed) {
	return packed + 1u;
}
uint inc_diffuse_bounce(uint packed) {
	return packed + 0x11u;
} // +1 to both total and diffuse

// Bits 8-23: the share of the Environment's light that next event estimation of the sky took for this ray's direction,
// in 1/65535 (raytracing_environment_inc.glsl). A miss adds the rest, so the two estimators' weights sum to one for every
// direction (multiple importance sampling). 0, the default of every ray no bounce sampled with it, keeps all of it.
const uint ENV_MIS_SHIFT = 8u;
const uint ENV_MIS_MASK = 0xFFFFu << ENV_MIS_SHIFT;
uint set_env_mis_share(uint packed, uint share) {
	return (packed & ~ENV_MIS_MASK) | (min(share, 0xFFFFu) << ENV_MIS_SHIFT);
}
// The weight of the light a miss takes.
float get_env_mis_weight(uint packed) {
	return 1.0 - float((packed & ENV_MIS_MASK) >> ENV_MIS_SHIFT) / 65535.0;
}

// Sample 0 flag (bit 24) - only write DLSS RR outputs on first sample
const uint SAMPLE_ZERO_FLAG = (1u << 24);
uint set_sample_zero(uint packed) {
	return packed | SAMPLE_ZERO_FLAG;
}
bool is_sample_zero(uint packed) {
	return (packed & SAMPLE_ZERO_FLAG) != 0u;
}

// Shadow ray flag (bit 25) - indicates this ray is a shadow/occlusion test
const uint SHADOW_RAY_FLAG = (1u << 25);
uint set_shadow_ray(uint packed) {
	return packed | SHADOW_RAY_FLAG;
}
bool is_shadow_ray(uint packed) {
	return (packed & SHADOW_RAY_FLAG) != 0u;
}

// Front layer ray flag (bit 27): the closest hit returns the transparent surface's reflection direction, unshaded.
const uint FRONT_LAYER_RAY_FLAG = (1u << 27);
uint set_front_layer_ray(uint packed) {
	return packed | FRONT_LAYER_RAY_FLAG;
}
bool is_front_layer_ray(uint packed) {
	return (packed & FRONT_LAYER_RAY_FLAG) != 0u;
}

// Specular lobe flag (bit 28): the ray left its last surface along the specular lobe, not the diffuse one. A miss then
// takes the Environment's reflected light, else its ambient light, as raster splits them (scene_raytracing_raygen.glsl).
const uint SPECULAR_LOBE_FLAG = (1u << 28);
uint set_specular_lobe(uint packed, bool specular) {
	return specular ? (packed | SPECULAR_LOBE_FLAG) : (packed & ~SPECULAR_LOBE_FLAG);
}
bool is_specular_lobe(uint packed) {
	return (packed & SPECULAR_LOBE_FLAG) != 0u;
}

// Unextended flag (bit 29): the raygen traces no ray after this one's hit (the front layer's reflection path ends there),
// so the hit's next event estimation of the sky, which shares the light with the BRDF ray it would trace, is skipped.
const uint UNEXTENDED_FLAG = (1u << 29);
uint set_unextended(uint packed) {
	return packed | UNEXTENDED_FLAG;
}
bool is_unextended(uint packed) {
	return (packed & UNEXTENDED_FLAG) != 0u;
}

// Non-singular path flag (bit 30): the path has bounced off a diffuse lobe or a specular one rougher than mirror-like, as
// NVIDIA's NON_SINGULAR_PATH_FLAG (49a825dc52, raytracing_inc.glsl:153-158). rendering/pathtracing/decals Singular Only
// leaves the decals out of the hits that come after; the material code reads it as RAY_IS_SINGULAR.
const uint NON_SINGULAR_PATH_FLAG = (1u << 30);
#define SINGULAR_ROUGHNESS_MAX 0.05
bool is_singular_path(uint packed) {
	return (packed & NON_SINGULAR_PATH_FLAG) == 0u;
}

const uint PATH_TERMINATED_FLAG = (1u << 26);
uint set_path_terminated(uint packed) {
	return packed | PATH_TERMINATED_FLAG;
}
uint clear_path_terminated(uint packed) {
	return packed & ~PATH_TERMINATED_FLAG;
}
bool is_path_terminated(uint packed) {
	return (packed & PATH_TERMINATED_FLAG) != 0u;
}

#ifdef RT_TRANSPARENT_SHADOWS
// rendering/pathtracing/transparent_shadows: the light a transparent surface (alpha a, color c) lets through to the shadow
// rays, (1 - a) * mix(1, c, a): the mean of NVIDIA's estimator (49a825dc52, scene_raytracing_raygen.glsl any-hit: blocked
// with probability a, else tinted by mix(1, c, a)), without its noise. Opaque at a = 1, clear at a = 0. False once nothing
// passes any more: the surface then blocks the ray.
bool shadow_transmittance_filter(inout vec3 r_transmittance, vec3 p_color, float p_alpha) {
	const float a = clamp(p_alpha, 0.0, 1.0);
	r_transmittance *= (1.0 - a) * mix(vec3(1.0), clamp(p_color, vec3(0.0), vec3(1.0)), a);
	return any(greaterThanEqual(r_transmittance, vec3(1.0 / 4096.0)));
}

// A shadow ray's transmittance, in payload fields only the hits of path rays write.
void shadow_transmittance_store(inout PathPayload p, vec3 p_transmittance) {
	p.oct_geometry_normal = packHalf2x16(p_transmittance.rg);
	p.oct_normal = packHalf2x16(vec2(p_transmittance.b, 0.0));
}

vec3 shadow_transmittance_load(PathPayload p) {
	return vec3(unpackHalf2x16(p.oct_geometry_normal), unpackHalf2x16(p.oct_normal).x);
}
#endif

// Bounce limits
#define MAX_DIFFUSE_BOUNCES 2u
#define MAX_DENOISER_SPECULAR_HIT_THRESHOLD 0.25
// dlss_rr_specular_hit_dist where the background is what the pixel shows or reflects: "use FP16_MAX (65504.0)" (DLSS-RR Integration
// Guide, 3.4.9). -1 is for no distance known (a rough surface).
#define DLSS_RR_BACKGROUND_HIT_DISTANCE 65504.0

// ============================================================================
// CONSTANTS
// ============================================================================
#include "raytracing_geometry_consts_inc.glsl"

// ============================================================================
// RANDOM NUMBER GENERATION - PCG (Permuted Congruential Generator)
// ============================================================================

/// PCG's output permutation of a 32-bit state (O'Neill 2014, pcg-c's pcg_output_rxs_m_xs_32_32).
uint pcg_output_rxs_m_xs(uint state) {
	uint word = ((state >> ((state >> 28u) + 4u)) ^ state) * 277803737u;
	return (word >> 22u) ^ word;
}

/// pcg4d (Jarzynski and Olano 2020, "Hash Functions for GPU Rendering", JCGT 9(3), section 5): four inputs hashed
/// together. Their section 4.1 shows that hashing a linear combination of the inputs instead (pixel + 65536 * y +
/// 1000000 * frame...) destroys the hash's quality, with repeating patterns.
uvec4 pcg4d(uvec4 v) {
	v = v * 1664525u + 1013904223u;
	v.x += v.y * v.w;
	v.y += v.z * v.x;
	v.z += v.x * v.y;
	v.w += v.y * v.z;
	v ^= v >> 16u;
	v.x += v.y * v.w;
	v.y += v.z * v.x;
	v.z += v.x * v.y;
	v.w += v.y * v.z;
	return v;
}

/// The random sequence of one path sample: its first state, from the pixel, the frame and the sample.
uint init_rng(uvec2 pixel, uint frame, uint sample_idx) {
	return pcg4d(uvec4(pixel, frame, sample_idx)).x;
}

/// Random float in [0, 1): PCG with a 32-bit state (pcg-c's pcg_oneseq_32_rxs_m_xs_32_random_r): the state advances by
/// its linear congruential step, and the number is the output permutation of the state before the step. The top 24 bits
/// make the float, exactly, never 1.0.
float rand(inout uint state) {
	uint old_state = state;
	state = state * 747796405u + 2891336453u;
	return float(pcg_output_rxs_m_xs(old_state) >> 8u) * (1.0 / 16777216.0);
}

/// Random vec2 in [0, 1)
vec2 rand2(inout uint state) {
	return vec2(rand(state), rand(state));
}

// ============================================================================
// RAY ORIGINS (self-intersection avoidance)
// ============================================================================
// A ray leaving a hit starts off its surface by the error bound of the hit's position, which the closest hit computes
// (hit_spawn_offset(), NVIDIA's method: "Solving Self-Intersection Artifacts in DirectX Raytracing", 2023) and returns in
// the payload. Ray Tracing Gems, chapter 6 (Wachter and Binder), which this replaced, offset by 256 ulps of each world
// coordinate whatever the error: 25 cm along an axis 8-16 km from the origin, where occluders that close to a surface
// cast no shadow (PT-RAY-ORIGIN-OFFSET-FIXES.md).

/// Where a ray leaving the hit r toward p_dir starts, from p_hit_pos (rt_hit_point() of the ray that met r): the front
/// spawn point (along r.geometry_normal) for a direction on the normal's side, the back one for a direction through the
/// surface (NVIDIA's front and back spawn points).
vec3 rt_spawn_point(vec3 p_hit_pos, HitRecord r, vec3 p_dir) {
	const float offset = dot(p_dir, r.geometry_normal) < 0.0 ? -r.spawn_offset : r.spawn_offset;
	precise vec3 p = fma(vec3(offset), r.geometry_normal, p_hit_pos);
	return p;
}
