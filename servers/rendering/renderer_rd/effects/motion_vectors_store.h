/**************************************************************************/
/*  motion_vectors_store.h                                                */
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

#include "servers/rendering/renderer_rd/shaders/effects/motion_vector_decode.glsl.gen.h"
#include "servers/rendering/renderer_rd/shaders/effects/motion_vector_history_rejection.glsl.gen.h"
#include "servers/rendering/renderer_rd/shaders/effects/motion_vectors_store.glsl.gen.h"
#include "servers/rendering/renderer_rd/storage_rd/render_scene_buffers_rd.h"

namespace RendererRD {
class MotionVectorsStore {
	struct PushConstant {
		float reprojection_matrix[16];
		float background_reprojection[12];
		float resolution[2];
		float pad[2];
	};
	static_assert(sizeof(PushConstant) == 128, "The size every device takes (Vulkan's minimum maxPushConstantsSize).");

	static void _fill_push_constant(PushConstant &r_push_constant, const Size2i &p_resolution,
			const Projection &p_current_projection, const Transform3D &p_current_transform,
			const Projection &p_previous_projection, const Transform3D &p_previous_transform, float p_sky_custom_fov);

	MotionVectorsStoreShaderRD motion_shader;
	RID shader_version;
	RID pipeline;

	MotionVectorDecodeShaderRD decode_shader;
	RID decode_shader_version;
	RID decode_pipeline;

	struct HistoryRejectionPushConstant {
		int32_t size[2];
		float responsivity;
		uint32_t pad;
	};

	enum HistoryRejectionVariant {
		HISTORY_REJECTION_VELOCITY,
		HISTORY_REJECTION_RESPONSIVITY_MASK,
		HISTORY_REJECTION_MAX,
	};

	MotionVectorHistoryRejectionShaderRD rejection_shader;
	RID rejection_shader_version;
	RID rejection_pipelines[HISTORY_REJECTION_MAX];

	void _reject_history(HistoryRejectionVariant p_variant, RID p_marks, RID p_velocity, RID p_output, float p_responsivity);

public:
	MotionVectorsStore();
	~MotionVectorsStore();

	// p_sky_custom_fov: Environment.sky_custom_fov, 0 when the sky is drawn with the camera's projection.
	void process(Ref<RenderSceneBuffersRD> p_render_buffers,
			const Projection &p_current_projection, const Transform3D &p_current_transform,
			const Projection &p_previous_projection, const Transform3D &p_previous_transform, float p_sky_custom_fov);

	// Completes a velocity buffer in place: the pixels no moving surface wrote, (-1, -1), get the camera's motion from their depth.
	// For what reads the buffer without knowing that value: the upscalers, frame generation, TAA, the compositor effects.
	void decode(RID p_velocity, RID p_depth,
			const Projection &p_current_projection, const Transform3D &p_current_transform,
			const Projection &p_previous_projection, const Transform3D &p_previous_transform, float p_sky_custom_fov);

	// Writes p_velocity (completed) to p_output, with a vector that leaves the screen where an animated sprite just changed its
	// picture (p_marks' alpha is 2): a temporal upscaler given p_output has no history for those pixels.
	void reject_history(RID p_marks, RID p_velocity, RID p_output);
	// Writes DLSS Ray Reconstruction's responsivity mask (R16F) to p_output: p_responsivity where an animated sprite just changed
	// its picture (p_marks' alpha is 2), 0 elsewhere.
	void write_responsivity_mask(RID p_marks, RID p_output, float p_responsivity);
};
} //namespace RendererRD
