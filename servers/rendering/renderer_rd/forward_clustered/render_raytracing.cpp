/**************************************************************************/
/*  render_raytracing.cpp                                                 */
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

#include "core/config/project_settings.h"
#include "core/math/math_funcs.h"
#include "core/object/callable_mp.h"
#include "core/os/os.h"
#include "core/templates/pair.h"
#include "servers/rendering/renderer_rd/effects/camera_reprojection.h"
#include "servers/rendering/renderer_rd/effects/nrd_denoiser.h"
#include "servers/rendering/renderer_rd/environment/fog.h"
#include "servers/rendering/renderer_rd/environment/sky.h"
#include "servers/rendering/renderer_rd/forward_clustered/render_forward_clustered.h"
#include "servers/rendering/renderer_rd/forward_clustered/scene_shader_raytracing.h"
#include "servers/rendering/renderer_rd/pipeline_deferred_rd.h"
#include "servers/rendering/renderer_rd/storage_rd/light_storage.h"
#include "servers/rendering/renderer_rd/storage_rd/material_storage.h"
#include "servers/rendering/renderer_rd/storage_rd/mesh_storage.h"
#include "servers/rendering/renderer_rd/storage_rd/particles_storage.h"
#include "servers/rendering/renderer_rd/storage_rd/texture_storage.h"
#include "servers/rendering/renderer_rd/uniform_set_cache_rd.h"
#include "servers/rendering/renderer_viewport.h"
#include "servers/rendering/rendering_method.h"
#include "servers/rendering/rendering_rt_material_state.h"
#include "servers/rendering/rendering_server.h"
#include "servers/rendering/rendering_server_globals.h"
#include "servers/rendering/storage/environment_storage.h"

#include "modules/modules_enabled.gen.h"

#ifdef MODULE_TEXTURE_STREAMING_ENABLED
#include "modules/texture_streaming/texture_streaming.h"
#endif

using namespace RendererSceneRenderImplementation;

// ---------------------------------------------------------------------------
// Lifecycle
// ---------------------------------------------------------------------------

RenderRaytracing *RenderRaytracing::displace_guard_target = nullptr;

// The viewport option can precede the first RT view. Prepare only the program
// objects here. The renderer, bindless state and per-view resources stay lazy.
struct RenderRaytracing::ComputePreparation {
	struct Job {
		PipelineDeferredRD pipeline;
		RID *destination = nullptr;
	};
	LocalVector<Job *> jobs;

	~ComputePreparation() {
		for (Job *job : jobs) {
			job->pipeline.free();
			memdelete(job);
		}
	}
};

void RenderRaytracing::prepare_compute_pipelines() {
	ERR_FAIL_COND(compute_preparation);
	compute_preparation = memnew(ComputePreparation);
	_create_compute_pipelines();
}

void RenderRaytracing::initialize(RenderForwardClustered *p_owner) {
	owner = p_owner;
	displace_guard_target = this;
	bindless_block = memnew(BindlessBlock);
	bindless_array_block = memnew(BindlessBlock);
	if (!compute_preparation) {
		_create_compute_pipelines();
	} else {
		for (ComputePreparation::Job *job : compute_preparation->jobs) {
			*job->destination = job->pipeline.get_rid();
		}
	}
	lod_view_dummy_buffer = RD::get_singleton()->storage_buffer_create(16);
	displace_dummy_buffer = RD::get_singleton()->storage_buffer_create(16);
}

void RenderRaytracing::_create_compute_pipelines() {
	auto create = [this](RID &r_pipeline, RID p_shader) {
		if (!compute_preparation) {
			r_pipeline = RD::get_singleton()->compute_pipeline_create(p_shader);
			return;
		}
		ComputePreparation::Job *job = memnew(ComputePreparation::Job);
		compute_preparation->jobs.push_back(job);
		job->destination = &r_pipeline;
		job->pipeline.create_compute_pipeline(p_shader);
	};

	// Initialize merged MultiMesh BLAS compute shader.
	Vector<String> merge_modes;
	merge_modes.push_back("\n");
	merge_modes.push_back("\n#define MODE_INDEXED\n");
	mm_merge_shader.shader.initialize(merge_modes);
	mm_merge_shader.version = mm_merge_shader.shader.version_create();
	for (int i = 0; i < MergeShader::MODE_MAX; i++) {
		mm_merge_shader.version_shader[i] = mm_merge_shader.shader.version_get_shader(mm_merge_shader.version, i);
		create(mm_merge_shader.pipeline[i], mm_merge_shader.version_shader[i]);
	}

	Vector<String> compact_modes;
	compact_modes.push_back("\n#define MODE_MARK\n");
	compact_modes.push_back("\n#define MODE_ASSIGN\n");
	compact_modes.push_back("\n#define MODE_REMAP\n");
	lod_compact_shader.shader.initialize(compact_modes);
	lod_compact_shader.version = lod_compact_shader.shader.version_create();
	for (int i = 0; i < LodCompactShader::MODE_MAX; i++) {
		lod_compact_shader.version_shader[i] = lod_compact_shader.shader.version_get_shader(lod_compact_shader.version, i);
		create(lod_compact_shader.pipeline[i], lod_compact_shader.version_shader[i]);
	}
	strip_list_shader.shader.initialize({ "\n" });
	strip_list_shader.version = strip_list_shader.shader.version_create();
	create(strip_list_shader.pipeline, strip_list_shader.shader.version_get_shader(strip_list_shader.version, 0));

	tlas_expand_supported = RD::get_singleton()->tlas_instance_layout_is_standard() && RD::get_singleton()->has_feature(RD::SUPPORTS_BUFFER_DEVICE_ADDRESS);
	if (tlas_expand_supported) {
		Vector<String> expand_modes;
		expand_modes.push_back("\n");
		expand_modes.push_back("\n#define PARTICLES\n"); // rendering/pathtracing/trace_gpu_particles.
		tlas_expand_shader.shader.initialize(expand_modes);
		tlas_expand_shader.version = tlas_expand_shader.shader.version_create();
		tlas_expand_shader.version_shader = tlas_expand_shader.shader.version_get_shader(tlas_expand_shader.version, 0);
		create(tlas_expand_shader.pipeline, tlas_expand_shader.version_shader);
		tlas_expand_shader.particles_version_shader = tlas_expand_shader.shader.version_get_shader(tlas_expand_shader.version, 1);
		create(tlas_expand_shader.particles_pipeline, tlas_expand_shader.particles_version_shader);
	}

	Vector<String> sky_guide_modes;
	sky_guide_modes.push_back("\n"); // MODE_SKY
	sky_guide_modes.push_back("\n#define MODE_FRONT_LAYER\n");
	sky_guide_shader.shader.initialize(sky_guide_modes);
	sky_guide_shader.version = sky_guide_shader.shader.version_create();
	for (int i = 0; i < SkyGuideShader::MODE_MAX; i++) {
		sky_guide_shader.version_shader[i] = sky_guide_shader.shader.version_get_shader(sky_guide_shader.version, i);
		create(sky_guide_shader.pipeline[i], sky_guide_shader.version_shader[i]);
	}

	Vector<String> sky_sampling_modes;
	sky_sampling_modes.push_back("\n"); // MODE_LUMINANCE
	sky_sampling_modes.push_back("\n#define USE_RADIANCE_OCTMAP_ARRAY\n"); // MODE_LUMINANCE_ARRAY
	sky_sampling_modes.push_back("\n#define MODE_CDF\n"); // MODE_CDF
	sky_sampling_shader.shader.initialize(sky_sampling_modes);
	sky_sampling_shader.version = sky_sampling_shader.shader.version_create();
	for (int i = 0; i < SkySamplingShader::MODE_MAX; i++) {
		sky_sampling_shader.version_shader[i] = sky_sampling_shader.shader.version_get_shader(sky_sampling_shader.version, i);
		create(sky_sampling_shader.pipeline[i], sky_sampling_shader.version_shader[i]);
	}

	Vector<String> output_copy_modes;
	output_copy_modes.push_back("\n"); // MODE_COPY
	output_copy_modes.push_back("\n#define MODE_VOLUMETRIC_FOG\n"); // MODE_VOLUMETRIC_FOG
	output_copy_modes.push_back("\n#define MODE_VOLUMETRIC_FOG\n#define MODE_VOLUMETRIC_FOG_DEBUG\n"); // MODE_VOLUMETRIC_FOG_DEBUG
	output_copy_shader.shader.initialize(output_copy_modes);
	output_copy_shader.version = output_copy_shader.shader.version_create();
	for (int i = 0; i < OutputCopyShader::MODE_MAX; i++) {
		output_copy_shader.version_shader[i] = output_copy_shader.shader.version_get_shader(output_copy_shader.version, i);
		create(output_copy_shader.pipeline[i], output_copy_shader.version_shader[i]);
	}

	Vector<String> nrd_composite_modes;
	nrd_composite_modes.push_back("\n");
	nrd_composite_shader.shader.initialize(nrd_composite_modes);
	nrd_composite_shader.version = nrd_composite_shader.shader.version_create();
	nrd_composite_shader.version_shader = nrd_composite_shader.shader.version_get_shader(nrd_composite_shader.version, 0);
	create(nrd_composite_shader.pipeline, nrd_composite_shader.version_shader);
}

RenderRaytracing::~RenderRaytracing() {
	// A guard readback still in flight arrives after this object.
	if (displace_guard_target == this) {
		displace_guard_target = nullptr;
	}
	for (KeyValue<RenderSceneBuffersRD *, RTViewportState *> &kv : viewport_states) {
		_free_viewport_state_internal(kv.value);
	}
	viewport_states.clear();

	if (owner) {
		cleanup_caches();
	}

	if (mat_ubo_pool_buffer.is_valid()) {
		RD::get_singleton()->free_rid(mat_ubo_pool_buffer);
		mat_ubo_pool_buffer = RID();
	}
	for (RID &placeholder : denoiser_placeholders) {
		if (placeholder.is_valid()) {
			RD::get_singleton()->free_rid(placeholder);
			placeholder = RID();
		}
	}

	if (bindless_block) {
		memdelete(bindless_block);
		bindless_block = nullptr;
	}
	if (bindless_array_block) {
		memdelete(bindless_array_block);
		bindless_array_block = nullptr;
	}
	if (shader) {
		memdelete(shader);
		shader = nullptr;
	}

	if (compute_preparation) {
		memdelete(compute_preparation);
	}
	mm_merge_shader.shader.version_free(mm_merge_shader.version);
	lod_compact_shader.shader.version_free(lod_compact_shader.version);
	strip_list_shader.shader.version_free(strip_list_shader.version);
	if (lod_view_dummy_buffer.is_valid()) {
		RD::get_singleton()->free_rid(lod_view_dummy_buffer);
	}
	if (displace_dummy_buffer.is_valid()) {
		RD::get_singleton()->free_rid(displace_dummy_buffer);
	}
	if (mm_displace_job_buffer.is_valid()) {
		RD::get_singleton()->free_rid(mm_displace_job_buffer);
	}
	if (tlas_expand_supported) {
		tlas_expand_shader.shader.version_free(tlas_expand_shader.version);
	}
	for (RID buffer : { tlas_expand_job_buffer, tlas_expand_geometry_template_buffer, tlas_expand_material_template_buffer, tlas_expand_particles_buffer }) {
		if (buffer.is_valid()) {
			RD::get_singleton()->free_rid(buffer);
		}
	}
	sky_guide_shader.shader.version_free(sky_guide_shader.version);
	sky_sampling_shader.shader.version_free(sky_sampling_shader.version);
	output_copy_shader.shader.version_free(output_copy_shader.version);
	nrd_composite_shader.shader.version_free(nrd_composite_shader.version);
}

// ---------------------------------------------------------------------------
// Per-viewport state lifecycle
// ---------------------------------------------------------------------------

RTViewportState *RenderRaytracing::_get_or_create_viewport_state(const RenderDataRD *p_render_data) {
	if (!p_render_data || p_render_data->render_buffers.is_null()) {
		return nullptr;
	}
	RenderSceneBuffersRD *key = p_render_data->render_buffers.ptr();
	HashMap<RenderSceneBuffersRD *, RTViewportState *>::Iterator it = viewport_states.find(key);
	if (it != viewport_states.end()) {
		return it->value;
	}
	RTViewportState *state = memnew(RTViewportState);
	viewport_states.insert(key, state);
	return state;
}

RTViewportState *RenderRaytracing::_get_viewport_state(const RenderDataRD *p_render_data) const {
	if (!p_render_data || p_render_data->render_buffers.is_null()) {
		return nullptr;
	}
	RenderSceneBuffersRD *key = p_render_data->render_buffers.ptr();
	HashMap<RenderSceneBuffersRD *, RTViewportState *>::ConstIterator it = viewport_states.find(key);
	return (it != viewport_states.end()) ? it->value : nullptr;
}

void RenderRaytracing::_free_viewport_state_internal(RTViewportState *p_state) {
	if (!p_state) {
		return;
	}
	if (p_state->tlas.is_valid()) {
		RD::get_singleton()->free_rid(p_state->tlas);
	}
	if (p_state->geometry_buffer.is_valid()) {
		RD::get_singleton()->free_rid(p_state->geometry_buffer);
	}
	if (p_state->material_buffer.is_valid()) {
		RD::get_singleton()->free_rid(p_state->material_buffer);
	}
	if (p_state->motion_index_buffer.is_valid()) {
		RD::get_singleton()->free_rid(p_state->motion_index_buffer);
	}
	if (p_state->motion_transform_buffer.is_valid()) {
		RD::get_singleton()->free_rid(p_state->motion_transform_buffer);
	}
	if (p_state->tlas_instance_buffer.is_valid()) {
		RD::get_singleton()->free_rid(p_state->tlas_instance_buffer);
	}
	if (p_state->light_buffer.is_valid()) {
		RD::get_singleton()->free_rid(p_state->light_buffer);
	}
	if (p_state->light_grid_buffer.is_valid()) {
		RD::get_singleton()->free_rid(p_state->light_grid_buffer);
	}
	if (p_state->sky_sampling_buffer.is_valid()) {
		RD::get_singleton()->free_rid(p_state->sky_sampling_buffer);
	}
	if (p_state->params_buffer.is_valid()) {
		RD::get_singleton()->free_rid(p_state->params_buffer);
	}
	if (p_state->fog_shadows_params_buffer.is_valid()) {
		RD::get_singleton()->free_rid(p_state->fog_shadows_params_buffer);
	}
	if (p_state->raster_shadows_params_buffer.is_valid()) {
		RD::get_singleton()->free_rid(p_state->raster_shadows_params_buffer);
	}
	if (p_state->decal_buffer.is_valid()) {
		RD::get_singleton()->free_rid(p_state->decal_buffer);
	}
	if (p_state->decal_grid_buffer.is_valid()) {
		RD::get_singleton()->free_rid(p_state->decal_grid_buffer);
	}
	if (p_state->scene_uniform_set.is_valid() && RD::get_singleton()->uniform_set_is_valid(p_state->scene_uniform_set)) {
		RD::get_singleton()->free_rid(p_state->scene_uniform_set);
	}
	memdelete(p_state);
}

void RenderRaytracing::free_viewport_state(RenderSceneBuffersRD *p_render_buffers) {
	HashMap<RenderSceneBuffersRD *, RTViewportState *>::Iterator it = viewport_states.find(p_render_buffers);
	if (it == viewport_states.end()) {
		return;
	}
	_free_viewport_state_internal(it->value);
	viewport_states.remove(it);
}

// ---------------------------------------------------------------------------
// Raytracing / DLSS-RR output textures (stored on the render buffers via named
// scopes) and the per-viewport DLSS upscaler context (in RTViewportState).
// ---------------------------------------------------------------------------

void RenderRaytracing::rt_ensure_textures(RenderSceneBuffersRD *p_render_buffers) {
	ERR_FAIL_NULL(p_render_buffers);

	uint32_t usage_bits = RD::TEXTURE_USAGE_STORAGE_BIT |
			RD::TEXTURE_USAGE_SAMPLING_BIT |
			RD::TEXTURE_USAGE_CAN_COPY_FROM_BIT;

	if (!p_render_buffers->has_texture(RB_SCOPE_RAYTRACING, RB_TEX_RAYTRACING)) {
		p_render_buffers->create_texture(RB_SCOPE_RAYTRACING, RB_TEX_RAYTRACING, RD::DATA_FORMAT_R16G16B16A16_SFLOAT, usage_bits, RD::TEXTURE_SAMPLES_1);
	}
	if (!p_render_buffers->has_texture(RB_SCOPE_RAYTRACING, RB_TEX_RT_DEPTH)) {
		p_render_buffers->create_texture(RB_SCOPE_RAYTRACING, RB_TEX_RT_DEPTH, RD::DATA_FORMAT_R32_SFLOAT, usage_bits, RD::TEXTURE_SAMPLES_1);
	}
	if (!p_render_buffers->has_texture(RB_SCOPE_RAYTRACING, RB_TEX_RT_FRONT_LAYER)) {
		p_render_buffers->create_texture(RB_SCOPE_RAYTRACING, RB_TEX_RT_FRONT_LAYER, RD::DATA_FORMAT_R16G16B16A16_SFLOAT, usage_bits, RD::TEXTURE_SAMPLES_1);
	}
	// The camera ray's hit distance, from the camera's dispatch to the front layer pass's (binding 51): 32-bit, the front
	// layer ray's exact extent.
	if (!p_render_buffers->has_texture(RB_SCOPE_RAYTRACING, RB_TEX_RT_FRONT_LAYER_OPAQUE_T)) {
		p_render_buffers->create_texture(RB_SCOPE_RAYTRACING, RB_TEX_RT_FRONT_LAYER_OPAQUE_T, RD::DATA_FORMAT_R32_SFLOAT, RD::TEXTURE_USAGE_STORAGE_BIT, RD::TEXTURE_SAMPLES_1);
	}
}

bool RenderRaytracing::rt_timing_has_texture(RenderSceneBuffersRD *p_render_buffers) const {
	return p_render_buffers && p_render_buffers->has_texture(RB_SCOPE_RT_TIMING, RB_TEX_RT_TIMING);
}

RID RenderRaytracing::rt_timing_get_texture(RenderSceneBuffersRD *p_render_buffers) const {
	ERR_FAIL_NULL_V(p_render_buffers, RID());
	return p_render_buffers->get_texture(RB_SCOPE_RT_TIMING, RB_TEX_RT_TIMING);
}

bool RenderRaytracing::rt_has_texture(RenderSceneBuffersRD *p_render_buffers) const {
	return p_render_buffers && p_render_buffers->has_texture(RB_SCOPE_RAYTRACING, RB_TEX_RAYTRACING);
}

RID RenderRaytracing::rt_get_texture(RenderSceneBuffersRD *p_render_buffers) const {
	ERR_FAIL_NULL_V(p_render_buffers, RID());
	return p_render_buffers->get_texture(RB_SCOPE_RAYTRACING, RB_TEX_RAYTRACING);
}

bool RenderRaytracing::rt_has_depth_texture(RenderSceneBuffersRD *p_render_buffers) const {
	return p_render_buffers && p_render_buffers->has_texture(RB_SCOPE_RAYTRACING, RB_TEX_RT_DEPTH);
}

RID RenderRaytracing::rt_get_depth_texture(RenderSceneBuffersRD *p_render_buffers) const {
	ERR_FAIL_NULL_V(p_render_buffers, RID());
	return p_render_buffers->get_texture(RB_SCOPE_RAYTRACING, RB_TEX_RT_DEPTH);
}

RID RenderRaytracing::rt_get_front_layer_texture(RenderSceneBuffersRD *p_render_buffers) const {
	ERR_FAIL_NULL_V(p_render_buffers, RID());
	if (!p_render_buffers->has_texture(RB_SCOPE_RAYTRACING, RB_TEX_RT_FRONT_LAYER)) {
		return RID();
	}
	return p_render_buffers->get_texture(RB_SCOPE_RAYTRACING, RB_TEX_RT_FRONT_LAYER);
}

void RenderRaytracing::dlss_rr_ensure_buffers(RenderSceneBuffersRD *p_render_buffers) {
	ERR_FAIL_NULL(p_render_buffers);

	if (p_render_buffers->has_texture(RB_SCOPE_DLSS_RR, RB_TEX_DLSS_RR_DIFFUSE_ALBEDO)) {
		return;
	}

	uint32_t usage_bits = RD::TEXTURE_USAGE_STORAGE_BIT |
			RD::TEXTURE_USAGE_SAMPLING_BIT |
			RD::TEXTURE_USAGE_CAN_COPY_FROM_BIT;

	// Diffuse Albedo: linear RGB surface color for non-metals (RGBA16F; DLSS-RR expects
	// linear albedo, and float precision avoids 8-bit dark-value banding without gamma packing).
	p_render_buffers->create_texture(RB_SCOPE_DLSS_RR, RB_TEX_DLSS_RR_DIFFUSE_ALBEDO, RD::DATA_FORMAT_R16G16B16A16_SFLOAT, usage_bits, RD::TEXTURE_SAMPLES_1);
	// Specular Albedo: RGB specular reflection color (RGBA16F; needs the accuracy, fixes banding artifacts).
	p_render_buffers->create_texture(RB_SCOPE_DLSS_RR, RB_TEX_DLSS_RR_SPECULAR_ALBEDO, RD::DATA_FORMAT_R16G16B16A16_SFLOAT, usage_bits, RD::TEXTURE_SAMPLES_1);
	// Normal + Roughness: World space normals (RGB) + roughness (A). RGBA16F: the DLSS-RR programming guide asks for
	// RGB_F16 or RGB_F32 normals (4.1.3), and the shaders declare the image rgba16f, a format the view must match.
	p_render_buffers->create_texture(RB_SCOPE_DLSS_RR, RB_TEX_DLSS_RR_NORMAL_ROUGHNESS, RD::DATA_FORMAT_R16G16B16A16_SFLOAT, usage_bits, RD::TEXTURE_SAMPLES_1);
	// Specular Hit Distance: Single channel distance (R16F is sufficient).
	p_render_buffers->create_texture(RB_SCOPE_DLSS_RR, RB_TEX_DLSS_RR_SPECULAR_HIT_DIST, RD::DATA_FORMAT_R16_SFLOAT, usage_bits, RD::TEXTURE_SAMPLES_1);
	// The noisy color before the transparent pass draws on it: RR tells the transparents apart and keeps them
	// sharp. The guide says to use the noisy color's format, or precision differences read as transparency.
	p_render_buffers->create_texture(RB_SCOPE_DLSS_RR, RB_TEX_DLSS_RR_COLOR_BEFORE_TRANSPARENCY, p_render_buffers->get_base_data_format(), usage_bits, RD::TEXTURE_SAMPLES_1);
	// Depth, NDC as rt_depth: where a transparent surface's reflection dominates, that surface's (DLSS-RR Integration
	// Guide, 3.4.1: depth, normal and specular hit distance set consistently on the transparent surface).
	p_render_buffers->create_texture(RB_SCOPE_DLSS_RR, RB_TEX_DLSS_RR_DEPTH, RD::DATA_FORMAT_R32_SFLOAT, usage_bits, RD::TEXTURE_SAMPLES_1);
}

void RenderRaytracing::dlss_rr_free_buffers(RenderSceneBuffersRD *p_render_buffers) {
	ERR_FAIL_NULL(p_render_buffers);
	p_render_buffers->clear_context(RB_SCOPE_DLSS_RR);
	p_render_buffers->clear_context(RB_SCOPE_RT_EMISSION_HISTORY);
}

bool RenderRaytracing::dlss_rr_has_buffers(RenderSceneBuffersRD *p_render_buffers) const {
	return p_render_buffers && p_render_buffers->has_texture(RB_SCOPE_DLSS_RR, RB_TEX_DLSS_RR_DIFFUSE_ALBEDO);
}

RID RenderRaytracing::dlss_rr_get_diffuse_albedo(RenderSceneBuffersRD *p_render_buffers) const {
	ERR_FAIL_NULL_V(p_render_buffers, RID());
	return p_render_buffers->get_texture(RB_SCOPE_DLSS_RR, RB_TEX_DLSS_RR_DIFFUSE_ALBEDO);
}

RID RenderRaytracing::dlss_rr_get_specular_albedo(RenderSceneBuffersRD *p_render_buffers) const {
	ERR_FAIL_NULL_V(p_render_buffers, RID());
	return p_render_buffers->get_texture(RB_SCOPE_DLSS_RR, RB_TEX_DLSS_RR_SPECULAR_ALBEDO);
}

RID RenderRaytracing::dlss_rr_get_normal_roughness(RenderSceneBuffersRD *p_render_buffers) const {
	ERR_FAIL_NULL_V(p_render_buffers, RID());
	return p_render_buffers->get_texture(RB_SCOPE_DLSS_RR, RB_TEX_DLSS_RR_NORMAL_ROUGHNESS);
}

RID RenderRaytracing::dlss_rr_get_color_before_transparency(RenderSceneBuffersRD *p_render_buffers) const {
	ERR_FAIL_NULL_V(p_render_buffers, RID());
	return p_render_buffers->get_texture(RB_SCOPE_DLSS_RR, RB_TEX_DLSS_RR_COLOR_BEFORE_TRANSPARENCY);
}

RID RenderRaytracing::dlss_rr_get_specular_hit_dist(RenderSceneBuffersRD *p_render_buffers) const {
	ERR_FAIL_NULL_V(p_render_buffers, RID());
	return p_render_buffers->get_texture(RB_SCOPE_DLSS_RR, RB_TEX_DLSS_RR_SPECULAR_HIT_DIST);
}

RID RenderRaytracing::dlss_rr_get_depth(RenderSceneBuffersRD *p_render_buffers) const {
	ERR_FAIL_NULL_V(p_render_buffers, RID());
	return p_render_buffers->get_texture(RB_SCOPE_DLSS_RR, RB_TEX_DLSS_RR_DEPTH);
}

void RenderRaytracing::dlss_rr_ensure_specular_motion_vectors(RenderSceneBuffersRD *p_render_buffers) {
	ERR_FAIL_NULL(p_render_buffers);
	if (p_render_buffers->has_texture(RB_SCOPE_DLSS_RR, RB_TEX_DLSS_RR_SPECULAR_MOTION_VECTORS)) {
		return;
	}
	// RG16F, the velocity's format: Streamline's ProgrammingGuideDLSS_RR.md, 4.1.8, "RG16_FLOAT or RG32_FLOAT provided at
	// input resolution".
	const uint32_t usage_bits = RD::TEXTURE_USAGE_STORAGE_BIT | RD::TEXTURE_USAGE_SAMPLING_BIT | RD::TEXTURE_USAGE_CAN_COPY_FROM_BIT;
	p_render_buffers->create_texture(RB_SCOPE_DLSS_RR, RB_TEX_DLSS_RR_SPECULAR_MOTION_VECTORS, RD::DATA_FORMAT_R16G16_SFLOAT, usage_bits, RD::TEXTURE_SAMPLES_1);
}

bool RenderRaytracing::dlss_rr_has_specular_motion_vectors(RenderSceneBuffersRD *p_render_buffers) const {
	return p_render_buffers && p_render_buffers->has_texture(RB_SCOPE_DLSS_RR, RB_TEX_DLSS_RR_SPECULAR_MOTION_VECTORS);
}

RID RenderRaytracing::dlss_rr_get_specular_motion_vectors(RenderSceneBuffersRD *p_render_buffers) const {
	ERR_FAIL_NULL_V(p_render_buffers, RID());
	return p_render_buffers->get_texture(RB_SCOPE_DLSS_RR, RB_TEX_DLSS_RR_SPECULAR_MOTION_VECTORS);
}

void RenderRaytracing::nrd_ensure_buffers(RenderSceneBuffersRD *p_render_buffers) {
	ERR_FAIL_NULL(p_render_buffers);

	if (p_render_buffers->has_texture(RB_SCOPE_NRD, RB_TEX_NRD_DIFFUSE)) {
		return;
	}

	const uint32_t usage_bits = RD::TEXTURE_USAGE_STORAGE_BIT | RD::TEXTURE_USAGE_SAMPLING_BIT | RD::TEXTURE_USAGE_CAN_COPY_FROM_BIT;
	// RGBA16F, as NRD's IN_DIFF_RADIANCE_HITDIST / IN_SPEC_RADIANCE_HITDIST ("RGBA16f+"): the lobe's light over its albedo, and
	// the hit distance of the bounce that took it.
	p_render_buffers->create_texture(RB_SCOPE_NRD, RB_TEX_NRD_DIFFUSE, RD::DATA_FORMAT_R16G16B16A16_SFLOAT, usage_bits, RD::TEXTURE_SAMPLES_1);
	p_render_buffers->create_texture(RB_SCOPE_NRD, RB_TEX_NRD_SPECULAR, RD::DATA_FORMAT_R16G16B16A16_SFLOAT, usage_bits, RD::TEXTURE_SAMPLES_1);
	// The guides the raygen writes for Ray Reconstruction (dlss_rr_ensure_buffers()), in the same formats.
	p_render_buffers->create_texture(RB_SCOPE_NRD, RB_TEX_NRD_DIFFUSE_ALBEDO, RD::DATA_FORMAT_R16G16B16A16_SFLOAT, usage_bits, RD::TEXTURE_SAMPLES_1);
	p_render_buffers->create_texture(RB_SCOPE_NRD, RB_TEX_NRD_SPECULAR_ALBEDO, RD::DATA_FORMAT_R16G16B16A16_SFLOAT, usage_bits, RD::TEXTURE_SAMPLES_1);
	p_render_buffers->create_texture(RB_SCOPE_NRD, RB_TEX_NRD_NORMAL_ROUGHNESS, RD::DATA_FORMAT_R16G16B16A16_SFLOAT, usage_bits, RD::TEXTURE_SAMPLES_1);
	// NRD's IN_VIEWZ ("R16f+"): R32F, the view depth of far surfaces needs it.
	p_render_buffers->create_texture(RB_SCOPE_NRD, RB_TEX_NRD_VIEW_Z, RD::DATA_FORMAT_R32_SFLOAT, usage_bits, RD::TEXTURE_SAMPLES_1);
	// SIGMA's sun: its light without its shadow (rgb), the distance to the occluder (a), replaced by the denoised shadow.
	p_render_buffers->create_texture(RB_SCOPE_NRD, RB_TEX_NRD_SUN, RD::DATA_FORMAT_R16G16B16A16_SFLOAT, usage_bits, RD::TEXTURE_SAMPLES_1);
	// The direct light signal (binding 49): light over the diffuse albedo, hit distance; written zero when it is off.
	p_render_buffers->create_texture(RB_SCOPE_NRD, RB_TEX_NRD_DIRECT, RD::DATA_FORMAT_R16G16B16A16_SFLOAT, usage_bits, RD::TEXTURE_SAMPLES_1);
}

bool RenderRaytracing::nrd_get_direct_light(const RenderDataRD *p_render_data) const {
	const RTViewportState *state = _get_viewport_state(p_render_data);
	return state && state->nrd_direct_light;
}

bool RenderRaytracing::nrd_get_sigma_sun(const RenderDataRD *p_render_data, Vector3 &r_direction, float &r_tan_angular_radius) const {
	const RTViewportState *state = _get_viewport_state(p_render_data);
	if (!state || state->nrd_sigma_light < 0) {
		return false;
	}
	r_direction = state->nrd_sigma_light_direction;
	r_tan_angular_radius = state->nrd_sigma_tan_angular_radius;
	return true;
}

void RenderRaytracing::nrd_free_buffers(RenderSceneBuffersRD *p_render_buffers) {
	ERR_FAIL_NULL(p_render_buffers);
	p_render_buffers->clear_context(RB_SCOPE_NRD);
	// The path tracer's pools are separate from SIGMA's raster shadow context.
	if (p_render_buffers->has_custom_data(RB_NRD_CONTEXT)) {
		p_render_buffers->get_custom_data(RB_NRD_CONTEXT)->free_data();
	}
}

bool RenderRaytracing::nrd_has_buffers(RenderSceneBuffersRD *p_render_buffers) const {
	return p_render_buffers && p_render_buffers->has_texture(RB_SCOPE_NRD, RB_TEX_NRD_DIFFUSE);
}

RID RenderRaytracing::nrd_get_texture(RenderSceneBuffersRD *p_render_buffers, const StringName &p_name) const {
	ERR_FAIL_NULL_V(p_render_buffers, RID());
	return p_render_buffers->get_texture(RB_SCOPE_NRD, p_name);
}

void RenderRaytracing::nrd_composite(RenderSceneBuffersRD *p_render_buffers, RID p_diffuse, RID p_specular, bool p_sun, bool p_direct) {
	ERR_FAIL_NULL(p_render_buffers);
	if (!nrd_has_buffers(p_render_buffers) || !rt_has_texture(p_render_buffers) || !rt_has_depth_texture(p_render_buffers)) {
		return;
	}

	NRDCompositeShader::PushConstant push_constant = {};
	const Size2i size = p_render_buffers->get_internal_size();
	push_constant.size[0] = size.width;
	push_constant.size[1] = size.height;
	push_constant.sun = p_sun ? 1 : 0;
	push_constant.direct = p_direct ? 1 : 0;

	RD::Uniform diffuse(RD::UNIFORM_TYPE_TEXTURE, 0, p_diffuse);
	RD::Uniform specular(RD::UNIFORM_TYPE_TEXTURE, 1, p_specular);
	RD::Uniform diffuse_albedo(RD::UNIFORM_TYPE_TEXTURE, 2, nrd_get_texture(p_render_buffers, RB_TEX_NRD_DIFFUSE_ALBEDO));
	RD::Uniform specular_albedo(RD::UNIFORM_TYPE_TEXTURE, 3, nrd_get_texture(p_render_buffers, RB_TEX_NRD_SPECULAR_ALBEDO));
	RD::Uniform depth(RD::UNIFORM_TYPE_IMAGE, 4, rt_get_depth_texture(p_render_buffers));
	RD::Uniform output(RD::UNIFORM_TYPE_IMAGE, 5, rt_get_texture(p_render_buffers));
	RD::Uniform sun(RD::UNIFORM_TYPE_TEXTURE, 6, nrd_get_texture(p_render_buffers, RB_TEX_NRD_SUN));
	RD::Uniform direct(RD::UNIFORM_TYPE_TEXTURE, 7, nrd_get_texture(p_render_buffers, RB_TEX_NRD_DIRECT));

	RD *rd = RD::get_singleton();
	RD::ComputeListID compute_list = rd->compute_list_begin();
	rd->compute_list_bind_compute_pipeline(compute_list, nrd_composite_shader.pipeline);
	rd->compute_list_bind_uniform_set(compute_list, UniformSetCacheRD::get_singleton()->get_cache(nrd_composite_shader.version_shader, 0, diffuse, specular, diffuse_albedo, specular_albedo, depth, output, sun, direct), 0);
	rd->compute_list_set_push_constant(compute_list, &push_constant, sizeof(NRDCompositeShader::PushConstant));
	rd->compute_list_dispatch_threads(compute_list, size.width, size.height, 1);
	rd->compute_list_end();
}

// ---------------------------------------------------------------------------
// Material UBO sub-allocation pool
//
// Single device-address storage buffer of MAT_UBO_POOL_TOTAL_BYTES, divided
// into MAT_UBO_POOL_CAPACITY fixed-size slots. Allocate/release just bump a
// next-slot counter and a free-list. Per-material UBO writes are
// buffer_update at slot offset, no allocation. mat.uniform_address is
// pool_bda + slot * slot_size, so the closest-hit shader's
// CustomMaterialUniforms(addr) cast lands on the correct slot.
// ---------------------------------------------------------------------------

namespace {
constexpr uint32_t MAT_UBO_POOL_SLOT_SIZE = 512;
constexpr uint32_t MAT_UBO_POOL_CAPACITY = 100000;
constexpr uint64_t MAT_UBO_POOL_TOTAL_BYTES = uint64_t(MAT_UBO_POOL_SLOT_SIZE) * MAT_UBO_POOL_CAPACITY;
} // namespace

void RenderRaytracing::mat_ubo_pool_ensure_initialized() {
	if (mat_ubo_pool_buffer.is_valid()) {
		return;
	}
	Vector<uint8_t> init;
	init.resize(MAT_UBO_POOL_TOTAL_BYTES);
	memset(init.ptrw(), 0, MAT_UBO_POOL_TOTAL_BYTES);
	// Freed with the caches when path tracing stops (cleanup_caches()): in the ray tracing memory pool.
	mat_ubo_pool_buffer = RD::get_singleton()->storage_buffer_create(
			MAT_UBO_POOL_TOTAL_BYTES, init, 0,
			RD::BUFFER_CREATION_DEVICE_ADDRESS_BIT | RD::BUFFER_CREATION_RAYTRACING_POOL_BIT);
	if (mat_ubo_pool_buffer.is_valid()) {
		RD::get_singleton()->set_resource_name(mat_ubo_pool_buffer, "RT Material UBO Pool");
		mat_ubo_pool_bda = _buffer_address(mat_ubo_pool_buffer);
	}
}

uint32_t RenderRaytracing::mat_ubo_pool_allocate() {
	mat_ubo_pool_ensure_initialized();
	if (!mat_ubo_pool_buffer.is_valid()) {
		return UINT32_MAX;
	}
	if (mat_ubo_pool_free_count > 0) {
		--mat_ubo_pool_free_count;
		return mat_ubo_pool_free_slots[mat_ubo_pool_free_count];
	}
	if (mat_ubo_pool_next_slot >= MAT_UBO_POOL_CAPACITY) {
		ERR_PRINT_ONCE("RT Material UBO Pool exhausted; falling back to dedicated buffer.");
		return UINT32_MAX;
	}
	return mat_ubo_pool_next_slot++;
}

void RenderRaytracing::mat_ubo_pool_release(uint32_t p_slot) {
	if (p_slot >= MAT_UBO_POOL_CAPACITY) {
		return;
	}
	if (mat_ubo_pool_free_count < mat_ubo_pool_free_slots.size()) {
		mat_ubo_pool_free_slots[mat_ubo_pool_free_count] = p_slot;
	} else {
		mat_ubo_pool_free_slots.push_back(p_slot);
	}
	++mat_ubo_pool_free_count;
}

Error RenderRaytracing::mat_ubo_pool_update(uint32_t p_slot, const void *p_data, uint32_t p_size) {
	if (!mat_ubo_pool_buffer.is_valid() || p_slot >= MAT_UBO_POOL_CAPACITY) {
		return ERR_INVALID_PARAMETER;
	}
	uint32_t size = MIN(p_size, MAT_UBO_POOL_SLOT_SIZE);
	return RD::get_singleton()->buffer_update(mat_ubo_pool_buffer, uint64_t(p_slot) * MAT_UBO_POOL_SLOT_SIZE, size, p_data);
}

uint64_t RenderRaytracing::mat_ubo_pool_get_address(uint32_t p_slot) const {
	return mat_ubo_pool_bda + uint64_t(p_slot) * MAT_UBO_POOL_SLOT_SIZE;
}

// ---------------------------------------------------------------------------
// Cache management
// ---------------------------------------------------------------------------

void RenderRaytracing::cleanup_caches() {
	for (const BlasFreeLater &later : blas_free_later) {
		if (RD::get_singleton()->acceleration_structure_is_valid(later.blas)) {
			RD::get_singleton()->free_rid(later.blas);
		}
	}
	blas_free_later.clear();
	blas_to_compact.clear();

	// Before the surfaces' BLASes, which free the micromap BLASes built from the same buffers.
	_omm_evict(true);

	for (uint32_t i = 0; i < surface_chunks.size(); i++) {
		if (surface_chunks[i]) {
			for (uint32_t j = 0; j < RT_CACHE_CHUNK_SIZE; j++) {
				RTCacheEntry *entry = &surface_chunks[i][j];
				if (entry->ptr) {
					// Unless the mesh was freed first, which frees the BLAS built from its buffers.
					if (entry->ptr->blas.is_valid() && RD::get_singleton()->acceleration_structure_is_valid(entry->ptr->blas)) {
						RD::get_singleton()->free_rid(entry->ptr->blas);
					}
					memdelete(entry->ptr);
					entry->ptr = nullptr;
				}
			}
			memdelete_arr(surface_chunks[i]);
		}
	}
	surface_chunks.clear();

	RD *rd = RD::get_singleton();

	// Free all cached deformed surface data.
	{
		LocalVector<RID> live = deformed_pool.get_owned_list();
		for (uint32_t i = 0; i < live.size(); i++) {
			_free_deformed_entry(live[i]);
		}
		owner->rt_orphaned_deformed_handles.clear();
	}
	if (displace_job_buffer.is_valid()) {
		rd->free_rid(displace_job_buffer);
		displace_job_buffer = RID();
		displace_job_capacity = 0;
	}
	if (displace_guard_buffer.is_valid()) {
		rd->free_rid(displace_guard_buffer);
		displace_guard_buffer = RID();
		displace_guard_capacity = 0;
	}
	if (vertex_capture_params_buffer.is_valid()) {
		rd->free_rid(vertex_capture_params_buffer);
		vertex_capture_params_buffer = RID();
		vertex_capture_params_capacity = 0;
	}
	if (vertex_capture_guard_buffer.is_valid()) {
		rd->free_rid(vertex_capture_guard_buffer);
		vertex_capture_guard_buffer = RID();
		vertex_capture_guard_capacity = 0;
	}
	displace_guard_pending.clear();

	// Free all merged MultiMesh BLAS data.
	{
		LocalVector<RID> live = merged_mm_pool.get_owned_list();
		for (uint32_t i = 0; i < live.size(); i++) {
			_free_merged_mm_entry(live[i]);
		}
	}
	mm_handles.clear();
	deformed_active_this_frame.clear();
	merged_mm_active_this_frame.clear();
	multimesh_buffers_read_this_frame.clear();
	buffers_read_by_address.clear();
	buffers_read_by_address_build = 0;
	buffer_address_cache.clear();

	for (KeyValue<RTLodViewKey, RTLodView> &kv : lod_views) {
		_free_lod_view(kv.value);
	}
	lod_views.clear();

	// Free all cached material data
	for (uint32_t i = 0; i < material_chunks.size(); i++) {
		if (material_chunks[i]) {
			for (uint32_t j = 0; j < RT_CACHE_CHUNK_SIZE; j++) {
				RTMaterialCacheEntry *entry = &material_chunks[i][j];
				if (entry->ptr) {
					if (entry->ptr->uniform_buffer.is_valid()) {
						mat_ubo_dedicated_buffers.erase(entry->ptr->uniform_buffer);
						RD::get_singleton()->free_rid(entry->ptr->uniform_buffer);
					}
					if (entry->ptr->uniform_pool_slot != UINT32_MAX) {
						mat_ubo_pool_release(entry->ptr->uniform_pool_slot);
					}
					memdelete(entry->ptr);
					entry->ptr = nullptr;
				}
			}
			memdelete_arr(material_chunks[i]);
		}
	}
	material_chunks.clear();

	// Every slot is free again: the pool goes too, mat_ubo_pool_ensure_initialized() makes it again.
	if (mat_ubo_pool_buffer.is_valid()) {
		RD::get_singleton()->free_rid(mat_ubo_pool_buffer);
		mat_ubo_pool_buffer = RID();
	}
	mat_ubo_pool_bda = 0;
	mat_ubo_pool_free_slots.clear();
	mat_ubo_pool_free_count = 0;
	mat_ubo_pool_next_slot = 0;

	// Reset counters
	material_free_slots.clear();
	next_material_slot = 0;
	vram_used = 0;
	last_trace_frame = 0;
	cache_hits = 0;
	cache_misses = 0;
}

void RenderRaytracing::free_pathtracing_textures(RenderSceneBuffersRD *p_render_buffers) {
	if (dlss_rr_has_buffers(p_render_buffers) || p_render_buffers->has_texture(RB_SCOPE_RT_EMISSION_HISTORY, SNAME("emission_a"))) {
		dlss_rr_free_buffers(p_render_buffers);
	}
	if (nrd_has_buffers(p_render_buffers)) {
		nrd_free_buffers(p_render_buffers);
	}
	if (rt_has_texture(p_render_buffers)) {
		p_render_buffers->clear_context(RB_SCOPE_RAYTRACING);
	}
	if (p_render_buffers->has_texture(RB_SCOPE_RT_TIMING, RB_TEX_RT_TIMING)) {
		p_render_buffers->clear_context(RB_SCOPE_RT_TIMING);
	}
}

void RenderRaytracing::free_caches_if_unused() {
	// A few frames of margin: a view can skip frames (an UPDATE_WHEN_VISIBLE SubViewport), and rebuilding the caches
	// is a hitch.
	const uint32_t RT_UNUSED_FRAMES = 10;
	if (last_trace_frame == 0 || RSG::rasterizer->get_frame_number() - MAX(last_trace_frame, last_wait_frame) <= RT_UNUSED_FRAMES) {
		return;
	}
	// A paused view can lose its render buffers on resize or change its environment without
	// drawing again. Check what the cameras need now, independently of their update modes.
	for (const RendererViewport::Viewport *view : RSG::viewport->active_viewports) {
		if (!RSG::scene->is_camera(view->camera)) {
			continue;
		}
		const RID env = RSG::scene->camera_get_effective_environment(view->camera, view->scenario);
		if (owner->_pathtracing_is_wanted(env, view->self) || owner->raster_rt_shadows_is_used(env, view->self, view->render_buffers)) {
			return;
		}
	}
	// Use the live render buffers, not the raw keys of the state map.
	for (const RendererViewport::Viewport *view : RSG::viewport->active_viewports) {
		const Ref<RenderSceneBuffersRD> rb = view->render_buffers;
		if (rb.is_valid()) {
			free_pathtracing_textures(rb.ptr());
		}
	}
	for (KeyValue<RenderSceneBuffersRD *, RTViewportState *> &kv : viewport_states) {
		_free_viewport_state_internal(kv.value);
	}
	viewport_states.clear();
	cleanup_caches();
}

void RenderRaytracing::keep_caches_while_waiting() {
	last_wait_frame = RSG::rasterizer->get_frame_number();
}

bool RenderRaytracing::get_viewport_traced_rt_flags(RenderSceneBuffersRD *p_render_buffers, uint32_t &r_rt_flags) const {
	HashMap<RenderSceneBuffersRD *, RTViewportState *>::ConstIterator it = viewport_states.find(p_render_buffers);
	if (it == viewport_states.end() || !it->value || !it->value->has_traced) {
		return false;
	}
	r_rt_flags = it->value->traced_rt_flags;
	return true;
}

// ---------------------------------------------------------------------------
// RID helpers
// ---------------------------------------------------------------------------

uint32_t RenderRaytracing::get_rid_index(RID p_rid) {
	return static_cast<uint32_t>(p_rid.get_id() & 0xFFFFFFFFULL);
}

uint32_t RenderRaytracing::get_rid_version(RID p_rid) {
	return static_cast<uint32_t>(p_rid.get_id() >> 32);
}

// A buffer's device address does not change while it lives (Vulkan vkGetBufferDeviceAddress, D3D12 the heap index of its
// raw UAV), and a RID is not given to another buffer: it is queried once and kept, as applications keep the addresses
// they query (NVIDIA's vk_raytracing_tutorial). Through RenderingDevice (its owner lookups and transfer check, then the
// driver) the ~5,900 queries a frame of godot3d's Mir cost the render thread about 0.6 ms. The first query still waits
// for the buffer's initial upload (RenderingDevice::buffer_get_device_address()). Emptied every
// BUFFER_ADDRESS_CACHE_FRAMES, so that freed buffers do not pile up (prepare_frame()).
uint64_t RenderRaytracing::_buffer_address(RID p_buffer) {
	const uint64_t *cached = buffer_address_cache.getptr(p_buffer);
	if (cached) {
		return *cached;
	}
	const uint64_t address = RenderingDevice::get_singleton()->buffer_get_device_address(p_buffer);
	if (address != 0) {
		buffer_address_cache.insert(p_buffer, address);
	}
	return address;
}

RTCacheEntry *RenderRaytracing::get_surface_cache_entry(uint32_t p_index) {
	uint32_t chunk_idx = p_index >> RT_CACHE_CHUNK_SHIFT;
	uint32_t entry_idx = p_index & RT_CACHE_CHUNK_MASK;

	// Grow vector if needed, initializing new slots to nullptr
	while (chunk_idx >= surface_chunks.size()) {
		surface_chunks.push_back(nullptr);
	}

	if (!surface_chunks[chunk_idx]) {
		surface_chunks.set(chunk_idx, memnew_arr(RTCacheEntry, RT_CACHE_CHUNK_SIZE));
		for (uint32_t i = 0; i < RT_CACHE_CHUNK_SIZE; i++) {
			surface_chunks[chunk_idx][i] = RTCacheEntry();
		}
	}

	return &surface_chunks[chunk_idx][entry_idx];
}

RTMaterialCacheEntry *RenderRaytracing::get_material_cache_entry(uint32_t p_index) {
	uint32_t chunk_idx = p_index >> RT_CACHE_CHUNK_SHIFT;
	uint32_t entry_idx = p_index & RT_CACHE_CHUNK_MASK;

	// Grow vector if needed, initializing new slots to nullptr
	while (chunk_idx >= material_chunks.size()) {
		material_chunks.push_back(nullptr);
	}

	if (!material_chunks[chunk_idx]) {
		material_chunks.set(chunk_idx, memnew_arr(RTMaterialCacheEntry, RT_CACHE_CHUNK_SIZE));
		for (uint32_t i = 0; i < RT_CACHE_CHUNK_SIZE; i++) {
			material_chunks[chunk_idx][i] = RTMaterialCacheEntry();
		}
	}

	return &material_chunks[chunk_idx][entry_idx];
}

uint32_t RenderRaytracing::allocate_material_slot() {
	if (!material_free_slots.is_empty()) {
		uint32_t slot = material_free_slots[material_free_slots.size() - 1];
		material_free_slots.resize(material_free_slots.size() - 1);
		return slot;
	}
	return next_material_slot++;
}

// ---------------------------------------------------------------------------
// Slot-pool access helpers
// ---------------------------------------------------------------------------

RTDeformedCacheEntry *RenderRaytracing::_access_deformed_slot(RID &r_handle) {
	RTDeformedCacheEntry *entry = deformed_pool.get_or_null(r_handle);
	if (!entry) {
		// Stale or never-allocated handle -> fresh slot. RID_Owner default-
		// constructs the entry, so all members start at their cleared values.
		r_handle = deformed_pool.make_rid();
		entry = deformed_pool.get_or_null(r_handle);
	}
	// A displaced surface is reached twice per build (_displace_surfaces(), then process_deformed_surface()): its buffers
	// are declared once.
	if (entry->active_build != tlas_build_serial) {
		entry->active_build = tlas_build_serial;
		deformed_active_this_frame.push_back(r_handle);
	}
	return entry;
}

void RenderRaytracing::_free_deformed_entry(RID p_handle) {
	RTDeformedCacheEntry *e = deformed_pool.get_or_null(p_handle);
	if (!e) {
		return;
	}
	RD *rd = RD::get_singleton();
	if (e->ptr) {
		// A BLAS goes with the mesh buffers it was built from.
		if (e->ptr->blas.is_valid() && rd->acceleration_structure_is_valid(e->ptr->blas)) {
			rd->free_rid(e->ptr->blas);
		}
		memdelete(e->ptr);
		e->ptr = nullptr;
	}
	if (e->owned_vb_full.is_valid()) {
		rd->free_rid(e->owned_vb_full);
	}
	if (e->prev_pos_vb.is_valid()) {
		rd->free_rid(e->prev_pos_vb);
	}
	if (e->displaced_vb.is_valid()) {
		rd->free_rid(e->displaced_vb);
		displaced_vb_bytes -= e->displaced_vb_capacity;
	}
	deformed_pool.free(p_handle);
}

LocalVector<RID> &RenderRaytracing::_merged_mm_slots(RID p_mm_rid, uint32_t p_surface_index) {
	// Side table -> pool: dense direct index keyed by RID local_index, with a validator stamp to detect RID local-index
	// recycling for a different MM.
	const uint32_t li = p_mm_rid.get_local_index();
	const uint32_t mm_validator = static_cast<uint32_t>(p_mm_rid.get_id() >> 32);
	if (li >= mm_handles.size()) {
		mm_handles.resize(li + 1);
	}
	MMSurfaceHandles &handles = mm_handles[li];
	if (handles.mm_validator != mm_validator) {
		// Local index has been recycled (or first-ever access). Release any slots the previous owner left behind so we
		// don't leak until TTL.
		for (LocalVector<RID> &slots : handles.per_surface) {
			for (const RID &handle : slots) {
				_free_merged_mm_entry(handle);
			}
		}
		handles.per_surface.clear();
		handles.mm_validator = mm_validator;
	}
	return handles.surface_slots(p_surface_index);
}

void RenderRaytracing::_free_merged_mm_entry(RID p_handle) {
	RTMergedMMEntry *e = merged_mm_pool.get_or_null(p_handle);
	if (!e) {
		return;
	}
	RD *rd = RD::get_singleton();
	if (e->blas.is_valid() && rd->acceleration_structure_is_valid(e->blas)) {
		rd->free_rid(e->blas); // Not when freed with its micromap.
	}
	if (e->merge_uniform_set.is_valid() && rd->uniform_set_is_valid(e->merge_uniform_set)) {
		rd->free_rid(e->merge_uniform_set);
	}
	const RID buffers[] = { e->merged_vtx_buffer, e->merged_attr_buffer, e->replicated_idx_buffer, e->merged_prev_buffer, e->omm_index_buffer };
	for (const RID &buffer : buffers) {
		if (buffer.is_valid()) {
			rd->free_rid(buffer);
		}
	}
	merged_mm_pool.free(p_handle);
}

RTMergedMMEntry *RenderRaytracing::_access_merged_mm_slot(RID &r_handle) {
	RTMergedMMEntry *entry = merged_mm_pool.get_or_null(r_handle);
	if (!entry) {
		r_handle = merged_mm_pool.make_rid();
		entry = merged_mm_pool.get_or_null(r_handle);
	}
	if (entry->active_build != tlas_build_serial) {
		entry->active_build = tlas_build_serial;
		merged_mm_active_this_frame.push_back(r_handle);
	}
	return entry;
}

// ---------------------------------------------------------------------------
// Per-frame preparation
// ---------------------------------------------------------------------------

// A cached BLAS is shared by every instance of its surface. When an instance needs it built otherwise (another
// instance of the mesh surface casts transparent shadows: no_duplicate_any_hit), a new one replaces it, while the
// instances walked earlier in the frame already put the old one in the TLAS's list. Freed now, it left them a freed RID
// (tlas_instances_encode(): "Parameter "blas" is null", the TLAS not built, the trace without its uniform set). It is kept
// until its frame is over, as a resource in flight is deleted once nothing uses it any more.
void RenderRaytracing::_free_blas_after_frame(RID p_blas, uint32_t p_last_used_frame) {
	RD *rd = RD::get_singleton();
	if (!p_blas.is_valid() || !rd->acceleration_structure_is_valid(p_blas)) {
		return;
	}
	const uint32_t current_frame = RSG::rasterizer->get_frame_number();
	if (p_last_used_frame != current_frame) {
		rd->free_rid(p_blas);
		return;
	}
	blas_free_later.push_back({ p_blas, current_frame });
}

void RenderRaytracing::prepare_frame() {
	// The BLASes replaced during an earlier frame (_free_blas_after_frame()); not this frame's: another view may still
	// build its TLAS with them.
	{
		RD *rd = RD::get_singleton();
		const uint32_t frame = RSG::rasterizer->get_frame_number();
		for (uint32_t i = 0; i < blas_free_later.size();) {
			if (blas_free_later[i].frame == frame) {
				i++;
				continue;
			}
			if (rd->acceleration_structure_is_valid(blas_free_later[i].blas)) {
				rd->free_rid(blas_free_later[i].blas);
			}
			blas_free_later.remove_at_unordered(i);
		}
	}

	blass.clear();
	blas_transforms.clear();
	instance_flags.clear();
	instance_masks.clear();
	front_layer_instance_count = 0;
	front_layer_rect = Rect2i();
	procedural_instance_masks = 0;
	mm_displace_requests.clear();
	sbt_offsets.clear();
	geometry_data.clear();
	material_data.clear();
	motion_indices.clear();
	motion_transforms.clear();
	tlas_expand_jobs.clear();
	tlas_expand_geometry_templates.clear();
	tlas_expand_material_templates.clear();
	tlas_expand_instance_count = 0;
	tlas_expand_motion_count = 0;
	deformed_active_this_frame.clear();
	merged_mm_active_this_frame.clear();
	multimesh_buffers_read_this_frame.clear();

	const uint32_t current_frame = RSG::rasterizer->get_frame_number();
	RD *rd = RD::get_singleton();

	static constexpr uint32_t BUFFER_ADDRESS_CACHE_FRAMES = 3600;
	if (current_frame - buffer_address_cache_frame >= BUFFER_ADDRESS_CACHE_FRAMES) {
		buffer_address_cache_frame = current_frame;
		buffer_address_cache.clear();
	}

	// The entries of the surfaces freed since (an instance removed, or whose material changed: its surfaces are made again,
	// with new entries). Kept until the TTL, sprites whose material was set every frame filled D3D12's descriptor heap. Not
	// those used in this frame: an earlier view's TLAS may name their BLAS.
	{
		LocalVector<RID> &orphaned = owner->rt_orphaned_deformed_handles;
		for (uint32_t i = 0; i < orphaned.size();) {
			const RTDeformedCacheEntry *e = deformed_pool.get_or_null(orphaned[i]);
			if (e && MAX(e->last_used_frame, e->displaced_frame) == current_frame) {
				i++;
				continue;
			}
			_free_deformed_entry(orphaned[i]);
			orphaned.remove_at_unordered(i);
		}
	}

	// TTL-evict stale deformed-surface entries.
	{
		static const uint32_t DEFORMED_CACHE_TTL = (uint32_t)GLOBAL_GET("rendering/pathtracing/deformed_mesh_cache_ttl_frames");
		LocalVector<RID> live = deformed_pool.get_owned_list();
		for (uint32_t i = 0; i < live.size(); i++) {
			RTDeformedCacheEntry *e = deformed_pool.get_or_null(live[i]);
			if (!e) {
				continue;
			}
			const uint32_t last_used = MAX(e->last_used_frame, e->displaced_frame);
			if (last_used == 0 || current_frame - last_used <= DEFORMED_CACHE_TTL) {
				continue;
			}
			_free_deformed_entry(live[i]);
		}
	}

	// TTL-evict stale merged-MultiMesh entries.
	{
		static const uint32_t MM_BLAS_CACHE_TTL = (uint32_t)GLOBAL_GET("rendering/pathtracing/multimesh_blas_cache_ttl_frames");
		// The entries no view traced for MM_BLAS_CACHE_COLD_FRAMES are kept for when the camera comes back, up to this many
		// bytes of merged buffers: a camera crossing a large map otherwise kept every MultiMesh it saw for the whole TTL
		// (Solfarer: 1.5 GB unused beside 1.5 GB in use). Past it, the least recently used go, down to three quarters of it so
		// that this pass does not run every frame. Not before: a game shows and hides MultiMeshes for a few frames (Solfarer's
		// map chunks: thousands come back 2 to 5 frames later, almost none after 60), and those were made again every time.
		static constexpr uint32_t MM_BLAS_CACHE_COLD_FRAMES = 60;
		static const uint64_t MM_BLAS_CACHE_UNUSED_BYTES = uint64_t(int64_t(GLOBAL_GET("rendering/pathtracing/multimesh_blas_cache_unused_size_mb"))) << 20;
		LocalVector<RID> live = merged_mm_pool.get_owned_list();
		LocalVector<Pair<uint32_t, RID>> unused; // Last used frame, handle.
		uint64_t unused_bytes = 0;
		for (uint32_t i = 0; i < live.size(); i++) {
			RTMergedMMEntry *e = merged_mm_pool.get_or_null(live[i]);
			// Claimed by a view that then did not merge it (build_tlas()): never used, nothing allocated.
			const uint32_t last_used_frame = e ? MAX(e->last_used_frame, e->claimed_frame) : 0;
			if (last_used_frame == 0) {
				continue;
			}
			const uint32_t age = current_frame - last_used_frame;
			if (age > MM_BLAS_CACHE_TTL) {
				_free_merged_mm_entry(live[i]);
			} else if (age > MM_BLAS_CACHE_COLD_FRAMES) {
				unused.push_back({ last_used_frame, live[i] });
				unused_bytes += e->buffer_bytes;
			}
		}
		if (unused_bytes > MM_BLAS_CACHE_UNUSED_BYTES) {
			struct OldestFirst {
				_FORCE_INLINE_ bool operator()(const Pair<uint32_t, RID> &p_a, const Pair<uint32_t, RID> &p_b) const { return p_a.first < p_b.first; }
			};
			unused.sort_custom<OldestFirst>();
			const uint64_t target = MM_BLAS_CACHE_UNUSED_BYTES / 4 * 3;
			for (uint32_t i = 0; i < unused.size() && unused_bytes > target; i++) {
				const RTMergedMMEntry *e = merged_mm_pool.get_or_null(unused[i].second);
				unused_bytes -= e->buffer_bytes;
				_free_merged_mm_entry(unused[i].second);
			}
		}

		// The entries of a MultiMesh freed since go now, not after the TTL: a game that frees and makes MultiMeshes as its
		// units move (Solfarer's map chunks) otherwise kept gigabytes of merged buffers. A few hundred handles per frame.
		const uint32_t MM_HANDLES_SWEPT_PER_FRAME = 512;
		RendererRD::MeshStorage *mesh_storage = RendererRD::MeshStorage::get_singleton();
		const uint32_t sweep_count = MIN(MM_HANDLES_SWEPT_PER_FRAME, mm_handles.size());
		for (uint32_t n = 0; n < sweep_count; n++) {
			if (mm_handles_sweep_cursor >= mm_handles.size()) {
				mm_handles_sweep_cursor = 0;
			}
			const uint32_t li = mm_handles_sweep_cursor++;
			MMSurfaceHandles &handles = mm_handles[li];
			if (handles.per_surface.is_empty() || mesh_storage->owns_multimesh(RID::from_uint64((uint64_t(handles.mm_validator) << 32) | li))) {
				continue;
			}
			for (LocalVector<RID> &slots : handles.per_surface) {
				for (const RID &handle : slots) {
					_free_merged_mm_entry(handle);
				}
			}
			handles.per_surface.clear();
		}

		LocalVector<RTLodViewKey> stale;
		for (KeyValue<RTLodViewKey, RTLodView> &kv : lod_views) {
			if (current_frame - kv.value.last_used_frame > MM_BLAS_CACHE_TTL) {
				_free_lod_view(kv.value);
				stale.push_back(kv.key);
			}
		}
		for (const RTLodViewKey &key : stale) {
			lod_views.erase(key);
		}
	}

	// Surfaces and materials no view traced for a while (a dungeon left, a map whose meshes a game rebuilds): a few chunks
	// of each per frame. Their BLAS and buffers otherwise stayed until no view traced at all, growing with every trip.
	static const uint32_t STATIC_CACHE_TTL = (uint32_t)GLOBAL_GET("rendering/pathtracing/static_cache_ttl_frames");
	const uint32_t SWEEP_CHUNKS_PER_FRAME = 16;
	for (uint32_t sweep = 0; sweep < SWEEP_CHUNKS_PER_FRAME; sweep++) {
		if (!surface_chunks.is_empty()) {
			surface_sweep_chunk = (surface_sweep_chunk + 1) % surface_chunks.size();
			RTCacheEntry *chunk = surface_chunks[surface_sweep_chunk];
			for (uint32_t j = 0; chunk && j < RT_CACHE_CHUNK_SIZE; j++) {
				RTCacheEntry &entry = chunk[j];
				if (!entry.ptr || entry.last_used_frame == 0 || current_frame - entry.last_used_frame <= STATIC_CACHE_TTL) {
					continue;
				}
				// Unless the mesh was freed first, which freed the BLAS built from its buffers.
				if (entry.ptr->blas.is_valid() && rd->acceleration_structure_is_valid(entry.ptr->blas)) {
					rd->free_rid(entry.ptr->blas);
				}
				memdelete(entry.ptr);
				entry = RTCacheEntry();
			}
		}
		if (!material_chunks.is_empty()) {
			material_sweep_chunk = (material_sweep_chunk + 1) % material_chunks.size();
			RTMaterialCacheEntry *chunk = material_chunks[material_sweep_chunk];
			for (uint32_t j = 0; chunk && j < RT_CACHE_CHUNK_SIZE; j++) {
				RTMaterialCacheEntry &entry = chunk[j];
				if (!entry.ptr || entry.last_used_frame == 0 || current_frame - entry.last_used_frame <= STATIC_CACHE_TTL) {
					continue;
				}
				if (entry.ptr->uniform_buffer.is_valid()) {
					mat_ubo_dedicated_buffers.erase(entry.ptr->uniform_buffer);
					rd->free_rid(entry.ptr->uniform_buffer);
				}
				if (entry.ptr->uniform_pool_slot != UINT32_MAX) {
					mat_ubo_pool_release(entry.ptr->uniform_pool_slot);
				}
				memdelete(entry.ptr);
				entry = RTMaterialCacheEntry();
			}
		}
	}

	// Finish async HG compiles so live_ready_mask matches this frame (sync path fills at build_tlas end).
	SceneShaderRaytracing::get_singleton()->drain_completed_compiles();

	// Reset per-frame metrics
	cache_hits = 0;
	cache_misses = 0;

	RendererRD::TextureStorage *texture_storage = RendererRD::TextureStorage::get_singleton();
	if (!bindless_block->is_initialized()) {
		bindless_block->initialize(RD::get_singleton(), texture_storage->texture_rd_get_default(RendererRD::TextureStorage::DEFAULT_RD_TEXTURE_WHITE));
	}
	if (!bindless_array_block->is_initialized()) {
		bindless_array_block->initialize(RD::get_singleton(), texture_storage->texture_rd_get_default(RendererRD::TextureStorage::DEFAULT_RD_TEXTURE_2D_ARRAY_WHITE));
	}
	bindless_block->begin_frame();
	bindless_array_block->begin_frame();
}

// ---------------------------------------------------------------------------
// Surface processing
// ---------------------------------------------------------------------------

// Lines and points have no triangles to trace, and the acceleration structures take no other primitive: read as triangles,
// they would give wrong ones. A strip's come as a list (RendererRD::MeshStorage::mesh_surface_get_index_buffer()).
static _FORCE_INLINE_ bool _rt_has_triangles(RSE::PrimitiveType p_primitive) {
	return p_primitive == RSE::PRIMITIVE_TRIANGLES || p_primitive == RSE::PRIMITIVE_TRIANGLE_STRIP;
}

// The positions or indices of a surface the game may write on the GPU (RendererRD::MeshStorage::RTGpuWritten), which its
// rt_invalidation_counter never sees: anything built from them is built again every frame it is traced.
static bool _rt_gpu_written_geometry(void *p_mesh_surface) {
	return RendererRD::MeshStorage::get_singleton()->mesh_surface_get_rt_gpu_written(p_mesh_surface) &
			(RendererRD::MeshStorage::RT_GPU_WRITTEN_VERTEX | RendererRD::MeshStorage::RT_GPU_WRITTEN_INDEX);
}

RTSurfaceData *RenderRaytracing::process_surface(
		const void *p_surf,
		void *p_mesh_surface,
		uint32_t p_surface_invalidation_counter,
		const Transform3D &p_transform,
		LocalVector<RID> &r_dirty_blas_list,
		bool p_no_duplicate_any_hit) {
	const RenderForwardClustered::GeometryInstanceSurfaceDataCache *surf =
			static_cast<const RenderForwardClustered::GeometryInstanceSurfaceDataCache *>(p_surf);

	// The mesh the surface belongs to, not the instance's base: a particles RID comes from another allocator, so its index
	// is some mesh's too, and a node's draw passes share their surface indices. Keyed by the base, a particles surface and
	// that mesh's took the same entry in turn, every frame; each saw the other's RID version, took the mesh for deleted
	// (below) and built a new BLAS without freeing the old one.
	const RID mesh_rid = surf->mesh;

	uint32_t cache_key = (mesh_rid.get_local_index() << 8) | (surf->surface_index & 0xFF);
	uint32_t mesh_version = get_rid_version(mesh_rid);
	RTCacheEntry *entry = get_surface_cache_entry(cache_key);

	uint32_t current_frame = RSG::rasterizer->get_frame_number();
	bool needs_refresh = !entry->ptr ||
			entry->cached_rid_version != mesh_version ||
			entry->cached_counter != p_surface_invalidation_counter ||
			(p_no_duplicate_any_hit && !entry->ptr->no_duplicate_any_hit);
	// Positions or indices the game may write on the GPU through the RIDs it was handed
	// (RenderingServer.mesh_surface_get_vertex_buffer_rd_rid(), mesh_surface_get_index_buffer_rd_rid()), which no counter
	// sees: the BLAS is built again, in place, once a frame, as engines do for a geometry declared dynamic (Unity's
	// RayTracingMode.DynamicGeometry, Unreal's ERayTracingPrimitiveFlags::Dynamic). A build, not a refit: the game may
	// rewrite the triangles, and NVIDIA's RTX best practices ask for builds after unpredictable deformations (fast build).
	const bool gpu_written = _rt_gpu_written_geometry(p_mesh_surface);
	// Handed out since its BLAS was made as a static one: a compacted BLAS has no room for a build, so it gets another.
	needs_refresh = needs_refresh || (gpu_written && entry->ptr->compactable);

	if (!needs_refresh && entry->ptr->blas.is_valid()) {
		cache_hits++;
		if (gpu_written && entry->last_used_frame != current_frame) {
			r_dirty_blas_list.push_back(entry->ptr->blas);
			render_info_counters.dynamic_updated++;
		}
		entry->last_used_frame = current_frame;
		return entry->ptr;
	}

	cache_misses++;

	// Allocate or reuse entry
	if (!entry->ptr) {
		entry->ptr = memnew(RTSurfaceData);
	} else if (entry->ptr->blas.is_valid()) {
		// Same mesh, surface data changed: the BLAS is still live after a region update, but already freed with the old
		// vertex buffer when the mesh replaced its surfaces (AnimatedSprite3D, Label3D...). A version mismatch means the old
		// mesh was deleted, which freed it too. Instances walked earlier this frame may name it (_free_blas_after_frame()).
		if (entry->cached_rid_version == mesh_version) {
			_free_blas_after_frame(entry->ptr->blas, entry->last_used_frame);
		}
		entry->ptr->blas = RID();
	}

	RTSurfaceData *surf_data = entry->ptr;
	// Kept once set: the BLAS is shared by every instance of the mesh surface, transparent shadow casters or not.
	surf_data->no_duplicate_any_hit = surf_data->no_duplicate_any_hit || p_no_duplicate_any_hit;

	_populate_surface_blas(p_mesh_surface, RID(), false, gpu_written, false, cache_key, surf_data, r_dirty_blas_list);

	surf->cached_final_transform_valid = false;

	if (!surf_data->blas.is_valid()) {
		return surf_data;
	}

	entry->cached_counter = p_surface_invalidation_counter;
	entry->cached_rid_version = mesh_version;
	entry->last_used_frame = current_frame;

	return surf_data;
}

// ---------------------------------------------------------------------------
// Deformed surface processing
// ---------------------------------------------------------------------------

RTSurfaceData *RenderRaytracing::process_deformed_surface(
		const void *p_surf,
		void *p_mesh_surface,
		const RTDeformedGeometrySource &p_source,
		LocalVector<RID> &r_dirty_blas_list,
		LocalVector<RID> &r_dirty_blas_update_list) {
	const RenderForwardClustered::GeometryInstanceSurfaceDataCache *surf =
			static_cast<const RenderForwardClustered::GeometryInstanceSurfaceDataCache *>(p_surf);

	if (!p_source.current_vb.is_valid()) {
		return nullptr;
	}

	RD *rd = RD::get_singleton();
	RendererRD::MeshStorage *mesh_storage = RendererRD::MeshStorage::get_singleton();

	// Compute the deformed VB layout.
	uint64_t fmt = mesh_storage->mesh_surface_get_format(p_mesh_surface);
	uint32_t vertex_count = mesh_storage->mesh_surface_get_vertex_count(p_mesh_surface);
	bool is_2d = fmt & RSE::ARRAY_FLAG_USE_2D_VERTICES;
	bool has_n = fmt & RSE::ARRAY_FORMAT_NORMAL;
	bool has_t = fmt & RSE::ARRAY_FORMAT_TANGENT;
	uint32_t position_stride = is_2d ? (uint32_t)sizeof(float) * 2u : (uint32_t)sizeof(float) * 3u;
	uint32_t tbn_section_per_vertex = has_n ? (has_t ? 8u : 4u) : 0u;
	uint32_t per_vertex_bytes = position_stride + tbn_section_per_vertex;
	uint32_t full_size = per_vertex_bytes * vertex_count;
	uint32_t pos_size = position_stride * vertex_count;

	if (vertex_count == 0 || full_size == 0) {
		return nullptr;
	}

	uint32_t current_frame = RSG::rasterizer->get_frame_number();
	uint64_t buffer_id = p_source.current_vb.get_id();

	RTDeformedCacheEntry *entry_ptr = _access_deformed_slot(surf->rt_deformed_handle);
	ERR_FAIL_NULL_V(entry_ptr, nullptr);
	RTDeformedCacheEntry &entry = *entry_ptr;

	bool layout_changed = entry.cached_vertex_count != vertex_count || entry.cached_full_size != full_size;
	bool data_changed = layout_changed ||
			entry.cached_change_stamp != p_source.change_stamp ||
			entry.cached_buffer_id != buffer_id ||
			(p_source.rebuild_every_frame && entry.updated_frame != current_frame);
	// The BLAS is built over the mesh's own index buffer: RenderingDevice frees it with that buffer (a surface of the mesh
	// replaced, or freed with its mesh). A dead BLAS is neither refit nor traced, nor freed again, but built again.
	if (entry.ptr && entry.ptr->blas.is_valid() && !rd->acceleration_structure_is_valid(entry.ptr->blas)) {
		entry.ptr->blas = RID();
		entry.blas_built_once = false;
	}
	// The micromap of the material it is traced with this frame (none: its any-hit runs), a BLAS built with another one is
	// built again (below). A freed (evicted) one is no longer one to build with.
	entry.omm_micromap = p_source.omm_micromap;
	entry.omm_level = p_source.omm_level;
	if (entry.omm_micromap.is_valid() && !rd->acceleration_structure_is_valid(entry.omm_micromap)) {
		entry.omm_micromap = RID();
	}
	// Out of view and far: the BLAS keeps the positions it has (and the hit shaders the vertices they match) until the
	// surface's turn. Only a refit waits: a new or resized surface is built now.
	const bool defer_update = p_source.defer_update && data_changed && !layout_changed && !p_source.force_rebuild && entry.ptr && entry.blas_built_once && entry.prev_pos_seeded &&
			entry.cached_key_version == p_source.cache_version && entry.cached_surface_counter == p_source.surface_counter && entry.omm_micromap == entry.built_omm_micromap &&
			entry.owned_vb_full_capacity >= full_size;
	if (defer_update) {
		data_changed = false;
	}
	bool needs_full_rebuild = !entry.ptr || !entry.blas_built_once || layout_changed ||
			entry.cached_key_version != p_source.cache_version ||
			entry.cached_surface_counter != p_source.surface_counter ||
			entry.omm_micromap != entry.built_omm_micromap ||
			(p_source.no_duplicate_any_hit && !entry.ptr->no_duplicate_any_hit);

	// Storage: a displaced surface's refit reads the positions its BLAS has (raytracing_displace.glsl's NaN guard).
	// Both freed with the caches when path tracing stops (cleanup_caches()): in the ray tracing memory pool.
	BitField<RD::BufferCreationBits> owned_full_flags = RD::BUFFER_CREATION_DEVICE_ADDRESS_BIT |
			RD::BUFFER_CREATION_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT | RD::BUFFER_CREATION_AS_STORAGE_BIT | RD::BUFFER_CREATION_RAYTRACING_POOL_BIT;
	BitField<RD::BufferCreationBits> prev_flags = RD::BUFFER_CREATION_AS_STORAGE_BIT |
			RD::BUFFER_CREATION_DEVICE_ADDRESS_BIT | RD::BUFFER_CREATION_RAYTRACING_POOL_BIT;

	// Reallocate owned storage if the surface grew.
	if (!entry.owned_vb_full.is_valid() || entry.owned_vb_full_capacity < full_size) {
		if (entry.ptr && entry.ptr->blas.is_valid()) {
			rd->free_rid(entry.ptr->blas);
			entry.ptr->blas = RID();
			entry.blas_built_once = false;
		}
		if (entry.owned_vb_full.is_valid()) {
			rd->free_rid(entry.owned_vb_full);
		}
		entry.owned_vb_full = rd->vertex_buffer_create(full_size, Span<uint8_t>(), owned_full_flags);
		ERR_FAIL_COND_V(!entry.owned_vb_full.is_valid(), nullptr);
		entry.owned_vb_full_capacity = full_size;
		rd->set_resource_name(entry.owned_vb_full, "RT deformed owned VB [" + itos(p_source.cache_key) + "]");
		entry.prev_pos_seeded = false;
		entry.prev_pos_matches_owned = false;
		needs_full_rebuild = true;
	}
	if (!entry.prev_pos_vb.is_valid() || entry.prev_pos_vb_capacity < pos_size) {
		if (entry.prev_pos_vb.is_valid()) {
			rd->free_rid(entry.prev_pos_vb);
		}
		entry.prev_pos_vb = rd->storage_buffer_create(pos_size, Vector<uint8_t>(), 0, prev_flags);
		ERR_FAIL_COND_V(!entry.prev_pos_vb.is_valid(), nullptr);
		entry.prev_pos_vb_capacity = pos_size;
		rd->set_resource_name(entry.prev_pos_vb, "RT deformed prev pos VB [" + itos(p_source.cache_key) + "]");
		entry.prev_pos_seeded = false;
		entry.prev_pos_matches_owned = false;
	}

	// The previous positions are taken once per frame, by the first view that traces the surface. New data is copied by
	// every view that finds it: a later view of the frame brings up to date what an earlier one left as it was (out of
	// that view: out_of_view_update_distance's turns, the dynamic BLAS budgets). Its copy into owned_vb_full is also what
	// orders its refit after the earlier views' traces, which read owned_vb_full (get_buffers_read_by_address()): their
	// TLAS references the BLAS, but the render graph only tracks the TLAS (as NVIDIA's process_deformed_surface()).
	const bool first_touch_this_frame = entry.last_used_frame != current_frame;
	if (first_touch_this_frame) {
		if (p_source.prev_offset != UINT32_MAX && data_changed) {
			rd->buffer_copy(p_source.prev_vb, entry.prev_pos_vb, p_source.prev_offset, 0, pos_size);
			entry.prev_pos_seeded = true;
			entry.prev_pos_matches_owned = false;
		} else if (entry.prev_pos_seeded && !entry.prev_pos_matches_owned) {
			// Not again while nothing changed since (a displaced surface waiting for its turn, a skinned one at rest):
			// prev_pos_vb already holds these positions, its motion stays zero.
			rd->buffer_copy(entry.owned_vb_full, entry.prev_pos_vb, 0, 0, pos_size);
			entry.prev_pos_matches_owned = true;
		}
	}
	if (data_changed || !entry.prev_pos_seeded) {
		rd->buffer_copy(p_source.current_vb, entry.owned_vb_full, 0, 0, full_size);
		entry.prev_pos_matches_owned = false;
	}
	if (!entry.prev_pos_seeded) {
		// Seed prev = current so motion vectors are zero on the first frame.
		rd->buffer_copy(entry.owned_vb_full, entry.prev_pos_vb, 0, 0, pos_size);
		entry.prev_pos_seeded = true;
		entry.prev_pos_matches_owned = true;
	}

	if (needs_full_rebuild) {
		cache_misses++;
		if (!entry.ptr) {
			entry.ptr = memnew(RTSurfaceData);
		}
		if (entry.ptr->blas.is_valid()) {
			// Freed already with the micromap it was built with, when that one was evicted. A next pass draws the same
			// mesh instance surface: an earlier walk of this frame may name it (_free_blas_after_frame()).
			_free_blas_after_frame(entry.ptr->blas, entry.last_used_frame);
			entry.ptr->blas = RID();
		}
		entry.ptr->no_duplicate_any_hit = entry.ptr->no_duplicate_any_hit || p_source.no_duplicate_any_hit;
		_populate_surface_blas(p_mesh_surface, entry.owned_vb_full, true, true, true,
				static_cast<uint32_t>(p_source.cache_key), entry.ptr, r_dirty_blas_list, entry.omm_micromap, entry.omm_level);
		entry.blas_built_once = entry.ptr->blas.is_valid();
		entry.built_omm_micromap = entry.omm_micromap;
		entry.updated_frame = current_frame;
		render_info_counters.dynamic_updated++;
	} else if (data_changed) {
		cache_misses++;
		entry.updated_frame = current_frame;
		render_info_counters.dynamic_updated++;
		if (p_source.force_rebuild || p_source.rebuild_only) {
			r_dirty_blas_list.push_back(entry.ptr->blas);
		} else {
			r_dirty_blas_update_list.push_back(entry.ptr->blas);
		}
	} else {
		cache_hits++;
	}

	if (entry.ptr && entry.ptr->blas.is_valid()) {
		entry.ptr->geometry.flags |= RT_GEOM_FLAG_DEFORMED;
		uint64_t prev_addr = _buffer_address(entry.prev_pos_vb);
		entry.ptr->geometry.prev_vertex_buffer_address_lo = static_cast<uint32_t>(prev_addr & 0xFFFFFFFFULL);
		entry.ptr->geometry.prev_vertex_buffer_address_hi = static_cast<uint32_t>(prev_addr >> 32);
	}

	surf->cached_final_transform_valid = false;

	if (defer_update) {
		// Still a change for the next frame. The motion until the update is reported then: prev_pos_vb takes the positions
		// owned_vb_full keeps, those the BLAS was last updated with.
		if (first_touch_this_frame) {
			out_of_view_deferred++;
			held_max_age = MAX(held_max_age, current_frame - entry.updated_frame);
		}
	} else {
		entry.cached_change_stamp = p_source.change_stamp;
		entry.cached_buffer_id = buffer_id;
	}
	entry.cached_key_version = p_source.cache_version;
	entry.cached_surface_counter = p_source.surface_counter;
	entry.cached_vertex_count = vertex_count;
	entry.cached_full_size = full_size;
	entry.last_used_frame = current_frame;

	return entry.ptr;
}

// ---------------------------------------------------------------------------
// Surface BLAS helper (shared between static and deformed paths)
// ---------------------------------------------------------------------------

// Fills RTSurfaceData geometry metadata from the surface format.
// Returns the RIDs needed for BLAS creation so _populate_surface_blas can use them.
static void _fill_surface_geometry_data(
		void *p_mesh_surface,
		bool p_force_uncompressed,
		RTSurfaceData *r_surf_data,
		RID *r_vertex_buffer = nullptr,
		RID *r_attribute_buffer = nullptr,
		RID *r_index_buffer = nullptr) {
	RendererRD::MeshStorage *mesh_storage = RendererRD::MeshStorage::get_singleton();

	uint64_t surface_format = mesh_storage->mesh_surface_get_format(p_mesh_surface);
	bool attributes_compressed = surface_format & RSE::ARRAY_FLAG_COMPRESS_ATTRIBUTES;
	bool compressed = attributes_compressed && !p_force_uncompressed;
	bool is_2d = surface_format & RSE::ARRAY_FLAG_USE_2D_VERTICES;

	r_surf_data->is_compressed = compressed;

	if (compressed) {
		AABB surface_aabb = mesh_storage->mesh_surface_get_aabb(p_mesh_surface);
		r_surf_data->aabb_transform.basis = Basis::from_scale(surface_aabb.size);
		r_surf_data->aabb_transform.origin = surface_aabb.position;
	} else {
		r_surf_data->aabb_transform = Transform3D();
	}

	RT_GeometryData &geom = r_surf_data->geometry;
	memset(&geom, 0, sizeof(geom));

	RID vertex_buffer = mesh_storage->mesh_surface_get_vertex_buffer(p_mesh_surface);
	RID attribute_buffer = mesh_storage->mesh_surface_get_attribute_buffer(p_mesh_surface);
	RID index_buffer = mesh_storage->mesh_surface_get_index_buffer(p_mesh_surface, 0);

	if (r_vertex_buffer) {
		*r_vertex_buffer = vertex_buffer;
	}
	if (r_attribute_buffer) {
		*r_attribute_buffer = attribute_buffer;
	}
	if (r_index_buffer) {
		*r_index_buffer = index_buffer;
	}

	uint32_t vertex_count = mesh_storage->mesh_surface_get_vertex_count(p_mesh_surface);
	uint32_t index_count = mesh_storage->mesh_surface_get_index_count(p_mesh_surface, 0);

	geom.vertex_count = vertex_count;

	// Position stride
	uint32_t position_stride;
	if (is_2d) {
		position_stride = sizeof(float) * 2;
	} else if (compressed) {
		position_stride = sizeof(uint16_t) * 4;
	} else {
		position_stride = sizeof(float) * 3;
	}
	geom.position_stride = position_stride;

	// Normal/tangent layout
	uint32_t normal_stride;
	geom.normal_byte_offset = RT_OFFSET_NONE;
	uint32_t current_offset = position_stride * vertex_count;

	bool has_normal = surface_format & RSE::ARRAY_FORMAT_NORMAL;
	bool has_tangent = surface_format & RSE::ARRAY_FORMAT_TANGENT;

	if (compressed) {
		normal_stride = sizeof(uint16_t) * 2;
		if (has_normal) {
			geom.normal_byte_offset = current_offset;
			current_offset += normal_stride * vertex_count;
		}
	} else {
		if (has_normal && has_tangent) {
			normal_stride = sizeof(uint16_t) * 4;
			geom.normal_byte_offset = current_offset; // The tangent follows the normal in each stride.
			current_offset += normal_stride * vertex_count;
		} else if (has_normal) {
			normal_stride = sizeof(uint16_t) * 2;
			geom.normal_byte_offset = current_offset;
			current_offset += normal_stride * vertex_count;
		} else {
			normal_stride = 0;
		}
	}
	geom.normal_stride = normal_stride;
	geom.flags = compressed ? RT_GEOM_FLAG_COMPRESSED : (attributes_compressed ? RT_GEOM_FLAG_COMPRESSED_ATTRIBUTES : 0);

	if (compressed) {
		AABB surface_aabb = mesh_storage->mesh_surface_get_aabb(p_mesh_surface);
		geom.aabb_size_x = surface_aabb.size.x;
		geom.aabb_size_y = surface_aabb.size.y;
		geom.aabb_size_z = surface_aabb.size.z;
		geom.aabb_pos_x = surface_aabb.position.x;
		geom.aabb_pos_y = surface_aabb.position.y;
		geom.aabb_pos_z = surface_aabb.position.z;
	} else {
		geom.aabb_size_x = 1.0f;
		geom.aabb_size_y = 1.0f;
		geom.aabb_size_z = 1.0f;
		geom.aabb_pos_x = 0.0f;
		geom.aabb_pos_y = 0.0f;
		geom.aabb_pos_z = 0.0f;
	}

	// Attribute buffer layout
	uint32_t attrib_offset = 0;
	geom.uv_byte_offset = RT_OFFSET_NONE;
	geom.color_byte_offset = RT_OFFSET_NONE;
	geom.uv2_byte_offset = RT_OFFSET_NONE;

	if (surface_format & RSE::ARRAY_FORMAT_COLOR) {
		geom.color_byte_offset = attrib_offset;
		attrib_offset += sizeof(uint32_t);
	}
	if (surface_format & RSE::ARRAY_FORMAT_TEX_UV) {
		geom.uv_byte_offset = attrib_offset;
		attrib_offset += attributes_compressed ? sizeof(uint16_t) * 2 : sizeof(float) * 2;
	}
	if (surface_format & RSE::ARRAY_FORMAT_TEX_UV2) {
		geom.uv2_byte_offset = attrib_offset;
		attrib_offset += attributes_compressed ? sizeof(uint16_t) * 2 : sizeof(float) * 2;
	}
	for (int ci = 0; ci < RSE::ARRAY_CUSTOM_COUNT; ci++) {
		const uint32_t fmt_shift[RSE::ARRAY_CUSTOM_COUNT] = { RSE::ARRAY_FORMAT_CUSTOM0_SHIFT, RSE::ARRAY_FORMAT_CUSTOM1_SHIFT, RSE::ARRAY_FORMAT_CUSTOM2_SHIFT, RSE::ARRAY_FORMAT_CUSTOM3_SHIFT };
		if (surface_format & (1ULL << (RSE::ARRAY_CUSTOM0 + ci))) {
			uint32_t fmt = (surface_format >> fmt_shift[ci]) & RSE::ARRAY_FORMAT_CUSTOM_MASK;
			const uint32_t fmtsize[RSE::ARRAY_CUSTOM_MAX] = { 4, 4, 4, 8, 4, 8, 12, 16 };
			// Read by vertex() as CUSTOM0-3.
			geom.custom_byte_offsets |= attrib_offset << (ci * 8);
			geom.custom_formats |= (RT_CUSTOM_FORMAT_PRESENT | fmt) << (ci * 4);
			attrib_offset += fmtsize[fmt];
		}
	}
	geom.attribute_stride = attrib_offset;

	// UV scale (fp16 packed, matches GLSL unpackHalf2x16)
	Vector4 uv_scale = mesh_storage->mesh_surface_get_uv_scale(p_mesh_surface);
	geom.uv_scale_packed = (uint32_t(Math::make_half_float(uv_scale.y)) << 16) | Math::make_half_float(uv_scale.x);
	geom.uv2_scale_packed = (uint32_t(Math::make_half_float(uv_scale.w)) << 16) | Math::make_half_float(uv_scale.z);

	// Index format (no device address — caller fills those in)
	if (index_buffer.is_valid() && index_count > 0) {
		bool is_16bit = vertex_count <= 65536 && vertex_count > 0;
		geom.index_format = is_16bit ? RT_INDEX_FORMAT_UINT16 : RT_INDEX_FORMAT_UINT32;
		r_surf_data->primitive_count = index_count / 3;
	} else {
		geom.index_format = RT_INDEX_FORMAT_NONE;
		r_surf_data->primitive_count = vertex_count / 3;
	}
}

// A geometry without indices gets its vertex buffer's address as index address, never 0. The shaders do not read it
// (get_triangle_indices_ex() tests RT_INDEX_FORMAT_NONE first), but AMD's Vulkan shader compiler (RX 6600, Adrenalin)
// loads it ahead of that test when the read is invariant in a loop (the decal loop of the hit shaders): from address 0,
// a GPU fault (READ_INVALID at 0) and a lost device. The vertex buffer holds at least 24 bytes per triangle (three
// vertices of 8 bytes or more), more than the 12 bytes per triangle such a load reads.
static _FORCE_INLINE_ void _rt_set_unindexed_index_address(RT_GeometryData &r_geometry) {
	if (r_geometry.index_format == RT_INDEX_FORMAT_NONE) {
		r_geometry.index_buffer_address = r_geometry.vertex_buffer_address;
	}
}

void RenderRaytracing::_populate_surface_blas(
		void *p_mesh_surface,
		RID p_vertex_buffer_override,
		bool p_force_uncompressed,
		bool p_prefer_fast_build,
		bool p_allow_update,
		uint32_t p_cache_key,
		RTSurfaceData *r_surf_data,
		LocalVector<RID> &r_dirty_blas_list,
		RID p_opacity_micromap,
		uint32_t p_opacity_micromap_level) {
	RID vertex_buffer, attribute_buffer, index_buffer;
	_fill_surface_geometry_data(p_mesh_surface, p_force_uncompressed, r_surf_data,
			&vertex_buffer, &attribute_buffer, &index_buffer);

	if (p_vertex_buffer_override.is_valid()) {
		vertex_buffer = p_vertex_buffer_override;
	}

	RD *rd = RD::get_singleton();
	RT_GeometryData &geom = r_surf_data->geometry;

	if (vertex_buffer.is_valid()) {
		geom.vertex_buffer_address = _buffer_address(vertex_buffer);
	}
	if (attribute_buffer.is_valid()) {
		geom.attribute_buffer_address = _buffer_address(attribute_buffer);
	}
	if (index_buffer.is_valid() && geom.index_format != RT_INDEX_FORMAT_NONE) {
		geom.index_buffer_address = _buffer_address(index_buffer);
	}
	_rt_set_unindexed_index_address(geom);

	if (r_surf_data->primitive_count == 0) {
		return;
	}
	uint32_t index_count = (geom.index_format != RT_INDEX_FORMAT_NONE) ? r_surf_data->primitive_count * 3 : 0;
	// The vertices after the last whole triangle belong to none: the geometry leaves them out.
	uint32_t vertex_count = index_count > 0 ? geom.vertex_count : r_surf_data->primitive_count * 3;
	uint32_t position_stride = geom.position_stride;

	bool is_2d = RendererRD::MeshStorage::get_singleton()->mesh_surface_get_format(p_mesh_surface) & RSE::ARRAY_FLAG_USE_2D_VERTICES;
	bool compressed = r_surf_data->is_compressed;

	// Create BLAS using the new geometry-based API.
	{
		RD::DataFormat pos_format;
		if (is_2d) {
			pos_format = RD::DATA_FORMAT_R32G32_SFLOAT;
		} else if (compressed) {
			pos_format = RD::DATA_FORMAT_R16G16B16A16_UNORM;
		} else {
			pos_format = RD::DATA_FORMAT_R32G32B32_SFLOAT;
		}

		RD::AccelerationStructureGeometry as_geom;
		// Type defaults to TYPE_TRIANGLES; set explicitly for clarity.
		as_geom.type = RD::AccelerationStructureGeometry::TYPE_TRIANGLES;
		if (r_surf_data->no_duplicate_any_hit) {
			// The any-hit shader runs once per triangle (Vulkan VK_GEOMETRY_NO_DUPLICATE_ANY_HIT_INVOCATION_BIT_KHR, DXR
			// D3D12_RAYTRACING_GEOMETRY_FLAG_NO_DUPLICATE_ANYHIT_INVOCATION): without it, it may run more than once.
			as_geom.flags.set_flag(RD::ACCELERATION_STRUCTURE_GEOMETRY_NO_DUPLICATE_ANY_HIT_INVOCATION_BIT);
		}
		as_geom.geometry.triangles.vertex_buffer = vertex_buffer;
		as_geom.geometry.triangles.vertex_stride = position_stride;
		as_geom.geometry.triangles.vertex_count = vertex_count;
		as_geom.geometry.triangles.vertex_format = pos_format;

		if (index_buffer.is_valid() && index_count > 0) {
			as_geom.geometry.triangles.index_buffer = index_buffer;
			as_geom.geometry.triangles.index_count = index_count;
		}

		BitField<RD::AccelerationStructureFlagBits> as_flags = p_prefer_fast_build
				? RD::ACCELERATION_STRUCTURE_PREFER_FAST_BUILD_BIT
				: RD::ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT;
		if (p_allow_update) {
			as_flags.set_flag(RD::ACCELERATION_STRUCTURE_ALLOW_UPDATE_BIT);
		}
		// A static surface's, built once: compacted when the GPU has reported its size (_compact_blases()). NVIDIA's advice:
		// compact the static BLASes, and leave the flag out of the others ("Tips: Acceleration Structure Compaction").
		r_surf_data->compactable = !p_prefer_fast_build && !p_allow_update && !p_vertex_buffer_override.is_valid() &&
				GLOBAL_GET_CACHED(bool, "rendering/pathtracing/compact_acceleration_structures");
		if (r_surf_data->compactable) {
			as_flags.set_flag(RD::ACCELERATION_STRUCTURE_ALLOW_COMPACTION_BIT);
		}

		if (p_opacity_micromap.is_valid()) {
			// One entry per triangle, in triangle order (_omm_entry()): no index buffer.
			as_geom.geometry.triangles.opacity_micromap = p_opacity_micromap;
			RD::OpacityMicromapUsage usage;
			usage.count = (index_count > 0 ? index_count : vertex_count) / 3;
			usage.subdivision_level = p_opacity_micromap_level;
			usage.format = RD::OPACITY_MICROMAP_FORMAT_4_STATE;
			as_geom.geometry.triangles.opacity_micromap_usages.push_back(usage);
		}

		r_surf_data->blas = RD::get_singleton()->blas_create({ &as_geom, 1 }, as_flags);
		if (!r_surf_data->blas.is_valid()) {
			return;
		}
		RD::get_singleton()->set_resource_name(r_surf_data->blas,
				String(p_vertex_buffer_override.is_valid() ? "RT BLAS deformed [" : "RT BLAS [") + itos(p_cache_key) + (p_opacity_micromap.is_valid() ? "] OMM" : "]"));
		r_dirty_blas_list.push_back(r_surf_data->blas);
		if (r_surf_data->compactable) {
			blas_to_compact.push_back({ r_surf_data->blas, uint32_t(RSG::rasterizer->get_frame_number()) });
		}
	}
}

// p_threads threads of a shader with local_size_x = 64 and its index at gl_GlobalInvocationID.x +
// gl_GlobalInvocationID.y * gl_NumWorkGroups.x * 64: the groups beyond the device's X limit (65535 on most GPUs, 4M
// threads) go on Y. A MultiMesh's vertices, a surface's micro-triangles or a dense LOD's indices reach that count.
static void _rt_dispatch_linear(RenderingDevice *p_rd, RD::ComputeListID p_compute_list, uint32_t p_threads) {
	if (p_threads == 0) {
		return;
	}
	const uint32_t groups = Math::division_round_up(p_threads, 64u);
	const uint32_t max_x = MAX(uint32_t(p_rd->limit_get(RD::LIMIT_MAX_COMPUTE_WORKGROUP_COUNT_X)), 1u);
	const uint32_t x = MIN(groups, max_x);
	p_rd->compute_list_dispatch(p_compute_list, x, Math::division_round_up(groups, x), 1);
}

// The front layer rays (build_tlas()) leave out an unshaded transparent surface: it has no
// reflection. One drawn without the depth test is not where its triangles are: raster draws it over everything, from its
// fragment code (a decal or a volume projected from the depth buffer, in a box drawn cull_front). Traced, its box hid the
// surfaces behind it, which lost their reflection, and lent its own to the water where its walls cross it (godot3d's
// Rot Blossom: a dark outline on the water). And one whose shader declares render_mode front_layer_reflection_disabled:
// the front layer keeps one surface per pixel, and a thin effect in front of water (godot3d's comet tails) took the water's
// traced reflection from it, which fell back to the brighter radiance one (a white streak).
bool RenderRaytracing::_front_layer_surface(const void *p_surf) {
	// The raster transparent pass draws it, and the TLAS has it for the front layer rays only; a pathtracing_rasterized
	// surface is drawn there too but traced for every other ray as an opaque one (RT_INSTANCE_MASK_SECONDARY).
	const RenderForwardClustered::GeometryInstanceSurfaceDataCache *surf =
			static_cast<const RenderForwardClustered::GeometryInstanceSurfaceDataCache *>(p_surf);
	return (surf->rt_pass_flags & RenderForwardClustered::GeometryInstanceSurfaceDataCache::FLAG_PASS_ALPHA) && !(surf->rt_pass_flags & RenderForwardClustered::GeometryInstanceSurfaceDataCache::FLAG_PT_RASTERIZED);
}

bool RenderRaytracing::_transparent_shadow_blend(const void *p_surf) {
	const SceneShaderForwardClustered::ShaderData *shader = static_cast<const RenderForwardClustered::GeometryInstanceSurfaceDataCache *>(p_surf)->shader;
	if (!shader) {
		return false;
	}
	// Add, subtract and multiply blending add or scale the light behind them rather than cover it: no shadow.
	const int blend_mode = shader->rt ? shader->rt->blend_mode : shader->blend_mode;
	return blend_mode == SceneShaderForwardClustered::ShaderData::BLEND_MODE_MIX || blend_mode == SceneShaderForwardClustered::ShaderData::BLEND_MODE_OIT;
}

bool RenderRaytracing::UpdateTurns::is_reflected_effect(const void *p_surf) const {
	const auto *surf = static_cast<const RenderForwardClustered::GeometryInstanceSurfaceDataCache *>(p_surf);
	if (!reflect_effects || surf->owner->rt_shadows_only || !surf->shader) {
		return false;
	}
	using ShaderData = SceneShaderForwardClustered::ShaderData;
	const ShaderData::RTReflection mode = surf->shader->rt_reflection();
	return mode == ShaderData::RT_REFLECTION_ALWAYS || (mode == ShaderData::RT_REFLECTION_LINKED && linked_sources.has(surf->owner->scene_instance));
}

bool RenderRaytracing::_front_layer_skipped(const void *p_surf) {
	const RenderForwardClustered::GeometryInstanceSurfaceDataCache *surf =
			static_cast<const RenderForwardClustered::GeometryInstanceSurfaceDataCache *>(p_surf);
	return !surf->shader || surf->shader->rt_front_layer_skipped();
}

uint32_t RenderRaytracing::get_transparency_peel_layers() {
	return uint32_t(CLAMP(GLOBAL_GET_CACHED(int, "rendering/pathtracing/max_transparency_layers"), 0, 64));
}

bool RenderRaytracing::is_peel_candidate(const void *p_surf) {
	return _front_layer_surface(p_surf) && !_front_layer_skipped(p_surf);
}

bool RenderRaytracing::peeled_in_last_build(const void *p_surf) const {
	return tlas_build_serial > 0 && static_cast<const RenderForwardClustered::GeometryInstanceSurfaceDataCache *>(p_surf)->rt_peeled_build == tlas_build_serial;
}

// The blend mode a front layer surface is peeled with (RT_GEOM_PEEL_BLEND_*, the raygen's peel_blend()): how raster blends it.
static uint32_t _peel_blend(const SceneShaderForwardClustered::ShaderData *p_shader) {
	switch (p_shader->rt ? p_shader->rt->blend_mode : p_shader->blend_mode) {
		case SceneShaderForwardClustered::ShaderData::BLEND_MODE_ADD:
			return RT_GEOM_PEEL_BLEND_ADD;
		case SceneShaderForwardClustered::ShaderData::BLEND_MODE_SUB:
			return RT_GEOM_PEEL_BLEND_SUB;
		case SceneShaderForwardClustered::ShaderData::BLEND_MODE_MUL:
			return RT_GEOM_PEEL_BLEND_MUL;
		case SceneShaderForwardClustered::ShaderData::BLEND_MODE_PREMULTIPLIED_ALPHA:
			return RT_GEOM_PEEL_BLEND_PREMUL_ALPHA;
		default:
			return 0; // Mix, OIT, alpha to coverage.
	}
}

// GeometryInstance3D.rt_blas_update, else the shader's rt_blas render mode. RT_BLAS_UPDATE_AUTO keeps each kind of deforming
// geometry's own policy: refits for skinned and blend shape meshes and merged MultiMeshes, refits with a build every
// DISPLACED_REBUILD_PERIOD refits for displaced surfaces.
static RSE::RTBlasUpdate _rt_blas_update(const RenderGeometryInstanceBase *p_instance, const SceneShaderForwardClustered::ShaderData *p_shader) {
	return rt_resolve_blas_update(p_instance->rt_blas_update, p_shader ? p_shader->rt_blas_update : RSE::RT_BLAS_UPDATE_AUTO);
}

// ---------------------------------------------------------------------------
// Updates of deforming geometry: turns out of view and budgets
// ---------------------------------------------------------------------------

bool RenderRaytracing::UpdateTurns::in_view(const AABB &p_aabb) const {
	return view_planes.is_empty() || p_aabb.intersects_convex_shape(view_planes.ptr(), view_planes.size(), view_points, 8);
}

bool RenderRaytracing::UpdateTurns::turn(const AABB &p_aabb, uint64_t p_key) const {
	if (update_distance <= 0.0f || in_view(p_aabb)) {
		return true;
	}
	const uint32_t OUT_OF_VIEW_MAX_UPDATE_PERIOD = 8;
	const float distance = Vector3().max(p_aabb.position - camera_origin).max(camera_origin - (p_aabb.position + p_aabb.size)).length();
	const uint32_t period = CLAMP(uint32_t(distance / update_distance), 1u, OUT_OF_VIEW_MAX_UPDATE_PERIOD);
	return (frame + uint32_t(p_key)) % period == 0;
}

float RendererSceneRenderImplementation::rt_dynamic_visibility(const AABB &p_aabb, bool p_in_view, const Vector3 &p_camera_origin, float p_offscreen_weight) {
	const real_t radius = p_aabb.size.length() * 0.5f;
	if (radius <= 0) {
		return 0.0f;
	}
	const real_t ratio = radius / MAX(p_camera_origin.distance_to(p_aabb.get_center()), radius);
	return float(ratio * ratio) * (p_in_view ? 1.0f : p_offscreen_weight);
}

float RendererSceneRenderImplementation::rt_dynamic_score(float p_visibility, uint32_t p_waited, uint32_t p_max_stale_frames) {
	return MAX(p_visibility, 1e-4f) * float(1 + MIN(p_waited, p_max_stale_frames)) + (p_waited >= p_max_stale_frames ? 1e6f : 0.0f);
}

uint32_t RendererSceneRenderImplementation::rt_dynamic_select(LocalVector<RTDynamicCandidate> &r_candidates, const RTDynamicBudgets &p_budgets, RTDynamicBudgetUsage &r_usage) {
	for (RTDynamicCandidate &candidate : r_candidates) {
		candidate.order = uint32_t(candidate.key) - r_usage.cursor;
	}
	struct CandidateSort {
		_FORCE_INLINE_ bool operator()(const RTDynamicCandidate &p_a, const RTDynamicCandidate &p_b) const {
			return p_a.score != p_b.score ? p_a.score > p_b.score : p_a.order < p_b.order;
		}
	};
	r_candidates.sort_custom<CandidateSort>();

	uint32_t selected = 0;
	for (RTDynamicCandidate &candidate : r_candidates) {
		if (p_budgets.max_operations > 0 && r_usage.operations >= uint64_t(p_budgets.max_operations)) {
			break;
		}
		const bool fits_build = p_budgets.build_triangles <= 0 || r_usage.build_triangles == 0 || r_usage.build_triangles + candidate.triangles <= uint64_t(p_budgets.build_triangles);
		const bool fits_update = p_budgets.update_triangles <= 0 || r_usage.update_triangles == 0 || r_usage.update_triangles + candidate.triangles <= uint64_t(p_budgets.update_triangles);
		if (candidate.rebuild && fits_build) {
			r_usage.build_triangles += candidate.triangles;
		} else if ((!candidate.rebuild || !candidate.rebuild_only) && fits_update) {
			candidate.downgraded = candidate.rebuild;
			r_usage.update_triangles += candidate.triangles;
		} else {
			continue;
		}
		candidate.selected = true;
		r_usage.operations++;
		selected++;
	}
	r_usage.cursor += selected;
	return selected;
}

bool RenderRaytracing::_dynamic_budgets_enabled() {
	return GLOBAL_GET_CACHED(int64_t, "rendering/pathtracing/dynamic_blas_max_operations") > 0 ||
			GLOBAL_GET_CACHED(int64_t, "rendering/pathtracing/dynamic_blas_build_triangle_budget") > 0 ||
			GLOBAL_GET_CACHED(int64_t, "rendering/pathtracing/dynamic_blas_update_triangle_budget") > 0;
}

// NVIDIA's RTDynamicScheduler (render_raytracing_scheduler.cpp @49a825dc52) on the updates our rules leave due: what is
// in view every frame, out of view at its turn (out_of_view_update_distance), displaced surfaces at theirs
// (displacement_update_distance). The same priority, (radius / max(distance, radius))^2 weighted by
// dynamic_offscreen_size_weight out of view, times 1 + the frames waited (at most dynamic_max_stale_frames, past which it
// ranks first), and the same budgets of operations and of built and refit triangles, shared by the views of a frame. As
// theirs, a periodic build past the build budget is refit instead, and a held update is traced at the state of its last
// one. Unlike theirs, a new or reshaped BLAS is never held (built at once, not counted), and the first update of each kind
// in a frame passes whatever its size, so that a surface larger than a budget is not starved.
void RenderRaytracing::_schedule_dynamic_updates(const RenderDataRD *p_render_data, const UpdateTurns &p_turns) {
	RendererRD::MeshStorage *mesh_storage = RendererRD::MeshStorage::get_singleton();
	const uint32_t current_frame = p_turns.frame;

	// Skinned and blend shape surfaces whose deformed buffer changed: build_tlas() refits their BLAS (builds it again with
	// RT_BLAS_UPDATE_REBUILD). Those displaced further by vertex() are candidates of _displace_surfaces().
	const PagedArray<RenderGeometryInstance *> &rt_instances = *p_render_data->rt_instances;
	for (uint32_t i = 0; i < (uint32_t)rt_instances.size(); i++) {
		const RenderForwardClustered::GeometryInstanceForwardClustered *inst =
				static_cast<const RenderForwardClustered::GeometryInstanceForwardClustered *>(rt_instances[i]);
		if (!inst || !inst->data || inst->rt_procedural || !inst->mesh_instance.is_valid() || inst->data->base_type == RSE::INSTANCE_MULTIMESH) {
			continue;
		}
		const uint32_t mi_index = uint32_t(inst->mesh_instance.get_id() & 0xFFFFFFFFULL);
		if (!p_turns.turn(inst->transformed_aabb, mi_index)) {
			continue;
		}
		const bool in_view = p_turns.in_view(inst->transformed_aabb);
		for (const RenderForwardClustered::GeometryInstanceSurfaceDataCache *surf = inst->surface_caches; surf; surf = surf->next) {
			if ((_front_layer_surface(surf) && _front_layer_skipped(surf) && !p_turns.is_reflected_effect(surf)) || !_rt_has_triangles(surf->primitive)) {
				continue;
			}
			RTDeformedCacheEntry *entry = deformed_pool.get_or_null(surf->rt_deformed_handle);
			if (!entry || !entry->ptr || !entry->blas_built_once || entry->displaced_frame == current_frame) {
				continue;
			}
			const RID vertex_buffer = mesh_storage->mesh_instance_get_vertex_buffer(inst->mesh_instance, surf->surface_index);
			if (!vertex_buffer.is_valid() || (entry->cached_buffer_id == vertex_buffer.get_id() && entry->cached_change_stamp == mesh_storage->mesh_instance_get_last_change(inst->mesh_instance, surf->surface_index))) {
				continue;
			}
			RTDynamicCandidate candidate;
			candidate.entry = entry;
			candidate.aabb = inst->transformed_aabb;
			candidate.key = (uint64_t(mi_index) << 16) | (surf->surface_index & 0xFFFFu);
			candidate.triangles = mesh_storage->mesh_surface_get_vertices_drawn_count(surf->surface) / 3;
			candidate.in_view = in_view;
			candidate.rebuild = _rt_blas_update(inst, surf->shader) == RSE::RT_BLAS_UPDATE_REBUILD;
			candidate.rebuild_only = candidate.rebuild;
			dynamic_candidates.push_back(candidate);
		}
	}
	if (dynamic_candidates.is_empty()) {
		return;
	}

	RTDynamicBudgets budgets;
	budgets.max_operations = GLOBAL_GET_CACHED(int64_t, "rendering/pathtracing/dynamic_blas_max_operations");
	budgets.build_triangles = GLOBAL_GET_CACHED(int64_t, "rendering/pathtracing/dynamic_blas_build_triangle_budget");
	budgets.update_triangles = GLOBAL_GET_CACHED(int64_t, "rendering/pathtracing/dynamic_blas_update_triangle_budget");
	budgets.max_stale_frames = uint32_t(MAX(GLOBAL_GET_CACHED(int64_t, "rendering/pathtracing/dynamic_max_stale_frames"), int64_t(1)));
	budgets.offscreen_weight = GLOBAL_GET_CACHED(float, "rendering/pathtracing/dynamic_offscreen_size_weight");
	RTDynamicBudgetUsage &usage = dynamic_budget_usage;
	if (usage.frame != current_frame) {
		const uint32_t cursor = usage.cursor;
		usage = RTDynamicBudgetUsage();
		usage.frame = current_frame;
		usage.cursor = cursor;
	}

	for (RTDynamicCandidate &candidate : dynamic_candidates) {
		const float visibility = rt_dynamic_visibility(candidate.aabb, candidate.in_view, p_turns.camera_origin, budgets.offscreen_weight);
		candidate.score = rt_dynamic_score(visibility, current_frame - candidate.entry->updated_frame, budgets.max_stale_frames);
	}
	rt_dynamic_select(dynamic_candidates, budgets, usage);
	for (const RTDynamicCandidate &candidate : dynamic_candidates) {
		// A later view of the frame may select what an earlier one held.
		candidate.entry->budget_held_frame = candidate.selected ? 0 : current_frame;
		render_info_counters.budget_limited += candidate.selected ? 0 : 1;
	}
}

// ---------------------------------------------------------------------------
// Displacement by material vertex() code
// ---------------------------------------------------------------------------

// Hash of what vertex() reads from the global uniform buffer: the instance uniforms at p_instance_uniforms_ofs and the
// global shader parameters p_cse names. The storage's versions tell when it may have changed; otherwise the last hash is
// returned without reading the values.
static uint32_t _rt_vertex_uniforms_hash(RTVertexUniformsHash &r_cache, int32_t p_instance_uniforms_ofs, uint16_t p_material_counter, const SceneShaderRaytracing::CustomShaderEntry *p_cse) {
	const RendererRD::MaterialStorage *material_storage = RendererRD::MaterialStorage::get_singleton();
	const uint64_t buffer_version = material_storage->global_shader_uniforms_get_version();
	const uint64_t instance_version = material_storage->global_shader_parameters_instance_get_version();
	// The material's counter covers its shader, hence which global shader parameters vertex() reads.
	if (r_cache.buffer_version == buffer_version && r_cache.instance_version == instance_version &&
			r_cache.instance_uniforms_ofs == p_instance_uniforms_ofs && r_cache.material_counter == p_material_counter) {
		return r_cache.hash;
	}
	uint32_t hash = material_storage->global_shader_parameters_instance_hash(p_instance_uniforms_ofs);
	if (p_cse) {
		for (const StringName &name : p_cse->vertex_global_uniforms) {
			const Span<const float> values = material_storage->global_shader_uniform_get_values(name);
			hash = hash_murmur3_buffer(values.ptr(), int(values.size() * sizeof(float)), hash);
		}
	}
	r_cache.buffer_version = buffer_version;
	r_cache.instance_version = instance_version;
	r_cache.instance_uniforms_ofs = p_instance_uniforms_ofs;
	r_cache.material_counter = p_material_counter;
	r_cache.hash = hash;
	return hash;
}

// Runs the vertex() of every material that moves VERTEX on its surfaces, so their BLAS holds what raster draws
// (Terrain3D builds its whole relief there). The output goes through the deformed path in build_tlas().
// A displacement job's set 3 (raytracing_displace.glsl): the set its entry kept while the shader and the nine buffers are
// the same (UniformSetCacheRD frees it when one of them is freed), else UniformSetCacheRD's. Hashing nine uniforms in the
// cache for every displaced surface and frame weighed on the render thread (godot3d's village, 2026-12-04 trace).
static RID _displace_job_uniform_set(RID &r_set, RID (&r_key)[10], RID p_shader, const RID (&p_buffers)[9]) {
	bool same = r_set.is_valid() && r_key[0] == p_shader;
	for (uint32_t i = 0; same && i < 9; i++) {
		same = r_key[i + 1] == p_buffers[i];
	}
	if (same && RD::get_singleton()->uniform_set_is_valid(r_set)) {
		return r_set;
	}
	r_set = UniformSetCacheRD::get_singleton()->get_cache(p_shader, 3,
			RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 0, p_buffers[0]),
			RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 1, p_buffers[1]),
			RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 2, p_buffers[2]),
			RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 3, p_buffers[3]),
			RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 4, p_buffers[4]),
			RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 5, p_buffers[5]),
			RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 6, p_buffers[6]),
			RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 7, p_buffers[7]),
			RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 8, p_buffers[8]));
	r_key[0] = p_shader;
	for (uint32_t i = 0; i < 9; i++) {
		r_key[i + 1] = p_buffers[i];
	}
	return r_set;
}

// A failed bind can leave the preceding job's set bound. Check the common set before changing
// pipelines, and only remember a pipeline whose sets were bound successfully.
static bool _rt_bind_job_pipeline(RD::ComputeListID p_list, RID p_pipeline, RID p_shader, const LocalVector<RD::Uniform> &p_uniforms, RID p_textures, RID p_arrays, RID &r_bound_pipeline) {
	if (p_pipeline == r_bound_pipeline) {
		return true;
	}
	const RID frame_set = UniformSetCacheRD::get_singleton()->get_cache_vec(p_shader, 0, p_uniforms);
	ERR_FAIL_COND_V(!frame_set.is_valid(), false);
	RD *rd = RD::get_singleton();
	rd->compute_list_bind_compute_pipeline(p_list, p_pipeline);
	rd->compute_list_bind_uniform_set(p_list, frame_set, 0);
	rd->compute_list_bind_uniform_set(p_list, p_textures, 1);
	rd->compute_list_bind_uniform_set(p_list, p_arrays, 2);
	r_bound_pipeline = p_pipeline;
	return true;
}

// What vertex() reads when it runs again for the previous positions.
void RenderRaytracing::_set_displace_previous_frame(RT_DisplaceJob &r_job, const Transform3D &p_camera, float p_time, float p_prev_time) {
	RendererRD::MaterialStorage::store_transform(p_camera.affine_inverse(), r_job.prev_view_matrix);
	RendererRD::MaterialStorage::store_transform(p_camera, r_job.prev_inv_view_matrix);
	r_job.previous_time = p_time;
	r_job.previous_prev_time = p_prev_time;
}

void RenderRaytracing::_displace_surfaces(const RenderDataRD *p_render_data, const UpdateTurns &p_turns) {
	SceneShaderRaytracing *rt_shader = SceneShaderRaytracing::get_singleton();
	RendererRD::MeshStorage *mesh_storage = RendererRD::MeshStorage::get_singleton();
	RendererRD::MaterialStorage *material_storage = RendererRD::MaterialStorage::get_singleton();
	RD *rd = RD::get_singleton();
	const uint32_t current_frame = RSG::rasterizer->get_frame_number();

	const bool camera_moved = p_render_data->scene_data->cam_transform != displace_camera_transform || p_render_data->scene_data->cam_projection != displace_camera_projection;
	displaced_evaluated = 0;
	displaced_deferred = 0;
	displaced_vertices = 0;
	displace_camera_moved = camera_moved;
	// As RenderSceneDataRD::update_ubo() gives them to raster's previous vertex.
	displace_previous_camera = p_render_data->scene_data->prev_cam_transform;
	displace_previous_time = p_render_data->scene_data->time - p_render_data->scene_data->time_step;
	displace_previous_prev_time = displace_previous_time - p_render_data->scene_data->prev_time_step;
	static const float update_distance = GLOBAL_GET("rendering/pathtracing/displacement_update_distance");
	const uint32_t MAX_UPDATE_PERIOD = 8;
	// Refits between two builds of a displaced surface. godot3d's forest (wind, D3D12, 2026-10-22): the path tracer traced
	// as fast with no periodic build at all as with one every 15 refits, which cost 0.25 ms of BLAS builds more; one every
	// 60 costs ~0.1 ms and bounds the drift of larger motion (a terrain's geomorphing).
	const uint32_t DISPLACED_REBUILD_PERIOD = 60;
	// Read every frame, so it can be compared in place; a change builds every displaced surface again, so that both modes
	// start from clean BLASes.
	const bool displaced_refit = GLOBAL_GET_CACHED(bool, "rendering/pathtracing/displaced_refit");
	const bool refit_switched = displaced_refit != displaced_refit_used;
	displaced_refit_used = displaced_refit;
	const Vector3 camera_origin = p_render_data->scene_data->cam_transform.origin;
	displace_camera_transform = p_render_data->scene_data->cam_transform;
	displace_camera_projection = p_render_data->scene_data->cam_projection;

	// The material a surface draws with: its own (a next pass or the overlay has one), else override, then surface
	// override, then mesh.
	auto surface_material = [mesh_storage](const RenderForwardClustered::GeometryInstanceSurfaceDataCache *p_surf) -> RID {
		if (p_surf->material_rid.is_valid()) {
			return p_surf->material_rid;
		}
		if (p_surf->owner->data->material_override.is_valid()) {
			return p_surf->owner->data->material_override;
		}
		if (p_surf->surface_index < p_surf->owner->data->surface_materials.size() && p_surf->owner->data->surface_materials[p_surf->surface_index].is_valid()) {
			return p_surf->owner->data->surface_materials[p_surf->surface_index];
		}
		RID mesh_rid = p_surf->owner->data->base;
		if (mesh_rid.is_valid() && mesh_storage->owns_mesh(mesh_rid)) {
			return mesh_storage->mesh_surface_get_material(mesh_rid, p_surf->surface_index);
		}
		return RID();
	};

	struct Job {
		RTDeformedCacheEntry *entry = nullptr;
		RID handle;
		RID shader;
		RID pipeline; // RID() for a capture that has no compute fallback (its program still compiles).
		RID material_buffer;
		RID blas_positions; // A refit's: the positions its BLAS has.
		// A skinned or blend shape surface's skinning output, this frame's and the previous one's: vertex()'s input.
		RID deformed_vb;
		RID deformed_prev_vb;
		uint32_t vertex_count = 0;
		uint32_t capture = UINT32_MAX; // Its vertex capture request, if any.
	};
	LocalVector<Job> jobs;
	LocalVector<RT_DisplaceJob> job_data;
	displaced_refitted = 0;
	// A surface to evaluate this frame, once the dynamic BLAS budgets (if any) let it.
	struct Evaluation {
		const RenderForwardClustered::GeometryInstanceForwardClustered *inst = nullptr;
		const RenderForwardClustered::GeometryInstanceSurfaceDataCache *surf = nullptr;
		RTDeformedCacheEntry *entry = nullptr;
		RTMaterialData *mat_data = nullptr;
		RID program_shader;
		RID pipeline;
		RID deformed_vb;
		void *mesh_surface = nullptr;
		uint64_t format = 0;
		uint64_t deformation = 0;
		uint32_t vertex_count = 0;
		uint32_t tbn_words = 0;
		uint32_t size = 0;
		uint32_t instance_uniforms_hash = 0;
		uint64_t vertex_inputs = 0;
		bool capture = false;
		bool skinned = false;
		bool first = false;
		bool rebuild = false;
		bool held = false;
	};
	LocalVector<Evaluation> evaluations;
	const bool dynamic_budgets = _dynamic_budgets_enabled();
	dynamic_candidates.clear();

	// rendering/pathtracing/vertex_capture_mode, read every frame (nothing depends on it in a pipeline key): the surfaces
	// the raster vertex shader evaluates, where the device has vertex pipeline stores. Without, the compute pass for all.
	typedef SceneShaderForwardClustered::ShaderData ForwardShaderData;
	const VertexCaptureMode capture_mode = RD::get_singleton()->has_feature(RD::SUPPORTS_VERTEX_PIPELINE_STORES) ? VertexCaptureMode(GLOBAL_GET_CACHED(int32_t, "rendering/pathtracing/vertex_capture_mode")) : VERTEX_CAPTURE_DISABLED;
	LocalVector<RenderForwardClustered::RTVertexCaptureRequest> captures;
	LocalVector<RT_VertexCaptureDraw> capture_draws;

	const PagedArray<RenderGeometryInstance *> &rt_instances = *p_render_data->rt_instances;
	for (uint32_t i = 0; i < (uint32_t)rt_instances.size(); i++) {
		const RenderForwardClustered::GeometryInstanceForwardClustered *inst =
				static_cast<const RenderForwardClustered::GeometryInstanceForwardClustered *>(rt_instances[i]);
		// MultiMesh and procedural geometry are not covered. Skinned and blend shape meshes have their own deformed buffer,
		// raster's vertex input (MeshStorage::_mesh_surface_generate_version_for_input_mask()): vertex() moves them further
		// from it, as raster's vertex shader.
		const bool skinned = inst && inst->mesh_instance.is_valid();
		if (!inst || !inst->data || inst->rt_procedural || inst->data->base_type == RSE::INSTANCE_MULTIMESH) {
			continue;
		}

		for (const RenderForwardClustered::GeometryInstanceSurfaceDataCache *surf = inst->surface_caches; surf; surf = surf->next) {
			// Transparent surfaces too, as build_tlas() traces them for their reflections; not those it leaves out.
			const bool front_layer = _front_layer_surface(surf);
			const bool effect = front_layer && p_turns.is_reflected_effect(surf);
			if ((front_layer && !effect && _front_layer_skipped(surf)) || !_rt_has_triangles(surf->primitive)) {
				continue;
			}
			// Only a vertex() that writes VERTEX or MODELVIEW_MATRIX displaces (CustomShaderEntry::writes_vertex). The surface
			// draws with its material's raster shader, compiled from the same code: its write flags leave out every other
			// surface before its material is looked up (godot3d's village: ~12,000 instances walked every frame).
			// A surface without a material of its own (material_rid null: none, or one whose shader is invalid) is looked
			// up as before.
			if (surf->material_rid.is_valid() && surf->shader && !surf->shader->uses_vertex && !surf->shader->writes_modelview_or_projection && !(effect && surf->shader->rt)) {
				continue;
			}
			const RID material_rid = surface_material(surf);
			if (!material_rid.is_valid()) {
				continue;
			}
			const uint16_t material_counter = material_storage->material_get_rt_invalidation_counter(material_rid);
			RTMaterialData *mat_data = process_material(material_rid, material_counter);
			if (!mat_data || mat_data->rt_sbt_offset == 0) {
				continue;
			}
			const SceneShaderRaytracing::CustomShaderEntry *cse = rt_shader->get_custom_shader_entry(mat_data->rt_sbt_offset);
			if (!cse || !cse->writes_vertex) {
				continue;
			}
			// render_mode rt_vertex_static: traced as the mesh is. Opt-in captures what rt_vertex_dynamic or rt_vertex_frozen
			// mark, Automatic every surface evaluated here.
			const ForwardShaderData::RTVertexMode rt_vertex = surf->shader ? surf->shader->rt_vertex_mode : ForwardShaderData::RT_VERTEX_AUTO;
			if (rt_vertex == ForwardShaderData::RT_VERTEX_STATIC) {
				continue;
			}
			const bool frozen = rt_vertex == ForwardShaderData::RT_VERTEX_FROZEN;
			const bool capture = surf->shader && (capture_mode == VERTEX_CAPTURE_AUTOMATIC || (capture_mode == VERTEX_CAPTURE_OPT_IN && (rt_vertex == ForwardShaderData::RT_VERTEX_DYNAMIC || frozen)));
			// Not skinned yet: traced as without vertex() (build_tlas()).
			const RID deformed_vb = skinned ? mesh_storage->mesh_instance_get_vertex_buffer(inst->mesh_instance, surf->surface_index) : RID();
			if (skinned && !deformed_vb.is_valid()) {
				continue;
			}
			RID program_shader;
			// Invalid while its program compiles (never waited for): traced undisplaced until then, as a program that failed
			// and a skinned surface not skinned yet; its first displaced build is a full build (displaced_frame == 0).
			const RID pipeline = rt_shader->get_displace_pipeline(mat_data->rt_sbt_offset, program_shader);
			if (!pipeline.is_valid() && !capture) {
				continue;
			}

			void *mesh_surface = surf->surface;
			const uint64_t format = mesh_storage->mesh_surface_get_format(mesh_surface);
			const uint32_t vertex_count = mesh_storage->mesh_surface_get_vertex_count(mesh_surface);
			if (vertex_count == 0 || (format & RSE::ARRAY_FLAG_USE_2D_VERTICES)) {
				continue;
			}
			const uint32_t tbn_words = (format & RSE::ARRAY_FORMAT_NORMAL) ? ((format & RSE::ARRAY_FORMAT_TANGENT) ? 2 : 1) : 0;
			const uint32_t size = vertex_count * (3 + tbn_words + 3 + 3) * sizeof(uint32_t);

			RTDeformedCacheEntry *entry = _access_deformed_slot(surf->rt_deformed_handle);
			if (entry->evaluated_frame == current_frame && !cse->vertex_reads_camera) {
				// An earlier view of the frame evaluated it already, with the same inputs: traced as it is, its BLAS not
				// refit again (build_tlas() finds it displaced this frame, unchanged since).
				continue;
			}
			// An instance uniform animated by a script (a wall growing out of the ground) or a global shader parameter (wind)
			// moves the geometry too.
			const uint32_t instance_uniforms_hash = _rt_vertex_uniforms_hash(entry->vertex_uniforms, inst->shader_uniforms_offset, material_counter, cse);
			const bool first = entry->displaced_frame == 0;
			// A skinned surface follows its skinning (its deformed buffer is vertex()'s input). What the game may write on the GPU
			// (RendererRD::MeshStorage::RTGpuWritten) is evaluated again every frame, and built: the positions of a surface
			// that is not skinned (the skinning reads them when raster's does), the attributes vertex() reads (UV, UV2, COLOR,
			// CUSTOM0-3: raytracing_displace.glsl fetches them from the mesh, skinned or not), and the triangles. Rewritten
			// triangles are never refit (DXR and Vulkan: an update keeps the topology of its build) nor held: the hit shaders
			// read the mesh's indices at the primitive index the BLAS reports.
			const uint32_t surface_gpu_written = mesh_storage->mesh_surface_get_rt_gpu_written(mesh_surface);
			const bool gpu_written_triangles = surface_gpu_written & RendererRD::MeshStorage::RT_GPU_WRITTEN_INDEX;
			const bool gpu_written = gpu_written_triangles || (!skinned && (surface_gpu_written & RendererRD::MeshStorage::RT_GPU_WRITTEN_VERTEX)) ||
					((surface_gpu_written & RendererRD::MeshStorage::RT_GPU_WRITTEN_ATTRIBUTE) && cse->vertex_reads_attributes);
			const uint64_t deformation = gpu_written ? current_frame : (skinned ? mesh_storage->mesh_instance_get_last_change(inst->mesh_instance, surf->surface_index) : 0);
			// rt_vertex_frozen: only what changes the surface or its shader evaluates it again.
			// Region updates (mesh_surface_update_vertex_region()...) keep the same buffers: evaluated again before
			// process_deformed_surface() builds the changed surface, or a trimmed sprite's new UVs land on its previous quad.
			bool reshaped = first || entry->displaced_slot != mat_data->rt_sbt_offset ||
					entry->displaced_surface_counter != mesh_storage->mesh_surface_get_rt_invalidation_counter(mesh_surface);
			// The instance moved (Terrain3D's clipmap and a sea that follow the camera: vertex() reads the world position):
			// evaluated again and refit, as for its other inputs, unless vertex() removes points there (has_inactive, below).
			// Built again at every move, Terrain3D's clipmap took about two builds a frame while walking in godot3d's Mir.
			const bool moved = !frozen && entry->displaced_transform != inst->transform;
			// A refit kept vertices vertex() turned on or off: built again now, even if nothing else moves.
			bool evaluate = reshaped || moved || entry->displaced_guard_rebuild || refit_switched || gpu_written_triangles;
			// What vertex() reads from the material (RTMaterialData::vertex_inputs_key), not the material's counter: a parameter
			// only fragment() reads, set at every physics step, refit them on every other frame (a saw-tooth frame time).
			const bool inputs_moved = !frozen && (entry->displaced_vertex_inputs != mat_data->vertex_inputs_key || entry->displaced_instance_uniforms_hash != instance_uniforms_hash || cse->uses_vertex_time || (cse->vertex_reads_camera && camera_moved));
			if (!evaluate && (entry->displaced_deferred || inputs_moved || entry->displaced_deformation != deformation)) {
				// What vertex() keeps moving (TIME, the camera, a parameter set every frame: Terrain3D's geomorphing, an
				// instance uniform, a global shader parameter) is evaluated, and its BLAS refit, every frame near the camera and every N frames beyond,
				// N growing with the distance. The surfaces take turns, and the motion between two updates is reported on the
				// update frame.
				uint32_t period = 1;
				if (update_distance > 0.0f) {
					const Vector3 lo = inst->transformed_aabb.position;
					const Vector3 hi = lo + inst->transformed_aabb.size;
					const float distance = Vector3().max(lo - camera_origin).max(camera_origin - hi).length();
					period = CLAMP(uint32_t(distance / update_distance), 1u, MAX_UPDATE_PERIOD);
				}
				evaluate = (current_frame + uint32_t(surf->rt_deformed_handle.get_id())) % period == 0;
				entry->displaced_deferred = !evaluate;
				if (!evaluate) {
					displaced_deferred++;
					held_max_age = MAX(held_max_age, current_frame - entry->updated_frame);
				}
			}
			if (entry->displaced_vb_capacity < size) {
				if (entry->displaced_vb.is_valid()) {
					rd->free_rid(entry->displaced_vb);
					displaced_vb_bytes -= entry->displaced_vb_capacity;
				}
				entry->displaced_vb_capacity = 0;
				entry->displaced_vb = rd->storage_buffer_create(size, Vector<uint8_t>(), 0, RD::BUFFER_CREATION_DEVICE_ADDRESS_BIT | RD::BUFFER_CREATION_RAYTRACING_POOL_BIT);
				ERR_CONTINUE(!entry->displaced_vb.is_valid());
				rd->set_resource_name(entry->displaced_vb, "RT displaced VB");
				entry->displaced_vb_capacity = size;
				displaced_vb_bytes += size;
				evaluate = true;
				reshaped = true;
			}
			// A new surface or buffer, another hit group or another micromap builds the BLAS again. Otherwise (the instance
			// moved, TIME, the camera, a material parameter, an instance uniform or a global shader parameter set every frame:
			// Terrain3D's _camera_pos) it is refit, as NVIDIA's RTX best practices advise for moderate deformation, and every
			// DISPLACED_REBUILD_PERIOD refits built again, as the BVH of a refit keeps the topology of its build.
			// DXR and Vulkan: an update cannot change a primitive's active state. A surface with removed points is never
			// refit (has_inactive); on the others, the refit keeps the triangles' state (raytracing_displace.glsl) and a
			// vertex turning on or off sets the guard, which builds the BLAS again a few frames later and counts as removed
			// points. rendering/pathtracing/displaced_refit off builds again every time. GeometryInstance3D.rt_blas_update (or
			// the shader's rt_blas render mode): REBUILD builds again every time, REFIT leaves out the periodic builds.
			const RSE::RTBlasUpdate blas_update = _rt_blas_update(inst, surf->shader);
			const bool periodic_rebuild = blas_update != RSE::RT_BLAS_UPDATE_REFIT && entry->displaced_refits >= DISPLACED_REBUILD_PERIOD;
			// What only a build does; the dynamic BLAS budgets never hold it.
			const bool required_rebuild = refit_switched || reshaped || entry->displaced_guard_rebuild || gpu_written_triangles ||
					!entry->ptr || !rd->acceleration_structure_is_valid(entry->ptr->blas) || !entry->blas_built_once ||
					!entry->owned_vb_full.is_valid() || entry->cached_vertex_count != vertex_count || entry->omm_micromap != entry->built_omm_micromap;
			// A surface whose vertex() removes points (NaN: Terrain3D's holes and the clipmap beyond its regions) can turn
			// triangles on or off at any evaluation, which only a build may do: it is built at every update while it has
			// removed points, and DISPLACED_INACTIVE_HOLD frames after (_displace_guard_arrived()). A new surface is built
			// until its first evaluation is read back.
			if (first) {
				entry->displaced_inactive_unknown = true;
			}
			const bool has_inactive = entry->displaced_inactive_unknown || int32_t(entry->displaced_inactive_until - current_frame) > 0;
			const bool rebuild_only = !displaced_refit || blas_update == RSE::RT_BLAS_UPDATE_REBUILD || has_inactive || gpu_written;
			const bool rebuild = required_rebuild || rebuild_only || periodic_rebuild;
			entry->displaced_frame = current_frame;
			entry->displaced_rebuild = evaluate && rebuild;
			entry->displaced_prev_offset = vertex_count * (3 + tbn_words + 3) * sizeof(uint32_t);
			if (!evaluate) {
				continue;
			}
			// A moved instance is never held: traced with its new transform, it needs the positions vertex() gives there.
			if (dynamic_budgets && !required_rebuild && !moved) {
				RTDynamicCandidate candidate;
				candidate.entry = entry;
				candidate.aabb = inst->transformed_aabb;
				candidate.key = surf->rt_deformed_handle.get_id();
				candidate.triangles = mesh_storage->mesh_surface_get_vertices_drawn_count(mesh_surface) / 3;
				candidate.in_view = p_turns.in_view(inst->transformed_aabb);
				candidate.rebuild = rebuild;
				candidate.rebuild_only = rebuild_only;
				candidate.pending = evaluations.size();
				dynamic_candidates.push_back(candidate);
			}
			Evaluation evaluation;
			evaluation.inst = inst;
			evaluation.surf = surf;
			evaluation.entry = entry;
			evaluation.mat_data = mat_data;
			evaluation.program_shader = program_shader;
			evaluation.pipeline = pipeline;
			evaluation.deformed_vb = deformed_vb;
			evaluation.mesh_surface = mesh_surface;
			evaluation.format = format;
			evaluation.deformation = deformation;
			evaluation.vertex_count = vertex_count;
			evaluation.tbn_words = tbn_words;
			evaluation.size = size;
			evaluation.instance_uniforms_hash = instance_uniforms_hash;
			evaluation.vertex_inputs = mat_data->vertex_inputs_key;
			evaluation.capture = capture;
			evaluation.skinned = skinned;
			evaluation.first = first;
			evaluation.rebuild = rebuild;
			evaluations.push_back(evaluation);
		}
	}

	if (dynamic_budgets) {
		_schedule_dynamic_updates(p_render_data, p_turns);
		for (const RTDynamicCandidate &candidate : dynamic_candidates) {
			if (candidate.pending == UINT32_MAX) {
				continue;
			}
			Evaluation &evaluation = evaluations[candidate.pending];
			if (!candidate.selected) {
				// As a surface waiting for its update frame: traced as it was last updated.
				evaluation.held = true;
				evaluation.entry->displaced_rebuild = false;
				evaluation.entry->displaced_deferred = true;
				displaced_deferred++;
				held_max_age = MAX(held_max_age, current_frame - evaluation.entry->updated_frame);
			} else if (candidate.downgraded) {
				evaluation.rebuild = false;
				evaluation.entry->displaced_rebuild = false;
			}
		}
	}

	for (const Evaluation &evaluation : evaluations) {
		if (evaluation.held) {
			continue;
		}
		const RenderForwardClustered::GeometryInstanceForwardClustered *inst = evaluation.inst;
		const RenderForwardClustered::GeometryInstanceSurfaceDataCache *surf = evaluation.surf;
		RTDeformedCacheEntry *entry = evaluation.entry;
		RTMaterialData *mat_data = evaluation.mat_data;
		void *mesh_surface = evaluation.mesh_surface;
		const uint32_t vertex_count = evaluation.vertex_count;
		const uint32_t tbn_words = evaluation.tbn_words;
		const bool rebuild = evaluation.rebuild;
		if (rebuild) {
			// The surfaces built together (a level loaded) take their periodic rebuilds in turns.
			entry->displaced_refits = evaluation.first ? uint32_t(surf->rt_deformed_handle.get_id() % DISPLACED_REBUILD_PERIOD) : 0;
			entry->displaced_guard_rebuild = false;
			if (!evaluation.first && int32_t(entry->displaced_inactive_until - current_frame) > 0) {
				displaced_inactive_builds++;
			}
		} else {
			entry->displaced_refits++;
			displaced_refitted++;
		}
		// Traced in the previous frame as an earlier one evaluated it (out of its update frames, held by the budgets): its
		// motion starts at those positions.
		const bool traced_older = !evaluation.first && entry->last_used_frame == current_frame - 1 && entry->evaluated_frame != current_frame && entry->evaluated_frame != current_frame - 1;
		entry->displaced_stamp++;
		entry->evaluated_frame = current_frame;
		entry->displaced_deferred = false;
		displaced_evaluated++;
		displaced_vertices += vertex_count;
		render_info_counters.captured_bytes += evaluation.size;
		entry->displaced_slot = mat_data->rt_sbt_offset;
		entry->displaced_surface_counter = mesh_storage->mesh_surface_get_rt_invalidation_counter(mesh_surface);
		entry->displaced_vertex_inputs = evaluation.vertex_inputs;
		entry->displaced_instance_uniforms_hash = evaluation.instance_uniforms_hash;
		entry->displaced_transform = inst->transform;
		entry->displaced_deformation = evaluation.deformation;
		entry->displaced_captured = false;

		RT_DisplaceJob data = {};
		RTSurfaceData source;
		RID vertex_buffer, attribute_buffer;
		// The skinning output is uncompressed (MeshStorage::_mesh_surface_generate_vertex_format(), instanced surface), as the
		// deformed path reads it (process_deformed_surface()).
		_fill_surface_geometry_data(mesh_surface, evaluation.skinned, &source, &vertex_buffer, &attribute_buffer);
		data.geometry = source.geometry;
		RID deformed_prev_vb;
		if (evaluation.skinned) {
			// Raster's vertex shader runs vertex() on this frame's skinning output and, for its motion vectors, on the
			// previous frame's (scene_forward_clustered.glsl, main()).
			vertex_buffer = evaluation.deformed_vb;
			deformed_prev_vb = mesh_storage->mesh_instance_get_prev_vertex_buffer(inst->mesh_instance, surf->surface_index);
			if (!deformed_prev_vb.is_valid()) {
				deformed_prev_vb = vertex_buffer;
			}
			const uint64_t prev_address = _buffer_address(deformed_prev_vb);
			data.geometry.prev_vertex_buffer_address_lo = static_cast<uint32_t>(prev_address & 0xFFFFFFFFULL);
			data.geometry.prev_vertex_buffer_address_hi = static_cast<uint32_t>(prev_address >> 32);
		}
		if (vertex_buffer.is_valid()) {
			data.geometry.vertex_buffer_address = _buffer_address(vertex_buffer);
		}
		if (attribute_buffer.is_valid()) {
			data.geometry.attribute_buffer_address = _buffer_address(attribute_buffer);
		}
		RendererRD::MaterialStorage::store_transform(inst->transform, data.model_matrix);
		RendererRD::MaterialStorage::store_transform(inst->transform.affine_inverse(), data.inv_model_matrix);
		// A teleported instance has no motion from its transform (Terrain3D moves its clipmap that way).
		const Transform3D &prev_transform = inst->transform_status == RenderForwardClustered::GeometryInstanceForwardClustered::TransformStatus::MOVED ? inst->prev_transform : inst->transform;
		RendererRD::MaterialStorage::store_transform(prev_transform, data.prev_model_matrix);
		RendererRD::MaterialStorage::store_transform(prev_transform.affine_inverse(), data.prev_inv_model_matrix);
		if (traced_older) {
			// The transform needs nothing of the kind: a surface is evaluated whenever its instance moves.
			_set_displace_previous_frame(data, entry->displaced_camera, entry->displaced_time, entry->displaced_prev_time);
		} else {
			_set_displace_previous_frame(data, displace_previous_camera, displace_previous_time, displace_previous_prev_time);
		}
		entry->displaced_previous_kept = traced_older && evaluation.skinned && inst->transform_status != RenderForwardClustered::GeometryInstanceForwardClustered::TransformStatus::TELEPORTED;
		entry->displaced_camera = p_render_data->scene_data->cam_transform;
		entry->displaced_time = p_render_data->scene_data->time;
		entry->displaced_prev_time = displace_previous_time;
		data.material_address = mat_data->data.uniform_address;
		data.tbn_words = tbn_words;
		data.instance_uniforms_ofs = uint32_t(inst->shader_uniforms_offset);
		data.mm_instance_count = 0;
		data.refit_guard = rebuild ? 0 : 1;
		job_data.push_back(data);

		mat_ubo_pool_ensure_initialized();
		Job job;
		job.entry = entry;
		job.handle = surf->rt_deformed_handle;
		job.blas_positions = rebuild ? RID() : entry->owned_vb_full;
		job.shader = evaluation.program_shader;
		job.pipeline = evaluation.pipeline;
		job.material_buffer = mat_data->uniform_buffer.is_valid() ? mat_data->uniform_buffer : mat_ubo_pool_buffer;
		job.vertex_count = vertex_count;
		if (evaluation.skinned) {
			job.deformed_vb = vertex_buffer;
			job.deformed_prev_vb = deformed_prev_vb;
		}
		if (evaluation.capture) {
			job.capture = captures.size();
			RenderForwardClustered::RTVertexCaptureRequest request;
			request.surf = surf;
			request.output = entry->displaced_vb;
			request.blas_positions = job.blas_positions;
			request.vertex_count = vertex_count;
			captures.push_back(request);

			// vertex() ends in view space; the BLAS is in the mesh's.
			RT_VertexCaptureDraw draw = {};
			const Transform3D view_to_local = inst->transform.affine_inverse() * p_render_data->scene_data->cam_transform;
			for (int row = 0; row < 3; row++) {
				draw.view_to_local[row * 4 + 0] = float(view_to_local.basis.rows[row][0]);
				draw.view_to_local[row * 4 + 1] = float(view_to_local.basis.rows[row][1]);
				draw.view_to_local[row * 4 + 2] = float(view_to_local.basis.rows[row][2]);
				draw.view_to_local[row * 4 + 3] = float(view_to_local.origin[row]);
			}
			draw.vertex_count = vertex_count;
			draw.tbn_words = tbn_words;
			// The skinning output is not the mesh's format: its TBN is encoded again too.
			draw.flags = (rebuild ? 0u : RT_CAPTURE_FLAG_REFIT_GUARD) | ((evaluation.skinned || (evaluation.format & RSE::ARRAY_FLAG_COMPRESS_ATTRIBUTES)) ? RT_CAPTURE_FLAG_COMPRESSED : 0u);
			draw.guard_index = job.capture;
			capture_draws.push_back(draw);
		}
		jobs.push_back(job);
	}

	if (jobs.is_empty()) {
		return;
	}

	// Without the pass' buffers or tables, the next frame starts the surfaces again, as new ones.
	auto retry_next_frame = [](LocalVector<Job> &p_jobs) {
		for (Job &job : p_jobs) {
			job.entry->displaced_frame = 0;
		}
	};

	// The captures, drawn by the raster renderer. Those not drawn (their shader variant or pipeline still compiles) are
	// evaluated by the compute pass instead, or, while its program compiles too, traced as if not displaced.
	if (!captures.is_empty()) {
		if (!vertex_capture_params_buffer.is_valid() || vertex_capture_params_capacity < capture_draws.size()) {
			if (vertex_capture_params_buffer.is_valid()) {
				rd->free_rid(vertex_capture_params_buffer);
			}
			vertex_capture_params_capacity = Math::next_power_of_2(capture_draws.size());
			vertex_capture_params_buffer = rd->storage_buffer_create(vertex_capture_params_capacity * sizeof(RT_VertexCaptureDraw), {}, 0, RD::BUFFER_CREATION_RAYTRACING_POOL_BIT);
			if (!vertex_capture_params_buffer.is_valid()) {
				retry_next_frame(jobs);
				ERR_FAIL_MSG("RT: no buffer for the vertex captures.");
			}
			rd->set_resource_name(vertex_capture_params_buffer, "RT vertex capture params");
		}
		if (rd->buffer_update(vertex_capture_params_buffer, 0, capture_draws.size() * sizeof(RT_VertexCaptureDraw), capture_draws.ptr()) != OK) {
			retry_next_frame(jobs);
			ERR_FAIL_MSG("RT: the vertex captures' parameters could not be uploaded.");
		}
		// Per request: the guard count, then whether vertex() removed points (_displace_guard_arrived()).
		const uint32_t capture_guard_size = captures.size() * DISPLACE_GUARD_WORDS * sizeof(uint32_t);
		if (!vertex_capture_guard_buffer.is_valid() || vertex_capture_guard_capacity < capture_guard_size) {
			if (vertex_capture_guard_buffer.is_valid()) {
				rd->free_rid(vertex_capture_guard_buffer);
			}
			vertex_capture_guard_capacity = Math::next_power_of_2(capture_guard_size);
			vertex_capture_guard_buffer = rd->storage_buffer_create(vertex_capture_guard_capacity, {}, 0, RD::BUFFER_CREATION_RAYTRACING_POOL_BIT);
			if (!vertex_capture_guard_buffer.is_valid()) {
				retry_next_frame(jobs);
				ERR_FAIL_MSG("RT: no buffer for the vertex captures.");
			}
			rd->set_resource_name(vertex_capture_guard_buffer, "RT vertex capture guard counts");
		}
		rd->buffer_clear(vertex_capture_guard_buffer, 0, capture_guard_size);
		owner->_rt_record_vertex_captures(vertex_capture_params_buffer, vertex_capture_guard_buffer, captures);

		LocalVector<RID> capture_guard_handles;
		LocalVector<Job> compute_jobs;
		LocalVector<RT_DisplaceJob> compute_job_data;
		for (uint32_t i = 0; i < jobs.size(); i++) {
			Job &job = jobs[i];
			job.entry->displaced_captured = job.capture != UINT32_MAX && captures[job.capture].recorded;
			if (job.entry->displaced_captured) {
				// Every capture is read back, built or refit: a build tells whether vertex() removed points.
				capture_guard_handles.resize(captures.size());
				capture_guard_handles[job.capture] = job.handle;
				continue;
			}
			if (!job.pipeline.is_valid()) {
				// Next frame starts it again, as a new surface.
				job.entry->displaced_frame = 0;
				displaced_evaluated--;
				displaced_vertices -= job.vertex_count;
				continue;
			}
			compute_jobs.push_back(job);
			compute_job_data.push_back(job_data[i]);
		}
		if (!capture_guard_handles.is_empty()) {
			capture_guard_handles.resize(captures.size());
			_displace_guard_read_back(vertex_capture_guard_buffer, capture_guard_size, capture_guard_handles);
		}
		jobs = compute_jobs;
		job_data = compute_job_data;
		if (jobs.is_empty()) {
			return;
		}
	}

	// The textures the materials above registered are in the tables already.
	const RID bindless_set = bindless_block->get_secondary_uniform_set(jobs[0].shader, 1);
	const RID bindless_array_set = bindless_array_block->get_secondary_uniform_set(jobs[0].shader, 2);
	if (!bindless_set.is_valid() || !bindless_array_set.is_valid()) {
		retry_next_frame(jobs);
		ERR_FAIL_MSG("RT: no bindless tables for the displacement pass.");
	}

	if (!displace_job_buffer.is_valid() || displace_job_capacity < job_data.size()) {
		if (displace_job_buffer.is_valid()) {
			rd->free_rid(displace_job_buffer);
		}
		displace_job_capacity = Math::next_power_of_2(job_data.size());
		displace_job_buffer = rd->storage_buffer_create(displace_job_capacity * sizeof(RT_DisplaceJob), {}, 0, RD::BUFFER_CREATION_RAYTRACING_POOL_BIT);
		if (!displace_job_buffer.is_valid()) {
			retry_next_frame(jobs);
			ERR_FAIL_MSG("RT: no buffer for the displacement pass.");
		}
		rd->set_resource_name(displace_job_buffer, "RT displace jobs");
	}
	if (rd->buffer_update(displace_job_buffer, 0, job_data.size() * sizeof(RT_DisplaceJob), job_data.ptr()) != OK) {
		retry_next_frame(jobs);
		ERR_FAIL_MSG("RT: the displacement pass' jobs could not be uploaded.");
	}
	if (!displace_guard_buffer.is_valid() || displace_guard_capacity < displace_job_capacity) {
		if (displace_guard_buffer.is_valid()) {
			rd->free_rid(displace_guard_buffer);
		}
		displace_guard_capacity = displace_job_capacity;
		displace_guard_buffer = rd->storage_buffer_create(displace_guard_capacity * DISPLACE_GUARD_WORDS * sizeof(uint32_t), {}, 0, RD::BUFFER_CREATION_RAYTRACING_POOL_BIT);
		if (!displace_guard_buffer.is_valid()) {
			retry_next_frame(jobs);
			ERR_FAIL_MSG("RT: no buffer for the displacement pass.");
		}
		rd->set_resource_name(displace_guard_buffer, "RT displace guard counts");
	}
	// Per job: the guard count, then whether vertex() removed points. Every job is read back, built or refit: a build
	// tells whether the surface has removed points (_displace_guard_arrived()).
	const uint32_t guard_size = jobs.size() * DISPLACE_GUARD_WORDS * sizeof(uint32_t);
	LocalVector<RID> guard_handles;
	guard_handles.resize(jobs.size());
	if (rd->buffer_clear(displace_guard_buffer, 0, guard_size) != OK) {
		retry_next_frame(jobs);
		ERR_FAIL_MSG("RT: failed to clear displacement guard counts.");
	}

	const LocalVector<RD::Uniform> frame_uniforms = _displace_frame_uniforms(displace_job_buffer);

	RD::get_singleton()->draw_command_begin_label("RT Displace Surfaces");
	RD::ComputeListID compute_list = rd->compute_list_begin();
	RID bound_pipeline;
	for (uint32_t i = 0; i < jobs.size(); i++) {
		const Job &job = jobs[i];

		// Output, material, MultiMesh transforms, remap and previous positions, BLAS positions, guard counts, deformed and
		// previous deformed vertices.
		const RID buffers[9] = {
			job.entry->displaced_vb,
			job.material_buffer,
			lod_view_dummy_buffer,
			lod_view_dummy_buffer,
			displace_dummy_buffer,
			job.blas_positions.is_valid() ? job.blas_positions : lod_view_dummy_buffer,
			displace_guard_buffer,
			job.deformed_vb.is_valid() ? job.deformed_vb : lod_view_dummy_buffer,
			job.deformed_prev_vb.is_valid() ? job.deformed_prev_vb : lod_view_dummy_buffer,
		};
		// The same buffers every frame for a surface: cached (UniformSetCacheRD drops a set when one of its resources is
		// freed). Created and freed each frame, the sets cost the render thread ~2 ms at godot3d's Mir (D3D12).
		const RID job_set = _displace_job_uniform_set(job.entry->displace_set, job.entry->displace_set_key, job.shader, buffers);
		if (!job_set.is_valid() || !_rt_bind_job_pipeline(compute_list, job.pipeline, job.shader, frame_uniforms, bindless_set, bindless_array_set, bound_pipeline)) {
			// As for a missing pipeline: ignore this guard slot and retry the surface next frame.
			job.entry->displaced_frame = 0;
			displaced_evaluated--;
			displaced_vertices -= job.vertex_count;
			continue;
		}
		rd->compute_list_bind_uniform_set(compute_list, job_set, 3);
		guard_handles[i] = job.handle;

		const uint32_t push_constant[4] = { i, 0, 0, 0 };
		rd->compute_list_set_push_constant(compute_list, push_constant, sizeof(push_constant));
		_rt_dispatch_linear(rd, compute_list, job.vertex_count);
	}
	rd->compute_list_end();
	if (bound_pipeline.is_valid()) {
		_displace_guard_read_back(displace_guard_buffer, guard_size, guard_handles);
	}
	RD::get_singleton()->draw_command_end_label();
}

// Read when the GPU is done with the frame, without waiting for it.
void RenderRaytracing::_displace_guard_read_back(RID p_buffer, uint32_t p_size, const LocalVector<RID> &p_handles) {
	displace_guard_serial++;
	if (RD::get_singleton()->buffer_get_data_async(p_buffer, callable_mp_static(&RenderRaytracing::_displace_guard_arrived_static).bind(displace_guard_serial), 0, p_size) == OK) {
		displace_guard_pending.insert(displace_guard_serial, p_handles);
		return;
	}
	// Refused, nothing will arrive: whether vertex() turned points on or off is not known. Built, not refit, at the next frame
	// and until an evaluation is read back.
	for (const RID &handle : p_handles) {
		RTDeformedCacheEntry *entry = handle.is_valid() ? deformed_pool.get_or_null(handle) : nullptr;
		if (entry) {
			entry->displaced_inactive_unknown = true;
			entry->displaced_guard_rebuild = true;
		}
	}
}

void RenderRaytracing::_displace_guard_arrived_static(const Vector<uint8_t> &p_data, uint64_t p_serial) {
	if (displace_guard_target) {
		displace_guard_target->_displace_guard_arrived(p_data, p_serial);
	}
}

void RenderRaytracing::_displace_guard_arrived(const Vector<uint8_t> &p_data, uint64_t p_serial) {
	const LocalVector<RID> *handles = displace_guard_pending.getptr(p_serial);
	if (!handles) {
		return;
	}
	// Per job: [guard count, removed points flag] (raytracing_displace.glsl, rt_capture_inc.glsl).
	const uint32_t *words = reinterpret_cast<const uint32_t *>(p_data.ptr());
	const uint32_t count = MIN(handles->size(), uint32_t(p_data.size() / (DISPLACE_GUARD_WORDS * sizeof(uint32_t))));
	const uint32_t current_frame = RSG::rasterizer->get_frame_number();
	for (uint32_t i = 0; i < count; i++) {
		if (!(*handles)[i].is_valid()) {
			continue;
		}
		RTDeformedCacheEntry *entry = deformed_pool.get_or_null((*handles)[i]);
		if (!entry) {
			continue;
		}
		entry->displaced_inactive_unknown = false;
		const uint32_t guard_count = words[i * DISPLACE_GUARD_WORDS];
		const bool removed_points = words[i * DISPLACE_GUARD_WORDS + 1] != 0;
		if (guard_count == 0 && !removed_points) {
			continue;
		}
		if (guard_count != 0) {
			// A refit kept vertices vertex() turned on or off: built again at the next update, and never refit while it
			// keeps removing points.
			entry->displaced_guard_rebuild = true;
			displaced_guard_rebuilds++;
		}
		// Built, not refit, at every update until DISPLACED_INACTIVE_HOLD frames after the last removed point: a surface
		// at the edge of a removed area (Terrain3D's clipmap at a region border) does not swing between the two modes.
		entry->displaced_inactive_until = current_frame + DISPLACED_INACTIVE_HOLD;
	}
	displace_guard_pending.erase(p_serial);
}

LocalVector<RD::Uniform> RenderRaytracing::_displace_frame_uniforms(RID p_job_buffer) {
	RendererRD::MeshStorage *mesh_storage = RendererRD::MeshStorage::get_singleton();
	RendererRD::MaterialStorage *material_storage = RendererRD::MaterialStorage::get_singleton();
	LocalVector<RD::Uniform> frame_uniforms;
	{
		RD::Uniform u;
		u.binding = 2;
		u.uniform_type = RD::UNIFORM_TYPE_UNIFORM_BUFFER;
		u.append_id(displace_scene_data.is_valid() ? displace_scene_data : owner->scene_state.uniform_buffers[0]);
		frame_uniforms.push_back(u);
	}
	{
		RD::Uniform u;
		u.binding = 14;
		u.uniform_type = RD::UNIFORM_TYPE_STORAGE_BUFFER;
		const RID global_buffer = material_storage->global_shader_uniforms_get_storage_buffer();
		u.append_id(global_buffer.is_valid() ? global_buffer : mesh_storage->get_default_rd_storage_buffer());
		frame_uniforms.push_back(u);
	}
	material_storage->samplers_rd_get_default().append_uniforms(frame_uniforms, 16);
	{
		RD::Uniform u;
		u.binding = 30;
		u.uniform_type = RD::UNIFORM_TYPE_STORAGE_BUFFER;
		u.append_id(p_job_buffer);
		frame_uniforms.push_back(u);
	}
	return frame_uniforms;
}

// ---------------------------------------------------------------------------
// Opacity micromaps
// ---------------------------------------------------------------------------

bool RenderRaytracing::_omm_enabled() {
	// GODOT_RT_OPACITY_MICROMAPS=0 turns them off without touching the project, for comparisons.
	static const bool omm_enabled = GLOBAL_GET("rendering/pathtracing/opacity_micromaps") && RD::get_singleton()->has_feature(RD::SUPPORTS_OPACITY_MICROMAP) &&
			OS::get_singleton()->get_environment("GODOT_RT_OPACITY_MICROMAPS") != "0";
	return omm_enabled;
}

RTOmmEntry *RenderRaytracing::_omm_entry(void *p_mesh_surface, RID p_mesh, uint32_t p_surface_index, uint32_t p_surface_counter, RID p_material, const RTMaterialData *p_mat_data, bool p_multimesh, uint32_t p_lod) {
	RD *rd = RD::get_singleton();
	if (!_omm_enabled() || !p_mat_data || !p_material.is_valid() || !p_mesh_surface || !p_mesh.is_valid()) {
		return nullptr;
	}

	// The cut-out must be the same for every instance: a MultiMesh's instance colors multiply COLOR.
	SceneShaderRaytracing *rt_shader = SceneShaderRaytracing::get_singleton();
	const uint32_t slot = p_mat_data->rt_sbt_offset;
	if (slot != 0) {
		const SceneShaderRaytracing::CustomShaderEntry *cse = rt_shader->get_custom_shader_entry(slot);
		if (!cse || !cse->alpha_bakeable || (p_multimesh && cse->alpha_reads_color)) {
			return nullptr;
		}
	} else if (p_multimesh && (p_mat_data->data.flags & RT_MAT_FLAG_VERTEX_COLOR_ALBEDO)) {
		return nullptr;
	}
	// A cut-out reading a texture whose writes the engine does not see (a ViewportTexture, a Texture2DRD, a texture the
	// RenderingServer handed out: TextureStorage::_texture_handed_out()): nothing baked from it stays true, the any-hit decides.
	if (p_mat_data->omm_alpha_untracked) {
		return nullptr;
	}
	// Nor from a surface whose UVs, colors, positions or triangles the game may write on the GPU (RenderingServer's
	// mesh_surface_get_*_buffer_rd_rid(), RendererRD::MeshStorage::RTGpuWritten): a micromap is baked once, per triangle,
	// from them, and its static BLAS built once.
	if (RendererRD::MeshStorage::get_singleton()->mesh_surface_get_rt_gpu_written(p_mesh_surface)) {
		return nullptr;
	}

	const uint32_t current_frame = RSG::rasterizer->get_frame_number();
	RTOmmKey key;
	key.mesh = p_mesh;
	key.surface_index = p_surface_index;
	key.surface_counter = p_surface_counter;
	key.material = p_material;
	// What the cut-out depends on, not the material's invalidation counter: a parameter the alpha test does not read (a
	// uniform set every frame) rebaked every micromap of the material.
	key.alpha_key = p_mat_data->omm_alpha_key;
	key.lod = p_lod;
	// A surface baked once it lasts RT_OMM_STABLE_FRAMES: a sprite's mesh replaced every frame would be baked and its BLAS
	// built again every frame.
	static constexpr uint32_t RT_OMM_STABLE_FRAMES = 10;
	RTOmmKey slot_key = key;
	slot_key.surface_counter = 0;
	slot_key.alpha_key = 0;
	RTOmmEntry *existing = omm_entries.getptr(key);
	if (!existing) {
		// A new cut-out (the material's alpha inputs or shader changed) or new surface data: the entry of the previous key
		// is no longer traced. Kept until the TTL, every change held one more micromap and its BLAS (+13 MB per tree
		// surface, a minute of shader swaps under path tracing: +1.6 GB). It goes at the next sweep, once nothing traced in
		// the current frame uses it.
		RTOmmKey *previous = omm_current_keys.getptr(slot_key);
		if (previous) {
			RTOmmEntry *stale = omm_entries.getptr(*previous);
			if (stale) {
				stale->superseded = true;
			}
			*previous = key;
		} else {
			omm_current_keys.insert(slot_key, key);
		}
		RTOmmEntry &waiting = omm_entries.insert(key, RTOmmEntry())->value;
		waiting.first_seen_frame = current_frame;
		waiting.last_used_frame = current_frame;
		return nullptr;
	}
	if (existing->superseded) {
		// The cut-out came back to an earlier state (an alpha uniform set back) before the sweep freed its entry: it is the
		// current one again, and the one that superseded it goes instead.
		RTOmmKey *current = omm_current_keys.getptr(slot_key);
		if (current) {
			RTOmmEntry *newer = omm_entries.getptr(*current);
			if (newer && newer != existing) {
				newer->superseded = true;
			}
			*current = key;
		} else {
			omm_current_keys.insert(slot_key, key);
		}
		existing->superseded = false;
	}
	existing->last_used_frame = current_frame;
	if (existing->micromap.is_valid() || existing->failed) {
		return existing->failed ? nullptr : existing;
	}
	if (existing->bake_state != RTOmmEntry::BAKE_NONE) {
		// Under way: this frame's share uses the surface and material as they are now.
		if (existing->refreshed_frame != current_frame && _omm_fill_job(*existing, p_mesh_surface, p_mat_data, p_lod)) {
			existing->refreshed_frame = current_frame;
		}
		return nullptr;
	}
	if (current_frame - existing->first_seen_frame < RT_OMM_STABLE_FRAMES) {
		return nullptr;
	}

	RTOmmEntry &entry = *existing;
	// Its program still compiling (it never waits): tried again on a later frame, the surface keeping its any-hit tests
	// meanwhile, as a bake past its budget does.
	bool program_pending = false;
	entry.bake_pipeline = rt_shader->get_omm_bake_pipeline(slot, entry.bake_shader, &program_pending);
	if (program_pending) {
		return nullptr;
	}
	entry.failed = true;
	if (!entry.bake_pipeline.is_valid() || !_omm_fill_job(entry, p_mesh_surface, p_mat_data, p_lod)) {
		return nullptr;
	}

	static const uint32_t max_level = CLAMP(uint32_t(int(GLOBAL_GET("rendering/pathtracing/opacity_micromap_subdivision_level"))), 1u, 8u);
	// A surface of many triangles is subdivided less, to keep its micromap within RT_OMM_MAX_MICRO_TRIANGLES (16 MiB of
	// states, one bake thread each); one too large even at level 1 goes without.
	static constexpr uint64_t RT_OMM_MAX_MICRO_TRIANGLES = uint64_t(1) << 26;
	const uint32_t triangle_count = entry.job.triangle_count;
	uint32_t level = max_level;
	while (level > 1 && (uint64_t(triangle_count) << (level * 2)) > RT_OMM_MAX_MICRO_TRIANGLES) {
		level--;
	}
	if ((uint64_t(triangle_count) << (level * 2)) > RT_OMM_MAX_MICRO_TRIANGLES) {
		return nullptr;
	}
	const uint64_t bits_per_entry = (uint64_t(1) << (level * 2)) * 2;
	const uint64_t data_size = STEPIFY((uint64_t(triangle_count) * bits_per_entry + 7) / 8, 4);
	const uint64_t desc_size = uint64_t(triangle_count) * 8;
	ERR_FAIL_COND_V(data_size > UINT32_MAX || desc_size > UINT32_MAX, nullptr);

	// Freed with the caches when path tracing stops (_omm_evict(true)): in the ray tracing memory pool.
	const BitField<RD::BufferCreationBits> input_bits = RD::BUFFER_CREATION_DEVICE_ADDRESS_BIT | RD::BUFFER_CREATION_OPACITY_MICROMAP_BUILD_INPUT_READ_ONLY_BIT | RD::BUFFER_CREATION_RAYTRACING_POOL_BIT;
	entry.data_buffer = rd->storage_buffer_create(uint32_t(data_size), Span<uint8_t>(), 0, input_bits);
	entry.desc_buffer = rd->storage_buffer_create(uint32_t(desc_size), Span<uint8_t>(), 0, input_bits);
	entry.cost_buffer = rd->storage_buffer_create(triangle_count * sizeof(uint32_t), Span<uint8_t>(), 0, RD::BUFFER_CREATION_RAYTRACING_POOL_BIT);
	ERR_FAIL_COND_V(!entry.data_buffer.is_valid() || !entry.desc_buffer.is_valid() || !entry.cost_buffer.is_valid(), nullptr);
	rd->set_resource_name(entry.data_buffer, "RT OMM data");
	rd->set_resource_name(entry.desc_buffer, "RT OMM descriptions");
	rd->set_resource_name(entry.cost_buffer, "RT OMM bake costs");

	RD::OpacityMicromapUsage usage;
	usage.count = triangle_count;
	usage.subdivision_level = level;
	usage.format = RD::OPACITY_MICROMAP_FORMAT_4_STATE;
	entry.pending_micromap = rd->opacity_micromap_create({ &usage, 1 }, entry.data_buffer, 0, entry.desc_buffer, 0);
	ERR_FAIL_COND_V(!entry.pending_micromap.is_valid(), nullptr);
	rd->set_resource_name(entry.pending_micromap, "RT OMM");
	entry.level = level;
	entry.data_size = uint32_t(data_size);

	RT_OmmBakeJob &job = entry.job;
	job.level = level;
	job.data_offset = 0;
	job.desc_offset = 0;
	job.max_samples = RT_OMM_MAX_SAMPLES;

	// Baked over the next frames (_omm_dispatch_bakes()); until then the surface is traced without the micromap.
	entry.bake_state = RTOmmEntry::BAKE_ESTIMATE;
	entry.bake_serial = ++omm_bake_serial;
	entry.refreshed_frame = current_frame;
	omm_bake_queue.push_back(key);
	omm_bakes_started++;
	entry.failed = false;
	return nullptr;
}

bool RenderRaytracing::_omm_fill_job(RTOmmEntry &r_entry, void *p_mesh_surface, const RTMaterialData *p_mat_data, uint32_t p_lod) {
	RD *rd = RD::get_singleton();
	// The surface at rest, as the mesh stores it: the micromap goes with its triangles, wherever they are moved.
	RTSurfaceData rest;
	RID vertex_buffer, attribute_buffer, index_buffer;
	_fill_surface_geometry_data(p_mesh_surface, false, &rest, &vertex_buffer, &attribute_buffer, &index_buffer);
	RT_GeometryData &geometry = rest.geometry;
	if (p_lod > 0) {
		// A LOD's triangles: its own indices into the same vertices, in the order the merged BLASes replicate them
		// (_get_lod_view() keeps it), with the format of LOD 0's.
		RendererRD::MeshStorage *mesh_storage = RendererRD::MeshStorage::get_singleton();
		index_buffer = mesh_storage->mesh_surface_get_index_buffer(p_mesh_surface, p_lod);
		const uint32_t lod_index_count = mesh_storage->mesh_surface_get_index_count(p_mesh_surface, p_lod);
		if (!index_buffer.is_valid() || lod_index_count == 0 || geometry.index_format == RT_INDEX_FORMAT_NONE) {
			return false;
		}
		rest.primitive_count = lod_index_count / 3;
	}
	if (vertex_buffer.is_valid()) {
		geometry.vertex_buffer_address = _buffer_address(vertex_buffer);
	}
	if (attribute_buffer.is_valid()) {
		geometry.attribute_buffer_address = _buffer_address(attribute_buffer);
	}
	if (index_buffer.is_valid() && geometry.index_format != RT_INDEX_FORMAT_NONE) {
		geometry.index_buffer_address = _buffer_address(index_buffer);
	}
	if (rest.primitive_count == 0 || !vertex_buffer.is_valid()) {
		return false;
	}
	// A bake under way keeps its triangles: the key holds the surface's counter, so they cannot change.
	RT_OmmBakeJob &job = r_entry.job;
	ERR_FAIL_COND_V(r_entry.bake_state != RTOmmEntry::BAKE_NONE && job.triangle_count != rest.primitive_count, false);

	job.geometry = geometry;
	job.triangle_count = rest.primitive_count;
	job.material_address = p_mat_data->data.uniform_address;
	job.albedo_texture_idx = p_mat_data->data.albedo_texture_idx;
	job.albedo_alpha = p_mat_data->data.albedo_color[3];
	job.uv1_scale[0] = p_mat_data->data.uv1_scale[0];
	job.uv1_scale[1] = p_mat_data->data.uv1_scale[1];
	job.uv1_offset[0] = p_mat_data->data.uv1_offset[0];
	job.uv1_offset[1] = p_mat_data->data.uv1_offset[1];
	job.use_vertex_color = (p_mat_data->data.flags & RT_MAT_FLAG_VERTEX_COLOR_ALBEDO) ? 1 : 0;
	job.alpha_threshold = p_mat_data->data.alpha_threshold;
	job.alpha_hash = (p_mat_data->data.flags & RT_MAT_FLAG_ALPHA_HASH) ? 1 : 0;
	mat_ubo_pool_ensure_initialized();
	r_entry.material_buffer = p_mat_data->uniform_buffer.is_valid() ? p_mat_data->uniform_buffer : mat_ubo_pool_buffer;
	return true;
}

RID RenderRaytracing::_omm_static_blas(RTOmmEntry *p_entry, void *p_mesh_surface, LocalVector<RID> &r_dirty_blas_list) {
	RD *rd = RD::get_singleton();
	if (p_entry->surf_data.blas.is_valid() && rd->acceleration_structure_is_valid(p_entry->surf_data.blas)) {
		return p_entry->surf_data.blas;
	}
	// The surface's BLAS again, as process_surface() builds it, with the micromap.
	p_entry->surf_data = RTSurfaceData();
	_populate_surface_blas(p_mesh_surface, RID(), false, false, false, 0, &p_entry->surf_data, r_dirty_blas_list, p_entry->micromap, p_entry->level);
	return p_entry->surf_data.blas;
}

void RenderRaytracing::_omm_estimate_arrived_static(const Vector<uint8_t> &p_data, uint64_t p_serial) {
	if (displace_guard_target) {
		displace_guard_target->_omm_estimate_arrived(p_data, p_serial);
	}
}

void RenderRaytracing::_omm_estimate_arrived(const Vector<uint8_t> &p_data, uint64_t p_serial) {
	const RTOmmKey *key = omm_estimates_pending.getptr(p_serial);
	if (!key) {
		return;
	}
	// Gone, or started again, since: its estimate is of no use.
	RTOmmEntry *entry = omm_entries.getptr(*key);
	if (entry && entry->bake_serial == p_serial && entry->bake_state == RTOmmEntry::BAKE_ESTIMATING &&
			p_data.size() >= int64_t(entry->job.triangle_count * sizeof(uint32_t))) {
		entry->triangle_cost.resize(entry->job.triangle_count);
		memcpy(entry->triangle_cost.ptr(), p_data.ptr(), entry->job.triangle_count * sizeof(uint32_t));
		entry->next_micro = 0;
		entry->remaining_cost = 0;
		for (const uint32_t cost : entry->triangle_cost) {
			entry->remaining_cost += uint64_t(cost) * RT_OMM_COST_UNIT;
		}
		entry->bake_state = RTOmmEntry::BAKE_RANGES;
	}
	omm_estimates_pending.erase(p_serial);
}

void RenderRaytracing::_omm_dispatch_bakes() {
	if (omm_bake_queue.is_empty()) {
		return;
	}
	RD *rd = RD::get_singleton();
	const uint32_t current_frame = RSG::rasterizer->get_frame_number();
	// The bakes' share of a frame: RT_OMM_BAKE_BUDGET estimated evaluations, under 2 ms of GPU on an RTX 5070 (~1 ms on
	// average; godot3d's Mir forest, PT-OMM-BAKE-BUDGET-FIXES.md). A bake costs ~4 evaluations per texel of the surface's
	// UV area: one tiling a 1024² texture several times took 0.4 s in one frame. An entry advances only in a frame that
	// asked for it (its inputs taken from the live surface); a frame's first share holds at least one micro-triangle, so
	// every bake ends.
	static constexpr uint64_t RT_OMM_BAKE_BUDGET = uint64_t(64) << 20;
	// The estimate pass: vertex() at a triangle's corners and one evaluation, counted as this many evaluations.
	static constexpr uint64_t RT_OMM_ESTIMATE_COST = 16;
	// One budget per frame, whatever the number of path traced views: build_tlas() runs for each.
	if (omm_bake_budget_frame != current_frame) {
		omm_bake_budget_frame = current_frame;
		omm_bake_budget_left = RT_OMM_BAKE_BUDGET;
	} else if (omm_bake_budget_left == 0) {
		return;
	}
	uint64_t budget = omm_bake_budget_left;

	struct Work {
		RTOmmKey key;
		RTOmmEntry *entry;
		uint32_t first; // Triangle (estimate) or micro-triangle (bake) of the first thread.
		uint32_t count; // Threads.
		bool estimate;
		bool last;
		uint64_t cost = 0;
		RID job_set = RID(); // Only a dispatched range can advance the bake.
	};
	// The bakes with the least work left first (estimates first: one evaluation per triangle), so that one costly surface
	// does not hold back the many cheap ones: after a material change re-keys a forest's leaves, they all wait for their
	// micromaps again, and are traced without them until then.
	struct Queued {
		uint64_t cost;
		RTOmmKey key;
		bool operator<(const Queued &p_other) const { return cost < p_other.cost; }
	};
	LocalVector<Queued> queued;
	for (const RTOmmKey &key : omm_bake_queue) {
		const RTOmmEntry *entry = omm_entries.getptr(key);
		if (entry && entry->bake_state != RTOmmEntry::BAKE_NONE) { // Else evicted, failed or done.
			queued.push_back({ entry->bake_state == RTOmmEntry::BAKE_RANGES ? entry->remaining_cost : 0, key });
		}
	}
	queued.sort();

	LocalVector<Work> work;
	LocalVector<RTOmmKey> remaining;
	for (const Queued &q : queued) {
		const RTOmmKey &key = q.key;
		RTOmmEntry *entry = omm_entries.getptr(key);
		remaining.push_back(key);
		if (entry->refreshed_frame != current_frame || (budget == 0 && !work.is_empty())) {
			continue;
		}
		if (entry->bake_state == RTOmmEntry::BAKE_ESTIMATE) {
			work.push_back({ key, entry, 0, entry->job.triangle_count, true, false });
			budget -= MIN(budget, uint64_t(entry->job.triangle_count) * RT_OMM_ESTIMATE_COST);
		} else if (entry->bake_state == RTOmmEntry::BAKE_RANGES) {
			// Micro-triangles in a row, a triangle's estimate spread evenly over its own: a triangle too costly for one frame
			// is split.
			const uint32_t micro_count = 1u << (entry->level * 2);
			const uint64_t total = uint64_t(entry->job.triangle_count) * micro_count;
			const uint64_t first = entry->next_micro;
			uint64_t end = first;
			uint64_t cost = 0;
			while (end < total) {
				const uint64_t triangle_cost = uint64_t(entry->triangle_cost[end / micro_count]) * RT_OMM_COST_UNIT;
				const uint64_t per_micro = MAX(uint64_t(1), triangle_cost / micro_count);
				const uint64_t left_in_triangle = micro_count - end % micro_count;
				uint64_t take = MIN(left_in_triangle, budget / per_micro);
				if (take == 0) {
					if (end != first || !work.is_empty()) {
						break;
					}
					take = 1;
				}
				budget -= MIN(budget, take * per_micro);
				cost += take * per_micro;
				end += take;
				if (take < left_in_triangle) {
					break;
				}
			}
			if (end > first) {
				work.push_back({ key, entry, uint32_t(first), uint32_t(end - first), false, end == total, cost });
			}
		}
	}
	omm_bake_queue = remaining;
	omm_bake_budget_left = budget;
	if (work.is_empty()) {
		return;
	}

	// The textures the materials registered are in the tables already.
	const RID bindless_set = bindless_block->get_secondary_uniform_set(work[0].entry->bake_shader, 1);
	const RID bindless_array_set = bindless_array_block->get_secondary_uniform_set(work[0].entry->bake_shader, 2);
	ERR_FAIL_COND_MSG(!bindless_set.is_valid() || !bindless_array_set.is_valid(), "RT: no bindless tables for the opacity micromap bakes.");

	if (!omm_job_buffer.is_valid() || omm_job_capacity < work.size()) {
		if (omm_job_buffer.is_valid()) {
			rd->free_rid(omm_job_buffer);
		}
		omm_job_capacity = Math::next_power_of_2(work.size());
		omm_job_buffer = rd->storage_buffer_create(omm_job_capacity * sizeof(RT_OmmBakeJob));
		ERR_FAIL_COND_MSG(!omm_job_buffer.is_valid(), "RT: no buffer for the opacity micromap bakes."); // Still queued.
		rd->set_resource_name(omm_job_buffer, "RT OMM bake jobs");
	}
	LocalVector<RT_OmmBakeJob> job_data;
	job_data.resize(work.size());
	for (uint32_t i = 0; i < work.size(); i++) {
		job_data[i] = work[i].entry->job;
		if (!work[i].estimate && work[i].first == 0) {
			// The bake ORs the states in.
			ERR_FAIL_COND_MSG(rd->buffer_clear(work[i].entry->data_buffer, 0, work[i].entry->data_size) != OK, "RT: failed to clear opacity micromap data.");
		}
	}
	ERR_FAIL_COND_MSG(rd->buffer_update(omm_job_buffer, 0, job_data.size() * sizeof(RT_OmmBakeJob), job_data.ptr()) != OK, "RT: the opacity micromap bakes' jobs could not be uploaded."); // Still queued.

	const LocalVector<RD::Uniform> frame_uniforms = _displace_frame_uniforms(omm_job_buffer);

	RENDER_TIMESTAMP("RT Bake Opacity Micromaps");
	rd->draw_command_begin_label("RT Bake Opacity Micromaps");
	RD::ComputeListID compute_list = rd->compute_list_begin();
	RID bound_pipeline;
	for (uint32_t i = 0; i < work.size(); i++) {
		Work &w = work[i];
		RTOmmEntry &entry = *w.entry;
		if (!_rt_bind_job_pipeline(compute_list, entry.bake_pipeline, entry.bake_shader, frame_uniforms, bindless_set, bindless_array_set, bound_pipeline)) {
			continue;
		}
		RD::Uniform data(RD::UNIFORM_TYPE_STORAGE_BUFFER, 0, entry.data_buffer);
		RD::Uniform descs(RD::UNIFORM_TYPE_STORAGE_BUFFER, 1, entry.desc_buffer);
		RD::Uniform material(RD::UNIFORM_TYPE_STORAGE_BUFFER, 2, entry.material_buffer);
		RD::Uniform costs(RD::UNIFORM_TYPE_STORAGE_BUFFER, 3, entry.cost_buffer);
		w.job_set = rd->uniform_set_create(Vector<RD::Uniform>{ data, descs, material, costs }, entry.bake_shader, 3, /*p_linear_pool=*/true);
		if (!w.job_set.is_valid()) {
			continue;
		}
		rd->compute_list_bind_uniform_set(compute_list, w.job_set, 3);

		const uint32_t push_constant[8] = { i, 0, w.first, w.estimate ? 1u : 0u, w.count, 0, 0, 0 };
		rd->compute_list_set_push_constant(compute_list, push_constant, sizeof(push_constant));
		_rt_dispatch_linear(rd, compute_list, w.count);
	}
	rd->compute_list_end();
	for (const Work &w : work) {
		if (!w.job_set.is_valid()) {
			continue; // Still queued at the same triangle. No readback or micromap build.
		}
		rd->free_rid(w.job_set);
		RTOmmEntry &entry = *w.entry;
		if (w.estimate) {
			// Read when the GPU is done with the frame, without waiting for it. Refused, nothing will arrive: still queued, its
			// estimate pass runs again.
			if (rd->buffer_get_data_async(entry.cost_buffer, callable_mp_static(&RenderRaytracing::_omm_estimate_arrived_static).bind(entry.bake_serial), 0, entry.job.triangle_count * sizeof(uint32_t)) == OK) {
				entry.bake_state = RTOmmEntry::BAKE_ESTIMATING;
				omm_estimates_pending.insert(entry.bake_serial, w.key);
			}
			continue;
		}
		entry.remaining_cost -= MIN(entry.remaining_cost, w.cost);
		entry.next_micro = w.first + w.count;
		if (w.last) {
			// Its micromap, before the BLAS builds that read it: the next frames' callers get it.
			if (rd->opacity_micromap_build(entry.pending_micromap) == OK) {
				entry.micromap = entry.pending_micromap;
				entry.pending_micromap = RID();
				omm_bakes_done++;
			} else {
				// No BLAS may use it: the surface keeps its any-hit tests. Freed with the entry.
				entry.failed = true;
			}
			entry.bake_state = RTOmmEntry::BAKE_NONE;
			entry.triangle_cost.reset();
			rd->free_rid(entry.cost_buffer);
			entry.cost_buffer = RID();
		}
	}
	rd->draw_command_end_label();
}

void RenderRaytracing::_omm_free_entry(RTOmmEntry &p_entry) {
	RD *rd = RD::get_singleton();
	// The BLAS goes with the mesh buffers it was built from, and with the micromap; the micromap with its buffers.
	if (p_entry.surf_data.blas.is_valid() && rd->acceleration_structure_is_valid(p_entry.surf_data.blas)) {
		rd->free_rid(p_entry.surf_data.blas);
	}
	if (p_entry.micromap.is_valid() && rd->acceleration_structure_is_valid(p_entry.micromap)) {
		rd->free_rid(p_entry.micromap);
	}
	// A bake under way: its micromap is not built yet; the queue and an estimate on its way back find the entry gone.
	if (p_entry.pending_micromap.is_valid() && rd->acceleration_structure_is_valid(p_entry.pending_micromap)) {
		rd->free_rid(p_entry.pending_micromap);
	}
	if (p_entry.cost_buffer.is_valid()) {
		rd->free_rid(p_entry.cost_buffer);
	}
	if (p_entry.data_buffer.is_valid()) {
		rd->free_rid(p_entry.data_buffer);
	}
	if (p_entry.desc_buffer.is_valid()) {
		rd->free_rid(p_entry.desc_buffer);
	}
	p_entry = RTOmmEntry();
}

void RenderRaytracing::_omm_evict(bool p_all) {
	const uint32_t current_frame = RSG::rasterizer->get_frame_number();
	static const uint32_t ttl = uint32_t(int(GLOBAL_GET("rendering/pathtracing/static_cache_ttl_frames")));
	LocalVector<RTOmmKey> expired;
	for (KeyValue<RTOmmKey, RTOmmEntry> &E : omm_entries) {
		// An entry still waiting to be baked holds nothing: one a second or two old is a surface that did not last.
		const uint32_t entry_ttl = (E.value.micromap.is_valid() || E.value.failed) ? ttl : 120;
		// A superseded entry still used in the last frames waits: another viewport may trace it in this frame, or the
		// cut-out come back to it (_omm_entry() makes it current again).
		const bool superseded = E.value.superseded && current_frame - E.value.last_used_frame > 2;
		if (p_all || superseded || current_frame - E.value.last_used_frame > entry_ttl) {
			_omm_free_entry(E.value);
			expired.push_back(E.key);
		}
	}
	for (const RTOmmKey &key : expired) {
		omm_entries.erase(key);
		RTOmmKey slot = key;
		slot.surface_counter = 0;
		slot.alpha_key = 0;
		const RTOmmKey *current = omm_current_keys.getptr(slot);
		if (current && *current == key) {
			omm_current_keys.erase(slot);
		}
	}
	if (p_all) {
		omm_bake_queue.clear();
		omm_estimates_pending.clear();
		if (omm_job_buffer.is_valid()) {
			RD::get_singleton()->free_rid(omm_job_buffer);
			omm_job_buffer = RID();
			omm_job_capacity = 0;
		}
	}
}

Error RenderRaytracing::_displace_merged_multimeshes() {
	if (mm_displace_requests.is_empty()) {
		return OK;
	}
	SceneShaderRaytracing *rt_shader = SceneShaderRaytracing::get_singleton();
	RendererRD::MeshStorage *mesh_storage = RendererRD::MeshStorage::get_singleton();
	RD *rd = RD::get_singleton();

	// The instance records already reference the previous and rest positions this pass writes.
	// On failure do not trace them. Start from a fresh merge next time, even after a partial pass.
	auto retry_next_frame = [&]() {
		for (const MMDisplaceRequest &request : mm_displace_requests) {
			if (RTMergedMMEntry *entry = merged_mm_pool.get_or_null(request.entry)) {
				entry->displaced = false;
				entry->displaced_this_frame = false;
				entry->blas_built_once = false;
			}
		}
		return ERR_CANT_CREATE;
	};

	struct Job {
		const MMDisplaceRequest *request = nullptr;
		RID shader;
		RID pipeline;
		RID material_buffer;
	};
	LocalVector<Job> jobs;
	LocalVector<RT_DisplaceJob> job_data;
	for (const MMDisplaceRequest &request : mm_displace_requests) {
		RID program_shader;
		const RID pipeline = rt_shader->get_displace_pipeline(request.mat_data->rt_sbt_offset, program_shader);
		if (!pipeline.is_valid()) {
			return retry_next_frame();
		}
		const uint64_t format = mesh_storage->mesh_surface_get_format(request.mesh_surface);

		RT_DisplaceJob data = {};
		RTSurfaceData source;
		RID vertex_buffer, attribute_buffer;
		_fill_surface_geometry_data(request.mesh_surface, false, &source, &vertex_buffer, &attribute_buffer);
		data.geometry = source.geometry;
		if (vertex_buffer.is_valid()) {
			data.geometry.vertex_buffer_address = _buffer_address(vertex_buffer);
		}
		if (attribute_buffer.is_valid()) {
			data.geometry.attribute_buffer_address = _buffer_address(attribute_buffer);
		}
		RendererRD::MaterialStorage::store_transform(request.transform, data.model_matrix);
		RendererRD::MaterialStorage::store_transform(request.transform.affine_inverse(), data.inv_model_matrix);
		RendererRD::MaterialStorage::store_transform(request.prev_transform, data.prev_model_matrix);
		RendererRD::MaterialStorage::store_transform(request.prev_transform.affine_inverse(), data.prev_inv_model_matrix);
		_set_displace_previous_frame(data, displace_previous_camera, displace_previous_time, displace_previous_prev_time);
		data.material_address = request.mat_data->data.uniform_address;
		data.tbn_words = (format & RSE::ARRAY_FORMAT_NORMAL) ? ((format & RSE::ARRAY_FORMAT_TANGENT) ? 2 : 1) : 0;
		data.instance_uniforms_ofs = request.instance_uniforms_ofs;
		data.mm_instance_count = request.mm_count;
		data.mm_vertex_count = request.vertex_count;
		data.mm_stride = request.mm_stride;
		data.mm_offset = request.mm_offset;
		data.mm_prev_offset = request.mm_prev_offset;
		data.mm_use_remap = request.remap_buffer.is_valid() ? 1 : 0;
		data.mm_color_offset = request.mm_color_offset;
		data.mm_custom_offset = request.mm_custom_offset;
		data.mm_rest_offset = request.rest_offset;
		job_data.push_back(data);

		mat_ubo_pool_ensure_initialized();
		Job job;
		job.request = &request;
		job.shader = program_shader;
		job.pipeline = pipeline;
		job.material_buffer = request.mat_data->uniform_buffer.is_valid() ? request.mat_data->uniform_buffer : mat_ubo_pool_buffer;
		jobs.push_back(job);
	}
	const RID bindless_set = bindless_block->get_secondary_uniform_set(jobs[0].shader, 1);
	const RID bindless_array_set = bindless_array_block->get_secondary_uniform_set(jobs[0].shader, 2);
	if (!bindless_set.is_valid() || !bindless_array_set.is_valid()) {
		ERR_FAIL_V_MSG(retry_next_frame(), "RT: no bindless tables for the MultiMesh displacement.");
	}

	if (!mm_displace_job_buffer.is_valid() || mm_displace_job_capacity < job_data.size()) {
		if (mm_displace_job_buffer.is_valid()) {
			rd->free_rid(mm_displace_job_buffer);
		}
		mm_displace_job_capacity = Math::next_power_of_2(job_data.size());
		mm_displace_job_buffer = rd->storage_buffer_create(mm_displace_job_capacity * sizeof(RT_DisplaceJob));
		if (!mm_displace_job_buffer.is_valid()) {
			ERR_FAIL_V_MSG(retry_next_frame(), "RT: no buffer for the MultiMesh displacement.");
		}
		rd->set_resource_name(mm_displace_job_buffer, "RT MultiMesh displace jobs");
	}
	if (rd->buffer_update(mm_displace_job_buffer, 0, job_data.size() * sizeof(RT_DisplaceJob), job_data.ptr()) != OK) {
		ERR_FAIL_V_MSG(retry_next_frame(), "RT: the MultiMesh displacement's jobs could not be uploaded.");
	}
	const LocalVector<RD::Uniform> frame_uniforms = _displace_frame_uniforms(mm_displace_job_buffer);

	rd->draw_command_begin_label("RT Displace MultiMeshes");
	RD::ComputeListID compute_list = rd->compute_list_begin();
	RID bound_pipeline;
	for (uint32_t i = 0; i < jobs.size(); i++) {
		const Job &job = jobs[i];
		const MMDisplaceRequest &request = *job.request;

		// The displaced positions replace the merged ones, which the BLAS build reads next. A merged MultiMesh folds removed
		// points onto the origin, it needs no guard.
		const RID buffers[9] = {
			request.merged_vtx_buffer,
			job.material_buffer,
			request.mm_gpu_buffer,
			request.remap_buffer.is_valid() ? request.remap_buffer : lod_view_dummy_buffer,
			request.merged_prev_buffer,
			lod_view_dummy_buffer,
			displace_dummy_buffer,
			lod_view_dummy_buffer,
			lod_view_dummy_buffer,
		};
		// Cached, as _displace_surfaces()'s: the same buffers every frame for a merged MultiMesh.
		RTMergedMMEntry *entry = merged_mm_pool.get_or_null(request.entry);
		RID unkept_set;
		RID unkept_key[10];
		const RID job_set = _displace_job_uniform_set(entry ? entry->displace_set : unkept_set, entry ? entry->displace_set_key : unkept_key, job.shader, buffers);
		if (!job_set.is_valid() || !_rt_bind_job_pipeline(compute_list, job.pipeline, job.shader, frame_uniforms, bindless_set, bindless_array_set, bound_pipeline)) {
			rd->compute_list_end();
			rd->draw_command_end_label();
			return retry_next_frame();
		}
		rd->compute_list_bind_uniform_set(compute_list, job_set, 3);

		const uint32_t push_constant[4] = { i, 0, 0, 0 };
		rd->compute_list_set_push_constant(compute_list, push_constant, sizeof(push_constant));
		_rt_dispatch_linear(rd, compute_list, request.mm_count * request.vertex_count);
	}
	rd->compute_list_end();
	rd->draw_command_end_label();
	return OK;
}

// ---------------------------------------------------------------------------
// Procedural geometry processing
// ---------------------------------------------------------------------------

Error RenderRaytracing::update_procedural_blas(RTProceduralState *p_state, LocalVector<RID> &r_dirty_blas_list) {
	// Pack AABB data into a byte buffer.
	Vector<uint8_t> aabb_bytes;
	uint32_t aabb_count = 1;

	if (p_state->aabb_data.size() >= 6 && (p_state->aabb_data.size() % 6) == 0) {
		aabb_count = p_state->aabb_data.size() / 6;
		aabb_bytes.resize(p_state->aabb_data.size() * sizeof(float));
		memcpy(aabb_bytes.ptrw(), p_state->aabb_data.ptr(), aabb_bytes.size());
	} else {
		const AABB &a = p_state->culling_aabb;
		float single[6] = {
			(float)a.position.x, (float)a.position.y, (float)a.position.z,
			(float)(a.position.x + a.size.x), (float)(a.position.y + a.size.y), (float)(a.position.z + a.size.z)
		};
		aabb_bytes.resize(sizeof(single));
		memcpy(aabb_bytes.ptrw(), single, sizeof(single));
	}

	uint32_t required_bytes = aabb_bytes.size();
	bool needs_new_blas = false;

	// Grow-only: only recreate the buffer when capacity is exceeded or count changed.
	if (!p_state->gpu_buffer.is_valid() || required_bytes > p_state->gpu_buffer_capacity || aabb_count != p_state->aabb_count) {
		if (p_state->blas.is_valid()) {
			RD::get_singleton()->free_rid(p_state->blas);
			p_state->blas = RID();
		}
		if (p_state->gpu_buffer.is_valid()) {
			RD::get_singleton()->free_rid(p_state->gpu_buffer);
		}
		p_state->gpu_buffer = RD::get_singleton()->storage_buffer_create(required_bytes, aabb_bytes,
				0, RD::BUFFER_CREATION_DEVICE_ADDRESS_BIT | RD::BUFFER_CREATION_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT);
		p_state->gpu_buffer_capacity = required_bytes;
		p_state->aabb_count = aabb_count;
		needs_new_blas = true;
	} else {
		// Buffer is large enough -- just update contents.
		const Error err = RD::get_singleton()->buffer_update(p_state->gpu_buffer, 0, required_bytes, aabb_bytes.ptr());
		ERR_FAIL_COND_V_MSG(err != OK, err, "RT: the procedural geometry's AABBs could not be uploaded."); // Its BLAS keeps the previous ones.
		needs_new_blas = !p_state->blas.is_valid();
	}

	if (needs_new_blas) {
		ERR_FAIL_COND_V(!p_state->gpu_buffer.is_valid(), ERR_CANT_CREATE);

		RD::AccelerationStructureGeometry geom;
		geom.type = RD::AccelerationStructureGeometry::TYPE_AABBS;
		geom.geometry.aabbs.buffer = p_state->gpu_buffer;
		geom.geometry.aabbs.count = aabb_count;
		geom.geometry.aabbs.stride = 24; // VkAabbPositionsKHR: two float3 (min, max).
		p_state->blas = RD::get_singleton()->blas_create({ &geom, 1 }, RD::ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT);
	}

	// BDA for shader access.
	if (p_state->expose_bounds && p_state->gpu_buffer.is_valid()) {
		p_state->gpu_buffer_address = _buffer_address(p_state->gpu_buffer);
	} else {
		p_state->gpu_buffer_address = 0;
	}

	if (p_state->blas.is_valid()) {
		r_dirty_blas_list.push_back(p_state->blas);
	}
	return OK;
}

// ---------------------------------------------------------------------------
// Material processing
// ---------------------------------------------------------------------------

// A surface whose shape comes from its shader's alpha (raster's flags): no stand-in material may trace it.
static bool _shader_cuts_out(const SceneShaderForwardClustered::ShaderData *p_shader) {
	return p_shader && (p_shader->uses_alpha || p_shader->uses_blend_alpha || p_shader->uses_alpha_clip || p_shader->uses_alpha_antialiasing || p_shader->uses_discard);
}

// A material whose custom shader no hit group can run is traced with hit group 0, the default material
// (SceneShaderRaytracing::_register_slot()), as the usual error fallback; not where hit group 0 would draw the wrong
// shape: a cut-out (a quad of foliage traced whole) or a surface vertex() places by its camera matrices (a custom
// billboard), as _compiling_material_fallback() leaves them out while they compile. The front layer leaves such a
// transparent surface out too (build_tlas()).
static bool _failed_shader_shapes(const SceneShaderForwardClustered::ShaderData *p_shader) {
	return _shader_cuts_out(p_shader) || (p_shader && p_shader->writes_modelview_or_projection);
}

static bool _failed_shader_left_out(const RTMaterialData *p_mat_data, const SceneShaderForwardClustered::ShaderData *p_shader) {
	return p_mat_data->shader_failed && _failed_shader_shapes(p_shader);
}

// The same default material for a hit group that failed to compile for this variant (its shader preprocessed, so the
// material was built for its slot): the material's BaseMaterial3D-named parameters, read by process_material() whatever
// the shader, on hit group 0. Returns nullptr where the default would draw the wrong shape. build_tlas() is single
// threaded and copies the data it returns before the next call.
static RTMaterialData *_failed_hit_group_material(const RTMaterialData *p_mat_data, const SceneShaderForwardClustered::ShaderData *p_shader) {
	if (_failed_shader_shapes(p_shader)) {
		return nullptr;
	}
	static RTMaterialData s_failed_mat;
	s_failed_mat.data = p_mat_data->data;
	s_failed_mat.data.uniform_address = 0;
	s_failed_mat.rt_sbt_offset = 0;
	s_failed_mat.is_custom_shader = true;
	s_failed_mat.shader_failed = true;
	return &s_failed_mat;
}

RTMaterialData *RenderRaytracing::_compiling_material_fallback(const RTMaterialData *p_mat_data, bool p_cut_out) {
	// A neutral standard material, so the ground and the walls do not vanish for the seconds a new pipeline takes to
	// compile (a pipeline cache miss: a new shader or engine version). Cut-out and billboard materials wait: their shape
	// comes from their shader, a gray card would be worse than nothing.
	if (p_cut_out) {
		return nullptr;
	}
	const SceneShaderRaytracing::CustomShaderEntry *entry = SceneShaderRaytracing::get_singleton()->get_custom_shader_entry(p_mat_data->rt_sbt_offset);
	if (!entry || entry->writes_modelview || entry->uses_alpha_clip || entry->alpha_texture_buffer_offset != UINT32_MAX) {
		return nullptr;
	}
	static RTMaterialData s_compiling_mat;
	static bool s_compiling_mat_initialized = false;
	if (!s_compiling_mat_initialized) {
		s_compiling_mat = *process_material(RID(), 0);
		for (int i = 0; i < 3; i++) {
			s_compiling_mat.data.albedo_color[i] = 0.3f;
		}
		s_compiling_mat_initialized = true;
	}
	return &s_compiling_mat;
}

bool RenderRaytracing::is_base_material(RID p_material, const Variant &p_albedo) {
	// BaseMaterial3D's shaders are evaluated from their parameters (hit group 0); any other shader runs its own code, even
	// when it names its uniforms as BaseMaterial3D does. A Shader resource converted from a StandardMaterial3D keeps the
	// generated header, often with an edited vertex(): only the generated shaders have no resource path.
	RendererRD::MaterialStorage *material_storage = RendererRD::MaterialStorage::get_singleton();
	if (p_albedo.get_type() != Variant::COLOR || !material_storage->material_get_shader_path_hint(p_material).is_empty()) {
		return false;
	}
	const String code = material_storage->material_get_shader_code_rt(p_material);
	if (!code.begins_with("// NOTE: Shader automatically converted from ")) {
		return false;
	}
	// Hit group 0, its any-hit and its opacity micromap bake sample with mipmaps, linear and repeated (SAMPLER_LINEAR_WITH_MIPMAPS_REPEAT
	// or its anisotropic kind). BaseMaterial3D gives all its textures one filter and repeat mode, hints of its uniforms: the other ones
	// take the hit group of its code, whose samplers the shader compiler chooses as raster's. A sampler chosen among 12 at each of hit
	// group 0's reads would weigh on every material instead.
	static const char *albedo_uniform = "uniform sampler2D texture_albedo : source_color, ";
	const int uniform_at = code.find(albedo_uniform);
	if (uniform_at < 0) {
		return true;
	}
	const int hints_at = uniform_at + int(strlen(albedo_uniform));
	const String hints = code.substr(hints_at, code.find_char(';', hints_at) - hints_at);
	if (!hints.begins_with("filter_linear_mipmap")) {
		return false;
	}
	const Variant state_var = material_storage->material_get_param(p_material, RTBaseMaterialState::PARAM_NAME);
	if (state_var.get_type() != Variant::INT) {
		// The material a Sprite3D or a Label3D makes itself asks for no repeat exactly where its coordinates stay in [0, 1]: not worth a
		// hit group.
		return true;
	}
	if (!hints.ends_with("repeat_enable")) {
		return false;
	}
	// emission_indirect_energy weighs the material's own emission after the path's first diffuse bounce, not the decals' on it: only the hit
	// group can tell them apart, and hit group 0 must not read the path's bounces (PT-VK-SER-HG0-PAYLOAD-READ-WA.md).
	if (RTBaseMaterialState::decode(state_var).emission) {
		const Variant indirect = material_storage->material_get_param(p_material, "emission_indirect_energy");
		return indirect.get_type() != Variant::FLOAT || Math::is_equal_approx(float(indirect), 1.0f);
	}
	return true;
}

void RenderRaytracing::precache_hit_groups(const LocalVector<RID> &p_materials) {
	// Registering a material's shader queues its hit group for the next pipeline build (SceneShaderRaytracing): the
	// build process_material() starts when the TLAS first meets it, a few seconds of a cut-out left out of the scene.
	// The programs its surfaces need when they first appear are started too (displacement, opacity micromap bake), so
	// that their first frame does not stall on compiling them; BaseMaterial3D's bake program once.
	RendererRD::MaterialStorage *material_storage = RendererRD::MaterialStorage::get_singleton();
	SceneShaderRaytracing *rt_shader = SceneShaderRaytracing::get_singleton();
	rt_shader->precompile_slot_programs(0, _omm_enabled());
	HashSet<RID> seen;
	for (const RID &material : p_materials) {
		if (seen.has(material)) {
			continue;
		}
		seen.insert(material);
		// Freed since its surface was built.
		if (!material_storage->owns_material(material) || is_base_material(material, material_storage->material_get_param(material, "albedo"))) {
			continue;
		}
		const uint32_t slot = rt_shader->register_custom_shader(material_storage->material_get_shader_id(material), material);
		if (slot != 0) {
			rt_shader->precompile_slot_programs(slot, _omm_enabled());
		}
	}
}

static_assert(int(RT_MAT_DIFFUSE_LAMBERT) == int(SceneShaderForwardClustered::ShaderData::DIFFUSE_LAMBERT) &&
				int(RT_MAT_DIFFUSE_BURLEY) == int(SceneShaderForwardClustered::ShaderData::DIFFUSE_BURLEY) &&
				int(RT_MAT_DIFFUSE_LAMBERT_WRAP) == int(SceneShaderForwardClustered::ShaderData::DIFFUSE_LAMBERT_WRAP) &&
				int(RT_MAT_DIFFUSE_TOON) == int(SceneShaderForwardClustered::ShaderData::DIFFUSE_TOON),
		"RT diffuse modes must match ShaderData::DiffuseMode.");
static_assert(int(RT_MAT_SPECULAR_SCHLICK_GGX) == int(SceneShaderForwardClustered::ShaderData::SPECULAR_SCHLICK_GGX) &&
				int(RT_MAT_SPECULAR_TOON) == int(SceneShaderForwardClustered::ShaderData::SPECULAR_TOON) &&
				int(RT_MAT_SPECULAR_DISABLED) == int(SceneShaderForwardClustered::ShaderData::SPECULAR_DISABLED),
		"RT specular modes must match ShaderData::SpecularMode.");

const RenderRaytracing::BaseCodeFeatures &RenderRaytracing::_get_base_code_features(RID p_material) {
	RendererRD::MaterialStorage *material_storage = RendererRD::MaterialStorage::get_singleton();
	const uint64_t hash_a = material_storage->material_get_shader_code_rt_hash(p_material);
	const uint64_t hash_b = material_storage->material_get_shader_code_rt_hash_b(p_material);
	HashMap<uint64_t, BaseCodeFeatures>::Iterator it = base_code_features.find(hash_a);
	if (it != base_code_features.end() && it->value.hash_b == hash_b) {
		return it->value;
	}

	// The texts BaseMaterial3D::_update_shader() writes for each switch.
	const String code = material_storage->material_get_shader_code_rt(p_material);
	BaseCodeFeatures features;
	features.hash_b = hash_b;
	if (code.contains(", unshaded")) {
		features.flags |= BASE_CODE_UNSHADED;
	}
	if (code.contains("AO = dot(texture(texture_ambient_occlusion, base_uv)") || code.contains("AO = dot(triplanar_texture(texture_ambient_occlusion, uv1_power_normal")) {
		features.flags |= BASE_CODE_AO_TEXTURE;
	} else if (code.contains("AO = orm_tex.r;")) {
		features.flags |= BASE_CODE_AO_ORM;
	}
	if (code.contains(", filter_linear_mipmap_anisotropic")) {
		features.flags |= BASE_CODE_ANISOTROPIC_FILTER;
	}
	if (code.contains("// Vertex Color Use as Albedo: Enabled")) {
		features.flags |= BASE_CODE_VERTEX_COLOR_ALBEDO;
		if (code.contains("// Vertex Color is sRGB: Enabled")) {
			features.flags |= BASE_CODE_VERTEX_COLOR_SRGB;
		}
	}
	if (code.contains(", specular_disabled")) {
		features.flags |= BASE_CODE_SPECULAR_DISABLED;
	}
	if (code.contains("BACKLIGHT = (backlight.rgb")) {
		features.flags |= BASE_CODE_BACKLIGHT;
	}
	if (code.contains("ALPHA_SCISSOR_THRESHOLD = alpha_scissor_threshold;")) {
		features.flags |= BASE_CODE_ALPHA_SCISSOR;
	} else if (code.contains("ALPHA_HASH_SCALE = alpha_hash_scale;")) {
		features.flags |= BASE_CODE_ALPHA_HASH;
	}
	if (code.contains("varying vec3 uv1_triplanar_pos;")) {
		features.flags |= BASE_CODE_UV1_TRIPLANAR;
		if (code.contains("uv1_triplanar_pos = (MODEL_MATRIX * vec4(VERTEX, 1.0)).xyz")) {
			features.flags |= BASE_CODE_UV1_WORLD_TRIPLANAR;
		}
	}
	// The roughness texture's channel is a constant of the generated code, not a parameter.
	features.roughness_channel = RT_TEXTURE_CHANNEL_RED;
	if (code.contains("vec4 roughness_texture_channel = vec4(0.0, 1.0, 0.0, 0.0);")) {
		features.roughness_channel = RT_TEXTURE_CHANNEL_GREEN;
	} else if (code.contains("vec4 roughness_texture_channel = vec4(0.0, 0.0, 1.0, 0.0);")) {
		features.roughness_channel = RT_TEXTURE_CHANNEL_BLUE;
	} else if (code.contains("vec4 roughness_texture_channel = vec4(0.0, 0.0, 0.0, 1.0);")) {
		features.roughness_channel = RT_TEXTURE_CHANNEL_ALPHA;
	} else if (code.contains("vec4 roughness_texture_channel = vec4(0.333333, 0.333333, 0.333333, 0.0);")) {
		features.roughness_channel = RT_TEXTURE_CHANNEL_GRAYSCALE;
	}
	return base_code_features.insert(hash_a, features)->value;
}

void RTMaterialData::update_omm_alpha_key() {
	// The hit group runs the cut-out's code (a slot per shader source, SceneShaderRaytracing::register_custom_shader()).
	uint64_t key = hash64_murmur3_64(rt_sbt_offset, omm_alpha_values_key);
	for (const InputTexture &texture : omm_alpha_textures) {
		key = hash64_murmur3_64(texture.rd_texture.get_id(), key);
		key = hash64_murmur3_64(texture.content_version, key);
	}
	omm_alpha_key = key;
}

void RTMaterialData::update_vertex_inputs_key() {
	// The displacement runs vertex()'s code (a slot per shader source).
	uint64_t key = hash64_murmur3_64(rt_sbt_offset, vertex_input_values_key);
	for (const InputTexture &texture : vertex_input_textures) {
		key = hash64_murmur3_64(texture.rd_texture.get_id(), key);
		key = hash64_murmur3_64(texture.content_version, key);
	}
	if (vertex_inputs_untracked) {
		key = hash64_murmur3_64(RSG::rasterizer->get_frame_number(), key);
	}
	vertex_inputs_key = key;
}

void RTMaterialData::update_content_versions() {
	const RendererRD::TextureStorage *texture_storage = RendererRD::TextureStorage::get_singleton();
	content_serial = texture_storage->texture_get_content_serial();
	auto read_versions = [texture_storage](LocalVector<InputTexture> &r_textures, bool &r_untracked) -> bool {
		bool changed = false;
		r_untracked = false;
		for (InputTexture &input : r_textures) {
			uint64_t version = 0;
			if (input.texture.is_valid() && !texture_storage->texture_get_content_version(input.texture, version)) {
				r_untracked = true;
			}
			changed = changed || version != input.content_version;
			input.content_version = version;
		}
		return changed;
	};
	if (read_versions(omm_alpha_textures, omm_alpha_untracked)) {
		update_omm_alpha_key();
	}
	// Every frame anyway while untracked (process_material()).
	if (read_versions(vertex_input_textures, vertex_inputs_untracked) || vertex_inputs_untracked) {
		update_vertex_inputs_key();
	}
}

RTMaterialData *RenderRaytracing::process_material(RID p_material_rid, uint16_t p_material_invalidation_counter) {
	// Static default material for invalid/null materials
	static RTMaterialData s_default_mat;
	static bool s_default_mat_initialized = false;
	if (!s_default_mat_initialized) {
		s_default_mat.data.albedo_color[0] = 1.0f;
		s_default_mat.data.albedo_color[1] = 1.0f;
		s_default_mat.data.albedo_color[2] = 1.0f;
		s_default_mat.data.albedo_color[3] = 1.0f;
		s_default_mat.data.emission_color[0] = 0.0f;
		s_default_mat.data.emission_color[1] = 0.0f;
		s_default_mat.data.emission_color[2] = 0.0f;
		s_default_mat.data.emission_strength = 0.0f;
		s_default_mat.data.roughness = 1.0f;
		s_default_mat.data.specular = 0.5f;
		s_default_mat.data.uv1_scale[0] = 1.0f;
		s_default_mat.data.uv1_scale[1] = 1.0f;
		s_default_mat.data.uv1_offset[0] = 0.0f;
		s_default_mat.data.uv1_offset[1] = 0.0f;
		s_default_mat_initialized = true;
	}

	if (!p_material_rid.is_valid()) {
		return &s_default_mat;
	}

	// Cache lookup
	uint32_t mat_idx = get_rid_index(p_material_rid);
	uint32_t mat_version = get_rid_version(p_material_rid);
	RTMaterialCacheEntry *entry = get_material_cache_entry(mat_idx);

	uint32_t current_frame = RSG::rasterizer->get_frame_number();
	bool needs_refresh = !entry->ptr ||
			entry->cached_rid_version != mat_version ||
			entry->cached_counter != p_material_invalidation_counter;
	// Checked already this frame (a material is shared by many surfaces: ~5000 calls a frame for a few hundred materials
	// in godot3d's village). Nothing the checks below look at changes during a frame's builds.
	if (!needs_refresh && entry->checked_frame == current_frame) {
		return entry->ptr;
	}
	// A texture of the material was destroyed. Texture streaming replaces a texture's RD texture at each mip change
	// (TextureStorage::texture_replace_compatible()): RD::texture_replace_rid() patched the bindless sets, so the slot is
	// forwarded to the replacement and the material kept (Unreal's streamed textures keep their bindless handle the same
	// way). Any other destruction (a resource reload): BindlessBlock::_scrub_dead_textures() frees the slot and gives it to
	// the next texture added, so the material would sample another one (a normal map as albedo): rebuilt now, before this
	// frame's table; the material's invalidation counter is not enough, it advances only when the material's raster
	// uniform set dies. Either way the material's counter is advanced, so that the caches keyed by it evaluate it again; the
	// entry is cached with the new value. The opacity micromaps and the displaced geometry are keyed by the RD textures
	// their cut-out and vertex() read (omm_alpha_key, vertex_inputs_key): a replaced one bakes or evaluates them again from
	// the new resident level.
	if (!needs_refresh) {
		RendererRD::TextureStorage *texture_storage_rd = RendererRD::TextureStorage::get_singleton();
		bool textures_replaced = false;
		bool alpha_replaced = false;
		bool vertex_replaced = false;
		for (RTMaterialData::BindlessTexture &bindless : entry->ptr->bindless_textures) {
			if (RD::get_singleton()->texture_is_valid(bindless.texture)) {
				continue;
			}
			// Every dead texture is forwarded before a rebuild, which then finds the replacements in their slots.
			const RID replacement = texture_storage_rd->texture_rd_get_replacement(bindless.texture);
			if (replacement.is_valid()) {
				bindless.table->forward_texture(bindless.texture, replacement);
			}
			if (replacement.is_null() || bindless.table->get_texture(bindless.index) != replacement) {
				needs_refresh = true;
				continue;
			}
			for (RTMaterialData::InputTexture &alpha_texture : entry->ptr->omm_alpha_textures) {
				if (alpha_texture.rd_texture == bindless.texture) {
					alpha_texture.rd_texture = replacement;
					alpha_replaced = true;
				}
			}
			for (RTMaterialData::InputTexture &vertex_texture : entry->ptr->vertex_input_textures) {
				if (vertex_texture.rd_texture == bindless.texture) {
					vertex_texture.rd_texture = replacement;
					vertex_replaced = true;
				}
			}
			bindless.texture = replacement;
			textures_replaced = true;
		}
		if (needs_refresh || textures_replaced) {
			(needs_refresh ? materials_rebuilt_dead_texture : materials_textures_forwarded)++;
			RendererRD::MaterialStorage *material_storage_rd = RendererRD::MaterialStorage::get_singleton();
			material_storage_rd->material_rt_invalidate(p_material_rid);
			p_material_invalidation_counter = material_storage_rd->material_get_rt_invalidation_counter(p_material_rid);
			if (!needs_refresh) {
				entry->cached_counter = p_material_invalidation_counter;
				if (alpha_replaced) {
					entry->ptr->update_omm_alpha_key();
				}
				if (vertex_replaced) {
					entry->ptr->update_vertex_inputs_key();
				}
			}
		}
	}
	// A texture's data updated in place (ImageTexture.update(): the same RD texture): the micromaps and the displaced
	// geometry keyed by its content version are made again. Read only when some texture's data changed since.
	if (!needs_refresh && (entry->ptr->content_serial != RendererRD::TextureStorage::get_singleton()->texture_get_content_serial() || entry->ptr->vertex_inputs_untracked)) {
		entry->ptr->update_content_versions();
	}

	if (!needs_refresh) {
		entry->last_used_frame = current_frame;
		if (entry->ptr->is_custom_shader) {
			uint32_t shader_id = RendererRD::MaterialStorage::get_singleton()->material_get_shader_id(p_material_rid);
			uint32_t old_sbt = entry->ptr->rt_sbt_offset;
			uint32_t new_sbt = SceneShaderRaytracing::get_singleton()->register_custom_shader(shader_id, p_material_rid, &entry->ptr->shader_failed);
			entry->ptr->rt_sbt_offset = new_sbt;
			// HG slot change invalidates cached UBO layout / BDA.
			if (old_sbt != new_sbt) {
				needs_refresh = true;
			}
		}
		if (!needs_refresh) {
			entry->checked_frame = current_frame;
			return entry->ptr;
		}
	}

	// Cache miss - need to rebuild material
	if (!entry->ptr) {
		entry->ptr = memnew(RTMaterialData);
	}

	RTMaterialData *mat_data = entry->ptr;
	RT_MaterialData &mat = mat_data->data;

	// Every texture the material puts in a bindless table, checked by the cache hit above.
	mat_data->bindless_textures.clear();
	// Only valid ones: a texture already dead here is replaced by the default one, and recorded it would rebuild the
	// material (and its micromaps) every frame.
	auto bindless_add = [mat_data](BindlessBlock *p_table, RID p_texture) -> uint32_t {
		const uint32_t index = p_table->add_texture(p_texture);
		if (p_texture.is_valid() && RD::get_singleton()->texture_is_valid(p_texture)) {
			mat_data->bindless_textures.push_back({ p_table, p_texture, index });
		}
		return index;
	};
	// What the cut-out reads (RTMaterialData::omm_alpha_key): its values hashed as they are filled in, its textures listed.
	uint64_t alpha_key = 0;
	auto alpha_key_add = [&alpha_key](uint64_t p_value) {
		alpha_key = hash64_murmur3_64(p_value, alpha_key);
	};
	mat_data->omm_alpha_textures.clear();
	auto alpha_texture_add = [mat_data](RID p_rd_texture, RID p_texture) {
		mat_data->omm_alpha_textures.push_back({ p_rd_texture, p_texture });
	};
	// What vertex() reads (RTMaterialData::vertex_inputs_key), the same way.
	uint64_t vertex_values_key = 0;
	bool uniforms_uploaded = true;
	mat_data->vertex_input_textures.clear();

	// Initialize defaults
	mat.albedo_color[0] = 1.0f;
	mat.albedo_color[1] = 1.0f;
	mat.albedo_color[2] = 1.0f;
	mat.albedo_color[3] = 1.0f;
	mat.emission_color[0] = 0.0f;
	mat.emission_color[1] = 0.0f;
	mat.emission_color[2] = 0.0f;
	mat.emission_strength = 0.0f;
	mat.metallic = 0.0f;
	mat.roughness = 1.0f;
	mat.specular = 0.5f;
	mat.flags = 0;
	mat.alpha_threshold = 0.5f;
	mat.albedo_texture_idx = 0;
	mat.normal_texture_idx = 0;
	mat.orm_texture_idx = 0;
	mat.emission_texture_idx = 0;
	mat.uv1_scale[0] = 1.0f;
	mat.uv1_scale[1] = 1.0f;
	mat.uv1_offset[0] = 0.0f;
	mat.uv1_offset[1] = 0.0f;
	mat.uv1_scale_z = 1.0f;
	mat.uv1_offset_z = 0.0f;
	mat.uv1_blend_sharpness = 1.0f;
	mat.normal_map_depth = 1.0f;
	mat.uniform_address = 0;
	mat.backlight[0] = 0.0f;
	mat.backlight[1] = 0.0f;
	mat.backlight[2] = 0.0f;
	mat.backlight_texture_idx = 0;
	mat.ao_texture_idx = 0;
	mat.ao_channel = 0;
	mat.ao_light_affect = 0.0f;
	mat.metallic_texture_idx = 0;

	RendererRD::MaterialStorage *material_storage = RendererRD::MaterialStorage::get_singleton();
	RendererRD::TextureStorage *texture_storage = RendererRD::TextureStorage::get_singleton();

	// The diffuse and specular modes raster shades the material with (its render modes, force_lambert_over_burley applied),
	// BaseMaterial3D's generated shader and any other spatial shader alike, for the rendering/pathtracing/raster_brdf variant
	// (NVIDIA's _rt_surface_mat_flags(), 49a825dc52 render_raytracing.cpp:3975-3991). Written whatever the setting: the
	// other variants read none of these bits.
	const SceneShaderForwardClustered::MaterialData *forward_material = static_cast<const SceneShaderForwardClustered::MaterialData *>(material_storage->material_get_data(p_material_rid, RendererRD::MaterialStorage::SHADER_TYPE_3D));
	if (forward_material && forward_material->shader_data) {
		mat.flags |= rt_material_shading_mode_flags(forward_material->shader_data->diffuse_mode, forward_material->shader_data->specular_mode);
		if (forward_material->shader_data->fog_disabled) {
			mat.flags |= RT_MAT_FLAG_FOG_DISABLED;
		}
	}

	// Helper lambda to get texture from material parameter
	// p_srgb should be true for color textures (albedo, emission) that need sRGB->linear conversion
	auto get_material_texture = [&](const StringName &p_param, bool p_srgb = false) -> RID {
		Variant tex_var = material_storage->material_get_param(p_material_rid, p_param);
		if (tex_var.get_type() == Variant::OBJECT || tex_var.get_type() == Variant::RID) {
			RID tex_rid = tex_var;
			if (tex_rid.is_valid()) {
				return texture_storage->texture_get_rd_texture(tex_rid, p_srgb);
			}
		}
		return RID();
	};

	// Textures
	// Albedo is a color texture - needs sRGB->linear conversion
	RID albedo_rd = get_material_texture("texture_albedo", true);
	if (albedo_rd.is_valid()) {
		mat.albedo_texture_idx = bindless_add(bindless_block, albedo_rd);
	}

	RID normal_rd = get_material_texture("texture_normal");
	if (normal_rd.is_valid()) {
		mat.normal_texture_idx = bindless_add(bindless_block, normal_rd);
		mat.flags |= RT_MAT_FLAG_HAS_NORMAL_MAP;

		Variant normal_scale_var = material_storage->material_get_param(p_material_rid, "normal_scale");
		if (normal_scale_var.get_type() == Variant::FLOAT) {
			mat.normal_map_depth = normal_scale_var;
		}
	}

	// Roughness and metallic as BaseMaterial3D reads them: the ORM texture's green and blue channels, or the roughness
	// and metallic textures, each in the channel the material picks (white where a texture is not set, as the defaults
	// of their hints). orm_texture_idx holds the roughness texture then.
	RID orm_rd = get_material_texture("texture_orm");
	if (orm_rd.is_valid()) {
		mat.orm_texture_idx = bindless_add(bindless_block, orm_rd);
		mat.metallic_texture_idx = mat.orm_texture_idx;
		mat.flags |= (RT_TEXTURE_CHANNEL_GREEN << RT_MAT_ROUGHNESS_CHANNEL_SHIFT) | (RT_TEXTURE_CHANNEL_BLUE << RT_MAT_METALLIC_CHANNEL_SHIFT);
	} else {
		RID roughness_rd = get_material_texture("texture_roughness");
		if (roughness_rd.is_valid()) {
			mat.orm_texture_idx = bindless_add(bindless_block, roughness_rd);
		}
		RID metallic_rd = get_material_texture("texture_metallic");
		if (metallic_rd.is_valid()) {
			mat.metallic_texture_idx = bindless_add(bindless_block, metallic_rd);
		}
		// The roughness channel is a constant of the generated code, the metallic one a parameter (a channel mask).
		const uint32_t roughness_channel = _get_base_code_features(p_material_rid).roughness_channel;
		uint32_t metallic_channel = RT_TEXTURE_CHANNEL_RED;
		const Variant metallic_channel_var = material_storage->material_get_param(p_material_rid, "metallic_texture_channel");
		Vector4 metallic_mask(1, 0, 0, 0);
		if (metallic_channel_var.get_type() == Variant::VECTOR4) {
			metallic_mask = metallic_channel_var;
		} else if (metallic_channel_var.get_type() == Variant::PLANE) {
			const Plane p = metallic_channel_var;
			metallic_mask = Vector4(p.normal.x, p.normal.y, p.normal.z, p.d);
		}
		if (metallic_mask.x > 0.0f && metallic_mask.x < 0.5f) {
			metallic_channel = RT_TEXTURE_CHANNEL_GRAYSCALE;
		} else if (metallic_mask.y > 0.5f) {
			metallic_channel = RT_TEXTURE_CHANNEL_GREEN;
		} else if (metallic_mask.z > 0.5f) {
			metallic_channel = RT_TEXTURE_CHANNEL_BLUE;
		} else if (metallic_mask.w > 0.5f) {
			metallic_channel = RT_TEXTURE_CHANNEL_ALPHA;
		}
		mat.flags |= (roughness_channel << RT_MAT_ROUGHNESS_CHANNEL_SHIFT) | (metallic_channel << RT_MAT_METALLIC_CHANNEL_SHIFT);
	}

	// Emission is a color texture - needs sRGB->linear conversion
	RID emission_rd = get_material_texture("texture_emission", true);
	if (emission_rd.is_valid()) {
		mat.emission_texture_idx = bindless_add(bindless_block, emission_rd);
		mat.flags |= RT_MAT_FLAG_HAS_EMISSION_TEX;
		// Set sensible defaults for emission when texture is present
		mat.emission_color[0] = 1.0f;
		mat.emission_color[1] = 1.0f;
		mat.emission_color[2] = 1.0f;
		mat.emission_strength = 1.0f;
	}

	// Material properties
	// Colors declared with source_color in Godot shaders are stored in sRGB;
	// material_get_param returns the raw sRGB value, so we convert to linear here.
	Variant albedo_var = material_storage->material_get_param(p_material_rid, "albedo");
	if (is_base_material(p_material_rid, albedo_var)) {
		Color c = ((Color)albedo_var).srgb_to_linear();
		mat.albedo_color[0] = c.r;
		mat.albedo_color[1] = c.g;
		mat.albedo_color[2] = c.b;
		mat.albedo_color[3] = c.a;
		mat_data->rt_sbt_offset = 0;
		mat_data->is_custom_shader = false;
		mat_data->shader_failed = false;
	} else {
		mat_data->is_custom_shader = true;
		uint32_t shader_id = material_storage->material_get_shader_id(p_material_rid);
		mat_data->rt_sbt_offset = SceneShaderRaytracing::get_singleton()->register_custom_shader(shader_id, p_material_rid, &mat_data->shader_failed);

		const SceneShaderRaytracing::CustomShaderEntry *cse =
				SceneShaderRaytracing::get_singleton()->get_custom_shader_entry(mat_data->rt_sbt_offset);
		if (cse && cse->uniform_total_size > 0) {
			Vector<uint8_t> ubo_data;
			ubo_data.resize(cse->uniform_total_size);
			memset(ubo_data.ptrw(), 0, cse->uniform_total_size);

			for (const KeyValue<StringName, ShaderLanguage::ShaderNode::Uniform> &kv : cse->uniforms) {
				const ShaderLanguage::ShaderNode::Uniform &u = kv.value;
				// Instance uniforms live in the global buffer (rt_instance_uniforms_ofs), not in the material's: as raster's
				// MaterialData::update_uniform_buffer(), skip them. Their order is left at 0, so packing one wrote over the
				// material's first uniform (godot3d's grass: rain_wetness's global index, which then read grass_lod_width).
				if (!SceneShaderRaytracing::is_material_buffer_uniform(u, cse->uniform_offsets)) {
					continue;
				}

				// A global's slot is its index (4 bytes): with its type's size, one laid out last was skipped and read index 0.
				const uint32_t offset = cse->uniform_offsets[u.order];
				if (offset + SceneShaderRaytracing::material_buffer_uniform_size(u) > cse->uniform_total_size) {
					continue;
				}

				uint8_t *dst = ubo_data.ptrw() + offset;

				if (u.scope == ShaderLanguage::ShaderNode::Uniform::SCOPE_GLOBAL) {
					int32_t idx = material_storage->global_shader_uniform_get_buffer_index(kv.key);
					uint32_t uidx = (idx >= 0) ? (uint32_t)idx : 0;
					memcpy(dst, &uidx, sizeof(uint32_t));
				} else {
					// As raster fills the material's uniform buffer (MaterialData::update_uniform_buffer()): a value of another
					// Variant type converted (an int for a float, a Vector2i for a vec2...), the default (identity matrices,
					// opaque black colors) when unset.
					Variant val = material_storage->material_get_param(p_material_rid, kv.key);
					RendererRD::MaterialStorage::fill_std140_uniform(u, val.get_type() == Variant::NIL ? nullptr : &val, dst, true);
					if (cse->alpha_uniforms.has(kv.key)) {
						// Its value as the bake reads it from this buffer.
						const uint32_t size = SceneShaderRaytracing::material_buffer_uniform_size(u);
						for (uint32_t b = 0; b + 4 <= size; b += 4) {
							uint32_t word;
							memcpy(&word, dst + b, 4);
							alpha_key_add(word);
						}
					}
					if (cse->vertex_material_uniforms.has(kv.key)) {
						// Its value as the displacement reads it from this buffer.
						const uint32_t size = SceneShaderRaytracing::material_buffer_uniform_size(u);
						for (uint32_t b = 0; b + 4 <= size; b += 4) {
							uint32_t word;
							memcpy(&word, dst + b, 4);
							vertex_values_key = hash64_murmur3_64(word, vertex_values_key);
						}
					}
				}
			}

			RendererRD::TextureStorage *ts = RendererRD::TextureStorage::get_singleton();
			// The textures the cut-out reads (rt_alpha_dependencies()): with exactly one 2D texture and no hint_alpha one,
			// that texture is the alpha the ray query alpha test samples (below).
			uint32_t alpha_texture_count = 0;
			uint32_t alpha_texture_idx = 0;
			for (int ti = 0; ti < cse->texture_uniforms.size(); ti++) {
				const SceneShaderRaytracing::TextureUniformInfo &tui = cse->texture_uniforms[ti];
				BindlessBlock *table = tui.is_array ? bindless_array_block : bindless_block;
				uint32_t bindless_idx = 0;
				RID bound_rd; // The RD texture the index names.
				RID bound_texture; // The texture it is the data of (none for a default texture).

				if (tui.is_global) {
					RID tex_rid = material_storage->global_shader_uniform_get_texture(tui.name);
					if (tex_rid.is_valid()) {
						RID rd_tex = ts->texture_get_rd_texture(tex_rid, tui.use_color);
						if (rd_tex.is_valid()) {
							bindless_idx = bindless_add(table, rd_tex);
							bound_rd = rd_tex;
							bound_texture = tex_rid;
						}
					}
				} else {
					Variant tex_var = material_storage->material_get_param(p_material_rid, tui.name);
					if (tex_var.get_type() == Variant::OBJECT || tex_var.get_type() == Variant::RID) {
						RID tex_rid = tex_var;
						if (tex_rid.is_valid()) {
							RID rd_tex = ts->texture_get_rd_texture(tex_rid, tui.use_color);
							if (rd_tex.is_valid()) {
								bindless_idx = bindless_add(table, rd_tex);
								bound_rd = rd_tex;
								bound_texture = tex_rid;
							}
						}
					}
				}

				if (bindless_idx == 0 && tui.hint != ShaderLanguage::ShaderNode::Uniform::HINT_NONE) {
					using Hint = ShaderLanguage::ShaderNode::Uniform::Hint;
					using DefaultTexture = RendererRD::TextureStorage::DefaultRDTexture;
					DefaultTexture default_type;
					switch (tui.hint) {
						case Hint::HINT_DEFAULT_BLACK:
							default_type = tui.is_array ? DefaultTexture::DEFAULT_RD_TEXTURE_2D_ARRAY_BLACK : DefaultTexture::DEFAULT_RD_TEXTURE_BLACK;
							break;
						case Hint::HINT_DEFAULT_TRANSPARENT:
							default_type = tui.is_array ? DefaultTexture::DEFAULT_RD_TEXTURE_2D_ARRAY_TRANSPARENT : DefaultTexture::DEFAULT_RD_TEXTURE_TRANSPARENT;
							break;
						case Hint::HINT_NORMAL:
							default_type = tui.is_array ? DefaultTexture::DEFAULT_RD_TEXTURE_2D_ARRAY_NORMAL : DefaultTexture::DEFAULT_RD_TEXTURE_NORMAL;
							break;
						case Hint::HINT_ANISOTROPY:
							default_type = tui.is_array ? DefaultTexture::DEFAULT_RD_TEXTURE_2D_ARRAY_WHITE : DefaultTexture::DEFAULT_RD_TEXTURE_ANISO;
							break;
						default:
							default_type = tui.is_array ? DefaultTexture::DEFAULT_RD_TEXTURE_2D_ARRAY_WHITE : DefaultTexture::DEFAULT_RD_TEXTURE_WHITE;
							break;
					}
					RID default_tex = ts->texture_rd_get_default(default_type);
					if (default_tex.is_valid()) {
						bindless_idx = bindless_add(table, default_tex);
						bound_rd = default_tex;
					}
				}
				if (cse->vertex_material_uniforms.has(tui.name)) {
					mat_data->vertex_input_textures.push_back({ bound_rd, bound_texture });
				}
				if (cse->alpha_uniforms.has(tui.name)) {
					// The texture itself, not its slot: texture streaming replaces a texture's RD texture at each mip change,
					// and the cut-out is baked again from the new level.
					alpha_texture_add(bound_rd, bound_texture);
					alpha_texture_count++;
					alpha_texture_idx = tui.is_array ? UINT32_MAX : bindless_idx;
				}

				if (tui.buffer_offset + 4 <= cse->uniform_total_size) {
					memcpy(ubo_data.ptrw() + tui.buffer_offset, &bindless_idx, 4);
				}
			}

			// If the shader declared hint_alpha, mirror that bindless index into
			// mat.albedo_texture_idx so ray_query_alpha_test() can sample it cheaply.
			if (cse->alpha_texture_buffer_offset != UINT32_MAX &&
					cse->alpha_texture_buffer_offset + 4 <= cse->uniform_total_size) {
				uint32_t alpha_idx = 0;
				memcpy(&alpha_idx, ubo_data.ptr() + cse->alpha_texture_buffer_offset, 4);
				mat.albedo_texture_idx = alpha_idx;
			} else if (cse->uses_alpha_clip && alpha_texture_count == 1 && alpha_texture_idx != UINT32_MAX) {
				// Otherwise, a cut-out that reads one 2D texture (godot3d's leaves: ALPHA = texture(albedo_texture, UV).a): that
				// texture, as hint_alpha would name it. Where the surface has no opacity micromap (one still baking, a LOD
				// switched to, a cut-out that cannot be baked), the ray queries' alpha test then follows its alpha instead of
				// the default white texture's, which shadowed with whole leaf cards. Its UV and threshold are the default
				// material's (UV, 0.5): what the cut-out does to them is the micromap's job.
				mat.albedo_texture_idx = alpha_texture_idx;
			}
			// An alpha hash (ALPHA_HASH_SCALE): the generic test draws its threshold per ray as well (rt_alpha_hash_kept()).
			if (cse->defines.contains("ALPHA_HASH_USED")) {
				mat.flags |= RT_MAT_FLAG_ALPHA_HASH;
			}

			// Try the suballoc pool first. Common materials (UBO <= slot size)
			// just buffer_update an existing slot - O(1), no driver allocation,
			// no per-frame storage_buffer_create cost.
			bool used_pool = false;
			if (cse->uniform_total_size <= MAT_UBO_POOL_SLOT_SIZE) {
				if (mat_data->uniform_pool_slot == UINT32_MAX) {
					mat_data->uniform_pool_slot = mat_ubo_pool_allocate();
				}
				if (mat_data->uniform_pool_slot != UINT32_MAX) {
					// Transitioning from a dedicated buffer back into the pool.
					if (mat_data->uniform_buffer.is_valid()) {
						mat_ubo_dedicated_buffers.erase(mat_data->uniform_buffer);
						RD::get_singleton()->free_rid(mat_data->uniform_buffer);
						mat_data->uniform_buffer = RID();
					}
					uniforms_uploaded = mat_ubo_pool_update(mat_data->uniform_pool_slot, ubo_data.ptr(), cse->uniform_total_size) == OK;
					mat.uniform_address = mat_ubo_pool_get_address(mat_data->uniform_pool_slot);
					used_pool = true;
				}
			}

			if (!used_pool) {
				// Oversized or pool exhausted: a buffer of the material's own, updated in place by the next rebuilds of the
				// same size. Recreating it on every rebuild allocated a buffer (and on D3D12 a GPU pointer descriptor) every
				// frame for a material changed every frame: Terrain3D's (36 KB of region maps) follows the camera.
				if (mat_data->uniform_pool_slot != UINT32_MAX) {
					mat_ubo_pool_release(mat_data->uniform_pool_slot);
					mat_data->uniform_pool_slot = UINT32_MAX;
				}
				if (mat_data->uniform_buffer.is_valid() && mat_data->uniform_buffer_size == cse->uniform_total_size) {
					uniforms_uploaded = RD::get_singleton()->buffer_update(mat_data->uniform_buffer, 0, cse->uniform_total_size, ubo_data.ptr()) == OK;
				} else {
					if (mat_data->uniform_buffer.is_valid()) {
						mat_ubo_dedicated_buffers.erase(mat_data->uniform_buffer);
						RD::get_singleton()->free_rid(mat_data->uniform_buffer);
					}
					print_verbose(vformat("RT: material uniforms in a buffer of their own (%s): sbt_offset=%d, %d bytes, pool slots %d bytes.",
							cse->uniform_total_size > MAT_UBO_POOL_SLOT_SIZE ? "larger than a pool slot" : "pool exhausted",
							mat_data->rt_sbt_offset, cse->uniform_total_size, MAT_UBO_POOL_SLOT_SIZE));
					mat_data->uniform_buffer = RD::get_singleton()->storage_buffer_create(cse->uniform_total_size, ubo_data, 0, RD::BUFFER_CREATION_DEVICE_ADDRESS_BIT | RD::BUFFER_CREATION_RAYTRACING_POOL_BIT);
					mat_data->uniform_buffer_size = cse->uniform_total_size;
					uniforms_uploaded = mat_data->uniform_buffer.is_valid();
					if (uniforms_uploaded) {
						mat_ubo_dedicated_buffers.insert(mat_data->uniform_buffer);
						RD::get_singleton()->set_resource_name(mat_data->uniform_buffer, String("RT Material UBO [sbt=") + itos(mat_data->rt_sbt_offset) + "]");
					}
				}
				if (mat_data->uniform_buffer.is_valid()) {
					mat.uniform_address = _buffer_address(mat_data->uniform_buffer);
				} else {
					// No ray reads it (material_uniforms_err), but this frame's displacement and micromap bakes may: the pool's
					// memory, never address 0.
					mat_ubo_pool_ensure_initialized();
					mat.uniform_address = mat_ubo_pool_bda;
				}
			}
		}
	}

	Variant metallic_var = material_storage->material_get_param(p_material_rid, "metallic");
	if (metallic_var.get_type() == Variant::FLOAT) {
		mat.metallic = metallic_var;
	}

	Variant roughness_var = material_storage->material_get_param(p_material_rid, "roughness");
	if (roughness_var.get_type() == Variant::FLOAT) {
		mat.roughness = roughness_var;
	}

	Variant specular_var = material_storage->material_get_param(p_material_rid, "specular");
	if (specular_var.get_type() == Variant::FLOAT) {
		mat.specular = specular_var;
	}

	Variant emission_var = material_storage->material_get_param(p_material_rid, "emission");
	if (emission_var.get_type() == Variant::COLOR) {
		Color c = ((Color)emission_var).srgb_to_linear();
		mat.emission_color[0] = c.r;
		mat.emission_color[1] = c.g;
		mat.emission_color[2] = c.b;
	}

	Variant emission_energy_var = material_storage->material_get_param(p_material_rid, "emission_energy");
	if (emission_energy_var.get_type() == Variant::FLOAT) {
		mat.emission_strength = emission_energy_var;
	}

	// UV1 scale and offset (z is only used by triplanar mapping).
	Variant uv1_scale_var = material_storage->material_get_param(p_material_rid, "uv1_scale");
	if (uv1_scale_var.get_type() == Variant::VECTOR3) {
		Vector3 s = uv1_scale_var;
		mat.uv1_scale[0] = s.x;
		mat.uv1_scale[1] = s.y;
		mat.uv1_scale_z = s.z;
	}

	Variant uv1_offset_var = material_storage->material_get_param(p_material_rid, "uv1_offset");
	if (uv1_offset_var.get_type() == Variant::VECTOR3) {
		Vector3 o = uv1_offset_var;
		mat.uv1_offset[0] = o.x;
		mat.uv1_offset[1] = o.y;
		mat.uv1_offset_z = o.z;
	}

	// BaseMaterial3D's triplanar mapping and the like are shader features, not parameters: read them from its generated
	// code. Its billboard modes are render modes, which build_tlas() reads from the shader (RenderingBillboard).
	if (!mat_data->is_custom_shader) {
		const uint32_t code_features = _get_base_code_features(p_material_rid).flags;
		if (code_features & BASE_CODE_UNSHADED) {
			mat.flags |= RT_MAT_FLAG_UNSHADED;
		}
		// Ambient occlusion: its own texture on UV1 (triplanar too), or the ORM texture's red channel. Not on UV2.
		if (code_features & BASE_CODE_AO_TEXTURE) {
			const RID ao_rd = get_material_texture("texture_ambient_occlusion");
			if (ao_rd.is_valid()) {
				mat.ao_texture_idx = bindless_add(bindless_block, ao_rd);
				mat.flags |= RT_MAT_FLAG_AO_TEXTURE;
				const Variant channel_var = material_storage->material_get_param(p_material_rid, "ao_texture_channel");
				Vector4 channel_mask(1, 0, 0, 0);
				if (channel_var.get_type() == Variant::VECTOR4) {
					channel_mask = channel_var;
				} else if (channel_var.get_type() == Variant::PLANE) {
					const Plane p = channel_var;
					channel_mask = Vector4(p.normal.x, p.normal.y, p.normal.z, p.d);
				}
				mat.ao_channel = channel_mask.y > 0.5f ? 1 : (channel_mask.z > 0.5f ? 2 : (channel_mask.w > 0.5f ? 3 : 0));
			}
		} else if (code_features & BASE_CODE_AO_ORM) {
			mat.flags |= RT_MAT_FLAG_AO_ORM;
		}
		if (mat.flags & (RT_MAT_FLAG_AO_TEXTURE | RT_MAT_FLAG_AO_ORM)) {
			const Variant affect_var = material_storage->material_get_param(p_material_rid, "ao_light_affect");
			if (affect_var.get_type() == Variant::FLOAT) {
				mat.ao_light_affect = affect_var;
			}
		}
		// texture_filter is a sampler hint in the generated code, not a parameter.
		if (code_features & BASE_CODE_ANISOTROPIC_FILTER) {
			mat.flags |= RT_MAT_FLAG_ANISOTROPIC_FILTER;
		}
		if (code_features & BASE_CODE_VERTEX_COLOR_ALBEDO) {
			mat.flags |= RT_MAT_FLAG_VERTEX_COLOR_ALBEDO;
			if (code_features & BASE_CODE_VERTEX_COLOR_SRGB) {
				mat.flags |= RT_MAT_FLAG_VERTEX_COLOR_SRGB;
			}
		}
		if (code_features & BASE_CODE_SPECULAR_DISABLED) {
			mat.flags |= RT_MAT_FLAG_SPECULAR_DISABLED;
		}
		// The cut-out raster's alpha test makes (scene_forward_clustered.glsl): ALPHA_SCISSOR_THRESHOLD at the material's
		// alpha_scissor_threshold, or ALPHA_HASH_SCALE (rt_alpha_hash_kept()).
		if (code_features & BASE_CODE_ALPHA_SCISSOR) {
			const Variant threshold_var = material_storage->material_get_param(p_material_rid, "alpha_scissor_threshold");
			if (threshold_var.get_type() == Variant::FLOAT) {
				mat.alpha_threshold = threshold_var;
			}
		} else if (code_features & BASE_CODE_ALPHA_HASH) {
			mat.flags |= RT_MAT_FLAG_ALPHA_HASH;
		}
		if (code_features & BASE_CODE_BACKLIGHT) {
			mat.flags |= RT_MAT_FLAG_BACKLIGHT;
			Variant backlight_var = material_storage->material_get_param(p_material_rid, "backlight");
			if (backlight_var.get_type() == Variant::COLOR) {
				const Color c = ((Color)backlight_var).srgb_to_linear();
				mat.backlight[0] = c.r;
				mat.backlight[1] = c.g;
				mat.backlight[2] = c.b;
			}
			const RID backlight_rd = get_material_texture("texture_backlight", true);
			if (backlight_rd.is_valid()) {
				mat.backlight_texture_idx = bindless_add(bindless_block, backlight_rd);
				mat.flags |= RT_MAT_FLAG_HAS_BACKLIGHT_TEX;
			}
		}
		// The state BaseMaterial3D::_update_shader() packs for the path tracer (NVIDIA's RTBaseMaterialState): the switches
		// compiled into its generated code that are not parameters.
		const Variant rt_state_var = material_storage->material_get_param(p_material_rid, RTBaseMaterialState::PARAM_NAME);
		const RTBaseMaterialState rt_state = rt_state_var.get_type() == Variant::INT ? RTBaseMaterialState::decode(rt_state_var) : RTBaseMaterialState();
		if (rt_state.orm) {
			// ORMMaterial3D: ROUGHNESS = orm_tex.g; METALLIC = orm_tex.b, without the scalars (its metallic is 0 by default).
			mat.roughness = 1.0f;
			mat.metallic = 1.0f;
		}
		if (rt_state.emission) {
			mat.flags |= RT_MAT_FLAG_EMISSION;
			if (rt_state.emission_add) {
				mat.flags |= RT_MAT_FLAG_EMISSION_ADD;
			}
			// Not ported: emission_on_uv2 (the emission texture stays on UV1). Its hit group 0 code changed how NVIDIA's
			// Vulkan driver compiled the SER pipeline into the defect of PT-VK-SER-PAYLOAD-WA.md (a flat gray image).
		}
		if (code_features & BASE_CODE_UV1_TRIPLANAR) {
			mat.flags |= RT_MAT_FLAG_UV1_TRIPLANAR;
			if (code_features & BASE_CODE_UV1_WORLD_TRIPLANAR) {
				mat.flags |= RT_MAT_FLAG_UV1_WORLD_TRIPLANAR;
			}
			Variant sharpness_var = material_storage->material_get_param(p_material_rid, "uv1_blend_sharpness");
			if (sharpness_var.get_type() == Variant::FLOAT) {
				mat.uv1_blend_sharpness = sharpness_var;
			}
		}
	}

	// Point filtering of a procedural geometry's material without a fragment(), shaded from parameters named as BaseMaterial3D's
	// properties (SceneShaderRaytracing): "texture_filter" (0 = nearest, 1 = linear, etc.). BaseMaterial3D itself has no such
	// parameter: its filter is in its code (is_base_material()).
	Variant filter_var = material_storage->material_get_param(p_material_rid, "texture_filter");
	if (filter_var.get_type() == Variant::INT) {
		int filter_mode = filter_var;
		// 0 = TEXTURE_FILTER_NEAREST, 2 = TEXTURE_FILTER_NEAREST_WITH_MIPMAPS,
		// 4 = TEXTURE_FILTER_NEAREST_WITH_MIPMAPS_ANISOTROPIC
		if (filter_mode == 0 || filter_mode == 2 || filter_mode == 4) {
			mat.flags |= RT_MAT_FLAG_POINT_FILTER;
		}
	}

	// Hit group 0's cut-out (raytracing_omm_bake.glsl's standard variant, _omm_fill_job()): the albedo texture's alpha times
	// the color's, through the UV1 transform, times the vertex color's when used.
	if (!mat_data->is_custom_shader) {
		const Variant albedo_var = material_storage->material_get_param(p_material_rid, "texture_albedo");
		alpha_texture_add(albedo_rd, albedo_rd.is_valid() && (albedo_var.get_type() == Variant::OBJECT || albedo_var.get_type() == Variant::RID) ? RID(albedo_var) : RID());
		const float inputs[6] = { mat.albedo_color[3], mat.uv1_scale[0], mat.uv1_scale[1], mat.uv1_offset[0], mat.uv1_offset[1], mat.alpha_threshold };
		for (const float input : inputs) {
			uint32_t bits;
			memcpy(&bits, &input, 4);
			alpha_key_add(bits);
		}
		alpha_key_add(mat.flags & (RT_MAT_FLAG_VERTEX_COLOR_ALBEDO | RT_MAT_FLAG_ALPHA_HASH));
	}
	if (!uniforms_uploaded) {
		// The GPU holds other values than these: nothing is traced with them, and what the displacement and the micromap bakes
		// make of them this frame gets keys of its own, so that the next frame, which uploads them again, makes it again.
		ERR_PRINT_ONCE("RT: a material's uniforms could not be uploaded: no ray is traced until they are.");
		material_uniforms_err = ERR_CANT_CREATE;
		alpha_key_add(UINT64_MAX);
		vertex_values_key = hash64_murmur3_64(UINT64_MAX, vertex_values_key);
	}
	mat_data->omm_alpha_values_key = alpha_key;
	mat_data->vertex_input_values_key = vertex_values_key;
	mat_data->update_content_versions();
	mat_data->update_omm_alpha_key();
	mat_data->update_vertex_inputs_key();

	// Update cache entry
	entry->cached_counter = p_material_invalidation_counter;
	entry->cached_rid_version = uniforms_uploaded ? mat_version : ~mat_version; // Never the material's: built again.
	entry->last_used_frame = current_frame;

	return mat_data;
}

// ---------------------------------------------------------------------------
// Acceleration structure building
// ---------------------------------------------------------------------------

// Moves the static BLASes whose compacted size is known to structures of that size, a few per frame: a loading builds
// thousands of them at once, and each takes an allocation and a copy, with its original kept until the GPU is done with it.
void RenderRaytracing::_compact_blases() {
	static constexpr uint32_t MAX_BLASES_PER_FRAME = 32;
	static constexpr uint64_t MAX_BYTES_PER_FRAME = 64 * 1024 * 1024; // Of originals.
	static constexpr uint32_t MAX_FRAMES_WITHOUT_SIZE = 16; // More than the frames in flight: its size will never come.

	if (blas_to_compact.is_empty()) {
		return;
	}

	const uint32_t frame = RSG::rasterizer->get_frame_number();
	if (blas_compaction_frame != frame) {
		blas_compaction_frame = frame;
		blas_compaction_count = 0;
		blas_compaction_bytes = 0;
	}

	RD *rd = RD::get_singleton();
	uint32_t done = 0;
	for (; done < blas_to_compact.size(); done++) {
		if (blas_compaction_count >= MAX_BLASES_PER_FRAME || blas_compaction_bytes >= MAX_BYTES_PER_FRAME) {
			break;
		}
		const BlasToCompact &entry = blas_to_compact[done];
		uint64_t size = 0;
		uint64_t compacted_size = 0;
		if (!rd->blas_get_compaction_info(entry.blas, size, compacted_size)) {
			continue; // Freed since.
		}
		if (compacted_size == 0) {
			if (frame - entry.frame <= MAX_FRAMES_WITHOUT_SIZE) {
				break; // Not known yet, nor are those of the BLASes made after it.
			}
			continue;
		}
		// Whatever it saves: an original left behind would keep a block of the drivers' pool of originals. On an error the
		// BLAS stays as it is.
		rd->blas_compact(entry.blas);
		blas_compaction_count++;
		blas_compaction_bytes += size;
	}

	if (done > 0) {
		const uint32_t left = blas_to_compact.size() - done;
		for (uint32_t i = 0; i < left; i++) {
			blas_to_compact[i] = blas_to_compact[done + i];
		}
		blas_to_compact.resize(left);
	}
}

Error RenderRaytracing::build_acceleration_structures(RTViewportState *p_state, const LocalVector<RID> &p_dirty_blas_list, const LocalVector<RID> &p_dirty_blas_update_list, Error p_records_err) {
	RENDER_TIMESTAMP("BLAS Build");

	// Those that failed last time are built again, refits included: their caches do not list them again by themselves.
	HashSet<RID> retries;
	SWAP(retries, unbuilt_blases);
	auto build_blas = [&](const RID &p_blas) {
		if (RD::get_singleton()->blas_build(p_blas) != OK) {
			unbuilt_blases.insert(p_blas);
		}
	};

	for (const RID &blas_rid : p_dirty_blas_list) {
		if (blas_rid.is_valid()) {
			retries.erase(blas_rid);
			build_blas(blas_rid);
		}
	}

	for (const RID &blas_rid : p_dirty_blas_update_list) {
		if (blas_rid.is_valid()) {
			if (retries.erase(blas_rid)) {
				build_blas(blas_rid);
			} else if (RD::get_singleton()->blas_update(blas_rid) != OK) {
				unbuilt_blases.insert(blas_rid);
			}
		}
	}

	for (const RID &blas_rid : retries) {
		if (RD::get_singleton()->acceleration_structure_is_valid(blas_rid)) { // Else freed since.
			build_blas(blas_rid);
		}
	}
	render_info_counters.pending_surfaces += unbuilt_blases.size();

	// No instances without their records. The BLASes above are built all the same: their caches list them once.
	if (p_records_err != OK) {
		return p_records_err;
	}

	_compact_blases(); // Before the TLAS, which takes the BLASes' new addresses.

	RENDER_TIMESTAMP("TLAS Build");

	uint32_t needed = MAX(blass.size() + tlas_expand_instance_count, (uint32_t)1);
	if (!p_state->tlas.is_valid() || needed > p_state->tlas_max_instances) {
		if (p_state->tlas.is_valid()) {
			RD::get_singleton()->free_rid(p_state->tlas);
		}
		p_state->tlas_max_instances = needed * 2;
		p_state->tlas = RD::get_singleton()->tlas_create(p_state->tlas_max_instances, RD::ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT);
		ERR_FAIL_COND_V(!p_state->tlas.is_valid(), ERR_CANT_CREATE);
		RD::get_singleton()->set_resource_name(p_state->tlas, "RT TLAS");
	}

	// The instance's first hit SBT record: its material slot's, in the traced variant's layout (one record per ray type).
	const uint32_t sbt_records_per_slot = SceneShaderRaytracing::hit_sbt_records_per_slot(p_state->traced_rt_flags);
	LocalVector<RD::AccelerationStructureInstance> instances;
	instances.resize(blass.size());
	for (uint32_t i = 0; i < blass.size(); i++) {
		RD::AccelerationStructureInstance &inst = instances[i];
		inst.id = i;
		inst.transform = blas_transforms[i];
		// A node scaled to 0 is hidden, and a TLAS instance's matrix must be invertible (VUID-VkTransformMatrixKHR-matrix-03799):
		// an inactive instance, without a BLAS, as raytracing_tlas_expand.glsl does.
		if (inst.transform.basis != Basis(Vector3(), Vector3(), Vector3())) {
			inst.blas = _built_blas(blass[i]);
		}
		inst.flags = BitField<RD::AccelerationStructureInstanceFlagBits>(instance_flags[i]);
		inst.mask = instance_masks[i];
		uint32_t sbt_off = (i < sbt_offsets.size()) ? sbt_offsets[i] : 0;
		inst.hit_sbt_range = RD::HitShaderBindingTableRange((1ULL << 32) | uint64_t(sbt_off * sbt_records_per_slot));
	}

	if (tlas_expand_instance_count > 0) {
		return _build_tlas_with_expanded_multimeshes(p_state, instances);
	}
	return RD::get_singleton()->tlas_build(p_state->tlas, instances);
}

Error RenderRaytracing::_build_tlas_with_expanded_multimeshes(RTViewportState *p_state, LocalVector<RD::AccelerationStructureInstance> &p_instances) {
	RD *rd = RD::get_singleton();
	DEV_ASSERT(geometry_data.size() == p_instances.size() && motion_indices.size() == p_instances.size());
	const uint32_t cpu_count = p_instances.size();
	const uint32_t total = cpu_count + tlas_expand_instance_count;
	const uint32_t instance_size = rd->tlas_get_instance_size();

	if (!p_state->tlas_instance_buffer.is_valid() || p_state->tlas_instance_buffer_capacity < total) {
		if (p_state->tlas_instance_buffer.is_valid()) {
			rd->free_rid(p_state->tlas_instance_buffer);
		}
		p_state->tlas_instance_buffer_capacity = p_state->tlas_max_instances;
		p_state->tlas_instance_buffer = rd->storage_buffer_create(p_state->tlas_instance_buffer_capacity * instance_size, {}, 0,
				RD::BUFFER_CREATION_DEVICE_ADDRESS_BIT | RD::BUFFER_CREATION_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT | RD::BUFFER_CREATION_RAYTRACING_POOL_BIT);
		ERR_FAIL_COND_V(!p_state->tlas_instance_buffer.is_valid(), ERR_CANT_CREATE);
		rd->set_resource_name(p_state->tlas_instance_buffer, "RT TLAS instances");
	}

	// The CPU's instances, then for each job its instance's last words (BLAS, mask, flags, hit group) as the driver writes them.
	const uint32_t job_count = tlas_expand_jobs.size();
	thread_local LocalVector<RD::AccelerationStructureInstance> templates;
	thread_local LocalVector<uint8_t> encoded;
	templates.resize(job_count);
	const uint32_t sbt_records_per_slot = SceneShaderRaytracing::hit_sbt_records_per_slot(p_state->traced_rt_flags);
	for (uint32_t i = 0; i < job_count; i++) {
		const TlasExpandJob &job = tlas_expand_jobs[i];
		// A valid buffer RID does not guarantee that the driver could allocate its address descriptor.
		ERR_FAIL_COND_V((job.data.mm_address_lo | job.data.mm_address_hi) == 0, ERR_CANT_CREATE);
		RD::AccelerationStructureInstance &inst = templates[i];
		inst = RD::AccelerationStructureInstance();
		inst.blas = _built_blas(job.blas);
		inst.mask = job.mask;
		inst.flags = BitField<RD::AccelerationStructureInstanceFlagBits>(job.flags);
		inst.hit_sbt_range = RD::HitShaderBindingTableRange((1ULL << 32) | uint64_t(job.sbt_offset * sbt_records_per_slot));
	}
	encoded.resize(MAX(cpu_count, job_count) * instance_size);
	Error err = rd->tlas_instances_encode(templates, encoded.ptr());
	ERR_FAIL_COND_V(err != OK, err);
	for (uint32_t i = 0; i < job_count; i++) {
		memcpy(tlas_expand_jobs[i].data.instance_tail, encoded.ptr() + i * instance_size + 48, 16);
	}
	if (cpu_count > 0) {
		err = rd->tlas_instances_encode(p_instances, encoded.ptr());
		ERR_FAIL_COND_V(err != OK, err);
		err = rd->buffer_update(p_state->tlas_instance_buffer, 0, cpu_count * instance_size, encoded.ptr());
		ERR_FAIL_COND_V(err != OK, err);
	}

	// The jobs and their records' templates.
	thread_local LocalVector<RT_TlasExpandJob> job_data;
	job_data.resize(job_count);
	for (uint32_t i = 0; i < job_count; i++) {
		job_data[i] = tlas_expand_jobs[i].data;
	}
	const uint32_t template_count = tlas_expand_geometry_templates.size();
	if (!tlas_expand_job_buffer.is_valid() || tlas_expand_job_capacity < job_count) {
		if (tlas_expand_job_buffer.is_valid()) {
			rd->free_rid(tlas_expand_job_buffer);
		}
		tlas_expand_job_capacity = Math::next_power_of_2(job_count);
		tlas_expand_job_buffer = rd->storage_buffer_create(tlas_expand_job_capacity * sizeof(RT_TlasExpandJob));
		ERR_FAIL_COND_V(!tlas_expand_job_buffer.is_valid(), ERR_CANT_CREATE);
		rd->set_resource_name(tlas_expand_job_buffer, "RT TLAS expand jobs");
	}
	if (!tlas_expand_geometry_template_buffer.is_valid() || !tlas_expand_material_template_buffer.is_valid() || tlas_expand_template_capacity < template_count) {
		for (RID *buffer : { &tlas_expand_geometry_template_buffer, &tlas_expand_material_template_buffer }) {
			if (buffer->is_valid()) {
				rd->free_rid(*buffer);
			}
		}
		tlas_expand_template_capacity = Math::next_power_of_2(template_count);
		tlas_expand_geometry_template_buffer = rd->storage_buffer_create(tlas_expand_template_capacity * sizeof(RT_GeometryData));
		tlas_expand_material_template_buffer = rd->storage_buffer_create(tlas_expand_template_capacity * sizeof(RT_MaterialData));
		ERR_FAIL_COND_V(!tlas_expand_geometry_template_buffer.is_valid() || !tlas_expand_material_template_buffer.is_valid(), ERR_CANT_CREATE);
		rd->set_resource_name(tlas_expand_geometry_template_buffer, "RT TLAS expand geometry templates");
		rd->set_resource_name(tlas_expand_material_template_buffer, "RT TLAS expand material templates");
	}
	// The pass writes BLAS and buffer addresses from these: with an earlier frame's, the GPU would read freed memory.
	err = rd->buffer_update(tlas_expand_job_buffer, 0, job_count * sizeof(RT_TlasExpandJob), job_data.ptr());
	ERR_FAIL_COND_V(err != OK, err);
	err = rd->buffer_update(tlas_expand_geometry_template_buffer, 0, template_count * sizeof(RT_GeometryData), tlas_expand_geometry_templates.ptr());
	ERR_FAIL_COND_V(err != OK, err);
	err = rd->buffer_update(tlas_expand_material_template_buffer, 0, template_count * sizeof(RT_MaterialData), tlas_expand_material_templates.ptr());
	ERR_FAIL_COND_V(err != OK, err);

	LocalVector<RD::Uniform> uniforms = {
		RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 0, tlas_expand_job_buffer),
		RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 1, tlas_expand_geometry_template_buffer),
		RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 2, tlas_expand_material_template_buffer),
		RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 3, p_state->tlas_instance_buffer),
		RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 4, p_state->geometry_buffer),
		RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 5, p_state->material_buffer),
		RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 6, p_state->motion_index_buffer),
		RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 7, p_state->motion_transform_buffer),
	};

	// rendering/pathtracing/trace_gpu_particles: with particle jobs, the PARTICLES variant and their data, one record per
	// job. Without, the variant every frame used before them.
	bool has_particles = false;
	for (const TlasExpandJob &job : tlas_expand_jobs) {
		if (job.particles.flags[0] != 0) {
			has_particles = true;
			break;
		}
	}
	RID expand_shader = tlas_expand_shader.version_shader;
	RID expand_pipeline = tlas_expand_shader.pipeline;
	if (has_particles) {
		thread_local LocalVector<RT_TlasExpandParticles> particles_data;
		particles_data.resize(job_count);
		for (uint32_t i = 0; i < job_count; i++) {
			particles_data[i] = tlas_expand_jobs[i].particles;
		}
		if (!tlas_expand_particles_buffer.is_valid() || tlas_expand_particles_capacity < job_count) {
			if (tlas_expand_particles_buffer.is_valid()) {
				rd->free_rid(tlas_expand_particles_buffer);
			}
			tlas_expand_particles_capacity = Math::next_power_of_2(job_count);
			tlas_expand_particles_buffer = rd->storage_buffer_create(tlas_expand_particles_capacity * sizeof(RT_TlasExpandParticles));
			ERR_FAIL_COND_V(!tlas_expand_particles_buffer.is_valid(), ERR_CANT_CREATE);
			rd->set_resource_name(tlas_expand_particles_buffer, "RT TLAS expand particles");
		}
		err = rd->buffer_update(tlas_expand_particles_buffer, 0, job_count * sizeof(RT_TlasExpandParticles), particles_data.ptr());
		ERR_FAIL_COND_V(err != OK, err);
		uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 8, tlas_expand_particles_buffer));
		expand_shader = tlas_expand_shader.particles_version_shader;
		expand_pipeline = tlas_expand_shader.particles_pipeline;
	}
	const RID uniform_set = UniformSetCacheRD::get_singleton()->get_cache_vec(expand_shader, 0, uniforms);
	// Without the dispatch the GPU portion can still contain BLAS addresses from a previous frame.
	ERR_FAIL_COND_V(!uniform_set.is_valid(), ERR_CANT_CREATE);

	struct {
		uint32_t job_count;
		uint32_t first_slot;
		uint32_t instance_count;
		uint32_t geometry_words;
		uint32_t material_words;
		uint32_t mm_offset_word;
		uint32_t mm_prev_offset_word;
		uint32_t pad;
	} params = { job_count, cpu_count, tlas_expand_instance_count, uint32_t(sizeof(RT_GeometryData) / 4), uint32_t(sizeof(RT_MaterialData) / 4),
		uint32_t(offsetof(RT_GeometryData, multimesh_offset) / 4), uint32_t(offsetof(RT_GeometryData, multimesh_previous_offset) / 4), 0 };

	RD::ComputeListID compute_list = rd->compute_list_begin();
	rd->compute_list_bind_compute_pipeline(compute_list, expand_pipeline);
	rd->compute_list_bind_uniform_set(compute_list, uniform_set, 0);
	rd->compute_list_set_push_constant(compute_list, &params, sizeof(params));
	// Read through their addresses: the graph orders this pass after their updates. A MultiMesh's jobs (one per surface)
	// come one after another and share its buffer: declared once per run (its shadow copies, appended later, once more).
	RID last_mm_buffer;
	for (const TlasExpandJob &job : tlas_expand_jobs) {
		if (job.mm_gpu_buffer != last_mm_buffer) {
			rd->compute_list_add_buffer_dependency(compute_list, job.mm_gpu_buffer, false);
			last_mm_buffer = job.mm_gpu_buffer;
			if (job.count_buffer.is_valid()) {
				// An indirect MultiMesh's command buffer, its instance count (one buffer for all its surfaces).
				rd->compute_list_add_buffer_dependency(compute_list, job.count_buffer, false);
			}
		}
	}
	_rt_dispatch_linear(rd, compute_list, tlas_expand_instance_count);
	rd->compute_list_end();

	// Every BLAS the instances reference: the build waits for those built this frame.
	thread_local LocalVector<RID> tlas_blases;
	tlas_blases.clear();
	for (const RD::AccelerationStructureInstance &inst : p_instances) {
		if (inst.blas.is_valid()) {
			tlas_blases.push_back(inst.blas);
		}
	}
	for (const RD::AccelerationStructureInstance &inst : templates) {
		if (inst.blas.is_valid()) {
			tlas_blases.push_back(inst.blas);
		}
	}
	return rd->tlas_build_from_buffer(p_state->tlas, p_state->tlas_instance_buffer, total, tlas_blases);
}

Error RenderRaytracing::finalize_buffers(RTViewportState *p_state) {
	Error err = OK;
	// Grow-only uploads. Callers must not free these in prepare_frame(). p_size: the CPU's part, uploaded; p_total_size:
	// with what the GPU writes after it (_build_tlas_with_expanded_multimeshes()).
	auto update_or_grow = [&err](RID &p_buffer, uint32_t &p_capacity, const void *p_data, uint32_t p_size, uint32_t p_total_size) {
		if (p_total_size == 0) {
			return;
		}
		if (!p_buffer.is_valid() || p_total_size > p_capacity) {
			if (p_buffer.is_valid()) {
				RD::get_singleton()->free_rid(p_buffer);
			}
			// With room for the GPU's part to grow a little (units entering the view) without a new buffer each frame.
			p_capacity = p_size == p_total_size ? p_total_size : STEPIFY(p_total_size + p_total_size / 4, 16u);
			// The view's state, freed when path tracing stops: in the ray tracing memory pool.
			p_buffer = RD::get_singleton()->storage_buffer_create(p_capacity, {}, 0, RD::BUFFER_CREATION_RAYTRACING_POOL_BIT);
			if (!p_buffer.is_valid()) {
				err = ERR_CANT_CREATE;
				return;
			}
		}
		if (p_size > 0) {
			const Error update_err = RD::get_singleton()->buffer_update(p_buffer, 0, p_size, p_data);
			if (update_err != OK) {
				err = update_err;
			}
		}
	};

	const uint32_t expanded = tlas_expand_instance_count;
	update_or_grow(p_state->geometry_buffer, p_state->geometry_buffer_capacity,
			geometry_data.ptr(), geometry_data.size() * sizeof(RT_GeometryData), (geometry_data.size() + expanded) * sizeof(RT_GeometryData));
	update_or_grow(p_state->material_buffer, p_state->material_buffer_capacity,
			material_data.ptr(), material_data.size() * sizeof(RT_MaterialData), (material_data.size() + expanded) * sizeof(RT_MaterialData));
	update_or_grow(p_state->motion_index_buffer, p_state->motion_index_buffer_capacity,
			motion_indices.ptr(), motion_indices.size() * sizeof(int32_t), (motion_indices.size() + expanded) * sizeof(int32_t));
	// At least one: the GPU's expansion binds the buffer in a frame where nothing moved too.
	update_or_grow(p_state->motion_transform_buffer, p_state->motion_transform_buffer_capacity,
			motion_transforms.ptr(), motion_transforms.size() * sizeof(RT_InstanceMotionData), MAX(motion_transforms.size() + tlas_expand_motion_count, 1u) * sizeof(RT_InstanceMotionData));
	return err;
}

// ---------------------------------------------------------------------------
// Merged MultiMesh BLAS builder
// ---------------------------------------------------------------------------

void RenderRaytracing::_free_lod_view(RTLodView &p_view) {
	RD *rd = RD::get_singleton();
	if (p_view.vertex_remap_buffer.is_valid()) {
		rd->free_rid(p_view.vertex_remap_buffer);
		p_view.vertex_remap_buffer = RID();
	}
	if (p_view.index_buffer.is_valid()) {
		rd->free_rid(p_view.index_buffer);
		p_view.index_buffer = RID();
	}
}

const RTLodView *RenderRaytracing::_get_lod_view(void *p_mesh_surface, uint32_t p_lod) {
	RendererRD::MeshStorage *mesh_storage = RendererRD::MeshStorage::get_singleton();
	const uint32_t surface_counter = mesh_storage->mesh_surface_get_rt_invalidation_counter(p_mesh_surface);
	const uint32_t current_frame = RSG::rasterizer->get_frame_number();
	RTLodViewKey key;
	key.surface = p_mesh_surface;
	key.lod = p_lod;

	RTLodView *view = lod_views.getptr(key);
	if (view && view->surface_counter != surface_counter) {
		_free_lod_view(*view);
		lod_views.erase(key);
		view = nullptr;
	}
	if (view) {
		view->last_used_frame = current_frame;
		return view;
	}

	const RID index_buffer = mesh_storage->mesh_surface_get_index_buffer(p_mesh_surface, p_lod);
	const uint32_t index_count = mesh_storage->mesh_surface_get_index_count(p_mesh_surface, p_lod);
	const uint32_t vertex_count = mesh_storage->mesh_surface_get_vertex_count(p_mesh_surface);
	ERR_FAIL_COND_V(!index_buffer.is_valid() || index_count == 0 || vertex_count == 0, nullptr);
	const uint64_t index_address = _buffer_address(index_buffer);
	ERR_FAIL_COND_V(index_address == 0, nullptr);

	// Built on the GPU: reading the indices back would stall it in the middle of the frame.
	RD *rd = RD::get_singleton();
	const uint32_t kept_bound = MIN(vertex_count, index_count);
	Vector<uint8_t> zeros;
	zeros.resize(MAX(vertex_count * uint32_t(sizeof(uint32_t)), 16u));
	memset(zeros.ptrw(), 0, zeros.size());

	RTLodView new_view;
	new_view.vertex_count = kept_bound;
	new_view.index_count = index_count;
	new_view.surface_counter = surface_counter;
	new_view.last_used_frame = current_frame;
	// Freed with the caches when path tracing stops (_free_lod_view()): in the ray tracing memory pool.
	// The hit shaders read it by its address (RT_GeometryData::multimesh_vertex_remap_address_lo).
	new_view.vertex_remap_buffer = rd->storage_buffer_create(kept_bound * sizeof(uint32_t), Span<uint8_t>(zeros.ptr(), kept_bound * sizeof(uint32_t)), 0, RD::BUFFER_CREATION_DEVICE_ADDRESS_BIT | RD::BUFFER_CREATION_RAYTRACING_POOL_BIT);
	new_view.index_buffer = rd->storage_buffer_create(index_count * sizeof(uint32_t), Span<uint8_t>(), 0, RD::BUFFER_CREATION_RAYTRACING_POOL_BIT);
	const RID kept_buffer = rd->storage_buffer_create(vertex_count * sizeof(uint32_t), Span<uint8_t>(zeros.ptr(), vertex_count * sizeof(uint32_t)));
	const RID counter_buffer = rd->storage_buffer_create(16, Span<uint8_t>(zeros.ptr(), 16));
	if (!new_view.vertex_remap_buffer.is_valid() || !new_view.index_buffer.is_valid() || !kept_buffer.is_valid() || !counter_buffer.is_valid()) {
		_free_lod_view(new_view);
		if (kept_buffer.is_valid()) {
			rd->free_rid(kept_buffer);
		}
		if (counter_buffer.is_valid()) {
			rd->free_rid(counter_buffer);
		}
		ERR_FAIL_V(nullptr);
	}
	rd->set_resource_name(new_view.vertex_remap_buffer, "RT LOD vertex remap");
	rd->set_resource_name(new_view.index_buffer, "RT LOD indices");

	Vector<RD::Uniform> uniforms;
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 0, kept_buffer));
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 1, counter_buffer));
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 2, new_view.vertex_remap_buffer));
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 3, new_view.index_buffer));
	const RID uniform_set = rd->uniform_set_create(uniforms, lod_compact_shader.version_shader[0], 0, /*p_linear_pool=*/true);
	if (!uniform_set.is_valid()) {
		// Do not cache an unwritten remap. The caller can use LOD 0 and try again next frame.
		_free_lod_view(new_view);
		rd->free_rid(kept_buffer);
		rd->free_rid(counter_buffer);
		ERR_FAIL_V(nullptr);
	}
	const uint32_t params[8] = { uint32_t(index_address), uint32_t(index_address >> 32), index_count, vertex_count <= 65536 ? 1u : 0u, vertex_count, 0, 0, 0 };
	const uint32_t threads[LodCompactShader::MODE_MAX] = { index_count, vertex_count, index_count };

	RD::ComputeListID compute_list = rd->compute_list_begin();
	for (int mode = 0; mode < LodCompactShader::MODE_MAX; mode++) {
		if (mode > 0) {
			rd->compute_list_add_barrier(compute_list);
		}
		rd->compute_list_bind_compute_pipeline(compute_list, lod_compact_shader.pipeline[mode]);
		rd->compute_list_bind_uniform_set(compute_list, uniform_set, 0);
		rd->compute_list_set_push_constant(compute_list, params, sizeof(params));
		_rt_dispatch_linear(rd, compute_list, threads[mode]);
	}
	rd->compute_list_end();

	// Freed once the GPU is done with this frame.
	rd->free_rid(uniform_set);
	rd->free_rid(kept_buffer);
	rd->free_rid(counter_buffer);
	return &lod_views.insert(key, new_view)->value;
}

// An indexed triangle strip is traced from the list of its triangles, made from the indices the CPU knows. The game may
// write them on the GPU once it has their buffer (RendererRD::MeshStorage::RT_GPU_WRITTEN_INDEX): the list is made again from
// that buffer whenever the strip is traced, before its BLAS, which is built every frame then.
void RenderRaytracing::_update_gpu_written_strip(void *p_mesh_surface) {
	RendererRD::MeshStorage *mesh_storage = RendererRD::MeshStorage::get_singleton();
	const RID strip = mesh_storage->mesh_surface_get_strip_index_buffer(p_mesh_surface);
	if (!strip.is_valid() || !(mesh_storage->mesh_surface_get_rt_gpu_written(p_mesh_surface) & RendererRD::MeshStorage::RT_GPU_WRITTEN_INDEX)) {
		return;
	}
	const RID list = mesh_storage->mesh_surface_get_index_buffer(p_mesh_surface);
	if (!list.is_valid() || multimesh_buffers_read_this_frame.has(list)) {
		return;
	}
	multimesh_buffers_read_this_frame.push_back(list);

	RD *rd = RD::get_singleton();
	Vector<RD::Uniform> uniforms;
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 0, strip));
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 1, list));
	const RID uniform_set = rd->uniform_set_create(uniforms, strip_list_shader.shader.version_get_shader(strip_list_shader.version, 0), 0, /*p_linear_pool=*/true);
	ERR_FAIL_COND(!uniform_set.is_valid());

	const uint64_t strip_address = _buffer_address(strip);
	const uint32_t vertex_count = mesh_storage->mesh_surface_get_vertex_count(p_mesh_surface);
	const bool is_16bit = vertex_count <= 65536 && vertex_count > 0;
	const uint32_t index_count = mesh_storage->mesh_surface_get_index_count(p_mesh_surface);
	const uint32_t word_count = is_16bit ? Math::division_round_up(index_count, 2u) : index_count;
	const uint32_t params[8] = { uint32_t(strip_address), uint32_t(strip_address >> 32), word_count, is_16bit ? 1u : 0u, 0, 0, 0, 0 };
	RD::ComputeListID compute_list = rd->compute_list_begin();
	rd->compute_list_bind_compute_pipeline(compute_list, strip_list_shader.pipeline);
	rd->compute_list_bind_uniform_set(compute_list, uniform_set, 0);
	rd->compute_list_set_push_constant(compute_list, params, sizeof(params));
	_rt_dispatch_linear(rd, compute_list, word_count);
	rd->compute_list_end();
	rd->free_rid(uniform_set);
}

bool RenderRaytracing::_set_multimesh_instance_data(RT_GeometryData &r_geom, RID p_mm_rid, RID p_mm_gpu_buffer, uint32_t p_vertex_count) {
	RendererRD::MeshStorage *mesh_storage = RendererRD::MeshStorage::get_singleton();
	const bool uses_colors = mesh_storage->multimesh_uses_colors(p_mm_rid);
	const bool uses_custom_data = mesh_storage->multimesh_uses_custom_data(p_mm_rid);
	uint32_t current_offset = 0;
	uint32_t previous_offset = 0;
	// The previous transforms are kept while a viewport uses motion vectors (DLSS, TAA), as raster reads them.
	const bool moved = p_vertex_count != UINT32_MAX && mesh_storage->_multimesh_get_motion_vectors_offsets(p_mm_rid, current_offset, previous_offset) && previous_offset != current_offset;
	// A merged BLAS always: its hit shaders find each instance's transform there (its object space, as raster's).
	if ((!uses_colors && !uses_custom_data && p_vertex_count == UINT32_MAX) || !p_mm_gpu_buffer.is_valid()) {
		return false;
	}
	// The 3D layout, as raster reads it: 12 floats of transform, then 4 of color and 4 of custom data when used.
	const uint32_t color_offset = uses_colors ? 12 : 0xFFFF;
	const uint32_t custom_offset = uses_custom_data ? (uses_colors ? 16 : 12) : 0xFFFF;
	const uint64_t address = _buffer_address(p_mm_gpu_buffer);
	r_geom.multimesh_address_lo = uint32_t(address);
	r_geom.multimesh_address_hi = uint32_t(address >> 32);
	r_geom.multimesh_stride = mesh_storage->multimesh_get_stride(p_mm_rid);
	r_geom.multimesh_offset = mesh_storage->multimesh_get_current_instance_offset(p_mm_rid);
	r_geom.multimesh_previous_offset = moved ? previous_offset : r_geom.multimesh_offset;
	r_geom.multimesh_vertex_count = p_vertex_count;
	r_geom.multimesh_data_offsets = color_offset | (custom_offset << 16);
	return true;
}

bool RenderRaytracing::_mm_fits_merged_blas(void *p_mesh_surface, uint32_t p_mm_count, const RTLodView *p_lod_view) const {
	RendererRD::MeshStorage *mesh_storage = RendererRD::MeshStorage::get_singleton();
	uint32_t vertex_count = mesh_storage->mesh_surface_get_vertex_count(p_mesh_surface);
	RID index_buffer = mesh_storage->mesh_surface_get_index_buffer(p_mesh_surface, 0);
	uint32_t index_count = mesh_storage->mesh_surface_get_index_count(p_mesh_surface, 0);
	if (p_lod_view) {
		vertex_count = p_lod_view->vertex_count;
		index_buffer = p_lod_view->index_buffer;
		index_count = p_lod_view->index_count;
	}
	const uint32_t prim_count = (index_buffer.is_valid() && index_count > 0) ? (index_count / 3) : (vertex_count / 3);
	if (prim_count == 0 || vertex_count == 0) {
		return false;
	}
	// Vertices or indices left after the last whole triangle: merged one after the other, the next instance's triangles would
	// start with them. One TLAS instance per instance instead, whose BLAS leaves them out.
	if (((index_buffer.is_valid() && index_count > 0) ? index_count : vertex_count) % 3 != 0) {
		return false;
	}
	// Too large: one TLAS instance per instance instead.
	static const uint32_t MM_MERGED_BLAS_MAX_TRIANGLES = (uint32_t)GLOBAL_GET("rendering/pathtracing/multimesh_merged_blas_max_triangles");
	return (uint64_t)p_mm_count * prim_count <= MM_MERGED_BLAS_MAX_TRIANGLES;
}

bool RenderRaytracing::_build_merged_mm_blas(
		RID p_mm_rid,
		RID p_mm_gpu_buffer,
		void *p_mesh_surface,
		uint32_t p_mm_count,
		uint32_t p_surface_index,
		uint32_t p_slot,
		uint32_t p_surface_counter,
		uint32_t p_lod,
		bool p_displace,
		bool p_reevaluate,
		bool p_camera_dependent,
		bool p_rebuild_only,
		RTMaterialData *p_mat_data,
		RID p_material,
		uint16_t p_material_counter,
		bool p_allow_omm,
		const Transform3D &p_transform,
		const Transform3D &p_prev_transform,
		uint32_t p_instance_uniforms_ofs,
		RD::ComputeListID p_compute_list,
		LocalVector<RID> &r_dirty_blas_list,
		LocalVector<RID> &r_dirty_blas_update_list,
		RTSurfaceData *r_surf_data) {
	RendererRD::MeshStorage *mesh_storage = RendererRD::MeshStorage::get_singleton();

	// Vertices of the source mesh, and of every instance in the merged buffers (fewer than the mesh's for a LOD).
	const uint32_t src_vertex_count = mesh_storage->mesh_surface_get_vertex_count(p_mesh_surface);
	uint32_t vertex_count = src_vertex_count;
	RID index_buffer = mesh_storage->mesh_surface_get_index_buffer(p_mesh_surface, 0);
	uint32_t index_count = mesh_storage->mesh_surface_get_index_count(p_mesh_surface, 0);
	const RTLodView *lod_view = nullptr;
	if (p_lod > 0) {
		// Looked up (and created) in phase 1; this only finds it.
		lod_view = lod_views.getptr({ p_mesh_surface, p_lod });
		if (lod_view) {
			vertex_count = lod_view->vertex_count;
			index_buffer = lod_view->index_buffer;
			index_count = lod_view->index_count;
		}
	}
	const uint32_t lod = lod_view ? p_lod : 0;
	bool indexed = index_buffer.is_valid() && index_count > 0;
	uint32_t prim_count = indexed ? (index_count / 3) : (vertex_count / 3);

	if (!_mm_fits_merged_blas(p_mesh_surface, p_mm_count, lod_view)) {
		return false;
	}
	const uint64_t surface_format = mesh_storage->mesh_surface_get_format(p_mesh_surface);

	LocalVector<RID> &slots = _merged_mm_slots(p_mm_rid, p_surface_index);
	ERR_FAIL_UNSIGNED_INDEX_V(p_slot, slots.size(), false);
	RTMergedMMEntry *entry_ptr = _access_merged_mm_slot(slots[p_slot]);
	ERR_FAIL_NULL_V(entry_ptr, false);
	RTMergedMMEntry &entry = *entry_ptr;
	const uint32_t cache_key = (p_mm_rid.get_local_index() << 8) | (p_surface_index & 0xFF); // Used only for resource naming below.

	const uint32_t current_frame = RSG::rasterizer->get_frame_number();

	// The first user of the entry this frame (a view, or a node of the same MultiMesh) merges, displaces and builds or
	// refits it; the later ones trace it as built (build_tlas() gave them this entry because they trace the same LOD).
	// `last_used_frame` doubles as the per-frame guard, so capture the gate BEFORE bumping it.
	const bool first_touch_this_frame = entry.last_used_frame != current_frame;
	entry.last_used_frame = current_frame;
	entry.lod_vertex_remap_buffer = lod_view ? lod_view->vertex_remap_buffer : RID();

	// Detect whether instance transforms moved since our last bake. Without this
	// we'd re-merge + refit every frame even for fully-static MultiMeshes, which
	// is significant wasted compute for high-instance-count crowds/foliage.
	const uint64_t mm_last_change = mesh_storage->multimesh_get_last_change(p_mm_rid);
	// The instances (RenderingServer.multimesh_get_buffer_rd_rid()) or the mesh's vertices, attributes or triangles
	// (mesh_surface_get_*_buffer_rd_rid()) the game may write on the GPU, which no version sees: merged again every frame, as
	// engines update a geometry declared dynamic (Unity's RayTracingMode.DynamicGeometry). Rewritten triangles are built again.
	const uint32_t surface_gpu_written = mesh_storage->mesh_surface_get_rt_gpu_written(p_mesh_surface);
	const bool gpu_written = surface_gpu_written || mesh_storage->multimesh_is_rt_gpu_written(p_mm_rid);
	if (surface_gpu_written & RendererRD::MeshStorage::RT_GPU_WRITTEN_INDEX) {
		p_rebuild_only = true;
	}
	const bool transforms_changed = gpu_written || entry.cached_mm_last_change != mm_last_change;

	bool structure_changed = (entry.last_mm_count != p_mm_count ||
			entry.last_surface_counter != p_surface_counter ||
			entry.last_lod != lod);
	// The later users of the frame were given the entry for the LOD its first user built.
	ERR_FAIL_COND_V(structure_changed && !first_touch_this_frame, false);

	if (structure_changed) {
		// Other triangles are active: a full build, in place when the capacity below holds them.
		entry.blas_built_once = false;
		entry.last_mm_count = p_mm_count;
		entry.last_surface_counter = p_surface_counter;
		entry.last_lod = lod;
	}

	bool has_normal = surface_format & RSE::ARRAY_FORMAT_NORMAL;
	bool has_tangent = surface_format & RSE::ARRAY_FORMAT_TANGENT;
	bool has_tbn = has_normal;
	// Compressed source: [UNORM16x4 positions × V] + [octahedral normal (UNORM16x2) × V], the tangent in each
	// position's w. The merge shader decompresses it; the merged buffers below are always uncompressed.
	const bool compressed = surface_format & RSE::ARRAY_FLAG_COMPRESS_ATTRIBUTES;

	// Layout of uncompressed vertex buffer: [float3 positions × V] + [packed TBN × V].
	// normal_stride = 8 when both normal+tangent present (two uint16x2 packed), 4 with normal only.
	uint32_t tbn_stride = 0;
	if (has_normal && has_tangent) {
		tbn_stride = 8; // 2 × uint32 (normal oct, tangent oct+sign)
	} else if (has_normal) {
		tbn_stride = 4; // 1 × uint32 (normal oct only)
	}
	// Byte offset of the TBN block in the source vertex buffer, after all its positions.
	uint32_t src_tbn_byte_offset = src_vertex_count * (compressed ? 8 : 12);

	// Described as an uncompressed surface: positions and TBN are, its attributes keep their compressed layout (flag).
	RTSurfaceData meta_sd;
	_fill_surface_geometry_data(p_mesh_surface, true, &meta_sd);
	uint32_t attrib_stride = meta_sd.geometry.attribute_stride;
	bool has_attr = attrib_stride > 0;
	const uint32_t MIN_ATTR_BYTES = 16;

	RD *rd = RD::get_singleton();
	// Freed with the caches when path tracing stops (_free_merged_mm_entry()): in the ray tracing memory pool.
	BitField<RD::BufferCreationBits> gpu_buf_flags =
			RD::BUFFER_CREATION_AS_STORAGE_BIT |
			RD::BUFFER_CREATION_DEVICE_ADDRESS_BIT |
			RD::BUFFER_CREATION_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT |
			RD::BUFFER_CREATION_RAYTRACING_POOL_BIT;

	// --- Capacity: units entering or leaving a MultiMesh, or a LOD switch, change N*V and N*I every few frames. Within
	// the capacity the buffers, the BLAS and its scratch stay; past it they are all made again (the BLAS's geometry
	// description holds the buffers and the counts), and so they are when the capacity the need would get now has been
	// under half of the current one for MM_SHRINK_DELAY_FRAMES: zooming back and forth switches LODs every few frames. ---
	static constexpr uint32_t MM_SHRINK_DELAY_FRAMES = 300;
	auto capacity_for = [](uint32_t p_count) { return p_count + p_count / 4 + 16; };
	const uint32_t used_vertices = p_mm_count * vertex_count;
	const uint32_t used_indices = indexed ? p_mm_count * index_count : 0;
	// An indexed BLAS keeps one unused vertex for its unused indices.
	const uint32_t needed_vertices = indexed ? used_vertices + 1 : used_vertices;
	bool shrink = false;
	if (capacity_for(needed_vertices) < entry.cap_vertices / 2) {
		if (entry.oversized_since_frame == 0) {
			entry.oversized_since_frame = current_frame;
		}
		shrink = current_frame - entry.oversized_since_frame >= MM_SHRINK_DELAY_FRAMES;
	} else {
		entry.oversized_since_frame = 0;
	}
	const bool reallocate = !entry.merged_vtx_buffer.is_valid() || entry.indexed != indexed ||
			entry.last_tbn_stride != tbn_stride || entry.last_attrib_stride != attrib_stride ||
			!entry.merged_attr_buffer.is_valid() || (indexed && !entry.replicated_idx_buffer.is_valid()) ||
			needed_vertices > entry.cap_vertices || used_indices > entry.cap_indices || shrink;
	if (reallocate) {
		uint32_t cap_vertices = capacity_for(needed_vertices);
		uint32_t cap_indices = 0;
		if (indexed) {
			cap_indices = capacity_for(used_indices);
			cap_indices -= cap_indices % 3;
		} else {
			cap_vertices -= cap_vertices % 3; // Non-indexed: the vertices are the triangles.
		}

		if (entry.blas.is_valid() && rd->acceleration_structure_is_valid(entry.blas)) {
			rd->free_rid(entry.blas); // Not when freed with its micromap.
		}
		entry.blas = RID();
		if (entry.merge_uniform_set.is_valid() && rd->uniform_set_is_valid(entry.merge_uniform_set)) {
			rd->free_rid(entry.merge_uniform_set);
		}
		entry.merge_uniform_set = RID();
		RID *buffers[] = { &entry.merged_vtx_buffer, &entry.merged_attr_buffer, &entry.replicated_idx_buffer, &entry.merged_prev_buffer };
		for (RID *buffer : buffers) {
			if (buffer->is_valid()) {
				rd->free_rid(*buffer);
				*buffer = RID();
			}
		}
		entry.cap_vertices = cap_vertices;
		entry.cap_indices = cap_indices;
		entry.buffer_bytes = uint64_t(cap_vertices) * (12 + (has_tbn ? tbn_stride : 0) + attrib_stride) + uint64_t(cap_indices) * 4;
		entry.oversized_since_frame = 0;
		entry.indexed = indexed;
		entry.last_tbn_stride = tbn_stride;
		entry.last_attrib_stride = attrib_stride;
		entry.blas_built_once = false;
		entry.displaced = false; // The previous positions are gone with merged_prev_buffer.

		// [float3 pos × cap] + [packed TBN × cap] (if TBN present).
		entry.merged_vtx_buffer = rd->vertex_buffer_create(cap_vertices * (12 + (has_tbn ? tbn_stride : 0)), {}, gpu_buf_flags);
		ERR_FAIL_COND_V(!entry.merged_vtx_buffer.is_valid(), false);
		rd->set_resource_name(entry.merged_vtx_buffer, "RT MM merged vtx [" + itos(cache_key) + "]");

		// attribute_stride bytes per merged vertex.
		entry.merged_attr_buffer = rd->storage_buffer_create(has_attr ? cap_vertices * attrib_stride : MIN_ATTR_BYTES, {}, 0, gpu_buf_flags);
		ERR_FAIL_COND_V(!entry.merged_attr_buffer.is_valid(), false);
		rd->set_resource_name(entry.merged_attr_buffer, "RT MM merged attr [" + itos(cache_key) + "]");

		if (indexed) {
			entry.replicated_idx_buffer = rd->index_buffer_create(cap_indices, RD::INDEX_BUFFER_FORMAT_UINT32, {}, false, gpu_buf_flags);
			ERR_FAIL_COND_V(!entry.replicated_idx_buffer.is_valid(), false);
			rd->set_resource_name(entry.replicated_idx_buffer, "RT MM replicated idx [" + itos(cache_key) + "]");
		}
	}

	// --- The instances' cut-out: the surface's micromap (its LOD's) shared by every instance through an index buffer
	// (merged triangle i references entry i mod the instance's triangle count), so no bake per merged BLAS. ---
	const uint32_t cap_triangles = indexed ? entry.cap_indices / 3 : entry.cap_vertices / 3;
	RID omm_micromap;
	uint32_t omm_level = 0;
	if (p_allow_omm) {
		const RTOmmEntry *omm = _omm_entry(p_mesh_surface, mesh_storage->multimesh_get_mesh(p_mm_rid), p_surface_index, p_surface_counter, p_material, p_mat_data, true, lod);
		if (omm && omm->micromap.is_valid() && rd->acceleration_structure_is_valid(omm->micromap)) {
			omm_micromap = omm->micromap;
			omm_level = omm->level;
		}
	}
	if (entry.blas.is_valid() && !rd->acceleration_structure_is_valid(entry.blas)) {
		// Freed with the micromap it depended on (its entry evicted).
		entry.blas = RID();
		entry.blas_built_once = false;
	}
	if (!first_touch_this_frame && entry.blas.is_valid()) {
		// A later user of the frame (another view, a node with the same material) traces the BLAS as the first built it:
		// the instances listed earlier in the frame name it, and it depends on its micromap index buffer. A micromap that
		// arrived since goes in at the next frame's first touch (PT-SHARED-BLAS-DEFERRED-FREE).
		omm_micromap = entry.built_omm_micromap;
		omm_level = entry.built_omm_level;
	}
	const bool omm_index_stale = omm_micromap.is_valid() &&
			(!entry.omm_index_buffer.is_valid() || entry.omm_index_triangles != cap_triangles || entry.omm_index_period != prim_count);
	if (entry.blas.is_valid() && (entry.built_omm_micromap != omm_micromap || omm_index_stale)) {
		// The geometry description holds the micromap and its indices: a full build of a new BLAS (a refit keeps them).
		// Freed first: the BLAS depends on the index buffer replaced below.
		rd->free_rid(entry.blas);
		entry.blas = RID();
		entry.blas_built_once = false;
	}
	if (omm_index_stale) {
		// The top values of a 16-bit index are special indices, not entries: -1 to -4 (fully transparent, fully opaque,
		// unknown transparent, unknown opaque: D3D12_RAYTRACING_OPACITY_MICROMAP_SPECIAL_INDEX, Vulkan's
		// VkOpacityMicromapSpecialIndexEXT) and -5 (VK_NV_cluster_acceleration_structure's
		// VK_OPACITY_MICROMAP_SPECIAL_INDEX_CLUSTER_GEOMETRY_DISABLE_OPACITY_MICROMAP_NV). Entries 0 to 0xFFFA only.
		const bool use_16bit = prim_count <= 0xFFFBu;
		Vector<uint8_t> omm_indices;
		omm_indices.resize(STEPIFY(cap_triangles * (use_16bit ? 2u : 4u), 4u));
		uint32_t entry_index = 0;
		for (uint32_t t = 0; t < cap_triangles; t++) {
			if (use_16bit) {
				reinterpret_cast<uint16_t *>(omm_indices.ptrw())[t] = uint16_t(entry_index);
			} else {
				reinterpret_cast<uint32_t *>(omm_indices.ptrw())[t] = entry_index;
			}
			entry_index = entry_index + 1 == prim_count ? 0 : entry_index + 1;
		}
		if (entry.omm_index_buffer.is_valid()) {
			rd->free_rid(entry.omm_index_buffer);
		}
		entry.omm_index_buffer = rd->storage_buffer_create(omm_indices.size(), Span<uint8_t>(omm_indices.ptr(), omm_indices.size()), 0,
				RD::BUFFER_CREATION_DEVICE_ADDRESS_BIT | RD::BUFFER_CREATION_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT | RD::BUFFER_CREATION_RAYTRACING_POOL_BIT);
		ERR_FAIL_COND_V(!entry.omm_index_buffer.is_valid(), false);
		rd->set_resource_name(entry.omm_index_buffer, "RT MM merged OMM indices [" + itos(cache_key) + "]");
		entry.omm_index_triangles = cap_triangles;
		entry.omm_index_period = prim_count;
		entry.omm_index_16bit = use_16bit;
	} else if (!omm_micromap.is_valid() && entry.omm_index_buffer.is_valid() && !entry.blas.is_valid()) {
		rd->free_rid(entry.omm_index_buffer);
		entry.omm_index_buffer = RID();
		entry.omm_index_triangles = 0;
		entry.omm_index_period = 0;
	}

	RID src_attr_buf;
	if (has_attr) {
		src_attr_buf = mesh_storage->mesh_surface_get_attribute_buffer(p_mesh_surface);
		ERR_FAIL_COND_V(!src_attr_buf.is_valid(), false);
	} else {
		src_attr_buf = entry.merged_attr_buffer;
	}

	MergeShader::Mode merge_mode = indexed ? MergeShader::MODE_INDEXED : MergeShader::MODE_NON_INDEXED;

	// Pre-validate source vertex buffer before opening the compute list.
	RID vtx_buf = mesh_storage->mesh_surface_get_vertex_buffer(p_mesh_surface);
	ERR_FAIL_COND_V(!vtx_buf.is_valid(), false);
	uint64_t vtx_bda = _buffer_address(vtx_buf);

	// Positions displaced while near the camera go back to rest once it is no longer displaced. A BLAS not built yet is
	// built by whichever user finds it so (a later one when its micromap arrived or was evicted between two views): a new
	// BLAS, which no earlier trace of the frame references.
	const bool needs_rebake = !entry.blas_built_once ||
			(first_touch_this_frame && (transforms_changed || (entry.displaced && !p_displace)));

	// --- Displacement by the material's vertex(), after the merge (_displace_merged_multimeshes()) ---
	if (p_displace && !entry.merged_prev_buffer.is_valid()) {
		// [float3 previous position × cap_vertices] + [float3 rest position × cap_vertices]: the rest positions (mesh space)
		// are what the hit shaders evaluate vertex() on (RT_GEOM_FLAG_DISPLACED), as a displaced surface's.
		entry.merged_prev_buffer = rd->storage_buffer_create(entry.cap_vertices * 24, {}, 0, RD::BUFFER_CREATION_DEVICE_ADDRESS_BIT | RD::BUFFER_CREATION_RAYTRACING_POOL_BIT);
		ERR_FAIL_COND_V(!entry.merged_prev_buffer.is_valid(), false);
		rd->set_resource_name(entry.merged_prev_buffer, "RT MM displaced prev [" + itos(cache_key) + "]");
		entry.displaced = false; // Its previous positions are not written yet.
	}
	// Evaluated after every merge, every frame when vertex() reads the time or the camera, and when the material's
	// parameters vertex() reads (RTMaterialData::vertex_inputs_key), the instance uniforms (godot3d's Rot Blossom grows its MultiMeshes with one) or the global shader
	// parameters vertex() reads change.
	const uint32_t displace_inputs = p_displace ? hash_murmur3_one_64(p_mat_data->vertex_inputs_key, _rt_vertex_uniforms_hash(entry.vertex_uniforms, int32_t(p_instance_uniforms_ofs), p_material_counter, SceneShaderRaytracing::get_singleton()->get_custom_shader_entry(p_mat_data->rt_sbt_offset))) : 0;
	// Once a frame, by its first user; a later view evaluates it if the earlier ones left it as it was (out of their view:
	// out_of_view_update_distance's turns), or if vertex() reads the camera (its own). Its displacement writes the merged
	// vertices the earlier traces read (get_buffers_read_by_address()), which orders the refit after them.
	const bool displaced_this_frame = !first_touch_this_frame && entry.displaced_this_frame;
	const bool displaced_for_view = displaced_this_frame && (!p_camera_dependent || entry.displaced_build == tlas_build_serial);
	// The node's transform is vertex()'s MODEL_MATRIX (and its world with world_vertex_coords): a moved node is evaluated
	// again, as a displaced surface is (process_displaced_surfaces()).
	const bool displace_now = p_displace && (needs_rebake || (!displaced_for_view && (p_reevaluate || !entry.displaced || entry.displaced_inputs != displace_inputs || entry.displaced_transform != p_transform)));

	// --- Single merged dispatch: bake vertices + TBN + attributes + (optional) indices ---
	if (needs_rebake) {
		Vector<RD::Uniform> uniforms;
		{
			auto push_buf = [&](uint32_t binding, RID buf) {
				RD::Uniform u;
				u.uniform_type = RD::UNIFORM_TYPE_STORAGE_BUFFER;
				u.binding = binding;
				u.append_id(buf);
				uniforms.push_back(u);
			};
			push_buf(0, entry.merged_vtx_buffer);
			push_buf(1, p_mm_gpu_buffer);
			push_buf(2, entry.merged_attr_buffer);
			push_buf(3, src_attr_buf);
			if (indexed) {
				push_buf(4, entry.replicated_idx_buffer);
				// Bound, not read through addresses: the graph orders the LOD view's compaction before this pass.
				push_buf(5, lod_view ? lod_view->vertex_remap_buffer : lod_view_dummy_buffer);
				push_buf(6, lod_view ? lod_view->index_buffer : lod_view_dummy_buffer);
			}
		}
		RID set_buffers[7] = {};
		for (const RD::Uniform &u : uniforms) {
			set_buffers[u.binding] = u.get_id(0);
		}
		bool reuse = entry.merge_uniform_set.is_valid() && rd->uniform_set_is_valid(entry.merge_uniform_set) && entry.merge_set_mode == uint32_t(merge_mode);
		for (uint32_t i = 0; i < 7 && reuse; i++) {
			reuse = entry.merge_set_buffers[i] == set_buffers[i];
		}
		if (!reuse) {
			if (entry.merge_uniform_set.is_valid() && rd->uniform_set_is_valid(entry.merge_uniform_set)) {
				rd->free_rid(entry.merge_uniform_set);
			}
			entry.merge_uniform_set = rd->uniform_set_create(uniforms, mm_merge_shader.version_shader[merge_mode], 0);
			ERR_FAIL_COND_V(!entry.merge_uniform_set.is_valid(), false);
			entry.merge_set_mode = uint32_t(merge_mode);
			for (uint32_t i = 0; i < 7; i++) {
				entry.merge_set_buffers[i] = set_buffers[i];
			}
		}
		const RID merge_uniform_set = entry.merge_uniform_set;
		uint32_t mm_stride = mesh_storage->multimesh_get_stride(p_mm_rid);
		uint32_t mm_cur_offset = mesh_storage->multimesh_get_current_instance_offset(p_mm_rid);
		uint32_t tbn_stride_words = tbn_stride / 4;
		// In the merged vertex buffer the TBN block starts after all cap_vertices float3 positions.
		uint32_t dst_tbn_base_words = entry.cap_vertices * 3;

		struct MergePC {
			uint32_t src_vtx_lo, src_vtx_hi;
			// MODE_INDEXED only -- present in struct (uploaded only when indexed):
			uint32_t src_idx_lo, src_idx_hi;
			uint32_t index_count, src_is_16bit;
			uint32_t use_lod_view, pad; // 1: vertices and indices come from the LOD view (bindings 5 and 6).
			// Common tail:
			uint32_t vertex_count, instance_count;
			uint32_t pos_stride_words;
			uint32_t src_tbn_base_words;
			uint32_t tbn_stride_words;
			uint32_t dst_tbn_base_words;
			uint32_t mm_stride, mm_offset;
			uint32_t has_tbn;
			uint32_t attr_stride_words;
			uint32_t compressed;
			float aabb_position[3];
			float aabb_size[3];
			uint32_t cap_vertices, cap_indices;
		} pc;

		pc.src_vtx_lo = uint32_t(vtx_bda);
		pc.src_vtx_hi = uint32_t(vtx_bda >> 32);

		if (indexed) {
			uint64_t src_idx_bda = lod_view ? 0 : _buffer_address(index_buffer);
			pc.src_idx_lo = uint32_t(src_idx_bda);
			pc.src_idx_hi = uint32_t(src_idx_bda >> 32);
			pc.index_count = index_count;
			pc.src_is_16bit = (!lod_view && src_vertex_count <= 65536) ? 1u : 0u;
			pc.use_lod_view = lod_view ? 1u : 0u;
			pc.pad = 0;
		}

		pc.vertex_count = vertex_count;
		pc.instance_count = p_mm_count;
		pc.pos_stride_words = compressed ? 2 : 3;
		pc.src_tbn_base_words = src_tbn_byte_offset / 4;
		pc.tbn_stride_words = tbn_stride_words;
		pc.dst_tbn_base_words = dst_tbn_base_words;
		pc.mm_stride = mm_stride;
		pc.mm_offset = mm_cur_offset;
		pc.has_tbn = has_tbn ? 1u : 0u;
		pc.attr_stride_words = has_attr ? (attrib_stride / 4) : 0u;
		pc.compressed = compressed ? 1u : 0u;
		// The AABB raster decompresses the positions with (RTSurfaceData::aabb_transform for an unmerged surface).
		const AABB surface_aabb = compressed ? mesh_storage->mesh_surface_get_aabb(p_mesh_surface) : AABB();
		for (int axis = 0; axis < 3; axis++) {
			pc.aabb_position[axis] = surface_aabb.position[axis];
			pc.aabb_size[axis] = surface_aabb.size[axis];
		}
		pc.cap_vertices = entry.cap_vertices;
		pc.cap_indices = entry.cap_indices;

		MergeShader::Mode mode = indexed ? MergeShader::MODE_INDEXED : MergeShader::MODE_NON_INDEXED;
		rd->compute_list_bind_compute_pipeline(p_compute_list, mm_merge_shader.pipeline[mode]);
		rd->compute_list_bind_uniform_set(p_compute_list, merge_uniform_set, 0);
		if (indexed) {
			rd->compute_list_set_push_constant(p_compute_list, &pc, sizeof(MergePC));
		} else {
			// Re-pack the non-indexed PC so that the common tail follows
			// src_vtx_lo/hi without the index gap.
			struct MergePCNonIndexed {
				uint32_t src_vtx_lo, src_vtx_hi;
				uint32_t vertex_count, instance_count;
				uint32_t pos_stride_words;
				uint32_t src_tbn_base_words;
				uint32_t tbn_stride_words;
				uint32_t dst_tbn_base_words;
				uint32_t mm_stride, mm_offset;
				uint32_t has_tbn;
				uint32_t attr_stride_words;
				uint32_t compressed;
				float aabb_position[3];
				float aabb_size[3];
				uint32_t cap_vertices, cap_indices;
			} pc_ni;
			pc_ni.src_vtx_lo = pc.src_vtx_lo;
			pc_ni.src_vtx_hi = pc.src_vtx_hi;
			pc_ni.vertex_count = pc.vertex_count;
			pc_ni.instance_count = pc.instance_count;
			pc_ni.pos_stride_words = pc.pos_stride_words;
			pc_ni.src_tbn_base_words = pc.src_tbn_base_words;
			pc_ni.tbn_stride_words = pc.tbn_stride_words;
			pc_ni.dst_tbn_base_words = pc.dst_tbn_base_words;
			pc_ni.mm_stride = pc.mm_stride;
			pc_ni.mm_offset = pc.mm_offset;
			pc_ni.has_tbn = pc.has_tbn;
			pc_ni.attr_stride_words = pc.attr_stride_words;
			pc_ni.compressed = pc.compressed;
			memcpy(pc_ni.aabb_position, pc.aabb_position, sizeof(pc.aabb_position));
			memcpy(pc_ni.aabb_size, pc.aabb_size, sizeof(pc.aabb_size));
			pc_ni.cap_vertices = pc.cap_vertices;
			pc_ni.cap_indices = pc.cap_indices;
			rd->compute_list_set_push_constant(p_compute_list, &pc_ni, sizeof(MergePCNonIndexed));
		}

		// Single thread count: every thread processes one vertex (idx < N*V)
		// and -- for MODE_INDEXED -- one output index (idx < N*I) using disjoint
		// destination buffers, so no in-shader barrier is required. A build also writes the unused vertices and indices
		// up to the capacity; a refit leaves them as they are.
		uint32_t thread_count = entry.blas_built_once ? MAX(used_vertices, used_indices) : MAX(entry.cap_vertices, entry.cap_indices);
		// The mesh's vertex and index buffers are read through their addresses (push constants): declared, as the TLAS
		// expansion declares the MultiMesh buffers, so that the graph orders this pass after their updates
		// (mesh_surface_update_vertex_region() / _index_region(), which bump the surface's counter and so rebake here in the
		// same frame) with the barrier it needs. A LOD view's are bound (bindings 5 and 6).
		rd->compute_list_add_buffer_dependency(p_compute_list, vtx_buf, false);
		if (indexed && !lod_view) {
			rd->compute_list_add_buffer_dependency(p_compute_list, index_buffer, false);
		}
		_rt_dispatch_linear(rd, p_compute_list, thread_count);
	}

	// --- Build or refit the merged BLAS (uses merged_vtx_buffer for positions) ---
	if (!entry.blas.is_valid()) {
		RD::AccelerationStructureGeometry as_geom;
		as_geom.type = RD::AccelerationStructureGeometry::TYPE_TRIANGLES;
		as_geom.geometry.triangles.vertex_buffer = entry.merged_vtx_buffer;
		as_geom.geometry.triangles.vertex_stride = 12; // float3, positions section only
		as_geom.geometry.triangles.vertex_count = entry.cap_vertices;
		as_geom.geometry.triangles.vertex_format = RD::DATA_FORMAT_R32G32B32_SFLOAT;

		if (indexed) {
			as_geom.geometry.triangles.index_buffer = entry.replicated_idx_buffer;
			as_geom.geometry.triangles.index_count = entry.cap_indices;
		}

		if (omm_micromap.is_valid()) {
			as_geom.geometry.triangles.opacity_micromap = omm_micromap;
			as_geom.geometry.triangles.opacity_micromap_index_buffer = entry.omm_index_buffer;
			as_geom.geometry.triangles.opacity_micromap_index_format = entry.omm_index_16bit ? RD::INDEX_BUFFER_FORMAT_UINT16 : RD::INDEX_BUFFER_FORMAT_UINT32;
			RD::OpacityMicromapUsage usage;
			usage.count = cap_triangles;
			usage.subdivision_level = omm_level;
			usage.format = RD::OPACITY_MICROMAP_FORMAT_4_STATE;
			as_geom.geometry.triangles.opacity_micromap_usages.push_back(usage);
		}
		entry.built_omm_micromap = omm_micromap;
		entry.built_omm_level = omm_level;

		BitField<RD::AccelerationStructureFlagBits> as_flags =
				RD::ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT |
				RD::ACCELERATION_STRUCTURE_ALLOW_UPDATE_BIT;
		entry.blas = rd->blas_create({ &as_geom, 1 }, as_flags);
		ERR_FAIL_COND_V(!entry.blas.is_valid(), false);
		rd->set_resource_name(entry.blas, "RT MM merged BLAS [" + itos(cache_key) + (omm_micromap.is_valid() ? "] OMM" : "]"));
	}

	if (needs_rebake || displace_now) {
		// RT_BLAS_UPDATE_REBUILD: built again instead of refit (the merge wrote every vertex and index up to the capacity at
		// the first build, so a build reads defined data). The first displaced frame after rest positions (the program just
		// compiled, or the camera came within multimesh_displacement_distance) moves every vertex away from what the BLAS
		// was built for: built again too, as NVIDIA's RTX best practices ask for large deformations (a refit keeps the
		// rest topology's bounding volumes). Both lists are built after _displace_merged_multimeshes().
		const bool leaves_rest = displace_now && !entry.displaced;
		if (!entry.blas_built_once || p_rebuild_only || leaves_rest) {
			r_dirty_blas_list.push_back(entry.blas);
			entry.blas_built_once = true;
		} else {
			r_dirty_blas_update_list.push_back(entry.blas);
		}
		render_info_counters.dynamic_updated++;
	}
	if (needs_rebake) {
		entry.cached_mm_last_change = mm_last_change;
		render_info_counters.rebakes++;
		render_info_counters.rebake_vertices += used_vertices;
	}
	if (displace_now) {
		render_info_counters.captured++;
		render_info_counters.captured_vertices += uint64_t(p_mm_count) * vertex_count;
		MMDisplaceRequest request;
		request.entry = slots[p_slot];
		request.merged_vtx_buffer = entry.merged_vtx_buffer;
		request.merged_prev_buffer = entry.merged_prev_buffer;
		request.mm_gpu_buffer = p_mm_gpu_buffer;
		request.remap_buffer = lod_view ? lod_view->vertex_remap_buffer : RID();
		request.mesh_surface = p_mesh_surface;
		request.mm_count = p_mm_count;
		request.vertex_count = vertex_count;
		request.mm_stride = mesh_storage->multimesh_get_stride(p_mm_rid);
		// Both halves, as _set_multimesh_instance_data() reads them: equal where the instances did not change this frame.
		mesh_storage->_multimesh_get_motion_vectors_offsets(p_mm_rid, request.mm_offset, request.mm_prev_offset);
		// The 3D layout: 12 floats of transform, then 4 of color and 4 of custom data when used.
		const bool mm_colors = mesh_storage->multimesh_uses_colors(p_mm_rid);
		request.mm_color_offset = mm_colors ? 12 : UINT32_MAX;
		request.mm_custom_offset = mesh_storage->multimesh_uses_custom_data(p_mm_rid) ? (mm_colors ? 16 : 12) : UINT32_MAX;
		request.rest_offset = entry.cap_vertices * 3;
		request.mat_data = p_mat_data;
		request.transform = p_transform;
		request.prev_transform = p_prev_transform;
		request.instance_uniforms_ofs = p_instance_uniforms_ofs;
		mm_displace_requests.push_back(request);
	}
	if (first_touch_this_frame || needs_rebake || displace_now) {
		entry.displaced = p_displace;
		entry.displaced_this_frame = displace_now;
	}
	if (displace_now) {
		entry.displaced_inputs = displace_inputs;
		entry.displaced_transform = p_transform;
		entry.displaced_build = tlas_build_serial;
	}

	// --- Populate r_surf_data from the metadata already computed above, then override merged buffer addresses.
	*r_surf_data = meta_sd;
	r_surf_data->blas = entry.blas;
	r_surf_data->is_compressed = false;
	r_surf_data->aabb_transform = Transform3D();

	RT_GeometryData &geom = r_surf_data->geometry;

	// Point vertex address at merged buffer (positions + TBN all baked world-space).
	geom.vertex_buffer_address = _buffer_address(entry.merged_vtx_buffer);
	geom.vertex_count = p_mm_count * vertex_count;
	geom.position_stride = 12; // float3, uncompressed
	geom.flags &= ~RT_GEOM_FLAG_COMPRESSED;
	if (entry.displaced_this_frame) {
		// Moving with its vertex() this frame: the previous positions give the motion vectors.
		const uint64_t prev_address = _buffer_address(entry.merged_prev_buffer);
		geom.flags |= RT_GEOM_FLAG_DEFORMED;
		geom.prev_vertex_buffer_address_lo = static_cast<uint32_t>(prev_address & 0xFFFFFFFFULL);
		geom.prev_vertex_buffer_address_hi = static_cast<uint32_t>(prev_address >> 32);
	}
	if (entry.displaced && entry.merged_prev_buffer.is_valid()) {
		// The BLAS holds vertex()'s output: the hit shaders evaluate vertex() again on the rest positions, written by the
		// displacement after the previous ones (mesh space: no instance transform to undo).
		const uint64_t rest_address = _buffer_address(entry.merged_prev_buffer) + uint64_t(entry.cap_vertices) * 12;
		geom.flags |= RT_GEOM_FLAG_DISPLACED;
		geom.rest_vertex_buffer_address_lo = static_cast<uint32_t>(rest_address & 0xFFFFFFFFULL);
		geom.rest_vertex_buffer_address_hi = static_cast<uint32_t>(rest_address >> 32);
	}

	// TBN section starts after all positions in the merged vertex buffer.
	if (has_tbn) {
		uint32_t tbn_base = entry.cap_vertices * 12;
		geom.normal_byte_offset = tbn_base;
		geom.normal_stride = tbn_stride; // A tangent is at +4 from its normal, in the same stride.
	}

	// Point attribute address at fully replicated attribute buffer.
	if (has_attr && entry.merged_attr_buffer.is_valid()) {
		geom.attribute_buffer_address = _buffer_address(entry.merged_attr_buffer);
	}

	// Its instances' COLOR, INSTANCE_CUSTOM and motion, read from the MultiMesh buffer: instance = merged vertex / vertex_count.
	if (_set_multimesh_instance_data(geom, p_mm_rid, p_mm_gpu_buffer, vertex_count)) {
		multimesh_buffers_read_this_frame.push_back(p_mm_gpu_buffer);
	}

	// VERTEX_ID: merged vertex % vertex_count, then the source mesh's vertex when a LOD kept only some of them.
	const uint64_t remap_address = lod_view ? _buffer_address(lod_view->vertex_remap_buffer) : geom.vertex_buffer_address;
	geom.multimesh_vertex_remap_address_lo = uint32_t(remap_address);
	geom.multimesh_vertex_remap_address_hi = uint32_t(remap_address >> 32);

	// Point index address at the replicated (uint32) index buffer.
	if (indexed && entry.replicated_idx_buffer.is_valid()) {
		geom.index_buffer_address = _buffer_address(entry.replicated_idx_buffer);
		geom.index_format = RT_INDEX_FORMAT_UINT32; // always uint32 in replicated buffer
	} else {
		geom.index_format = RT_INDEX_FORMAT_NONE;
		_rt_set_unindexed_index_address(geom);
	}
	r_surf_data->primitive_count = p_mm_count * prim_count;

	return true;
}

// ---------------------------------------------------------------------------
// TLAS creation (main entry point per frame)
// ---------------------------------------------------------------------------

_FORCE_INLINE_ static uint32_t _rt_indices_to_primitives(RSE::PrimitiveType p_primitive, uint32_t p_indices) {
	static const uint32_t divisor[RSE::PRIMITIVE_MAX] = { 1, 2, 1, 3, 1 };
	static const uint32_t subtractor[RSE::PRIMITIVE_MAX] = { 0, 0, 1, 0, 2 };
	return (p_indices - subtractor[p_primitive]) / divisor[p_primitive];
}

// The camera the billboard and fixed_size render modes face, as NVIDIA's _rt_billboard_camera() (render_raytracing.cpp:233
// @49a825dc52): raster's billboard_inc.glsl takes the main camera's (MAIN_CAM_INV_VIEW_MATRIX) for every pass, so every
// ray meets the billboard the camera sees, shadow rays too.
static RenderingBillboard::Camera _billboard_camera(const Transform3D &p_transform, const Projection &p_projection) {
	RenderingBillboard::Camera camera;
	camera.transform = p_transform;
	camera.orthogonal = p_projection.is_orthogonal();
	camera.projection_y_scale = p_projection.columns[1][1];
	return camera;
}

// rendering/pathtracing/trace_gpu_particles: what the expand pass applies to each particle of a draw pass, the billboard and
// fixed_size render modes with RenderingBillboard's terms for the current and the previous camera (raytracing_tlas_expand.glsl
// particle_world_transform(), billboard_inc.glsl's GPU mirror for a whole instance).
static RT_TlasExpandParticles _particles_expand_data(const RenderingBillboard::Settings &p_settings, const RenderingBillboard::Camera &p_camera, const RenderingBillboard::Camera &p_prev_camera) {
	RT_TlasExpandParticles data = {};
	data.flags[0] = RT_EXPAND_PARTICLES;
	if (p_settings.mode != RenderingBillboard::MODE_DISABLED) {
		data.flags[0] |= RT_EXPAND_BILLBOARD;
		if (p_settings.mode == RenderingBillboard::MODE_PARTICLES) {
			data.flags[0] |= RT_EXPAND_BILLBOARD_ROTATION;
		}
		if (p_settings.keep_scale) {
			data.flags[0] |= RT_EXPAND_BILLBOARD_KEEP_SCALE;
		}
	}
	if (p_settings.fixed_size) {
		data.flags[0] |= RT_EXPAND_FIXED_SIZE;
	}
	auto store = [&](const RenderingBillboard::Camera &p_cam, float *r_basis, float *r_fixed_size) {
		const Basis basis = RenderingBillboard::facing_basis(p_settings.mode, p_cam.transform.basis);
		for (int c = 0; c < 3; c++) {
			const Vector3 column = basis.get_column(c);
			r_basis[c * 4 + 0] = float(column.x);
			r_basis[c * 4 + 1] = float(column.y);
			r_basis[c * 4 + 2] = float(column.z);
			r_basis[c * 4 + 3] = 0.0f;
		}
		const RenderingBillboard::FixedSizeScale scale = RenderingBillboard::fixed_size_scale(p_cam);
		r_fixed_size[0] = float(scale.gradient.x);
		r_fixed_size[1] = float(scale.gradient.y);
		r_fixed_size[2] = float(scale.gradient.z);
		r_fixed_size[3] = float(scale.offset);
	};
	store(p_camera, data.basis, data.fixed_size);
	store(p_prev_camera, data.prev_basis, data.prev_fixed_size);
	return data;
}

RTViewportState *RenderRaytracing::build_tlas(const RenderDataRD *p_render_data, uint32_t p_rt_flags, bool p_shadows_only) {
	// Before any early return: no surface counts as peeled by a build that put nothing in the TLAS.
	tlas_build_serial++;
	if (!p_render_data || !p_render_data->rt_instances) {
		return nullptr;
	}
	{
		const uint32_t frame = RSG::rasterizer->get_frame_number();
		if (frame - omm_sweep_frame >= 60) {
			omm_sweep_frame = frame;
			_omm_evict(false);
		}
	}

	RTViewportState *state = _get_or_create_viewport_state(p_render_data);
	if (!state) {
		return nullptr;
	}

	prepare_frame();
	state->reflected_lights.clear();
	const bool reflect_effects = !p_shadows_only && p_render_data->environment.is_valid() && RendererEnvironmentStorage::get_singleton()->environment_get_pathtracing_effect_reflections(p_render_data->environment);
	last_trace_frame = MAX(RSG::rasterizer->get_frame_number(), 1u);

	// Marks the bundle used (its base is built: the caller traces only with a ready variant); live_ready_mask drives TLAS
	// inclusion below.
	SceneShaderRaytracing *rt_shader_singleton = SceneShaderRaytracing::get_singleton();
	if (!p_shadows_only) {
		rt_shader_singleton->ensure_pipeline_bundle(p_rt_flags);
		state->traced_rt_flags = p_rt_flags;
		state->has_traced = true;
	}

	render_info_counters = RenderInfoCounters();
	merged_displaced_records.clear();
	material_uniforms_err = OK;
	const uint32_t current_frame = RSG::rasterizer->get_frame_number();
	Ref<RenderForwardClustered::RenderBufferDataForwardClustered> rb_data;
	if (p_render_data->render_buffers.is_valid()) {
		rb_data = p_render_data->render_buffers->get_custom_data(RB_SCOPE_FORWARD_CLUSTERED);
	}
	const uint64_t picture_changed_since = rb_data.is_valid() ? rb_data->dlss_rr_frame : UINT64_MAX;

	// Out of view, geometry that keeps deforming (skinning, blend shapes, the wind on merged MultiMeshes) is updated, and
	// its BLAS refit, every frame within out_of_view_update_distance of the camera and every N frames beyond, N growing
	// with the distance: Unreal's dynamic geometry update budget for ray tracing. What is in view is updated every frame,
	// so primary visibility never lags; only reflections and shadows of what is out of view and far do. The instances take
	// turns, and the motion between two updates is reported on the update frame. The dynamic BLAS budgets, when set, hold
	// what is due past them (_schedule_dynamic_updates()).
	static const float out_of_view_update_distance = GLOBAL_GET("rendering/pathtracing/out_of_view_update_distance");
	UpdateTurns turns;
	turns.reflect_effects = reflect_effects;
	struct SourceLink {
		RID light;
		RID instance;
		bool automatic;
	};
	LocalVector<SourceLink> specular_links;
	// Resolve once per view, before vertex displacement. Opaque emitters keep their usual BLAS and ray mask.
	// Do not put every emissive surface (or every MultiMesh element) in a per-view set.
	if (reflect_effects && p_render_data->rt_lights) {
		RendererRD::LightStorage *ls = RendererRD::LightStorage::get_singleton();
		const PagedArray<RID> &lights = *p_render_data->rt_lights;
		for (uint32_t li = 0; li < lights.size(); li++) {
			const RID base = ls->light_instance_get_base_light(lights[li]);
			bool automatic = false;
			const RID source = ls->light_omni_get_reflection_source(base, automatic);
			if (source.is_valid() && ls->light_get_param(base, RSE::LIGHT_PARAM_ENERGY) > 0.0f) {
				UpdateTurns::Source &entry = turns.linked_sources[source];
				if (ls->light_get_param(base, RSE::LIGHT_PARAM_SPECULAR) > 0.0f) {
					entry.specular = true;
					entry.explicit_specular |= !automatic;
					specular_links.push_back({ lights[li], source, automatic });
				}
			}
		}
	}
	turns.update_distance = out_of_view_update_distance;
	turns.camera_origin = p_render_data->scene_data->cam_transform.origin;
	turns.frame = current_frame;
	if (out_of_view_update_distance > 0.0f || _dynamic_budgets_enabled()) {
		turns.view_planes = p_render_data->scene_data->cam_projection.get_projection_planes(p_render_data->scene_data->cam_transform);
		if (!p_render_data->scene_data->cam_projection.get_endpoints(p_render_data->scene_data->cam_transform, turns.view_points)) {
			turns.view_planes.clear();
		}
	}
	_displace_surfaces(p_render_data, turns);

	RendererRD::MeshStorage *mesh_storage = RendererRD::MeshStorage::get_singleton();
	RendererRD::MaterialStorage *material_storage = RendererRD::MaterialStorage::get_singleton();
	LocalVector<RID> dirty_blas_list;
	LocalVector<RID> dirty_blas_update_list;
	out_of_view_deferred = 0;
	// An instance of the TLAS waits for its material's hit group: those nearest the camera are compiled first.
	const Vector3 request_origin = p_render_data->scene_data->cam_transform.origin;
	auto request_hit_group = [&](uint32_t p_slot_index, const AABB &p_aabb) {
		const float distance = Vector3().max(p_aabb.position - request_origin).max(request_origin - (p_aabb.position + p_aabb.size)).length();
		SceneShaderRaytracing::get_singleton()->request_hit_group(p_slot_index, distance);
	};

	uint32_t tlas_instance_count = 0;
	uint32_t tlas_primitive_count = 0;
	uint32_t rt_blas_builds = 0;
	uint32_t rt_blas_refits = 0;
	uint32_t rt_triangles_built = 0;
	uint32_t rt_triangles_refit = 0;
	const bool collect_render_info = (p_render_data->render_info != nullptr);

	// Which rays see an instance, from its cast_shadow setting and its shadow_renderers (path tracer bit), as
	// RendererSceneCull::is_shadow_cast_by() gives them.
	auto instance_mask = [](const RenderGeometryInstanceBase *p_instance) -> uint8_t {
		uint8_t mask = p_instance->rt_shadows_only ? 0 : RT_INSTANCE_MASK_CAMERA;
		if (p_instance->rt_shadow_caster) {
			mask |= RT_INSTANCE_MASK_SHADOW;
			if (p_instance->data->cast_shadows == RSE::SHADOW_CASTING_SETTING_DOUBLE_SIDED) {
				mask |= RT_INSTANCE_MASK_DOUBLE_SIDED_SHADOW;
			}
		}
		return mask;
	};
	// Commit the link only when the source itself enters this view's TLAS. A culled, shadow-only or
	// still compiling source leaves the light unchanged. The same rule applies to every MultiMesh path.
	auto mark_source = [&](const RenderForwardClustered::GeometryInstanceSurfaceDataCache *p_surf, RT_GeometryData &r_geometry, bool p_ready) {
		if (!p_ready || specular_links.is_empty() || p_surf->owner->rt_shadows_only || !p_surf->shader) {
			return;
		}
		const bool effect = _front_layer_surface(p_surf) && turns.is_reflected_effect(p_surf);
		if (!effect && !p_surf->shader->rt_emitter()) {
			return;
		}
		UpdateTurns::Source *source = turns.linked_sources.getptr(p_surf->owner->scene_instance);
		if (source && (effect ? source->specular : source->explicit_specular && !_front_layer_surface(p_surf))) {
			r_geometry.flags |= RT_GEOM_FLAG_REFLECTED_SOURCE;
			source->traced_effect |= effect;
			source->traced_opaque |= !effect;
		}
	};
	auto surface_mask = [&](const RenderForwardClustered::GeometryInstanceSurfaceDataCache *p_surf, RT_GeometryData &r_geometry, bool p_ready) -> uint8_t {
		mark_source(p_surf, r_geometry, p_ready);
		if (_front_layer_surface(p_surf) && turns.is_reflected_effect(p_surf)) {
			r_geometry.flags |= RT_GEOM_FLAG_REFLECTED_EFFECT | (_peel_blend(p_surf->shader) << RT_GEOM_PEEL_BLEND_SHIFT);
			return RT_INSTANCE_MASK_REFLECTED_EFFECT;
		}
		return instance_mask(p_surf->owner);
	};
	// rendering/visibility_range/dithered_fade: in a view whose raster passes dither the visibility range fades, the camera
	// rays keep or drop an instance fading through its range against the same noise threshold (visibility_fade_drops(),
	// raytracing_shade_inc.glsl); they all kept it until it left its range, where it then disappeared at once. The other
	// rays see it whole, as raster's shadow passes draw it. For RT_GeometryData::visibility_fade of each of its records.
	const bool dither_fades = owner->_view_dithers_visibility_range_fades(p_render_data);
	const Vector3 fade_camera_origin = p_render_data->scene_data->cam_transform.origin;
	auto visibility_fade = [dither_fades, fade_camera_origin](const RenderForwardClustered::GeometryInstanceForwardClustered *p_instance) -> uint32_t {
		if (!dither_fades || !(p_instance->fade_near || p_instance->fade_far || p_instance->parent_fade_alpha < 1.0f)) {
			return 0;
		}
		bool dither_fade = false;
		const float fade_alpha = RenderForwardClustered::_instance_fade_alpha(p_instance, fade_camera_origin, true, dither_fade);
		return dither_fade ? (RT_VISIBILITY_FADE_DITHERED | uint32_t(fade_alpha * 255.0)) : 0;
	};
	// rendering/textures/streaming/enabled: RT_GeometryData::material_feedback of each traced surface, its material
	// registered with this frame's feedback buffer as raster's fill registers the ones it draws (_fill_instance_data()).
	// The slot is the material's (stable); the registration is per frame, and the path tracer draws what raster skips.
#ifdef MODULE_TEXTURE_STREAMING_ENABLED
	const bool streaming_feedback = SceneShaderRaytracing::texture_streaming_feedback() && TextureStreaming::get_singleton() && TextureStreaming::get_singleton()->feedback_buffer_get_uniform_rid().is_valid();
#endif
	auto material_feedback = [&](const RenderForwardClustered::GeometryInstanceSurfaceDataCache *p_surf) -> uint32_t {
#ifdef MODULE_TEXTURE_STREAMING_ENABLED
		if (!streaming_feedback || !p_surf->material || p_surf->material->material_feedback_rid.is_null()) {
			return 0;
		}
		const uint32_t slot = TextureStreaming::get_singleton()->feedback_buffer_material_index(p_surf->material->material_feedback_rid);
		return slot == UINT32_MAX ? 0 : slot + 1;
#else
		return 0;
#endif
	};
	// rendering/pathtracing/shadow_groups (RT_SHADOW_GROUPS): the instances that cast shadows on SELF_SHADOWING ones only.
	// The ray traced shadows of a rasterized view (p_shadows_only) always take them: they stand in for shadow maps, which
	// honor Light3D.shadow_caster_mask.
	const bool shadow_groups = (p_rt_flags & SceneShaderRaytracing::RT_FLAG_SHADOW_GROUPS) || p_shadows_only;
	auto shadow_group_flags = [shadow_groups](const RenderGeometryInstanceBase *p_instance) -> uint32_t {
		if (!p_instance->rt_self_shadowing || !p_instance->rt_shadow_caster) {
			return 0;
		}
		if (!shadow_groups) {
			WARN_PRINT_ONCE("A GeometryInstance3D uses SHADOW_CASTING_SETTING_SELF_SHADOWING, but rendering/pathtracing/shadow_groups is disabled: the path tracer casts its shadows on everything.");
			return 0;
		}
		return RT_GEOM_FLAG_SELF_SHADOWING;
	};

	// The facing of an instance's triangles traced with p_tlas_transform, as raster culls and reports it. p_instance_mirror
	// is the mirror flag raster draws the instance with; raster also mirrors the screen winding for a mirrored camera.
	const bool camera_mirror = p_render_data->scene_data->cam_transform.basis.determinant() < 0;
	const bool preserve_front_facing = owner->is_front_facing_preserved_when_mirrored();
	auto triangle_facing = [&](const SceneShaderForwardClustered::ShaderData *p_shader, bool p_instance_mirror, const Transform3D &p_tlas_transform) -> RTTriangleFacing {
		const RSE::CullMode cull_mode = p_shader ? p_shader->rt_cull_mode() : RSE::CULL_MODE_BACK;
		const bool screen_mirrored = p_instance_mirror != camera_mirror && !preserve_front_facing;
		return rt_triangle_facing(cull_mode, p_instance_mirror != (p_tlas_transform.basis.determinant() < 0), screen_mirrored);
	};

	// The pixels that p_aabb covers once transformed by p_transform, none when it is out of the view: its edges clipped by the
	// near plane, where the front layer rays start (front_layer_tmin()), then projected, without the jitter, which the margin covers.
	const Rect2i view_rect = p_render_data->render_buffers.is_valid() ? Rect2i(Point2i(), p_render_data->render_buffers->get_internal_size()) : Rect2i();
	auto screen_bounds = [&](const AABB &p_aabb, const Transform3D &p_transform) -> Rect2i {
		static constexpr real_t MARGIN = 2.0; // The jitter, and the rounding.
		const Transform3D &camera = p_render_data->scene_data->cam_transform;
		const real_t z_near = p_render_data->scene_data->z_near;
		Vector2 from = view_rect.size;
		Vector2 to;
		auto add_point = [&](const Vector3 &p_view_point) {
			const Vector4 clip = p_render_data->scene_data->cam_projection.xform(Vector4(p_view_point.x, p_view_point.y, p_view_point.z, 1.0));
			const Vector2 pixel = Vector2(clip.x / clip.w * 0.5 + 0.5, 0.5 - clip.y / clip.w * 0.5) * view_rect.size;
			from = from.min(pixel);
			to = to.max(pixel);
		};
		Vector3 corners[8];
		for (int i = 0; i < 8; i++) {
			corners[i] = camera.xform_inv(p_transform.xform(p_aabb.get_endpoint(i)));
		}
		for (int i = 0; i < 8; i++) {
			const real_t depth = -corners[i].z - z_near;
			if (depth >= 0.0) {
				add_point(corners[i]);
			}
			for (int axis = 1; axis < 8; axis <<= 1) { // AABB::get_endpoint(): one bit per axis.
				const real_t other_depth = -corners[i | axis].z - z_near;
				if (!(i & axis) && (depth >= 0.0) != (other_depth >= 0.0)) {
					add_point(corners[i].lerp(corners[i | axis], depth / (depth - other_depth)));
				}
			}
		}
		from = (from - Vector2(MARGIN, MARGIN)).floor().max(Vector2());
		to = (to + Vector2(MARGIN, MARGIN)).ceil().min(view_rect.size);
		return from.x < to.x && from.y < to.y ? Rect2i(from, to - from) : Rect2i();
	};

	// -----------------------------------------------------------------------
	// Phase 1: CPU / buffer-update work
	// -----------------------------------------------------------------------
	struct PendingMMSurface {
		RID mm_rid;
		RID mm_gpu_buffer;
		const RenderForwardClustered::GeometryInstanceSurfaceDataCache *mm_surf;
		void *mesh_surface;
		uint32_t mm_count;
		uint32_t surface_index;
		uint32_t surface_counter;
		uint32_t lod;
		const RTLodView *lod_view;
		uint32_t mm_slot; // Its merged entry (_merged_mm_slots()).
		bool displace; // Its material's vertex() moves it and it is near enough.
		bool reevaluate; // That vertex() reads the time or the camera.
		bool camera_dependent; // That vertex() reads the camera.
		bool rebuild_only; // RT_BLAS_UPDATE_REBUILD (_rt_blas_update()).
		uint16_t material_counter; // The material's version, for _rt_vertex_uniforms_hash()'s cache.
		Transform3D instance_transform;
		Transform3D prev_instance_transform;
		bool transform_moved;
		RTMaterialData *mat_data;
		RID material_rid;
		bool material_ready; // Not the stand-in of a hit group still compiling.
		uint32_t inst_flags;
		bool per_instance; // One TLAS instance per instance (_build_tlas_with_expanded_multimeshes()), not a merged BLAS.
		// A GPUParticles3D's draw pass (rendering/pathtracing/trace_gpu_particles): mm_rid is the particles, mm_gpu_buffer
		// their instance buffer, always one TLAS instance per particle.
		bool particles = false;
		RT_TlasExpandParticles particle_data = {};
	};
	// Kept from one build to the next: grown again every frame, its ~2,000 entries of godot3d's village were reallocated
	// and copied several times a build.
	thread_local LocalVector<PendingMMSurface> pending_mm_surfaces;
	pending_mm_surfaces.clear();

	const PagedArray<RenderGeometryInstance *> &rt_instances = *p_render_data->rt_instances;
	for (uint32_t i = 0; i < (uint32_t)rt_instances.size(); i++) {
		const RenderForwardClustered::GeometryInstanceForwardClustered *inst =
				static_cast<const RenderForwardClustered::GeometryInstanceForwardClustered *>(rt_instances[i]);
		if (!inst || !inst->data) {
			continue;
		}
		const Transform3D &instance_transform = inst->transform;

		// Determine previous-frame transform for motion vectors.
		const Transform3D &prev_instance_transform =
				(inst->transform_status == RenderForwardClustered::GeometryInstanceForwardClustered::TransformStatus::TELEPORTED)
				? inst->transform
				: inst->prev_transform;

		// Handle procedural RT instances (intersection shaders).
		if (inst->rt_procedural) {
			SceneShaderRaytracing *rt_shader = SceneShaderRaytracing::get_singleton();
			RTProceduralState *ps = inst->rt_procedural;

			// Intersection code comes from ShaderMaterial on material_override.
			if (!inst->data || !inst->data->material_override.is_valid()) {
				continue;
			}
			RID proc_material_rid = inst->data->material_override;
			uint32_t shader_id = material_storage->material_get_shader_id(proc_material_rid);
			if (shader_id == 0) {
				continue;
			}

			if (p_shadows_only) {
				// A ray query cannot run its intersection code: it casts no ray traced shadow.
				continue;
			}
			uint32_t hg_index = rt_shader->register_procedural_shader(shader_id, proc_material_rid);
			if (hg_index == 0) {
				continue;
			}
			if (!rt_shader->is_hg_ready_in_bundle(hg_index, p_rt_flags)) {
				// Failed to compile for this variant: not traced (no hit group 0 for an AABB), and not waited for.
				if (!rt_shader->is_hg_failed_in_bundle(hg_index, p_rt_flags)) {
					request_hit_group(hg_index, inst->transformed_aabb);
					render_info_counters.pending_surfaces++;
				}
				continue;
			}

			if (ps->dirty) {
				uint32_t pre_proc_build_size = dirty_blas_list.size();
				ps->dirty = update_procedural_blas(ps, dirty_blas_list) != OK;
				if (collect_render_info) {
					rt_blas_builds += dirty_blas_list.size() - pre_proc_build_size;
				}
			}

			if (ps->blas.is_valid()) {
				blass.push_back(ps->blas);
				blas_transforms.push_back(instance_transform);
				sbt_offsets.push_back(hg_index);

				RT_GeometryData geom = {};
				geom.flags = RT_GEOM_FLAG_PROCEDURAL;
				geom.vertex_buffer_address = ps->gpu_buffer_address;
				geom.aabb_size_x = (float)ps->culling_aabb.size.x;
				geom.aabb_size_y = (float)ps->culling_aabb.size.y;
				geom.aabb_size_z = (float)ps->culling_aabb.size.z;
				geom.layer_mask = inst->layer_mask;
				geom.visibility_fade = visibility_fade(inst);
				geom.flags |= shadow_group_flags(inst);
				geometry_data.push_back(geom);

				if (inst->transform_status == RenderForwardClustered::GeometryInstanceForwardClustered::TransformStatus::MOVED) {
					motion_indices.push_back((int32_t)motion_transforms.size());
					RT_InstanceMotionData motion = {};
					RendererRD::MaterialStorage::store_transform_transposed_3x4(prev_instance_transform, motion.prev_object_to_world);
					motion_transforms.push_back(motion);
				} else {
					motion_indices.push_back(-1);
				}

				// Material for procedural geometry (already validated above).
				uint16_t proc_mat_counter = material_storage->material_get_rt_invalidation_counter(proc_material_rid);
				RTMaterialData *proc_mat_data = process_material(proc_material_rid, proc_mat_counter);
				material_data.push_back(proc_mat_data->data);
				material_data[material_data.size() - 1].instance_uniforms_ofs = uint32_t(inst->shader_uniforms_offset);

				// Procedural instances disable triangle culling. They are opaque unless the material cuts out: an opaque
				// hit runs no any-hit shader (Vulkan spec "Ray Opacity Culling", DXR spec "Any hit shaders"), so a
				// forced opaque instance ignored ALPHA_SCISSOR_THRESHOLD and discard.
				uint32_t inst_flags = RD::ACCELERATION_STRUCTURE_INSTANCE_TRIANGLE_FACING_CULL_DISABLE_BIT;
				const SceneShaderRaytracing::CustomShaderEntry *proc_entry = rt_shader->get_custom_shader_entry(hg_index);
				if (!proc_entry || !proc_entry->uses_alpha_clip) {
					inst_flags |= RD::ACCELERATION_STRUCTURE_INSTANCE_FORCE_OPAQUE_BIT;
				}
				instance_flags.push_back(inst_flags);
				// A ray query only reports an AABB candidate: the shader must find the hit itself
				// (rayQueryGenerateIntersectionEXT, CommitProceduralPrimitiveHit), and the intersection is this material's
				// code, which only its hit group has. The ray query loops trace these bits with traceRay instead.
				uint8_t proc_mask = instance_mask(inst);
				if (proc_mask & RT_INSTANCE_MASK_SHADOW) {
					proc_mask |= RT_INSTANCE_MASK_PROCEDURAL_SHADOW;
				}
				procedural_instance_masks |= proc_mask & RT_INSTANCE_MASK_PROCEDURAL_SHADOW;
				instance_masks.push_back(proc_mask);
			}
			continue;
		}

		// MultiMesh: resolve materials and warm data cache now.
		// Compute dispatches and TLAS assembly are deferred to Phase 2.
		if (inst->data->base_type == RSE::INSTANCE_MULTIMESH) {
			RID mm_rid = inst->data->base;

			if (mesh_storage->multimesh_get_transform_format(mm_rid) != RSE::MULTIMESH_TRANSFORM_3D) {
				continue;
			}

			uint32_t mm_count = mesh_storage->multimesh_get_instances_to_draw(mm_rid);
			// An indirect MultiMesh's count may be written on the GPU: traced one instance per instance, it is read there.
			const bool mm_gpu_count = tlas_expand_supported && mesh_storage->multimesh_uses_indirect(mm_rid) && mesh_storage->multimesh_get_instance_count(mm_rid) > 0;
			if (mm_count == 0 && !mm_gpu_count) {
				continue;
			}

			RID mm_gpu_buffer = mesh_storage->multimesh_get_gpu_buffer(mm_rid);

			bool transform_moved = (inst->transform_status ==
					RenderForwardClustered::GeometryInstanceForwardClustered::TransformStatus::MOVED);

			// The LOD raster draws the MultiMesh with (RenderForwardClustered::_fill_render_list): a merged BLAS is built
			// from it, so distant foliage costs the trace what it costs raster, not its full detail.
			float lod_distance = 1.0;
			if (!p_render_data->scene_data->cam_orthogonal) {
				const Vector3 aabb_min = inst->transformed_aabb.position;
				const Vector3 aabb_max = inst->transformed_aabb.position + inst->transformed_aabb.size;
				const Vector3 camera_position = p_render_data->scene_data->main_cam_transform.origin;
				lod_distance = Vector3().max(aabb_min - camera_position).max(camera_position - aabb_max).length();
			}

			const RenderForwardClustered::GeometryInstanceSurfaceDataCache *mm_surf = inst->surface_caches;
			while (mm_surf) {
				const bool effect = turns.is_reflected_effect(mm_surf) && _front_layer_surface(mm_surf);
				if ((!effect && (mm_surf->rt_pass_flags & RenderForwardClustered::GeometryInstanceSurfaceDataCache::FLAG_PASS_ALPHA)) || !_rt_has_triangles(mm_surf->primitive)) {
					mm_surf = mm_surf->next;
					continue;
				}

				void *mesh_surface = mm_surf->surface;
				if (mm_surf->primitive == RSE::PRIMITIVE_TRIANGLE_STRIP) {
					_update_gpu_written_strip(mesh_surface);
				}
				uint32_t surface_counter = mesh_storage->mesh_surface_get_rt_invalidation_counter(mesh_surface);

				RID material_rid;
				if (mm_surf->material_rid.is_valid()) {
					material_rid = mm_surf->material_rid;
				} else if (mm_surf->owner->data->material_override.is_valid()) {
					material_rid = mm_surf->owner->data->material_override;
				} else if (mm_surf->surface_index < mm_surf->owner->data->surface_materials.size() &&
						mm_surf->owner->data->surface_materials[mm_surf->surface_index].is_valid()) {
					material_rid = mm_surf->owner->data->surface_materials[mm_surf->surface_index];
				} else {
					RID mesh_rid = mesh_storage->multimesh_get_mesh(mm_rid);
					if (mesh_rid.is_valid() && mesh_storage->owns_mesh(mesh_rid)) {
						material_rid = mesh_storage->mesh_surface_get_material(mesh_rid, mm_surf->surface_index);
					}
				}

				uint16_t material_counter = material_storage->material_get_rt_invalidation_counter(material_rid);
				RTMaterialData *mat_data = process_material(material_rid, material_counter);
				if ((effect && (mat_data->shader_failed || mat_data->rt_sbt_offset == 0)) || _failed_shader_left_out(mat_data, mm_surf->shader)) {
					mm_surf = mm_surf->next;
					continue;
				}

				bool mm_material_ready = true;
				if (mat_data->rt_sbt_offset > 0 && !p_shadows_only &&
						!rt_shader_singleton->is_hg_ready_in_bundle(mat_data->rt_sbt_offset, p_rt_flags)) {
					if (rt_shader_singleton->is_hg_failed_in_bundle(mat_data->rt_sbt_offset, p_rt_flags)) {
						mat_data = effect ? nullptr : _failed_hit_group_material(mat_data, mm_surf->shader);
					} else {
						mm_material_ready = false;
						render_info_counters.pending_surfaces++;
						request_hit_group(mat_data->rt_sbt_offset, inst->transformed_aabb);
						mat_data = effect ? nullptr : _compiling_material_fallback(mat_data, _shader_cuts_out(mm_surf->shader));
					}
					if (!mat_data) {
						mm_surf = mm_surf->next;
						continue;
					}
				}

				// The facing flags are the TLAS instance's (triangle_facing()), added where it is pushed.
				uint32_t inst_flags = 0;
				if (mat_data->rt_sbt_offset > 0) {
					const SceneShaderRaytracing::CustomShaderEntry *cse =
							rt_shader_singleton->get_custom_shader_entry(mat_data->rt_sbt_offset);
					if (!cse || (!cse->uses_alpha_clip && cse->alpha_texture_buffer_offset == UINT32_MAX)) {
						inst_flags |= RD::ACCELERATION_STRUCTURE_INSTANCE_FORCE_OPAQUE_BIT;
					}
				} else {
					bool is_alpha = mm_surf->shader &&
							(mm_surf->shader->uses_alpha_clip || mm_surf->shader->uses_blend_alpha || mm_surf->shader->uses_alpha);
					if (!is_alpha) {
						inst_flags |= RD::ACCELERATION_STRUCTURE_INSTANCE_FORCE_OPAQUE_BIT;
					}
				}
				if (effect) {
					inst_flags |= RD::ACCELERATION_STRUCTURE_INSTANCE_FORCE_OPAQUE_BIT;
				}
				// Near the camera, a material whose vertex() moves the MultiMesh (wind) is evaluated on it, as raster draws it.
				bool displace = false;
				bool reevaluate = false;
				bool camera_dependent = false;
				static const float mm_displacement_distance = GLOBAL_GET("rendering/pathtracing/multimesh_displacement_distance");
				if (mm_displacement_distance > 0.0f && lod_distance <= mm_displacement_distance && mat_data->rt_sbt_offset > 0) {
					const SceneShaderRaytracing::CustomShaderEntry *displace_cse = rt_shader_singleton->get_custom_shader_entry(mat_data->rt_sbt_offset);
					RID displace_shader;
					if (displace_cse && displace_cse->writes_vertex && rt_shader_singleton->get_displace_pipeline(mat_data->rt_sbt_offset, displace_shader).is_valid()) {
						displace = true;
						camera_dependent = displace_cse->vertex_reads_camera;
						reevaluate = displace_cse->uses_vertex_time || (displace_cse->vertex_reads_camera && displace_camera_moved);
						if (reevaluate && !turns.turn(inst->transformed_aabb, mm_rid.get_id())) {
							// The wind waits for its turn out of view; a change of the instances or the material still evaluates it.
							reevaluate = false;
							out_of_view_deferred++;
						}
					}
				}

				// One TLAS instance per instance, sharing the mesh's BLAS, written on the GPU from the MultiMesh buffer. A merged
				// BLAS is built again or refit whenever its instances change (moving units: hundreds of refits a frame, a
				// hierarchy that degrades, a copy of the mesh per instance in video memory); it is kept for the displaced
				// MultiMeshes, whose vertices only it holds. Measured on Solfarer's army and godot3d's village: faster on the
				// render thread and the GPU, less memory, also for static foliage.
				const bool per_instance = tlas_expand_supported && mm_gpu_buffer.is_valid() && !displace;
				if (!per_instance && mm_count == 0) {
					// Merged from the count the CPU knows (an indirect MultiMesh's GPU count is only read per instance).
					mm_surf = mm_surf->next;
					continue;
				}

				uint32_t lod = 0;
				const RTLodView *lod_view = nullptr;
				uint32_t mm_slot = 0;
				// GODOT_RT_MULTIMESH_LOD=0 merges every MultiMesh at its full detail. One TLAS instance per instance traces
				// the mesh itself: its BLAS is shared, whatever the instance count.
				static const bool multimesh_lod = OS::get_singleton()->get_environment("GODOT_RT_MULTIMESH_LOD") != "0";
				if (!per_instance && mm_gpu_buffer.is_valid()) {
					// An indirect MultiMesh stays at LOD 0, as raster draws it (RenderForwardClustered::_fill_render_list()).
					const bool lod_selected = multimesh_lod && p_render_data->scene_data->screen_mesh_lod_threshold > 0.0 && mesh_storage->mesh_surface_has_lod(mesh_surface) && mm_surf->primitive == RSE::PRIMITIVE_TRIANGLES && !mesh_storage->multimesh_uses_indirect(mm_rid);
					uint32_t lod_indices = 0;
					const float lod_model_scale = inst->lod_model_scale * inst->lod_bias;
					const float lod_distance_scaled = lod_distance * p_render_data->scene_data->lod_distance_multiplier;
					const float lod_threshold = p_render_data->scene_data->screen_mesh_lod_threshold;
					if (lod_selected) {
						lod = mesh_storage->mesh_surface_get_lod(mesh_surface, lod_model_scale, lod_distance_scaled, lod_threshold, lod_indices);
					}
					// A LOD switch builds the merged BLAS again, which raster pays nothing for. A LOD built stays while the
					// distance is within RT_MULTIMESH_LOD_HYSTERESIS of one that picks it, so that a distance about a threshold
					// (an AABB following moving units) does not switch it back and forth.
					uint32_t nearer_lod = lod;
					uint32_t farther_lod = lod;
					bool lod_range_known = !lod_selected;
					auto accepts_lod = [&](uint32_t p_lod) {
						if (p_lod == lod) {
							return true;
						}
						if (!lod_range_known) {
							static constexpr float RT_MULTIMESH_LOD_HYSTERESIS = 0.1f;
							nearer_lod = mesh_storage->mesh_surface_get_lod(mesh_surface, lod_model_scale, lod_distance_scaled * (1.0f - RT_MULTIMESH_LOD_HYSTERESIS), lod_threshold, lod_indices);
							farther_lod = mesh_storage->mesh_surface_get_lod(mesh_surface, lod_model_scale, lod_distance_scaled * (1.0f + RT_MULTIMESH_LOD_HYSTERESIS), lod_threshold, lod_indices);
							lod_range_known = true;
						}
						return p_lod >= nearer_lod && p_lod <= farther_lod;
					};
					// The users of the MultiMesh surface in a frame (its views, the nodes of a shared MultiMesh) trace the entry
					// the first of them claimed while its LOD is one they accept, as that one built it. One that needs another LOD
					// takes an entry no user claimed this frame: the one built at a LOD it accepts, else the first (switched in
					// place), else a new one. A single view and node keeps its one entry.
					LocalVector<RID> &slots = _merged_mm_slots(mm_rid, mm_surf->surface_index);
					// Users share an entry only with the same material (its micromap) and, displaced by vertex(), the same
					// node: MODEL_MATRIX and the instance uniforms make other positions (RTMergedMMEntry::claimed_user).
					const uint64_t mm_user = displace ? hash_murmur3_one_64(uint64_t(uintptr_t(inst)), material_rid.get_id()) : material_rid.get_id();
					uint32_t shared_slot = UINT32_MAX;
					uint32_t free_slot = UINT32_MAX;
					bool free_slot_built = false;
					for (uint32_t s = 0; s < slots.size(); s++) {
						const RTMergedMMEntry *e = merged_mm_pool.get_or_null(slots[s]);
						if (e && e->claimed_frame == current_frame) {
							if (e->claimed_user != mm_user) {
								continue; // Another user's geometry or cut-out.
							}
							if (e->claimed_lod == lod) {
								shared_slot = s;
								break;
							}
							if (shared_slot == UINT32_MAX && accepts_lod(e->claimed_lod)) {
								shared_slot = s;
							}
						} else if (!free_slot_built) {
							// Built for this user last: another one's is switched in place only when none is.
							const bool built_here = e && e->blas.is_valid() && accepts_lod(e->last_lod) && e->claimed_user == mm_user;
							if (built_here || free_slot == UINT32_MAX) {
								free_slot = s;
								free_slot_built = built_here;
							}
						}
					}
					const RTMergedMMEntry *built = nullptr;
					if (shared_slot != UINT32_MAX) {
						mm_slot = shared_slot;
						lod = merged_mm_pool.get_or_null(slots[mm_slot])->claimed_lod;
					} else {
						if (free_slot == UINT32_MAX) {
							free_slot = slots.size();
							slots.push_back(RID());
						}
						mm_slot = free_slot;
						built = merged_mm_pool.get_or_null(slots[mm_slot]);
						if (built && !built->blas.is_valid()) {
							built = nullptr;
						}
						if (built && accepts_lod(built->last_lod)) {
							lod = built->last_lod;
						}
					}
					const uint32_t built_lod = built ? built->last_lod : UINT32_MAX;
					if (lod > 0) {
						// Read here: fetching a new LOD's indices waits for the GPU, which cannot happen inside the compute list of phase 2.
						lod_view = _get_lod_view(mesh_surface, lod);
						if (!lod_view) {
							lod = 0;
						}
					}
					// A zoom switches thousands of MultiMeshes at once, each a full build of its BLAS on the GPU. A switch the
					// instance count does not force anyway is spread over the frames: past the frame's budget of triangles, the
					// MultiMesh keeps the LOD it is built with, a frame longer.
					if (lod_selected && built_lod != UINT32_MAX && lod != built_lod && built->last_mm_count == mm_count) {
						static const uint64_t LOD_SWITCH_TRIANGLES_PER_FRAME = uint64_t(int64_t(GLOBAL_GET("rendering/pathtracing/multimesh_lod_switch_triangles_per_frame")));
						const uint32_t frame_number = RSG::rasterizer->get_frame_number();
						if (lod_switch_frame != frame_number) {
							lod_switch_frame = frame_number;
							lod_switch_triangles = 0;
						}
						const uint32_t switch_indices = lod_view ? lod_view->index_count : mesh_storage->mesh_surface_get_index_count(mesh_surface, 0);
						const uint64_t switch_triangles = uint64_t(mm_count) * (switch_indices > 0 ? switch_indices : mesh_storage->mesh_surface_get_vertex_count(mesh_surface)) / 3;
						if (lod_switch_triangles > 0 && lod_switch_triangles + switch_triangles > LOD_SWITCH_TRIANGLES_PER_FRAME) {
							render_info_counters.budget_limited++;
							lod = built_lod;
							lod_view = lod > 0 ? _get_lod_view(mesh_surface, lod) : nullptr;
							if (lod > 0 && !lod_view) {
								lod = 0;
							}
						} else {
							lod_switch_triangles += switch_triangles;
						}
					}
					RTMergedMMEntry *claimed = merged_mm_pool.get_or_null(slots[mm_slot]);
					if (!claimed) {
						slots[mm_slot] = merged_mm_pool.make_rid();
						claimed = merged_mm_pool.get_or_null(slots[mm_slot]);
					}
					claimed->claimed_frame = current_frame;
					claimed->claimed_lod = lod;
					claimed->claimed_user = mm_user;
				}

				if (!(tlas_expand_supported && mm_gpu_buffer.is_valid()) && (!mm_gpu_buffer.is_valid() || !_mm_fits_merged_blas(mesh_surface, mm_count, lod_view))) {
					// One TLAS instance per instance, without writing them on the GPU, needs the instances on the CPU. A copy
					// of the buffer that waited for the GPU stalled the frame for every new MultiMesh (foliage streamed in as
					// the camera moves): the copy is asynchronous, and the MultiMesh traced once it is there.
					if (mesh_storage->multimesh_is_rt_gpu_written(mm_rid)) {
						// Instances the game may write on the GPU (multimesh_get_buffer_rd_rid()): a copy on the CPU would keep
						// the old ones. Left out, as GPU particles are without the standard instance layout (pt_traces_particles()).
						WARN_PRINT_ONCE("Path tracing: a MultiMesh whose buffer RID was handed out (multimesh_get_buffer_rd_rid()) is not traced on this device: it lacks the GPU TLAS expansion and the MultiMesh is too large to merge.");
						mm_surf = mm_surf->next;
						continue;
					}
					if (!mesh_storage->multimesh_get_local_data_ptr_async(mm_rid)) {
						mm_surf = mm_surf->next;
						continue;
					}
				}

				PendingMMSurface pending;
				pending.mm_rid = mm_rid;
				pending.mm_gpu_buffer = mm_gpu_buffer;
				pending.mm_surf = mm_surf;
				pending.mesh_surface = mesh_surface;
				pending.mm_count = mm_count;
				if (per_instance && mesh_storage->multimesh_uses_indirect(mm_rid)) {
					// An indirect MultiMesh's instance count may be written on the GPU: every instance gets a slot, the
					// expansion turns off those past the count (raytracing_tlas_expand.glsl).
					pending.mm_count = uint32_t(mesh_storage->multimesh_get_instance_count(mm_rid));
				}
				pending.surface_index = mm_surf->surface_index;
				pending.surface_counter = surface_counter;
				pending.lod = lod;
				pending.lod_view = lod_view;
				pending.mm_slot = mm_slot;
				pending.displace = displace;
				pending.reevaluate = reevaluate;
				pending.camera_dependent = camera_dependent;
				pending.rebuild_only = _rt_blas_update(inst, mm_surf->shader) == RSE::RT_BLAS_UPDATE_REBUILD;
				pending.material_counter = material_counter;
				pending.instance_transform = instance_transform;
				pending.prev_instance_transform = prev_instance_transform;
				pending.transform_moved = transform_moved;
				pending.mat_data = mat_data;
				pending.material_rid = material_rid;
				pending.material_ready = mm_material_ready;
				pending.inst_flags = inst_flags;
				pending.per_instance = per_instance;
				pending_mm_surfaces.push_back(pending);

				mm_surf = mm_surf->next;
			}
			continue;
		}

		// GPUParticles3D (rendering/pathtracing/trace_gpu_particles, RendererSceneCull puts them in rt_instances with it): one
		// TLAS instance per particle, sharing the draw pass mesh's BLAS, written on the GPU from the instance buffer raster
		// draws them from, as a MultiMesh's (_build_tlas_with_expanded_multimeshes()). NVIDIA merges each draw pass into a
		// BLAS built or refit every frame (49a825dc52 multimesh_merge.glsl); a TLAS instance per particle measured as cheap or
		// cheaper with less memory (side-session-notes nvidia-sync-2026-11 step4-particles-study.md).
		if (inst->data->base_type == RSE::INSTANCE_PARTICLES) {
			if (!RenderForwardClustered::pt_traces_particles(inst)) {
				if (inst->trail_steps > 1) {
					WARN_PRINT_ONCE("rendering/pathtracing/trace_gpu_particles: GPUParticles3D with trails are not path traced; their opaque draw passes are drawn by the raster pass.");
				}
				continue;
			}
			RendererRD::ParticlesStorage *particles_storage = RendererRD::ParticlesStorage::get_singleton();
			const RID particles_rid = inst->data->base;
			const RID instance_buffer = particles_storage->particles_get_instance_buffer(particles_rid);
			const uint32_t particle_count = inst->instance_count;
			if (!instance_buffer.is_valid() || particle_count == 0) {
				continue;
			}
			// In world space (local_coords off), the instance buffer holds world transforms and raster draws it without the
			// node's (store_transform_cache).
			const bool local_coords = particles_storage->particles_is_using_local_coords(particles_rid);
			const bool transform_moved = local_coords && inst->transform_status == RenderForwardClustered::GeometryInstanceForwardClustered::TransformStatus::MOVED;
			const RenderingBillboard::Camera billboard_camera = _billboard_camera(p_render_data->scene_data->cam_transform, p_render_data->scene_data->cam_projection);
			const RenderingBillboard::Camera prev_billboard_camera = _billboard_camera(p_render_data->scene_data->prev_cam_transform, p_render_data->scene_data->prev_cam_projection);

			for (const RenderForwardClustered::GeometryInstanceSurfaceDataCache *part_surf = inst->surface_caches; part_surf; part_surf = part_surf->next) {
				// Additive effects keep their raster camera pass. surface_mask() exposes them only to reflection rays,
				// using the same per-particle transform, color and custom data as opaque and cut-out draw passes.
				const bool effect = _front_layer_surface(part_surf) && turns.is_reflected_effect(part_surf) && part_surf->shader->rt_reflects_particles();
				if ((!effect && !(part_surf->rt_pass_flags & RenderForwardClustered::GeometryInstanceSurfaceDataCache::FLAG_PT_RASTERIZED)) || !_rt_has_triangles(part_surf->primitive)) {
					continue;
				}
				void *mesh_surface = part_surf->surface;
				if (part_surf->primitive == RSE::PRIMITIVE_TRIANGLE_STRIP) {
					_update_gpu_written_strip(mesh_surface);
				}
				const uint32_t surface_counter = mesh_storage->mesh_surface_get_rt_invalidation_counter(mesh_surface);
				const RID material_rid = part_surf->material_rid;
				const uint16_t material_counter = material_storage->material_get_rt_invalidation_counter(material_rid);
				RTMaterialData *mat_data = process_material(material_rid, material_counter);
				if ((effect && (mat_data->shader_failed || mat_data->rt_sbt_offset == 0)) || _failed_shader_left_out(mat_data, part_surf->shader)) {
					continue;
				}

				bool material_ready = true;
				if (mat_data->rt_sbt_offset > 0 && !p_shadows_only && !rt_shader_singleton->is_hg_ready_in_bundle(mat_data->rt_sbt_offset, p_rt_flags)) {
					if (rt_shader_singleton->is_hg_failed_in_bundle(mat_data->rt_sbt_offset, p_rt_flags)) {
						mat_data = effect ? nullptr : _failed_hit_group_material(mat_data, part_surf->shader);
					} else {
						material_ready = false;
						render_info_counters.pending_surfaces++;
						request_hit_group(mat_data->rt_sbt_offset, inst->transformed_aabb);
						mat_data = effect ? nullptr : _compiling_material_fallback(mat_data, _shader_cuts_out(part_surf->shader));
					}
					if (!mat_data) {
						continue;
					}
				}

				// Reflected effects evaluate coverage in closest-hit, including alpha scissor, as for MultiMeshes.
				uint32_t inst_flags = 0;
				if (effect) {
					inst_flags |= RD::ACCELERATION_STRUCTURE_INSTANCE_FORCE_OPAQUE_BIT;
				} else if (mat_data->rt_sbt_offset > 0) {
					const SceneShaderRaytracing::CustomShaderEntry *cse = rt_shader_singleton->get_custom_shader_entry(mat_data->rt_sbt_offset);
					if (!cse || (!cse->uses_alpha_clip && cse->alpha_texture_buffer_offset == UINT32_MAX)) {
						inst_flags |= RD::ACCELERATION_STRUCTURE_INSTANCE_FORCE_OPAQUE_BIT;
					}
				} else if (!(part_surf->shader && (part_surf->shader->uses_alpha_clip || part_surf->shader->uses_blend_alpha || part_surf->shader->uses_alpha))) {
					inst_flags |= RD::ACCELERATION_STRUCTURE_INSTANCE_FORCE_OPAQUE_BIT;
				}

				PendingMMSurface pending;
				pending.mm_rid = particles_rid;
				pending.mm_gpu_buffer = instance_buffer;
				pending.mm_surf = part_surf;
				pending.mesh_surface = mesh_surface;
				pending.mm_count = particle_count;
				pending.surface_index = part_surf->surface_index;
				pending.surface_counter = surface_counter;
				pending.lod = 0;
				pending.lod_view = nullptr;
				pending.mm_slot = 0;
				pending.displace = false;
				pending.reevaluate = false;
				pending.camera_dependent = false;
				pending.rebuild_only = false;
				pending.material_counter = material_counter;
				pending.instance_transform = local_coords ? instance_transform : Transform3D();
				pending.prev_instance_transform = local_coords ? prev_instance_transform : Transform3D();
				pending.transform_moved = transform_moved;
				pending.mat_data = mat_data;
				pending.material_rid = material_rid;
				pending.material_ready = material_ready;
				pending.inst_flags = inst_flags;
				pending.per_instance = true;
				pending.particles = true;
				pending.particle_data = _particles_expand_data(part_surf->shader ? part_surf->shader->billboard : RenderingBillboard::Settings(), billboard_camera, prev_billboard_camera);
				pending_mm_surfaces.push_back(pending);
			}
			continue;
		}

		// Walk the surface cache linked list.
		const RenderForwardClustered::GeometryInstanceSurfaceDataCache *surf = inst->surface_caches;
		bool instance_static = inst->transform_status == RenderForwardClustered::GeometryInstanceForwardClustered::TransformStatus::NONE;
		while (surf) {
			// Surfaces of the raster transparent pass are only seen by the front layer rays, for their reflections.
			const bool front_layer = _front_layer_surface(surf);
			const bool effect = front_layer && turns.is_reflected_effect(surf);
			if ((front_layer && !effect && _front_layer_skipped(surf)) || !_rt_has_triangles(surf->primitive)) {
				surf = surf->next;
				continue;
			}
			// rendering/pathtracing/transparent_shadows: a transparent surface that casts shadows also gets a copy only the
			// shadow rays see, whose any-hit filters their light (below).
			const bool transparent_shadow = front_layer && (p_rt_flags & SceneShaderRaytracing::RT_FLAG_TRANSPARENT_SHADOWS) &&
					(instance_mask(inst) & RT_INSTANCE_MASK_SHADOW) && _transparent_shadow_blend(surf);

			void *mesh_surface = surf->surface;
			if (surf->primitive == RSE::PRIMITIVE_TRIANGLE_STRIP) {
				_update_gpu_written_strip(mesh_surface);
			}
			uint32_t surface_counter = mesh_storage->mesh_surface_get_rt_invalidation_counter(mesh_surface);

			// Resolve material before TLAS so we can skip surfaces whose HG is not live yet (the surface's own, which is how
			// a next pass or the overlay is traced with its material, then override > surface > mesh).
			RID material_rid;
			if (surf->material_rid.is_valid()) {
				material_rid = surf->material_rid;
			} else if (surf->owner->data->material_override.is_valid()) {
				material_rid = surf->owner->data->material_override;
			} else if (surf->surface_index < surf->owner->data->surface_materials.size() &&
					surf->owner->data->surface_materials[surf->surface_index].is_valid()) {
				material_rid = surf->owner->data->surface_materials[surf->surface_index];
			} else {
				RID mesh_rid = surf->owner->data->base;
				if (mesh_rid.is_valid() && mesh_storage->owns_mesh(mesh_rid)) {
					material_rid = mesh_storage->mesh_surface_get_material(mesh_rid, surf->surface_index);
				}
			}

			uint16_t material_counter = material_storage->material_get_rt_invalidation_counter(material_rid);
			RTMaterialData *mat_data = process_material(material_rid, material_counter);
			// The front layer only gives a transparent surface the reflection its own material shapes; the raster
			// transparent pass draws it either way. A stand-in (for a shader no hit group can run, or one still
			// compiling) would hide the surfaces behind it with a reflection of the wrong material: they keep theirs. An
			// opaque one is traced with the default material, a cut-out left out (_failed_shader_left_out()).
			if ((effect && mat_data->rt_sbt_offset == 0) || (front_layer && mat_data->shader_failed) || _failed_shader_left_out(mat_data, surf->shader)) {
				surf = surf->next;
				continue;
			}
			// Not the stand-in of a hit group still compiling: its cut-out may be baked.
			bool material_ready = true;

			if (mat_data->rt_sbt_offset > 0 && !p_shadows_only &&
					!rt_shader_singleton->is_hg_ready_in_bundle(mat_data->rt_sbt_offset, p_rt_flags)) {
				if (rt_shader_singleton->is_hg_failed_in_bundle(mat_data->rt_sbt_offset, p_rt_flags)) {
					// Failed to compile for this variant: as a shader no hit group can run (above), never waited for.
					mat_data = front_layer ? nullptr : _failed_hit_group_material(mat_data, surf->shader);
				} else {
					material_ready = false;
					render_info_counters.pending_surfaces++;
					request_hit_group(mat_data->rt_sbt_offset, inst->transformed_aabb);
					mat_data = front_layer ? nullptr : _compiling_material_fallback(mat_data, _shader_cuts_out(surf->shader));
				}
				if (!mat_data) {
					surf = surf->next;
					continue;
				}
			}

			// Whether its rays run an any-hit (else the instance is FORCE_OPAQUE, below).
			bool force_opaque = false;
			if (effect) {
				// Run the shader once for the nearest layer, never in any-hit.
				force_opaque = true;
			} else if (front_layer) {
				// A blended surface is the front layer wherever raster draws it: an alpha scissor cuts it, and so does a
				// custom shader's `discard` (its any-hit runs the fragment code, SceneShaderRaytracing::_preprocess_shader()).
				// Forced opaque, a quad that discards its empty texels (godot3d's health bars) took the whole rectangle from
				// the water behind it, which lost its traced reflection there.
				bool cut = surf->shader->uses_alpha_clip;
				if (mat_data->rt_sbt_offset > 0) {
					const SceneShaderRaytracing::CustomShaderEntry *cse = rt_shader_singleton->get_custom_shader_entry(mat_data->rt_sbt_offset);
					cut = cut || (cse && cse->uses_alpha_clip);
				}
				force_opaque = !cut;
			} else if (mat_data->rt_sbt_offset > 0) {
				// Custom shader: enable any-hit if it uses alpha clip or has a hint_albedo texture.
				const SceneShaderRaytracing::CustomShaderEntry *cse =
						rt_shader_singleton->get_custom_shader_entry(mat_data->rt_sbt_offset);
				force_opaque = !cse || (!cse->uses_alpha_clip && cse->alpha_texture_buffer_offset == UINT32_MAX);
			} else {
				// Standard material: FORCE_OPAQUE if no alpha usage.
				force_opaque = !(surf->shader && (surf->shader->uses_alpha_clip || surf->shader->uses_blend_alpha || surf->shader->uses_alpha));
			}
			// A surface whose rays run an any-hit: its cut-out baked into an opacity micromap, when the material allows. Chosen
			// before the surface's BLAS is built: a deformed copy's BLAS is built here with the micromap of the material it is
			// traced with this frame (with the previous frame's, the cut-out of a material that just changed, its alpha scissor
			// or a texture, stayed one frame on it); a static surface's is built again with it below (_omm_static_blas()).
			RTOmmEntry *omm = nullptr;
			if (material_ready && !front_layer && !force_opaque) {
				omm = _omm_entry(mesh_surface, surf->owner->data->base, surf->surface_index, surface_counter, material_rid, mat_data, false);
			}

			uint32_t pre_build_size = dirty_blas_list.size();
			uint32_t pre_refit_size = dirty_blas_update_list.size();

			// MeshInstance skinning/blend shapes provide a deformed vertex buffer, unless vertex() displaced it further
			// (_displace_surfaces()).
			RTSurfaceData *surf_data = nullptr;
			RTDeformedCacheEntry *displaced = deformed_pool.get_or_null(surf->rt_deformed_handle);
			const bool displaced_now = displaced && displaced->displaced_frame == current_frame;
			if (inst->mesh_instance.is_valid() && !displaced_now) {
				RID curr_vb = mesh_storage->mesh_instance_get_vertex_buffer(inst->mesh_instance, surf->surface_index);
				if (curr_vb.is_valid()) {
					RTDeformedGeometrySource src;
					src.current_vb = curr_vb;
					src.prev_vb = mesh_storage->mesh_instance_get_prev_vertex_buffer(inst->mesh_instance, surf->surface_index);
					src.change_stamp = mesh_storage->mesh_instance_get_last_change(inst->mesh_instance, surf->surface_index);
					uint64_t mi_id = inst->mesh_instance.get_id();
					uint32_t mi_index = static_cast<uint32_t>(mi_id & 0xFFFFFFFFULL);
					src.cache_version = static_cast<uint32_t>(mi_id >> 32);
					src.cache_key = (static_cast<uint64_t>(mi_index) << 16) | (surf->surface_index & 0xFFFFu);
					src.surface_counter = surface_counter;
					src.defer_update = !turns.turn(inst->transformed_aabb, mi_index) || (displaced && displaced->budget_held_frame == current_frame);
					src.rebuild_only = _rt_blas_update(inst, surf->shader) == RSE::RT_BLAS_UPDATE_REBUILD;
					// Built over the mesh's own indices, which the game may rewrite on the GPU: an update keeps the triangles
					// it was built with. Its positions come from the skinning, which reads the mesh's when raster's does.
					src.rebuild_every_frame = mesh_storage->mesh_surface_get_rt_gpu_written(mesh_surface) & RendererRD::MeshStorage::RT_GPU_WRITTEN_INDEX;
					src.force_rebuild = src.rebuild_every_frame;
					src.no_duplicate_any_hit = transparent_shadow;
					src.omm_micromap = omm ? omm->micromap : RID();
					src.omm_level = omm ? omm->level : 0;
					surf_data = process_deformed_surface(surf, mesh_surface, src, dirty_blas_list, dirty_blas_update_list);
				}
			}
			if (!surf_data) {
				// Displaced by its material's vertex() this frame.
				if (displaced_now) {
					RTDeformedGeometrySource src;
					src.current_vb = displaced->displaced_vb;
					src.change_stamp = displaced->displaced_stamp;
					src.cache_key = surf->rt_deformed_handle.get_id();
					src.surface_counter = surface_counter;
					src.force_rebuild = displaced->displaced_rebuild;
					src.prev_vb = displaced->displaced_vb;
					src.prev_offset = displaced->displaced_captured || displaced->displaced_previous_kept ? UINT32_MAX : displaced->displaced_prev_offset;
					src.no_duplicate_any_hit = transparent_shadow;
					src.omm_micromap = omm ? omm->micromap : RID();
					src.omm_level = omm ? omm->level : 0;
					surf_data = process_deformed_surface(surf, mesh_surface, src, dirty_blas_list, dirty_blas_update_list);
					if (surf_data && surf_data->blas.is_valid()) {
						// The rest positions follow the deformed vertex buffer's sections.
						const RT_GeometryData &g = surf_data->geometry;
						const uint32_t tbn_bytes = g.normal_byte_offset == RT_OFFSET_NONE ? 0 : g.normal_stride;
						const uint64_t rest_address = _buffer_address(displaced->displaced_vb) + uint64_t(g.vertex_count) * (g.position_stride + tbn_bytes);
						surf_data->geometry.flags |= RT_GEOM_FLAG_DISPLACED;
						surf_data->geometry.rest_vertex_buffer_address_lo = static_cast<uint32_t>(rest_address & 0xFFFFFFFFULL);
						surf_data->geometry.rest_vertex_buffer_address_hi = static_cast<uint32_t>(rest_address >> 32);
					}
				}
			}
			if (!surf_data) {
				surf_data = process_surface(surf, mesh_surface, surface_counter, instance_transform, dirty_blas_list, transparent_shadow);
			}
			if (!surf_data || !surf_data->blas.is_valid()) {
				surf = surf->next;
				continue;
			}

			// Compute or reuse cached final transform (instance * aabb_transform for compressed meshes).
			Transform3D final_transform;
			// The billboard and fixed_size render modes (BaseMaterial3D's billboard modes and fixed_size, Sprite3D, Label3D,
			// and any shader declaring them), which raster applies to MODELVIEW_MATRIX (billboard_inc.glsl): the TLAS
			// instance takes the world transform they give (RenderingBillboard, its CPU mirror). A single instance has no
			// INSTANCE_CUSTOM: billboard_particles turns by 0.
			const RenderingBillboard::Settings billboard_settings = surf->shader ? surf->shader->billboard : RenderingBillboard::Settings();
			const bool billboard = billboard_settings.is_camera_dependent();
			if (billboard) {
				final_transform = RenderingBillboard::compute_world_transform(billboard_settings, instance_transform, _billboard_camera(p_render_data->scene_data->cam_transform, p_render_data->scene_data->cam_projection));
				if (surf_data->is_compressed) {
					final_transform = final_transform * surf_data->aabb_transform;
				}
			} else if (instance_static && surf->cached_final_transform_valid) {
				final_transform = surf->cached_final_transform;
			} else {
				final_transform = instance_transform;
				if (surf_data->is_compressed) {
					final_transform = instance_transform * surf_data->aabb_transform;
				}
				surf->cached_final_transform = final_transform;
				surf->cached_final_transform_valid = true;
			}
			blas_transforms.push_back(final_transform);

			blass.push_back(surf_data->blas);
			geometry_data.push_back(surf_data->geometry);
			geometry_data[geometry_data.size() - 1].layer_mask = inst->layer_mask;
			geometry_data[geometry_data.size() - 1].visibility_fade = visibility_fade(inst);
			geometry_data[geometry_data.size() - 1].material_feedback = material_feedback(surf);
			geometry_data[geometry_data.size() - 1].flags |= shadow_group_flags(inst);
			// SpriteBase3D reports its first picture as well as later changes. The shape matters even for a still
			// picture, independently of the view's one-frame RR history mask and of the active denoiser.
			if (inst->picture_changed_frame != 0 && !force_opaque && !front_layer) {
				geometry_data[geometry_data.size() - 1].flags |= RT_GEOM_FLAG_PICTURE_CUTOUT;
			}
			if (inst->picture_changed_frame > picture_changed_since) {
				geometry_data[geometry_data.size() - 1].flags |= RT_GEOM_FLAG_PICTURE_CHANGED;
				rb_data->dlss_rr_picture_changed = true;
			}

			if (billboard) {
				// Turning with the camera is motion too.
				motion_indices.push_back((int32_t)motion_transforms.size());
				RT_InstanceMotionData motion = {};
				Transform3D prev_final = RenderingBillboard::compute_world_transform(billboard_settings, prev_instance_transform, _billboard_camera(p_render_data->scene_data->prev_cam_transform, p_render_data->scene_data->prev_cam_projection));
				if (surf_data->is_compressed) {
					prev_final = prev_final * surf_data->aabb_transform;
				}
				RendererRD::MaterialStorage::store_transform_transposed_3x4(prev_final, motion.prev_object_to_world);
				motion_transforms.push_back(motion);
			} else if (inst->transform_status == RenderForwardClustered::GeometryInstanceForwardClustered::TransformStatus::MOVED) {
				motion_indices.push_back((int32_t)motion_transforms.size());
				RT_InstanceMotionData motion = {};
				Transform3D prev_final = prev_instance_transform;
				if (surf_data->is_compressed) {
					prev_final = prev_instance_transform * surf_data->aabb_transform;
				}
				RendererRD::MaterialStorage::store_transform_transposed_3x4(prev_final, motion.prev_object_to_world);
				motion_transforms.push_back(motion);
			} else {
				motion_indices.push_back(-1);
			}

			if (collect_render_info) {
				tlas_instance_count++;
				uint32_t vertices = mesh_storage->mesh_surface_get_vertices_drawn_count(mesh_surface);
				uint32_t prim_count = _rt_indices_to_primitives(surf->primitive, vertices);
				tlas_primitive_count += prim_count;
				uint32_t build_delta = dirty_blas_list.size() - pre_build_size;
				uint32_t refit_delta = dirty_blas_update_list.size() - pre_refit_size;
				rt_blas_builds += build_delta;
				rt_blas_refits += refit_delta;
				rt_triangles_built += prim_count * build_delta;
				rt_triangles_refit += prim_count * refit_delta;
			}

			sbt_offsets.push_back(mat_data->rt_sbt_offset);
			material_data.push_back(mat_data->data);
			material_data[material_data.size() - 1].instance_uniforms_ofs = uint32_t(inst->shader_uniforms_offset);

			// Determine per-instance TLAS flags from material properties.
			const RTTriangleFacing facing = triangle_facing(surf->shader, inst->mirror, final_transform);
			uint32_t inst_flags = facing.instance_flags;
			geometry_data[geometry_data.size() - 1].flags |= facing.geometry_flags;
			if (force_opaque) {
				inst_flags |= RD::ACCELERATION_STRUCTURE_INSTANCE_FORCE_OPAQUE_BIT;
			}
			instance_flags.push_back(inst_flags);
			// A static surface's BLAS built again with its micromap (a deformed copy's was, with the one chosen above).
			if (omm && !(surf_data->geometry.flags & RT_GEOM_FLAG_DEFORMED)) {
				const RID omm_blas = _omm_static_blas(omm, mesh_surface, dirty_blas_list);
				if (omm_blas.is_valid()) {
					blass[blass.size() - 1] = omm_blas;
				}
			}
			if (effect) {
				instance_masks.push_back(surface_mask(surf, geometry_data[geometry_data.size() - 1], material_ready));
			} else if (front_layer) {
				// The shadow rays' copy is made below, after the walk; a double-sided caster's has both faces.
				const uint8_t shadow_copy = transparent_shadow ? (RT_INSTANCE_MASK_TRANSPARENT_SHADOW | (instance_mask(inst) & RT_INSTANCE_MASK_DOUBLE_SIDED_SHADOW)) : 0;
				instance_masks.push_back(RT_INSTANCE_MASK_FRONT_LAYER | shadow_copy);
				front_layer_instance_count++;
				if (front_layer_rect != view_rect) {
					// The bounds that raster culls it by, and its mesh's where it is traced (a billboard turned; a compressed mesh from
					// its unit cube). vertex() may move a displaced one's vertices out of both: anywhere, as long as raster draws it.
					Rect2i rect = screen_bounds(inst->transformed_aabb, Transform3D());
					if (surf_data->geometry.flags & RT_GEOM_FLAG_DEFORMED) {
						rect = rect.has_area() ? view_rect : rect;
					} else {
						const Rect2i traced = screen_bounds(surf_data->is_compressed ? AABB(Vector3(), Vector3(1, 1, 1)) : mesh_storage->mesh_surface_get_aabb(mesh_surface), final_transform);
						rect = rect.has_area() && traced.has_area() ? rect.merge(traced) : (traced.has_area() ? traced : rect);
					}
					if (rect.has_area()) {
						front_layer_rect = front_layer_rect.has_area() ? front_layer_rect.merge(rect) : rect;
					}
				}
				if (p_rt_flags & SceneShaderRaytracing::RT_FLAG_TRANSPARENCY_PEELING) {
					// rendering/pathtracing/max_transparency_layers: the camera rays peel it, by its blend mode, and the raster
					// transparent pass leaves it out (RenderForwardClusteredPT::_render_scene()). Out of the TLAS (its hit
					// group compiling, its shader failed), raster draws it.
					geometry_data[geometry_data.size() - 1].flags |= _peel_blend(surf->shader) << RT_GEOM_PEEL_BLEND_SHIFT;
					if (surf->shader->reactive_mask_disabled) {
						geometry_data[geometry_data.size() - 1].flags |= RT_GEOM_FLAG_REACTIVE_MASK_DISABLED;
					}
					surf->rt_peeled_build = tlas_build_serial;
				}
			} else if (surf->rt_pass_flags & RenderForwardClustered::GeometryInstanceSurfaceDataCache::FLAG_PT_RASTERIZED) {
				// The raster pass draws it over the traced image: hidden from the camera rays, seen by the others.
				uint8_t mask = surface_mask(surf, geometry_data[geometry_data.size() - 1], material_ready && !mat_data->shader_failed);
				if (mask & RT_INSTANCE_MASK_CAMERA) {
					mask = (mask & ~RT_INSTANCE_MASK_CAMERA) | RT_INSTANCE_MASK_SECONDARY;
				}
				instance_masks.push_back(mask);
			} else {
				instance_masks.push_back(surface_mask(surf, geometry_data[geometry_data.size() - 1], material_ready && !mat_data->shader_failed));
			}

			surf = surf->next;
		}
	}

	if (!front_layer_rect.has_area() && !(p_rt_flags & SceneShaderRaytracing::RT_FLAG_TRANSPARENCY_PEELING)) {
		front_layer_instance_count = 0; // All of them off screen: nothing for the front layer pass.
	}

	// -----------------------------------------------------------------------
	// Phase 2: GPU compute — merged MultiMesh BLAS dispatches.
	// -----------------------------------------------------------------------
	RD::ComputeListID compute_list = RD::get_singleton()->compute_list_begin();

	for (const PendingMMSurface &pending : pending_mm_surfaces) {
		uint32_t mm_pre_build_size = dirty_blas_list.size();
		uint32_t mm_pre_refit_size = dirty_blas_update_list.size();
		RTSurfaceData merged_sd;
		bool use_merged = !pending.per_instance && pending.mm_gpu_buffer.is_valid() &&
				_build_merged_mm_blas(pending.mm_rid, pending.mm_gpu_buffer, pending.mesh_surface,
						pending.mm_count, pending.surface_index, pending.mm_slot, pending.surface_counter, pending.lod,
						pending.displace, pending.reevaluate, pending.camera_dependent, pending.rebuild_only, pending.mat_data, pending.material_rid, pending.material_counter,
						pending.material_ready && !(pending.inst_flags & RD::ACCELERATION_STRUCTURE_INSTANCE_FORCE_OPAQUE_BIT),
						pending.instance_transform, pending.prev_instance_transform,
						uint32_t(pending.mm_surf->owner->shader_uniforms_offset),
						compute_list, dirty_blas_list, dirty_blas_update_list, &merged_sd);

		if (use_merged) {
			if (pending.displace) {
				merged_displaced_records.push_back(geometry_data.size());
			}
			blass.push_back(merged_sd.blas);
			blas_transforms.push_back(pending.instance_transform);
			geometry_data.push_back(merged_sd.geometry);
			geometry_data[geometry_data.size() - 1].layer_mask = pending.mm_surf->owner->layer_mask;
			geometry_data[geometry_data.size() - 1].visibility_fade = visibility_fade(pending.mm_surf->owner);
			geometry_data[geometry_data.size() - 1].material_feedback = material_feedback(pending.mm_surf);
			geometry_data[geometry_data.size() - 1].flags |= shadow_group_flags(pending.mm_surf->owner);
			sbt_offsets.push_back(pending.mat_data->rt_sbt_offset);
			material_data.push_back(pending.mat_data->data);
			material_data[material_data.size() - 1].instance_uniforms_ofs = uint32_t(pending.mm_surf->owner->shader_uniforms_offset);
			// The node's motion; its instances' own is the hit shader's (multimesh_previous_position()).
			if (pending.transform_moved) {
				motion_indices.push_back((int32_t)motion_transforms.size());
				RT_InstanceMotionData motion = {};
				RendererRD::MaterialStorage::store_transform_transposed_3x4(pending.prev_instance_transform, motion.prev_object_to_world);
				motion_transforms.push_back(motion);
			} else {
				motion_indices.push_back(-1);
			}
			// A mirrored instance of the MultiMesh is mirrored in the merged BLAS as raster draws it: only the node's mirror
			// flag counts.
			const RTTriangleFacing facing = triangle_facing(pending.mm_surf->shader, pending.mm_surf->owner->mirror, pending.instance_transform);
			geometry_data[geometry_data.size() - 1].flags |= facing.geometry_flags;
			instance_flags.push_back(pending.inst_flags | facing.instance_flags);
			instance_masks.push_back(surface_mask(pending.mm_surf, geometry_data[geometry_data.size() - 1], pending.material_ready && !pending.mat_data->shader_failed));
			if (collect_render_info) {
				tlas_instance_count++;
				uint32_t prim_count = merged_sd.primitive_count;
				tlas_primitive_count += prim_count;
				uint32_t build_delta = dirty_blas_list.size() - mm_pre_build_size;
				uint32_t refit_delta = dirty_blas_update_list.size() - mm_pre_refit_size;
				rt_blas_builds += build_delta;
				rt_blas_refits += refit_delta;
				rt_triangles_built += prim_count * build_delta;
				rt_triangles_refit += prim_count * refit_delta;
			}
		} else if (tlas_expand_supported && pending.mm_gpu_buffer.is_valid()) {
			// One TLAS instance per instance, sharing the mesh's BLAS, written on the GPU from the MultiMesh buffer
			// (_build_tlas_with_expanded_multimeshes()): no copy of the instances to the CPU, no work per instance here.
			RTSurfaceData *surf_data = process_surface(pending.mm_surf, pending.mesh_surface,
					pending.surface_counter, pending.instance_transform, dirty_blas_list);
			if (!surf_data || !surf_data->blas.is_valid()) {
				continue;
			}

			RT_GeometryData mm_geometry = surf_data->geometry;
			// A particle's instance: the 3D layout with color and custom data (particles_copy.glsl: 3 rows of transform, COLOR,
			// INSTANCE_CUSTOM), current and previous copies as raster's motion vectors read them.
			uint32_t particles_current_offset = 0;
			uint32_t particles_prev_offset = 0;
			if (pending.particles) {
				RendererRD::ParticlesStorage::get_singleton()->particles_get_instance_buffer_motion_vectors_offsets(pending.mm_rid, particles_current_offset, particles_prev_offset);
				const uint64_t address = _buffer_address(pending.mm_gpu_buffer);
				mm_geometry.multimesh_address_lo = uint32_t(address);
				mm_geometry.multimesh_address_hi = uint32_t(address >> 32);
				mm_geometry.multimesh_stride = RT_PARTICLE_INSTANCE_FLOATS;
				mm_geometry.multimesh_offset = particles_current_offset;
				mm_geometry.multimesh_previous_offset = particles_current_offset;
				mm_geometry.multimesh_vertex_count = UINT32_MAX;
				mm_geometry.multimesh_data_offsets = 12u | (16u << 16);
				multimesh_buffers_read_this_frame.push_back(pending.mm_gpu_buffer);
			} else if (_set_multimesh_instance_data(mm_geometry, pending.mm_rid, pending.mm_gpu_buffer, UINT32_MAX)) {
				multimesh_buffers_read_this_frame.push_back(pending.mm_gpu_buffer);
			}
			mm_geometry.layer_mask = pending.mm_surf->owner->layer_mask;
			// The node's fade, for every instance the GPU writes from this record.
			mm_geometry.visibility_fade = visibility_fade(pending.mm_surf->owner);
			mm_geometry.material_feedback = material_feedback(pending.mm_surf);
			mm_geometry.flags |= shadow_group_flags(pending.mm_surf->owner);
			RT_MaterialData mm_material = pending.mat_data->data;
			mm_material.instance_uniforms_ofs = uint32_t(pending.mm_surf->owner->shader_uniforms_offset);
			// The facing of the node's transform for every instance, which the GPU writes: an instance mirrored by its own
			// transform keeps the facing of its mesh, where raster's mirrors.
			const RTTriangleFacing facing = triangle_facing(pending.mm_surf->shader, pending.mm_surf->owner->mirror, pending.instance_transform);
			mm_geometry.flags |= facing.geometry_flags;

			TlasExpandJob job;
			RendererRD::MaterialStorage::store_transform_transposed_3x4(pending.instance_transform, job.data.node);
			RendererRD::MaterialStorage::store_transform_transposed_3x4(pending.transform_moved ? pending.prev_instance_transform : pending.instance_transform, job.data.prev_node);
			RendererRD::MaterialStorage::store_transform_transposed_3x4(surf_data->is_compressed ? surf_data->aabb_transform : Transform3D(), job.data.aabb);
			const uint64_t mm_address = _buffer_address(pending.mm_gpu_buffer);
			job.data.mm_address_lo = uint32_t(mm_address);
			job.data.mm_address_hi = uint32_t(mm_address >> 32);
			if (pending.particles) {
				job.data.mm_stride = RT_PARTICLE_INSTANCE_FLOATS;
				job.data.mm_offset = particles_current_offset;
				// Equal when the copies did not alternate (ParticlesStorage::update_particles(): motion vectors used, index
				// draw order, processed the previous frame).
				job.data.mm_prev_offset = particles_prev_offset;
				job.particles = pending.particle_data;
			} else {
				job.data.mm_stride = mesh_storage->multimesh_get_stride(pending.mm_rid);
				job.data.mm_offset = mesh_storage->multimesh_get_current_instance_offset(pending.mm_rid);
				// The instances' previous transforms, as raster's motion vectors read them (while a viewport uses them).
				uint32_t mm_motion_current_offset = 0;
				uint32_t mm_prev_offset = 0;
				const bool mm_moved = mesh_storage->_multimesh_get_motion_vectors_offsets(pending.mm_rid, mm_motion_current_offset, mm_prev_offset) && mm_prev_offset != job.data.mm_offset;
				job.data.mm_prev_offset = mm_moved ? mm_prev_offset : job.data.mm_offset;
				job.has_motion = mm_moved || pending.transform_moved;
				if (mesh_storage->multimesh_uses_indirect(pending.mm_rid)) {
					// The instance count raster's indirect draw reads, which the GPU may write: read on the GPU too, never
					// copied back. pending.mm_count reserves every instance.
					const RID command_buffer = mesh_storage->_multimesh_get_command_buffer_rd_rid(pending.mm_rid);
					const uint64_t count_address = command_buffer.is_valid() ? _buffer_address(command_buffer) : 0;
					if (count_address != 0) {
						job.count_buffer = command_buffer;
						job.data.count_address_lo = uint32_t(count_address);
						job.data.count_address_hi = uint32_t(count_address >> 32);
						job.data.count_word = pending.surface_index * RendererRD::MeshStorage::INDIRECT_MULTIMESH_COMMAND_STRIDE + 1;
					}
				}
			}
			mm_geometry.multimesh_first_instance = job.data.mm_offset;
			job.data.template_index = tlas_expand_geometry_templates.size();
			job.mask = surface_mask(pending.mm_surf, mm_geometry, pending.material_ready && !pending.mat_data->shader_failed);
			tlas_expand_geometry_templates.push_back(mm_geometry);
			tlas_expand_material_templates.push_back(mm_material);
			job.blas = surf_data->blas;
			// Not for particles yet: their cut-out runs the any-hit shader.
			if (!pending.particles && pending.material_ready && !(pending.inst_flags & RD::ACCELERATION_STRUCTURE_INSTANCE_FORCE_OPAQUE_BIT)) {
				RTOmmEntry *omm = _omm_entry(pending.mesh_surface, mesh_storage->multimesh_get_mesh(pending.mm_rid), pending.surface_index, pending.surface_counter, pending.material_rid, pending.mat_data, true);
				const RID omm_blas = omm ? _omm_static_blas(omm, pending.mesh_surface, dirty_blas_list) : RID();
				if (omm_blas.is_valid()) {
					job.blas = omm_blas;
				}
			}
			job.mm_gpu_buffer = pending.mm_gpu_buffer;
			job.count = pending.mm_count;
			job.sbt_offset = pending.mat_data->rt_sbt_offset;
			job.flags = pending.inst_flags | facing.instance_flags;
			if (pending.particles && !RenderForwardClustered::pt_traces_particles_surface(pending.mm_surf) && (job.mask & RT_INSTANCE_MASK_CAMERA)) {
				// pathtracing_rasterized particles: the raster pass draws them over the traced image, as a mesh's card.
				job.mask = (job.mask & ~RT_INSTANCE_MASK_CAMERA) | RT_INSTANCE_MASK_SECONDARY;
			}
			tlas_expand_jobs.push_back(job);

			if (collect_render_info) {
				tlas_instance_count += pending.mm_count;
				uint32_t vertices = mesh_storage->mesh_surface_get_vertices_drawn_count(pending.mesh_surface);
				uint32_t prim_count = _rt_indices_to_primitives(pending.mm_surf->primitive, vertices);
				tlas_primitive_count += prim_count * pending.mm_count;
				uint32_t build_delta = dirty_blas_list.size() - mm_pre_build_size;
				rt_blas_builds += build_delta;
				rt_triangles_built += prim_count * build_delta;
			}
		} else {
			// Without the standard instance layout: the instances read back to the CPU, one TLAS instance each.
			const float *mm_data = mesh_storage->multimesh_get_local_data_ptr_async(pending.mm_rid);
			if (!mm_data) {
				continue;
			}

			const uint32_t mm_stride = mesh_storage->multimesh_get_stride(pending.mm_rid);
			const uint32_t mm_cur_offset = mesh_storage->multimesh_get_current_instance_offset(pending.mm_rid);

			RTSurfaceData *surf_data = process_surface(pending.mm_surf, pending.mesh_surface,
					pending.surface_counter, pending.instance_transform, dirty_blas_list);
			if (!surf_data || !surf_data->blas.is_valid()) {
				continue;
			}

			RT_GeometryData mm_geometry = surf_data->geometry;
			mm_geometry.visibility_fade = visibility_fade(pending.mm_surf->owner);
			mm_geometry.material_feedback = material_feedback(pending.mm_surf);
			const bool reads_multimesh = _set_multimesh_instance_data(mm_geometry, pending.mm_rid, pending.mm_gpu_buffer, UINT32_MAX);
			if (reads_multimesh) {
				multimesh_buffers_read_this_frame.push_back(pending.mm_gpu_buffer);
			}
			// The instances' previous transforms, as raster's motion vectors read them (while a viewport uses them).
			uint32_t mm_motion_current_offset = 0;
			uint32_t mm_prev_offset = 0;
			const bool mm_moved = mesh_storage->_multimesh_get_motion_vectors_offsets(pending.mm_rid, mm_motion_current_offset, mm_prev_offset) && mm_prev_offset != mm_cur_offset;
			auto read_mm_xform = [](const float *d) {
				Transform3D xform;
				xform.basis.rows[0][0] = d[0];
				xform.basis.rows[0][1] = d[1];
				xform.basis.rows[0][2] = d[2];
				xform.origin.x = d[3];
				xform.basis.rows[1][0] = d[4];
				xform.basis.rows[1][1] = d[5];
				xform.basis.rows[1][2] = d[6];
				xform.origin.y = d[7];
				xform.basis.rows[2][0] = d[8];
				xform.basis.rows[2][1] = d[9];
				xform.basis.rows[2][2] = d[10];
				xform.origin.z = d[11];
				return xform;
			};

			for (uint32_t mi = 0; mi < pending.mm_count; mi++) {
				const Transform3D mm_xform = read_mm_xform(mm_data + (mm_cur_offset + mi) * mm_stride);
				const Transform3D prev_mm_xform = mm_moved ? read_mm_xform(mm_data + (mm_prev_offset + mi) * mm_stride) : mm_xform;

				Transform3D final_transform = pending.instance_transform * mm_xform;
				if (surf_data->is_compressed) {
					final_transform = final_transform * surf_data->aabb_transform;
				}

				blass.push_back(surf_data->blas);
				blas_transforms.push_back(final_transform);
				geometry_data.push_back(mm_geometry);
				geometry_data[geometry_data.size() - 1].layer_mask = pending.mm_surf->owner->layer_mask;
				geometry_data[geometry_data.size() - 1].flags |= shadow_group_flags(pending.mm_surf->owner);
				geometry_data[geometry_data.size() - 1].multimesh_first_instance = mm_cur_offset;
				geometry_data[geometry_data.size() - 1].multimesh_offset = mm_cur_offset + mi;
				geometry_data[geometry_data.size() - 1].multimesh_previous_offset = mm_cur_offset + mi;
				sbt_offsets.push_back(pending.mat_data->rt_sbt_offset);
				material_data.push_back(pending.mat_data->data);
				material_data[material_data.size() - 1].instance_uniforms_ofs = uint32_t(pending.mm_surf->owner->shader_uniforms_offset);

				// Each instance's own motion too: a moving unit of a MultiMesh had none, and DLSS kept its texture where it
				// was on screen.
				if (pending.transform_moved || prev_mm_xform != mm_xform) {
					Transform3D prev_final = (pending.transform_moved ? pending.prev_instance_transform : pending.instance_transform) * prev_mm_xform;
					if (surf_data->is_compressed) {
						prev_final = prev_final * surf_data->aabb_transform;
					}
					motion_indices.push_back((int32_t)motion_transforms.size());
					RT_InstanceMotionData motion = {};
					RendererRD::MaterialStorage::store_transform_transposed_3x4(prev_final, motion.prev_object_to_world);
					motion_transforms.push_back(motion);
				} else {
					motion_indices.push_back(-1);
				}

				// The TLAS instance holds the instance's own mirroring, which raster does not undo (it culls with the node's).
				const RTTriangleFacing facing = triangle_facing(pending.mm_surf->shader, pending.mm_surf->owner->mirror, final_transform);
				geometry_data[geometry_data.size() - 1].flags |= facing.geometry_flags;
				instance_flags.push_back(pending.inst_flags | facing.instance_flags);
				instance_masks.push_back(surface_mask(pending.mm_surf, geometry_data[geometry_data.size() - 1], pending.material_ready && !pending.mat_data->shader_failed));
			}

			if (collect_render_info) {
				tlas_instance_count += pending.mm_count;
				uint32_t vertices = mesh_storage->mesh_surface_get_vertices_drawn_count(pending.mesh_surface);
				uint32_t prim_count = _rt_indices_to_primitives(pending.mm_surf->primitive, vertices);
				tlas_primitive_count += prim_count * pending.mm_count;
				uint32_t build_delta = dirty_blas_list.size() - mm_pre_build_size;
				uint32_t refit_delta = dirty_blas_update_list.size() - mm_pre_refit_size;
				rt_blas_builds += build_delta;
				rt_blas_refits += refit_delta;
				rt_triangles_built += prim_count * build_delta;
				rt_triangles_refit += prim_count * refit_delta;
			}
		}
	}

	// rendering/pathtracing/transparent_shadows: the copy of a transparent surface only the shadow rays see. Not forced
	// opaque (its any-hit runs, unlike the front layer instance's) and RT_GEOM_FLAG_TRANSPARENT_SHADOW: the any-hit lets
	// the ray through with its light filtered (RT_TRANSPARENT_SHADOWS). Both faces for a double-sided caster.
	const uint32_t walked_count = blass.size();
	for (uint32_t i = 0; i < walked_count; i++) {
		if (!(instance_masks[i] & RT_INSTANCE_MASK_TRANSPARENT_SHADOW)) {
			continue;
		}
		const bool double_sided = instance_masks[i] & RT_INSTANCE_MASK_DOUBLE_SIDED_SHADOW;
		instance_masks[i] &= ~(RT_INSTANCE_MASK_TRANSPARENT_SHADOW | RT_INSTANCE_MASK_DOUBLE_SIDED_SHADOW);
		RT_GeometryData geometry = geometry_data[i];
		geometry.flags |= RT_GEOM_FLAG_TRANSPARENT_SHADOW;
		blass.push_back(blass[i]);
		blas_transforms.push_back(blas_transforms[i]);
		geometry_data.push_back(geometry);
		material_data.push_back(material_data[i]);
		sbt_offsets.push_back(sbt_offsets[i]);
		motion_indices.push_back(motion_indices[i]);
		uint32_t flags = instance_flags[i] & ~uint32_t(RD::ACCELERATION_STRUCTURE_INSTANCE_FORCE_OPAQUE_BIT);
		if (double_sided) {
			flags |= RD::ACCELERATION_STRUCTURE_INSTANCE_TRIANGLE_FACING_CULL_DISABLE_BIT;
		}
		instance_flags.push_back(flags);
		instance_masks.push_back(RT_INSTANCE_MASK_SHADOW);
	}

	// The shadow rays ignore the faces turned away from the light, as raster's shadow pass culls them. A double-sided
	// shadow caster gets a second instance only the shadow rays see, with face culling off.
	const uint32_t instance_count = blass.size();
	for (uint32_t i = 0; i < instance_count; i++) {
		if (!(instance_masks[i] & RT_INSTANCE_MASK_DOUBLE_SIDED_SHADOW)) {
			continue;
		}
		instance_masks[i] &= ~RT_INSTANCE_MASK_DOUBLE_SIDED_SHADOW;
		if (instance_flags[i] & RD::ACCELERATION_STRUCTURE_INSTANCE_TRIANGLE_FACING_CULL_DISABLE_BIT) {
			continue;
		}
		instance_masks[i] &= ~RT_INSTANCE_MASK_SHADOW;
		blass.push_back(blass[i]);
		blas_transforms.push_back(blas_transforms[i]);
		geometry_data.push_back(geometry_data[i]);
		material_data.push_back(material_data[i]);
		sbt_offsets.push_back(sbt_offsets[i]);
		motion_indices.push_back(motion_indices[i]);
		instance_flags.push_back(instance_flags[i] | RD::ACCELERATION_STRUCTURE_INSTANCE_TRIANGLE_FACING_CULL_DISABLE_BIT);
		instance_masks.push_back(RT_INSTANCE_MASK_SHADOW);
	}
	const uint32_t expand_job_count = tlas_expand_jobs.size();
	for (uint32_t i = 0; i < expand_job_count; i++) {
		TlasExpandJob &job = tlas_expand_jobs[i];
		if (!(job.mask & RT_INSTANCE_MASK_DOUBLE_SIDED_SHADOW)) {
			continue;
		}
		job.mask &= ~RT_INSTANCE_MASK_DOUBLE_SIDED_SHADOW;
		if (job.flags & RD::ACCELERATION_STRUCTURE_INSTANCE_TRIANGLE_FACING_CULL_DISABLE_BIT) {
			continue;
		}
		job.mask &= ~RT_INSTANCE_MASK_SHADOW;
		TlasExpandJob shadow_job = job;
		shadow_job.flags |= RD::ACCELERATION_STRUCTURE_INSTANCE_TRIANGLE_FACING_CULL_DISABLE_BIT;
		shadow_job.mask = RT_INSTANCE_MASK_SHADOW;
		tlas_expand_jobs.push_back(shadow_job);
	}

#ifdef DEBUG_ENABLED
	// The build-time bits share 0x40 / 0x80 with the shadow groups assigned below: an instance or expand job added after
	// the loops above that clear them would keep one, and its shadow rays would meet it as a member of a shadow group.
	{
		uint32_t leftover_bits = 0;
		for (const uint8_t mask : instance_masks) {
			leftover_bits |= mask;
		}
		for (const TlasExpandJob &job : tlas_expand_jobs) {
			leftover_bits |= job.mask;
		}
		leftover_bits &= RT_INSTANCE_MASK_TRANSPARENT_SHADOW | RT_INSTANCE_MASK_DOUBLE_SIDED_SHADOW;
		if (unlikely(leftover_bits != 0)) {
			ERR_PRINT_ONCE(vformat("Path tracing: TLAS instance mask build-time bit(s) 0x%x left before the shadow groups are assigned (an instance was added to build_tlas() after the loops that clear them).", leftover_bits));
		}
	}
#endif

	// rendering/pathtracing/shadow_groups (RT_SHADOW_GROUPS): Light3D.shadow_caster_mask and SELF_SHADOWING, with the
	// build-time bits above cleared, through the TLAS instance mask as NVIDIA's RTShadowGroupTable (49a825dc52
	// render_raytracing.h:954-1037) and as the vendors ask ("use instance masking and ray flags" rather than any-hit
	// shaders, Intel Arc ray tracing developer guide; "Flag geometries or instances as opaque whenever possible", NVIDIA
	// RTX best practices). A caster whose layers are in the caster mask of every shadowed light of the frame keeps
	// RT_INSTANCE_MASK_SHADOW, which the shadow rays meet as without the setting; one in none of them casts nothing, as
	// raster culls its shadow casters by layers & shadow_caster_mask (RendererSceneCull::_light_instance_update_shadow()).
	// One in some of them gets the group bit of its signature, and a SELF_SHADOWING one the SELF_SHADOWING casters' bit
	// (RTShadowGroups): a light's shadow rays take the bits of the groups it casts the shadows of (gather_lights()).
	// Procedural geometry keeps casting for every light: the ray query shadows meet it apart (RT_MASK_PROCEDURAL_SHADOW).
	RTShadowGroups &groups = state->shadow_groups;
	groups.reset();
	static bool caster_mask_warned = false;
	if (shadow_groups || !caster_mask_warned) {
		LocalVector<uint32_t> caster_masks;
		RendererRD::LightStorage *light_storage = RendererRD::LightStorage::get_singleton();
		auto add_caster_mask = [&](RID p_light_instance) {
			const uint32_t caster_mask = light_storage->light_get_shadow_caster_mask(light_storage->light_instance_get_base_light(p_light_instance)) & RT_LAYER_MASK_ALL;
			if (!caster_masks.has(caster_mask)) {
				caster_masks.push_back(caster_mask);
			}
		};
		if (p_shadows_only) {
			// The lights whose shadows the rasterized view traces (LightStorage::update_light_buffers()).
			for (const RID &light_instance : p_render_data->raster_rt_shadow_lights) {
				add_caster_mask(light_instance);
			}
		} else {
			for (const PagedArray<RID> *lights : { p_render_data->lights, p_render_data->rt_lights }) {
				for (uint32_t li = 0; lights && li < (uint32_t)lights->size(); li++) {
					if (light_storage->light_has_path_traced_shadow(light_storage->light_instance_get_base_light((*lights)[li]))) {
						add_caster_mask((*lights)[li]);
					}
				}
			}
		}
		if (!shadow_groups) {
			if (caster_masks.size() > 1 || (caster_masks.size() == 1 && caster_masks[0] != RT_LAYER_MASK_ALL)) {
				WARN_PRINT("A Light3D uses shadow_caster_mask, but rendering/pathtracing/shadow_groups is disabled: the path tracer lets every layer cast its shadows, the rasterizer does not.");
				caster_mask_warned = true;
			}
		} else if (!caster_masks.is_empty()) {
			bool caster_masks_dropped = false;
			for (const uint32_t caster_mask : caster_masks) {
				if (groups.caster_masks.size() == RTShadowGroups::MAX_CASTER_MASKS) {
					// Their lights' shadow rays take every group (RTShadowGroups::shadow_ray_masks()).
					WARN_PRINT_ONCE(vformat("More than %d distinct Light3D.shadow_caster_mask in a frame: the path tracer casts the shadows of every shadow group for the lights past them.", RTShadowGroups::MAX_CASTER_MASKS));
					caster_masks_dropped = true;
					break;
				}
				groups.caster_masks.push_back(caster_mask);
			}
			const uint32_t every_light = groups.caster_masks.size() == 32 ? 0xFFFFFFFFu : (1u << groups.caster_masks.size()) - 1u;

			// One group bit is the SELF_SHADOWING casters' when the frame has some.
			auto is_self_shadowing_caster = [](uint8_t p_mask, const RT_GeometryData &p_geometry) {
				return (p_mask & RT_INSTANCE_MASK_SHADOW) && !(p_geometry.flags & RT_GEOM_FLAG_PROCEDURAL) && (p_geometry.flags & RT_GEOM_FLAG_SELF_SHADOWING);
			};
			bool self_shadowing_casters = false;
			for (uint32_t i = 0; i < instance_masks.size() && !self_shadowing_casters; i++) {
				self_shadowing_casters = is_self_shadowing_caster(instance_masks[i], geometry_data[i]);
			}
			for (uint32_t i = 0; i < tlas_expand_jobs.size() && !self_shadowing_casters; i++) {
				self_shadowing_casters = is_self_shadowing_caster(tlas_expand_jobs[i].mask, tlas_expand_geometry_templates[tlas_expand_jobs[i].data.template_index]);
			}
			if (self_shadowing_casters) {
				groups.self_shadow_bit = RT_INSTANCE_MASK_SHADOW_GROUP_1;
				groups.group_capacity = RTShadowGroups::MAX_GROUPS - 1;
			}

			auto assign_shadow_group = [&](uint8_t &r_mask, const RT_GeometryData &p_geometry) {
				if (!(r_mask & RT_INSTANCE_MASK_SHADOW) || (p_geometry.flags & RT_GEOM_FLAG_PROCEDURAL)) {
					return;
				}
				const uint32_t signature = groups.signature_for_layers(p_geometry.layer_mask);
				if (p_geometry.flags & RT_GEOM_FLAG_SELF_SHADOWING) {
					// Its shadows fall on SELF_SHADOWING receivers only, of the lights its layers are in the caster mask of
					// (merged over the frame's SELF_SHADOWING casters).
					r_mask &= ~RT_INSTANCE_MASK_SHADOW;
					if (signature != 0) {
						r_mask |= groups.self_shadow_bit;
						groups.self_shadow_signature |= signature;
						groups.used = true;
					}
					return;
				}
				if (signature == every_light && !caster_masks_dropped) {
					return;
				}
				r_mask &= ~RT_INSTANCE_MASK_SHADOW;
				// In no registered caster mask: it casts nothing, unless a dropped light's could hold it (those take every group).
				if (signature != 0 || caster_masks_dropped) {
					r_mask |= groups.group_bit_for_signature(signature);
					groups.used = true;
				}
			};
			for (uint32_t i = 0; i < instance_masks.size(); i++) {
				assign_shadow_group(instance_masks[i], geometry_data[i]);
			}
			for (TlasExpandJob &job : tlas_expand_jobs) {
				assign_shadow_group(job.mask, tlas_expand_geometry_templates[job.data.template_index]);
			}
		}
	}
	if (OS::get_singleton()->is_stdout_verbose()) {
		// What the shadow groups became, when it changes (--verbose).
		String description = vformat("%d caster masks, %d groups", groups.caster_masks.size(), groups.group_count);
		for (uint32_t g = 0; g < groups.group_count; g++) {
			description += vformat(" [bit 0x%x: signature 0x%x]", groups.group_bits[g], groups.group_signatures[g]);
		}
		if (groups.self_shadow_bit) {
			description += vformat(", SELF_SHADOWING casters: bit 0x%x, signature 0x%x", groups.self_shadow_bit, groups.self_shadow_signature);
		}
		description += groups.used ? ", in use" : ", unused";
		if (description != state->shadow_groups_description) {
			state->shadow_groups_description = description;
			print_verbose("RT: shadow groups: " + description + ".");
		}
	}
	// The GPU's instances, records and motion transforms follow the CPU's.
	for (TlasExpandJob &job : tlas_expand_jobs) {
		job.data.first_slot = blass.size() + tlas_expand_instance_count;
		tlas_expand_instance_count += job.count;
		if (job.has_motion) {
			job.data.first_motion = motion_transforms.size() + tlas_expand_motion_count;
			tlas_expand_motion_count += job.count;
		} else {
			job.data.first_motion = RT_EXPAND_NO_MOTION;
		}
	}

	// Phase 3: BLAS / TLAS build.
	if (collect_render_info) {
		p_render_data->render_info->info[RSE::VIEWPORT_RENDER_INFO_TYPE_VISIBLE][RSE::VIEWPORT_RENDER_INFO_OBJECTS_IN_FRAME] += tlas_instance_count;
		p_render_data->render_info->info[RSE::VIEWPORT_RENDER_INFO_TYPE_VISIBLE][RSE::VIEWPORT_RENDER_INFO_PRIMITIVES_IN_FRAME] += tlas_primitive_count;
		p_render_data->render_info->info[RSE::VIEWPORT_RENDER_INFO_TYPE_VISIBLE][RSE::VIEWPORT_RENDER_INFO_RT_TLAS_INSTANCES] += tlas_instance_count;
		p_render_data->render_info->info[RSE::VIEWPORT_RENDER_INFO_TYPE_VISIBLE][RSE::VIEWPORT_RENDER_INFO_RT_BLAS_BUILDS] += rt_blas_builds;
		p_render_data->render_info->info[RSE::VIEWPORT_RENDER_INFO_TYPE_VISIBLE][RSE::VIEWPORT_RENDER_INFO_RT_BLAS_REFITS] += rt_blas_refits;
		p_render_data->render_info->info[RSE::VIEWPORT_RENDER_INFO_TYPE_VISIBLE][RSE::VIEWPORT_RENDER_INFO_RT_TRIANGLES_BUILT] += rt_triangles_built;
		p_render_data->render_info->info[RSE::VIEWPORT_RENDER_INFO_TYPE_VISIBLE][RSE::VIEWPORT_RENDER_INFO_RT_TRIANGLES_REFIT] += rt_triangles_refit;
	}

#ifdef TOOLS_ENABLED
	// GODOT_RT_LOG_CACHES=1: the size of every cache and of the frame's work every 600 frames, to see what grows over a
	// session (dungeon trips, streaming). Editor builds only, like the frame's counters it prints.
	static const bool log_caches = OS::get_singleton()->get_environment("GODOT_RT_LOG_CACHES") == "1";
	if (log_caches && RSG::rasterizer->get_frame_number() % 600 == 0) {
		uint32_t live_surfaces = 0;
		for (uint32_t i = 0; i < surface_chunks.size(); i++) {
			if (surface_chunks[i]) {
				for (uint32_t j = 0; j < RT_CACHE_CHUNK_SIZE; j++) {
					live_surfaces += surface_chunks[i][j].ptr && surface_chunks[i][j].ptr->blas.is_valid() ? 1 : 0;
				}
			}
		}
		uint32_t live_materials = 0;
		for (uint32_t i = 0; i < material_chunks.size(); i++) {
			if (material_chunks[i]) {
				for (uint32_t j = 0; j < RT_CACHE_CHUNK_SIZE; j++) {
					live_materials += material_chunks[i][j].ptr ? 1 : 0;
				}
			}
		}
		// The merged buffers by when they were last traced: the unused budget holds those older than 60 frames.
		uint64_t merged_mb[3] = {};
		uint32_t merged_traced = 0;
		uint32_t merged_traced_omm = 0;
		for (const RID &rid : merged_mm_pool.get_owned_list()) {
			const RTMergedMMEntry *e = merged_mm_pool.get_or_null(rid);
			const uint32_t age = RSG::rasterizer->get_frame_number() - e->last_used_frame;
			merged_mb[age <= 2 ? 0 : (age <= 60 ? 1 : 2)] += e->buffer_bytes;
			if (age <= 2) {
				merged_traced++;
				merged_traced_omm += e->built_omm_micromap.is_valid() ? 1 : 0;
			}
		}
		print_line(vformat("RTCACHES merged MultiMeshes traced in the last 2 frames: %d, %d with opacity micromaps", merged_traced, merged_traced_omm));
		print_line(vformat("RTCACHES merged MultiMesh buffers: %d MB traced in the last 2 frames, %d MB in the last 60, %d MB older | RD buffers %d MB, textures %d MB",
				int(merged_mb[0] >> 20), int(merged_mb[1] >> 20), int(merged_mb[2] >> 20),
				int(RD::get_singleton()->get_memory_usage(RD::MEMORY_BUFFERS) >> 20), int(RD::get_singleton()->get_memory_usage(RD::MEMORY_TEXTURES) >> 20)));
		const SceneShaderRaytracing *rt_shader = SceneShaderRaytracing::get_singleton();
		print_line(vformat("RTCACHES out of view: %d BLAS updates waiting for their turn | budget-limited %d | oldest held update since the previous log: %d frames",
				out_of_view_deferred, render_info_counters.budget_limited, held_max_age));
		held_max_age = 0;
		print_line(vformat("RTCACHES displaced: %d refit, %d guard rebuilds and %d updates built for removed points since the previous log", displaced_refitted, displaced_guard_rebuilds, displaced_inactive_builds));
		displaced_guard_rebuilds = 0;
		displaced_inactive_builds = 0;
		uint32_t omm_baked = 0;
		for (const KeyValue<RTOmmKey, RTOmmEntry> &E : omm_entries) {
			omm_baked += E.value.micromap.is_valid() ? 1 : 0;
		}
		print_line(vformat("RTCACHES opacity micromaps: %d entries, %d baked, %d queued | bakes since the previous log: %d started, %d done",
				omm_entries.size(), omm_baked, omm_bake_queue.size(), omm_bakes_started, omm_bakes_done));
		omm_bakes_started = 0;
		omm_bakes_done = 0;
		print_line(vformat("RTCACHES materials since the previous log: %d kept their replaced textures' slots, %d built again for a destroyed texture | bindless table version %d",
				materials_textures_forwarded, materials_rebuilt_dead_texture, int64_t(bindless_block ? bindless_block->get_version() : 0)));
		materials_textures_forwarded = 0;
		materials_rebuilt_dead_texture = 0;
		print_line(vformat("RTCACHES frame %d: TLAS %d instances, %d BLAS builds, %d refits | displaced %d (%d vertices), %d deferred | surfaces %d, merged MultiMeshes %d, deformed %d, LOD views %d, materials %d, dedicated UBOs %d | hit groups %d, pipeline swaps %d | video %d MB",
				RSG::rasterizer->get_frame_number(), tlas_instance_count, rt_blas_builds, rt_blas_refits,
				displaced_evaluated, int64_t(displaced_vertices), displaced_deferred,
				live_surfaces, merged_mm_pool.get_rid_count(), deformed_pool.get_rid_count(), lod_views.size(), live_materials, mat_ubo_dedicated_buffers.size(),
				rt_shader->get_hit_group_slot_count(), rt_shader->get_pipeline_swap_count(),
				int(RD::get_singleton()->get_memory_usage(RD::MEMORY_TOTAL) / (1024 * 1024))));
	}
#endif

	SceneShaderRaytracing::get_singleton()->finalize_custom_shaders();

	RD::get_singleton()->compute_list_end();

	// After the merges: the displaced positions overwrite the merged ones before the BLAS builds read them.
	const Error displacement_err = _displace_merged_multimeshes();

	if (p_render_data->environment.is_valid() &&
			RendererEnvironmentStorage::get_singleton()->environment_get_pathtracing_debug_mode(p_render_data->environment) == RS::PT_DEBUG_DYNAMIC_GEOMETRY) {
		_annotate_dynamic_geometry(dirty_blas_list, dirty_blas_update_list);
	} else if (dynamic_geometry_debug.get_tracked_count() > 0) {
		dynamic_geometry_debug.clear();
	}

	// The records first: the instances written on the GPU add theirs after these.
	Error records_err = displacement_err == OK ? finalize_buffers(state) : displacement_err;
	if (records_err == OK) {
		records_err = material_uniforms_err;
	}
	// The cut-outs baked into opacity micromaps and the micromaps built, before the BLASes that use them.
	_omm_dispatch_bakes();
	const Error err = build_acceleration_structures(state, dirty_blas_list, dirty_blas_update_list, records_err);

	_record_render_info(p_render_data);

	if (err != OK) {
		// The view's TLAS is missing, or an earlier frame's: its instances do not match this frame's records, nor its BLASes
		// the ones still alive. Without a state the callers trace nothing; the next frame builds again.
		ERR_PRINT_ONCE("The scene's acceleration structure could not be built: no ray is traced until it is.");
		front_layer_instance_count = 0;
		return nullptr;
	}
	// A manually linked light and an inferred light can share a mesh. Only the former may replace
	// its specular highlight with opaque emission (such as a character's glowing eyes).
	for (const SourceLink &link : specular_links) {
		const UpdateTurns::Source &source = turns.linked_sources[link.instance];
		if (source.traced_effect || (!link.automatic && source.traced_opaque)) {
			state->reflected_lights.insert(link.light);
		}
	}
	return state;
}

void RenderRaytracing::_record_render_info(const RenderDataRD *p_render_data) {
	const RenderInfoCounters &c = render_info_counters;
	// Out of view and far: deforming geometry kept at the state of its last update, for its turn
	// (out_of_view_update_distance, displacement_update_distance) or past the dynamic BLAS budgets; LOD switches waiting for
	// the frame's budget.
	const uint32_t held = out_of_view_deferred + displaced_deferred;
	if (held > 0 || c.budget_limited > 0) {
		_flag_not_ready(RSE::RENDERING_NOT_READY_RT_STALE_GEOMETRY);
	}
	if (c.pending_surfaces > 0) {
		_flag_not_ready(RSE::RENDERING_NOT_READY_RT_PENDING_SURFACES);
	}
	if (!p_render_data->render_info) {
		return;
	}
	const auto kb = [](uint64_t p_bytes) {
		return int(MIN((p_bytes + 999) / 1000, uint64_t(INT32_MAX)));
	};
	const auto clamp_int = [](uint64_t p_value) {
		return int(MIN(p_value, uint64_t(INT32_MAX)));
	};
	int *info = p_render_data->render_info->info[RSE::VIEWPORT_RENDER_INFO_TYPE_VISIBLE];
	info[RSE::VIEWPORT_RENDER_INFO_RT_DYNAMIC_REBAKES] += int(c.rebakes);
	info[RSE::VIEWPORT_RENDER_INFO_RT_DYNAMIC_REBAKE_VERTICES] += clamp_int(c.rebake_vertices);
	info[RSE::VIEWPORT_RENDER_INFO_RT_CAPTURED_MESHES] += int(displaced_evaluated + c.captured);
	info[RSE::VIEWPORT_RENDER_INFO_RT_CAPTURED_VERTICES] += clamp_int(displaced_vertices + c.captured_vertices);
	info[RSE::VIEWPORT_RENDER_INFO_RT_DYNAMIC_UPDATED] += int(c.dynamic_updated);
	info[RSE::VIEWPORT_RENDER_INFO_RT_DYNAMIC_HELD] += int(held);
	info[RSE::VIEWPORT_RENDER_INFO_RT_DYNAMIC_BUDGET_LIMITED] += int(c.budget_limited);
	info[RSE::VIEWPORT_RENDER_INFO_RT_PENDING_SURFACES] += int(c.pending_surfaces);
	// The frame's scratch so far (the views before this one included), from the RenderingDevice's own bookkeeping.
	const RD::AccelerationStructureScratchUsage scratch = RD::get_singleton()->acceleration_structure_get_frame_scratch_usage();
	info[RSE::VIEWPORT_RENDER_INFO_RT_SCRATCH_USED_KB] = kb(scratch.used);
	info[RSE::VIEWPORT_RENDER_INFO_RT_SCRATCH_SIZE_KB] = kb(scratch.size);
	info[RSE::VIEWPORT_RENDER_INFO_RT_SCRATCH_ROLLOVERS] = int(scratch.rollovers);
	info[RSE::VIEWPORT_RENDER_INFO_RT_CAPTURE_ARENA_USED_KB] += kb(c.captured_bytes);
	info[RSE::VIEWPORT_RENDER_INFO_RT_CAPTURE_ARENA_SIZE_KB] = kb(displaced_vb_bytes);
}

void RenderRaytracing::_flag_not_ready(RSE::RenderingNotReadyReason p_reason) {
	const uint64_t frame = RSG::rasterizer->get_frame_number();
	if (not_ready_frame != frame) {
		not_ready_frame = frame;
		frame_not_ready_reasons = 0;
	}
	frame_not_ready_reasons.set_flag(p_reason);
}

BitField<RSE::RenderingNotReadyReason> RenderRaytracing::get_not_ready_reasons() const {
	BitField<RSE::RenderingNotReadyReason> reasons = not_ready_frame == RSG::rasterizer->get_frame_number() ? frame_not_ready_reasons : BitField<RSE::RenderingNotReadyReason>(0);
	if (shader && shader->get_pending_hit_group_count() > 0) {
		reasons.set_flag(RSE::RENDERING_NOT_READY_RT_SHADER_COMPILATION);
	}
	return reasons;
}

void RenderRaytracing::_annotate_dynamic_geometry(const LocalVector<RID> &p_built, const LocalVector<RID> &p_refit) {
	dynamic_geometry_debug.begin_frame(RSG::rasterizer->get_frame_number());
	for (const RID &blas : p_built) {
		dynamic_geometry_debug.record_build(blas);
	}
	for (const RID &blas : p_refit) {
		dynamic_geometry_debug.record_refit(blas);
	}
	// One geometry record per TLAS instance. Captured: displaced by its material's vertex() (a surface, or a merged
	// MultiMesh). Dynamic (settles on a "built idle" color): deformed (skinned, blend shapes, displaced) or merged.
	LocalVector<uint8_t> merged_displaced;
	merged_displaced.resize_initialized(blass.size());
	for (uint32_t record : merged_displaced_records) {
		merged_displaced[record] = 1;
	}
	for (uint32_t i = 0; i < blass.size(); i++) {
		RT_GeometryData &geometry = geometry_data[i];
		const bool captured = (geometry.flags & RT_GEOM_FLAG_DISPLACED) || merged_displaced[i];
		const bool merged = (geometry.multimesh_address_lo | geometry.multimesh_address_hi) != 0 && geometry.multimesh_vertex_count != UINT32_MAX;
		const bool dynamic = (geometry.flags & RT_GEOM_FLAG_DEFORMED) || merged;
		geometry.debug_state = RTDynamicGeometryDebug::pack(dynamic_geometry_debug.observe(blass[i], captured, motion_indices[i] >= 0, dynamic));
	}
	// The MultiMeshes whose instances the GPU writes share their mesh's BLAS: moved when the node or its instances did.
	for (uint32_t i = 0; i < tlas_expand_jobs.size(); i++) {
		const TlasExpandJob &job = tlas_expand_jobs[i];
		RT_GeometryData &geometry = tlas_expand_geometry_templates[job.data.template_index];
		const bool moved = job.data.mm_prev_offset != job.data.mm_offset || memcmp(job.data.node, job.data.prev_node, sizeof(job.data.node)) != 0;
		geometry.debug_state = RTDynamicGeometryDebug::pack(dynamic_geometry_debug.observe(job.blas, false, moved, false));
	}
}

// ---------------------------------------------------------------------------
// Shadow groups (rendering/pathtracing/shadow_groups)
// ---------------------------------------------------------------------------

void RTShadowGroups::reset() {
	caster_masks.clear();
	for (uint32_t g = 0; g < MAX_GROUPS; g++) {
		group_signatures[g] = 0;
		group_bits[g] = 0;
	}
	group_count = 0;
	group_capacity = MAX_GROUPS;
	self_shadow_bit = 0;
	self_shadow_signature = 0;
	used = false;
}

uint32_t RTShadowGroups::signature_for_layers(uint32_t p_layers) const {
	uint32_t signature = 0;
	for (uint32_t i = 0; i < caster_masks.size(); i++) {
		if (p_layers & caster_masks[i]) {
			signature |= 1u << i;
		}
	}
	return signature;
}

uint8_t RTShadowGroups::group_bit_for_signature(uint32_t p_signature) {
	for (uint32_t g = 0; g < group_count; g++) {
		if (group_signatures[g] == p_signature) {
			return group_bits[g];
		}
	}
	if (group_count < group_capacity) {
		static constexpr uint8_t bits[MAX_GROUPS] = { RT_INSTANCE_MASK_SHADOW_GROUP_0, RT_INSTANCE_MASK_SHADOW_GROUP_1 };
		group_signatures[group_count] = p_signature;
		group_bits[group_count] = bits[group_count];
		return group_bits[group_count++];
	}
	// Past the free bits: into the last group, whose lights become the union of both. A light then casts the shadows of
	// casters it would not have (never fewer), as NVIDIA's table past its 6 groups.
	WARN_PRINT_ONCE(vformat("More than %d sets of Light3D.shadow_caster_mask a shadow caster can be in: the path tracer merges them, some lights cast shadows the rasterizer does not (rendering/pathtracing/shadow_groups).", group_capacity));
	group_signatures[group_count - 1] |= p_signature;
	return group_bits[group_count - 1];
}

uint32_t RTShadowGroups::shadow_ray_masks(uint32_t p_caster_mask) const {
	uint32_t masks = RT_INSTANCE_MASK_SHADOW;
	if (!used) {
		return masks;
	}
	const int64_t index = caster_masks.find(p_caster_mask & RT_LAYER_MASK_ALL);
	if (index < 0) {
		// A caster mask past RTShadowGroups::MAX_CASTER_MASKS: every group.
		return masks | non_self_shadow_bits() | (uint32_t(self_shadow_bit) << 8);
	}
	for (uint32_t g = 0; g < group_count; g++) {
		if (group_signatures[g] & (1u << uint32_t(index))) {
			masks |= group_bits[g];
		}
	}
	if (self_shadow_signature & (1u << uint32_t(index))) {
		masks |= uint32_t(self_shadow_bit) << 8;
	}
	return masks;
}

uint8_t RTShadowGroups::non_self_shadow_bits() const {
	uint8_t bits = 0;
	for (uint32_t g = 0; g < group_count; g++) {
		bits |= group_bits[g];
	}
	return bits;
}

// ---------------------------------------------------------------------------
// Light gathering
// ---------------------------------------------------------------------------

uint32_t RenderRaytracing::gather_lights(const RenderDataRD *p_render_data, const RTShadowGroups &p_shadow_groups, const HashSet<RID> &p_reflected_lights, RT_LightData *r_light_data, uint32_t p_max_lights) {
	uint32_t rt_light_count = 0;
	rt_directional_projector = RID();

	if (!p_render_data || !p_render_data->lights) {
		return rt_light_count;
	}

	RendererRD::LightStorage *ls = RendererRD::LightStorage::get_singleton();
	const Transform3D &cam_xform = p_render_data->scene_data->cam_transform;
	const Vector3 cam_pos = cam_xform.origin;
	const Vector3 cam_forward = -cam_xform.basis.get_column(2).normalized(); // -Z is forward in Godot.

	// Compute light energy matching rasterizer conventions
	auto compute_light_energy = [&](RID p_base, RSE::LightType p_type) -> float {
		float sign = ls->light_is_negative(p_base) ? -1.0f : 1.0f;
		float e = sign * ls->light_get_param(p_base, RSE::LIGHT_PARAM_ENERGY);
		if (owner->is_using_physical_light_units()) {
			e *= ls->light_get_param(p_base, RSE::LIGHT_PARAM_INTENSITY);
			if (p_type == RSE::LIGHT_OMNI) {
				e *= 1.0f / (Math::PI * 4.0f);
			} else if (p_type == RSE::LIGHT_SPOT) {
				e *= 1.0f / Math::PI;
			} else if (p_type == RSE::LIGHT_AREA) {
				e *= 1.0f / (Math::PI * 2.0f);
			}
		} else {
			e *= Math::PI;
		}
		if (p_render_data->camera_attributes.is_valid()) {
			e *= RSG::camera_attributes->camera_attributes_get_exposure_normalization_factor(p_render_data->camera_attributes);
		}
		return e;
	};

	// Scoring helper: approximate power/solid-angle contribution.
	struct LightScore {
		RID light_instance;
		float score;
		float distance_fade; // Light3D.distance_fade_*: the light's energy.
		float shadow_opacity; // 0: no shadow.
	};

	LocalVector<LightScore> positional_lights;

	// Lights behind the camera are deprioritized. The penalty ramps in linearly
	// over BEHIND_FRUSTUM_BUFFER_M so nearby behind-camera lights aren't punished harshly.
	// At or in front of the camera plane: no penalty. Beyond the buffer: full penalty.
	static const float BEHIND_FRUSTUM_PENALTY = 0.05f;
	static const float BEHIND_FRUSTUM_BUFFER_M = 20.0f;

	// Helper: score a positional light and add to candidates.
	auto score_positional_light = [&](RID light_instance) {
		RID base = ls->light_instance_get_base_light(light_instance);
		Transform3D xform = ls->light_instance_get_base_transform(light_instance);
		Vector3 light_pos = xform.origin;
		Vector3 to_light = light_pos - cam_pos;
		// The distance fade as raster's update_light_buffers() applies it (LightStorage::distance_fade_factor(), from the
		// camera to the light): the energy fades from distance_fade_begin over distance_fade_length, past which raster
		// drops the light, and the shadow's opacity from distance_fade_shadow over the same length, unless
		// rendering/pathtracing/force_light_shadows ignores it.
		const float camera_distance = to_light.length();
		const float distance_fade = ls->light_get_distance_fade(base, camera_distance);
		if (distance_fade <= 0.0f) {
			return;
		}
		float dist_sq = MAX(to_light.dot(to_light), 0.01f);
		Color color = ls->light_get_color(base);
		// The energy the light is traced with (physical units included); a negative light counts by its magnitude.
		const RSE::LightType type = ls->light_get_type(base);
		float energy = Math::abs(compute_light_energy(base, type));
		if (type == RSE::LIGHT_AREA) {
			const Vector2 size = ls->light_area_get_size(base);
			if (size.x * size.x < 1e-7f || size.y * size.y < 1e-7f) {
				return; // No surface to emit from, as in raster's light_process_area().
			}
			if (!ls->light_area_get_normalize_energy(base)) {
				energy *= size.x * size.y;
			}
		}
		float lum = color.r * 0.2126f + color.g * 0.7152f + color.b * 0.0722f;

		// Range factor: strongly prefer lights with a large influence radius. A positional light always has a range, at least 0.001 as
		// in raster (LightStorage::update_light_buffers()): a range of 0 is not an infinite one.
		const float range = MAX(0.001f, ls->light_get_param(base, RSE::LIGHT_PARAM_RANGE));
		const float range_factor = range * range;

		// Signed depth of the light along the camera forward axis (world units).
		// Positive = in front, negative = behind. Ramp penalty in over the buffer zone.
		float forward_depth = to_light.dot(cam_forward);
		float t = CLAMP((forward_depth + BEHIND_FRUSTUM_BUFFER_M) / BEHIND_FRUSTUM_BUFFER_M, 0.0f, 1.0f);
		float frustum_factor = Math::lerp(BEHIND_FRUSTUM_PENALTY, 1.0f, t);

		float score = (energy * distance_fade * lum * range_factor * frustum_factor) / dist_sq;

		LightScore ls_entry = {};
		ls_entry.light_instance = light_instance;
		ls_entry.score = score;
		ls_entry.distance_fade = distance_fade;
		ls_entry.shadow_opacity = ls->light_get_path_traced_shadow_opacity(base, camera_distance);
		positional_lights.push_back(ls_entry);
	};

	// Directional lights from the frustum-culled list (they're global, always included).
	const PagedArray<RID> &lights = *p_render_data->lights;
	for (uint32_t li = 0; li < (uint32_t)lights.size(); li++) {
		RID light_instance = lights[li];
		RID base = ls->light_instance_get_base_light(light_instance);
		RSE::LightType type = ls->light_get_type(base);

		if (type != RSE::LIGHT_DIRECTIONAL) {
			continue;
		}
		// Seen by the sky shaders only, as in raster's update_light_buffers().
		if (ls->light_directional_get_sky_mode(base) == RSE::LIGHT_DIRECTIONAL_SKY_MODE_SKY_ONLY) {
			continue;
		}
		if (rt_light_count >= p_max_lights) {
			break;
		}
		RT_LightData &ld = r_light_data[rt_light_count];
		Transform3D xform = ls->light_instance_get_base_transform(light_instance);
		Vector3 dir = -xform.basis.get_column(2).normalized();
		ld.position[0] = dir.x;
		ld.position[1] = dir.y;
		ld.position[2] = dir.z;
		ld.type = RT_LIGHT_TYPE_DIRECTIONAL;
		Color linear_col = ls->light_get_color(base).srgb_to_linear();
		float energy = compute_light_energy(base, RSE::LIGHT_DIRECTIONAL);
		ld.emission[0] = linear_col.r * energy;
		ld.emission[1] = linear_col.g * energy;
		ld.emission[2] = linear_col.b * energy;
		ld.radius = Math::deg_to_rad(ls->light_get_param(base, RSE::LIGHT_PARAM_SIZE) * 0.5f); // Half-angle in radians.
		ld.attenuation = 0.0f; // No distance attenuation.
		ld.inv_max_range = -1.0f; // Infinite range.
		ld.max_range_squared = 0.0f;
		ld.specular_amount = ls->light_get_param(base, RSE::LIGHT_PARAM_SPECULAR);
		ld.indirect_energy = ls->light_get_param(base, RSE::LIGHT_PARAM_INDIRECT_ENERGY);
		ld.inv_spot_attenuation = 0.0f;
		ld.cos_spot_angle = 0.0f;
		ld.spot_direction[0] = 0.0f;
		ld.spot_direction[1] = 0.0f;
		ld.spot_direction[2] = 0.0f;
		ld.cull_mask = ls->light_get_cull_mask(base);
		ld.shadow_opacity = ls->light_has_path_traced_shadow(base) ? ls->light_get_param(base, RSE::LIGHT_PARAM_SHADOW_OPACITY) : 0.0f;

		// The projector, as raster's update_light_buffers() maps it (in view space there): the first directional light
		// with one has the texture binding.
		memset(ld.projector_uv_x, 0, sizeof(ld.projector_uv_x));
		memset(ld.projector_uv_y, 0, sizeof(ld.projector_uv_y));
		ld.projector_enabled = 0;
		ld.projector_texture = 0;
		ld.shadow_ray_masks = p_shadow_groups.shadow_ray_masks(ls->light_get_shadow_caster_mask(base));
		ld.reflected_source = 0;
		const RID projector = ls->light_get_projector(base);
		if (projector.is_valid() && rt_directional_projector.is_null()) {
			const RID projector_texture = RendererRD::TextureStorage::get_singleton()->texture_get_rd_texture(projector, true);
			if (projector_texture.is_valid()) {
				const Transform3D world_to_light = xform.orthonormalized().affine_inverse();
				const Vector2 size = ls->light_directional_get_projector_size(base);
				const Vector2 offset = ls->light_directional_get_projector_offset(base);
				for (int k = 0; k < 3; k++) {
					ld.projector_uv_x[k] = world_to_light.basis.rows[0][k] / size.x;
					ld.projector_uv_y[k] = -world_to_light.basis.rows[1][k] / size.y;
				}
				ld.projector_uv_x[3] = (world_to_light.origin.x - offset.x) / size.x + 0.5f;
				ld.projector_uv_y[3] = 0.5f - (world_to_light.origin.y - offset.y) / size.y;
				ld.projector_enabled = 1;
				rt_directional_projector = projector_texture;
			}
		}
		rt_light_count++;
	}

	// Positional lights from the AABB-culled RT list (superset of frustum).
	if (p_render_data->rt_lights) {
		const PagedArray<RID> &rt_lights = *p_render_data->rt_lights;
		for (uint32_t li = 0; li < (uint32_t)rt_lights.size(); li++) {
			score_positional_light(rt_lights[li]);
		}
	}

	// Sort all positional lights by score descending.
	struct LightScoreComparator {
		bool operator()(const LightScore &a, const LightScore &b) const {
			return a.score > b.score;
		}
	};
	positional_lights.sort_custom<LightScoreComparator>();

	// Fill remaining slots with top positional lights.
	for (uint32_t i = 0; i < positional_lights.size() && rt_light_count < p_max_lights; i++) {
		RID light_instance = positional_lights[i].light_instance;
		RID base = ls->light_instance_get_base_light(light_instance);
		RSE::LightType type = ls->light_get_type(base);

		RT_LightData &ld = r_light_data[rt_light_count];
		Transform3D xform = ls->light_instance_get_base_transform(light_instance);
		ld.position[0] = xform.origin.x;
		ld.position[1] = xform.origin.y;
		ld.position[2] = xform.origin.z;
		ld.type = type == RSE::LIGHT_SPOT ? RT_LIGHT_TYPE_SPOT : (type == RSE::LIGHT_AREA ? RT_LIGHT_TYPE_AREA : RT_LIGHT_TYPE_OMNI);

		Color linear_col = ls->light_get_color(base).srgb_to_linear();
		float energy = compute_light_energy(base, type) * positional_lights[i].distance_fade;
		ld.emission[0] = linear_col.r * energy;
		ld.emission[1] = linear_col.g * energy;
		ld.emission[2] = linear_col.b * energy;
		ld.radius = ls->light_get_param(base, RSE::LIGHT_PARAM_SIZE);
		ld.attenuation = ls->light_get_param(base, RSE::LIGHT_PARAM_ATTENUATION);
		// At least 0.001, as in raster (LightStorage::update_light_buffers()): only the sun has an infinite range.
		const float range = MAX(0.001f, ls->light_get_param(base, RSE::LIGHT_PARAM_RANGE));
		ld.inv_max_range = 1.0f / range;
		ld.max_range_squared = range * range;
		ld.specular_amount = ls->light_get_param(base, RSE::LIGHT_PARAM_SPECULAR) * 2.0f; // Matches rasterizer convention (light_storage.cpp), normalizes 0.5 default to 1.0.
		ld.cull_mask = ls->light_get_cull_mask(base);
		ld.shadow_opacity = positional_lights[i].shadow_opacity;
		ld.indirect_energy = ls->light_get_param(base, RSE::LIGHT_PARAM_INDIRECT_ENERGY);

		if (type == RSE::LIGHT_SPOT) {
			ld.inv_spot_attenuation = 1.0f / MAX(0.001f, ls->light_get_param(base, RSE::LIGHT_PARAM_SPOT_ATTENUATION));
			float spot_angle_deg = ls->light_get_param(base, RSE::LIGHT_PARAM_SPOT_ANGLE);
			ld.cos_spot_angle = Math::cos(Math::deg_to_rad(spot_angle_deg));
			Vector3 spot_dir = -xform.basis.get_column(2).normalized();
			ld.spot_direction[0] = spot_dir.x;
			ld.spot_direction[1] = spot_dir.y;
			ld.spot_direction[2] = spot_dir.z;
		} else {
			ld.inv_spot_attenuation = 0.0f;
			ld.cos_spot_angle = 0.0f;
			ld.spot_direction[0] = 0.0f;
			ld.spot_direction[1] = 0.0f;
			ld.spot_direction[2] = 0.0f;
		}
		memset(ld.projector_uv_x, 0, sizeof(ld.projector_uv_x));
		memset(ld.projector_uv_y, 0, sizeof(ld.projector_uv_y));
		ld.projector_enabled = 0;
		ld.projector_texture = 0;
		ld.shadow_ray_masks = p_shadow_groups.shadow_ray_masks(ls->light_get_shadow_caster_mask(base));
		ld.reflected_source = type == RSE::LIGHT_OMNI && p_reflected_lights.has(light_instance);

		if (type == RSE::LIGHT_AREA) {
			// The rectangle, as raster's update_light_buffers() gives it to light_process_area(): its axes without the node's scale.
			const Vector2 size = ls->light_area_get_size(base);
			const Vector3 axis_x = xform.basis.get_column(0).normalized();
			const Vector3 axis_y = xform.basis.get_column(1).normalized();
			const Vector3 direction = -xform.basis.get_column(2).normalized();
			for (int k = 0; k < 3; k++) {
				ld.projector_uv_x[k] = axis_x[k];
				ld.projector_uv_y[k] = axis_y[k];
				ld.spot_direction[k] = direction[k];
			}
			ld.projector_uv_x[3] = size.x;
			ld.projector_uv_y[3] = size.y;
			// From the center, every point in range of the rectangle: for the light grid and the shaders' early test.
			const float center_range = range + size.length() * 0.5f;
			ld.max_range_squared = center_range * center_range;
			if (ls->light_area_get_normalize_energy(base)) {
				const float inv_surface_area = 1.0f / (size.x * size.y);
				ld.emission[0] *= inv_surface_area;
				ld.emission[1] *= inv_surface_area;
				ld.emission[2] *= inv_surface_area;
			}
			const RID area_texture = ls->light_area_get_texture(base);
			if (area_texture.is_valid() && bindless_block && bindless_block->is_initialized()) {
				const RID texture = RendererRD::TextureStorage::get_singleton()->texture_get_rd_texture(area_texture, true);
				if (texture.is_valid()) {
					ld.projector_texture = bindless_block->add_texture(texture);
				}
			}
			rt_light_count++;
			continue;
		}

		// The projector, in the light's own frame as raster's light_process_omni() / light_process_spot() map it
		// (scene_forward_lights_inc.glsl, through shadow_matrix): a spot's in its shadow camera's perspective, an omni
		// light's panorama around it. The texture itself (sRGB, as raster's decal_atlas_srgb), not the atlas copy.
		const RID projector = ls->light_get_projector(base);
		const float spot_sin = type == RSE::LIGHT_SPOT ? Math::sin(Math::deg_to_rad(ls->light_get_param(base, RSE::LIGHT_PARAM_SPOT_ANGLE))) : 1.0f;
		if (projector.is_valid() && bindless_block && bindless_block->is_initialized() && spot_sin > 0.0f) {
			const RID projector_texture = RendererRD::TextureStorage::get_singleton()->texture_get_rd_texture(projector, true);
			if (projector_texture.is_valid()) {
				ld.projector_texture = bindless_block->add_texture(projector_texture);
			}
		}
		if (ld.projector_texture != 0) {
			const Basis frame = xform.basis.orthonormalized();
			for (int k = 0; k < 3; k++) {
				ld.projector_uv_x[k] = frame.get_column(0)[k];
				ld.projector_uv_y[k] = frame.get_column(1)[k];
			}
			if (type == RSE::LIGHT_SPOT) {
				// Raster's shadow camera: set_perspective(spot_angle * 2.0, 1.0, ...) (RendererSceneCull), whose x and y
				// scale is cot(spot_angle).
				ld.projector_uv_x[3] = Math::cos(Math::deg_to_rad(ls->light_get_param(base, RSE::LIGHT_PARAM_SPOT_ANGLE))) / spot_sin;
			} else {
				ld.spot_direction[0] = -frame.get_column(2).x;
				ld.spot_direction[1] = -frame.get_column(2).y;
				ld.spot_direction[2] = -frame.get_column(2).z;
			}
		}
		rt_light_count++;
	}

	return rt_light_count;
}

// ---------------------------------------------------------------------------
// Decals
// ---------------------------------------------------------------------------

// Same as rt_decal_grid_hash() in raytracing_decals_inc.glsl.
static _FORCE_INLINE_ uint32_t _rt_decal_grid_hash(int32_t p_x, int32_t p_y, int32_t p_z) {
	return (uint32_t(p_x) * 73856093u) ^ (uint32_t(p_y) * 19349663u) ^ (uint32_t(p_z) * 83492791u);
}

// A transform as three vec4 rows (dot products in GLSL).
static void _rt_store_rows(const Transform3D &p_xform, float *r_rows) {
	for (int i = 0; i < 3; i++) {
		r_rows[i * 4 + 0] = p_xform.basis.rows[i][0];
		r_rows[i * 4 + 1] = p_xform.basis.rows[i][1];
		r_rows[i * 4 + 2] = p_xform.basis.rows[i][2];
		r_rows[i * 4 + 3] = p_xform.origin[i];
	}
}

static void _rt_store_rect(const Rect2 &p_rect, float *r_rect) {
	r_rect[0] = p_rect.position.x;
	r_rect[1] = p_rect.position.y;
	r_rect[2] = p_rect.size.x;
	r_rect[3] = p_rect.size.y;
}

// Uploads p_data when it differs from what r_uploaded holds, growing the buffer as needed. On an error r_buffer does not hold
// p_data (it may be invalid), and the next call tries again.
template <typename T>
static Error _rt_upload_if_changed(RID &r_buffer, uint32_t &r_capacity, LocalVector<T> &r_uploaded, const LocalVector<T> &p_data, const char *p_name) {
	const uint32_t size = p_data.size() * sizeof(T);
	if (r_buffer.is_valid() && r_uploaded.size() == p_data.size() && memcmp(r_uploaded.ptr(), p_data.ptr(), size) == 0) {
		return OK;
	}
	if (size == 0) {
		r_uploaded.clear();
		return OK;
	}
	if (!r_buffer.is_valid() || r_capacity < size) {
		if (r_buffer.is_valid()) {
			RD::get_singleton()->free_rid(r_buffer);
		}
		r_capacity = Math::next_power_of_2(size);
		// The view's state, freed when path tracing stops: in the ray tracing memory pool.
		r_buffer = RD::get_singleton()->storage_buffer_create(r_capacity, {}, 0, RD::BUFFER_CREATION_RAYTRACING_POOL_BIT);
		ERR_FAIL_COND_V(!r_buffer.is_valid(), ERR_CANT_CREATE);
		RD::get_singleton()->set_resource_name(r_buffer, p_name);
	}
	const Error err = RD::get_singleton()->buffer_update(r_buffer, 0, size, p_data.ptr());
	if (err != OK) {
		r_uploaded.clear(); // Part of p_data may be written.
		return err;
	}
	r_uploaded = p_data;
	return OK;
}

uint32_t RenderRaytracing::gather_decals(RTViewportState *p_state, const RenderDataRD *p_render_data) {
	decal_data.clear();
	decal_grid.clear();
	if (!p_render_data || !p_render_data->rt_decals) {
		return 0;
	}

	RendererRD::TextureStorage *ts = RendererRD::TextureStorage::get_singleton();
	const Vector3 cam_pos = p_render_data->scene_data->cam_transform.origin;

	// The decals raster would draw (TextureStorage::update_decal_buffer()), around the camera as well.
	struct DecalSort {
		RID instance;
		RID decal;
		float depth = 0.0;
		float fade = 1.0;
		bool operator<(const DecalSort &p_other) const { return depth < p_other.depth; }
	};
	LocalVector<DecalSort> sorted;
	const PagedArray<RID> &decals = *p_render_data->rt_decals;
	for (uint64_t i = 0; i < decals.size(); i++) {
		DecalSort ds;
		ds.instance = decals[i];
		if (!ts->owns_decal_instance(ds.instance)) {
			continue;
		}
		ds.decal = ts->decal_instance_get_base(ds.instance);
		if (!ts->owns_decal(ds.decal)) {
			continue;
		}
		if (!ts->decal_get_texture(ds.decal, RSE::DECAL_TEXTURE_ALBEDO).is_valid() && !ts->decal_get_texture(ds.decal, RSE::DECAL_TEXTURE_EMISSION).is_valid()) {
			continue; // No albedo, no emission, no decal.
		}
		const float distance = cam_pos.distance_to(ts->decal_instance_get_transform(ds.instance).origin);
		if (ts->decal_is_distance_fade_enabled(ds.decal)) {
			const float fade_begin = ts->decal_get_distance_fade_begin(ds.decal);
			const float fade_length = ts->decal_get_distance_fade_length(ds.decal);
			if (distance > fade_begin) {
				if (distance > fade_begin + fade_length) {
					continue;
				}
				ds.fade = Math::smoothstep(0.0f, 1.0f, 1.0f - float(distance - fade_begin) / fade_length);
			}
		}
		ds.depth = distance - ts->decal_instance_get_sorting_offset(ds.instance);
		sorted.push_back(ds);
	}
	if (sorted.is_empty()) {
		return 0;
	}
	// The nearest RT_DECALS_MAX.
	sorted.sort();
	if (sorted.size() > RT_DECALS_MAX) {
		sorted.resize(RT_DECALS_MAX);
	}

	const uint32_t count = sorted.size();
	decal_data.resize(count);
	LocalVector<AABB> aabbs;
	aabbs.resize(count);

	Transform3D uv_xform;
	uv_xform.basis.scale(Vector3(2.0, 1.0, 2.0));
	uv_xform.origin = Vector3(-1.0, 0.0, -1.0);

	// Farthest first: the hit shaders apply them in index order, and raster draws the nearest decal on top.
	for (uint32_t i = 0; i < count; i++) {
		const DecalSort &ds = sorted[count - 1 - i];
		RT_DecalData &dd = decal_data[i];
		memset(&dd, 0, sizeof(RT_DecalData));

		const Transform3D xform = ts->decal_instance_get_transform(ds.instance);
		const Vector3 extents = ts->decal_get_size(ds.decal) / 2;
		Transform3D scale_xform;
		scale_xform.basis.scale(extents);
		// From the camera-relative world the hit shaders project from (rt_camera_relative()): the origins subtracted first,
		// two floats whose difference is exact or correctly rounded, as raster composes the decal's transform with the
		// camera's (TextureStorage::_decal_instance_fill_data()). The camera's origin is the scene data's inv_view_matrix's.
		Transform3D camera_relative = xform;
		camera_relative.origin = xform.origin - cam_pos;
		_rt_store_rows((camera_relative * scale_xform * uv_xform).affine_inverse(), dd.xform);
		aabbs[i] = xform.xform(AABB(-extents, extents * 2.0));

		const Vector3 normal = xform.basis.get_column(Vector3::AXIS_Y).normalized();
		dd.normal[0] = normal.x;
		dd.normal[1] = normal.y;
		dd.normal[2] = normal.z;
		dd.normal_fade = ts->decal_get_normal_fade(ds.decal);

		const RID albedo_tex = ts->decal_get_texture(ds.decal, RSE::DECAL_TEXTURE_ALBEDO);
		const RID normal_tex = ts->decal_get_texture(ds.decal, RSE::DECAL_TEXTURE_NORMAL);
		const RID orm_tex = ts->decal_get_texture(ds.decal, RSE::DECAL_TEXTURE_ORM);
		const RID emission_tex = ts->decal_get_texture(ds.decal, RSE::DECAL_TEXTURE_EMISSION);
		if (albedo_tex.is_valid()) {
			_rt_store_rect(ts->decal_atlas_get_texture_rect(albedo_tex), dd.albedo_rect);
		}
		if (normal_tex.is_valid()) {
			_rt_store_rect(ts->decal_atlas_get_texture_rect(normal_tex), dd.normal_rect);
			Transform3D normal_xform;
			normal_xform.basis = xform.basis.orthonormalized();
			_rt_store_rows(normal_xform, dd.normal_xform);
		}
		if (orm_tex.is_valid()) {
			_rt_store_rect(ts->decal_atlas_get_texture_rect(orm_tex), dd.orm_rect);
		}
		if (emission_tex.is_valid()) {
			_rt_store_rect(ts->decal_atlas_get_texture_rect(emission_tex), dd.emission_rect);
		}

		const Color modulate = ts->decal_get_modulate(ds.decal).srgb_to_linear();
		dd.modulate[0] = modulate.r;
		dd.modulate[1] = modulate.g;
		dd.modulate[2] = modulate.b;
		dd.modulate[3] = modulate.a * ds.fade;
		dd.emission_energy = ts->decal_get_emission_energy(ds.decal) * ds.fade;
		dd.albedo_mix = ts->decal_get_albedo_mix(ds.decal);
		dd.mask = ts->decal_get_cull_mask(ds.decal);
		dd.upper_fade = ts->decal_get_upper_fade(ds.decal);
		dd.lower_fade = ts->decal_get_lower_fade(ds.decal);
	}

	// A hashed grid, raster's clusters in world space: every bucket lists the decals whose box touches one of its cells, and
	// a hit tests those of its cell's bucket. The cells are as large as the median decal, which then spans 2x2x2 of them at
	// most; a decal over too many cells is tested at every hit instead.
	LocalVector<float> sizes;
	sizes.resize(count);
	for (uint32_t i = 0; i < count; i++) {
		sizes[i] = aabbs[i].get_longest_axis_size();
	}
	sizes.sort();
	const float cell_size = MAX(sizes[count / 2], 0.01f);
	const float inv_cell_size = 1.0f / cell_size;

	struct CellRange {
		int32_t from[3];
		int32_t to[3];
		bool global = false;
	};
	LocalVector<CellRange> ranges;
	ranges.resize(count);
	LocalVector<uint32_t> global_decals;
	uint64_t entry_bound = 0;
	for (uint32_t i = 0; i < count; i++) {
		CellRange &range = ranges[i];
		// The hit shader floors its position times inv_cell_size in float: the same here, with a margin for the difference
		// between a hit point and the box.
		const AABB box = aabbs[i].grow(cell_size * 0.01f);
		uint64_t cells = 1;
		for (int a = 0; a < 3; a++) {
			const double from = Math::floor(float(box.position[a]) * inv_cell_size);
			const double to = Math::floor(float(box.position[a] + box.size[a]) * inv_cell_size);
			if (!(from >= double(INT32_MIN) && to <= double(INT32_MAX - 1)) || to - from + 1.0 > double(RT_DECAL_GRID_MAX_CELLS)) {
				range.global = true;
				break;
			}
			range.from[a] = int32_t(from);
			range.to[a] = int32_t(to);
			cells *= uint64_t(range.to[a] - range.from[a] + 1);
		}
		if (range.global || cells > RT_DECAL_GRID_MAX_CELLS) {
			range.global = true;
			global_decals.push_back(i);
		} else {
			entry_bound += cells;
		}
	}

	const uint32_t bucket_count = CLAMP(Math::next_power_of_2(uint32_t(MAX<uint64_t>(entry_bound * 2, uint64_t(64)))), 64u, uint32_t(RT_DECAL_GRID_MAX_BUCKETS));
	const uint32_t bucket_mask = bucket_count - 1;
	const uint32_t offsets_base = RT_DECAL_GRID_HEADER + global_decals.size();
	const uint32_t entries_base = offsets_base + bucket_count + 1;

	LocalVector<uint32_t> last_decal; // Two cells of a decal can share a bucket: listed once.
	last_decal.resize(bucket_count);
	LocalVector<uint32_t> bucket_entries;
	bucket_entries.resize(bucket_count);
	auto visit_buckets = [&](uint32_t p_decal, bool p_fill) {
		const CellRange &range = ranges[p_decal];
		for (int32_t z = range.from[2]; z <= range.to[2]; z++) {
			for (int32_t y = range.from[1]; y <= range.to[1]; y++) {
				for (int32_t x = range.from[0]; x <= range.to[0]; x++) {
					const uint32_t bucket = _rt_decal_grid_hash(x, y, z) & bucket_mask;
					if (last_decal[bucket] == p_decal) {
						continue;
					}
					last_decal[bucket] = p_decal;
					if (p_fill) {
						decal_grid[bucket_entries[bucket]++] = p_decal;
					} else {
						bucket_entries[bucket]++;
					}
				}
			}
		}
	};

	for (uint32_t b = 0; b < bucket_count; b++) {
		last_decal[b] = UINT32_MAX;
		bucket_entries[b] = 0;
	}
	for (uint32_t i = 0; i < count; i++) {
		if (!ranges[i].global) {
			visit_buckets(i, false);
		}
	}

	uint32_t entry_count = 0;
	for (uint32_t b = 0; b < bucket_count; b++) {
		entry_count += bucket_entries[b];
	}
	decal_grid.resize(entries_base + entry_count);
	memcpy(&decal_grid[0], &inv_cell_size, sizeof(float));
	decal_grid[1] = bucket_mask;
	decal_grid[2] = global_decals.size();
	decal_grid[3] = 0;
	for (uint32_t i = 0; i < global_decals.size(); i++) {
		decal_grid[RT_DECAL_GRID_HEADER + i] = global_decals[i];
	}
	uint32_t entry = entries_base;
	for (uint32_t b = 0; b < bucket_count; b++) {
		decal_grid[offsets_base + b] = entry;
		const uint32_t entries = bucket_entries[b];
		bucket_entries[b] = entry; // Now the next entry to fill.
		last_decal[b] = UINT32_MAX;
		entry += entries;
	}
	decal_grid[offsets_base + bucket_count] = entry;
	for (uint32_t i = 0; i < count; i++) {
		if (!ranges[i].global) {
			visit_buckets(i, true);
		}
	}

	const Error decals_err = _rt_upload_if_changed(p_state->decal_buffer, p_state->decal_buffer_capacity, p_state->uploaded_decals, decal_data, "RT Decal Buffer");
	const Error grid_err = _rt_upload_if_changed(p_state->decal_grid_buffer, p_state->decal_grid_buffer_capacity, p_state->uploaded_decal_grid, decal_grid, "RT Decal Grid Buffer");
	return decals_err == OK && grid_err == OK ? count : 0;
}

// ---------------------------------------------------------------------------
// Light grid
// ---------------------------------------------------------------------------

// The choice of light at a hit (lights_evaluate_direct_lighting(), raytracing_lights_inc.glsl) weighs every light that
// can light the point and only those: a light lights nothing beyond its range, so a hit weighs the lights listed in its
// cell's bucket and the global ones. A hashed grid as gather_decals()'s: every bucket lists the lights whose range sphere
// touches one of its cells. The cells are half the median range, so a typical light spans 5x5x5 of them; directional
// lights, lights without a range and lights over too many cells are global, weighed at every hit. A bucket can hold a
// light of another cell sharing it, which weighs 0 there: the choice is the same as over every light.
// [0] 1 / cell size (float bits), [1] buckets - 1, [2] G, the global lights, [3] unused; [4, 4 + G) those lights;
// [4 + G, 4 + G + buckets] the first entry of each bucket in this buffer (the last one ends the previous), then the entries.
Error RenderRaytracing::build_light_grid(RTViewportState *p_state, const RT_LightData *p_lights, uint32_t p_count) {
	light_grid.clear();

	LocalVector<float> ranges;
	for (uint32_t i = 0; i < p_count; i++) {
		if (p_lights[i].type != RT_LIGHT_TYPE_DIRECTIONAL && p_lights[i].max_range_squared > 0.0f) {
			ranges.push_back(Math::sqrt(p_lights[i].max_range_squared));
		}
	}
	float cell_size = 1.0f;
	if (!ranges.is_empty()) {
		ranges.sort();
		cell_size = MAX(ranges[ranges.size() / 2] * 0.5f, 0.01f);
	}
	const float inv_cell_size = 1.0f / cell_size;

	struct CellRange {
		int32_t from[3];
		int32_t to[3];
		bool global = false;
	};
	LocalVector<CellRange> cell_ranges;
	cell_ranges.resize(p_count);
	LocalVector<uint32_t> global_lights;
	uint64_t entry_bound = 0;
	for (uint32_t i = 0; i < p_count; i++) {
		const RT_LightData &light = p_lights[i];
		CellRange &range = cell_ranges[i];
		if (light.type == RT_LIGHT_TYPE_DIRECTIONAL || light.max_range_squared <= 0.0f) {
			range.global = true;
			global_lights.push_back(i);
			continue;
		}
		// The hit shader floors its position times inv_cell_size in float: the same here, with a margin for the difference
		// between a hit point and the sphere.
		const float radius = Math::sqrt(light.max_range_squared) + cell_size * 0.01f;
		uint64_t cells = 1;
		for (int a = 0; a < 3; a++) {
			const double from = Math::floor(float(light.position[a] - radius) * inv_cell_size);
			const double to = Math::floor(float(light.position[a] + radius) * inv_cell_size);
			if (!(from >= double(INT32_MIN) && to <= double(INT32_MAX - 1)) || to - from + 1.0 > double(RT_LIGHT_GRID_MAX_CELLS)) {
				range.global = true;
				break;
			}
			range.from[a] = int32_t(from);
			range.to[a] = int32_t(to);
			cells *= uint64_t(range.to[a] - range.from[a] + 1);
		}
		if (range.global || cells > RT_LIGHT_GRID_MAX_CELLS) {
			range.global = true;
			global_lights.push_back(i);
		} else {
			entry_bound += cells;
		}
	}

	const uint32_t bucket_count = CLAMP(Math::next_power_of_2(uint32_t(MAX<uint64_t>(entry_bound * 2, uint64_t(64)))), 64u, uint32_t(RT_LIGHT_GRID_MAX_BUCKETS));
	const uint32_t bucket_mask = bucket_count - 1;
	const uint32_t offsets_base = RT_LIGHT_GRID_HEADER + global_lights.size();
	const uint32_t entries_base = offsets_base + bucket_count + 1;

	LocalVector<uint32_t> last_light; // Two cells of a light can share a bucket: listed once.
	last_light.resize(bucket_count);
	LocalVector<uint32_t> bucket_entries;
	bucket_entries.resize(bucket_count);
	auto visit_buckets = [&](uint32_t p_light, bool p_fill) {
		const CellRange &range = cell_ranges[p_light];
		const Vector3 center(p_lights[p_light].position[0], p_lights[p_light].position[1], p_lights[p_light].position[2]);
		const float radius = Math::sqrt(p_lights[p_light].max_range_squared) + cell_size * 0.01f;
		for (int32_t z = range.from[2]; z <= range.to[2]; z++) {
			for (int32_t y = range.from[1]; y <= range.to[1]; y++) {
				for (int32_t x = range.from[0]; x <= range.to[0]; x++) {
					// Only the cells the range sphere reaches: its distance to the cell's box.
					const Vector3 cell_min = Vector3(x, y, z) * cell_size;
					const Vector3 nearest = center.clamp(cell_min, cell_min + Vector3(cell_size, cell_size, cell_size));
					if (nearest.distance_squared_to(center) > radius * radius) {
						continue;
					}
					const uint32_t bucket = _rt_decal_grid_hash(x, y, z) & bucket_mask;
					if (last_light[bucket] == p_light) {
						continue;
					}
					last_light[bucket] = p_light;
					if (p_fill) {
						light_grid[bucket_entries[bucket]++] = p_light;
					} else {
						bucket_entries[bucket]++;
					}
				}
			}
		}
	};

	for (uint32_t b = 0; b < bucket_count; b++) {
		last_light[b] = UINT32_MAX;
		bucket_entries[b] = 0;
	}
	for (uint32_t i = 0; i < p_count; i++) {
		if (!cell_ranges[i].global) {
			visit_buckets(i, false);
		}
	}

	uint32_t entry_count = 0;
	for (uint32_t b = 0; b < bucket_count; b++) {
		entry_count += bucket_entries[b];
	}
	light_grid.resize(entries_base + entry_count);
	memcpy(&light_grid[0], &inv_cell_size, sizeof(float));
	light_grid[1] = bucket_mask;
	light_grid[2] = global_lights.size();
	light_grid[3] = 0;
	for (uint32_t i = 0; i < global_lights.size(); i++) {
		light_grid[RT_LIGHT_GRID_HEADER + i] = global_lights[i];
	}
	uint32_t entry = entries_base;
	for (uint32_t b = 0; b < bucket_count; b++) {
		light_grid[offsets_base + b] = entry;
		const uint32_t entries = bucket_entries[b];
		bucket_entries[b] = entry; // Now the next entry to fill.
		last_light[b] = UINT32_MAX;
		entry += entries;
	}
	light_grid[offsets_base + bucket_count] = entry;
	for (uint32_t i = 0; i < p_count; i++) {
		if (!cell_ranges[i].global) {
			visit_buckets(i, true);
		}
	}

	return _rt_upload_if_changed(p_state->light_grid_buffer, p_state->light_grid_buffer_capacity, p_state->uploaded_light_grid, light_grid, "RT Light Grid Buffer");
}

// ---------------------------------------------------------------------------
// Sky sampling distribution
// ---------------------------------------------------------------------------

// The payload counts a path's bounces on 4 bits (get_total_bounces(), raytracing_inc.glsl), next to the sky's MIS share.
static_assert(SceneShaderRaytracing::RT_MAX_BOUNCES < 16, "The path payload's bounce counters hold 4 bits.");

Error RenderRaytracing::build_sky_sampling(RTViewportState *p_state, RID p_radiance_texture, bool p_octmap_array, float p_border_size) {
	RD *rd = RD::get_singleton();
	if (!p_state->sky_sampling_buffer.is_valid()) {
		p_state->sky_sampling_buffer = rd->storage_buffer_create(SKY_SAMPLING_FLOATS * sizeof(float), {}, 0, RD::BUFFER_CREATION_RAYTRACING_POOL_BIT);
		ERR_FAIL_COND_V(!p_state->sky_sampling_buffer.is_valid(), ERR_CANT_CREATE);
		rd->set_resource_name(p_state->sky_sampling_buffer, "RT Sky Sampling");
	}

	// Rebuilt every frame: a sky updated in real time or by parts (Sky.process_mode) changes it without telling, and both
	// passes together cost a few microseconds.
	SkySamplingShader::PushConstant push_constant = {};
	push_constant.border_size[0] = p_border_size;
	push_constant.border_size[1] = 1.0f - p_border_size * 2.0f;

	const SkySamplingShader::Mode luminance_mode = p_octmap_array ? SkySamplingShader::MODE_LUMINANCE_ARRAY : SkySamplingShader::MODE_LUMINANCE;
	RD::Uniform buffer(RD::UNIFORM_TYPE_STORAGE_BUFFER, 0, p_state->sky_sampling_buffer);
	RD::Uniform radiance(RD::UNIFORM_TYPE_TEXTURE, 1, p_radiance_texture);
	RD::Uniform sampler(RD::UNIFORM_TYPE_SAMPLER, 2, RendererRD::MaterialStorage::get_singleton()->sampler_rd_get_default(RSE::CANVAS_ITEM_TEXTURE_FILTER_LINEAR_WITH_MIPMAPS, RSE::CANVAS_ITEM_TEXTURE_REPEAT_DISABLED));

	RENDER_TIMESTAMP("RT Sky Sampling");
	rd->draw_command_begin_label("RT Sky Sampling");
	RD::ComputeListID compute_list = rd->compute_list_begin();
	rd->compute_list_bind_compute_pipeline(compute_list, sky_sampling_shader.pipeline[luminance_mode]);
	rd->compute_list_bind_uniform_set(compute_list, UniformSetCacheRD::get_singleton()->get_cache(sky_sampling_shader.version_shader[luminance_mode], 0, buffer, radiance, sampler), 0);
	rd->compute_list_set_push_constant(compute_list, &push_constant, sizeof(SkySamplingShader::PushConstant));
	rd->compute_list_dispatch_threads(compute_list, SKY_SAMPLING_SIZE, SKY_SAMPLING_SIZE, 1);
	rd->compute_list_add_barrier(compute_list);
	rd->compute_list_bind_compute_pipeline(compute_list, sky_sampling_shader.pipeline[SkySamplingShader::MODE_CDF]);
	rd->compute_list_bind_uniform_set(compute_list, UniformSetCacheRD::get_singleton()->get_cache(sky_sampling_shader.version_shader[SkySamplingShader::MODE_CDF], 0, buffer), 0);
	rd->compute_list_dispatch(compute_list, 1, 1, 1);
	rd->compute_list_end();
	rd->draw_command_end_label();
	return OK;
}

// ---------------------------------------------------------------------------
// Uniform set update
// ---------------------------------------------------------------------------

RID RenderRaytracing::_get_denoiser_placeholder(DenoiserPlaceholder p_format) {
	ERR_FAIL_INDEX_V(p_format, DENOISER_PLACEHOLDER_MAX, RID());
	if (denoiser_placeholders[p_format].is_null()) {
		static const RD::DataFormat formats[DENOISER_PLACEHOLDER_MAX] = { RD::DATA_FORMAT_R16G16B16A16_SFLOAT, RD::DATA_FORMAT_R16_SFLOAT, RD::DATA_FORMAT_R32_SFLOAT, RD::DATA_FORMAT_R16G16_SFLOAT };
		static const char *names[DENOISER_PLACEHOLDER_MAX] = { "RT denoiser placeholder RGBA16F", "RT denoiser placeholder R16F", "RT denoiser placeholder R32F", "RT denoiser placeholder RG16F" };
		// A valid storage image of the declared format (the declaration's format qualifier), which the variant never accesses:
		// Vulkan requires a valid descriptor only for what the pipeline statically uses, D3D12's descriptor tables are fully
		// populated anyway (RenderingDevice validates every binding of the layout).
		RD::TextureFormat tf;
		tf.format = formats[p_format];
		tf.width = 1;
		tf.height = 1;
		tf.usage_bits = RD::TEXTURE_USAGE_STORAGE_BIT;
		denoiser_placeholders[p_format] = RD::get_singleton()->texture_create(tf, RD::TextureView());
		ERR_FAIL_COND_V(denoiser_placeholders[p_format].is_null(), RID());
		RD::get_singleton()->set_resource_name(denoiser_placeholders[p_format], names[p_format]);
	}
	return denoiser_placeholders[p_format];
}

RID RenderRaytracing::update_uniform_set(RTViewportState *p_state, const RenderDataRD *p_render_data, uint32_t p_rt_flags, bool p_background_is_color, const Color &p_background_color, bool p_reflection_shows_background) {
	ERR_FAIL_NULL_V(p_state, RID());

	Ref<RenderForwardClustered::RenderBufferDataForwardClustered> rb_data;
	if (p_render_data && p_render_data->render_buffers.is_valid()) {
		if (p_render_data->render_buffers->has_custom_data(RB_SCOPE_FORWARD_CLUSTERED)) {
			rb_data = p_render_data->render_buffers->get_custom_data(RB_SCOPE_FORWARD_CLUSTERED);
		}
	}

	if (rb_data.is_null()) {
		return RID();
	}

	RenderSceneBuffersRD *rb = p_render_data->render_buffers.ptr();

	// SET 0 indices must match raytracing_common_inc.glsl / scene_raytracing_raygen.glsl / samplers includes.
	Vector<RD::Uniform> uniforms;

	{
		RD::Uniform u;
		u.binding = 0;
		u.uniform_type = RD::UNIFORM_TYPE_IMAGE;
		rt_ensure_textures(rb);
		u.append_id(rt_get_texture(rb));
		uniforms.push_back(u);
	}

	{
		RD::Uniform u;
		u.binding = 1;
		u.uniform_type = RD::UNIFORM_TYPE_ACCELERATION_STRUCTURE;
		ERR_FAIL_COND_V(p_state->tlas == RID(), RID());
		u.append_id(p_state->tlas);
		uniforms.push_back(u);
	}

	{
		RD::Uniform u;
		u.binding = 2;
		u.uniform_type = RD::UNIFORM_TYPE_UNIFORM_BUFFER;
		u.append_id(owner->scene_state.uniform_buffers[0]);
		uniforms.push_back(u);
	}

	{
		RD::Uniform u;
		u.binding = 3;
		u.uniform_type = RD::UNIFORM_TYPE_STORAGE_BUFFER;
		if (p_state->geometry_buffer.is_valid()) {
			u.append_id(p_state->geometry_buffer);
		} else {
			// Use a default buffer if no geometry
			u.append_id(RendererRD::MeshStorage::get_singleton()->get_default_rd_storage_buffer());
		}
		uniforms.push_back(u);
	}

	// Binding 4: Per-instance motion index buffer (int32 per TLAS instance, -1 = no motion).
	{
		RD::Uniform u;
		u.binding = 4;
		u.uniform_type = RD::UNIFORM_TYPE_STORAGE_BUFFER;
		if (p_state->motion_index_buffer.is_valid()) {
			u.append_id(p_state->motion_index_buffer);
		} else {
			u.append_id(RendererRD::MeshStorage::get_singleton()->get_default_rd_storage_buffer());
		}
		uniforms.push_back(u);
	}

	// Motion transforms past sampler block growth reservation (bindings 28-31).
	{
		RD::Uniform u;
		u.binding = 32;
		u.uniform_type = RD::UNIFORM_TYPE_STORAGE_BUFFER;
		if (p_state->motion_transform_buffer.is_valid()) {
			u.append_id(p_state->motion_transform_buffer);
		} else {
			u.append_id(RendererRD::MeshStorage::get_singleton()->get_default_rd_storage_buffer());
		}
		uniforms.push_back(u);
	}

	// Binding 5: Material buffer.
	{
		RD::Uniform u;
		u.binding = 5;
		u.uniform_type = RD::UNIFORM_TYPE_STORAGE_BUFFER;
		if (p_state->material_buffer.is_valid()) {
			u.append_id(p_state->material_buffer);
		} else {
			u.append_id(RendererRD::MeshStorage::get_singleton()->get_default_rd_storage_buffer());
		}
		uniforms.push_back(u);
	}

	// The sky radiance octahedral map (binding 7), and the sky's sampling distribution made from it (binding 40), whose use
	// the params tell the shaders (RT_PARAM_ENV_SAMPLING).
	const bool use_octmap_array = owner->is_using_radiance_octmap_array();
	RID radiance_texture;
	bool sky_sampling = false;
	if (p_render_data && p_render_data->environment.is_valid()) {
		RID sky_rid = owner->environment_get_sky(p_render_data->environment);
		if (sky_rid.is_valid()) {
			radiance_texture = use_octmap_array
					? owner->sky.sky_get_radiance_texture_rd(sky_rid)
					: owner->sky.sky_get_radiance_2d_texture_rd(sky_rid);
			// Environment.pathtracing_sky_sampling: off, nothing is built and the sky is found by BRDF sampling alone.
			if (radiance_texture.is_valid() && RendererEnvironmentStorage::get_singleton()->environment_get_pathtracing_sky_sampling(p_render_data->environment)) {
				sky_sampling = build_sky_sampling(p_state, radiance_texture, use_octmap_array, owner->sky.sky_get_uv_border_size(sky_rid)) == OK;
			}
		}
	}

	// Binding 6: Raytracing params + the motion vectors' unjittered clip matrices (RaytracingParams,
	// raytracing_common_inc.glsl).
	bool single_sample_color = false;
	{
		struct {
			//TODO: I see no reason why we need to pass this as a float array
			float params[16];
			float prev_clip_from_camera_relative[16];
			float curr_clip_from_camera_relative[16];
			float background_reprojection[12];
			uint32_t front_layer_rect[4];
		} rt_ubo = {};
		static_assert(sizeof(rt_ubo) == 64 * sizeof(float));

		if (p_render_data && p_render_data->environment.is_valid()) {
			RendererEnvironmentStorage *env_storage = RendererEnvironmentStorage::get_singleton();
			RID env = p_render_data->environment;
			rt_ubo.params[SceneShaderRaytracing::RT_PARAM_VIS_MODE] = (float)env_storage->environment_get_pathtracing_debug_mode(env);
			// Read by the shaders instead of specialization constants: changing them keeps the pipeline.
			rt_ubo.params[SceneShaderRaytracing::RT_PARAM_SAMPLE_COUNT] = (float)MAX(1, env_storage->environment_get_pathtracing_samples_per_pixel(env));
			single_sample_color = rt_ubo.params[SceneShaderRaytracing::RT_PARAM_SAMPLE_COUNT] == 1.0f && rt_ubo.params[SceneShaderRaytracing::RT_PARAM_VIS_MODE] == 0.0f;
			rt_ubo.params[SceneShaderRaytracing::RT_PARAM_MAX_BOUNCES] = (float)CLAMP(env_storage->environment_get_pathtracing_max_bounces(env), 1, SceneShaderRaytracing::RT_MAX_BOUNCES);
			rt_ubo.params[SceneShaderRaytracing::RT_PARAM_DENOISER] = (float)(int)env_storage->environment_get_pathtracing_denoiser(env);
		}

		// rt_params layout (see RaytracingParamIndex enum):
		// [0] = VIS_MODE, [1] = SAMPLE_COUNT, [2] = MAX_BOUNCES,
		// [3] = DLSS_RR_ENABLED, [14] = LIGHT_COUNT, [15] = FRAME_INDEX
		rt_ubo.params[SceneShaderRaytracing::RT_PARAM_FRAME_INDEX] = float(p_state->frame_counter++);
		rt_ubo.params[SceneShaderRaytracing::RT_PARAM_FRONT_LAYER_COUNT] = float(front_layer_instance_count);
		rt_ubo.front_layer_rect[0] = front_layer_rect.position.x;
		rt_ubo.front_layer_rect[1] = front_layer_rect.position.y;
		rt_ubo.front_layer_rect[2] = front_layer_rect.get_end().x;
		rt_ubo.front_layer_rect[3] = front_layer_rect.get_end().y;
		rt_ubo.params[SceneShaderRaytracing::RT_PARAM_PROCEDURAL_MASKS] = float(procedural_instance_masks);
		rt_ubo.params[SceneShaderRaytracing::RT_PARAM_ENV_SAMPLING] = sky_sampling ? 1.0 : 0.0;
		uint32_t rt_param_flags = 0;
		if (GLOBAL_GET_CACHED(bool, "rendering/pathtracing/light_sampling_ris")) {
			rt_param_flags |= SceneShaderRaytracing::RT_PARAM_FLAG_LIGHT_SAMPLING_RIS;
		}
		if (GLOBAL_GET_CACHED(bool, "rendering/pathtracing/russian_roulette")) {
			rt_param_flags |= SceneShaderRaytracing::RT_PARAM_FLAG_RUSSIAN_ROULETTE;
		}
		if (GLOBAL_GET_CACHED(int, "rendering/pathtracing/quality_preset") == 1) {
			rt_param_flags |= SceneShaderRaytracing::RT_PARAM_FLAG_PERFORMANCE;
		}
		if (GLOBAL_GET_CACHED(int, "rendering/pathtracing/decals") == SceneShaderRaytracing::RT_DECAL_MODE_SINGULAR_ONLY) {
			rt_param_flags |= SceneShaderRaytracing::RT_PARAM_FLAG_DECALS_SINGULAR_ONLY;
		}
		if (p_rt_flags & SceneShaderRaytracing::RT_FLAG_TRANSPARENCY_PEELING) {
			rt_param_flags |= (get_transparency_peel_layers() & SceneShaderRaytracing::RT_PARAM_FLAG_PEEL_LAYERS_MASK) << SceneShaderRaytracing::RT_PARAM_FLAG_PEEL_LAYERS_SHIFT;
		}
		// rendering/pathtracing/nrd_direct_light_denoising: with NRD, the raygen variant that writes the light choice's diffuse
		// light at the primary hits to a signal of its own (binding 49), denoised by NRD's second ReBLUR
		// (SceneShaderRaytracing::nrd_direct_light_flag()).
		p_state->nrd_direct_light = (p_rt_flags & SceneShaderRaytracing::RT_FLAG_NRD_ENABLED) && (p_rt_flags & SceneShaderRaytracing::RT_FLAG_NRD_DIRECT_LIGHT);
		rt_ubo.params[SceneShaderRaytracing::RT_PARAM_FLAGS] = float(rt_param_flags);
		if (p_background_is_color) {
			rt_ubo.params[SceneShaderRaytracing::RT_PARAM_BACKGROUND_COLOR + 0] = p_background_color.r;
			rt_ubo.params[SceneShaderRaytracing::RT_PARAM_BACKGROUND_COLOR + 1] = p_background_color.g;
			rt_ubo.params[SceneShaderRaytracing::RT_PARAM_BACKGROUND_COLOR + 2] = p_background_color.b;
			rt_ubo.params[SceneShaderRaytracing::RT_PARAM_BACKGROUND_COLOR_USED] = 1.0;
			rt_ubo.params[SceneShaderRaytracing::RT_PARAM_REFLECTION_BACKGROUND] = p_reflection_shows_background ? 1.0 : 0.0;
		}

		// The motion vectors' matrices, unjittered (raster's convention): from the current camera-relative world (a world
		// position minus the current camera's origin, which the shaders take from the ray itself: rt_camera_relative()) to
		// the previous and the current clip space. A world-to-clip matrix holds the camera's translation, a few kilometers
		// from the origin, and applied in floats to absolute positions it left still pixels up to a pixel of motion
		// (PT-CAMERA-RELATIVE-MOTION-FIXES.md, the defect CAMERA-REPROJECTION-FIXES.md removed from raster). The camera's
		// motion between the frames is the origins' difference, taken first (camera_relative_view(), as
		// camera_view_delta()): a still camera gives the same matrix twice.
		{
			Projection correction;
			correction.set_depth_correction(true);
			const Transform3D &cam_transform = p_render_data->scene_data->cam_transform;

			const Projection prev_clip = (correction * p_render_data->scene_data->prev_cam_projection) * Projection(RendererRD::camera_relative_view(p_render_data->scene_data->prev_cam_transform, cam_transform));
			RendererRD::MaterialStorage::store_camera(prev_clip, rt_ubo.prev_clip_from_camera_relative);

			const Projection curr_clip = (correction * p_render_data->scene_data->cam_projection) * Projection(RendererRD::camera_relative_view(cam_transform, cam_transform));
			RendererRD::MaterialStorage::store_camera(curr_clip, rt_ubo.curr_clip_from_camera_relative);

			// The raster sky pass draws the background where the rays miss: its motion is that image's.
			RendererRD::MaterialStorage::store_transform_3x3(RendererRD::camera_background_reprojection(p_render_data->scene_data->prev_cam_projection, p_render_data->scene_data->prev_cam_transform, p_render_data->scene_data->cam_projection, cam_transform, owner->get_sky_custom_fov(p_render_data)), rt_ubo.background_reprojection);
		}

		// --- Light gathering ---
		uint32_t rt_light_count = 0;
		LocalVector<RT_LightData> rt_light_data;
		rt_light_data.resize(RT_LIGHTS_MAX);
		memset(rt_light_data.ptr(), 0, RT_LIGHTS_MAX * sizeof(RT_LightData));

		rt_light_count = gather_lights(p_render_data, p_state->shadow_groups, p_state->reflected_lights, rt_light_data.ptr(), RT_LIGHTS_MAX);
		ERR_FAIL_COND_V(build_light_grid(p_state, rt_light_data.ptr(), rt_light_count) != OK, RID()); // Nothing is traced.

		rt_ubo.params[SceneShaderRaytracing::RT_PARAM_LIGHT_COUNT] = float(rt_light_count);
		rt_ubo.params[SceneShaderRaytracing::RT_PARAM_DECAL_COUNT] = float(gather_decals(p_state, p_render_data));

		// With NRD, the sun whose shadow SIGMA denoises: the brightest directional light with path traced shadows. The raygen
		// lights the primary surfaces with it apart from the other lights (scene_raytracing_raygen.glsl, nrd_sun_image).
		p_state->nrd_sigma_light = -1;
		if ((p_rt_flags & SceneShaderRaytracing::RT_FLAG_NRD_ENABLED) && RendererRD::NRDDenoiser::is_sigma_available()) {
			float brightest = 0.0f;
			for (uint32_t i = 0; i < rt_light_count && i < SceneShaderRaytracing::RT_PARAM_FLAG_NRD_SUN_MASK; i++) {
				const RT_LightData &ld = rt_light_data[i];
				const float luminance = ld.emission[0] * 0.2126f + ld.emission[1] * 0.7152f + ld.emission[2] * 0.0722f;
				if (ld.type == RT_LIGHT_TYPE_DIRECTIONAL && ld.shadow_opacity > 0.0f && luminance > brightest) {
					brightest = luminance;
					p_state->nrd_sigma_light = int32_t(i);
				}
			}
			if (p_state->nrd_sigma_light >= 0) {
				const RT_LightData &sun = rt_light_data[p_state->nrd_sigma_light];
				// gather_lights() stores the direction the light travels and its angular radius.
				p_state->nrd_sigma_light_direction = -Vector3(sun.position[0], sun.position[1], sun.position[2]);
				p_state->nrd_sigma_tan_angular_radius = Math::tan(sun.radius);
				rt_param_flags |= uint32_t(p_state->nrd_sigma_light + 1) << SceneShaderRaytracing::RT_PARAM_FLAG_NRD_SUN_SHIFT;
				rt_ubo.params[SceneShaderRaytracing::RT_PARAM_FLAGS] = float(rt_param_flags);
			}
		}

		// Upload light buffer.
		{
			if (!p_state->light_buffer.is_valid()) {
				p_state->light_buffer = RD::get_singleton()->storage_buffer_create(RT_LIGHTS_MAX * sizeof(RT_LightData), {}, 0, RD::BUFFER_CREATION_RAYTRACING_POOL_BIT);
				ERR_FAIL_COND_V(!p_state->light_buffer.is_valid(), RID());
				RD::get_singleton()->set_resource_name(p_state->light_buffer, "RT Light Buffer");
			}
			// The frame's lights only: no shader reads past RT_PARAM_LIGHT_COUNT, nor does the grid hold another light.
			if (rt_light_count > 0) {
				ERR_FAIL_COND_V(RD::get_singleton()->buffer_update(p_state->light_buffer, 0, rt_light_count * sizeof(RT_LightData), rt_light_data.ptr()) != OK, RID());
			}
		}

		if (!p_state->params_buffer.is_valid()) {
			p_state->params_buffer = RD::get_singleton()->uniform_buffer_create(sizeof(rt_ubo), {}, RD::BUFFER_CREATION_RAYTRACING_POOL_BIT);
			ERR_FAIL_COND_V(!p_state->params_buffer.is_valid(), RID());
			RD::get_singleton()->set_resource_name(p_state->params_buffer, "RT Params Buffer");
		}
		ERR_FAIL_COND_V(RD::get_singleton()->buffer_update(p_state->params_buffer, 0, sizeof(rt_ubo), &rt_ubo) != OK, RID());

		RD::Uniform u;
		u.binding = 6;
		u.uniform_type = RD::UNIFORM_TYPE_UNIFORM_BUFFER;
		u.append_id(p_state->params_buffer);
		uniforms.push_back(u);
	}

	// Binding 7: Sky radiance octahedral map (for pathtracing sky sampling).
	{
		RendererRD::TextureStorage *texture_storage = RendererRD::TextureStorage::get_singleton();

		// Fall back to a default whose type matches the shader's declared binding.
		if (!radiance_texture.is_valid()) {
			radiance_texture = texture_storage->texture_rd_get_default(use_octmap_array
							? RendererRD::TextureStorage::DEFAULT_RD_TEXTURE_2D_ARRAY_BLACK
							: RendererRD::TextureStorage::DEFAULT_RD_TEXTURE_BLACK);
		}

		RD::Uniform u;
		u.binding = 7;
		u.uniform_type = RD::UNIFORM_TYPE_TEXTURE;
		u.append_id(radiance_texture);
		uniforms.push_back(u);
	}

	// Binding 8: Sampler for radiance texture (linear filtering with mipmaps and clamp).
	{
		RD::Uniform u;
		u.binding = 8;
		u.uniform_type = RD::UNIFORM_TYPE_SAMPLER;
		u.append_id(RendererRD::MaterialStorage::get_singleton()->sampler_rd_get_default(
				RSE::CANVAS_ITEM_TEXTURE_FILTER_LINEAR_WITH_MIPMAPS, RSE::CANVAS_ITEM_TEXTURE_REPEAT_DISABLED));
		uniforms.push_back(u);
	}

	// The denoisers' images: every variant declares all of them (raytracing_common_inc.glsl), so that the variants share one
	// layout and their hit groups; each binds its denoiser's, and a placeholder of the declared format where it writes none.
	const bool rr_variant = p_rt_flags & SceneShaderRaytracing::RT_FLAG_DLSS_RR_ENABLED;
	// The first diffuse bounce's emission, per view. Never read and write the same
	// history image: reprojection can read another invocation's pixel.
	const StringName &scope_emission = RB_SCOPE_RT_EMISSION_HISTORY;
	const bool use_history = rr_variant && single_sample_color && GLOBAL_GET_CACHED(bool, "rendering/pathtracing/emission_history");
	RID previous_emission, current_emission;
	if (use_history) {
		const StringName &a = SNAME("emission_a");
		const StringName &b = SNAME("emission_b");
		const uint32_t usage = RD::TEXTURE_USAGE_STORAGE_BIT | RD::TEXTURE_USAGE_CAN_COPY_TO_BIT;
		const bool initialize = !rb->has_texture(scope_emission, a) || !rb->has_texture(scope_emission, b);
		if (initialize) {
			rb->create_texture(scope_emission, a, RD::DATA_FORMAT_R16G16B16A16_SFLOAT, usage, RD::TEXTURE_SAMPLES_1, Size2i(), 1);
			rb->create_texture(scope_emission, b, RD::DATA_FORMAT_R16G16B16A16_SFLOAT, usage, RD::TEXTURE_SAMPLES_1, Size2i(), 1);
		}
		const bool odd = (p_state->frame_counter & 1u) != 0;
		previous_emission = rb->get_texture(scope_emission, odd ? a : b);
		current_emission = rb->get_texture(scope_emission, odd ? b : a);
		if (previous_emission.is_null() || current_emission.is_null()) {
			// Drop both entries so a failed allocation can be retried next frame.
			rb->clear_context(scope_emission);
			previous_emission = current_emission = _get_denoiser_placeholder(DENOISER_PLACEHOLDER_RGBA16F);
		} else if (initialize || rb->get_temporal_history_reset()) {
			RD::get_singleton()->texture_clear(previous_emission, Color(0, 0, 0, 0), 0, 1, 0, 1);
		}
	} else {
		if (rb->has_texture(scope_emission, SNAME("emission_a"))) {
			rb->clear_context(scope_emission);
		}
		previous_emission = current_emission = _get_denoiser_placeholder(DENOISER_PLACEHOLDER_RGBA16F);
	}
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_IMAGE, 54, previous_emission));
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_IMAGE, 55, current_emission));
	const bool nrd_variant = p_rt_flags & SceneShaderRaytracing::RT_FLAG_NRD_ENABLED;
	if (!rr_variant && !nrd_variant) {
		uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_IMAGE, 9, _get_denoiser_placeholder(DENOISER_PLACEHOLDER_RGBA16F)));
		uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_IMAGE, 10, _get_denoiser_placeholder(DENOISER_PLACEHOLDER_RGBA16F)));
		uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_IMAGE, 11, _get_denoiser_placeholder(DENOISER_PLACEHOLDER_RGBA16F)));
		uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_IMAGE, 39, _get_denoiser_placeholder(DENOISER_PLACEHOLDER_R32F)));
	}
	if (!rr_variant) {
		uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_IMAGE, 12, _get_denoiser_placeholder(DENOISER_PLACEHOLDER_R16F)));
	}
	if (!(p_rt_flags & SceneShaderRaytracing::RT_FLAG_DLSS_RR_SPECULAR_MOTION_VECTORS)) {
		uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_IMAGE, 44, _get_denoiser_placeholder(DENOISER_PLACEHOLDER_RG16F)));
	}
	if (!nrd_variant) {
		uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_IMAGE, 41, _get_denoiser_placeholder(DENOISER_PLACEHOLDER_RGBA16F)));
		uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_IMAGE, 43, _get_denoiser_placeholder(DENOISER_PLACEHOLDER_RGBA16F)));
		uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_IMAGE, 48, _get_denoiser_placeholder(DENOISER_PLACEHOLDER_RGBA16F)));
		uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_IMAGE, 49, _get_denoiser_placeholder(DENOISER_PLACEHOLDER_RGBA16F)));
	}

	// Bindings 9-12, 39, 44: DLSS Ray Reconstruction's guides (the DLSS RR variant).
	if (rr_variant && dlss_rr_has_buffers(rb)) {
		// Binding 9: DLSS RR Diffuse Albedo
		{
			RD::Uniform u;
			u.binding = 9;
			u.uniform_type = RD::UNIFORM_TYPE_IMAGE;
			u.append_id(dlss_rr_get_diffuse_albedo(rb));
			uniforms.push_back(u);
		}

		// Binding 10: DLSS RR Specular Albedo
		{
			RD::Uniform u;
			u.binding = 10;
			u.uniform_type = RD::UNIFORM_TYPE_IMAGE;
			u.append_id(dlss_rr_get_specular_albedo(rb));
			uniforms.push_back(u);
		}

		// Binding 11: DLSS RR Normal + Roughness
		{
			RD::Uniform u;
			u.binding = 11;
			u.uniform_type = RD::UNIFORM_TYPE_IMAGE;
			u.append_id(dlss_rr_get_normal_roughness(rb));
			uniforms.push_back(u);
		}

		// Binding 12: DLSS RR Specular Hit Distance
		{
			RD::Uniform u;
			u.binding = 12;
			u.uniform_type = RD::UNIFORM_TYPE_IMAGE;
			u.append_id(dlss_rr_get_specular_hit_dist(rb));
			uniforms.push_back(u);
		}

		// Binding 39: DLSS RR Depth (the raygen writes it, see dlss_rr_get_depth()).
		uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_IMAGE, 39, dlss_rr_get_depth(rb)));

		// Binding 44: DLSS RR Specular Motion Vectors, in their variant only (dlss_rr_ensure_specular_motion_vectors()).
		if (p_rt_flags & SceneShaderRaytracing::RT_FLAG_DLSS_RR_SPECULAR_MOTION_VECTORS) {
			uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_IMAGE, 44, dlss_rr_get_specular_motion_vectors(rb)));
		}
	} else if (nrd_variant && nrd_has_buffers(rb)) {
		// Bindings 9-11: the same guides for NRD, and 41 / 43 the light of each lobe (nrd_ensure_buffers()).
		uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_IMAGE, 9, nrd_get_texture(rb, RB_TEX_NRD_DIFFUSE_ALBEDO)));
		uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_IMAGE, 10, nrd_get_texture(rb, RB_TEX_NRD_SPECULAR_ALBEDO)));
		uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_IMAGE, 11, nrd_get_texture(rb, RB_TEX_NRD_NORMAL_ROUGHNESS)));
		uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_IMAGE, 41, nrd_get_texture(rb, RB_TEX_NRD_DIFFUSE)));
		uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_IMAGE, 43, nrd_get_texture(rb, RB_TEX_NRD_SPECULAR)));
		// Binding 39, Ray Reconstruction's depth guide in its variant: NRD's view depth.
		uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_IMAGE, 39, nrd_get_texture(rb, RB_TEX_NRD_VIEW_Z)));
		// Binding 48: the sun's light and distance to the occluder, for SIGMA (written whether or not a sun is picked).
		uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_IMAGE, 48, nrd_get_texture(rb, RB_TEX_NRD_SUN)));
		// Binding 49: the direct light signal (rendering/pathtracing/nrd_direct_light_denoising).
		uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_IMAGE, 49, nrd_get_texture(rb, RB_TEX_NRD_DIRECT)));
	}

	// Binding 13: Light buffer (SSBO).
	{
		RD::Uniform u;
		u.binding = 13;
		u.uniform_type = RD::UNIFORM_TYPE_STORAGE_BUFFER;
		if (p_state->light_buffer.is_valid()) {
			u.append_id(p_state->light_buffer);
		} else {
			u.append_id(RendererRD::MeshStorage::get_singleton()->get_default_rd_storage_buffer());
		}
		uniforms.push_back(u);
	}

	// Binding 50: texture streaming feedback (SceneShaderRaytracing::texture_streaming_feedback()), the buffer raster's passes
	// write this frame (binding 38 of their render pass set; the module rotates it every frame).
	if (SceneShaderRaytracing::texture_streaming_feedback()) {
		RID feedback_buffer;
#ifdef MODULE_TEXTURE_STREAMING_ENABLED
		if (TextureStreaming::get_singleton()) {
			feedback_buffer = TextureStreaming::get_singleton()->feedback_buffer_get_uniform_rid();
		}
#endif
		uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 50, feedback_buffer.is_valid() ? feedback_buffer : owner->scene_shader.default_material_feedback_buffer));
	}

	// Binding 42: Light grid (build_light_grid()).
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 42, p_state->light_grid_buffer.is_valid() ? p_state->light_grid_buffer : RendererRD::MeshStorage::get_singleton()->get_default_rd_storage_buffer()));

	// Binding 31: The rasterized instances' probes (RendererRD::PTProbes), written by the raygen's probe dispatch.
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 31, probe_buffer.is_valid() ? probe_buffer : RendererRD::MeshStorage::get_singleton()->get_default_rd_storage_buffer()));

	// Binding 14: Global shader uniforms SSBO.
	{
		RD::Uniform u;
		u.binding = 14;
		u.uniform_type = RD::UNIFORM_TYPE_STORAGE_BUFFER;
		RID buf = RendererRD::MaterialStorage::get_singleton()->global_shader_uniforms_get_storage_buffer();
		if (buf.is_valid()) {
			u.append_id(buf);
		} else {
			u.append_id(RendererRD::MeshStorage::get_singleton()->get_default_rd_storage_buffer());
		}
		uniforms.push_back(u);
	}

	// Binding 15: RT depth output (R32F storage image for writing depth from closest_hit/miss).
	{
		RD::Uniform u;
		u.binding = 15;
		u.uniform_type = RD::UNIFORM_TYPE_IMAGE;
		u.append_id(rt_get_depth_texture(rb));
		uniforms.push_back(u);
	}

	// Bindings 16-27: Material samplers (12 filter/repeat combinations). The view's own, as raster's: they carry the mipmap
	// bias of its 3D scaling (DLSS) and the project's anisotropic filtering level.
	rb->get_samplers().append_uniforms(uniforms, 16);

	// Binding 29: Front layer reflection output (RGBA16F: reflected radiance, view depth of the transparent surface).
	{
		rt_ensure_textures(rb);
		RD::Uniform u;
		u.binding = 29;
		u.uniform_type = RD::UNIFORM_TYPE_IMAGE;
		u.append_id(rt_get_front_layer_texture(rb));
		uniforms.push_back(u);
	}
	// Binding 51: the camera ray's hit distance, for the front layer pass (R32F, rt_ensure_textures()).
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_IMAGE, 51, rb->get_texture(RB_SCOPE_RAYTRACING, RB_TEX_RT_FRONT_LAYER_OPAQUE_T)));

	// Binding 28: Velocity output (RG16F). Past the 16-27 sampler range.
	{
		rb->ensure_velocity();
		RD::Uniform u;
		u.binding = 28;
		u.uniform_type = RD::UNIFORM_TYPE_IMAGE;
		u.append_id(rb->get_velocity_buffer(false));
		uniforms.push_back(u);
	}

	// Bindings 33-37: the decals, their grid, the decal atlas (linear and sRGB views) and raster's decal sampler.
	{
		RID default_buffer = RendererRD::MeshStorage::get_singleton()->get_default_rd_storage_buffer();
		uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 33, p_state->decal_buffer.is_valid() ? p_state->decal_buffer : default_buffer));
		uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 34, p_state->decal_grid_buffer.is_valid() ? p_state->decal_grid_buffer : default_buffer));

		RendererRD::TextureStorage *texture_storage = RendererRD::TextureStorage::get_singleton();
		RID default_texture = texture_storage->texture_rd_get_default(RendererRD::TextureStorage::DEFAULT_RD_TEXTURE_BLACK);
		RID decal_atlas = texture_storage->decal_atlas_get_texture();
		RID decal_atlas_srgb = texture_storage->decal_atlas_get_texture_srgb();
		uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 35, decal_atlas.is_valid() ? decal_atlas : default_texture));
		uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 36, decal_atlas_srgb.is_valid() ? decal_atlas_srgb : default_texture));

		RSE::CanvasItemTextureFilter decal_filter = RSE::CANVAS_ITEM_TEXTURE_FILTER_LINEAR_WITH_MIPMAPS;
		switch (owner->decals_get_filter()) {
			case RSE::DECAL_FILTER_NEAREST: {
				decal_filter = RSE::CANVAS_ITEM_TEXTURE_FILTER_NEAREST;
			} break;
			case RSE::DECAL_FILTER_LINEAR: {
				decal_filter = RSE::CANVAS_ITEM_TEXTURE_FILTER_LINEAR;
			} break;
			case RSE::DECAL_FILTER_NEAREST_MIPMAPS: {
				decal_filter = RSE::CANVAS_ITEM_TEXTURE_FILTER_NEAREST_WITH_MIPMAPS;
			} break;
			case RSE::DECAL_FILTER_LINEAR_MIPMAPS: {
				decal_filter = RSE::CANVAS_ITEM_TEXTURE_FILTER_LINEAR_WITH_MIPMAPS;
			} break;
			case RSE::DECAL_FILTER_NEAREST_MIPMAPS_ANISOTROPIC: {
				decal_filter = RSE::CANVAS_ITEM_TEXTURE_FILTER_NEAREST_WITH_MIPMAPS_ANISOTROPIC;
			} break;
			case RSE::DECAL_FILTER_LINEAR_MIPMAPS_ANISOTROPIC: {
				decal_filter = RSE::CANVAS_ITEM_TEXTURE_FILTER_LINEAR_WITH_MIPMAPS_ANISOTROPIC;
			} break;
		}
		uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_SAMPLER, 37, rb->get_samplers().get_sampler(decal_filter, RSE::CANVAS_ITEM_TEXTURE_REPEAT_DISABLED)));

		// Binding 38: the directional light projector (gather_lights()), white when none.
		uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 38, rt_directional_projector.is_valid() ? rt_directional_projector : texture_storage->texture_rd_get_default(RendererRD::TextureStorage::DEFAULT_RD_TEXTURE_WHITE)));

		// Binding 40: the sky's sampling distribution, read only where RT_PARAM_ENV_SAMPLING says it was built.
		uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 40, p_state->sky_sampling_buffer.is_valid() ? p_state->sky_sampling_buffer : default_buffer));

		// Binding 45: raster's sampler of the omni and spot light projectors (gather_lights(), bindless textures).
		uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_SAMPLER, 45, owner->light_projectors_get_sampler(rb->get_samplers())));
	}

	// Binding 46: Environment.RT_DEBUG_TIMING_HEATMAP's ticks, in its variant only.
	if (p_rt_flags & SceneShaderRaytracing::RT_FLAG_TIMING_ENABLED) {
		if (!rb->has_texture(RB_SCOPE_RT_TIMING, RB_TEX_RT_TIMING)) {
			rb->create_texture(RB_SCOPE_RT_TIMING, RB_TEX_RT_TIMING, RD::DATA_FORMAT_R32_SFLOAT, RD::TEXTURE_USAGE_STORAGE_BIT | RD::TEXTURE_USAGE_SAMPLING_BIT, RD::TEXTURE_SAMPLES_1);
		}
		uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_IMAGE, 46, rb->get_texture(RB_SCOPE_RT_TIMING, RB_TEX_RT_TIMING)));
	} else if (rb->has_texture(RB_SCOPE_RT_TIMING, RB_TEX_RT_TIMING)) {
		rb->clear_context(RB_SCOPE_RT_TIMING);
	}

	// Binding 47: raster's DFG LUT, in the rendering/pathtracing/specular_energy_compensation variant only
	// (raytracing_samplers_inc.glsl rt_specular_energy_compensation()).
	if (p_rt_flags & SceneShaderRaytracing::RT_FLAG_SPECULAR_ENERGY_COMPENSATION) {
		uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 47, owner->dfg_lut.texture));
	}

	RID shader_rd = shader ? shader->get_pipeline_shader_rd(p_rt_flags) : RID();

	RID result;
	if (shader_rd.is_valid()) {
		// Release the previous frame's scene uniform set now (before allocating
		// this frame's). Disposal is deferred by RenderingDevice until the frame
		// that used it has finished on the GPU, so this is safe and prevents the
		// uniform_set_owner pool from leaking one RID per accumulated frame.
		//
		// The set references render-buffer resources, so RenderingDevice may have
		// already auto-freed it via its dependency cascade (e.g. a texture/buffer
		// it referenced was recreated). RID::is_valid() only checks for non-null,
		// so we must query uniform_set_is_valid() to avoid a double free.
		if (p_state->scene_uniform_set.is_valid() && RD::get_singleton()->uniform_set_is_valid(p_state->scene_uniform_set)) {
			RD::get_singleton()->free_rid(p_state->scene_uniform_set);
		}
		p_state->scene_uniform_set = RID();

		result = RD::get_singleton()->uniform_set_create(
				uniforms,
				shader_rd,
				RenderForwardClustered::SCENE_UNIFORM_SET,
				/*p_linear_pool=*/true);
		p_state->scene_uniform_set = result;

		// === SET 1: Bindless textures ===
		if (bindless_block && bindless_block->is_initialized()) {
			bindless_block->finalize(shader_rd, 1);
			bindless_uniform_set = bindless_block->get_uniform_set();
		}
		if (bindless_array_block && bindless_array_block->is_initialized()) {
			bindless_array_block->finalize(shader_rd, 2);
			bindless_array_uniform_set = bindless_array_block->get_uniform_set();
		}
	}

	return result;
}

// ---------------------------------------------------------------------------
// Trace-time buffer dependencies
// ---------------------------------------------------------------------------

void RenderRaytracing::register_raytracing_buffer_dependencies(RD::RaytracingListID p_list) {
	RD *rd = RD::get_singleton();
	thread_local LocalVector<RID> buffers;
	buffers.clear();
	get_buffers_read_by_address(buffers);
	for (const RID &buffer : buffers) {
		rd->raytracing_list_add_buffer_dependency(p_list, buffer, /*p_writable=*/false);
	}
}

void RenderRaytracing::get_buffers_read_by_address(LocalVector<RID> &r_buffers) {
	// The hit shader reads vertex / attribute / index data via BDA stored in
	// RT_GeometryData. The draw graph cannot infer those reads from the BDA, so
	// every per-frame-written buffer that the trace will touch via BDA must be
	// declared -- otherwise the producing copy/dispatch may not be visible
	// to the trace. (Static mesh VB/AB/IB are uploaded once via the transfer
	// worker and don't need per-frame barriers.)
	// Gathered once per build_tlas(): every list of its view that reads by address declares them (the ray traced shadows
	// of a rasterized view: the mask, the transparent pass, the fog).
	const uint32_t sizes[] = { deformed_active_this_frame.size(), merged_mm_active_this_frame.size(), multimesh_buffers_read_this_frame.size(), mat_ubo_dedicated_buffers.size(), mat_ubo_pool_buffer.is_valid() ? 1u : 0u };
	if (buffers_read_by_address_build == tlas_build_serial && memcmp(sizes, buffers_read_by_address_sizes, sizeof(sizes)) == 0) {
		for (const RID &buffer : buffers_read_by_address) {
			r_buffers.push_back(buffer);
		}
		return;
	}
	buffers_read_by_address_build = tlas_build_serial;
	memcpy(buffers_read_by_address_sizes, sizes, sizeof(sizes));
	buffers_read_by_address.clear();
	LocalVector<RID> &gathered = buffers_read_by_address;

	// Mat UBO pool buffer dependency.
	if (mat_ubo_pool_buffer.is_valid()) {
		gathered.push_back(mat_ubo_pool_buffer);
	}
	// Materials too large for a pool slot: their buffers can be created this frame, the upload of their data
	// must come before the trace.
	for (const RID &buffer : mat_ubo_dedicated_buffers) {
		gathered.push_back(buffer);
	}

	// Deformed surface buffer dependencies.
	for (uint32_t i = 0; i < deformed_active_this_frame.size(); i++) {
		RTDeformedCacheEntry *e = deformed_pool.get_or_null(deformed_active_this_frame[i]);
		if (!e) {
			continue;
		}
		if (e->owned_vb_full.is_valid()) {
			gathered.push_back(e->owned_vb_full);
		}
		if (e->prev_pos_vb.is_valid()) {
			gathered.push_back(e->prev_pos_vb);
		}
		if (e->displaced_vb.is_valid()) {
			gathered.push_back(e->displaced_vb);
		}
	}

	// Merged MultiMesh buffer dependencies.
	for (uint32_t i = 0; i < merged_mm_active_this_frame.size(); i++) {
		RTMergedMMEntry *e = merged_mm_pool.get_or_null(merged_mm_active_this_frame[i]);
		if (!e) {
			continue;
		}
		if (e->merged_vtx_buffer.is_valid()) {
			gathered.push_back(e->merged_vtx_buffer);
		}
		if (e->merged_attr_buffer.is_valid()) {
			gathered.push_back(e->merged_attr_buffer);
		}
		if (e->replicated_idx_buffer.is_valid()) {
			gathered.push_back(e->replicated_idx_buffer);
		}
		if (e->displaced && e->merged_prev_buffer.is_valid()) {
			gathered.push_back(e->merged_prev_buffer);
		}
		if (e->lod_vertex_remap_buffer.is_valid()) {
			gathered.push_back(e->lod_vertex_remap_buffer);
		}
	}
	// MultiMesh buffers, written by every change of their instances.
	for (const RID &buffer : multimesh_buffers_read_this_frame) {
		gathered.push_back(buffer);
	}

	for (const RID &buffer : gathered) {
		r_buffers.push_back(buffer);
	}
}

// ---------------------------------------------------------------------------
// Output copy
// ---------------------------------------------------------------------------

void RenderRaytracing::dlss_rr_write_transparency_guide(const RenderDataRD *p_render_data, RID p_front_layer) {
	Ref<RenderSceneBuffersRD> rb = p_render_data->render_buffers;
	ERR_FAIL_COND(rb.is_null());
	if (!dlss_rr_has_buffers(rb.ptr()) || !rt_has_depth_texture(rb.ptr())) {
		return;
	}

	const SkyGuideShader::Mode mode = p_front_layer.is_valid() ? SkyGuideShader::MODE_FRONT_LAYER : SkyGuideShader::MODE_SKY;
	const Rect2i rect = p_front_layer.is_valid() ? front_layer_rect : Rect2i(Point2i(), rb->get_internal_size());
	if (!rect.has_area()) {
		return;
	}
	SkyGuideShader::PushConstant push_constant = {};
	push_constant.size[0] = rect.size.width;
	push_constant.size[1] = rect.size.height;
	push_constant.offset[0] = rect.position.x;
	push_constant.offset[1] = rect.position.y;

	RD::Uniform color(RD::UNIFORM_TYPE_TEXTURE, 0, rb->get_internal_texture());
	RD::Uniform color_before_transparency(RD::UNIFORM_TYPE_IMAGE, 3, dlss_rr_get_color_before_transparency(rb.ptr()));
	const RID guide_shader = sky_guide_shader.version_shader[mode];
	RID uniform_set;
	if (mode == SkyGuideShader::MODE_FRONT_LAYER) {
		RD::Uniform front_layer(RD::UNIFORM_TYPE_TEXTURE, 1, p_front_layer);
		uniform_set = UniformSetCacheRD::get_singleton()->get_cache(guide_shader, 0, color, front_layer, color_before_transparency);
	} else {
		// Where a transparent surface dominates in front of the sky the guides, including depth, are that surface's.
		RD::Uniform depth(RD::UNIFORM_TYPE_IMAGE, 1, dlss_rr_get_depth(rb.ptr()));
		RD::Uniform albedo(RD::UNIFORM_TYPE_IMAGE, 2, dlss_rr_get_diffuse_albedo(rb.ptr()));
		uniform_set = UniformSetCacheRD::get_singleton()->get_cache(guide_shader, 0, color, depth, albedo, color_before_transparency);
	}

	RD *rd = RD::get_singleton();
	RD::ComputeListID compute_list = rd->compute_list_begin();
	rd->compute_list_bind_compute_pipeline(compute_list, sky_guide_shader.pipeline[mode]);
	rd->compute_list_bind_uniform_set(compute_list, uniform_set, 0);
	rd->compute_list_set_push_constant(compute_list, &push_constant, sizeof(SkyGuideShader::PushConstant));
	rd->compute_list_dispatch_threads(compute_list, rect.size.width, rect.size.height, 1);
	rd->compute_list_end();
}

void RenderRaytracing::copy_output_texture(const RenderDataRD *p_render_data, bool p_keep_background, bool p_apply_alpha_multiplier, bool p_legacy_fog_blending) {
	Ref<RenderSceneBuffersRD> rb = p_render_data->render_buffers;
	ERR_FAIL_COND(rb.is_null());

	if (!rt_has_texture(rb.ptr()) || !rt_has_depth_texture(rb.ptr())) {
		return;
	}

	// The volumetric fog over the traced color. Environment.RT_DEBUG_VOLUMETRIC_FOG and
	// RT_DEBUG_VOLUMETRIC_FOG_TRANSMITTANCE: that fog instead of the color, magenta without volumetric fog.
	static constexpr int DEBUG_VOLUMETRIC_FOG = 25; // Environment::RT_DEBUG_VOLUMETRIC_FOG.
	static constexpr int DEBUG_VOLUMETRIC_FOG_TRANSMITTANCE = 26; // Environment::RT_DEBUG_VOLUMETRIC_FOG_TRANSMITTANCE.
	OutputCopyShader::Mode mode = rb->has_custom_data(RB_SCOPE_FOG) ? OutputCopyShader::MODE_VOLUMETRIC_FOG : OutputCopyShader::MODE_COPY;
	int debug_mode = 0;
	if (p_render_data->environment.is_valid()) {
		debug_mode = RendererEnvironmentStorage::get_singleton()->environment_get_pathtracing_debug_mode(p_render_data->environment);
		if (debug_mode == DEBUG_VOLUMETRIC_FOG || debug_mode == DEBUG_VOLUMETRIC_FOG_TRANSMITTANCE) {
			mode = OutputCopyShader::MODE_VOLUMETRIC_FOG_DEBUG;
		} else if (debug_mode != 0 && debug_mode != RS::PT_DEBUG_TIMING_HEATMAP) {
			mode = OutputCopyShader::MODE_COPY; // The other debug views show what the rays meet, without the fog (as NVIDIA's, whose fog is the path's).
		}
	}

	OutputCopyShader::PushConstant push_constant = {};
	const Size2i size = rb->get_internal_size();
	push_constant.size[0] = size.width;
	push_constant.size[1] = size.height;
	push_constant.keep_background = p_keep_background ? 1 : 0;
	push_constant.alpha_multiplier = p_apply_alpha_multiplier ? 0.0f : 1.0f;

	RID fog_texture = RendererRD::TextureStorage::get_singleton()->texture_rd_get_default(RendererRD::TextureStorage::DEFAULT_RD_TEXTURE_3D_WHITE);
	if (mode != OutputCopyShader::MODE_COPY) {
		Ref<RendererRD::Fog::VolumetricFog> fog;
		if (rb->has_custom_data(RB_SCOPE_FOG)) {
			fog = rb->get_custom_data(RB_SCOPE_FOG);
			fog_texture = fog->fog_map;
		}
		// The same parameters as the scene shader's (RenderForwardClustered::_setup_environment()).
		RendererRD::MaterialStorage::store_camera(p_render_data->scene_data->get_cam_projection().inverse(), push_constant.inv_projection);
		push_constant.fog_inv_length = fog.is_valid() && fog->length > 0.0 ? 1.0 / fog->length : 1.0;
		push_constant.fog_detail_spread = fog.is_valid() && fog->spread > 0.0 ? 1.0 / fog->spread : 1.0;
		push_constant.fog_legacy_blending = p_legacy_fog_blending;
		push_constant.fog_debug_view = fog.is_valid() ? debug_mode : 1; // 1: raytracing_output_copy.glsl's DEBUG_NO_FOG.
	}

	RD::Uniform source(RD::UNIFORM_TYPE_TEXTURE, 0, rt_get_texture(rb.ptr()));
	RD::Uniform depth(RD::UNIFORM_TYPE_IMAGE, 1, rt_get_depth_texture(rb.ptr()));
	RD::Uniform fog_map(RD::UNIFORM_TYPE_TEXTURE, 3, fog_texture);
	RD::Uniform fog_sampler(RD::UNIFORM_TYPE_SAMPLER, 4, RendererRD::MaterialStorage::get_singleton()->sampler_rd_get_default(RSE::CANVAS_ITEM_TEXTURE_FILTER_LINEAR, RSE::CANVAS_ITEM_TEXTURE_REPEAT_DISABLED));

	RD *rd = RD::get_singleton();
	RD::ComputeListID compute_list = rd->compute_list_begin();
	rd->compute_list_bind_compute_pipeline(compute_list, output_copy_shader.pipeline[mode]);
	for (uint32_t v = 0; v < rb->get_view_count(); v++) {
		RD::Uniform dest(RD::UNIFORM_TYPE_IMAGE, 2, rb->get_internal_texture(v));
		if (mode == OutputCopyShader::MODE_COPY) {
			rd->compute_list_bind_uniform_set(compute_list, UniformSetCacheRD::get_singleton()->get_cache(output_copy_shader.version_shader[mode], 0, source, depth, dest), 0);
		} else {
			rd->compute_list_bind_uniform_set(compute_list, UniformSetCacheRD::get_singleton()->get_cache(output_copy_shader.version_shader[mode], 0, source, depth, dest, fog_map, fog_sampler), 0);
		}
		rd->compute_list_set_push_constant(compute_list, &push_constant, sizeof(OutputCopyShader::PushConstant));
		rd->compute_list_dispatch_threads(compute_list, size.width, size.height, 1);
	}
	rd->compute_list_end();
}
