/**************************************************************************/
/*  render_forward_clustered_pt.cpp                                       */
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

#include "render_forward_clustered_pt.h"

#include "core/config/project_settings.h"
#include "core/os/os.h"
#include "core/templates/hash_set.h"
#include "servers/rendering/renderer_rd/environment/fog.h"
#include "servers/rendering/renderer_rd/forward_clustered/scene_shader_raytracing.h"
#include "servers/rendering/renderer_rd/framebuffer_cache_rd.h"
#include "servers/rendering/renderer_rd/uniform_set_cache_rd.h"
#ifdef STREAMLINE_ENABLED
#include "drivers/streamline/streamline_context.h"
#endif
#include "servers/rendering/renderer_rd/storage_rd/light_storage.h"
#include "servers/rendering/renderer_rd/storage_rd/mesh_storage.h"
#include "servers/rendering/renderer_rd/storage_rd/texture_storage.h"
#include "servers/rendering/rendering_device.h"
#include "servers/rendering/rendering_server_default.h" // IWYU pragma: keep. RENDER_TIMESTAMP macro uses RSG.

using namespace RendererSceneRenderImplementation;

static bool _keep_rt_caches() {
	static const bool keep_caches = OS::get_singleton()->get_environment("GODOT_RT_KEEP_CACHES") == "1";
	return keep_caches;
}

