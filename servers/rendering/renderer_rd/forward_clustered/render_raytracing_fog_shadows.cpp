/**************************************************************************/
/*  render_raytracing_fog_shadows.cpp                                     */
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

#include "render_raytracing_fog_shadows.h"

#include "core/config/project_settings.h"
#include "servers/rendering/renderer_rd/bindless_block.h"
#include "servers/rendering/renderer_rd/forward_clustered/render_raytracing.h"
#include "servers/rendering/renderer_rd/storage_rd/material_storage.h"
#include "servers/rendering/renderer_rd/storage_rd/render_data_rd.h"
#include "servers/rendering/renderer_rd/uniform_set_cache_rd.h"

using namespace RendererSceneRenderImplementation;

bool RTFogShadows::is_enabled() {
	return GLOBAL_GET_CACHED(bool, "rendering/pathtracing/volumetric_fog_shadows") && RD::get_singleton()->has_feature(RD::SUPPORTS_RAY_QUERY);
}

void RTFogShadows::initialize() {
	if (shader_version.is_valid() || !RD::get_singleton()->has_feature(RD::SUPPORTS_RAY_QUERY)) {
		return;
	}

	RendererRD::Fog *fog = RendererRD::Fog::get_singleton();
	ERR_FAIL_NULL(fog);

	// Per group of the raster fog's shader (memory model, image atomics), without and with opacity micromaps, each
	// without and with SDFGI's light injection (ENABLE_SDFGI, as the raster fog's DENSITY_WITH_SDFGI): VARIANTS_PER_GROUP. The
	// variants without and with opacity micromaps are two groups: only the device's is compiled, and the shader baker enables
	// the other one (enable_for_baking()).
	Vector<ShaderRD::VariantDefine> variants;
	for (int group = 0; group < RendererRD::Fog::get_process_shader_group_count(); group++) {
		const String defines = RendererRD::Fog::get_process_shader_group_define(group) + "\n#define MODE_DENSITY\n#define USE_RAY_QUERY_SHADOWS\n";
		variants.push_back(ShaderRD::VariantDefine(group * 2, defines, false));
		variants.push_back(ShaderRD::VariantDefine(group * 2 + 1, defines + "#define RT_OPACITY_MICROMAPS\n", false));
		variants.push_back(ShaderRD::VariantDefine(group * 2, defines + "#define ENABLE_SDFGI\n", false));
		variants.push_back(ShaderRD::VariantDefine(group * 2 + 1, defines + "#define RT_OPACITY_MICROMAPS\n#define ENABLE_SDFGI\n", false));
	}
	shader.initialize(variants, fog->get_process_shader_defines());
#ifdef TOOLS_ENABLED
	// Bake both opacity micromap layouts for the target driver's fog group.
	const int d3d12_group = RendererRD::Fog::get_d3d12_process_shader_group() * 2;
	shader.add_target_bake_group("d3d12", d3d12_group);
	shader.add_target_bake_group("d3d12", d3d12_group + 1);
#endif

	const int group = RendererRD::Fog::get_process_shader_group();
	const bool opacity_micromaps = RD::get_singleton()->has_feature(RD::SUPPORTS_OPACITY_MICROMAP);
	variant = group * VARIANTS_PER_GROUP + (opacity_micromaps ? 1 : 0);
	shader.enable_group(shader.get_variant_to_group(variant));
	shader_version = shader.version_create();

	RID shader_rd = _get_shader_rd();
	RID sdfgi_shader_rd = _get_sdfgi_shader_rd();
	if (shader_rd.is_null() || sdfgi_shader_rd.is_null()) {
		WARN_PRINT_ONCE("Path tracing: the volumetric fog's ray query shader could not be built; the fog reads the shadow maps instead (rendering/pathtracing/volumetric_fog_shadows).");
		shader.version_free(shader_version);
		shader_version = RID();
		return;
	}

	for (uint32_t i = 0; i < MAX_POSITIONAL_SHADOW_RAYS; i++) {
		RD::PipelineSpecializationConstant sc;
		sc.type = RD::PIPELINE_SPECIALIZATION_CONSTANT_TYPE_INT;
		sc.constant_id = 0;
		sc.int_value = i + 1;
		pipelines[i].create_compute_pipeline(shader_rd, { sc });
		sdfgi_pipelines[i].create_compute_pipeline(sdfgi_shader_rd, { sc });
	}
}

void RTFogShadows::enable_for_baking() {
	if (is_supported()) {
		shader.enable_group(shader.get_variant_to_group(variant) ^ 1);
	}
}

RID RTFogShadows::_get_shader_rd() {
	return shader.version_get_shader(shader_version, variant);
}

