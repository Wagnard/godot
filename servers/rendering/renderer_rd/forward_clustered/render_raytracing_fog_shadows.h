/**************************************************************************/
/*  render_raytracing_fog_shadows.h                                       */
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
#include "servers/rendering/renderer_rd/environment/fog.h"
#include "servers/rendering/renderer_rd/pipeline_deferred_rd.h"

class RenderDataRD;

namespace RendererSceneRenderImplementation {

class RenderRaytracing;
struct RTViewportState;

// rendering/pathtracing/volumetric_fog_shadows: the volumetric fog's density pass of a path traced view, its shadow map
// lookups replaced by ray queries through the path tracer's TLAS (volumetric_fog_ray_query_inc.glsl). A shader of its
// own, made at its first use, so that the raster fog's variants stay as they are.
class RTFogShadows {
public:
	static constexpr uint32_t MAX_POSITIONAL_SHADOW_RAYS = 4;

	void initialize();
	// Compiles the variants of the other devices too (opacity micromaps or not), for the shader baker.
	void enable_for_baking();
	bool is_supported() const { return shader_version.is_valid(); }

	static bool is_enabled();

	// The pipeline and sets of this view's density pass, recorded after its TLAS build. False when it cannot run (the
	// fog then reads the shadow maps).
	bool prepare(RenderRaytracing *p_raytracing, RTViewportState *p_state, const RenderDataRD *p_render_data, RendererRD::Fog::VolumetricFogRayQueryShadows &r_shadows);

	~RTFogShadows();

private:
	struct ParamsUBO {
		float view_to_world[16];
		uint32_t frame_index;
		// The instance inclusion mask of its shadow rays: RT_INSTANCE_MASK_SHADOW and every shadow group but the
		// SELF_SHADOWING casters' (RTShadowGroups::non_self_shadow_bits()): the reservoir mixes the lights.
		uint32_t shadow_mask;
		uint32_t pad[2];
	};
	static_assert(sizeof(ParamsUBO) == 80);

	// Per shader group of the raster fog: without and with opacity micromaps, then the same two with SDFGI's light injection.
	// Two groups of this shader: without opacity micromaps, with them.
	static constexpr int VARIANTS_PER_GROUP = 4;
	static constexpr int SDFGI_VARIANT_OFFSET = 2;

	VolumetricFogProcessShaderRD shader;
	RID shader_version;
	// The variant of the device: with RT_OPACITY_MICROMAPS where the TLAS can hold opacity micromaps (a ray query
	// meeting one without being allowed to is undefined in DXR). Its SDFGI form is variant + SDFGI_VARIANT_OFFSET.
	int variant = 0;
	PipelineDeferredRD pipelines[MAX_POSITIONAL_SHADOW_RAYS];
	PipelineDeferredRD sdfgi_pipelines[MAX_POSITIONAL_SHADOW_RAYS];

	RID bindless_uniform_set;
	uint64_t bindless_version = UINT64_MAX;

	LocalVector<RID> buffer_dependencies;

	RID _get_shader_rd();
	RID _get_sdfgi_shader_rd();
	RID _update_bindless_uniform_set(RenderRaytracing *p_raytracing);
};

} // namespace RendererSceneRenderImplementation
