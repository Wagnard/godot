/**************************************************************************/
/*  render_forward_clustered.h                                            */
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

#include "core/object/worker_thread_pool.h"
#include "core/templates/paged_allocator.h"
#include "core/templates/safe_refcount.h"
#include "servers/rendering/multi_uma_buffer.h"
#include "servers/rendering/renderer_rd/cluster_builder_rd.h"
#include "servers/rendering/renderer_rd/effects/dlss.h"
#include "servers/rendering/renderer_rd/effects/fsr2.h"
#include "servers/rendering/renderer_rd/effects/fsr3_upscaler.h"
#include "servers/rendering/renderer_rd/effects/fsr_frame_generation.h"
#include "servers/rendering/renderer_rd/effects/motion_vectors_store.h"
#include "servers/rendering/renderer_rd/effects/pt_probes.h"
#include "servers/rendering/renderer_rd/effects/shadow_watch.h"
#include "servers/rendering/renderer_rd/effects/ss_effects.h"
#include "servers/rendering/renderer_rd/effects/taa.h"
#include "servers/rendering/renderer_rd/environment/fog.h"
#include "servers/rendering/renderer_rd/forward_clustered/render_raytracing.h"
#include "servers/rendering/renderer_rd/forward_clustered/scene_shader_forward_clustered.h"
#include "servers/rendering/renderer_rd/pipeline_cache_rd.h"
#include "servers/rendering/renderer_rd/renderer_scene_render_rd.h"
#include "servers/rendering/renderer_rd/shaders/forward_clustered/best_fit_normal.glsl.gen.h"
#include "servers/rendering/renderer_rd/shaders/forward_clustered/integrate_dfg.glsl.gen.h"
#include "servers/rendering/renderer_rd/shaders/forward_clustered/oit_resolve.glsl.gen.h"

#ifdef METAL_ENABLED
#include "servers/rendering/renderer_rd/effects/metal_fx.h"
#endif

#define RB_SCOPE_FORWARD_CLUSTERED SNAME("forward_clustered")

#define RB_TEX_SPECULAR SNAME("specular")
#define RB_TEX_SPECULAR_MSAA SNAME("specular_msaa")
#define RB_TEX_NORMAL_ROUGHNESS SNAME("normal_roughness")
#define RB_TEX_NORMAL_ROUGHNESS_MSAA SNAME("normal_roughness_msaa")
#define RB_TEX_VOXEL_GI SNAME("voxel_gi")
#define RB_TEX_VOXEL_GI_MSAA SNAME("voxel_gi_msaa")
#define RB_TEX_OIT_ACCUM SNAME("oit_accum")
#define RB_TEX_OIT_REVEAL SNAME("oit_reveal")
#define RB_TEX_SINGLE_SAMPLE_DEPTH SNAME("single_sample_depth")
namespace RendererSceneRenderImplementation {

class RenderForwardClustered : public RendererSceneRenderRD {
	friend SceneShaderForwardClustered;
	friend SceneShaderRaytracing;
	friend class RenderRaytracing;
	friend class RTTlasBuilder;

protected:
	enum {
		SCENE_UNIFORM_SET = 0,
		RENDER_PASS_UNIFORM_SET = 1,
		TRANSFORMS_UNIFORM_SET = 2,
		MATERIAL_UNIFORM_SET = 3,
		RT_SHADOW_TEXTURES_UNIFORM_SET = 4, // The path tracer's material textures, in its transparent pass (USE_RT_SHADOWS).
		RT_CAPTURE_UNIFORM_SET = 4, // The path tracer's vertex capture (SHADER_VERSION_RT_CAPTURE, another variant): its draws and outputs.
	};

	enum {
		SDFGI_MAX_CASCADES = 8,
		MAX_VOXEL_GI_INSTANCESS = 8,
		MAX_LIGHTMAPS = 8,
		MAX_VOXEL_GI_INSTANCESS_PER_INSTANCE = 2,
		INSTANCE_DATA_BUFFER_MIN_SIZE = 4096
	};

	enum RenderListType {
		RENDER_LIST_OPAQUE, //used for opaque objects
		RENDER_LIST_MOTION, //used for opaque objects with motion
		RENDER_LIST_ALPHA, //used for transparent objects
		RENDER_LIST_SECONDARY, //used for shadows and other objects
		RENDER_LIST_OIT, //used for weighted-blended OIT transparents (unsorted)
		RENDER_LIST_MAX
	};

	/* Scene Shader */

	SceneShaderForwardClustered scene_shader;

public:
	/* Framebuffer */

	class RenderBufferDataForwardClustered : public RenderBufferCustomDataRD {
		GDCLASS(RenderBufferDataForwardClustered, RenderBufferCustomDataRD)

	private:
		RenderSceneBuffersRD *render_buffers = nullptr;
		RendererRD::FSR2Context *fsr2_context = nullptr;
		RendererRD::FSR3UpscalerContext *fsr3_context = nullptr;
		RendererRD::DLSSContext *dlss_context = nullptr;
#ifdef METAL_MFXTEMPORAL_ENABLED
		RendererRD::MFXTemporalContext *mfx_temporal_context = nullptr;
#endif
		// See set_single_sample().
		bool single_sample = false;

		bool _use_msaa() const;
		RID _get_depth_attachment();

	public:
		ClusterBuilderRD *cluster_builder = nullptr;

		// RenderForwardClusteredPT: the view was drawn at least once, rasterized or path traced. Until then, a view waiting
		// for its path tracing variant's base draws its background only (no raster geometry, whose variants a path traced
		// scene never compiled); once drawn, it is rasterized while it waits.
		bool pt_view_drawn = false;
		// RenderForwardClusteredPT: counts the view's frames, whatever each one draws. An effect that did not run on the one
		// before has a history this frame's motion vectors do not start from (NRDDenoiser::ShadowParameters::view_frame).
		uint64_t view_frame = 0;
		// Its last frame drew the background only: the next traced frame drops the temporal histories, as a camera cut.
		bool pt_background_only = false;
		// The color buffers hold a complete image, rasterized or path traced, since they were made: what a frame that cannot
		// be traced shows.
		bool pt_image_complete = false;
		// Its last frame showed that image again: the next traced frame drops the temporal histories too, whose image is not
		// the one its motion vectors start from.
		bool pt_frame_skipped = false;

		// The last frame this view gave to DLSS Ray Reconstruction, whose history holds the pictures of then: an instance whose
		// picture changed later (RenderGeometryInstance::set_picture_changed()) is marked, even when the view was not drawn in between.
		uint64_t dlss_rr_frame = 0;
		bool dlss_rr_picture_changed = false; // This frame draws or traces such an instance.

		struct SSEffectsData {
			Projection ssil_last_frame_projections[RendererSceneRender::MAX_RENDER_VIEWS];
			Transform3D ssil_last_frame_transform;

			Projection ssr_last_frame_projections[RendererSceneRender::MAX_RENDER_VIEWS];
			Transform3D ssr_last_frame_transform;

			RendererRD::SSEffects::SSILRenderBuffers ssil;
			RendererRD::SSEffects::SSAORenderBuffers ssao;
			RendererRD::SSEffects::SSRRenderBuffers ssr;
			RendererRD::SSEffects::SSCSRenderBuffers sscs;
		} ss_effects_data;

		enum DepthFrameBufferType {
			DEPTH_FB,
			DEPTH_FB_ROUGHNESS,
			DEPTH_FB_ROUGHNESS_VOXELGI
		};

		RID render_sdfgi_uniform_set;

		void ensure_specular();
		bool has_specular() const { return render_buffers->has_texture(RB_SCOPE_FORWARD_CLUSTERED, RB_TEX_SPECULAR); }
		RID get_specular() const { return render_buffers->get_texture(RB_SCOPE_FORWARD_CLUSTERED, RB_TEX_SPECULAR); }
		RID get_specular(uint32_t p_layer) { return render_buffers->get_texture_slice(RB_SCOPE_FORWARD_CLUSTERED, RB_TEX_SPECULAR, p_layer, 0); }
		RID get_specular_msaa(uint32_t p_layer) { return render_buffers->get_texture_slice(RB_SCOPE_FORWARD_CLUSTERED, RB_TEX_SPECULAR_MSAA, p_layer, 0); }

		void ensure_normal_roughness_texture();
		bool has_normal_roughness() const { return render_buffers->has_texture(RB_SCOPE_FORWARD_CLUSTERED, RB_TEX_NORMAL_ROUGHNESS); }
		RID get_normal_roughness() const { return render_buffers->get_texture(RB_SCOPE_FORWARD_CLUSTERED, RB_TEX_NORMAL_ROUGHNESS); }
		RID get_normal_roughness(uint32_t p_layer) { return render_buffers->get_texture_slice(RB_SCOPE_FORWARD_CLUSTERED, RB_TEX_NORMAL_ROUGHNESS, p_layer, 0); }
		RID get_normal_roughness_msaa() const { return render_buffers->get_texture(RB_SCOPE_FORWARD_CLUSTERED, RB_TEX_NORMAL_ROUGHNESS_MSAA); }
		RID get_normal_roughness_msaa(uint32_t p_layer) { return render_buffers->get_texture_slice(RB_SCOPE_FORWARD_CLUSTERED, RB_TEX_NORMAL_ROUGHNESS_MSAA, p_layer, 0); }

		void ensure_oit();
		bool has_oit() const { return render_buffers->has_texture(RB_SCOPE_FORWARD_CLUSTERED, RB_TEX_OIT_ACCUM); }
		RID get_oit_accum() const { return render_buffers->get_texture(RB_SCOPE_FORWARD_CLUSTERED, RB_TEX_OIT_ACCUM); }
		RID get_oit_reveal() const { return render_buffers->get_texture(RB_SCOPE_FORWARD_CLUSTERED, RB_TEX_OIT_REVEAL); }
		RID get_oit_fb();

		void ensure_voxelgi();
		bool has_voxelgi() const { return render_buffers->has_texture(RB_SCOPE_FORWARD_CLUSTERED, RB_TEX_VOXEL_GI); }
		RID get_voxelgi() const { return render_buffers->get_texture(RB_SCOPE_FORWARD_CLUSTERED, RB_TEX_VOXEL_GI); }
		RID get_voxelgi(uint32_t p_layer) { return render_buffers->get_texture_slice(RB_SCOPE_FORWARD_CLUSTERED, RB_TEX_VOXEL_GI, p_layer, 0); }
		RID get_voxelgi_msaa(uint32_t p_layer) { return render_buffers->get_texture_slice(RB_SCOPE_FORWARD_CLUSTERED, RB_TEX_VOXEL_GI_MSAA, p_layer, 0); }

		void ensure_fsr2(RendererRD::FSR2Effect *effect);
		RendererRD::FSR2Context *get_fsr2_context() const { return fsr2_context; }

		// False when AMD's context could not be created: the frame is then not upscaled.
		bool ensure_fsr3(RendererRD::FSR3UpscalerEffect *effect);
		RendererRD::FSR3UpscalerContext *get_fsr3_context() const { return fsr3_context; }

		void ensure_dlss(RendererRD::DLSSEffect *effect, bool p_alpha_upscaling);
		RendererRD::DLSSContext *get_dlss_context() const { return dlss_context; }

#ifdef METAL_MFXTEMPORAL_ENABLED
		bool ensure_mfx_temporal(RendererRD::MFXTemporalEffect *p_effect);
		RendererRD::MFXTemporalContext *get_mfx_temporal_context() const { return mfx_temporal_context; }
#endif

		RID get_color_only_fb();
		RID get_color_pass_fb(uint32_t p_color_pass_flags);
		RID get_depth_fb(DepthFrameBufferType p_type = DEPTH_FB);
		RID get_specular_only_fb();
		RID get_velocity_only_fb();

		// For the frames that ignore the viewport's 3D MSAA (path tracing): the framebuffers above then use the
		// single-sample targets. The resolved depth texture of a multisampled viewport cannot be a depth attachment (it
		// is R32F, get_depth_format()), so they draw into get_single_sample_depth() instead, which the caller copies into
		// the depth texture where raster resolves its multisampled depth.
		void set_single_sample(bool p_single_sample) { single_sample = p_single_sample; }
		bool is_single_sample() const { return single_sample; }
		bool uses_single_sample_depth() const;
		RID get_single_sample_depth();
		RID get_single_sample_depth(uint32_t p_layer);

		virtual void configure(RenderSceneBuffersRD *p_render_buffers) override;
		virtual void free_data() override;

		static RD::DataFormat get_specular_format();
		static uint32_t get_specular_usage_bits(bool p_resolve, bool p_msaa, bool p_storage);
		static RD::DataFormat get_normal_roughness_format();
		static uint32_t get_normal_roughness_usage_bits(bool p_resolve, bool p_msaa, bool p_storage);
		static RD::DataFormat get_voxelgi_format();
		static uint32_t get_voxelgi_usage_bits(bool p_resolve, bool p_msaa, bool p_storage);
	};

protected:
	virtual void setup_render_buffer_data(Ref<RenderSceneBuffersRD> p_render_buffers) override;

	RID render_base_uniform_set;

	uint64_t lightmap_texture_array_version = 0xFFFFFFFF;

	void _update_render_base_uniform_set();
	RID _setup_sdfgi_render_pass_uniform_set(RID p_albedo_texture, RID p_emission_texture, RID p_emission_aniso_texture, RID p_geom_facing_texture, const RendererRD::MaterialStorage::Samplers &p_samplers, uint32_t p_uniform_buffer_index);
	RID _setup_render_pass_uniform_set(RenderListType p_render_list, const RenderDataRD *p_render_data, bool p_is_multiview, RID p_radiance_texture, const RendererRD::MaterialStorage::Samplers &p_samplers, uint32_t p_uniform_buffer_index, bool p_use_directional_shadow_atlas = false);