void RenderForwardClusteredPT::_render_scene(RenderDataRD *p_render_data, const Color &p_default_bg_color) {
	ERR_FAIL_NULL(p_render_data);

	Ref<RenderSceneBuffersRD> rb = p_render_data->render_buffers;
	ERR_FAIL_COND(rb.is_null());
	Ref<RenderBufferDataForwardClustered> rb_data;
	if (rb->has_custom_data(RB_SCOPE_FORWARD_CLUSTERED)) {
		// Our forward clustered custom data buffer will only be available when we're rendering our normal view.
		// This will not be available when rendering reflection probes.
		rb_data = rb->get_custom_data(RB_SCOPE_FORWARD_CLUSTERED);
		rb_data->view_frame++;
	}
	bool is_reflection_probe = p_render_data->reflection_probe.is_valid();

	// The variant this view traces with, decided as pathtracing_is_used() decided it for this view's scene cull: bases are
	// adopted only by update() and by an earlier view's build_tlas() (drain_completed_compiles()), never between the two.
	// A view whose variant's base still builds asks for it and meanwhile is rasterized, or draws its background only when
	// it was never drawn, its path tracing state and caches kept: it traces within a few frames.
	const bool wants_rt = !is_reflection_probe && _pathtracing_is_wanted(p_render_data->environment, p_render_data->viewport) && _setup_rt();
	uint32_t view_rt_flags = SceneShaderRaytracing::RT_FLAG_NONE;
	const bool use_rt = wants_rt && _view_trace_rt_flags(p_render_data->environment, rb, view_rt_flags);
	bool waits_for_rt = false;
	if (wants_rt) {
		// Built here, waited for, when asynchronous compilation is off (GODOT_RT_ASYNC_BASE=0 too): traced from the next
		// frame on, whose scene cull agrees.
		const uint32_t asked_flags = _view_rt_flags(p_render_data->environment, rb);
		if (!use_rt || view_rt_flags != asked_flags) {
			raytracing->get_shader()->request_pipeline_bundle(asked_flags);
		}
		// A variant whose base failed is never traced: the view is rasterized as with path tracing off.
		waits_for_rt = !use_rt && raytracing->get_shader()->is_usable() && !raytracing->get_shader()->is_pipeline_bundle_failed(asked_flags);
	}
	if (waits_for_rt) {
		raytracing->keep_caches_while_waiting();
		if (rb_data.is_valid() && rb_data->get_dlss_context()) {
			RendererRD::DLSSEffect::keep_ray_reconstruction(rb_data->get_dlss_context());
		}
		// The materials of the surfaces built while the base builds are queued too, as from the first traced frame: a
		// surface drawn only then (godot3d's loading screen draws every spell effect for two frames, then frees them) would
		// never reach the TLAS, and its hit group would be compiled at its first use in play, the surface left out
		// meanwhile (a cold load's first meteor appeared a second late).
		if (!rt_precache_materials_enabled && _rt_precaches_hit_groups()) {
			rt_precache_materials_enabled = true;
			_rt_precache_all_surface_materials();
		}
		_rt_precache_hit_groups();
		// The game's loading screen reads it (godot3d's LoadingScreen.WarmUpTracer): the base counts as pending, and the
		// hit groups queued above.
		_rt_publish_pending_hit_groups();
	}
	raster_rt_shadow_mask = RID();
	raster_rt_state = nullptr;
	// A rasterized view tracing its directional lights' shadows (raster_rt_shadows_is_used(), which the scene cull asked
	// too: the TLAS instances are collected) keeps the acceleration structures and its ray tracing state.
	const bool raster_rt_shadows = !use_rt && !wants_rt && !is_reflection_probe && rb_data.is_valid() && p_render_data->rt_instances &&
			_raster_rt_shadows_wanted(p_render_data->environment, p_render_data->viewport, rb) && _setup_rt(false);
	p_render_data->raster_rt_shadows = raster_rt_shadows;
	if (!use_rt) {
		_age_out_motion_vectors(p_render_data);

		// Path tracing is off for this view: drop its state, its textures and the DLSS Ray Reconstruction ones, then,
		// once no view has traced for a while, every acceleration structure and cache, for the raster effects
		// (SDFGI, SSIL...) that take their place.
		// GODOT_RT_KEEP_CACHES=1 keeps everything but the DLSS Ray Reconstruction textures.
		if (rb_data.is_valid()) {
			// Raster honors the viewport's 3D MSAA again.
			rb_data->set_single_sample(false);
			if (waits_for_rt) {
				// Kept for the frames it traces again: its state (the variant it traced with) and its denoiser's textures.
			} else if (raytracing && _keep_rt_caches()) {
				if (raytracing->dlss_rr_has_buffers(rb.ptr())) {
					raytracing->dlss_rr_free_buffers(rb.ptr());
				}
				if (raytracing->nrd_has_buffers(rb.ptr())) {
					raytracing->nrd_free_buffers(rb.ptr());
				}
			} else if (raytracing && raster_rt_shadows) {
				// Ray traced shadows reuse the TLAS, but not the path tracer's output or histories.
				raytracing->free_pathtracing_textures(rb.ptr());
			} else if (raytracing) {
				_free_rt_viewport_state(rb.ptr());
			}
			rb->set_depth_reconstruct_requested(false);
		}
		if (waits_for_rt && _view_draws_background_only(p_render_data->environment, rb)) {
			// A view never drawn yet (a scene loaded path traced, an editor viewport opened on one): its background only
			// until its base is built, as Unreal's PSO precaching skips a draw whose pipeline is not ready
			// (r.PSOPrecache.ProxyCreationDelayStrategy 0). Rasterized, it would compile and wait for the raster variants of
			// every material in view, which a path traced scene never needs (the village walk froze 25 s at its first frames
			// on a cold shader cache). The raster pass with no geometry: the sky or the clear color, the fog, and the
			// post-processing chain as usual. The scene cull treated the view as path traced (pathtracing_is_used()): the
			// only shadow maps it asks for are those a traced frame renders too (the volumetric fog's), the others stay dirty
			// for a view that rasterizes them. No trace is recorded.
			static const PagedArray<RenderGeometryInstance *> no_instances;
			const PagedArray<RenderGeometryInstance *> *instances = p_render_data->instances;
			p_render_data->instances = &no_instances;
			rb_data->pt_background_only = true;
			RenderForwardClustered::_render_scene(p_render_data, p_default_bg_color);
			p_render_data->instances = instances;
			rb_data->pt_image_complete = true;
			return;
		}
		if (rb_data.is_valid()) {
			rb_data->pt_view_drawn = true;
			rb_data->pt_background_only = false;
			// The path tracer's own histories (NRD, Ray Reconstruction) do not see this frame: the next traced one drops them (below),
			// whether path tracing was off or its shaders compiled. Only a traced frame reads this.
			rb_data->pt_frame_skipped = true;
		}
		RenderForwardClustered::_render_scene(p_render_data, p_default_bg_color);
		if (rb_data.is_valid()) {
			rb_data->pt_image_complete = true;
		}
		return;
	}

	// The temporal histories hold the background-only frames drawn while the base built: dropped on this first traced frame
	// (viewport_reset_temporal_history()'s camera cut: TAA, the upscalers, NRD, the volumetric fog, frame generation), not
	// reprojected into the traced image. So are they after a frame that could not be traced (_render_last_image()): they end
	// one frame before the one this frame's motion vectors start from, and may have missed a camera cut. For this frame only,
	// as RendererViewport sets it around one render.
	struct TemporalResetScope {
		Ref<RenderSceneBuffersRD> rb;
		bool reset = false;
		~TemporalResetScope() {
			if (reset) {
				rb->set_temporal_history_reset(false);
			}
		}
	} temporal_reset_scope;
	if (rb_data.is_valid()) {
		rb_data->pt_view_drawn = true;
		if (rb_data->pt_background_only || rb_data->pt_frame_skipped) {
			// A raster frame may have allocated these even when the viewport size did not change. Drop them
			// before building the PT scene. OIT and single-sample depth in the same scope are created on demand.
			if (rb_data->has_normal_roughness() || rb_data->has_specular() || rb_data->has_voxelgi()) {
				rb->clear_context(RB_SCOPE_FORWARD_CLUSTERED);
			}
			rb->clear_context(RB_SCOPE_SSLF);
			rb->clear_context(RB_SCOPE_SSDS);
			rb->clear_context(RB_SCOPE_SSCS);
			rb->clear_context(RB_SCOPE_SSS);
			rb_data->pt_background_only = false;
			rb_data->pt_frame_skipped = false;
			if (!rb->get_temporal_history_reset()) {
				rb->set_temporal_history_reset(true);
				temporal_reset_scope.rb = rb;
				temporal_reset_scope.reset = true;
			}
		}
	}

	if (!rt_precache_materials_enabled && _rt_precaches_hit_groups()) {
		// From the first traced frame on, every surface built queues its material's hit group (_geometry_instance_update());
		// those built before, once.
		rt_precache_materials_enabled = true;
		_rt_precache_all_surface_materials();
	}

	scene_state.used_uniform_buffer_count = 0;

	// 3D MSAA does not apply to the traced frames: the path tracer shades one jittered sample per pixel, antialiased by
	// TAA or the temporal upscaler, and multisampling the raster passes drawn over it would only add the cost of the
	// MSAA targets and their resolves. As raster does where a path cannot use MSAA (MetalFX temporal upscaling,
	// RendererViewport::_configure_3d_render_buffers()), it is disabled internally, the setting kept: the raster passes
	// of this frame draw into the single-sample targets (RenderBufferDataForwardClustered::set_single_sample()), and the
	// view rasterized again uses MSAA.
	const bool msaa_ignored = rb->get_msaa_3d() != RSE::VIEWPORT_MSAA_DISABLED;
	if (msaa_ignored) {
		WARN_PRINT_ONCE("3D MSAA (Viewport.msaa_3d, rendering/anti_aliasing/quality/msaa_3d) does not apply to path-traced views: they are rendered without it. Set it to Disabled to free its buffers.");
	}
	if (rb_data.is_valid()) {
		rb_data->set_single_sample(true);
	}

	RENDER_TIMESTAMP("Prepare 3D Scene");

	// Compositor effect requirements.
	bool ce_needs_motion_vectors = _compositor_effects_has_flag(p_render_data, RSE::COMPOSITOR_EFFECT_FLAG_NEEDS_MOTION_VECTORS);

	current_cluster_builder = rb_data->cluster_builder;
	p_render_data->voxel_gi_count = 0;

	ERR_FAIL_NULL(current_cluster_builder);

	// As raster: the volumetric fog and the transparent pass read the VoxelGI textures (white defaults without any).
	gi.setup_voxel_gi_instances(p_render_data, p_render_data->render_buffers, p_render_data->scene_data->cam_transform, *p_render_data->voxel_gi_instances, p_render_data->voxel_gi_count);

	p_render_data->cluster_buffer = current_cluster_builder->get_cluster_buffer();
	p_render_data->cluster_size = current_cluster_builder->get_cluster_size();
	p_render_data->cluster_max_elements = current_cluster_builder->get_max_cluster_elements();

	_update_vrs(rb);

	RENDER_TIMESTAMP("Setup 3D Scene");

	bool using_debug_mvs = get_debug_draw_mode() == RSE::VIEWPORT_DEBUG_DRAW_MOTION_VECTORS;
	bool using_taa = rb->get_use_taa();

	Scale3DMode scale_type = _resolve_scale_3d_mode(rb);
	bool using_upscaling = scale_type != SCALE_3D_NONE;

	const bool feeds_fsr_frame_generation = _feeds_fsr_frame_generation(p_render_data);

	// Motion vectors are produced by the path tracer (rt_velocity_image)
	bool motion_vectors_required = using_debug_mvs || ce_needs_motion_vectors || using_taa || using_upscaling || feeds_fsr_frame_generation;

	p_render_data->scene_data->calculate_motion_vectors = motion_vectors_required;
	p_render_data->scene_data->directional_light_count = 0;
	p_render_data->scene_data->opaque_prepass_threshold = 0.99f;

	uint32_t color_pass_flags = 0;
	bool reverse_cull = p_render_data->scene_data->cam_transform.basis.determinant() < 0;

	Size2i screen_size = rb->get_internal_size();

	if (p_render_data->scene_data->calculate_motion_vectors) {
		color_pass_flags |= COLOR_PASS_FLAG_MOTION_VECTORS;
		scene_shader.enable_advanced_shader_groups(SceneShaderForwardClustered::ADVANCED_FEATURE_MOTION_VECTORS);
		global_pipeline_data_required.use_motion_vectors = true;
	}

	// The pipelines of this view's raster passes are compiled ahead of their first draw (_mesh_compile_pipelines_for_surface()):
	// the rasterized cards', and those writing no alpha under an upscaler that reads it as its reactive mask.
	// The cards are lit by their traced probes as lightmap captures (pt_probes, _fill_render_list()): the lightmap variants,
	// compiled for the cards' materials only (on demand, _request_advanced_groups_for_surface()).
	if (raytracing) {
		scene_shader.enable_advanced_shader_groups(SceneShaderForwardClustered::ADVANCED_FEATURE_LIGHTMAP, p_render_data->scene_data->view_count > 1);
		global_pipeline_data_required.use_pt_rasterized_cards = true;
	}
	if (using_upscaling && scale_type != SCALE_3D_DLSS) {
		global_pipeline_data_required.use_no_reactive_alpha = true;
	}
	if (rb->get_view_count() == 1) {
		// render_mode draw_after_upscaler: as raster's.
		if (using_upscaling) {
			global_pipeline_data_required.use_after_upscaler = true;
		} else if (using_taa) {
			global_pipeline_data_required.use_after_taa = true;
		}
	}

	// Free GPU resources for the screen-space effects the path tracer replaces.
	rb->clear_context(RB_SCOPE_SSIL);
	rb->clear_context(RB_SCOPE_SSAO);
	rb->clear_context(RB_SCOPE_SSR);

	if (p_render_data->scene_data->view_count > 1) {
		color_pass_flags |= COLOR_PASS_FLAG_MULTIVIEW;
		scene_shader.shader.enable_group(SceneShaderForwardClustered::SHADER_GROUP_MULTIVIEW);
		global_pipeline_data_required.use_multiview = true;
	}

	RID color_only_framebuffer = rb_data->get_color_only_fb();
	RendererRD::MaterialStorage::Samplers samplers = rb->get_samplers();

	p_render_data->scene_data->emissive_exposure_normalization = -1.0;

	RD::get_singleton()->draw_command_begin_label("Render Setup");

	_setup_lightmaps(p_render_data, *p_render_data->lightmaps, p_render_data->scene_data->cam_transform);
	// The VoxelGI instances' indices the rasterized surfaces take (_fill_instance_data(): gi_offset_cache), as raster: they
	// were the last raster view's (another viewport, a reflection probe's face), so a transparent surface inside a VoxelGI
	// read another probe's slot or none.
	_setup_voxelgis(*p_render_data->voxel_gi_instances);

	p_render_data->scene_data->directional_light_count = _count_directional_lights(p_render_data);

	// The trace and the displacement passes bind scene_state.uniform_buffers[0] (RenderRaytracing): this view's, as
	// used_uniform_buffer_count was reset above. A later view of the frame writes it again after this view's commands,
	// ordered by the render graph as raster's views are.
	[[maybe_unused]] const uint32_t scene_uniform_buffer_index = _setup_environment(p_render_data, false, screen_size, screen_size, p_default_bg_color, false);
	DEV_ASSERT(scene_uniform_buffer_index == 0);

	// May have changed due to the above (light buffer enlarged, as an example).
	_update_render_base_uniform_set();

	_age_out_motion_vectors(p_render_data);

	RENDER_TIMESTAMP("Fill Render Lists");

	// TLAS is built from rt_instances and the path tracer writes velocity itself,
	// so this collapses to populating the ALPHA (transparent) list only.
	// The rasterized instances are lit by their probes (coefficients traced over the previous frames), not the Environment.
	if (raytracing && !pt_probes) {
		pt_probes = memnew(RendererRD::PTProbes);
	}
	pt_probes_fill = pt_probes != nullptr;
	pt_probe_sh_scale = _pt_probe_sh_scale(p_render_data, rb->get_luminance_multiplier());
	_fill_render_list(RENDER_LIST_OPAQUE, p_render_data, PASS_MODE_COLOR, false, false, false, false, true);
	pt_probes_fill = false;

	int *render_info = p_render_data->render_info ? p_render_data->render_info->info[RSE::VIEWPORT_RENDER_INFO_TYPE_VISIBLE] : (int *)nullptr;

	render_list[RENDER_LIST_ALPHA].sort_by_reverse_depth_and_priority();
	// The list in three ranges, each in its order, before their instance data is written. First the pathtracing_rasterized
	// surfaces (opaque and cut-out cards the camera rays leave out): their depth pass and color, before every transparent
	// surface, as opaque geometry is. Then the other transparent surfaces. Last, with DLSS-RR, its transparency layer's
	// effects, drawn into a target of their own. With rendering/pathtracing/max_transparency_layers, the surfaces the camera
	// rays peel end the second range: the transparent pass draws only those the TLAS left out.
	uint32_t rasterized_count = 0;
	bool transparent_motion_drawn = false;
	uint32_t rr_layer_from = UINT32_MAX;
	uint32_t peel_from = UINT32_MAX;
	{
		const bool use_layer = raytracing && raytracing->dlss_rr_has_buffers(rb.ptr()) && p_render_data->scene_data->view_count == 1 && _rr_transparency_layer_enabled();
		if (use_layer) {
			global_pipeline_data_required.use_pt_rr_transparency_layer = true;
		}
		// As compute_rt_flags() sets RT_FLAG_TRANSPARENCY_PEELING.
		const bool use_peeling = raytracing && p_render_data->environment.is_valid() && RenderRaytracing::get_transparency_peel_layers() > 0;
		LocalVector<GeometryInstanceSurfaceDataCache *> &elements = render_list[RENDER_LIST_ALPHA].elements;
		thread_local LocalVector<GeometryInstanceSurfaceDataCache *> rasterized;
		thread_local LocalVector<GeometryInstanceSurfaceDataCache *> lit;
		thread_local LocalVector<GeometryInstanceSurfaceDataCache *> peeled;
		thread_local LocalVector<GeometryInstanceSurfaceDataCache *> layer;
		rasterized.clear();
		lit.clear();
		peeled.clear();
		layer.clear();
		for (GeometryInstanceSurfaceDataCache *surf : elements) {
			if (surf->rt_pass_flags & GeometryInstanceSurfaceDataCache::FLAG_PT_RASTERIZED) {
				rasterized.push_back(surf);
			} else if (use_layer && _rr_transparency_layer_surface(surf)) {
				layer.push_back(surf);
			} else if (use_peeling && RenderRaytracing::is_peel_candidate(surf)) {
				peeled.push_back(surf);
			} else {
				lit.push_back(surf);
			}
		}
		if (!rasterized.is_empty() || !peeled.is_empty() || !layer.is_empty()) {
			uint32_t at = 0;
			for (GeometryInstanceSurfaceDataCache *surf : rasterized) {
				elements[at++] = surf;
			}
			for (GeometryInstanceSurfaceDataCache *surf : lit) {
				elements[at++] = surf;
			}
			for (GeometryInstanceSurfaceDataCache *surf : peeled) {
				elements[at++] = surf;
			}
			for (GeometryInstanceSurfaceDataCache *surf : layer) {
				elements[at++] = surf;
			}
		}
		rasterized_count = rasterized.size();
		if (use_peeling) {
			peel_from = rasterized.size() + lit.size();
		}
		if (use_layer) {
			rr_layer_from = rasterized.size() + lit.size() + peeled.size();
		}
	}
	_fill_instance_data(RENDER_LIST_ALPHA, render_info);

	// A probe at the center of each rasterized instance, the nearest first: traced after the camera rays (a dispatch of its
	// own), reduced, and read back to light the instance in the next frames.
	uint32_t probe_dispatch_count = 0;
	// GODOT_PT_PROBES=0 (diagnostic): no probe is traced; the rasterized instances keep the Environment's ambient light.
	static const bool probes_off = OS::get_singleton()->get_environment("GODOT_PT_PROBES") == "0";
	if (pt_probes && !probes_off) {
		thread_local LocalVector<RendererRD::PTProbes::Request> probe_requests;
		thread_local HashSet<GeometryInstanceForwardClustered *> probe_instances;
		probe_requests.clear();
		probe_instances.clear();
		for (uint32_t i = 0; i < rasterized_count; i++) {
			GeometryInstanceForwardClustered *inst = render_list[RENDER_LIST_ALPHA].elements[i]->owner;
			if (!probe_instances.has(inst)) {
				probe_instances.insert(inst);
				probe_requests.push_back({ inst, &inst->pt_probe_slot, inst->transformed_aabb.get_center() });
			}
		}
		struct NearestFirst {
			Vector3 camera;
			bool operator()(const RendererRD::PTProbes::Request &p_a, const RendererRD::PTProbes::Request &p_b) const {
				return camera.distance_squared_to(p_a.position) < camera.distance_squared_to(p_b.position);
			}
		};
		SortArray<RendererRD::PTProbes::Request, NearestFirst> nearest_first;
		nearest_first.compare.camera = p_render_data->scene_data->cam_transform.origin;
		nearest_first.sort(probe_requests.ptr(), probe_requests.size());
		probe_dispatch_count = pt_probes->update(probe_requests, RSG::rasterizer->get_frame_number());
		if (raytracing) {
			raytracing->probe_buffer = pt_probes->get_rays_buffer();
		}
	}

	// RT pipeline flags (packed with sample count / max bounces). Computed once
	// here and reused at trace-dispatch time below so the uniform set and the
	// pipeline agree on spec-constant values.
	uint32_t rt_flags = SceneShaderRaytracing::RT_FLAG_NONE;
	rr_specular_motion_vectors_traced = false;
	// Captured from build_tlas/update_uniform_set so the trace-dispatch block
	// below can bind without RenderRaytracing keeping hidden "current" state.
	RID rt_uniform_set;
	RTViewportState *rt_state = nullptr;
	bool using_depth_reconstruct = false;

	// The path tracer produces the opaque color, but transparents are still
	// rasterized on top, which needs the reflection-probe / light / decal buffers
	// and the cluster grid to be valid for the current frame. Before the acceleration structures, as raster renders its
	// shadows before the opaque pass: the shadow passes recorded between the TLAS build and the trace left the TLAS
	// faulty (VK_NV_ray_tracing_validation FAULTY_AS, then a device loss) whenever the volumetric fog was on.
	const bool volumetric_fog = rb_data.is_valid() && is_environment(p_render_data->environment) && environment_get_volumetric_fog_enabled(p_render_data->environment);
	// rendering/pathtracing/volumetric_fog_shadows: the fog traces its lights' shadows through the TLAS once it is built
	// (below), and no shadow map is rendered for it (RendererSceneCull::_render_scene()).
	const bool fog_traces_shadows = volumetric_fog && _fog_traces_shadows();
	// The light buffers' readers in this view are the fog and the rasterized transparent surfaces. Where they trace their
	// shadows, these follow the path tracer's shadow toggles, without a shadow map; a fog that reads the maps follows the
	// rasterizer's, by which they are rendered.
	const bool transparent_traces_shadows = p_render_data->scene_data->view_count == 1 && _transparent_pass_traces_shadows();
	const bool fog_reads_shadow_maps = volumetric_fog && !fog_traces_shadows;
	p_render_data->shadows_from_ray_queries = transparent_traces_shadows && !fog_reads_shadow_maps;
	p_render_data->shadow_renderer = p_render_data->shadows_from_ray_queries ? RSE::SHADOW_RENDERER_PATH_TRACER : RSE::SHADOW_RENDERER_RASTERIZER;
	uint32_t pt_directional_light_count = 0;
	uint32_t pt_positional_light_count = 0;
	if (fog_reads_shadow_maps) {
		// The volumetric fog lights its volume through the shadow maps, as in raster: render them, then update it.
		_pre_opaque_render(p_render_data, false, false, false, false, false, nullptr, nullptr);
		if (transparent_traces_shadows) {
			// The fog's pass is recorded: the light buffers are filled again for the transparent surfaces, which trace their
			// shadows. The clusters, of the same lights in the same order, are baked already.
			p_render_data->shadows_from_ray_queries = true;
			p_render_data->shadow_renderer = RSE::SHADOW_RENDERER_PATH_TRACER;
			ClusterBuilderRD *cluster_builder = current_cluster_builder;
			current_cluster_builder = nullptr;
			RendererRD::LightStorage::get_singleton()->update_light_buffers(p_render_data, *p_render_data->lights, p_render_data->scene_data->cam_transform, p_render_data->shadow_atlas, true, pt_directional_light_count, pt_positional_light_count, p_render_data->directional_light_soft_shadows);
			current_cluster_builder = cluster_builder;
		}
	} else {
		_setup_lights_cluster_decals(p_render_data, pt_directional_light_count, pt_positional_light_count);
		if (rb_data.is_valid() && !fog_traces_shadows) {
			// Frees the volume of a fog just turned off.
			_update_volumetric_fog(rb, p_render_data->environment, p_render_data->scene_data->cam_projection, p_render_data->scene_data->cam_transform, p_render_data->scene_data->prev_cam_transform.affine_inverse(), p_render_data->shadow_atlas, pt_directional_light_count, false, pt_positional_light_count, p_render_data->voxel_gi_count, *p_render_data->fog_volumes);
		}
	}

	if (rb_data.is_valid() && raytracing && raytracing->get_shader()) {
		RENDER_TIMESTAMP("Build Acceleration Structures");
		// Decided at the top (_view_trace_rt_flags()): its base is built.
		rt_flags = view_rt_flags;

		const bool dlss_rr_enabled = (rt_flags & SceneShaderRaytracing::RT_FLAG_DLSS_RR_ENABLED) != 0;
		rr_specular_motion_vectors_traced = dlss_rr_enabled && (rt_flags & SceneShaderRaytracing::RT_FLAG_DLSS_RR_SPECULAR_MOTION_VECTORS);
		if (dlss_rr_enabled) {
			raytracing->dlss_rr_ensure_buffers(rb.ptr());
			if (rr_specular_motion_vectors_traced) {
				raytracing->dlss_rr_ensure_specular_motion_vectors(rb.ptr());
			}
			using_depth_reconstruct = true;
		} else if (raytracing->dlss_rr_has_buffers(rb.ptr())) {
			raytracing->dlss_rr_free_buffers(rb.ptr());
		}
		if (rt_flags & SceneShaderRaytracing::RT_FLAG_NRD_ENABLED) {
			raytracing->nrd_ensure_buffers(rb.ptr());
		} else if (raytracing->nrd_has_buffers(rb.ptr())) {
			raytracing->nrd_free_buffers(rb.ptr());
		}

		// The surfaces built by the render list fill above, out of the TLAS ones included.
		_rt_precache_hit_groups();
		rt_state = raytracing->build_tlas(p_render_data, rt_flags);
		if (rt_state && !rt_state->reflected_lights.is_empty() && SceneShaderRaytracing::has_front_layer_pass(rt_flags) && raytracing->get_front_layer_instance_count() > 0) {
			RendererRD::LightStorage::get_singleton()->update_reflected_omni_lights(rt_state->reflected_lights);
		}
		if (p_render_data->shadows_from_ray_queries) {
			_update_light_shadow_groups(rt_state);
		}
		_rt_publish_pending_hit_groups();
	} else if (rb_data.is_valid() && raytracing && raytracing->dlss_rr_has_buffers(rb.ptr())) {
		// No RT shader available: free DLSS RR buffers so DLSS falls back to SR.
		raytracing->dlss_rr_free_buffers(rb.ptr());
	}

	if (fog_traces_shadows) {
		// Recorded after the TLAS build, which the render graph orders before it: the density pass reads the TLAS through
		// its set (acceleration structure read in the compute stage) and, as every command recorded after a TLAS build, waits
		// for its writes (RenderingDeviceGraph::_add_command_to_graph()). Without a TLAS this frame, the volume stays the last
		// one: there is no shadow map to read instead, and the view shows its last image again (_render_last_image()).
		RENDER_TIMESTAMP("Update Volumetric Fog");
		RendererRD::Fog::VolumetricFogRayQueryShadows ray_query_shadows;
		if (rt_state && fog_shadows->prepare(raytracing, rt_state, p_render_data, ray_query_shadows)) {
			_update_volumetric_fog(rb, p_render_data->environment, p_render_data->scene_data->cam_projection, p_render_data->scene_data->cam_transform, p_render_data->scene_data->prev_cam_transform.affine_inverse(), p_render_data->shadow_atlas, pt_directional_light_count, false, pt_positional_light_count, p_render_data->voxel_gi_count, *p_render_data->fog_volumes, &ray_query_shadows);
		}
	}

	RD::get_singleton()->draw_command_end_label();

	// Transparent geometry can still use lightmaps; make sure the matching shader
	// group and pipeline requirements are live before we (re)compile pipelines.
	if (scene_state.used_lightmap || scene_state.lightmaps_used > 0) {
		scene_shader.enable_advanced_shader_groups(SceneShaderForwardClustered::ADVANCED_FEATURE_LIGHTMAP, p_render_data->scene_data->view_count > 1);
		global_pipeline_data_required.use_lightmaps = true;
	}

	// The transparent surfaces are shadowed by rays through the TLAS, as the path traced ones.
	const bool rt_shadows = rt_state && rt_state->tlas.is_valid() && p_render_data->scene_data->view_count == 1 && _transparent_pass_traces_shadows();
	if (rt_shadows) {
		scene_shader.enable_rt_shadows_shader_group();
		global_pipeline_data_required.use_rt_shadows = true;
	}

	// The rasterized cards' material pass for DLSS-RR's guides: its variants are the material pass' group, compiled for the
	// cards' materials (see where it is drawn).
	if (raytracing && raytracing->dlss_rr_has_buffers(rb.ptr()) && p_render_data->scene_data->view_count == 1 && _rr_rasterized_guides_enabled()) {
		scene_shader.enable_advanced_shader_groups(SceneShaderForwardClustered::ADVANCED_FEATURE_MATERIAL);
		global_pipeline_data_required.use_pt_rr_guides = true;
	}

	// Recompile pipelines if any of the requirements changed this frame.
	_update_dirty_geometry_pipelines();

	// Without this frame's acceleration structures or a pipeline, nothing is traced. The passes below would draw over the last
	// image again (the cards, the sky, the transparent surfaces), and the temporal effects would take it for a new one.
	const RID rt_pipeline = rt_state ? raytracing->get_shader()->get_raytracing_pipeline(rt_flags) : RID();
	if (!rt_pipeline.is_valid()) {
		if (rt_state) {
			ERR_PRINT_ONCE_ED("Failed to get raytracing pipeline: no ray is traced until there is one.");
		}
		_render_last_image(p_render_data, rb_data, p_default_bg_color);
		return;
	}

	RID radiance_texture;
	bool draw_sky = false;
	bool draw_sky_fog_only = false;
	// We invert luminance_multiplier for sky so that we can combine it with exposure value.
	float sky_luminance_multiplier = 1.0 / rb->get_luminance_multiplier();
	float sky_brightness_multiplier = 1.0;

	Color clear_color;
	// As raster's load_color: BG_CANVAS and BG_KEEP keep the color buffer's pixels where the camera rays missed.
	bool keep_background = false;
	// REFLECTION_SOURCE_BG: where the background is a color, the rays that miss along a specular lobe show it.
	bool reflection_from_background = false;

	if (get_debug_draw_mode() == RSE::VIEWPORT_DEBUG_DRAW_OVERDRAW) {
		clear_color = Color(0, 0, 0, 1); //in overdraw mode, BG should always be black
	} else if (is_environment(p_render_data->environment)) {
		RSE::EnvironmentBG bg_mode = environment_get_background(p_render_data->environment);
		float bg_energy_multiplier = environment_get_bg_energy_multiplier(p_render_data->environment);
		bg_energy_multiplier *= environment_get_bg_intensity(p_render_data->environment);
		RSE::EnvironmentReflectionSource reflection_source = environment_get_reflection_source(p_render_data->environment);
		reflection_from_background = reflection_source == RSE::ENV_REFLECTION_SOURCE_BG;

		if (p_render_data->camera_attributes.is_valid()) {
			bg_energy_multiplier *= RSG::camera_attributes->camera_attributes_get_exposure_normalization_factor(p_render_data->camera_attributes);
		}

		switch (bg_mode) {
			case RSE::ENV_BG_CLEAR_COLOR:
			case RSE::ENV_BG_COLOR: {
				clear_color = bg_mode == RSE::ENV_BG_CLEAR_COLOR ? p_default_bg_color : environment_get_bg_color(p_render_data->environment);

				if (!p_render_data->transparent_bg && (RendererRD::Fog::get_active(rb.ptr(), p_render_data->environment).is_valid() || environment_get_fog_enabled(p_render_data->environment))) {
					draw_sky_fog_only = true;
					RendererRD::MaterialStorage::get_singleton()->material_set_param(sky.sky_scene_state.fog_material, "clear_color", Variant(clear_color));
				}

				clear_color = clear_color.srgb_to_linear();
				clear_color.r *= bg_energy_multiplier;
				clear_color.g *= bg_energy_multiplier;
				clear_color.b *= bg_energy_multiplier;
			} break;
			case RSE::ENV_BG_SKY: {
				draw_sky = !p_render_data->transparent_bg;
			} break;
			case RSE::ENV_BG_CANVAS: {
				RID texture = RendererRD::TextureStorage::get_singleton()->render_target_get_rd_texture(rb->get_render_target());
				bool convert_to_linear = !RendererRD::TextureStorage::get_singleton()->render_target_is_using_hdr(rb->get_render_target());
				copy_effects->copy_to_fb_rect(texture, color_only_framebuffer, Rect2i(), false, false, false, false, RID(), false, false, convert_to_linear);
				keep_background = true;
			} break;
			case RSE::ENV_BG_KEEP: {
				keep_background = true;
			} break;
			case RSE::ENV_BG_CAMERA_FEED: {
			} break;
			default: {
			}
		}

		// setup sky if used for ambient, reflections, or background
		if (draw_sky || draw_sky_fog_only || (reflection_source == RSE::ENV_REFLECTION_SOURCE_BG && bg_mode == RSE::ENV_BG_SKY) || reflection_source == RSE::ENV_REFLECTION_SOURCE_SKY || environment_get_ambient_source(p_render_data->environment) == RSE::ENV_AMBIENT_SOURCE_SKY) {
			RENDER_TIMESTAMP("Setup Sky");
			RD::get_singleton()->draw_command_begin_label("Setup Sky");

			// Setup our sky render information for this frame/viewport
			sky.setup_sky(p_render_data, screen_size);

			sky_brightness_multiplier *= bg_energy_multiplier;

			RID sky_rid = environment_get_sky(p_render_data->environment);
			if (sky_rid.is_valid()) {
				sky.update_radiance_buffers(rb, p_render_data->environment, p_render_data->scene_data->cam_transform.origin, time, sky_luminance_multiplier, sky_brightness_multiplier);
				radiance_texture = sky.sky_get_radiance_texture_rd(sky_rid);
			} else {
				// do not try to draw sky if invalid
				draw_sky = false;
			}

			if (draw_sky || draw_sky_fog_only) {
				// update sky half/quarter res buffers (if required)
				sky.update_res_buffers(rb, p_render_data->environment, time, sky_luminance_multiplier, sky_brightness_multiplier);
			}

			RD::get_singleton()->draw_command_end_label();
		}

		if (bg_mode != RSE::ENV_BG_CLEAR_COLOR && bg_mode != RSE::ENV_BG_COLOR) {
			clear_color = clear_color.srgb_to_linear();
		}
	} else {
		clear_color = p_default_bg_color.srgb_to_linear();
	}

	// After this point clear_color has linear encoding.
	// With the viewport's MSAA ignored, the raster passes test and write a single-sample depth attachment of their own
	// (the viewport's depth texture is then an R32F resolve target): it is copied into the depth texture where raster
	// resolves its multisampled depth, for the compositor effects, the depth copy, DLSS-RR's guides and post-processing.
	const bool copy_single_sample_depth = msaa_ignored && rb_data.is_valid() && rb_data->uses_single_sample_depth();
	auto copy_depth_to_texture = [&]() {
		for (uint32_t v = 0; v < rb->get_view_count(); v++) {
			copy_effects->copy_depth_to_rect(rb_data->get_single_sample_depth(v), rb->get_depth_texture(v), Rect2i(Point2i(), rb->get_internal_size()));
		}
	};

	bool ce_pre_opaque_wants_resolved = msaa_ignored &&
			(_compositor_effects_has_flag(p_render_data, RSE::COMPOSITOR_EFFECT_FLAG_ACCESS_RESOLVED_COLOR, RSE::COMPOSITOR_EFFECT_CALLBACK_TYPE_PRE_OPAQUE) ||
					_compositor_effects_has_flag(p_render_data, RSE::COMPOSITOR_EFFECT_FLAG_ACCESS_RESOLVED_DEPTH, RSE::COMPOSITOR_EFFECT_CALLBACK_TYPE_PRE_OPAQUE));

	SceneShaderForwardClustered::ShaderSpecialization base_specialization = scene_shader.default_specialization;
	base_specialization.use_depth_fog = p_render_data->environment.is_valid() && environment_get_fog_mode(p_render_data->environment) == RSE::EnvironmentFogMode::ENV_FOG_MODE_DEPTH;
	// The area lights of the transparent surfaces, as raster sets it once the cluster is baked (above).
	base_specialization.cluster_has_area_light = current_cluster_builder && current_cluster_builder->get_cluster_count_by_type(ClusterBuilderRD::ELEMENT_TYPE_AREA_LIGHT) != 0;

	{
		if (ce_pre_opaque_wants_resolved) {
			// The path tracer hasn't produced color/depth yet at this point.
			WARN_PRINT_ONCE("Pre opaque rendering effects can't access resolved color/depth buffers when path tracing.");
		}

		RENDER_TIMESTAMP("Process Pre Opaque Compositor Effects");
		_process_compositor_effects(RSE::COMPOSITOR_EFFECT_CALLBACK_TYPE_PRE_OPAQUE, p_render_data);
	}

	// The trace's uniform set is made last, with its output textures: the sky setup above can create the radiance texture,
	// and freeing the previous one freed a set made with it ("uniform_set is null" on the first frames).
	{
		raytracing->rt_ensure_textures(rb.ptr());
		// Where raster doesn't draw the sky it clears to clear_color: the camera rays that miss show it (black for
		// BG_SKY in a transparent viewport and for BG_CAMERA_FEED; unused where the background is kept).
		const bool background_is_color = !draw_sky;
		rt_uniform_set = raytracing->update_uniform_set(rt_state, p_render_data, rt_flags, background_is_color, clear_color, background_is_color && reflection_from_background);
	}

	// Without a uniform set (a buffer it needs could not be made), nothing is traced either: RenderingDevice only validates
	// sets in debug builds.
	if (!rt_uniform_set.is_valid()) {
		_render_last_image(p_render_data, rb_data, p_default_bg_color);
		return;
	}

	// Execute raytracing (replaces the opaque + motion vector pass).
	{
		RD::get_singleton()->draw_command_begin_label("Raytracing");
		RENDER_TIMESTAMP("TLAS Build");

		RENDER_TIMESTAMP("Pathtracer");

		// rt_flags was computed at TLAS-build time above and matches what
		// update_uniform_set and rt_pipeline used, so pipeline + uniform set stay in sync.
		// One list per dependent dispatch: the render graph orders lists by the resources they use (here the front layer
		// pass reads what the camera's dispatch wrote), not the dispatches inside one list.
		auto begin_raytracing_list = [&]() -> RD::RaytracingListID {
			RD::RaytracingListID list = RD::get_singleton()->raytracing_list_begin();
			RD::get_singleton()->raytracing_list_bind_raytracing_pipeline(list, rt_pipeline);
			RD::get_singleton()->raytracing_list_bind_uniform_set(list, rt_uniform_set, 0);

			// Bindless set 1 can be unset when no bindless textures are live
			RID bindless_set = raytracing->get_bindless_uniform_set();
			if (bindless_set.is_valid()) {
				RD::get_singleton()->raytracing_list_bind_uniform_set(list, bindless_set, 1);
			}
			RID bindless_array_set = raytracing->get_bindless_array_uniform_set();
			if (bindless_array_set.is_valid()) {
				RD::get_singleton()->raytracing_list_bind_uniform_set(list, bindless_array_set, 2);
			}

			// Make sure BDA referenced buffers are registered as dependencies -- these cannot be inferred by the draw graph.
			raytracing->register_raytracing_buffer_dependencies(list);
			return list;
		};
		const RID hit_sbt = raytracing->get_shader()->get_hit_sbt(rt_flags);

		// Raytracing dispatches at internal (pre-upscale) size
		Size2i rt_size = rb->get_internal_size();
		RD::RaytracingListID raytracing_list = begin_raytracing_list();
		bool traced = RD::get_singleton()->raytracing_list_trace_rays(raytracing_list, SceneShaderRaytracing::RAYGEN_CAMERA, hit_sbt, rt_size.width, rt_size.height, 1) == OK;
		// One ray per x, one probe per y. Both dispatches read the same scene and have independent outputs.
		const bool probes_traced = traced && probe_dispatch_count > 0 && RD::get_singleton()->raytracing_list_trace_rays(raytracing_list, SceneShaderRaytracing::RAYGEN_PROBE, hit_sbt, RendererRD::PTProbes::RAYS, probe_dispatch_count, 1) == OK;
		RD::get_singleton()->raytracing_list_end();
		// The front layer pass, from where the camera rays stopped (scene_raytracing_raygen.glsl, RT_FRONT_LAYER_PASS). Without
		// such surfaces nothing writes nor reads the front layer (front_layer_reflection, the same count).
		if (traced && SceneShaderRaytracing::has_front_layer_pass(rt_flags) && raytracing->get_front_layer_instance_count() > 0) {
			RD::get_singleton()->draw_command_begin_label("Front Layer");
			raytracing_list = begin_raytracing_list();
			traced = RD::get_singleton()->raytracing_list_trace_rays(raytracing_list, SceneShaderRaytracing::RAYGEN_FRONT_LAYER, hit_sbt, rt_size.width, rt_size.height, 1) == OK;
			RD::get_singleton()->raytracing_list_end();
			RD::get_singleton()->draw_command_end_label();
		}
		if (probes_traced) {
			pt_probes->reduce(probe_dispatch_count);
		}

		RD::get_singleton()->draw_command_end_label();

		// A refused dispatch wrote nothing: its images hold an earlier frame's, or nothing yet.
		if (!traced) {
			ERR_PRINT_ONCE("The path tracer's rays were refused: no ray is traced until they are accepted.");
			_render_last_image(p_render_data, rb_data, p_default_bg_color);
			return;
		}

		// Copy RT depth (R32F storage image) to D32F depth buffer after tracing.
		if (rb_data.is_valid() && raytracing->rt_has_depth_texture(rb.ptr())) {
			RENDER_TIMESTAMP("Copy RT Depth (R32F -> D32F)");
			RD::get_singleton()->draw_command_begin_label("Copy RT Depth");
			copy_effects->copy_r32f_to_depth_fb(raytracing->rt_get_depth_texture(rb.ptr()), rb_data->get_depth_fb(), Rect2i(0, 0, rb->get_internal_size().x, rb->get_internal_size().y));
			RD::get_singleton()->draw_command_end_label();
		}

		// With NRD the raygen left each lobe's light of the primary surfaces apart: denoised by NRD's ReBLUR (where the engine
		// was built with it), then back onto the output before the fog, which lies in front of them.
		if ((rt_flags & SceneShaderRaytracing::RT_FLAG_NRD_ENABLED) && raytracing->nrd_has_buffers(rb.ptr())) {
			// Whether SIGMA denoised the sun's shadow, which the composite then adds; the raygen picks a sun only when SIGMA
			// is available (NRDDenoiser::is_sigma_available()).
			bool nrd_sun = false;
			if (RendererRD::NRDDenoiser::is_available()) {
				if (!nrd_denoiser) {
					nrd_denoiser = memnew(RendererRD::NRDDenoiser);
				}
				RendererRD::NRDDenoiser::Parameters params;
				params.diffuse = raytracing->nrd_get_texture(rb.ptr(), RB_TEX_NRD_DIFFUSE);
				params.specular = raytracing->nrd_get_texture(rb.ptr(), RB_TEX_NRD_SPECULAR);
				params.normal_roughness = raytracing->nrd_get_texture(rb.ptr(), RB_TEX_NRD_NORMAL_ROUGHNESS);
				params.view_z = raytracing->nrd_get_texture(rb.ptr(), RB_TEX_NRD_VIEW_Z);
				params.motion_vectors = rb->get_velocity_buffer(false);
				params.size = rb->get_internal_size();
				params.projection = p_render_data->scene_data->cam_projection;
				params.prev_projection = p_render_data->scene_data->prev_cam_projection;
				params.cam_transform = p_render_data->scene_data->cam_transform;
				params.prev_cam_transform = p_render_data->scene_data->prev_cam_transform;
				// In pixels, as the temporal upscalers take it (_render_3d_upscaling()).
				params.jitter = p_render_data->scene_data->taa_jitter * Vector2(params.size) * 0.5f;
				params.prev_jitter = p_render_data->scene_data->prev_taa_jitter * Vector2(params.size) * 0.5f;
				params.reset = rb->get_temporal_history_reset();
				// The sun the raygen lit apart (RenderRaytracing::update_uniform_set()), whose shadow SIGMA denoises.
				if (raytracing->nrd_get_sigma_sun(p_render_data, params.sun_direction, params.sun_tan_angular_radius)) {
					params.sun = raytracing->nrd_get_texture(rb.ptr(), RB_TEX_NRD_SUN);
				}
				// The direct light signal the raygen wrote (rendering/pathtracing/nrd_direct_light_denoising).
				if (raytracing->nrd_get_direct_light(p_render_data)) {
					params.direct = raytracing->nrd_get_texture(rb.ptr(), RB_TEX_NRD_DIRECT);
				}

				RENDER_TIMESTAMP("NRD");
				RD::get_singleton()->draw_command_begin_label("NRD");
				nrd_sun = nrd_denoiser->denoise(rb.ptr(), params);
				RD::get_singleton()->draw_command_end_label();
			}

			RENDER_TIMESTAMP("NRD Composite");
			RD::get_singleton()->draw_command_begin_label("NRD Composite");
			raytracing->nrd_composite(rb.ptr(), raytracing->nrd_get_texture(rb.ptr(), RB_TEX_NRD_DIFFUSE), raytracing->nrd_get_texture(rb.ptr(), RB_TEX_NRD_SPECULAR), nrd_sun, raytracing->nrd_get_direct_light(p_render_data));
			RD::get_singleton()->draw_command_end_label();
		}

		// As the raster's opaque pass (RenderForwardClustered::_render_scene()): with a temporal upscaler, opaque surfaces
		// leave an alpha of 0, because the color's alpha is then the reactive mask of FSR2 and FSR 3.1
		// (get_internal_texture_reactive()), which only the transparent pass should fill. The raygen writes 1: every
		// pixel was reactive, so FSR kept no history anywhere and showed each jittered frame as it came. DLSS reads no
		// reactive mask, and in a transparent viewport it upscales that alpha as the coverage.
		const bool apply_alpha_multiplier = using_upscaling && !(scale_type == SCALE_3D_DLSS && p_render_data->transparent_bg);
		raytracing->copy_output_texture(p_render_data, keep_background, apply_alpha_multiplier, fog_use_legacy_blending_get());
	}

	// The pathtracing_rasterized cards are drawn next, where raster's opaque pass draws them (RenderForwardClustered::
	// _render_scene(), "Render Opaque Pass", before the sky, the MSAA resolve and the screen and depth copies), with the
	// transparent pass' sets, made here. Drawn after the copies, the DEPTH_TEXTURE and SCREEN_TEXTURE readers of the
	// transparent pass (a pool, a ground effect drawn from the depth, a refracting pane) saw what is behind them.
	// The sets bind the copies' textures: those are made first.
	if (using_upscaling) {
		// Make sure the upscaled texture is initialized, but not necessarily filled, before running screen copies
		// so it properly detect if a dedicated copy texture should be used.
		rb->ensure_upscaled();
	}
	if (scene_state.used_screen_texture || global_surface_data.screen_texture_used) {
		_render_buffers_ensure_screen_texture(p_render_data);
	}
	if (scene_state.used_depth_texture || global_surface_data.depth_texture_used) {
		_render_buffers_ensure_depth_texture(p_render_data);
	}

	// The path traced reflections of the transparent surfaces, in place of their probes and sky where they match: read by
	// _setup_environment() (the scene data's flag) and by the transparent pass' sets, until the last of them is made.
	front_layer_reflection = (raytracing && SceneShaderRaytracing::has_front_layer_pass(rt_flags) && raytracing->get_front_layer_instance_count() > 0) ? raytracing->rt_get_front_layer_texture(rb.ptr()) : RID();

	// render_mode draw_after_upscaler: as raster, such surfaces are drawn after the temporal resolve (after DLSS-RR, or NRD
	// and the upscaler). Never traced (unshaded, no depth test: rt_never_traced()), they are among the transparent list's
	// lit surfaces, never the cards (pathtracing_rasterized) nor RR's layer (_rr_transparency_layer_shader()).
	const bool after_temporal_resolve_surfaces = _prepare_after_temporal_resolve(p_render_data, rb_data.is_valid() && (using_upscaling || using_taa), rasterized_count);

	const uint32_t transparent_pass_uniform_buffer_index = _setup_environment(p_render_data, false, screen_size, screen_size, p_default_bg_color, false);

	RID rt_shadow_texture_set;
	if (rt_shadows && scene_shader.is_rt_shadows_shader_group_enabled() && rt_state->geometry_buffer.is_valid() && rt_state->material_buffer.is_valid()) {
		rt_shadow_texture_set = raytracing->get_fragment_texture_set(scene_shader.default_shader_rt_shadows_rd, RT_SHADOW_TEXTURES_UNIFORM_SET);
	}
	const bool use_rt_shadows = rt_shadow_texture_set.is_valid();
	// The transparent pass' render pass set (rp_uniform_set) and the cards' depth pass' own (depth_uniform_set, as raster's
	// depth pre-pass builds it: its shaders bind other formats). Made here for the rasterized cards, drawn before the screen
	// and depth copies, and made again right before the transparent pass, where raster makes its own: after the copies and
	// the post-opaque, post-sky and pre-transparent compositor effects. A set is freed with any resource it holds, and
	// that window can free one (godot3d at load: "Parameter uniform_set is null" for the whole transparent pass).
	// UniformSetCacheRD returns the same set when nothing changed.
	RID rp_uniform_set;
	RID depth_uniform_set;
	auto setup_transparent_pass_sets = [&]() {
		if (use_rt_shadows) {
			rt_shadow_tlas = rt_state->tlas;
			rt_shadow_geometry_buffer = rt_state->geometry_buffer;
			rt_shadow_material_buffer = rt_state->material_buffer;
		}
		const bool is_multiview = rb->get_view_count() > 1;
		rp_uniform_set = _setup_render_pass_uniform_set(RENDER_LIST_ALPHA, p_render_data, is_multiview, radiance_texture, samplers, transparent_pass_uniform_buffer_index, true);
		rt_shadow_tlas = RID();
		rt_shadow_geometry_buffer = RID();
		rt_shadow_material_buffer = RID();
		depth_uniform_set = rasterized_count > 0 ? _setup_render_pass_uniform_set(RENDER_LIST_ALPHA, nullptr, is_multiview, RID(), samplers, transparent_pass_uniform_buffer_index) : RID();
	};
	setup_transparent_pass_sets();

	uint32_t transparent_color_pass_flags = (color_pass_flags | uint32_t(COLOR_PASS_FLAG_TRANSPARENT)) & ~uint32_t(COLOR_PASS_FLAG_SEPARATE_SPECULAR);
	// Motion vectors should not be overwritten by transparent objects.
	transparent_color_pass_flags &= ~uint32_t(COLOR_PASS_FLAG_MOTION_VECTORS);
	if (use_rt_shadows) {
		transparent_color_pass_flags |= COLOR_PASS_FLAG_RT_SHADOWS;
	}
	// The alpha test reads the vertices through their addresses.
	thread_local LocalVector<RID> rt_shadow_buffers;
	rt_shadow_buffers.clear();
	if (use_rt_shadows) {
		raytracing->get_buffers_read_by_address(rt_shadow_buffers);
	}
	const LocalVector<RID> *rt_shadow_buffer_dependencies = use_rt_shadows ? &rt_shadow_buffers : nullptr;

	if (rasterized_count > 0 && rb_data.is_valid()) {
		RENDER_TIMESTAMP("Render Rasterized Cards");
		RD::get_singleton()->draw_command_begin_label("Render Rasterized Cards");

		// Their depth first, cut out as raster's depth pass does: the camera rays left them out, so the depth buffer has what
		// is behind them. Their color then passes the depth test where it is theirs; the sky and the transparent pass (the
		// DLSS-RR transparency layer: a portal's glow) stay behind them.
		RenderListParameters depth_params(render_list[RENDER_LIST_ALPHA].elements.ptr(), render_list[RENDER_LIST_ALPHA].element_info.ptr(), rasterized_count, reverse_cull, PASS_MODE_DEPTH, 0, rb_data.is_null(), p_render_data->directional_light_soft_shadows, depth_uniform_set, false, Vector2(), p_render_data->scene_data->lod_distance_multiplier, p_render_data->scene_data->screen_mesh_lod_threshold, p_render_data->scene_data->view_count, 0, base_specialization);
		_render_list_with_draw_list(&depth_params, rb_data->get_depth_fb(), RD::DRAW_DEFAULT_ALL, Vector<Color>(), 0.0f, 0u, p_render_data->render_region);

		// Their color as the opaque pass draws it: opaque and cut-out cards, with their motion vectors into the velocity
		// buffer the path tracer wrote. Without them, RR took the motion of what is behind a card for the card's
		// own and, under parallax (the camera moving sideways), blended it with that background.
		const uint32_t rasterized_color_pass_flags = transparent_color_pass_flags | (color_pass_flags & uint32_t(COLOR_PASS_FLAG_MOTION_VECTORS));
		// Every color pass drawn over the traced image writes texture streaming feedback (the last argument), as raster's
		// opaque and transparent passes do: a texture seen only through them stayed at its first resident level (godot3d's
		// tree cards). A path traced view is never a reflection probe, the one view raster leaves without feedback.
		RenderListParameters rasterized_params(render_list[RENDER_LIST_ALPHA].elements.ptr(), render_list[RENDER_LIST_ALPHA].element_info.ptr(), rasterized_count, reverse_cull, PASS_MODE_COLOR, rasterized_color_pass_flags, rb_data.is_null(), p_render_data->directional_light_soft_shadows, rp_uniform_set, get_debug_draw_mode() == RSE::VIEWPORT_DEBUG_DRAW_WIREFRAME, Vector2(), p_render_data->scene_data->lod_distance_multiplier, p_render_data->scene_data->screen_mesh_lod_threshold, p_render_data->scene_data->view_count, 0, base_specialization, true);
		rasterized_params.rt_shadow_texture_uniform_set = rt_shadow_texture_set;
		rasterized_params.buffer_dependencies = rt_shadow_buffer_dependencies;
		// Under an upscaler that reads the color's alpha as its reactive mask (FSR2, FSR 3.1: every temporal one but DLSS),
		// opaque surfaces stay out of it: raster's opaque pass writes them an alpha of 0 (pass_alpha_multiplier), the traced
		// image too (copy_output_texture()). The cards are opaque and cut-out surfaces, but drawn with the transparent pass'
		// pipelines and scene data (alpha multiplier 1, mix blending, where an alpha of 0 would also hide their color): they
		// write no alpha, and keep the 0 the traced image left under them. Their alpha of 1 made every enemy sprite reactive
		// under FSR (no history: it buzzed, not under DLSS). The same condition as the transparent pass' no_reactive_alpha.
		rasterized_params.no_reactive_alpha = using_upscaling && scale_type != SCALE_3D_DLSS;
		rasterized_params.no_reactive_alpha_all = true;
		_render_list_with_draw_list(&rasterized_params, rb_data->get_color_pass_fb(rasterized_color_pass_flags), RD::DRAW_DEFAULT_ALL, Vector<Color>(), 0.0f, 0u, p_render_data->render_region);

		RD::get_singleton()->draw_command_end_label();
	}

	// The sky where the camera rays missed (their depth is the far plane), drawn as raster draws it: the miss shader only
	// reads the radiance octmap, far too coarse for a background (a sky shader's stars become a grid of blotches).
	if (draw_sky || draw_sky_fog_only) {
		RENDER_TIMESTAMP("Render Sky");

		RD::get_singleton()->draw_command_begin_label("Draw Sky");
		RD::DrawListID draw_list = RD::get_singleton()->draw_list_begin(color_only_framebuffer, RD::DRAW_DEFAULT_ALL, Vector<Color>(), 1.0f, 0u, p_render_data->render_region);

		sky.draw_sky(draw_list, rb, p_render_data->environment, color_only_framebuffer, time, sky_luminance_multiplier, sky_brightness_multiplier);

		RD::get_singleton()->draw_list_end();
		RD::get_singleton()->draw_command_end_label();
	}

	// Where raster resolves its MSAA depth (after the sky, which is drawn before the post-opaque effects here): from then
	// on the depth texture holds the traced depth and the cards', as it does without MSAA.
	if (copy_single_sample_depth) {
		RENDER_TIMESTAMP("Copy Single-Sample Depth");
		copy_depth_to_texture();
	}

	{
		RENDER_TIMESTAMP("Process Post Opaque Compositor Effects");
		_process_compositor_effects(RSE::COMPOSITOR_EFFECT_CALLBACK_TYPE_POST_OPAQUE, p_render_data);
	}

	{
		RENDER_TIMESTAMP("Process Post Sky Compositor Effects");
		// Don't need to check for depth or color resolve here, we've already triggered it.
		_process_compositor_effects(RSE::COMPOSITOR_EFFECT_CALLBACK_TYPE_POST_SKY, p_render_data);
	}

	// Their textures were made before the rasterized cards, which the copies now hold.
	if (scene_state.used_screen_texture) {
		RENDER_TIMESTAMP("Copy Screen Texture");
		// Copy screen texture to backbuffer so we can read from it
		_render_buffers_copy_screen_texture(p_render_data);
	}

	if (scene_state.used_depth_texture) {
		RENDER_TIMESTAMP("Copy Depth Texture");
		// Copy depth texture to backbuffer so we can read from it
		_render_buffers_copy_depth_texture(p_render_data);
	}

	{
		RENDER_TIMESTAMP("Process Pre Transparent Compositor Effects");
		_process_compositor_effects(RSE::COMPOSITOR_EFFECT_CALLBACK_TYPE_PRE_TRANSPARENT, p_render_data);
	}

	// DLSS RR's color before transparency guide: what the transparent pass is about to draw over. And its diffuse albedo
	// where the camera rays missed: the background as drawn.
	if (raytracing && raytracing->dlss_rr_has_buffers(rb.ptr())) {
		raytracing->dlss_rr_write_transparency_guide(p_render_data);
	}

	// Where raster makes the transparent pass' set (see setup_transparent_pass_sets()).
	setup_transparent_pass_sets();
	const RID traced_front_layer = front_layer_reflection;
	front_layer_reflection = RID();

	RID rr_transparency_layer;
	{
		RENDER_TIMESTAMP("Render 3D Transparent Pass");

		RD::get_singleton()->draw_command_begin_label("Render 3D Transparent Pass");

		{
			RID alpha_framebuffer = rb_data->get_color_pass_fb(transparent_color_pass_flags);
			const uint32_t alpha_count = render_list[RENDER_LIST_ALPHA].elements.size();
			const uint32_t lit_count = MIN(rr_layer_from, alpha_count);
			const uint32_t raster_lit_count = MIN(peel_from, lit_count);
			// The lit transparent surfaces, after the rasterized cards (drawn before the sky).
			RenderListParameters render_list_params(render_list[RENDER_LIST_ALPHA].elements.ptr() + rasterized_count, render_list[RENDER_LIST_ALPHA].element_info.ptr() + rasterized_count, raster_lit_count - rasterized_count, reverse_cull, PASS_MODE_COLOR, transparent_color_pass_flags, rb_data.is_null(), p_render_data->directional_light_soft_shadows, rp_uniform_set, get_debug_draw_mode() == RSE::VIEWPORT_DEBUG_DRAW_WIREFRAME, Vector2(), p_render_data->scene_data->lod_distance_multiplier, p_render_data->scene_data->screen_mesh_lod_threshold, p_render_data->scene_data->view_count, rasterized_count, base_specialization, true);
			render_list_params.rt_shadow_texture_uniform_set = rt_shadow_texture_set;
			render_list_params.buffer_dependencies = rt_shadow_buffer_dependencies;
			// As raster's transparent pass: under an upscaler that reads the color's alpha as its reactive mask (every
			// temporal one but DLSS), the materials with render_mode reactive_mask_disabled stay out of it. Path traced,
			// that matters more: a transparent surface's traced reflection is one path per pixel, which only the
			// upscaler's history averages (PT-UPSCALER-REACTIVE-ALPHA-FIXES.md).
			render_list_params.no_reactive_alpha = using_upscaling && scale_type != SCALE_3D_DLSS;
			render_list_params.exclude_after_upscaler = after_temporal_resolve_surfaces;
			if (after_temporal_resolve_surfaces) {
				// The whole transparent list, as its instance data was filled; drawn from the first lit surface on.
				after_temporal_resolve.params = RenderListParameters(render_list[RENDER_LIST_ALPHA].elements.ptr(), render_list[RENDER_LIST_ALPHA].element_info.ptr(), alpha_count, reverse_cull, PASS_MODE_COLOR, COLOR_PASS_FLAG_TRANSPARENT, rb_data.is_null(), p_render_data->directional_light_soft_shadows, RID(), get_debug_draw_mode() == RSE::VIEWPORT_DEBUG_DRAW_WIREFRAME, Vector2(), p_render_data->scene_data->lod_distance_multiplier, p_render_data->scene_data->screen_mesh_lod_threshold, p_render_data->scene_data->view_count, 0, base_specialization, true);
			}
			if (rasterized_count > 0) {
				// DLSS-RR's guides where the cards are: the path tracer wrote those of what is behind them, and RR took a card
				// for that background's lighting. Their material pass (as SDFGI's: albedo, view normal, roughness, metallic,
				// view depth) keeps the nearest card, cut out, in a depth buffer of its own: it must not write the scene's.
				// PTRasterizedGuides then writes what the raygen would, where that card's depth is the scene's (their depth pass,
				// before the sky). After dlss_rr_write_transparency_guide(), which writes the
				// background's albedo from the color where the camera rays missed: a card in front of the sky is drawn there.
				if (raytracing && raytracing->dlss_rr_has_buffers(rb.ptr()) && _rr_rasterized_guides_enabled()) {
					RENDER_TIMESTAMP("Rasterized Cards RR Guides");
					// The material pass' group. RR's buffers follow the Environment, not the viewport's scaling: on the first
					// frame of a map, before DLSS, the group could be off and the pipeline fell on a placeholder ("Pre-raster
					// shader is not provided", once). On demand: a card the precompilation did not see asks at its first draw.
					scene_shader.enable_advanced_shader_groups(SceneShaderForwardClustered::ADVANCED_FEATURE_MATERIAL, p_render_data->scene_data->view_count > 1);
					// Formats and usage shared with the pipeline compilation (_mesh_compile_pipelines_for_surface()).
					const StringName material_names[PT_RR_MATERIAL_ATTACHMENT_COUNT] = { SNAME("rasterized_albedo"), SNAME("rasterized_normal"), SNAME("rasterized_orm"), SNAME("rasterized_emission"), SNAME("rasterized_view_depth"), SNAME("rasterized_depth") };
					RID material_textures[PT_RR_MATERIAL_ATTACHMENT_COUNT];
					for (int i = 0; i < PT_RR_MATERIAL_ATTACHMENT_COUNT; i++) {
						if (!rb->has_texture(RB_SCOPE_DLSS_RR, material_names[i])) {
							rb->create_texture(RB_SCOPE_DLSS_RR, material_names[i], pt_rr_material_formats[i], _pt_rr_material_usage_bits(i), RD::TEXTURE_SAMPLES_1);
						}
						material_textures[i] = rb->get_texture(RB_SCOPE_DLSS_RR, material_names[i]);
					}
					const RID material_framebuffer = FramebufferCacheRD::get_singleton()->get_cache_multiview(1, material_textures[0], material_textures[1], material_textures[2], material_textures[3], material_textures[4], material_textures[5]);
					RenderListParameters material_params(render_list[RENDER_LIST_ALPHA].elements.ptr(), render_list[RENDER_LIST_ALPHA].element_info.ptr(), rasterized_count, reverse_cull, PASS_MODE_DEPTH_MATERIAL, 0, rb_data.is_null(), p_render_data->directional_light_soft_shadows, depth_uniform_set, false, Vector2(), p_render_data->scene_data->lod_distance_multiplier, p_render_data->scene_data->screen_mesh_lod_threshold, p_render_data->scene_data->view_count, 0, base_specialization);
					const Vector<Color> material_clear = { Color(0, 0, 0, 0), Color(0, 0, 0, 0), Color(0, 0, 0, 0), Color(0, 0, 0, 0), Color(0, 0, 0, 0) };
					_render_list_with_draw_list(&material_params, material_framebuffer, RD::DRAW_CLEAR_ALL, material_clear, 0.0f, 0u, p_render_data->render_region);

					if (!rasterized_guides) {
						rasterized_guides = memnew(RendererRD::PTRasterizedGuides);
					}
					RendererRD::PTRasterizedGuides::Guides guides;
					guides.diffuse_albedo = raytracing->dlss_rr_get_diffuse_albedo(rb.ptr());
					guides.specular_albedo = raytracing->dlss_rr_get_specular_albedo(rb.ptr());
					guides.normal_roughness = raytracing->dlss_rr_get_normal_roughness(rb.ptr());
					guides.specular_hit_dist = raytracing->dlss_rr_get_specular_hit_dist(rb.ptr());
					guides.depth = raytracing->dlss_rr_get_depth(rb.ptr());
					if (rr_specular_motion_vectors_traced) {
						guides.velocity = rb->get_velocity_buffer(false);
						guides.specular_motion_vectors = raytracing->dlss_rr_get_specular_motion_vectors(rb.ptr());
					}
					// The projection the depth buffer was rendered with: reversed Z in [0, 1] (RenderSceneDataRD::update_ubo()).
					Projection depth_correction;
					depth_correction.set_depth_correction(p_render_data->scene_data->flip_y);
					rasterized_guides->process(material_textures[0], material_textures[1], material_textures[2], material_textures[4], rb->get_depth_texture(), guides, rb->get_internal_size(), depth_correction * p_render_data->scene_data->cam_projection, p_render_data->scene_data->cam_transform);
				}
			}
			if (raster_lit_count > rasterized_count) {
				_render_list_with_draw_list(&render_list_params, alpha_framebuffer, RD::DRAW_DEFAULT_ALL, Vector<Color>(), 0.0f, 0u, p_render_data->render_region);
				// DLSS-RR Programming Guide 4.1.11: include problematic transparencies in Color Before Transparency.
				// A window otherwise preserves bright indirect samples as if they were particles. Update only traced
				// pixels, before the separate transparency layer. Peeled surfaces already went into the first snapshot.
				if (traced_front_layer.is_valid() && (rt_flags & SceneShaderRaytracing::RT_FLAG_DLSS_RR_ENABLED)) {
					raytracing->dlss_rr_write_transparency_guide(p_render_data, traced_front_layer);
				}
			}
			// rendering/pathtracing/max_transparency_layers: the camera rays peeled these surfaces into the traced image, but
			// for those the TLAS left out (a hit group still compiling, a shader no hit group can run), drawn here in their
			// order, after the others.
			const bool view_peeled = rt_state && (rt_flags & SceneShaderRaytracing::RT_FLAG_TRANSPARENCY_PEELING);
			const LocalVector<GeometryInstanceSurfaceDataCache *> &alpha_elements = render_list[RENDER_LIST_ALPHA].elements;
			for (uint32_t from = raster_lit_count; from < lit_count;) {
				if (view_peeled && raytracing->peeled_in_last_build(alpha_elements[from])) {
					from++;
					continue;
				}
				uint32_t to = from + 1;
				while (to < lit_count && !(view_peeled && raytracing->peeled_in_last_build(alpha_elements[to]))) {
					to++;
				}
				RenderListParameters unpeeled_params(render_list[RENDER_LIST_ALPHA].elements.ptr() + from, render_list[RENDER_LIST_ALPHA].element_info.ptr() + from, to - from, reverse_cull, PASS_MODE_COLOR, transparent_color_pass_flags, rb_data.is_null(), p_render_data->directional_light_soft_shadows, rp_uniform_set, get_debug_draw_mode() == RSE::VIEWPORT_DEBUG_DRAW_WIREFRAME, Vector2(), p_render_data->scene_data->lod_distance_multiplier, p_render_data->scene_data->screen_mesh_lod_threshold, p_render_data->scene_data->view_count, from, base_specialization, true);
				unpeeled_params.rt_shadow_texture_uniform_set = rt_shadow_texture_set;
				unpeeled_params.no_reactive_alpha = render_list_params.no_reactive_alpha;
				unpeeled_params.exclude_after_upscaler = after_temporal_resolve_surfaces;
				unpeeled_params.buffer_dependencies = render_list_params.buffer_dependencies;
				_render_list_with_draw_list(&unpeeled_params, alpha_framebuffer, RD::DRAW_DEFAULT_ALL, Vector<Color>(), 0.0f, 0u, p_render_data->render_region);
				from = to;
			}

			if (rr_layer_from != UINT32_MAX) {
				// The effects, into a target cleared to transparent with the same format as the color, tested against the
				// same depth: the pipelines are the color pass' own. Mix and premultiplied alpha leave premultiplied color
				// in RGB and the coverage in alpha, the layer DLSS-RR composites over its denoised output.
				if (!rb->has_texture(RB_SCOPE_DLSS_RR, SNAME("transparency_layer"))) {
					rb->create_texture(RB_SCOPE_DLSS_RR, SNAME("transparency_layer"), rb->get_base_data_format(), PT_RR_TRANSPARENCY_LAYER_USAGE_BITS, RD::TEXTURE_SAMPLES_1);
				}
				rr_transparency_layer = rb->get_texture(RB_SCOPE_DLSS_RR, SNAME("transparency_layer"));
				RID layer_framebuffer;
				const RID layer_depth = copy_single_sample_depth ? rb_data->get_single_sample_depth() : rb->get_depth_texture();
				if (rb->has_texture(RB_SCOPE_VRS, RB_TEXTURE)) {
					layer_framebuffer = FramebufferCacheRD::get_singleton()->get_cache_multiview(1, rr_transparency_layer, RID(), RID(), layer_depth, rb->get_texture(RB_SCOPE_VRS, RB_TEXTURE));
				} else {
					layer_framebuffer = FramebufferCacheRD::get_singleton()->get_cache_multiview(1, rr_transparency_layer, RID(), RID(), layer_depth);
				}
				RenderListParameters layer_params(render_list[RENDER_LIST_ALPHA].elements.ptr() + lit_count, render_list[RENDER_LIST_ALPHA].element_info.ptr() + lit_count, alpha_count - lit_count, reverse_cull, PASS_MODE_COLOR, transparent_color_pass_flags, rb_data.is_null(), p_render_data->directional_light_soft_shadows, rp_uniform_set, get_debug_draw_mode() == RSE::VIEWPORT_DEBUG_DRAW_WIREFRAME, Vector2(), p_render_data->scene_data->lod_distance_multiplier, p_render_data->scene_data->screen_mesh_lod_threshold, p_render_data->scene_data->view_count, lit_count, base_specialization, true);
				layer_params.rt_shadow_texture_uniform_set = rt_shadow_texture_set;
				layer_params.buffer_dependencies = render_list_params.buffer_dependencies;
				// Pipelines of their own, where additive blending writes no alpha (PipelineKey::rr_transparency_layer).
				layer_params.rr_transparency_layer = true;
				layer_params.exclude_after_upscaler = after_temporal_resolve_surfaces;
				const Vector<Color> transparent_black = { Color(0, 0, 0, 0) };
				_render_list_with_draw_list(&layer_params, layer_framebuffer, RD::DRAW_CLEAR_COLOR_0, transparent_black, 0.0f, 0u, p_render_data->render_region);

				// RR composites the layer over its output and keeps the result in its history: a NaN or Inf an effect's
				// shader computes there became a black area that spread as the camera moved (godot3d's fights with
				// skeleton archers and mages). In the noisy color the same texel stays a local black spot. An invalid
				// texel adds and covers nothing, so it is cleared to 0 in the copy RR reads.
				if (!rb->has_texture(RB_SCOPE_DLSS_RR, SNAME("transparency_layer_finite"))) {
					rb->create_texture(RB_SCOPE_DLSS_RR, SNAME("transparency_layer_finite"), rb->get_base_data_format(), RD::TEXTURE_USAGE_STORAGE_BIT | RD::TEXTURE_USAGE_SAMPLING_BIT | RD::TEXTURE_USAGE_CAN_COPY_FROM_BIT, RD::TEXTURE_SAMPLES_1);
				}
				const RID layer_drawn = rr_transparency_layer;
				rr_transparency_layer = rb->get_texture(RB_SCOPE_DLSS_RR, SNAME("transparency_layer_finite"));
				if (!finite_layer) {
					finite_layer = memnew(RendererRD::FiniteLayer);
				}
				finite_layer->process(layer_drawn, rr_transparency_layer, rb->get_internal_size());
				// A shader computing NaN or Inf is a bug of that shader: say so, with the effects drawn where they were.
				RendererRD::FiniteLayer::Report report;
				if (RendererRD::FiniteLayer::take_report(report)) {
					_warn_non_finite_layer(p_render_data, report, lit_count, alpha_count);
				}
			}

			if (color_pass_flags & COLOR_PASS_FLAG_MOTION_VECTORS) {
				// render_mode transparent_motion_vectors: as raster's pass, over the velocity buffer the path tracer and the
				// rasterized cards wrote, with the transparent pass' flags (the cards' own: they write theirs already, and
				// are left out). Whether the camera rays peeled such a surface or this pass drew it, its motion is the same.
				// RR's transparency layer takes no such surface (_rr_transparency_layer_shader()).
				const uint32_t motion_color_pass_flags = transparent_color_pass_flags | uint32_t(COLOR_PASS_FLAG_MOTION_VECTORS);
				RenderListParameters motion_params(render_list[RENDER_LIST_ALPHA].elements.ptr(), render_list[RENDER_LIST_ALPHA].element_info.ptr(), alpha_count, reverse_cull, PASS_MODE_COLOR, motion_color_pass_flags, rb_data.is_null(), p_render_data->directional_light_soft_shadows, rp_uniform_set, get_debug_draw_mode() == RSE::VIEWPORT_DEBUG_DRAW_WIREFRAME, Vector2(), p_render_data->scene_data->lod_distance_multiplier, p_render_data->scene_data->screen_mesh_lod_threshold, p_render_data->scene_data->view_count, 0, base_specialization);
				motion_params.rt_shadow_texture_uniform_set = rt_shadow_texture_set;
				motion_params.buffer_dependencies = rt_shadow_buffer_dependencies;
				motion_params.exclude_after_upscaler = after_temporal_resolve_surfaces;
				// As its transparent pass: under FSR such surfaces write their reduced reactive value in this pass.
				motion_params.no_reactive_alpha = using_upscaling && scale_type != SCALE_3D_DLSS;
				transparent_motion_drawn = _render_transparent_motion_vectors(motion_params, rasterized_count, alpha_count, rb_data, p_render_data->render_region);
			}
		}

		RD::get_singleton()->draw_command_end_label();
	}

	RENDER_TIMESTAMP("Resolve");

	RD::get_singleton()->draw_command_begin_label("Resolve");

	if (copy_single_sample_depth) {
		// What the transparent surfaces that write depth added, as raster's final resolve.
		copy_depth_to_texture();
	}

	RD::get_singleton()->draw_command_end_label();

	{
		RENDER_TIMESTAMP("Process Post Transparent Compositor Effects");
		_process_compositor_effects(RSE::COMPOSITOR_EFFECT_CALLBACK_TYPE_POST_TRANSPARENT, p_render_data);
	}

	rb->set_depth_reconstruct_requested(using_depth_reconstruct);

	if (using_upscaling || using_taa) {
		DLSSRRGuideBuffers dlss_rr_guides;
		if (raytracing && raytracing->dlss_rr_has_buffers(rb.ptr())) {
			dlss_rr_guides.active = true;
			dlss_rr_guides.diffuse_albedo = raytracing->dlss_rr_get_diffuse_albedo(rb.ptr());
			dlss_rr_guides.specular_albedo = raytracing->dlss_rr_get_specular_albedo(rb.ptr());
			dlss_rr_guides.normal_roughness = raytracing->dlss_rr_get_normal_roughness(rb.ptr());
			dlss_rr_guides.specular_hit_dist = raytracing->dlss_rr_get_specular_hit_dist(rb.ptr());
			if (rr_specular_motion_vectors_traced) {
				dlss_rr_guides.specular_motion_vectors = raytracing->dlss_rr_get_specular_motion_vectors(rb.ptr());
			}
			dlss_rr_guides.color_before_transparency = raytracing->dlss_rr_get_color_before_transparency(rb.ptr());
			dlss_rr_guides.transparency_layer = rr_transparency_layer;
			dlss_rr_guides.depth = raytracing->dlss_rr_get_depth(rb.ptr());
		}
		// The camera raygen writes every velocity, including the sky. Only raster draws or a compositor
		// can replace it with a sentinel that needs camera reprojection before upscaling.
		const bool motion_vectors_complete = rasterized_count == 0 && !transparent_motion_drawn && p_render_data->compositor.is_null() && p_render_data->scene_data->view_count == 1;
		_render_3d_upscaling(p_render_data, scale_type, using_taa, time_step, dlss_rr_guides, motion_vectors_complete);
	}

	if (scale_type != SCALE_3D_DLSS) {
		if (feeds_fsr_frame_generation) {
			_prepare_fsr_frame_generation(p_render_data, time_step, scale_type == SCALE_3D_FSR2 || (scale_type == SCALE_3D_FSR3 && rb->get_upscaler_ready()));
		} else if (RendererRD::FSRFrameGenerationEffect::is_source(rb->get_render_target())) {
			RendererRD::FSRFrameGenerationEffect::stop();
		}
	}

	_debug_draw_cluster(rb);

	RENDER_TIMESTAMP("Tonemap");

	_render_buffers_post_process_and_tonemap(p_render_data);

	if ((rt_flags & SceneShaderRaytracing::RT_FLAG_TIMING_ENABLED) && raytracing->rt_timing_has_texture(rb.ptr())) {
		// Environment.RT_DEBUG_TIMING_HEATMAP over the tone mapped image, as NVIDIA's (49a825dc52
		// render_forward_clustered_pt.cpp:640-651): the denoiser, the exposure and their histories saw the path tracer's own
		// output.
		RendererRD::TextureStorage *texture_storage = RendererRD::TextureStorage::get_singleton();
		const RID render_target = rb->get_render_target();
		copy_effects->copy_timing_heatmap_to_fb(raytracing->rt_timing_get_texture(rb.ptr()),
				texture_storage->render_target_get_rd_framebuffer(render_target),
				Rect2i(Point2i(), texture_storage->render_target_get_size(render_target)),
				GLOBAL_GET("rendering/pathtracing/debug_heatmap_max_ticks"),
				GLOBAL_GET("rendering/pathtracing/debug_heatmap_opacity"),
				texture_storage->render_target_is_using_hdr(render_target));
	}

	_render_buffers_debug_draw(p_render_data);
	rb_data->pt_image_complete = true;
}

