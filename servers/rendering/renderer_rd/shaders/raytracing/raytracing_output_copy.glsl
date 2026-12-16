#[compute]

#version 450

#extension GL_EXT_samplerless_texture_functions : require

#VERSION_DEFINES

layout(local_size_x = 8, local_size_y = 8, local_size_z = 1) in;

// The path traced color into the scene's color buffer, as the raster's opaque pass leaves it
// (RenderForwardClustered::_render_scene()). Where the camera rays missed (depth at the far plane) is the background:
// with BG_CANVAS and BG_KEEP the pixels already in the color buffer stay (the raster loads them), else the miss color
// with the alpha of the raster's clear color, 0, which a transparent viewport shows through. Where they hit, the source
// alpha is 1 minus the reactive alpha of the transparent layers the camera ray peeled (rendering/pathtracing/
// max_transparency_layers; 1 without), and alpha_multiplier is the raster's scene data pass_alpha_multiplier: 1 keeps
// the hit opaque (alpha 1); 0, when the color's alpha is the reactive mask of FSR2 and FSR 3.1, writes the reactive
// alpha: opaque surfaces 0 (they keep their history), as the raster's opaque pass, and the peeled layers what raster's
// transparent pass would have blended over it.
// MODE_VOLUMETRIC_FOG: with the volumetric fog over it, as raster's scene shader applies it to each opaque fragment
// (volumetric_fog_process()). The environment's depth fog is already in the traced color. The background is left alone:
// the sky shader applies the volumetric fog itself.

layout(set = 0, binding = 0) uniform texture2D source_texture;
layout(r32f, set = 0, binding = 1) uniform restrict readonly image2D depth_image;
layout(rgba16f, set = 0, binding = 2) uniform restrict writeonly image2D dest_image;
#ifdef MODE_VOLUMETRIC_FOG
layout(set = 0, binding = 3) uniform texture3D volumetric_fog_texture;
layout(set = 0, binding = 4) uniform sampler linear_sampler;
#endif

layout(push_constant, std430) uniform Params {
	mat4 inv_projection; // Of the fog, as the fog_* parameters.
	ivec2 size;
	uint keep_background;
	float alpha_multiplier;
	float fog_inv_length;
	float fog_detail_spread;
	uint fog_legacy_blending;
	uint fog_debug_view; // MODE_VOLUMETRIC_FOG_DEBUG.
}
params;

#ifdef MODE_VOLUMETRIC_FOG
// MODE_VOLUMETRIC_FOG_DEBUG: Environment.RT_DEBUG_VOLUMETRIC_FOG (25) and RT_DEBUG_VOLUMETRIC_FOG_TRANSMITTANCE (26), the fog
// this pass applies, or its transmittance, instead of the color; 1: either of them without volumetric fog (magenta).
#define DEBUG_FOG_TRANSMITTANCE 26u
#define DEBUG_NO_FOG 1u

vec3 apply_volumetric_fog(vec3 p_color, ivec2 p_pixel, float p_depth) {
#ifdef MODE_VOLUMETRIC_FOG_DEBUG
	if (params.fog_debug_view == DEBUG_NO_FOG) {
		return vec3(1.0, 0.0, 1.0);
	}
#endif

	vec2 uv = (vec2(p_pixel) + 0.5) / vec2(params.size);
	vec4 view = params.inv_projection * vec4(uv * 2.0 - 1.0, p_depth, 1.0);
	vec3 fog_pos = vec3(uv, -view.z / view.w * params.fog_inv_length);
	if (fog_pos.z < 0.0) {
		// Nearer than the froxels: no fog.
#ifdef MODE_VOLUMETRIC_FOG_DEBUG
		return vec3(params.fog_debug_view == DEBUG_FOG_TRANSMITTANCE ? 1.0 : 0.0);
#else
		return p_color;
#endif
	} else if (fog_pos.z < 1.0) {
		fog_pos.z = pow(fog_pos.z, params.fog_detail_spread);
	}

	vec4 fog = textureLod(sampler3D(volumetric_fog_texture, linear_sampler), fog_pos, 0.0);
	if (params.fog_legacy_blending != 0u) {
		fog.rgb *= 1.0 - fog.a;
	}
#ifdef MODE_VOLUMETRIC_FOG_DEBUG
	return params.fog_debug_view == DEBUG_FOG_TRANSMITTANCE ? vec3(fog.a) : fog.rgb;
#else
	return p_color * fog.a + fog.rgb;
#endif
}
#endif // MODE_VOLUMETRIC_FOG

void main() {
	ivec2 pixel = ivec2(gl_GlobalInvocationID.xy);
	if (any(greaterThanEqual(pixel, params.size))) {
		return;
	}

	vec4 color = texelFetch(source_texture, pixel, 0);
	float depth = imageLoad(depth_image, pixel).r;
	if (depth == 0.0) {
		if (params.keep_background != 0u) {
			return;
		}
		color.a = 0.0;
	} else {
#ifdef MODE_VOLUMETRIC_FOG
		color.rgb = apply_volumetric_fog(color.rgb, pixel, depth);
#endif
		color.a = mix(1.0 - color.a, 1.0, params.alpha_multiplier);
	}

	// As the copy this replaces (CopyEffects::copy_to_rect() with p_sanitize_inf_nan).
	color = mix(color, vec4(100.0, 100.0, 100.0, 1.0), isinf(color));
	color = mix(color, vec4(100.0, 100.0, 100.0, 1.0), isnan(color));

	imageStore(dest_image, pixel, color);
}
