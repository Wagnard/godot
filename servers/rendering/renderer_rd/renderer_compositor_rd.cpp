/**************************************************************************/
/*  renderer_compositor_rd.cpp                                            */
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

#include "renderer_compositor_rd.h"

#include "core/config/engine.h"
#include "core/config/project_settings.h"
#include "core/io/dir_access.h"
#include "core/os/os.h"
#include "drivers/streamline/streamline.h"
#include "servers/display/display_server.h"
#include "servers/rendering/renderer_rd/effects/dlss.h"
#include "servers/rendering/renderer_rd/effects/fsr_frame_generation.h"
#include "servers/rendering/renderer_rd/forward_clustered/render_forward_clustered_pt.h"
#include "servers/rendering/renderer_rd/forward_mobile/render_forward_mobile.h"
#include "servers/rendering/rendering_server_types.h"

void RendererCompositorRD::blit_render_targets_to_screen(DisplayServerEnums::WindowID p_screen, const RenderingServerTypes::BlitToScreen *p_render_targets, int p_amount) {
	const bool hudless_frame = p_screen == DisplayServerEnums::MAIN_WINDOW_ID && hudless.pre_ui.is_valid() && hudless.captured_frame == frame;

	Error err = RD::get_singleton()->screen_prepare_for_drawing(p_screen);
	if (err != OK) {
		// Window is minimized and does not have valid swapchain, skip drawing without printing errors.
		if (hudless_frame) {
			_restore_hudless_alpha();
		}
		return;
	}

	const RD::ColorSpace color_space = RD::get_singleton()->screen_get_color_space(p_screen);
	const float reference_luminance = RD::get_singleton()->get_context_driver()->window_get_hdr_output_reference_luminance(p_screen);
	const float linear_luminance_scale = RD::get_singleton()->get_context_driver()->window_get_hdr_output_linear_luminance_scale(p_screen);
	const float output_max_value = RD::get_singleton()->get_context_driver()->window_get_output_max_linear_value(p_screen);
	const float reference_multiplier = _compute_reference_multiplier(color_space, reference_luminance, linear_luminance_scale);

	// Frame generation's HUD-less color and UI alpha go through the same blit as the back buffer, so they share its
	// size, format and color space. Only a single, plain blit has a HUD-less counterpart. They are made before the back
	// buffer's blit: the UI alpha reads the render target's alpha, which is then put back before the blit reads it.
	if (p_screen == DisplayServerEnums::MAIN_WINDOW_ID && hudless.pre_ui.is_valid()) {
		const bool plain_blit = p_amount == 1 && !p_render_targets[0].lens_distortion.apply && !p_render_targets[0].multi_view.use_layer;
		if (hudless_frame && plain_blit && p_render_targets[0].render_target == hudless.render_target) {
			_fill_blit_push_constant(p_render_targets[0], p_screen, color_space, reference_multiplier, output_max_value);
			_blit_hudless(p_screen, BLIT_MODE_NORMAL);
		} else {
			RendererRD::DLSSEffect::set_frame_generation_hudless(RID(), RID());
		}
		if (hudless_frame) {
			_restore_hudless_alpha();
		}
	}

	BlitPipelines blit_pipelines = _get_blit_pipelines_for_format(RD::get_singleton()->screen_get_framebuffer_format(p_screen));

	RD::DrawListID draw_list = RD::get_singleton()->draw_list_begin_for_screen(p_screen);
	ERR_FAIL_COND(draw_list == RD::INVALID_ID);

	for (int i = 0; i < p_amount; i++) {
		RID rd_texture = texture_storage->render_target_get_rd_texture(p_render_targets[i].render_target);
		ERR_CONTINUE(rd_texture.is_null());

		BlitMode mode = p_render_targets[i].lens_distortion.apply ? BLIT_MODE_LENS : (p_render_targets[i].multi_view.use_layer ? BLIT_MODE_USE_LAYER : BLIT_MODE_NORMAL);

		HashMap<RID, RID>::Iterator it = render_target_descriptors.find(rd_texture);
		if (it == render_target_descriptors.end() || !RD::get_singleton()->uniform_set_is_valid(it->value)) {
			Vector<RD::Uniform> uniforms;
			RD::Uniform u;
			u.uniform_type = RD::UNIFORM_TYPE_SAMPLER_WITH_TEXTURE;
			u.binding = 0;
			u.append_id(blit.sampler);
			u.append_id(rd_texture);
			uniforms.push_back(u);
			RID uniform_set = RD::get_singleton()->uniform_set_create(uniforms, blit.shader.version_get_shader(blit.shader_version, mode), 0);

			it = render_target_descriptors.insert(rd_texture, uniform_set);
		}

		RD::get_singleton()->draw_list_bind_render_pipeline(draw_list, blit_pipelines.pipelines[mode]);
		RD::get_singleton()->draw_list_bind_index_array(draw_list, blit.array);
		RD::get_singleton()->draw_list_bind_uniform_set(draw_list, it->value, 0);

		_fill_blit_push_constant(p_render_targets[i], p_screen, color_space, reference_multiplier, output_max_value);
		RD::get_singleton()->draw_list_set_push_constant(draw_list, &blit.push_constant, sizeof(BlitPushConstant));
		RD::get_singleton()->draw_list_draw(draw_list, true);
	}

	RD::get_singleton()->draw_list_end();
}

