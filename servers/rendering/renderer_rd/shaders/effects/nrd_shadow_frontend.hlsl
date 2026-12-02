// NRD SIGMA's front end for the ray traced shadows of rasterized views (effects/nrd_denoiser.cpp, denoise_shadows()): one
// light's distance to the occluder (raster_rt_shadows.glsl: 0 where the surface faces away from the light, NRD_FP16_MAX
// where its ray reached the light) and the tangent of the light's angular radius seen from the pixel, into SIGMA's
// IN_PENUMBRA through NRD's own front-end function (NRD.hlsli, SIGMA_FrontEnd_PackPenumbra; "Distance to occluder (SIGMA)"
// in NRD's README). With write_guides, the guides SIGMA shares between the lights too: the world space normal and linear
// roughness into IN_NORMAL_ROUGHNESS (NRD_FrontEnd_PackNormalAndRoughness).
//
// Compiled to SPIR-V by misc/scripts/install_nrd.py with NRD's DXC and NRD.hlsli, as nrd_frontend.hlsl.

#include "NRD.hlsli"

struct Constants {
	uint2 size;
	uint layer; // The light's layer of in_penumbra.
	uint write_guides;
};
[[vk::push_constant]] Constants constants;

[[vk::binding(0, 0)]] Texture2DArray<float4> in_penumbra; // x: the distance to the occluder, y: tan() of the angular radius.
[[vk::binding(1, 0)]] Texture2D<float4> in_normal_roughness; // World space normal, linear roughness.
[[vk::binding(2, 0)]] [[vk::image_format("r16f")]] RWTexture2D<float> out_penumbra; // IN_PENUMBRA
[[vk::binding(3, 0)]] [[vk::image_format("rgb10a2")]] RWTexture2D<float4> out_normal_roughness; // IN_NORMAL_ROUGHNESS

[numthreads(8, 8, 1)]
void main(uint2 pixel : SV_DispatchThreadID) {
	if (any(pixel >= constants.size)) {
		return;
	}
	const float4 penumbra = in_penumbra[uint3(pixel, constants.layer)];
	out_penumbra[pixel] = SIGMA_FrontEnd_PackPenumbra(penumbra.x, penumbra.y);
	if (constants.write_guides != 0) {
		const float4 normal_roughness = in_normal_roughness[pixel];
		out_normal_roughness[pixel] = NRD_FrontEnd_PackNormalAndRoughness(normalize(normal_roughness.xyz), normal_roughness.w, 0.0);
	}
}
