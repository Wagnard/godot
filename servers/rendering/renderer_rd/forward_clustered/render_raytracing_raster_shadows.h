/**************************************************************************/
/*  render_raytracing_raster_shadows.h                                    */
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

#include "core/templates/local_vector.h"
#include "servers/rendering/renderer_rd/effects/nrd_denoiser.h"
#include "servers/rendering/renderer_rd/pipeline_deferred_rd.h"
#include "servers/rendering/renderer_rd/shaders/forward_clustered/raster_rt_shadows.glsl.gen.h"

class RenderDataRD;

namespace RendererSceneRenderImplementation {

class RenderRaytracing;
struct RTViewportState;

// The ray traced shadows of a rasterized view's directional lights (raster_rt_shadows.glsl): a screen-space mask, one
// layer per light, traced after the depth pre-pass through the TLAS built for the view, read by the opaque pass in place
// of the shadow cascades. A shader of its own, made at its first use.
class RTRasterShadows {
public:
	// RendererSceneRender::MAX_RASTER_RT_SHADOW_LIGHTS, and MAX_LIGHTS in raster_rt_shadows.glsl.
	static constexpr uint32_t MAX_LIGHTS = 16;

	void initialize();
	// Compiles the variant of the other devices too (opacity micromaps or not), for the shader baker.
	void enable_for_baking();
	bool is_supported() const { return shader_version.is_valid(); }

	// Traces the mask of p_render_data->raster_rt_shadow_lights after its TLAS build and returns it. Where it cannot run (no
	// p_state: the TLAS could not be built), the mask is filled with light and r_lit set: these lights have no shadow map
	// this frame (RendererSceneCull::_render_scene() leaves them undrawn). With p_denoiser (NRD installed with the ray traced shadows'
	// programs) and the view's motion vectors, the shadows are soft: one ray per pixel towards a point of each light's disk,
	// denoised by SIGMA (NRDDenoiser::denoise_shadows()); otherwise hard, towards the light's center. Where SIGMA fails, the
	// mask is traced again hard (the traced lights have no shadow map to fall back on), and hard from then on.
	// p_normal_roughness: the depth pre-pass' normal and roughness, the surface normal the rays leave along.
	RID render(RenderRaytracing *p_raytracing, RTViewportState *p_state, const RenderDataRD *p_render_data, RID p_normal_roughness, RendererRD::NRDDenoiser *p_denoiser, bool &r_lit);

	~RTRasterShadows();

private:
	struct ParamsUBO {
		float inv_projection[16];
		float view_to_world[16];
		float projection_unjittered[16];
		float reprojection[16];
		// Directional: xyz towards the light, w tan() of its angular radius. Omni and spot: w the light's radius
		// (OmniLight3D/SpotLight3D.light_size, as the path tracer's sphere).
		float light_directions[MAX_LIGHTS][4];
		float light_positions[MAX_LIGHTS][4]; // Omni and spot: xyz world position, w range. Directional: w 0.
		float light_spots[MAX_LIGHTS][4]; // Spot: xyz the direction it shines, w cos() of its angle. Others: w -2.
		// Each light's shadow rays' instance inclusion mask (its Light3D.shadow_caster_mask through the TLAS's shadow
		// groups, RTShadowGroups::shadow_ray_masks()), four per row.
		uint32_t light_ray_masks[MAX_LIGHTS / 4][4];
		int32_t screen_size[2];
		uint32_t light_count;
		uint32_t frame;
		uint32_t denoise;
		uint32_t pad[3];
	};
	static_assert(sizeof(ParamsUBO) == 1120);

	RasterRtShadowsShaderRD shader;
	RID shader_version;
	// The variant of the device, and its shader group: with RT_OPACITY_MICROMAPS where the TLAS can hold opacity micromaps.
	int variant = 0;
	PipelineDeferredRD pipeline;

	RID bindless_uniform_set;
	uint64_t bindless_version = UINT64_MAX;

	LocalVector<RID> buffer_dependencies;
	// SIGMA failed once (NRDDenoiser::denoise_shadows()): the shadows are hard from then on.
	bool denoise_failed = false;

	RID _get_shader_rd();
	RID _update_bindless_uniform_set(RenderRaytracing *p_raytracing);
};

} // namespace RendererSceneRenderImplementation