void RendererCompositorRD::_fill_blit_push_constant(const RenderingServerTypes::BlitToScreen &p_render_target, DisplayServerEnums::WindowID p_screen, RD::ColorSpace p_color_space, float p_reference_multiplier, float p_output_max_value) {
	Size2 screen_size(RD::get_singleton()->screen_get_width(p_screen), RD::get_singleton()->screen_get_height(p_screen));

	// We need to invert the phone rotation.
	const int screen_rotation_degrees = -RD::get_singleton()->screen_get_pre_rotation_degrees(p_screen);
	float screen_rotation = Math::deg_to_rad((float)screen_rotation_degrees);

	blit.push_constant.rotation_cos = Math::cos(screen_rotation);
	blit.push_constant.rotation_sin = Math::sin(screen_rotation);
	// Swap width and height when the orientation is not the native one.
	if (screen_rotation_degrees % 180 != 0) {
		SWAP(screen_size.width, screen_size.height);
	}
	blit.push_constant.src_rect[0] = p_render_target.src_rect.position.x;
	blit.push_constant.src_rect[1] = p_render_target.src_rect.position.y;
	blit.push_constant.src_rect[2] = p_render_target.src_rect.size.width;
	blit.push_constant.src_rect[3] = p_render_target.src_rect.size.height;
	blit.push_constant.dst_rect[0] = p_render_target.dst_rect.position.x / screen_size.width;
	blit.push_constant.dst_rect[1] = p_render_target.dst_rect.position.y / screen_size.height;
	blit.push_constant.dst_rect[2] = p_render_target.dst_rect.size.width / screen_size.width;
	blit.push_constant.dst_rect[3] = p_render_target.dst_rect.size.height / screen_size.height;
	blit.push_constant.layer = p_render_target.multi_view.layer;
	blit.push_constant.eye_center[0] = p_render_target.lens_distortion.eye_center.x;
	blit.push_constant.eye_center[1] = p_render_target.lens_distortion.eye_center.y;
	blit.push_constant.k1 = p_render_target.lens_distortion.k1;
	blit.push_constant.k2 = p_render_target.lens_distortion.k2;
	blit.push_constant.upscale = p_render_target.lens_distortion.upscale;
	blit.push_constant.aspect_ratio = p_render_target.lens_distortion.aspect_ratio;
	blit.push_constant.source_is_srgb = !texture_storage->render_target_is_using_hdr(p_render_target.render_target);
	blit.push_constant.use_debanding = texture_storage->render_target_is_using_debanding(p_render_target.render_target);
	blit.push_constant.target_color_space = p_color_space;
	blit.push_constant.reference_multiplier = p_reference_multiplier;
	blit.push_constant.output_max_value = p_output_max_value;
}

// A blit over the whole of a framebuffer: source and destination rectangles are the unit square, no rotation.
RendererCompositorRD::BlitPushConstant RendererCompositorRD::_whole_target_blit_push_constant() {
	BlitPushConstant push_constant = {};
	push_constant.src_rect[2] = 1.0f;
	push_constant.src_rect[3] = 1.0f;
	push_constant.dst_rect[2] = 1.0f;
	push_constant.dst_rect[3] = 1.0f;
	push_constant.rotation_cos = 1.0f;
	return push_constant;
}

void RendererCompositorRD::_restore_hudless_alpha() {
	if (!hudless.coverage) {
		return;
	}
	hudless.coverage = false;
	// The canvas composited its coverage C over an alpha of 0 (capture_hudless()). Composited over pre_ui's alpha A
	// instead, as it would have been: A * (1 - C) + C. The blend computes exactly that from the source alpha A and the
	// destination alpha C (BLIT_MODE_ALPHA_RESTORE: ONE_MINUS_DST_ALPHA, ONE), color left alone.
	const RID framebuffer = texture_storage->render_target_get_rd_framebuffer(hudless.render_target);
	ERR_FAIL_COND(framebuffer.is_null());
	const BlitPipelines pipelines = _get_blit_pipelines_for_format(RD::get_singleton()->framebuffer_get_format(framebuffer));
	const BlitPushConstant push_constant = _whole_target_blit_push_constant();
	RD::DrawListID draw_list = RD::get_singleton()->draw_list_begin(framebuffer);
	ERR_FAIL_COND(draw_list == RD::INVALID_ID);
	RD::get_singleton()->draw_list_bind_render_pipeline(draw_list, pipelines.pipelines[BLIT_MODE_ALPHA_RESTORE]);
	RD::get_singleton()->draw_list_bind_index_array(draw_list, blit.array);
	RD::get_singleton()->draw_list_bind_uniform_set(draw_list, hudless.pre_ui_uniform_set, 0);
	RD::get_singleton()->draw_list_set_push_constant(draw_list, &push_constant, sizeof(BlitPushConstant));
	RD::get_singleton()->draw_list_draw(draw_list, true);
	RD::get_singleton()->draw_list_end();
}

void RendererCompositorRD::set_frame_generation_source(RID p_render_target) {
	RendererRD::FSRFrameGenerationEffect::set_source(p_render_target);
}