void RenderForwardClusteredPT::_render_last_image(const RenderDataRD *p_render_data, const Ref<RenderBufferDataForwardClustered> &p_rb_data, const Color &p_default_bg_color) {
	Ref<RenderSceneBuffersRD> rb = p_render_data->render_buffers;
	p_rb_data->pt_frame_skipped = true;

	if (!p_rb_data->pt_image_complete) {
		// No image since the buffers were made: their content is undefined. The post-processing reads the internal color as
		// long as the upscaler has no output.
		const Color clear_color = p_render_data->transparent_bg ? Color(0, 0, 0, 0) : p_default_bg_color.srgb_to_linear();
		RD::get_singleton()->draw_list_begin(p_rb_data->get_color_only_fb(), RD::DRAW_CLEAR_COLOR_0, Vector<Color>({ clear_color }));
		RD::get_singleton()->draw_list_end();
		rb->set_upscaler_ready(false);
	}

	// No frame is generated between two showings of one image. AMD's FSR frame generation skips a frame nothing was prepared
	// for by itself (FSRFrameGenerationD3D12::before_present()).
	if (dlss_effect && p_rb_data->get_dlss_context()) {
		dlss_effect->pause_frame_generation(p_rb_data->get_dlss_context());
	}

	RENDER_TIMESTAMP("Tonemap");

	after_temporal_resolve.pending = false; // The image has those surfaces.
	_render_buffers_post_process_and_tonemap(p_render_data, false, true);
	_render_buffers_debug_draw(p_render_data);
}