	struct RenderListParameters;
	struct GeometryInstanceSurfaceDataCache;

	struct BestFitNormal {
		BestFitNormalShaderRD shader;
		RID shader_version;
		RID pipeline;
		RID texture;
	} best_fit_normal;

	struct IntegrateDFG {
		IntegrateDfgShaderRD shader;
		RID shader_version;
		RID pipeline;
		RID texture;
	} dfg_lut;

	struct LTC {
		RID lut1_texture;
		RID lut2_texture;
	} ltc;

	// Fullscreen weighted-blended OIT composite onto the color buffer.
	struct OITResolve {
		OitResolveShaderRD shader;
		RID shader_version;
		PipelineCacheRD pipeline;
	} oit_resolve;

	void _composite_oit(Ref<RenderBufferDataForwardClustered> p_rb_data);

	enum PassMode {
		PASS_MODE_COLOR,
		PASS_MODE_SHADOW,
		PASS_MODE_SHADOW_DP,
		PASS_MODE_DEPTH,
		PASS_MODE_DEPTH_NORMAL_ROUGHNESS,
		PASS_MODE_DEPTH_NORMAL_ROUGHNESS_VOXEL_GI,
		PASS_MODE_DEPTH_MATERIAL,
		PASS_MODE_SDF,
		PASS_MODE_SHADOW_CUBE, // The 6 faces of a cube shadow in one pass, into a layered framebuffer.
		PASS_MODE_MAX
	};

	enum ColorPassFlags {
		COLOR_PASS_FLAG_TRANSPARENT = 1 << 0,
		COLOR_PASS_FLAG_SEPARATE_SPECULAR = 1 << 1,
		COLOR_PASS_FLAG_MULTIVIEW = 1 << 2,
		COLOR_PASS_FLAG_MOTION_VECTORS = 1 << 3,
		// With rt_shadow_tlas: the transparent pass of a view that traces, and raster's opaque pass for the surfaces of
		// GeometryInstanceSurfaceDataCache::FLAG_TRACES_OPAQUE_SHADOWS.
		COLOR_PASS_FLAG_RT_SHADOWS = 1 << 4,
		COLOR_PASS_FLAG_OIT = 1 << 5,
	};

	struct RenderElementInfo;

	struct RenderListParameters {
		GeometryInstanceSurfaceDataCache **elements = nullptr;
		RenderElementInfo *element_info = nullptr;
		int element_count = 0;
		bool reverse_cull = false;
		PassMode pass_mode = PASS_MODE_COLOR;
		uint32_t color_pass_flags = 0;
		bool no_gi = false;
		uint32_t view_count = 1;
		RID render_pass_uniform_set;
		bool force_wireframe = false;
		bool rr_transparency_layer = false; // Into the path tracer's DLSS-RR transparency layer (PipelineKey::rr_transparency_layer).
		// The transparent pass under an upscaler that reads the color's alpha as its reactive mask: the surfaces whose
		// material has render_mode reactive_mask_disabled write no alpha (PipelineKey::no_reactive_alpha).
		bool no_reactive_alpha = false;
		// With no_reactive_alpha: every surface writes no alpha, whatever its material says. The path tracer's rasterized
		// cards (opaque and cut-out surfaces drawn with the transparent pass' pipelines) stay out of the reactive mask, as
		// raster's opaque pass keeps them.
		bool no_reactive_alpha_all = false;
		// The transparent motion vector pass (_render_transparent_motion_vectors()): every surface writes only its motion
		// vectors (PipelineKey::motion_vectors_only).
		bool motion_vectors_only = false;
		// With motion_vectors_only, when the transparent pass kept such surfaces out of the reactive mask (no_reactive_alpha):
		// they write their reduced reactive value there (PipelineKey::motion_vectors_reactive_alpha).
		bool motion_vectors_reactive_alpha = false;
		// A view with a temporal resolve: the surfaces of render_mode draw_after_upscaler are left out of this pass, drawn
		// after the resolve instead (_render_after_temporal_resolve()).
		bool exclude_after_upscaler = false;
		// The opaque pass of a view with a traced shadow mask draws the surfaces that trace their own shadows
		// (GeometryInstanceSurfaceDataCache::FLAG_TRACES_OPAQUE_SHADOWS) apart, with COLOR_PASS_FLAG_RT_SHADOWS.
		enum OpaqueShadowTracers {
			OPAQUE_SHADOW_TRACERS_INCLUDE,
			OPAQUE_SHADOW_TRACERS_EXCLUDE,
			OPAQUE_SHADOW_TRACERS_ONLY,
		};
		OpaqueShadowTracers opaque_shadow_tracers = OPAQUE_SHADOW_TRACERS_INCLUDE;
		Vector2 uv_offset;
		float lod_distance_multiplier = 0.0;
		float screen_mesh_lod_threshold = 0.0;
		RD::FramebufferFormatID framebuffer_format = 0;
		uint32_t element_offset = 0;
		bool use_directional_soft_shadow = false;
		SceneShaderForwardClustered::ShaderSpecialization base_specialization = {};
		RID rt_shadow_texture_uniform_set; // COLOR_PASS_FLAG_RT_SHADOWS: RT_SHADOW_TEXTURES_UNIFORM_SET.
		const LocalVector<RID> *buffer_dependencies = nullptr; // Read through their addresses (RD::draw_list_add_buffer_dependency()).
		bool use_material_feedback = false;

		RenderListParameters() = default;
		RenderListParameters(GeometryInstanceSurfaceDataCache **p_elements, RenderElementInfo *p_element_info, int p_element_count, bool p_reverse_cull, PassMode p_pass_mode, uint32_t p_color_pass_flags, bool p_no_gi, bool p_use_directional_soft_shadows, RID p_render_pass_uniform_set, bool p_force_wireframe = false, const Vector2 &p_uv_offset = Vector2(), float p_lod_distance_multiplier = 0.0, float p_screen_mesh_lod_threshold = 0.0, uint32_t p_view_count = 1, uint32_t p_element_offset = 0, SceneShaderForwardClustered::ShaderSpecialization p_base_specialization = {}, bool p_use_material_feedback = false) {
			elements = p_elements;
			element_info = p_element_info;
			element_count = p_element_count;
			reverse_cull = p_reverse_cull;
			pass_mode = p_pass_mode;
			color_pass_flags = p_color_pass_flags;
			no_gi = p_no_gi;
			view_count = p_view_count;
			render_pass_uniform_set = p_render_pass_uniform_set;
			force_wireframe = p_force_wireframe;
			uv_offset = p_uv_offset;
			lod_distance_multiplier = p_lod_distance_multiplier;
			screen_mesh_lod_threshold = p_screen_mesh_lod_threshold;
			element_offset = p_element_offset;
			use_directional_soft_shadow = p_use_directional_soft_shadows;
			base_specialization = p_base_specialization;
			use_material_feedback = p_use_material_feedback;
		}
	};

	// A range of a render list recorded on its own thread into a split of the draw list (RD::draw_list_split_begin()).
	// What the recording would change outside the draw list waits in here for the render thread.
	struct RenderListSplit {
		uint32_t from_element = 0;
		uint32_t to_element = 0;
		RD::DrawListID draw_list = 0;
		bool request_redraw = false;
		LocalVector<RendererRD::MaterialStorage::MaterialData *> used_materials;
		uint64_t begin_usec = 0; // Stats only.
		uint64_t end_usec = 0;
	};

	LocalVector<RenderListSplit> render_list_splits;
	LocalVector<RD::DrawListID> render_list_split_ids;
	RenderListParameters *render_list_split_params = nullptr;

	// The shadow passes of a _render_shadow_end() are cut in parts and recorded in one _parallel_run() into splits
	// reserved ahead of their draw lists (RD::draw_list_split_detached_begin()); the draw lists then take them in order.
	bool shadow_passes_parallel = true;
	LocalVector<uint32_t> shadow_pass_first_part; // Per shadow pass: its parts [first, first + count); count 0: none.
	LocalVector<uint32_t> shadow_pass_part_count;
	LocalVector<RenderListParameters> shadow_pass_params;
	LocalVector<uint32_t> shadow_part_pass; // Per part: its pass.
	LocalVector<Rect2i> shadow_part_viewports;
	LocalVector<RD::FramebufferFormatID> shadow_part_formats;
	LocalVector<RenderListSplit> shadow_part_splits;
	LocalVector<RD::DrawListID> shadow_part_split_ids;

	void _render_shadow_pass_part(uint32_t p_part);

	// Parts taken in turn by helper threads and the render thread (_parallel_run()). The claim holds the run's generation
	// (high 32 bits) and the next part (low 32 bits), so a claim made on a stale run fails its compare-exchange.
	// Helpers linger for the next run, and _render_scene() dismisses them so they do not spin during the graph replay.
	typedef void (RenderForwardClustered::*ParallelPart)(uint32_t p_part);
	std::atomic<uint64_t> parallel_claim = { 0xFFFFFFFF };
	SafeNumeric<uint32_t> parallel_part_count;
	SafeNumeric<uint32_t> parallel_parts_done;
	uint32_t parallel_generation = 0;
	ParallelPart parallel_part = nullptr;
	std::atomic<uint32_t> parallel_run_workers = { 0 }; // Helpers allowed in the current run.
	std::atomic<uint64_t> parallel_run_joined = { 0 }; // Helpers that joined it (low 32 bits), with its generation as the claim.
	SafeNumeric<uint32_t> parallel_helpers; // Helper tasks running or about to.
	SafeFlag parallel_helpers_stop;
	SafeNumeric<uint32_t> parallel_epoch; // Helpers woken in an older epoch leave once idle.
	uint64_t parallel_linger_usec = 0;
	LocalVector<WorkerThreadPool::GroupID> parallel_groups;
	uint32_t render_list_max_splits = 0;
	uint32_t render_list_split_min_elements = 0;

	struct RenderListSplitStats {
		bool enabled = false;
		uint64_t frame = 0;
		uint32_t frames = 0;
		uint32_t split_lists = 0;
		uint32_t splits = 0;
		uint64_t split_elements = 0;
		uint64_t split_usec = 0;
		uint64_t split_wait_usec = 0;
		uint64_t split_join_usec = 0;
		uint64_t split_parts_usec = 0;
		uint64_t split_start_usec = 0;
		uint32_t serial_lists = 0;
		uint64_t serial_elements = 0;
		uint64_t serial_usec = 0;
		uint64_t fill_usec = 0; // _fill_render_list
		uint64_t instance_data_usec = 0; // _fill_instance_data
		uint32_t parallel_builds = 0; // Calls of either that used several threads.
		uint32_t shadow_builds = 0; // _render_shadow_build(): calls, shadow passes, elements.
		uint32_t shadow_passes = 0;
		uint64_t shadow_elements = 0;
		uint64_t shadow_usec = 0; // Sorting the shadow passes and writing their instance data, either path.
		uint64_t shadow_draw_calls = 0; // Deferred builds only.
		// Deferred shadow builds, step by step.
		uint64_t shadow_copy_usec = 0;
		uint64_t shadow_check_usec = 0;
		uint64_t shadow_sort_usec = 0;
		uint64_t shadow_store_usec = 0;
		uint64_t shadow_instance_usec = 0;
		uint64_t shadow_runs_usec = 0;
		// Fills whose camera is the one of their previous fill, and the filled instances that moved this frame.
		struct FillChanges {
			uint32_t fills = 0;
			uint32_t camera_still = 0;
			uint64_t instances = 0;
			uint64_t moved = 0;
		} fill_changes[2]; // Main view, shadow passes.
		HashMap<uint64_t, uint32_t> fill_cameras; // By view or shadow pass: the camera of its previous fill.
		uint64_t sort_usec = 0; // Sorting the main view's opaque, motion and alpha lists, either path.
		uint32_t sorted_lists = 0; // Main lists and deferred shadow passes, and how many of them kept their last order.
		uint32_t reused_lists = 0;
		uint32_t merged_lists = 0;
		uint32_t sorted_shadow_passes = 0;
		uint32_t reused_shadow_passes = 0;
		uint32_t merged_shadow_passes = 0;
		uint64_t surface_caches_freed = 0; // surface_caches_freed when these statistics started.
		uint32_t shadow_parallel_passes = 0; // Shadow passes recorded together ahead of their draw lists, and the time it took.
		uint64_t shadow_parallel_usec = 0;
		// _parallel_run(), all uses: parts, those run by the calling thread, sum of the parts' durations, wall time.
		SafeNumeric<uint64_t> run_parts;
		SafeNumeric<uint64_t> run_parts_on_caller;
		SafeNumeric<uint64_t> run_parts_usec;
		uint64_t run_usec = 0;
		uint32_t runs = 0;
		uint32_t helpers_woken = 0;
	} render_list_split_stats;

	// Statistics on how much of each sorted list matches the same list the last time it was drawn.
	enum ListStabilityCategory {
		LIST_STABILITY_OPAQUE,
		LIST_STABILITY_MOTION,
		LIST_STABILITY_ALPHA,
		LIST_STABILITY_SHADOW_DIRECTIONAL,
		LIST_STABILITY_SHADOW_OMNI,
		LIST_STABILITY_SHADOW_SPOT,
		LIST_STABILITY_MAX,
	};