void RendererCompositorRD::capture_hudless(RID p_render_target, DisplayServerEnums::WindowID p_screen) {
	if (p_screen != DisplayServerEnums::MAIN_WINDOW_ID) {
		return;
	}
	if (!RendererRD::DLSSEffect::frame_generation_wants_hudless()) {
		if (hudless.pre_ui.is_valid() || hudless.screen.is_valid()) {
			_free_hudless();
		}
		return;
	}
	// With 2D MSAA the render target is a resolve buffer, written after the canvas.
	if (texture_storage->render_target_get_msaa(p_render_target) != RSE::VIEWPORT_MSAA_DISABLED) {
		return;
	}
	RID color = texture_storage->render_target_get_rd_texture(p_render_target);
	if (color.is_null()) {
		return;
	}
	const RD::TextureFormat color_format = RD::get_singleton()->texture_get_format(color);
	if (color_format.texture_type != RD::TEXTURE_TYPE_2D || color_format.array_layers != 1) {
		return;
	}

	if (hudless.pre_ui.is_valid()) {
		const RD::TextureFormat pre_ui_format = RD::get_singleton()->texture_get_format(hudless.pre_ui);
		if (pre_ui_format.format != color_format.format || pre_ui_format.width != color_format.width || pre_ui_format.height != color_format.height) {
			RD::get_singleton()->free_rid(hudless.pre_ui); // Its uniform set goes with it.
			hudless.pre_ui = RID();
			hudless.pre_ui_uniform_set = RID();
		}
	}
	if (hudless.pre_ui.is_null()) {
		RD::TextureFormat tf;
		tf.format = color_format.format;
		tf.width = color_format.width;
		tf.height = color_format.height;
		tf.usage_bits = RD::TEXTURE_USAGE_SAMPLING_BIT | RD::TEXTURE_USAGE_CAN_COPY_TO_BIT;
		hudless.pre_ui = RD::get_singleton()->texture_create(tf, RD::TextureView());
		ERR_FAIL_COND(hudless.pre_ui.is_null());
		RD::get_singleton()->set_resource_name(hudless.pre_ui, "Frame generation HUD-less (render target)");

		Vector<RD::Uniform> uniforms;
		RD::Uniform u;
		u.uniform_type = RD::UNIFORM_TYPE_SAMPLER_WITH_TEXTURE;
		u.binding = 0;
		u.append_id(blit.sampler);
		u.append_id(hudless.pre_ui);
		uniforms.push_back(u);
		hudless.pre_ui_uniform_set = RD::get_singleton()->uniform_set_create(uniforms, blit.shader.version_get_shader(blit.shader_version, BLIT_MODE_NORMAL), 0);
	}

	// The render graph orders this copy after the 3D pass that wrote the render target and before
	// the canvas that writes it next.
	RD::get_singleton()->texture_copy(color, hudless.pre_ui, Vector3(), Vector3(), Vector3(color_format.width, color_format.height, 1), 0, 0, 0, 0);
	hudless.render_target = p_render_target;
	hudless.captured_frame = frame;

	// DLSS-G's UI alpha is the UI's own alpha, 0.0 to 1.0, such that Final = UI + (1 - alpha) * HUD-less (Streamline
	// ProgrammingGuideDLSS_G.md, 5.1, "UI Alpha"). With the render target's alpha at 0 here, the canvas's own blending
	// leaves exactly that in it: mix and premultiplied alpha blend it as src ONE, dst ONE_MINUS_SRC_ALPHA, the "over"
	// operator. blit_render_targets_to_screen() hands it out where the canvas changed the pixel (blit.glsl) and puts the
	// alpha back before anything else reads the render target; meanwhile the canvas's screen reads
	// (render_target_copy_to_back_buffer()) force alpha to one. A "changed pixel" mask alone made a translucent backdrop
	// (godot3d's place banner) a solid block of UI: DLSS-G then recomposed the scene behind it as UI instead of
	// interpolating it, a blurry box around the text (FG-UI-ALPHA-COVERAGE-FIXES.md).
	// Opaque render targets only: a transparent one's alpha is its content, its UI alpha stays the changed pixels.
	hudless.coverage = !texture_storage->render_target_get_transparent(p_render_target);
	if (hudless.coverage) {
		const RID framebuffer = texture_storage->render_target_get_rd_framebuffer(p_render_target);
		ERR_FAIL_COND(framebuffer.is_null());
		const BlitPipelines pipelines = _get_blit_pipelines_for_format(RD::get_singleton()->framebuffer_get_format(framebuffer));
		const BlitPushConstant push_constant = _whole_target_blit_push_constant();
		RD::DrawListID draw_list = RD::get_singleton()->draw_list_begin(framebuffer);
		if (draw_list == RD::INVALID_ID) {
			hudless.coverage = false;
			ERR_FAIL();
		}
		RD::get_singleton()->draw_list_bind_render_pipeline(draw_list, pipelines.pipelines[BLIT_MODE_ALPHA_CLEAR]);
		RD::get_singleton()->draw_list_bind_index_array(draw_list, blit.array);
		RD::get_singleton()->draw_list_bind_uniform_set(draw_list, hudless.pre_ui_uniform_set, 0);
		RD::get_singleton()->draw_list_set_push_constant(draw_list, &push_constant, sizeof(BlitPushConstant));
		RD::get_singleton()->draw_list_draw(draw_list, true);
		RD::get_singleton()->draw_list_end();
	}
}

