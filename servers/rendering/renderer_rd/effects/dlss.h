/**************************************************************************/
/*  dlss.h                                                                */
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

#include "servers/rendering/rendering_device.h"

namespace RendererRD {

class DLSSEffect;
struct DLSSCallbackPayload;
class DLSSContext {
public:
	struct Parameters {
		DLSSContext *context;
		Size2i internal_size;
		RID color;
		RID depth;
		RID velocity; // Complete: a motion vector in every pixel (MotionVectorsStore::decode()).
		RID reactive;
		RID exposure;
		RID output;
		float z_near = 0.0f;
		float z_far = 0.0f;
		float fovy = 0.0f;
		bool reverse_depth = true;
		Vector2 jitter;
		float delta_time = 0.0f;
		float sharpness = 0.0f;
		char preset = '?';
		bool reset_accumulation = false;
		Projection cam_projection;
		Transform3D cam_transform;
		// Previous camera, for Streamline's matrices in the depth buffer's clip space. The motion vector decode's matrix
		// (MotionVectorsStore::decode()) has z in [-1,1] and y flipped: do not merge the two.
		Projection prev_cam_projection;
		Transform3D prev_cam_transform;
		RID render_target;
		bool on_main_window = false; // This view is the one shown on the main window (FSRFrameGenerationEffect::is_on_main_window()).
		bool dlss_g = false;
		int dlss_g_frames = 1; // Generated frames between two rendered ones: 1 = 2x, 2 = 3x, 3 = 4x.
		// Upscale the color's alpha too (transparent viewports). DLSS and DLSS-RR otherwise output RGB only,
		// with an alpha of their own; NVIDIA advises it only when the alpha is needed, as it costs GPU time.
		bool alpha_upscaling = false;

		// DLSS Ray Reconstruction buffers
		bool dlss_rr = false; // Enable DLSS-RR mode instead of regular DLSS
		RID dlss_rr_diffuse_albedo; // Diffuse albedo buffer (RGB)
		RID dlss_rr_specular_albedo; // Specular albedo buffer (RGB)
		RID dlss_rr_normal_roughness; // World-space normal (XYZ) + roughness (W)
		RID dlss_rr_specular_hit_dist; // Specular hit distance (R16F, 65504 = sky, -1 = none known)
		// Specular motion vectors (RG16F, the velocity's convention). When valid, tagged instead of the hit distance.
		RID dlss_rr_specular_motion_vectors;
		RID dlss_rr_color_before_transparency; // Noisy color before the transparent pass (optional)
		// Motion vectors for Ray Reconstruction alone, in place of velocity, which frame generation keeps (optional).
		RID dlss_rr_velocity;
		// Ray Reconstruction's responsivity mask, R16F (optional; DLSSEffect::rr_reads_responsivity_mask()).
		RID dlss_rr_responsivity;
		RID dlss_rr_transparency_layer; // Unshaded transparent effects, premultiplied RGBA, upscaled but not denoised (optional)
	};
	// Set by the first frame that asks for each: Streamline keeps a feature's resources until slFreeResources(),
	// whichever feature the last frame used (path tracing switched off goes from Ray Reconstruction to Super Resolution).
	// Ray Reconstruction's go back earlier, when no frame used it for a while (upscale()).
	bool rr_used = false;
	bool sharpening_used = false;
	uint64_t rr_last_frame = 0; // The last frame that used Ray Reconstruction, or waited to (keep_ray_reconstruction()).
	uint64_t rr_last_usec = 0;
	DLSSEffect *last_effect = nullptr;
	bool is_d3d12 = false;
	int delay = 4; // Warmup frames before DLSS evaluates (Vulkan stability workaround).
	// Parameters::alpha_upscaling this context was made for. Streamline reads alphaUpscalingEnabled only when it creates
	// the NGX feature, which a change of that option alone does not do: a change needs a new context.
	bool alpha_upscaling = false;

	virtual ~DLSSContext() {}
};

class DLSSEffect {
public:
	~DLSSEffect();
	DLSSContext *create_context(Size2i p_internal_size, Size2i p_target_size);
	void upscale(const DLSSContext::Parameters &p_params);
	bool is_ready(DLSSContext *context);
	// Whether Ray Reconstruction gets DLSSContext::Parameters::dlss_rr_responsivity: sl.dlss_d (Streamline 2.14) hands the
	// responsivity mask to NGX on D3D12 only, its Vulkan path leaves it out.
	static bool rr_reads_responsivity_mask();
	// This context's view will use Ray Reconstruction again soon (rasterized while its ray tracing pipeline builds): its memory
	// is not freed meanwhile. Render thread.
	static void keep_ray_reconstruction(DLSSContext *p_context);
	// A frame of this context's view that shows its last image again: DLSS-G generates none from it, and goes on with the next
	// upscale(). Render thread.
	void pause_frame_generation(DLSSContext *p_context);

	// The window has one frame generator (DLSS-G or FSR), and one view drives it: the one shown on the main window when it
	// wants frame generation, else the first that does. Asked once per drawn view: false when another view drives it, or did earlier in this frame,
	// and this one must then neither feed the generator nor turn it off. p_view only identifies a view that is not on the main
	// window. Render thread only.
	static bool drive_frame_generation(const void *p_view, bool p_wanted, bool p_on_main_window);

	// Frame generation's HUD-less color, captured by the compositor after the 3D pass. Render thread only;
	// frame_generation_wants_hudless() consumes the DLSS pass's request, so it is asked once per frame.
	static bool frame_generation_wants_hudless();
	static void set_frame_generation_hudless(RID p_hudless, RID p_ui_alpha);
	static RID get_frame_generation_hudless();
	// The frame generator reads the HUD-less color after the next frame has started: the compositor
	// then alternates two of them.
	static bool frame_generation_hudless_double_buffered();

	// Called before the graph is replayed: the DLSS callbacks recorded in the frame take the HUD-less
	// color and UI alpha the compositor set after them. Render thread.
	static void finalize_frame_callbacks();

private:
	void _upscale_internal(RDD::CommandBufferID cmdid, DLSSCallbackPayload &p_payload);
	static void _upscale_internal_graph_callback(RenderingDeviceDriver *p_driver, RDD::CommandBufferID p_command_buffer, void *p_userdata);
	static void _free_ray_reconstruction_graph_callback(RenderingDeviceDriver *p_driver, RDD::CommandBufferID p_command_buffer, void *p_userdata);
	static void _pause_frame_generation_graph_callback(RenderingDeviceDriver *p_driver, RDD::CommandBufferID p_command_buffer, void *p_userdata);
};

} // namespace RendererRD
