/**************************************************************************/
/*  nrd_denoiser.h                                                        */
/**************************************************************************/
/*                         This file is part of:                          */
/*                             GODOT ENGINE                               */
/*                        https://godotengine.org                         */
/**************************************************************************/
/* Copyright (c) 2014-present Godot Engine contributors (see AUTHORS.md). */
/* Copyright (c) 2007-2014 Juan Linietsky, Ariel Manzur.                  */
/*                                                                        */
/* Permission is hereby granted, free of charge, to any person obtaining  */
/* a copy of this software and associated documentation files (the        */
/* "Software"), to deal in the Software without restriction, including    */
/* without limitation the rights to use, copy, modify, merge, publish,    */
/* distribute, sublicense, and/or sell copies of the Software, and to     */
/* permit persons to whom the Software is furnished to do so, subject to  */
/* the following conditions:                                              */
/*                                                                        */
/* The above copyright notice and this permission notice shall be         */
/* included in all copies or substantial portions of the Software.        */
/*                                                                        */
/* THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND,        */
/* EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF     */
/* MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. */
/* IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY   */
/* CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT,   */
/* TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE      */
/* SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.                 */
/**************************************************************************/

#pragma once

#include "core/math/projection.h"
#include "core/math/transform_3d.h"
#include "core/math/vector2.h"
#include "core/math/vector2i.h"
#include "core/string/ustring.h"
#include "core/templates/local_vector.h"
#include "core/templates/rid.h"
#include "core/templates/vector.h"

class RenderSceneBuffersRD;

#define RB_NRD_CONTEXT SNAME("nrd_context")

namespace RendererRD {

// The path tracer's denoiser on GPUs without DLSS Ray Reconstruction (PT_DENOISER_NRD_REBLUR): ReBLUR from NVIDIA's
// Real-time Denoisers (NRD), a library that only describes its compute passes. They run here, through RenderingDevice,
// from the SPIR-V NRD embeds: NRD's "native implementation" integration (NRD README, "How to integrate"), as NVIDIA's RTX
// Remix runtime does, on Vulkan and on D3D12 (SPIR-V to DXIL through Mesa, as every other shader).
//
// NRD is under the NVIDIA RTX SDKs license: it is not in the repository. misc/scripts/install_nrd.py builds the unmodified
// library and this effect's front and back end shaders (nrd_frontend.hlsl, nrd_backend.hlsl) next to the other build
// dependencies; without it the engine builds with NRD_DENOISER_ENABLED undefined and NRDDenoiser::is_available() false.
class NRDDenoiser {
public:
	struct Parameters {
		// In the raygen's layout (scene_raytracing_raygen.glsl, NRD_ENABLED): per lobe, the light over the lobe's albedo and
		// the hit distance of the bounce that took it. Denoised in place.
		RID diffuse;
		RID specular;
		RID normal_roughness; // World space normal, linear roughness.
		RID view_z; // R32F view depth, past the denoising range where the camera ray missed.
		RID motion_vectors; // RG16F, previous minus current UV, the raygen's velocity.
		Size2i size;

		// Unjittered; the jitter in pixels.
		Projection projection;
		Projection prev_projection;
		Transform3D cam_transform;
		Transform3D prev_cam_transform;
		Vector2 jitter;
		Vector2 prev_jitter;
		// A camera cut (RenderingServer.viewport_reset_temporal_history()): the accumulation restarts.
		bool reset = false;

		// SIGMA's sun shadow (is_sigma_available()): the raygen's nrd_sun_image, the sun's light without its shadow in rgb and
		// the distance to the occluder in alpha, which receives SIGMA's denoised shadow; the direction to the sun (world
		// space) and the tangent of its angular radius. Invalid: no sun this frame, SIGMA does not run.
		RID sun;
		Vector3 sun_direction;
		float sun_tan_angular_radius = 0.0f;

		// The direct light signal (rendering/pathtracing/nrd_direct_light_denoising, is_direct_light_available()): the light
		// choice's diffuse light at the primary hits over the diffuse albedo, and its distance to the occluder or the light;
		// denoised in place by a second ReBLUR (REBLUR_DIFFUSE). Invalid: the raygen kept that light in `diffuse`.
		RID direct;
	};