void RendererCompositorRD::_blit_hudless(DisplayServerEnums::WindowID p_screen, BlitMode p_mode) {
	const RD::DataFormat screen_format = RD::get_singleton()->screen_get_data_format(p_screen);
	ERR_FAIL_COND(screen_format == RD::DATA_FORMAT_MAX);
	const uint32_t screen_width = RD::get_singleton()->screen_get_width(p_screen);
	const uint32_t screen_height = RD::get_singleton()->screen_get_height(p_screen);

	if (hudless.screens[0].is_valid()) {
		const RD::TextureFormat screen_texture_format = RD::get_singleton()->texture_get_format(hudless.screens[0]);
		if (screen_texture_format.format != screen_format || screen_texture_format.width != screen_width || screen_texture_format.height != screen_height) {
			// The next DLSS pass nulls the old tag before RenderingDevice releases the textures.
			RendererRD::DLSSEffect::set_frame_generation_hudless(RID(), RID());
			_free_hudless_screens();
			RD::get_singleton()->free_rid(hudless.ui_alpha);
			hudless.ui_alpha = RID();
			hudless.ui_alpha_framebuffer = RID();
		}
	}
	const uint32_t screen_count = RendererRD::DLSSEffect::frame_generation_hudless_double_buffered() ? 2 : 1;
	hudless.screen_index = (hudless.screen_index + 1) % screen_count;
	if (hudless.screens[hudless.screen_index].is_null()) {
		RD::TextureFormat tf;
		tf.format = screen_format;
		tf.width = screen_width;
		tf.height = screen_height;
		tf.usage_bits = RD::TEXTURE_USAGE_COLOR_ATTACHMENT_BIT | RD::TEXTURE_USAGE_SAMPLING_BIT;
		RID screen = RD::get_singleton()->texture_create(tf, RD::TextureView());
		ERR_FAIL_COND(screen.is_null());
		RD::get_singleton()->set_resource_name(screen, vformat("Frame generation HUD-less (back buffer) %d", hudless.screen_index));
		Vector<RID> attachments;
		attachments.push_back(screen);
		hudless.screens[hudless.screen_index] = screen;
		hudless.screen_framebuffers[hudless.screen_index] = RD::get_singleton()->framebuffer_create(attachments);
	}
	hudless.screen = hudless.screens[hudless.screen_index];
	hudless.screen_framebuffer = hudless.screen_framebuffers[hudless.screen_index];

	if (hudless.ui_alpha.is_null()) {
		RD::TextureFormat tf;
		tf.width = screen_width;
		tf.height = screen_height;
		tf.usage_bits = RD::TEXTURE_USAGE_COLOR_ATTACHMENT_BIT | RD::TEXTURE_USAGE_SAMPLING_BIT;
		Vector<RID> attachments;

		// DLSS-G's UI alpha, 0 where there is no UI. Not R8: D3D12 resources are typeless and Streamline
		// cannot create views for R8_TYPELESS.
		tf.format = RD::DATA_FORMAT_R16_SFLOAT;
		hudless.ui_alpha = RD::get_singleton()->texture_create(tf, RD::TextureView());
		ERR_FAIL_COND(hudless.ui_alpha.is_null());
		RD::get_singleton()->set_resource_name(hudless.ui_alpha, "Frame generation UI alpha (back buffer)");
		attachments.clear();
		attachments.push_back(hudless.ui_alpha);
		hudless.ui_alpha_framebuffer = RD::get_singleton()->framebuffer_create(attachments);
	}

	const BlitPipelines pipelines = _get_blit_pipelines_for_format(RD::get_singleton()->framebuffer_get_format(hudless.screen_framebuffer));
	// Cleared like the back buffer, for whatever the blit leaves uncovered (letterboxing).
	const Color clear_color[1] = { Color() };
	RD::DrawListID draw_list = RD::get_singleton()->draw_list_begin(hudless.screen_framebuffer, RD::DRAW_CLEAR_COLOR_0, VectorView<Color>(clear_color, 1));
	ERR_FAIL_COND(draw_list == RD::INVALID_ID);
	RD::get_singleton()->draw_list_bind_render_pipeline(draw_list, pipelines.pipelines[p_mode]);
	RD::get_singleton()->draw_list_bind_index_array(draw_list, blit.array);
	RD::get_singleton()->draw_list_bind_uniform_set(draw_list, hudless.pre_ui_uniform_set, 0);
	// blit.push_constant holds what the back buffer's blit of this same render target uses.
	RD::get_singleton()->draw_list_set_push_constant(draw_list, &blit.push_constant, sizeof(BlitPushConstant));
	RD::get_singleton()->draw_list_draw(draw_list, true);
	RD::get_singleton()->draw_list_end();

	// The UI alpha, through the same coordinates: where the canvas changed the render target against pre_ui, its alpha,
	// the canvas's coverage (capture_hudless()), or 1 for a transparent render target.
	const BlitMode ui_alpha_mode = hudless.coverage ? BLIT_MODE_UI_ALPHA : BLIT_MODE_UI_ALPHA_CHANGED;
	const RID final_texture = texture_storage->render_target_get_rd_texture(hudless.render_target);
	if (hudless.ui_alpha_source != final_texture || hudless.ui_alpha_mode != ui_alpha_mode || !RD::get_singleton()->uniform_set_is_valid(hudless.ui_alpha_uniform_set)) {
		Vector<RD::Uniform> uniforms;
		RD::Uniform u;
		u.uniform_type = RD::UNIFORM_TYPE_SAMPLER_WITH_TEXTURE;
		u.binding = 0;
		u.append_id(blit.sampler);
		u.append_id(final_texture);
		uniforms.push_back(u);
		RD::Uniform u_pre_ui;
		u_pre_ui.uniform_type = RD::UNIFORM_TYPE_SAMPLER_WITH_TEXTURE;
		u_pre_ui.binding = 1;
		u_pre_ui.append_id(blit.sampler);
		u_pre_ui.append_id(hudless.pre_ui);
		uniforms.push_back(u_pre_ui);
		hudless.ui_alpha_uniform_set = RD::get_singleton()->uniform_set_create(uniforms, blit.shader.version_get_shader(blit.shader_version, ui_alpha_mode), 0);
		hudless.ui_alpha_source = final_texture;
		hudless.ui_alpha_mode = ui_alpha_mode;
	}
	const BlitPipelines ui_alpha_pipelines = _get_blit_pipelines_for_format(RD::get_singleton()->framebuffer_get_format(hudless.ui_alpha_framebuffer));
	const Color no_ui[1] = { Color(0, 0, 0, 0) };
	draw_list = RD::get_singleton()->draw_list_begin(hudless.ui_alpha_framebuffer, RD::DRAW_CLEAR_COLOR_0, VectorView<Color>(no_ui, 1));
	ERR_FAIL_COND(draw_list == RD::INVALID_ID);
	RD::get_singleton()->draw_list_bind_render_pipeline(draw_list, ui_alpha_pipelines.pipelines[ui_alpha_mode]);
	RD::get_singleton()->draw_list_bind_index_array(draw_list, blit.array);
	RD::get_singleton()->draw_list_bind_uniform_set(draw_list, hudless.ui_alpha_uniform_set, 0);
	RD::get_singleton()->draw_list_set_push_constant(draw_list, &blit.push_constant, sizeof(BlitPushConstant));
	RD::get_singleton()->draw_list_draw(draw_list, true);
	RD::get_singleton()->draw_list_end();

	// The frame generator reads these textures at Present in the state it was told, so the render graph's last use
	// of them this frame must leave them in that state.
	RD::CallbackResource ready[2];
	ready[0].rid = hudless.screen;
	ready[0].usage = RD::CALLBACK_RESOURCE_USAGE_TEXTURE_SAMPLE;
	ready[1].rid = hudless.ui_alpha;
	ready[1].usage = RD::CALLBACK_RESOURCE_USAGE_TEXTURE_SAMPLE;
	if (RD::get_singleton()->get_device_api_name() == "D3D12") {
		// Read at Present with legacy barriers from COMMON.
		ready[0].usage = RD::CALLBACK_RESOURCE_USAGE_GENERAL;
		ready[1].usage = RD::CALLBACK_RESOURCE_USAGE_GENERAL;
	}
	RD::get_singleton()->driver_callback_add(_hudless_ready_callback, nullptr, VectorView<RD::CallbackResource>(ready, 2));

	RendererRD::DLSSEffect::set_frame_generation_hudless(hudless.screen, hudless.ui_alpha);
}

