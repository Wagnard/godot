#[compute]

#version 450

#VERSION_DEFINES

#extension GL_EXT_samplerless_texture_functions : require

// MotionVectorsStore::reject_history(): what tells DLSS Ray Reconstruction that a pixel's history does not show the same thing. An
// animated sprite that changes its picture in place moves nothing: its motion vector is zero, and Ray Reconstruction kept blending the
// previous picture into the new one. The marks are in the alpha of its specular albedo guide, which Ray Reconstruction does not read:
// 1 on a surface, 0 on the background, 2 where the picture just changed.

layout(local_size_x = 8, local_size_y = 8, local_size_z = 1) in;

layout(set = 0, binding = 0) uniform texture2D marks;
layout(set = 0, binding = 1) uniform texture2D velocity;
layout(rg16f, set = 0, binding = 2) uniform restrict writeonly image2D output_velocity;

layout(push_constant, std430) uniform Params {
	ivec2 size;
	ivec2 pad;
}
params;

// In screens: from any pixel, the previous position is outside the view.
const vec2 OFF_SCREEN = vec2(4.0);

void main() {
	const ivec2 pos = ivec2(gl_GlobalInvocationID.xy);
	if (any(greaterThanEqual(pos, params.size))) {
		return;
	}
	const bool changed = texelFetch(marks, pos, 0).a > 1.5;
	imageStore(output_velocity, pos, vec4(changed ? OFF_SCREEN : texelFetch(velocity, pos, 0).rg, 0.0, 0.0));
}
