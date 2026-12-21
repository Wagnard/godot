/**************************************************************************/
/*  render_raytracing_raster_shadows.cpp                                  */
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

#include "render_raytracing_raster_shadows.h"

#include "core/os/os.h"
#include "servers/rendering/renderer_compositor.h"
#include "servers/rendering/renderer_rd/bindless_block.h"
#include "servers/rendering/renderer_rd/effects/camera_reprojection.h"
#include "servers/rendering/renderer_rd/forward_clustered/render_forward_clustered.h"
#include "servers/rendering/renderer_rd/forward_clustered/render_raytracing.h"
#include "servers/rendering/renderer_rd/storage_rd/light_storage.h"
#include "servers/rendering/renderer_rd/storage_rd/material_storage.h"
#include "servers/rendering/renderer_rd/storage_rd/render_data_rd.h"
#include "servers/rendering/renderer_rd/uniform_set_cache_rd.h"
#include "servers/rendering/rendering_server_globals.h"

using namespace RendererSceneRenderImplementation;

static_assert(RTRasterShadows::MAX_LIGHTS == RendererSceneRender::MAX_RASTER_RT_SHADOW_LIGHTS);
static_assert(RendererRD::NRDDenoiser::MAX_SHADOW_LIGHTS == RendererSceneRender::MAX_RASTER_RT_SHADOW_LIGHTS);

#define RB_SCOPE_RASTER_RT_SHADOWS SNAME("rb_raster_rt_shadows")
#define RB_RASTER_RT_SHADOW_MASK SNAME("mask")
#define RB_RASTER_RT_SHADOW_PENUMBRA SNAME("penumbra")
#define RB_RASTER_RT_SHADOW_NORMAL SNAME("normal_roughness")
#define RB_RASTER_RT_SHADOW_VIEW_Z SNAME("view_z")
#define RB_RASTER_RT_SHADOW_MOTION SNAME("motion_vectors")

void RTRasterShadows::initialize() {
	if (shader_version.is_valid() || !RD::get_singleton()->has_feature(RD::SUPPORTS_RAY_QUERY)) {
		return;
	}

	// Without and with opacity micromaps (a ray query meeting one without being allowed to is undefined in DXR), each in a
	// group of its own: only the device's is compiled, and the shader baker enables the other one (enable_for_baking()).
	Vector<ShaderRD::VariantDefine> variants;
	variants.push_back(ShaderRD::VariantDefine(0, "", false));
	variants.push_back(ShaderRD::VariantDefine(1, "\n#define RT_OPACITY_MICROMAPS\n", false));
	shader.initialize(variants);

	variant = RD::get_singleton()->has_feature(RD::SUPPORTS_OPACITY_MICROMAP) ? 1 : 0;
	shader.enable_group(variant);
	shader_version = shader.version_create();

	const RID shader_rd = _get_shader_rd();
	if (shader_rd.is_null()) {
		WARN_PRINT_ONCE("Ray traced shadows: the shadow mask's shader could not be built; the lights are unshadowed.");
		shader.version_free(shader_version);
		shader_version = RID();
		return;
	}
	pipeline.create_compute_pipeline(shader_rd);
}

void RTRasterShadows::enable_for_baking() {
	if (is_supported()) {
		shader.enable_group(1 - variant);
	}
}

RID RTRasterShadows::_get_shader_rd() {
	return shader.version_get_shader(shader_version, variant);
}

