// Share one lobe between the traced emitter and its local light. Keep the source shape
// through the denoiser's smooth-reflection range, then fade to the analytic highlight
// as a BRDF sample becomes unlikely to hit a small emitter.
float reflected_source_weight(float roughness) {
	return 1.0 - smoothstep(0.25, 0.5, roughness);
}