// Raytracing methods

void RenderForwardClusteredPT::_warn_non_finite_layer(const RenderDataRD *p_render_data, const RendererRD::FiniteLayer::Report &p_report, uint32_t p_from, uint32_t p_to) {
	// At most one warning every 2 seconds: a broken effect on screen reports every window.
	static uint64_t last_warning_usec = 0;
	const uint64_t now = OS::get_singleton()->get_ticks_usec();
	if (last_warning_usec != 0 && now - last_warning_usec < 2000000) {
		return;
	}
	last_warning_usec = now;

	// The layer's effects drawn this frame whose screen rectangle meets the report's: the candidates (a report comes a
	// few frames after the texels were found, and an effect lasts longer than that).
	const Ref<RenderSceneBuffersRD> rb = p_render_data->render_buffers;
	const Size2i size = rb->get_internal_size();
	const Projection view_projection = p_render_data->scene_data->cam_projection * Projection(p_render_data->scene_data->cam_transform.affine_inverse());
	Vector<String> candidates;
	for (uint32_t i = p_from; i < p_to && candidates.size() < 8; i++) {
		const GeometryInstanceSurfaceDataCache *surf = render_list[RENDER_LIST_ALPHA].elements[i];
		const AABB &aabb = surf->owner->transformed_aabb;
		Rect2 ndc;
		bool behind = false;
		for (int corner = 0; corner < 8; corner++) {
			const Vector4 clip = view_projection.xform(Vector4(aabb.get_endpoint(corner).x, aabb.get_endpoint(corner).y, aabb.get_endpoint(corner).z, 1.0));
			if (clip.w <= 0.0) {
				behind = true; // Crosses the camera plane: it may cover anything.
				break;
			}
			const Vector2 p(clip.x / clip.w, clip.y / clip.w);
			ndc = corner == 0 ? Rect2(p, Vector2()) : ndc.expand(p);
		}
		bool overlaps = behind;
		if (!behind) {
			// NDC y points up, the layer's rows go down.
			const Rect2i pixels(Point2i(Math::floor((ndc.position.x * 0.5 + 0.5) * size.x), Math::floor((0.5 - (ndc.position.y + ndc.size.y) * 0.5) * size.y)),
					Size2i(Math::ceil(ndc.size.x * 0.5 * size.x) + 1, Math::ceil(ndc.size.y * 0.5 * size.y) + 1));
			overlaps = pixels.intersects(p_report.rect);
		}
		if (overlaps) {
			const String path = surf->shader && !surf->shader->path.is_empty() ? surf->shader->path : String("<built-in or unnamed shader>");
			if (!candidates.has(path)) {
				candidates.push_back(path);
			}
		}
	}
	WARN_PRINT(vformat("Path tracing: %d texel(s) of the DLSS-RR transparency layer were NaN or Inf over the 8 frames to frame %d, in pixels (%d, %d)-(%d, %d) of %dx%d, cleared to 0. A shader computes an invalid value (pow() of a negative number, sqrt() of a negative number, 0/0, ...). Effects drawn there: %s.",
			p_report.count, int64_t(p_report.frame), p_report.rect.position.x, p_report.rect.position.y, p_report.rect.get_end().x - 1, p_report.rect.get_end().y - 1, size.x, size.y,
			candidates.is_empty() ? String("none found this frame") : String(", ").join(candidates)));
}