void RendererCompositorRD::_free_hudless_screens() {
	for (uint32_t i = 0; i < 2; i++) {
		if (hudless.screens[i].is_valid()) {
			RD::get_singleton()->free_rid(hudless.screens[i]); // Its framebuffer goes with it.
		}
		hudless.screens[i] = RID();
		hudless.screen_framebuffers[i] = RID();
	}
	hudless.screen = RID();
	hudless.screen_framebuffer = RID();
	hudless.screen_index = 0;
}

void RendererCompositorRD::_free_hudless() {
	// Stop handing the texture out first, so the next DLSS pass nulls its Streamline tag before the resource is released.
	RendererRD::DLSSEffect::set_frame_generation_hudless(RID(), RID());
	_free_hudless_screens();
	if (hudless.ui_alpha.is_valid()) {
		RD::get_singleton()->free_rid(hudless.ui_alpha);
		hudless.ui_alpha = RID();
		hudless.ui_alpha_framebuffer = RID();
	}
	hudless.ui_alpha_uniform_set = RID();
	hudless.ui_alpha_source = RID();
	if (hudless.pre_ui.is_valid()) {
		RD::get_singleton()->free_rid(hudless.pre_ui);
		hudless.pre_ui = RID();
		hudless.pre_ui_uniform_set = RID();
	}
	hudless.render_target = RID();
	hudless.captured_frame = UINT64_MAX;
	hudless.coverage = false;
}

void RendererCompositorRD::begin_frame(double frame_step) {
	frame++;
	frame_draw_depth++;
	delta = frame_step;
	time += frame_step;

	double time_roll_over = GLOBAL_GET_CACHED(double, "rendering/limits/time/time_rollover_secs");
	time = Math::fmod(time, time_roll_over);

	canvas->set_time(time);
	scene->set_time(time, frame_step);

	Streamline::get_singleton()->emit_marker(STREAMLINE_MARKER_BEGIN_RENDER);
}