	// The ray traced shadows of a rasterized view (RTRasterShadows): one SIGMA per light (NRD's README: "SIGMA ... can be
	// used to denoise ... shadows" per light), sharing the view's guides. Its own instance and history, apart from the path
	// tracer's denoisers.
	static constexpr uint32_t MAX_SHADOW_LIGHTS = 16;
	struct ShadowParameters {
		RID penumbra; // RG16F 2D array, a layer per light: the distance to the occluder, tan() of the light's angular radius.
		RID normal_roughness; // RGBA16F: world space normal, linear roughness.
		RID view_z; // R32F view depth, past the denoising range where nothing was drawn.
		RID motion_vectors; // RG16F, previous minus current UV (the raster velocity buffer).
		RID mask; // R8 2D array, a layer per light: receives the denoised shadows (1 lit).
		Size2i size;

		// As Parameters.
		Projection projection;
		Projection prev_projection;
		Transform3D cam_transform;
		Transform3D prev_cam_transform;
		Vector2 jitter;
		Vector2 prev_jitter;
		bool reset = false;
		// Counts the view's frames, those without traced shadows included: a light's history is only good for the next one.
		uint64_t view_frame = 0;

		uint32_t light_count = 0; // At most MAX_SHADOW_LIGHTS.
		// Per light, in layer order: what identifies it from frame to frame (its light instance), whether it is
		// directional, and then the direction towards it (world space; SIGMA's lightDirection is "needed only for
		// directional light sources").
		uint64_t light_ids[MAX_SHADOW_LIGHTS] = {};
		bool directional[MAX_SHADOW_LIGHTS] = {};
		Vector3 directions[MAX_SHADOW_LIGHTS];
	};

	static bool is_available();
	// Whether the ray traced shadows of rasterized views can be denoised: NRD installed with their front and back end
	// (install_nrd.py revision 3).
	static bool is_shadow_available();
	// Whether SIGMA can denoise the sun's shadow: NRD installed with its front and back end (install_nrd.py).
	static bool is_sigma_available();
	// Whether the direct light signal can be denoised: NRD installed with its front and back end (install_nrd.py revision 2).
	static bool is_direct_light_available();

	// The binaries of NRD's programs are kept under the shader cache (CACHE_FOLDER), keyed by their SPIR-V: on D3D12 each one
	// would otherwise be translated to DXIL again at every launch. The shader baker (ShaderBakerExportPlugin) writes the same
	// files for an exported project. They are NRD's object code, inside the application: allowed by its license.
	static constexpr const char *CACHE_FOLDER = "NRDDenoiser";
	struct BakeProgram {
		String name;
		String cache_key;
		Vector<uint8_t> spirv; // A compute shader.
	};
	// Every program a denoise() may build, none without NRD.
	static void get_bake_programs(LocalVector<BakeProgram> &r_programs);
	static String get_cache_file_name(const String &p_key, const String &p_api);
	static Vector<uint8_t> make_cache_file(const Vector<uint8_t> &p_binary);

	// Denoises p_params.diffuse and specular, and the sun's shadow into p_params.sun, keeping its history in p_render_buffers.
	// Returns whether the sun's shadow was denoised (its texture's alpha is then the shadow, else still the distance).
	bool denoise(RenderSceneBuffersRD *p_render_buffers, const Parameters &p_params);
	// Denoises p_params.penumbra's layers into p_params.mask's, keeping their history in p_render_buffers. False when it
	// could not (the mask is then left as it was).
	bool denoise_shadows(RenderSceneBuffersRD *p_render_buffers, const ShadowParameters &p_params);

	explicit NRDDenoiser(bool p_prepare_shadows = false);
	~NRDDenoiser();

private:
	// Only nrd_denoiser.cpp sees NRD's headers (NRD_DENOISER_ENABLED): the class looks the same to every includer.
	struct State;
	State *state = nullptr;
};

} // namespace RendererRD