bool RenderForwardClusteredPT::_rr_transparency_layer_enabled() {
	// GODOT_RR_TRANSPARENCY_LAYER=0: the effects stay in RR's noisy input, as before (comparisons).
	static const bool off = OS::get_singleton()->get_environment("GODOT_RR_TRANSPARENCY_LAYER") == "0";
	return !off;
}

bool RenderForwardClusteredPT::_rr_transparency_layer_surface(const GeometryInstanceSurfaceDataCache *p_surf) {
	return _rr_transparency_layer_shader(p_surf->shader, p_surf->rt_pass_flags & GeometryInstanceSurfaceDataCache::FLAG_PT_RASTERIZED);
}

bool RenderForwardClusteredPT::_rr_rasterized_guides_enabled() {
	// GODOT_RR_RASTERIZED_GUIDES=0: the path tracer's guides stay where the cards are, as before (comparisons).
	static const bool off = OS::get_singleton()->get_environment("GODOT_RR_RASTERIZED_GUIDES") == "0";
	return !off;
}

bool RenderForwardClusteredPT::_transparent_pass_traces_shadows() {
	// GODOT_RT_TRANSPARENT_SHADOWS=0: the shadow maps instead, rendered for every light again (comparisons).
	static const bool off = OS::get_singleton()->get_environment("GODOT_RT_TRANSPARENT_SHADOWS") == "0";
	return RD::get_singleton()->has_feature(RD::SUPPORTS_RAY_QUERY) && !off;
}

