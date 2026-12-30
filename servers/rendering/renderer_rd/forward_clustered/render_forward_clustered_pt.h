/**************************************************************************/
/*  render_forward_clustered_pt.h                                         */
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

#include "servers/rendering/renderer_rd/effects/finite_layer.h"
#include "servers/rendering/renderer_rd/effects/nrd_denoiser.h"
#include "servers/rendering/renderer_rd/effects/pt_rasterized_guides.h"
#include "servers/rendering/renderer_rd/forward_clustered/render_forward_clustered.h"
#include "servers/rendering/renderer_rd/forward_clustered/render_raytracing.h"
#include "servers/rendering/renderer_rd/forward_clustered/render_raytracing_fog_shadows.h"
#include "servers/rendering/renderer_rd/forward_clustered/render_raytracing_raster_shadows.h"

namespace RendererSceneRenderImplementation {

// Path-tracing / DLSS variant of the clustered renderer. Inherits all of the
// raster setup and resource management from RenderForwardClustered and overrides
// only the scene render entry points to add the raytraced opaque path, DLSS Ray
// Reconstruction, and the associated debug visualizations.
class RenderForwardClusteredPT : public RenderForwardClustered {
	/* Raytracing */

	RenderRaytracing *raytracing = nullptr;
	RenderRaytracing *prepared_raytracing = nullptr;

	// p_path_tracing false: for the ray traced shadows of a rasterized view, which do not build the path tracer's probe.
	bool _setup_rt(bool p_path_tracing = true);
	void _age_out_motion_vectors(const RenderDataRD *p_render_data);
	// The variant the view asks for this frame: its environment's (SceneShaderRaytracing::compute_rt_flags()), with NRD
	// where DLSS Ray Reconstruction cannot denoise it.
	uint32_t _view_rt_flags(RID p_env, const Ref<RenderSceneBuffersRD> &p_render_buffers, bool p_preload_dlss = false) const;
	// The variant the view traces with this frame, false when it is rasterized: the one it asks for once its base is built;
	// until then the one it traced with last, when the two differ only by what the view shows (the debug views). Never
	// waits: Unreal's non-blocking ray tracing pipeline lookups keep the last complete pipeline meanwhile.
	bool _view_trace_rt_flags(RID p_env, const Ref<RenderSceneBuffersRD> &p_render_buffers, uint32_t &r_rt_flags) const;
	// A view that cannot trace yet and was never drawn (RenderBufferDataForwardClustered::pt_view_drawn) draws its
	// background only (Unreal's skip-draw), rather than rasterizing what a path traced scene never compiled for raster.
	bool _view_draws_background_only(RID p_env, const Ref<RenderSceneBuffersRD> &p_render_buffers) const;
	// A traced view's frame that cannot be traced (no acceleration structure, pipeline or uniform set): its last complete
	// image again, through the post-processing alone.
	void _render_last_image(const RenderDataRD *p_render_data, const Ref<RenderBufferDataForwardClustered> &p_rb_data, const Color &p_default_bg_color);