	struct ListStability {
		struct Element {
			const void *surface = nullptr;
			uint64_t sort_key1 = 0;
			uint64_t sort_key2 = 0;
			uint32_t cube_face_mask = 0;
			uint32_t transform_hash = 0;
		};
		struct History {
			LocalVector<Element> elements;
			uint64_t frame = 0;
		};
		struct Counters {
			uint64_t lists = 0;
			uint64_t identical_lists = 0; // Same elements, keys and order: what a cached list would reuse whole.
			uint64_t elements = 0;
			uint64_t same_position = 0;
			uint64_t shifted = 0; // Same keys and order, another position: something entered, left or moved above it.
			uint64_t reordered = 0; // Same keys, out of order with the elements kept before it.
			uint64_t rekeyed = 0; // In the previous list with other keys.
			uint64_t entered = 0;
			uint64_t left = 0;
			uint64_t moved = 0; // Kept, but the instance has another transform.
		};
		bool enabled = false;
		uint64_t frame = 0;
		uint32_t frames = 0;
		HashMap<uint64_t, History> histories;
		Counters counters[LIST_STABILITY_MAX];
		LocalVector<Element> current; // Filled by the caller of _list_stability_compare().
		HashMap<const void *, uint32_t> previous_index;
	} list_stability;

	// The light and pass the next _render_shadow_append() draws, keying sort_reuse and list_stability.
	uint64_t shadow_append_list_key = 0;
	ListStabilityCategory shadow_append_stability_category = LIST_STABILITY_SHADOW_DIRECTIONAL;

	void _list_stability_compare(uint64_t p_key, ListStabilityCategory p_category);
	void _list_stability_add_main_list(uint64_t p_view_key, RenderListType p_render_list, ListStabilityCategory p_category);

	struct LightmapData {
		float normal_xform_and_specular_intensity[12];
		float texture_size[2];
		float exposure_normalization;
		uint32_t flags;
	};

	struct LightmapCaptureData {
		float sh[9 * 4];
	};

	// When changing any of these enums, remember to change the corresponding enums in the shader files as well.
	enum {
		// The instance's visibility range fade is dithered in the opaque passes (rendering/visibility_range/dithered_fade).
		// Only read on the CPU, by _fill_instance_data_range(): the shader gets it as a specialization constant.
		INSTANCE_DATA_FLAG_FADE_DITHER = 1 << 0,
		// Path traced views: a card of the raster pass whose picture changed since the view's last frame (set_picture_changed()).
		INSTANCE_DATA_FLAG_PICTURE_CHANGED = 1 << 1,
		INSTANCE_DATA_FLAG_MULTIMESH_INDIRECT = 1 << 2,
		INSTANCE_DATA_FLAGS_DYNAMIC = 1 << 3,
		INSTANCE_DATA_FLAGS_NON_UNIFORM_SCALE = 1 << 4,
		INSTANCE_DATA_FLAG_USE_GI_BUFFERS = 1 << 5,
		INSTANCE_DATA_FLAG_USE_SDFGI = 1 << 6,
		INSTANCE_DATA_FLAG_USE_LIGHTMAP_CAPTURE = 1 << 7,
		INSTANCE_DATA_FLAG_USE_LIGHTMAP = 1 << 8,
		INSTANCE_DATA_FLAG_USE_SH_LIGHTMAP = 1 << 9,
		INSTANCE_DATA_FLAG_USE_VOXEL_GI = 1 << 10,
		INSTANCE_DATA_FLAG_PARTICLES = 1 << 11,
		INSTANCE_DATA_FLAG_MULTIMESH = 1 << 12,
		INSTANCE_DATA_FLAG_MULTIMESH_FORMAT_2D = 1 << 13,
		INSTANCE_DATA_FLAG_MULTIMESH_HAS_COLOR = 1 << 14,
		INSTANCE_DATA_FLAG_MULTIMESH_HAS_CUSTOM_DATA = 1 << 15,
		INSTANCE_DATA_FLAGS_PARTICLE_TRAIL_SHIFT = 16,
		INSTANCE_DATA_FLAGS_PARTICLE_TRAIL_MASK = 0xFF,
		INSTANCE_DATA_FLAGS_FADE_SHIFT = 24,
		INSTANCE_DATA_FLAGS_FADE_MASK = 0xFFUL << INSTANCE_DATA_FLAGS_FADE_SHIFT
	};

	// When changing any of these enums, remember to change the corresponding enums in the shader files as well.
	enum {
		SCREEN_SPACE_EFFECTS_FLAGS_USE_SSAO = (1 << 0),
		SCREEN_SPACE_EFFECTS_FLAGS_USE_SSIL = (1 << 1),
		SCREEN_SPACE_EFFECTS_FLAGS_USE_SSR = (1 << 2),
		SCREEN_SPACE_EFFECTS_FLAGS_RESOLVE_SSR = (1 << 3),
		SCREEN_SPACE_EFFECTS_FLAGS_USE_SSCS = (1 << 4),
		// The path tracer's transparent pass reads front_layer_reflection in place of SSR.
		SCREEN_SPACE_EFFECTS_FLAGS_FRONT_LAYER_REFLECTION = (1 << 5),
		// The opaque passes read the traced shadow mask (rt_shadow_mask) in place of the traced lights' shadow maps; the
		// others (the transparent pass) keep the shadow maps, as in HDRP and URP.
		SCREEN_SPACE_EFFECTS_FLAGS_USE_RT_SHADOW_MASK = (1 << 6),
	};

	struct SceneState {
		// This struct is loaded into Set 1 - Binding 1, populated at start of rendering a frame, must match with shader code
		struct UBO {
			uint32_t cluster_shift;
			uint32_t cluster_width;
			uint32_t cluster_type_size;
			uint32_t max_cluster_element_count_div_32;

			uint32_t ss_effects_flags;
			float ssao_light_affect;
			float ssao_ao_affect;
			uint32_t pad1;

			float sdf_to_bounds[16];

			int32_t sdf_offset[3];
			uint32_t pad2;

			int32_t sdf_size[3];
			uint32_t gi_upscale_for_msaa;

			uint32_t volumetric_fog_enabled;
			float volumetric_fog_inv_length;
			float volumetric_fog_detail_spread;
			uint32_t volumetric_fog_pad;
		};

		struct PushConstantUbershader {
			SceneShaderForwardClustered::ShaderSpecialization specialization;
			SceneShaderForwardClustered::UbershaderConstants constants;
		};

		struct PushConstant {
			uint32_t base_index; //
			uint32_t uv_offset; //packed
			uint32_t multimesh_motion_vectors_current_offset;
			uint32_t multimesh_motion_vectors_previous_offset;
			PushConstantUbershader ubershader;
		};

		struct InstanceData {
			float transform[12];
			float compressed_aabb_position[4];
			float compressed_aabb_size[3];
			uint32_t material_feedback_index;
			float uv_scale[4];
			uint32_t flags;
			uint32_t instance_uniforms_ofs; //base offset in global buffer for instance variables
			uint32_t gi_offset; //GI information when using lightmapping (VCT or lightmap index)
			uint32_t layer_mask;
			float prev_transform[12];
			float lightmap_uv_scale[4];
#ifdef REAL_T_IS_DOUBLE
			float model_precision[4];
			float prev_model_precision[4];
#endif

			// These setters allow us to copy the data over with operation when using floats.
			inline void set_lightmap_uv_scale(const Rect2 &p_rect) {
#ifdef REAL_T_IS_DOUBLE
				lightmap_uv_scale[0] = p_rect.position.x;
				lightmap_uv_scale[1] = p_rect.position.y;
				lightmap_uv_scale[2] = p_rect.size.x;
				lightmap_uv_scale[3] = p_rect.size.y;
#else
				Rect2 *rect = reinterpret_cast<Rect2 *>(lightmap_uv_scale);
				*rect = p_rect;
#endif
			}

			inline void set_compressed_aabb(const AABB &p_aabb) {
#ifdef REAL_T_IS_DOUBLE
				compressed_aabb_position[0] = p_aabb.position.x;
				compressed_aabb_position[1] = p_aabb.position.y;
				compressed_aabb_position[2] = p_aabb.position.z;

				compressed_aabb_size[0] = p_aabb.size.x;
				compressed_aabb_size[1] = p_aabb.size.y;
				compressed_aabb_size[2] = p_aabb.size.z;
#else
				Vector3 *compressed_aabb_position_vec3 = reinterpret_cast<Vector3 *>(compressed_aabb_position);
				Vector3 *compressed_aabb_size_vec3 = reinterpret_cast<Vector3 *>(compressed_aabb_size);
				*compressed_aabb_position_vec3 = p_aabb.position;
				*compressed_aabb_size_vec3 = p_aabb.size;
#endif
			}

			inline void set_uv_scale(const Vector4 &p_uv_scale) {
#ifdef REAL_T_IS_DOUBLE
				uv_scale[0] = p_uv_scale.x;
				uv_scale[1] = p_uv_scale.y;
				uv_scale[2] = p_uv_scale.z;
				uv_scale[3] = p_uv_scale.w;
#else
				Vector4 *uv_scale_vec4 = reinterpret_cast<Vector4 *>(uv_scale);
				*uv_scale_vec4 = p_uv_scale;
#endif
			}
		};

		static_assert(std::is_trivially_destructible_v<InstanceData>);
		static_assert(std::is_trivially_constructible_v<InstanceData>);

		// Per drawn element, in sorted order: the data that depends on the pass, and the slots holding the rest.
		// Matches ElementData in scene_forward_clustered_inc.glsl.
		struct ElementData {
			uint32_t instance_slot;
			uint32_t surface_slot;
			uint32_t flags;
			uint32_t gi_offset;
		};
		static_assert(sizeof(ElementData) == 16);

		UBO ubo;

		LocalVector<RID> uniform_buffers;
		LocalVector<RID> implementation_uniform_buffers;
		uint32_t used_uniform_buffer_count = 0;

		LightmapData lightmaps[MAX_LIGHTMAPS];
		RID lightmap_ids[MAX_LIGHTMAPS];
		bool lightmap_has_sh[MAX_LIGHTMAPS];
		bool lightmap_has_specular[MAX_LIGHTMAPS];
		uint32_t lightmaps_used = 0;
		uint32_t max_lightmaps;
		RID lightmap_buffer;

		MultiUmaBuffer<1u> instance_buffer[RENDER_LIST_MAX] = { MultiUmaBuffer<1u>("RENDER_LIST_OPAQUE"), MultiUmaBuffer<1u>("RENDER_LIST_MOTION"), MultiUmaBuffer<1u>("RENDER_LIST_ALPHA"), MultiUmaBuffer<1u>("RENDER_LIST_SECONDARY"), MultiUmaBuffer<1u>("RENDER_LIST_OIT") };
		ElementData *curr_gpu_ptr[RENDER_LIST_MAX] = {};

		// True when this render can do the WBOIT MRT pass (no MSAA, single view, has buffers).
		bool oit_pass_available = false;

		LightmapCaptureData *lightmap_captures = nullptr;
		uint32_t max_lightmap_captures;
		RID lightmap_capture_buffer;

		RID voxelgi_ids[MAX_VOXEL_GI_INSTANCESS];
		uint32_t voxelgis_used = 0;

		bool used_screen_texture = false;
		bool used_normal_texture = false;
		bool used_depth_texture = false;
		bool used_sss = false;
		bool used_lightmap = false;
		bool used_opaque_stencil = false;
		bool used_opaque_shadow_tracers = false;

		struct ShadowPass {
			uint32_t element_from;
			uint32_t element_count;
			PassMode pass_mode;

			RID rp_uniform_set;
			float lod_distance_multiplier;
			float screen_mesh_lod_threshold;

			RID framebuffer;
			Rect2i rect;
			bool clear_depth;
			bool flip_cull;

			uint32_t uniform_buffer_index;

			int *render_info = nullptr; // Shadow render info of the pass, for its draw calls.
			uint32_t draw_calls = 0;
			int32_t cube_copy = -1; // The cube shadow to copy into the atlas once this pass is drawn (cube_shadow_copies).
			RID static_cubemap; // The depth it is drawn over (RendererLightStorage::SHADOW_STATIC_CACHE_LOAD).

			uint64_t list_key = 0; // Light and pass: sort_reuse and list_stability.
			ListStabilityCategory stability_category = LIST_STABILITY_SHADOW_DIRECTIONAL;
		};

		LocalVector<ShadowPass> shadow_passes;

		void grow_instance_buffer(RenderListType p_render_list, uint32_t p_req_element_count, bool p_append);
	} scene_state;

	static RenderForwardClustered *singleton;

	// rendering/global_illumination/sdfgi/transparent_surface_reflections, read at startup: the scene shader declares the
	// SDFGI cascades (SDFGI_FORWARD_REFLECTIONS) and the smooth surfaces lit in the forward pass trace their reflection
	// through them, as the deferred GI pass does for opaque ones.
	bool sdfgi_forward_reflections = false;
	// rendering/visibility_range/dithered_fade, read on startup.
	enum VisibilityRangeDitheredFade {
		VISIBILITY_RANGE_DITHERED_FADE_DISABLED,
		VISIBILITY_RANGE_DITHERED_FADE_TEMPORAL, // In the views resolved by TAA or a temporal upscaler.
		VISIBILITY_RANGE_DITHERED_FADE_ALWAYS,
	};
	VisibilityRangeDitheredFade visibility_range_dithered_fade = VISIBILITY_RANGE_DITHERED_FADE_DISABLED;
	// rendering/anti_aliasing/quality/material_alpha_antialiasing, read on startup: where an alpha scissor or alpha hash
	// material's alpha antialiasing (alpha to coverage, a multisampling technique) is applied. Where it is not, the
	// material is drawn as one without it: by the opaque passes, with motion vectors, out of the transparent pass.
	enum MaterialAlphaAntialiasing {
		MATERIAL_ALPHA_ANTIALIASING_ALWAYS, // Upstream Godot.
		MATERIAL_ALPHA_ANTIALIASING_NOT_TEMPORAL, // Not in a view without MSAA that TAA or a temporal upscaler resolves.
		MATERIAL_ALPHA_ANTIALIASING_MSAA_ONLY, // Only in the views with MSAA.
	};
	MaterialAlphaAntialiasing material_alpha_antialiasing = MATERIAL_ALPHA_ANTIALIASING_ALWAYS;