void RenderForwardClusteredPT::_add_rt_preload_requirements(RID p_environment, RID p_viewport, const Ref<RenderSceneBuffersRD> &p_buffers, bool p_dlss, GlobalPipelineData &r_requirements) {
	// Only the graphics passes used alongside ray tracing. Do not start a
	// tracer, allocate denoiser buffers or evaluate DLSS on a loading screen.
	const bool path_tracing = _pathtracing_is_wanted(p_environment, p_viewport) && RD::get_singleton()->has_feature(RD::SUPPORTS_RAYTRACING_PIPELINE) &&
			(!raytracing || (raytracing->get_shader() && raytracing->get_shader()->is_usable()));
	const bool rr = path_tracing && (_view_rt_flags(p_environment, p_buffers, p_dlss) & SceneShaderRaytracing::RT_FLAG_DLSS_RR_ENABLED);
	const bool guides = rr && _rr_rasterized_guides_enabled();
	bool shadows = _raster_rt_shadows_wanted(p_environment, p_viewport, p_buffers);
	if (shadows) {
		r_requirements.use_normal_and_roughness = true;
	} else if (path_tracing) {
		// _render_scene() forces single-sample color and depth for the
		// traced view. Leave the live raster requirements at viewport MSAA.
		r_requirements.texture_samples = RD::TEXTURE_SAMPLES_1;
		if (!r_requirements.use_pt_rasterized_cards) {
			scene_shader.enable_advanced_shader_groups(SceneShaderForwardClustered::ADVANCED_FEATURE_LIGHTMAP);
		}
		shadows = _transparent_pass_traces_shadows();
		if (guides && !r_requirements.use_pt_rr_guides) {
			scene_shader.enable_advanced_shader_groups(SceneShaderForwardClustered::ADVANCED_FEATURE_MATERIAL);
		}
	}
	r_requirements.use_pt_rasterized_cards = path_tracing;
	r_requirements.use_pt_rr_guides = guides;
	r_requirements.use_pt_rr_transparency_layer = rr && _rr_transparency_layer_enabled();
	if (shadows && !r_requirements.use_rt_shadows) {
		scene_shader.enable_rt_shadows_shader_group();
		if (r_requirements.use_separate_specular) {
			scene_shader.enable_rt_shadows_separate_specular_shader_group();
		}
	}
	r_requirements.use_rt_shadows = shadows;
}

bool RenderForwardClusteredPT::_pathtracing_is_wanted(RID p_env, RID p_viewport) const {
	// Viewport.use_pathtracing = false: that viewport rasterizes even when its environment path traces. The scene cull asks
	// for every view (pathtracing_is_used(), raster_rt_shadows_is_used()), with whatever environment it found, which may
	// not be one (any more): "Parameter env is null" otherwise.
	return is_environment(p_env) && environment_get_pathtracing_enabled(p_env) &&
			(p_viewport.is_null() || RSG::viewport->viewport_get_use_pathtracing(p_viewport));
}

bool RenderForwardClusteredPT::_raster_rt_shadows_wanted(RID p_env, RID p_viewport, const Ref<RenderSceneBuffersRD> &p_render_buffers) const {
	if (!raster_rt_shadows_enabled || p_render_buffers.is_null() || !p_render_buffers->has_custom_data(RB_SCOPE_FORWARD_CLUSTERED) || p_render_buffers->get_view_count() != 1) {
		return false;
	}
	// The TLAS is the path tracer's (RenderRaytracing, SceneShaderRaytracing's material slots and displacement programs).
	if (!RD::get_singleton()->has_feature(RD::SUPPORTS_RAYTRACING_PIPELINE) || !RD::get_singleton()->has_feature(RD::SUPPORTS_RAY_QUERY)) {
		return false;
	}
	// Viewport.ray_traced_shadows, switched at run time (off for a minimap or an in-world screen).
	if (!raster_rt_shadows_forced && (p_viewport.is_null() || !RSG::viewport->viewport_get_ray_traced_shadows(p_viewport))) {
		return false;
	}
	// A view that wants path tracing traces its shadows with it, or waits for it rasterized as without this.
	return !_pathtracing_is_wanted(p_env, p_viewport);
}

void RenderForwardClusteredPT::prepare_raster_rt_shadows() {
	if (!raster_rt_shadows_enabled) {
		return;
	}
	// Both effects queue their actual compute pipelines on the compilation pool.
	// No view, scene buffers, acceleration structure or draw is required yet.
	if (!raster_shadows) {
		raster_shadows = memnew(RTRasterShadows);
		raster_shadows->initialize();
	}
	// Until its first use the fog must still request shadow maps from the culler.
	if (!fog_shadows && !prepared_fog_shadows && RTFogShadows::is_enabled()) {
		prepared_fog_shadows = memnew(RTFogShadows);
		prepared_fog_shadows->initialize();
	}
	if (!nrd_denoiser && raster_shadows->is_supported() && RendererRD::NRDDenoiser::is_shadow_available()) {
		nrd_denoiser = memnew(RendererRD::NRDDenoiser(true));
	}
	if (!raytracing && !prepared_raytracing && raster_shadows->is_supported() && RD::get_singleton()->has_feature(RD::SUPPORTS_RAYTRACING_PIPELINE)) {
		prepared_raytracing = memnew(RenderRaytracing);
		prepared_raytracing->prepare_compute_pipelines();
	}
}

bool RenderForwardClusteredPT::raster_rt_shadows_is_used(RID p_env, RID p_viewport, const Ref<RenderSceneBuffers> &p_render_buffers) const {
	return _raster_rt_shadows_wanted(p_env, p_viewport, p_render_buffers);
}

bool RenderForwardClusteredPT::raster_rt_fog_traces_shadows() const {
	// From the frame after its shader is made (_raster_rt_fog_shadows()) on, as environment_pathtracing_fog_traces_shadows().
	return fog_shadows && fog_shadows->is_supported() && RTFogShadows::is_enabled();
}

bool RenderForwardClusteredPT::_raster_rt_fog_shadows(const RenderDataRD *p_render_data, RendererRD::Fog::VolumetricFogRayQueryShadows &r_shadows) {
	// The volumetric fog of a view whose mask was traced this frame traces its lights' shadows through the same TLAS, as a
	// path traced view's (rendering/pathtracing/volumetric_fog_shadows): the density pass is recorded after the TLAS build.
	if (!raytracing || !raster_rt_state || !_fog_traces_shadows()) {
		return false;
	}
	// The fog's per-frame sampling of the lights' disks (the path tracer advances it in its trace).
	raster_rt_state->frame_counter++;
	return fog_shadows->prepare(raytracing, raster_rt_state, p_render_data, r_shadows);
}