RID RTRasterShadows::_update_bindless_uniform_set(RenderRaytracing *p_raytracing) {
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

RID RTRasterShadows::render(RenderRaytracing *p_raytracing, RTViewportState *p_state, const RenderDataRD *p_render_data, RID p_normal_roughness, RendererRD::NRDDenoiser *p_denoiser, bool &r_lit) {
	r_lit = false;
	ERR_FAIL_NULL_V(p_raytracing, RID());
	ERR_FAIL_NULL_V(p_render_data, RID());
	Ref<RenderSceneBuffersRD> rb = p_render_data->render_buffers;
	ERR_FAIL_COND_V(rb.is_null(), RID());

	const uint32_t light_count = MIN(p_render_data->raster_rt_shadow_lights.size(), MAX_LIGHTS);
	if (light_count == 0) {
		return RID();
	}

	const bool can_trace = is_supported() && p_state && p_state->tlas.is_valid() && p_state->geometry_buffer.is_valid() && p_state->material_buffer.is_valid();
	const RID bindless_set = can_trace ? _update_bindless_uniform_set(p_raytracing) : RID();

	// Soft shadows where SIGMA can denoise them. GODOT_RT_RASTER_SHADOWS_SOFT=0 keeps them hard, for comparisons.
	static const bool soft_allowed = OS::get_singleton()->get_environment("GODOT_RT_RASTER_SHADOWS_SOFT") != "0";
	const bool denoise = soft_allowed && p_denoiser && RendererRD::NRDDenoiser::is_shadow_available() && !denoise_failed;

	// The mask, one layer per light, at the internal resolution, and SIGMA's inputs: made again when the size changes,
	// more lights than its layers come or the shadows turn soft or hard. Fewer lights use its first layers: the count
	// changes as lights come into view and leave it while the camera turns, and making the textures again each time cost
	// the render thread (godot3d's Mir). The hard shadows write none of SIGMA's inputs: they are bound as 1x1 images then
	// (a build without NRD, as the Linux templates, kept four internal-size images for nothing: 16 bytes per pixel plus 4
	// per light, 74 MB with one light at a native 1440p).
	const Size2i size = rb->get_internal_size();
	const Size2i input_size = denoise ? size : Size2i(1, 1);
	if (rb->has_texture(RB_SCOPE_RASTER_RT_SHADOWS, RB_RASTER_RT_SHADOW_MASK)) {
		const RD::TextureFormat format = rb->get_texture_format(RB_SCOPE_RASTER_RT_SHADOWS, RB_RASTER_RT_SHADOW_MASK);
		const RD::TextureFormat input_format = rb->get_texture_format(RB_SCOPE_RASTER_RT_SHADOWS, RB_RASTER_RT_SHADOW_PENUMBRA);
		if (format.array_layers < light_count || int(format.width) != size.width || int(format.height) != size.height ||
				int(input_format.width) != input_size.width || int(input_format.height) != input_size.height) {
			rb->clear_context(RB_SCOPE_RASTER_RT_SHADOWS);
		}
	}
	auto ensure_texture = [&](const StringName &p_name, RD::DataFormat p_format, const Size2i &p_size, uint32_t p_layers) -> RID {
		if (!rb->has_texture(RB_SCOPE_RASTER_RT_SHADOWS, p_name)) {
			RD::TextureFormat tf;
			tf.format = p_format;
			tf.width = p_size.width;
			tf.height = p_size.height;
			tf.array_layers = p_layers;
			tf.texture_type = p_layers > 1 || p_name == RB_RASTER_RT_SHADOW_MASK || p_name == RB_RASTER_RT_SHADOW_PENUMBRA ? RD::TEXTURE_TYPE_2D_ARRAY : RD::TEXTURE_TYPE_2D;
			tf.usage_bits = RD::TEXTURE_USAGE_SAMPLING_BIT | RD::TEXTURE_USAGE_STORAGE_BIT;
			if (p_name == RB_RASTER_RT_SHADOW_MASK) {
				tf.usage_bits |= RD::TEXTURE_USAGE_CAN_COPY_TO_BIT; // Cleared where nothing can be traced.
			}
			rb->create_texture_from_format(RB_SCOPE_RASTER_RT_SHADOWS, p_name, tf);
		}
		return rb->get_texture(RB_SCOPE_RASTER_RT_SHADOWS, p_name);
	};
	const RID mask = ensure_texture(RB_RASTER_RT_SHADOW_MASK, RD::DATA_FORMAT_R8_UNORM, size, light_count);
	// SIGMA's inputs, bound in both modes.
	const RID penumbra = ensure_texture(RB_RASTER_RT_SHADOW_PENUMBRA, RD::DATA_FORMAT_R16G16_SFLOAT, input_size, denoise ? light_count : 1);
	const RID normal_roughness = ensure_texture(RB_RASTER_RT_SHADOW_NORMAL, RD::DATA_FORMAT_R16G16B16A16_SFLOAT, input_size, 1);
	const RID view_z = ensure_texture(RB_RASTER_RT_SHADOW_VIEW_Z, RD::DATA_FORMAT_R32_SFLOAT, input_size, 1);
	const RID motion_vectors = ensure_texture(RB_RASTER_RT_SHADOW_MOTION, RD::DATA_FORMAT_R16G16_SFLOAT, input_size, 1);

	auto fill_lit = [&]() -> RID {
		RD::get_singleton()->texture_clear(mask, Color(1, 1, 1, 1), 0, 1, 0, rb->get_texture_format(RB_SCOPE_RASTER_RT_SHADOWS, RB_RASTER_RT_SHADOW_MASK).array_layers);
		r_lit = true;
		return mask;
	};
	if (bindless_set.is_null()) {
		return fill_lit();
	}

	if (p_state->raster_shadows_params_buffer.is_null()) {
		// The view's ray tracing state, freed with it: in the ray tracing memory pool.
		p_state->raster_shadows_params_buffer = RD::get_singleton()->uniform_buffer_create(sizeof(ParamsUBO), {}, RD::BUFFER_CREATION_RAYTRACING_POOL_BIT);
		RD::get_singleton()->set_resource_name(p_state->raster_shadows_params_buffer, "RT Raster Shadows UBO");
	}

	// The projection the depth buffer was drawn with (the scene data's: depth correction and jitter).
	const Projection projection = p_render_data->scene_data->get_cam_projection();
	ParamsUBO params = {};
	RendererRD::MaterialStorage::store_camera(projection.inverse(), params.inv_projection);
	RendererRD::MaterialStorage::store_transform(p_render_data->scene_data->cam_transform, params.view_to_world);
	{
		// As RenderSceneDataRD::update_ubo() gives the opaque pass its projections, without their jitter (the opaque pass
		// removes it from its motion vectors): the current one with the view's depth correction, the previous one with
		// its own; the camera's motion through camera_view_delta() (origins subtracted first).
		Projection correction;
		correction.set_depth_correction(p_render_data->scene_data->flip_y);
		const Projection projection_unjittered = correction * p_render_data->scene_data->cam_projection;
		Projection prev_correction;
		prev_correction.set_depth_correction(true);
		const Projection prev_projection_unjittered = prev_correction * p_render_data->scene_data->prev_cam_projection;
		const Transform3D delta = RendererRD::camera_view_delta(p_render_data->scene_data->prev_cam_transform, p_render_data->scene_data->cam_transform);
		RendererRD::MaterialStorage::store_camera(projection_unjittered, params.projection_unjittered);
		RendererRD::MaterialStorage::store_camera(prev_projection_unjittered * Projection(delta), params.reprojection);
	}
	RendererRD::LightStorage *light_storage = RendererRD::LightStorage::get_singleton();
	RendererRD::NRDDenoiser::ShadowParameters denoise_params;
	for (uint32_t i = 0; i < light_count; i++) {
		const RID light_instance = p_render_data->raster_rt_shadow_lights[i];
		const RID light = light_storage->light_instance_get_base_light(light_instance);
		const Transform3D transform = light_storage->light_instance_get_base_transform(light_instance);
		// Towards the light: its +Z (a light shines along -Z), as LightStorage::update_light_buffers() gives it.
		const Vector3 direction = transform.basis.xform(Vector3(0, 0, 1)).normalized();
		const RSE::LightType type = light_storage->light_get_type(light);
		// DirectionalLight3D.light_angular_distance (the sun's angular diameter, as the path tracer's sun takes it), or the
		// omni / spot light's radius (light_size, the path tracer's sphere).
		const float size = light_storage->light_get_param(light, RSE::LIGHT_PARAM_SIZE);
		params.light_directions[i][0] = direction.x;
		params.light_directions[i][1] = direction.y;
		params.light_directions[i][2] = direction.z;
		params.light_spots[i][3] = -2.0f;
		if (type == RSE::LIGHT_DIRECTIONAL) {
			params.light_directions[i][3] = denoise ? Math::tan(Math::deg_to_rad(CLAMP(size, 0.0f, 90.0f) * 0.5f)) : 0.0f;
		} else {
			// Always: the rays end at its sphere, so a fixture around the light (a lantern) does not shadow it.
			params.light_directions[i][3] = MAX(size, 0.0f);
			params.light_positions[i][0] = transform.origin.x;
			params.light_positions[i][1] = transform.origin.y;
			params.light_positions[i][2] = transform.origin.z;
			params.light_positions[i][3] = MAX(light_storage->light_get_param(light, RSE::LIGHT_PARAM_RANGE), 0.0001f);
			if (type == RSE::LIGHT_SPOT) {
				params.light_spots[i][0] = -direction.x;
				params.light_spots[i][1] = -direction.y;
				params.light_spots[i][2] = -direction.z;
				params.light_spots[i][3] = Math::cos(Math::deg_to_rad(CLAMP(light_storage->light_get_param(light, RSE::LIGHT_PARAM_SPOT_ANGLE), 0.0f, 180.0f)));
			}
		}
		// The groups the light casts the shadows of, for every receiver (the low byte): SELF_SHADOWING casters cast none, as
		// in the shadow maps (GeometryInstance3D.SHADOW_CASTING_SETTING_SELF_SHADOWING).
		params.light_ray_masks[i / 4][i % 4] = p_state->shadow_groups.shadow_ray_masks(light_storage->light_get_shadow_caster_mask(light)) & 0xFFu;
		denoise_params.light_ids[i] = light_instance.get_id();
		// SIGMA's lightDirection is "needed only for directional light sources" (NRDSettings.h).
		denoise_params.directional[i] = type == RSE::LIGHT_DIRECTIONAL;
		denoise_params.directions[i] = direction;
	}
	params.screen_size[0] = size.width;
	params.screen_size[1] = size.height;
	params.light_count = light_count;
	params.frame = RSG::rasterizer->get_frame_number();
	params.denoise = denoise ? 1 : 0;

	const RID shader_rd = _get_shader_rd();
	RendererRD::MaterialStorage *material_storage = RendererRD::MaterialStorage::get_singleton();
	UniformSetCacheRD *uniform_set_cache = UniformSetCacheRD::get_singleton();

	const RID nearest_sampler = material_storage->sampler_rd_get_default(RSE::CANVAS_ITEM_TEXTURE_FILTER_NEAREST, RSE::CANVAS_ITEM_TEXTURE_REPEAT_DISABLED);
	RD::Uniform u_depth(RD::UNIFORM_TYPE_SAMPLER_WITH_TEXTURE, 0, Vector<RID>({ nearest_sampler, rb->get_depth_texture(0) }));
	RD::Uniform u_mask(RD::UNIFORM_TYPE_IMAGE, 1, mask);
	RD::Uniform u_params(RD::UNIFORM_TYPE_UNIFORM_BUFFER, 2, p_state->raster_shadows_params_buffer);
	RD::Uniform u_penumbra(RD::UNIFORM_TYPE_IMAGE, 3, penumbra);
	RD::Uniform u_normal(RD::UNIFORM_TYPE_IMAGE, 4, normal_roughness);
	RD::Uniform u_view_z(RD::UNIFORM_TYPE_IMAGE, 5, view_z);
	RD::Uniform u_motion(RD::UNIFORM_TYPE_IMAGE, 6, motion_vectors);
	RD::Uniform u_surface_normal(RD::UNIFORM_TYPE_SAMPLER_WITH_TEXTURE, 7, Vector<RID>({ nearest_sampler, p_normal_roughness }));
	const RID view_set = uniform_set_cache->get_cache(shader_rd, 0, u_depth, u_mask, u_params, u_penumbra, u_normal, u_view_z, u_motion, u_surface_normal);

	thread_local LocalVector<RD::Uniform> uniforms;
	uniforms.clear();
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_ACCELERATION_STRUCTURE, 0, p_state->tlas));
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 1, p_state->geometry_buffer));
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 2, p_state->material_buffer));
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_SAMPLER, 3, material_storage->sampler_rd_get_default(RSE::CANVAS_ITEM_TEXTURE_FILTER_LINEAR_WITH_MIPMAPS, RSE::CANVAS_ITEM_TEXTURE_REPEAT_ENABLED)));
	const RID tlas_set = uniform_set_cache->get_cache_vec(shader_rd, 1, uniforms);
	if (view_set.is_null() || tlas_set.is_null()) {
		return fill_lit();
	}

	// The alpha test reads the vertices through their addresses, as the path tracer's rays do.
	buffer_dependencies.clear();
	p_raytracing->get_buffers_read_by_address(buffer_dependencies);

	auto trace = [&]() -> bool {
		if (RD::get_singleton()->buffer_update(p_state->raster_shadows_params_buffer, 0, sizeof(ParamsUBO), &params) != OK) {
			return false; // The buffer holds an earlier trace's camera and lights.
		}
		RD::get_singleton()->draw_command_begin_label("Ray Traced Shadows");
		RD::ComputeListID compute_list = RD::get_singleton()->compute_list_begin();
		RD::get_singleton()->compute_list_bind_compute_pipeline(compute_list, pipeline.get_rid());
		RD::get_singleton()->compute_list_bind_uniform_set(compute_list, view_set, 0);
		RD::get_singleton()->compute_list_bind_uniform_set(compute_list, tlas_set, 1);
		RD::get_singleton()->compute_list_bind_uniform_set(compute_list, bindless_set, 2);
		for (const RID &buffer : buffer_dependencies) {
			RD::get_singleton()->compute_list_add_buffer_dependency(compute_list, buffer);
		}
		RD::get_singleton()->compute_list_dispatch_threads(compute_list, size.width, size.height, 1);
		RD::get_singleton()->compute_list_end();
		RD::get_singleton()->draw_command_end_label();
		return true;
	};
	if (!trace()) {
		return fill_lit();
	}

	if (denoise) {
		RD::get_singleton()->draw_command_begin_label("Denoise Ray Traced Shadows");
		denoise_params.penumbra = penumbra;
		denoise_params.normal_roughness = normal_roughness;
		denoise_params.view_z = view_z;
		denoise_params.motion_vectors = motion_vectors;
		denoise_params.mask = mask;
		denoise_params.size = size;
		// As the path tracer gives NRD the view (render_forward_clustered_pt.cpp): unjittered projections, the jitter in pixels.
		denoise_params.projection = p_render_data->scene_data->cam_projection;
		denoise_params.prev_projection = p_render_data->scene_data->prev_cam_projection;
		denoise_params.cam_transform = p_render_data->scene_data->cam_transform;
		denoise_params.prev_cam_transform = p_render_data->scene_data->prev_cam_transform;
		denoise_params.jitter = p_render_data->scene_data->taa_jitter * Vector2(size) * 0.5f;
		denoise_params.prev_jitter = p_render_data->scene_data->prev_taa_jitter * Vector2(size) * 0.5f;
		denoise_params.reset = rb->get_temporal_history_reset();
		// Always there: only a view that has it traces its shadows (RenderForwardClusteredPT::_render_scene()).
		denoise_params.view_frame = Ref<RenderForwardClustered::RenderBufferDataForwardClustered>(rb->get_custom_data(RB_SCOPE_FORWARD_CLUSTERED))->view_frame;
		denoise_params.light_count = light_count;
		const bool denoised = p_denoiser->denoise_shadows(rb.ptr(), denoise_params);
		RD::get_singleton()->draw_command_end_label();
		if (!denoised) {
			// The soft trace wrote SIGMA's inputs, not the mask. The traced lights have no shadow map this frame
			// (RendererSceneCull::_render_scene() leaves them undrawn), so the opaque pass cannot fall back on those: the
			// mask is traced again hard, and the next frames trace it hard (SIGMA failed creating or setting its instance).
			WARN_PRINT_ONCE("NRD could not denoise the ray traced shadows: they are traced hard.");
			denoise_failed = true;
			params.denoise = 0;
			for (uint32_t i = 0; i < light_count; i++) {
				if (denoise_params.directional[i]) {
					params.light_directions[i][3] = 0.0f;
				}
			}
			if (!trace()) {
				return fill_lit();
			}
		}
	}

	return mask;
}

RTRasterShadows::~RTRasterShadows() {
	pipeline.free();
	if (bindless_uniform_set.is_valid() && RD::get_singleton()->uniform_set_is_valid(bindless_uniform_set)) {
		RD::get_singleton()->free_rid(bindless_uniform_set);
	}
	if (shader_version.is_valid()) {
		shader.version_free(shader_version);
	}
}