	// The path tracer's front layer reflection (rgb, view depth in alpha), read by its transparent pass in place of SSR.
	RID front_layer_reflection;
	// The path tracer's TLAS, which the lights of its transparent pass trace their shadows through (USE_RT_SHADOWS), and
	// the geometry and materials of its instances, for the alpha test.
	RID rt_shadow_tlas;
	RID rt_shadow_geometry_buffer;
	RID rt_shadow_material_buffer;

	// Ray traced shadows of rasterized views (Viewport.ray_traced_shadows, switched at run time), supported on a device
	// that can path trace (GODOT_RT_RASTER_SHADOWS=0 leaves them out): the scene shader declares rt_shadow_mask
	// (RT_RASTER_SHADOWS) and reads it in place of the shadow maps of the lights given a layer
	// (DirectionalLightData / LightData::rt_shadow_index). The mask is traced after the depth pre-pass by
	// _render_raster_rt_shadow_mask(), which the path tracing renderer implements.
	bool raster_rt_shadows_enabled = false;
	// GODOT_RT_RASTER_SHADOWS=1: every view traces them, whatever its Viewport.ray_traced_shadows (benches).
	bool raster_rt_shadows_forced = false;
	// This frame's mask, bound to the opaque pass (white for the others, the transparent pass among them).
	RID raster_rt_shadow_mask;
	// Nothing could be traced this frame: the mask holds light only, and the transparent pass reads it too (it cannot trace,
	// and the traced lights have no shadow map).
	bool raster_rt_shadow_mask_lit = false;
	// p_normal_roughness: the depth pre-pass' normal and roughness (normal_roughness_buffer).
	virtual RID _render_raster_rt_shadow_mask(RenderDataRD *p_render_data, RID p_normal_roughness) { return RID(); }
	// The transparent pass of a view whose mask was traced this frame traces its shadows through the same TLAS (the
	// USE_RT_SHADOWS variants, as the path tracer's transparent pass), and so do the opaque surfaces the mask is wrong for
	// (GeometryInstanceSurfaceDataCache::FLAG_TRACES_OPAQUE_SHADOWS): sets rt_shadow_tlas and its buffers for
	// _setup_render_pass_uniform_set() and returns the alpha test's texture set (RT_SHADOW_TEXTURES_UNIFORM_SET), or an
	// invalid RID to read the shadow maps.
	virtual RID _raster_rt_transparent_shadows_setup(const LocalVector<RID> *&r_buffer_dependencies) {
		r_buffer_dependencies = nullptr;
		return RID();
	}
	// Its volumetric fog traces its lights' shadows through the same TLAS when rendering/pathtracing/volumetric_fog_shadows
	// asks for it (raster_rt_fog_traces_shadows()): fills r_shadows, or returns false to read the shadow maps.
	virtual bool _raster_rt_fog_shadows(const RenderDataRD *p_render_data, RendererRD::Fog::VolumetricFogRayQueryShadows &r_shadows) { return false; }

	bool preserve_front_facing_when_mirrored = false; // rendering/shading/overrides/preserve_front_facing_when_mirrored, read on startup.

	uint32_t _setup_environment(const RenderDataRD *p_render_data, bool p_no_fog, const Size2i &p_screen_size, const Size2 &p_viewport_size, const Color &p_default_bg_color, bool p_opaque_render_buffers = false, bool p_apply_alpha_multiplier = false, bool p_pancake_shadows = false);
	void _setup_voxelgis(const PagedArray<RID> &p_voxelgis);
	void _setup_lightmaps(const RenderDataRD *p_render_data, const PagedArray<RID> &p_lightmaps, const Transform3D &p_cam_transform);
	static uint32_t _count_directional_lights(const RenderDataRD *p_render_data);

	struct MultiMeshRange {
		uint8_t first;
		uint8_t count;
	};

	struct RenderElementInfo {
		enum { MAX_REPEATS = (1 << 20) - 1 };
		// Keep the eight-byte draw record. Larger MultiMeshes use the original draw.
		enum { MAX_CULL_INSTANCES = (1 << 6) - 1 };
		union {
			struct {
				uint32_t lod_index : 8;
				uint32_t uses_softshadow : 1;
				uint32_t uses_projector : 1;
				uint32_t uses_forward_gi : 1;
				uint32_t uses_lightmap : 1;
				uint32_t cube_face_mask : 6; // PASS_MODE_SHADOW_CUBE: the faces that see the element.
				uint32_t uses_dither_fade : 1; // INSTANCE_DATA_FLAG_FADE_DITHER of the element's instance.
				uint32_t uses_lightmap_specular : 1;
				uint32_t multimesh_first : 6;
				uint32_t multimesh_count : 6; // Zero draws the whole MultiMesh.
			};
			uint32_t value;
		};
		uint32_t repeat;
	};

	static_assert(std::is_trivially_destructible_v<RenderElementInfo>);
	static_assert(std::is_trivially_constructible_v<RenderElementInfo>);

	template <PassMode p_pass_mode, uint32_t p_color_pass_flags = 0>
	_FORCE_INLINE_ void _render_list_template(RenderingDevice::DrawListID p_draw_list, RenderingDevice::FramebufferFormatID p_framebuffer_Format, RenderListParameters *p_params, uint32_t p_from_element, uint32_t p_to_element, RenderListSplit *p_split);
	void _render_list(RenderingDevice::DrawListID p_draw_list, RenderingDevice::FramebufferFormatID p_framebuffer_Format, RenderListParameters *p_params, uint32_t p_from_element, uint32_t p_to_element, RenderListSplit *p_split = nullptr);
	uint32_t _render_list_get_split_count(const RenderListParameters *p_params);
	void _render_list_split(RenderListParameters *p_params, uint32_t p_split_count);
	void _render_list_split_part(uint32_t p_part);

	uint64_t _parallel_run(uint32_t p_part_count, uint32_t p_thread_count, ParallelPart p_part);
	void _parallel_helper_task(uint32_t p_index, uint32_t p_epoch);
	bool _parallel_join_run(uint32_t p_generation);
	bool _parallel_run_claimed(uint32_t p_generation, bool p_caller);
	void _parallel_release_groups(bool p_wait);
	void _render_list_with_draw_list(RenderListParameters *p_params, RID p_framebuffer, BitField<RD::DrawFlags> p_draw_flags = RD::DRAW_DEFAULT_ALL, const Vector<Color> &p_clear_color_values = Vector<Color>(), float p_clear_depth_value = 0.0, uint32_t p_clear_stencil_value = 0, const Rect2 &p_region = Rect2());
	// render_mode transparent_motion_vectors: after the transparent pass, the motion vectors of the elements
	// [p_from, p_to) of the transparent list whose material has the render mode, drawn with p_params (the transparent
	// pass' own, its color pass flags with COLOR_PASS_FLAG_MOTION_VECTORS) into the view's color pass framebuffer of those
	// flags (color, velocity and depth). Draws nothing, and begins no draw list, when no such element is there.
	bool _render_transparent_motion_vectors(const RenderListParameters &p_params, uint32_t p_from, uint32_t p_to, const Ref<RenderBufferDataForwardClustered> &p_rb_data, const Rect2 &p_region);

	// render_mode draw_after_upscaler (SceneShaderForwardClustered::ShaderData::draw_after_upscaler). A single view with a
	// temporal resolve whose transparent list has such surfaces leaves them out of its transparent passes
	// (RenderListParameters::exclude_after_upscaler) and draws them in _render_after_temporal_resolve(), called by its
	// post process: unjittered, at the resolved color's resolution, in the transparent list's order.
	struct AfterTemporalResolve {
		bool pending = false;
		const RenderSceneBuffersRD *render_buffers = nullptr; // The view it was prepared for.
		uint32_t uniform_buffer_index = 0; // Its scene data: no jitter, the resolve's resolution.
		Size2i size;
		uint32_t from = 0; // Elements of the transparent list before this one are not looked at (the path tracer's cards).
		RenderListParameters params; // The transparent pass' (its flags without motion vectors or ray traced shadows).
	} after_temporal_resolve;
	// Whether this view draws the draw_after_upscaler surfaces of its transparent list [p_from, end) after its temporal
	// resolve; if so, sets up its scene data. Called before the transparent pass' own _setup_environment(), so that the
	// scene data's uniform buffer stays the transparent pass' for the compositor effects that read it.
	bool _prepare_after_temporal_resolve(const RenderDataRD *p_render_data, bool p_temporal_resolve, uint32_t p_from);
	virtual void _render_after_temporal_resolve(const RenderDataRD *p_render_data, RID p_color_texture, const Size2i &p_color_size) override;

	void _fill_instance_data(RenderListType p_render_list, int *p_render_info = nullptr, uint32_t p_offset = 0, int32_t p_max_elements = -1, bool p_update_buffer = true);
	void _fill_render_list(RenderListType p_render_list, const RenderDataRD *p_render_data, PassMode p_pass_mode, bool p_using_sdfgi = false, bool p_using_opaque_gi = false, bool p_using_motion_pass = false, bool p_append = false, bool p_alpha_only = false);

	class GeometryInstanceForwardClustered;

	// _fill_render_list() over a range of the culled instances. Every instance and surface is written by its own
	// chunk only; what the list, the scene state and the render info get is kept in the chunk and merged in order.
	struct FillRenderListChunk {
		enum {
			USED_SSS = 1 << 0,
			USED_SCREEN_TEXTURE = 1 << 1,
			USED_NORMAL_TEXTURE = 1 << 2,
			USED_DEPTH_TEXTURE = 1 << 3,
			USED_LIGHTMAP = 1 << 4,
			USED_OPAQUE_STENCIL = 1 << 5,
			USED_OPAQUE_SHADOW_TRACERS = 1 << 6,
			USED_PICTURE_CHANGED = 1 << 7,
		};

		uint32_t from_instance = 0;
		uint32_t to_instance = 0;
		LocalVector<GeometryInstanceSurfaceDataCache *> elements; // For the list being filled.
		LocalVector<GeometryInstanceSurfaceDataCache *> alpha_elements;
		LocalVector<GeometryInstanceSurfaceDataCache *> oit_elements;
		LocalVector<GeometryInstanceSurfaceDataCache *> motion_elements;
		LocalVector<GeometryInstanceForwardClustered *> lightmap_captures; // Their index in the frame is set by the merge.
		uint32_t used = 0;
		int64_t visible_primitives = 0;
		int64_t shadow_primitives = 0;
		char padding[64]; // Each thread writes its own chunk: keep the next chunk's fields off this one's cache lines.
	};

	struct FillRenderListParameters {
		const RenderShadowData *cascade = nullptr;
		const AABB *sdf_region = nullptr;
		uint32_t cull_flag = 0;
		RenderListType render_list = RENDER_LIST_OPAQUE;
		const RenderDataRD *render_data = nullptr;
		PassMode pass_mode = PASS_MODE_COLOR;
		bool using_sdfgi = false;
		bool using_opaque_gi = false;
		bool using_motion_pass = false;
		bool alpha_only = false;
		Plane near_plane;
		float z_max = 0.0;
		uint32_t max_lightmap_captures = 0; // Per chunk: the merge checks the total.
		uint64_t frame = 0;
		uint64_t picture_changed_since = UINT64_MAX; // RenderBufferDataForwardClustered::dlss_rr_frame, path traced views only.
		bool dither_fades = false; // This fill dithers visibility range fades (rendering/visibility_range/dithered_fade).
		// This fill sends the surfaces with FLAG_ALPHA_ANTIALIASING_ONLY to the opaque lists
		// (rendering/anti_aliasing/quality/material_alpha_antialiasing).
		bool opaque_alpha_antialiasing = false;
	} fill_render_list_params;

	LocalVector<FillRenderListChunk> fill_render_list_chunks;
	uint32_t list_build_min_instances = 0; // Smallest chunk of instances worth a thread; 0 builds serially.
	uint32_t list_build_max_threads = 0;

	void _fill_render_list_chunk(FillRenderListChunk &p_chunk);
	void _fill_render_list_part(uint32_t p_part);

	// rendering/visibility_range/dithered_fade: whether the color lists of p_render_data's view dither the visibility
	// range fades (not a reflection probe's capture; with "temporal", only a view that TAA or a temporal upscaler
	// resolves). The path tracer follows it for the instances it traces (RenderRaytracing::build_tlas()).
	bool _view_dithers_visibility_range_fades(const RenderDataRD *p_render_data) const;
	// An instance's fade for a view from p_camera_origin, as the instance flags hold it: its visibility range's (fade mode
	// Self), its visibility parent's (Dependencies) and GeometryInstance3D.transparency. r_dither_fade: in a view that
	// dithers them (p_dither_fades), it is a visibility range fade under way, which the opaque passes dither and the
	// path tracer's camera rays drop on the same pixels; a transparency never is.
	static float _instance_fade_alpha(const GeometryInstanceForwardClustered *p_instance, const Vector3 &p_camera_origin, bool p_dither_fades, bool &r_dither_fade);

	// _fill_instance_data() over ranges of elements; whether each element can be drawn with the one before it goes in
	// fill_instance_data_repeats, the runs are counted afterwards in order.
	struct FillInstanceDataParameters {
		RenderListType render_list = RENDER_LIST_OPAQUE;
		uint32_t offset = 0;
		uint32_t count = 0;
		uint32_t part_count = 0;
	} fill_instance_data_params;
	LocalVector<uint8_t> fill_instance_data_repeats;

