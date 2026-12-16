vec2 derive_motion_vector(vec2 uv, float depth, mat4 reprojection_matrix) {
	vec4 previous_pos_ndc = reprojection_matrix * vec4(uv * 2.0f - 1.0f, depth * 2.0f - 1.0f, 1.0f);
	return 0.5f + (previous_pos_ndc.xy / previous_pos_ndc.w) * 0.5f - uv;
}

// Where nothing was drawn (depth 0): the background, which only the camera's rotation moves
// (RendererRD::camera_background_reprojection()).
vec2 derive_background_motion_vector(vec2 uv, mat3 background_reprojection) {
	vec2 ndc = uv * 2.0f - 1.0f;
	vec3 previous_pos = background_reprojection * vec3(ndc, 1.0f);
	return (previous_pos.xy / previous_pos.z - ndc) * 0.5f;
}

// FSR 2 gets a complete buffer (MotionVectorsStore::decode()): it finds nothing left to derive.
#define FFX_FSR2_OPTION_GODOT_DERIVE_INVALID_MOTION_VECTORS_FUNCTION(i, j, k) derive_motion_vector(i, j, k)
