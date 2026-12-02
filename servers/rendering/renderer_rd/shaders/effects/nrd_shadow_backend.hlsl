// NRD SIGMA's back end for the ray traced shadows of rasterized views (effects/nrd_denoiser.cpp, denoise_shadows()): one
// light's denoised shadow out of SIGMA's encoding, through NRD's own back-end function (NRD.hlsli,
// SIGMA_BackEnd_UnpackShadow), into its layer of the shadow mask the opaque pass reads (scene_forward_clustered.glsl,
// rt_shadow_mask: 1 lit, 0 shadowed).
//
// Compiled to SPIR-V by misc/scripts/install_nrd.py with NRD's DXC and NRD.hlsli, as nrd_frontend.hlsl.

#include "NRD.hlsli"

struct Constants {
	uint2 size;
	uint layer; // The light's layer of the mask.
	uint pad;
};
[[vk::push_constant]] Constants constants;

[[vk::binding(0, 0)]] Texture2D<float4> in_shadow; // OUT_SHADOW_TRANSLUCENCY
[[vk::binding(1, 0)]] [[vk::image_format("r8")]] RWTexture2DArray<float> mask;

[numthreads(8, 8, 1)]
void main(uint2 pixel : SV_DispatchThreadID) {
	if (any(pixel >= constants.size)) {
		return;
	}
	mask[uint3(pixel, constants.layer)] = SIGMA_BackEnd_UnpackShadow(in_shadow[pixel]).x;
}
