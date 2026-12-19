#[compute]

#version 450

#VERSION_DEFINES

#extension GL_EXT_samplerless_texture_functions : require

#include "motion_vector_inc.glsl"

layout(local_size_x = 8, local_size_y = 8, local_size_z = 1) in;

layout(rg16f, set = 0, binding = 0) uniform restrict image2D velocity_buffer;
layout(set = 1, binding = 0) uniform texture2D depth_buffer;

layout(push_constant, std430) uniform Params {
	mat4 reprojection;
	mat3 background_reprojection;
	vec2 resolution;
	vec2 pad;
}
params;

void main() {
	const ivec2 screen_pos = ivec2(gl_GlobalInvocationID.xy);
	if (any(greaterThanEqual(screen_pos, ivec2(params.resolution)))) {
		return;
	}
	vec2 velocity = imageLoad(velocity_buffer, screen_pos).rg;

	// A valid previous position can be more than one screen away on both axes.
	bool is_invalid_motion_vector = all(equal(velocity, vec2(-1.0)));
	if (is_invalid_motion_vector) {
		float depth_value = texelFetch(depth_buffer, screen_pos, 0).r;
		vec2 uv = (vec2(screen_pos) + float(0.5)) / params.resolution;
		velocity = depth_value > 0.0f ? derive_motion_vector(uv, depth_value, params.reprojection) : derive_background_motion_vector(uv, params.background_reprojection);

		imageStore(velocity_buffer, screen_pos, vec4(velocity, 0.0f, 0.0f));
	}
}