RID RenderForwardClusteredPT::_render_raster_rt_shadow_mask(RenderDataRD *p_render_data, RID p_normal_roughness) {
	if (!raytracing || !p_render_data->rt_instances) {
		return RID();
	}
	if (!raster_shadows) {
		raster_shadows = memnew(RTRasterShadows);
		raster_shadows->initialize();
	}
	if (!raster_shadows->is_supported()) {
		return raster_shadows->render(raytracing, nullptr, p_render_data, p_normal_roughness, nullptr, raster_rt_shadow_mask_lit);
	}
	// SIGMA denoises soft shadows where NRD is installed with their programs (the path tracer's denoiser, made at its
	// first use).
	if (!nrd_denoiser && RendererRD::NRDDenoiser::is_shadow_available()) {
		nrd_denoiser = memnew(RendererRD::NRDDenoiser);
	}
	RENDER_TIMESTAMP("Build Acceleration Structures");
	// The displacement passes run vertex() with this view's scene data (its camera, time). The raster render's first
	// scene data are not necessarily the view's: when the camera moves, SDFGI's region passes (_update_sdfgi(), at the
	// start of the render) take the first ones, and the grass and leaves whose vertex() reads the camera were displaced
	// for SDFGI's orthographic camera on those frames (their shadows came and went by whole blocks, 2026-12-02).
	const Size2i screen_size = p_render_data->render_buffers->get_internal_size();
	const uint32_t scene_data_index = _setup_environment(p_render_data, false, screen_size, screen_size, Color(), false);
	raytracing->set_displace_scene_data(scene_state.uniform_buffers[scene_data_index]);
	RTViewportState *state = raytracing->build_tlas(p_render_data, SceneShaderRaytracing::RT_FLAG_NONE, true);
	_update_light_shadow_groups(state);
	raytracing->set_displace_scene_data(RID());
	RENDER_TIMESTAMP("Trace Shadows");
	const RID mask = raster_shadows->render(raytracing, state, p_render_data, p_normal_roughness, nrd_denoiser, raster_rt_shadow_mask_lit);
	// Its transparent pass traces the shadows of the same TLAS (_raster_rt_transparent_shadows_setup()).
	raster_rt_state = mask.is_valid() && !raster_rt_shadow_mask_lit ? state : nullptr;
	return mask;
}

RID RenderForwardClusteredPT::_raster_rt_transparent_shadows_setup(const LocalVector<RID> *&r_buffer_dependencies) {
	r_buffer_dependencies = nullptr;
	RTViewportState *state = raster_rt_state;
	if (!raytracing || !state || state->tlas.is_null() || state->geometry_buffer.is_null() || state->material_buffer.is_null() || !scene_shader.is_rt_shadows_shader_group_enabled()) {
		return RID();
	}
	// As the path tracer's transparent pass (_render_scene()): the bindless textures of the alpha test, the TLAS and its
	// buffers in the render pass set (_setup_render_pass_uniform_set()), the buffers the alpha test reads by address.
	const RID texture_set = raytracing->get_fragment_texture_set(scene_shader.default_shader_rt_shadows_rd, RT_SHADOW_TEXTURES_UNIFORM_SET);
	if (texture_set.is_null()) {
		return RID();
	}
	rt_shadow_tlas = state->tlas;
	rt_shadow_geometry_buffer = state->geometry_buffer;
	rt_shadow_material_buffer = state->material_buffer;
	raster_rt_shadow_buffers.clear();
	raytracing->get_buffers_read_by_address(raster_rt_shadow_buffers);
	r_buffer_dependencies = &raster_rt_shadow_buffers;
	return texture_set;
}

bool RenderForwardClusteredPT::pathtracing_is_used(RID p_env, RID p_viewport, const Ref<RenderSceneBuffers> &p_render_buffers) const {
	if (!_pathtracing_is_wanted(p_env, p_viewport)) {
		return false;
	}
	// On a device that cannot path trace: rasterized, as _render_scene() then renders it.
	const Ref<RenderSceneBuffersRD> rb = p_render_buffers;
	if (rb.is_null() || !RD::get_singleton()->has_feature(RD::SUPPORTS_RAYTRACING_PIPELINE)) {
		return false;
	}
	if (raytracing && raytracing->get_shader()) {
		if (!raytracing->get_shader()->is_usable()) {
			return false;
		}
		uint32_t rt_flags = 0;
		if (_view_trace_rt_flags(p_env, rb, rt_flags)) {
			return true;
		}
	}
	// A view drawing its background only while its base builds (before the path tracer's first frame too, which
	// _render_scene() sets up) is culled as a traced one: no shadow map a traced frame would not render.
	return _view_draws_background_only(p_env, rb);
}

bool RenderForwardClusteredPT::_view_draws_background_only(RID p_env, const Ref<RenderSceneBuffersRD> &p_render_buffers) const {
	if (!p_render_buffers->has_custom_data(RB_SCOPE_FORWARD_CLUSTERED)) {
		return false;
	}
	const Ref<RenderBufferDataForwardClustered> rb_data = p_render_buffers->get_custom_data(RB_SCOPE_FORWARD_CLUSTERED);
	if (rb_data.is_null() || rb_data->pt_view_drawn) {
		return false;
	}
	// A variant whose base failed is never traced: rasterized as with path tracing off.
	return !(raytracing && raytracing->get_shader() && raytracing->get_shader()->is_pipeline_bundle_failed(_view_rt_flags(p_env, p_render_buffers)));
}

uint32_t RenderForwardClusteredPT::_view_rt_flags(RID p_env, const Ref<RenderSceneBuffersRD> &p_render_buffers, bool p_preload_dlss) const {
	uint32_t rt_flags = SceneShaderRaytracing::compute_rt_flags(p_env);
	// DLSS Ray Reconstruction where it cannot denoise (a GPU it does not support, or a view not scaled with DLSS, which
	// carries it): NRD instead, where the engine was built with it, rather than no denoiser.
	if ((rt_flags & SceneShaderRaytracing::RT_FLAG_DLSS_RR_ENABLED) && RendererRD::NRDDenoiser::is_available()) {
		bool rr_runs = p_render_buffers.is_valid() ? _resolve_scale_3d_mode(p_render_buffers) == SCALE_3D_DLSS : p_preload_dlss;
#ifdef STREAMLINE_ENABLED
		// During SR allocation a resize temporarily uses bilinear scaling.
		// Keep preparing RR for this target instead of building a transient
		// NRD variant. A permanent fallback clears the pending target.
		const StreamlineContext &sl_ctx = StreamlineContext::get();
		const bool pending_sr = sl_ctx.sr_pending_target.is_valid() && p_render_buffers.is_valid() && sl_ctx.sr_pending_target == p_render_buffers->get_render_target();
		rr_runs = (rr_runs || pending_sr) && sl_ctx.streamline_capabilities.dlss_rr_available;
#else
		rr_runs = false;
#endif
		if (!rr_runs) {
			rt_flags = (rt_flags & ~(SceneShaderRaytracing::RT_FLAG_DLSS_RR_ENABLED | SceneShaderRaytracing::RT_FLAG_DLSS_RR_SPECULAR_MOTION_VECTORS)) | SceneShaderRaytracing::RT_FLAG_NRD_ENABLED | SceneShaderRaytracing::nrd_direct_light_flag();
		}
	}
	return rt_flags;
}

bool RenderForwardClusteredPT::_view_trace_rt_flags(RID p_env, const Ref<RenderSceneBuffersRD> &p_render_buffers, uint32_t &r_rt_flags) const {
	const SceneShaderRaytracing *rt_shader = raytracing->get_shader();
	const uint32_t asked_flags = _view_rt_flags(p_env, p_render_buffers);
#ifdef STREAMLINE_ENABLED
	// RR cannot evaluate while SR owns the allocator. Use the same raster
	// fallback for culling and drawing as when waiting for the RT pipeline.
	// Keep building the requested RR variant, including across a resize.
	const StreamlineContext &sl_ctx = StreamlineContext::get();
	if ((asked_flags & SceneShaderRaytracing::RT_FLAG_DLSS_RR_ENABLED) &&
			(sl_ctx.sr_allocating || (sl_ctx.sr_pending_target.is_valid() && sl_ctx.sr_pending_target == p_render_buffers->get_render_target()))) {
		return false;
	}
#endif
	if (rt_shader->is_pipeline_bundle_ready(asked_flags)) {
		r_rt_flags = asked_flags;
		return true;
	}
	// The flags that change only what the view shows (a debug view, the timing heatmap), not the textures the frame
	// writes and reads after the trace (the denoisers' guides and signals) nor what the raster passes leave to the rays
	// (peeled transparency, shadow groups): until the asked variant is built, the view keeps tracing with the variant it
	// traced with last, as Unreal keeps its last complete ray tracing pipeline while a non-blocking one compiles. Any
	// other difference (NRD <-> DLSS-RR, a project setting changed) rasterizes the view meanwhile.
	static constexpr uint32_t VIEW_ONLY_FLAGS = SceneShaderRaytracing::RT_FLAG_DEBUG_VIS_ENABLED | SceneShaderRaytracing::RT_FLAG_TIMING_ENABLED;
	uint32_t traced_flags = 0;
	if (raytracing->get_viewport_traced_rt_flags(p_render_buffers.ptr(), traced_flags) && ((traced_flags ^ asked_flags) & ~VIEW_ONLY_FLAGS) == 0 &&
			rt_shader->is_pipeline_bundle_ready(traced_flags)) {
		r_rt_flags = traced_flags;
		return true;
	}
	return false;
}

bool RenderForwardClusteredPT::environment_pathtracing_replaces_shadow_maps(RID p_env) const {
	// Until the path tracer is set up (its first frame), the transparent pass may still read the shadow maps.
	return is_environment(p_env) && environment_get_pathtracing_enabled(p_env) && raytracing && raytracing->get_shader() && raytracing->get_shader()->is_usable() && _transparent_pass_traces_shadows();
}

void RenderForwardClusteredPT::_update_light_shadow_groups(const RTViewportState *p_state) {
	// Light3D.shadow_caster_mask for the fog and the transparent surfaces, which trace the shadows of the light buffers'
	// lights. The buffers were filled before the TLAS gave the groups, without any.
	if (p_state && p_state->shadow_groups.used) {
		RendererRD::LightStorage::get_singleton()->update_light_shadow_groups([p_state](uint32_t p_caster_mask) -> uint32_t {
			return p_state->shadow_groups.shadow_ray_masks(p_caster_mask) & RT_INSTANCE_MASK_SHADOW_GROUPS;
		});
	}
}

bool RenderForwardClusteredPT::_fog_traces_shadows() {
	if (!RTFogShadows::is_enabled()) {
		return false;
	}
	if (!fog_shadows && prepared_fog_shadows) {
		fog_shadows = prepared_fog_shadows;
		prepared_fog_shadows = nullptr;
	}
	if (!fog_shadows) {
		fog_shadows = memnew(RTFogShadows);
		fog_shadows->initialize();
	}
	return fog_shadows->is_supported();
}

bool RenderForwardClusteredPT::environment_pathtracing_fog_traces_shadows(RID p_env) const {
	// From the frame after its shader is made (_fog_traces_shadows()) on: the first one still renders the shadow maps.
	return environment_pathtracing_replaces_shadow_maps(p_env) && fog_shadows && fog_shadows->is_supported() && RTFogShadows::is_enabled();
}

bool RenderForwardClusteredPT::_setup_rt(bool p_path_tracing) {
	if (!RD::get_singleton()->has_feature(RD::SUPPORTS_RAYTRACING_PIPELINE)) {
		WARN_PRINT_ONCE("Raytracing not supported on this device.");
		return false;
	}

	if (!raytracing) {
		raytracing = prepared_raytracing ? prepared_raytracing : memnew(RenderRaytracing);
		prepared_raytracing = nullptr;
		raytracing->initialize(this);
		raytracing->shader = SceneShaderRaytracing::get_singleton();
		String rt_defines;
		rt_defines += "\n#define RT 1\n";
		rt_defines += "\n#define MAX_ROUGHNESS_LOD " + itos(get_roughness_layers() - 1) + ".0\n";
		if (is_using_radiance_octmap_array()) {
			rt_defines += "\n#define USE_RADIANCE_OCTMAP_ARRAY \n";
		}
#ifdef REAL_T_IS_DOUBLE
		// SceneData (scene_data_inc.glsl) has inv_view_precision under it, as RenderSceneDataRD fills it: without it every
		// later member is read 16 bytes off. Forward+ defines it the same way (RenderForwardClustered's scene shader).
		rt_defines += "\n#define USE_DOUBLE_PRECISION \n";
#endif
		// Opacity micromaps are a variant flag (SceneShaderRaytracing::RT_FLAG_OPACITY_MICROMAPS), not a define here:
		// these defines are in every ray tracing program's cache key, which must not depend on the device for the
		// shader baker's binaries to be found on a player's.
		// Its probe's base builds on RenderingCompilationPool: usable until it fails (SceneShaderRaytracing::is_usable(),
		// which reports it), the views rasterized meanwhile as while their own variant builds.
		// Only once a view path traces: the ray traced shadows of rasterized views need the acceleration structures, not
		// the pipelines.
		raytracing->shader->init(rt_defines, p_path_tracing);
	} else if (p_path_tracing) {
		raytracing->shader->start_probe();
	}

	return raytracing->get_shader()->is_usable();
}

bool RenderForwardClusteredPT::setup_raytracing_for_shader_baker() {
	if (!_setup_rt()) {
		return false;
	}
	if (_transparent_pass_traces_shadows()) {
		scene_shader.enable_rt_shadows_shader_group(true);
		scene_shader.enable_rt_shadows_separate_specular_shader_group(true);
	}
	// The effects made at their first use under the path tracer: their ShaderRD versions exist only once made, and the
	// baker bakes the versions that exist. NRD's passes are SPIR-V of its own, not ShaderRD: the baker takes them from
	// NRDDenoiser::get_bake_programs().
	if (!pt_probes) {
		pt_probes = memnew(RendererRD::PTProbes);
	}
	if (!rasterized_guides) {
		rasterized_guides = memnew(RendererRD::PTRasterizedGuides);
	}
	if (!finite_layer) {
		finite_layer = memnew(RendererRD::FiniteLayer);
	}
	// The ray query shaders of the volumetric fog (rendering/pathtracing/volumetric_fog_shadows) and of the rasterized views'
	// shadow mask (Viewport.ray_traced_shadows), each with both opacity micromap variants: the editor's device is not the
	// player's. This editor may have made them already, for its own views.
	if (!fog_shadows) {
		fog_shadows = memnew(RTFogShadows);
		fog_shadows->initialize();
	}
	fog_shadows->enable_for_baking();
	if (!raster_shadows) {
		raster_shadows = memnew(RTRasterShadows);
		raster_shadows->initialize();
	}
	raster_shadows->enable_for_baking();
	// The vertex capture variant of every material, where the project captures (rendering/pathtracing/vertex_capture_mode)
	// and the device can (vertex pipeline stores: Vulkan).
	if (int32_t(GLOBAL_GET("rendering/pathtracing/vertex_capture_mode")) != 2) {
		scene_shader.enable_rt_capture_shader_group();
	}
	return true;
}

SceneShaderForwardClustered::ShaderData::PipelineKey RenderForwardClusteredPT::_rt_capture_pipeline_key(RD::VertexFormatID p_vertex_format) const {
	SceneShaderForwardClustered::ShaderData::PipelineKey pipeline_key;
	pipeline_key.vertex_format_id = p_vertex_format;
	pipeline_key.framebuffer_format_id = RD::get_singleton()->framebuffer_format_create_empty();
	pipeline_key.cull_mode = RD::POLYGON_CULL_DISABLED;
	pipeline_key.primitive_type = RSE::PRIMITIVE_POINTS;
	pipeline_key.version = SceneShaderForwardClustered::PIPELINE_VERSION_RT_CAPTURE;
	pipeline_key.shader_specialization = scene_shader.default_specialization;
	return pipeline_key;
}