RID RTFogShadows::_get_sdfgi_shader_rd() {
	return shader.version_get_shader(shader_version, variant + SDFGI_VARIANT_OFFSET);
}

RID RTFogShadows::_update_bindless_uniform_set(RenderRaytracing *p_raytracing) {
	BindlessBlock *bindless_block = p_raytracing->get_bindless_block();
	if (!bindless_block || !bindless_block->is_initialized()) {
		return RID();
	}

	const bool valid = bindless_uniform_set.is_valid() && RD::get_singleton()->uniform_set_is_valid(bindless_uniform_set);
	if (valid && bindless_version == bindless_block->get_version()) {
		return bindless_uniform_set;
	}
	if (valid) {
		RD::get_singleton()->free_rid(bindless_uniform_set);
	}
	bindless_uniform_set = bindless_block->create_uniform_set(_get_shader_rd(), 2);
	bindless_version = bindless_block->get_version();
	return bindless_uniform_set;
}

bool RTFogShadows::prepare(RenderRaytracing *p_raytracing, RTViewportState *p_state, const RenderDataRD *p_render_data, RendererRD::Fog::VolumetricFogRayQueryShadows &r_shadows) {
	ERR_FAIL_NULL_V(p_raytracing, false);
	if (!is_supported() || !p_state || p_state->tlas.is_null() || p_state->geometry_buffer.is_null() || p_state->material_buffer.is_null()) {
		return false;
	}

	const RID bindless_set = _update_bindless_uniform_set(p_raytracing);
	if (bindless_set.is_null()) {
		return false;
	}

	if (p_state->fog_shadows_params_buffer.is_null()) {
		// The view's path tracing state, freed when path tracing stops: in the ray tracing memory pool.
		p_state->fog_shadows_params_buffer = RD::get_singleton()->uniform_buffer_create(sizeof(ParamsUBO), {}, RD::BUFFER_CREATION_RAYTRACING_POOL_BIT);
		RD::get_singleton()->set_resource_name(p_state->fog_shadows_params_buffer, "RT Fog Shadows UBO");
	}

	ParamsUBO params = {};
	RendererRD::MaterialStorage::store_transform(p_render_data->scene_data->cam_transform, params.view_to_world);
	params.frame_index = p_state->frame_counter;
	if (RD::get_singleton()->buffer_update(p_state->fog_shadows_params_buffer, 0, sizeof(ParamsUBO), &params) != OK) {
		return false; // Else its rays would start from an earlier frame's camera.
	}

	const RID shader_rd = _get_shader_rd();
	thread_local LocalVector<RD::Uniform> uniforms;
	uniforms.clear();
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_ACCELERATION_STRUCTURE, 0, p_state->tlas));
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 1, p_state->geometry_buffer));
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 2, p_state->material_buffer));
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_SAMPLER, 3, RendererRD::MaterialStorage::get_singleton()->sampler_rd_get_default(RSE::CANVAS_ITEM_TEXTURE_FILTER_LINEAR_WITH_MIPMAPS, RSE::CANVAS_ITEM_TEXTURE_REPEAT_ENABLED)));
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_UNIFORM_BUFFER, 4, p_state->fog_shadows_params_buffer));
	const RID uniform_set = UniformSetCacheRD::get_singleton()->get_cache_vec(shader_rd, 1, uniforms);
	if (uniform_set.is_null()) {
		return false;
	}

	// The alpha test reads the vertices through their addresses, as the trace does.
	buffer_dependencies.clear();
	p_raytracing->get_buffers_read_by_address(buffer_dependencies);

	const int rays = CLAMP(int(GLOBAL_GET_CACHED(int, "rendering/pathtracing/volumetric_fog_positional_shadow_rays")), 1, int(MAX_POSITIONAL_SHADOW_RAYS));

	r_shadows.pipeline = pipelines[rays - 1].get_rid();
	r_shadows.sdfgi_pipeline = sdfgi_pipelines[rays - 1].get_rid();
	r_shadows.sdfgi_shader = _get_sdfgi_shader_rd();
	r_shadows.uniform_set = uniform_set;
	r_shadows.bindless_uniform_set = bindless_set;
	r_shadows.buffer_dependencies = &buffer_dependencies;
	return r_shadows.pipeline.is_valid();
}

RTFogShadows::~RTFogShadows() {
	for (uint32_t i = 0; i < MAX_POSITIONAL_SHADOW_RAYS; i++) {
		pipelines[i].free();
		sdfgi_pipelines[i].free();
	}
	if (bindless_uniform_set.is_valid() && RD::get_singleton()->uniform_set_is_valid(bindless_uniform_set)) {
		RD::get_singleton()->free_rid(bindless_uniform_set);
	}
	if (shader_version.is_valid()) {
		shader.version_free(shader_version);
	}
}
