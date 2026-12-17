/**************************************************************************/
/*  motion_vectors_store.cpp                                              */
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

#include "motion_vectors_store.h"

#include "servers/rendering/renderer_rd/effects/camera_reprojection.h"
#include "servers/rendering/renderer_rd/uniform_set_cache_rd.h"

namespace RendererRD {

MotionVectorsStore::MotionVectorsStore() {
	Vector<String> modes;
	modes.push_back("");

	motion_shader.initialize(modes);
	shader_version = motion_shader.version_create();

	pipeline = RD::get_singleton()->compute_pipeline_create(motion_shader.version_get_shader(shader_version, 0));

	decode_shader.initialize(modes);
	decode_shader_version = decode_shader.version_create();
	decode_pipeline = RD::get_singleton()->compute_pipeline_create(decode_shader.version_get_shader(decode_shader_version, 0));

	Vector<String> rejection_modes;
	rejection_modes.push_back(""); // HISTORY_REJECTION_VELOCITY
	rejection_modes.push_back("\n#define RESPONSIVITY_MASK\n"); // HISTORY_REJECTION_RESPONSIVITY_MASK
	rejection_shader.initialize(rejection_modes);
	rejection_shader_version = rejection_shader.version_create();
	for (int i = 0; i < HISTORY_REJECTION_MAX; i++) {
		rejection_pipelines[i] = RD::get_singleton()->compute_pipeline_create(rejection_shader.version_get_shader(rejection_shader_version, i));
	}
}

MotionVectorsStore::~MotionVectorsStore() {
	motion_shader.version_free(shader_version);
	decode_shader.version_free(decode_shader_version);
	rejection_shader.version_free(rejection_shader_version);
}

void MotionVectorsStore::_fill_push_constant(PushConstant &r_push_constant, const Size2i &p_resolution,
		const Projection &p_current_projection, const Transform3D &p_current_transform,
		const Projection &p_previous_projection, const Transform3D &p_previous_transform, float p_sky_custom_fov) {
	r_push_constant.resolution[0] = p_resolution.width;
	r_push_constant.resolution[1] = p_resolution.height;

	Projection correction;
	correction.set_depth_correction(true, true, false);
	// Relative camera motion first, see camera_view_delta().
	Projection reprojection = (correction * p_previous_projection) * Projection(camera_view_delta(p_previous_transform, p_current_transform)) * (correction * p_current_projection).inverse();
	MaterialStorage::store_camera(reprojection, r_push_constant.reprojection_matrix);
	MaterialStorage::store_transform_3x3(camera_background_reprojection(p_previous_projection, p_previous_transform, p_current_projection, p_current_transform, p_sky_custom_fov), r_push_constant.background_reprojection);
}

void MotionVectorsStore::process(Ref<RenderSceneBuffersRD> p_render_buffers,
		const Projection &p_current_projection, const Transform3D &p_current_transform,
		const Projection &p_previous_projection, const Transform3D &p_previous_transform, float p_sky_custom_fov) {
	MaterialStorage *material_storage = MaterialStorage::get_singleton();
	ERR_FAIL_NULL(material_storage);

	UniformSetCacheRD *uniform_set_cache = UniformSetCacheRD::get_singleton();
	ERR_FAIL_NULL(uniform_set_cache);

	uint32_t view_count = p_render_buffers->get_view_count();
	Size2i internal_size = p_render_buffers->get_internal_size();

	PushConstant push_constant = {};
	_fill_push_constant(push_constant, internal_size, p_current_projection, p_current_transform, p_previous_projection, p_previous_transform, p_sky_custom_fov);

	RID default_sampler = material_storage->sampler_rd_get_default(RSE::CANVAS_ITEM_TEXTURE_FILTER_NEAREST, RSE::CANVAS_ITEM_TEXTURE_REPEAT_DISABLED);

	RD::get_singleton()->draw_command_begin_label("Motion Vector Store");

	RID shader = motion_shader.version_get_shader(shader_version, 0);
	ERR_FAIL_COND(shader.is_null());

	RD::ComputeListID compute_list = RD::get_singleton()->compute_list_begin();
	RD::get_singleton()->compute_list_bind_compute_pipeline(compute_list, pipeline);

	for (uint32_t v = 0; v < view_count; v++) {
		RID velocity = p_render_buffers->get_velocity_buffer(false, v);
		RID depth = p_render_buffers->get_depth_texture(v);
		RD::Uniform u_depth(RD::UNIFORM_TYPE_SAMPLER_WITH_TEXTURE, 0, Vector<RID>({ default_sampler, depth }));
		RD::Uniform u_velocity(RD::UNIFORM_TYPE_IMAGE, 1, velocity);

		RID uniform_set = uniform_set_cache->get_cache(shader, 0, u_depth, u_velocity);
		RD::get_singleton()->compute_list_bind_uniform_set(compute_list, uniform_set, 0);
		RD::get_singleton()->compute_list_set_push_constant(compute_list, &push_constant, sizeof(PushConstant));
		RD::get_singleton()->compute_list_dispatch_threads(compute_list, internal_size.width, internal_size.height, 1);
	}

	RD::get_singleton()->compute_list_end();

	RD::get_singleton()->draw_command_end_label();
}

void MotionVectorsStore::decode(RID p_velocity, RID p_depth,
		const Projection &p_current_projection, const Transform3D &p_current_transform,
		const Projection &p_previous_projection, const Transform3D &p_previous_transform, float p_sky_custom_fov) {
	UniformSetCacheRD *uniform_set_cache = UniformSetCacheRD::get_singleton();
	ERR_FAIL_NULL(uniform_set_cache);

	const RD::TextureFormat texture_format = RD::get_singleton()->texture_get_format(p_velocity);

	PushConstant push_constant = {};
	_fill_push_constant(push_constant, Size2i(texture_format.width, texture_format.height), p_current_projection, p_current_transform, p_previous_projection, p_previous_transform, p_sky_custom_fov);

	RD::get_singleton()->draw_command_begin_label("Decode Motion Vectors");

	RID shader = decode_shader.version_get_shader(decode_shader_version, 0);
	ERR_FAIL_COND(shader.is_null());

	RD::Uniform u_velocity(RD::UNIFORM_TYPE_IMAGE, 0, p_velocity);
	RD::Uniform u_depth(RD::UNIFORM_TYPE_TEXTURE, 0, p_depth);

	RD::ComputeListID compute_list = RD::get_singleton()->compute_list_begin();
	RD::get_singleton()->compute_list_bind_compute_pipeline(compute_list, decode_pipeline);
	RD::get_singleton()->compute_list_bind_uniform_set(compute_list, uniform_set_cache->get_cache(shader, 0, u_velocity), 0);
	RD::get_singleton()->compute_list_bind_uniform_set(compute_list, uniform_set_cache->get_cache(shader, 1, u_depth), 1);
	RD::get_singleton()->compute_list_set_push_constant(compute_list, &push_constant, sizeof(PushConstant));
	RD::get_singleton()->compute_list_dispatch_threads(compute_list, texture_format.width, texture_format.height, 1);
	RD::get_singleton()->compute_list_end();

	RD::get_singleton()->draw_command_end_label();
}

void MotionVectorsStore::reject_history(RID p_marks, RID p_velocity, RID p_output) {
	_reject_history(HISTORY_REJECTION_VELOCITY, p_marks, p_velocity, p_output, 0.0f);
}

void MotionVectorsStore::write_responsivity_mask(RID p_marks, RID p_output, float p_responsivity) {
	_reject_history(HISTORY_REJECTION_RESPONSIVITY_MASK, p_marks, RID(), p_output, p_responsivity);
}

void MotionVectorsStore::_reject_history(HistoryRejectionVariant p_variant, RID p_marks, RID p_velocity, RID p_output, float p_responsivity) {
	UniformSetCacheRD *uniform_set_cache = UniformSetCacheRD::get_singleton();
	ERR_FAIL_NULL(uniform_set_cache);

	const RD::TextureFormat texture_format = RD::get_singleton()->texture_get_format(p_output);
	HistoryRejectionPushConstant push_constant = {};
	push_constant.size[0] = texture_format.width;
	push_constant.size[1] = texture_format.height;
	push_constant.responsivity = p_responsivity;

	RID shader = rejection_shader.version_get_shader(rejection_shader_version, p_variant);
	ERR_FAIL_COND(shader.is_null());

	RD::get_singleton()->draw_command_begin_label("Reject Ray Reconstruction History");

	RD::Uniform u_marks(RD::UNIFORM_TYPE_TEXTURE, 0, p_marks);
	RID uniform_set;
	if (p_variant == HISTORY_REJECTION_RESPONSIVITY_MASK) {
		uniform_set = uniform_set_cache->get_cache(shader, 0, u_marks, RD::Uniform(RD::UNIFORM_TYPE_IMAGE, 1, p_output));
	} else {
		uniform_set = uniform_set_cache->get_cache(shader, 0, u_marks, RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 1, p_velocity), RD::Uniform(RD::UNIFORM_TYPE_IMAGE, 2, p_output));
	}

	RD::ComputeListID compute_list = RD::get_singleton()->compute_list_begin();
	RD::get_singleton()->compute_list_bind_compute_pipeline(compute_list, rejection_pipelines[p_variant]);
	RD::get_singleton()->compute_list_bind_uniform_set(compute_list, uniform_set, 0);
	RD::get_singleton()->compute_list_set_push_constant(compute_list, &push_constant, sizeof(HistoryRejectionPushConstant));
	RD::get_singleton()->compute_list_dispatch_threads(compute_list, texture_format.width, texture_format.height, 1);
	RD::get_singleton()->compute_list_end();

	RD::get_singleton()->draw_command_end_label();
}

} //namespace RendererRD
