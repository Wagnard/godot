/**************************************************************************/
/*  render_forward_clustered.cpp                                          */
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

#include "render_forward_clustered.h"

#include "core/config/project_settings.h"
#include "core/object/worker_thread_pool.h"
#include "core/os/os.h"
#include "servers/rendering/renderer_rd/effects/camera_reprojection.h"
#include "servers/rendering/renderer_rd/environment/fog.h"
#include "servers/rendering/renderer_rd/framebuffer_cache_rd.h"
#include "servers/rendering/renderer_rd/pipeline_sample_capture.h"
#include "servers/rendering/renderer_rd/renderer_compositor_rd.h"
#include "servers/rendering/renderer_rd/storage_rd/light_storage.h"
#include "servers/rendering/renderer_rd/storage_rd/mesh_storage.h"
#include "servers/rendering/renderer_rd/storage_rd/particles_storage.h"
#include "servers/rendering/renderer_rd/storage_rd/texture_storage.h"
#include "servers/rendering/renderer_rd/uniform_set_cache_rd.h"
#include "servers/rendering/rendering_device.h"
#include "servers/rendering/rendering_server_default.h"
#include "servers/rendering/storage/ltc_lut.gen.h"

#include "modules/modules_enabled.gen.h"

#ifdef MODULE_TEXTURE_STREAMING_ENABLED
#include "modules/texture_streaming/texture_streaming.h"
#endif

#ifdef _MSC_VER
#include <intrin.h>
#endif

using namespace RendererSceneRenderImplementation;

#define PRELOAD_PIPELINES_ON_SURFACE_CACHE_CONSTRUCTION 1

#define FADE_ALPHA_PASS_THRESHOLD 0.999

void RenderForwardClustered::RenderBufferDataForwardClustered::ensure_specular() {
	ERR_FAIL_NULL(render_buffers);

	if (!render_buffers->has_texture(RB_SCOPE_FORWARD_CLUSTERED, RB_TEX_SPECULAR)) {
		bool msaa = render_buffers->get_msaa_3d() != RSE::VIEWPORT_MSAA_DISABLED;
		render_buffers->create_texture(RB_SCOPE_FORWARD_CLUSTERED, RB_TEX_SPECULAR, get_specular_format(), get_specular_usage_bits(msaa, false, render_buffers->get_can_be_storage()));
		if (msaa) {
			render_buffers->create_texture(RB_SCOPE_FORWARD_CLUSTERED, RB_TEX_SPECULAR_MSAA, get_specular_format(), get_specular_usage_bits(false, msaa, render_buffers->get_can_be_storage()), render_buffers->get_texture_samples());
		}
	}
}

void RenderForwardClustered::RenderBufferDataForwardClustered::ensure_normal_roughness_texture() {
	ERR_FAIL_NULL(render_buffers);

	if (!render_buffers->has_texture(RB_SCOPE_FORWARD_CLUSTERED, RB_TEX_NORMAL_ROUGHNESS)) {
		bool msaa = render_buffers->get_msaa_3d() != RSE::VIEWPORT_MSAA_DISABLED;
		render_buffers->create_texture(RB_SCOPE_FORWARD_CLUSTERED, RB_TEX_NORMAL_ROUGHNESS, get_normal_roughness_format(), get_normal_roughness_usage_bits(msaa, false, render_buffers->get_can_be_storage()));
		if (msaa) {
			render_buffers->create_texture(RB_SCOPE_FORWARD_CLUSTERED, RB_TEX_NORMAL_ROUGHNESS_MSAA, get_normal_roughness_format(), get_normal_roughness_usage_bits(false, msaa, render_buffers->get_can_be_storage()), render_buffers->get_texture_samples());
		}
	}
}

void RenderForwardClustered::RenderBufferDataForwardClustered::ensure_voxelgi() {
	ERR_FAIL_NULL(render_buffers);

	if (!render_buffers->has_texture(RB_SCOPE_FORWARD_CLUSTERED, RB_TEX_VOXEL_GI)) {
		bool msaa = render_buffers->get_msaa_3d() != RSE::VIEWPORT_MSAA_DISABLED;
		render_buffers->create_texture(RB_SCOPE_FORWARD_CLUSTERED, RB_TEX_VOXEL_GI, get_voxelgi_format(), get_voxelgi_usage_bits(msaa, false, render_buffers->get_can_be_storage()));
		if (msaa) {
			render_buffers->create_texture(RB_SCOPE_FORWARD_CLUSTERED, RB_TEX_VOXEL_GI_MSAA, get_voxelgi_format(), get_voxelgi_usage_bits(false, msaa, render_buffers->get_can_be_storage()), render_buffers->get_texture_samples());
		}
	}
}

void RenderForwardClustered::RenderBufferDataForwardClustered::ensure_oit() {
	ERR_FAIL_NULL(render_buffers);

	if (!render_buffers->has_texture(RB_SCOPE_FORWARD_CLUSTERED, RB_TEX_OIT_ACCUM)) {
		// WBOIT targets are only used without MSAA (MSAA keeps the premul fallback).
		const uint32_t usage = RD::TEXTURE_USAGE_COLOR_ATTACHMENT_BIT | RD::TEXTURE_USAGE_SAMPLING_BIT;
		render_buffers->create_texture(RB_SCOPE_FORWARD_CLUSTERED, RB_TEX_OIT_ACCUM, RD::DATA_FORMAT_R16G16B16A16_SFLOAT, usage);
		render_buffers->create_texture(RB_SCOPE_FORWARD_CLUSTERED, RB_TEX_OIT_REVEAL, RD::DATA_FORMAT_R8_UNORM, usage);
	}
}

RID RenderForwardClustered::RenderBufferDataForwardClustered::get_oit_fb() {
	ERR_FAIL_NULL_V(render_buffers, RID());
	ensure_oit();

	RID accum = render_buffers->get_texture(RB_SCOPE_FORWARD_CLUSTERED, RB_TEX_OIT_ACCUM);
	RID reveal = render_buffers->get_texture(RB_SCOPE_FORWARD_CLUSTERED, RB_TEX_OIT_REVEAL);
	RID depth = render_buffers->get_depth_texture();

	return FramebufferCacheRD::get_singleton()->get_cache_multiview(1, accum, reveal, depth);
}

void RenderForwardClustered::_composite_oit(Ref<RenderBufferDataForwardClustered> p_rb_data) {
	RID accum = p_rb_data->get_oit_accum();
	RID reveal = p_rb_data->get_oit_reveal();
	RID dest_fb = p_rb_data->get_color_only_fb();

	RID default_sampler = RendererRD::MaterialStorage::get_singleton()->sampler_rd_get_default(RSE::CANVAS_ITEM_TEXTURE_FILTER_NEAREST, RSE::CANVAS_ITEM_TEXTURE_REPEAT_DISABLED);

	RD::Uniform u_accum(RD::UNIFORM_TYPE_SAMPLER_WITH_TEXTURE, 0, Vector<RID>({ default_sampler, accum }));
	RD::Uniform u_reveal(RD::UNIFORM_TYPE_SAMPLER_WITH_TEXTURE, 1, Vector<RID>({ default_sampler, reveal }));

	RID shader = oit_resolve.shader.version_get_shader(oit_resolve.shader_version, 0);
	ERR_FAIL_COND(shader.is_null());
	RID uniform_set = UniformSetCacheRD::get_singleton()->get_cache(shader, 0, u_accum, u_reveal);

	RD::DrawListID draw_list = RD::get_singleton()->draw_list_begin(dest_fb, RD::DRAW_DEFAULT_ALL);
	RD::get_singleton()->draw_list_bind_render_pipeline(draw_list, oit_resolve.pipeline.get_render_pipeline(RD::INVALID_FORMAT_ID, RD::get_singleton()->framebuffer_get_format(dest_fb)));
	RD::get_singleton()->draw_list_bind_uniform_set(draw_list, uniform_set, 0);
	RD::get_singleton()->draw_list_draw(draw_list, false, 1, 3);
	RD::get_singleton()->draw_list_end();
}

void RenderForwardClustered::RenderBufferDataForwardClustered::ensure_fsr2(RendererRD::FSR2Effect *effect) {
	if (fsr2_context == nullptr) {
		fsr2_context = effect->create_context(render_buffers->get_internal_size(), render_buffers->get_target_size());
	}
}

bool RenderForwardClustered::RenderBufferDataForwardClustered::ensure_fsr3(RendererRD::FSR3UpscalerEffect *effect) {
	if (fsr3_context == nullptr) {
		fsr3_context = effect->create_context(render_buffers->get_internal_size(), render_buffers->get_target_size());
	}
	return fsr3_context != nullptr;
}

void RenderForwardClustered::RenderBufferDataForwardClustered::ensure_dlss(RendererRD::DLSSEffect *effect, bool p_alpha_upscaling) {
	if (dlss_context != nullptr && dlss_context->alpha_upscaling != p_alpha_upscaling) {
		// The viewport's transparency changed: the NGX feature must be created again (see DLSSContext::alpha_upscaling).
		memdelete(dlss_context);
		dlss_context = nullptr;
	}
	if (dlss_context == nullptr) {
		dlss_context = effect->create_context(render_buffers->get_internal_size(), render_buffers->get_target_size());
		dlss_context->alpha_upscaling = p_alpha_upscaling;
	}
}

#ifdef METAL_MFXTEMPORAL_ENABLED
bool RenderForwardClustered::RenderBufferDataForwardClustered::ensure_mfx_temporal(RendererRD::MFXTemporalEffect *p_effect) {
	if (mfx_temporal_context == nullptr) {
		RendererRD::MFXTemporalEffect::CreateParams params;
		params.input_size = render_buffers->get_internal_size();
		params.output_size = render_buffers->get_target_size();
		params.input_format = render_buffers->get_base_data_format();
		params.depth_format = render_buffers->get_depth_format(false, false, render_buffers->get_can_be_storage());
		params.motion_format = render_buffers->get_velocity_format();
		params.reactive_format = render_buffers->get_base_data_format(); // Reactive is derived from input.
		params.output_format = render_buffers->get_base_data_format();
		params.motion_vector_scale = render_buffers->get_internal_size();
		mfx_temporal_context = p_effect->create_context(params);
		return true;
	}
	return false;
}
#endif

void RenderForwardClustered::RenderBufferDataForwardClustered::free_data() {
	// JIC, should already have been cleared
	if (render_buffers) {
		render_buffers->clear_context(RB_SCOPE_FORWARD_CLUSTERED);
		render_buffers->clear_context(RB_SCOPE_SSDS);
		render_buffers->clear_context(RB_SCOPE_SSIL);
		render_buffers->clear_context(RB_SCOPE_SSAO);
		render_buffers->clear_context(RB_SCOPE_SSR);

		// Path-tracing subclass frees its per-viewport RT/DLSS-RR state (no-op otherwise).
		if (RenderForwardClustered *rfc = RenderForwardClustered::get_singleton()) {
			rfc->_free_rt_viewport_state(render_buffers);
		}
		render_buffers->clear_context(RB_SCOPE_SSCS);
	}

	if (cluster_builder) {
		memdelete(cluster_builder);
		cluster_builder = nullptr;
	}

	if (fsr2_context) {
		memdelete(fsr2_context);
		fsr2_context = nullptr;
	}

	if (fsr3_context) {
		memdelete(fsr3_context);
		fsr3_context = nullptr;
	}

#ifdef METAL_MFXTEMPORAL_ENABLED
	if (mfx_temporal_context) {
		memdelete(mfx_temporal_context);
		mfx_temporal_context = nullptr;
	}
#endif

	if (dlss_context) {
		memdelete(dlss_context);
		dlss_context = nullptr;
	}

	if (!render_sdfgi_uniform_set.is_null() && RD::get_singleton()->uniform_set_is_valid(render_sdfgi_uniform_set)) {
		RD::get_singleton()->free_rid(render_sdfgi_uniform_set);
	}
}

void RenderForwardClustered::RenderBufferDataForwardClustered::configure(RenderSceneBuffersRD *p_render_buffers) {
	if (render_buffers) {
		// JIC
		free_data();
	}

	render_buffers = p_render_buffers;
	ERR_FAIL_NULL(render_buffers);
	pt_image_complete = false;

	if (cluster_builder == nullptr) {
		cluster_builder = memnew(ClusterBuilderRD);
	}
	cluster_builder->set_shared(RenderForwardClustered::get_singleton()->get_cluster_builder_shared());

	RID sampler = RendererRD::MaterialStorage::get_singleton()->sampler_rd_get_default(RSE::CANVAS_ITEM_TEXTURE_FILTER_NEAREST, RSE::CANVAS_ITEM_TEXTURE_REPEAT_DISABLED);
	// Note: Color and depth buffer is only used for our debug mode, we don't support stereo rendering for this.
	cluster_builder->setup(p_render_buffers->get_internal_size(), p_render_buffers->get_max_cluster_elements(), p_render_buffers->get_depth_texture(0), sampler, p_render_buffers->get_internal_texture(0));
}

bool RenderForwardClustered::RenderBufferDataForwardClustered::_use_msaa() const {
	return !single_sample && render_buffers->get_msaa_3d() != RSE::VIEWPORT_MSAA_DISABLED;
}

bool RenderForwardClustered::RenderBufferDataForwardClustered::uses_single_sample_depth() const {
	ERR_FAIL_NULL_V(render_buffers, false);
	return single_sample && render_buffers->get_msaa_3d() != RSE::VIEWPORT_MSAA_DISABLED;
}

RID RenderForwardClustered::RenderBufferDataForwardClustered::get_single_sample_depth() {
	ERR_FAIL_NULL_V(render_buffers, RID());
	if (!render_buffers->has_texture(RB_SCOPE_FORWARD_CLUSTERED, RB_TEX_SINGLE_SAMPLE_DEPTH)) {
		// The format and usage of a viewport's depth without MSAA (RenderSceneBuffersRD::configure()).
		const bool can_be_storage = render_buffers->get_can_be_storage();
		render_buffers->create_texture(RB_SCOPE_FORWARD_CLUSTERED, RB_TEX_SINGLE_SAMPLE_DEPTH, RenderSceneBuffersRD::get_depth_format(false, false, can_be_storage), RenderSceneBuffersRD::get_depth_usage_bits(false, false, can_be_storage));
	}
	return render_buffers->get_texture(RB_SCOPE_FORWARD_CLUSTERED, RB_TEX_SINGLE_SAMPLE_DEPTH);
}

RID RenderForwardClustered::RenderBufferDataForwardClustered::get_single_sample_depth(uint32_t p_layer) {
	get_single_sample_depth();
	return render_buffers->get_texture_slice(RB_SCOPE_FORWARD_CLUSTERED, RB_TEX_SINGLE_SAMPLE_DEPTH, p_layer, 0);
}

RID RenderForwardClustered::RenderBufferDataForwardClustered::_get_depth_attachment() {
	if (_use_msaa()) {
		return render_buffers->get_texture(RB_SCOPE_BUFFERS, RB_TEX_DEPTH_MSAA);
	}
	return uses_single_sample_depth() ? get_single_sample_depth() : render_buffers->get_depth_texture();
}

RID RenderForwardClustered::RenderBufferDataForwardClustered::get_color_only_fb() {
	ERR_FAIL_NULL_V(render_buffers, RID());

	bool use_msaa = _use_msaa();

	RID color = use_msaa ? render_buffers->get_texture(RB_SCOPE_BUFFERS, RB_TEX_COLOR_MSAA) : render_buffers->get_internal_texture();
	RID depth = _get_depth_attachment();

	if (render_buffers->has_texture(RB_SCOPE_VRS, RB_TEXTURE)) {
		RID vrs_texture = render_buffers->get_texture(RB_SCOPE_VRS, RB_TEXTURE);
		return FramebufferCacheRD::get_singleton()->get_cache_multiview(render_buffers->get_view_count(), color, depth, vrs_texture);
	} else {
		return FramebufferCacheRD::get_singleton()->get_cache_multiview(render_buffers->get_view_count(), color, depth);
	}
}

RID RenderForwardClustered::RenderBufferDataForwardClustered::get_color_pass_fb(uint32_t p_color_pass_flags) {
	ERR_FAIL_NULL_V(render_buffers, RID());
	bool use_msaa = _use_msaa();

	int v_count = (p_color_pass_flags & COLOR_PASS_FLAG_MULTIVIEW) ? render_buffers->get_view_count() : 1;
	RID color = use_msaa ? render_buffers->get_texture(RB_SCOPE_BUFFERS, RB_TEX_COLOR_MSAA) : render_buffers->get_internal_texture();

	RID specular;
	if (p_color_pass_flags & COLOR_PASS_FLAG_SEPARATE_SPECULAR) {
		ensure_specular();
		specular = render_buffers->get_texture(RB_SCOPE_FORWARD_CLUSTERED, use_msaa ? RB_TEX_SPECULAR_MSAA : RB_TEX_SPECULAR);
	}

	RID velocity_buffer;
	if (p_color_pass_flags & COLOR_PASS_FLAG_MOTION_VECTORS) {
		render_buffers->ensure_velocity();
		velocity_buffer = render_buffers->get_velocity_buffer(use_msaa);
	}

	RID depth = _get_depth_attachment();

	if (render_buffers->has_texture(RB_SCOPE_VRS, RB_TEXTURE)) {
		RID vrs_texture = render_buffers->get_texture(RB_SCOPE_VRS, RB_TEXTURE);
		return FramebufferCacheRD::get_singleton()->get_cache_multiview(v_count, color, specular, velocity_buffer, depth, vrs_texture);
	} else {
		return FramebufferCacheRD::get_singleton()->get_cache_multiview(v_count, color, specular, velocity_buffer, depth);
	}
}

RID RenderForwardClustered::RenderBufferDataForwardClustered::get_depth_fb(DepthFrameBufferType p_type) {
	ERR_FAIL_NULL_V(render_buffers, RID());
	bool use_msaa = _use_msaa();

	RID depth = _get_depth_attachment();

	switch (p_type) {
		case DEPTH_FB: {
			return FramebufferCacheRD::get_singleton()->get_cache_multiview(render_buffers->get_view_count(), depth);
		} break;
		case DEPTH_FB_ROUGHNESS: {
			ensure_normal_roughness_texture();

			RID normal_roughness_buffer = render_buffers->get_texture(RB_SCOPE_FORWARD_CLUSTERED, use_msaa ? RB_TEX_NORMAL_ROUGHNESS_MSAA : RB_TEX_NORMAL_ROUGHNESS);

			return FramebufferCacheRD::get_singleton()->get_cache_multiview(render_buffers->get_view_count(), depth, normal_roughness_buffer);
		} break;
		case DEPTH_FB_ROUGHNESS_VOXELGI: {
			ensure_normal_roughness_texture();
			ensure_voxelgi();

			RID normal_roughness_buffer = render_buffers->get_texture(RB_SCOPE_FORWARD_CLUSTERED, use_msaa ? RB_TEX_NORMAL_ROUGHNESS_MSAA : RB_TEX_NORMAL_ROUGHNESS);
			RID voxelgi_buffer = render_buffers->get_texture(RB_SCOPE_FORWARD_CLUSTERED, use_msaa ? RB_TEX_VOXEL_GI_MSAA : RB_TEX_VOXEL_GI);

			return FramebufferCacheRD::get_singleton()->get_cache_multiview(render_buffers->get_view_count(), depth, normal_roughness_buffer, voxelgi_buffer);
		} break;
		default: {
			ERR_FAIL_V(RID());
		} break;
	}
}

RID RenderForwardClustered::RenderBufferDataForwardClustered::get_specular_only_fb() {
	bool use_msaa = _use_msaa();

	RID specular = render_buffers->get_texture(RB_SCOPE_FORWARD_CLUSTERED, use_msaa ? RB_TEX_SPECULAR_MSAA : RB_TEX_SPECULAR);

	return FramebufferCacheRD::get_singleton()->get_cache_multiview(render_buffers->get_view_count(), specular);
}

RID RenderForwardClustered::RenderBufferDataForwardClustered::get_velocity_only_fb() {
	bool use_msaa = _use_msaa();

	RID velocity = render_buffers->get_texture(RB_SCOPE_BUFFERS, use_msaa ? RB_TEX_VELOCITY_MSAA : RB_TEX_VELOCITY);

	return FramebufferCacheRD::get_singleton()->get_cache_multiview(render_buffers->get_view_count(), velocity);
}

RD::DataFormat RenderForwardClustered::RenderBufferDataForwardClustered::get_specular_format() {
	return RD::DATA_FORMAT_R16G16B16A16_SFLOAT;
}

uint32_t RenderForwardClustered::RenderBufferDataForwardClustered::get_specular_usage_bits(bool p_resolve, bool p_msaa, bool p_storage) {
	return RenderSceneBuffersRD::get_color_usage_bits(p_resolve, p_msaa, p_storage);
}

RD::DataFormat RenderForwardClustered::RenderBufferDataForwardClustered::get_normal_roughness_format() {
	return RD::DATA_FORMAT_R8G8B8A8_UNORM;
}

uint32_t RenderForwardClustered::RenderBufferDataForwardClustered::get_normal_roughness_usage_bits(bool p_resolve, bool p_msaa, bool p_storage) {
	return RenderSceneBuffersRD::get_color_usage_bits(p_resolve, p_msaa, p_storage);
}

RD::DataFormat RenderForwardClustered::RenderBufferDataForwardClustered::get_voxelgi_format() {
	return RD::DATA_FORMAT_R8G8_UINT;
}

uint32_t RenderForwardClustered::RenderBufferDataForwardClustered::get_voxelgi_usage_bits(bool p_resolve, bool p_msaa, bool p_storage) {
	return RenderSceneBuffersRD::get_color_usage_bits(p_resolve, p_msaa, p_storage);
}

void RenderForwardClustered::setup_render_buffer_data(Ref<RenderSceneBuffersRD> p_render_buffers) {
	Ref<RenderBufferDataForwardClustered> data;
	data.instantiate();
	p_render_buffers->set_custom_data(RB_SCOPE_FORWARD_CLUSTERED, data);

	Ref<RendererRD::GI::RenderBuffersGI> rbgi;
	rbgi.instantiate();
	p_render_buffers->set_custom_data(RB_SCOPE_GI, rbgi);
}

bool RenderForwardClustered::free(RID p_rid) {
	if (RendererSceneRenderRD::free(p_rid)) {
		return true;
	}
	return false;
}

void RenderForwardClustered::update() {
	_update_global_pipeline_data_requirements_from_project();
	_update_global_pipeline_data_requirements_from_light_storage();
	preload_cache = PreloadCache::EMPTY;
	RendererSceneRenderRD::update();
	RendererRD::LightStorage::get_singleton()->shadow_static_cache_free_idle();
	_sort_reuse_begin_frame();
	if (has_pipeline_preload_groups || !pending_pipeline_surfaces.is_empty()) {
		_update_preload_requirements();
		if (has_pipeline_preload_groups && !preload_group_key_initialized) {
			// The first group starts under this key. Only a subsequent change requires replay.
			pipeline_preload_key = preload_pipeline_data.key;
			preload_group_key_initialized = true;
		}
		_update_pipeline_preloads(preload_pipeline_data.key);
	}
	preload_cache = PreloadCache::OUTSIDE_UPDATE;
}

void RenderForwardClustered::_update_preload_requirements() {
	if (preload_cache == PreloadCache::READY) {
		return;
	}
	// Direct mesh hints may be interleaved with viewport commands outside update().
	if (preload_cache == PreloadCache::EMPTY) {
		preload_cache = PreloadCache::READY;
	}
	preload_pipeline_data = global_pipeline_data_required;
	// RendererViewport creates render buffers lazily on the first 3D draw.
	// Until then use the window's requested settings. Once configured, prefer
	// the resolved mode, which includes driver and resolution fallbacks.
	if (const RendererViewport::Viewport *view = _get_pipeline_window()) {
		preload_pipeline_data.texture_samples = _get_pipeline_texture_samples(view);
		const Ref<RenderSceneBuffersRD> rb = view->render_buffers;
		bool upscaling;
		bool dlss;
		bool using_taa;
		if (rb.is_valid()) {
			const Scale3DMode mode = _resolve_scale_3d_mode(rb);
			upscaling = mode != SCALE_3D_NONE;
			dlss = mode == SCALE_3D_DLSS;
			using_taa = rb->get_use_taa();
		} else {
			upscaling = RSE::scaling_3d_mode_type(view->scaling_3d_mode) == RSE::VIEWPORT_SCALING_3D_TYPE_TEMPORAL &&
					(view->fsr_enabled || view->dlss_enabled) && view->scaling_3d_scale < 1.0001f;
			dlss = upscaling && view->scaling_3d_mode == RSE::VIEWPORT_SCALING_3D_MODE_DLSS;
			using_taa = view->use_taa && !upscaling;
		}

		// Live geometry accumulates requirements across views. Preload the
		// current window again when switching back from DLSS or path tracing.
		const bool feeds_fsr_frame_generation = view->frame_generation && RendererRD::FSRFrameGenerationEffect::is_source(view->render_target);
		const bool motion = upscaling || using_taa || view->force_motion_vectors || feeds_fsr_frame_generation || view->debug_draw == RSE::VIEWPORT_DEBUG_DRAW_MOTION_VECTORS;
		if (motion && !preload_pipeline_data.use_motion_vectors) {
			scene_shader.enable_advanced_shader_groups(SceneShaderForwardClustered::ADVANCED_FEATURE_MOTION_VECTORS);
		}
		preload_pipeline_data.use_motion_vectors = motion;
		preload_pipeline_data.use_after_upscaler = upscaling;
		preload_pipeline_data.use_no_reactive_alpha = upscaling && !dlss;
		preload_pipeline_data.use_after_taa = using_taa && !upscaling;
		const RID environment = RSG::scene->camera_get_effective_environment(view->camera, view->scenario);
		_add_rt_preload_requirements(environment, view->self, rb, dlss, preload_pipeline_data);
	}
}

/// RENDERING ///

template <RenderForwardClustered::PassMode p_pass_mode, uint32_t p_color_pass_flags>
void RenderForwardClustered::_render_list_template(RenderingDevice::DrawListID p_draw_list, RenderingDevice::FramebufferFormatID p_framebuffer_Format, RenderListParameters *p_params, uint32_t p_from_element, uint32_t p_to_element, RenderListSplit *p_split) {
	RendererRD::MeshStorage *mesh_storage = RendererRD::MeshStorage::get_singleton();
	RendererRD::ParticlesStorage *particles_storage = RendererRD::ParticlesStorage::get_singleton();
	RD::DrawListID draw_list = p_draw_list;
	RD::FramebufferFormatID framebuffer_format = p_framebuffer_Format;

	//global scope bindings
	RD::get_singleton()->draw_list_bind_uniform_set(draw_list, render_base_uniform_set, SCENE_UNIFORM_SET);
	RD::get_singleton()->draw_list_bind_uniform_set(draw_list, p_params->render_pass_uniform_set, RENDER_PASS_UNIFORM_SET);
	RD::get_singleton()->draw_list_bind_uniform_set(draw_list, scene_shader.default_vec4_xform_uniform_set, TRANSFORMS_UNIFORM_SET);
	if constexpr ((p_color_pass_flags & COLOR_PASS_FLAG_RT_SHADOWS) != 0) {
		RD::get_singleton()->draw_list_bind_uniform_set(draw_list, p_params->rt_shadow_texture_uniform_set, RT_SHADOW_TEXTURES_UNIFORM_SET);
	}

	RID prev_material_uniform_set;

	RID prev_vertex_array_rd;
	RID prev_index_array_rd;
	RID prev_xforms_uniform_set;

	SceneShaderForwardClustered::ShaderData *shader = nullptr;
	SceneShaderForwardClustered::ShaderData *prev_shader = nullptr;
	SceneShaderForwardClustered::ShaderData::PipelineKey pipeline_key;
	uint32_t pipeline_hash = 0;
	uint32_t prev_pipeline_hash = 0;

	bool shadow_pass = (p_pass_mode == PASS_MODE_SHADOW) || (p_pass_mode == PASS_MODE_SHADOW_DP) || (p_pass_mode == PASS_MODE_SHADOW_CUBE);

	SceneState::PushConstant push_constant;

	if constexpr (p_pass_mode == PASS_MODE_DEPTH_MATERIAL) {
		push_constant.uv_offset = Math::make_half_float(p_params->uv_offset.y) << 16;
		push_constant.uv_offset |= Math::make_half_float(p_params->uv_offset.x);
	} else {
		push_constant.uv_offset = 0;
	}

	bool should_request_redraw = false;

	// The vertex arrays of the surfaces met in this list. Looking them up in the mesh storage takes the surface's lock,
	// which threads recording other parts of the same list would fight over for every element of a shared mesh.
	struct VertexArrayCacheEntry {
		void *mesh_surface = nullptr;
		uint64_t input_mask = 0;
		bool input_motion_vectors = false;
		bool point_size_emulated = false;
		RID vertex_array;
		RD::VertexFormatID vertex_format = 0;
	};
	VertexArrayCacheEntry vertex_array_cache[16];

	for (uint32_t i = p_from_element; i < p_to_element; i++) {
		const GeometryInstanceSurfaceDataCache *surf = p_params->elements[i];
		const RenderElementInfo &element_info = p_params->element_info[i];

		if (p_pass_mode == PASS_MODE_COLOR && surf->color_pass_inclusion_mask && (p_color_pass_flags & surf->color_pass_inclusion_mask) == 0) {
			// Some surfaces can be repeated in multiple render lists. We exclude them from being rendered on the color pass based on the
			// features supported by the pass compared to the exclusion mask.
			continue;
		}

		if (p_params->exclude_after_upscaler && surf->shader->draw_after_upscaler) {
			// render_mode draw_after_upscaler: drawn after the temporal resolve (_render_after_temporal_resolve()).
			continue;
		}

		if constexpr (p_pass_mode == PASS_MODE_COLOR) {
			if (p_params->opaque_shadow_tracers != RenderListParameters::OPAQUE_SHADOW_TRACERS_INCLUDE &&
					bool(surf->flags & GeometryInstanceSurfaceDataCache::FLAG_TRACES_OPAQUE_SHADOWS) != (p_params->opaque_shadow_tracers == RenderListParameters::OPAQUE_SHADOW_TRACERS_ONLY)) {
				continue;
			}
		}

		if (surf->owner->instance_count == 0) {
			continue;
		}

		push_constant.base_index = i + p_params->element_offset;

		RID material_uniform_set;
		void *mesh_surface;

		if (shadow_pass || p_pass_mode == PASS_MODE_DEPTH) { //regular depth pass can use these too
			material_uniform_set = surf->material_uniform_set_shadow;
			shader = surf->shader_shadow;
			mesh_surface = surf->surface_shadow;

		} else {
#ifdef DEBUG_ENABLED
			if (unlikely(get_debug_draw_mode() == RSE::VIEWPORT_DEBUG_DRAW_LIGHTING)) {
				material_uniform_set = scene_shader.default_material_uniform_set;
				shader = scene_shader.default_material_shader_ptr;
			} else if (unlikely(get_debug_draw_mode() == RSE::VIEWPORT_DEBUG_DRAW_OVERDRAW)) {
				material_uniform_set = scene_shader.overdraw_material_uniform_set;
				shader = scene_shader.overdraw_material_shader_ptr;
			} else if (unlikely(get_debug_draw_mode() == RSE::VIEWPORT_DEBUG_DRAW_PSSM_SPLITS)) {
				material_uniform_set = scene_shader.debug_shadow_splits_material_uniform_set;
				shader = scene_shader.debug_shadow_splits_material_shader_ptr;
			} else {
#endif
				material_uniform_set = surf->material_uniform_set;
				shader = surf->shader;
				if (p_split == nullptr) {
					surf->material->set_as_used();
				} else if (unlikely(!surf->material->render_target_cache.is_empty())) {
					p_split->used_materials.push_back(surf->material);
				}
#ifdef DEBUG_ENABLED
			}
#endif
			mesh_surface = surf->surface;
		}

		if (!mesh_surface) {
			continue;
		}

		//request a redraw if one of the shaders uses TIME
		if (shader->uses_time) {
			should_request_redraw = true;
		}

		// Mirroring flips the screen winding: either reverse the cull mode or the front face, see preserve_front_facing_when_mirrored.
		const bool mirror = surf->owner->mirror != p_params->reverse_cull;
		const bool flip_front_face = mirror && preserve_front_facing_when_mirrored;
		pipeline_key.front_face = flip_front_face ? RD::POLYGON_FRONT_FACE_COUNTER_CLOCKWISE : RD::POLYGON_FRONT_FACE_CLOCKWISE;

		SceneShaderForwardClustered::ShaderData::CullVariant cull_variant = SceneShaderForwardClustered::ShaderData::CULL_VARIANT_MAX;
		if constexpr (p_pass_mode == PASS_MODE_DEPTH_MATERIAL || p_pass_mode == PASS_MODE_SDF) {
			cull_variant = SceneShaderForwardClustered::ShaderData::CULL_VARIANT_DOUBLE_SIDED;
		} else {
			if constexpr (p_pass_mode == PASS_MODE_SHADOW || p_pass_mode == PASS_MODE_SHADOW_DP || p_pass_mode == PASS_MODE_SHADOW_CUBE) {
				if (surf->flags & GeometryInstanceSurfaceDataCache::FLAG_USES_DOUBLE_SIDED_SHADOWS) {
					cull_variant = SceneShaderForwardClustered::ShaderData::CULL_VARIANT_DOUBLE_SIDED;
				}
			}

			if (cull_variant == SceneShaderForwardClustered::ShaderData::CULL_VARIANT_MAX) {
				cull_variant = (mirror && !flip_front_face) ? SceneShaderForwardClustered::ShaderData::CULL_VARIANT_REVERSED : SceneShaderForwardClustered::ShaderData::CULL_VARIANT_NORMAL;
			}
		}

		pipeline_key.primitive_type = surf->primitive;

		RID xforms_uniform_set = surf->owner->transforms_uniform_set;

		SceneShaderForwardClustered::ShaderSpecialization pipeline_specialization = p_params->base_specialization;
		pipeline_specialization.multimesh = bool(surf->owner->base_flags & INSTANCE_DATA_FLAG_MULTIMESH);
		pipeline_specialization.multimesh_format_2d = bool(surf->owner->base_flags & INSTANCE_DATA_FLAG_MULTIMESH_FORMAT_2D);
		pipeline_specialization.multimesh_has_color = bool(surf->owner->base_flags & INSTANCE_DATA_FLAG_MULTIMESH_HAS_COLOR);
		pipeline_specialization.multimesh_has_custom_data = bool(surf->owner->base_flags & INSTANCE_DATA_FLAG_MULTIMESH_HAS_CUSTOM_DATA);
		pipeline_specialization.material_feedback = p_params->use_material_feedback && surf->material->material_feedback_rid.is_valid();

		// The dithered visibility range fade of the element's instance, in the passes drawn from the opaque and motion
		// vector lists: the depth prepass and the color pass discard the same pixels. A surface drawn by the transparent
		// pass (a transparent material of that instance) fades by its alpha, as before.
		if constexpr ((p_pass_mode == PASS_MODE_COLOR && (p_color_pass_flags & (COLOR_PASS_FLAG_TRANSPARENT | COLOR_PASS_FLAG_OIT)) == 0) || p_pass_mode == PASS_MODE_DEPTH || p_pass_mode == PASS_MODE_DEPTH_NORMAL_ROUGHNESS || p_pass_mode == PASS_MODE_DEPTH_NORMAL_ROUGHNESS_VOXEL_GI) {
			pipeline_specialization.use_dither_fade = element_info.uses_dither_fade;
			// The same passes for a material drawn without its alpha antialiasing: what its scissor or hash keeps is
			// opaque in each of them, or the color pass (depth test EQUAL) would not find the prepass's pixels.
			pipeline_specialization.disable_alpha_antialiasing = surf->alpha_antialiasing_disabled;
		}

		if constexpr (p_pass_mode == PASS_MODE_COLOR) {
			pipeline_specialization.use_light_soft_shadows = element_info.uses_softshadow;
			pipeline_specialization.use_light_projector = element_info.uses_projector;
			pipeline_specialization.use_directional_soft_shadows = p_params->use_directional_soft_shadow;
			pipeline_specialization.use_lightmap_specular = element_info.uses_lightmap_specular;
			pipeline_specialization.transparent_motion_vectors_pass = p_params->motion_vectors_only;
		}

		pipeline_key.color_pass_flags = 0;

		switch (p_pass_mode) {
			case PASS_MODE_COLOR: {
				if (element_info.uses_lightmap) {
					pipeline_key.color_pass_flags |= SceneShaderForwardClustered::PIPELINE_COLOR_PASS_FLAG_LIGHTMAP;
				} else {
					pipeline_specialization.use_forward_gi = element_info.uses_forward_gi;
				}

				if constexpr ((p_color_pass_flags & COLOR_PASS_FLAG_SEPARATE_SPECULAR) != 0) {
					pipeline_key.color_pass_flags |= SceneShaderForwardClustered::PIPELINE_COLOR_PASS_FLAG_SEPARATE_SPECULAR;
				}

				if constexpr ((p_color_pass_flags & COLOR_PASS_FLAG_MOTION_VECTORS) != 0) {
					pipeline_key.color_pass_flags |= SceneShaderForwardClustered::PIPELINE_COLOR_PASS_FLAG_MOTION_VECTORS;
				}

				if constexpr ((p_color_pass_flags & COLOR_PASS_FLAG_TRANSPARENT) != 0) {
					pipeline_key.color_pass_flags |= SceneShaderForwardClustered::PIPELINE_COLOR_PASS_FLAG_TRANSPARENT;
				}

				if constexpr ((p_color_pass_flags & COLOR_PASS_FLAG_OIT) != 0) {
					pipeline_key.color_pass_flags |= SceneShaderForwardClustered::PIPELINE_COLOR_PASS_FLAG_OIT;
				}

				if constexpr ((p_color_pass_flags & COLOR_PASS_FLAG_MULTIVIEW) != 0) {
					pipeline_key.color_pass_flags |= SceneShaderForwardClustered::PIPELINE_COLOR_PASS_FLAG_MULTIVIEW;
				}

				if constexpr ((p_color_pass_flags & COLOR_PASS_FLAG_RT_SHADOWS) != 0) {
					pipeline_key.color_pass_flags |= SceneShaderForwardClustered::PIPELINE_COLOR_PASS_FLAG_RT_SHADOWS;
				}

				pipeline_key.version = SceneShaderForwardClustered::PIPELINE_VERSION_COLOR_PASS;
			} break;
			case PASS_MODE_SHADOW:
			case PASS_MODE_DEPTH: {
				pipeline_key.version = p_params->view_count > 1 ? SceneShaderForwardClustered::PIPELINE_VERSION_DEPTH_PASS_MULTIVIEW : SceneShaderForwardClustered::PIPELINE_VERSION_DEPTH_PASS;
			} break;
			case PASS_MODE_SHADOW_DP: {
				ERR_FAIL_COND_MSG(p_params->view_count > 1, "Multiview not supported for shadow DP pass");
				pipeline_key.version = SceneShaderForwardClustered::PIPELINE_VERSION_DEPTH_PASS_DP;
			} break;
			case PASS_MODE_SHADOW_CUBE: {
				pipeline_key.version = SceneShaderForwardClustered::PIPELINE_VERSION_DEPTH_PASS_CUBE_LAYERED;
			} break;
			case PASS_MODE_DEPTH_NORMAL_ROUGHNESS: {
				pipeline_key.version = p_params->view_count > 1 ? SceneShaderForwardClustered::PIPELINE_VERSION_DEPTH_PASS_WITH_NORMAL_AND_ROUGHNESS_MULTIVIEW : SceneShaderForwardClustered::PIPELINE_VERSION_DEPTH_PASS_WITH_NORMAL_AND_ROUGHNESS;
			} break;
			case PASS_MODE_DEPTH_NORMAL_ROUGHNESS_VOXEL_GI: {
				pipeline_key.version = p_params->view_count > 1 ? SceneShaderForwardClustered::PIPELINE_VERSION_DEPTH_PASS_WITH_NORMAL_AND_ROUGHNESS_AND_VOXEL_GI_MULTIVIEW : SceneShaderForwardClustered::PIPELINE_VERSION_DEPTH_PASS_WITH_NORMAL_AND_ROUGHNESS_AND_VOXEL_GI;
			} break;
			case PASS_MODE_DEPTH_MATERIAL: {
				ERR_FAIL_COND_MSG(p_params->view_count > 1, "Multiview not supported for material pass");
				pipeline_key.version = SceneShaderForwardClustered::PIPELINE_VERSION_DEPTH_PASS_WITH_MATERIAL;
			} break;
			case PASS_MODE_SDF: {
				// Note, SDF is prepared in world space, this shouldn't be a multiview buffer even when stereoscopic rendering is used.
				ERR_FAIL_COND_MSG(p_params->view_count > 1, "Multiview not supported for SDF pass");
				pipeline_key.version = SceneShaderForwardClustered::PIPELINE_VERSION_DEPTH_PASS_WITH_SDF;
			} break;
		}

		pipeline_key.framebuffer_format_id = framebuffer_format;
		pipeline_key.wireframe = p_params->force_wireframe;
		pipeline_key.rr_transparency_layer = p_params->rr_transparency_layer;
		// render_mode transparent_motion_vectors: a surface whose motion vectors are drawn stays out of the reactive mask too.
		pipeline_key.no_reactive_alpha = p_params->no_reactive_alpha && (p_params->no_reactive_alpha_all || shader->reactive_mask_disabled || shader->transparent_motion_vectors);
		pipeline_key.motion_vectors_only = p_params->motion_vectors_only;
		pipeline_key.motion_vectors_reactive_alpha = p_params->motion_vectors_reactive_alpha;
		pipeline_key.ubershader = 0;

		bool emulate_point_size = shader->uses_point_size && scene_shader.emulate_point_size;

		const RD::PolygonCullMode cull_mode = shader->get_cull_mode_from_cull_variant(cull_variant);
		RID vertex_array_rd;
		RID index_array_rd;
		RID pipeline_rd;
		const uint32_t ubershader_iterations = 2;
		bool pipeline_valid = false;
		while (pipeline_key.ubershader < ubershader_iterations) {
			// Skeleton and blend shape.
			RD::VertexFormatID vertex_format = -1;
			bool pipeline_motion_vectors = pipeline_key.color_pass_flags & SceneShaderForwardClustered::PIPELINE_COLOR_PASS_FLAG_MOTION_VECTORS;
			uint64_t input_mask = shader->get_vertex_input_mask(pipeline_key.version, pipeline_key.color_pass_flags, pipeline_key.ubershader);
			if (surf->owner->mesh_instance.is_valid()) {
				mesh_storage->mesh_instance_surface_get_vertex_arrays_and_format(surf->owner->mesh_instance, surf->surface_index, input_mask, pipeline_motion_vectors, emulate_point_size, vertex_array_rd, vertex_format);
			} else {
				VertexArrayCacheEntry &entry = vertex_array_cache[((uintptr_t(mesh_surface) >> 6) ^ (uintptr_t(mesh_surface) >> 12)) & 15];
				if (entry.mesh_surface != mesh_surface || entry.input_mask != input_mask || entry.input_motion_vectors != pipeline_motion_vectors || entry.point_size_emulated != emulate_point_size) {
					entry.mesh_surface = mesh_surface;
					entry.input_mask = input_mask;
					entry.input_motion_vectors = pipeline_motion_vectors;
					entry.point_size_emulated = emulate_point_size;
					mesh_storage->mesh_surface_get_vertex_arrays_and_format(mesh_surface, input_mask, pipeline_motion_vectors, emulate_point_size, entry.vertex_array, entry.vertex_format);
				}
				vertex_array_rd = entry.vertex_array;
				vertex_format = entry.vertex_format;
			}

			pipeline_key.vertex_format_id = vertex_format;

			if (pipeline_key.ubershader) {
				pipeline_key.shader_specialization = {};
				pipeline_key.cull_mode = RD::POLYGON_CULL_DISABLED;
			} else {
				pipeline_key.shader_specialization = pipeline_specialization;
				pipeline_key.cull_mode = cull_mode;
			}

			pipeline_hash = pipeline_key.hash();

			if (shader != prev_shader || pipeline_hash != prev_pipeline_hash) {
				RSE::PipelineSource pipeline_source = pipeline_key.ubershader ? RSE::PIPELINE_SOURCE_DRAW : RSE::PIPELINE_SOURCE_SPECIALIZATION;
				pipeline_rd = shader->pipeline_hash_map.get_pipeline(pipeline_key, pipeline_hash, pipeline_key.ubershader, pipeline_source);

				if (pipeline_rd.is_valid()) {
					pipeline_valid = true;
					prev_shader = shader;
					prev_pipeline_hash = pipeline_hash;
					break;
				} else {
					pipeline_key.ubershader++;
				}
			} else {
				// The same pipeline is bound already.
				pipeline_valid = true;
				break;
			}
		}

		if (pipeline_valid) {
			if (!emulate_point_size) {
				index_array_rd = mesh_storage->mesh_surface_get_index_array(mesh_surface, element_info.lod_index);
			} else {
				index_array_rd = RID();
			}

			if (prev_vertex_array_rd != vertex_array_rd) {
				RD::get_singleton()->draw_list_bind_vertex_array(draw_list, vertex_array_rd);
				prev_vertex_array_rd = vertex_array_rd;
			}

			if (prev_index_array_rd != index_array_rd) {
				if (index_array_rd.is_valid()) {
					RD::get_singleton()->draw_list_bind_index_array(draw_list, index_array_rd);
				}
				prev_index_array_rd = index_array_rd;
			}

			if (!pipeline_rd.is_null()) {
				RD::get_singleton()->draw_list_bind_render_pipeline(draw_list, pipeline_rd);
			}

			if (xforms_uniform_set.is_valid() && prev_xforms_uniform_set != xforms_uniform_set) {
				RD::get_singleton()->draw_list_bind_uniform_set(draw_list, xforms_uniform_set, TRANSFORMS_UNIFORM_SET);
				prev_xforms_uniform_set = xforms_uniform_set;
			}

			if (material_uniform_set != prev_material_uniform_set) {
				// Update uniform set.
				if (material_uniform_set.is_valid() && RD::get_singleton()->uniform_set_is_valid(material_uniform_set)) { // Material may not have a uniform set.
					RD::get_singleton()->draw_list_bind_uniform_set(draw_list, material_uniform_set, MATERIAL_UNIFORM_SET);
				}

				prev_material_uniform_set = material_uniform_set;
			}

			if (surf->owner->base_flags & INSTANCE_DATA_FLAG_PARTICLES) {
				particles_storage->particles_get_instance_buffer_motion_vectors_offsets(surf->owner->data->base, push_constant.multimesh_motion_vectors_current_offset, push_constant.multimesh_motion_vectors_previous_offset);
			} else if (surf->owner->base_flags & INSTANCE_DATA_FLAG_MULTIMESH) {
				push_constant.multimesh_motion_vectors_current_offset = surf->owner->multimesh_motion_current_offset;
				push_constant.multimesh_motion_vectors_previous_offset = surf->owner->multimesh_motion_previous_offset;
				if constexpr (p_pass_mode == PASS_MODE_SHADOW || p_pass_mode == PASS_MODE_SDF) {
					push_constant.multimesh_motion_vectors_current_offset += element_info.multimesh_first;
				}
			} else {
				push_constant.multimesh_motion_vectors_current_offset = 0;
				push_constant.multimesh_motion_vectors_previous_offset = 0;
			}

			size_t push_constant_size = 0;
			if (pipeline_key.ubershader) {
				push_constant_size = sizeof(SceneState::PushConstant);
				push_constant.ubershader.specialization = pipeline_specialization;
				push_constant.ubershader.constants = {};
				push_constant.ubershader.constants.cull_mode = cull_mode;
			} else {
				push_constant_size = sizeof(SceneState::PushConstant) - sizeof(SceneState::PushConstantUbershader);
			}

			uint32_t instance_count = surf->owner->instance_count > 1 ? surf->owner->instance_count : element_info.repeat;
			if constexpr (p_pass_mode == PASS_MODE_SHADOW || p_pass_mode == PASS_MODE_SDF) {
				if (element_info.multimesh_count) {
					instance_count = element_info.multimesh_count;
				}
			}
			if (surf->flags & GeometryInstanceSurfaceDataCache::FLAG_USES_PARTICLE_TRAILS) {
				instance_count /= surf->owner->trail_steps;
			}

			bool indirect = bool(surf->owner->base_flags & INSTANCE_DATA_FLAG_MULTIMESH_INDIRECT);

			if constexpr (p_pass_mode == PASS_MODE_SHADOW_CUBE) {
				// The faces that see the element, 3 bits each, and their count in bits 18-20 (CUBE_FACE in the shader).
				// Indirect draws and emulated point sizes can't multiply their instance count, so they draw once per face.
				uint32_t faces = 0;
				uint32_t face_count = 0;
				for (uint32_t face = 0; face < 6; face++) {
					if (element_info.cube_face_mask & (1u << face)) {
						faces |= face << (3 * face_count);
						face_count++;
					}
				}
				if (face_count == 0) {
					i += element_info.repeat - 1;
					continue;
				}

				if (emulate_point_size || indirect) {
					for (uint32_t face = 0; face < 6; face++) {
						if (!(element_info.cube_face_mask & (1u << face))) {
							continue;
						}
						push_constant.uv_offset = face | (1u << 18);
						RD::get_singleton()->draw_list_set_push_constant(draw_list, &push_constant, push_constant_size);
						if (emulate_point_size) {
							RD::get_singleton()->draw_list_draw(draw_list, false, mesh_storage->mesh_surface_get_vertex_count(mesh_surface), instance_count * 6);
						} else {
							RD::get_singleton()->draw_list_draw_indirect(draw_list, index_array_rd.is_valid(), mesh_storage->_multimesh_get_command_buffer_rd_rid(surf->owner->data->base), surf->surface_index * sizeof(uint32_t) * mesh_storage->INDIRECT_MULTIMESH_COMMAND_STRIDE, 1, 0);
						}
					}
					i += element_info.repeat - 1;
					continue;
				}

				push_constant.uv_offset = faces | (face_count << 18);
				instance_count *= face_count;
			}

			RD::get_singleton()->draw_list_set_push_constant(draw_list, &push_constant, push_constant_size);

			if (emulate_point_size) {
				if (indirect) {
					WARN_PRINT("Indirect draws are not supported when emulating point size.");
				}
				RD::get_singleton()->draw_list_draw(draw_list, false, mesh_storage->mesh_surface_get_vertex_count(mesh_surface), instance_count * 6);
			} else if (indirect) {
				RD::get_singleton()->draw_list_draw_indirect(draw_list, index_array_rd.is_valid(), mesh_storage->_multimesh_get_command_buffer_rd_rid(surf->owner->data->base), surf->surface_index * sizeof(uint32_t) * mesh_storage->INDIRECT_MULTIMESH_COMMAND_STRIDE, 1, 0);
			} else {
				RD::get_singleton()->draw_list_draw(draw_list, index_array_rd.is_valid(), instance_count);
			}
		}

		i += element_info.repeat - 1; //skip equal elements
	}

	// Make the actual redraw request
	if (should_request_redraw) {
		if (p_split == nullptr) {
			RenderingServerDefault::redraw_request();
		} else {
			p_split->request_redraw = true;
		}
	}
}

void RenderForwardClustered::_render_list(RenderingDevice::DrawListID p_draw_list, RenderingDevice::FramebufferFormatID p_framebuffer_Format, RenderListParameters *p_params, uint32_t p_from_element, uint32_t p_to_element, RenderListSplit *p_split) {
	//use template for faster performance (pass mode comparisons are inlined)

	switch (p_params->pass_mode) {
#define VALID_FLAG_COMBINATION(f) \
	case f: { \
		_render_list_template<PASS_MODE_COLOR, f>(p_draw_list, p_framebuffer_Format, p_params, p_from_element, p_to_element, p_split); \
	} break;

		case PASS_MODE_COLOR: {
			switch (p_params->color_pass_flags) {
				VALID_FLAG_COMBINATION(0);
				VALID_FLAG_COMBINATION(COLOR_PASS_FLAG_TRANSPARENT);
				VALID_FLAG_COMBINATION(COLOR_PASS_FLAG_TRANSPARENT | COLOR_PASS_FLAG_MULTIVIEW);
				VALID_FLAG_COMBINATION(COLOR_PASS_FLAG_TRANSPARENT | COLOR_PASS_FLAG_MOTION_VECTORS);
				VALID_FLAG_COMBINATION(COLOR_PASS_FLAG_SEPARATE_SPECULAR);
				VALID_FLAG_COMBINATION(COLOR_PASS_FLAG_SEPARATE_SPECULAR | COLOR_PASS_FLAG_MULTIVIEW);
				VALID_FLAG_COMBINATION(COLOR_PASS_FLAG_SEPARATE_SPECULAR | COLOR_PASS_FLAG_MOTION_VECTORS);
				VALID_FLAG_COMBINATION(COLOR_PASS_FLAG_MULTIVIEW);
				VALID_FLAG_COMBINATION(COLOR_PASS_FLAG_MULTIVIEW | COLOR_PASS_FLAG_MOTION_VECTORS);
				VALID_FLAG_COMBINATION(COLOR_PASS_FLAG_MOTION_VECTORS);
				VALID_FLAG_COMBINATION(COLOR_PASS_FLAG_SEPARATE_SPECULAR | COLOR_PASS_FLAG_MULTIVIEW | COLOR_PASS_FLAG_MOTION_VECTORS);
				VALID_FLAG_COMBINATION(COLOR_PASS_FLAG_TRANSPARENT | COLOR_PASS_FLAG_MULTIVIEW | COLOR_PASS_FLAG_MOTION_VECTORS);
				VALID_FLAG_COMBINATION(COLOR_PASS_FLAG_TRANSPARENT | COLOR_PASS_FLAG_RT_SHADOWS);
				// The path tracer's rasterized cards, shadowed by rays, with their motion vectors.
				VALID_FLAG_COMBINATION(COLOR_PASS_FLAG_TRANSPARENT | COLOR_PASS_FLAG_MOTION_VECTORS | COLOR_PASS_FLAG_RT_SHADOWS);
				VALID_FLAG_COMBINATION(COLOR_PASS_FLAG_TRANSPARENT | COLOR_PASS_FLAG_OIT);
				// The opaque surfaces that trace their own shadows (OPAQUE_SHADOW_TRACERS_ONLY).
				VALID_FLAG_COMBINATION(COLOR_PASS_FLAG_RT_SHADOWS);
				VALID_FLAG_COMBINATION(COLOR_PASS_FLAG_RT_SHADOWS | COLOR_PASS_FLAG_MOTION_VECTORS);
				VALID_FLAG_COMBINATION(COLOR_PASS_FLAG_RT_SHADOWS | COLOR_PASS_FLAG_SEPARATE_SPECULAR);
				VALID_FLAG_COMBINATION(COLOR_PASS_FLAG_RT_SHADOWS | COLOR_PASS_FLAG_SEPARATE_SPECULAR | COLOR_PASS_FLAG_MOTION_VECTORS);
				default: {
					ERR_FAIL_MSG("Invalid color pass flag combination " + itos(p_params->color_pass_flags));
				}
			}

		} break;
		case PASS_MODE_SHADOW: {
			_render_list_template<PASS_MODE_SHADOW>(p_draw_list, p_framebuffer_Format, p_params, p_from_element, p_to_element, p_split);
		} break;
		case PASS_MODE_SHADOW_DP: {
			_render_list_template<PASS_MODE_SHADOW_DP>(p_draw_list, p_framebuffer_Format, p_params, p_from_element, p_to_element, p_split);
		} break;
		case PASS_MODE_SHADOW_CUBE: {
			_render_list_template<PASS_MODE_SHADOW_CUBE>(p_draw_list, p_framebuffer_Format, p_params, p_from_element, p_to_element, p_split);
		} break;
		case PASS_MODE_DEPTH: {
			_render_list_template<PASS_MODE_DEPTH>(p_draw_list, p_framebuffer_Format, p_params, p_from_element, p_to_element, p_split);
		} break;
		case PASS_MODE_DEPTH_NORMAL_ROUGHNESS: {
			_render_list_template<PASS_MODE_DEPTH_NORMAL_ROUGHNESS>(p_draw_list, p_framebuffer_Format, p_params, p_from_element, p_to_element, p_split);
		} break;
		case PASS_MODE_DEPTH_NORMAL_ROUGHNESS_VOXEL_GI: {
			_render_list_template<PASS_MODE_DEPTH_NORMAL_ROUGHNESS_VOXEL_GI>(p_draw_list, p_framebuffer_Format, p_params, p_from_element, p_to_element, p_split);
		} break;
		case PASS_MODE_DEPTH_MATERIAL: {
			_render_list_template<PASS_MODE_DEPTH_MATERIAL>(p_draw_list, p_framebuffer_Format, p_params, p_from_element, p_to_element, p_split);
		} break;
		case PASS_MODE_SDF: {
			_render_list_template<PASS_MODE_SDF>(p_draw_list, p_framebuffer_Format, p_params, p_from_element, p_to_element, p_split);
		} break;
		default: {
			// Unknown pass mode.
		} break;
	}
}

void RenderForwardClustered::_render_list_with_draw_list(RenderListParameters *p_params, RID p_framebuffer, BitField<RD::DrawFlags> p_draw_flags, const Vector<Color> &p_clear_color_values, float p_clear_depth_value, uint32_t p_clear_stencil_value, const Rect2 &p_region) {
	RD::FramebufferFormatID fb_format = RD::get_singleton()->framebuffer_get_format(p_framebuffer);
	p_params->framebuffer_format = fb_format;

	RD::DrawListID draw_list = RD::get_singleton()->draw_list_begin(p_framebuffer, p_draw_flags, p_clear_color_values, p_clear_depth_value, p_clear_stencil_value, p_region);
	if (p_params->buffer_dependencies != nullptr) {
		for (const RID &buffer : *p_params->buffer_dependencies) {
			RD::get_singleton()->draw_list_add_buffer_dependency(draw_list, buffer);
		}
	}
	const uint32_t split_count = _render_list_get_split_count(p_params);
	if (split_count > 1) {
		_render_list_split(p_params, split_count);
	} else {
		const uint64_t begin_usec = render_list_split_stats.enabled ? OS::get_singleton()->get_ticks_usec() : 0;
		_render_list(draw_list, fb_format, p_params, 0, p_params->element_count);
		if (render_list_split_stats.enabled) {
			render_list_split_stats.serial_usec += OS::get_singleton()->get_ticks_usec() - begin_usec;
		}
	}
	RD::get_singleton()->draw_list_end();
}

bool RenderForwardClustered::_render_transparent_motion_vectors(const RenderListParameters &p_params, uint32_t p_from, uint32_t p_to, const Ref<RenderBufferDataForwardClustered> &p_rb_data, const Rect2 &p_region) {
	GeometryInstanceSurfaceDataCache *const *elements = p_params.elements;
	uint32_t from = p_from;
	while (from < p_to && !elements[from]->shader->transparent_motion_vectors) {
		from++;
	}
	if (from == p_to) {
		// No material of this list has the render mode: no draw list, nothing compiled.
		return false;
	}

	RENDER_TIMESTAMP("Render Transparent Motion Vectors");
	RD::get_singleton()->draw_command_begin_label("Render Transparent Motion Vectors");

	// The transparent pass' parameters, writing only the motion vectors. That pass already wrote the color's alpha and
	// the texture streaming feedback.
	RenderListParameters params = p_params;
	params.motion_vectors_only = true;
	// Under an upscaler that reads the color's alpha as its reactive mask, where the transparent pass wrote no alpha for
	// these surfaces: they write a fifth of their alpha here (scene_forward_clustered.glsl, the MOTION_VECTORS variant of
	// TRANSPARENT_MOTION_VECTORS), joined by maximum to what is there.
	params.motion_vectors_reactive_alpha = p_params.no_reactive_alpha;
	params.no_reactive_alpha = false;
	params.no_reactive_alpha_all = false;
	params.rr_transparency_layer = false;
	params.use_material_feedback = false;
	// Color, velocity and depth (the velocity buffer of the view's MSAA, resolved after the transparent passes).
	const RID framebuffer = p_rb_data->get_color_pass_fb(params.color_pass_flags);
	const RD::FramebufferFormatID fb_format = RD::get_singleton()->framebuffer_get_format(framebuffer);
	params.framebuffer_format = fb_format;

	RD::DrawListID draw_list = RD::get_singleton()->draw_list_begin(framebuffer, RD::DRAW_DEFAULT_ALL, Vector<Color>(), 0.0f, 0u, p_region);
	if (params.buffer_dependencies != nullptr) {
		for (const RID &buffer : *params.buffer_dependencies) {
			RD::get_singleton()->draw_list_add_buffer_dependency(draw_list, buffer);
		}
	}
	// In the transparent list's order (back to front), so that the nearest surface's motion is the one left where
	// several cover a pixel without writing depth. Each run of such elements keeps its place in the list: their instance
	// data is the transparent pass' (base_index = element index + element_offset). Equal elements merged into one
	// instanced draw (RenderElementInfo::repeat) share their material, so a run never splits them.
	while (from < p_to) {
		uint32_t to = from + 1;
		while (to < p_to && elements[to]->shader->transparent_motion_vectors) {
			to++;
		}
		_render_list(draw_list, fb_format, &params, from, to);
		from = to;
		while (from < p_to && !elements[from]->shader->transparent_motion_vectors) {
			from++;
		}
	}
	RD::get_singleton()->draw_list_end();

	RD::get_singleton()->draw_command_end_label();
	return true;
}

bool RenderForwardClustered::_prepare_after_temporal_resolve(const RenderDataRD *p_render_data, bool p_temporal_resolve, uint32_t p_from) {
	after_temporal_resolve.pending = false;
	Ref<RenderSceneBuffersRD> rb = p_render_data->render_buffers;
	if (!p_temporal_resolve || rb.is_null() || !rb->has_custom_data(RB_SCOPE_FORWARD_CLUSTERED) || rb->get_view_count() != 1 || p_render_data->reflection_probe.is_valid()) {
		return false;
	}
	const LocalVector<GeometryInstanceSurfaceDataCache *> &elements = render_list[RENDER_LIST_ALPHA].elements;
	bool found = false;
	for (uint32_t i = p_from; i < elements.size(); i++) {
		if (elements[i]->shader->draw_after_upscaler) {
			found = true;
			break;
		}
	}
	if (!found) {
		return false;
	}

	// The color the post process reads after the resolve (_render_buffers_post_process_and_tonemap()): the upscaled one
	// under a temporal upscaler, the internal one under TAA.
	const RSE::ViewportScaling3DMode scale_mode = rb->get_scaling_3d_mode();
	const bool upscaled = rb->has_upscaled_texture() && (scale_mode == RSE::VIEWPORT_SCALING_3D_MODE_FSR2 || scale_mode == RSE::VIEWPORT_SCALING_3D_MODE_METALFX_TEMPORAL || scale_mode == RSE::VIEWPORT_SCALING_3D_MODE_DLSS || scale_mode == RSE::VIEWPORT_SCALING_3D_MODE_FSR3);
	after_temporal_resolve.size = upscaled ? rb->get_target_size() : rb->get_internal_size();

	// The resolved image has no jitter: neither may what is drawn over it, or it would shake by a fraction of an internal
	// pixel every frame. Its screen and viewport sizes are the resolve's.
	RenderSceneDataRD *scene_data = p_render_data->scene_data;
	// Its samplers are the default ones (_render_after_temporal_resolve()): no mipmap bias for the texture streaming
	// feedback either.
	const Vector2 jitter = scene_data->taa_jitter;
	const float mipmap_bias = scene_data->texture_mipmap_bias;
	scene_data->taa_jitter = Vector2();
	scene_data->texture_mipmap_bias = 0.0f;
	after_temporal_resolve.uniform_buffer_index = _setup_environment(p_render_data, false, after_temporal_resolve.size, after_temporal_resolve.size, Color(), false, false);
	scene_data->taa_jitter = jitter;
	scene_data->texture_mipmap_bias = mipmap_bias;

	after_temporal_resolve.render_buffers = rb.ptr();
	after_temporal_resolve.from = p_from;
	after_temporal_resolve.pending = true;
	return true;
}

void RenderForwardClustered::_render_after_temporal_resolve(const RenderDataRD *p_render_data, RID p_color_texture, const Size2i &p_color_size) {
	if (!after_temporal_resolve.pending || after_temporal_resolve.render_buffers != p_render_data->render_buffers.ptr()) {
		return;
	}
	after_temporal_resolve.pending = false;

	RENDER_TIMESTAMP("Render After Temporal Resolve");
	RD::get_singleton()->draw_command_begin_label("Render After Temporal Resolve");

	RenderListParameters params = after_temporal_resolve.params;
	params.color_pass_flags = COLOR_PASS_FLAG_TRANSPARENT;
	params.exclude_after_upscaler = false;
	params.motion_vectors_only = false;
	params.no_reactive_alpha = false;
	params.no_reactive_alpha_all = false;
	params.rr_transparency_layer = false;
	params.rt_shadow_texture_uniform_set = RID();
	params.buffer_dependencies = nullptr;
	// Unshaded, no screen texture: no radiance or shadows to read. The samplers without the upscaler's mipmap bias: the
	// textures are sampled at the output resolution.
	params.render_pass_uniform_set = _setup_render_pass_uniform_set(RENDER_LIST_ALPHA, p_render_data, false, RID(), RendererRD::MaterialStorage::get_singleton()->samplers_rd_get_default(), after_temporal_resolve.uniform_buffer_index);

	// The resolved HDR color alone: no depth exists at its resolution (these surfaces are drawn without depth test).
	const RID framebuffer = FramebufferCacheRD::get_singleton()->get_cache(p_color_texture);
	const RD::FramebufferFormatID fb_format = RD::get_singleton()->framebuffer_get_format(framebuffer);
	params.framebuffer_format = fb_format;

	GeometryInstanceSurfaceDataCache *const *elements = params.elements;
	const uint32_t count = render_list[RENDER_LIST_ALPHA].elements.size();
	RD::DrawListID draw_list = RD::get_singleton()->draw_list_begin(framebuffer, RD::DRAW_DEFAULT_ALL, Vector<Color>(), 0.0f, 0u, Rect2(Vector2(), p_color_size));
	// Runs of such surfaces, in the transparent list's order (back to front), with the transparent pass' instance data.
	uint32_t from = after_temporal_resolve.from;
	while (from < count) {
		while (from < count && !elements[from]->shader->draw_after_upscaler) {
			from++;
		}
		uint32_t to = from;
		while (to < count && elements[to]->shader->draw_after_upscaler) {
			to++;
		}
		if (to > from) {
			_render_list(draw_list, fb_format, &params, from, to);
		}
		from = to;
	}
	RD::get_singleton()->draw_list_end();

	RD::get_singleton()->draw_command_end_label();
}

uint32_t RenderForwardClustered::_render_list_get_split_count(const RenderListParameters *p_params) {
	if (!parallel_groups.is_empty()) {
		_parallel_release_groups(false);
	}

	if (render_list_split_stats.enabled) {
		const uint64_t frame = RSG::rasterizer->get_frame_number();
		if (frame != render_list_split_stats.frame) {
			render_list_split_stats.frame = frame;
			render_list_split_stats.frames++;
			if (render_list_split_stats.frames == 240) {
				const RenderListSplitStats &st = render_list_split_stats;
				print_line(vformat("Parallel draw lists, per frame: %.1f lists split in %.1f parts (%.0f elements, %.0f us, of which waiting %.0f us, joining %.0f us; parts %.0f us in total, last part started after %.0f us), %.1f shadow passes recorded together (%.0f us), %.1f lists recorded serially (%.0f elements, %.0f us).",
						st.split_lists / 240.0, st.splits / 240.0, st.split_elements / 240.0, st.split_usec / 240.0, st.split_wait_usec / 240.0, st.split_join_usec / 240.0, st.split_parts_usec / 240.0, st.split_start_usec / 240.0, st.shadow_parallel_passes / 240.0, st.shadow_parallel_usec / 240.0, st.serial_lists / 240.0, st.serial_elements / 240.0, st.serial_usec / 240.0));
				print_line(vformat("List building, per frame: filling %.0f us, instance data %.0f us, %.1f of them on several threads; shadow sort + instance data %.0f us (%.1f deferred builds of %.1f passes, %.1f of %.1f non-empty ones in their last order and %.1f merged, %.0f elements, %.0f draw calls); main lists sort %.0f us (%.1f of %.1f non-empty lists in their last order, %.1f merged); %.1f surface caches freed.",
						st.fill_usec / 240.0, st.instance_data_usec / 240.0, st.parallel_builds / 240.0, st.shadow_usec / 240.0, st.shadow_builds / 240.0, st.shadow_passes / 240.0, st.reused_shadow_passes / 240.0, st.sorted_shadow_passes / 240.0, st.merged_shadow_passes / 240.0, st.shadow_elements / 240.0, st.shadow_draw_calls / 240.0, st.sort_usec / 240.0, st.reused_lists / 240.0, st.sorted_lists / 240.0, st.merged_lists / 240.0, (surface_caches_freed - st.surface_caches_freed) / 240.0));
				print_line(vformat("Shadow build, per frame: copying the elements %.0f us, checking for kept orders %.0f us, sorting %.0f us, keeping the orders %.0f us, instance data %.0f us, instancing runs %.0f us.",
						st.shadow_copy_usec / 240.0, st.shadow_check_usec / 240.0, st.shadow_sort_usec / 240.0, st.shadow_store_usec / 240.0, st.shadow_instance_usec / 240.0, st.shadow_runs_usec / 240.0));
				for (int i = 0; i < 2; i++) {
					const RenderListSplitStats::FillChanges &changes = st.fill_changes[i];
					print_line(vformat("Fill, %s: %.1f fills per frame, camera unchanged since the previous one in %.0f %% of them; %.0f instances per fill, %.1f %% of them moved this frame.",
							i == 0 ? "main view" : "shadow passes", changes.fills / 240.0, 100.0 * changes.camera_still / MAX(changes.fills, 1u), double(changes.instances) / MAX(changes.fills, 1u), 100.0 * changes.moved / MAX(changes.instances, uint64_t(1))));
				}
				print_line(vformat("Parallel runs, per frame: %.1f runs, %.1f helpers woken, %.0f parts, %.0f of them on the calling thread, %.0f us of parts in total, %.0f us of wall time.",
						st.runs / 240.0, st.helpers_woken / 240.0, st.run_parts.get() / 240.0, st.run_parts_on_caller.get() / 240.0, st.run_parts_usec.get() / 240.0, st.run_usec / 240.0));
				render_list_split_stats.~RenderListSplitStats();
				memnew_placement(&render_list_split_stats, RenderListSplitStats);
				render_list_split_stats.enabled = true;
				render_list_split_stats.frame = frame;
				render_list_split_stats.surface_caches_freed = surface_caches_freed;
			}
		}
	}

	// Twice as many parts as threads: a worker that starts late leaves its parts to the others instead of making
	// everyone wait for it.
	uint32_t split_count = 1;
	if (render_list_max_splits > 1 && render_list_split_min_elements > 0) {
		split_count = CLAMP(uint32_t(p_params->element_count) / render_list_split_min_elements, 1u, render_list_max_splits * 2);
	}

	if (render_list_split_stats.enabled && split_count <= 1) {
		render_list_split_stats.serial_lists++;
		render_list_split_stats.serial_elements += p_params->element_count;
	}

	return split_count;
}

void RenderForwardClustered::_render_list_split(RenderListParameters *p_params, uint32_t p_split_count) {
	const uint64_t begin_usec = render_list_split_stats.enabled ? OS::get_singleton()->get_ticks_usec() : 0;
	const uint32_t element_count = p_params->element_count;

	if (render_list_splits.size() < p_split_count) {
		render_list_splits.resize(p_split_count);
		render_list_split_ids.resize(p_split_count);
	}

	// Equal ranges, each boundary moved forward to the start of a run of repeated elements: the first element of a run
	// draws the whole run instanced, a range starting inside one would draw its tail twice.
	uint32_t split_count = 0;
	uint32_t from = 0;
	for (uint32_t i = 0; i < p_split_count && from < element_count; i++) {
		uint32_t to = i == p_split_count - 1 ? element_count : uint32_t(uint64_t(element_count) * (i + 1) / p_split_count);
		while (to > from && to < element_count && p_params->element_info[to - 1].repeat > 1) {
			to++;
		}

		if (to <= from) {
			continue;
		}

		RenderListSplit &split = render_list_splits[split_count];
		split.from_element = from;
		split.to_element = to;
		split.request_redraw = false;
		split.used_materials.clear();
		split_count++;
		from = to;
	}

	RD::get_singleton()->draw_list_split_begin(split_count, render_list_split_ids.ptr());
	for (uint32_t i = 0; i < split_count; i++) {
		render_list_splits[i].draw_list = render_list_split_ids[i];
	}

	render_list_split_params = p_params;
	const uint64_t wait_usec = _parallel_run(split_count, render_list_max_splits, &RenderForwardClustered::_render_list_split_part);

	const uint64_t join_usec = render_list_split_stats.enabled ? OS::get_singleton()->get_ticks_usec() : 0;
	RD::get_singleton()->draw_list_split_end();
	if (render_list_split_stats.enabled) {
		render_list_split_stats.split_wait_usec += wait_usec;
		render_list_split_stats.split_join_usec += OS::get_singleton()->get_ticks_usec() - join_usec;
	}

	bool request_redraw = false;
	for (uint32_t i = 0; i < split_count; i++) {
		RenderListSplit &split = render_list_splits[i];
		request_redraw = request_redraw || split.request_redraw;
		for (RendererRD::MaterialStorage::MaterialData *material : split.used_materials) {
			material->set_as_used();
		}
	}

	if (request_redraw) {
		RenderingServerDefault::redraw_request();
	}

	if (render_list_split_stats.enabled) {
		render_list_split_stats.split_lists++;
		render_list_split_stats.splits += split_count;
		render_list_split_stats.split_elements += element_count;
		render_list_split_stats.split_usec += OS::get_singleton()->get_ticks_usec() - begin_usec;
		uint64_t last_begin_usec = begin_usec;
		for (uint32_t i = 0; i < split_count; i++) {
			render_list_split_stats.split_parts_usec += render_list_splits[i].end_usec - render_list_splits[i].begin_usec;
			last_begin_usec = MAX(last_begin_usec, render_list_splits[i].begin_usec);
		}
		render_list_split_stats.split_start_usec += last_begin_usec - begin_usec;
	}
}

void RenderForwardClustered::_render_list_split_part(uint32_t p_part) {
	RenderListSplit &split = render_list_splits[p_part];
	if (render_list_split_stats.enabled) {
		split.begin_usec = OS::get_singleton()->get_ticks_usec();
	}
	_render_list(split.draw_list, render_list_split_params->framebuffer_format, render_list_split_params, split.from_element, split.to_element, &split);
	if (render_list_split_stats.enabled) {
		split.end_usec = OS::get_singleton()->get_ticks_usec();
	}
}

uint64_t RenderForwardClustered::_parallel_run(uint32_t p_part_count, uint32_t p_thread_count, ParallelPart p_part) {
	// Publish the run: closed first, so a helper still looking at the previous one can't pair its claim with the new
	// count.
	const uint32_t worker_count = MIN(p_part_count, p_thread_count) - 1;
	parallel_generation++;
	const uint64_t generation_bits = uint64_t(parallel_generation) << 32;
	parallel_claim.store(generation_bits | 0xFFFFFFFF, std::memory_order_relaxed);
	parallel_part = p_part;
	parallel_part_count.set(p_part_count);
	parallel_parts_done.set(0);
	parallel_run_workers.store(worker_count, std::memory_order_relaxed);
	parallel_run_joined.store(generation_bits, std::memory_order_relaxed);
	parallel_claim.store(generation_bits, std::memory_order_release);

	// Wake only the helpers missing; the render thread takes parts too while they come, and doesn't wait for helpers
	// that come after every part is taken.
	_parallel_release_groups(false);
	const uint32_t helpers = parallel_helpers.get();
	if (worker_count > helpers) {
		const uint32_t wake = worker_count - helpers;
		parallel_helpers.add(wake);
		parallel_groups.push_back(WorkerThreadPool::get_singleton()->add_template_group_task(this, &RenderForwardClustered::_parallel_helper_task, parallel_epoch.get(), wake, wake, true, "ForwardClusteredParallelHelper"));
		if (render_list_split_stats.enabled) {
			render_list_split_stats.helpers_woken += wake;
		}
	}
	const uint64_t begin_usec = OS::get_singleton()->get_ticks_usec();
	_parallel_run_claimed(parallel_generation, true);

	const uint64_t wait_begin_usec = OS::get_singleton()->get_ticks_usec();
	while (parallel_parts_done.get() < p_part_count) {
		Thread::yield();
	}
	const uint64_t end_usec = OS::get_singleton()->get_ticks_usec();
	if (render_list_split_stats.enabled) {
		render_list_split_stats.run_usec += end_usec - begin_usec;
		render_list_split_stats.runs++;
	}
	return end_usec - wait_begin_usec;
}

// Wait a little without leaving the core, and without taking much from the other thread of the same core.
static _FORCE_INLINE_ void _parallel_spin_pause() {
	for (int i = 0; i < 16; i++) {
#if defined(_MSC_VER) && (defined(_M_IX86) || defined(_M_X64))
		_mm_pause();
#elif defined(_MSC_VER) && (defined(_M_ARM) || defined(_M_ARM64))
		__yield();
#elif (defined(__GNUC__) || defined(__clang__)) && (defined(__i386__) || defined(__x86_64__))
		__builtin_ia32_pause();
#elif (defined(__GNUC__) || defined(__clang__)) && (defined(__arm__) || defined(__aarch64__))
		asm volatile("yield");
#endif
	}
}

// Takes one of the run's helper places, if it has one left. A helper held up since it read the generation must not take a
// place in a later run: it would be counted twice there.
bool RenderForwardClustered::_parallel_join_run(uint32_t p_generation) {
	uint64_t joined = parallel_run_joined.load(std::memory_order_relaxed);
	while (uint32_t(joined >> 32) == p_generation && uint32_t(joined) < parallel_run_workers.load(std::memory_order_relaxed)) {
		if (parallel_run_joined.compare_exchange_weak(joined, joined + 1, std::memory_order_relaxed)) {
			return true;
		}
	}
	return false;
}

void RenderForwardClustered::_parallel_helper_task(uint32_t p_index, uint32_t p_epoch) {
	uint32_t generation = 0xFFFFFFFF; // The last run this helper looked at.
	bool joined = false;
	uint64_t idle_begin_usec = 0;
	while (!parallel_helpers_stop.is_set()) {
		const uint64_t claim = parallel_claim.load(std::memory_order_acquire);
		if (uint32_t(claim) < parallel_part_count.get()) {
			// A run with parts left: join it if it still wants helpers. Time spent beside a run isn't idle.
			if (uint32_t(claim >> 32) != generation) {
				generation = uint32_t(claim >> 32);
				joined = _parallel_join_run(generation);
			}
			if (joined) {
				_parallel_run_claimed(generation, false);
			}
			idle_begin_usec = 0;
		} else {
			const uint64_t now_usec = OS::get_singleton()->get_ticks_usec();
			if (idle_begin_usec == 0) {
				idle_begin_usec = now_usec;
			} else if (now_usec - idle_begin_usec >= parallel_linger_usec || parallel_epoch.get() != p_epoch) {
				break;
			}
		}
		_parallel_spin_pause();
	}
	parallel_helpers.decrement();
}

bool RenderForwardClustered::_parallel_run_claimed(uint32_t p_generation, bool p_caller) {
	bool ran = false;
	uint64_t claim = parallel_claim.load(std::memory_order_acquire);
	// This run's parts only: a helper takes the next run's after it joined that one, which counts its helpers
	// (_parallel_helper_task()).
	while (uint32_t(claim >> 32) == p_generation && uint32_t(claim) < parallel_part_count.get()) {
		if (!parallel_claim.compare_exchange_weak(claim, claim + 1, std::memory_order_acq_rel, std::memory_order_acquire)) {
			continue;
		}

		const uint64_t part_begin_usec = render_list_split_stats.enabled ? OS::get_singleton()->get_ticks_usec() : 0;
		(this->*parallel_part)(uint32_t(claim));
		if (render_list_split_stats.enabled) {
			render_list_split_stats.run_parts.increment();
			render_list_split_stats.run_parts_usec.add(OS::get_singleton()->get_ticks_usec() - part_begin_usec);
			if (p_caller) {
				render_list_split_stats.run_parts_on_caller.increment();
			}
		}
		parallel_parts_done.increment();
		ran = true;
		claim = parallel_claim.load(std::memory_order_acquire);
	}
	return ran;
}

void RenderForwardClustered::_parallel_release_groups(bool p_wait) {
	for (uint32_t i = 0; i < parallel_groups.size();) {
		if (p_wait || WorkerThreadPool::get_singleton()->is_group_task_completed(parallel_groups[i])) {
			WorkerThreadPool::get_singleton()->wait_for_group_task_completion(parallel_groups[i]);
			parallel_groups.remove_at_unordered(i);
		} else {
			i++;
		}
	}
}

uint32_t RenderForwardClustered::_setup_environment(const RenderDataRD *p_render_data, bool p_no_fog, const Size2i &p_screen_size, const Size2 &p_viewport_size, const Color &p_default_bg_color, bool p_opaque_render_buffers, bool p_apply_alpha_multiplier, bool p_pancake_shadows) {
	RendererRD::LightStorage *light_storage = RendererRD::LightStorage::get_singleton();

	Ref<RenderSceneBuffersRD> rd = p_render_data->render_buffers;
	RID env = is_environment(p_render_data->environment) ? p_render_data->environment : RID();
	RID reflection_probe_instance = p_render_data->reflection_probe.is_valid() ? light_storage->reflection_probe_instance_get_probe(p_render_data->reflection_probe) : RID();

	// May do this earlier in RenderSceneRenderRD::render_scene
	uint32_t uniform_buffer_index = scene_state.used_uniform_buffer_count;
	++scene_state.used_uniform_buffer_count;

	if (uniform_buffer_index >= scene_state.uniform_buffers.size()) {
		uint32_t from = scene_state.uniform_buffers.size();
		scene_state.uniform_buffers.resize(uniform_buffer_index + 1);
		for (uint32_t i = from; i < scene_state.uniform_buffers.size(); i++) {
			scene_state.uniform_buffers[i] = p_render_data->scene_data->create_uniform_buffer();
		}
	}

	float luminance_multiplier = rd.is_valid() ? rd->get_luminance_multiplier() : 1.0;

	p_render_data->scene_data->update_ubo(scene_state.uniform_buffers[uniform_buffer_index], get_debug_draw_mode(), env, reflection_probe_instance, p_render_data->camera_attributes, p_pancake_shadows, p_screen_size, p_viewport_size, p_default_bg_color, luminance_multiplier, p_opaque_render_buffers, p_apply_alpha_multiplier);

	// now do implementation UBO

	scene_state.ubo.cluster_shift = Math::get_shift_from_power_of_2(p_render_data->cluster_size);
	scene_state.ubo.max_cluster_element_count_div_32 = p_render_data->cluster_max_elements / 32;
	{
		uint32_t cluster_screen_width = Math::division_round_up((uint32_t)p_screen_size.width, p_render_data->cluster_size);
		uint32_t cluster_screen_height = Math::division_round_up((uint32_t)p_screen_size.height, p_render_data->cluster_size);
		scene_state.ubo.cluster_type_size = cluster_screen_width * cluster_screen_height * (scene_state.ubo.max_cluster_element_count_div_32 + 32);
		scene_state.ubo.cluster_width = cluster_screen_width;
	}

	scene_state.ubo.gi_upscale_for_msaa = false;
	scene_state.ubo.volumetric_fog_enabled = false;

	if (rd.is_valid()) {
		if (rd->get_msaa_3d() != RSE::VIEWPORT_MSAA_DISABLED) {
			scene_state.ubo.gi_upscale_for_msaa = true;
		}

		Ref<RendererRD::Fog::VolumetricFog> fog = RendererRD::Fog::get_active(rd.ptr(), p_render_data->environment);
		if (fog.is_valid()) {
			scene_state.ubo.volumetric_fog_enabled = true;
			float fog_end = fog->length;
			if (fog_end > 0.0) {
				scene_state.ubo.volumetric_fog_inv_length = 1.0 / fog_end;
			} else {
				scene_state.ubo.volumetric_fog_inv_length = 1.0;
			}

			float fog_detail_spread = fog->spread; //reverse lookup
			if (fog_detail_spread > 0.0) {
				scene_state.ubo.volumetric_fog_detail_spread = 1.0 / fog_detail_spread;
			} else {
				scene_state.ubo.volumetric_fog_detail_spread = 1.0;
			}
		}
	}

	if (get_debug_draw_mode() == RSE::VIEWPORT_DEBUG_DRAW_UNSHADED) {
		scene_state.ubo.ss_effects_flags = 0;
	} else if (p_render_data->reflection_probe.is_null() && is_environment(p_render_data->environment)) {
		scene_state.ubo.ssao_ao_affect = environment_get_ssao_ao_channel_affect(p_render_data->environment);
		scene_state.ubo.ssao_light_affect = environment_get_ssao_direct_light_affect(p_render_data->environment);
		uint32_t ss_flags = 0;
		if ((p_opaque_render_buffers || raster_rt_shadow_mask_lit) && raster_rt_shadow_mask.is_valid() && RD::get_singleton()->texture_is_valid(raster_rt_shadow_mask)) {
			ss_flags |= SCREEN_SPACE_EFFECTS_FLAGS_USE_RT_SHADOW_MASK;
		}
		if (p_opaque_render_buffers) {
			ss_flags |= environment_get_ssao_enabled(p_render_data->environment) ? SCREEN_SPACE_EFFECTS_FLAGS_USE_SSAO : 0;
			ss_flags |= environment_get_ssil_enabled(p_render_data->environment) ? SCREEN_SPACE_EFFECTS_FLAGS_USE_SSIL : 0;
			ss_flags |= environment_get_ssr_enabled(p_render_data->environment) ? SCREEN_SPACE_EFFECTS_FLAGS_USE_SSR : 0;
			ss_flags |= bool(GLOBAL_GET_CACHED(bool, "rendering/lights_and_shadows/contact_shadow/enabled")) ? SCREEN_SPACE_EFFECTS_FLAGS_USE_SSCS : 0;

			if (rd.is_valid()) {
				Ref<RenderBufferDataForwardClustered> rb_data;
				if (rd->has_custom_data(RB_SCOPE_FORWARD_CLUSTERED)) {
					rb_data = rd->get_custom_data(RB_SCOPE_FORWARD_CLUSTERED);
					ss_flags |= (rb_data.is_valid() && !rb_data->ss_effects_data.ssr.half_size) ? SCREEN_SPACE_EFFECTS_FLAGS_RESOLVE_SSR : 0;
				}
			}
		}
		if (front_layer_reflection.is_valid()) {
			ss_flags |= SCREEN_SPACE_EFFECTS_FLAGS_FRONT_LAYER_REFLECTION;
		}
		scene_state.ubo.ss_effects_flags = ss_flags;
	} else {
		scene_state.ubo.ss_effects_flags = 0;
	}

	if (uniform_buffer_index >= scene_state.implementation_uniform_buffers.size()) {
		uint32_t from = scene_state.implementation_uniform_buffers.size();
		scene_state.implementation_uniform_buffers.resize(uniform_buffer_index + 1);
		for (uint32_t i = from; i < scene_state.implementation_uniform_buffers.size(); i++) {
			scene_state.implementation_uniform_buffers[i] = RD::get_singleton()->uniform_buffer_create(sizeof(SceneState::UBO));
		}
	}

	RD::get_singleton()->buffer_update(scene_state.implementation_uniform_buffers[uniform_buffer_index], 0, sizeof(SceneState::UBO), &scene_state.ubo);

	return uniform_buffer_index;
}

void RenderForwardClustered::SceneState::grow_instance_buffer(RenderListType p_render_list, uint32_t p_req_element_count, bool p_append) {
	if (p_req_element_count > 0) {
		if (instance_buffer[p_render_list].get_size(0u) < p_req_element_count * sizeof(SceneState::ElementData)) {
			instance_buffer[p_render_list].uninit();
			uint32_t new_size = Math::nearest_power_of_2_templated(MAX(uint64_t(INSTANCE_DATA_BUFFER_MIN_SIZE), p_req_element_count));
			instance_buffer[p_render_list].set_storage_size(0u, new_size * sizeof(SceneState::ElementData));
			curr_gpu_ptr[p_render_list] = nullptr;
		}

		const bool must_remap = instance_buffer[p_render_list].prepare_for_map(p_append);
		if (must_remap) {
			curr_gpu_ptr[p_render_list] = nullptr;
		}
	}
}

#ifdef DEBUG_ENABLED
void RenderForwardClustered::_store_instance_data(const GeometryInstanceForwardClustered *p_inst, const GeometryInstanceSurfaceDataCache *p_surface, uint32_t p_flags, uint32_t p_gi_offset, SceneState::InstanceData *r_instance_data) {
	if (likely(p_inst->store_transform_cache)) {
		RendererRD::MaterialStorage::store_transform_transposed_3x4(p_inst->transform, r_instance_data->transform);
		RendererRD::MaterialStorage::store_transform_transposed_3x4(p_inst->prev_transform, r_instance_data->prev_transform);

#ifdef REAL_T_IS_DOUBLE
		// Split the origin into two components, the float approximation and the missing precision.
		// In the shader we will combine these back together to restore the lost precision.
		RendererRD::MaterialStorage::split_double(p_inst->transform.origin.x, &r_instance_data->transform[3], &r_instance_data->model_precision[0]);
		RendererRD::MaterialStorage::split_double(p_inst->transform.origin.y, &r_instance_data->transform[7], &r_instance_data->model_precision[1]);
		RendererRD::MaterialStorage::split_double(p_inst->transform.origin.z, &r_instance_data->transform[11], &r_instance_data->model_precision[2]);
		RendererRD::MaterialStorage::split_double(p_inst->prev_transform.origin.x, &r_instance_data->prev_transform[3], &r_instance_data->prev_model_precision[0]);
		RendererRD::MaterialStorage::split_double(p_inst->prev_transform.origin.y, &r_instance_data->prev_transform[7], &r_instance_data->prev_model_precision[1]);
		RendererRD::MaterialStorage::split_double(p_inst->prev_transform.origin.z, &r_instance_data->prev_transform[11], &r_instance_data->prev_model_precision[2]);
#endif
	} else {
		RendererRD::MaterialStorage::store_transform_transposed_3x4(Transform3D(), r_instance_data->transform);
		RendererRD::MaterialStorage::store_transform_transposed_3x4(Transform3D(), r_instance_data->prev_transform);
#ifdef REAL_T_IS_DOUBLE
		memset(r_instance_data->model_precision, 0, sizeof(r_instance_data->model_precision));
		memset(r_instance_data->prev_model_precision, 0, sizeof(r_instance_data->prev_model_precision));
#endif
	}

	r_instance_data->flags = p_flags;
	r_instance_data->gi_offset = p_gi_offset;
	r_instance_data->layer_mask = p_inst->layer_mask;
	r_instance_data->instance_uniforms_ofs = uint32_t(p_inst->shader_uniforms_offset);
	r_instance_data->set_lightmap_uv_scale(p_inst->lightmap_uv_scale);

	AABB surface_aabb = AABB(Vector3(0.0, 0.0, 0.0), Vector3(1.0, 1.0, 1.0));
	uint64_t format = RendererRD::MeshStorage::get_singleton()->mesh_surface_get_format(p_surface->surface);
	Vector4 uv_scale = Vector4(0.0, 0.0, 0.0, 0.0);

	if (format & RSE::ARRAY_FLAG_COMPRESS_ATTRIBUTES) {
		surface_aabb = RendererRD::MeshStorage::get_singleton()->mesh_surface_get_aabb(p_surface->surface);
		uv_scale = RendererRD::MeshStorage::get_singleton()->mesh_surface_get_uv_scale(p_surface->surface);
	}

	r_instance_data->set_compressed_aabb(surface_aabb);
	r_instance_data->set_uv_scale(uv_scale);
}
#endif

void RenderForwardClustered::_instance_slot_compute(const GeometryInstanceForwardClustered *p_instance, InstanceSlotData &r_data) {
	// Same values as the instance fields of the per-element record (_store_instance_data()).
	if (likely(p_instance->store_transform_cache)) {
		RendererRD::MaterialStorage::store_transform_transposed_3x4(p_instance->transform, r_data.transform);
		RendererRD::MaterialStorage::store_transform_transposed_3x4(p_instance->prev_transform, r_data.prev_transform);
#ifdef REAL_T_IS_DOUBLE
		RendererRD::MaterialStorage::split_double(p_instance->transform.origin.x, &r_data.transform[3], &r_data.model_precision[0]);
		RendererRD::MaterialStorage::split_double(p_instance->transform.origin.y, &r_data.transform[7], &r_data.model_precision[1]);
		RendererRD::MaterialStorage::split_double(p_instance->transform.origin.z, &r_data.transform[11], &r_data.model_precision[2]);
		RendererRD::MaterialStorage::split_double(p_instance->prev_transform.origin.x, &r_data.prev_transform[3], &r_data.prev_model_precision[0]);
		RendererRD::MaterialStorage::split_double(p_instance->prev_transform.origin.y, &r_data.prev_transform[7], &r_data.prev_model_precision[1]);
		RendererRD::MaterialStorage::split_double(p_instance->prev_transform.origin.z, &r_data.prev_transform[11], &r_data.prev_model_precision[2]);
		r_data.model_precision[3] = 0.0f;
		r_data.prev_model_precision[3] = 0.0f;
#endif
	} else {
		RendererRD::MaterialStorage::store_transform_transposed_3x4(Transform3D(), r_data.transform);
		RendererRD::MaterialStorage::store_transform_transposed_3x4(Transform3D(), r_data.prev_transform);
#ifdef REAL_T_IS_DOUBLE
		memset(r_data.model_precision, 0, sizeof(r_data.model_precision));
		memset(r_data.prev_model_precision, 0, sizeof(r_data.prev_model_precision));
#endif
	}
	r_data.layer_mask = p_instance->layer_mask;
	r_data.instance_uniforms_ofs = uint32_t(p_instance->shader_uniforms_offset);
	r_data.pad[0] = 0;
	r_data.pad[1] = 0;
	r_data.lightmap_uv_scale[0] = p_instance->lightmap_uv_scale.position.x;
	r_data.lightmap_uv_scale[1] = p_instance->lightmap_uv_scale.position.y;
	r_data.lightmap_uv_scale[2] = p_instance->lightmap_uv_scale.size.x;
	r_data.lightmap_uv_scale[3] = p_instance->lightmap_uv_scale.size.y;
}

void RenderForwardClustered::_surface_slot_alloc(GeometryInstanceSurfaceDataCache *p_surface) {
	SurfaceSlots &slots = surface_slots;
	uint32_t slot;
	if (!slots.free_slots.is_empty()) {
		slot = slots.free_slots[slots.free_slots.size() - 1];
		slots.free_slots.resize(slots.free_slots.size() - 1);
	} else {
		slot = slots.data.size();
		slots.data.push_back(SurfaceSlotData());
	}
	p_surface->surface_slot = slot;

	// Same values as the surface fields of the per-element record (_store_instance_data()).
	AABB aabb = AABB(Vector3(0.0, 0.0, 0.0), Vector3(1.0, 1.0, 1.0));
	Vector4 uv_scale = Vector4(0.0, 0.0, 0.0, 0.0);
	RendererRD::MeshStorage *mesh_storage = RendererRD::MeshStorage::get_singleton();
	if (mesh_storage->mesh_surface_get_format(p_surface->surface) & RSE::ARRAY_FLAG_COMPRESS_ATTRIBUTES) {
		aabb = mesh_storage->mesh_surface_get_aabb(p_surface->surface);
		uv_scale = mesh_storage->mesh_surface_get_uv_scale(p_surface->surface);
	}
	slots.dirty.push_back(slot);
	SurfaceSlotData &data = slots.data[slot];
	data.compressed_aabb_position[0] = aabb.position.x;
	data.compressed_aabb_position[1] = aabb.position.y;
	data.compressed_aabb_position[2] = aabb.position.z;
	data.compressed_aabb_position[3] = 0.0f;
	data.compressed_aabb_size[0] = aabb.size.x;
	data.compressed_aabb_size[1] = aabb.size.y;
	data.compressed_aabb_size[2] = aabb.size.z;
	data.material_feedback_index = UINT32_MAX; // Set by _fill_instance_data() when texture streaming runs.
	data.uv_scale[0] = uv_scale.x;
	data.uv_scale[1] = uv_scale.y;
	data.uv_scale[2] = uv_scale.z;
	data.uv_scale[3] = uv_scale.w;
}

void RenderForwardClustered::_surface_slot_free(GeometryInstanceSurfaceDataCache *p_surface) {
	if (p_surface->surface_slot == UINT32_MAX) {
		return;
	}
	surface_slots.free_slots.push_back(p_surface->surface_slot);
	p_surface->surface_slot = UINT32_MAX;
}

void RenderForwardClustered::_instance_slot_alloc(GeometryInstanceForwardClustered *p_instance) {
	InstanceSlots &slots = instance_slots;
	uint32_t slot;
	if (!slots.free_slots.is_empty()) {
		slot = slots.free_slots[slots.free_slots.size() - 1];
		slots.free_slots.resize(slots.free_slots.size() - 1);
	} else {
		slot = slots.data.size();
		slots.data.push_back(InstanceSlotData());
		slots.owners.push_back(nullptr);
	}
	slots.owners[slot] = p_instance;
	p_instance->instance_slot = slot;
	p_instance->instance_slot_dirty = false;
	p_instance->_mark_instance_slot_dirty();
}

void RenderForwardClustered::_instance_slot_free(GeometryInstanceForwardClustered *p_instance) {
	if (p_instance->instance_slot == UINT32_MAX) {
		return;
	}
	// It may still be listed as dirty: _instance_slots_flush() skips a slot without owner, or whose owner is not dirty.
	instance_slots.owners[p_instance->instance_slot] = nullptr;
	instance_slots.free_slots.push_back(p_instance->instance_slot);
	p_instance->instance_slot = UINT32_MAX;
}

void RenderForwardClustered::GeometryInstanceForwardClustered::_mark_instance_slot_dirty() {
	if (instance_slot_dirty || instance_slot == UINT32_MAX) {
		return;
	}
	InstanceSlots &slots = RenderForwardClustered::get_singleton()->instance_slots;
	slots.dirty_lock.lock();
	instance_slot_dirty = true;
	slots.dirty.push_back(instance_slot);
	slots.dirty_lock.unlock();
}

void RenderForwardClustered::_instance_slots_flush() {
	InstanceSlots &slots = instance_slots;
#ifdef DEBUG_ENABLED
	if (slots.check) {
		const uint64_t frame = RSG::rasterizer->get_frame_number();
		if (frame != slots.frame) {
			slots.frame = frame;
			slots.frames++;
			if (slots.frames == 240) {
				MutexLock lock(slots.first_mismatch_mutex);
				print_line(vformat("Instance slots: %d in use, %.1f written per frame, %d surface slots; %.0f elements checked per frame, %d differences%s.",
						slots.owners.size() - slots.free_slots.size(), slots.slots_written / 240.0, surface_slots.data.size() - surface_slots.free_slots.size(), slots.checked.get() / 240.0, slots.mismatches.get(), slots.first_mismatch.is_empty() ? String() : " (first: " + slots.first_mismatch + ")"));
				slots.frames = 0;
				slots.slots_written = 0;
				slots.checked.set(0);
				slots.mismatches.set(0);
				slots.first_mismatch = String();
			}
		}
	}
#endif
	instance_slots_written.clear();
	for (uint32_t slot : slots.dirty) {
		GeometryInstanceForwardClustered *instance = slots.owners[slot];
		if (!instance || !instance->instance_slot_dirty) {
			continue;
		}
		_instance_slot_compute(instance, slots.data[slot]);
		instance->instance_slot_dirty = false;
		instance_slots_written.push_back(slot);
#ifdef DEBUG_ENABLED
		slots.slots_written++;
#endif
	}
	slots.dirty.clear();
	_slot_buffers_upload();
}

void RenderForwardClustered::SlotUploadBuffer::ensure(uint32_t p_slot_count) {
	if (buffer.is_valid() && capacity >= p_slot_count) {
		return;
	}
	RenderingDevice *rd = RD::get_singleton();
	if (buffer.is_valid()) {
		rd->free_rid(buffer); // Freed once the frames using it are done.
	}
	capacity = Math::nearest_power_of_2_templated(MAX(1024u, p_slot_count));
	buffer = rd->storage_buffer_create(capacity * slot_size, Vector<uint8_t>(), BitField<RenderingDevice::StorageBufferUsage>(), RD::BUFFER_CREATION_DYNAMIC_PERSISTENT_BIT);
	written.resize(MAX(rd->get_frame_delay(), 1u));
	for (LocalVector<uint32_t> &slots : written) {
		slots.clear();
	}
	last_written_map.resize(capacity);
	full_writes = written.size();
	mapped_frame = UINT64_MAX;
	mapped = nullptr;
}

void RenderForwardClustered::SlotUploadBuffer::upload(uint32_t p_slot_count, const uint8_t *p_slots, Span<uint32_t> p_dirty, uint64_t p_frame) {
	ensure(p_slot_count);
	const bool advance = mapped_frame != p_frame;
	const bool full = advance && full_writes > 0;
	if (advance) {
		mapped = RD::get_singleton()->buffer_persistent_map_advance(buffer);
		mapped_frame = p_frame;
		map_index = (map_index + 1) % written.size();
		written[map_index].clear();
		if (full) {
			memcpy(mapped, p_slots, size_t(p_slot_count) * slot_size);
			full_writes--;
		}
	}

	// Record real changes even on a full upload. Later list fills can change the same slot again this frame.
	for (uint32_t slot : p_dirty) {
		last_written_map[slot] = map_index;
		written[map_index].push_back(slot);
		if (!full) {
			memcpy(mapped + size_t(slot) * slot_size, p_slots + size_t(slot) * slot_size, slot_size);
		}
	}

	if (advance && !full) {
		// Catch up this copy from the most recent writer only. Slots updated above are already current.
		for (uint32_t i = 0; i < written.size(); i++) {
			if (i == map_index) {
				continue;
			}
			for (uint32_t slot : written[i]) {
				if (slot < p_slot_count && last_written_map[slot] == i) {
					memcpy(mapped + size_t(slot) * slot_size, p_slots + size_t(slot) * slot_size, slot_size);
				}
			}
		}
	}
}

void RenderForwardClustered::SlotUploadBuffer::free() {
	if (buffer.is_valid()) {
		RD::get_singleton()->free_rid(buffer);
		buffer = RID();
	}
	capacity = 0;
}

void RenderForwardClustered::_slot_buffers_upload() {
	const uint64_t frame = RSG::rasterizer->get_frame_number();

	const uint8_t *instance_data = reinterpret_cast<const uint8_t *>(instance_slots.data.ptr());
	instance_slot_buffer.upload(instance_slots.data.size(), instance_data, instance_slots_written, frame);

	const uint8_t *surface_data = reinterpret_cast<const uint8_t *>(surface_slots.data.ptr());
	surface_slot_buffer.upload(surface_slots.data.size(), surface_data, surface_slots.dirty, frame);
	surface_slots.dirty.clear();
}

#ifdef DEBUG_ENABLED
void RenderForwardClustered::_instance_slot_check(const GeometryInstanceForwardClustered *p_instance, const GeometryInstanceSurfaceDataCache *p_surface, const SceneState::InstanceData &p_data) {
	InstanceSlots &slots = instance_slots;
	slots.checked.increment();
	if (p_instance->instance_slot == UINT32_MAX) {
		return;
	}
	const InstanceSlotData &slot = slots.data[p_instance->instance_slot];
	const char *field = nullptr;
	if (memcmp(slot.transform, p_data.transform, sizeof(slot.transform)) != 0) {
		field = "transform";
	} else if (memcmp(slot.prev_transform, p_data.prev_transform, sizeof(slot.prev_transform)) != 0) {
		field = "prev_transform";
	} else if (slot.layer_mask != p_data.layer_mask) {
		field = "layer_mask";
	} else if (slot.instance_uniforms_ofs != p_data.instance_uniforms_ofs) {
		field = "instance_uniforms_ofs";
	} else if (memcmp(slot.lightmap_uv_scale, p_data.lightmap_uv_scale, sizeof(slot.lightmap_uv_scale)) != 0) {
		field = "lightmap_uv_scale";
#ifdef REAL_T_IS_DOUBLE
	} else if (memcmp(slot.model_precision, p_data.model_precision, sizeof(float) * 3) != 0 || memcmp(slot.prev_model_precision, p_data.prev_model_precision, sizeof(float) * 3) != 0) {
		field = "model_precision";
#endif
	} else if (p_surface->surface_slot != UINT32_MAX) {
		// The fourth component of the AABB vectors is never written in InstanceData, nor read.
		const SurfaceSlotData &surface = surface_slots.data[p_surface->surface_slot];
		if (memcmp(surface.compressed_aabb_position, p_data.compressed_aabb_position, sizeof(float) * 3) != 0 || memcmp(surface.compressed_aabb_size, p_data.compressed_aabb_size, sizeof(float) * 3) != 0) {
			field = "compressed_aabb";
		} else if (memcmp(surface.uv_scale, p_data.uv_scale, sizeof(surface.uv_scale)) != 0) {
			field = "uv_scale";
		}
	} else {
		field = "surface without slot";
	}
	if (field && slots.mismatches.increment() == 1) {
		MutexLock lock(slots.first_mismatch_mutex);
		slots.first_mismatch = vformat("%s, slot %d, base type %d, transform status %d, still marked dirty: %s", field, p_instance->instance_slot, int(p_instance->data->base_type), int(p_instance->transform_status), p_instance->instance_slot_dirty ? "yes" : "no");
		print_line("Instance slots: difference in frame " + itos(RSG::rasterizer->get_frame_number()) + ": " + slots.first_mismatch);
	}
}
#endif

void RenderForwardClustered::_fill_instance_data(RenderListType p_render_list, int *p_render_info, uint32_t p_offset, int32_t p_max_elements, bool p_update_buffer) {
	RenderList *rl = &render_list[p_render_list];
	uint32_t element_total = p_max_elements >= 0 ? uint32_t(p_max_elements) : rl->elements.size();

#ifdef MODULE_TEXTURE_STREAMING_ENABLED
	// Texture streaming maps each feedback buffer's entries back to the materials registered in it this frame
	// (feedback_buffer_material_index(), not thread-safe: done here, before the parallel fill). The index goes to the
	// surface slot, which the vertex stage reads.
	if (TextureStreaming::get_singleton()->feedback_buffer_get_uniform_rid().is_valid()) {
		for (uint32_t i = 0; i < element_total; i++) {
			const GeometryInstanceSurfaceDataCache *surface = rl->elements[i + p_offset];
			if (likely(surface->material->material_feedback_rid.is_null() || surface->surface_slot == UINT32_MAX)) {
				continue;
			}
			const uint32_t index = TextureStreaming::get_singleton()->feedback_buffer_material_index(surface->material->material_feedback_rid);
			SurfaceSlotData &data = surface_slots.data[surface->surface_slot];
			if (data.material_feedback_index != index) {
				data.material_feedback_index = index;
				surface_slots.dirty.push_back(surface->surface_slot);
			}
		}
	}
#endif

	_instance_slots_flush();

	rl->element_info.resize(p_offset + element_total);

	// If p_offset == 0, grow_instance_buffer resets and increment the buffer.
	// If this behavior ever changes, _render_shadow_begin may need to change.
	scene_state.grow_instance_buffer(p_render_list, p_offset + element_total, p_offset != 0u);
	if (!scene_state.curr_gpu_ptr[p_render_list] && element_total > 0u) {
		// The old buffer was replaced for another larger one. We must start copying from scratch.
		scene_state.curr_gpu_ptr[p_render_list] = reinterpret_cast<SceneState::ElementData *>(scene_state.instance_buffer[p_render_list].map_raw_for_upload(0u));
		// The elements before p_offset belong to earlier calls (the previous shadow passes), drawn from this buffer too:
		// only their entries are written again, their element info (instancing repeats) stays as it was computed.
		for (uint32_t i = 0; i < p_offset; i++) {
			const GeometryInstanceSurfaceDataCache *surface = rl->elements[i];
			const GeometryInstanceForwardClustered *inst = surface->owner;
			scene_state.curr_gpu_ptr[p_render_list][i] = { inst->instance_slot, surface->surface_slot, inst->flags_cache, inst->gi_offset_cache };
		}
	}

	if (p_render_info) {
		p_render_info[RSE::VIEWPORT_RENDER_INFO_OBJECTS_IN_FRAME] += element_total;
	}

	// Large lists are filled by several threads in ranges of elements; the runs of repeated elements are counted
	// afterwards, in order.
	const uint64_t begin_usec = render_list_split_stats.enabled ? OS::get_singleton()->get_ticks_usec() : 0;
	fill_instance_data_repeats.resize(element_total);
	uint32_t part_count = 1;
	if (list_build_min_instances > 0 && list_build_max_threads > 1) {
		part_count = CLAMP(element_total / (list_build_min_instances * 4), 1u, list_build_max_threads * 2);
	}
	if (part_count > 1) {
		FillInstanceDataParameters &params = fill_instance_data_params;
		params.render_list = p_render_list;
		params.offset = p_offset;
		params.count = element_total;
		params.part_count = part_count;
		_parallel_run(part_count, list_build_max_threads, &RenderForwardClustered::_fill_instance_data_part);
	} else {
		_fill_instance_data_range(p_render_list, p_offset, 0, element_total);
	}

	uint32_t repeats = 0;
	for (uint32_t i = 0; i < element_total; i++) {
		if (fill_instance_data_repeats[i] && repeats < RenderElementInfo::MAX_REPEATS) {
			//this element is the same as the previous one, count repeats to draw it using instancing
			repeats++;
		} else {
			if (repeats > 0) {
				for (uint32_t j = 1; j <= repeats; j++) {
					rl->element_info[p_offset + i - j].repeat = j;
				}
			}
			repeats = 1;
			if (p_render_info) {
				p_render_info[RSE::VIEWPORT_RENDER_INFO_DRAW_CALLS_IN_FRAME]++;
			}
		}
	}

	if (repeats > 0) {
		for (uint32_t j = 1; j <= repeats; j++) {
			rl->element_info[p_offset + element_total - j].repeat = j;
		}
	}

	if (render_list_split_stats.enabled) {
		render_list_split_stats.instance_data_usec += OS::get_singleton()->get_ticks_usec() - begin_usec;
		render_list_split_stats.parallel_builds += part_count > 1 ? 1 : 0;
	}

	if (p_update_buffer && element_total > 0u) {
		RenderingDevice::get_singleton()->buffer_flush(scene_state.instance_buffer[p_render_list]._get(0u));
	}
}

void RenderForwardClustered::_fill_instance_data_part(uint32_t p_part) {
	const FillInstanceDataParameters &params = fill_instance_data_params;
	const uint32_t from = uint32_t(uint64_t(params.count) * p_part / params.part_count);
	const uint32_t to = uint32_t(uint64_t(params.count) * (p_part + 1) / params.part_count);
	_fill_instance_data_range(params.render_list, params.offset, from, to);
}

void RenderForwardClustered::_fill_instance_data_range(RenderListType p_render_list, uint32_t p_offset, uint32_t p_from, uint32_t p_to) {
	RenderList *rl = &render_list[p_render_list];
	for (uint32_t i = p_from; i < p_to; i++) {
		GeometryInstanceSurfaceDataCache *surface = rl->elements[i + p_offset];
		GeometryInstanceForwardClustered *inst = surface->owner;

#ifdef DEBUG_ENABLED
		if (unlikely(instance_slots.check)) {
			SceneState::InstanceData instance_data;
			_store_instance_data(inst, surface, inst->flags_cache, inst->gi_offset_cache, &instance_data);
			_instance_slot_check(inst, surface, instance_data);
		}
#endif

		scene_state.curr_gpu_ptr[p_render_list][i + p_offset] = { inst->instance_slot, surface->surface_slot, inst->flags_cache, inst->gi_offset_cache };

		// Same as the previous element: drawn with it, instanced. Multimeshes and mesh instances never are.
		const bool cant_repeat = inst->flags_cache & INSTANCE_DATA_FLAG_MULTIMESH || inst->mesh_instance.is_valid();
		bool repeat = false;
		if (i > 0 && !cant_repeat) {
			const GeometryInstanceSurfaceDataCache *prev_surface = rl->elements[i - 1 + p_offset];
			const GeometryInstanceForwardClustered *prev_inst = prev_surface->owner;
			const bool prev_cant_repeat = prev_inst->flags_cache & INSTANCE_DATA_FLAG_MULTIMESH || prev_inst->mesh_instance.is_valid();
			// A dithered fade is a specialization constant of the draw's pipeline: an instance that has one is not drawn
			// with one that has none.
			repeat = !prev_cant_repeat && prev_surface->sort.sort_key1 == surface->sort.sort_key1 && prev_surface->sort.sort_key2 == surface->sort.sort_key2 && prev_surface->uses_lightmap_specular == surface->uses_lightmap_specular && inst->mirror == prev_inst->mirror && inst->cube_face_mask == prev_inst->cube_face_mask && ((inst->flags_cache ^ prev_inst->flags_cache) & INSTANCE_DATA_FLAG_FADE_DITHER) == 0;
			// Double sided shadows are a cull mode, which one draw has one of. Only the shadow passes (secondary list) use it.
			repeat = repeat && (p_render_list != RENDER_LIST_SECONDARY || ((prev_surface->flags ^ surface->flags) & GeometryInstanceSurfaceDataCache::FLAG_USES_DOUBLE_SIDED_SHADOWS) == 0);
		}
		fill_instance_data_repeats[i] = repeat;

		RenderElementInfo &element_info = rl->element_info[p_offset + i];
		element_info.value = uint32_t(surface->sort.sort_key1 & 0xFFF);
		element_info.cube_face_mask = inst->cube_face_mask;
		element_info.multimesh_first = surface->multimesh_range.first;
		element_info.multimesh_count = surface->multimesh_range.count;
		element_info.uses_dither_fade = (inst->flags_cache & INSTANCE_DATA_FLAG_FADE_DITHER) != 0;
		element_info.uses_lightmap_specular = surface->uses_lightmap_specular;
	}
}

_FORCE_INLINE_ static uint32_t _indices_to_primitives(RSE::PrimitiveType p_primitive, uint32_t p_indices) {
	static const uint32_t divisor[RSE::PRIMITIVE_MAX] = { 1, 2, 1, 3, 1 };
	static const uint32_t subtractor[RSE::PRIMITIVE_MAX] = { 0, 0, 1, 0, 2 };
	return (p_indices - subtractor[p_primitive]) / divisor[p_primitive];
}
void RenderForwardClustered::_fill_render_list(RenderListType p_render_list, const RenderDataRD *p_render_data, PassMode p_pass_mode, bool p_using_sdfgi, bool p_using_opaque_gi, bool p_using_motion_pass, bool p_append, bool p_alpha_only) {
	if (p_render_list == RENDER_LIST_OPAQUE) {
		scene_state.used_sss = false;
		scene_state.used_screen_texture = false;
		scene_state.used_normal_texture = false;
		scene_state.used_depth_texture = false;
		scene_state.used_lightmap = false;
		scene_state.used_opaque_stencil = false;
		scene_state.used_opaque_shadow_tracers = false;
	}

	Plane near_plane = Plane(-p_render_data->scene_data->cam_transform.basis.get_column(Vector3::AXIS_Z), p_render_data->scene_data->cam_transform.origin);
	near_plane.d += p_render_data->scene_data->cam_projection.get_z_near();
	float z_max = p_render_data->scene_data->cam_projection.get_z_far() - p_render_data->scene_data->cam_projection.get_z_near();

	RenderList *rl = &render_list[p_render_list];
	_update_dirty_geometry_instances();
	_instance_slots_flush();

	if (!p_append) {
		rl->clear();
		if (p_render_list == RENDER_LIST_OPAQUE) {
			// Opaque fills motion, alpha and OIT lists.
			render_list[RENDER_LIST_MOTION].clear();
			render_list[RENDER_LIST_ALPHA].clear();
			render_list[RENDER_LIST_OIT].clear();
		}
	}

	//fill list

	const uint64_t begin_usec = render_list_split_stats.enabled ? OS::get_singleton()->get_ticks_usec() : 0;
	const uint32_t instance_count = p_render_data->instances->size();

	FillRenderListParameters &params = fill_render_list_params;
	params.render_list = p_render_list;
	params.cull_flag = 0;
	if (params.cascade) {
		params.cull_flag = GeometryInstanceSurfaceDataCache::FLAG_CULL_CASCADE;
	} else if (params.sdf_region) {
		params.cull_flag = GeometryInstanceSurfaceDataCache::FLAG_CULL_SDFGI;
	}
	params.render_data = p_render_data;
	params.pass_mode = p_pass_mode;
	params.using_sdfgi = p_using_sdfgi;
	params.using_opaque_gi = p_using_opaque_gi;
	params.using_motion_pass = p_using_motion_pass;
	params.alpha_only = p_alpha_only;
	params.near_plane = near_plane;
	params.z_max = z_max;
	params.max_lightmap_captures = scene_state.max_lightmap_captures;
	params.frame = RSG::rasterizer->get_frame_number();
	Ref<RenderBufferDataForwardClustered> picture_changed_view;
	if (p_alpha_only && p_render_data->render_buffers.is_valid()) {
		picture_changed_view = p_render_data->render_buffers->get_custom_data(RB_SCOPE_FORWARD_CLUSTERED);
	}
	params.picture_changed_since = picture_changed_view.is_valid() ? picture_changed_view->dlss_rr_frame : UINT64_MAX;
	// rendering/visibility_range/dithered_fade: in the color lists of a view.
	params.dither_fades = p_pass_mode == PASS_MODE_COLOR && _view_dithers_visibility_range_fades(p_render_data);
	// rendering/anti_aliasing/quality/material_alpha_antialiasing: alpha to coverage turns a fragment's alpha into a
	// sample mask, so it antialiases only in a view with MSAA. Such a view keeps it. In the others it is kept or dropped
	// per the setting; "not temporal" drops it where TAA or a temporal upscaler antialiases the scissor's edge itself
	// (and where FSR's reactive mask would cover every surface the transparent pass draws). Not for the path tracer's
	// raster overlay (p_alpha_only), which has no opaque pass.
	params.opaque_alpha_antialiasing = false;
	if (material_alpha_antialiasing != MATERIAL_ALPHA_ANTIALIASING_ALWAYS && p_pass_mode == PASS_MODE_COLOR && !p_alpha_only) {
		const bool has_render_buffers = p_render_data->render_buffers.is_valid();
		const bool msaa = has_render_buffers && p_render_data->render_buffers->get_msaa_3d() != RSE::VIEWPORT_MSAA_DISABLED;
		if (!msaa) {
			params.opaque_alpha_antialiasing = material_alpha_antialiasing == MATERIAL_ALPHA_ANTIALIASING_MSAA_ONLY;
			if (!params.opaque_alpha_antialiasing && has_render_buffers && !p_render_data->reflection_probe.is_valid()) {
				params.opaque_alpha_antialiasing = p_render_data->render_buffers->get_use_taa() || _resolve_scale_3d_mode(p_render_data->render_buffers) != SCALE_3D_NONE;
			}
		}
	}

	// Large lists are filled by several threads, in contiguous ranges of instances merged in order: the same lists
	// in the same order as filled serially.
	uint32_t chunk_count = 1;
	if (list_build_min_instances > 0 && list_build_max_threads > 1) {
		chunk_count = CLAMP(instance_count / list_build_min_instances, 1u, list_build_max_threads * 2);
	}

	for (int attempt = 0; attempt < 2; attempt++) {
		if (fill_render_list_chunks.size() < chunk_count) {
			fill_render_list_chunks.resize(chunk_count);
		}
		for (uint32_t i = 0; i < chunk_count; i++) {
			FillRenderListChunk &chunk = fill_render_list_chunks[i];
			chunk.from_instance = uint32_t(uint64_t(instance_count) * i / chunk_count);
			chunk.to_instance = uint32_t(uint64_t(instance_count) * (i + 1) / chunk_count);
			chunk.elements.clear();
			chunk.alpha_elements.clear();
			chunk.oit_elements.clear();
			chunk.motion_elements.clear();
			chunk.lightmap_captures.clear();
			chunk.used = 0;
			chunk.visible_primitives = 0;
			chunk.shadow_primitives = 0;
		}

		if (chunk_count > 1) {
			_parallel_run(chunk_count, list_build_max_threads, &RenderForwardClustered::_fill_render_list_part);
		} else {
			_fill_render_list_chunk(fill_render_list_chunks[0]);
		}

		// Lightmap captures beyond the limit are dropped in instance order, which only one chunk knows: redo serially.
		uint32_t captures = 0;
		for (uint32_t i = 0; i < chunk_count; i++) {
			captures += fill_render_list_chunks[i].lightmap_captures.size();
		}
		if (chunk_count == 1 || captures <= scene_state.max_lightmap_captures) {
			break;
		}
		chunk_count = 1;
	}

	uint32_t lightmap_captures_used = 0;
	uint32_t used = 0;
	for (uint32_t i = 0; i < chunk_count; i++) {
		const FillRenderListChunk &chunk = fill_render_list_chunks[i];
		for (GeometryInstanceSurfaceDataCache *surf : chunk.elements) {
			rl->add_element(surf);
		}
		for (GeometryInstanceSurfaceDataCache *surf : chunk.alpha_elements) {
			render_list[RENDER_LIST_ALPHA].add_element(surf);
		}
		for (GeometryInstanceSurfaceDataCache *surf : chunk.oit_elements) {
			render_list[RENDER_LIST_OIT].add_element(surf);
		}
		for (GeometryInstanceSurfaceDataCache *surf : chunk.motion_elements) {
			render_list[RENDER_LIST_MOTION].add_element(surf);
		}

		for (GeometryInstanceForwardClustered *inst : chunk.lightmap_captures) {
			Color pt_probe_sh[9];
			const Color *src_capture;
			if (pt_probes_fill && pt_probes->get_sh(inst->pt_probe_slot, inst, pt_probe_sh)) {
				for (Color &c : pt_probe_sh) {
					c *= pt_probe_sh_scale;
				}
				src_capture = pt_probe_sh;
			} else {
				src_capture = inst->lightmap_sh->sh;
			}
			LightmapCaptureData &lcd = scene_state.lightmap_captures[lightmap_captures_used];
			for (int j = 0; j < 9; j++) {
				lcd.sh[j * 4 + 0] = src_capture[j].r;
				lcd.sh[j * 4 + 1] = src_capture[j].g;
				lcd.sh[j * 4 + 2] = src_capture[j].b;
				lcd.sh[j * 4 + 3] = src_capture[j].a;
			}
			inst->gi_offset_cache = lightmap_captures_used;
			lightmap_captures_used++;
		}

		used |= chunk.used;
		if (p_render_data->render_info) {
			p_render_data->render_info->info[RSE::VIEWPORT_RENDER_INFO_TYPE_VISIBLE][RSE::VIEWPORT_RENDER_INFO_PRIMITIVES_IN_FRAME] += int(chunk.visible_primitives);
			p_render_data->render_info->info[RSE::VIEWPORT_RENDER_INFO_TYPE_SHADOW][RSE::VIEWPORT_RENDER_INFO_PRIMITIVES_IN_FRAME] += int(chunk.shadow_primitives);
		}
	}

	scene_state.used_sss = scene_state.used_sss || (used & FillRenderListChunk::USED_SSS);
	scene_state.used_screen_texture = scene_state.used_screen_texture || (used & FillRenderListChunk::USED_SCREEN_TEXTURE);
	scene_state.used_normal_texture = scene_state.used_normal_texture || (used & FillRenderListChunk::USED_NORMAL_TEXTURE);
	scene_state.used_depth_texture = scene_state.used_depth_texture || (used & FillRenderListChunk::USED_DEPTH_TEXTURE);
	scene_state.used_lightmap = scene_state.used_lightmap || (used & FillRenderListChunk::USED_LIGHTMAP);
	scene_state.used_opaque_stencil = scene_state.used_opaque_stencil || (used & FillRenderListChunk::USED_OPAQUE_STENCIL);
	scene_state.used_opaque_shadow_tracers = scene_state.used_opaque_shadow_tracers || (used & FillRenderListChunk::USED_OPAQUE_SHADOW_TRACERS);
	if (used & FillRenderListChunk::USED_PICTURE_CHANGED) {
		picture_changed_view->dlss_rr_picture_changed = true;
	}

	if (render_list_split_stats.enabled) {
		render_list_split_stats.fill_usec += OS::get_singleton()->get_ticks_usec() - begin_usec;
		render_list_split_stats.parallel_builds += chunk_count > 1 ? 1 : 0;

		const bool main_view = p_render_list == RENDER_LIST_OPAQUE && p_pass_mode == PASS_MODE_COLOR;
		const bool shadow_pass = p_render_list == RENDER_LIST_SECONDARY && (p_pass_mode == PASS_MODE_SHADOW || p_pass_mode == PASS_MODE_SHADOW_DP || p_pass_mode == PASS_MODE_SHADOW_CUBE);
		if (main_view || shadow_pass) {
			const RenderSceneDataRD *scene_data = p_render_data->scene_data;
			uint32_t camera = hash_murmur3_buffer(&scene_data->cam_transform, sizeof(Transform3D));
			camera = hash_murmur3_buffer(&scene_data->cam_projection, sizeof(Projection), camera);
			camera = hash_murmur3_buffer(&scene_data->main_cam_transform, sizeof(Transform3D), camera);
			camera = hash_murmur3_one_float(scene_data->lod_distance_multiplier, camera);
			camera = hash_murmur3_one_float(scene_data->screen_mesh_lod_threshold, camera);
			const uint64_t key = shadow_pass ? shadow_append_list_key : hash_murmur3_one_64(uint64_t(uintptr_t(p_render_data->render_buffers.ptr())), hash_murmur3_one_64(p_render_data->reflection_probe.get_id(), uint32_t(p_render_data->reflection_probe_pass)));
			RenderListSplitStats::FillChanges &changes = render_list_split_stats.fill_changes[shadow_pass ? 1 : 0];
			const uint32_t *previous = render_list_split_stats.fill_cameras.getptr(key);
			changes.fills++;
			changes.camera_still += (previous && *previous == camera) ? 1 : 0;
			render_list_split_stats.fill_cameras[key] = camera;
			const uint64_t frame = RSG::rasterizer->get_frame_number();
			for (uint32_t i = 0; i < instance_count; i++) {
				const GeometryInstanceForwardClustered *inst = static_cast<const GeometryInstanceForwardClustered *>((*p_render_data->instances)[i]);
				changes.moved += inst->prev_transform_change_frame == frame ? 1 : 0;
			}
			changes.instances += instance_count;
		}
	}

	if (p_render_list == RENDER_LIST_OPAQUE && lightmap_captures_used) {
		RD::get_singleton()->buffer_update(scene_state.lightmap_capture_buffer, 0, sizeof(LightmapCaptureData) * lightmap_captures_used, scene_state.lightmap_captures);
	}
}

void RenderForwardClustered::_fill_render_list_part(uint32_t p_part) {
	_fill_render_list_chunk(fill_render_list_chunks[p_part]);
}

bool RenderForwardClustered::_view_dithers_visibility_range_fades(const RenderDataRD *p_render_data) const {
	// Not a reflection probe's capture, which no temporal resolve averages; with "temporal", only where TAA or a temporal
	// upscaler resolves the view.
	if (visibility_range_dithered_fade == VISIBILITY_RANGE_DITHERED_FADE_DISABLED || p_render_data->reflection_probe.is_valid()) {
		return false;
	}
	if (visibility_range_dithered_fade == VISIBILITY_RANGE_DITHERED_FADE_ALWAYS) {
		return true;
	}
	return p_render_data->render_buffers.is_valid() && (p_render_data->render_buffers->get_use_taa() || _resolve_scale_3d_mode(p_render_data->render_buffers) != SCALE_3D_NONE);
}

float RenderForwardClustered::_instance_fade_alpha(const GeometryInstanceForwardClustered *p_instance, const Vector3 &p_camera_origin, bool p_dither_fades, bool &r_dither_fade) {
	float fade_alpha = 1.0;

	if (p_instance->fade_near || p_instance->fade_far) {
		float fade_dist = p_instance->transformed_aabb.get_center().distance_to(p_camera_origin);
		// Use `smoothstep()` to make opacity changes more gradual and less noticeable to the player.
		if (p_instance->fade_far && fade_dist > p_instance->fade_far_begin) {
			fade_alpha = Math::smoothstep(0.0f, 1.0f, 1.0f - (fade_dist - p_instance->fade_far_begin) / (p_instance->fade_far_end - p_instance->fade_far_begin));
		} else if (p_instance->fade_near && fade_dist < p_instance->fade_near_end) {
			fade_alpha = Math::smoothstep(0.0f, 1.0f, (fade_dist - p_instance->fade_near_begin) / (p_instance->fade_near_end - p_instance->fade_near_begin));
		}
	}

	// rendering/visibility_range/dithered_fade: a visibility range fade (Self: fade_alpha so far; Dependencies:
	// parent_fade_alpha) is dithered. GeometryInstance3D.transparency (force_alpha) is no such fade: an instance that
	// has one is blended by the transparent pass as before.
	r_dither_fade = p_dither_fades && p_instance->force_alpha >= FADE_ALPHA_PASS_THRESHOLD && fade_alpha * p_instance->parent_fade_alpha < FADE_ALPHA_PASS_THRESHOLD;

	return fade_alpha * (p_instance->force_alpha * p_instance->parent_fade_alpha);
}

// The scene culler has tested the whole instance. Only reject a surface when every block
// misses this pass's volume. Each block includes all three vertices of every triangle in it.
bool RenderForwardClustered::_cull_surface(GeometryInstanceSurfaceDataCache *p_surface, const FillRenderListParameters &p_params) {
	RendererRD::MeshStorage *mesh_storage = RendererRD::MeshStorage::get_singleton();
	const GeometryInstanceForwardClustered *inst = p_surface->owner;
	void *geometry = p_params.cascade ? p_surface->surface_shadow : p_surface->surface;
	if (inst->mesh_instance.is_valid() || mesh_storage->mesh_surface_get_rt_gpu_written(geometry)) {
		return false;
	}
	const auto intersects = [&](const AABB &p_bounds) {
		if (p_params.sdf_region) {
			return p_params.sdf_region->intersects_inclusive(p_bounds);
		}
		const Vector3 extent = p_bounds.size * 0.5f;
		const Vector3 center = p_bounds.position + extent;
		for (const Plane &plane : p_params.cascade->caster_planes) {
			if (plane.distance_to(center) > plane.normal.abs().dot(extent) + p_params.cascade->caster_margin) {
				return false;
			}
		}
		return true;
	};

	if (inst->data->base_type == RSE::INSTANCE_MESH) {
		const Span<AABB> bounds = mesh_storage->mesh_surface_get_shadow_bounds(geometry);
		for (const AABB &part : bounds) {
			if (intersects(inst->transform.xform(part))) {
				return false;
			}
		}
		return !bounds.is_empty();
	}

	// Only trim the ends. The remaining instances keep their order and share a single draw, with
	// the starting transform offset saved per draw (also when shadow lists are built in parallel).
	if (inst->instance_count <= 1 || inst->instance_count > RenderElementInfo::MAX_CULL_INSTANCES) {
		return false;
	}
	uint32_t stride;
	const float *transforms = mesh_storage->multimesh_get_shadow_transforms(inst->data->base, geometry, inst->instance_count, stride);
	if (!transforms) {
		return false;
	}
	const AABB bounds = mesh_storage->mesh_surface_get_aabb(geometry);
	const auto visible = [&](uint32_t p_index) {
		const float *m = transforms + p_index * stride;
		Transform3D t;
		t.basis.rows[0] = Vector3(m[0], m[1], m[2]);
		t.basis.rows[1] = Vector3(m[4], m[5], m[6]);
		t.basis.rows[2] = Vector3(m[8], m[9], m[10]);
		t.origin = Vector3(m[3], m[7], m[11]);
		return intersects((inst->transform * t).xform(bounds));
	};
	uint32_t first = 0;
	uint32_t end = inst->instance_count;
	while (first < end && !visible(first)) {
		first++;
	}
	if (first == end) {
		return true;
	}
	while (end > first + 1 && !visible(end - 1)) {
		end--;
	}
	p_surface->multimesh_range = { uint8_t(first), uint8_t(end - first) };
	return false;
}

void RenderForwardClustered::_fill_render_list_chunk(FillRenderListChunk &p_chunk) {
	RendererRD::MeshStorage *mesh_storage = RendererRD::MeshStorage::get_singleton();
	const FillRenderListParameters &params = fill_render_list_params;
	const RenderListType p_render_list = params.render_list;
	const RenderDataRD *p_render_data = params.render_data;
	const PassMode p_pass_mode = params.pass_mode;
	const bool p_using_sdfgi = params.using_sdfgi;
	const bool p_using_opaque_gi = params.using_opaque_gi;
	const bool p_using_motion_pass = params.using_motion_pass;
	const bool p_alpha_only = params.alpha_only;
	const Plane &near_plane = params.near_plane;
	const float z_max = params.z_max;

	for (uint32_t i = p_chunk.from_instance; i < p_chunk.to_instance; i++) {
		GeometryInstanceForwardClustered *inst = static_cast<GeometryInstanceForwardClustered *>((*p_render_data->instances)[i]);

		if ((inst->base_flags & INSTANCE_DATA_FLAG_MULTIMESH) && !(inst->base_flags & INSTANCE_DATA_FLAG_PARTICLES) && inst->multimesh_motion_frame != params.frame) {
			inst->multimesh_uses_motion = mesh_storage->_multimesh_get_motion_vectors_offsets(inst->data->base, inst->multimesh_motion_current_offset, inst->multimesh_motion_previous_offset);
			inst->multimesh_motion_frame = params.frame;
		}

		Vector3 center = inst->transform.origin;
		if (p_render_data->scene_data->cam_orthogonal) {
			if (inst->use_aabb_center) {
				center = inst->transformed_aabb.get_support(-near_plane.normal);
			}
			inst->depth = near_plane.distance_to(center) - inst->sorting_offset;
		} else {
			if (inst->use_aabb_center) {
				center = inst->transformed_aabb.position + (inst->transformed_aabb.size * 0.5);
			}
			inst->depth = p_render_data->scene_data->cam_transform.origin.distance_to(center) - inst->sorting_offset;
		}
		uint32_t depth_layer = CLAMP(int(inst->depth * 16 / z_max), 0, 15);

		uint32_t flags = inst->base_flags; //fill flags if appropriate

		if (inst->non_uniform_scale) {
			flags |= INSTANCE_DATA_FLAGS_NON_UNIFORM_SCALE;
		}
		bool uses_lightmap = false;
		bool uses_lightmap_specular = false;
		bool uses_gi = false;
		bool uses_motion = false;
		// rendering/visibility_range/dithered_fade: a visibility range fade keeps the instance's opaque surfaces in the
		// opaque passes, where the shader discards their pixels against a noise threshold.
		bool dither_fade = false;
		const float fade_alpha = _instance_fade_alpha(inst, p_render_data->scene_data->cam_transform.origin, params.dither_fades, dither_fade);
		if (p_alpha_only && dither_fade && inst->parent_fade_alpha < FADE_ALPHA_PASS_THRESHOLD) {
			// The path tracer's raster overlay, and an instance fading in with its parent (fade mode Dependencies): it is
			// not in the TLAS while the parent fades (RendererSceneCull traces one LOD at a time), so no camera ray can
			// dither it. The overlay blends it over the traced parent, as it does with the setting off; skipped as a
			// dithered instance, it appeared at once when the parent was gone.
			dither_fade = false;
		}

		flags = (flags & ~INSTANCE_DATA_FLAGS_FADE_MASK) | (uint32_t(fade_alpha * 255.0) << INSTANCE_DATA_FLAGS_FADE_SHIFT);
		if (dither_fade) {
			flags |= INSTANCE_DATA_FLAG_FADE_DITHER;
		}

		if (p_render_list == RENDER_LIST_OPAQUE) {
			// Detect if object moved since last frame.
			if (p_pass_mode == PASS_MODE_DEPTH_NORMAL_ROUGHNESS || p_pass_mode == PASS_MODE_DEPTH_NORMAL_ROUGHNESS_VOXEL_GI || p_pass_mode == PASS_MODE_COLOR) {
				bool transform_changed = inst->transform_status == GeometryInstanceForwardClustered::TransformStatus::MOVED;
				bool has_mesh_instance = inst->mesh_instance.is_valid();
				bool uses_particles = inst->base_flags & INSTANCE_DATA_FLAG_PARTICLES;
				bool is_multimesh_with_motion = !uses_particles && (inst->base_flags & INSTANCE_DATA_FLAG_MULTIMESH) && inst->multimesh_uses_motion;
				bool is_dynamic = transform_changed || has_mesh_instance || uses_particles || is_multimesh_with_motion;
				if (p_pass_mode == PASS_MODE_COLOR && p_using_motion_pass) {
					uses_motion = is_dynamic;
				} else if (is_dynamic) {
					flags |= INSTANCE_DATA_FLAGS_DYNAMIC;
				}
			}

			// Age-out is handled in the pre-pass (_age_out_motion_vectors) which
			// covers both raster-only and RT-only instances before this loop runs.

			// Alpha-only (RT path): skip instances with no transparent/fading
			// surfaces; opaque geometry is in the TLAS. Uses rt_pass_flags so
			// `#if defined(RT)` overrides are honored.
			// A dithered fade does not send the instance's opaque surfaces to this pass either: they stay traced.
			if (p_alpha_only && (fade_alpha >= FADE_ALPHA_PASS_THRESHOLD || dither_fade)) {
				bool has_alpha_surface = false;
				const GeometryInstanceSurfaceDataCache *s = inst->surface_caches;
				while (s) {
					if ((s->rt_pass_flags & GeometryInstanceSurfaceDataCache::FLAG_PASS_ALPHA) && !pt_traces_particles_surface(s)) {
						has_alpha_surface = true;
						break;
					}
					s = s->next;
				}
				if (!has_alpha_surface) {
					continue;
				}
			}

			// Setup GI.
			// The path tracer's raster pass lights its rasterized instances by their traced probe (PTProbes), as a capture.
			if (pt_probes_fill && pt_probes->has_sh(inst->pt_probe_slot, inst)) {
				if (p_chunk.lightmap_captures.size() < params.max_lightmap_captures) {
					flags |= INSTANCE_DATA_FLAG_USE_LIGHTMAP_CAPTURE;
					p_chunk.lightmap_captures.push_back(inst);
					uses_lightmap = true;
				}

			} else if (inst->lightmap_instance.is_valid()) {
				// find index of the lightmap_instance of the instance being rendered
				int32_t lightmap_cull_index = -1;
				for (uint32_t j = 0; j < scene_state.lightmaps_used; j++) {
					if (scene_state.lightmap_ids[j] == inst->lightmap_instance) {
						lightmap_cull_index = j;
						break;
					}
				}
				if (lightmap_cull_index >= 0) {
					inst->gi_offset_cache = inst->lightmap_slice_index << 16;
					inst->gi_offset_cache |= lightmap_cull_index;
					flags |= INSTANCE_DATA_FLAG_USE_LIGHTMAP;
					if (scene_state.lightmap_has_sh[lightmap_cull_index]) {
						flags |= INSTANCE_DATA_FLAG_USE_SH_LIGHTMAP;
						uses_lightmap_specular = scene_state.lightmap_has_specular[lightmap_cull_index];
					}
					uses_lightmap = true;
				} else {
					inst->gi_offset_cache = 0xFFFFFFFF;
				}

			} else if (inst->lightmap_sh) {
				if (p_chunk.lightmap_captures.size() < params.max_lightmap_captures) {
					flags |= INSTANCE_DATA_FLAG_USE_LIGHTMAP_CAPTURE;
					p_chunk.lightmap_captures.push_back(inst);
					uses_lightmap = true;
				}

			} else {
				if (p_using_opaque_gi) {
					flags |= INSTANCE_DATA_FLAG_USE_GI_BUFFERS;
				}

				if (inst->voxel_gi_instances[0].is_valid()) {
					uint32_t probe0_index = 0xFFFF;
					uint32_t probe1_index = 0xFFFF;

					for (uint32_t j = 0; j < scene_state.voxelgis_used; j++) {
						if (scene_state.voxelgi_ids[j] == inst->voxel_gi_instances[0]) {
							probe0_index = j;
						} else if (scene_state.voxelgi_ids[j] == inst->voxel_gi_instances[1]) {
							probe1_index = j;
						}
					}

					if (probe0_index == 0xFFFF && probe1_index != 0xFFFF) {
						//0 must always exist if a probe exists
						SWAP(probe0_index, probe1_index);
					}

					inst->gi_offset_cache = probe0_index | (probe1_index << 16);
					flags |= INSTANCE_DATA_FLAG_USE_VOXEL_GI;
					uses_gi = true;
				} else {
					if (p_using_sdfgi && inst->can_sdfgi) {
						flags |= INSTANCE_DATA_FLAG_USE_SDFGI;
						uses_gi = true;
					}
					inst->gi_offset_cache = 0xFFFFFFFF;
				}
			}
		}
		if (inst->picture_changed_frame > params.picture_changed_since) {
			flags |= INSTANCE_DATA_FLAG_PICTURE_CHANGED;
			p_chunk.used |= FillRenderListChunk::USED_PICTURE_CHANGED;
		}
		inst->flags_cache = flags;

		GeometryInstanceSurfaceDataCache *surf = inst->surface_caches;

		float lod_distance = 0.0;

		if (p_render_data->scene_data->cam_orthogonal) {
			lod_distance = 1.0;
		} else {
			Vector3 aabb_min = inst->transformed_aabb.position;
			Vector3 aabb_max = inst->transformed_aabb.position + inst->transformed_aabb.size;
			Vector3 camera_position = p_render_data->scene_data->main_cam_transform.origin;
			Vector3 surface_distance = Vector3(0.0, 0.0, 0.0).max(aabb_min - camera_position).max(camera_position - aabb_max);

			lod_distance = surface_distance.length();
		}

		// Motion-vector age-out is handled in the pre-pass (_age_out_motion_vectors),
		// which covers both raster-only and RT-only instances before this loop runs.

		while (surf) {
			if (p_alpha_only && pt_traces_particles_surface(surf)) {
				// A traced GPUParticles3D's card (rendering/pathtracing/trace_gpu_particles): the camera rays see it.
				surf = surf->next;
				continue;
			}
			surf->sort.uses_forward_gi = 0;
			surf->sort.uses_lightmap = 0;
			surf->uses_lightmap_specular = false;
			surf->multimesh_range = {};
			if ((surf->flags & params.cull_flag) && _cull_surface(surf, params)) {
				surf = surf->next;
				continue;
			}

			// LOD. An indirect MultiMesh stays at LOD 0: its command buffer holds LOD 0's index count, which the game may
			// write too (RenderingServer.multimesh_get_command_buffer_rd_rid), and a LOD's smaller index buffer would be
			// read past its end.
			uint32_t indices = 0;
			if (p_render_data->scene_data->screen_mesh_lod_threshold > 0.0 && mesh_storage->mesh_surface_has_lod(surf->surface) && !(inst->base_flags & INSTANCE_DATA_FLAG_MULTIMESH_INDIRECT)) {
				surf->sort.lod_index = mesh_storage->mesh_surface_get_lod(surf->surface, inst->lod_model_scale * inst->lod_bias, lod_distance * p_render_data->scene_data->lod_distance_multiplier, p_render_data->scene_data->screen_mesh_lod_threshold, indices);
			} else {
				surf->sort.lod_index = 0;
			}

			if (p_render_data->render_info && !p_alpha_only) {
				const bool shadow_pass = p_pass_mode == PASS_MODE_SHADOW || p_pass_mode == PASS_MODE_SHADOW_DP || p_pass_mode == PASS_MODE_SHADOW_CUBE;
				if (p_render_list == RENDER_LIST_OPAQUE || (shadow_pass && (surf->flags & GeometryInstanceSurfaceDataCache::FLAG_PASS_SHADOW))) {
					if (surf->sort.lod_index == 0) {
						indices = mesh_storage->mesh_surface_get_vertices_drawn_count(shadow_pass ? surf->surface_shadow : surf->surface);
					}
					// GPU-written indirect commands can only be estimated from the CPU instance count.
					uint32_t instances = surf->multimesh_range.count ? surf->multimesh_range.count : inst->instance_count;
					if (surf->flags & GeometryInstanceSurfaceDataCache::FLAG_USES_PARTICLE_TRAILS) {
						instances /= inst->trail_steps;
					}
					if (p_pass_mode == PASS_MODE_SHADOW_CUBE) {
						// A layered draw submits each instance once per visible cube face.
						uint32_t face_count = 0;
						for (uint32_t faces = inst->cube_face_mask; faces; faces &= faces - 1) {
							face_count++;
						}
						instances *= face_count;
					}
					const uint32_t primitives = _indices_to_primitives(surf->primitive, indices) * instances;
					if (shadow_pass) {
						p_chunk.shadow_primitives += primitives;
					} else {
						p_chunk.visible_primitives += primitives;
					}
				}
			}

			// ADD Element
			if (p_pass_mode == PASS_MODE_COLOR) {
#ifdef DEBUG_ENABLED
				bool force_alpha = unlikely(get_debug_draw_mode() == RSE::VIEWPORT_DEBUG_DRAW_OVERDRAW);
#else
				bool force_alpha = false;
#endif

				if (fade_alpha < FADE_ALPHA_PASS_THRESHOLD && !dither_fade) {
					force_alpha = true;
				}

				// Alpha-only (RT) routes via rt_pass_flags so RT-overridden
				// surfaces stay out of the raster overlay; raster path uses flags.
				uint32_t pass_flags = p_alpha_only ? surf->rt_pass_flags : surf->flags;

				// An alpha scissor / alpha hash material that only its alpha antialiasing sends to the transparent pass,
				// in a view where that antialiasing is not applied: an opaque surface, as the same material without it.
				// The passes drawn from this fill read the decision back from the surface (disable_alpha_antialiasing).
				const bool opaque_alpha_antialiasing = params.opaque_alpha_antialiasing && !force_alpha && (surf->flags & GeometryInstanceSurfaceDataCache::FLAG_ALPHA_ANTIALIASING_ONLY);
				if (opaque_alpha_antialiasing) {
					pass_flags = (pass_flags & ~uint32_t(GeometryInstanceSurfaceDataCache::FLAG_PASS_ALPHA)) | GeometryInstanceSurfaceDataCache::FLAG_PASS_OPAQUE;
				}
				surf->alpha_antialiasing_disabled = opaque_alpha_antialiasing;

				if (!p_alpha_only && !force_alpha && (pass_flags & (GeometryInstanceSurfaceDataCache::FLAG_PASS_DEPTH | GeometryInstanceSurfaceDataCache::FLAG_PASS_OPAQUE))) {
					p_chunk.elements.push_back(surf);
				}

				if (force_alpha || (pass_flags & GeometryInstanceSurfaceDataCache::FLAG_PASS_ALPHA)) {
					if (!force_alpha && !p_alpha_only && scene_state.oit_pass_available && (surf->flags & GeometryInstanceSurfaceDataCache::FLAG_USES_OIT)) {
						// Weighted-blended OIT: unsorted MRT sub-pass instead of the sorted alpha pass.
						surf->color_pass_inclusion_mask = COLOR_PASS_FLAG_OIT;
						p_chunk.oit_elements.push_back(surf);
					} else {
						surf->color_pass_inclusion_mask = COLOR_PASS_FLAG_TRANSPARENT;
						p_chunk.alpha_elements.push_back(surf);
					}
					// The ambient and reflection buffers hold the GI of the opaque pass, per pixel: what a surface of
					// the transparent pass would read there is the light of the opaque surface behind it. Such a
					// surface gets its GI in its own shader (uses_gi) or none, never from those buffers.
					if (uses_gi || p_using_opaque_gi) {
						surf->sort.uses_forward_gi = 1;
					}
				} else if (p_using_motion_pass && (uses_motion || (surf->flags & GeometryInstanceSurfaceDataCache::FLAG_USES_MOTION_VECTOR))) {
					surf->color_pass_inclusion_mask = COLOR_PASS_FLAG_MOTION_VECTORS;
					p_chunk.motion_elements.push_back(surf);
				} else {
					surf->color_pass_inclusion_mask = 0;
				}

				if (uses_lightmap) {
					surf->sort.uses_lightmap = 1;
					surf->uses_lightmap_specular = uses_lightmap_specular;
					p_chunk.used |= FillRenderListChunk::USED_LIGHTMAP;
				}

				if (surf->flags & GeometryInstanceSurfaceDataCache::FLAG_USES_SUBSURFACE_SCATTERING) {
					p_chunk.used |= FillRenderListChunk::USED_SSS;
				}
				if (surf->flags & GeometryInstanceSurfaceDataCache::FLAG_USES_SCREEN_TEXTURE) {
					p_chunk.used |= FillRenderListChunk::USED_SCREEN_TEXTURE;
				}
				if (surf->flags & GeometryInstanceSurfaceDataCache::FLAG_USES_NORMAL_TEXTURE) {
					p_chunk.used |= FillRenderListChunk::USED_NORMAL_TEXTURE;
				}
				if (surf->flags & GeometryInstanceSurfaceDataCache::FLAG_USES_DEPTH_TEXTURE) {
					p_chunk.used |= FillRenderListChunk::USED_DEPTH_TEXTURE;
				}
				if ((surf->flags & GeometryInstanceSurfaceDataCache::FLAG_USES_STENCIL) && !force_alpha && (surf->flags & (GeometryInstanceSurfaceDataCache::FLAG_PASS_DEPTH | GeometryInstanceSurfaceDataCache::FLAG_PASS_OPAQUE))) {
					p_chunk.used |= FillRenderListChunk::USED_OPAQUE_STENCIL;
				}
				if ((surf->flags & GeometryInstanceSurfaceDataCache::FLAG_TRACES_OPAQUE_SHADOWS) && !force_alpha && (pass_flags & GeometryInstanceSurfaceDataCache::FLAG_PASS_OPAQUE)) {
					p_chunk.used |= FillRenderListChunk::USED_OPAQUE_SHADOW_TRACERS;
				}
			} else if (p_pass_mode == PASS_MODE_SHADOW || p_pass_mode == PASS_MODE_SHADOW_DP || p_pass_mode == PASS_MODE_SHADOW_CUBE) {
				if (surf->flags & GeometryInstanceSurfaceDataCache::FLAG_PASS_SHADOW) {
					p_chunk.elements.push_back(surf);
				}
			} else if (p_pass_mode == PASS_MODE_DEPTH_MATERIAL) {
				if (surf->flags & (GeometryInstanceSurfaceDataCache::FLAG_PASS_DEPTH | GeometryInstanceSurfaceDataCache::FLAG_PASS_OPAQUE | GeometryInstanceSurfaceDataCache::FLAG_PASS_ALPHA)) {
					p_chunk.elements.push_back(surf);
				}
			} else {
				if (surf->flags & (GeometryInstanceSurfaceDataCache::FLAG_PASS_DEPTH | GeometryInstanceSurfaceDataCache::FLAG_PASS_OPAQUE)) {
					p_chunk.elements.push_back(surf);
				}
			}

			surf->sort.depth_layer = depth_layer;

			surf = surf->next;
		}
	}
}

void RenderForwardClustered::_setup_voxelgis(const PagedArray<RID> &p_voxelgis) {
	scene_state.voxelgis_used = MIN(p_voxelgis.size(), uint32_t(MAX_VOXEL_GI_INSTANCESS));
	for (uint32_t i = 0; i < scene_state.voxelgis_used; i++) {
		scene_state.voxelgi_ids[i] = p_voxelgis[i];
	}
}

void RenderForwardClustered::_setup_lightmaps(const RenderDataRD *p_render_data, const PagedArray<RID> &p_lightmaps, const Transform3D &p_cam_transform) {
	RendererRD::LightStorage *light_storage = RendererRD::LightStorage::get_singleton();

	scene_state.lightmaps_used = 0;
	for (int i = 0; i < (int)p_lightmaps.size(); i++) {
		if (i >= (int)scene_state.max_lightmaps) {
			break;
		}

		RID lightmap = light_storage->lightmap_instance_get_lightmap(p_lightmaps[i]);

		// Transform (for directional lightmaps).
		Basis to_lm = light_storage->lightmap_instance_get_transform(p_lightmaps[i]).basis.inverse() * p_cam_transform.basis;
		to_lm = to_lm.inverse().transposed(); //will transform normals
		RendererRD::MaterialStorage::store_transform_3x3(to_lm, scene_state.lightmaps[i].normal_xform_and_specular_intensity);

		// Light texture size.
		Vector2i lightmap_size = light_storage->lightmap_get_light_texture_size(lightmap);
		scene_state.lightmaps[i].texture_size[0] = lightmap_size[0];
		scene_state.lightmaps[i].texture_size[1] = lightmap_size[1];

		// Exposure.
		scene_state.lightmaps[i].exposure_normalization = 1.0;
		scene_state.lightmaps[i].flags = light_storage->lightmap_get_shadowmask_mode(lightmap);
		if (p_render_data->camera_attributes.is_valid()) {
			float baked_exposure = light_storage->lightmap_get_baked_exposure_normalization(lightmap);
			float enf = RSG::camera_attributes->camera_attributes_get_exposure_normalization_factor(p_render_data->camera_attributes);
			scene_state.lightmaps[i].exposure_normalization = enf / baked_exposure;
		}

		scene_state.lightmap_ids[i] = p_lightmaps[i];
		scene_state.lightmap_has_sh[i] = light_storage->lightmap_uses_spherical_harmonics(lightmap);

		float &specular_intensity = scene_state.lightmaps[i].normal_xform_and_specular_intensity[3];
		specular_intensity = light_storage->lightmap_get_specular_intensity(lightmap);
		scene_state.lightmap_has_specular[i] = scene_state.lightmap_has_sh[i] && (specular_intensity > 0.0f);

		scene_state.lightmaps_used++;
	}
	if (scene_state.lightmaps_used > 0) {
		RD::get_singleton()->buffer_update(scene_state.lightmap_buffer, 0, sizeof(LightmapData) * scene_state.lightmaps_used, scene_state.lightmaps);
	}
}

/* SDFGI */

void RenderForwardClustered::_update_sdfgi(RenderDataRD *p_render_data) {
	if (p_render_data->sdfgi_update_data == nullptr) {
		return;
	}

	Ref<RenderSceneBuffersRD> rb;
	if (p_render_data && p_render_data->render_buffers.is_valid()) {
		rb = p_render_data->render_buffers;
	}

	if (rb.is_valid() && rb->has_custom_data(RB_SCOPE_SDFGI)) {
		RENDER_TIMESTAMP("Render SDFGI");
		Ref<RendererRD::GI::SDFGI> sdfgi = rb->get_custom_data(RB_SCOPE_SDFGI);
		float exposure_normalization = 1.0;

		if (p_render_data->camera_attributes.is_valid()) {
			exposure_normalization = RSG::camera_attributes->camera_attributes_get_exposure_normalization_factor(p_render_data->camera_attributes);
		}
		for (int i = 0; i < p_render_data->render_sdfgi_region_count; i++) {
			sdfgi->render_region(rb, p_render_data->render_sdfgi_regions[i].region, p_render_data->render_sdfgi_regions[i].instances, exposure_normalization);
		}
		if (p_render_data->sdfgi_update_data->update_static) {
			sdfgi->render_static_lights(p_render_data, rb, p_render_data->sdfgi_update_data->static_cascade_count, p_render_data->sdfgi_update_data->static_cascade_indices, p_render_data->sdfgi_update_data->static_positional_lights);
		}
	}
}

/* Debug */

void RenderForwardClustered::_debug_draw_cluster(Ref<RenderSceneBuffersRD> p_render_buffers) {
	if (p_render_buffers.is_valid() && current_cluster_builder != nullptr) {
		RSE::ViewportDebugDraw dd = get_debug_draw_mode();

		if (dd == RSE::VIEWPORT_DEBUG_DRAW_CLUSTER_OMNI_LIGHTS || dd == RSE::VIEWPORT_DEBUG_DRAW_CLUSTER_SPOT_LIGHTS || dd == RSE::VIEWPORT_DEBUG_DRAW_CLUSTER_AREA_LIGHTS || dd == RSE::VIEWPORT_DEBUG_DRAW_CLUSTER_DECALS || dd == RSE::VIEWPORT_DEBUG_DRAW_CLUSTER_REFLECTION_PROBES) {
			ClusterBuilderRD::ElementType elem_type = ClusterBuilderRD::ELEMENT_TYPE_MAX;
			switch (dd) {
				case RSE::VIEWPORT_DEBUG_DRAW_CLUSTER_OMNI_LIGHTS:
					elem_type = ClusterBuilderRD::ELEMENT_TYPE_OMNI_LIGHT;
					break;
				case RSE::VIEWPORT_DEBUG_DRAW_CLUSTER_SPOT_LIGHTS:
					elem_type = ClusterBuilderRD::ELEMENT_TYPE_SPOT_LIGHT;
					break;
				case RSE::VIEWPORT_DEBUG_DRAW_CLUSTER_AREA_LIGHTS:
					elem_type = ClusterBuilderRD::ELEMENT_TYPE_AREA_LIGHT;
					break;
				case RSE::VIEWPORT_DEBUG_DRAW_CLUSTER_DECALS:
					elem_type = ClusterBuilderRD::ELEMENT_TYPE_DECAL;
					break;
				case RSE::VIEWPORT_DEBUG_DRAW_CLUSTER_REFLECTION_PROBES:
					elem_type = ClusterBuilderRD::ELEMENT_TYPE_REFLECTION_PROBE;
					break;
				default: {
				}
			}
			current_cluster_builder->debug(elem_type);
		}
	}
}

////////////////////////////////////////////////////////////////////////////////
// FOG SHADER

void RenderForwardClustered::_update_volumetric_fog(Ref<RenderSceneBuffersRD> p_render_buffers, RID p_environment, const Projection &p_cam_projection, const Transform3D &p_cam_transform, const Transform3D &p_prev_cam_inv_transform, RID p_shadow_atlas, int p_directional_light_count, bool p_use_directional_shadows, int p_positional_light_count, int p_voxel_gi_count, const PagedArray<RID> &p_fog_volumes, const RendererRD::Fog::VolumetricFogRayQueryShadows *p_ray_query_shadows) {
	ERR_FAIL_COND(p_render_buffers.is_null());

	Ref<RenderBufferDataForwardClustered> rb_data = p_render_buffers->get_custom_data(RB_SCOPE_FORWARD_CLUSTERED);
	ERR_FAIL_COND(rb_data.is_null());

	ERR_FAIL_COND(!p_render_buffers->has_custom_data(RB_SCOPE_GI));
	Ref<RendererRD::GI::RenderBuffersGI> rbgi = p_render_buffers->get_custom_data(RB_SCOPE_GI);

	Ref<RendererRD::GI::SDFGI> sdfgi;
	if (p_render_buffers->has_custom_data(RB_SCOPE_SDFGI)) {
		sdfgi = p_render_buffers->get_custom_data(RB_SCOPE_SDFGI);
	}

	Size2i size = p_render_buffers->get_internal_size();
	float ratio = float(size.x) / float((size.x + size.y) / 2);
	uint32_t target_width = uint32_t(float(get_volumetric_fog_size()) * ratio);
	uint32_t target_height = uint32_t(float(get_volumetric_fog_size()) / ratio);

	if (p_render_buffers->has_custom_data(RB_SCOPE_FOG)) {
		Ref<RendererRD::Fog::VolumetricFog> fog = p_render_buffers->get_custom_data(RB_SCOPE_FOG);
		//validate
		if (p_environment.is_null() || !environment_get_volumetric_fog_enabled(p_environment) || fog->width != target_width || fog->height != target_height || fog->depth != get_volumetric_fog_depth()) {
			p_render_buffers->set_custom_data(RB_SCOPE_FOG, Ref<RenderBufferCustomDataRD>());
		}
	}

	if (p_environment.is_null() || !environment_get_volumetric_fog_enabled(p_environment)) {
		//no reason to enable or update, bye
		return;
	}

	if (p_environment.is_valid() && environment_get_volumetric_fog_enabled(p_environment) && !p_render_buffers->has_custom_data(RB_SCOPE_FOG)) {
		//required volumetric fog but not existing, create
		Ref<RendererRD::Fog::VolumetricFog> fog;

		fog.instantiate();
		fog->init(Vector3i(target_width, target_height, get_volumetric_fog_depth()), sky.sky_shader.default_shader_rd);

		p_render_buffers->set_custom_data(RB_SCOPE_FOG, fog);
	}

	if (p_render_buffers->has_custom_data(RB_SCOPE_FOG)) {
		Ref<RendererRD::Fog::VolumetricFog> fog = p_render_buffers->get_custom_data(RB_SCOPE_FOG);

		RendererRD::Fog::VolumetricFogSettings settings;
		settings.rb_size = size;
		settings.time = time;
		settings.is_using_radiance_octmap_array = is_using_radiance_octmap_array();
		settings.max_cluster_elements = RendererRD::LightStorage::get_singleton()->get_max_cluster_elements();
		settings.volumetric_fog_filter_active = get_volumetric_fog_filter_active();

		settings.shadow_sampler = shadow_sampler;
		settings.shadow_atlas_depth = RendererRD::LightStorage::get_singleton()->owns_shadow_atlas(p_shadow_atlas) ? RendererRD::LightStorage::get_singleton()->shadow_atlas_get_texture(p_shadow_atlas) : RID();
		settings.voxel_gi_buffer = rbgi->get_voxel_gi_buffer();
		settings.omni_light_buffer = RendererRD::LightStorage::get_singleton()->get_omni_light_buffer();
		settings.spot_light_buffer = RendererRD::LightStorage::get_singleton()->get_spot_light_buffer();
		settings.area_light_buffer = RendererRD::LightStorage::get_singleton()->get_area_light_buffer();
		settings.area_light_atlas = RendererRD::TextureStorage::get_singleton()->area_light_atlas_get_texture();
		settings.directional_shadow_depth = RendererRD::LightStorage::get_singleton()->directional_shadow_get_texture();
		settings.directional_light_buffer = RendererRD::LightStorage::get_singleton()->get_directional_light_buffer();
		settings.directional_light_projector = RendererRD::LightStorage::get_singleton()->get_directional_projector_texture();

		settings.vfog = fog;
		settings.cluster_builder = rb_data->cluster_builder;
		settings.rbgi = rbgi;
		settings.sdfgi = sdfgi;
		settings.env = p_environment;
		settings.sky = &sky;
		settings.gi = &gi;
		settings.ray_query_shadows = p_ray_query_shadows;
		settings.reset_history = p_render_buffers->get_temporal_history_reset();

		RendererRD::Fog::get_singleton()->volumetric_fog_update(settings, p_cam_projection, p_cam_transform, p_prev_cam_inv_transform, p_shadow_atlas, p_directional_light_count, p_use_directional_shadows, p_positional_light_count, p_voxel_gi_count, p_fog_volumes);
	}
}

/* Lighting */

void RenderForwardClustered::setup_added_reflection_probe(const Transform3D &p_transform, const Vector3 &p_half_size) {
	if (current_cluster_builder != nullptr) {
		current_cluster_builder->add_box(ClusterBuilderRD::BOX_TYPE_REFLECTION_PROBE, p_transform, p_half_size);
	}
}

void RenderForwardClustered::setup_added_light(const RSE::LightType p_type, const Transform3D &p_transform, float p_radius, float p_spot_aperture, const Vector2 &p_area_size) {
	if (current_cluster_builder != nullptr) {
		ClusterBuilderRD::LightType type;
		if (p_type == RSE::LIGHT_SPOT) {
			type = ClusterBuilderRD::LIGHT_TYPE_SPOT;
		} else if (p_type == RSE::LIGHT_OMNI) {
			type = ClusterBuilderRD::LIGHT_TYPE_OMNI;
		} else {
			type = ClusterBuilderRD::LIGHT_TYPE_AREA;
		}

		current_cluster_builder->add_light(type, p_transform, p_radius, p_spot_aperture, p_area_size);
	}
}

void RenderForwardClustered::setup_added_decal(const Transform3D &p_transform, const Vector3 &p_half_size) {
	if (current_cluster_builder != nullptr) {
		current_cluster_builder->add_box(ClusterBuilderRD::BOX_TYPE_DECAL, p_transform, p_half_size);
	}
}

/* Render scene */

void RenderForwardClustered::_process_ssao(Ref<RenderSceneBuffersRD> p_render_buffers, RID p_environment, const RID *p_normal_buffers, const Projection *p_projections) {
	ERR_FAIL_NULL(ss_effects);
	ERR_FAIL_COND(p_render_buffers.is_null());
	ERR_FAIL_COND(p_environment.is_null());

	Ref<RenderBufferDataForwardClustered> rb_data = p_render_buffers->get_custom_data(RB_SCOPE_FORWARD_CLUSTERED);
	ERR_FAIL_COND(rb_data.is_null());

	RENDER_TIMESTAMP("Process SSAO");

	RendererRD::SSEffects::SSAOSettings settings;
	settings.radius = environment_get_ssao_radius(p_environment);
	settings.intensity = environment_get_ssao_intensity(p_environment);
	settings.power = environment_get_ssao_power(p_environment);
	settings.detail = environment_get_ssao_detail(p_environment);
	settings.horizon = environment_get_ssao_horizon(p_environment);
	settings.sharpness = environment_get_ssao_sharpness(p_environment);
	settings.full_screen_size = p_render_buffers->get_internal_size();

	ss_effects->ssao_allocate_buffers(p_render_buffers, rb_data->ss_effects_data.ssao, settings);

	for (uint32_t v = 0; v < p_render_buffers->get_view_count(); v++) {
		ss_effects->generate_ssao(p_render_buffers, rb_data->ss_effects_data.ssao, v, p_normal_buffers[v], p_projections[v], settings);
	}
}

void RenderForwardClustered::_process_ssil(Ref<RenderSceneBuffersRD> p_render_buffers, RID p_environment, const RID *p_normal_buffers, const Projection *p_projections, const Transform3D &p_transform) {
	ERR_FAIL_NULL(ss_effects);
	ERR_FAIL_COND(p_render_buffers.is_null());
	ERR_FAIL_COND(p_environment.is_null());

	Ref<RenderBufferDataForwardClustered> rb_data = p_render_buffers->get_custom_data(RB_SCOPE_FORWARD_CLUSTERED);
	ERR_FAIL_COND(rb_data.is_null());

	RENDER_TIMESTAMP("Process SSIL");

	RendererRD::SSEffects::SSILSettings settings;
	settings.radius = environment_get_ssil_radius(p_environment);
	settings.intensity = environment_get_ssil_intensity(p_environment);
	settings.sharpness = environment_get_ssil_sharpness(p_environment);
	settings.normal_rejection = environment_get_ssil_normal_rejection(p_environment);
	settings.full_screen_size = p_render_buffers->get_internal_size();

	ss_effects->ssil_allocate_buffers(p_render_buffers, rb_data->ss_effects_data.ssil, settings);

	Transform3D transform = p_transform;
	transform.set_origin(Vector3(0.0, 0.0, 0.0));

	for (uint32_t v = 0; v < p_render_buffers->get_view_count(); v++) {
		Projection correction;
		correction.set_depth_correction(true);
		Projection projection = correction * p_projections[v];
		Projection last_frame_projection = rb_data->ss_effects_data.ssil_last_frame_projections[v] * Projection(rb_data->ss_effects_data.ssil_last_frame_transform.affine_inverse()) * Projection(transform) * projection.inverse();

		ss_effects->screen_space_indirect_lighting(p_render_buffers, rb_data->ss_effects_data.ssil, v, p_normal_buffers[v], p_projections[v], last_frame_projection, settings);

		rb_data->ss_effects_data.ssil_last_frame_projections[v] = projection;
	}
	rb_data->ss_effects_data.ssil_last_frame_transform = transform;
}

void RenderForwardClustered::_process_ssr(Ref<RenderSceneBuffersRD> p_render_buffers, RID p_environment, const RID *p_normal_slices, const Projection *p_projections, const Vector3 *p_eye_offsets, const Transform3D &p_transform) {
	ERR_FAIL_NULL(ss_effects);
	ERR_FAIL_COND(p_render_buffers.is_null());

	Ref<RenderBufferDataForwardClustered> rb_data = p_render_buffers->get_custom_data(RB_SCOPE_FORWARD_CLUSTERED);
	ERR_FAIL_COND(rb_data.is_null());

	RENDER_TIMESTAMP("Process SSR");

	ss_effects->ssr_allocate_buffers(p_render_buffers, rb_data->ss_effects_data.ssr, p_render_buffers->get_base_data_format());

	Projection reprojections[RendererSceneRender::MAX_RENDER_VIEWS];

	for (uint32_t v = 0; v < p_render_buffers->get_view_count(); v++) {
		Projection correction;
		correction.set_depth_correction(true);

		Projection projection = correction * p_projections[v];
		// Relative camera motion first, see camera_reprojection.h.
		reprojections[v] = rb_data->ss_effects_data.ssr_last_frame_projections[v] * Projection(RendererRD::camera_view_delta(rb_data->ss_effects_data.ssr_last_frame_transform, p_transform)) * projection.inverse();

		rb_data->ss_effects_data.ssr_last_frame_projections[v] = projection;
	}
	rb_data->ss_effects_data.ssr_last_frame_transform = p_transform;

	ss_effects->screen_space_reflection(p_render_buffers, rb_data->ss_effects_data.ssr, p_normal_slices, environment_get_ssr_max_steps(p_environment), environment_get_ssr_fade_in(p_environment), environment_get_ssr_fade_out(p_environment), environment_get_ssr_depth_tolerance(p_environment), p_projections, reprojections, p_eye_offsets, *copy_effects);
}

void RenderForwardClustered::_process_sscs(Ref<RenderSceneBuffersRD> p_render_buffers, const Projection *p_projections, const Transform3D &p_transform, const LocalVector<RID> &p_contact_shadow_lights, const float p_taa_frame_count) {
	ERR_FAIL_NULL(ss_effects);
	ERR_FAIL_COND(p_render_buffers.is_null());

	Ref<RenderBufferDataForwardClustered> rb_data = p_render_buffers->get_custom_data(RB_SCOPE_FORWARD_CLUSTERED);
	ERR_FAIL_COND(rb_data.is_null());

	RENDER_TIMESTAMP("Process SSCS");

	RendererRD::LightStorage *light_storage = RendererRD::LightStorage::get_singleton();

	RendererRD::SSEffects::SSCSSettings settings;
	settings.quality = RSE::ScreenSpaceContactShadowsLength(GLOBAL_GET_CACHED(int, "rendering/lights_and_shadows/contact_shadow/shadow_length"));
	settings.surface_thickness = GLOBAL_GET_CACHED(float, "rendering/lights_and_shadows/contact_shadow/surface_thickness");

	Transform3D inverse_transform = p_transform.affine_inverse();

	ss_effects->sscs_allocate_buffers(p_render_buffers, rb_data->ss_effects_data.sscs, p_contact_shadow_lights.size());

	// Layer i is the light whose DirectionalLightData::sscs_index is i.
	for (uint32_t i = 0; i < p_contact_shadow_lights.size(); i++) {
		RID light_instance = p_contact_shadow_lights[i];
		RID base = light_storage->light_instance_get_base_light(light_instance);
		if (!light_storage->light_get_allow_contact_shadows(base)) {
			continue;
		}

		Transform3D light_transform = light_storage->light_instance_get_base_transform(light_instance);
		Vector3 light_direction = inverse_transform.basis.xform(light_transform.basis.xform(Vector3(0, 0, 1))).normalized();

		float blur = light_storage->light_get_param(base, RSE::LIGHT_PARAM_CONTACT_SHADOW_BLUR);

		ss_effects->screen_space_contact_shadows(p_render_buffers, rb_data->ss_effects_data.sscs, settings, p_projections, light_direction, i, blur, p_taa_frame_count);
	}
}

void RenderForwardClustered::_copy_framebuffer_to_ss_effects(Ref<RenderSceneBuffersRD> p_render_buffers, bool p_use_ssil, bool p_use_ssr) {
	ERR_FAIL_NULL(ss_effects);
	ERR_FAIL_COND(p_render_buffers.is_null());

	ss_effects->copy_internal_texture_to_last_frame(p_render_buffers, *copy_effects);
}

uint32_t RenderForwardClustered::_count_directional_lights(const RenderDataRD *p_render_data) {
	// TODO: Cache this? Seems wasteful to recalculate every frame, it changes rarely.
	if (!p_render_data || !p_render_data->lights) {
		return 0;
	}
	// The suns both lists hold, at the same indices: RenderRaytracing::gather_lights() puts them first, and
	// LightStorage::update_light_buffers() keeps the first max_directional_lights. Both leave out the sky-only ones, which
	// light nothing but the sky. The path tracer's fog and the rasterized transparent surfaces read this many.
	RendererRD::LightStorage *ls = RendererRD::LightStorage::get_singleton();
	const uint32_t max_count = ls->get_max_directional_lights();
	uint32_t count = 0;
	for (uint32_t li = 0; li < (uint32_t)p_render_data->lights->size() && count < max_count; li++) {
		RID base = ls->light_instance_get_base_light((*p_render_data->lights)[li]);
		if (ls->light_get_type(base) == RSE::LIGHT_DIRECTIONAL && ls->light_directional_get_sky_mode(base) != RSE::LIGHT_DIRECTIONAL_SKY_MODE_SKY_ONLY) {
			count++;
		}
	}
	return count;
}

void RenderForwardClustered::_pre_opaque_render(RenderDataRD *p_render_data, bool p_use_ssao, bool p_use_ssil, bool p_use_ssr, bool p_use_sscs, bool p_use_gi, const RID *p_normal_roughness_slices, const RID *p_voxel_gi_buffer_slices) {
	// Render shadows while GI is rendering, due to how barriers are handled, this should happen at the same time
	RendererRD::LightStorage *light_storage = RendererRD::LightStorage::get_singleton();

	Ref<RenderSceneBuffersRD> rb = p_render_data->render_buffers;
	Ref<RenderBufferDataForwardClustered> rb_data;
	if (rb.is_valid() && rb->has_custom_data(RB_SCOPE_FORWARD_CLUSTERED)) {
		// Our forward clustered custom data buffer will only be available when we're rendering our normal view.
		// This will not be available when rendering reflection probes.
		rb_data = rb->get_custom_data(RB_SCOPE_FORWARD_CLUSTERED);
	}

	RENDER_TIMESTAMP("Setup Shadows");

	if (rb.is_valid() && p_use_gi && rb->has_custom_data(RB_SCOPE_SDFGI)) {
		Ref<RendererRD::GI::SDFGI> sdfgi = rb->get_custom_data(RB_SCOPE_SDFGI);
		sdfgi->store_probes();
	}

	Size2i viewport_size = Size2i(1, 1);
	if (rb.is_valid()) {
		viewport_size = rb->get_internal_size();
	}

	p_render_data->cube_shadows.clear();
	p_render_data->shadows.clear();
	p_render_data->directional_shadows.clear();

	float lod_distance_multiplier = p_render_data->scene_data->cam_projection.get_lod_multiplier();
	{
		for (int i = 0; i < p_render_data->render_shadow_count; i++) {
			RID li = p_render_data->render_shadows[i].light;
			RID base = light_storage->light_instance_get_base_light(li);

			if (light_storage->light_get_type(base) == RSE::LIGHT_DIRECTIONAL) {
				p_render_data->directional_shadows.push_back(i);

			} else if (light_storage->light_get_type(base) == RSE::LIGHT_OMNI && light_storage->light_omni_get_shadow_mode(base) == RSE::LIGHT_OMNI_SHADOW_CUBE) {
				p_render_data->cube_shadows.push_back(i);
			} else {
				p_render_data->shadows.push_back(i);
			}
		}

		if (p_render_data->cube_shadows.size()) {
			RENDER_TIMESTAMP("Render OmniLight Shadows");
			// Cube shadows are rendered in one pass per light where possible, all those lights in one shadow session;
			// any other cube light is rendered face by face afterwards.
			cube_shadow_rendered.resize(p_render_data->cube_shadows.size());
			for (uint32_t i = 0; i < cube_shadow_rendered.size(); i++) {
				cube_shadow_rendered[i] = false;
			}
			if (shadow_cube_one_pass) {
				for (uint32_t i = 0; i < p_render_data->cube_shadows.size(); i++) {
					if (!_render_shadow_cube_gather(p_render_data, i)) {
						continue;
					}
					if (!cube_shadow_batching) {
						_render_shadow_begin();
						cube_shadow_batching = true;
					}
					const int index = p_render_data->cube_shadows[i];
					_render_shadow_pass(p_render_data->render_shadows[index].light, p_render_data->shadow_atlas, CUBE_SHADOW_ALL_FACES, cube_shadow_instances, lod_distance_multiplier, p_render_data->scene_data->screen_mesh_lod_threshold, true, true, true, p_render_data->render_info, viewport_size, p_render_data->scene_data->cam_transform, p_render_data->render_shadows[index].static_cache);
					_render_shadow_cube_release();
					for (uint32_t face = 0; face < 6; face++) {
						cube_shadow_rendered[i + face] = true;
					}
					i += 5;
				}
				if (cube_shadow_batching) {
					cube_shadow_batching = false;
					_render_shadow_process();
					_render_shadow_end();
				}
			}
			for (uint32_t i = 0; i < p_render_data->cube_shadows.size(); i++) {
				if (cube_shadow_rendered[i]) {
					continue;
				}
				const int index = p_render_data->cube_shadows[i];
				_render_shadow_pass(p_render_data->render_shadows[index].light, p_render_data->shadow_atlas, p_render_data->render_shadows[index].pass, p_render_data->render_shadows[index].instances, lod_distance_multiplier, p_render_data->scene_data->screen_mesh_lod_threshold, true, true, true, p_render_data->render_info, viewport_size, p_render_data->scene_data->cam_transform);
			}
		}

		if (p_render_data->directional_shadows.size()) {
			//open the pass for directional shadows
			light_storage->update_directional_shadow_atlas();
			RD::get_singleton()->draw_list_begin(light_storage->direction_shadow_get_fb(), RD::DRAW_CLEAR_DEPTH, Vector<Color>(), 0.0f);
			RD::get_singleton()->draw_list_end();
		}
	}

	// Render GI

	bool render_shadows = p_render_data->directional_shadows.size() || p_render_data->shadows.size();
	bool render_gi = rb.is_valid() && p_use_gi;

	if (render_shadows && render_gi) {
		RENDER_TIMESTAMP("Render GI + Render Directional/SpotLight Shadows (Parallel)");
	} else if (render_shadows) {
		RENDER_TIMESTAMP("Render Directional/SpotLight Shadows");
	} else if (render_gi) {
		RENDER_TIMESTAMP("Render GI");
	}

	//prepare shadow rendering
	if (render_shadows) {
		_render_shadow_begin();

		//render directional shadows
		for (uint32_t i = 0; i < p_render_data->directional_shadows.size(); i++) {
			const RenderShadowData &cascade = p_render_data->render_shadows[p_render_data->directional_shadows[i]];
			fill_render_list_params.cascade = cascade.caster_planes.is_empty() ? nullptr : &cascade;
			_render_shadow_pass(cascade.light, p_render_data->shadow_atlas, cascade.pass, cascade.instances, lod_distance_multiplier, p_render_data->scene_data->screen_mesh_lod_threshold, false, i == p_render_data->directional_shadows.size() - 1, false, p_render_data->render_info, viewport_size, p_render_data->scene_data->cam_transform);
			fill_render_list_params.cascade = nullptr;
		}
		//render positional shadows
		for (uint32_t i = 0; i < p_render_data->shadows.size(); i++) {
			_render_shadow_pass(p_render_data->render_shadows[p_render_data->shadows[i]].light, p_render_data->shadow_atlas, p_render_data->render_shadows[p_render_data->shadows[i]].pass, p_render_data->render_shadows[p_render_data->shadows[i]].instances, lod_distance_multiplier, p_render_data->scene_data->screen_mesh_lod_threshold, i == 0, i == p_render_data->shadows.size() - 1, true, p_render_data->render_info, viewport_size, p_render_data->scene_data->cam_transform);
		}

		_render_shadow_process();
	}

	if (render_gi) {
		gi.process_gi(rb, p_normal_roughness_slices, p_voxel_gi_buffer_slices, p_render_data->environment, p_render_data->scene_data->view_count, p_render_data->scene_data->view_projection, p_render_data->scene_data->view_eye_offset, p_render_data->scene_data->cam_transform, *p_render_data->voxel_gi_instances);
	}

	if (render_shadows) {
		_render_shadow_end();
	}

	if (rb_data.is_valid() && ss_effects) {
		// Note, in multiview we're allocating buffers for each eye/view we're rendering.
		// This should allow most of the processing to happen in parallel even if we're doing
		// drawcalls per eye/view. It will all sync up at the barrier.

		if (p_use_ssil || p_use_ssr) {
			ss_effects->allocate_last_frame_buffer(rb, p_use_ssil, p_use_ssr);
		}

		if (p_use_ssao || p_use_ssil) {
			RENDER_TIMESTAMP("Prepare Depth for SSAO/SSIL");
			// Convert our depth buffer data to linear data in
			for (uint32_t v = 0; v < rb->get_view_count(); v++) {
				ss_effects->downsample_depth(rb, v, p_render_data->scene_data->view_projection[v]);
			}

			if (p_use_ssao) {
				_process_ssao(rb, p_render_data->environment, p_normal_roughness_slices, p_render_data->scene_data->view_projection);
			}

			if (p_use_ssil) {
				_process_ssil(rb, p_render_data->environment, p_normal_roughness_slices, p_render_data->scene_data->view_projection, p_render_data->scene_data->cam_transform);
			}
		}

		if (p_use_ssr) {
			_process_ssr(rb, p_render_data->environment, p_normal_roughness_slices, p_render_data->scene_data->view_projection, p_render_data->scene_data->view_eye_offset, p_render_data->scene_data->cam_transform);
		}
	}

	RENDER_TIMESTAMP("Pre Opaque Render");

	uint32_t directional_light_count = 0;
	uint32_t positional_light_count = 0;
	_setup_lights_cluster_decals(p_render_data, directional_light_count, positional_light_count);

	// The contact shadows of the directional lights the light buffers gave a layer (DirectionalLightData::sscs_index),
	// whether their shadow comes from cascades or is traced: only the depth buffer is read, the opaque pass reads them.
	if (p_use_sscs && rb_data.is_valid() && ss_effects) {
		_process_sscs(rb, p_render_data->scene_data->view_projection, p_render_data->scene_data->cam_transform, p_render_data->contact_shadow_lights, p_render_data->scene_data->taa_frame_count);
	}

	// The traced shadows of the directional lights the light buffers gave a layer, after the depth pre-pass and the shadow
	// passes (the TLAS is built after them: TLAS-BUILD-BARRIER-FIXES).
	raster_rt_shadow_mask = RID();
	raster_rt_shadow_mask_lit = false;
	if (raster_rt_shadows_enabled && p_render_data->raster_rt_shadows && !p_render_data->raster_rt_shadow_lights.is_empty() && rb_data.is_valid() && p_normal_roughness_slices && p_normal_roughness_slices[0].is_valid()) {
		RENDER_TIMESTAMP("Ray Traced Shadows");
		raster_rt_shadow_mask = _render_raster_rt_shadow_mask(p_render_data, p_normal_roughness_slices[0]);
	}

	if (rb_data.is_valid()) {
		RENDER_TIMESTAMP("Update Volumetric Fog");
		bool directional_shadows = RendererRD::LightStorage::get_singleton()->has_directional_shadows(directional_light_count);
		// With the mask, the fog may trace its lights' shadows through the same TLAS (built above).
		RendererRD::Fog::VolumetricFogRayQueryShadows ray_query_shadows;
		const bool fog_traced = raster_rt_shadow_mask.is_valid() && is_environment(p_render_data->environment) && environment_get_volumetric_fog_enabled(p_render_data->environment) && _raster_rt_fog_shadows(p_render_data, ray_query_shadows);
		_update_volumetric_fog(rb, p_render_data->environment, p_render_data->scene_data->cam_projection, p_render_data->scene_data->cam_transform, p_render_data->scene_data->prev_cam_transform.affine_inverse(), p_render_data->shadow_atlas, directional_light_count, directional_shadows && !fog_traced, positional_light_count, p_render_data->voxel_gi_count, *p_render_data->fog_volumes, fog_traced ? &ray_query_shadows : nullptr);
	}
}

void RenderForwardClustered::_setup_lights_cluster_decals(RenderDataRD *p_render_data, uint32_t &r_directional_light_count, uint32_t &r_positional_light_count, bool p_raster_decals) {
	RendererRD::LightStorage *light_storage = RendererRD::LightStorage::get_singleton();
	RendererRD::TextureStorage *texture_storage = RendererRD::TextureStorage::get_singleton();

	if (current_cluster_builder) {
		// Note: when rendering stereoscopic (multiview) we are using our combined frustum projection to create
		// our cluster data. We use reprojection in the shader to adjust for our left/right eye.
		// This only works as we don't filter our cluster by depth buffer.
		// If we ever make this optimization we should make it optional and only use it in mono.
		// What we win by filtering out a few lights, we loose by having to do the work double for stereo.
		current_cluster_builder->begin(p_render_data->scene_data->cam_transform, p_render_data->scene_data->cam_projection, !p_render_data->reflection_probe.is_valid());
	}

	bool using_shadows = true;

	if (p_render_data->reflection_probe.is_valid()) {
		if (!RSG::light_storage->reflection_probe_renders_shadows(light_storage->reflection_probe_instance_get_probe(p_render_data->reflection_probe))) {
			using_shadows = false;
		}
	} else {
		//do not render reflections when rendering a reflection probe
		light_storage->update_reflection_probe_buffer(p_render_data, *p_render_data->reflection_probes, p_render_data->scene_data->cam_transform.affine_inverse(), p_render_data->environment);
	}

	r_directional_light_count = 0;
	r_positional_light_count = 0;
	light_storage->update_light_buffers(p_render_data, *p_render_data->lights, p_render_data->scene_data->cam_transform, p_render_data->shadow_atlas, using_shadows, r_directional_light_count, r_positional_light_count, p_render_data->directional_light_soft_shadows);
	static const PagedArray<RID> no_decals;
	texture_storage->update_decal_buffer(p_raster_decals ? *p_render_data->decals : no_decals, p_render_data->scene_data->cam_transform);

	p_render_data->directional_light_count = r_directional_light_count;

	if (current_cluster_builder) {
		current_cluster_builder->bake_cluster();
	}
}

void RenderForwardClustered::_process_sss(Ref<RenderSceneBuffersRD> p_render_buffers, const Projection &p_camera) {
	ERR_FAIL_COND(p_render_buffers.is_null());

	Size2i internal_size = p_render_buffers->get_internal_size();
	bool can_use_effects = internal_size.x >= 8 && internal_size.y >= 8;

	if (!can_use_effects) {
		//just copy
		return;
	}

	// Subsurface scattering owns its intermediate. The screen copy, DoF and glow allocate their blur chains on demand.
	for (uint32_t v = 0; v < p_render_buffers->get_view_count(); v++) {
		RID internal_texture = p_render_buffers->get_internal_texture(v);
		RID depth_texture = p_render_buffers->get_depth_texture(v);
		ss_effects->sub_surface_scattering(p_render_buffers, internal_texture, depth_texture, p_camera, internal_size);
	}
}

void RenderForwardClustered::_free_rt_viewport_state(RenderSceneBuffersRD *p_render_buffers) {
	// No raytracing state in the base raster renderer.
	// RenderForwardClusteredPT overrides this to release its DLSS RR / RT viewport state.
}

RenderForwardClustered::Scale3DMode RenderForwardClustered::_resolve_scale_3d_mode(Ref<RenderSceneBuffersRD> p_render_buffers) const {
	switch (p_render_buffers->get_scaling_3d_mode()) {
		case RSE::VIEWPORT_SCALING_3D_MODE_FSR2:
			return SCALE_3D_FSR2;
		case RSE::VIEWPORT_SCALING_3D_MODE_DLSS:
			return SCALE_3D_DLSS;
		case RSE::VIEWPORT_SCALING_3D_MODE_FSR3:
			return SCALE_3D_FSR3;
		case RSE::VIEWPORT_SCALING_3D_MODE_METALFX_TEMPORAL:
#ifdef METAL_MFXTEMPORAL_ENABLED
			return SCALE_3D_MFX;
#else
			return SCALE_3D_NONE;
#endif
		default:
			return SCALE_3D_NONE;
	}
}

void RenderForwardClustered::_render_3d_upscaling(const RenderDataRD *p_render_data, Scale3DMode p_scale_type, bool p_using_taa, double p_time_step, const DLSSRRGuideBuffers &p_dlss_rr, bool p_motion_vectors_complete) {
	Ref<RenderSceneBuffersRD> rb = p_render_data->render_buffers;
	ERR_FAIL_COND(rb.is_null());
	Ref<RenderBufferDataForwardClustered> rb_data = rb->get_custom_data(RB_SCOPE_FORWARD_CLUSTERED);
	ERR_FAIL_COND(rb_data.is_null());

	if (p_scale_type == SCALE_3D_FSR2) {
		rb_data->ensure_fsr2(fsr2_effect);

		RID exposure;
		if (RSG::camera_attributes->camera_attributes_uses_auto_exposure(p_render_data->camera_attributes)) {
			exposure = luminance->get_current_luminance_buffer(rb);
		}

		RD::get_singleton()->draw_command_begin_label("FSR2");
		RENDER_TIMESTAMP("FSR2");

		for (uint32_t v = 0; v < rb->get_view_count(); v++) {
			real_t fov = p_render_data->scene_data->cam_projection.get_fov();
			real_t aspect = p_render_data->scene_data->cam_projection.get_aspect();
			real_t fovy = p_render_data->scene_data->cam_projection.get_fovy(fov, 1.0 / aspect);
			Vector2 jitter = p_render_data->scene_data->taa_jitter * Vector2(rb->get_internal_size()) * 0.5f;
			RendererRD::FSR2Effect::Parameters params;
			params.context = rb_data->get_fsr2_context();
			params.internal_size = rb->get_internal_size();
			params.sharpness = CLAMP(1.0f - (rb->get_fsr_sharpness() / 2.0f), 0.0f, 1.0f);
			params.color = rb->get_internal_texture(v);
			params.depth = rb->get_depth_texture(v);
			params.velocity = rb->get_velocity_buffer(false, v);
			params.reactive = rb->get_internal_texture_reactive(v);
			params.exposure = exposure;
			params.output = rb->get_upscaled_texture(v);
			params.z_near = p_render_data->scene_data->z_near;
			params.z_far = p_render_data->scene_data->z_far;
			params.fovy = fovy;
			params.jitter = jitter;
			params.delta_time = float(p_time_step);
			// RenderingServer.viewport_reset_temporal_history(): a camera cut (AMD's FSR2 "reset").
			params.reset_accumulation = rb->get_temporal_history_reset();

			Projection correction;
			correction.set_depth_correction(true, true, false);

			const Projection &prev_proj = p_render_data->scene_data->prev_cam_projection;
			const Projection &cur_proj = p_render_data->scene_data->cam_projection;
			const Transform3D &prev_transform = p_render_data->scene_data->prev_cam_transform;
			const Transform3D &cur_transform = p_render_data->scene_data->cam_transform;
			// Relative camera motion first, see camera_reprojection.h. Every static pixel gets its
			// motion vector from this matrix (the velocity buffer holds the (-1,-1) sentinel there).
			params.reprojection = (correction * prev_proj) * Projection(RendererRD::camera_view_delta(prev_transform, cur_transform)) * (correction * cur_proj).inverse();

			if (!p_motion_vectors_complete) {
				_decode_motion_vectors(p_render_data, params.depth, v);
			}
			rb->set_upscaler_ready(true);
			fsr2_effect->upscale(params);
		}

		RD::get_singleton()->draw_command_end_label();
	} else if (p_scale_type == SCALE_3D_FSR3) {
		// The upscaled target stays unused (internal color shown) if AMD's context cannot be created.
		const bool ready = rb_data->ensure_fsr3(fsr3_upscaler_effect);
		rb->set_upscaler_ready(ready);
		if (ready) {
			RD::get_singleton()->draw_command_begin_label("FSR3");
			RENDER_TIMESTAMP("FSR3");

			// One view: RendererViewport falls back to FSR2 for more.
			real_t fov = p_render_data->scene_data->cam_projection.get_fov();
			real_t aspect = p_render_data->scene_data->cam_projection.get_aspect();
			RendererRD::FSR3UpscalerEffect::Parameters params;
			params.context = rb_data->get_fsr3_context();
			params.internal_size = rb->get_internal_size();
			params.target_size = rb->get_target_size();
			// The viewport's FSR sharpness, mapped as for FSR2: 0 is the sharpest.
			params.sharpness = CLAMP(1.0f - (rb->get_fsr_sharpness() / 2.0f), 0.0f, 1.0f);
			params.color = rb->get_internal_texture(0);
			params.depth = rb->get_depth_texture(0);
			params.velocity = rb->get_velocity_buffer(false, 0);
			params.output = rb->get_upscaled_texture(0);
			params.z_near = p_render_data->scene_data->z_near;
			params.z_far = p_render_data->scene_data->z_far;
			params.fovy = p_render_data->scene_data->cam_projection.get_fovy(fov, 1.0 / aspect);
			params.jitter = p_render_data->scene_data->taa_jitter * Vector2(rb->get_internal_size()) * 0.5f;
			params.delta_time = float(p_time_step);
			// RenderingServer.viewport_reset_temporal_history(): a camera cut (FSR 3.1's "reset").
			params.reset = rb->get_temporal_history_reset();

			if (!p_motion_vectors_complete) {
				_decode_motion_vectors(p_render_data, params.depth, 0);
			}
			fsr3_upscaler_effect->upscale(params);
			RD::get_singleton()->draw_command_end_label();
		}
	} else if (p_scale_type == SCALE_3D_DLSS) {
		RENDER_TIMESTAMP("DLSS");
		// A transparent viewport needs the alpha upscaled with the color: 0 where the background was cleared,
		// 1 on opaque geometry, as without DLSS.
		rb_data->ensure_dlss(dlss_effect, p_render_data->transparent_bg);

		RID exposure;
		if (RSG::camera_attributes->camera_attributes_uses_auto_exposure(p_render_data->camera_attributes)) {
			exposure = luminance->get_current_luminance_buffer(rb);
		}

		for (uint32_t v = 0; v < rb->get_view_count(); v++) {
			real_t fov = p_render_data->scene_data->cam_projection.get_fov();
			real_t aspect = p_render_data->scene_data->cam_projection.get_aspect();
			// get_fov() is horizontal, so the vertical angle needs 1/aspect (as in the FSR2 path above).
			real_t fovy = p_render_data->scene_data->cam_projection.get_fovy(fov, 1.0 / aspect);
			Vector2 jitter = p_render_data->scene_data->taa_jitter * Vector2(rb->get_internal_size()) * 0.5f;
			RendererRD::DLSSContext::Parameters params;
			params.context = rb_data->get_dlss_context();
			params.internal_size = rb->get_internal_size();
			params.sharpness = CLAMP((rb->get_fsr_sharpness() / 2.0f), 0.0f, 1.0f);
			params.color = rb->get_internal_texture(v);
			params.depth = rb->get_depth_texture(v);
			params.velocity = rb->get_velocity_buffer(false, v);
			params.reactive = rb->get_internal_texture_reactive(v);
			params.exposure = exposure;
			params.output = rb->get_upscaled_texture(v);
			params.render_target = rb->get_render_target();
			params.on_main_window = RendererRD::FSRFrameGenerationEffect::is_on_main_window(rb->get_render_target());
			params.dlss_g = rb->get_frame_generation();
			params.dlss_g_frames = rb->get_frame_generation_multiplier() - 1;
			params.preset = '?'; // FIXME: Unique preset per viewport? Does anyone need this?
			params.z_near = p_render_data->scene_data->z_near;
			params.z_far = p_render_data->scene_data->z_far;
			params.fovy = fovy;
			params.jitter = jitter;
			params.delta_time = float(p_time_step);
			// RenderingServer.viewport_reset_temporal_history(): a camera cut (Streamline's sl::Constants::reset, which DLSS-SR,
			// DLSS-RR and DLSS-G read).
			params.reset_accumulation = rb->get_temporal_history_reset();
			params.alpha_upscaling = params.context->alpha_upscaling;

			// DLSS Ray Reconstruction guide buffers are supplied by the raytraced path.
			if (p_dlss_rr.active) {
				params.dlss_rr = true;
				params.dlss_rr_diffuse_albedo = p_dlss_rr.diffuse_albedo;
				params.dlss_rr_specular_albedo = p_dlss_rr.specular_albedo;
				params.dlss_rr_normal_roughness = p_dlss_rr.normal_roughness;
				params.dlss_rr_specular_hit_dist = p_dlss_rr.specular_hit_dist;
				params.dlss_rr_specular_motion_vectors = p_dlss_rr.specular_motion_vectors;
				params.dlss_rr_color_before_transparency = p_dlss_rr.color_before_transparency;
				params.dlss_rr_transparency_layer = p_dlss_rr.transparency_layer;
				if (p_dlss_rr.depth.is_valid()) {
					// The same depth with a transparent surface's where its reflection dominates (DLSS-RR Integration Guide,
					// 3.4.1). The path tracer writes that surface's motion vector there too (scene_raytracing_raygen.glsl).
					params.depth = p_dlss_rr.depth;
				}
			}

			params.cam_projection = p_render_data->scene_data->cam_projection;
			params.cam_transform = p_render_data->scene_data->cam_transform;
			params.prev_cam_projection = p_render_data->scene_data->prev_cam_projection;
			params.prev_cam_transform = p_render_data->scene_data->prev_cam_transform;

			if (!p_motion_vectors_complete) {
				_decode_motion_vectors(p_render_data, params.depth, v);
			}
			if (p_dlss_rr.active && rb_data->dlss_rr_picture_changed) {
				// A sprite that changed its picture in place did not move: RR would keep blending the previous picture into the
				// new one, worst in the shade, where the two have no other difference it could see.
				const uint32_t usage = RD::TEXTURE_USAGE_SAMPLING_BIT | RD::TEXTURE_USAGE_STORAGE_BIT;
				if (dlss_effect->rr_reads_responsivity_mask()) {
					// RR's documented input for it, the responsivity mask (DLSS-RR Integration Guide, 3.4.14). At +10, beyond the
					// nominal [-1, 1] (+10 and +50 gave the same images): it keeps less of the previous picture than the vector below,
					// but RR does not start these pixels again from one sample, which made the decor around them boil.
					if (!rb->has_texture(RB_SCOPE_DLSS_RR, SNAME("responsivity"))) {
						rb->create_texture(RB_SCOPE_DLSS_RR, SNAME("responsivity"), RD::DATA_FORMAT_R16_SFLOAT, usage, RD::TEXTURE_SAMPLES_1);
					}
					params.dlss_rr_responsivity = rb->get_texture(RB_SCOPE_DLSS_RR, SNAME("responsivity"));
					motion_vectors_store->write_responsivity_mask(params.dlss_rr_specular_albedo, params.dlss_rr_responsivity, 10.0f);
				} else {
					// Its history is rejected there by a motion vector that leaves the screen, for RR alone: frame generation keeps
					// the sprite's real motion.
					if (!rb->has_texture(RB_SCOPE_DLSS_RR, SNAME("velocity"))) {
						rb->create_texture(RB_SCOPE_DLSS_RR, SNAME("velocity"), RD::DATA_FORMAT_R16G16_SFLOAT, usage, RD::TEXTURE_SAMPLES_1);
					}
					params.dlss_rr_velocity = rb->get_texture(RB_SCOPE_DLSS_RR, SNAME("velocity"));
					motion_vectors_store->reject_history(params.dlss_rr_specular_albedo, params.velocity, params.dlss_rr_velocity);
				}
			}
			rb->set_upscaler_ready(dlss_effect->is_ready(rb_data->get_dlss_context()));
			dlss_effect->upscale(params);
		}
		if (p_dlss_rr.active) {
			rb_data->dlss_rr_frame = RSG::rasterizer->get_frame_number();
			rb_data->dlss_rr_picture_changed = false;
		}
	} else if (p_scale_type == SCALE_3D_MFX) {
#ifdef METAL_MFXTEMPORAL_ENABLED
		// A new context, or a camera cut (RenderingServer.viewport_reset_temporal_history(), MTLFXTemporalScaler.reset).
		bool reset = rb_data->ensure_mfx_temporal(mfx_temporal_effect) || rb->get_temporal_history_reset();

		RID exposure;
		if (RSG::camera_attributes->camera_attributes_uses_auto_exposure(p_render_data->camera_attributes)) {
			exposure = luminance->get_current_luminance_buffer(rb);
		}

		RD::get_singleton()->draw_command_begin_label("MetalFX Temporal");
		Vector2 jitter = p_render_data->scene_data->taa_jitter * Vector2(rb->get_internal_size()) * 0.5f;

		for (uint32_t v = 0; v < rb->get_view_count(); v++) {
			RendererRD::MFXTemporalEffect::Params params;
			params.src = rb->get_internal_texture(v);
			params.depth = rb->get_depth_texture(v);
			params.motion = rb->get_velocity_buffer(false, v);
			params.exposure = exposure;
			params.dst = rb->get_upscaled_texture(v);
			params.jitter_offset = jitter;
			params.reset = reset;

			rb->set_upscaler_ready(true);
			mfx_temporal_effect->process(rb_data->get_mfx_temporal_context(), params);
		}

		RD::get_singleton()->draw_command_end_label();
#endif
	} else if (p_using_taa) {
		RD::get_singleton()->draw_command_begin_label("TAA");
		RENDER_TIMESTAMP("TAA");
		taa->process(rb, rb->get_base_data_format(), p_render_data->scene_data->z_near, p_render_data->scene_data->z_far, rb->get_temporal_history_reset());
		RD::get_singleton()->draw_command_end_label();
	}
}

// Completes a view's motion vectors (MotionVectorsStore::decode()), once per frame, before what reads a vector in every pixel.
void RenderForwardClustered::_decode_motion_vectors(const RenderDataRD *p_render_data, RID p_depth, uint32_t p_view) {
	const RenderSceneDataRD *scene_data = p_render_data->scene_data;
	// With several views, each one's own projection, its eye's offset included; the camera transform is common.
	const bool multiview = scene_data->view_count > 1;
	motion_vectors_store->decode(p_render_data->render_buffers->get_velocity_buffer(false, p_view), p_depth,
			multiview ? scene_data->view_projection[p_view] : scene_data->cam_projection, scene_data->cam_transform,
			multiview ? scene_data->prev_view_projection[p_view] : scene_data->prev_cam_projection, scene_data->prev_cam_transform, get_sky_custom_fov(p_render_data));
}

bool RenderForwardClustered::_feeds_fsr_frame_generation(const RenderDataRD *p_render_data) const {
	Ref<RenderSceneBuffersRD> rb = p_render_data->render_buffers;
	return rb.is_valid() && p_render_data->reflection_probe.is_null() && rb->has_custom_data(RB_SCOPE_FORWARD_CLUSTERED) && rb->get_view_count() == 1 && rb->get_frame_generation() && RendererRD::FSRFrameGenerationEffect::is_source(rb->get_render_target());
}

// p_motion_vectors_complete: whether the motion vectors were completed earlier in this frame (_decode_motion_vectors()).
void RenderForwardClustered::_prepare_fsr_frame_generation(const RenderDataRD *p_render_data, double p_time_step, bool p_motion_vectors_complete) {
	Ref<RenderSceneBuffersRD> rb = p_render_data->render_buffers;
	ERR_FAIL_COND(rb.is_null() || !rb->has_velocity_buffer(false));

	real_t fov = p_render_data->scene_data->cam_projection.get_fov();
	real_t aspect = p_render_data->scene_data->cam_projection.get_aspect();
	RendererRD::FSRFrameGenerationEffect::Parameters params;
	params.depth = rb->get_depth_texture(0);
	params.velocity = rb->get_velocity_buffer(false, 0);
	params.internal_size = rb->get_internal_size();
	// Zero without TAA or a temporal upscaler; in pixels, as for FSR2 and DLSS.
	params.jitter = p_render_data->scene_data->taa_jitter * Vector2(rb->get_internal_size()) * 0.5f;
	params.z_near = p_render_data->scene_data->z_near;
	params.z_far = p_render_data->scene_data->z_far;
	params.fovy = p_render_data->scene_data->cam_projection.get_fovy(fov, 1.0 / aspect);
	params.delta_time = float(p_time_step);
	// RenderingServer.viewport_reset_temporal_history(): a camera cut, which AMD's prepare takes as "reset".
	params.reset = rb->get_temporal_history_reset();
	params.cam_transform = p_render_data->scene_data->cam_transform;

	RD::get_singleton()->draw_command_begin_label("FSR Frame Generation Prepare");
	if (!p_motion_vectors_complete) {
		_decode_motion_vectors(p_render_data, params.depth, 0);
	}
	fsr_frame_generation_effect->prepare(params);
	RD::get_singleton()->draw_command_end_label();
}

void RenderForwardClustered::_render_scene(RenderDataRD *p_render_data, const Color &p_default_bg_color) {
	// Helpers looking for the next parallel run leave once the scene is rendered, whichever way this returns.
	struct ParallelHelpersDismiss {
		RenderForwardClustered *renderer;
		~ParallelHelpersDismiss() { renderer->parallel_epoch.increment(); }
	} parallel_helpers_dismiss = { this };

	scene_state.used_uniform_buffer_count = 0;

	RendererRD::LightStorage *light_storage = RendererRD::LightStorage::get_singleton();

	ERR_FAIL_NULL(p_render_data);

	Ref<RenderSceneBuffersRD> rb = p_render_data->render_buffers;
	ERR_FAIL_COND(rb.is_null());
	Ref<RenderBufferDataForwardClustered> rb_data;
	if (rb->has_custom_data(RB_SCOPE_FORWARD_CLUSTERED)) {
		// Our forward clustered custom data buffer will only be available when we're rendering our normal view.
		// This will not be available when rendering reflection probes.
		rb_data = rb->get_custom_data(RB_SCOPE_FORWARD_CLUSTERED);
	}
	bool is_reflection_probe = p_render_data->reflection_probe.is_valid();
	bool is_multiview = rb->get_view_count() > 1;

	if (shadow_watch) {
		shadow_watch->begin_render();
	}

	static const int texture_multisamples[RSE::VIEWPORT_MSAA_MAX] = { 1, 2, 4, 8 };

	//first of all, make a new render pass
	//fill up ubo

	RENDER_TIMESTAMP("Prepare 3D Scene");

	// get info about our rendering effects
	bool ce_needs_motion_vectors = _compositor_effects_has_flag(p_render_data, RSE::COMPOSITOR_EFFECT_FLAG_NEEDS_MOTION_VECTORS);
	bool ce_needs_normal_roughness = _compositor_effects_has_flag(p_render_data, RSE::COMPOSITOR_EFFECT_FLAG_NEEDS_ROUGHNESS);
	bool ce_needs_separate_specular = _compositor_effects_has_flag(p_render_data, RSE::COMPOSITOR_EFFECT_FLAG_NEEDS_SEPARATE_SPECULAR);

	// sdfgi first
	_update_sdfgi(p_render_data);

	// assign render indices to voxel_gi_instances
	for (uint32_t i = 0; i < (uint32_t)p_render_data->voxel_gi_instances->size(); i++) {
		RID voxel_gi_instance = (*p_render_data->voxel_gi_instances)[i];
		gi.voxel_gi_instance_set_render_index(voxel_gi_instance, i);
	}

	// obtain cluster builder
	if (light_storage->owns_reflection_probe_instance(p_render_data->reflection_probe)) {
		current_cluster_builder = light_storage->reflection_probe_instance_get_cluster_builder(p_render_data->reflection_probe, &cluster_builder_shared);

		if (p_render_data->camera_attributes.is_valid()) {
			light_storage->reflection_probe_set_baked_exposure(light_storage->reflection_probe_instance_get_probe(p_render_data->reflection_probe), RSG::camera_attributes->camera_attributes_get_exposure_normalization_factor(p_render_data->camera_attributes));
		}
	} else if (rb_data.is_valid()) {
		current_cluster_builder = rb_data->cluster_builder;

		p_render_data->voxel_gi_count = 0;

		if (rb->has_custom_data(RB_SCOPE_SDFGI)) {
			Ref<RendererRD::GI::SDFGI> sdfgi = rb->get_custom_data(RB_SCOPE_SDFGI);
			if (sdfgi.is_valid()) {
				sdfgi->update_cascades();
				sdfgi->pre_process_gi(p_render_data->scene_data->cam_transform, p_render_data);
				sdfgi->update_light();
			}
		}

		gi.setup_voxel_gi_instances(p_render_data, p_render_data->render_buffers, p_render_data->scene_data->cam_transform, *p_render_data->voxel_gi_instances, p_render_data->voxel_gi_count);
	} else {
		ERR_PRINT("No render buffer nor reflection atlas, bug"); // Should never happen!
		current_cluster_builder = nullptr;
		return; // No point in continuing, we'll just crash.
	}

	ERR_FAIL_NULL(current_cluster_builder);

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

	// check if we need motion vectors
	bool motion_vectors_required;
	if (using_debug_mvs) {
		motion_vectors_required = true;
	} else if (ce_needs_motion_vectors) {
		motion_vectors_required = true;
	} else if (!is_reflection_probe && using_taa) {
		motion_vectors_required = true;
	} else if (!is_reflection_probe && using_upscaling) {
		motion_vectors_required = true;
	} else if (feeds_fsr_frame_generation) {
		motion_vectors_required = true;
	} else {
		motion_vectors_required = false;
	}

	//p_render_data->scene_data->subsurface_scatter_width = subsurface_scatter_size;
	p_render_data->scene_data->calculate_motion_vectors = motion_vectors_required;
	p_render_data->scene_data->directional_light_count = 0;
	p_render_data->scene_data->opaque_prepass_threshold = 0.99f;

	Size2i screen_size;
	RID color_framebuffer;
	RID color_only_framebuffer;
	RID depth_framebuffer;
	RendererRD::MaterialStorage::Samplers samplers;

	PassMode depth_pass_mode = PASS_MODE_DEPTH;
	uint32_t color_pass_flags = 0;
	Vector<Color> depth_pass_clear;
	bool using_separate_specular = false;
	bool using_ssao = !is_reflection_probe && p_render_data->environment.is_valid() && environment_get_ssao_enabled(p_render_data->environment);
	bool using_ssr = false;
	bool using_sscs = false;
	bool using_sdfgi = false;
	bool using_voxelgi = false;
	bool reverse_cull = p_render_data->scene_data->cam_transform.basis.determinant() < 0;
	bool using_ssil = !is_reflection_probe && p_render_data->environment.is_valid() && environment_get_ssil_enabled(p_render_data->environment);
	bool using_motion_pass = rb_data.is_valid() && using_upscaling;
	if (using_motion_pass && scale_type != SCALE_3D_DLSS) {
		// The transparent pass' pipelines writing no alpha (render_list_params.no_reactive_alpha below), compiled ahead.
		global_pipeline_data_required.use_no_reactive_alpha = true;
	}
	if (rb_data.is_valid() && rb->get_view_count() == 1) {
		// render_mode draw_after_upscaler: its pipelines into the resolved color, compiled ahead (before the lists are
		// filled, which compiles what the requirements ask for).
		if (using_upscaling) {
			global_pipeline_data_required.use_after_upscaler = true;
		} else if (rb->get_use_taa()) {
			global_pipeline_data_required.use_after_taa = true;
		}
	}

	if (is_reflection_probe) {
		uint32_t resolution = light_storage->reflection_probe_instance_get_resolution(p_render_data->reflection_probe);
		screen_size.x = resolution;
		screen_size.y = resolution;

		color_framebuffer = light_storage->reflection_probe_instance_get_framebuffer(p_render_data->reflection_probe, p_render_data->reflection_probe_pass);
		color_only_framebuffer = color_framebuffer;
		depth_framebuffer = light_storage->reflection_probe_instance_get_depth_framebuffer(p_render_data->reflection_probe, p_render_data->reflection_probe_pass);

		if (light_storage->reflection_probe_is_interior(light_storage->reflection_probe_instance_get_probe(p_render_data->reflection_probe))) {
			p_render_data->environment = RID(); //no environment on interiors
		}

		reverse_cull = true; // for some reason our views are inverted
		samplers = RendererRD::MaterialStorage::get_singleton()->samplers_rd_get_default();

		// Indicate pipelines for reflection probes are required.
		global_pipeline_data_required.use_reflection_probes = true;
	} else {
		screen_size = rb->get_internal_size();

		if (p_render_data->scene_data->calculate_motion_vectors) {
			color_pass_flags |= COLOR_PASS_FLAG_MOTION_VECTORS;
			scene_shader.enable_advanced_shader_groups(SceneShaderForwardClustered::ADVANCED_FEATURE_MOTION_VECTORS);

			// Indicate pipelines for motion vectors are required.
			global_pipeline_data_required.use_motion_vectors = true;
		}

		if (p_render_data->voxel_gi_instances->size() > 0) {
			using_voxelgi = true;
		}

		if (p_render_data->environment.is_valid()) {
			if (environment_get_sdfgi_enabled(p_render_data->environment) && get_debug_draw_mode() != RSE::VIEWPORT_DEBUG_DRAW_UNSHADED) {
				using_sdfgi = true;
			}
			if (environment_get_ssr_enabled(p_render_data->environment)) {
				if (!p_render_data->transparent_bg) {
					using_ssr = true;
				} else {
					WARN_PRINT_ONCE("Screen-space reflections are not supported in viewports with a transparent background. Disabling SSR in transparent viewport.");
				}
			}
		}

		if (GLOBAL_GET_CACHED(bool, "rendering/lights_and_shadows/contact_shadow/enabled")) {
			using_sscs = true;
		}

		if (p_render_data->scene_data->view_count > 1) {
			color_pass_flags |= COLOR_PASS_FLAG_MULTIVIEW;
			// Try enabling here in case is_xr_enabled() returns false.
			scene_shader.shader.enable_group(SceneShaderForwardClustered::SHADER_GROUP_MULTIVIEW);

			// Indicate pipelines for multiview are required.
			global_pipeline_data_required.use_multiview = true;
		}

		color_framebuffer = rb_data->get_color_pass_fb(color_pass_flags);
		color_only_framebuffer = rb_data->get_color_only_fb();
		samplers = rb->get_samplers();
	}

	p_render_data->scene_data->emissive_exposure_normalization = -1.0;

	RD::get_singleton()->draw_command_begin_label("Render Setup");

	_setup_lightmaps(p_render_data, *p_render_data->lightmaps, p_render_data->scene_data->cam_transform);
	_setup_voxelgis(*p_render_data->voxel_gi_instances);
	uint32_t depth_prepass_uniform_buffer_index = _setup_environment(p_render_data, is_reflection_probe, screen_size, screen_size, p_default_bg_color, false);

	// May have changed due to the above (light buffer enlarged, as an example).
	_update_render_base_uniform_set();

	scene_state.oit_pass_available = rb_data.is_valid() && rb.is_valid() &&
			rb->get_msaa_3d() == RSE::VIEWPORT_MSAA_DISABLED &&
			p_render_data->scene_data->view_count == 1;

	_fill_render_list(RENDER_LIST_OPAQUE, p_render_data, PASS_MODE_COLOR, using_sdfgi, using_sdfgi || using_voxelgi, using_motion_pass);
	const uint64_t view_key = hash_murmur3_one_64(p_render_data->reflection_probe.get_id(), hash_murmur3_one_64(uint64_t(uintptr_t(rb.ptr())), uint32_t(p_render_data->reflection_probe_pass)));
	_sort_render_lists(view_key);

	if (list_stability.enabled) {
		_list_stability_add_main_list(view_key, RENDER_LIST_OPAQUE, LIST_STABILITY_OPAQUE);
		_list_stability_add_main_list(view_key, RENDER_LIST_MOTION, LIST_STABILITY_MOTION);
		_list_stability_add_main_list(view_key, RENDER_LIST_ALPHA, LIST_STABILITY_ALPHA);
	}

	// The OIT list is deliberately unsorted (order-independent).
	if (render_list[RENDER_LIST_OIT].elements.size() > 0) {
		scene_shader.enable_oit_shader_group();
	}

	int *render_info = p_render_data->render_info ? p_render_data->render_info->info[RSE::VIEWPORT_RENDER_INFO_TYPE_VISIBLE] : (int *)nullptr;
	_fill_instance_data(RENDER_LIST_OPAQUE, render_info);
	_fill_instance_data(RENDER_LIST_MOTION, render_info);
	_fill_instance_data(RENDER_LIST_ALPHA, render_info);
	_fill_instance_data(RENDER_LIST_OIT, render_info);

	RD::get_singleton()->draw_command_end_label();

	if (!is_reflection_probe) {
		if (using_voxelgi) {
			depth_pass_mode = PASS_MODE_DEPTH_NORMAL_ROUGHNESS_VOXEL_GI;
		} else if (p_render_data->environment.is_valid()) {
			if (using_ssr ||
					using_sdfgi ||
					environment_get_ssao_enabled(p_render_data->environment) ||
					using_ssil ||
					using_sscs ||
					ce_needs_normal_roughness ||
					// The ray traced shadows leave the surface along its normal (the G-buffer's, as HDRP's).
					(raster_rt_shadows_enabled && p_render_data->raster_rt_shadows) ||
					get_debug_draw_mode() == RSE::VIEWPORT_DEBUG_DRAW_NORMAL_BUFFER ||
					scene_state.used_normal_texture) {
				depth_pass_mode = PASS_MODE_DEPTH_NORMAL_ROUGHNESS;
			}
		} else if (get_debug_draw_mode() == RSE::VIEWPORT_DEBUG_DRAW_NORMAL_BUFFER || scene_state.used_normal_texture) {
			depth_pass_mode = PASS_MODE_DEPTH_NORMAL_ROUGHNESS;
		}

		switch (depth_pass_mode) {
			case PASS_MODE_DEPTH: {
				depth_framebuffer = rb_data->get_depth_fb();
			} break;
			case PASS_MODE_DEPTH_NORMAL_ROUGHNESS: {
				depth_framebuffer = rb_data->get_depth_fb(RenderBufferDataForwardClustered::DEPTH_FB_ROUGHNESS);
				depth_pass_clear.push_back(Color(0, 0, 0, 0));
			} break;
			case PASS_MODE_DEPTH_NORMAL_ROUGHNESS_VOXEL_GI: {
				depth_framebuffer = rb_data->get_depth_fb(RenderBufferDataForwardClustered::DEPTH_FB_ROUGHNESS_VOXELGI);
				depth_pass_clear.push_back(Color(0, 0, 0, 0));
				depth_pass_clear.push_back(Color(0, 0, 0, 0));
			} break;
			default: {
			};
		}
	}

	bool using_sss = rb_data.is_valid() && !is_reflection_probe && scene_state.used_sss && ss_effects->sss_get_quality() != RSE::SUB_SURFACE_SCATTERING_QUALITY_DISABLED;

	if (using_sss && p_render_data->transparent_bg) {
		WARN_PRINT_ONCE("Sub-surface scattering is not supported in viewports with a transparent background. Disabling SSS in transparent viewport.");
		using_sss = false;
	}

	if ((using_sss || ce_needs_separate_specular) && !using_separate_specular) {
		using_separate_specular = true;
		color_pass_flags |= COLOR_PASS_FLAG_SEPARATE_SPECULAR;
		color_framebuffer = rb_data->get_color_pass_fb(color_pass_flags);
	}

	// Ensure this is allocated so we don't get a stutter the first time an object with SSS appears on screen.
	if (global_surface_data.sss_used && !is_reflection_probe) {
		rb_data->ensure_specular();
	}

	if (global_surface_data.normal_texture_used && !is_reflection_probe) {
		rb_data->ensure_normal_roughness_texture();
	}

	{
		uint32_t advanced_features = 0;
		if (using_sss || using_separate_specular || global_surface_data.sss_used) {
			advanced_features |= SceneShaderForwardClustered::ADVANCED_FEATURE_SEPARATE_SPECULAR;
		}
		if (scene_state.used_lightmap || scene_state.lightmaps_used > 0) {
			advanced_features |= SceneShaderForwardClustered::ADVANCED_FEATURE_LIGHTMAP;
		}
		if (using_voxelgi) {
			advanced_features |= SceneShaderForwardClustered::ADVANCED_FEATURE_VOXEL_GI;
		}
		if (advanced_features) {
			scene_shader.enable_advanced_shader_groups(advanced_features, p_render_data->scene_data->view_count > 1);
		}
	}

	// Update the global pipeline requirements with all the features found to be in use in this scene.
	if (depth_pass_mode == PASS_MODE_DEPTH_NORMAL_ROUGHNESS || global_surface_data.normal_texture_used) {
		global_pipeline_data_required.use_normal_and_roughness = true;
	}

	if (scene_state.used_lightmap || scene_state.lightmaps_used > 0) {
		global_pipeline_data_required.use_lightmaps = true;
	}

	if (using_voxelgi) {
		global_pipeline_data_required.use_voxelgi = true;
	}

	if (using_separate_specular || global_surface_data.sss_used) {
		global_pipeline_data_required.use_separate_specular = true;
	}

	if (raster_rt_shadows_enabled && p_render_data->raster_rt_shadows && !is_multiview) {
		// Its transparent pass traces its shadows (_raster_rt_transparent_shadows_setup()): the RT shadow variants of the
		// transparent materials (ShaderData::request_rt_shadows_groups()) and their pipelines.
		scene_shader.enable_rt_shadows_shader_group();
		global_pipeline_data_required.use_rt_shadows = true;
		if (global_pipeline_data_required.use_separate_specular) {
			scene_shader.enable_rt_shadows_separate_specular_shader_group();
		}
	}

	// Update the compiled pipelines if any of the requirements have changed.
	_update_dirty_geometry_pipelines();

	RID radiance_texture;
	bool draw_sky = false;
	bool draw_sky_fog_only = false;
	// We invert luminance_multiplier for sky so that we can combine it with exposure value.
	float sky_luminance_multiplier = 1.0 / rb->get_luminance_multiplier();
	float sky_brightness_multiplier = 1.0;

	Color clear_color;
	bool load_color = false;

	if (get_debug_draw_mode() == RSE::VIEWPORT_DEBUG_DRAW_OVERDRAW) {
		clear_color = Color(0, 0, 0, 1); //in overdraw mode, BG should always be black
	} else if (is_environment(p_render_data->environment)) {
		RSE::EnvironmentBG bg_mode = environment_get_background(p_render_data->environment);
		float bg_energy_multiplier = environment_get_bg_energy_multiplier(p_render_data->environment);
		bg_energy_multiplier *= environment_get_bg_intensity(p_render_data->environment);
		RSE::EnvironmentReflectionSource reflection_source = environment_get_reflection_source(p_render_data->environment);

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
				if (!is_reflection_probe) {
					RID texture = RendererRD::TextureStorage::get_singleton()->render_target_get_rd_texture(rb->get_render_target());
					bool convert_to_linear = !RendererRD::TextureStorage::get_singleton()->render_target_is_using_hdr(rb->get_render_target());
					copy_effects->copy_to_fb_rect(texture, color_only_framebuffer, Rect2i(), false, false, false, false, RID(), false, false, convert_to_linear);
				}
				load_color = true;
			} break;
			case RSE::ENV_BG_KEEP: {
				load_color = true;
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

	RSE::ViewportMSAA msaa = rb->get_msaa_3d();
	bool use_msaa = msaa != RSE::VIEWPORT_MSAA_DISABLED;

	bool ce_pre_opaque_resolved_color = use_msaa && _compositor_effects_has_flag(p_render_data, RSE::COMPOSITOR_EFFECT_FLAG_ACCESS_RESOLVED_COLOR, RSE::COMPOSITOR_EFFECT_CALLBACK_TYPE_PRE_OPAQUE);
	bool ce_post_opaque_resolved_color = use_msaa && _compositor_effects_has_flag(p_render_data, RSE::COMPOSITOR_EFFECT_FLAG_ACCESS_RESOLVED_COLOR, RSE::COMPOSITOR_EFFECT_CALLBACK_TYPE_POST_OPAQUE);
	bool ce_pre_transparent_resolved_color = use_msaa && _compositor_effects_has_flag(p_render_data, RSE::COMPOSITOR_EFFECT_FLAG_ACCESS_RESOLVED_COLOR, RSE::COMPOSITOR_EFFECT_CALLBACK_TYPE_PRE_TRANSPARENT);

	bool ce_pre_opaque_resolved_depth = use_msaa && _compositor_effects_has_flag(p_render_data, RSE::COMPOSITOR_EFFECT_FLAG_ACCESS_RESOLVED_DEPTH, RSE::COMPOSITOR_EFFECT_CALLBACK_TYPE_PRE_OPAQUE);
	bool ce_post_opaque_resolved_depth = use_msaa && _compositor_effects_has_flag(p_render_data, RSE::COMPOSITOR_EFFECT_FLAG_ACCESS_RESOLVED_DEPTH, RSE::COMPOSITOR_EFFECT_CALLBACK_TYPE_POST_OPAQUE);
	bool ce_pre_transparent_resolved_depth = use_msaa && _compositor_effects_has_flag(p_render_data, RSE::COMPOSITOR_EFFECT_FLAG_ACCESS_RESOLVED_DEPTH, RSE::COMPOSITOR_EFFECT_CALLBACK_TYPE_PRE_TRANSPARENT);

	bool debug_voxelgis = get_debug_draw_mode() == RSE::VIEWPORT_DEBUG_DRAW_VOXEL_GI_ALBEDO || get_debug_draw_mode() == RSE::VIEWPORT_DEBUG_DRAW_VOXEL_GI_LIGHTING || get_debug_draw_mode() == RSE::VIEWPORT_DEBUG_DRAW_VOXEL_GI_EMISSION;
	bool debug_sdfgi_probes = get_debug_draw_mode() == RSE::VIEWPORT_DEBUG_DRAW_SDFGI_PROBES;
	bool force_depth_pre_pass = scene_state.used_opaque_stencil || using_ssao || using_ssr || using_sscs || using_ssil;
	bool depth_pre_pass = (force_depth_pre_pass || scene_shader.depth_prepass_enabled) && depth_framebuffer.is_valid();

	SceneShaderForwardClustered::ShaderSpecialization base_specialization = scene_shader.default_specialization;
	base_specialization.use_depth_fog = p_render_data->environment.is_valid() && environment_get_fog_mode(p_render_data->environment) == RSE::EnvironmentFogMode::ENV_FOG_MODE_DEPTH;
	base_specialization.material_debug_mode = p_render_data->environment.is_valid() ? SceneShaderForwardClustered::material_debug_mode_from_environment(environment_get_pathtracing_debug_mode(p_render_data->environment)) : 0u;

	if (depth_pre_pass) { //depth pre pass
		bool needs_pre_resolve = _needs_post_prepass_render(p_render_data, using_sdfgi || using_voxelgi);
		if (needs_pre_resolve) {
			RENDER_TIMESTAMP("GI + Render Depth Pre-Pass (Parallel)");
		} else {
			RENDER_TIMESTAMP("Render Depth Pre-Pass");
		}
		if (needs_pre_resolve) {
			//pre clear the depth framebuffer, as AMD (and maybe others?) use compute for it, and barrier other compute shaders.
			RD::get_singleton()->draw_list_begin(depth_framebuffer, RD::DRAW_CLEAR_ALL, depth_pass_clear, 0.0f);
			RD::get_singleton()->draw_list_end();
			//start compute processes here, so they run at the same time as depth pre-pass
			_post_prepass_render(p_render_data, using_sdfgi || using_voxelgi);
		}

		RD::get_singleton()->draw_command_begin_label("Render Depth Pre-Pass");

		RID rp_uniform_set = _setup_render_pass_uniform_set(RENDER_LIST_OPAQUE, nullptr, is_multiview, RID(), samplers, depth_prepass_uniform_buffer_index);

		bool finish_depth = using_ssao || using_ssil || using_sdfgi || using_voxelgi || ce_pre_opaque_resolved_depth || ce_post_opaque_resolved_depth;
		RenderListParameters render_list_params(render_list[RENDER_LIST_OPAQUE].elements.ptr(), render_list[RENDER_LIST_OPAQUE].element_info.ptr(), render_list[RENDER_LIST_OPAQUE].elements.size(), reverse_cull, depth_pass_mode, 0, rb_data.is_null(), p_render_data->directional_light_soft_shadows, rp_uniform_set, get_debug_draw_mode() == RSE::VIEWPORT_DEBUG_DRAW_WIREFRAME, Vector2(), p_render_data->scene_data->lod_distance_multiplier, p_render_data->scene_data->screen_mesh_lod_threshold, p_render_data->scene_data->view_count, 0, base_specialization, !is_reflection_probe);
		_render_list_with_draw_list(&render_list_params, depth_framebuffer, RD::DrawFlags(needs_pre_resolve ? RD::DRAW_DEFAULT_ALL : RD::DRAW_CLEAR_ALL), depth_pass_clear, 0.0f, 0u, p_render_data->render_region);

		RD::get_singleton()->draw_command_end_label();

		if (use_msaa) {
			RENDER_TIMESTAMP("Resolve Depth Pre-Pass (MSAA)");
			RD::get_singleton()->draw_command_begin_label("Resolve Depth Pre-Pass (MSAA)");
			if (depth_pass_mode == PASS_MODE_DEPTH_NORMAL_ROUGHNESS || depth_pass_mode == PASS_MODE_DEPTH_NORMAL_ROUGHNESS_VOXEL_GI) {
				for (uint32_t v = 0; v < rb->get_view_count(); v++) {
					resolve_effects->resolve_gi(rb->get_depth_msaa(v), rb_data->get_normal_roughness_msaa(v), using_voxelgi ? rb_data->get_voxelgi_msaa(v) : RID(), rb->get_depth_texture(v), rb_data->get_normal_roughness(v), using_voxelgi ? rb_data->get_voxelgi(v) : RID(), rb->get_internal_size(), texture_multisamples[msaa]);
				}
			} else if (finish_depth) {
				for (uint32_t v = 0; v < rb->get_view_count(); v++) {
					resolve_effects->resolve_depth(rb->get_depth_msaa(v), rb->get_depth_texture(v), rb->get_internal_size(), texture_multisamples[msaa]);
				}
			}
			RD::get_singleton()->draw_command_end_label();
		}
	}

	{
		if (ce_pre_opaque_resolved_color) {
			// We haven't rendered color data yet so...
			WARN_PRINT_ONCE("Pre opaque rendering effects can't access resolved color buffers.");
		}

		if (ce_pre_opaque_resolved_depth && !depth_pre_pass) {
			// We haven't rendered depth data yet so...
			WARN_PRINT_ONCE("Pre opaque rendering effects can't access resolved depth buffers.");
		}

		RENDER_TIMESTAMP("Process Pre Opaque Compositor Effects");
		_process_compositor_effects(RSE::COMPOSITOR_EFFECT_CALLBACK_TYPE_PRE_OPAQUE, p_render_data);
	}

	RID normal_roughness_views[RendererSceneRender::MAX_RENDER_VIEWS];
	RID voxel_gi_views[RendererSceneRender::MAX_RENDER_VIEWS];

	if (rb_data.is_valid()) {
		if (rb_data->has_normal_roughness()) {
			for (uint32_t v = 0; v < rb->get_view_count(); v++) {
				normal_roughness_views[v] = rb_data->get_normal_roughness(v);
			}
		}
		if (rb_data->has_voxelgi()) {
			for (uint32_t v = 0; v < rb->get_view_count(); v++) {
				voxel_gi_views[v] = rb_data->get_voxelgi(v);
			}
		}
	}
	_pre_opaque_render(p_render_data, using_ssao, using_ssil, using_ssr, using_sscs, using_sdfgi || using_voxelgi, normal_roughness_views, voxel_gi_views);

	if (shadow_watch) {
		shadow_watch->watch_lights(p_render_data);
	}

	if (current_cluster_builder) {
		base_specialization.cluster_has_area_light = current_cluster_builder->get_cluster_count_by_type(ClusterBuilderRD::ELEMENT_TYPE_AREA_LIGHT) != 0;
	}

	RENDER_TIMESTAMP("Render Opaque Pass");

	RD::get_singleton()->draw_command_begin_label("Render Opaque Pass");

	p_render_data->scene_data->directional_light_count = p_render_data->directional_light_count;
	p_render_data->scene_data->opaque_prepass_threshold = 0.0f;

	// Shadow pass can change the base uniform set samplers.
	_update_render_base_uniform_set();

	// With the motion pass, opaque surfaces write an alpha of 0: the color's alpha is then FSR2's reactive mask
	// (get_internal_texture_reactive()). DLSS reads no reactive mask, and in a transparent viewport it upscales
	// that alpha as the coverage, so opaque surfaces keep theirs.
	const bool apply_alpha_multiplier = using_motion_pass && !(scale_type == SCALE_3D_DLSS && p_render_data->transparent_bg);
	uint32_t opaque_pass_uniform_buffer_index = _setup_environment(p_render_data, is_reflection_probe, screen_size, screen_size, p_default_bg_color, true, apply_alpha_multiplier);

	RID rp_uniform_set = _setup_render_pass_uniform_set(RENDER_LIST_OPAQUE, p_render_data, is_multiview, radiance_texture, samplers, opaque_pass_uniform_buffer_index, true);

	// The traced shadow mask holds the shadow of the point the depth buffer gives. The surfaces that light another point
	// (LIGHT_VERTEX) are drawn after the others of their list, with the shadows they trace themselves through the same TLAS, as
	// the transparent pass below.
	const LocalVector<RID> *opaque_rt_shadow_buffer_dependencies = nullptr;
	RID opaque_rt_shadow_texture_set;
	if (scene_state.used_opaque_shadow_tracers && raster_rt_shadow_mask.is_valid() && !is_multiview) {
		opaque_rt_shadow_texture_set = _raster_rt_transparent_shadows_setup(opaque_rt_shadow_buffer_dependencies);
	}
	const RID opaque_rt_shadow_tlas = rt_shadow_tlas;
	rt_shadow_tlas = RID(); // Only in the set of those surfaces.
	auto render_opaque_shadow_tracers = [&](RenderListType p_render_list, RenderListParameters p_params, RID p_framebuffer, const Rect2 &p_region) {
		rt_shadow_tlas = opaque_rt_shadow_tlas;
		p_params.render_pass_uniform_set = _setup_render_pass_uniform_set(p_render_list, p_render_data, is_multiview, radiance_texture, samplers, opaque_pass_uniform_buffer_index, true);
		rt_shadow_tlas = RID();
		p_params.color_pass_flags |= COLOR_PASS_FLAG_RT_SHADOWS;
		p_params.opaque_shadow_tracers = RenderListParameters::OPAQUE_SHADOW_TRACERS_ONLY;
		p_params.rt_shadow_texture_uniform_set = opaque_rt_shadow_texture_set;
		p_params.buffer_dependencies = opaque_rt_shadow_buffer_dependencies;
		_render_list_with_draw_list(&p_params, p_framebuffer, RD::DRAW_DEFAULT_ALL, Vector<Color>(), 0.0f, 0u, p_region);
	};

	{
		bool render_motion_pass = !render_list[RENDER_LIST_MOTION].elements.is_empty();

		// What no surface writes (the background), as in the motion pass below: without an upscaler every opaque surface writes its
		// motion vector in this pass, and the background, at (0, 0), stood still under a camera that turns.
		Vector<Color> motion_vector_clear_colors;
		motion_vector_clear_colors.push_back(Color(-1, -1, 0, 0));
		if (load_color && rb_data.is_valid() && !using_motion_pass && (color_pass_flags & COLOR_PASS_FLAG_MOTION_VECTORS)) {
			// The pass below clears nothing: the buffer held the previous frame's vectors where the background shows.
			RD::get_singleton()->draw_list_begin(rb_data->get_velocity_only_fb(), RD::DRAW_CLEAR_ALL, motion_vector_clear_colors);
			RD::get_singleton()->draw_list_end();
		}

		{
			uint32_t opaque_color_pass_flags = using_motion_pass ? (color_pass_flags & ~uint32_t(COLOR_PASS_FLAG_MOTION_VECTORS)) : color_pass_flags;
			Vector<Color> c;
			if (!load_color) {
				if (using_separate_specular || rb_data.is_valid()) {
					// Effects that rely on separate specular, like subsurface scattering, must clear the alpha to zero.
					clear_color.a = 0;
				}
				c.push_back(clear_color);

				// One color per attachment the framebuffer has (get_color_pass_fb()): draw_list_begin() does not count the missing ones.
				if (opaque_color_pass_flags & COLOR_PASS_FLAG_SEPARATE_SPECULAR) {
					c.push_back(Color(0, 0, 0, 0));
				}
				if (opaque_color_pass_flags & COLOR_PASS_FLAG_MOTION_VECTORS) {
					c.push_back(motion_vector_clear_colors[0]);
				}
			}

			RID opaque_framebuffer = using_motion_pass ? rb_data->get_color_pass_fb(opaque_color_pass_flags) : color_framebuffer;
			RenderListParameters render_list_params(render_list[RENDER_LIST_OPAQUE].elements.ptr(), render_list[RENDER_LIST_OPAQUE].element_info.ptr(), render_list[RENDER_LIST_OPAQUE].elements.size(), reverse_cull, PASS_MODE_COLOR, opaque_color_pass_flags, rb_data.is_null(), p_render_data->directional_light_soft_shadows, rp_uniform_set, get_debug_draw_mode() == RSE::VIEWPORT_DEBUG_DRAW_WIREFRAME, Vector2(), p_render_data->scene_data->lod_distance_multiplier, p_render_data->scene_data->screen_mesh_lod_threshold, p_render_data->scene_data->view_count, 0, base_specialization, !is_reflection_probe);
			if (opaque_rt_shadow_texture_set.is_valid()) {
				render_list_params.opaque_shadow_tracers = RenderListParameters::OPAQUE_SHADOW_TRACERS_EXCLUDE;
			}
			_render_list_with_draw_list(&render_list_params, opaque_framebuffer, RD::DrawFlags(load_color ? RD::DRAW_DEFAULT_ALL : RD::DRAW_CLEAR_COLOR_ALL) | (depth_pre_pass ? RD::DRAW_DEFAULT_ALL : RD::DRAW_CLEAR_DEPTH), c, 0.0f, 0u, p_render_data->render_region);
			if (opaque_rt_shadow_texture_set.is_valid()) {
				render_opaque_shadow_tracers(RENDER_LIST_OPAQUE, render_list_params, opaque_framebuffer, p_render_data->render_region);
			}
		}

		RD::get_singleton()->draw_command_end_label();

		if (using_motion_pass) {
			if (scale_type == SCALE_3D_MFX) {
				motion_vectors_store->process(rb,
						p_render_data->scene_data->cam_projection, p_render_data->scene_data->cam_transform,
						p_render_data->scene_data->prev_cam_projection, p_render_data->scene_data->prev_cam_transform, get_sky_custom_fov(p_render_data));
			} else {
				RD::get_singleton()->draw_list_begin(rb_data->get_velocity_only_fb(), RD::DRAW_CLEAR_ALL, motion_vector_clear_colors);
				RD::get_singleton()->draw_list_end();
			}
		}

		if (render_motion_pass) {
			RD::get_singleton()->draw_command_begin_label("Render Motion Pass");

			RENDER_TIMESTAMP("Render Motion Pass");

			rp_uniform_set = _setup_render_pass_uniform_set(RENDER_LIST_MOTION, p_render_data, is_multiview, radiance_texture, samplers, opaque_pass_uniform_buffer_index, true);

			RenderListParameters render_list_params(render_list[RENDER_LIST_MOTION].elements.ptr(), render_list[RENDER_LIST_MOTION].element_info.ptr(), render_list[RENDER_LIST_MOTION].elements.size(), reverse_cull, PASS_MODE_COLOR, color_pass_flags, rb_data.is_null(), p_render_data->directional_light_soft_shadows, rp_uniform_set, get_debug_draw_mode() == RSE::VIEWPORT_DEBUG_DRAW_WIREFRAME, Vector2(), p_render_data->scene_data->lod_distance_multiplier, p_render_data->scene_data->screen_mesh_lod_threshold, p_render_data->scene_data->view_count, 0, base_specialization, !is_reflection_probe);
			if (opaque_rt_shadow_texture_set.is_valid()) {
				render_list_params.opaque_shadow_tracers = RenderListParameters::OPAQUE_SHADOW_TRACERS_EXCLUDE;
			}
			_render_list_with_draw_list(&render_list_params, color_framebuffer);
			if (opaque_rt_shadow_texture_set.is_valid()) {
				render_opaque_shadow_tracers(RENDER_LIST_MOTION, render_list_params, color_framebuffer, Rect2());
			}

			RD::get_singleton()->draw_command_end_label();
		}
	}
	rt_shadow_geometry_buffer = RID();
	rt_shadow_material_buffer = RID();

	{
		if (ce_post_opaque_resolved_color) {
			for (uint32_t v = 0; v < rb->get_view_count(); v++) {
				RD::get_singleton()->texture_resolve_multisample(rb->get_color_msaa(v), rb->get_internal_texture(v));
			}
		}

		if (ce_post_opaque_resolved_depth) {
			for (uint32_t v = 0; v < rb->get_view_count(); v++) {
				resolve_effects->resolve_depth(rb->get_depth_msaa(v), rb->get_depth_texture(v), rb->get_internal_size(), texture_multisamples[msaa]);
			}
		}

		RENDER_TIMESTAMP("Process Post Opaque Compositor Effects");
		_process_compositor_effects(RSE::COMPOSITOR_EFFECT_CALLBACK_TYPE_POST_OPAQUE, p_render_data);
	}

	if (debug_voxelgis) {
		Projection dc;
		dc.set_depth_correction(true);
		Projection cm = (dc * p_render_data->scene_data->cam_projection) * Projection(p_render_data->scene_data->cam_transform.affine_inverse());
		RD::DrawListID draw_list = RD::get_singleton()->draw_list_begin(color_only_framebuffer);
		RD::get_singleton()->draw_command_begin_label("Debug VoxelGIs");
		for (int i = 0; i < (int)p_render_data->voxel_gi_instances->size(); i++) {
			gi.debug_voxel_gi((*p_render_data->voxel_gi_instances)[i], draw_list, color_only_framebuffer, cm, get_debug_draw_mode() == RSE::VIEWPORT_DEBUG_DRAW_VOXEL_GI_LIGHTING, get_debug_draw_mode() == RSE::VIEWPORT_DEBUG_DRAW_VOXEL_GI_EMISSION, 1.0);
		}
		RD::get_singleton()->draw_command_end_label();
		RD::get_singleton()->draw_list_end();
	}

	if (debug_sdfgi_probes) {
		Projection dc;
		dc.set_depth_correction(true);
		Projection cms[RendererSceneRender::MAX_RENDER_VIEWS];
		for (uint32_t v = 0; v < p_render_data->scene_data->view_count; v++) {
			cms[v] = (dc * p_render_data->scene_data->view_projection[v]) * Projection(p_render_data->scene_data->cam_transform.affine_inverse());
		}
		_debug_sdfgi_probes(rb, color_only_framebuffer, p_render_data->scene_data->view_count, cms);
	}

	if (draw_sky || draw_sky_fog_only) {
		RENDER_TIMESTAMP("Render Sky");

		RD::get_singleton()->draw_command_begin_label("Draw Sky");
		RD::DrawListID draw_list = RD::get_singleton()->draw_list_begin(color_only_framebuffer, RD::DRAW_DEFAULT_ALL, Vector<Color>(), 1.0f, 0u, p_render_data->render_region);

		sky.draw_sky(draw_list, rb, p_render_data->environment, color_only_framebuffer, time, sky_luminance_multiplier, sky_brightness_multiplier);

		RD::get_singleton()->draw_list_end();
		RD::get_singleton()->draw_command_end_label();
	}

	if (use_msaa) {
		RENDER_TIMESTAMP("Resolve MSAA");

		if (scene_state.used_screen_texture || using_separate_specular || ce_pre_transparent_resolved_color) {
			for (uint32_t v = 0; v < rb->get_view_count(); v++) {
				RD::get_singleton()->texture_resolve_multisample(rb->get_color_msaa(v), rb->get_internal_texture(v));
			}
			if (using_separate_specular) {
				for (uint32_t v = 0; v < rb->get_view_count(); v++) {
					RD::get_singleton()->texture_resolve_multisample(rb_data->get_specular_msaa(v), rb_data->get_specular(v));
				}
			}
		}

		if (scene_state.used_depth_texture || scene_state.used_normal_texture || using_separate_specular || ce_needs_normal_roughness || ce_pre_transparent_resolved_depth) {
			for (uint32_t v = 0; v < rb->get_view_count(); v++) {
				resolve_effects->resolve_depth(rb->get_depth_msaa(v), rb->get_depth_texture(v), rb->get_internal_size(), texture_multisamples[msaa]);
			}
		}
	}

	{
		RENDER_TIMESTAMP("Process Post Sky Compositor Effects");
		// Don't need to check for depth or color resolve here, we've already triggered it.
		_process_compositor_effects(RSE::COMPOSITOR_EFFECT_CALLBACK_TYPE_POST_SKY, p_render_data);
	}

	if (using_separate_specular) {
		if (using_sss) {
			RENDER_TIMESTAMP("Sub-Surface Scattering");
			RD::get_singleton()->draw_command_begin_label("Process Sub-Surface Scattering");
			_process_sss(rb, p_render_data->scene_data->cam_projection);
			RD::get_singleton()->draw_command_end_label();
		}

		{
			//just mix specular back
			RENDER_TIMESTAMP("Merge Specular");
			copy_effects->merge_specular(color_only_framebuffer, rb_data->get_specular(), !use_msaa ? RID() : rb->get_internal_texture(), RID(), p_render_data->scene_data->view_count);
		}
	}

	if (using_separate_specular && is_environment(p_render_data->environment) && (environment_get_background(p_render_data->environment) == RSE::ENV_BG_CANVAS)) {
		// Canvas background mode does not clear the color buffer, but copies over it. If screen-space specular effects are enabled and the background is blank,
		// this results in ghosting due to the separate specular buffer copy. Need to explicitly clear the specular buffer once we're done with it to fix it.
		RENDER_TIMESTAMP("Clear Separate Specular (Canvas Background Mode)");
		Vector<Color> blank_clear_color;
		blank_clear_color.push_back(Color(0.0, 0.0, 0.0));
		RD::get_singleton()->draw_list_begin(rb_data->get_specular_only_fb(), RD::DRAW_CLEAR_ALL, blank_clear_color);
		RD::get_singleton()->draw_list_end();
	}

	if (rb_data.is_valid() && using_upscaling) {
		// Make sure the upscaled texture is initialized, but not necessarily filled, before running screen copies
		// so it properly detect if a dedicated copy texture should be used.
		rb->ensure_upscaled();
	}

	if (scene_state.used_screen_texture || global_surface_data.screen_texture_used) {
		RENDER_TIMESTAMP("Copy Screen Texture");

		_render_buffers_ensure_screen_texture(p_render_data);

		if (scene_state.used_screen_texture) {
			// Copy screen texture to backbuffer so we can read from it
			_render_buffers_copy_screen_texture(p_render_data);
		}
	}

	if (scene_state.used_depth_texture || global_surface_data.depth_texture_used) {
		RENDER_TIMESTAMP("Copy Depth Texture");

		_render_buffers_ensure_depth_texture(p_render_data);

		if (scene_state.used_depth_texture) {
			// Copy depth texture to backbuffer so we can read from it
			_render_buffers_copy_depth_texture(p_render_data);
		}
	}

	{
		if (using_separate_specular) {
			// Our specular will be combined back in (and effects, subsurface scattering and/or ssr applied),
			// so if we've requested this, we need another copy.
			// Fairly unlikely scenario though.

			if (ce_pre_transparent_resolved_color) {
				for (uint32_t v = 0; v < rb->get_view_count(); v++) {
					RD::get_singleton()->texture_resolve_multisample(rb->get_color_msaa(v), rb->get_internal_texture(v));
				}
			}

			if (ce_pre_transparent_resolved_depth) {
				for (uint32_t v = 0; v < rb->get_view_count(); v++) {
					resolve_effects->resolve_depth(rb->get_depth_msaa(v), rb->get_depth_texture(v), rb->get_internal_size(), texture_multisamples[msaa]);
				}
			}
		}

		RENDER_TIMESTAMP("Process Pre Transparent Compositor Effects");
		_process_compositor_effects(RSE::COMPOSITOR_EFFECT_CALLBACK_TYPE_PRE_TRANSPARENT, p_render_data);
	}

	RENDER_TIMESTAMP("Render 3D Transparent Pass");

	RD::get_singleton()->draw_command_begin_label("Render 3D Transparent Pass");

	// render_mode draw_after_upscaler: such surfaces are drawn after the temporal resolve instead (before the transparent
	// pass' own scene data, see _prepare_after_temporal_resolve()).
	const bool after_temporal_resolve_surfaces = _prepare_after_temporal_resolve(p_render_data, rb_data.is_valid() && (using_upscaling || using_taa), 0);

	uint32_t transparent_pass_uniform_buffer_index = _setup_environment(p_render_data, is_reflection_probe, screen_size, screen_size, p_default_bg_color, false);

	// A view whose shadow mask was traced this frame traces its transparent surfaces' shadows too, through the same TLAS,
	// as the path tracer's transparent pass does: their shadow maps are then read by nothing in it.
	const LocalVector<RID> *rt_shadow_buffer_dependencies = nullptr;
	const RID rt_shadow_texture_set = (raster_rt_shadow_mask.is_valid() && !is_multiview) ? _raster_rt_transparent_shadows_setup(rt_shadow_buffer_dependencies) : RID();
	rp_uniform_set = _setup_render_pass_uniform_set(RENDER_LIST_ALPHA, p_render_data, is_multiview, radiance_texture, samplers, transparent_pass_uniform_buffer_index, true);
	rt_shadow_tlas = RID();
	rt_shadow_geometry_buffer = RID();
	rt_shadow_material_buffer = RID();

	{
		uint32_t transparent_color_pass_flags = (color_pass_flags | uint32_t(COLOR_PASS_FLAG_TRANSPARENT)) & ~uint32_t(COLOR_PASS_FLAG_SEPARATE_SPECULAR);
		// Motion vectors should not be overwritten by transparent objects.
		transparent_color_pass_flags &= ~uint32_t(COLOR_PASS_FLAG_MOTION_VECTORS);
		if (rt_shadow_texture_set.is_valid()) {
			transparent_color_pass_flags |= COLOR_PASS_FLAG_RT_SHADOWS;
		}

		RID alpha_framebuffer = rb_data.is_valid() ? rb_data->get_color_pass_fb(transparent_color_pass_flags) : color_only_framebuffer;
		RenderListParameters render_list_params(render_list[RENDER_LIST_ALPHA].elements.ptr(), render_list[RENDER_LIST_ALPHA].element_info.ptr(), render_list[RENDER_LIST_ALPHA].elements.size(), reverse_cull, PASS_MODE_COLOR, transparent_color_pass_flags, rb_data.is_null(), p_render_data->directional_light_soft_shadows, rp_uniform_set, get_debug_draw_mode() == RSE::VIEWPORT_DEBUG_DRAW_WIREFRAME, Vector2(), p_render_data->scene_data->lod_distance_multiplier, p_render_data->scene_data->screen_mesh_lod_threshold, p_render_data->scene_data->view_count, 0, base_specialization, !is_reflection_probe);
		// The color's alpha is the reactive mask of every temporal upscaler but DLSS (apply_alpha_multiplier above): the
		// materials with render_mode reactive_mask_disabled stay out of it.
		render_list_params.no_reactive_alpha = using_motion_pass && scale_type != SCALE_3D_DLSS;
		render_list_params.exclude_after_upscaler = after_temporal_resolve_surfaces;
		render_list_params.rt_shadow_texture_uniform_set = rt_shadow_texture_set;
		render_list_params.buffer_dependencies = rt_shadow_buffer_dependencies;
		if (after_temporal_resolve_surfaces) {
			after_temporal_resolve.params = render_list_params;
		}
		_render_list_with_draw_list(&render_list_params, alpha_framebuffer, RD::DRAW_DEFAULT_ALL, Vector<Color>(), 0.0f, 0u, p_render_data->render_region);

		if (rb_data.is_valid() && (color_pass_flags & COLOR_PASS_FLAG_MOTION_VECTORS)) {
			// render_mode transparent_motion_vectors: those materials' motion vectors over what the opaque passes wrote, as
			// Unity HDRP's transparent motion vectors and Unreal's translucent velocity pass do.
			RenderListParameters motion_params = render_list_params;
			motion_params.color_pass_flags = transparent_color_pass_flags | COLOR_PASS_FLAG_MOTION_VECTORS;
			_render_transparent_motion_vectors(motion_params, 0, render_list[RENDER_LIST_ALPHA].elements.size(), rb_data, p_render_data->render_region);
		}
	}

	RD::get_singleton()->draw_command_end_label();

	if (scene_state.oit_pass_available && rb_data.is_valid() && render_list[RENDER_LIST_OIT].elements.size() > 0) {
		RENDER_TIMESTAMP("Render OIT Pass");
		RD::get_singleton()->draw_command_begin_label("Render OIT Pass");

		RID oit_rp_uniform_set = _setup_render_pass_uniform_set(RENDER_LIST_OIT, p_render_data, is_multiview, radiance_texture, samplers, transparent_pass_uniform_buffer_index, true);
		uint32_t oit_color_pass_flags = COLOR_PASS_FLAG_TRANSPARENT | COLOR_PASS_FLAG_OIT;
		RID oit_framebuffer = rb_data->get_oit_fb();
		RenderListParameters oit_list_params(render_list[RENDER_LIST_OIT].elements.ptr(), render_list[RENDER_LIST_OIT].element_info.ptr(), render_list[RENDER_LIST_OIT].elements.size(), reverse_cull, PASS_MODE_COLOR, oit_color_pass_flags, false, p_render_data->directional_light_soft_shadows, oit_rp_uniform_set, get_debug_draw_mode() == RSE::VIEWPORT_DEBUG_DRAW_WIREFRAME, Vector2(), p_render_data->scene_data->lod_distance_multiplier, p_render_data->scene_data->screen_mesh_lod_threshold, 1, 0, base_specialization);

		// accum clears to 0, revealage to 1.
		Vector<Color> oit_clear;
		oit_clear.push_back(Color(0, 0, 0, 0));
		oit_clear.push_back(Color(1, 1, 1, 1));
		_render_list_with_draw_list(&oit_list_params, oit_framebuffer, RD::DrawFlags(RD::DRAW_CLEAR_COLOR_0 | RD::DRAW_CLEAR_COLOR_1), oit_clear, 0.0f, 0u, p_render_data->render_region);

		_composite_oit(rb_data);

		RD::get_singleton()->draw_command_end_label();
	}

	if (rb_data.is_valid() && use_msaa) {
		RENDER_TIMESTAMP("> Resolve MSAA (Post-Transparent)");
		RD::get_singleton()->draw_command_begin_label("Resolve MSAA (Post-Transparent)");

		bool compositor_needs_resolved_depth = _compositor_effects_has_flag(p_render_data, RSE::COMPOSITOR_EFFECT_FLAG_ACCESS_RESOLVED_DEPTH, RSE::CompositorEffectCallbackType::COMPOSITOR_EFFECT_CALLBACK_TYPE_POST_TRANSPARENT);
		bool using_dof = RSG::camera_attributes->camera_attributes_uses_dof(p_render_data->camera_attributes);
		// AMD FSR frame generation and ShadowWatch (watch_screen() below) read the depth too.
		bool resolve_transparent_depth = (using_taa || using_upscaling || using_dof || ce_needs_motion_vectors || using_debug_mvs || compositor_needs_resolved_depth || feeds_fsr_frame_generation || shadow_watch != nullptr);
		bool resolve_velocity_buffer = (using_taa || using_upscaling || ce_needs_motion_vectors || using_debug_mvs || feeds_fsr_frame_generation) && rb->has_velocity_buffer(true);

		RENDER_TIMESTAMP("Resolve Color");
		for (uint32_t v = 0; v < rb->get_view_count(); v++) {
			RD::get_singleton()->texture_resolve_multisample(rb->get_color_msaa(v), rb->get_internal_texture(v));
		}
		// Both at once, from each pixel's sample nearest to the camera: the average of a moving edge's vectors and of (-1, -1) is
		// neither, a motion across the screen. Not into a velocity texture given from outside without storage usage (OpenXR).
		const bool resolve_depth_velocity = resolve_velocity_buffer && resolve_transparent_depth && (RD::get_singleton()->texture_get_format(rb->get_velocity_buffer(false, 0)).usage_bits & RD::TEXTURE_USAGE_STORAGE_BIT);
		if (resolve_depth_velocity) {
			RENDER_TIMESTAMP("Resolve Depth and Velocity");
			for (uint32_t v = 0; v < rb->get_view_count(); v++) {
				resolve_effects->resolve_depth_velocity(rb->get_depth_msaa(v), rb->get_velocity_buffer(true, v), rb->get_depth_texture(v), rb->get_velocity_buffer(false, v), rb->get_internal_size(), texture_multisamples[msaa]);
			}
		}
		if (resolve_transparent_depth && !resolve_depth_velocity) {
			RENDER_TIMESTAMP("Resolve Depth");
			for (uint32_t v = 0; v < rb->get_view_count(); v++) {
				resolve_effects->resolve_depth(rb->get_depth_msaa(v), rb->get_depth_texture(v), rb->get_internal_size(), texture_multisamples[msaa]);
			}
		}
		if (resolve_velocity_buffer && !resolve_depth_velocity) {
			RENDER_TIMESTAMP("Resolve Velocity Buffer");
			for (uint32_t v = 0; v < rb->get_view_count(); v++) {
				RD::get_singleton()->texture_resolve_multisample(rb->get_velocity_buffer(true, v), rb->get_velocity_buffer(false, v));
			}
		}

		RENDER_TIMESTAMP("< Resolve MSAA (Post-Transparent)");
		RD::get_singleton()->draw_command_end_label();
	}

	if (shadow_watch) {
		shadow_watch->watch_screen(p_render_data, rb->get_depth_texture(), rb->get_internal_texture());
	}

	RD::get_singleton()->draw_command_begin_label("Copy Framebuffer for SSIL/SSR");
	if (using_ssil || using_ssr) {
		RENDER_TIMESTAMP("Copy Final Framebuffer (SSIL/SSR)");
		_copy_framebuffer_to_ss_effects(rb, using_ssil, using_ssr);
	}
	RD::get_singleton()->draw_command_end_label();

	// Without an upscaler, the background's motion, for the compositor effects, TAA and frame generation.
	const bool decode_motion_vectors = rb_data.is_valid() && !using_motion_pass && (color_pass_flags & COLOR_PASS_FLAG_MOTION_VECTORS);
	if (decode_motion_vectors) {
		for (uint32_t v = 0; v < rb->get_view_count(); v++) {
			_decode_motion_vectors(p_render_data, rb->get_depth_texture(v), v);
		}
	}

	{
		RENDER_TIMESTAMP("Process Post Transparent Compositor Effects");
		_process_compositor_effects(RSE::COMPOSITOR_EFFECT_CALLBACK_TYPE_POST_TRANSPARENT, p_render_data);
	}

	if (rb_data.is_valid() && (using_upscaling || using_taa)) {
		_render_3d_upscaling(p_render_data, scale_type, using_taa, time_step, DLSSRRGuideBuffers(), false);
	}

	if (scale_type != SCALE_3D_DLSS) {
		if (feeds_fsr_frame_generation) {
			_prepare_fsr_frame_generation(p_render_data, time_step, decode_motion_vectors || scale_type == SCALE_3D_FSR2 || (scale_type == SCALE_3D_FSR3 && rb->get_upscaler_ready()));
		} else if (!is_reflection_probe && RendererRD::FSRFrameGenerationEffect::is_source(rb->get_render_target())) {
			RendererRD::FSRFrameGenerationEffect::stop();
		}
	}

	if (rb_data.is_valid()) {
		_debug_draw_cluster(rb);

		RENDER_TIMESTAMP("Tonemap");

		_render_buffers_post_process_and_tonemap(p_render_data);
	}

	if (rb_data.is_valid()) {
		_render_buffers_debug_draw(p_render_data);

		if (get_debug_draw_mode() == RSE::VIEWPORT_DEBUG_DRAW_SDFGI && rb->has_custom_data(RB_SCOPE_SDFGI)) {
			Ref<RendererRD::GI::SDFGI> sdfgi = rb->get_custom_data(RB_SCOPE_SDFGI);
			Vector<RID> view_rids;

			// SDFGI renders at internal resolution, need to check if our debug correctly supports outputting upscaled.
			Size2i size = rb->get_internal_size();
			RID source_texture = rb->get_internal_texture();
			for (uint32_t v = 0; v < rb->get_view_count(); v++) {
				view_rids.push_back(rb->get_internal_texture(v));
			}

			sdfgi->debug_draw(p_render_data->scene_data->view_count, p_render_data->scene_data->view_projection, p_render_data->scene_data->cam_transform, size.x, size.y, rb->get_render_target(), source_texture, view_rids);
		}
	}
}

void RenderForwardClustered::_render_buffers_debug_draw(const RenderDataRD *p_render_data) {
	RendererRD::TextureStorage *texture_storage = RendererRD::TextureStorage::get_singleton();

	Ref<RenderSceneBuffersRD> rb = p_render_data->render_buffers;
	ERR_FAIL_COND(rb.is_null());

	Ref<RenderBufferDataForwardClustered> rb_data = rb->get_custom_data(RB_SCOPE_FORWARD_CLUSTERED);
	ERR_FAIL_COND(rb_data.is_null());

	RendererSceneRenderRD::_render_buffers_debug_draw(p_render_data);

	RID render_target = rb->get_render_target();

	if (get_debug_draw_mode() == RSE::VIEWPORT_DEBUG_DRAW_SSAO && rb->has_texture(RB_SCOPE_SSAO, RB_FINAL)) {
		RID final = rb->get_texture_slice(RB_SCOPE_SSAO, RB_FINAL, 0, 0);
		Size2i rtsize = texture_storage->render_target_get_size(render_target);
		copy_effects->copy_to_fb_rect(final, texture_storage->render_target_get_rd_framebuffer(render_target), Rect2(Vector2(), rtsize), false, true);
	}

	if (get_debug_draw_mode() == RSE::VIEWPORT_DEBUG_DRAW_SSIL && rb->has_texture(RB_SCOPE_SSIL, RB_FINAL)) {
		RID final = rb->get_texture_slice(RB_SCOPE_SSIL, RB_FINAL, 0, 0);
		Size2i rtsize = texture_storage->render_target_get_size(render_target);
		copy_effects->copy_to_fb_rect(final, texture_storage->render_target_get_rd_framebuffer(render_target), Rect2(Vector2(), rtsize), false, false);
	}

	if (get_debug_draw_mode() == RSE::VIEWPORT_DEBUG_DRAW_GI_BUFFER && rb->has_texture(RB_SCOPE_GI, RB_TEX_AMBIENT)) {
		Size2i rtsize = texture_storage->render_target_get_size(render_target);
		RID ambient_texture = rb->get_texture(RB_SCOPE_GI, RB_TEX_AMBIENT);
		RID reflection_texture = rb->get_texture(RB_SCOPE_GI, RB_TEX_REFLECTION);
		copy_effects->copy_to_fb_rect(ambient_texture, texture_storage->render_target_get_rd_framebuffer(render_target), Rect2(Vector2(), rtsize), false, false, false, true, reflection_texture, rb->get_view_count() > 1);
	}
}

void RenderForwardClustered::_render_shadow_pass(RID p_light, RID p_shadow_atlas, int p_pass, const PagedArray<RenderGeometryInstance *> &p_instances, float p_lod_distance_multiplier, float p_screen_mesh_lod_threshold, bool p_open_pass, bool p_close_pass, bool p_clear_region, RenderingServerTypes::RenderInfo *p_render_info, const Size2i &p_viewport_size, const Transform3D &p_main_cam_transform, RendererLightStorage::ShadowStaticCache p_static_cache) {
	RendererRD::LightStorage *light_storage = RendererRD::LightStorage::get_singleton();

	ERR_FAIL_COND(!light_storage->owns_light_instance(p_light));

	RID base = light_storage->light_instance_get_base_light(p_light);

	Rect2i atlas_rect;
	uint32_t atlas_size = 1;
	RID atlas_fb;

	bool reverse_cull_face = light_storage->light_get_reverse_cull_face_mode(base);
	bool using_dual_paraboloid = false;
	bool using_dual_paraboloid_flip = false;
	Vector2i dual_paraboloid_offset;
	RID render_fb;
	RID render_texture;
	float zfar;

	bool use_pancake = false;
	bool render_cubemap = false;
	bool finalize_cubemap = false;
	bool cube_layered = false;

	bool flip_y = false;

	Projection light_projection;
	Transform3D light_transform;
	Transform3D main_cam_transform = p_main_cam_transform;

	if (light_storage->light_get_type(base) == RSE::LIGHT_DIRECTIONAL) {
		//set pssm stuff
		uint64_t last_scene_shadow_pass = light_storage->light_instance_get_shadow_pass(p_light);
		if (last_scene_shadow_pass != get_scene_pass()) {
			light_storage->light_instance_set_directional_rect(p_light, light_storage->get_directional_shadow_rect());
			light_storage->directional_shadow_increase_current_light();
			light_storage->light_instance_set_shadow_pass(p_light, get_scene_pass());
		}

		use_pancake = light_storage->light_get_param(base, RSE::LIGHT_PARAM_SHADOW_PANCAKE_SIZE) > 0;
		light_projection = light_storage->light_instance_get_shadow_camera(p_light, p_pass);
		light_transform = light_storage->light_instance_get_shadow_transform(p_light, p_pass);

		atlas_rect = light_storage->light_instance_get_directional_rect(p_light);

		if (light_storage->light_directional_get_shadow_mode(base) == RSE::LIGHT_DIRECTIONAL_SHADOW_PARALLEL_4_SPLITS) {
			atlas_rect.size.width /= 2;
			atlas_rect.size.height /= 2;

			if (p_pass == 1) {
				atlas_rect.position.x += atlas_rect.size.width;
			} else if (p_pass == 2) {
				atlas_rect.position.y += atlas_rect.size.height;
			} else if (p_pass == 3) {
				atlas_rect.position += atlas_rect.size;
			}
		} else if (light_storage->light_directional_get_shadow_mode(base) == RSE::LIGHT_DIRECTIONAL_SHADOW_PARALLEL_2_SPLITS) {
			atlas_rect.size.height /= 2;

			if (p_pass == 0) {
			} else {
				atlas_rect.position.y += atlas_rect.size.height;
			}
		}

		float directional_shadow_size = light_storage->directional_shadow_get_size();
		Rect2 atlas_rect_norm = atlas_rect;
		atlas_rect_norm.position /= directional_shadow_size;
		atlas_rect_norm.size /= directional_shadow_size;
		light_storage->light_instance_set_directional_shadow_atlas_rect(p_light, p_pass, atlas_rect_norm);

		zfar = RSG::light_storage->light_get_param(base, RSE::LIGHT_PARAM_RANGE);

		render_fb = light_storage->direction_shadow_get_fb();
		render_texture = RID();
		flip_y = true;

	} else {
		//set from shadow atlas

		ERR_FAIL_COND(!light_storage->owns_shadow_atlas(p_shadow_atlas));
		ERR_FAIL_COND(!light_storage->shadow_atlas_owns_light_instance(p_shadow_atlas, p_light));

		RSG::light_storage->shadow_atlas_update(p_shadow_atlas);

		uint32_t key = light_storage->shadow_atlas_get_light_instance_key(p_shadow_atlas, p_light);

		uint32_t quadrant = (key >> RendererRD::LightStorage::QUADRANT_SHIFT) & 0x3;
		uint32_t shadow = key & RendererRD::LightStorage::SHADOW_INDEX_MASK;
		uint32_t subdivision = light_storage->shadow_atlas_get_quadrant_subdivision(p_shadow_atlas, quadrant);

		ERR_FAIL_INDEX((int)shadow, light_storage->shadow_atlas_get_quadrant_shadow_size(p_shadow_atlas, quadrant));

		uint32_t shadow_atlas_size = light_storage->shadow_atlas_get_size(p_shadow_atlas);
		uint32_t quadrant_size = shadow_atlas_size >> 1;

		atlas_rect.position.x = (quadrant & 1) * quadrant_size;
		atlas_rect.position.y = (quadrant >> 1) * quadrant_size;

		uint32_t shadow_size = (quadrant_size / subdivision);
		atlas_rect.position.x += (shadow % subdivision) * shadow_size;
		atlas_rect.position.y += (shadow / subdivision) * shadow_size;

		atlas_rect.size.width = shadow_size;
		atlas_rect.size.height = shadow_size;

		zfar = light_storage->light_get_param(base, RSE::LIGHT_PARAM_RANGE);

		if (light_storage->light_get_type(base) == RSE::LIGHT_OMNI) {
			bool wrap = (shadow + 1) % subdivision == 0;
			dual_paraboloid_offset = wrap ? Vector2i(1 - subdivision, 1) : Vector2i(1, 0);

			if (light_storage->light_omni_get_shadow_mode(base) == RSE::LIGHT_OMNI_SHADOW_CUBE) {
				render_texture = light_storage->get_cubemap(shadow_size / 2);
				render_cubemap = true;
				atlas_fb = light_storage->shadow_atlas_get_fb(p_shadow_atlas);
				atlas_size = shadow_atlas_size;

				if (p_pass == CUBE_SHADOW_ALL_FACES) {
					// The faces share face 0's projection; the vertex shader rotates the light's own view to each face.
					// Face 0 is light_transform * looking_at(+X, -Y), an axis permutation: undoing it is exact.
					render_fb = light_storage->get_cubemap_layered_fb(shadow_size / 2);
					light_projection = light_storage->light_instance_get_shadow_camera(p_light, 0);
					light_transform = light_storage->light_instance_get_shadow_transform(p_light, 0) * Transform3D().looking_at(Vector3(1, 0, 0), Vector3(0, -1, 0)).affine_inverse();
					cube_layered = true;
					finalize_cubemap = true;
					if (p_static_cache == RendererLightStorage::SHADOW_STATIC_CACHE_STORE) {
						// Kept in the light's own cubemap; its LOAD pass follows and fills the atlas.
						render_fb = light_storage->shadow_static_cache_get_layered_fb(p_shadow_atlas, p_light);
						ERR_FAIL_COND(render_fb.is_null());
						finalize_cubemap = false;
						main_cam_transform.origin = light_storage->shadow_static_cache_get_lod_origin(p_shadow_atlas, p_light);
						light_storage->shadow_static_cache_set_stored(p_shadow_atlas, p_light);
					}
					if (!cube_shadow_batching) {
						_render_shadow_begin();
					}
				} else {
					render_fb = light_storage->get_cubemap_fb(shadow_size / 2, p_pass);
					light_projection = light_storage->light_instance_get_shadow_camera(p_light, p_pass);
					light_transform = light_storage->light_instance_get_shadow_transform(p_light, p_pass);
					finalize_cubemap = p_pass == 5;

					if (p_pass == 0) {
						_render_shadow_begin();
					}
				}

			} else {
				atlas_rect.position.x += 1;
				atlas_rect.position.y += 1;
				atlas_rect.size.x -= 2;
				atlas_rect.size.y -= 2;

				atlas_rect.position += p_pass * atlas_rect.size * dual_paraboloid_offset;

				light_projection = light_storage->light_instance_get_shadow_camera(p_light, 0);
				light_transform = light_storage->light_instance_get_shadow_transform(p_light, 0);

				using_dual_paraboloid = true;
				using_dual_paraboloid_flip = p_pass == 1;
				render_fb = light_storage->shadow_atlas_get_fb(p_shadow_atlas);
				flip_y = true;
			}

		} else if (light_storage->light_get_type(base) == RSE::LIGHT_SPOT) {
			light_projection = light_storage->light_instance_get_shadow_camera(p_light, 0);
			light_transform = light_storage->light_instance_get_shadow_transform(p_light, 0);

			render_fb = light_storage->shadow_atlas_get_fb(p_shadow_atlas);

			flip_y = true;
		} else if (light_storage->light_get_type(base) == RSE::LIGHT_AREA) {
			Vector2 area_size = light_storage->light_area_get_size(base);

			zfar = light_storage->light_get_param(base, RSE::LIGHT_PARAM_RANGE) + area_size.length() / 2.0;

			light_transform = light_storage->light_instance_get_shadow_transform(p_light, 0);

			light_projection = light_storage->light_instance_get_shadow_camera(p_light, 0);

			render_fb = light_storage->shadow_atlas_get_fb(p_shadow_atlas);

			flip_y = true;

			using_dual_paraboloid = true;
		}
	}

	shadow_append_list_key = hash_murmur3_one_64(p_light.get_id(), uint32_t(p_pass));
	if (p_static_cache == RendererLightStorage::SHADOW_STATIC_CACHE_STORE) {
		shadow_append_list_key = ~shadow_append_list_key; // Another list than the one its light draws at each redraw.
	}
	if (list_stability.enabled) {
		const RSE::LightType light_type = light_storage->light_get_type(base);
		shadow_append_stability_category = light_type == RSE::LIGHT_DIRECTIONAL ? LIST_STABILITY_SHADOW_DIRECTIONAL : (light_type == RSE::LIGHT_OMNI ? LIST_STABILITY_SHADOW_OMNI : LIST_STABILITY_SHADOW_SPOT);
	}

	if (render_cubemap) {
		//rendering to cubemap
		_render_shadow_append(render_fb, p_instances, light_projection, light_transform, zfar, 0, 0, reverse_cull_face, false, false, use_pancake, p_lod_distance_multiplier, p_screen_mesh_lod_threshold, Rect2(), false, true, true, true, p_render_info, p_viewport_size, main_cam_transform, cube_layered);
		if (p_static_cache == RendererLightStorage::SHADOW_STATIC_CACHE_LOAD) {
			SceneState::ShadowPass &shadow_pass = scene_state.shadow_passes[scene_state.shadow_passes.size() - 1];
			shadow_pass.static_cubemap = light_storage->shadow_static_cache_get_cubemap(p_shadow_atlas, p_light);
			shadow_pass.clear_depth = false;
		}
		if (finalize_cubemap) {
			// Copied into the atlas by _render_shadow_end(), right after the last face's draw list.
			CubeShadowCopy copy;
			copy.light = p_light;
			copy.cubemap = render_texture;
			copy.atlas_fb = atlas_fb;
			copy.atlas_rect = atlas_rect;
			copy.atlas_size = atlas_size;
			copy.dual_paraboloid_offset = dual_paraboloid_offset;
			copy.z_near = light_projection.get_z_near();
			copy.z_far = zfar;
			scene_state.shadow_passes[scene_state.shadow_passes.size() - 1].cube_copy = int32_t(cube_shadow_copies.size());
			cube_shadow_copies.push_back(copy);

			if (!cube_shadow_batching) {
				_render_shadow_process();
				_render_shadow_end();
			}
		}

	} else {
		//render shadow
		_render_shadow_append(render_fb, p_instances, light_projection, light_transform, zfar, 0, 0, reverse_cull_face, using_dual_paraboloid, using_dual_paraboloid_flip, use_pancake, p_lod_distance_multiplier, p_screen_mesh_lod_threshold, atlas_rect, flip_y, p_clear_region, p_open_pass, p_close_pass, p_render_info, p_viewport_size, p_main_cam_transform);
	}
}

bool RenderForwardClustered::_render_shadow_cube_gather(const RenderDataRD *p_render_data, uint32_t p_first) {
	// The culler gives a cube light's faces as 6 consecutive entries, passes 0 to 5.
	const LocalVector<int> &cube_shadows = p_render_data->cube_shadows;
	if (p_first + 6 > cube_shadows.size()) {
		return false;
	}
	const RID light = p_render_data->render_shadows[cube_shadows[p_first]].light;
	for (uint32_t face = 0; face < 6; face++) {
		const RendererSceneRender::RenderShadowData &shadow = p_render_data->render_shadows[cube_shadows[p_first + face]];
		if (shadow.light != light || shadow.pass != int(face)) {
			return false;
		}
	}

	cube_shadow_instances.clear();
	for (uint32_t face = 0; face < 6; face++) {
		const PagedArray<RenderGeometryInstance *> &instances = p_render_data->render_shadows[cube_shadows[p_first + face]].instances;
		for (uint64_t i = 0; i < instances.size(); i++) {
			GeometryInstanceForwardClustered *inst = static_cast<GeometryInstanceForwardClustered *>(instances[i]);
			if (inst->cube_face_mask == 0) {
				cube_shadow_instances.push_back(instances[i]);
			}
			inst->cube_face_mask |= uint8_t(1u << face);
		}
	}
	return true;
}

void RenderForwardClustered::_render_shadow_cube_release() {
	for (uint64_t i = 0; i < cube_shadow_instances.size(); i++) {
		static_cast<GeometryInstanceForwardClustered *>(cube_shadow_instances[i])->cube_face_mask = 0;
	}
	cube_shadow_instances.clear();
}

void RenderForwardClustered::_render_shadow_begin() {
	scene_state.shadow_passes.clear();
	cube_shadow_copies.clear();
	RD::get_singleton()->draw_command_begin_label("Shadow Setup");
	_update_render_base_uniform_set();

	render_list[RENDER_LIST_SECONDARY].clear();
	// No need to reset scene_state.curr_gpu_ptr or scene_state.instance_buffer[RENDER_LIST_SECONDARY]
	// because _fill_instance_data will do that if it detects p_offset == 0u.

	shadow_elements.clear();
	shadow_build_deferred = shadow_build_parallel && list_build_min_instances > 0 && list_build_max_threads > 1;
}

void RenderForwardClustered::_render_shadow_append(RID p_framebuffer, const PagedArray<RenderGeometryInstance *> &p_instances, const Projection &p_projection, const Transform3D &p_transform, float p_zfar, float p_bias, float p_normal_bias, bool p_reverse_cull_face, bool p_use_dp, bool p_use_dp_flip, bool p_use_pancake, float p_lod_distance_multiplier, float p_screen_mesh_lod_threshold, const Rect2i &p_rect, bool p_flip_y, bool p_clear_region, bool p_begin, bool p_end, RenderingServerTypes::RenderInfo *p_render_info, const Size2i &p_viewport_size, const Transform3D &p_main_cam_transform, bool p_cube_layered) {
	SceneState::ShadowPass shadow_pass;

	RenderSceneDataRD scene_data;
	scene_data.flip_y = !p_flip_y; // Q: Why is this inverted? Do we assume flip in shadow logic?
	scene_data.cam_projection = p_projection;
	scene_data.cam_transform = p_transform;
	scene_data.view_projection[0] = p_projection;
	scene_data.z_far = p_zfar;
	scene_data.z_near = 0.0;
	scene_data.lod_distance_multiplier = p_lod_distance_multiplier;
	scene_data.dual_paraboloid_side = p_use_dp_flip ? -1 : 1;
	scene_data.opaque_prepass_threshold = 0.1f;
	scene_data.time = time;
	scene_data.time_step = time_step;
	scene_data.main_cam_transform = p_main_cam_transform;
	scene_data.shadow_pass = true;

	RenderDataRD render_data;
	render_data.scene_data = &scene_data;
	render_data.cluster_size = 1;
	render_data.cluster_max_elements = 32;
	render_data.instances = &p_instances;
	render_data.render_info = p_render_info;

	Size2i screen_size = RD::get_singleton()->framebuffer_get_size(p_framebuffer);
	Size2i viewport_size = p_rect.size;
	if (viewport_size == Size2()) {
		viewport_size = screen_size;
	}
	uint32_t uniform_buffer_index = _setup_environment(&render_data, true, screen_size, viewport_size, Color(), false, false, p_use_pancake);

	if (get_debug_draw_mode() == RSE::VIEWPORT_DEBUG_DRAW_DISABLE_LOD) {
		scene_data.screen_mesh_lod_threshold = 0.0;
	} else {
		scene_data.screen_mesh_lod_threshold = p_screen_mesh_lod_threshold;
	}

	PassMode pass_mode = p_cube_layered ? PASS_MODE_SHADOW_CUBE : (p_use_dp ? PASS_MODE_SHADOW_DP : PASS_MODE_SHADOW);

	uint32_t render_list_from = render_list[RENDER_LIST_SECONDARY].elements.size();
	_fill_render_list(RENDER_LIST_SECONDARY, &render_data, pass_mode, false, false, false, true);
	uint32_t render_list_size = render_list[RENDER_LIST_SECONDARY].elements.size() - render_list_from;
	int *shadow_render_info = p_render_info ? p_render_info->info[RSE::VIEWPORT_RENDER_INFO_TYPE_SHADOW] : (int *)nullptr;
	const uint64_t shadow_begin_usec = render_list_split_stats.enabled ? OS::get_singleton()->get_ticks_usec() : 0;
	if (shadow_build_deferred) {
		shadow_elements.resize(render_list_from + render_list_size);
		for (uint32_t i = render_list_from; i < render_list_from + render_list_size; i++) {
			GeometryInstanceSurfaceDataCache *surface = render_list[RENDER_LIST_SECONDARY].elements[i];
			const GeometryInstanceForwardClustered *inst = surface->owner;
			shadow_elements[i] = { surface->sort.sort_key1, surface->sort.sort_key2, surface, inst->flags_cache, inst->gi_offset_cache, inst->cube_face_mask, surface->multimesh_range };
		}
		if (shadow_render_info) {
			shadow_render_info[RSE::VIEWPORT_RENDER_INFO_OBJECTS_IN_FRAME] += render_list_size;
		}
		if (render_list_split_stats.enabled) {
			render_list_split_stats.shadow_copy_usec += OS::get_singleton()->get_ticks_usec() - shadow_begin_usec;
		}
	} else {
		render_list[RENDER_LIST_SECONDARY].sort_by_key_range(render_list_from, render_list_size);
		_fill_instance_data(RENDER_LIST_SECONDARY, shadow_render_info, render_list_from, render_list_size, false);
	}
	if (render_list_split_stats.enabled) {
		render_list_split_stats.shadow_usec += OS::get_singleton()->get_ticks_usec() - shadow_begin_usec;
	}

	{
		//regular forward for now
		bool flip_cull = p_use_dp_flip;
		if (p_flip_y) {
			flip_cull = !flip_cull;
		}

		if (p_reverse_cull_face) {
			flip_cull = !flip_cull;
		}

		shadow_pass.element_from = render_list_from;
		shadow_pass.element_count = render_list_size;
		shadow_pass.flip_cull = flip_cull;
		shadow_pass.pass_mode = pass_mode;

		shadow_pass.rp_uniform_set = RID(); //will be filled later when instance buffer is complete
		shadow_pass.screen_mesh_lod_threshold = scene_data.screen_mesh_lod_threshold;
		shadow_pass.lod_distance_multiplier = scene_data.lod_distance_multiplier;

		shadow_pass.framebuffer = p_framebuffer;
		shadow_pass.clear_depth = p_begin || p_clear_region;
		shadow_pass.rect = p_rect;

		shadow_pass.uniform_buffer_index = uniform_buffer_index;
		shadow_pass.render_info = shadow_render_info;
		shadow_pass.list_key = shadow_append_list_key;
		shadow_pass.stability_category = shadow_append_stability_category;

		scene_state.shadow_passes.push_back(shadow_pass);
	}
}

void RenderForwardClustered::_render_shadow_build() {
	_instance_slots_flush();
	RenderList *rl = &render_list[RENDER_LIST_SECONDARY];
	const uint32_t element_total = rl->elements.size();
	const uint32_t pass_count = scene_state.shadow_passes.size();
	if (element_total == 0u || pass_count == 0u) {
		return;
	}

	const uint64_t begin_usec = render_list_split_stats.enabled ? OS::get_singleton()->get_ticks_usec() : 0;
	uint64_t step_usec = begin_usec;
	uint64_t statistics_usec = 0; // list_stability's own time, left out.
	// Adds the time since the previous step to r_usec when the statistics are on.
	auto step_done = [&](uint64_t &r_usec) {
		if (render_list_split_stats.enabled) {
			const uint64_t now = OS::get_singleton()->get_ticks_usec();
			r_usec += now - step_usec;
			step_usec = now;
		}
	};
	const bool parallel = element_total >= list_build_min_instances;
	rl->element_info.resize(element_total);
	// As _fill_instance_data() does for the first pass (offset 0): a new buffer for this frame, mapped if needed.
	scene_state.grow_instance_buffer(RENDER_LIST_SECONDARY, element_total, false);
	if (!scene_state.curr_gpu_ptr[RENDER_LIST_SECONDARY]) {
		scene_state.curr_gpu_ptr[RENDER_LIST_SECONDARY] = reinterpret_cast<SceneState::ElementData *>(scene_state.instance_buffer[RENDER_LIST_SECONDARY].map_raw_for_upload(0u));
	}

	// Sort: each pass is a run, a large one is cut in runs merged afterwards. Equal keys may then come out in another
	// order than one sort would give, which only changes which identical surface is drawn first in a depth-only pass.
	shadow_sort_runs.clear();
	sort_reuse.shadow_pass_reused.resize(pass_count);
	for (uint32_t i = 0; i < pass_count; i++) {
		const SceneState::ShadowPass &shadow_pass = scene_state.shadow_passes[i];
		sort_reuse.shadow_pass_reused[i] = sort_reuse.enabled ? _sort_reuse_apply(shadow_pass.list_key, shadow_elements.ptr() + shadow_pass.element_from, shadow_pass.element_count, false, sort_reuse.shadow_scratch, sort_reuse.shadow_fresh) : SORT_REUSE_NONE;
	}
	step_done(render_list_split_stats.shadow_check_usec);
	bool merges = false;
	for (uint32_t pass = 0; pass < pass_count; pass++) {
		const SceneState::ShadowPass &shadow_pass = scene_state.shadow_passes[pass];
		if (sort_reuse.shadow_pass_reused[pass]) {
			continue;
		}
		const uint32_t cuts = parallel ? CLAMP(shadow_pass.element_count / 1024u, 1u, list_build_max_threads) : 1u;
		merges = merges || cuts > 1;
		for (uint32_t i = 0; i < cuts; i++) {
			const uint32_t from = uint32_t(uint64_t(shadow_pass.element_count) * i / cuts);
			const uint32_t to = uint32_t(uint64_t(shadow_pass.element_count) * (i + 1) / cuts);
			shadow_sort_runs.push_back({ shadow_pass.element_from + from, to - from });
		}
	}
	if (parallel && shadow_sort_runs.size() > 1) {
		SortArray<ShadowSortRun, ShadowSortRunLarger> run_sorter;
		run_sorter.sort(shadow_sort_runs.ptr(), shadow_sort_runs.size());
		_parallel_run(shadow_sort_runs.size(), list_build_max_threads, &RenderForwardClustered::_render_shadow_sort_part);
	} else {
		for (uint32_t i = 0; i < shadow_sort_runs.size(); i++) {
			_render_shadow_sort_part(i);
		}
	}

	if (merges && shadow_build_merge) {
		// Runs of the same pass are contiguous after sorting them back by position.
		struct RunByPosition {
			_FORCE_INLINE_ bool operator()(const ShadowSortRun &A, const ShadowSortRun &B) const { return A.from < B.from; }
		};
		SortArray<ShadowSortRun, RunByPosition> position_sorter;
		position_sorter.sort(shadow_sort_runs.ptr(), shadow_sort_runs.size());
		const ShadowElementByKey less;
		uint32_t run = 0;
		for (const SceneState::ShadowPass &shadow_pass : scene_state.shadow_passes) {
			uint32_t first_run = run;
			while (run < shadow_sort_runs.size() && shadow_sort_runs[run].from < shadow_pass.element_from + shadow_pass.element_count) {
				run++;
			}
			const uint32_t run_count = run - first_run;
			if (run_count < 2) {
				continue;
			}
			// k-way merge, ties to the earlier run.
			uint32_t heads[16];
			uint32_t ends[16];
			ERR_CONTINUE(run_count > 16);
			for (uint32_t i = 0; i < run_count; i++) {
				heads[i] = shadow_sort_runs[first_run + i].from;
				ends[i] = heads[i] + shadow_sort_runs[first_run + i].count;
			}
			shadow_merge_buffer.resize(shadow_pass.element_count);
			for (uint32_t out = 0; out < shadow_pass.element_count; out++) {
				int best = -1;
				for (uint32_t i = 0; i < run_count; i++) {
					if (heads[i] < ends[i] && (best < 0 || less(shadow_elements[heads[i]], shadow_elements[heads[best]]))) {
						best = int(i);
					}
				}
				shadow_merge_buffer[out] = shadow_elements[heads[best]++];
			}
			memcpy(shadow_elements.ptr() + shadow_pass.element_from, shadow_merge_buffer.ptr(), sizeof(ShadowElement) * shadow_pass.element_count);
		}
	}

	step_done(render_list_split_stats.shadow_sort_usec);
	for (uint32_t i = 0; i < pass_count; i++) {
		const SceneState::ShadowPass &shadow_pass = scene_state.shadow_passes[i];
		const ShadowElement *elements = shadow_elements.ptr() + shadow_pass.element_from;
		if (sort_reuse.enabled && sort_reuse.shadow_pass_reused[i] != SORT_REUSE_WHOLE) {
			_sort_reuse_store(shadow_pass.list_key, elements, shadow_pass.element_count, false);
		}
#ifdef DEBUG_ENABLED
		if (sort_reuse.shadow_pass_reused[i] && unlikely(sort_reuse.check)) {
			_sort_reuse_verify<ShadowElement, ShadowElementByKey>(elements, shadow_pass.element_count, "shadow pass");
		}
#endif
		if (render_list_split_stats.enabled && shadow_pass.element_count > 0u) {
			render_list_split_stats.sorted_shadow_passes++;
			render_list_split_stats.reused_shadow_passes += sort_reuse.shadow_pass_reused[i] == SORT_REUSE_WHOLE ? 1 : 0;
			render_list_split_stats.merged_shadow_passes += sort_reuse.shadow_pass_reused[i] == SORT_REUSE_MERGED ? 1 : 0;
		}
	}

	step_done(render_list_split_stats.shadow_store_usec);

	if (list_stability.enabled) {
		for (const SceneState::ShadowPass &shadow_pass : scene_state.shadow_passes) {
			list_stability.current.resize(shadow_pass.element_count);
			for (uint32_t i = 0; i < shadow_pass.element_count; i++) {
				const ShadowElement &element = shadow_elements[shadow_pass.element_from + i];
				const Transform3D &transform = element.surface->owner->transform;
				list_stability.current[i] = { element.surface, element.sort_key1, element.sort_key2, element.cube_face_mask, hash_murmur3_buffer(&transform, sizeof(Transform3D)) };
			}
			_list_stability_compare(shadow_pass.list_key, shadow_pass.stability_category);
		}
	}
	step_done(statistics_usec);

	// Instance data, element info and the marks for instancing, in ranges across all the passes.
	shadow_repeats.resize(element_total);
	shadow_pass_begins.resize(element_total);
	memset(shadow_pass_begins.ptr(), 0, element_total);
	for (const SceneState::ShadowPass &shadow_pass : scene_state.shadow_passes) {
		if (shadow_pass.element_count > 0u) {
			shadow_pass_begins[shadow_pass.element_from] = 1;
		}
	}
	shadow_instance_part_count = parallel ? CLAMP(element_total / 1024u, 1u, list_build_max_threads * 2) : 1u;
	if (shadow_instance_part_count > 1) {
		_parallel_run(shadow_instance_part_count, list_build_max_threads, &RenderForwardClustered::_render_shadow_instance_part);
	} else {
		_render_shadow_instance_range(0, element_total);
	}

	step_done(render_list_split_stats.shadow_instance_usec);
	// Runs of instanced elements and draw calls, pass by pass, as _fill_instance_data() counts them.
	for (SceneState::ShadowPass &shadow_pass : scene_state.shadow_passes) {
		RenderElementInfo *element_info = rl->element_info.ptr() + shadow_pass.element_from;
		const uint8_t *repeat = shadow_repeats.ptr() + shadow_pass.element_from;
		const uint32_t count = shadow_pass.element_count;
		uint32_t draw_calls = 0;
		uint32_t repeats = 0;
		for (uint32_t i = 0; i < count; i++) {
			if (repeat[i] && repeats < RenderElementInfo::MAX_REPEATS) {
				repeats++;
			} else {
				for (uint32_t j = 1; j <= repeats; j++) {
					element_info[i - j].repeat = j;
				}
				repeats = 1;
				draw_calls++;
			}
		}
		for (uint32_t j = 1; j <= repeats; j++) {
			element_info[count - j].repeat = j;
		}
		if (shadow_pass.render_info) {
			shadow_pass.render_info[RSE::VIEWPORT_RENDER_INFO_DRAW_CALLS_IN_FRAME] += draw_calls;
		}
		if (render_list_split_stats.enabled) {
			render_list_split_stats.shadow_draw_calls += draw_calls;
		}
	}

	step_done(render_list_split_stats.shadow_runs_usec);
	if (render_list_split_stats.enabled) {
		render_list_split_stats.shadow_usec += OS::get_singleton()->get_ticks_usec() - begin_usec - statistics_usec;
		render_list_split_stats.shadow_passes += pass_count;
		render_list_split_stats.shadow_elements += element_total;
		render_list_split_stats.shadow_builds += 1;
		render_list_split_stats.parallel_builds += shadow_instance_part_count > 1 ? 1 : 0;
	}
}

void RenderForwardClustered::_list_stability_add_main_list(uint64_t p_view_key, RenderListType p_render_list, ListStabilityCategory p_category) {
	const RenderList &rl = render_list[p_render_list];
	list_stability.current.resize(rl.elements.size());
	for (uint32_t i = 0; i < rl.elements.size(); i++) {
		const GeometryInstanceSurfaceDataCache *surface = rl.elements[i];
		const Transform3D &transform = surface->owner->transform;
		list_stability.current[i] = { surface, surface->sort.sort_key1, surface->sort.sort_key2, 0u, hash_murmur3_buffer(&transform, sizeof(Transform3D)) };
	}
	_list_stability_compare(hash_murmur3_one_64(p_view_key, uint32_t(p_category)), p_category);
}

void RenderForwardClustered::_list_stability_compare(uint64_t p_key, ListStabilityCategory p_category) {
	ListStability &ls = list_stability;
	const uint64_t frame = RSG::rasterizer->get_frame_number();
	if (frame != ls.frame) {
		ls.frame = frame;
		ls.frames++;
		if (ls.frames == 240) {
			static const char *names[LIST_STABILITY_MAX] = { "opaque", "motion", "alpha", "directional shadow", "omni shadow", "spot shadow" };
			print_line("List stability over 240 frames (per frame: lists, of them identical; elements; of them % at the same position, shifted, reordered, with other keys, entered, left; moved):");
			for (int i = 0; i < LIST_STABILITY_MAX; i++) {
				const ListStability::Counters &c = ls.counters[i];
				if (c.lists == 0) {
					continue;
				}
				const double elements = MAX(c.elements, uint64_t(1));
				print_line(vformat("  %-18s %6.1f lists, %6.1f identical; %8.0f elements; %5.1f %% same position, %5.1f %% shifted, %5.1f %% reordered, %5.1f %% other keys, %5.1f %% entered, %5.1f left per frame; %5.1f %% moved.",
						names[i], c.lists / 240.0, c.identical_lists / 240.0, c.elements / 240.0, 100.0 * c.same_position / elements, 100.0 * c.shifted / elements, 100.0 * c.reordered / elements, 100.0 * c.rekeyed / elements, 100.0 * c.entered / elements, c.left / 240.0, 100.0 * c.moved / elements));
				ls.counters[i] = ListStability::Counters();
			}
			ls.frames = 0;
		}
		// Lists not drawn for a second are forgotten (a light out of view, a closed viewport).
		LocalVector<uint64_t> stale;
		for (const KeyValue<uint64_t, ListStability::History> &E : ls.histories) {
			if (E.value.frame + 60 < frame) {
				stale.push_back(E.key);
			}
		}
		for (uint64_t key : stale) {
			ls.histories.erase(key);
		}
	}

	ListStability::History *history = ls.histories.getptr(p_key);
	ListStability::Counters &c = ls.counters[p_category];
	const LocalVector<ListStability::Element> &current = ls.current;
	c.lists++;
	c.elements += current.size();
	if (!history) {
		// A list not seen in the last second: everything entered.
		c.entered += current.size();
		history = &ls.histories.insert(p_key, ListStability::History())->value;
	} else {
		// Compared with the last time it was drawn: a shadow pass is skipped while nothing in its range changes.
		const LocalVector<ListStability::Element> &previous = history->elements;
		ls.previous_index.clear();
		for (uint32_t i = 0; i < previous.size(); i++) {
			ls.previous_index.insert(previous[i].surface, i);
		}
		uint32_t found = 0;
		uint32_t same_position = 0;
		int64_t last_kept_index = -1; // Position last frame of the last element kept with its keys.
		for (uint32_t i = 0; i < current.size(); i++) {
			const ListStability::Element &element = current[i];
			const uint32_t *index = ls.previous_index.getptr(element.surface);
			if (!index) {
				c.entered++;
				continue;
			}
			found++;
			const ListStability::Element &before = previous[*index];
			if (before.sort_key1 != element.sort_key1 || before.sort_key2 != element.sort_key2 || before.cube_face_mask != element.cube_face_mask) {
				c.rekeyed++;
			} else {
				if (*index == i) {
					same_position++;
				} else if (int64_t(*index) > last_kept_index) {
					c.shifted++;
				} else {
					c.reordered++;
				}
				last_kept_index = MAX(last_kept_index, int64_t(*index));
			}
			if (before.transform_hash != element.transform_hash) {
				c.moved++;
			}
		}
		c.same_position += same_position;
		c.left += previous.size() - found;
		if (same_position == current.size() && previous.size() == current.size()) {
			c.identical_lists++;
		}
	}
	history->frame = frame;
	history->elements = current;
}

void RenderForwardClustered::_sort_render_lists(uint64_t p_view_key) {
	const uint64_t begin_usec = render_list_split_stats.enabled ? OS::get_singleton()->get_ticks_usec() : 0;
	static const RenderListType main_lists[3] = { RENDER_LIST_OPAQUE, RENDER_LIST_MOTION, RENDER_LIST_ALPHA };
	for (RenderListType list : main_lists) {
		RenderList &rl = render_list[list];
		// Alpha lists are sorted by depth.
		main_sort_reused[list] = sort_reuse.enabled ? _sort_reuse_apply(hash_murmur3_one_64(p_view_key, uint32_t(list)), rl.elements.ptr(), rl.elements.size(), list == RENDER_LIST_ALPHA, sort_reuse.scratch, sort_reuse.fresh) : SORT_REUSE_NONE;
	}

	const uint32_t opaque_count = render_list[RENDER_LIST_OPAQUE].elements.size();
	// Runs of at least 1024 elements, as many as the list building threads.
	const uint32_t runs = (!main_sort_reused[RENDER_LIST_OPAQUE] && list_sort_parallel && list_build_max_threads > 1 && opaque_count >= 2048u) ? MIN(opaque_count / 1024u, list_build_max_threads) : 0u;

	if (runs < 2u) {
		if (!main_sort_reused[RENDER_LIST_OPAQUE]) {
			render_list[RENDER_LIST_OPAQUE].sort_by_key();
		}
		if (!main_sort_reused[RENDER_LIST_MOTION]) {
			render_list[RENDER_LIST_MOTION].sort_by_key();
		}
		if (!main_sort_reused[RENDER_LIST_ALPHA]) {
			render_list[RENDER_LIST_ALPHA].sort_by_reverse_depth_and_priority();
		}
	} else {
		opaque_sort_runs.resize(runs);
		opaque_sort_keys.resize(opaque_count);
		for (uint32_t i = 0; i < runs; i++) {
			const uint32_t from = uint32_t(uint64_t(opaque_count) * i / runs);
			const uint32_t to = uint32_t(uint64_t(opaque_count) * (i + 1) / runs);
			opaque_sort_runs[i] = { from, to - from };
		}
		// The opaque runs first (the longest parts), then the motion and alpha lists whole.
		_parallel_run(runs + 2u, list_build_max_threads, &RenderForwardClustered::_sort_render_lists_part);

		// k-way merge of the opaque runs, ties to the earlier run. Equal keys may come out in another order than one
		// sort would give (SortArray is not stable either): same mesh, material and pipeline, drawn in another order.
		uint32_t heads[16];
		uint32_t ends[16];
		for (uint32_t i = 0; i < runs; i++) {
			heads[i] = opaque_sort_runs[i].from;
			ends[i] = heads[i] + opaque_sort_runs[i].count;
		}
		const RenderList::SortKeyElementLess less;
		const RenderList::SortKeyElement *keys = opaque_sort_keys.ptr();
		opaque_merge_keys.resize(opaque_count);
		for (uint32_t out = 0; out < opaque_count; out++) {
			int best = -1;
			for (uint32_t i = 0; i < runs; i++) {
				if (heads[i] < ends[i] && (best < 0 || less(keys[heads[i]], keys[heads[best]]))) {
					best = int(i);
				}
			}
			opaque_merge_keys[out] = keys[heads[best]++];
		}
		GeometryInstanceSurfaceDataCache **elements = render_list[RENDER_LIST_OPAQUE].elements.ptr();
		for (uint32_t i = 0; i < opaque_count; i++) {
			elements[i] = opaque_merge_keys[i].surface;
		}
	}

	for (RenderListType list : main_lists) {
		const RenderList &rl = render_list[list];
		if (sort_reuse.enabled && main_sort_reused[list] != SORT_REUSE_WHOLE) {
			_sort_reuse_store(hash_murmur3_one_64(p_view_key, uint32_t(list)), rl.elements.ptr(), rl.elements.size(), list == RENDER_LIST_ALPHA);
		}
#ifdef DEBUG_ENABLED
		if (main_sort_reused[list] && unlikely(sort_reuse.check)) {
			if (list == RENDER_LIST_ALPHA) {
				_sort_reuse_verify<GeometryInstanceSurfaceDataCache *, RenderList::SortByReverseDepthAndPriority>(rl.elements.ptr(), rl.elements.size(), "alpha");
			} else {
				_sort_reuse_verify<GeometryInstanceSurfaceDataCache *, RenderList::SortByKey>(rl.elements.ptr(), rl.elements.size(), list == RENDER_LIST_OPAQUE ? "opaque" : "motion");
			}
		}
#endif
		if (render_list_split_stats.enabled && !rl.elements.is_empty()) {
			render_list_split_stats.sorted_lists++;
			render_list_split_stats.reused_lists += main_sort_reused[list] == SORT_REUSE_WHOLE ? 1 : 0;
			render_list_split_stats.merged_lists += main_sort_reused[list] == SORT_REUSE_MERGED ? 1 : 0;
		}
	}

	if (render_list_split_stats.enabled) {
		render_list_split_stats.sort_usec += OS::get_singleton()->get_ticks_usec() - begin_usec;
	}
}

void RenderForwardClustered::_sort_render_lists_part(uint32_t p_part) {
	const uint32_t runs = opaque_sort_runs.size();
	if (p_part < runs) {
		const OpaqueSortRun &run = opaque_sort_runs[p_part];
		RenderList::SortKeyElement *keys = opaque_sort_keys.ptr() + run.from;
		RenderList::fill_sort_keys(render_list[RENDER_LIST_OPAQUE].elements.ptr() + run.from, run.count, keys);
		SortArray<RenderList::SortKeyElement, RenderList::SortKeyElementLess> sorter;
		sorter.sort(keys, run.count);
	} else if (p_part == runs) {
		if (!main_sort_reused[RENDER_LIST_MOTION]) {
			render_list[RENDER_LIST_MOTION].sort_by_key();
		}
	} else if (!main_sort_reused[RENDER_LIST_ALPHA]) {
		render_list[RENDER_LIST_ALPHA].sort_by_reverse_depth_and_priority();
	}
}

void RenderForwardClustered::RenderList::fill_sort_keys(GeometryInstanceSurfaceDataCache *const *p_elements, uint32_t p_count, SortKeyElement *r_keys) {
	for (uint32_t i = 0; i < p_count; i++) {
		GeometryInstanceSurfaceDataCache *surface = p_elements[i];
		r_keys[i] = { surface->sort.sort_key2, surface->sort.sort_key1, surface };
	}
}

void RenderForwardClustered::RenderList::sort_by_key_range(uint32_t p_from, uint32_t p_size) {
	thread_local LocalVector<SortKeyElement> keys;
	keys.resize(p_size);
	fill_sort_keys(elements.ptr() + p_from, p_size, keys.ptr());
	SortArray<SortKeyElement, SortKeyElementLess> sorter;
	sorter.sort(keys.ptr(), p_size);
	for (uint32_t i = 0; i < p_size; i++) {
		elements[p_from + i] = keys[i].surface;
	}
}

void RenderForwardClustered::RenderList::sort_by_reverse_depth_and_priority() {
	thread_local LocalVector<SortDepthElement> keys;
	const uint32_t count = elements.size();
	keys.resize(count);
	for (uint32_t i = 0; i < count; i++) {
		GeometryInstanceSurfaceDataCache *surface = elements[i];
		keys[i] = { uint32_t(surface->sort.priority), surface->owner->depth, surface };
	}
	SortArray<SortDepthElement, SortDepthElementLess> sorter;
	sorter.sort(keys.ptr(), count);
	for (uint32_t i = 0; i < count; i++) {
		elements[i] = keys[i].surface;
	}
}

RenderForwardClustered::SortReuseEntry RenderForwardClustered::_sort_reuse_entry(const GeometryInstanceSurfaceDataCache *p_surface, bool p_depth) {
	SortReuseEntry entry = { p_surface, p_surface->sort.sort_key1, p_surface->sort.sort_key2, 0u };
	if (p_depth) {
		memcpy(&entry.extra, &p_surface->owner->depth, sizeof(uint32_t));
	}
	return entry;
}

RenderForwardClustered::SortReuseEntry RenderForwardClustered::_sort_reuse_entry(const ShadowElement &p_element, bool) {
	return { p_element.surface, p_element.sort_key1, p_element.sort_key2, p_element.cube_face_mask };
}

RenderForwardClustered::SortReuseList *RenderForwardClustered::_sort_reuse_list(uint64_t p_key) {
	return sort_reuse.lists.getptr(p_key);
}

void RenderForwardClustered::_surface_cache_free(GeometryInstanceSurfaceDataCache *p_surface) {
	_surface_slot_free(p_surface);
	p_surface->compilation_dirty_element.remove_from_list();
	p_surface->compilation_all_element.remove_from_list();
	retired_surface_caches.push_back({ p_surface, RSG::rasterizer->get_frame_number() });
	if (p_surface->rt_deformed_handle.is_valid()) {
		rt_orphaned_deformed_handles.push_back(p_surface->rt_deformed_handle);
	}
	surface_caches_freed++;
}

void RenderForwardClustered::_sort_reuse_begin_frame() {
	const uint64_t frame = RSG::rasterizer->get_frame_number();
	if (frame == sort_reuse.frame) {
		return;
	}
	sort_reuse.frame = frame;

	// Orders not used last frame are forgotten (a light out of view, a viewport not drawn every frame). Every order
	// left was stored or reused last frame, from surfaces still in their instances then.
	LocalVector<uint64_t> stale;
	for (const KeyValue<uint64_t, SortReuseList> &E : sort_reuse.lists) {
		if (E.value.frame + 1 < frame) {
			stale.push_back(E.key);
		}
	}
	for (uint64_t key : stale) {
		sort_reuse.lists.erase(key);
	}

	// Surfaces retired two frames ago are in no kept order any more and can be freed.
	uint32_t released = 0;
	while (released < retired_surface_caches.size() && retired_surface_caches[released].frame + 2 <= frame) {
		geometry_instance_surface_alloc.free(retired_surface_caches[released].surface);
		released++;
	}
	if (released > 0) {
		const uint32_t remaining = retired_surface_caches.size() - released;
		for (uint32_t i = 0; i < remaining; i++) {
			retired_surface_caches[i] = retired_surface_caches[released + i];
		}
		retired_surface_caches.resize(remaining);
	}
}

template <typename T>
RenderForwardClustered::SortReuseResult RenderForwardClustered::_sort_reuse_apply(uint64_t p_key, T *p_elements, uint32_t p_count, bool p_depth, LocalVector<T> &r_scratch, LocalVector<T> &r_fresh) {
	SortReuseList *list = _sort_reuse_list(p_key);
	if (!list || list->entries.is_empty() || p_count == 0u) {
		return SORT_REUSE_NONE;
	}
	// The kept surfaces are all allocated, even those freed since: each can be marked with its place.
	const uint32_t kept_count = list->entries.size();
	sort_reuse.mark = sort_reuse.mark == UINT32_MAX ? 1u : sort_reuse.mark + 1u;
	const uint32_t mark = sort_reuse.mark;
	for (uint32_t i = 0; i < kept_count; i++) {
		GeometryInstanceSurfaceDataCache *surface = const_cast<GeometryInstanceSurfaceDataCache *>(list->entries[i].surface);
		surface->sort_reuse_mark = mark;
		surface->sort_reuse_index = i;
	}
	r_scratch.resize(kept_count);
	sort_reuse.kept.resize(kept_count);
	memset(sort_reuse.kept.ptr(), 0, kept_count);
	r_fresh.clear();
	for (uint32_t i = 0; i < p_count; i++) {
		GeometryInstanceSurfaceDataCache *surface = _sort_reuse_surface(p_elements[i]);
		if (surface->sort_reuse_mark == mark) {
			const uint32_t index = surface->sort_reuse_index;
			const SortReuseEntry &kept = list->entries[index];
			const SortReuseEntry current = _sort_reuse_entry(p_elements[i], p_depth);
			if (kept.surface == current.surface && kept.sort_key1 == current.sort_key1 && kept.sort_key2 == current.sort_key2 && kept.extra == current.extra) {
				surface->sort_reuse_mark = 0;
				r_scratch[index] = p_elements[i];
				sort_reuse.kept[index] = 1;
				continue;
			}
		}
		// New to the list, a second time, or with other inputs: sorted apart. A full sort is cheaper when that is most
		// of the list.
		if ((r_fresh.size() + 1u) * 2u > p_count) {
			return SORT_REUSE_NONE;
		}
		r_fresh.push_back(p_elements[i]);
	}
	list->frame = sort_reuse.frame;

	uint32_t kept = 0;
	for (uint32_t i = 0; i < kept_count; i++) {
		if (sort_reuse.kept[i]) {
			r_scratch[kept++] = r_scratch[i];
		}
	}
	r_scratch.resize(kept);
	if (r_fresh.is_empty()) {
		for (uint32_t i = 0; i < kept; i++) {
			p_elements[i] = r_scratch[i];
		}
		return kept == kept_count ? SORT_REUSE_WHOLE : SORT_REUSE_MERGED;
	}
	_sort_reuse_merge(p_elements, r_scratch, r_fresh, p_depth);
	return SORT_REUSE_MERGED;
}

// Merges two sorted sequences, ties to the first one.
template <typename S, typename Less>
static void _merge_sorted(const S *p_a, uint32_t p_a_count, const S *p_b, uint32_t p_b_count, S *r_out) {
	const Less less;
	uint32_t a = 0;
	uint32_t b = 0;
	uint32_t out = 0;
	while (a < p_a_count && b < p_b_count) {
		r_out[out++] = less(p_b[b], p_a[a]) ? p_b[b++] : p_a[a++];
	}
	while (a < p_a_count) {
		r_out[out++] = p_a[a++];
	}
	while (b < p_b_count) {
		r_out[out++] = p_b[b++];
	}
}

void RenderForwardClustered::_sort_reuse_merge(GeometryInstanceSurfaceDataCache **r_elements, const LocalVector<GeometryInstanceSurfaceDataCache *> &p_kept, const LocalVector<GeometryInstanceSurfaceDataCache *> &p_fresh, bool p_depth) {
	const uint32_t kept_count = p_kept.size();
	const uint32_t fresh_count = p_fresh.size();
	if (p_depth) {
		thread_local LocalVector<RenderList::SortDepthElement> keys;
		keys.resize(kept_count + fresh_count);
		RenderList::SortDepthElement *kept = keys.ptr();
		RenderList::SortDepthElement *fresh = kept + kept_count;
		for (uint32_t i = 0; i < kept_count; i++) {
			kept[i] = { uint32_t(p_kept[i]->sort.priority), p_kept[i]->owner->depth, p_kept[i] };
		}
		for (uint32_t i = 0; i < fresh_count; i++) {
			fresh[i] = { uint32_t(p_fresh[i]->sort.priority), p_fresh[i]->owner->depth, p_fresh[i] };
		}
		SortArray<RenderList::SortDepthElement, RenderList::SortDepthElementLess> sorter;
		sorter.sort(fresh, fresh_count);
		thread_local LocalVector<RenderList::SortDepthElement> out;
		out.resize(kept_count + fresh_count);
		_merge_sorted<RenderList::SortDepthElement, RenderList::SortDepthElementLess>(kept, kept_count, fresh, fresh_count, out.ptr());
		for (uint32_t i = 0; i < kept_count + fresh_count; i++) {
			r_elements[i] = out[i].surface;
		}
	} else {
		thread_local LocalVector<RenderList::SortKeyElement> keys;
		keys.resize(kept_count + fresh_count);
		RenderList::SortKeyElement *kept = keys.ptr();
		RenderList::SortKeyElement *fresh = kept + kept_count;
		RenderList::fill_sort_keys(p_kept.ptr(), kept_count, kept);
		RenderList::fill_sort_keys(p_fresh.ptr(), fresh_count, fresh);
		SortArray<RenderList::SortKeyElement, RenderList::SortKeyElementLess> sorter;
		sorter.sort(fresh, fresh_count);
		thread_local LocalVector<RenderList::SortKeyElement> out;
		out.resize(kept_count + fresh_count);
		_merge_sorted<RenderList::SortKeyElement, RenderList::SortKeyElementLess>(kept, kept_count, fresh, fresh_count, out.ptr());
		for (uint32_t i = 0; i < kept_count + fresh_count; i++) {
			r_elements[i] = out[i].surface;
		}
	}
}

void RenderForwardClustered::_sort_reuse_merge(ShadowElement *r_elements, const LocalVector<ShadowElement> &p_kept, LocalVector<ShadowElement> &p_fresh, bool) {
	SortArray<ShadowElement, ShadowElementByKey> sorter;
	sorter.sort(p_fresh.ptr(), p_fresh.size());
	_merge_sorted<ShadowElement, ShadowElementByKey>(p_kept.ptr(), p_kept.size(), p_fresh.ptr(), p_fresh.size(), r_elements);
}

template <typename T>
void RenderForwardClustered::_sort_reuse_store(uint64_t p_key, const T *p_elements, uint32_t p_count, bool p_depth) {
	SortReuseList *list = _sort_reuse_list(p_key);
	if (!list) {
		list = &sort_reuse.lists.insert(p_key, SortReuseList())->value;
	}
	list->entries.resize(p_count);
	for (uint32_t i = 0; i < p_count; i++) {
		list->entries[i] = _sort_reuse_entry(p_elements[i], p_depth);
	}
	list->frame = sort_reuse.frame;
}

#ifdef DEBUG_ENABLED
template <typename T, typename Comparator>
void RenderForwardClustered::_sort_reuse_verify(const T *p_elements, uint32_t p_count, const char *p_list) {
	LocalVector<T> sorted;
	sorted.resize(p_count);
	for (uint32_t i = 0; i < p_count; i++) {
		sorted[i] = p_elements[i];
	}
	SortArray<T, Comparator> sorter;
	sorter.sort(sorted.ptr(), p_count);
	for (uint32_t i = 0; i < p_count; i++) {
		if (_sort_reuse_surface(sorted[i]) != _sort_reuse_surface(p_elements[i])) {
			print_line(vformat("Sort reuse: the kept order of a %s list differs from its sort at element %d of %d (frame %d).", p_list, i, p_count, RSG::rasterizer->get_frame_number()));
			return;
		}
	}
}
#endif

void RenderForwardClustered::_render_shadow_sort_part(uint32_t p_part) {
	// The same comparisons as RenderList::sort_by_key_range(), so the same order for a pass sorted in one run.
	const ShadowSortRun &run = shadow_sort_runs[p_part];
	SortArray<ShadowElement, ShadowElementByKey> sorter;
	sorter.sort(shadow_elements.ptr() + run.from, run.count);
}

void RenderForwardClustered::_render_shadow_instance_part(uint32_t p_part) {
	const uint32_t element_total = render_list[RENDER_LIST_SECONDARY].elements.size();
	const uint32_t from = uint32_t(uint64_t(element_total) * p_part / shadow_instance_part_count);
	const uint32_t to = uint32_t(uint64_t(element_total) * (p_part + 1) / shadow_instance_part_count);
	_render_shadow_instance_range(from, to);
}

void RenderForwardClustered::_render_shadow_instance_range(uint32_t p_from, uint32_t p_to) {
	RenderList *rl = &render_list[RENDER_LIST_SECONDARY];
	SceneState::ElementData *gpu_ptr = scene_state.curr_gpu_ptr[RENDER_LIST_SECONDARY];
	for (uint32_t i = p_from; i < p_to; i++) {
		const ShadowElement &element = shadow_elements[i];
		GeometryInstanceSurfaceDataCache *surface = element.surface;
		const GeometryInstanceForwardClustered *inst = surface->owner;
		rl->elements[i] = surface;

#ifdef DEBUG_ENABLED
		if (unlikely(instance_slots.check)) {
			SceneState::InstanceData instance_data;
			_store_instance_data(inst, surface, element.flags, element.gi_offset, &instance_data);
			_instance_slot_check(inst, surface, instance_data);
		}
#endif
		gpu_ptr[i] = { inst->instance_slot, surface->surface_slot, element.flags, element.gi_offset };

		// Same as the previous element of the pass: drawn with it, instanced. Multimeshes and mesh instances never are.
		const bool cant_repeat = element.flags & INSTANCE_DATA_FLAG_MULTIMESH || inst->mesh_instance.is_valid();
		bool repeat = false;
		if (!shadow_pass_begins[i] && !cant_repeat) {
			const ShadowElement &prev = shadow_elements[i - 1];
			const GeometryInstanceForwardClustered *prev_inst = prev.surface->owner;
			const bool prev_cant_repeat = prev.flags & INSTANCE_DATA_FLAG_MULTIMESH || prev_inst->mesh_instance.is_valid();
			// Double sided shadows are a cull mode, which one draw has one of.
			repeat = !prev_cant_repeat && prev.sort_key1 == element.sort_key1 && prev.sort_key2 == element.sort_key2 && inst->mirror == prev_inst->mirror && prev.cube_face_mask == element.cube_face_mask && ((prev.surface->flags ^ surface->flags) & GeometryInstanceSurfaceDataCache::FLAG_USES_DOUBLE_SIDED_SHADOWS) == 0;
		}
		shadow_repeats[i] = repeat;
		rl->element_info[i].value = uint32_t(element.sort_key1 & 0xFFF);
		rl->element_info[i].cube_face_mask = element.cube_face_mask;
		rl->element_info[i].multimesh_first = element.multimesh_range.first;
		rl->element_info[i].multimesh_count = element.multimesh_range.count;
	}
}

void RenderForwardClustered::_render_shadow_process() {
	if (shadow_build_deferred) {
		_render_shadow_build();
	}

	RenderingDevice *rd = RenderingDevice::get_singleton();
	if (scene_state.instance_buffer[RENDER_LIST_SECONDARY].get_size(0u) > 0u) {
		rd->buffer_flush(scene_state.instance_buffer[RENDER_LIST_SECONDARY]._get(0u));
	}

	//render shadows one after the other, so this can be done un-barriered and the driver can optimize (as well as allow us to run compute at the same time)

	for (uint32_t i = 0; i < scene_state.shadow_passes.size(); i++) {
		//render passes need to be configured after instance buffer is done, since they need the latest version
		SceneState::ShadowPass &shadow_pass = scene_state.shadow_passes[i];
		shadow_pass.rp_uniform_set = _setup_render_pass_uniform_set(RENDER_LIST_SECONDARY, nullptr, false, RID(), RendererRD::MaterialStorage::get_singleton()->samplers_rd_get_default(), shadow_pass.uniform_buffer_index, false);
	}

	RD::get_singleton()->draw_command_end_label();
}
void RenderForwardClustered::_render_shadow_end() {
	RD::get_singleton()->draw_command_begin_label("Shadow Render");

	// Every pass is cut in parts as _render_list_split() would cut it, and all parts are recorded in one parallel run
	// into splits reserved for their pass's draw list; the draw lists then open in order and take their parts.
	LocalVector<SceneState::ShadowPass> &shadow_passes = scene_state.shadow_passes;
	const uint32_t pass_count = shadow_passes.size();
	shadow_pass_first_part.resize(pass_count);
	shadow_pass_part_count.resize(pass_count);
	uint32_t part_count = 0;
	if (shadow_passes_parallel && render_list_max_splits > 1) {
		shadow_pass_params.clear();
		shadow_pass_params.reserve(pass_count);
		shadow_part_pass.clear();
		shadow_part_viewports.clear();
		shadow_part_formats.clear();
		shadow_part_splits.clear();
		for (uint32_t i = 0; i < pass_count; i++) {
			const SceneState::ShadowPass &shadow_pass = shadow_passes[i];
			RenderListParameters render_list_parameters(render_list[RENDER_LIST_SECONDARY].elements.ptr() + shadow_pass.element_from, render_list[RENDER_LIST_SECONDARY].element_info.ptr() + shadow_pass.element_from, shadow_pass.element_count, shadow_pass.flip_cull, shadow_pass.pass_mode, 0, true, false, shadow_pass.rp_uniform_set, false, Vector2(), shadow_pass.lod_distance_multiplier, shadow_pass.screen_mesh_lod_threshold, 1, shadow_pass.element_from);
			render_list_parameters.framebuffer_format = RD::get_singleton()->framebuffer_get_format(shadow_pass.framebuffer);
			shadow_pass_params.push_back(render_list_parameters);
			shadow_pass_first_part[i] = part_count;
			shadow_pass_part_count[i] = 0;
			if (shadow_pass.element_count == 0) {
				continue;
			}

			// The viewport draw_list_begin() will give the draw list: the pass's rectangle, or the whole framebuffer.
			const Rect2i viewport = shadow_pass.rect != Rect2i() ? shadow_pass.rect : Rect2i(Point2i(), Size2i(RD::get_singleton()->framebuffer_get_size(shadow_pass.framebuffer)));
			const uint32_t element_count = shadow_pass.element_count;
			const uint32_t wanted = render_list_split_min_elements > 0 ? CLAMP(element_count / render_list_split_min_elements, 1u, render_list_max_splits * 2) : 1u;
			const RenderElementInfo *element_info = render_list_parameters.element_info;
			uint32_t from = 0;
			for (uint32_t k = 0; k < wanted && from < element_count; k++) {
				// A boundary moves forward to the start of a run of repeated elements, as in _render_list_split().
				uint32_t to = k == wanted - 1 ? element_count : uint32_t(uint64_t(element_count) * (k + 1) / wanted);
				while (to > from && to < element_count && element_info[to - 1].repeat > 1) {
					to++;
				}
				if (to <= from) {
					continue;
				}
				RenderListSplit split;
				split.from_element = from;
				split.to_element = to;
				shadow_part_splits.push_back(split);
				shadow_part_pass.push_back(i);
				shadow_part_viewports.push_back(viewport);
				shadow_part_formats.push_back(render_list_parameters.framebuffer_format);
				shadow_pass_part_count[i]++;
				part_count++;
				from = to;
			}
		}

		if (part_count < 2) {
			for (uint32_t i = 0; i < pass_count; i++) {
				shadow_pass_part_count[i] = 0;
			}
			part_count = 0;
		}
	} else {
		for (uint32_t i = 0; i < pass_count; i++) {
			shadow_pass_part_count[i] = 0;
		}
	}

	if (part_count > 0) {
		const uint64_t begin_usec = render_list_split_stats.enabled ? OS::get_singleton()->get_ticks_usec() : 0;
		shadow_part_split_ids.resize(part_count);
		RD::get_singleton()->draw_list_split_detached_begin(part_count, shadow_part_viewports.ptr(), shadow_part_formats.ptr(), shadow_part_split_ids.ptr());
		for (uint32_t i = 0; i < part_count; i++) {
			RenderListSplit &split = shadow_part_splits[i];
			split.draw_list = shadow_part_split_ids[i];
			split.request_redraw = false;
			split.used_materials.clear();
		}

		_parallel_run(part_count, render_list_max_splits, &RenderForwardClustered::_render_shadow_pass_part);

		bool request_redraw = false;
		for (uint32_t i = 0; i < part_count; i++) {
			RenderListSplit &split = shadow_part_splits[i];
			request_redraw = request_redraw || split.request_redraw;
			for (RendererRD::MaterialStorage::MaterialData *material : split.used_materials) {
				material->set_as_used();
			}
		}

		if (request_redraw) {
			RenderingServerDefault::redraw_request();
		}

		if (render_list_split_stats.enabled) {
			render_list_split_stats.shadow_parallel_passes += pass_count;
			render_list_split_stats.shadow_parallel_usec += OS::get_singleton()->get_ticks_usec() - begin_usec;
		}
	}

	for (uint32_t i = 0; i < pass_count; i++) {
		SceneState::ShadowPass &shadow_pass = shadow_passes[i];
		const BitField<RD::DrawFlags> draw_flags = shadow_pass.clear_depth ? RD::DRAW_CLEAR_DEPTH : RD::DRAW_DEFAULT_ALL;

		if (shadow_pass.static_cubemap.is_valid()) {
			CubeShadowCopy &copy = cube_shadow_copies[shadow_pass.cube_copy];
			if (shadow_pass.element_count == 0) {
				// Nothing to draw over the static casters.
				copy.cubemap = shadow_pass.static_cubemap;
				_render_shadow_cube_copy(copy);
				continue;
			}
			RD::get_singleton()->texture_copy_all_layers(shadow_pass.static_cubemap, copy.cubemap);
		}

		if (part_count > 0) {
			RD::get_singleton()->draw_list_begin(shadow_pass.framebuffer, draw_flags, Vector<Color>(), 0.0f, 0, shadow_pass.rect);
			for (uint32_t k = 0; k < shadow_pass_part_count[i]; k++) {
				RD::get_singleton()->draw_list_split_append(shadow_part_split_ids[shadow_pass_first_part[i] + k]);
			}
			RD::get_singleton()->draw_list_end();
		} else {
			RenderListParameters render_list_parameters(render_list[RENDER_LIST_SECONDARY].elements.ptr() + shadow_pass.element_from, render_list[RENDER_LIST_SECONDARY].element_info.ptr() + shadow_pass.element_from, shadow_pass.element_count, shadow_pass.flip_cull, shadow_pass.pass_mode, 0, true, false, shadow_pass.rp_uniform_set, false, Vector2(), shadow_pass.lod_distance_multiplier, shadow_pass.screen_mesh_lod_threshold, 1, shadow_pass.element_from);
			_render_list_with_draw_list(&render_list_parameters, shadow_pass.framebuffer, draw_flags, Vector<Color>(), 0.0f, 0, shadow_pass.rect);
		}

		if (shadow_pass.cube_copy >= 0) {
			_render_shadow_cube_copy(cube_shadow_copies[shadow_pass.cube_copy]);
		}
	}

	if (part_count > 0) {
		RD::get_singleton()->draw_list_split_detached_end();
	}

	RD::get_singleton()->draw_command_end_label();
}

void RenderForwardClustered::_render_shadow_cube_copy(const CubeShadowCopy &p_copy) {
	// Both halves of the dual paraboloid the atlas holds for an omni light, from the cubemap.
	Rect2 atlas_rect_norm = p_copy.atlas_rect;
	atlas_rect_norm.position /= float(p_copy.atlas_size);
	atlas_rect_norm.size /= float(p_copy.atlas_size);
	RID watch_record;
	uint32_t watch_offset[2] = {};
	uint32_t watch_stamp = 0;
	if (shadow_watch) {
		shadow_watch->cube_copy_record(p_copy.light, p_copy.cubemap, p_copy.z_near, p_copy.z_far, watch_record, watch_offset, watch_stamp);
	}
	copy_effects->copy_cubemap_to_dp(p_copy.cubemap, p_copy.atlas_fb, atlas_rect_norm, p_copy.atlas_rect.size, p_copy.z_near, p_copy.z_far, false, watch_record, watch_offset[0], watch_stamp);
	atlas_rect_norm.position += Vector2(p_copy.dual_paraboloid_offset) * atlas_rect_norm.size;
	copy_effects->copy_cubemap_to_dp(p_copy.cubemap, p_copy.atlas_fb, atlas_rect_norm, p_copy.atlas_rect.size, p_copy.z_near, p_copy.z_far, true, watch_record, watch_offset[1], watch_stamp);

	// Restore transform so it can be properly used.
	RendererRD::LightStorage *light_storage = RendererRD::LightStorage::get_singleton();
	light_storage->light_instance_set_shadow_transform(p_copy.light, Projection(), light_storage->light_instance_get_base_transform(p_copy.light), p_copy.z_far, 0, 0, 0);
}

void RenderForwardClustered::_render_shadow_pass_part(uint32_t p_part) {
	RenderListSplit &split = shadow_part_splits[p_part];
	RenderListParameters &render_list_parameters = shadow_pass_params[shadow_part_pass[p_part]];
	_render_list(split.draw_list, render_list_parameters.framebuffer_format, &render_list_parameters, split.from_element, split.to_element, &split);
}

void RenderForwardClustered::_render_particle_collider_heightfield(RID p_fb, const Transform3D &p_cam_transform, const Projection &p_cam_projection, const PagedArray<RenderGeometryInstance *> &p_instances) {
	RENDER_TIMESTAMP("Setup GPUParticlesCollisionHeightField3D");

	RD::get_singleton()->draw_command_begin_label("Render Collider Heightfield");

	RenderSceneDataRD scene_data;
	scene_data.flip_y = true;
	scene_data.cam_projection = p_cam_projection;
	scene_data.cam_transform = p_cam_transform;
	scene_data.view_projection[0] = p_cam_projection;
	scene_data.z_near = 0.0;
	scene_data.z_far = p_cam_projection.get_z_far();
	scene_data.dual_paraboloid_side = 0;
	scene_data.opaque_prepass_threshold = 0.0;
	scene_data.time = time;
	scene_data.time_step = time_step;
	scene_data.main_cam_transform = p_cam_transform;
	scene_data.shadow_pass = true; // Not a shadow pass, but should be treated like one.

	RenderDataRD render_data;
	render_data.scene_data = &scene_data;
	render_data.cluster_size = 1;
	render_data.cluster_max_elements = 32;
	render_data.instances = &p_instances;

	_update_render_base_uniform_set();

	Size2i screen_size = RD::get_singleton()->framebuffer_get_size(p_fb);
	uint32_t uniform_buffer_index = _setup_environment(&render_data, true, screen_size, screen_size, Color(), false, false, false);

	PassMode pass_mode = PASS_MODE_SHADOW;

	_fill_render_list(RENDER_LIST_SECONDARY, &render_data, pass_mode);
	render_list[RENDER_LIST_SECONDARY].sort_by_key();
	_fill_instance_data(RENDER_LIST_SECONDARY);

	RID rp_uniform_set = _setup_render_pass_uniform_set(RENDER_LIST_SECONDARY, nullptr, false, RID(), RendererRD::MaterialStorage::get_singleton()->samplers_rd_get_default(), uniform_buffer_index);

	RENDER_TIMESTAMP("Render Collider Heightfield");

	{
		//regular forward for now
		RenderListParameters render_list_params(render_list[RENDER_LIST_SECONDARY].elements.ptr(), render_list[RENDER_LIST_SECONDARY].element_info.ptr(), render_list[RENDER_LIST_SECONDARY].elements.size(), false, pass_mode, 0, true, false, rp_uniform_set);
		_render_list_with_draw_list(&render_list_params, p_fb, RD::DRAW_CLEAR_ALL);
	}
	RD::get_singleton()->draw_command_end_label();
}

void RenderForwardClustered::_render_material(const Transform3D &p_cam_transform, const Projection &p_cam_projection, bool p_cam_orthogonal, const PagedArray<RenderGeometryInstance *> &p_instances, RID p_framebuffer, const Rect2i &p_region, float p_exposure_normalization) {
	RENDER_TIMESTAMP("Setup Rendering 3D Material");

	RD::get_singleton()->draw_command_begin_label("Render 3D Material");

	RenderSceneDataRD scene_data;
	scene_data.cam_projection = p_cam_projection;
	scene_data.cam_transform = p_cam_transform;
	scene_data.view_projection[0] = p_cam_projection;
	scene_data.dual_paraboloid_side = 0;
	scene_data.material_uv2_mode = false;
	scene_data.opaque_prepass_threshold = 0.0f;
	scene_data.emissive_exposure_normalization = p_exposure_normalization;
	scene_data.time = time;
	scene_data.time_step = time_step;
	scene_data.main_cam_transform = p_cam_transform;

	RenderDataRD render_data;
	render_data.scene_data = &scene_data;
	render_data.cluster_size = 1;
	render_data.cluster_max_elements = 32;
	render_data.instances = &p_instances;

	scene_shader.enable_advanced_shader_groups(SceneShaderForwardClustered::ADVANCED_FEATURE_MATERIAL);

	_update_render_base_uniform_set();

	Size2i screen_size = RD::get_singleton()->framebuffer_get_size(p_framebuffer);
	Size2i viewport_size = p_region.size;
	if (viewport_size == Size2()) {
		viewport_size = screen_size;
	}
	uint32_t uniform_buffer_index = _setup_environment(&render_data, true, screen_size, viewport_size, Color());

	PassMode pass_mode = PASS_MODE_DEPTH_MATERIAL;
	_fill_render_list(RENDER_LIST_SECONDARY, &render_data, pass_mode);
	render_list[RENDER_LIST_SECONDARY].sort_by_key();
	_fill_instance_data(RENDER_LIST_SECONDARY);
	_request_material_pass_groups(RENDER_LIST_SECONDARY);

	RID rp_uniform_set = _setup_render_pass_uniform_set(RENDER_LIST_SECONDARY, nullptr, false, RID(), RendererRD::MaterialStorage::get_singleton()->samplers_rd_get_default(), uniform_buffer_index);

	RENDER_TIMESTAMP("Render 3D Material");

	{
		RenderListParameters render_list_params(render_list[RENDER_LIST_SECONDARY].elements.ptr(), render_list[RENDER_LIST_SECONDARY].element_info.ptr(), render_list[RENDER_LIST_SECONDARY].elements.size(), true, pass_mode, 0, true, false, rp_uniform_set);
		//regular forward for now
		Vector<Color> clear = {
			Color(0, 0, 0, 0),
			Color(0, 0, 0, 0),
			Color(0, 0, 0, 0),
			Color(0, 0, 0, 0),
			Color(0, 0, 0, 0)
		};

		RD::DrawListID draw_list = RD::get_singleton()->draw_list_begin(p_framebuffer, RD::DRAW_CLEAR_ALL, clear, 0.0f, 0, p_region);
		_render_list(draw_list, RD::get_singleton()->framebuffer_get_format(p_framebuffer), &render_list_params, 0, render_list_params.element_count);
		RD::get_singleton()->draw_list_end();
	}

	RD::get_singleton()->draw_command_end_label();
}

void RenderForwardClustered::_render_uv2(const PagedArray<RenderGeometryInstance *> &p_instances, RID p_framebuffer, const Rect2i &p_region) {
	RENDER_TIMESTAMP("Setup Rendering UV2");

	RD::get_singleton()->draw_command_begin_label("Render UV2");

	RenderSceneDataRD scene_data;
	scene_data.dual_paraboloid_side = 0;
	scene_data.material_uv2_mode = true;
	scene_data.opaque_prepass_threshold = 0.0;
	scene_data.emissive_exposure_normalization = -1.0;

	RenderDataRD render_data;
	render_data.scene_data = &scene_data;
	render_data.cluster_size = 1;
	render_data.cluster_max_elements = 32;
	render_data.instances = &p_instances;

	scene_shader.enable_advanced_shader_groups(SceneShaderForwardClustered::ADVANCED_FEATURE_MATERIAL);

	_update_render_base_uniform_set();

	Size2i screen_size = RD::get_singleton()->framebuffer_get_size(p_framebuffer);
	Size2i viewport_size = p_region.size;
	if (viewport_size == Size2()) {
		viewport_size = screen_size;
	}
	uint32_t uniform_buffer_index = _setup_environment(&render_data, true, screen_size, viewport_size, Color());

	PassMode pass_mode = PASS_MODE_DEPTH_MATERIAL;
	_fill_render_list(RENDER_LIST_SECONDARY, &render_data, pass_mode);
	render_list[RENDER_LIST_SECONDARY].sort_by_key();
	_fill_instance_data(RENDER_LIST_SECONDARY);
	_request_material_pass_groups(RENDER_LIST_SECONDARY);

	RID rp_uniform_set = _setup_render_pass_uniform_set(RENDER_LIST_SECONDARY, nullptr, false, RID(), RendererRD::MaterialStorage::get_singleton()->samplers_rd_get_default(), uniform_buffer_index);

	RENDER_TIMESTAMP("Render 3D Material");

	{
		RenderListParameters render_list_params(render_list[RENDER_LIST_SECONDARY].elements.ptr(), render_list[RENDER_LIST_SECONDARY].element_info.ptr(), render_list[RENDER_LIST_SECONDARY].elements.size(), true, pass_mode, 0, true, false, rp_uniform_set, true);
		//regular forward for now
		Vector<Color> clear = {
			Color(0, 0, 0, 0),
			Color(0, 0, 0, 0),
			Color(0, 0, 0, 0),
			Color(0, 0, 0, 0),
			Color(0, 0, 0, 0)
		};
		RD::DrawListID draw_list = RD::get_singleton()->draw_list_begin(p_framebuffer, RD::DRAW_CLEAR_ALL, clear, 0.0f, 0, p_region);

		const int uv_offset_count = 9;
		static const Vector2 uv_offsets[uv_offset_count] = {
			Vector2(-1, 1),
			Vector2(1, 1),
			Vector2(1, -1),
			Vector2(-1, -1),
			Vector2(-1, 0),
			Vector2(1, 0),
			Vector2(0, -1),
			Vector2(0, 1),
			Vector2(0, 0),

		};

		for (int i = 0; i < uv_offset_count; i++) {
			Vector2 ofs = uv_offsets[i];
			ofs.x /= p_region.size.width;
			ofs.y /= p_region.size.height;
			render_list_params.uv_offset = ofs;
			_render_list(draw_list, RD::get_singleton()->framebuffer_get_format(p_framebuffer), &render_list_params, 0, render_list_params.element_count); //first wireframe, for pseudo conservative
		}
		render_list_params.uv_offset = Vector2();
		render_list_params.force_wireframe = false;
		_render_list(draw_list, RD::get_singleton()->framebuffer_get_format(p_framebuffer), &render_list_params, 0, render_list_params.element_count); //second regular triangles

		RD::get_singleton()->draw_list_end();
	}

	RD::get_singleton()->draw_command_end_label();
}

void RenderForwardClustered::_render_sdfgi(Ref<RenderSceneBuffersRD> p_render_buffers, const Vector3i &p_from, const Vector3i &p_size, const AABB &p_bounds, const PagedArray<RenderGeometryInstance *> &p_instances, const RID &p_albedo_texture, const RID &p_emission_texture, const RID &p_emission_aniso_texture, const RID &p_geom_facing_texture, float p_exposure_normalization) {
	RENDER_TIMESTAMP("Render SDFGI");

	RD::get_singleton()->draw_command_begin_label("Render SDFGI Voxel");

	RenderSceneDataRD scene_data;

	RenderDataRD render_data;
	render_data.scene_data = &scene_data;
	render_data.cluster_size = 1;
	render_data.cluster_max_elements = 32;
	render_data.instances = &p_instances;

	_update_render_base_uniform_set();

	// Indicate pipelines for SDFGI are required.
	global_pipeline_data_required.use_sdfgi = true;

	PassMode pass_mode = PASS_MODE_SDF;
	// Cull once for all three projections. Keep a voxel of padding at the region boundary.
	const Vector3 cell = p_bounds.size / Vector3(p_size);
	const AABB region = p_bounds.grow(cell[cell.max_axis_index()]);
	fill_render_list_params.sdf_region = &region;
	_fill_render_list(RENDER_LIST_SECONDARY, &render_data, pass_mode);
	fill_render_list_params.sdf_region = nullptr;
	render_list[RENDER_LIST_SECONDARY].sort_by_key();
	_fill_instance_data(RENDER_LIST_SECONDARY);

	Vector3 half_size = p_bounds.size * 0.5;
	Vector3 center = p_bounds.position + half_size;

	//print_line("re-render " + p_from + " - " + p_size + " bounds " + p_bounds);
	for (int i = 0; i < 3; i++) {
		scene_state.ubo.sdf_offset[i] = p_from[i];
		scene_state.ubo.sdf_size[i] = p_size[i];
	}

	for (int i = 0; i < 3; i++) {
		Vector3 axis;
		axis[i] = 1.0;
		Vector3 up, right;
		int right_axis = (i + 1) % 3;
		int up_axis = (i + 2) % 3;
		up[up_axis] = 1.0;
		right[right_axis] = 1.0;

		Size2i fb_size;
		fb_size.x = p_size[right_axis];
		fb_size.y = p_size[up_axis];

		scene_data.cam_transform.origin = center + axis * half_size;
		scene_data.cam_transform.basis.set_column(0, right);
		scene_data.cam_transform.basis.set_column(1, up);
		scene_data.cam_transform.basis.set_column(2, axis);

		//print_line("pass: " + itos(i) + " xform " + scene_data.cam_transform);

		float h_size = half_size[right_axis];
		float v_size = half_size[up_axis];
		float d_size = half_size[i] * 2.0;
		scene_data.cam_projection.set_orthogonal(-h_size, h_size, -v_size, v_size, 0, d_size);
		//print_line("pass: " + itos(i) + " cam hsize: " + rtos(h_size) + " vsize: " + rtos(v_size) + " dsize " + rtos(d_size));

		Transform3D to_bounds;
		to_bounds.origin = p_bounds.position;
		to_bounds.basis.scale(p_bounds.size);

		RendererRD::MaterialStorage::store_transform(to_bounds.affine_inverse() * scene_data.cam_transform, scene_state.ubo.sdf_to_bounds);

		scene_data.emissive_exposure_normalization = p_exposure_normalization;
		uint32_t uniform_buffer_index = _setup_environment(&render_data, true, fb_size, fb_size, Color());

		RID rp_uniform_set = _setup_sdfgi_render_pass_uniform_set(p_albedo_texture, p_emission_texture, p_emission_aniso_texture, p_geom_facing_texture, RendererRD::MaterialStorage::get_singleton()->samplers_rd_get_default(), uniform_buffer_index);

		HashMap<Size2i, RID>::Iterator E = sdfgi_framebuffer_size_cache.find(fb_size);
		if (!E) {
			RID fb = RD::get_singleton()->framebuffer_create_empty(fb_size);
			E = sdfgi_framebuffer_size_cache.insert(fb_size, fb);
		}

		RenderListParameters render_list_params(render_list[RENDER_LIST_SECONDARY].elements.ptr(), render_list[RENDER_LIST_SECONDARY].element_info.ptr(), render_list[RENDER_LIST_SECONDARY].elements.size(), true, pass_mode, 0, true, false, rp_uniform_set, false);
		_render_list_with_draw_list(&render_list_params, E->value);
	}

	RD::get_singleton()->draw_command_end_label();
}

void RenderForwardClustered::base_uniforms_changed() {
	if (!render_base_uniform_set.is_null() && RD::get_singleton()->uniform_set_is_valid(render_base_uniform_set)) {
		RD::get_singleton()->free_rid(render_base_uniform_set);
	}
	render_base_uniform_set = RID();
}

void RenderForwardClustered::_update_render_base_uniform_set() {
	RendererRD::LightStorage *light_storage = RendererRD::LightStorage::get_singleton();

	if (render_base_uniform_set.is_null() || !RD::get_singleton()->uniform_set_is_valid(render_base_uniform_set) || (lightmap_texture_array_version != light_storage->lightmap_array_get_version())) {
		if (render_base_uniform_set.is_valid() && RD::get_singleton()->uniform_set_is_valid(render_base_uniform_set)) {
			RD::get_singleton()->free_rid(render_base_uniform_set);
		}

		lightmap_texture_array_version = light_storage->lightmap_array_get_version();

		Vector<RD::Uniform> uniforms;

		{
			RD::Uniform u;
			u.binding = 2;
			u.uniform_type = RD::UNIFORM_TYPE_SAMPLER;
			u.append_id(scene_shader.shadow_sampler);
			uniforms.push_back(u);
		}

		{
			RD::Uniform u;
			u.binding = 3;
			u.uniform_type = RD::UNIFORM_TYPE_STORAGE_BUFFER;
			u.append_id(RendererRD::LightStorage::get_singleton()->get_omni_light_buffer());
			uniforms.push_back(u);
		}
		{
			RD::Uniform u;
			u.binding = 4;
			u.uniform_type = RD::UNIFORM_TYPE_STORAGE_BUFFER;
			u.append_id(RendererRD::LightStorage::get_singleton()->get_spot_light_buffer());
			uniforms.push_back(u);
		}
		{
			RD::Uniform u;
			u.binding = 5;
			u.uniform_type = RD::UNIFORM_TYPE_STORAGE_BUFFER;
			u.append_id(RendererRD::LightStorage::get_singleton()->get_area_light_buffer());
			uniforms.push_back(u);
		}

		{
			RD::Uniform u;
			u.binding = 6;
			u.uniform_type = RD::UNIFORM_TYPE_STORAGE_BUFFER;
			u.append_id(RendererRD::LightStorage::get_singleton()->get_reflection_probe_buffer());
			uniforms.push_back(u);
		}
		{
			RD::Uniform u;
			u.binding = 7;
			u.uniform_type = RD::UNIFORM_TYPE_UNIFORM_BUFFER;
			u.append_id(RendererRD::LightStorage::get_singleton()->get_directional_light_buffer());
			uniforms.push_back(u);
		}
		{
			RD::Uniform u;
			u.binding = 8;
			u.uniform_type = RD::UNIFORM_TYPE_STORAGE_BUFFER;
			u.append_id(scene_state.lightmap_buffer);
			uniforms.push_back(u);
		}
		{
			RD::Uniform u;
			u.binding = 9;
			u.uniform_type = RD::UNIFORM_TYPE_STORAGE_BUFFER;
			u.append_id(scene_state.lightmap_capture_buffer);
			uniforms.push_back(u);
		}
		{
			RD::Uniform u;
			u.binding = 10;
			u.uniform_type = RD::UNIFORM_TYPE_TEXTURE;
			RID decal_atlas = RendererRD::TextureStorage::get_singleton()->decal_atlas_get_texture();
			u.append_id(decal_atlas);
			uniforms.push_back(u);
		}
		{
			RD::Uniform u;
			u.binding = 11;
			u.uniform_type = RD::UNIFORM_TYPE_TEXTURE;
			RID decal_atlas = RendererRD::TextureStorage::get_singleton()->decal_atlas_get_texture_srgb();
			u.append_id(decal_atlas);
			uniforms.push_back(u);
		}
		{
			RD::Uniform u;
			u.binding = 12;
			u.uniform_type = RD::UNIFORM_TYPE_STORAGE_BUFFER;
			u.append_id(RendererRD::TextureStorage::get_singleton()->get_decal_buffer());
			uniforms.push_back(u);
		}

		{
			RD::Uniform u;
			u.uniform_type = RD::UNIFORM_TYPE_STORAGE_BUFFER;
			u.binding = 13;
			u.append_id(RendererRD::MaterialStorage::get_singleton()->global_shader_uniforms_get_storage_buffer());
			uniforms.push_back(u);
		}

		{
			RD::Uniform u;
			u.uniform_type = RD::UNIFORM_TYPE_UNIFORM_BUFFER;
			u.binding = 14;
			u.append_id(sdfgi_get_ubo());
			uniforms.push_back(u);
		}

		{
			RD::Uniform u;
			u.binding = 15;
			u.uniform_type = RD::UNIFORM_TYPE_SAMPLER;
			u.append_id(RendererRD::MaterialStorage::get_singleton()->sampler_rd_get_default(RSE::CanvasItemTextureFilter::CANVAS_ITEM_TEXTURE_FILTER_LINEAR_WITH_MIPMAPS, RSE::CanvasItemTextureRepeat::CANVAS_ITEM_TEXTURE_REPEAT_DISABLED));
			uniforms.push_back(u);
		}

		{
			RD::Uniform u;
			u.binding = 16;
			u.uniform_type = RD::UNIFORM_TYPE_TEXTURE;
			u.append_id(best_fit_normal.texture);
			uniforms.push_back(u);
		}

		{
			RD::Uniform u;
			u.binding = 17;
			u.uniform_type = RD::UNIFORM_TYPE_TEXTURE;
			u.append_id(dfg_lut.texture);
			uniforms.push_back(u);
		}

		{ // Lookup-table for Area Lights - Linearly transformed cosines (LTC)
			if (ltc.lut1_texture.is_null() || ltc.lut2_texture.is_null()) {
				Ref<Image> lut1_image;
				int dimensions = LTC_LUT_DIMENSIONS;
				int lut1_bytes = 4 * dimensions * dimensions;
				size_t lut1_size = lut1_bytes * 4; // float

				Vector<uint8_t> lut1_data;
				lut1_data.resize(lut1_size);

				memcpy(lut1_data.ptrw(), LTC_LUT1, lut1_size);
				lut1_image = Image::create_from_data(dimensions, dimensions, false, Image::FORMAT_RGBAF, lut1_data);

				ltc.lut1_texture = RS::get_singleton()->texture_2d_create(lut1_image);

				int lut2_bytes = 4 * dimensions * dimensions;
				size_t lut2_size = lut2_bytes * 4;

				Ref<Image> lut2_image;
				Vector<uint8_t> lut2_data;
				lut2_data.resize(lut2_size);

				memcpy(lut2_data.ptrw(), LTC_LUT2, lut2_size);
				lut2_image = Image::create_from_data(dimensions, dimensions, false, Image::FORMAT_RGBAF, lut2_data);

				ltc.lut2_texture = RS::get_singleton()->texture_2d_create(lut2_image);
			}
		}

		{
			RD::Uniform u;
			u.binding = 18;
			u.uniform_type = RD::UNIFORM_TYPE_TEXTURE;
			u.append_id(RendererRD::TextureStorage::get_singleton()->texture_get_rd_texture(ltc.lut1_texture));
			uniforms.push_back(u);
		}

		{
			RD::Uniform u;
			u.binding = 19;
			u.uniform_type = RD::UNIFORM_TYPE_TEXTURE;
			u.append_id(RendererRD::TextureStorage::get_singleton()->texture_get_rd_texture(ltc.lut2_texture));
			uniforms.push_back(u);
		}

		{
			RD::Uniform u;
			u.binding = 20;
			u.uniform_type = RD::UNIFORM_TYPE_TEXTURE;
			RID area_light_atlas = RendererRD::TextureStorage::get_singleton()->area_light_atlas_get_texture();
			u.append_id(area_light_atlas);
			uniforms.push_back(u);
		}
		{
			RD::Uniform u;
			u.binding = 21;
			u.uniform_type = RD::UNIFORM_TYPE_TEXTURE;
			u.append_id(volumetric_fog_noise_get_texture());
			uniforms.push_back(u);
		}

		render_base_uniform_set = RD::get_singleton()->uniform_set_create(uniforms, scene_shader.default_shader_rd, SCENE_UNIFORM_SET);
	}
}

void RenderForwardClustered::_slot_buffers_append_uniforms(LocalVector<RD::Uniform> &r_uniforms) {
	instance_slot_buffer.ensure(instance_slots.data.size());
	surface_slot_buffer.ensure(surface_slots.data.size());
	{
		RD::Uniform u;
		// 37 and 38 are upstream's contact shadows and texture streaming feedback, 39-44 ours (scene_forward_clustered_inc.glsl).
		u.binding = 45;
		u.uniform_type = RD::UNIFORM_TYPE_STORAGE_BUFFER_DYNAMIC;
		u.append_id(instance_slot_buffer.buffer);
		r_uniforms.push_back(u);
	}
	{
		RD::Uniform u;
		u.binding = 46;
		u.uniform_type = RD::UNIFORM_TYPE_STORAGE_BUFFER_DYNAMIC;
		u.append_id(surface_slot_buffer.buffer);
		r_uniforms.push_back(u);
	}
}

RID RenderForwardClustered::_setup_render_pass_uniform_set(RenderListType p_render_list, const RenderDataRD *p_render_data, bool p_is_multiview, RID p_radiance_texture, const RendererRD::MaterialStorage::Samplers &p_samplers, uint32_t p_uniform_buffer_index, bool p_use_directional_shadow_atlas) {
	RendererRD::TextureStorage *texture_storage = RendererRD::TextureStorage::get_singleton();
	RendererRD::LightStorage *light_storage = RendererRD::LightStorage::get_singleton();

	bool is_multiview = p_is_multiview;

	Ref<RenderSceneBuffersRD> rb; // handy for not having to fully type out p_render_data->render_buffers all the time...
	Ref<RenderBufferDataForwardClustered> rb_data;
	if (p_render_data && p_render_data->render_buffers.is_valid()) {
		rb = p_render_data->render_buffers;
		if (rb->has_custom_data(RB_SCOPE_FORWARD_CLUSTERED)) {
			// Our forward clustered custom data buffer will only be available when we're rendering our normal view.
			// This will not be available when rendering reflection probes.
			rb_data = rb->get_custom_data(RB_SCOPE_FORWARD_CLUSTERED);
		}
	}

	//default render buffer and scene state uniform set

	thread_local LocalVector<RD::Uniform> uniforms;
	uniforms.clear();

	{
		RD::Uniform u;
		u.binding = 0;
		u.uniform_type = RD::UNIFORM_TYPE_UNIFORM_BUFFER;
		u.append_id(scene_state.uniform_buffers[p_uniform_buffer_index]);
		uniforms.push_back(u);
	}
	{
		RD::Uniform u;
		u.binding = 1;
		u.uniform_type = RD::UNIFORM_TYPE_UNIFORM_BUFFER;
		u.append_id(scene_state.implementation_uniform_buffers[p_uniform_buffer_index]);
		uniforms.push_back(u);
	}
	{
		RD::Uniform u;
		u.binding = 2;
		u.uniform_type = RD::UNIFORM_TYPE_STORAGE_BUFFER_DYNAMIC;
		if (scene_state.instance_buffer[p_render_list].get_size(0u) == 0u) {
			// Any buffer will do since it's not used, so just create one.
			// We can't use scene_shader.default_vec4_xform_buffer because it's not dynamic.
			scene_state.instance_buffer[p_render_list].set_storage_size(0u, INSTANCE_DATA_BUFFER_MIN_SIZE * sizeof(SceneState::ElementData));
			scene_state.instance_buffer[p_render_list].prepare_for_upload();
		}
		RID instance_buffer = scene_state.instance_buffer[p_render_list]._get(0u);
		u.append_id(instance_buffer);
		uniforms.push_back(u);
	}
	_slot_buffers_append_uniforms(uniforms);
	{
		RID radiance_texture;
		if (p_radiance_texture.is_valid()) {
			radiance_texture = p_radiance_texture;
		} else {
			radiance_texture = texture_storage->texture_rd_get_default(is_using_radiance_octmap_array() ? RendererRD::TextureStorage::DEFAULT_RD_TEXTURE_2D_ARRAY_BLACK : RendererRD::TextureStorage::DEFAULT_RD_TEXTURE_BLACK);
		}
		RD::Uniform u;
		u.binding = 3;
		u.uniform_type = RD::UNIFORM_TYPE_TEXTURE;
		u.append_id(radiance_texture);
		uniforms.push_back(u);
	}
	{
		RID ref_texture = (p_render_data && p_render_data->reflection_atlas.is_valid()) ? light_storage->reflection_atlas_get_texture(p_render_data->reflection_atlas) : RID();
		RD::Uniform u;
		u.binding = 4;
		u.uniform_type = RD::UNIFORM_TYPE_TEXTURE;
		if (ref_texture.is_valid()) {
			u.append_id(ref_texture);
		} else {
			u.append_id(texture_storage->texture_rd_get_default(RendererRD::TextureStorage::DEFAULT_RD_TEXTURE_2D_ARRAY_BLACK));
		}
		uniforms.push_back(u);
	}
	{
		RD::Uniform u;
		u.binding = 5;
		u.uniform_type = RD::UNIFORM_TYPE_TEXTURE;
		RID texture;
		if (p_render_data && p_render_data->shadow_atlas.is_valid()) {
			texture = RendererRD::LightStorage::get_singleton()->shadow_atlas_get_texture(p_render_data->shadow_atlas);
		}
		if (!texture.is_valid()) {
			texture = texture_storage->texture_rd_get_default(RendererRD::TextureStorage::DEFAULT_RD_TEXTURE_DEPTH);
		}
		u.append_id(texture);
		uniforms.push_back(u);
	}
	{
		RD::Uniform u;
		u.binding = 6;
		u.uniform_type = RD::UNIFORM_TYPE_TEXTURE;
		if (p_use_directional_shadow_atlas && RendererRD::LightStorage::get_singleton()->directional_shadow_get_texture().is_valid()) {
			u.append_id(RendererRD::LightStorage::get_singleton()->directional_shadow_get_texture());
		} else {
			u.append_id(texture_storage->texture_rd_get_default(RendererRD::TextureStorage::DEFAULT_RD_TEXTURE_DEPTH));
		}
		uniforms.push_back(u);
	}
	{
		Vector<RID> textures;
		textures.resize(scene_state.max_lightmaps * 2);

		RID default_tex = texture_storage->texture_rd_get_default(RendererRD::TextureStorage::DEFAULT_RD_TEXTURE_2D_ARRAY_WHITE);
		for (uint32_t i = 0; i < scene_state.max_lightmaps * 2; i++) {
			uint32_t current_lightmap_index = i < scene_state.max_lightmaps ? i : i - scene_state.max_lightmaps;

			if (p_render_data && current_lightmap_index < p_render_data->lightmaps->size()) {
				RID base = light_storage->lightmap_instance_get_lightmap((*p_render_data->lightmaps)[current_lightmap_index]);
				RID texture;

				if (i < scene_state.max_lightmaps) {
					// Lightmap
					texture = light_storage->lightmap_get_texture(base);
				} else {
					// Shadowmask
					texture = light_storage->shadowmask_get_texture(base);
				}

				if (texture.is_valid()) {
					RID rd_texture = texture_storage->texture_get_rd_texture(texture);
					textures.write[i] = rd_texture;
					continue;
				}
			}

			textures.write[i] = default_tex;
		}
		RD::Uniform u(RD::UNIFORM_TYPE_TEXTURE, 7, textures);
		uniforms.push_back(u);
	}
	{
		RD::Uniform u;
		u.binding = 8;
		u.uniform_type = RD::UNIFORM_TYPE_TEXTURE;
		RID default_tex = texture_storage->texture_rd_get_default(RendererRD::TextureStorage::DEFAULT_RD_TEXTURE_3D_WHITE);
		for (int i = 0; i < MAX_VOXEL_GI_INSTANCESS; i++) {
			if (p_render_data && i < (int)p_render_data->voxel_gi_instances->size()) {
				RID tex = gi.voxel_gi_instance_get_texture((*p_render_data->voxel_gi_instances)[i]);
				if (!tex.is_valid()) {
					tex = default_tex;
				}
				u.append_id(tex);
			} else {
				u.append_id(default_tex);
			}
		}

		uniforms.push_back(u);
	}

	{
		RD::Uniform u;
		u.binding = 9;
		u.uniform_type = RD::UNIFORM_TYPE_STORAGE_BUFFER;
		RID cb = (p_render_data && p_render_data->cluster_buffer.is_valid()) ? p_render_data->cluster_buffer : scene_shader.default_vec4_xform_buffer;
		u.append_id(cb);
		uniforms.push_back(u);
	}

	{
		RD::Uniform u;
		u.binding = 10;
		u.uniform_type = RD::UNIFORM_TYPE_SAMPLER;
		u.append_id(decals_get_sampler(p_samplers));
		uniforms.push_back(u);
	}

	{
		RD::Uniform u;
		u.binding = 11;
		u.uniform_type = RD::UNIFORM_TYPE_SAMPLER;
		u.append_id(light_projectors_get_sampler(p_samplers));
		uniforms.push_back(u);
	}

	p_samplers.append_uniforms(uniforms, 12);

	{
		RD::Uniform u;
		u.binding = 24;
		u.uniform_type = RD::UNIFORM_TYPE_TEXTURE;
		RID texture;
		if (rb.is_valid() && rb->has_texture(RB_SCOPE_BUFFERS, RB_TEX_BACK_DEPTH)) {
			texture = rb->get_texture(RB_SCOPE_BUFFERS, RB_TEX_BACK_DEPTH);
		} else {
			texture = texture_storage->texture_rd_get_default(is_multiview ? RendererRD::TextureStorage::DEFAULT_RD_TEXTURE_2D_ARRAY_DEPTH : RendererRD::TextureStorage::DEFAULT_RD_TEXTURE_DEPTH);
		}
		u.append_id(texture);
		uniforms.push_back(u);
	}
	{
		RD::Uniform u;
		u.binding = 25;
		u.uniform_type = RD::UNIFORM_TYPE_TEXTURE;
		RID bbt = rb_data.is_valid() ? rb->get_back_buffer_texture() : RID();
		RID texture = bbt.is_valid() ? bbt : texture_storage->texture_rd_get_default(is_multiview ? RendererRD::TextureStorage::DEFAULT_RD_TEXTURE_2D_ARRAY_BLACK : RendererRD::TextureStorage::DEFAULT_RD_TEXTURE_BLACK);
		u.append_id(texture);
		uniforms.push_back(u);
	}

	{
		RD::Uniform u;
		u.binding = 26;
		u.uniform_type = RD::UNIFORM_TYPE_TEXTURE;
		RID texture = rb_data.is_valid() && rb_data->has_normal_roughness() ? rb_data->get_normal_roughness() : texture_storage->texture_rd_get_default(is_multiview ? RendererRD::TextureStorage::DEFAULT_RD_TEXTURE_2D_ARRAY_NORMAL : RendererRD::TextureStorage::DEFAULT_RD_TEXTURE_NORMAL);
		u.append_id(texture);
		uniforms.push_back(u);
	}

	{
		RD::Uniform u;
		u.binding = 27;
		u.uniform_type = RD::UNIFORM_TYPE_TEXTURE;
		RID aot = rb.is_valid() && rb->has_texture(RB_SCOPE_SSAO, RB_FINAL) ? rb->get_texture(RB_SCOPE_SSAO, RB_FINAL) : RID();
		RID texture = aot.is_valid() ? aot : texture_storage->texture_rd_get_default(is_multiview ? RendererRD::TextureStorage::DEFAULT_RD_TEXTURE_2D_ARRAY_BLACK : RendererRD::TextureStorage::DEFAULT_RD_TEXTURE_BLACK);
		u.append_id(texture);
		uniforms.push_back(u);
	}

	{
		RD::Uniform u;
		u.binding = 28;
		u.uniform_type = RD::UNIFORM_TYPE_TEXTURE;
		RID texture = rb_data.is_valid() && rb->has_texture(RB_SCOPE_GI, RB_TEX_AMBIENT) ? rb->get_texture(RB_SCOPE_GI, RB_TEX_AMBIENT) : texture_storage->texture_rd_get_default(is_multiview ? RendererRD::TextureStorage::DEFAULT_RD_TEXTURE_2D_ARRAY_BLACK : RendererRD::TextureStorage::DEFAULT_RD_TEXTURE_BLACK);
		u.append_id(texture);
		uniforms.push_back(u);
	}

	{
		RD::Uniform u;
		u.binding = 29;
		u.uniform_type = RD::UNIFORM_TYPE_TEXTURE;
		RID texture = rb_data.is_valid() && rb->has_texture(RB_SCOPE_GI, RB_TEX_REFLECTION) ? rb->get_texture(RB_SCOPE_GI, RB_TEX_REFLECTION) : texture_storage->texture_rd_get_default(is_multiview ? RendererRD::TextureStorage::DEFAULT_RD_TEXTURE_2D_ARRAY_BLACK : RendererRD::TextureStorage::DEFAULT_RD_TEXTURE_BLACK);
		u.append_id(texture);
		uniforms.push_back(u);
	}
	{
		RD::Uniform u;
		u.binding = 30;
		u.uniform_type = RD::UNIFORM_TYPE_TEXTURE;
		RID t;
		if (rb.is_valid() && rb->has_custom_data(RB_SCOPE_SDFGI)) {
			Ref<RendererRD::GI::SDFGI> sdfgi = rb->get_custom_data(RB_SCOPE_SDFGI);
			t = sdfgi->lightprobe_texture;
		}
		if (t.is_null()) {
			t = texture_storage->texture_rd_get_default(RendererRD::TextureStorage::DEFAULT_RD_TEXTURE_2D_ARRAY_WHITE);
		}
		u.append_id(t);
		uniforms.push_back(u);
	}
	{
		RD::Uniform u;
		u.binding = 31;
		u.uniform_type = RD::UNIFORM_TYPE_TEXTURE;
		RID t;
		if (rb.is_valid() && rb->has_custom_data(RB_SCOPE_SDFGI)) {
			Ref<RendererRD::GI::SDFGI> sdfgi = rb->get_custom_data(RB_SCOPE_SDFGI);
			t = sdfgi->occlusion_texture;
		}
		if (t.is_null()) {
			t = texture_storage->texture_rd_get_default(RendererRD::TextureStorage::DEFAULT_RD_TEXTURE_3D_WHITE);
		}
		u.append_id(t);
		uniforms.push_back(u);
	}
	{
		RD::Uniform u;
		u.binding = 32;
		u.uniform_type = RD::UNIFORM_TYPE_UNIFORM_BUFFER;
		RID voxel_gi;
		if (rb.is_valid() && rb->has_custom_data(RB_SCOPE_GI)) {
			Ref<RendererRD::GI::RenderBuffersGI> rbgi = rb->get_custom_data(RB_SCOPE_GI);
			voxel_gi = rbgi->get_voxel_gi_buffer();
		}
		u.append_id(voxel_gi.is_valid() ? voxel_gi : render_buffers_get_default_voxel_gi_buffer());
		uniforms.push_back(u);
	}
	{
		RD::Uniform u;
		u.binding = 33;
		u.uniform_type = RD::UNIFORM_TYPE_TEXTURE;
		RID vfog;
		Ref<RendererRD::Fog::VolumetricFog> fog = rb_data.is_valid() ? RendererRD::Fog::get_active(rb.ptr(), p_render_data->environment) : Ref<RendererRD::Fog::VolumetricFog>();
		if (fog.is_valid()) {
			vfog = fog->fog_map;
			if (vfog.is_null()) {
				vfog = texture_storage->texture_rd_get_default(RendererRD::TextureStorage::DEFAULT_RD_TEXTURE_3D_WHITE);
			}
		} else {
			vfog = texture_storage->texture_rd_get_default(RendererRD::TextureStorage::DEFAULT_RD_TEXTURE_3D_WHITE);
		}
		u.append_id(vfog);
		uniforms.push_back(u);
	}
	{
		RD::Uniform u;
		u.binding = 34;
		u.uniform_type = RD::UNIFORM_TYPE_TEXTURE;
		RID ssil = rb.is_valid() && rb->has_texture(RB_SCOPE_SSIL, RB_FINAL) ? rb->get_texture(RB_SCOPE_SSIL, RB_FINAL) : RID();
		RID texture = ssil.is_valid() ? ssil : texture_storage->texture_rd_get_default(is_multiview ? RendererRD::TextureStorage::DEFAULT_RD_TEXTURE_2D_ARRAY_BLACK : RendererRD::TextureStorage::DEFAULT_RD_TEXTURE_BLACK);
		u.append_id(texture);
		uniforms.push_back(u);
	}
	{
		RD::Uniform u;
		u.binding = 35;
		u.uniform_type = RD::UNIFORM_TYPE_TEXTURE;

		RID ssr;
		if (rb_data.is_valid()) {
			if (rb_data->ss_effects_data.ssr.half_size) {
				if (rb->has_texture(RB_SCOPE_SSR, RB_FINAL)) {
					ssr = rb->get_texture(RB_SCOPE_SSR, RB_FINAL);
				}
			} else {
				if (rb->has_texture(RB_SCOPE_SSR, RB_SSR)) {
					ssr = rb->get_texture(RB_SCOPE_SSR, RB_SSR);
				}
			}
		}

		if (p_render_list == RENDER_LIST_ALPHA && front_layer_reflection.is_valid()) {
			ssr = front_layer_reflection;
		}
		RID texture = ssr.is_valid() ? ssr : texture_storage->texture_rd_get_default(is_multiview ? RendererRD::TextureStorage::DEFAULT_RD_TEXTURE_2D_ARRAY_BLACK : RendererRD::TextureStorage::DEFAULT_RD_TEXTURE_BLACK);
		u.append_id(texture);
		uniforms.push_back(u);
	}
	{
		RD::Uniform u;
		u.binding = 36;
		u.uniform_type = RD::UNIFORM_TYPE_TEXTURE;

		RID ssr_mip_level = (rb_data.is_valid() && !rb_data->ss_effects_data.ssr.half_size && rb->has_texture(RB_SCOPE_SSR, RB_MIP_LEVEL)) ? rb->get_texture(RB_SCOPE_SSR, RB_MIP_LEVEL) : RID();
		RID texture = ssr_mip_level.is_valid() ? ssr_mip_level : texture_storage->texture_rd_get_default(is_multiview ? RendererRD::TextureStorage::DEFAULT_RD_TEXTURE_2D_ARRAY_BLACK : RendererRD::TextureStorage::DEFAULT_RD_TEXTURE_BLACK);
		u.append_id(texture);
		uniforms.push_back(u);
	}
	{
		RD::Uniform u;
		u.binding = 37;
		u.uniform_type = RD::UNIFORM_TYPE_TEXTURE;

		RID sscs;
		if (rb_data.is_valid()) {
			if (rb->has_texture(RB_SCOPE_SSCS, RB_SSCS)) {
				sscs = rb->get_texture(RB_SCOPE_SSCS, RB_SSCS);
			}
		}

		RID texture = sscs.is_valid() ? sscs : texture_storage->texture_rd_get_default(RendererRD::TextureStorage::DEFAULT_RD_TEXTURE_2D_ARRAY_BLACK);
		u.append_id(texture);
		uniforms.push_back(u);
	}
	if (raster_rt_shadows_enabled) {
		// The traced shadow mask of the opaque surfaces: the opaque passes read it at the pixel it was traced for, the others
		// the shadow maps (SCREEN_SPACE_EFFECTS_FLAGS_USE_RT_SHADOW_MASK, set for the opaque passes' scene data only, unless
		// the mask holds light only: raster_rt_shadow_mask_lit).
		RD::Uniform u;
		u.binding = 47;
		u.uniform_type = RD::UNIFORM_TYPE_TEXTURE;
		// Only this view's live mask: one freed since (its view's buffers reconfigured, a new size) reads as lit.
		const bool mask_live = raster_rt_shadow_mask.is_valid() && RD::get_singleton()->texture_is_valid(raster_rt_shadow_mask);
		u.append_id(mask_live ? raster_rt_shadow_mask : texture_storage->texture_rd_get_default(RendererRD::TextureStorage::DEFAULT_RD_TEXTURE_2D_ARRAY_WHITE));
		uniforms.push_back(u);
	}
#ifdef MODULE_TEXTURE_STREAMING_ENABLED
	{
		RD::Uniform u;
		u.binding = 38;
		u.uniform_type = RD::UNIFORM_TYPE_STORAGE_BUFFER;
		RID instance_buffer = TextureStreaming::get_singleton()->feedback_buffer_get_uniform_rid();
		if (instance_buffer.is_null()) {
			instance_buffer = scene_shader.default_material_feedback_buffer;
		}
		u.append_id(instance_buffer);
		uniforms.push_back(u);
	}
#endif // MODULE_TEXTURE_STREAMING_ENABLED

	{
		RD::Uniform u;
		u.binding = 42;
		u.uniform_type = RD::UNIFORM_TYPE_TEXTURE;
		// Only the passes of a render (p_render_data) light anything. The others (depth prepass, shadows, SDFGI, material
		// bakes) are built before this render's update_light_buffers(), so they would get the projector of whichever
		// render ran last (a SubViewport's), and its texture would become a dependency of every shadow pass.
		const RID projector = p_render_data != nullptr ? light_storage->get_directional_projector_texture() : RID();
		u.append_id(projector.is_valid() ? projector : texture_storage->texture_rd_get_default(RendererRD::TextureStorage::DEFAULT_RD_TEXTURE_WHITE));
		uniforms.push_back(u);
	}

	if (sdfgi_forward_reflections) {
		// SDFGI_FORWARD_REFLECTIONS: the cascades through which the forward pass traces its reflections, as
		// GI::process_gi() binds them for gi.glsl (the default texture where this render has no SDFGI).
		Ref<RendererRD::GI::SDFGI> sdfgi;
		if (rb.is_valid() && rb->has_custom_data(RB_SCOPE_SDFGI)) {
			sdfgi = rb->get_custom_data(RB_SCOPE_SDFGI);
		}
		const RID default_tex = texture_storage->texture_rd_get_default(RendererRD::TextureStorage::DEFAULT_RD_TEXTURE_3D_WHITE);
		RD::Uniform sdf_cascades;
		sdf_cascades.binding = 43;
		sdf_cascades.uniform_type = RD::UNIFORM_TYPE_TEXTURE;
		RD::Uniform light_cascades;
		light_cascades.binding = 44;
		light_cascades.uniform_type = RD::UNIFORM_TYPE_TEXTURE;
		for (uint32_t i = 0; i < RendererRD::GI::SDFGI::MAX_CASCADES; i++) {
			const bool has_cascade = sdfgi.is_valid() && i < sdfgi->cascades.size();
			sdf_cascades.append_id(has_cascade ? sdfgi->cascades[i].sdf_tex : default_tex);
			light_cascades.append_id(has_cascade ? sdfgi->cascades[i].light_tex : default_tex);
		}
		uniforms.push_back(sdf_cascades);
		uniforms.push_back(light_cascades);
	}

	if (rt_shadow_tlas.is_valid()) {
		// The USE_RT_SHADOWS variants' TLAS, which the other variants do not declare: set by the caller for their sets only.
		RD::Uniform u;
		u.binding = 39;
		u.uniform_type = RD::UNIFORM_TYPE_ACCELERATION_STRUCTURE;
		u.append_id(rt_shadow_tlas);
		uniforms.push_back(u);
		uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 40, rt_shadow_geometry_buffer));
		uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 41, rt_shadow_material_buffer));
		return UniformSetCacheRD::get_singleton()->get_cache_vec(scene_shader.default_shader_rt_shadows_rd, RENDER_PASS_UNIFORM_SET, uniforms);
	}

	return UniformSetCacheRD::get_singleton()->get_cache_vec(scene_shader.get_default_shader_rd(is_multiview), RENDER_PASS_UNIFORM_SET, uniforms);
}

RID RenderForwardClustered::_setup_sdfgi_render_pass_uniform_set(RID p_albedo_texture, RID p_emission_texture, RID p_emission_aniso_texture, RID p_geom_facing_texture, const RendererRD::MaterialStorage::Samplers &p_samplers, uint32_t p_uniform_buffer_index) {
	RendererRD::TextureStorage *texture_storage = RendererRD::TextureStorage::get_singleton();
	thread_local LocalVector<RD::Uniform> uniforms;
	uniforms.clear();

	{
		RD::Uniform u;
		u.binding = 0;
		u.uniform_type = RD::UNIFORM_TYPE_UNIFORM_BUFFER;
		u.append_id(scene_state.uniform_buffers[p_uniform_buffer_index]);
		uniforms.push_back(u);
	}
	{
		RD::Uniform u;
		u.binding = 1;
		u.uniform_type = RD::UNIFORM_TYPE_UNIFORM_BUFFER;
		u.append_id(scene_state.implementation_uniform_buffers[p_uniform_buffer_index]);
		uniforms.push_back(u);
	}
	{
		RD::Uniform u;
		u.binding = 2;
		u.uniform_type = RD::UNIFORM_TYPE_STORAGE_BUFFER_DYNAMIC;
		if (scene_state.instance_buffer[RENDER_LIST_SECONDARY].get_size(0u) == 0u) {
			// Any buffer will do since it's not used, so just create one.
			// We can't use scene_shader.default_vec4_xform_buffer because it's not dynamic.
			scene_state.instance_buffer[RENDER_LIST_SECONDARY].set_storage_size(0u, INSTANCE_DATA_BUFFER_MIN_SIZE * sizeof(SceneState::ElementData));
			scene_state.instance_buffer[RENDER_LIST_SECONDARY].prepare_for_upload();
		}
		RID instance_buffer = scene_state.instance_buffer[RENDER_LIST_SECONDARY]._get(0u);
		u.append_id(instance_buffer);
		uniforms.push_back(u);
	}
	_slot_buffers_append_uniforms(uniforms);
	{
		// No radiance texture.
		RID radiance_texture = texture_storage->texture_rd_get_default(is_using_radiance_octmap_array() ? RendererRD::TextureStorage::DEFAULT_RD_TEXTURE_2D_ARRAY_BLACK : RendererRD::TextureStorage::DEFAULT_RD_TEXTURE_BLACK);
		RD::Uniform u;
		u.binding = 3;
		u.uniform_type = RD::UNIFORM_TYPE_TEXTURE;
		u.append_id(radiance_texture);
		uniforms.push_back(u);
	}

	{
		// No reflection atlas.
		RID ref_texture = texture_storage->texture_rd_get_default(RendererRD::TextureStorage::DEFAULT_RD_TEXTURE_2D_ARRAY_BLACK);
		RD::Uniform u;
		u.binding = 4;
		u.uniform_type = RD::UNIFORM_TYPE_TEXTURE;
		u.append_id(ref_texture);
		uniforms.push_back(u);
	}

	{
		// No shadow atlas.
		RD::Uniform u;
		u.binding = 5;
		u.uniform_type = RD::UNIFORM_TYPE_TEXTURE;
		RID texture = texture_storage->texture_rd_get_default(RendererRD::TextureStorage::DEFAULT_RD_TEXTURE_DEPTH);
		u.append_id(texture);
		uniforms.push_back(u);
	}

	{
		// No directional shadow atlas.
		RD::Uniform u;
		u.binding = 6;
		u.uniform_type = RD::UNIFORM_TYPE_TEXTURE;
		RID texture = texture_storage->texture_rd_get_default(RendererRD::TextureStorage::DEFAULT_RD_TEXTURE_DEPTH);
		u.append_id(texture);
		uniforms.push_back(u);
	}

	{
		// No Lightmaps
		RD::Uniform u;
		u.binding = 7;
		u.uniform_type = RD::UNIFORM_TYPE_TEXTURE;

		RID default_tex = texture_storage->texture_rd_get_default(RendererRD::TextureStorage::DEFAULT_RD_TEXTURE_2D_ARRAY_WHITE);
		for (uint32_t i = 0; i < scene_state.max_lightmaps * 2; i++) {
			u.append_id(default_tex);
		}

		uniforms.push_back(u);
	}

	{
		// No VoxelGIs
		RD::Uniform u;
		u.binding = 8;
		u.uniform_type = RD::UNIFORM_TYPE_TEXTURE;

		RID default_tex = texture_storage->texture_rd_get_default(RendererRD::TextureStorage::DEFAULT_RD_TEXTURE_3D_WHITE);
		for (int i = 0; i < MAX_VOXEL_GI_INSTANCESS; i++) {
			u.append_id(default_tex);
		}

		uniforms.push_back(u);
	}

	{
		RD::Uniform u;
		u.binding = 9;
		u.uniform_type = RD::UNIFORM_TYPE_STORAGE_BUFFER;
		RID cb = scene_shader.default_vec4_xform_buffer;
		u.append_id(cb);
		uniforms.push_back(u);
	}

	{
		RD::Uniform u;
		u.binding = 10;
		u.uniform_type = RD::UNIFORM_TYPE_SAMPLER;
		u.append_id(decals_get_sampler(p_samplers));
		uniforms.push_back(u);
	}

	{
		RD::Uniform u;
		u.binding = 11;
		u.uniform_type = RD::UNIFORM_TYPE_SAMPLER;
		u.append_id(light_projectors_get_sampler(p_samplers));
		uniforms.push_back(u);
	}

	p_samplers.append_uniforms(uniforms, 12);

	// actual sdfgi stuff

	{
		RD::Uniform u;
		u.uniform_type = RD::UNIFORM_TYPE_IMAGE;
		u.binding = 24;
		u.append_id(p_albedo_texture);
		uniforms.push_back(u);
	}
	{
		RD::Uniform u;
		u.uniform_type = RD::UNIFORM_TYPE_IMAGE;
		u.binding = 25;
		u.append_id(p_emission_texture);
		uniforms.push_back(u);
	}
	{
		RD::Uniform u;
		u.uniform_type = RD::UNIFORM_TYPE_IMAGE;
		u.binding = 26;
		u.append_id(p_emission_aniso_texture);
		uniforms.push_back(u);
	}
	{
		RD::Uniform u;
		u.uniform_type = RD::UNIFORM_TYPE_IMAGE;
		u.binding = 27;
		u.append_id(p_geom_facing_texture);
		uniforms.push_back(u);
	}
	{
		RD::Uniform u;
		u.binding = 38;
		u.uniform_type = RD::UNIFORM_TYPE_STORAGE_BUFFER;
		RID instance_buffer = scene_shader.default_material_feedback_buffer;
		u.append_id(instance_buffer);
		uniforms.push_back(u);
	}

	if (scene_shader.default_shader_sdfgi_rd.is_null()) {
		// The variant for SDF from the default material should only be retrieved when SDFGI is required.
		ERR_FAIL_NULL_V(scene_shader.default_material_shader_ptr, RID());
		scene_shader.enable_advanced_shader_groups(SceneShaderForwardClustered::ADVANCED_FEATURE_SDF);
		scene_shader.default_shader_sdfgi_rd = scene_shader.default_material_shader_ptr->get_shader_variant(SceneShaderForwardClustered::PIPELINE_VERSION_DEPTH_PASS_WITH_SDF, 0, true);
		ERR_FAIL_COND_V(scene_shader.default_shader_sdfgi_rd.is_null(), RID());
	}

	return UniformSetCacheRD::get_singleton()->get_cache_vec(scene_shader.default_shader_sdfgi_rd, RENDER_PASS_UNIFORM_SET, uniforms);
}

RID RenderForwardClustered::_render_buffers_get_normal_texture(Ref<RenderSceneBuffersRD> p_render_buffers) {
	Ref<RenderBufferDataForwardClustered> rb_data = p_render_buffers->get_custom_data(RB_SCOPE_FORWARD_CLUSTERED);

	return rb_data->get_normal_roughness();
}

RID RenderForwardClustered::_render_buffers_get_velocity_texture(Ref<RenderSceneBuffersRD> p_render_buffers) {
	return p_render_buffers->get_velocity_buffer(false);
}

void RenderForwardClustered::environment_set_ssao_quality(RSE::EnvironmentSSAOQuality p_quality, bool p_half_size, float p_adaptive_target, int p_blur_passes, float p_fadeout_from, float p_fadeout_to) {
	ERR_FAIL_NULL(ss_effects);
	ERR_FAIL_COND(p_quality < RSE::EnvironmentSSAOQuality::ENV_SSAO_QUALITY_VERY_LOW || p_quality > RSE::EnvironmentSSAOQuality::ENV_SSAO_QUALITY_ULTRA);
	ss_effects->ssao_set_quality(p_quality, p_half_size, p_adaptive_target, p_blur_passes, p_fadeout_from, p_fadeout_to);
}

void RenderForwardClustered::environment_set_ssil_quality(RSE::EnvironmentSSILQuality p_quality, bool p_half_size, float p_adaptive_target, int p_blur_passes, float p_fadeout_from, float p_fadeout_to) {
	ERR_FAIL_NULL(ss_effects);
	ERR_FAIL_COND(p_quality < RSE::EnvironmentSSILQuality::ENV_SSIL_QUALITY_VERY_LOW || p_quality > RSE::EnvironmentSSILQuality::ENV_SSIL_QUALITY_ULTRA);
	ss_effects->ssil_set_quality(p_quality, p_half_size, p_adaptive_target, p_blur_passes, p_fadeout_from, p_fadeout_to);
}

void RenderForwardClustered::environment_set_ssr_half_size(bool p_half_size) {
	ERR_FAIL_NULL(ss_effects);
	ss_effects->ssr_set_half_size(p_half_size);
}

void RenderForwardClustered::environment_set_ssr_roughness_quality(RSE::EnvironmentSSRRoughnessQuality p_quality) {
	WARN_PRINT_ONCE("environment_set_ssr_roughness_quality has been deprecated and no longer does anything.");
}

void RenderForwardClustered::sub_surface_scattering_set_quality(RSE::SubSurfaceScatteringQuality p_quality) {
	ERR_FAIL_NULL(ss_effects);
	ERR_FAIL_COND(p_quality < RSE::SubSurfaceScatteringQuality::SUB_SURFACE_SCATTERING_QUALITY_DISABLED || p_quality > RSE::SubSurfaceScatteringQuality::SUB_SURFACE_SCATTERING_QUALITY_HIGH);
	ss_effects->sss_set_quality(p_quality);
}

void RenderForwardClustered::sub_surface_scattering_set_scale(float p_scale, float p_depth_scale) {
	ERR_FAIL_NULL(ss_effects);
	ss_effects->sss_set_scale(p_scale, p_depth_scale);
}

RenderForwardClustered *RenderForwardClustered::singleton = nullptr;

void RenderForwardClustered::sdfgi_update(const Ref<RenderSceneBuffers> &p_render_buffers, RID p_environment, RID p_viewport, const Vector3 &p_world_position) {
	Ref<RenderSceneBuffersRD> rb = p_render_buffers;
	ERR_FAIL_COND(rb.is_null());
	Ref<RendererRD::GI::SDFGI> sdfgi;
	if (rb->has_custom_data(RB_SCOPE_SDFGI)) {
		sdfgi = rb->get_custom_data(RB_SCOPE_SDFGI);
	}

	// SDFGI is incompatible with raytracing -- disable entirely when RT is active. Also over the few frames a path traced
	// view is rasterized while its variant's base builds: SDFGI made for them would be freed again at once.
	bool rt_active = _pathtracing_is_wanted(p_environment, p_viewport);
	bool needs_sdfgi = !rt_active && p_environment.is_valid() && environment_get_sdfgi_enabled(p_environment);
	bool needs_reset = sdfgi.is_valid() ? sdfgi->version != gi.sdfgi_current_version : false;

	if (!needs_sdfgi || needs_reset) {
		if (sdfgi.is_valid()) {
			// delete it
			sdfgi.unref();
			rb->set_custom_data(RB_SCOPE_SDFGI, sdfgi);
		}

		if (!needs_sdfgi) {
			return;
		}
	}

	// Ensure advanced shaders are available if SDFGI is used.
	// Call here as this is the first entry point for SDFGI.
	scene_shader.enable_advanced_shader_groups(SceneShaderForwardClustered::ADVANCED_FEATURE_SDF);

	static const uint32_t history_frames_to_converge[RSE::ENV_SDFGI_CONVERGE_MAX] = { 5, 10, 15, 20, 25, 30 };
	uint32_t requested_history_size = history_frames_to_converge[gi.sdfgi_frames_to_converge];

	if (sdfgi.is_valid() && (sdfgi->num_cascades != environment_get_sdfgi_cascades(p_environment) || sdfgi->min_cell_size != environment_get_sdfgi_min_cell_size(p_environment) || requested_history_size != sdfgi->history_size || sdfgi->uses_occlusion != environment_get_sdfgi_use_occlusion(p_environment) || sdfgi->y_scale_mode != environment_get_sdfgi_y_scale(p_environment))) {
		//configuration changed, erase
		sdfgi.unref();
		rb->set_custom_data(RB_SCOPE_SDFGI, sdfgi);
	}

	if (sdfgi.is_null()) {
		// re-create
		sdfgi = gi.create_sdfgi(p_environment, p_world_position, requested_history_size);
		rb->set_custom_data(RB_SCOPE_SDFGI, sdfgi);
	} else {
		//check for updates
		sdfgi->update(p_environment, p_world_position);
	}
}

int RenderForwardClustered::sdfgi_get_pending_region_count(const Ref<RenderSceneBuffers> &p_render_buffers) const {
	Ref<RenderSceneBuffersRD> rb = p_render_buffers;
	ERR_FAIL_COND_V(rb.is_null(), 0);

	if (!rb->has_custom_data(RB_SCOPE_SDFGI)) {
		return 0;
	}
	Ref<RendererRD::GI::SDFGI> sdfgi = rb->get_custom_data(RB_SCOPE_SDFGI);

	int dirty_count = 0;
	for (const RendererRD::GI::SDFGI::Cascade &c : sdfgi->cascades) {
		if (c.dirty_regions == RendererRD::GI::SDFGI::Cascade::DIRTY_ALL) {
			dirty_count++;
		} else {
			for (int j = 0; j < 3; j++) {
				if (c.dirty_regions[j] != 0) {
					dirty_count++;
				}
			}
		}
	}

	return dirty_count;
}

AABB RenderForwardClustered::sdfgi_get_pending_region_bounds(const Ref<RenderSceneBuffers> &p_render_buffers, int p_region) const {
	AABB bounds;
	Vector3i from;
	Vector3i size;

	Ref<RenderSceneBuffersRD> rb = p_render_buffers;
	ERR_FAIL_COND_V(rb.is_null(), AABB());
	Ref<RendererRD::GI::SDFGI> sdfgi = rb->get_custom_data(RB_SCOPE_SDFGI);
	ERR_FAIL_COND_V(sdfgi.is_null(), AABB());

	int c = sdfgi->get_pending_region_data(p_region, from, size, bounds);
	ERR_FAIL_COND_V(c == -1, AABB());
	return bounds;
}

uint32_t RenderForwardClustered::sdfgi_get_pending_region_cascade(const Ref<RenderSceneBuffers> &p_render_buffers, int p_region) const {
	AABB bounds;
	Vector3i from;
	Vector3i size;

	Ref<RenderSceneBuffersRD> rb = p_render_buffers;
	ERR_FAIL_COND_V(rb.is_null(), -1);
	Ref<RendererRD::GI::SDFGI> sdfgi = rb->get_custom_data(RB_SCOPE_SDFGI);
	ERR_FAIL_COND_V(sdfgi.is_null(), -1);

	return sdfgi->get_pending_region_data(p_region, from, size, bounds);
}

void RenderForwardClustered::GeometryInstanceForwardClustered::_mark_dirty() {
	if (dirty_list_element.in_list()) {
		return;
	}

	//clear surface caches
	GeometryInstanceSurfaceDataCache *surf = surface_caches;

	while (surf) {
		GeometryInstanceSurfaceDataCache *next = surf->next;
		RenderForwardClustered::get_singleton()->_surface_cache_free(surf);
		surf = next;
	}

	surface_caches = nullptr;
	rt_surface_count = 0;

	RenderForwardClustered::get_singleton()->geometry_instance_dirty_list.add(&dirty_list_element);
}

void RenderForwardClustered::_update_global_pipeline_data_requirements_from_project() {
	const bool directional_shadow_16_bits = GLOBAL_GET_CACHED(bool, "rendering/lights_and_shadows/directional_shadow/16_bits");
	const bool positional_shadow_16_bits = GLOBAL_GET_CACHED(bool, "rendering/lights_and_shadows/positional_shadow/atlas_16_bits");
	global_pipeline_data_required.use_16_bit_shadows = directional_shadow_16_bits || positional_shadow_16_bits;
	global_pipeline_data_required.use_32_bit_shadows = !directional_shadow_16_bits || !positional_shadow_16_bits;
	global_pipeline_data_required.texture_samples = _get_pipeline_texture_samples(_get_pipeline_window());

	// A project whose viewports resolve temporally (TAA, or a temporal 3D scaling mode: FSR 2, FSR 3.1, DLSS, MetalFX
	// temporal) draws its opaque passes with motion vectors: their pipelines are compiled from the first mesh load on, as
	// a view drawing them would require (render_scene()), not from the first frame that draws them.
	// The SceneTree defines use_taa (scene_tree.cpp), after this renderer is created: until then it is not a setting yet,
	// and reading it would warn "Property not found". update() reads it again every frame.
	const bool use_taa = ProjectSettings::get_singleton()->has_setting("rendering/anti_aliasing/quality/use_taa") && GLOBAL_GET_CACHED(bool, "rendering/anti_aliasing/quality/use_taa");
	const RSE::ViewportScaling3DMode scaling_3d_mode = RSE::ViewportScaling3DMode(GLOBAL_GET_CACHED(int, "rendering/scaling_3d/mode"));
	if (use_taa || RSE::scaling_3d_mode_type(scaling_3d_mode) == RSE::VIEWPORT_SCALING_3D_TYPE_TEMPORAL) {
		scene_shader.enable_advanced_shader_groups(SceneShaderForwardClustered::ADVANCED_FEATURE_MOTION_VECTORS);
		global_pipeline_data_required.use_motion_vectors = true;
	}
	global_pipeline_data_published.set(global_pipeline_data_required.key);
}

void RenderForwardClustered::_update_global_pipeline_data_requirements_from_light_storage() {
	RendererRD::LightStorage *light_storage = RendererRD::LightStorage::get_singleton();
	global_pipeline_data_required.use_shadow_cubemaps = light_storage->get_shadow_cubemaps_used();
	global_pipeline_data_required.use_shadow_dual_paraboloid = light_storage->get_shadow_dual_paraboloid_used();
}

void RenderForwardClustered::_geometry_instance_add_surface_with_material(GeometryInstanceForwardClustered *ginstance, uint32_t p_surface, SceneShaderForwardClustered::MaterialData *p_material, uint32_t p_material_id, uint32_t p_shader_id, RID p_mesh, RID p_material_rid) {
	RendererRD::MeshStorage *mesh_storage = RendererRD::MeshStorage::get_singleton();
	uint32_t flags = 0;

	if (p_material->shader_data->uses_sss) {
		flags |= GeometryInstanceSurfaceDataCache::FLAG_USES_SUBSURFACE_SCATTERING;
		global_surface_data.sss_used = true;
	}

	if (p_material->shader_data->uses_screen_texture) {
		flags |= GeometryInstanceSurfaceDataCache::FLAG_USES_SCREEN_TEXTURE;
		global_surface_data.screen_texture_used = true;
	}

	if (p_material->shader_data->uses_depth_texture) {
		flags |= GeometryInstanceSurfaceDataCache::FLAG_USES_DEPTH_TEXTURE;
		global_surface_data.depth_texture_used = true;
	}

	if (p_material->shader_data->uses_normal_texture) {
		flags |= GeometryInstanceSurfaceDataCache::FLAG_USES_NORMAL_TEXTURE;
		global_surface_data.normal_texture_used = true;
	}

	if (ginstance->data->cast_double_sided_shadows) {
		flags |= GeometryInstanceSurfaceDataCache::FLAG_USES_DOUBLE_SIDED_SHADOWS;
	}

	if (p_material->shader_data->stencil_enabled) {
		flags |= GeometryInstanceSurfaceDataCache::FLAG_USES_STENCIL;
	}

	if (p_material->shader_data->traces_opaque_shadows()) {
		flags |= GeometryInstanceSurfaceDataCache::FLAG_TRACES_OPAQUE_SHADOWS;
	}

	if (p_material->shader_data->blend_mode == SceneShaderForwardClustered::ShaderData::BLEND_MODE_OIT) {
		flags |= GeometryInstanceSurfaceDataCache::FLAG_USES_OIT;
	}

	// Raster-side pass classification.
	if (p_material->shader_data->uses_alpha_pass()) {
		flags |= GeometryInstanceSurfaceDataCache::FLAG_PASS_ALPHA;
		if (p_material->shader_data->uses_depth_in_alpha_pass()) {
			flags |= GeometryInstanceSurfaceDataCache::FLAG_PASS_DEPTH;
			flags |= GeometryInstanceSurfaceDataCache::FLAG_PASS_SHADOW;
		}
		if (material_alpha_antialiasing != MATERIAL_ALPHA_ANTIALIASING_ALWAYS && p_material->shader_data->uses_alpha_pass_for_alpha_antialiasing_only()) {
			// _fill_render_list_chunk() chooses its lists per view.
			flags |= GeometryInstanceSurfaceDataCache::FLAG_ALPHA_ANTIALIASING_ONLY;
		}
	} else {
		flags |= GeometryInstanceSurfaceDataCache::FLAG_PASS_OPAQUE;
		flags |= GeometryInstanceSurfaceDataCache::FLAG_PASS_DEPTH;
		flags |= GeometryInstanceSurfaceDataCache::FLAG_PASS_SHADOW;
	}
	if (raster_rt_shadows_enabled && (flags & GeometryInstanceSurfaceDataCache::FLAG_PASS_ALPHA) && !(flags & GeometryInstanceSurfaceDataCache::FLAG_USES_OIT)) {
		// The transparent pass of a view tracing its shadows (Viewport.ray_traced_shadows) traces them too, as the path
		// tracer's: its material's RT shadow variants, compiled once a view does (enable_rt_shadows_shader_group()).
		p_material->shader_data->request_rt_shadows_groups();
	}

	// RT-side pass classification; mirrors `flags` unless the shader has
	// `#if defined(RT)` divergence.
	uint32_t rt_pass_flags = 0;
	// rendering/anti_aliasing/quality/material_alpha_antialiasing: a path traced view has no multisampling
	// (RenderForwardClusteredPT::_render_scene() ignores the viewport's MSAA), so alpha to coverage has no samples to
	// work with there, whatever resolves the view. Unless the setting is "Always", a material that its alpha
	// antialiasing alone makes transparent is traced as the same material without it: a cut-out the camera, shadow and
	// bounce rays all see (any-hit alpha test or opacity micromap), with its depth and motion vectors, its edges
	// antialiased by the camera rays' jitter as every traced edge. In the raster transparent pass it had none of those
	// and wrote the temporal upscaler's reactive mask (godot3d's ferns and ivy boiled under path tracing + FSR 3).
	if (rt_uses_alpha_pass(p_material->shader_data)) {
		rt_pass_flags |= GeometryInstanceSurfaceDataCache::FLAG_PASS_ALPHA;
		if (p_material->shader_data->rt_uses_depth_in_alpha_pass()) {
			rt_pass_flags |= GeometryInstanceSurfaceDataCache::FLAG_PASS_DEPTH;
			rt_pass_flags |= GeometryInstanceSurfaceDataCache::FLAG_PASS_SHADOW;
		}
	} else {
		rt_pass_flags |= GeometryInstanceSurfaceDataCache::FLAG_PASS_OPAQUE;
		rt_pass_flags |= GeometryInstanceSurfaceDataCache::FLAG_PASS_DEPTH;
		rt_pass_flags |= GeometryInstanceSurfaceDataCache::FLAG_PASS_SHADOW;
	}
	// GPUParticles3D are traced only with rendering/pathtracing/trace_gpu_particles (pt_traces_particles()): otherwise their
	// opaque and cut-out draw passes are rasterized the same way, or nothing would draw them under path tracing.
	const bool particles = ginstance->data->base_type == RSE::INSTANCE_PARTICLES;
	const bool rasterized = p_material->shader_data->pathtracing_rasterized || ginstance->data->pathtracing_rasterized;
	if ((rasterized || particles) && (rt_pass_flags & GeometryInstanceSurfaceDataCache::FLAG_PASS_OPAQUE)) {
		// Drawn by the path tracer's raster pass (its alpha list, after a depth pass of its own) over the traced image;
		// traced only for the other rays (RenderRaytracing::build_tlas(), not as a front layer surface). Opaque and cut-out
		// surfaces only: a transparent one (a sprite's buff halo overlay) is drawn there already.
		rt_pass_flags |= GeometryInstanceSurfaceDataCache::FLAG_PASS_ALPHA | GeometryInstanceSurfaceDataCache::FLAG_PT_RASTERIZED;
		if (!rasterized) {
			// Read every frame, as the setting: traced particles are seen by the camera rays, not drawn as cards.
			rt_pass_flags |= GeometryInstanceSurfaceDataCache::FLAG_PT_PARTICLES_CARD;
		}
	}
	if (rt_pass_flags & GeometryInstanceSurfaceDataCache::FLAG_PASS_ALPHA) {
		// The path tracer's transparent pass may draw it (_fill_render_list_chunk()): its material's RT shadow variants are
		// compiled from now on, or once a view traces. An instance faded at run time asks at its first draw there.
		p_material->shader_data->request_rt_shadows_groups();
	}

	if (p_material->shader_data->uses_particle_trails) {
		flags |= GeometryInstanceSurfaceDataCache::FLAG_USES_PARTICLE_TRAILS;
	}

	if (p_material->shader_data->is_animated() || p_material->shader_data->vertex_follows_camera) {
		flags |= GeometryInstanceSurfaceDataCache::FLAG_USES_MOTION_VECTOR;
	}

	if (p_material->shader_data->stencil_enabled) {
		if (p_material->shader_data->stencil_flags & SceneShaderForwardClustered::ShaderData::STENCIL_FLAG_READ) {
			// Stencil materials which read from the stencil buffer must be in the alpha pass.
			// This is critical to preserve compatibility once we'll have the compositor.
			if (!(flags & GeometryInstanceSurfaceDataCache::FLAG_PASS_ALPHA)) {
				String shader_path = p_material->shader_data->path.is_empty() ? "" : "(" + p_material->shader_data->path + ")";
				ERR_PRINT_ED(vformat("Attempting to use a shader %s that reads stencil but is not in the alpha queue. Ensure the material uses alpha blending or has depth_draw disabled or depth_test disabled.", shader_path));
			}
		}
	}

	SceneShaderForwardClustered::MaterialData *material_shadow = nullptr;
	void *surface_shadow = nullptr;
	if (p_material->shader_data->uses_shared_shadow_material()) {
		flags |= GeometryInstanceSurfaceDataCache::FLAG_USES_SHARED_SHADOW_MATERIAL;
		material_shadow = static_cast<SceneShaderForwardClustered::MaterialData *>(RendererRD::MaterialStorage::get_singleton()->material_get_data(scene_shader.default_material, RendererRD::MaterialStorage::SHADER_TYPE_3D));

		RID shadow_mesh = mesh_storage->mesh_get_shadow_mesh(p_mesh);
		if (shadow_mesh.is_valid()) {
			surface_shadow = mesh_storage->mesh_get_surface(shadow_mesh, p_surface);
		}
	} else {
		material_shadow = p_material;
	}

	GeometryInstanceSurfaceDataCache *sdcache = geometry_instance_surface_alloc.alloc();

	sdcache->flags = flags;
	sdcache->rt_pass_flags = rt_pass_flags;

	sdcache->shader = p_material->shader_data;
	sdcache->material = p_material;
	sdcache->material_rid = p_material_rid;
	sdcache->material_uniform_set = p_material->uniform_set;
	sdcache->surface = mesh_storage->mesh_get_surface(p_mesh, p_surface);
	sdcache->mesh = p_mesh;
	sdcache->primitive = mesh_storage->mesh_surface_get_primitive(sdcache->surface);
	sdcache->surface_index = p_surface;
	_surface_slot_alloc(sdcache);

	if (ginstance->data->dirty_dependencies) {
		// Tracking the MultiMesh also tracks its mesh and delivers visible count changes.
		const RID dependency = ginstance->data->base_type == RSE::INSTANCE_MULTIMESH ? ginstance->data->base : p_mesh;
		RSG::utilities->base_update_dependency(dependency, &ginstance->data->dependency_tracker);
	}

	//shadow
	sdcache->shader_shadow = material_shadow->shader_data;
	sdcache->material_uniform_set_shadow = material_shadow->uniform_set;

	sdcache->surface_shadow = surface_shadow ? surface_shadow : sdcache->surface;
	// Voxelization runs the surface material. A shader reading INSTANCE_ID would observe a
	// renumbering after removing a prefix, even when it does not move the vertices.
	if ((flags & GeometryInstanceSurfaceDataCache::FLAG_PASS_OPAQUE) && sdcache->primitive == RSE::PRIMITIVE_TRIANGLES && !sdcache->shader->skips_vertex_transform &&
			sdcache->surface == sdcache->surface_shadow && sdcache->shader->uses_unmodified_shadow_geometry() &&
			((ginstance->data->base_type == RSE::INSTANCE_MESH && !mesh_storage->mesh_surface_get_shadow_bounds(sdcache->surface).is_empty()) ||
					(ginstance->data->base_type == RSE::INSTANCE_MULTIMESH && !sdcache->shader->uses_instance_id && mesh_storage->mesh_surface_get_vertices_drawn_count(sdcache->surface) >= 3 * 256))) {
		sdcache->flags |= GeometryInstanceSurfaceDataCache::FLAG_CULL_SDFGI;
	}
	if ((flags & GeometryInstanceSurfaceDataCache::FLAG_PASS_SHADOW) && sdcache->primitive == RSE::PRIMITIVE_TRIANGLES &&
			((ginstance->data->base_type == RSE::INSTANCE_MESH && !mesh_storage->mesh_surface_get_shadow_bounds(sdcache->surface_shadow).is_empty()) ||
					(ginstance->data->base_type == RSE::INSTANCE_MULTIMESH && mesh_storage->mesh_surface_get_vertices_drawn_count(sdcache->surface_shadow) >= 3 * 256)) &&
			sdcache->shader_shadow->uses_unmodified_shadow_geometry()) {
		sdcache->flags |= GeometryInstanceSurfaceDataCache::FLAG_CULL_CASCADE;
	}

	sdcache->owner = ginstance;

	sdcache->next = ginstance->surface_caches;
	ginstance->surface_caches = sdcache;
	ginstance->rt_surface_count++;

	//sortkey

	sdcache->sort.sort_key1 = 0;
	sdcache->sort.sort_key2 = 0;

	sdcache->sort.surface_index = p_surface;
	sdcache->sort.material_id_hi = (p_material_id & 0xFF000000) >> 24;
	sdcache->sort.material_id_lo = (p_material_id & 0x00FFFFFF);
	sdcache->sort.shader_id = p_shader_id;
	sdcache->sort.geometry_id = p_mesh.get_local_index(); //only meshes can repeat anyway
	sdcache->sort.uses_forward_gi = ginstance->can_sdfgi;
	sdcache->sort.priority = p_material->priority;
	sdcache->sort.uses_projector = ginstance->using_projectors;
	sdcache->sort.uses_softshadow = ginstance->using_softshadows;

	uint64_t format = RendererRD::MeshStorage::get_singleton()->mesh_surface_get_format(sdcache->surface);
	if (p_material->shader_data->uses_tangent && !p_material->shader_data->writes_tangent && !(format & RSE::ARRAY_FORMAT_TANGENT)) {
		String shader_path = p_material->shader_data->path.is_empty() ? "" : "(" + p_material->shader_data->path + ")";
		String mesh_path = mesh_storage->mesh_get_path(p_mesh).is_empty() ? "" : "(" + mesh_storage->mesh_get_path(p_mesh) + ")";
		WARN_PRINT_ED(vformat("Attempting to use a shader %s that requires tangents with a mesh %s that doesn't contain tangents. Ensure that meshes are imported with the 'ensure_tangents' option. If creating your own meshes, add an `ARRAY_TANGENT` array (when using ArrayMesh) or call `generate_tangents()` (when using SurfaceTool).", shader_path, mesh_path));
	}

#if PRELOAD_PIPELINES_ON_SURFACE_CACHE_CONSTRUCTION
	if (!sdcache->compilation_dirty_element.in_list()) {
		geometry_surface_compilation_dirty_list.add(&sdcache->compilation_dirty_element);
	}

	if (!sdcache->compilation_all_element.in_list()) {
		geometry_surface_compilation_all_list.add(&sdcache->compilation_all_element);
	}
#endif
}

void RenderForwardClustered::_geometry_instance_add_surface_with_material_chain(GeometryInstanceForwardClustered *ginstance, uint32_t p_surface, SceneShaderForwardClustered::MaterialData *p_material, RID p_mat_src, RID p_mesh, bool p_rt_base_pass) {
	SceneShaderForwardClustered::MaterialData *material = p_material;
	RendererRD::MaterialStorage *material_storage = RendererRD::MaterialStorage::get_singleton();

	_geometry_instance_add_surface_with_material(ginstance, p_surface, material, p_mat_src.get_local_index(), material_storage->material_get_shader_id(p_mat_src), p_mesh, p_mat_src == scene_shader.default_material ? RID() : p_mat_src);
	ginstance->surface_caches->rt_base_pass = p_rt_base_pass;
	ginstance->surface_caches->rt_material = p_mat_src;

	while (material->next_pass.is_valid()) {
		RID next_pass = material->next_pass;
		material = static_cast<SceneShaderForwardClustered::MaterialData *>(material_storage->material_get_data(next_pass, RendererRD::MaterialStorage::SHADER_TYPE_3D));
		if (!material || !material->shader_data->is_valid()) {
			break;
		}
		if (ginstance->data->dirty_dependencies) {
			material_storage->material_update_dependency(next_pass, &ginstance->data->dependency_tracker);
		}
		_geometry_instance_add_surface_with_material(ginstance, p_surface, material, next_pass.get_local_index(), material_storage->material_get_shader_id(next_pass), p_mesh, next_pass);
	}
}

void RenderForwardClustered::_geometry_instance_add_surface(GeometryInstanceForwardClustered *ginstance, uint32_t p_surface, RID p_material, RID p_mesh) {
	RendererRD::MaterialStorage *material_storage = RendererRD::MaterialStorage::get_singleton();
	RID m_src;

	m_src = ginstance->data->material_override.is_valid() ? ginstance->data->material_override : p_material;

	SceneShaderForwardClustered::MaterialData *material = nullptr;

	if (m_src.is_valid()) {
		material = static_cast<SceneShaderForwardClustered::MaterialData *>(material_storage->material_get_data(m_src, RendererRD::MaterialStorage::SHADER_TYPE_3D));
		if (!material || !material->shader_data->is_valid()) {
			material = nullptr;
		}
	}

	if (material) {
		if (ginstance->data->dirty_dependencies) {
			material_storage->material_update_dependency(m_src, &ginstance->data->dependency_tracker);
		}
	} else {
		material = static_cast<SceneShaderForwardClustered::MaterialData *>(material_storage->material_get_data(scene_shader.default_material, RendererRD::MaterialStorage::SHADER_TYPE_3D));
		m_src = scene_shader.default_material;
	}

	ERR_FAIL_NULL(material);

	_geometry_instance_add_surface_with_material_chain(ginstance, p_surface, material, m_src, p_mesh, true);

	if (ginstance->data->material_overlay.is_valid()) {
		m_src = ginstance->data->material_overlay;

		material = static_cast<SceneShaderForwardClustered::MaterialData *>(material_storage->material_get_data(m_src, RendererRD::MaterialStorage::SHADER_TYPE_3D));
		if (material && material->shader_data->is_valid()) {
			if (ginstance->data->dirty_dependencies) {
				material_storage->material_update_dependency(m_src, &ginstance->data->dependency_tracker);
			}

			_geometry_instance_add_surface_with_material_chain(ginstance, p_surface, material, m_src, p_mesh, false);
		}
	}
}

void RenderForwardClustered::_geometry_instance_update(RenderGeometryInstance *p_geometry_instance) {
	RendererRD::MeshStorage *mesh_storage = RendererRD::MeshStorage::get_singleton();
	RendererRD::ParticlesStorage *particles_storage = RendererRD::ParticlesStorage::get_singleton();
	GeometryInstanceForwardClustered *ginstance = static_cast<GeometryInstanceForwardClustered *>(p_geometry_instance);

	if (ginstance->data->dirty_dependencies) {
		ginstance->data->dependency_tracker.update_begin();
	}

	//add geometry for drawing
	switch (ginstance->data->base_type) {
		case RSE::INSTANCE_MESH: {
			const RID *materials = nullptr;
			uint32_t surface_count;
			RID mesh = ginstance->data->base;

			materials = mesh_storage->mesh_get_surface_count_and_materials(mesh, surface_count);
			if (materials) {
				//if no materials, no surfaces.
				const RID *inst_materials = ginstance->data->surface_materials.ptr();
				uint32_t surf_mat_count = ginstance->data->surface_materials.size();

				for (uint32_t j = 0; j < surface_count; j++) {
					RID material = (j < surf_mat_count && inst_materials[j].is_valid()) ? inst_materials[j] : materials[j];
					_geometry_instance_add_surface(ginstance, j, material, mesh);
				}
			}

			ginstance->instance_count = 1;

		} break;

		case RSE::INSTANCE_MULTIMESH: {
			RID mesh = mesh_storage->multimesh_get_mesh(ginstance->data->base);
			if (mesh.is_valid()) {
				const RID *materials = nullptr;
				uint32_t surface_count;

				materials = mesh_storage->mesh_get_surface_count_and_materials(mesh, surface_count);
				if (materials) {
					for (uint32_t j = 0; j < surface_count; j++) {
						_geometry_instance_add_surface(ginstance, j, materials[j], mesh);
					}
				}

				ginstance->instance_count = mesh_storage->multimesh_get_instances_to_draw_3d(ginstance->data->base);
			}

		} break;
#if 0
		case RSE::INSTANCE_IMMEDIATE: {
			RasterizerStorageGLES3::Immediate *immediate = storage->immediate_owner.get_or_null(inst->base);
			ERR_CONTINUE(!immediate);

			_add_geometry(immediate, inst, nullptr, -1, p_depth_pass, p_shadow_pass);

		} break;
#endif
		case RSE::INSTANCE_PARTICLES: {
			int draw_passes = particles_storage->particles_get_draw_passes(ginstance->data->base);

			for (int j = 0; j < draw_passes; j++) {
				RID mesh = particles_storage->particles_get_draw_pass_mesh(ginstance->data->base, j);
				if (!mesh.is_valid()) {
					continue;
				}

				const RID *materials = nullptr;
				uint32_t surface_count;

				materials = mesh_storage->mesh_get_surface_count_and_materials(mesh, surface_count);
				if (materials) {
					for (uint32_t k = 0; k < surface_count; k++) {
						_geometry_instance_add_surface(ginstance, k, materials[k], mesh);
					}
				}
			}

			ginstance->instance_count = particles_storage->particles_get_amount(ginstance->data->base, ginstance->trail_steps);

		} break;

		default: {
		}
	}

	if (rt_precache_materials_enabled) {
		for (const GeometryInstanceSurfaceDataCache *surf = ginstance->surface_caches; surf; surf = surf->next) {
			_rt_precache_surface_material(surf);
		}
	}

	//Fill push constant

	ginstance->base_flags = 0;

	bool store_transform = true;
	if (ginstance->data->base_type == RSE::INSTANCE_MULTIMESH) {
		ginstance->base_flags |= INSTANCE_DATA_FLAG_MULTIMESH;

		if (mesh_storage->multimesh_get_transform_format(ginstance->data->base) == RSE::MULTIMESH_TRANSFORM_2D) {
			ginstance->base_flags |= INSTANCE_DATA_FLAG_MULTIMESH_FORMAT_2D;
		}
		if (mesh_storage->multimesh_uses_colors(ginstance->data->base)) {
			ginstance->base_flags |= INSTANCE_DATA_FLAG_MULTIMESH_HAS_COLOR;
		}
		if (mesh_storage->multimesh_uses_custom_data(ginstance->data->base)) {
			ginstance->base_flags |= INSTANCE_DATA_FLAG_MULTIMESH_HAS_CUSTOM_DATA;
		}
		if (mesh_storage->multimesh_uses_indirect(ginstance->data->base)) {
			ginstance->base_flags |= INSTANCE_DATA_FLAG_MULTIMESH_INDIRECT;
		}

		ginstance->transforms_uniform_set = mesh_storage->multimesh_get_3d_uniform_set(ginstance->data->base, scene_shader.default_shader_rd, TRANSFORMS_UNIFORM_SET);

	} else if (ginstance->data->base_type == RSE::INSTANCE_PARTICLES) {
		ginstance->base_flags |= INSTANCE_DATA_FLAG_PARTICLES;
		ginstance->base_flags |= INSTANCE_DATA_FLAG_MULTIMESH;

		ginstance->base_flags |= INSTANCE_DATA_FLAG_MULTIMESH_HAS_COLOR;
		ginstance->base_flags |= INSTANCE_DATA_FLAG_MULTIMESH_HAS_CUSTOM_DATA;

		//for particles, stride is the trail size
		ginstance->base_flags |= (ginstance->trail_steps << INSTANCE_DATA_FLAGS_PARTICLE_TRAIL_SHIFT);

		if (!particles_storage->particles_is_using_local_coords(ginstance->data->base)) {
			store_transform = false;
		}
		if (particles_storage->particles_get_frame_counter(ginstance->data->base) == 0) {
			// Particles haven't been cleared or updated, update once now to ensure they are ready to render.
			// Before the transforms uniform set is taken: the update may re-create the instance buffer it uses.
			particles_storage->update_particles();
		}

		ginstance->transforms_uniform_set = particles_storage->particles_get_instance_buffer_uniform_set(ginstance->data->base, scene_shader.default_shader_rd, TRANSFORMS_UNIFORM_SET);

		if (ginstance->data->dirty_dependencies) {
			particles_storage->particles_update_dependency(ginstance->data->base, &ginstance->data->dependency_tracker);
		}
	} else if (ginstance->data->base_type == RSE::INSTANCE_MESH) {
		if (mesh_storage->skeleton_is_valid(ginstance->data->skeleton)) {
			ginstance->transforms_uniform_set = mesh_storage->skeleton_get_3d_uniform_set(ginstance->data->skeleton, scene_shader.default_shader_rd, TRANSFORMS_UNIFORM_SET);
			if (ginstance->data->dirty_dependencies) {
				mesh_storage->skeleton_update_dependency(ginstance->data->skeleton, &ginstance->data->dependency_tracker);
			}
		} else {
			ginstance->transforms_uniform_set = RID();
		}
	}

	ginstance->store_transform_cache = store_transform;
	ginstance->can_sdfgi = false;

	if (!RendererRD::LightStorage::get_singleton()->lightmap_instance_is_valid(ginstance->lightmap_instance)) {
		// Whatever the instance's GI mode: a mode only says whether the geometry contributes to SDFGI, every mode
		// receives its light, as opaque surfaces do through the GI buffers. A transparent surface with GI disabled
		// got none here, and read the buffers instead.
		if (ginstance->voxel_gi_instances[0].is_null()) {
			ginstance->can_sdfgi = true;
		}
	}

	if (ginstance->data->dirty_dependencies) {
		ginstance->data->dependency_tracker.update_end();
		ginstance->data->dirty_dependencies = false;
	}

	// Everything _mark_dirty() rebuilds may change the instance's slot (store_transform_cache, lightmap UV scale,
	// instance uniforms offset).
	ginstance->_mark_instance_slot_dirty();
	ginstance->_renew_rt_surfaces_version();

	ginstance->dirty_list_element.remove_from_list();
}

static RD::FramebufferFormatID _get_color_framebuffer_format_for_pipeline(RD::DataFormat p_color_format, bool p_can_be_storage, RD::TextureSamples p_samples, bool p_specular, bool p_velocity, uint32_t p_view_count) {
	const bool multisampling = p_samples > RD::TEXTURE_SAMPLES_1;
	RD::AttachmentFormat attachment;
	attachment.samples = p_samples;

	RD::AttachmentFormat unused_attachment;
	unused_attachment.usage_flags = RD::AttachmentFormat::UNUSED_ATTACHMENT;

	thread_local Vector<RD::AttachmentFormat> attachments;
	attachments.clear();

	// Color attachment.
	attachment.format = p_color_format;
	attachment.usage_flags = RenderSceneBuffersRD::get_color_usage_bits(false, multisampling, p_can_be_storage);
	attachments.push_back(attachment);

	if (p_specular) {
		attachment.format = RenderForwardClustered::RenderBufferDataForwardClustered::get_specular_format();
		attachment.usage_flags = RenderForwardClustered::RenderBufferDataForwardClustered::get_specular_usage_bits(false, multisampling, p_can_be_storage);
		attachments.push_back(attachment);
	} else {
		attachments.push_back(unused_attachment);
	}

	if (p_velocity) {
		attachment.format = RenderSceneBuffersRD::get_velocity_format();
		attachment.usage_flags = RenderSceneBuffersRD::get_velocity_usage_bits(false, multisampling, p_can_be_storage);
		attachments.push_back(attachment);
	} else {
		attachments.push_back(unused_attachment);
	}

	// Depth attachment.
	attachment.format = RenderSceneBuffersRD::get_depth_format(false, multisampling, p_can_be_storage);
	attachment.usage_flags = RenderSceneBuffersRD::get_depth_usage_bits(false, multisampling, p_can_be_storage);
	attachments.push_back(attachment);

	thread_local Vector<RD::FramebufferPass> passes;
	passes.resize(1);
	passes.ptrw()[0].color_attachments.resize(attachments.size() - 1);

	int *color_attachments = passes.ptrw()[0].color_attachments.ptrw();
	for (int64_t i = 0; i < attachments.size() - 1; i++) {
		color_attachments[i] = (attachments[i].usage_flags == RD::AttachmentFormat::UNUSED_ATTACHMENT) ? RD::ATTACHMENT_UNUSED : i;
	}

	passes.ptrw()[0].depth_attachment = attachments.size() - 1;

	return RD::get_singleton()->framebuffer_format_create_multipass(attachments, passes, p_view_count);
}

// The resolved color alone, as FramebufferCacheRD makes it for _render_after_temporal_resolve(): the upscaled color
// (RenderSceneBuffersRD::ensure_upscaled()) after a temporal upscaler, the internal one after TAA (a resolve target with
// MSAA).
static RD::FramebufferFormatID _get_after_temporal_resolve_framebuffer_format_for_pipeline(RD::DataFormat p_color_format, bool p_can_be_storage, bool p_upscaled, bool p_msaa) {
	RD::AttachmentFormat attachment;
	attachment.format = p_color_format;
	attachment.samples = RD::TEXTURE_SAMPLES_1;
	attachment.usage_flags = p_upscaled ? RenderSceneBuffersRD::get_upscaled_usage_bits(p_can_be_storage) : RenderSceneBuffersRD::get_color_usage_bits(p_msaa, false, p_can_be_storage);
	thread_local Vector<RD::AttachmentFormat> attachments;
	attachments.clear();
	attachments.push_back(attachment);
	return RD::get_singleton()->framebuffer_format_create(attachments);
}

static RD::FramebufferFormatID _get_reflection_probe_color_framebuffer_format_for_pipeline(bool p_storage) {
	RD::AttachmentFormat attachment;
	thread_local Vector<RD::AttachmentFormat> attachments;
	attachments.clear();

	attachment.format = RendererRD::LightStorage::get_reflection_probe_color_format();
	attachment.usage_flags = RendererRD::LightStorage::get_reflection_probe_color_usage_bits(p_storage);
	attachments.push_back(attachment);

	attachment.format = RendererRD::LightStorage::get_reflection_probe_depth_format();
	attachment.usage_flags = RendererRD::LightStorage::get_reflection_probe_depth_usage_bits();
	attachments.push_back(attachment);

	return RD::get_singleton()->framebuffer_format_create(attachments);
}

static RD::FramebufferFormatID _get_depth_framebuffer_format_for_pipeline(bool p_can_be_storage, RD::TextureSamples p_samples, bool p_normal_roughness, bool p_voxelgi) {
	const bool multisampling = p_samples > RD::TEXTURE_SAMPLES_1;
	RD::AttachmentFormat attachment;
	attachment.samples = p_samples;

	thread_local LocalVector<RD::AttachmentFormat> attachments;
	attachments.clear();

	attachment.format = RenderSceneBuffersRD::get_depth_format(false, multisampling, p_can_be_storage);
	attachment.usage_flags = RenderSceneBuffersRD::get_depth_usage_bits(false, multisampling, p_can_be_storage);
	attachments.push_back(attachment);

	if (p_normal_roughness) {
		attachment.format = RenderForwardClustered::RenderBufferDataForwardClustered::get_normal_roughness_format();
		attachment.usage_flags = RenderForwardClustered::RenderBufferDataForwardClustered::get_normal_roughness_usage_bits(false, multisampling, p_can_be_storage);
		attachments.push_back(attachment);
	}

	if (p_voxelgi) {
		attachment.format = RenderForwardClustered::RenderBufferDataForwardClustered::get_voxelgi_format();
		attachment.usage_flags = RenderForwardClustered::RenderBufferDataForwardClustered::get_voxelgi_usage_bits(false, multisampling, p_can_be_storage);
		attachments.push_back(attachment);
	}

	thread_local Vector<RD::FramebufferPass> passes;
	passes.resize(1);
	passes.ptrw()[0].color_attachments.resize(attachments.size() - 1);

	int *color_attachments = passes.ptrw()[0].color_attachments.ptrw();
	for (int64_t i = 1; i < attachments.size(); i++) {
		color_attachments[i - 1] = (attachments[i].usage_flags == RD::AttachmentFormat::UNUSED_ATTACHMENT) ? RD::ATTACHMENT_UNUSED : i;
	}

	passes.ptrw()[0].depth_attachment = 0;

	return RD::get_singleton()->framebuffer_format_create_multipass(Vector<RD::AttachmentFormat>(attachments), passes);
}

static RD::FramebufferFormatID _get_shadow_cubemap_framebuffer_format_for_pipeline() {
	thread_local LocalVector<RD::AttachmentFormat> attachments;
	attachments.clear();

	RD::AttachmentFormat attachment;
	attachment.format = RendererRD::LightStorage::get_cubemap_depth_format();
	attachment.usage_flags = RendererRD::LightStorage::get_cubemap_depth_usage_bits();
	attachments.push_back(attachment);

	return RD::get_singleton()->framebuffer_format_create(Vector<RD::AttachmentFormat>(attachments));
}

static RD::FramebufferFormatID _get_shadow_atlas_framebuffer_format_for_pipeline(bool p_use_16_bits) {
	thread_local LocalVector<RD::AttachmentFormat> attachments;
	attachments.clear();

	RD::AttachmentFormat attachment;
	attachment.format = RendererRD::LightStorage::get_shadow_atlas_depth_format(p_use_16_bits);
	attachment.usage_flags = RendererRD::LightStorage::get_shadow_atlas_depth_usage_bits();
	attachments.push_back(attachment);

	return RD::get_singleton()->framebuffer_format_create(Vector<RD::AttachmentFormat>(attachments));
}

static RD::FramebufferFormatID _get_reflection_probe_depth_framebuffer_format_for_pipeline() {
	thread_local LocalVector<RD::AttachmentFormat> attachments;
	attachments.clear();

	RD::AttachmentFormat attachment;
	attachment.format = RendererRD::LightStorage::get_reflection_probe_depth_format();
	attachment.usage_flags = RendererRD::LightStorage::get_reflection_probe_depth_usage_bits();
	attachments.push_back(attachment);

	return RD::get_singleton()->framebuffer_format_create(Vector<RD::AttachmentFormat>(attachments));
}

// The shared material shader also outputs emission at location 3. The guide pass never samples it,
// so use the same four-channel format as its other color targets instead of an HDR attachment.
const RD::DataFormat RenderForwardClustered::pt_rr_material_formats[PT_RR_MATERIAL_ATTACHMENT_COUNT] = { RD::DATA_FORMAT_R8G8B8A8_UNORM, RD::DATA_FORMAT_R8G8B8A8_UNORM, RD::DATA_FORMAT_R8G8B8A8_UNORM, RD::DATA_FORMAT_R8G8B8A8_UNORM, RD::DATA_FORMAT_R32_SFLOAT, RD::DATA_FORMAT_D32_SFLOAT };

uint32_t RenderForwardClustered::_pt_rr_material_usage_bits(int p_attachment) {
	const uint32_t attachment_bit = p_attachment == PT_RR_MATERIAL_ATTACHMENT_COUNT - 1 ? RD::TEXTURE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT : RD::TEXTURE_USAGE_COLOR_ATTACHMENT_BIT;
	return attachment_bit | RD::TEXTURE_USAGE_SAMPLING_BIT;
}

// The format of the framebuffer RenderForwardClusteredPT::_render_scene() makes of the material pass' textures
// (RenderingDevice::framebuffer_create(): the color attachments in order, then the depth one).
RD::FramebufferFormatID RenderForwardClustered::_get_pt_rr_material_framebuffer_format_for_pipeline() {
	thread_local Vector<RD::AttachmentFormat> attachments;
	attachments.resize(RenderForwardClustered::PT_RR_MATERIAL_ATTACHMENT_COUNT);
	for (int i = 0; i < RenderForwardClustered::PT_RR_MATERIAL_ATTACHMENT_COUNT; i++) {
		RD::AttachmentFormat &attachment = attachments.ptrw()[i];
		attachment.format = RenderForwardClustered::pt_rr_material_formats[i];
		attachment.samples = RD::TEXTURE_SAMPLES_1;
		attachment.usage_flags = RenderForwardClustered::_pt_rr_material_usage_bits(i);
	}

	thread_local Vector<RD::FramebufferPass> passes;
	passes.resize(1);
	passes.ptrw()[0].color_attachments.resize(RenderForwardClustered::PT_RR_MATERIAL_ATTACHMENT_COUNT - 1);
	for (int i = 0; i < RenderForwardClustered::PT_RR_MATERIAL_ATTACHMENT_COUNT - 1; i++) {
		passes.ptrw()[0].color_attachments.ptrw()[i] = i;
	}
	passes.ptrw()[0].depth_attachment = RenderForwardClustered::PT_RR_MATERIAL_ATTACHMENT_COUNT - 1;

	return RD::get_singleton()->framebuffer_format_create_multipass(attachments, passes);
}

// The format of DLSS-RR's transparency layer framebuffer (RenderForwardClusteredPT::_render_scene()): the layer, the color
// pass' unused specular and velocity slots, the view's depth. A path traced view has no multisampling.
RD::FramebufferFormatID RenderForwardClustered::_get_pt_rr_transparency_layer_framebuffer_format_for_pipeline(RD::DataFormat p_color_format, bool p_can_be_storage) {
	RD::AttachmentFormat unused_attachment;
	unused_attachment.usage_flags = RD::AttachmentFormat::UNUSED_ATTACHMENT;

	thread_local Vector<RD::AttachmentFormat> attachments;
	attachments.clear();

	RD::AttachmentFormat attachment;
	attachment.samples = RD::TEXTURE_SAMPLES_1;
	attachment.format = p_color_format;
	attachment.usage_flags = RenderForwardClustered::PT_RR_TRANSPARENCY_LAYER_USAGE_BITS;
	attachments.push_back(attachment);
	attachments.push_back(unused_attachment);
	attachments.push_back(unused_attachment);
	attachment.format = RenderSceneBuffersRD::get_depth_format(false, false, p_can_be_storage);
	attachment.usage_flags = RenderSceneBuffersRD::get_depth_usage_bits(false, false, p_can_be_storage);
	attachments.push_back(attachment);

	thread_local Vector<RD::FramebufferPass> passes;
	passes.resize(1);
	passes.ptrw()[0].color_attachments = { 0, RD::ATTACHMENT_UNUSED, RD::ATTACHMENT_UNUSED };
	passes.ptrw()[0].depth_attachment = 3;

	return RD::get_singleton()->framebuffer_format_create_multipass(attachments, passes);
}

bool RenderForwardClustered::_rr_transparency_layer_shader(const SceneShaderForwardClustered::ShaderData *p_shader, bool p_pt_rasterized) {
	// Unshaded: nothing in it is traced, so nothing to denoise; RR smeared such effects (godot3d's buff halo and its
	// sparkles, moving without motion vectors) as if they were noise. Add writes no alpha into the layer (its pipelines
	// there, PipelineKey::rr_transparency_layer). Sub and mul darken what is under
	// them, which the premultiplied layer cannot hold.
	// Not a pathtracing_rasterized surface (a sprite): RR moves the layer by the motion vectors under it, which the layer
	// does not write, so a card standing in front of a farther background smeared as the camera moved. Drawn into the
	// color, the card is noise free there too.
	// render_mode rr_transparency_layer_disabled: the author keeps a sharp shape (a selection ring) in the color RR
	// accumulates; in the layer, which RR only upscales, it kept the render resolution's jagged edges.
	// render_mode transparent_motion_vectors: the surface writes its own motion vectors, as the cards do, so RR can
	// accumulate it in the color like an opaque surface (the layer is for what has no motion vectors of its own).
	// render_mode draw_after_upscaler: drawn after RR, over its output (a path traced view always has its temporal resolve
	// when RR runs).
	if (!p_shader || !p_shader->unshaded || p_shader->rr_transparency_layer_disabled || p_shader->transparent_motion_vectors || p_shader->draw_after_upscaler || p_pt_rasterized || p_shader->uses_screen_texture || p_shader->uses_depth_texture || p_shader->uses_normal_texture) {
		return false;
	}
	return p_shader->blend_mode == RendererRD::MaterialStorage::ShaderData::BLEND_MODE_MIX || p_shader->blend_mode == RendererRD::MaterialStorage::ShaderData::BLEND_MODE_PREMULTIPLIED_ALPHA ||
			p_shader->blend_mode == RendererRD::MaterialStorage::ShaderData::BLEND_MODE_ADD;
}

void RenderForwardClustered::_mesh_compile_pipeline_for_surface(SceneShaderForwardClustered::ShaderData *p_shader, uint64_t p_surface_format, bool p_ubershader, bool p_instanced_surface, RSE::PipelineSource p_source, SceneShaderForwardClustered::ShaderData::PipelineKey &r_pipeline_key, PipelineBatch *r_pipeline_pairs) {
	RendererRD::MeshStorage *mesh_storage = RendererRD::MeshStorage::get_singleton();
	uint64_t input_mask = p_shader->get_vertex_input_mask(r_pipeline_key.version, r_pipeline_key.color_pass_flags, p_ubershader);
	bool pipeline_motion_vectors = r_pipeline_key.color_pass_flags & SceneShaderForwardClustered::PIPELINE_COLOR_PASS_FLAG_MOTION_VECTORS;
	bool emulate_point_size = p_shader->uses_point_size && scene_shader.emulate_point_size;
	r_pipeline_key.vertex_format_id = mesh_storage->mesh_surface_format_get_vertex_format(p_surface_format, input_mask, p_instanced_surface, pipeline_motion_vectors, emulate_point_size);
	r_pipeline_key.ubershader = p_ubershader;

	// Only speculative groups yield to normal requests. A draw can still take over a queued task.
	const bool high_priority = p_ubershader && !(r_pipeline_pairs && r_pipeline_pairs->preload_group);
	p_shader->pipeline_hash_map.compile_pipeline(r_pipeline_key, r_pipeline_key.hash(), p_source, high_priority);

	if (r_pipeline_pairs != nullptr) {
		r_pipeline_pairs->entries.push_back({ p_shader, r_pipeline_key });
	}
}

void RenderForwardClustered::_request_advanced_groups_for_surface(const SurfacePipelineData &p_surface, const GlobalPipelineData &p_global) {
	// The surfaces whose pipelines below have the lightmap flag or are the material pass: the same conditions.
	const bool cards = p_surface.pt_rasterized && p_global.use_pt_rasterized_cards;
	const bool lightmap = (p_global.use_lightmaps && p_surface.can_use_lightmap) || cards;
	const bool material = cards && p_global.use_pt_rr_guides;
	if (lightmap || material) {
		p_surface.shader->request_advanced_groups(lightmap, material);
	}
}

void RenderForwardClustered::_request_material_pass_groups(RenderListType p_render_list) {
	// The bakes draw every material of the scene once: their material pass variants compile together, before the draw
	// list waits for the first one, as they did when the whole advanced group was enabled.
	const RenderList &list = render_list[p_render_list];
	for (uint32_t i = 0; i < list.elements.size(); i++) {
		SceneShaderForwardClustered::ShaderData *shader = list.elements[i]->shader;
		if (shader) {
			shader->request_advanced_groups(false, true);
		}
	}
}

void RenderForwardClustered::_mesh_compile_pipelines_for_surface(const SurfacePipelineData &p_surface, const GlobalPipelineData &p_global, RSE::PipelineSource p_source, PipelineBatch *r_pipeline_pairs, bool p_record) {
	if (p_record) {
		const SceneShaderForwardClustered::ShaderData::PrecompiledSurface precompiled = _precompiled_surface_from_data(p_surface);
		MutexLock lock(p_surface.shader->precompiled_surfaces_mutex);
		p_surface.shader->precompiled_surfaces.insert(precompiled);
	}
	_request_advanced_groups_for_surface(p_surface, p_global);

	bool octmap_use_storage = !copy_effects->get_raster_effects().has_flag(RendererRD::CopyEffects::RASTER_EFFECT_OCTMAP);

	// Retrieve from the scene shader which groups are currently enabled.
	const bool multiview_enabled = p_global.use_multiview && scene_shader.is_multiview_shader_group_enabled();
	const RD::DataFormat buffers_color_format = _render_buffers_get_preferred_color_format();
	const bool buffers_can_be_storage = _render_buffers_can_be_storage();

	// Set the attributes common to all pipelines.
	SceneShaderForwardClustered::ShaderData::PipelineKey pipeline_key;
	pipeline_key.cull_mode = RD::POLYGON_CULL_DISABLED;
	pipeline_key.primitive_type = p_surface.primitive;
	pipeline_key.wireframe = false;

	// Grab the shader and surface used for most passes.
	const uint32_t multiview_iterations = multiview_enabled ? 2 : 1;
	const uint32_t lightmap_iterations = p_global.use_lightmaps && p_surface.can_use_lightmap ? 2 : 1;
	const uint32_t alpha_iterations = p_surface.uses_transparent ? 2 : 1;
	for (uint32_t multiview = 0; multiview < multiview_iterations; multiview++) {
		for (uint32_t lightmap = 0; lightmap < lightmap_iterations; lightmap++) {
			for (uint32_t alpha = p_surface.uses_opaque ? 0 : 1; alpha < alpha_iterations; alpha++) {
				// Generate all the possible variants used during the color pass.
				pipeline_key.version = SceneShaderForwardClustered::PIPELINE_VERSION_COLOR_PASS;
				pipeline_key.color_pass_flags = 0;

				if (lightmap) {
					pipeline_key.color_pass_flags |= SceneShaderForwardClustered::PIPELINE_COLOR_PASS_FLAG_LIGHTMAP;
				}

				if (alpha) {
					pipeline_key.color_pass_flags |= SceneShaderForwardClustered::PIPELINE_COLOR_PASS_FLAG_TRANSPARENT;
				}

				if (multiview) {
					pipeline_key.color_pass_flags |= SceneShaderForwardClustered::PIPELINE_COLOR_PASS_FLAG_MULTIVIEW;
				} else if (p_global.use_reflection_probes) {
					// Reflection probe can't be rendered in multiview.
					pipeline_key.framebuffer_format_id = _get_reflection_probe_color_framebuffer_format_for_pipeline(octmap_use_storage);
					_mesh_compile_pipeline_for_surface(p_surface.shader, p_surface.surface_format, true, p_surface.instanced, p_source, pipeline_key, r_pipeline_pairs);
				}

				// View count is assumed to be 2 as the configuration is dependent on the viewport. It's likely a safe assumption for stereo rendering.
				uint32_t view_count = multiview ? 2 : 1;
				pipeline_key.framebuffer_format_id = _get_color_framebuffer_format_for_pipeline(buffers_color_format, buffers_can_be_storage, RD::TextureSamples(p_global.texture_samples), false, false, view_count);
				_mesh_compile_pipeline_for_surface(p_surface.shader, p_surface.surface_format, true, p_surface.instanced, p_source, pipeline_key, r_pipeline_pairs);

				// render_mode transparent_motion_vectors keeps a surface out of the reactive mask too.
				const bool no_reactive_alpha = p_global.use_no_reactive_alpha && (p_surface.shader->reactive_mask_disabled || p_surface.shader->transparent_motion_vectors);
				// render_mode transparent_motion_vectors: its pass after the transparent pass, in a view with motion vectors
				// (RenderForwardClustered::_render_transparent_motion_vectors()).
				const bool transparent_motion_vectors = alpha && p_global.use_motion_vectors && p_surface.shader->transparent_motion_vectors;

				if (alpha && no_reactive_alpha) {
					// The transparent pass under an upscaler that reads the color's alpha as its reactive mask: a material with
					// render_mode reactive_mask_disabled writes no alpha (RenderListParameters::no_reactive_alpha).
					SceneShaderForwardClustered::ShaderData::PipelineKey no_reactive_key = pipeline_key;
					no_reactive_key.no_reactive_alpha = true;
					_mesh_compile_pipeline_for_surface(p_surface.shader, p_surface.surface_format, true, p_surface.instanced, p_source, no_reactive_key, r_pipeline_pairs);
				}

				if (transparent_motion_vectors) {
					SceneShaderForwardClustered::ShaderData::PipelineKey motion_key = pipeline_key;
					motion_key.color_pass_flags |= SceneShaderForwardClustered::PIPELINE_COLOR_PASS_FLAG_MOTION_VECTORS;
					motion_key.motion_vectors_only = true;
					motion_key.framebuffer_format_id = _get_color_framebuffer_format_for_pipeline(buffers_color_format, buffers_can_be_storage, RD::TextureSamples(p_global.texture_samples), false, true, view_count);
					_mesh_compile_pipeline_for_surface(p_surface.shader, p_surface.surface_format, true, p_surface.instanced, p_source, motion_key, r_pipeline_pairs);

					if (p_global.use_no_reactive_alpha) {
						// Under FSR, the same pass writes the surface's reduced reactive value (motion_vectors_reactive_alpha).
						motion_key.motion_vectors_reactive_alpha = true;
						_mesh_compile_pipeline_for_surface(p_surface.shader, p_surface.surface_format, true, p_surface.instanced, p_source, motion_key, r_pipeline_pairs);
					}
				}

				if (alpha && !multiview && p_surface.shader->draw_after_upscaler && (p_global.use_after_upscaler || p_global.use_after_taa)) {
					// render_mode draw_after_upscaler: the transparent pass' pipeline into the resolved color alone
					// (_render_after_temporal_resolve()), raster and path traced views alike.
					SceneShaderForwardClustered::ShaderData::PipelineKey after_key = pipeline_key;
					if (p_global.use_after_upscaler) {
						after_key.framebuffer_format_id = _get_after_temporal_resolve_framebuffer_format_for_pipeline(buffers_color_format, buffers_can_be_storage, true, false);
						_mesh_compile_pipeline_for_surface(p_surface.shader, p_surface.surface_format, true, p_surface.instanced, p_source, after_key, r_pipeline_pairs);
					}
					if (p_global.use_after_taa) {
						after_key.framebuffer_format_id = _get_after_temporal_resolve_framebuffer_format_for_pipeline(buffers_color_format, buffers_can_be_storage, false, p_global.texture_samples > RD::TEXTURE_SAMPLES_1);
						_mesh_compile_pipeline_for_surface(p_surface.shader, p_surface.surface_format, true, p_surface.instanced, p_source, after_key, r_pipeline_pairs);
					}
				}

				// The raster transparent pass of a view tracing its shadows (Viewport.ray_traced_shadows) draws them all.
				const bool raster_rt_transparent = raster_rt_shadows_enabled && p_surface.shader->blend_mode != SceneShaderForwardClustered::ShaderData::BLEND_MODE_OIT;
				if (alpha && !multiview && (p_surface.pt_transparent || raster_rt_transparent) && p_global.use_rt_shadows && scene_shader.is_rt_shadows_shader_group_enabled()) {
					// The path tracer's transparent pass, for the surfaces it draws, and the raster one of a view tracing its
					// shadows: the others' material does not compile these variants (ShaderData::request_rt_shadows_groups()).
					SceneShaderForwardClustered::ShaderData::PipelineKey rt_shadows_key = pipeline_key;
					rt_shadows_key.color_pass_flags |= SceneShaderForwardClustered::PIPELINE_COLOR_PASS_FLAG_RT_SHADOWS;
					_mesh_compile_pipeline_for_surface(p_surface.shader, p_surface.surface_format, true, p_surface.instanced, p_source, rt_shadows_key, r_pipeline_pairs);

					if (transparent_motion_vectors) {
						// The path tracer's transparent motion vector pass: its transparent pass' flags (as its rasterized cards).
						SceneShaderForwardClustered::ShaderData::PipelineKey motion_key = rt_shadows_key;
						motion_key.color_pass_flags |= SceneShaderForwardClustered::PIPELINE_COLOR_PASS_FLAG_MOTION_VECTORS;
						motion_key.motion_vectors_only = true;
						motion_key.framebuffer_format_id = _get_color_framebuffer_format_for_pipeline(buffers_color_format, buffers_can_be_storage, RD::TextureSamples(p_global.texture_samples), false, true, 1);
						_mesh_compile_pipeline_for_surface(p_surface.shader, p_surface.surface_format, true, p_surface.instanced, p_source, motion_key, r_pipeline_pairs);

						if (p_global.use_no_reactive_alpha) {
							motion_key.motion_vectors_reactive_alpha = true;
							_mesh_compile_pipeline_for_surface(p_surface.shader, p_surface.surface_format, true, p_surface.instanced, p_source, motion_key, r_pipeline_pairs);
						}
					}

					if (no_reactive_alpha) {
						rt_shadows_key.no_reactive_alpha = true;
						_mesh_compile_pipeline_for_surface(p_surface.shader, p_surface.surface_format, true, p_surface.instanced, p_source, rt_shadows_key, r_pipeline_pairs);
					}
				}

				if (alpha && !multiview && p_global.use_pt_rr_transparency_layer && p_surface.pt_rr_transparency_layer) {
					// DLSS-RR's transparency layer: the path tracer's transparent pass into a target of its own, with
					// pipelines of their own (PipelineKey::rr_transparency_layer), never writing the reactive mask.
					SceneShaderForwardClustered::ShaderData::PipelineKey layer_key = pipeline_key;
					if (p_global.use_rt_shadows && scene_shader.is_rt_shadows_shader_group_enabled()) {
						layer_key.color_pass_flags |= SceneShaderForwardClustered::PIPELINE_COLOR_PASS_FLAG_RT_SHADOWS;
					}
					layer_key.rr_transparency_layer = true;
					layer_key.framebuffer_format_id = _get_pt_rr_transparency_layer_framebuffer_format_for_pipeline(buffers_color_format, buffers_can_be_storage);
					_mesh_compile_pipeline_for_surface(p_surface.shader, p_surface.surface_format, true, p_surface.instanced, p_source, layer_key, r_pipeline_pairs);
				}

				// The transparent pass strips both flags. Transparent motion vectors and rasterized
				// path tracing cards have their own pipelines, above and below respectively.
				if (alpha) {
					continue;
				}

				// Generate all the possible variants used during the advanced color passes.
				const uint32_t separate_specular_iterations = p_global.use_separate_specular ? 2 : 1;
				const uint32_t motion_vectors_iterations = p_global.use_motion_vectors ? 2 : 1;
				uint32_t base_color_pass_flags = pipeline_key.color_pass_flags;
				// The opaque surfaces that trace their own shadows in a view with a traced shadow mask (OPAQUE_SHADOW_TRACERS_ONLY):
				// the opaque passes' pipelines once more, with RT shadows.
				const bool opaque_shadow_tracer = !multiview && raster_rt_shadows_enabled && p_surface.shader->traces_opaque_shadows() && p_global.use_rt_shadows && scene_shader.is_rt_shadows_shader_group_enabled();
				if (opaque_shadow_tracer) {
					SceneShaderForwardClustered::ShaderData::PipelineKey tracer_key = pipeline_key;
					tracer_key.color_pass_flags |= SceneShaderForwardClustered::PIPELINE_COLOR_PASS_FLAG_RT_SHADOWS;
					_mesh_compile_pipeline_for_surface(p_surface.shader, p_surface.surface_format, true, p_surface.instanced, p_source, tracer_key, r_pipeline_pairs);
				}
				for (uint32_t separate_specular = 0; separate_specular < separate_specular_iterations; separate_specular++) {
					for (uint32_t motion_vectors = 0; motion_vectors < motion_vectors_iterations; motion_vectors++) {
						if (!separate_specular && !motion_vectors) {
							// This case was already generated.
							continue;
						}

						pipeline_key.color_pass_flags = base_color_pass_flags;

						if (separate_specular) {
							pipeline_key.color_pass_flags |= SceneShaderForwardClustered::PIPELINE_COLOR_PASS_FLAG_SEPARATE_SPECULAR;
						}

						if (motion_vectors) {
							pipeline_key.color_pass_flags |= SceneShaderForwardClustered::PIPELINE_COLOR_PASS_FLAG_MOTION_VECTORS;
						}

						pipeline_key.framebuffer_format_id = _get_color_framebuffer_format_for_pipeline(buffers_color_format, buffers_can_be_storage, RD::TextureSamples(p_global.texture_samples), separate_specular, motion_vectors, view_count);
						_mesh_compile_pipeline_for_surface(p_surface.shader, p_surface.surface_format, true, p_surface.instanced, p_source, pipeline_key, r_pipeline_pairs);

						if (opaque_shadow_tracer) {
							SceneShaderForwardClustered::ShaderData::PipelineKey tracer_key = pipeline_key;
							tracer_key.color_pass_flags |= SceneShaderForwardClustered::PIPELINE_COLOR_PASS_FLAG_RT_SHADOWS;
							_mesh_compile_pipeline_for_surface(p_surface.shader, p_surface.surface_format, true, p_surface.instanced, p_source, tracer_key, r_pipeline_pairs);
						}
					}
				}
			}
		}
	}

	if (p_surface.pt_rasterized && p_global.use_pt_rasterized_cards) {
		// A path traced view's rasterized cards ("Render Rasterized Cards", RenderForwardClusteredPT::_render_scene()): their
		// color drawn with the transparent pass' pipelines, with motion vectors when the view has them, writing no alpha under
		// an upscaler that reads it as its reactive mask; their depth is the depth pre-pass' (below). Single view only.
		// Lit by their traced probes as lightmap captures (PTProbes): the lightmap variant once a probe has its coefficients,
		// whatever lightmap the instance has.
		const bool rt_shadows = p_global.use_rt_shadows && scene_shader.is_rt_shadows_shader_group_enabled();
		for (uint32_t lightmap = 0; lightmap < 2; lightmap++) {
			pipeline_key.version = SceneShaderForwardClustered::PIPELINE_VERSION_COLOR_PASS;
			pipeline_key.color_pass_flags = SceneShaderForwardClustered::PIPELINE_COLOR_PASS_FLAG_TRANSPARENT;
			if (lightmap) {
				pipeline_key.color_pass_flags |= SceneShaderForwardClustered::PIPELINE_COLOR_PASS_FLAG_LIGHTMAP;
			}
			if (rt_shadows) {
				pipeline_key.color_pass_flags |= SceneShaderForwardClustered::PIPELINE_COLOR_PASS_FLAG_RT_SHADOWS;
			}
			if (p_global.use_motion_vectors) {
				pipeline_key.color_pass_flags |= SceneShaderForwardClustered::PIPELINE_COLOR_PASS_FLAG_MOTION_VECTORS;
			}
			pipeline_key.framebuffer_format_id = _get_color_framebuffer_format_for_pipeline(buffers_color_format, buffers_can_be_storage, RD::TextureSamples(p_global.texture_samples), false, p_global.use_motion_vectors, 1);
			_mesh_compile_pipeline_for_surface(p_surface.shader, p_surface.surface_format, true, p_surface.instanced, p_source, pipeline_key, r_pipeline_pairs);

			if (p_global.use_no_reactive_alpha) {
				pipeline_key.no_reactive_alpha = true;
				_mesh_compile_pipeline_for_surface(p_surface.shader, p_surface.surface_format, true, p_surface.instanced, p_source, pipeline_key, r_pipeline_pairs);
				pipeline_key.no_reactive_alpha = false;
			}
		}

		if (p_global.use_pt_rr_guides) {
			// Their material pass for DLSS-RR's guides, into the textures of its own.
			pipeline_key.version = SceneShaderForwardClustered::PIPELINE_VERSION_DEPTH_PASS_WITH_MATERIAL;
			pipeline_key.color_pass_flags = 0;
			pipeline_key.framebuffer_format_id = _get_pt_rr_material_framebuffer_format_for_pipeline();
			_mesh_compile_pipeline_for_surface(p_surface.shader, p_surface.surface_format, true, p_surface.instanced, p_source, pipeline_key, r_pipeline_pairs);
		}
	}

	if (!p_surface.uses_depth) {
		return;
	}

	// Generate the depth pipelines if the material supports depth or it must be part of the shadow pass.
	pipeline_key.color_pass_flags = 0;

	if (p_global.use_normal_and_roughness) {
		// A lot of different effects rely on normal and roughness being written to during the depth pass.
		pipeline_key.version = SceneShaderForwardClustered::PIPELINE_VERSION_DEPTH_PASS_WITH_NORMAL_AND_ROUGHNESS;
		pipeline_key.framebuffer_format_id = _get_depth_framebuffer_format_for_pipeline(buffers_can_be_storage, RD::TextureSamples(p_global.texture_samples), true, false);
		_mesh_compile_pipeline_for_surface(p_surface.shader, p_surface.surface_format, true, p_surface.instanced, p_source, pipeline_key, r_pipeline_pairs);
	}

	if (p_global.use_voxelgi) {
		// Depth pass with VoxelGI support.
		pipeline_key.version = SceneShaderForwardClustered::PIPELINE_VERSION_DEPTH_PASS_WITH_NORMAL_AND_ROUGHNESS_AND_VOXEL_GI;
		pipeline_key.framebuffer_format_id = _get_depth_framebuffer_format_for_pipeline(buffers_can_be_storage, RD::TextureSamples(p_global.texture_samples), true, true);
		_mesh_compile_pipeline_for_surface(p_surface.shader, p_surface.surface_format, true, p_surface.instanced, p_source, pipeline_key, r_pipeline_pairs);
	}

	if (p_global.use_sdfgi) {
		// _render_sdfgi() voxelizes into storage images with an empty framebuffer.
		pipeline_key.version = SceneShaderForwardClustered::PIPELINE_VERSION_DEPTH_PASS_WITH_SDF;
		pipeline_key.framebuffer_format_id = RD::get_singleton()->framebuffer_format_create_empty();
		_mesh_compile_pipeline_for_surface(p_surface.shader, p_surface.surface_format, true, p_surface.instanced, p_source, pipeline_key, r_pipeline_pairs);
	}

	// The dedicated depth passes use a different version of the surface and the shader.
	pipeline_key.primitive_type = p_surface.primitive_shadow;
	pipeline_key.version = SceneShaderForwardClustered::PIPELINE_VERSION_DEPTH_PASS;
	pipeline_key.framebuffer_format_id = _get_depth_framebuffer_format_for_pipeline(buffers_can_be_storage, RD::TextureSamples(p_global.texture_samples), false, false);
	_mesh_compile_pipeline_for_surface(p_surface.shader_shadow, p_surface.surface_shadow_format, true, p_surface.instanced, p_source, pipeline_key, r_pipeline_pairs);

	if (p_global.use_shadow_dual_paraboloid) {
		pipeline_key.version = SceneShaderForwardClustered::PIPELINE_VERSION_DEPTH_PASS_DP;
		_mesh_compile_pipeline_for_surface(p_surface.shader_shadow, p_surface.surface_shadow_format, true, p_surface.instanced, p_source, pipeline_key, r_pipeline_pairs);
	}

	if (p_global.use_shadow_cubemaps) {
		pipeline_key.version = SceneShaderForwardClustered::PIPELINE_VERSION_DEPTH_PASS;
		pipeline_key.framebuffer_format_id = _get_shadow_cubemap_framebuffer_format_for_pipeline();
		_mesh_compile_pipeline_for_surface(p_surface.shader_shadow, p_surface.surface_shadow_format, true, p_surface.instanced, p_source, pipeline_key, r_pipeline_pairs);

		if (shadow_cube_one_pass) {
			// Same framebuffer format: the layered framebuffer has the faces' single attachment.
			pipeline_key.version = SceneShaderForwardClustered::PIPELINE_VERSION_DEPTH_PASS_CUBE_LAYERED;
			_mesh_compile_pipeline_for_surface(p_surface.shader_shadow, p_surface.surface_shadow_format, true, p_surface.instanced, p_source, pipeline_key, r_pipeline_pairs);
		}
	}

	// Atlas shadowmaps (omni lights) can be in both 16-bit and 32-bit versions.
	const uint32_t use_16_bits_start = p_global.use_32_bit_shadows ? 0 : 1;
	const uint32_t use_16_bits_iterations = p_global.use_16_bit_shadows ? 2 : 1;
	for (uint32_t use_16_bits = use_16_bits_start; use_16_bits < use_16_bits_iterations; use_16_bits++) {
		pipeline_key.version = SceneShaderForwardClustered::PIPELINE_VERSION_DEPTH_PASS;
		pipeline_key.framebuffer_format_id = _get_shadow_atlas_framebuffer_format_for_pipeline(use_16_bits);
		_mesh_compile_pipeline_for_surface(p_surface.shader_shadow, p_surface.surface_shadow_format, true, p_surface.instanced, p_source, pipeline_key, r_pipeline_pairs);

		if (p_global.use_shadow_dual_paraboloid) {
			pipeline_key.version = SceneShaderForwardClustered::PIPELINE_VERSION_DEPTH_PASS_DP;
			_mesh_compile_pipeline_for_surface(p_surface.shader_shadow, p_surface.surface_shadow_format, true, p_surface.instanced, p_source, pipeline_key, r_pipeline_pairs);
		}
	}

	if (p_global.use_reflection_probes) {
		// Depth pass for reflection probes. Normally this will be redundant as the format is the exact same as the shadow cubemap.
		pipeline_key.version = SceneShaderForwardClustered::PIPELINE_VERSION_DEPTH_PASS;
		pipeline_key.framebuffer_format_id = _get_reflection_probe_depth_framebuffer_format_for_pipeline();
		_mesh_compile_pipeline_for_surface(p_surface.shader_shadow, p_surface.surface_shadow_format, true, p_surface.instanced, p_source, pipeline_key, r_pipeline_pairs);
	}
}

void RenderForwardClustered::_mesh_generate_all_pipelines_for_surface_cache(GeometryInstanceSurfaceDataCache *p_surface_cache, const GlobalPipelineData &p_global) {
	bool uses_alpha_pass = (p_surface_cache->flags & GeometryInstanceSurfaceDataCache::FLAG_PASS_ALPHA) != 0;
	float multiplied_fade_alpha = p_surface_cache->owner->force_alpha * p_surface_cache->owner->parent_fade_alpha;
	bool uses_fade = (multiplied_fade_alpha < FADE_ALPHA_PASS_THRESHOLD) || p_surface_cache->owner->fade_near || p_surface_cache->owner->fade_far;
	RendererRD::MeshStorage *mesh_storage = RendererRD::MeshStorage::get_singleton();
	SurfacePipelineData surface;
	surface.surface_format = mesh_storage->mesh_surface_get_format(p_surface_cache->surface);
	surface.surface_shadow_format = mesh_storage->mesh_surface_get_format(p_surface_cache->surface_shadow);
	surface.primitive = mesh_storage->mesh_surface_get_primitive(p_surface_cache->surface);
	surface.primitive_shadow = mesh_storage->mesh_surface_get_primitive(p_surface_cache->surface_shadow);
	surface.shader = p_surface_cache->shader;
	surface.shader_shadow = p_surface_cache->shader_shadow;
	surface.instanced = p_surface_cache->owner->mesh_instance.is_valid();
	// A surface the opaque passes draw in the views that do not apply its alpha antialiasing has both sets of pipelines.
	surface.uses_opaque = !uses_alpha_pass || (p_surface_cache->flags & GeometryInstanceSurfaceDataCache::FLAG_ALPHA_ANTIALIASING_ONLY);
	surface.uses_transparent = uses_alpha_pass || uses_fade;
	surface.uses_depth = (p_surface_cache->flags & (GeometryInstanceSurfaceDataCache::FLAG_PASS_DEPTH | GeometryInstanceSurfaceDataCache::FLAG_PASS_OPAQUE | GeometryInstanceSurfaceDataCache::FLAG_PASS_SHADOW)) != 0;
	surface.can_use_lightmap = p_surface_cache->owner->lightmap_instance.is_valid() || p_surface_cache->owner->lightmap_sh;
	surface.pt_rasterized = p_surface_cache->rt_pass_flags & GeometryInstanceSurfaceDataCache::FLAG_PT_RASTERIZED;
	surface.pt_rr_transparency_layer = (p_surface_cache->rt_pass_flags & GeometryInstanceSurfaceDataCache::FLAG_PASS_ALPHA) && _rr_transparency_layer_shader(p_surface_cache->shader, surface.pt_rasterized);
	// As _fill_render_list_chunk() sends a surface to the path tracer's transparent pass: rt_pass_flags, or the instance's fade.
	surface.pt_transparent = (p_surface_cache->rt_pass_flags & GeometryInstanceSurfaceDataCache::FLAG_PASS_ALPHA) || uses_fade;
#if defined(TOOLS_ENABLED) && defined(RD_ENABLED) && !defined(_3D_DISABLED)
	if (RendererRD::PipelineSampleCapture::active.is_set()) {
		RendererRD::PipelineSampleCapture::observe(surface.shader->code, surface.shader->path, surface.surface_format, surface.surface_shadow_format, surface.primitive, surface.primitive_shadow, p_surface_cache->owner->data->base_type == RSE::INSTANCE_PARTICLES, surface.instanced, uses_fade);
	}
#endif
	_mesh_compile_pipelines_for_surface(surface, p_global, RSE::PIPELINE_SOURCE_SURFACE);
	_mesh_generate_extra_pipelines_for_surface_cache(p_surface_cache);
}

void RenderForwardClustered::_rt_precache_surface_material(const GeometryInstanceSurfaceDataCache *p_surface) {
	// The surfaces and the material RenderRaytracing::build_tlas() traces them with (override > surface > mesh).
	const GeometryInstanceForwardClustered *ginstance = p_surface->owner;
	const RSE::InstanceType base_type = ginstance->data->base_type;
	if (base_type == RSE::INSTANCE_PARTICLES) {
		// Traced particles: their opaque and cut-out draw passes (a card's material), and the additive ones seen in
		// reflections, as build_tlas() takes them.
		const bool effect = p_surface->shader && p_surface->shader->rt_reflected() && p_surface->shader->rt_reflects_particles();
		if (pt_traces_particles(ginstance) && (effect || (p_surface->rt_pass_flags & GeometryInstanceSurfaceDataCache::FLAG_PT_RASTERIZED)) && p_surface->material_rid.is_valid()) {
			rt_precache_materials.push_back(p_surface->material_rid);
		}
		return;
	}
	if ((base_type != RSE::INSTANCE_MESH && base_type != RSE::INSTANCE_MULTIMESH) || ginstance->rt_procedural) {
		return;
	}
	if ((p_surface->rt_pass_flags & GeometryInstanceSurfaceDataCache::FLAG_PASS_ALPHA) && !(p_surface->rt_pass_flags & GeometryInstanceSurfaceDataCache::FLAG_PT_RASTERIZED)) {
		// Rasterized by the transparent pass; a mesh's is traced for the front layer's reflections, unless the TLAS leaves
		// it out (rt_never_traced()). A pathtracing_rasterized surface is traced as an opaque one (for the rays but the camera's).
		if (!p_surface->shader || (!p_surface->shader->rt_reflected() && (base_type == RSE::INSTANCE_MULTIMESH || p_surface->shader->rt_front_layer_skipped()))) {
			return;
		}
	}
	RID material;
	if (p_surface->material_rid.is_valid()) {
		material = p_surface->material_rid; // A next pass or the overlay is traced with its own material.
	} else if (ginstance->data->material_override.is_valid()) {
		material = ginstance->data->material_override;
	} else if (p_surface->surface_index < ginstance->data->surface_materials.size() && ginstance->data->surface_materials[p_surface->surface_index].is_valid()) {
		material = ginstance->data->surface_materials[p_surface->surface_index];
	} else {
		RendererRD::MeshStorage *mesh_storage = RendererRD::MeshStorage::get_singleton();
		const RID mesh = base_type == RSE::INSTANCE_MULTIMESH ? mesh_storage->multimesh_get_mesh(ginstance->data->base) : ginstance->data->base;
		if (mesh.is_valid() && mesh_storage->owns_mesh(mesh)) {
			material = mesh_storage->mesh_surface_get_material(mesh, p_surface->surface_index);
		}
	}
	if (material.is_valid()) {
		rt_precache_materials.push_back(material);
	}
}

void RenderForwardClustered::_rt_precache_all_surface_materials() {
	for (SelfList<GeometryInstanceSurfaceDataCache> *list = geometry_surface_compilation_all_list.first(); list; list = list->next()) {
		_rt_precache_surface_material(list->self());
	}
}

bool RenderForwardClustered::pt_traces_particles(const GeometryInstanceForwardClustered *p_instance) {
	if (p_instance->data->base_type != RSE::INSTANCE_PARTICLES || !GLOBAL_GET_CACHED(bool, "rendering/pathtracing/trace_gpu_particles")) {
		return false;
	}
	// The particles' TLAS instances are written on the GPU from their instance buffer (RenderRaytracing's
	// tlas_expand_supported): without the standard instance layout, they would have to be read back to the CPU.
	static const bool expand_supported = RD::get_singleton()->tlas_instance_layout_is_standard() && RD::get_singleton()->has_feature(RD::SUPPORTS_BUFFER_DEVICE_ADDRESS);
	// A trail's sections are one mesh skinned by the trail's bind poses in the vertex stage: its BLAS cannot be the mesh's.
	return expand_supported && p_instance->trail_steps <= 1 && RendererRD::ParticlesStorage::get_singleton()->particles_get_mode(p_instance->data->base) == RSE::PARTICLES_MODE_3D;
}

bool RenderForwardClustered::pt_traces_particles_surface(const GeometryInstanceSurfaceDataCache *p_surface) {
	return (p_surface->rt_pass_flags & GeometryInstanceSurfaceDataCache::FLAG_PT_PARTICLES_CARD) && pt_traces_particles(p_surface->owner);
}

void RenderForwardClustered::_update_dirty_geometry_instances() {
	while (geometry_instance_dirty_list.first()) {
		_geometry_instance_update(geometry_instance_dirty_list.first()->self());
	}

	_update_dirty_geometry_pipelines();
}

void RenderForwardClustered::_update_dirty_geometry_pipelines() {
	global_pipeline_data_published.set(global_pipeline_data_required.key);
	if (global_pipeline_data_required.key != global_pipeline_data_compiled.key) {
		// Go through the entire list of surfaces and compile pipelines for everything again.
		for (GeometryInstanceSurfaceDataCache &surface_cache : geometry_surface_compilation_all_list) {
			_mesh_generate_all_pipelines_for_surface_cache(&surface_cache, global_pipeline_data_required);

			if (surface_cache.compilation_dirty_element.in_list()) {
				// Remove any elements from the dirty list as they don't need to be processed again.
				geometry_surface_compilation_dirty_list.remove(&surface_cache.compilation_dirty_element);
			}
		}

		global_pipeline_data_compiled.key = global_pipeline_data_required.key;

		// And for the surfaces compiled before with surface caches or meshes that are gone.
		_update_precompiled_surfaces(true);
	} else {
		_update_precompiled_surfaces(false);

		// Compile pipelines only for the dirty list.
		if (!geometry_surface_compilation_dirty_list.first()) {
			return;
		}

		while (geometry_surface_compilation_dirty_list.first() != nullptr) {
			GeometryInstanceSurfaceDataCache *surface_cache = geometry_surface_compilation_dirty_list.first()->self();
			_mesh_generate_all_pipelines_for_surface_cache(surface_cache, global_pipeline_data_compiled);
			surface_cache->compilation_dirty_element.remove_from_list();
		}
	}
}

// Primitive types fit in 3 bits (RSE::PRIMITIVE_MAX = 5).
static_assert(RSE::PRIMITIVE_MAX <= 8);

SceneShaderForwardClustered::ShaderData::PrecompiledSurface RenderForwardClustered::_precompiled_surface_from_data(const SurfacePipelineData &p_surface) {
	SceneShaderForwardClustered::ShaderData::PrecompiledSurface precompiled;
	precompiled.format = p_surface.surface_format;
	precompiled.shadow_format = p_surface.surface_shadow_format;
	precompiled.flags = uint32_t(p_surface.primitive) | (uint32_t(p_surface.primitive_shadow) << 3) |
			(p_surface.instanced ? 1u << 6 : 0u) | (p_surface.uses_opaque ? 1u << 7 : 0u) | (p_surface.uses_transparent ? 1u << 8 : 0u) |
			(p_surface.uses_depth ? 1u << 9 : 0u) | (p_surface.can_use_lightmap ? 1u << 10 : 0u) | (p_surface.pt_rasterized ? 1u << 11 : 0u) |
			(p_surface.pt_rr_transparency_layer ? 1u << 12 : 0u) | (p_surface.shader_shadow == p_surface.shader ? 1u << 13 : 0u) |
			(p_surface.pt_transparent ? 1u << 14 : 0u);
	return precompiled;
}

RenderForwardClustered::SurfacePipelineData RenderForwardClustered::_precompiled_surface_to_data(SceneShaderForwardClustered::ShaderData *p_shader, const SceneShaderForwardClustered::ShaderData::PrecompiledSurface &p_surface) {
	SurfacePipelineData surface;
	surface.surface_format = p_surface.format;
	surface.surface_shadow_format = p_surface.shadow_format;
	surface.primitive = RSE::PrimitiveType(p_surface.flags & 7);
	surface.primitive_shadow = RSE::PrimitiveType((p_surface.flags >> 3) & 7);
	surface.instanced = p_surface.flags & (1u << 6);
	surface.uses_opaque = p_surface.flags & (1u << 7);
	surface.uses_transparent = p_surface.flags & (1u << 8);
	surface.uses_depth = p_surface.flags & (1u << 9);
	surface.can_use_lightmap = p_surface.flags & (1u << 10);
	surface.pt_rasterized = p_surface.flags & (1u << 11);
	surface.pt_rr_transparency_layer = p_surface.flags & (1u << 12);
	surface.pt_transparent = p_surface.flags & (1u << 14);
	surface.shader = p_shader;
	surface.shader_shadow = p_shader;
	if (!(p_surface.flags & (1u << 13))) {
		// The shared shadow material (ShaderData::uses_shared_shadow_material()): the default material's shader.
		const SceneShaderForwardClustered::MaterialData *material_shadow = static_cast<SceneShaderForwardClustered::MaterialData *>(RendererRD::MaterialStorage::get_singleton()->material_get_data(scene_shader.default_material, RendererRD::MaterialStorage::SHADER_TYPE_3D));
		surface.shader_shadow = material_shadow ? material_shadow->shader_data : nullptr;
	}
	return surface;
}

void RenderForwardClustered::_update_precompiled_surfaces(bool p_requirements_changed) {
	// Godot compiles a surface's pipelines for the global requirements known when the surface appears (mesh load,
	// surface cache), and recompiles them when the requirements change for the surface caches alive then. A surface met
	// before that and drawn again later (a game's prewarm under its loading screen, before its temporal upscaler runs:
	// no motion vector pipelines) had its new pipelines compiled at its next draw, waiting for its ubershader there.
	// Unreal precaches from the passes a primitive can be drawn in, not from what the last frame drew ("PSO Precaching
	// for Unreal Engine"); here every shader keeps the surfaces it compiled for, and they are compiled again for the new
	// requirements as soon as the shader's own compilation (a new variant group, such as the motion vectors' advanced
	// group) is over: the render thread never waits for it.
	if (p_requirements_changed) {
		precompiled_surfaces_update_pending = true;
	}
	if (!precompiled_surfaces_update_pending) {
		return;
	}
	precompiled_surfaces_update_pending = false;

	thread_local LocalVector<SceneShaderForwardClustered::ShaderData::PrecompiledSurface> surfaces;
	for (SceneShaderForwardClustered::ShaderData *shader_ptr : scene_shader.get_shaders()) {
		SceneShaderForwardClustered::ShaderData &shader = *shader_ptr;
		if (!shader.code_lock.read_try_lock()) {
			continue; // A loading thread is creating it: its surfaces will come after, compiled for the new requirements.
		}
		// Once its version is there, only this thread changes the shader's code.
		if (p_requirements_changed) {
			shader.precompiled_surfaces_update = true;
		}
		if (shader.version.is_null()) {
			shader.precompiled_surfaces_update = false; // Its code never compiled, or not yet: nothing to draw with.
		}
		const bool update = shader.precompiled_surfaces_update;
		shader.code_lock.read_unlock();
		if (!update) {
			continue;
		}

		surfaces.clear();
		{
			MutexLock lock(shader.precompiled_surfaces_mutex);
			for (const SceneShaderForwardClustered::ShaderData::PrecompiledSurface &surface : shader.precompiled_surfaces) {
				surfaces.push_back(surface);
			}
		}
		// The on-demand advanced groups the new requirements need for these surfaces, before waiting for the shader's groups:
		// the compilations below must not start them (their first fetch would wait for them here).
		for (const SceneShaderForwardClustered::ShaderData::PrecompiledSurface &precompiled : surfaces) {
			_request_advanced_groups_for_surface(_precompiled_surface_to_data(&shader, precompiled), global_pipeline_data_compiled);
		}
		if (!scene_shader.shader.version_is_compiled(shader.version)) {
			precompiled_surfaces_update_pending = true; // Again next frame.
			continue;
		}

		bool shadow_shader_ready = true;
		for (const SceneShaderForwardClustered::ShaderData::PrecompiledSurface &precompiled : surfaces) {
			const SurfacePipelineData surface = _precompiled_surface_to_data(&shader, precompiled);
			if (surface.shader_shadow != surface.shader && (surface.shader_shadow == nullptr || !scene_shader.shader.version_is_compiled(surface.shader_shadow->version))) {
				shadow_shader_ready = false;
				break;
			}
		}
		if (!shadow_shader_ready) {
			precompiled_surfaces_update_pending = true;
			continue;
		}

		shader.precompiled_surfaces_update = false;
		if (!shader.is_valid()) {
			continue; // A failed compilation: its surfaces draw with the default material (_geometry_instance_add_surface()).
		}
		for (const SceneShaderForwardClustered::ShaderData::PrecompiledSurface &precompiled : surfaces) {
			// Counted as the mesh loads' compilations: ahead of the draw, from surfaces met before.
			_mesh_compile_pipelines_for_surface(_precompiled_surface_to_data(&shader, precompiled), global_pipeline_data_compiled, RSE::PIPELINE_SOURCE_MESH, nullptr, false);
		}
	}
}

void RenderForwardClustered::_geometry_instance_dependency_changed(Dependency::DependencyChangedNotification p_notification, DependencyTracker *p_tracker) {
	switch (p_notification) {
		case Dependency::DEPENDENCY_CHANGED_MATERIAL:
		case Dependency::DEPENDENCY_CHANGED_MESH:
		case Dependency::DEPENDENCY_CHANGED_PARTICLES:
		case Dependency::DEPENDENCY_CHANGED_PARTICLES_INSTANCES:
		case Dependency::DEPENDENCY_CHANGED_MULTIMESH:
		case Dependency::DEPENDENCY_CHANGED_SKELETON_DATA: {
			static_cast<RenderGeometryInstance *>(p_tracker->userdata)->_mark_dirty();
			static_cast<GeometryInstanceForwardClustered *>(p_tracker->userdata)->data->dirty_dependencies = true;
		} break;
		case Dependency::DEPENDENCY_CHANGED_MULTIMESH_VISIBLE_INSTANCES: {
			GeometryInstanceForwardClustered *ginstance = static_cast<GeometryInstanceForwardClustered *>(p_tracker->userdata);
			if (ginstance->data->base_type == RSE::INSTANCE_MULTIMESH) {
				ginstance->instance_count = RendererRD::MeshStorage::get_singleton()->multimesh_get_instances_to_draw_3d(ginstance->data->base);
			}
		} break;
		default: {
			//rest of notifications of no interest
		} break;
	}
}
void RenderForwardClustered::_geometry_instance_dependency_deleted(const RID &p_dependency, DependencyTracker *p_tracker) {
	static_cast<RenderGeometryInstance *>(p_tracker->userdata)->_mark_dirty();
	static_cast<GeometryInstanceForwardClustered *>(p_tracker->userdata)->data->dirty_dependencies = true;
}

RenderGeometryInstance *RenderForwardClustered::geometry_instance_create(RID p_base) {
	RSE::InstanceType type = RSG::utilities->get_base_type(p_base);
	ERR_FAIL_COND_V(!((1 << type) & RSE::INSTANCE_GEOMETRY_MASK), nullptr);

	GeometryInstanceForwardClustered *ginstance = geometry_instance_alloc.alloc();
	ginstance->data = memnew(GeometryInstanceForwardClustered::Data);

	ginstance->data->base = p_base;
	ginstance->data->base_type = type;
	ginstance->data->dependency_tracker.userdata = ginstance;
	ginstance->data->dependency_tracker.changed_callback = _geometry_instance_dependency_changed;
	ginstance->data->dependency_tracker.deleted_callback = _geometry_instance_dependency_deleted;

	_instance_slot_alloc(ginstance);
	if (geometry_instance_rt_index_free_list.is_empty()) {
		ginstance->rt_index = geometry_instance_rt_index_count++;
	} else {
		ginstance->rt_index = geometry_instance_rt_index_free_list[geometry_instance_rt_index_free_list.size() - 1];
		geometry_instance_rt_index_free_list.resize(geometry_instance_rt_index_free_list.size() - 1);
	}
	ginstance->_renew_rt_surfaces_version();

	ginstance->_mark_dirty();

	return ginstance;
}

void RenderForwardClustered::GeometryInstanceForwardClustered::set_transform(const Transform3D &p_transform, const AABB &p_aabb, const AABB &p_transformed_aabb) {
	// Stamp the frame that will draw this transform: instance updates may also be applied from the command queue,
	// before begin_frame() advances the frame counter (see get_pending_frame_number()).
	uint64_t frame = RSG::rasterizer->get_pending_frame_number();
	if (unlikely(created_frame == 0)) {
		created_frame = frame;
	}
	if (frame != prev_transform_change_frame) {
		prev_transform = transform;
		prev_transform_change_frame = frame;
		transform_status = TransformStatus::MOVED;
	} else if (unlikely(transform_status == TransformStatus::TELEPORTED)) {
		// Moved again after a teleport, before any draw: still no motion to show.
		prev_transform = p_transform;
	}

	RenderGeometryInstanceBase::set_transform(p_transform, p_aabb, p_transformed_aabb);

	if (unlikely(frame == created_frame)) {
		// A new instance has no motion yet, rather than motion from the identity default. A geometry instance
		// that replaces another one inherits its history instead (set_motion_history()).
		prev_transform = transform;
	}

	// The path tracer reuses a surface's cached TLAS transform while the instance is NONE. A transform
	// set while the instance was outside the RT lists would otherwise survive to the frame it re-enters.
	for (GeometryInstanceSurfaceDataCache *surf = surface_caches; surf; surf = surf->next) {
		surf->cached_final_transform_valid = false;
	}

	_mark_instance_slot_dirty();
}

void RenderForwardClustered::GeometryInstanceForwardClustered::reset_motion_vectors() {
	prev_transform = transform;
	transform_status = TransformStatus::TELEPORTED;
	_mark_instance_slot_dirty();
}

void RenderForwardClustered::GeometryInstanceForwardClustered::set_picture_changed() {
	picture_changed_frame = RSG::rasterizer->get_pending_frame_number();
}

void RenderForwardClustered::GeometryInstanceForwardClustered::set_layer_mask(uint32_t p_layer_mask) {
	RenderGeometryInstanceBase::set_layer_mask(p_layer_mask);
	_mark_instance_slot_dirty();
}

bool RenderForwardClustered::GeometryInstanceForwardClustered::get_shadow_caster_state(const Vector3 &p_lod_origin, float p_lod_distance_multiplier, float p_screen_mesh_lod_threshold, ShadowCasterState &r_state) const {
	const RendererRD::MeshStorage *mesh_storage = RendererRD::MeshStorage::get_singleton();
	const RendererRD::MaterialStorage *material_storage = RendererRD::MaterialStorage::get_singleton();
	const bool multimesh = data->base_type == RSE::INSTANCE_MULTIMESH;
	if (dirty_list_element.in_list() || mesh_instance.is_valid() || (data->base_type != RSE::INSTANCE_MESH && !multimesh)) {
		return false;
	}
	if (multimesh && ((base_flags & INSTANCE_DATA_FLAG_MULTIMESH_INDIRECT) || mesh_storage->multimesh_is_rt_gpu_written(data->base))) {
		return false;
	}

	uint64_t content = multimesh ? mesh_storage->multimesh_get_last_change(data->base) : 0;
	content = hash64_murmur3_64(hash_murmur3_one_float(force_alpha, hash_murmur3_one_float(parent_fade_alpha)), content);
	uint64_t lods = 0;
	bool uses_instance_uniforms = false;

	// The levels of detail as _fill_render_list_chunk() takes them.
	const Vector3 aabb_max = transformed_aabb.position + transformed_aabb.size;
	const float lod_distance = Vector3().max(transformed_aabb.position - p_lod_origin).max(p_lod_origin - aabb_max).length() * p_lod_distance_multiplier;
	const bool use_lods = p_screen_mesh_lod_threshold > 0.0 && RenderForwardClustered::singleton->get_debug_draw_mode() != RSE::VIEWPORT_DEBUG_DRAW_DISABLE_LOD;

	for (const GeometryInstanceSurfaceDataCache *surf = surface_caches; surf; surf = surf->next) {
		if (!(surf->flags & GeometryInstanceSurfaceDataCache::FLAG_PASS_SHADOW)) {
			continue;
		}
		if (mesh_storage->mesh_surface_get_rt_gpu_written(surf->surface_shadow)) {
			return false;
		}
		content = hash64_murmur3_64((uint64_t(surf->flags) << 32) | mesh_storage->mesh_surface_get_rt_invalidation_counter(surf->surface_shadow), content);
		if (!(surf->flags & GeometryInstanceSurfaceDataCache::FLAG_USES_SHARED_SHADOW_MATERIAL)) {
			// Its own shader decides what it draws.
			uint64_t textures = 0;
			if (surf->shader_shadow->shadow_depends_on_frame || !surf->material->get_textures_content_key(textures)) {
				return false;
			}
			content = hash64_murmur3_64(surf->material_uniform_set_shadow.get_id(), content);
			content = hash64_murmur3_64(textures, content);
			if (surf->material_rid.is_valid()) {
				content = hash64_murmur3_64(material_storage->material_get_rt_invalidation_counter(surf->material_rid), content);
			}
			if (surf->shader_shadow->uses_global_uniforms) {
				content = hash64_murmur3_64(material_storage->global_shader_uniforms_get_version(), content);
			}
			uses_instance_uniforms = uses_instance_uniforms || surf->shader_shadow->uses_instance_uniforms;
		}
		if (use_lods && mesh_storage->mesh_surface_has_lod(surf->surface)) {
			uint32_t indices = 0;
			lods = hash64_murmur3_64(mesh_storage->mesh_surface_get_lod(surf->surface, lod_model_scale * lod_bias, lod_distance, p_screen_mesh_lod_threshold, indices), lods);
		}
	}

	r_state.content = content;
	r_state.lods = lods;
	r_state.uses_instance_uniforms = uses_instance_uniforms;
	return true;
}

bool RenderForwardClustered::GeometryInstanceForwardClustered::get_motion_history(MotionHistory &r_history) const {
	r_history.transform = transform;
	r_history.prev_transform = prev_transform;
	r_history.change_frame = prev_transform_change_frame;
	r_history.created_frame = created_frame;
	r_history.last_aged_frame = last_aged_frame;
	r_history.status = transform_status;
	return true;
}

void RenderForwardClustered::GeometryInstanceForwardClustered::set_motion_history(const MotionHistory &p_history) {
	// Continue where the replaced geometry instance left off: its transform is the one last drawn,
	// so the set_transform() that follows computes the motion from it, not from the identity default.
	transform = p_history.transform;
	prev_transform = p_history.prev_transform;
	prev_transform_change_frame = p_history.change_frame;
	created_frame = p_history.created_frame;
	last_aged_frame = p_history.last_aged_frame;
	transform_status = TransformStatus(p_history.status);
	_mark_instance_slot_dirty();
}

void RenderForwardClustered::GeometryInstanceForwardClustered::age_out_motion(uint64_t p_frame) {
	if (last_aged_frame == p_frame) {
		return; // Already processed this frame (e.g. appears in both raster and RT lists).
	}
	last_aged_frame = p_frame;
	// The stamp is the frame that first draws the new transform (see set_transform()), so the motion
	// is shown in exactly that frame and dropped in the next.
	if (transform_status != TransformStatus::NONE && p_frame > prev_transform_change_frame && prev_transform_change_frame) {
		prev_transform = transform;
		transform_status = TransformStatus::NONE;
		_mark_instance_slot_dirty();
	}
}

void RenderForwardClustered::GeometryInstanceForwardClustered::set_use_lightmap(RID p_lightmap_instance, const Rect2 &p_lightmap_uv_scale, int p_lightmap_slice_index) {
	lightmap_instance = p_lightmap_instance;
	lightmap_uv_scale = p_lightmap_uv_scale;
	lightmap_slice_index = p_lightmap_slice_index;

	_mark_dirty();
}

void RenderForwardClustered::GeometryInstanceForwardClustered::set_lightmap_capture(const Color *p_sh9) {
	// Called every frame by the scene cull: the surfaces are rebuilt only when the capture appears or goes away.
	if (p_sh9) {
		if (lightmap_sh == nullptr) {
			lightmap_sh = RenderForwardClustered::get_singleton()->geometry_instance_lightmap_sh.alloc();
			_mark_dirty();
		}

		memcpy(lightmap_sh->sh, p_sh9, sizeof(Color) * 9);
	} else if (lightmap_sh != nullptr) {
		RenderForwardClustered::get_singleton()->geometry_instance_lightmap_sh.free(lightmap_sh);
		lightmap_sh = nullptr;
		_mark_dirty();
	}
}

void RenderForwardClustered::GeometryInstanceForwardClustered::_renew_rt_surfaces_version() {
	rt_surfaces_version = ++RenderForwardClustered::get_singleton()->geometry_instance_rt_surfaces_version;
}

RTProceduralState *RenderForwardClustered::GeometryInstanceForwardClustered::_ensure_procedural_state() {
	if (!rt_procedural) {
		rt_procedural = memnew(RTProceduralState);
		_renew_rt_surfaces_version();
	}
	return rt_procedural;
}

void RenderForwardClustered::GeometryInstanceForwardClustered::set_rt_procedural(bool p_procedural, const AABB &p_aabb) {
	if (p_procedural) {
		RTProceduralState *s = _ensure_procedural_state();
		if (s->culling_aabb != p_aabb) {
			s->dirty = true;
			_renew_rt_surfaces_version();
		}
		s->culling_aabb = p_aabb;
	} else if (rt_procedural) {
		_free_procedural_state();
	}
}

void RenderForwardClustered::GeometryInstanceForwardClustered::set_rt_procedural_bounds(const Vector<float> &p_aabb_data, bool p_expose_bounds) {
	RTProceduralState *s = _ensure_procedural_state();
	if (s->aabb_data != p_aabb_data || s->expose_bounds != p_expose_bounds) {
		s->dirty = true;
		_renew_rt_surfaces_version();
	}
	s->aabb_data = p_aabb_data;
	s->expose_bounds = p_expose_bounds;
}

void RenderForwardClustered::GeometryInstanceForwardClustered::_free_procedural_state() {
	if (!rt_procedural) {
		return;
	}
	if (rt_procedural->blas.is_valid()) {
		RD::get_singleton()->free_rid(rt_procedural->blas);
	}
	if (rt_procedural->gpu_buffer.is_valid()) {
		RD::get_singleton()->free_rid(rt_procedural->gpu_buffer);
	}
	memdelete(rt_procedural);
	rt_procedural = nullptr;
	_renew_rt_surfaces_version();
}

void RenderForwardClustered::geometry_instance_free(RenderGeometryInstance *p_geometry_instance) {
	GeometryInstanceForwardClustered *ginstance = static_cast<GeometryInstanceForwardClustered *>(p_geometry_instance);
	ERR_FAIL_NULL(ginstance);
	_instance_slot_free(ginstance);
	if (ginstance->lightmap_sh != nullptr) {
		geometry_instance_lightmap_sh.free(ginstance->lightmap_sh);
	}
	if (pt_probes && ginstance->pt_probe_slot >= 0) {
		pt_probes->release(ginstance->pt_probe_slot, ginstance);
	}
	ginstance->_free_procedural_state();
	GeometryInstanceSurfaceDataCache *surf = ginstance->surface_caches;
	while (surf) {
		GeometryInstanceSurfaceDataCache *next = surf->next;
		_surface_cache_free(surf);
		surf = next;
	}
	memdelete(ginstance->data);
	geometry_instance_rt_index_free_list.push_back(ginstance->rt_index);
	geometry_instance_alloc.free(ginstance);
}

uint32_t RenderForwardClustered::geometry_instance_get_pair_mask() {
	return (1 << RSE::INSTANCE_VOXEL_GI);
}

RendererSceneRenderRD::PreloadResult RenderForwardClustered::_preload_pipeline_surface(RID p_shader, const RenderingServerTypes::PipelineSurface &p_surface) {
	RendererRD::MaterialStorage::ShaderDataUsers users;
	SceneShaderForwardClustered::ShaderData *shader = p_shader.is_valid() ? static_cast<SceneShaderForwardClustered::ShaderData *>(users.add_shader(p_shader, RendererRD::MaterialStorage::SHADER_TYPE_3D)) : scene_shader.default_material_shader_ptr;
	if (!shader) {
		return PreloadResult::SKIPPED; // An expired RID must never select a different shader.
	}
	// A concurrent mesh loader can be waiting for compilation while holding
	// a read lock and the version mutex. Defer speculative work in that case.
	if (!shader->code_lock.write_try_lock()) {
		return PreloadResult::RETRY;
	}
	const bool shared_shadow = shader->uses_shared_shadow_material();
	SurfacePipelineData surface;
	surface.surface_format = p_surface.format;
	surface.surface_shadow_format = shared_shadow ? p_surface.shadow_format : p_surface.format;
	surface.primitive = p_surface.primitive;
	surface.primitive_shadow = shared_shadow ? p_surface.shadow_primitive : p_surface.primitive;
	surface.particles = p_surface.particles;
	surface.fades = p_surface.fades;
	surface.instanced = p_surface.instanced && !p_surface.particles;
	surface.shader = shader;
	surface.shader_shadow = shared_shadow ? scene_shader.default_material_shader_ptr : shader;
	// The preload owner resubmits its live batches on settings changes. Do not retain speculative layouts here.
	PipelineBatch batch;
	batch.preload_group = p_surface.progress.is_valid();
	const PreloadResult result = _submit_mesh_surface(surface, preload_pipeline_data, true, batch.preload_group ? &batch : nullptr, false, false, p_surface.prefer_offscreen_msaa);
	// Include the actual shadow shader. The pairs are only valid during this shader use.
	for (const ShaderPipelinePair &pair : batch.entries) {
		pair.first->pipeline_hash_map.observe_preload(pair.first->version, pair.second.hash(), p_surface.progress);
	}
	shader->code_lock.write_unlock();
	return result;
}

RendererSceneRenderRD::PreloadResult RenderForwardClustered::_submit_mesh_surface(SurfacePipelineData &p_surface, const GlobalPipelineData &p_global, bool p_hint, PipelineBatch *r_pipeline_pairs, bool p_record, bool p_incremental, bool p_prepare_offscreen) {
	SceneShaderForwardClustered::ShaderData *shader = p_surface.shader;
	SceneShaderForwardClustered::ShaderData *shader_shadow = p_surface.shader_shadow;
	if (p_hint && (shader->version.is_null() || !shader_shadow || shader_shadow->version.is_null())) {
		return PreloadResult::SKIPPED;
	}
	p_surface.uses_opaque = !shader->uses_alpha_pass() || (material_alpha_antialiasing != MATERIAL_ALPHA_ANTIALIASING_ALWAYS && shader->uses_alpha_pass_for_alpha_antialiasing_only());
	p_surface.uses_transparent = shader->uses_alpha_pass();
	p_surface.uses_depth = p_surface.uses_opaque || (p_surface.uses_transparent && shader->uses_depth_in_alpha_pass());
	// Particle draw meshes do not receive a baked lightmap from their UV2 layout.
	p_surface.can_use_lightmap = !p_surface.particles && (p_surface.surface_format & RSE::ARRAY_FORMAT_TEX_UV2);
	// Match the particle cards in _geometry_instance_add_surface_with_material().
	bool rt_alpha = false;
	{
		MutexLock rt_lock(shader->rt_mutex);
		rt_alpha = rt_uses_alpha_pass(shader);
	}
	p_surface.pt_rasterized = (p_surface.particles || shader->pathtracing_rasterized) && !rt_alpha;
	p_surface.pt_rr_transparency_layer = rt_alpha && _rr_transparency_layer_shader(shader, false);
	p_surface.pt_transparent = rt_alpha || p_surface.pt_rasterized;
	if (p_surface.fades) {
		// The transparent passes draw an instance while it fades, whatever its material, as uses_fade in
		// _mesh_generate_all_pipelines_for_surface_cache(). Its depth and shadow passes still follow the material alone.
		p_surface.uses_transparent = true;
		p_surface.pt_transparent = true;
	}
	RendererRD::MaterialStorage::IncrementalPipelineLayout layout;
	if (p_incremental) {
		// Render thread only, under code_lock. Include the current RT
		// classification, which can be updated separately from raster code.
		DEV_ASSERT(!r_pipeline_pairs && p_hint && p_record);
		const auto surface = _precompiled_surface_from_data(p_surface);
		layout = { surface.format, surface.shadow_format, pipeline_preload_generation.get(), p_global.key, surface.flags };
		if (shader->last_incremental_layout == layout) {
			return PreloadResult::SUBMITTED;
		}
	}
	if (p_surface.pt_transparent || (raster_rt_shadows_enabled && p_surface.uses_transparent && shader->blend_mode != SceneShaderForwardClustered::ShaderData::BLEND_MODE_OIT)) {
		shader->request_rt_shadows_groups(); // As _geometry_instance_add_surface_with_material() will.
	}
	if (p_hint) {
		_request_advanced_groups_for_surface(p_surface, p_global);
		// Read validity while polling the groups. A separate is_valid() could wait on a newly requested group.
		bool valid = false;
		bool shadow_valid = shader_shadow == shader;
		if (!scene_shader.shader.version_is_compiled(shader->version, &valid) ||
				(shader_shadow != shader && !scene_shader.shader.version_is_compiled(shader_shadow->version, &shadow_valid))) {
			return PreloadResult::RETRY;
		}
		if (!valid || !shadow_valid) {
			return PreloadResult::SKIPPED;
		}
	}
	// Limit extra formats to native scene descriptions and live overrides.
	// A group request describes the main view, not every other viewport.
	if (p_prepare_offscreen && p_hint && !r_pipeline_pairs && p_surface.uses_opaque && RSG::viewport) {
		uint32_t seen = 1u << p_global.texture_samples;
		for (const RendererViewport::Viewport *view : RSG::viewport->active_viewports) {
			if (view->viewport_to_screen != DisplayServerEnums::INVALID_WINDOW_ID || view->disable_3d || view->view_count != 1 || view->msaa_3d == RSE::VIEWPORT_MSAA_DISABLED) {
				continue;
			}
			const RD::TextureSamples samples = _get_pipeline_texture_samples(view);
			if (samples == RD::TEXTURE_SAMPLES_1 || (seen & (1u << samples))) {
				continue;
			}
			seen |= 1u << samples;
			SceneShaderForwardClustered::ShaderData::PipelineKey key;
			key.version = SceneShaderForwardClustered::PIPELINE_VERSION_COLOR_PASS;
			key.color_pass_flags = 0;
			key.cull_mode = RD::POLYGON_CULL_DISABLED;
			key.primitive_type = p_surface.primitive;
			key.wireframe = false;
			key.framebuffer_format_id = _get_color_framebuffer_format_for_pipeline(_render_buffers_get_preferred_color_format(), _render_buffers_can_be_storage(), samples, false, false, 1);
			_mesh_compile_pipeline_for_surface(shader, p_surface.surface_format, true, p_surface.instanced, RSE::PIPELINE_SOURCE_MESH, key);
		}
	}
	_mesh_compile_pipelines_for_surface(p_surface, p_global, RSE::PIPELINE_SOURCE_MESH, r_pipeline_pairs, p_record);
	if (p_incremental) {
		shader->last_incremental_layout = layout;
	}
	return PreloadResult::SUBMITTED;
}

void RenderForwardClustered::mesh_generate_pipelines(RID p_mesh, bool p_background_compilation, RID p_override_shader, int p_surface) {
	RendererRD::MeshStorage *mesh_storage = RendererRD::MeshStorage::get_singleton();
	RID shadow_mesh = mesh_storage->mesh_get_shadow_mesh(p_mesh);
	uint32_t first_surface = 0;
	uint32_t surface_end = 0;
	const RID *materials = nullptr;
	// A single surface without an override is an incremental material edit.
	// Only the bulk loader may wait for compilation or populate the material cache.
	const bool incremental = p_override_shader.is_null() && p_surface >= 0;
	const bool hint = incremental || p_override_shader.is_valid();
	if (hint) {
		// The mesh may have changed since the request was queued. Leave its material cache untouched.
		surface_end = mesh_storage->mesh_get_surface_count(p_mesh);
		if (p_surface != -1) {
			if (p_surface < 0 || uint32_t(p_surface) >= surface_end) {
				return;
			}
			first_surface = p_surface;
			surface_end = first_surface + 1;
		}
	} else {
		materials = mesh_storage->mesh_get_surface_count_and_materials(p_mesh, surface_end);
	}
	GlobalPipelineData global_pipeline_data = {};
	if (hint) {
		// Scene overrides and incremental edits run on the render thread.
		// Use the same window settings as the optional preload groups.
		_update_preload_requirements();
		global_pipeline_data = preload_pipeline_data;
	} else {
		global_pipeline_data.key = global_pipeline_data_published.get();
	}
	PipelineBatch pipeline_pairs;
	RendererRD::MaterialStorage::ShaderDataUsers shader_users; // Keeps the shaders through the wait at the end.
	for (uint32_t i = first_surface; i < surface_end; i++) {
		RID material;
		if (p_override_shader.is_null()) {
			material = incremental ? mesh_storage->mesh_surface_get_material(p_mesh, i) : materials[i];
		}
		if (p_override_shader.is_null() && material.is_null()) {
			continue;
		}

		void *mesh_surface = mesh_storage->mesh_get_surface(p_mesh, i);
		void *mesh_surface_shadow = mesh_surface;
		SceneShaderForwardClustered::ShaderData *shader = static_cast<SceneShaderForwardClustered::ShaderData *>(
				p_override_shader.is_valid() ? shader_users.add_shader(p_override_shader, RendererRD::MaterialStorage::SHADER_TYPE_3D) : shader_users.add(material, RendererRD::MaterialStorage::SHADER_TYPE_3D));
		if (shader == nullptr) {
			continue;
		}

		// The shader keeps its code until the surface's pipelines are submitted, not while they are waited for below: set_code()
		// waits for them itself. The shared shadow material needs no lock, its code is set once, before any mesh.
		RWLockRead code_read_lock(shader->code_lock);
		if (hint ? shader->version.is_null() : !shader->is_valid()) {
			continue;
		}

		SceneShaderForwardClustered::ShaderData *shader_shadow = shader;
		if (shader->uses_shared_shadow_material()) {
			SceneShaderForwardClustered::ShaderData *default_shader = static_cast<SceneShaderForwardClustered::ShaderData *>(shader_users.add(scene_shader.default_material, RendererRD::MaterialStorage::SHADER_TYPE_3D));
			if (default_shader != nullptr) {
				shader_shadow = default_shader;
				if (shadow_mesh.is_valid()) {
					if (hint && i >= uint32_t(mesh_storage->mesh_get_surface_count(shadow_mesh))) {
						continue; // The shared shadow mesh no longer has a matching surface.
					}
					mesh_surface_shadow = mesh_storage->mesh_get_surface(shadow_mesh, i);
				}
			}
		}

		SurfacePipelineData surface;
		surface.surface_format = mesh_storage->mesh_surface_get_format(mesh_surface);
		surface.surface_shadow_format = mesh_storage->mesh_surface_get_format(mesh_surface_shadow);
		surface.primitive = mesh_storage->mesh_surface_get_primitive(mesh_surface);
		surface.primitive_shadow = mesh_storage->mesh_surface_get_primitive(mesh_surface_shadow);
		surface.shader = shader;
		surface.shader_shadow = shader_shadow;
		surface.instanced = mesh_storage->mesh_needs_instance(p_mesh, true);
		// Both incremental edits and overrides are render-thread hints. Avoid
		// revisiting an identical layout on repeated material assignments.
		if (_submit_mesh_surface(surface, global_pipeline_data, hint, p_background_compilation ? nullptr : &pipeline_pairs, true, hint && p_background_compilation, p_override_shader.is_valid()) == PreloadResult::RETRY) {
			if (incremental) {
				mesh_storage->queue_pipeline_surface(p_mesh, i);
			} else {
				pending_scene_surfaces.push_back({ p_mesh, p_override_shader, int(i) });
			}
		}
	}

	// Wait for all the pipelines that were compiled. This will force the loader to wait on all ubershader pipelines to be ready.
	if (!p_background_compilation && !pipeline_pairs.entries.is_empty()) {
		for (const ShaderPipelinePair &pair : pipeline_pairs.entries) {
			pair.first->pipeline_hash_map.wait_for_pipeline(pair.second, pair.second.hash());
		}
	}
}

uint32_t RenderForwardClustered::get_pipeline_compilations(RSE::PipelineSource p_source) {
	return scene_shader.get_pipeline_compilations(p_source);
}

RenderingShaderLibrary::BakeGroups RenderForwardClustered::get_shader_bake_groups(BitField<FeatureBits> p_feature_bits) const {
	BakeGroups groups;
	const bool multiview = p_feature_bits.has_flag(FEATURE_MULTIVIEW_BIT);
	if (multiview) {
		groups.add(scene_shader.shader, SceneShaderForwardClustered::SHADER_GROUP_MULTIVIEW);
	}

	if (p_feature_bits.has_flag(FEATURE_ADVANCED_BIT)) {
		for (const auto &entry : SceneShaderForwardClustered::advanced_shader_groups) {
			groups.add(scene_shader.shader, entry.group);
		}
		groups.add(scene_shader.shader, SceneShaderForwardClustered::SHADER_GROUP_OIT);
		if (multiview || RendererCompositorRD::get_singleton()->is_xr_enabled()) {
			groups.add(scene_shader.shader, SceneShaderForwardClustered::SHADER_GROUP_ADVANCED_MULTIVIEW);
			groups.add(scene_shader.shader, SceneShaderForwardClustered::SHADER_GROUP_OIT_MULTIVIEW);
		}
	}

	if (p_feature_bits.has_flag(FEATURE_VRS_BIT)) {
		groups.add(gi.shader, RendererRD::GI::GROUP_VRS);
	}
	return groups;
}

String RenderForwardClustered::get_name() const {
	return "forward_clustered";
}

void RenderForwardClustered::GeometryInstanceForwardClustered::pair_voxel_gi_instances(const RID *p_voxel_gi_instances, uint32_t p_voxel_gi_instance_count) {
	if (p_voxel_gi_instance_count > 0) {
		voxel_gi_instances[0] = p_voxel_gi_instances[0];
	} else {
		voxel_gi_instances[0] = RID();
	}

	if (p_voxel_gi_instance_count > 1) {
		voxel_gi_instances[1] = p_voxel_gi_instances[1];
	} else {
		voxel_gi_instances[1] = RID();
	}
}

void RenderForwardClustered::GeometryInstanceForwardClustered::set_softshadow_projector_pairing(bool p_softshadow, bool p_projector) {
	using_projectors = p_projector;
	using_softshadows = p_softshadow;
	_mark_dirty();
}

void RenderForwardClustered::_update_shader_quality_settings() {
	SceneShaderForwardClustered::ShaderSpecialization specialization = {};
	specialization.decal_use_mipmaps = decals_get_filter() == RSE::DECAL_FILTER_NEAREST_MIPMAPS ||
			decals_get_filter() == RSE::DECAL_FILTER_LINEAR_MIPMAPS ||
			decals_get_filter() == RSE::DECAL_FILTER_NEAREST_MIPMAPS_ANISOTROPIC ||
			decals_get_filter() == RSE::DECAL_FILTER_LINEAR_MIPMAPS_ANISOTROPIC;
	;
	specialization.projector_use_mipmaps = light_projectors_get_filter() == RSE::LIGHT_PROJECTOR_FILTER_NEAREST_MIPMAPS ||
			light_projectors_get_filter() == RSE::LIGHT_PROJECTOR_FILTER_LINEAR_MIPMAPS ||
			light_projectors_get_filter() == RSE::LIGHT_PROJECTOR_FILTER_NEAREST_MIPMAPS_ANISOTROPIC ||
			light_projectors_get_filter() == RSE::LIGHT_PROJECTOR_FILTER_LINEAR_MIPMAPS_ANISOTROPIC;

	specialization.soft_shadow_samples = soft_shadow_samples_get();
	specialization.penumbra_shadow_samples = penumbra_shadow_samples_get();
	specialization.directional_soft_shadow_samples = directional_soft_shadow_samples_get();
	specialization.directional_penumbra_shadow_samples = directional_penumbra_shadow_samples_get();
	specialization.use_lightmap_bicubic_filter = lightmap_filter_bicubic_get();
	specialization.fog_use_legacy_blending = fog_use_legacy_blending_get();
	specialization.volumetric_fog_sampling = volumetric_fog_sampling_get();
	scene_shader.set_default_specialization(specialization);
	pipeline_preload_generation.increment(); // set_default_specialization() cleared every shader's pipelines.

	base_uniforms_changed(); //also need this
}

RenderForwardClustered::RenderForwardClustered() {
	singleton = this;
	preserve_front_facing_when_mirrored = GLOBAL_GET("rendering/shading/overrides/preserve_front_facing_when_mirrored");

	// Large render lists are recorded on several threads; a thread count of 0 or 1 records them serially.
	{
		const String threads_env = OS::get_singleton()->get_environment("GODOT_PARALLEL_DRAW_LISTS");
		render_list_max_splits = threads_env.is_empty() ? 6 : uint32_t(CLAMP(threads_env.to_int(), 0, 16));
		const String min_env = OS::get_singleton()->get_environment("GODOT_PARALLEL_DRAW_LISTS_MIN");
		render_list_split_min_elements = min_env.is_empty() ? 128 : uint32_t(MAX(min_env.to_int(), 1));
		render_list_split_stats.enabled = OS::get_singleton()->get_environment("GODOT_PARALLEL_DRAW_LISTS_STATS") == "1";
		list_stability.enabled = OS::get_singleton()->get_environment("GODOT_LIST_STABILITY_STATS") == "1";
		sort_ties_by_surface = OS::get_singleton()->get_environment("GODOT_STABLE_SORT") != "0";
#ifdef DEBUG_ENABLED
		instance_slots.check = OS::get_singleton()->get_environment("GODOT_INSTANCE_SLOTS_CHECK") == "1";
		sort_reuse.check = OS::get_singleton()->get_environment("GODOT_SORT_REUSE_CHECK") == "1";
#endif
		instance_slot_buffer.slot_size = sizeof(InstanceSlotData);
		surface_slot_buffer.slot_size = sizeof(SurfaceSlotData);

		// Filling the render lists is memory bound, so it uses fewer threads than recording them. A chunk size of 0
		// fills them serially.
		const String list_build_env = OS::get_singleton()->get_environment("GODOT_PARALLEL_LIST_BUILD");
		list_build_min_instances = list_build_env.is_empty() ? 256 : uint32_t(MAX(list_build_env.to_int(), 0));
		const String list_build_threads_env = OS::get_singleton()->get_environment("GODOT_PARALLEL_LIST_BUILD_THREADS");
		list_build_max_threads = MIN(render_list_max_splits, list_build_threads_env.is_empty() ? 3u : uint32_t(CLAMP(list_build_threads_env.to_int(), 0, 16)));

		// How long helper threads keep looking for the next parallel run; 0 makes every run wake its own.
		const String linger_env = OS::get_singleton()->get_environment("GODOT_PARALLEL_LINGER_US");
		parallel_linger_usec = linger_env.is_empty() ? 1000 : uint64_t(MAX(linger_env.to_int(), 0));

		shadow_build_parallel = OS::get_singleton()->get_environment("GODOT_PARALLEL_SHADOW_BUILD") != "0";
		shadow_build_merge = OS::get_singleton()->get_environment("GODOT_PARALLEL_SHADOW_MERGE") != "0";
		list_sort_parallel = OS::get_singleton()->get_environment("GODOT_PARALLEL_SORT") != "0";
		sort_reuse.enabled = OS::get_singleton()->get_environment("GODOT_SORT_REUSE") != "0";
		shadow_passes_parallel = OS::get_singleton()->get_environment("GODOT_PARALLEL_SHADOW_PASSES") != "0";
	}

	/* SCENE SHADER */

	{
		String defines;
		defines += "\n#define MAX_ROUGHNESS_LOD " + itos(get_roughness_layers() - 1) + ".0\n";
		if (is_using_radiance_octmap_array()) {
			defines += "\n#define USE_RADIANCE_OCTMAP_ARRAY \n";
		}
		defines += "\n#define SDFGI_OCT_SIZE " + itos(gi.sdfgi_get_lightprobe_octahedron_size()) + "\n";
		sdfgi_forward_reflections = GLOBAL_GET("rendering/global_illumination/sdfgi/transparent_surface_reflections");
		if (sdfgi_forward_reflections) {
			defines += "\n#define SDFGI_FORWARD_REFLECTIONS\n";
		}
		// The ray traced shadows of rasterized views (Viewport.ray_traced_shadows), switched per view at run time: the scene
		// shaders read their mask behind a per-frame flag (SCREEN_SPACE_EFFECTS_FLAGS_USE_RT_SHADOW_MASK) wherever the
		// device can trace them. The rays go through the path tracer's acceleration structures (RenderRaytracing): a device
		// that can path trace. GODOT_RT_RASTER_SHADOWS=1 turns them on for every view, 0 leaves them out of the shaders: to
		// compare in a project that must not be written (a bench run of a game).
		const String raster_rt_shadows_override = OS::get_singleton()->get_environment("GODOT_RT_RASTER_SHADOWS");
		raster_rt_shadows_forced = raster_rt_shadows_override == "1";
		raster_rt_shadows_enabled = raster_rt_shadows_override != "0" && RD::get_singleton()->has_feature(RD::SUPPORTS_RAY_QUERY) && RD::get_singleton()->has_feature(RD::SUPPORTS_RAYTRACING_PIPELINE);
		if (raster_rt_shadows_enabled) {
			defines += "\n#define RT_RASTER_SHADOWS\n";
		}
		int dithered_fade = GLOBAL_GET("rendering/visibility_range/dithered_fade");
		// GODOT_VISIBILITY_RANGE_DITHERED_FADE=0|1|2 overrides the setting, to compare its values in a project that
		// must not be written (a bench run of a game).
		const String dithered_fade_override = OS::get_singleton()->get_environment("GODOT_VISIBILITY_RANGE_DITHERED_FADE");
		if (!dithered_fade_override.is_empty()) {
			dithered_fade = dithered_fade_override.to_int();
		}
		visibility_range_dithered_fade = VisibilityRangeDitheredFade(CLAMP(dithered_fade, int(VISIBILITY_RANGE_DITHERED_FADE_DISABLED), int(VISIBILITY_RANGE_DITHERED_FADE_ALWAYS)));
		if (visibility_range_dithered_fade != VISIBILITY_RANGE_DITHERED_FADE_DISABLED) {
			defines += "\n#define VISIBILITY_RANGE_DITHERED_FADE\n";
		}
		int alpha_antialiasing = GLOBAL_GET("rendering/anti_aliasing/quality/material_alpha_antialiasing");
		// GODOT_MATERIAL_ALPHA_ANTIALIASING=0|1|2 overrides the setting, as above.
		const String alpha_antialiasing_override = OS::get_singleton()->get_environment("GODOT_MATERIAL_ALPHA_ANTIALIASING");
		if (!alpha_antialiasing_override.is_empty()) {
			alpha_antialiasing = alpha_antialiasing_override.to_int();
		}
		material_alpha_antialiasing = MaterialAlphaAntialiasing(CLAMP(alpha_antialiasing, int(MATERIAL_ALPHA_ANTIALIASING_ALWAYS), int(MATERIAL_ALPHA_ANTIALIASING_MSAA_ONLY)));
		if (material_alpha_antialiasing != MATERIAL_ALPHA_ANTIALIASING_ALWAYS) {
			defines += "\n#define MATERIAL_ALPHA_ANTIALIASING_PER_VIEW\n";
		}
		defines += "\n#define MAX_DIRECTIONAL_LIGHT_DATA_STRUCTS " + itos(MAX_DIRECTIONAL_LIGHTS) + "\n";

		bool force_vertex_shading = GLOBAL_GET("rendering/shading/overrides/force_vertex_shading");
		if (force_vertex_shading) {
			defines += "\n#define USE_VERTEX_LIGHTING\n";
		}

		bool multi_bounce_occlusion = GLOBAL_GET("rendering/lights_and_shadows/multi_bounce_occlusion/enabled");
		if (multi_bounce_occlusion) {
			defines += "\n#define MULTI_BOUNCE_OCCLUSION_ENABLED\n";
		}

		bool specular_occlusion = GLOBAL_GET("rendering/reflections/specular_occlusion/enabled");
		if (!specular_occlusion) {
			defines += "\n#define SPECULAR_OCCLUSION_DISABLED\n";
		}

#ifdef MODULE_TEXTURE_STREAMING_ENABLED
		bool texture_streaming = GLOBAL_GET("rendering/textures/streaming/enabled");
		if (texture_streaming) {
			defines += "\n#define TEXTURE_STREAMING\n";

			bool prepass_enabled = GLOBAL_GET("rendering/driver/depth_prepass/enable");
			if (prepass_enabled) {
				defines += "\n#define TEXTURE_STREAMING_DEPTH_PREPASS\n";
			}
		}
#endif

		{
			//lightmaps
			scene_state.max_lightmaps = MAX_LIGHTMAPS;
			defines += "\n#define MAX_LIGHTMAP_TEXTURES " + itos(scene_state.max_lightmaps) + "\n";
			defines += "\n#define MAX_LIGHTMAPS " + itos(scene_state.max_lightmaps) + "\n";

			scene_state.lightmap_buffer = RD::get_singleton()->storage_buffer_create(sizeof(LightmapData) * scene_state.max_lightmaps);
		}
		{
			//captures
			scene_state.max_lightmap_captures = 2048;
			scene_state.lightmap_captures = memnew_arr(LightmapCaptureData, scene_state.max_lightmap_captures);
			scene_state.lightmap_capture_buffer = RD::get_singleton()->storage_buffer_create(sizeof(LightmapCaptureData) * scene_state.max_lightmap_captures);
		}
		{
			defines += "\n#define MATERIAL_UNIFORM_SET " + itos(MATERIAL_UNIFORM_SET) + "\n";
		}
#ifdef REAL_T_IS_DOUBLE
		{
			defines += "\n#define USE_DOUBLE_PRECISION \n";
		}
#endif

		scene_shader.init(defines);
	}

#ifndef REAL_T_IS_DOUBLE
	// The face rotation is applied to the single-precision view; double precision splits the view origin apart.
	shadow_cube_one_pass = scene_shader.is_cube_layered_shader_group_enabled();
	if (shadow_cube_one_pass) {
		RendererRD::LightStorage::get_singleton()->shadow_static_cache_setup();
	}
#endif
	cube_shadow_instances.set_page_pool(&cube_shadow_instance_pool);
	if (RendererRD::ShadowWatch::is_enabled()) {
		shadow_watch = memnew(RendererRD::ShadowWatch);
	}

	/* shadow sampler */
	{
		RD::SamplerState sampler;
		sampler.mag_filter = RD::SAMPLER_FILTER_NEAREST;
		sampler.min_filter = RD::SAMPLER_FILTER_NEAREST;
		sampler.enable_compare = true;
		sampler.compare_op = RD::COMPARE_OP_GREATER;
		shadow_sampler = RD::get_singleton()->sampler_create(sampler);
	}

	/* OIT resolve */
	{
		Vector<String> modes;
		modes.push_back("\n");
		oit_resolve.shader.initialize(modes);
		oit_resolve.shader_version = oit_resolve.shader.version_create();

		// Composite is a premultiplied blend onto the color buffer.
		RD::PipelineColorBlendState::Attachment ba;
		ba.enable_blend = true;
		ba.color_blend_op = RD::BLEND_OP_ADD;
		ba.alpha_blend_op = RD::BLEND_OP_ADD;
		ba.src_color_blend_factor = RD::BLEND_FACTOR_ONE;
		ba.dst_color_blend_factor = RD::BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
		ba.src_alpha_blend_factor = RD::BLEND_FACTOR_ZERO;
		ba.dst_alpha_blend_factor = RD::BLEND_FACTOR_ONE;
		RD::PipelineColorBlendState blend_state;
		blend_state.attachments.push_back(ba);

		oit_resolve.pipeline.setup(oit_resolve.shader.version_get_shader(oit_resolve.shader_version, 0), RD::RENDER_PRIMITIVE_TRIANGLES, RD::PipelineRasterizationState(), RD::PipelineMultisampleState(), RD::PipelineDepthStencilState(), blend_state, 0);
	}

	{
		Vector<String> modes;
		modes.push_back("\n");
		best_fit_normal.shader.initialize(modes);
		best_fit_normal.shader_version = best_fit_normal.shader.version_create();
		best_fit_normal.pipeline = RD::get_singleton()->compute_pipeline_create(best_fit_normal.shader.version_get_shader(best_fit_normal.shader_version, 0));

		RD::TextureFormat tformat;
		tformat.format = RD::DATA_FORMAT_R8_UNORM;
		tformat.width = 1024;
		tformat.height = 1024;
		tformat.usage_bits = RD::TEXTURE_USAGE_SAMPLING_BIT | RD::TEXTURE_USAGE_STORAGE_BIT;
		tformat.texture_type = RD::TEXTURE_TYPE_2D;
		best_fit_normal.texture = RD::get_singleton()->texture_create(tformat, RD::TextureView());

		RID shader = best_fit_normal.shader.version_get_shader(best_fit_normal.shader_version, 0);
		ERR_FAIL_COND(shader.is_null());

		Vector<RD::Uniform> uniforms;

		{
			RD::Uniform u;
			u.binding = 0;
			u.uniform_type = RD::UNIFORM_TYPE_IMAGE;
			u.append_id(best_fit_normal.texture);
			uniforms.push_back(u);
		}
		RID uniform_set = RD::get_singleton()->uniform_set_create(uniforms, shader, 0);

		RD::ComputeListID compute_list = RD::get_singleton()->compute_list_begin();
		RD::get_singleton()->compute_list_bind_compute_pipeline(compute_list, best_fit_normal.pipeline);
		RD::get_singleton()->compute_list_bind_uniform_set(compute_list, uniform_set, 0);
		RD::get_singleton()->compute_list_dispatch_threads(compute_list, tformat.width, tformat.height, 1);
		RD::get_singleton()->compute_list_end();
	}

	/* DFG LUT */
	{
		Vector<String> modes;
		modes.push_back("\n");
		dfg_lut.shader.initialize(modes);
		dfg_lut.shader_version = dfg_lut.shader.version_create();
		dfg_lut.pipeline = RD::get_singleton()->compute_pipeline_create(dfg_lut.shader.version_get_shader(dfg_lut.shader_version, 0));

		RD::TextureFormat tformat;
		tformat.format = RD::DATA_FORMAT_R16G16_SFLOAT;
		tformat.width = 128;
		tformat.height = 128;
		tformat.usage_bits = RD::TEXTURE_USAGE_SAMPLING_BIT | RD::TEXTURE_USAGE_STORAGE_BIT;
		tformat.texture_type = RD::TEXTURE_TYPE_2D;
		dfg_lut.texture = RD::get_singleton()->texture_create(tformat, RD::TextureView());

		RID shader = dfg_lut.shader.version_get_shader(dfg_lut.shader_version, 0);
		ERR_FAIL_COND(shader.is_null());

		Vector<RD::Uniform> uniforms;

		{
			RD::Uniform u;
			u.binding = 0;
			u.uniform_type = RD::UNIFORM_TYPE_IMAGE;
			u.append_id(dfg_lut.texture);
			uniforms.push_back(u);
		}
		RID uniform_set = RD::get_singleton()->uniform_set_create(uniforms, shader, 0);

		RD::ComputeListID compute_list = RD::get_singleton()->compute_list_begin();
		RD::get_singleton()->compute_list_bind_compute_pipeline(compute_list, dfg_lut.pipeline);
		RD::get_singleton()->compute_list_bind_uniform_set(compute_list, uniform_set, 0);
		RD::get_singleton()->compute_list_dispatch_threads(compute_list, tformat.width, tformat.height, 1);
		RD::get_singleton()->compute_list_end();
	}

	_update_shader_quality_settings();
	_update_global_pipeline_data_requirements_from_project();

	taa = memnew(RendererRD::TAA);
	fsr2_effect = memnew(RendererRD::FSR2Effect);
	fsr3_upscaler_effect = memnew(RendererRD::FSR3UpscalerEffect);
	dlss_effect = memnew(RendererRD::DLSSEffect);
	fsr_frame_generation_effect = memnew(RendererRD::FSRFrameGenerationEffect);
	ss_effects = memnew(RendererRD::SSEffects);
	motion_vectors_store = memnew(RendererRD::MotionVectorsStore);
#ifdef METAL_MFXTEMPORAL_ENABLED
	mfx_temporal_effect = memnew(RendererRD::MFXTemporalEffect);
#endif

	// Raytracing will be initialized lazily when rt_set_enabled(true) is called
}

RenderForwardClustered::~RenderForwardClustered() {
	parallel_helpers_stop.set();
	_parallel_release_groups(true);

	if (shadow_watch) {
		memdelete(shadow_watch);
		shadow_watch = nullptr;
	}
	cube_shadow_instances.reset();
	cube_shadow_instance_pool.reset();

	instance_slot_buffer.free();
	surface_slot_buffer.free();
	for (const RetiredSurfaceCache &retired : retired_surface_caches) {
		geometry_instance_surface_alloc.free(retired.surface);
	}
	retired_surface_caches.clear();

	if (ss_effects != nullptr) {
		memdelete(ss_effects);
		ss_effects = nullptr;
	}

	if (taa != nullptr) {
		memdelete(taa);
		taa = nullptr;
	}

	if (fsr2_effect) {
		memdelete(fsr2_effect);
		fsr2_effect = nullptr;
	}

	if (fsr3_upscaler_effect) {
		memdelete(fsr3_upscaler_effect);
		fsr3_upscaler_effect = nullptr;
	}

	if (motion_vectors_store) {
		memdelete(motion_vectors_store);
		motion_vectors_store = nullptr;
	}

#ifdef METAL_MFXTEMPORAL_ENABLED
	if (mfx_temporal_effect) {
		memdelete(mfx_temporal_effect);
		mfx_temporal_effect = nullptr;
	}

#endif

	if (dlss_effect) {
		memdelete(dlss_effect);
		dlss_effect = nullptr;
	}

	if (fsr_frame_generation_effect) {
		memdelete(fsr_frame_generation_effect);
		fsr_frame_generation_effect = nullptr;
	}

	RD::get_singleton()->free_rid(shadow_sampler);
	RSG::light_storage->directional_shadow_atlas_set_size(0);

	RD::get_singleton()->free_rid(best_fit_normal.pipeline);
	RD::get_singleton()->free_rid(best_fit_normal.texture);
	best_fit_normal.shader.version_free(best_fit_normal.shader_version);
	oit_resolve.shader.version_free(oit_resolve.shader_version);

	RD::get_singleton()->free_rid(dfg_lut.pipeline);
	RD::get_singleton()->free_rid(dfg_lut.texture);
	dfg_lut.shader.version_free(dfg_lut.shader_version);

	if (ltc.lut1_texture.is_valid()) {
		RS::get_singleton()->free_rid(ltc.lut1_texture);
	}
	if (ltc.lut2_texture.is_valid()) {
		RS::get_singleton()->free_rid(ltc.lut2_texture);
	}

	{
		for (const RID &rid : scene_state.uniform_buffers) {
			RD::get_singleton()->free_rid(rid);
		}
		for (const RID &rid : scene_state.implementation_uniform_buffers) {
			RD::get_singleton()->free_rid(rid);
		}
		RD::get_singleton()->free_rid(scene_state.lightmap_buffer);
		RD::get_singleton()->free_rid(scene_state.lightmap_capture_buffer);
		for (uint32_t i = 0; i < RENDER_LIST_MAX; i++) {
			scene_state.instance_buffer[i].uninit();
		}
		memdelete_arr(scene_state.lightmap_captures);
	}

	while (sdfgi_framebuffer_size_cache.begin()) {
		RD::get_singleton()->free_rid(sdfgi_framebuffer_size_cache.begin()->value);
		sdfgi_framebuffer_size_cache.remove(sdfgi_framebuffer_size_cache.begin());
	}
}