	void _fill_instance_data_range(RenderListType p_render_list, uint32_t p_offset, uint32_t p_from, uint32_t p_to);
	void _fill_instance_data_part(uint32_t p_part);
#ifdef DEBUG_ENABLED
	// The full per-element record, built only to check the slots against it.
	_FORCE_INLINE_ void _store_instance_data(const GeometryInstanceForwardClustered *p_inst, const GeometryInstanceSurfaceDataCache *p_surface, uint32_t p_flags, uint32_t p_gi_offset, SceneState::InstanceData *r_instance_data);
#endif

	HashMap<Size2i, RID> sdfgi_framebuffer_size_cache;

	struct GeometryInstanceData;
	class GeometryInstanceForwardClustered;

	struct GeometryInstanceLightmapSH {
		Color sh[9];
	};

	// Cached data for drawing surfaces
	struct GeometryInstanceSurfaceDataCache {
		enum {
			FLAG_PASS_DEPTH = 1,
			FLAG_PASS_OPAQUE = 2,
			FLAG_PASS_ALPHA = 4,
			FLAG_PASS_SHADOW = 8,
			// rt_pass_flags only: drawn by the path tracer's raster pass, hidden from its camera rays (render_mode or
			// instance flag pathtracing_rasterized).
			FLAG_PT_RASTERIZED = 16,
			// rt_pass_flags only, with FLAG_PT_RASTERIZED: an opaque or cut-out draw pass of a GPUParticles3D that is a card
			// only because the path tracer does not trace it; traced instead while pt_traces_particles() is true.
			FLAG_PT_PARTICLES_CARD = 32,
			FLAG_USES_SHARED_SHADOW_MATERIAL = 128,
			FLAG_CULL_CASCADE = 256,
			FLAG_USES_SUBSURFACE_SCATTERING = 2048,
			FLAG_USES_SCREEN_TEXTURE = 4096,
			FLAG_USES_DEPTH_TEXTURE = 8192,
			FLAG_USES_NORMAL_TEXTURE = 16384,
			FLAG_USES_DOUBLE_SIDED_SHADOWS = 32768,
			FLAG_USES_PARTICLE_TRAILS = 65536,
			FLAG_USES_MOTION_VECTOR = 131072,
			FLAG_USES_STENCIL = 262144,
			FLAG_USES_OIT = 524288,
			// With FLAG_PASS_ALPHA: ShaderData::uses_alpha_pass_for_alpha_antialiasing_only(). Set only when
			// rendering/anti_aliasing/quality/material_alpha_antialiasing is not "Always".
			FLAG_ALPHA_ANTIALIASING_ONLY = 1048576,
			// ShaderData::traces_opaque_shadows().
			FLAG_TRACES_OPAQUE_SHADOWS = 2097152,
			FLAG_CULL_SDFGI = 4194304,
		};

		union {
			struct {
				uint64_t sort_key1;
				uint64_t sort_key2;
			};
			struct {
				// Needs to be grouped together to be used in RenderElementInfo, as the value is masked directly.
				uint64_t lod_index : 8;
				uint64_t uses_softshadow : 1;
				uint64_t uses_projector : 1;
				uint64_t uses_forward_gi : 1;
				uint64_t uses_lightmap : 1;
				// "uses_lightmap_specular" is excluded as there are no more available bits.

				// Sorted based on optimal order for respecting priority and reducing the amount of rebinding of shaders, materials,
				// and geometry. This current order was found to be the most optimal in large projects. If you wish to measure
				// differences, refer to RenderingDeviceGraph and the methods available to print statistics for draw lists.
				uint64_t depth_layer : 4;
				uint64_t surface_index : 8;
				uint64_t geometry_id : 32;
				uint64_t material_id_hi : 8;

				uint64_t material_id_lo : 24;
				uint64_t shader_id : 32;
				uint64_t priority : 8;
			};
		} sort;

		RSE::PrimitiveType primitive = RSE::PRIMITIVE_MAX;
		uint32_t flags = 0;
		uint32_t rt_pass_flags = 0;
		uint32_t surface_index = 0;
		bool uses_lightmap_specular = false;
		uint32_t color_pass_inclusion_mask = 0;
		// Written by the last color fill, as color_pass_inclusion_mask: this view draws the surface (one with
		// FLAG_ALPHA_ANTIALIASING_ONLY) from its opaque lists, without its alpha antialiasing. Read by the passes drawn
		// from that fill (depth prepass, opaque color pass, motion vectors), which must agree on the pixels they keep.
		bool alpha_antialiasing_disabled = false;

		void *surface = nullptr;
		// The mesh `surface` belongs to: the instance's own, a MultiMesh's, or one of a particles node's draw passes. What
		// identifies the surface with `surface_index` (the path tracer's BLAS cache): the instance's base does not for particles.
		RID mesh;
		RID material_uniform_set;
		SceneShaderForwardClustered::ShaderData *shader = nullptr;
		SceneShaderForwardClustered::MaterialData *material = nullptr;
		// The material this surface draws with: the surface's own, one of its next passes or the instance's overlay. Empty
		// for the default material. The path tracer traces each surface with it.
		RID material_rid;

		void *surface_shadow = nullptr;
		RID material_uniform_set_shadow;
		SceneShaderForwardClustered::ShaderData *shader_shadow = nullptr;
		MultiMeshRange multimesh_range = {};

		mutable Transform3D cached_final_transform;
		mutable bool cached_final_transform_valid = false;

		// Set on the surface's own material pass. next_pass and overlay passes reuse the surface but are not traced.
		bool rt_base_pass = false;
		// Material the surface was added with (override, surface or mesh material, or the default).
		RID rt_material;

		mutable RID rt_deformed_handle;
		// RenderRaytracing::tlas_build_serial of the build that put this surface in the TLAS to be peeled
		// (rendering/pathtracing/max_transparency_layers): the raster transparent pass leaves it out.
		mutable uint64_t rt_peeled_build = 0;

		uint32_t surface_slot = UINT32_MAX; // Its place in surface_slots.

		// Set by _sort_reuse_apply(): the check that last marked it, and its place in the order kept for that list.
		uint32_t sort_reuse_mark = 0;
		uint32_t sort_reuse_index = 0;

		GeometryInstanceSurfaceDataCache *next = nullptr;
		GeometryInstanceForwardClustered *owner = nullptr;
		SelfList<GeometryInstanceSurfaceDataCache> compilation_dirty_element;
		SelfList<GeometryInstanceSurfaceDataCache> compilation_all_element;

		GeometryInstanceSurfaceDataCache() :
				compilation_dirty_element(this), compilation_all_element(this) {}
	};

	class GeometryInstanceForwardClustered : public RenderGeometryInstanceBase {
	public:
		enum TransformStatus {
			NONE,
			MOVED,
			TELEPORTED,
		};

		// RT-hot fields, read together per instance every frame.
		// Heap-allocated procedural RT state. Only created when the instance is procedural.
		RTProceduralState *rt_procedural = nullptr;
		// Dense index unique among live geometry instances; recycled after geometry_instance_free.
		uint32_t rt_index = UINT32_MAX;
		// Number of nodes in surface_caches.
		uint32_t rt_surface_count = 0;
		// Renewed whenever surface_caches or the procedural state change; never repeats across instances or over time.
		uint64_t rt_surfaces_version = 0;
		GeometryInstanceSurfaceDataCache *surface_caches = nullptr;
		TransformStatus transform_status = TransformStatus::MOVED;
		Transform3D prev_transform;

		// lightmap
		RID lightmap_instance;
		Rect2 lightmap_uv_scale;
		uint32_t lightmap_slice_index;
		GeometryInstanceLightmapSH *lightmap_sh = nullptr;
		// Its RendererRD::PTProbes slot while the path tracer's raster pass draws it, else -1.
		int32_t pt_probe_slot = -1;

		//used during rendering

		uint32_t gi_offset_cache = 0;
		uint8_t cube_face_mask = 0; // Faces of the cube shadow being gathered that see it (_render_shadow_cube_gather()).
		bool store_transform_cache = true;
		RID transforms_uniform_set;
		uint32_t instance_count = 0;
		uint32_t trail_steps = 1;
		bool can_sdfgi = false;
		// A MultiMesh's motion vector offsets for this frame: looked up by the first list fill of the frame that meets the
		// instance, read by the other fills and by every draw.
		uint64_t multimesh_motion_frame = UINT64_MAX;
		uint32_t multimesh_motion_current_offset = 0;
		uint32_t multimesh_motion_previous_offset = 0;
		bool multimesh_uses_motion = false;
		bool using_projectors = false;
		bool using_softshadows = false;

		//used during setup
		uint64_t prev_transform_change_frame = 0xFFFFFFFF;
		uint64_t last_aged_frame = 0;
		uint64_t created_frame = 0; // Pending frame of the first set_transform(): no motion history before it.
		uint64_t picture_changed_frame = 0; // Pending frame of the last set_picture_changed().
		RID voxel_gi_instances[MAX_VOXEL_GI_INSTANCESS_PER_INSTANCE];
		SelfList<GeometryInstanceForwardClustered> dirty_list_element;

		uint32_t instance_slot = UINT32_MAX; // Its place in instance_slots.
		bool instance_slot_dirty = false;

		GeometryInstanceForwardClustered() :
				dirty_list_element(this) {}

		virtual void _mark_dirty() override;
		void _mark_instance_slot_dirty();

		virtual void set_layer_mask(uint32_t p_layer_mask) override;

		virtual void set_transform(const Transform3D &p_transform, const AABB &p_aabb, const AABB &p_transformed_aabb) override;
		virtual void reset_motion_vectors() override;
		virtual void set_picture_changed() override;
		virtual bool get_shadow_caster_state(const Vector3 &p_lod_origin, float p_lod_distance_multiplier, float p_screen_mesh_lod_threshold, ShadowCasterState &r_state) const override;
		virtual bool get_motion_history(MotionHistory &r_history) const override;
		virtual void set_motion_history(const MotionHistory &p_history) override;
		virtual void set_use_lightmap(RID p_lightmap_instance, const Rect2 &p_lightmap_uv_scale, int p_lightmap_slice_index) override;
		virtual void set_lightmap_capture(const Color *p_sh9) override;

		RTProceduralState *_ensure_procedural_state();
		void _free_procedural_state();
		void _renew_rt_surfaces_version();

		virtual void set_rt_procedural(bool p_procedural, const AABB &p_aabb) override;
		virtual void set_rt_procedural_bounds(const Vector<float> &p_aabb_data, bool p_expose_bounds) override;

		virtual void clear_light_instances() override {}
		virtual void pair_light_instance(const RID p_light_instance, RSE::LightType light_type, uint32_t placement_idx) override {}
		virtual void pair_reflection_probe_instances(const RID *p_reflection_probe_instances, uint32_t p_reflection_probe_instance_count) override {}
		virtual void pair_decal_instances(const RID *p_decal_instances, uint32_t p_decal_instance_count) override {}
		virtual void pair_voxel_gi_instances(const RID *p_voxel_gi_instances, uint32_t p_voxel_gi_instance_count) override;

		virtual void set_softshadow_projector_pairing(bool p_softshadow, bool p_projector) override;

		void age_out_motion(uint64_t p_frame);
	};

	// Data that belongs to the geometry instance, one slot per instance, rewritten only when it changes. Matches
	// InstanceSlotData in scene_forward_clustered_inc.glsl.
	struct InstanceSlotData {
		float transform[12];
		float prev_transform[12];
		uint32_t layer_mask;
		uint32_t instance_uniforms_ofs;
		uint32_t pad[2];
		float lightmap_uv_scale[4];
#ifdef REAL_T_IS_DOUBLE
		float model_precision[4];
		float prev_model_precision[4];
#endif
	};

	struct InstanceSlots {
		LocalVector<InstanceSlotData> data;
		LocalVector<GeometryInstanceForwardClustered *> owners;
		LocalVector<uint32_t> free_slots;
		LocalVector<uint32_t> dirty;
		SpinLock dirty_lock;

#ifdef DEBUG_ENABLED
		// Debug check: every element is also built as an InstanceData and compared with its slots;
		// a difference is a change that did not mark the slot dirty.
		bool check = false;
		uint64_t frame = 0;
		uint32_t frames = 0;
		uint64_t slots_written = 0;
		SafeNumeric<uint64_t> checked;
		SafeNumeric<uint64_t> mismatches;
		Mutex first_mismatch_mutex;
		String first_mismatch;
#endif
	} instance_slots;

	// Data that belongs to the mesh surface, one slot per surface cache, written when the cache is built (a mesh change
	// rebuilds the caches). Matches SurfaceSlotData in scene_forward_clustered_inc.glsl.
	struct SurfaceSlotData {
		float compressed_aabb_position[4];
		float compressed_aabb_size[3];
		// Texture streaming: the material's entry in the feedback buffer (UINT32_MAX: none). Upstream writes it in every
		// element's InstanceData; here _fill_instance_data() registers the material each frame and updates the slot.
		uint32_t material_feedback_index;
		float uv_scale[4];
	};

#ifdef REAL_T_IS_DOUBLE
	static_assert(sizeof(InstanceSlotData) == 160);
#else
	static_assert(sizeof(InstanceSlotData) == 128);
#endif
	static_assert(sizeof(SurfaceSlotData) == 48);

	struct SurfaceSlots {
		LocalVector<SurfaceSlotData> data;
		LocalVector<uint32_t> free_slots;
		LocalVector<uint32_t> dirty; // Built since the last upload.
	} surface_slots;

	// Slots on the GPU: a persistently mapped buffer with one copy per frame in flight, brought up to date with the slots
	// written since it was last mapped. Mapped once per frame by the first list fill, before any draw is recorded.
	struct SlotUploadBuffer {
		uint32_t slot_size = 0;
		RID buffer;
		uint32_t capacity = 0;
		uint8_t *mapped = nullptr;
		uint64_t mapped_frame = UINT64_MAX;
		LocalVector<LocalVector<uint32_t>> written; // Slots written in each of the last maps (one per copy).
		LocalVector<uint32_t> last_written_map; // Only read for slots in the written lists.
		uint32_t map_index = 0;
		uint32_t full_writes = 0; // Maps left that must write every slot (after the buffer was created or grown).