void RendererCompositorRD::end_frame(bool p_present) {
	frame_draw_depth--;
	Streamline::get_singleton()->emit_marker(STREAMLINE_MARKER_END_RENDER);
	// The frame's driver callbacks take the HUD-less color, set after them, before the graph is replayed.
	RendererRD::DLSSEffect::finalize_frame_callbacks();
	RendererRD::FSRFrameGenerationEffect::finalize_frame_callbacks();
	RD::get_singleton()->swap_buffers(p_present);
}

void RendererCompositorRD::initialize() {
	{
		// Initialize blit
		Vector<String> blit_modes;
		blit_modes.push_back("\n");
		blit_modes.push_back("\n#define USE_LAYER\n");
		blit_modes.push_back("\n#define USE_LAYER\n#define APPLY_LENS_DISTORTION\n");
		blit_modes.push_back("\n");
		blit_modes.push_back("\n#define UI_ALPHA\n");
		blit_modes.push_back("\n#define UI_ALPHA_CHANGED\n");
		blit_modes.push_back("\n#define SOURCE_ALPHA\n"); // BLIT_MODE_ALPHA_CLEAR: its blend writes 0.
		blit_modes.push_back("\n#define SOURCE_ALPHA\n"); // BLIT_MODE_ALPHA_RESTORE: the source's alpha, blended.

		blit.shader.initialize(blit_modes);
		blit.shader_version = blit.shader.version_create();

		//create index array for copy shader
		Vector<uint8_t> pv;
		pv.resize(6 * 2);
		{
			uint8_t *w = pv.ptrw();
			uint16_t *p16 = (uint16_t *)w;
			p16[0] = 0;
			p16[1] = 1;
			p16[2] = 2;
			p16[3] = 0;
			p16[4] = 2;
			p16[5] = 3;
		}
		blit.index_buffer = RD::get_singleton()->index_buffer_create(6, RenderingDevice::INDEX_BUFFER_FORMAT_UINT16, pv);
		blit.array = RD::get_singleton()->index_array_create(blit.index_buffer, 0, 6);

		blit.sampler = RD::get_singleton()->sampler_create(RD::SamplerState());
	}
}

uint64_t RendererCompositorRD::frame = 1;

void RendererCompositorRD::finalize() {
	// Before anything the compilations use is deleted. Their pool outlives the renderer.
	material_storage->stop_pipeline_compilations();

	_free_hudless();
	texture_storage->_tex_blit_shader_free();
	memdelete(scene);
	memdelete(canvas);
	memdelete(fog);
	memdelete(particles_storage);
	memdelete(light_storage);
	memdelete(mesh_storage);
	memdelete(material_storage);
	memdelete(texture_storage);
	memdelete(utilities);

	//only need to erase these, the rest are erased by cascade
	blit.shader.version_free(blit.shader_version);
	RD::get_singleton()->free_rid(blit.index_buffer);
	RD::get_singleton()->free_rid(blit.sampler);
}

RendererCompositorRD::BlitPipelines RendererCompositorRD::_get_blit_pipelines_for_format(RenderingDevice::FramebufferFormatID format) {
	HashMap<RenderingDevice::FramebufferFormatID, BlitPipelines>::Iterator it = blit.pipelines_by_format.find(format);
	if (it != blit.pipelines_by_format.end()) {
		return it->value;
	}

	BlitPipelines pipelines;
	for (int i = 0; i < BLIT_MODE_MAX; i++) {
		RD::PipelineColorBlendState blend_state = i == BLIT_MODE_NORMAL_ALPHA ? RD::PipelineColorBlendState::create_blend() : RD::PipelineColorBlendState::create_disabled();
		if (i == BLIT_MODE_ALPHA_CLEAR || i == BLIT_MODE_ALPHA_RESTORE) {
			// Alpha only. Clear: 0. Restore: src * (1 - dst) + dst, the source's alpha composited under the target's.
			RD::PipelineColorBlendState::Attachment &attachment = blend_state.attachments.write[0];
			attachment.write_r = false;
			attachment.write_g = false;
			attachment.write_b = false;
			attachment.enable_blend = true;
			attachment.alpha_blend_op = RD::BLEND_OP_ADD;
			attachment.src_alpha_blend_factor = i == BLIT_MODE_ALPHA_CLEAR ? RD::BLEND_FACTOR_ZERO : RD::BLEND_FACTOR_ONE_MINUS_DST_ALPHA;
			attachment.dst_alpha_blend_factor = i == BLIT_MODE_ALPHA_CLEAR ? RD::BLEND_FACTOR_ZERO : RD::BLEND_FACTOR_ONE;
		}
		pipelines.pipelines[i] = RD::get_singleton()->render_pipeline_create(blit.shader.version_get_shader(blit.shader_version, i), format, RD::INVALID_ID, RD::RENDER_PRIMITIVE_TRIANGLES, RD::PipelineRasterizationState(), RD::PipelineMultisampleState(), RD::PipelineDepthStencilState(), blend_state, 0);
	}
	blit.pipelines_by_format.insert(format, pipelines);
	return pipelines;
}

float RendererCompositorRD::_compute_reference_multiplier(RD::ColorSpace p_color_space, const float p_reference_luminance, const float p_linear_luminance_scale) {
	switch (p_color_space) {
		case RD::COLOR_SPACE_REC709_LINEAR:
			return p_reference_luminance / p_linear_luminance_scale;
		default:
			return 1.0f;
	}
}

