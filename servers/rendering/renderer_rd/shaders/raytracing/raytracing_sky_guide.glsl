#[compute]

#version 450

#extension GL_EXT_samplerless_texture_functions : require

#VERSION_DEFINES

layout(local_size_x = 8, local_size_y = 8, local_size_z = 1) in;

// DLSS Ray Reconstruction's guides taken from the color before the transparent pass. The color itself: what that pass is
// about to draw over (sl::kBufferTypeColorBeforeTransparency). And the diffuse albedo where its depth guide is the far
// plane (the camera ray missed and no transparent surface in front dominates the guides): the background as drawn (sky
// shader, its clouds and stars, the fog over it), so the denoiser passes it through. The miss shader only has the radiance
// octmap, blurred and without what a sky shader leaves out of its cubemap pass: Ray Reconstruction took the stars for
// lighting noise and smeared them as the camera turned.

layout(set = 0, binding = 0) uniform texture2D color_texture;
#ifdef MODE_FRONT_LAYER
layout(set = 0, binding = 1) uniform texture2D front_layer_texture;
#else
layout(r32f, set = 0, binding = 1) uniform restrict readonly image2D depth_image;
layout(rgba16f, set = 0, binding = 2) uniform restrict writeonly image2D diffuse_albedo_image;
#endif
layout(rgba16f, set = 0, binding = 3) uniform restrict writeonly image2D color_before_transparency_image;

layout(push_constant, std430) uniform Params {
	ivec2 size;
	ivec2 offset;
}
params;

void main() {
	const ivec2 local_pixel = ivec2(gl_GlobalInvocationID.xy);
	if (any(greaterThanEqual(local_pixel, params.size))) {
		return;
	}
	const ivec2 pixel = local_pixel + params.offset;
#ifdef MODE_FRONT_LAYER
	// A positive view depth marks an actual front-layer hit. Else keep the pre-transparency snapshot.
	if (texelFetch(front_layer_texture, pixel, 0).a <= 0.0) {
		return;
	}
#endif
	const vec4 color = texelFetch(color_texture, pixel, 0);
	imageStore(color_before_transparency_image, pixel, color);
#ifndef MODE_FRONT_LAYER
	if (imageLoad(depth_image, pixel).r == 0.0) {
		// The same floor as DLSSRR_encodeDiffuseAlbedo().
		imageStore(diffuse_albedo_image, pixel, vec4(max(color.rgb, vec3(0.001)), 1.0));
	}
#endif
}