		void ensure(uint32_t p_slot_count);
		void upload(uint32_t p_slot_count, const uint8_t *p_slots, Span<uint32_t> p_dirty, uint64_t p_frame);
		void free();
	};
	SlotUploadBuffer instance_slot_buffer;
	SlotUploadBuffer surface_slot_buffer;
	LocalVector<uint32_t> instance_slots_written; // Scratch of _instance_slots_flush().

	void _slot_buffers_upload();
	void _slot_buffers_append_uniforms(LocalVector<RD::Uniform> &r_uniforms);

	void _surface_slot_alloc(GeometryInstanceSurfaceDataCache *p_surface);
	void _surface_slot_free(GeometryInstanceSurfaceDataCache *p_surface);

	void _instance_slot_alloc(GeometryInstanceForwardClustered *p_instance);
	void _instance_slot_free(GeometryInstanceForwardClustered *p_instance);
	void _instance_slots_flush();
	static void _instance_slot_compute(const GeometryInstanceForwardClustered *p_instance, InstanceSlotData &r_data);
#ifdef DEBUG_ENABLED
	void _instance_slot_check(const GeometryInstanceForwardClustered *p_instance, const GeometryInstanceSurfaceDataCache *p_surface, const SceneState::InstanceData &p_data);
#endif

	// These are not used in the Forward+ path, it has different light clustering tech.
	virtual uint32_t get_max_lights_total() override { return 0; }
	virtual uint32_t get_max_lights_per_mesh() override { return 0; }

	static void _geometry_instance_dependency_changed(Dependency::DependencyChangedNotification p_notification, DependencyTracker *p_tracker);
	static void _geometry_instance_dependency_deleted(const RID &p_dependency, DependencyTracker *p_tracker);

	SelfList<GeometryInstanceForwardClustered>::List geometry_instance_dirty_list;
	SelfList<GeometryInstanceSurfaceDataCache>::List geometry_surface_compilation_dirty_list;
	SelfList<GeometryInstanceSurfaceDataCache>::List geometry_surface_compilation_all_list;

	PagedAllocator<GeometryInstanceForwardClustered> geometry_instance_alloc;
	PagedAllocator<GeometryInstanceSurfaceDataCache> geometry_instance_surface_alloc;
	LocalVector<uint32_t> geometry_instance_rt_index_free_list;
	uint32_t geometry_instance_rt_index_count = 0;
	uint64_t geometry_instance_rt_surfaces_version = 0;
	PagedAllocator<GeometryInstanceLightmapSH> geometry_instance_lightmap_sh;

	struct SurfacePipelineData {
		// What the pipeline keys take from the mesh surface and the shadow pass' one (their vertex formats and primitives):
		// no pointer to them, so the data outlives the mesh (ShaderData::precompiled_surfaces).
		uint64_t surface_format = 0;
		uint64_t surface_shadow_format = 0;
		RSE::PrimitiveType primitive = RSE::PRIMITIVE_TRIANGLES;
		RSE::PrimitiveType primitive_shadow = RSE::PRIMITIVE_TRIANGLES;
		SceneShaderForwardClustered::ShaderData *shader = nullptr;
		SceneShaderForwardClustered::ShaderData *shader_shadow = nullptr;
		bool instanced = false;
		bool particles = false;
		bool fades = false; // PipelineSurface::fades, for a layout prepared without its instance.
		bool uses_opaque = false;
		bool uses_transparent = false;
		bool uses_depth = false;
		bool can_use_lightmap = false;
		// Drawn by a path traced view's raster passes (RenderForwardClusteredPT::_render_scene()) as a card: an opaque or
		// cut-out surface the camera rays leave out (GeometryInstanceSurfaceDataCache::FLAG_PT_RASTERIZED).
		bool pt_rasterized = false;
		// Drawn into DLSS-RR's transparency layer by a path traced view (_rr_transparency_layer_surface()).
		bool pt_rr_transparency_layer = false;
		// Can be drawn by a path traced view's transparent pass (rt_pass_flags' FLAG_PASS_ALPHA, or an alpha faded
		// instance): its pipelines with RT shadows, whose variants its material compiles on demand.
		bool pt_transparent = false;
	};

	struct GlobalPipelineData {
		union {
			uint32_t key;

			struct {
				uint32_t texture_samples : 3;
				uint32_t use_reflection_probes : 1;
				uint32_t use_separate_specular : 1;
				uint32_t use_motion_vectors : 1;
				uint32_t use_normal_and_roughness : 1;
				uint32_t use_lightmaps : 1;
				uint32_t use_voxelgi : 1;
				uint32_t use_sdfgi : 1;
				uint32_t use_multiview : 1;
				uint32_t use_16_bit_shadows : 1;
				uint32_t use_32_bit_shadows : 1;
				uint32_t use_shadow_cubemaps : 1;
				uint32_t use_shadow_dual_paraboloid : 1;
				uint32_t use_rt_shadows : 1;
				// The transparent pass of a view under an upscaler that reads the color's alpha as its reactive mask
				// (RenderListParameters::no_reactive_alpha).
				uint32_t use_no_reactive_alpha : 1;
				// A path traced view's rasterized cards (SurfacePipelineData::pt_rasterized).
				uint32_t use_pt_rasterized_cards : 1;
				// Their material pass for DLSS-RR's guides (RenderForwardClusteredPT::_rr_rasterized_guides_enabled()).
				uint32_t use_pt_rr_guides : 1;
				// DLSS-RR's transparency layer (SurfacePipelineData::pt_rr_transparency_layer).
				uint32_t use_pt_rr_transparency_layer : 1;
				// The surfaces of render_mode draw_after_upscaler drawn after a temporal upscaler (into the upscaled color)
				// or after TAA (into the internal color): _render_after_temporal_resolve().
				uint32_t use_after_upscaler : 1;
				uint32_t use_after_taa : 1;
			};
		};
	};

	GlobalPipelineData global_pipeline_data_compiled = {};
	GlobalPipelineData global_pipeline_data_required = {};
	GlobalPipelineData preload_pipeline_data = {};
	enum class PreloadCache {
		OUTSIDE_UPDATE,
		EMPTY,
		READY,
	};
	PreloadCache preload_cache = PreloadCache::OUTSIDE_UPDATE;
	bool preload_group_key_initialized = false;
	void _update_preload_requirements();
	virtual void _add_rt_preload_requirements(RID p_environment, RID p_viewport, const Ref<RenderSceneBuffersRD> &p_buffers, bool p_dlss, GlobalPipelineData &r_requirements) {}
	// The key of global_pipeline_data_required for the meshes loading in other threads (mesh_generate_pipelines()): the render
	// thread sets the bits of the former one by one. Set again whenever pipelines are compiled for new requirements.
	SafeNumeric<uint32_t> global_pipeline_data_published;

	typedef Pair<SceneShaderForwardClustered::ShaderData *, SceneShaderForwardClustered::ShaderData::PipelineKey> ShaderPipelinePair;
	struct PipelineBatch {
		Vector<ShaderPipelinePair> entries;
		bool preload_group = false;
	};

	void _update_global_pipeline_data_requirements_from_project();
	void _update_global_pipeline_data_requirements_from_light_storage();
	void _geometry_instance_add_surface_with_material(GeometryInstanceForwardClustered *ginstance, uint32_t p_surface, SceneShaderForwardClustered::MaterialData *p_material, uint32_t p_material_id, uint32_t p_shader_id, RID p_mesh, RID p_material_rid);
	void _geometry_instance_add_surface_with_material_chain(GeometryInstanceForwardClustered *ginstance, uint32_t p_surface, SceneShaderForwardClustered::MaterialData *p_material, RID p_mat_src, RID p_mesh, bool p_rt_base_pass);
	void _geometry_instance_add_surface(GeometryInstanceForwardClustered *ginstance, uint32_t p_surface, RID p_material, RID p_mesh);
	void _geometry_instance_update(RenderGeometryInstance *p_geometry_instance);
	virtual PreloadResult _preload_pipeline_surface(RID p_shader, const RenderingServerTypes::PipelineSurface &p_surface) override;
	PreloadResult _submit_mesh_surface(SurfacePipelineData &p_surface, const GlobalPipelineData &p_global, bool p_hint, PipelineBatch *r_pipeline_pairs, bool p_record = true, bool p_incremental = false, bool p_prepare_offscreen = false);
	void _mesh_compile_pipeline_for_surface(SceneShaderForwardClustered::ShaderData *p_shader, uint64_t p_surface_format, bool p_ubershader, bool p_instanced_surface, RSE::PipelineSource p_source, SceneShaderForwardClustered::ShaderData::PipelineKey &r_pipeline_key, PipelineBatch *r_pipeline_pairs = nullptr);
	// p_record: the surface joins its shader's precompiled surfaces (false when they are compiled again from there).
	void _mesh_compile_pipelines_for_surface(const SurfacePipelineData &p_surface, const GlobalPipelineData &p_global, RSE::PipelineSource p_source, PipelineBatch *r_pipeline_pairs = nullptr, bool p_record = true);
	// The on-demand advanced groups (SceneShaderForwardClustered::AdvancedFeature) a surface's precompiled pipelines need.
	void _request_advanced_groups_for_surface(const SurfacePipelineData &p_surface, const GlobalPipelineData &p_global);
	// The material pass' on-demand group for every material of a filled list (the bakes).
	void _request_material_pass_groups(RenderListType p_render_list);
	static SceneShaderForwardClustered::ShaderData::PrecompiledSurface _precompiled_surface_from_data(const SurfacePipelineData &p_surface);
	SurfacePipelineData _precompiled_surface_to_data(SceneShaderForwardClustered::ShaderData *p_shader, const SceneShaderForwardClustered::ShaderData::PrecompiledSurface &p_surface);
	// When a global requirement changed: the pipelines of every shader's precompiled surfaces, for the new requirements,
	// shader by shader as their compilation ends (never waiting for it).
	void _update_precompiled_surfaces(bool p_requirements_changed);
	bool precompiled_surfaces_update_pending = false;
	void _mesh_generate_all_pipelines_for_surface_cache(GeometryInstanceSurfaceDataCache *p_surface_cache, const GlobalPipelineData &p_global);
	void _update_dirty_geometry_instances();
	void _update_dirty_geometry_pipelines();

	// A path traced view draws the transparent surfaces of such a shader into DLSS-RR's transparency layer
	// (RenderForwardClusteredPT::_rr_transparency_layer_surface(), which the pipeline compilation reads too).
	static bool _rr_transparency_layer_shader(const SceneShaderForwardClustered::ShaderData *p_shader, bool p_pt_rasterized);
	// The attachments of the rasterized cards' material pass for DLSS-RR's guides (RenderForwardClusteredPT::_render_scene()):
	// albedo, view normal, ORM, emission, view depth, and a depth buffer of its own. Its pipelines are compiled with them.
	static constexpr int PT_RR_MATERIAL_ATTACHMENT_COUNT = 6;
	static const RD::DataFormat pt_rr_material_formats[PT_RR_MATERIAL_ATTACHMENT_COUNT];
	static uint32_t _pt_rr_material_usage_bits(int p_attachment);
	static RD::FramebufferFormatID _get_pt_rr_material_framebuffer_format_for_pipeline();
	static RD::FramebufferFormatID _get_pt_rr_transparency_layer_framebuffer_format_for_pipeline(RD::DataFormat p_color_format, bool p_can_be_storage);
	// DLSS-RR's transparency layer: a color texture of the view's color format, with the view's depth.
	static constexpr uint32_t PT_RR_TRANSPARENCY_LAYER_USAGE_BITS = RD::TEXTURE_USAGE_COLOR_ATTACHMENT_BIT | RD::TEXTURE_USAGE_SAMPLING_BIT | RD::TEXTURE_USAGE_CAN_COPY_FROM_BIT;

	// Path tracing: the materials of the surfaces built since the path tracer last took them, so that their hit groups
	// compile when the instances are created (a loading screen), not when they first enter the TLAS. Filled only once a
	// view has path-traced (RenderForwardClusteredPT), duplicates included.
	bool rt_precache_materials_enabled = false;
	LocalVector<RID> rt_precache_materials;
	void _rt_precache_surface_material(const GeometryInstanceSurfaceDataCache *p_surface);
	void _rt_precache_all_surface_materials();

	// rendering/pathtracing/trace_gpu_particles: the path tracer traces this GPUParticles3D's opaque and cut-out draw
	// passes (RenderRaytracing::build_tlas(), one TLAS instance per particle) instead of drawing them as cards
	// (FLAG_PT_PARTICLES_CARD). Not with trails, nor where the TLAS instances cannot be written on the GPU.
	static bool pt_traces_particles(const GeometryInstanceForwardClustered *p_instance);
	// The same for one of its surfaces: those drawn as cards only because the particles were not traced.
	static bool pt_traces_particles_surface(const GeometryInstanceSurfaceDataCache *p_surface);
	static bool _cull_surface(GeometryInstanceSurfaceDataCache *p_surface, const FillRenderListParameters &p_params);

	// Global data about the scene that can be used to pre-allocate resources without relying on culling.
	struct GlobalSurfaceData {
		bool screen_texture_used = false;
		bool normal_texture_used = false;
		bool depth_texture_used = false;
		bool sss_used = false;
	} global_surface_data;

	/* Render List */

	// SortArray is not stable: ties are ordered by surface address so the same surfaces sort the same way every frame.
	// Equal keys stay contiguous, so instancing is unchanged.
	static inline bool sort_ties_by_surface = true;