void RendererCompositorRD::set_boot_image_with_stretch(const Ref<Image> &p_image, const Color &p_color, RSE::SplashStretchMode p_stretch_mode, bool p_use_filter) {
	if (p_image.is_null() || p_image->is_empty()) {
		return;
	}

	Error err = RD::get_singleton()->screen_prepare_for_drawing(DisplayServerEnums::MAIN_WINDOW_ID);
	if (err != OK) {
		// Window is minimized and does not have valid swapchain, skip drawing without printing errors.
		return;
	}

	BlitPipelines blit_pipelines = _get_blit_pipelines_for_format(RD::get_singleton()->screen_get_framebuffer_format(DisplayServerEnums::MAIN_WINDOW_ID));

	RID texture = texture_storage->texture_allocate();
	texture_storage->texture_2d_initialize(texture, p_image);
	RID rd_texture = texture_storage->texture_get_rd_texture(texture, false);

	RD::SamplerState sampler_state;
	sampler_state.min_filter = p_use_filter ? RD::SAMPLER_FILTER_LINEAR : RD::SAMPLER_FILTER_NEAREST;
	sampler_state.mag_filter = p_use_filter ? RD::SAMPLER_FILTER_LINEAR : RD::SAMPLER_FILTER_NEAREST;
	sampler_state.max_lod = 0;
	RID sampler = RD::get_singleton()->sampler_create(sampler_state);

	RID uset;
	{
		Vector<RD::Uniform> uniforms;
		RD::Uniform u;
		u.uniform_type = RD::UNIFORM_TYPE_SAMPLER_WITH_TEXTURE;
		u.binding = 0;
		u.append_id(sampler);
		u.append_id(rd_texture);
		uniforms.push_back(u);
		uset = RD::get_singleton()->uniform_set_create(uniforms, blit.shader.version_get_shader(blit.shader_version, BLIT_MODE_NORMAL), 0);
	}

	Size2 window_size = DisplayServer::get_singleton()->window_get_size();

	Rect2 screenrect = RenderingServerTypes::get_splash_stretched_screen_rect(p_image->get_size(), window_size, p_stretch_mode);
	screenrect.position /= window_size;
	screenrect.size /= window_size;

	const RD::ColorSpace color_space = RD::get_singleton()->screen_get_color_space(DisplayServerEnums::MAIN_WINDOW_ID);
	const float reference_luminance = RD::get_singleton()->get_context_driver()->window_get_hdr_output_reference_luminance(DisplayServerEnums::MAIN_WINDOW_ID);
	const float linear_luminance_scale = RD::get_singleton()->get_context_driver()->window_get_hdr_output_linear_luminance_scale(DisplayServerEnums::MAIN_WINDOW_ID);
	const float output_max_value = RD::get_singleton()->get_context_driver()->window_get_output_max_linear_value(DisplayServerEnums::MAIN_WINDOW_ID);
	const float reference_multiplier = _compute_reference_multiplier(color_space, reference_luminance, linear_luminance_scale);

	Color clear_color = p_color;
	if (color_space != RD::COLOR_SPACE_REC709_NONLINEAR_SRGB) {
		// draw_list_begin_for_screen requires linear-encoded Color when using an HDR buffer.
		clear_color = p_color.srgb_to_linear();

		clear_color.r *= reference_multiplier;
		clear_color.g *= reference_multiplier;
		clear_color.b *= reference_multiplier;
	}

	RD::DrawListID draw_list = RD::get_singleton()->draw_list_begin_for_screen(DisplayServerEnums::MAIN_WINDOW_ID, clear_color);

	RD::get_singleton()->draw_list_bind_render_pipeline(draw_list, blit_pipelines.pipelines[BLIT_MODE_NORMAL_ALPHA]);
	RD::get_singleton()->draw_list_bind_index_array(draw_list, blit.array);
	RD::get_singleton()->draw_list_bind_uniform_set(draw_list, uset, 0);

	const int screen_rotation_degrees = -RD::get_singleton()->screen_get_pre_rotation_degrees(DisplayServerEnums::MAIN_WINDOW_ID);
	float screen_rotation = Math::deg_to_rad((float)screen_rotation_degrees);
	blit.push_constant.rotation_cos = Math::cos(screen_rotation);
	blit.push_constant.rotation_sin = Math::sin(screen_rotation);
	blit.push_constant.src_rect[0] = 0.0;
	blit.push_constant.src_rect[1] = 0.0;
	blit.push_constant.src_rect[2] = 1.0;
	blit.push_constant.src_rect[3] = 1.0;
	blit.push_constant.dst_rect[0] = screenrect.position.x;
	blit.push_constant.dst_rect[1] = screenrect.position.y;
	blit.push_constant.dst_rect[2] = screenrect.size.width;
	blit.push_constant.dst_rect[3] = screenrect.size.height;
	blit.push_constant.layer = 0;
	blit.push_constant.eye_center[0] = 0;
	blit.push_constant.eye_center[1] = 0;
	blit.push_constant.k1 = 0;
	blit.push_constant.k2 = 0;
	blit.push_constant.upscale = 1.0;
	blit.push_constant.aspect_ratio = 1.0;
	blit.push_constant.source_is_srgb = true;
	blit.push_constant.use_debanding = false;
	blit.push_constant.target_color_space = color_space;
	blit.push_constant.reference_multiplier = reference_multiplier;
	blit.push_constant.output_max_value = output_max_value;

	RD::get_singleton()->draw_list_set_push_constant(draw_list, &blit.push_constant, sizeof(BlitPushConstant));
	RD::get_singleton()->draw_list_draw(draw_list, true);

	RD::get_singleton()->draw_list_end();

	RendererRD::DLSSEffect::finalize_frame_callbacks();
	RendererRD::FSRFrameGenerationEffect::finalize_frame_callbacks();
	RD::get_singleton()->swap_buffers(true);

	texture_storage->texture_free(texture);
	RD::get_singleton()->free_rid(sampler);
}