	// Hit groups compiled when their instances are created rather than first traced (rt_precache_materials).
	static bool _rt_precaches_hit_groups();
	void _rt_precache_hit_groups();
	void _rt_publish_pending_hit_groups();
	// SceneShaderRaytracing::get_pending_hit_group_count(), read by any thread (RenderingServer).
	SafeNumeric<uint32_t> rt_pending_hit_groups;
	// The transparent pass traces its lights' shadows through the TLAS (USE_RT_SHADOWS) on this device.
	static bool _transparent_pass_traces_shadows();
	// rendering/pathtracing/volumetric_fog_shadows: the volumetric fog's density pass traces its lights' shadows through
	// the TLAS, after its build, made at its first use.
	RTFogShadows *fog_shadows = nullptr;
	RTFogShadows *prepared_fog_shadows = nullptr;
	bool _fog_traces_shadows();
	void _update_light_shadow_groups(const RTViewportState *p_state);
	// The ray traced shadows of the rasterized views (raster_rt_shadows_enabled): their mask's pass, made at its first use.
	RTRasterShadows *raster_shadows = nullptr;
	// This frame's state of the view whose mask was traced (null otherwise), and the buffers its transparent pass' alpha
	// test reads by address.
	RTViewportState *raster_rt_state = nullptr;
	LocalVector<RID> raster_rt_shadow_buffers;
	// The view is rasterized and traces its directional lights' shadows: path tracing is not wanted for it, the device can
	// trace, and it is a single view with the forward clustered buffers.
	bool _raster_rt_shadows_wanted(RID p_env, RID p_viewport, const Ref<RenderSceneBuffersRD> &p_render_buffers) const;
	// DLSS-RR's transparency layer (Integration Guide 3.4.10): the transparent surfaces drawn apart, upscaled by RR without
	// being denoised. Unshaded ones only (nothing traced in them), blended so that the target holds premultiplied color and
	// coverage (mix, premultiplied alpha), reading nothing from the screen.
	static bool _rr_transparency_layer_enabled();
	// The layer's copy for RR, NaN and Inf cleared, and the warning naming the effects drawn where they were.
	RendererRD::FiniteLayer *finite_layer = nullptr;
	// DLSS-RR's guides where the raster pass drew a pathtracing_rasterized card.
	RendererRD::PTRasterizedGuides *rasterized_guides = nullptr;
	// The last frame traced the specular motion vectors (RT_FLAG_DLSS_RR_SPECULAR_MOTION_VECTORS), for their debug view.
	bool rr_specular_motion_vectors_traced = false;
	// PT_DENOISER_NRD_REBLUR's denoiser, made at its first use where the engine was built with NRD.
	RendererRD::NRDDenoiser *nrd_denoiser = nullptr;
	void _warn_non_finite_layer(const RenderDataRD *p_render_data, const RendererRD::FiniteLayer::Report &p_report, uint32_t p_from, uint32_t p_to);
	static bool _rr_transparency_layer_surface(const GeometryInstanceSurfaceDataCache *p_surf);
	// The rasterized cards' material pass writes DLSS-RR's guides where they are.
	static bool _rr_rasterized_guides_enabled();
	// The factor that brings the rasterized instances' probes (pt_probes) to the units a lightmap capture is given in.
	float _pt_probe_sh_scale(const RenderDataRD *p_render_data, float p_luminance_multiplier);

	// rendering/pathtracing/vertex_capture_mode: the raster vertex shader's capture draws (SHADER_VERSION_RT_CAPTURE), points
	// into an empty framebuffer.
	RID rt_capture_framebuffer;
	SceneShaderForwardClustered::ShaderData::PipelineKey _rt_capture_pipeline_key(RD::VertexFormatID p_vertex_format) const;

protected:
	virtual void _rt_record_vertex_captures(RID p_params_buffer, RID p_guard_counts, LocalVector<RTVertexCaptureRequest> &r_requests) override;
	virtual void _render_scene(RenderDataRD *p_render_data, const Color &p_default_bg_color) override;
	virtual void _render_buffers_debug_draw(const RenderDataRD *p_render_data) override;
	virtual void _free_rt_viewport_state(RenderSceneBuffersRD *p_render_buffers) override;
	virtual bool _pathtracing_is_wanted(RID p_env, RID p_viewport) const override;
	virtual void _add_rt_preload_requirements(RID p_environment, RID p_viewport, const Ref<RenderSceneBuffersRD> &p_buffers, bool p_dlss, GlobalPipelineData &r_requirements) override;
	virtual RID _render_raster_rt_shadow_mask(RenderDataRD *p_render_data, RID p_normal_roughness) override;
	virtual RID _raster_rt_transparent_shadows_setup(const LocalVector<RID> *&r_buffer_dependencies) override;
	virtual bool _raster_rt_fog_shadows(const RenderDataRD *p_render_data, RendererRD::Fog::VolumetricFogRayQueryShadows &r_shadows) override;

public:
	virtual bool pathtracing_is_used(RID p_env, RID p_viewport, const Ref<RenderSceneBuffers> &p_render_buffers) const override;
	virtual void prepare_raster_rt_shadows() override;
	virtual bool raster_rt_shadows_is_used(RID p_env, RID p_viewport, const Ref<RenderSceneBuffers> &p_render_buffers) const override;
	virtual bool raster_rt_fog_traces_shadows() const override;
	virtual bool environment_pathtracing_replaces_shadow_maps(RID p_env) const override;
	virtual bool environment_pathtracing_fog_traces_shadows(RID p_env) const override;
	virtual void update() override;
	virtual uint32_t pathtracing_get_pending_hit_group_count() const override;
	virtual BitField<RSE::RenderingNotReadyReason> get_not_ready_reasons() override;
	// Sets up what the first path traced frames would (the path tracer's shaders, the transparent pass' ray traced
	// shadow variants, the effects made at their first use), for the shader baker in an editor that has traced nothing.
	// False when the device cannot path trace.
	bool setup_raytracing_for_shader_baker();

	RenderForwardClusteredPT();
	~RenderForwardClusteredPT();
};

} // namespace RendererSceneRenderImplementation