	struct RenderList {
		LocalVector<GeometryInstanceSurfaceDataCache *> elements;
		LocalVector<RenderElementInfo> element_info;

		void clear() {
			elements.clear();
			element_info.clear();
		}

		// The sorts compare copies of the keys (SortKeyElement, SortDepthElement), which gives the same order as these
		// comparators without reading the scattered surfaces again at every comparison.
		struct SortByKey {
			_FORCE_INLINE_ bool operator()(const GeometryInstanceSurfaceDataCache *A, const GeometryInstanceSurfaceDataCache *B) const {
				if (A->sort.sort_key2 == B->sort.sort_key2 && A->sort.sort_key1 == B->sort.sort_key1) {
					return sort_ties_by_surface && A < B;
				}
				return (A->sort.sort_key2 == B->sort.sort_key2) ? (A->sort.sort_key1 < B->sort.sort_key1) : (A->sort.sort_key2 < B->sort.sort_key2);
			}
		};

		struct SortKeyElement {
			uint64_t sort_key2;
			uint64_t sort_key1;
			GeometryInstanceSurfaceDataCache *surface;
		};

		struct SortKeyElementLess {
			_FORCE_INLINE_ bool operator()(const SortKeyElement &A, const SortKeyElement &B) const {
				if (A.sort_key2 == B.sort_key2 && A.sort_key1 == B.sort_key1) {
					return sort_ties_by_surface && A.surface < B.surface;
				}
				return (A.sort_key2 == B.sort_key2) ? (A.sort_key1 < B.sort_key1) : (A.sort_key2 < B.sort_key2);
			}
		};

		static void fill_sort_keys(GeometryInstanceSurfaceDataCache *const *p_elements, uint32_t p_count, SortKeyElement *r_keys);

		void sort_by_key() {
			sort_by_key_range(0, elements.size());
		}

		void sort_by_key_range(uint32_t p_from, uint32_t p_size);

		struct SortByDepth {
			_FORCE_INLINE_ bool operator()(const GeometryInstanceSurfaceDataCache *A, const GeometryInstanceSurfaceDataCache *B) const {
				return (A->owner->depth < B->owner->depth);
			}
		};

		void sort_by_depth() { //used for shadows

			SortArray<GeometryInstanceSurfaceDataCache *, SortByDepth> sorter;
			sorter.sort(elements.ptr(), elements.size());
		}

		struct SortByReverseDepthAndPriority {
			_FORCE_INLINE_ bool operator()(const GeometryInstanceSurfaceDataCache *A, const GeometryInstanceSurfaceDataCache *B) const {
				if (A->sort.priority == B->sort.priority && A->owner->depth == B->owner->depth) {
					return sort_ties_by_surface && A < B;
				}
				return (A->sort.priority == B->sort.priority) ? (A->owner->depth > B->owner->depth) : (A->sort.priority < B->sort.priority);
			}
		};

		struct SortDepthElement {
			uint32_t priority;
			float depth;
			GeometryInstanceSurfaceDataCache *surface;
		};

		struct SortDepthElementLess {
			_FORCE_INLINE_ bool operator()(const SortDepthElement &A, const SortDepthElement &B) const {
				if (A.priority == B.priority && A.depth == B.depth) {
					return sort_ties_by_surface && A.surface < B.surface;
				}
				return (A.priority == B.priority) ? (A.depth > B.depth) : (A.priority < B.priority);
			}
		};

		void sort_by_reverse_depth_and_priority(); // Used for alpha.

		_FORCE_INLINE_ void add_element(GeometryInstanceSurfaceDataCache *p_element) {
			elements.push_back(p_element);
		}
	};

	RenderList render_list[RENDER_LIST_MAX];

	// Shadow passes are filled one after the other, since filling writes per-pass values on shared instances and surfaces.
	// The values the sort and the instance data need are copied per element, so _render_shadow_build() can then process
	// all passes at once on several threads.
	struct ShadowElement {
		uint64_t sort_key1;
		uint64_t sort_key2;
		GeometryInstanceSurfaceDataCache *surface;
		uint32_t flags;
		uint32_t gi_offset;
		uint8_t cube_face_mask; // PASS_MODE_SHADOW_CUBE.
		MultiMeshRange multimesh_range;
	};

	struct ShadowElementByKey {
		_FORCE_INLINE_ bool operator()(const ShadowElement &A, const ShadowElement &B) const {
			// Equal keys then by cube face mask (only elements seen by the same faces draw instanced together), then by surface.
			if (A.sort_key2 == B.sort_key2 && A.sort_key1 == B.sort_key1) {
				if (A.cube_face_mask != B.cube_face_mask) {
					return A.cube_face_mask < B.cube_face_mask;
				}
				return sort_ties_by_surface && A.surface < B.surface;
			}
			return (A.sort_key2 == B.sort_key2) ? (A.sort_key1 < B.sort_key1) : (A.sort_key2 < B.sort_key2);
		}
	};

	struct ShadowSortRun {
		uint32_t from = 0;
		uint32_t count = 0;
	};

	struct ShadowSortRunLarger {
		_FORCE_INLINE_ bool operator()(const ShadowSortRun &A, const ShadowSortRun &B) const {
			return A.count != B.count ? A.count > B.count : A.from < B.from;
		}
	};

	LocalVector<ShadowElement> shadow_elements; // Parallel to render_list[RENDER_LIST_SECONDARY].elements.
	LocalVector<ShadowElement> shadow_merge_buffer;
	LocalVector<ShadowSortRun> shadow_sort_runs; // Largest first, so the long sorts start first.
	LocalVector<uint8_t> shadow_repeats; // Per element: drawn with the previous one.
	LocalVector<uint8_t> shadow_pass_begins; // Per element: first of its pass.
	uint32_t shadow_instance_part_count = 0;
	bool shadow_build_parallel = true;
	bool shadow_build_merge = true; // Off: a pass cut in several sort runs is drawn run after run, unmerged.

	// The main view's lists are sorted in parallel: a large opaque list in runs merged afterwards, the others whole.
	struct OpaqueSortRun {
		uint32_t from = 0;
		uint32_t count = 0;
	};
	bool list_sort_parallel = true;
	LocalVector<OpaqueSortRun> opaque_sort_runs;
	LocalVector<RenderList::SortKeyElement> opaque_sort_keys; // The runs, sorted in place, then merged.
	LocalVector<RenderList::SortKeyElement> opaque_merge_keys;

	uint8_t main_sort_reused[RENDER_LIST_MAX] = {}; // SortReuseResult.

	void _sort_render_lists(uint64_t p_view_key);
	void _sort_render_lists_part(uint32_t p_part);

	// Each sorted list keeps its last order; ties are broken by surface, so that order is unique and can be reused as is,
	// or merged with the elements that are new or changed, sorted apart.
	// A freed surface cache stays allocated two frames, so a kept order never points to a freed or reused address.
	struct SortReuseEntry {
		const GeometryInstanceSurfaceDataCache *surface = nullptr;
		uint64_t sort_key1 = 0;
		uint64_t sort_key2 = 0;
		uint32_t extra = 0; // Alpha lists: the instance's depth (its bits). Shadow passes: the cube face mask.
	};
	struct SortReuseList {
		LocalVector<SortReuseEntry> entries;
		uint64_t frame = 0;
	};
	enum SortReuseResult : uint8_t {
		SORT_REUSE_NONE, // Sorted from scratch.
		SORT_REUSE_WHOLE, // The kept order as it was.
		SORT_REUSE_MERGED, // The kept order of the elements that kept their inputs, merged with the others sorted apart.
	};
	struct SortReuse {
		bool enabled = true;
#ifdef DEBUG_ENABLED
		bool check = false; // Sorts every reused list anyway and compares the orders.
#endif
		uint32_t mark = 0;
		uint64_t frame = 0;
		HashMap<uint64_t, SortReuseList> lists;
		LocalVector<GeometryInstanceSurfaceDataCache *> scratch;
		LocalVector<GeometryInstanceSurfaceDataCache *> fresh;
		LocalVector<ShadowElement> shadow_scratch;
		LocalVector<ShadowElement> shadow_fresh;
		LocalVector<uint8_t> kept; // Per kept element: still in the list with the same inputs.
		LocalVector<uint8_t> shadow_pass_reused; // SortReuseResult.
	} sort_reuse;

	struct RetiredSurfaceCache {
		GeometryInstanceSurfaceDataCache *surface = nullptr;
		uint64_t frame = 0;
	};
	LocalVector<RetiredSurfaceCache> retired_surface_caches; // In the order they were freed.
	uint64_t surface_caches_freed = 0; // For the statistics.
	// The path tracer's entries of freed surfaces (GeometryInstanceSurfaceDataCache::rt_deformed_handle), which nothing
	// reaches any more: RenderRaytracing::prepare_frame() frees them.
	LocalVector<RID> rt_orphaned_deformed_handles;

	void _surface_cache_free(GeometryInstanceSurfaceDataCache *p_surface);
	void _sort_reuse_begin_frame();

	static _FORCE_INLINE_ GeometryInstanceSurfaceDataCache *_sort_reuse_surface(GeometryInstanceSurfaceDataCache *p_surface) { return p_surface; }
	static _FORCE_INLINE_ GeometryInstanceSurfaceDataCache *_sort_reuse_surface(const ShadowElement &p_element) { return p_element.surface; }
	static SortReuseEntry _sort_reuse_entry(const GeometryInstanceSurfaceDataCache *p_surface, bool p_depth);
	static SortReuseEntry _sort_reuse_entry(const ShadowElement &p_element, bool p_depth);
	SortReuseList *_sort_reuse_list(uint64_t p_key);
	template <typename T>
	SortReuseResult _sort_reuse_apply(uint64_t p_key, T *p_elements, uint32_t p_count, bool p_depth, LocalVector<T> &r_scratch, LocalVector<T> &r_fresh);
	static void _sort_reuse_merge(GeometryInstanceSurfaceDataCache **r_elements, const LocalVector<GeometryInstanceSurfaceDataCache *> &p_kept, const LocalVector<GeometryInstanceSurfaceDataCache *> &p_fresh, bool p_depth);
	static void _sort_reuse_merge(ShadowElement *r_elements, const LocalVector<ShadowElement> &p_kept, LocalVector<ShadowElement> &p_fresh, bool p_depth);
	template <typename T>
	void _sort_reuse_store(uint64_t p_key, const T *p_elements, uint32_t p_count, bool p_depth);
#ifdef DEBUG_ENABLED
	template <typename T, typename Comparator>
	void _sort_reuse_verify(const T *p_elements, uint32_t p_count, const char *p_list);
#endif
	bool shadow_build_deferred = false;

	void _render_shadow_build();
	void _render_shadow_sort_part(uint32_t p_part);
	void _render_shadow_instance_part(uint32_t p_part);
	void _render_shadow_instance_range(uint32_t p_from, uint32_t p_to);

	virtual void _update_shader_quality_settings() override;

	/* Effects */

	RendererRD::TAA *taa = nullptr;
	RendererRD::FSR2Effect *fsr2_effect = nullptr;
	RendererRD::FSR3UpscalerEffect *fsr3_upscaler_effect = nullptr;
	RendererRD::DLSSEffect *dlss_effect = nullptr;
	RendererRD::FSRFrameGenerationEffect *fsr_frame_generation_effect = nullptr;
	RendererRD::SSEffects *ss_effects = nullptr;

#ifdef METAL_MFXTEMPORAL_ENABLED
	RendererRD::MFXTemporalEffect *mfx_temporal_effect = nullptr;
#endif
	RendererRD::MotionVectorsStore *motion_vectors_store = nullptr;

	/* Cluster builder */

	ClusterBuilderSharedDataRD cluster_builder_shared;
	ClusterBuilderRD *current_cluster_builder = nullptr;

	/* SDFGI */
	void _update_sdfgi(RenderDataRD *p_render_data);

	/* Volumetric fog */
	RID shadow_sampler;

	void _update_volumetric_fog(Ref<RenderSceneBuffersRD> p_render_buffers, RID p_environment, const Projection &p_cam_projection, const Transform3D &p_cam_transform, const Transform3D &p_prev_cam_inv_transform, RID p_shadow_atlas, int p_directional_light_count, bool p_use_directional_shadows, int p_positional_light_count, int p_voxel_gi_count, const PagedArray<RID> &p_fog_volumes, const RendererRD::Fog::VolumetricFogRayQueryShadows *p_ray_query_shadows = nullptr);

	/* Render shadows */

	void _render_shadow_pass(RID p_light, RID p_shadow_atlas, int p_pass, const PagedArray<RenderGeometryInstance *> &p_instances, float p_lod_distance_multiplier = 0, float p_screen_mesh_lod_threshold = 0.0, bool p_open_pass = true, bool p_close_pass = true, bool p_clear_region = true, RenderingServerTypes::RenderInfo *p_render_info = nullptr, const Size2i &p_viewport_size = Size2i(1, 1), const Transform3D &p_main_cam_transform = Transform3D(), RendererLightStorage::ShadowStaticCache p_static_cache = RendererLightStorage::SHADOW_STATIC_CACHE_NONE);
	void _render_shadow_begin();
	void _render_shadow_append(RID p_framebuffer, const PagedArray<RenderGeometryInstance *> &p_instances, const Projection &p_projection, const Transform3D &p_transform, float p_zfar, float p_bias, float p_normal_bias, bool p_reverse_cull_face, bool p_use_dp, bool p_use_dp_flip, bool p_use_pancake, float p_lod_distance_multiplier = 0.0, float p_screen_mesh_lod_threshold = 0.0, const Rect2i &p_rect = Rect2i(), bool p_flip_y = false, bool p_clear_region = true, bool p_begin = true, bool p_end = true, RenderingServerTypes::RenderInfo *p_render_info = nullptr, const Size2i &p_viewport_size = Size2i(1, 1), const Transform3D &p_main_cam_transform = Transform3D(), bool p_cube_layered = false);