RendererCompositorRD *RendererCompositorRD::singleton = nullptr;

RendererCompositorRD::RendererCompositorRD() {
	uniform_set_cache = memnew(UniformSetCacheRD);
	framebuffer_cache = memnew(FramebufferCacheRD);

	bool shader_cache_enabled = GLOBAL_GET("rendering/shader_compiler/shader_cache/enabled");
	bool compress = GLOBAL_GET("rendering/shader_compiler/shader_cache/compress");
	bool use_zstd = GLOBAL_GET("rendering/shader_compiler/shader_cache/use_zstd_compression");
	bool strip_debug = GLOBAL_GET("rendering/shader_compiler/shader_cache/strip_debug");
	ShaderRD::set_shader_cache_save_compressed(compress);
	ShaderRD::set_shader_cache_save_compressed_zstd(use_zstd);
	ShaderRD::set_shader_cache_save_debug(!strip_debug);

	// Shader cache is forcefully enabled when running the editor.
	if (shader_cache_enabled || Engine::get_singleton()->is_editor_hint()) {
		// Attempt to create a folder for the shader cache that the user can write to. Shaders will only be attempted to be saved if this path exists.
		String shader_cache_user_dir = Engine::get_singleton()->get_shader_cache_path();
		if (shader_cache_user_dir.is_empty()) {
			shader_cache_user_dir = "user://";
		}

		Ref<DirAccess> user_da = DirAccess::open(shader_cache_user_dir);
		if (user_da.is_null()) {
			ERR_PRINT("Can't create shader cache folder, no shader caching will happen: " + shader_cache_user_dir);
		} else {
			Error err = user_da->change_dir("shader_cache");
			if (err != OK) {
				err = user_da->make_dir("shader_cache");
			}

			if (err != OK) {
				ERR_PRINT("Can't create shader cache folder, no shader caching will happen: " + shader_cache_user_dir);
			} else {
				shader_cache_user_dir = shader_cache_user_dir.path_join("shader_cache");
				ShaderRD::set_shader_cache_user_dir(shader_cache_user_dir);
			}
		}

		// Check if a directory exists for the shader cache to pull shaders from as read-only. This is used on exported projects with baked shaders.
		String shader_cache_res_dir = "res://.godot/shader_cache";
		Ref<DirAccess> res_da = DirAccess::open(shader_cache_res_dir);
		if (res_da.is_valid()) {
			ShaderRD::set_shader_cache_res_dir(shader_cache_res_dir);
		}
	}

	ERR_FAIL_COND_MSG(singleton != nullptr, "A RendererCompositorRD singleton already exists.");
	singleton = this;

	utilities = memnew(RendererRD::Utilities);
	texture_storage = memnew(RendererRD::TextureStorage);
	material_storage = memnew(RendererRD::MaterialStorage);
	mesh_storage = memnew(RendererRD::MeshStorage);
	light_storage = memnew(RendererRD::LightStorage);
	particles_storage = memnew(RendererRD::ParticlesStorage);
	fog = memnew(RendererRD::Fog);
	canvas = memnew(RendererCanvasRenderRD());
	texture_storage->_tex_blit_shader_initialize();

	String rendering_method = OS::get_singleton()->get_current_rendering_method();
	uint64_t textures_per_stage = RD::get_singleton()->limit_get(RD::LIMIT_MAX_TEXTURES_PER_SHADER_STAGE);

	if (rendering_method == "mobile" || textures_per_stage < 48) {
		if (rendering_method == "forward_plus") {
			WARN_PRINT_ONCE("Platform supports less than 48 textures per stage which is less than required by the Clustered renderer. Attempting to fallback to the Mobile renderer.");
		}
#ifdef MOBILE_RD_ENABLED
		scene = memnew(RendererSceneRenderImplementation::RenderForwardMobile());
#endif // MOBILE_RD_ENABLED
	} else {
		if (rendering_method != "forward_plus") {
			// Fall back to our high end renderer.
			ERR_PRINT(vformat("Cannot instantiate RenderingDevice-based renderer with renderer type '%s'. Attempting to fallback to the to Forward+ renderer.", rendering_method));
		}
#ifdef FORWARD_RD_ENABLED
		scene = memnew(RendererSceneRenderImplementation::RenderForwardClusteredPT());
#endif // FORWARD_RD_ENABLED
	}

	ERR_FAIL_NULL_MSG(scene, "No RendererSceneRenderRDs available.");
	scene->init();
}

RendererCompositorRD::~RendererCompositorRD() {
	singleton = nullptr;
	memdelete(uniform_set_cache);
	memdelete(framebuffer_cache);
	ShaderRD::set_shader_cache_user_dir(String());
	ShaderRD::set_shader_cache_res_dir(String());
}