// Draws the vertex capture requests of RenderRaytracing::_displace_surfaces(): every vertex of the surface as a point,
// through its material's raster vertex shader (SHADER_VERSION_RT_CAPTURE), which stores the result (rt_capture_inc.glsl)
// instead of rasterizing it. On the render thread, between the displacement decisions and the deformed copies of
// build_tlas(); the render graph orders the copies after the vertex stage's writes (storage buffers of the draw list).
void RenderForwardClusteredPT::_rt_record_vertex_captures(RID p_params_buffer, RID p_guard_counts, LocalVector<RTVertexCaptureRequest> &r_requests) {
	RD *rd = RD::get_singleton();
	RendererRD::MeshStorage *mesh_storage = RendererRD::MeshStorage::get_singleton();
	// Compiled for every material from the first request on: until a surface's variant and pipeline are, its request is
	// left undrawn.
	scene_shader.enable_rt_capture_shader_group();
	if (!scene_shader.is_rt_capture_shader_group_enabled()) {
		return;
	}

	// The requests are the list's elements, in order: request i's instance data and parameters are at index i.
	RenderList &capture_list = render_list[RENDER_LIST_SECONDARY];
	capture_list.clear();
	for (const RTVertexCaptureRequest &request : r_requests) {
		capture_list.add_element(const_cast<GeometryInstanceSurfaceDataCache *>(request.surf));
	}
	// Offset 0 starts another of the list's per-frame buffers: the shadow passes drawn before keep theirs.
	_fill_instance_data(RENDER_LIST_SECONDARY);
	const RID render_pass_uniform_set = _setup_render_pass_uniform_set(RENDER_LIST_SECONDARY, nullptr, false, RID(), RendererRD::MaterialStorage::get_singleton()->samplers_rd_get_default(), 0);

	if (rt_capture_framebuffer.is_null()) {
		rt_capture_framebuffer = rd->framebuffer_create_empty(Size2i(1, 1), RD::TEXTURE_SAMPLES_1, rd->framebuffer_format_create_empty());
		rd->set_resource_name(rt_capture_framebuffer, "RT Vertex Capture Framebuffer");
	}

	RENDER_TIMESTAMP("RT Vertex Capture");
	rd->draw_command_begin_label("RT Vertex Capture");
	RD::DrawListID draw_list = rd->draw_list_begin(rt_capture_framebuffer);
	rd->draw_list_bind_uniform_set(draw_list, render_base_uniform_set, SCENE_UNIFORM_SET);
	rd->draw_list_bind_uniform_set(draw_list, render_pass_uniform_set, RENDER_PASS_UNIFORM_SET);
	for (uint32_t i = 0; i < r_requests.size(); i++) {
		RTVertexCaptureRequest &request = r_requests[i];
		const GeometryInstanceSurfaceDataCache *surf = request.surf;
		SceneShaderForwardClustered::ShaderData *shader = surf->shader;
		request.recorded = false;
		if (!shader || !shader->version.is_valid() || !scene_shader.shader.version_is_group_compiled(shader->version, SceneShaderForwardClustered::SHADER_GROUP_RT_CAPTURE) ||
				!surf->material_uniform_set.is_valid() || !rd->uniform_set_is_valid(surf->material_uniform_set)) {
			continue;
		}
		const uint64_t input_mask = shader->get_vertex_input_mask(SceneShaderForwardClustered::PIPELINE_VERSION_RT_CAPTURE, 0, false);
		RID vertex_array;
		RD::VertexFormatID vertex_format = 0;
		if (surf->owner->mesh_instance.is_valid()) {
			mesh_storage->mesh_instance_surface_get_vertex_arrays_and_format(surf->owner->mesh_instance, surf->surface_index, input_mask, false, false, vertex_array, vertex_format);
		} else {
			mesh_storage->mesh_surface_get_vertex_arrays_and_format(surf->surface, input_mask, false, false, vertex_array, vertex_format);
		}
		const SceneShaderForwardClustered::ShaderData::PipelineKey pipeline_key = _rt_capture_pipeline_key(vertex_format);
		const RID pipeline = shader->pipeline_hash_map.get_pipeline(pipeline_key, pipeline_key.hash(), false, RSE::PIPELINE_SOURCE_SURFACE);
		if (pipeline.is_null()) {
			continue;
		}
		const RID variant = shader->get_shader_variant(SceneShaderForwardClustered::PIPELINE_VERSION_RT_CAPTURE, 0, false);
		const RID capture_set = UniformSetCacheRD::get_singleton()->get_cache(variant, RT_CAPTURE_UNIFORM_SET,
				RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 0, p_params_buffer),
				RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 1, request.output),
				RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 2, request.blas_positions.is_valid() ? request.blas_positions : p_params_buffer),
				RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 3, p_guard_counts));

		rd->draw_list_bind_render_pipeline(draw_list, pipeline);
		rd->draw_list_bind_vertex_array(draw_list, vertex_array);
		rd->draw_list_bind_uniform_set(draw_list, surf->owner->transforms_uniform_set.is_valid() ? surf->owner->transforms_uniform_set : scene_shader.default_vec4_xform_uniform_set, TRANSFORMS_UNIFORM_SET);
		rd->draw_list_bind_uniform_set(draw_list, surf->material_uniform_set, MATERIAL_UNIFORM_SET);
		rd->draw_list_bind_uniform_set(draw_list, capture_set, RT_CAPTURE_UNIFORM_SET);

		SceneState::PushConstant push_constant = {};
		push_constant.base_index = i;
		rd->draw_list_set_push_constant(draw_list, &push_constant, sizeof(SceneState::PushConstant) - sizeof(SceneState::PushConstantUbershader));
		rd->draw_list_draw(draw_list, false, 1, request.vertex_count);
		request.recorded = true;
	}
	rd->draw_list_end();
	rd->draw_command_end_label();
}

bool RenderForwardClusteredPT::_rt_precaches_hit_groups() {
	// GODOT_RT_HG_PRECACHE=0: a hit group is queued when the TLAS first meets its material, as before (comparisons).
	static const bool off = OS::get_singleton()->get_environment("GODOT_RT_HG_PRECACHE") == "0";
	return !off;
}

void RenderForwardClusteredPT::_rt_precache_hit_groups() {
	if (rt_precache_materials.is_empty() || !raytracing) {
		return;
	}
	raytracing->precache_hit_groups(rt_precache_materials);
	rt_precache_materials.clear();
}

void RenderForwardClusteredPT::_rt_publish_pending_hit_groups() {
	// Surfaces built since the last drain may add some: counted as one until then.
	const uint32_t pending = raytracing->get_shader()->get_pending_hit_group_count() + (rt_precache_materials.is_empty() ? 0 : 1);
	rt_pending_hit_groups.set(pending);
}

void RenderForwardClusteredPT::update() {
	RenderForwardClustered::update();

	// A 2D menu may never render another 3D view. Check once per frame before any view uses the shared caches.
	if (raytracing && !_keep_rt_caches()) {
		raytracing->free_caches_if_unused();
	}

	if (!raytracing || !raytracing->get_shader()) {
		return;
	}
	SceneShaderRaytracing *rt_shader = raytracing->get_shader();
	if (!rt_precache_materials_enabled) {
		// Before the first traced frame: the variants' bases building (init()'s probe, the views' variants), adopted here
		// at the start of a frame, before any view decides how it renders (pathtracing_is_used()).
		rt_shader->drain_completed_compiles();
		_rt_publish_pending_hit_groups();
		return;
	}
	// Frames that trace nothing (a loading screen over a hidden 3D view) still compile what the instances created meanwhile
	// need, for the variant traced last.
	_rt_precache_hit_groups();
	rt_shader->drain_completed_compiles();
	rt_shader->finalize_custom_shaders();
	_rt_publish_pending_hit_groups();
}

uint32_t RenderForwardClusteredPT::pathtracing_get_pending_hit_group_count() const {
	return rt_pending_hit_groups.get();
}

BitField<RSE::RenderingNotReadyReason> RenderForwardClusteredPT::get_not_ready_reasons() {
	BitField<RSE::RenderingNotReadyReason> reasons = RenderForwardClustered::get_not_ready_reasons();
	if (raytracing) {
		reasons.set_flag(raytracing->get_not_ready_reasons());
	}
	return reasons;
}

void RenderForwardClusteredPT::_age_out_motion_vectors(const RenderDataRD *p_render_data) {
	if (!p_render_data) {
		return;
	}
	const uint64_t frame = RSG::rasterizer->get_frame_number();

	// Process RT-only instances
	if (p_render_data->rt_instances) {
		for (uint32_t i = 0; i < (uint32_t)p_render_data->rt_instances->size(); i++) {
			GeometryInstanceForwardClustered *inst =
					static_cast<GeometryInstanceForwardClustered *>((*p_render_data->rt_instances)[i]);
			if (inst) {
				inst->age_out_motion(frame);
			}
		}
	}

	// Process raster instances
	if (p_render_data->instances) {
		for (uint32_t i = 0; i < (uint32_t)p_render_data->instances->size(); i++) {
			GeometryInstanceForwardClustered *inst =
					static_cast<GeometryInstanceForwardClustered *>((*p_render_data->instances)[i]);
			if (inst) {
				inst->age_out_motion(frame);
			}
		}
	}
}

void RenderForwardClusteredPT::_free_rt_viewport_state(RenderSceneBuffersRD *p_render_buffers) {
	ERR_FAIL_NULL(p_render_buffers);
	if (raytracing) {
		raytracing->free_pathtracing_textures(p_render_buffers);
		raytracing->free_viewport_state(p_render_buffers);
	}
}

void RenderForwardClusteredPT::_render_buffers_debug_draw(const RenderDataRD *p_render_data) {
	RenderForwardClustered::_render_buffers_debug_draw(p_render_data);

	RendererRD::TextureStorage *texture_storage = RendererRD::TextureStorage::get_singleton();

	Ref<RenderSceneBuffersRD> rb = p_render_data->render_buffers;
	ERR_FAIL_COND(rb.is_null());

	Ref<RenderBufferDataForwardClustered> rb_data = rb->get_custom_data(RB_SCOPE_FORWARD_CLUSTERED);
	ERR_FAIL_COND(rb_data.is_null());

	RID render_target = rb->get_render_target();

	// DLSS Ray Reconstruction debug views
	if (raytracing && raytracing->dlss_rr_has_buffers(rb.ptr())) {
		Size2i rtsize = texture_storage->render_target_get_size(render_target);
		RID fb = texture_storage->render_target_get_rd_framebuffer(render_target);

		if (get_debug_draw_mode() == RSE::VIEWPORT_DEBUG_DRAW_DLSS_RR_DIFFUSE_ALBEDO) {
			copy_effects->copy_to_fb_rect(raytracing->dlss_rr_get_diffuse_albedo(rb.ptr()), fb, Rect2(Vector2(), rtsize), false, false);
		}

		if (get_debug_draw_mode() == RSE::VIEWPORT_DEBUG_DRAW_DLSS_RR_SPECULAR_ALBEDO) {
			copy_effects->copy_to_fb_rect(raytracing->dlss_rr_get_specular_albedo(rb.ptr()), fb, Rect2(Vector2(), rtsize), false, false);
		}

		if (get_debug_draw_mode() == RSE::VIEWPORT_DEBUG_DRAW_DLSS_RR_NORMAL_ROUGHNESS) {
			copy_effects->copy_to_fb_rect(raytracing->dlss_rr_get_normal_roughness(rb.ptr()), fb, Rect2(Vector2(), rtsize), false, false);
		}

		if (get_debug_draw_mode() == RSE::VIEWPORT_DEBUG_DRAW_DLSS_RR_SPECULAR_HIT_DIST) {
			copy_effects->copy_to_fb_rect(raytracing->dlss_rr_get_specular_hit_dist(rb.ptr()), fb, Rect2(Vector2(), rtsize), false, true);
		}

		// As the motion vectors' view, with them over as the shorter lines: where the two differ, the reflection moves apart.
		if (get_debug_draw_mode() == RSE::VIEWPORT_DEBUG_DRAW_DLSS_RR_SPECULAR_MOTION_VECTORS && rr_specular_motion_vectors_traced && raytracing->dlss_rr_has_specular_motion_vectors(rb.ptr())) {
			debug_effects->draw_motion_vectors(raytracing->dlss_rr_get_specular_motion_vectors(rb.ptr()), rb->get_depth_texture(), fb, p_render_data->scene_data->cam_projection, p_render_data->scene_data->cam_transform,
					p_render_data->scene_data->prev_cam_projection, p_render_data->scene_data->prev_cam_transform, get_sky_custom_fov(p_render_data), rb->get_internal_size(), rb->get_velocity_buffer(false));
		}
	}

	if (get_debug_draw_mode() == RSE::VIEWPORT_DEBUG_DRAW_RECONSTRUCTED_DEPTH && rb->has_texture(RB_SCOPE_DEPTH_RECONSTRUCT, rb->get_reconstructed_depth_name())) {
		Size2i rtsize = texture_storage->render_target_get_size(render_target);
		RID fb = texture_storage->render_target_get_rd_framebuffer(render_target);
		RID depth_tex = rb->get_texture(RB_SCOPE_DEPTH_RECONSTRUCT, rb->get_reconstructed_depth_name());
		copy_effects->copy_to_fb_rect(depth_tex, fb, Rect2(Vector2(), rtsize), false, true, false, false, RID(), false, false, false, false, Rect2(), 1.0, true, RendererRD::CopyEffects::COPY_TO_FB_FLAG_MODE_LOG_LUMINANCE);
	}
}

RenderForwardClusteredPT::RenderForwardClusteredPT() {
}

RenderForwardClusteredPT::~RenderForwardClusteredPT() {
	if (prepared_raytracing) {
		memdelete(prepared_raytracing);
	}
	if (raytracing) {
		memdelete(raytracing);
	}
	if (finite_layer) {
		memdelete(finite_layer);
	}
	if (rasterized_guides) {
		memdelete(rasterized_guides);
	}
	if (nrd_denoiser) {
		memdelete(nrd_denoiser);
	}
	if (fog_shadows) {
		memdelete(fog_shadows);
	}
	if (prepared_fog_shadows) {
		memdelete(prepared_fog_shadows);
	}
	if (raster_shadows) {
		memdelete(raster_shadows);
	}
	if (pt_probes) {
		memdelete(pt_probes);
		pt_probes = nullptr;
	}
	if (rt_capture_framebuffer.is_valid()) {
		RD::get_singleton()->free_rid(rt_capture_framebuffer);
	}
}

float RenderForwardClusteredPT::_pt_probe_sh_scale(const RenderDataRD *p_render_data, float p_luminance_multiplier) {
	// RenderSceneDataRD::update_ubo()'s IBL_exposure_normalization, which the raster pass multiplies a capture by: the
	// probes are already in the units of the traced image.
	if (p_render_data->camera_attributes.is_null() || !is_environment(p_render_data->environment)) {
		return 1.0;
	}
	const RID sky_rid = environment_get_sky(p_render_data->environment);
	if (sky_rid.is_null()) {
		return 1.0;
	}
	const float current_exposure = RSG::camera_attributes->camera_attributes_get_exposure_normalization_factor(p_render_data->camera_attributes) * environment_get_bg_intensity(p_render_data->environment) / p_luminance_multiplier;
	const float ibl_exposure_normalization = current_exposure / MAX(0.001, get_sky()->sky_get_baked_exposure(sky_rid));
	return ibl_exposure_normalization > 0.0 ? 1.0 / ibl_exposure_normalization : 1.0;
}