	// Cube omni shadows with their 6 faces in one pass: the 6 caster lists of a light are merged into
	// cube_shadow_instances, each instance once with the faces that see it (cube_face_mask).
	enum {
		CUBE_SHADOW_ALL_FACES = 6,
	};
	bool shadow_cube_one_pass = false;
	RendererRD::ShadowWatch *shadow_watch = nullptr; // Wagnard/godot#1 diagnostic.
	// The gathered cube lights share one shadow session; each light's cubemap is copied into the atlas right after its
	// draw list, before the next light reuses the cubemap.
	bool cube_shadow_batching = false;
	struct CubeShadowCopy {
		RID light;
		RID cubemap;
		RID atlas_fb;
		Rect2i atlas_rect;
		uint32_t atlas_size = 1;
		Vector2i dual_paraboloid_offset;
		float z_near = 0.0;
		float z_far = 0.0;
	};
	LocalVector<CubeShadowCopy> cube_shadow_copies;
	void _render_shadow_cube_copy(const CubeShadowCopy &p_copy);
	PagedArrayPool<RenderGeometryInstance *> cube_shadow_instance_pool;
	PagedArray<RenderGeometryInstance *> cube_shadow_instances;
	LocalVector<bool> cube_shadow_rendered; // Per entry of RenderDataRD::cube_shadows, this frame.
	bool _render_shadow_cube_gather(const RenderDataRD *p_render_data, uint32_t p_first);
	void _render_shadow_cube_release();
	void _render_shadow_process();
	void _render_shadow_end();

	/* Render Scene */
	void _process_ssao(Ref<RenderSceneBuffersRD> p_render_buffers, RID p_environment, const RID *p_normal_buffers, const Projection *p_projections);
	void _process_ssil(Ref<RenderSceneBuffersRD> p_render_buffers, RID p_environment, const RID *p_normal_buffers, const Projection *p_projections, const Transform3D &p_transform);
	void _process_ssr(Ref<RenderSceneBuffersRD> p_render_buffers, RID p_environment, const RID *p_normal_slices, const Projection *p_projections, const Vector3 *p_eye_offsets, const Transform3D &p_transform);
	void _process_sscs(Ref<RenderSceneBuffersRD> p_render_buffers, const Projection *p_projections, const Transform3D &p_transform, const LocalVector<RID> &p_contact_shadow_lights, float p_taa_frame_count);
	void _copy_framebuffer_to_ss_effects(Ref<RenderSceneBuffersRD> p_render_buffers, bool p_use_ssil, bool p_use_ssr);
	void _setup_lights_cluster_decals(RenderDataRD *p_render_data, uint32_t &r_directional_light_count, uint32_t &r_positional_light_count, bool p_raster_decals = true);
	void _pre_opaque_render(RenderDataRD *p_render_data, bool p_use_ssao, bool p_use_ssil, bool p_use_ssr, bool p_use_sscs, bool p_use_gi, const RID *p_normal_roughness_slices, const RID *p_voxel_gi_buffer_slices);
	void _process_sss(Ref<RenderSceneBuffersRD> p_render_buffers, const Projection &p_camera);

	/* Debug */
	void _debug_draw_cluster(Ref<RenderSceneBuffersRD> p_render_buffers);

protected:
	// The probes of the path tracer's rasterized instances (RenderForwardClusteredPT): while pt_probes_fill is set, an
	// instance with a probe is lit by its SH as by a lightmap capture, scaled by pt_probe_sh_scale (the inverse of the
	// IBL exposure normalization the capture is multiplied by: the probes are in the traced image's units).
	RendererRD::PTProbes *pt_probes = nullptr;
	bool pt_probes_fill = false;
	float pt_probe_sh_scale = 1.0;

	/* setup */

	virtual RID _render_buffers_get_normal_texture(Ref<RenderSceneBuffersRD> p_render_buffers) override;
	virtual RID _render_buffers_get_velocity_texture(Ref<RenderSceneBuffersRD> p_render_buffers) override;

	virtual void environment_set_ssao_quality(RSE::EnvironmentSSAOQuality p_quality, bool p_half_size, float p_adaptive_target, int p_blur_passes, float p_fadeout_from, float p_fadeout_to) override;
	virtual void environment_set_ssil_quality(RSE::EnvironmentSSILQuality p_quality, bool p_half_size, float p_adaptive_target, int p_blur_passes, float p_fadeout_from, float p_fadeout_to) override;
	virtual void environment_set_ssr_half_size(bool p_half_size) override;
	virtual void environment_set_ssr_roughness_quality(RSE::EnvironmentSSRRoughnessQuality p_quality) override;

	virtual void sub_surface_scattering_set_quality(RSE::SubSurfaceScatteringQuality p_quality) override;
	virtual void sub_surface_scattering_set_scale(float p_scale, float p_depth_scale) override;

	/* Rendering */

	virtual void _render_scene(RenderDataRD *p_render_data, const Color &p_default_bg_color) override;
	virtual void _render_buffers_debug_draw(const RenderDataRD *p_render_data) override;

	// 3D scaling/upscaling shared between the raster and raytraced render paths.
	enum Scale3DMode {
		SCALE_3D_NONE,
		SCALE_3D_FSR2,
		SCALE_3D_MFX,
		SCALE_3D_DLSS,
		SCALE_3D_FSR3,
	};

	// Optional DLSS Ray Reconstruction guide buffers. Supplied by the caller so
	// the shared upscaler does not depend on the raytracing subsystem (the
	// raytraced path fills these in; the raster path leaves them inactive).
	struct DLSSRRGuideBuffers {
		bool active = false;
		RID diffuse_albedo;
		RID specular_albedo;
		RID normal_roughness;
		RID specular_hit_dist;
		// rendering/pathtracing/specular_motion_vectors: RR takes them instead of specular_hit_dist.
		RID specular_motion_vectors;
		RID color_before_transparency;
		// The unshaded transparent effects, drawn apart for RR to upscale without denoising (DLSS-RR Integration Guide, 3.4.10).
		RID transparency_layer;
		// In place of the depth buffer: a transparent surface's where its reflection dominates (RenderRaytracing::dlss_rr_get_depth()).
		RID depth;
	};

	Scale3DMode _resolve_scale_3d_mode(Ref<RenderSceneBuffersRD> p_render_buffers) const;
	void _render_3d_upscaling(const RenderDataRD *p_render_data, Scale3DMode p_scale_type, bool p_using_taa, double p_time_step, const DLSSRRGuideBuffers &p_dlss_rr, bool p_motion_vectors_complete);
	// Whether this render feeds FSR frame generation (which requires motion vectors), and its inputs once depth and
	// motion vectors are final. With DLSS upscaling the DLSS pass hands them over instead.
	bool _feeds_fsr_frame_generation(const RenderDataRD *p_render_data) const;
	void _decode_motion_vectors(const RenderDataRD *p_render_data, RID p_depth, uint32_t p_view);
	void _prepare_fsr_frame_generation(const RenderDataRD *p_render_data, double p_time_step, bool p_motion_vectors_complete);
	virtual void _free_rt_viewport_state(RenderSceneBuffersRD *p_render_buffers);
	// The view's environment and viewport ask for path tracing, whether or not it can trace this frame
	// (pathtracing_is_used()).
	virtual bool _pathtracing_is_wanted(RID p_env, RID p_viewport) const { return false; }
	// Compiles pipelines a subclass draws the surface with, after the surface cache's own were queued.
	virtual void _mesh_generate_extra_pipelines_for_surface_cache(GeometryInstanceSurfaceDataCache *p_surface_cache) {}
	// A surface whose vertex() output the path tracer takes from the raster vertex shader (rendering/pathtracing/
	// vertex_capture_mode) rather than from its displacement compute pass: RenderRaytracing::_displace_surfaces() makes
	// them, _rt_record_vertex_captures() draws them. Request i reads its parameters at index i of the parameters buffer.
	struct RTVertexCaptureRequest {
		const GeometryInstanceSurfaceDataCache *surf = nullptr;
		RID output; // The surface's displaced vertex buffer.
		RID blas_positions; // A refit's: the positions its BLAS has.
		uint32_t vertex_count = 0;
		bool recorded = false; // Drawn: false while its shader variant or pipeline compiles.
	};
	virtual void _rt_record_vertex_captures(RID p_params_buffer, RID p_guard_counts, LocalVector<RTVertexCaptureRequest> &r_requests) {}

	virtual void _render_material(const Transform3D &p_cam_transform, const Projection &p_cam_projection, bool p_cam_orthogonal, const PagedArray<RenderGeometryInstance *> &p_instances, RID p_framebuffer, const Rect2i &p_region, float p_exposure_normalization) override;
	virtual void _render_uv2(const PagedArray<RenderGeometryInstance *> &p_instances, RID p_framebuffer, const Rect2i &p_region) override;
	virtual void _render_sdfgi(Ref<RenderSceneBuffersRD> p_render_buffers, const Vector3i &p_from, const Vector3i &p_size, const AABB &p_bounds, const PagedArray<RenderGeometryInstance *> &p_instances, const RID &p_albedo_texture, const RID &p_emission_texture, const RID &p_emission_aniso_texture, const RID &p_geom_facing_texture, float p_exposure_normalization) override;
	virtual void _render_particle_collider_heightfield(RID p_fb, const Transform3D &p_cam_transform, const Projection &p_cam_projection, const PagedArray<RenderGeometryInstance *> &p_instances) override;

public:
	static RenderForwardClustered *get_singleton() { return singleton; }

	// The path tracer draws this shader's surfaces with the raster transparent pass (rt_pass_flags' FLAG_PASS_ALPHA, as a
	// material classifies them): unless the setting is "Always", one that its alpha antialiasing alone makes transparent
	// is traced as a cut-out instead (rendering/anti_aliasing/quality/material_alpha_antialiasing).
	bool rt_uses_alpha_pass(const SceneShaderForwardClustered::ShaderData *p_shader) const {
		return p_shader->rt_uses_alpha_pass() && !(material_alpha_antialiasing != MATERIAL_ALPHA_ANTIALIASING_ALWAYS && p_shader->rt_uses_alpha_pass_for_alpha_antialiasing_only());
	}
	// No ray of the path tracer ever meets a triangle surface of this shader: a transparent one the TLAS leaves out
	// (RenderRaytracing::_front_layer_skipped()). Its hit group is neither precompiled nor baked at export: a 3D texture
	// in godot3d's spell volumes made every such material warn and bake for nothing. pathtracing_rasterized and
	// particle cards apply to opaque surfaces only, so the material alone decides it.
	bool rt_never_traced(const SceneShaderForwardClustered::ShaderData *p_shader, bool p_auto_reflect_effects) const {
		using ShaderData = SceneShaderForwardClustered::ShaderData;
		const ShaderData::RTReflection mode = p_shader->classify_reflection(p_shader->rt, p_auto_reflect_effects);
		return rt_uses_alpha_pass(p_shader) && p_shader->rt_front_layer_skipped(mode) && mode != ShaderData::RT_REFLECTION_ALWAYS;
	}

	// True when FRONT_FACING follows the mesh winding on mirrored instances instead of the screen winding.
	bool is_front_facing_preserved_when_mirrored() const { return preserve_front_facing_when_mirrored; }

	ClusterBuilderSharedDataRD *get_cluster_builder_shared() { return &cluster_builder_shared; }
	RendererRD::SSEffects *get_ss_effects() { return ss_effects; }

	/* callback from updating our lighting UBOs, used to populate cluster builder */
	virtual void setup_added_reflection_probe(const Transform3D &p_transform, const Vector3 &p_half_size) override;
	virtual void setup_added_light(const RSE::LightType p_type, const Transform3D &p_transform, float p_radius, float p_spot_aperture, const Vector2 &p_area_size) override;
	virtual void setup_added_decal(const Transform3D &p_transform, const Vector3 &p_half_size) override;

	virtual void base_uniforms_changed() override;

	/* SDFGI UPDATE */

	virtual void sdfgi_update(const Ref<RenderSceneBuffers> &p_render_buffers, RID p_environment, RID p_viewport, const Vector3 &p_world_position) override;
	virtual int sdfgi_get_pending_region_count(const Ref<RenderSceneBuffers> &p_render_buffers) const override;
	virtual AABB sdfgi_get_pending_region_bounds(const Ref<RenderSceneBuffers> &p_render_buffers, int p_region) const override;
	virtual uint32_t sdfgi_get_pending_region_cascade(const Ref<RenderSceneBuffers> &p_render_buffers, int p_region) const override;
	RID sdfgi_get_ubo() const { return gi.sdfgi_ubo; }

	/* GEOMETRY INSTANCE */

	virtual RenderGeometryInstance *geometry_instance_create(RID p_base) override;
	virtual void geometry_instance_free(RenderGeometryInstance *p_geometry_instance) override;

	virtual uint32_t geometry_instance_get_pair_mask() override;

	/* PIPELINES */

	virtual void mesh_generate_pipelines(RID p_mesh, bool p_background_compilation, RID p_override_shader, int p_surface) override;
	virtual uint32_t get_pipeline_compilations(RSE::PipelineSource p_source) override;

	/* SHADER LIBRARY */

	virtual BakeGroups get_shader_bake_groups(BitField<FeatureBits> p_feature_bits) const override;
	virtual String get_name() const override;

	virtual bool free(RID p_rid) override;

	virtual void update() override;

	RenderForwardClustered();
	~RenderForwardClustered();
};
} // namespace RendererSceneRenderImplementation
