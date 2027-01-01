/**************************************************************************/
/*  dlss.cpp                                                              */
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

#include "dlss.h"

#include "servers/rendering/renderer_compositor.h"
#include "servers/rendering/rendering_server_globals.h"

#ifdef STREAMLINE_ENABLED
#define ENABLE_DLSS 1
#endif

#ifdef ENABLE_DLSS
#include "core/os/os.h"
#include "core/os/thread.h"
#include "drivers/streamline/streamline.h"
#include "drivers/streamline/streamline_context.h"
#include "servers/rendering/renderer_rd/effects/camera_reprojection.h"

#ifdef D3D12_ENABLED
#include "drivers/d3d12/fsr_frame_generation_d3d12.h"
#endif
#include "servers/rendering/renderer_rd/storage_rd/material_storage.h"

// kBufferTypeUIAlpha and DLSSGOptions::enableUserInterfaceRecomposition (bReserved16 in the bundled
// headers) exist since Streamline 2.12, in the same struct version.
static constexpr sl::BufferType DLSS_BUFFER_TYPE_UI_ALPHA = 69; // sl::kBufferTypeUIAlpha
// Ray Reconstruction's responsivity mask: Streamline 2.12+ (DLSS-RR Integration Guide, 3.4.14), not in the bundled headers.
static constexpr sl::BufferType DLSS_BUFFER_TYPE_RESPONSIVITY_MASK = 68; // sl::kBufferTypeResponsivityMask

// GODOT_PARALLEL_RECORDING_STATS=1 prints where the DLSS callback's time goes.
enum DLSSCallbackSection {
	DLSS_SECTION_OPTIONS,
	DLSS_SECTION_CONSTANTS,
	DLSS_SECTION_TAGS,
	DLSS_SECTION_FRAME_GENERATION,
	DLSS_SECTION_EVALUATE,
	DLSS_SECTION_REST,
	DLSS_SECTION_MAX,
};
static struct {
	int enabled = -1;
	uint32_t calls = 0;
	uint64_t usec[DLSS_SECTION_MAX] = {};
	uint64_t lap_usec = 0;
} dlss_callback_stats;

static void dlss_callback_lap(DLSSCallbackSection p_section) {
	if (dlss_callback_stats.enabled <= 0) {
		return;
	}
	const uint64_t now_usec = OS::get_singleton()->get_ticks_usec();
	dlss_callback_stats.usec[p_section] += now_usec - dlss_callback_stats.lap_usec;
	dlss_callback_stats.lap_usec = now_usec;
}

// The token the draw command carried onto the render thread, or the main thread's one when no draw set it.
static sl::FrameToken *sl_frame_token() {
	StreamlineContext &sl = StreamlineContext::get();
	return sl.render_token != nullptr ? sl.render_token : sl.last_token;
}
#endif

// The view that drives frame generation (DLSSEffect::drive_frame_generation()), and the last frame it was drawn in.
static const void *frame_generation_view = nullptr;
static uint64_t frame_generation_view_frame = 0;
// The main window's view, whatever upscales it and whichever DLSS context it has.
static const char frame_generation_main_window_view = 0;

bool RendererRD::DLSSEffect::drive_frame_generation(const void *p_view, bool p_wanted, bool p_on_main_window) {
	const void *view = p_on_main_window ? &frame_generation_main_window_view : p_view;
	const uint64_t frame = RSG::rasterizer->get_frame_number();
	// A view no longer drawn gives its place up. 2 frames: for a viewport drawn every other frame.
	const bool other_drives = frame_generation_view != nullptr && frame_generation_view != view && frame - frame_generation_view_frame <= 2;
	if (other_drives && !(p_wanted && p_on_main_window)) {
		return false;
	}
	// The main window's view takes over from the next frame when another one fed the generator in this one: FSR's context,
	// made again for the new view's size, would be destroyed under the commands just recorded with it (device hung).
	const bool other_drove_this_frame = other_drives && frame_generation_view_frame == frame;
	frame_generation_view = p_wanted ? view : nullptr; // Null: nobody drives it, this view turns it off.
	frame_generation_view_frame = frame;
	return !other_drove_this_frame;
}

// The compositor's back-buffer-sized HUD-less copy and UI alpha.
static RID frame_generation_hudless;
static RID frame_generation_ui_alpha;

void RendererRD::DLSSEffect::set_frame_generation_hudless(RID p_hudless, RID p_ui_alpha) {
	frame_generation_hudless = p_hudless;
	frame_generation_ui_alpha = p_ui_alpha;
}

RID RendererRD::DLSSEffect::get_frame_generation_hudless() {
	return frame_generation_hudless;
}

bool RendererRD::DLSSEffect::frame_generation_hudless_double_buffered() {
#if defined(ENABLE_DLSS) && defined(D3D12_ENABLED)
	return FSRFrameGenerationD3D12::is_generating() && FSRFrameGenerationD3D12::uses_async_workloads();
#else
	return false;
#endif
}

using namespace RendererRD;

#ifdef ENABLE_DLSS
// Set when a DLSS pass asking for DLSS-G is recorded, consumed by the compositor's HUD-less capture
// that follows it in the same frame.
static bool frame_generation_dlssg_requested = false;

// A game on supported hardware, with DLSS-G (not AMD FSR) as the frame generation provider.
static bool dlssg_is_provider() {
	const StreamlineContext &sl = StreamlineContext::get();
	bool provider = sl.is_game && sl.streamline_capabilities.dlss_g_available;
#ifdef D3D12_ENABLED
	// FSR frame generation exists on D3D12 only: on Vulkan, DLSS-G stays the provider.
	provider = provider && !(sl.is_d3d12 && FSRFrameGenerationD3D12::is_requested());
#endif
	return provider;
}

// Whether an evaluation was recorded. slEvaluateFeature() returns eWarnOutOfVRAM once the evaluation is recorded, when the
// process uses all of its video memory budget (Streamline 2.14.16, sl.common/commonInterface.cpp): the image and its history are good.
static bool dlss_evaluation_done(sl::Result p_result) {
	if (p_result == sl::Result::eWarnOutOfVRAM) {
		WARN_PRINT_ONCE("DLSS: the video memory budget is used up. The image is still upscaled, but performance may drop.");
		return true;
	}
	return p_result == sl::Result::eOk;
}

// Ray Reconstruction not used for this long gives its memory back. Not at once: path tracing switched back on allocates it again.
static constexpr uint64_t DLSS_RR_UNUSED_USEC = 5000000;

// Texture layout/state constants (avoid including Vulkan/D3D12 headers here).
static constexpr uint64_t DLSS_VK_IMAGE_LAYOUT_SHADER_READ_ONLY = 5;
// Vulkan: NGX writes the DLSS output, so the render graph holds it as a storage image (GENERAL layout).
static constexpr uint64_t DLSS_VK_IMAGE_LAYOUT_GENERAL = 1;
// D3D12: textures handed to Streamline are held in the COMMON layout and announced as COMMON: Streamline's
// legacy barriers may only meet Godot's enhanced barriers there.
static constexpr uint64_t DLSS_D3D12_RESOURCE_STATE_COMMON = 0x0;

// One cold SR preparation at most. The render thread owns the job and its
// viewport handle. Replay supplies options and constants before handing it
// off. Only an independent command list and private textures reach the worker.
struct SRPreparation {
	enum State {
		RECORDING,
		QUEUED,
		ALLOCATING,
		SUCCEEDED,
		FAILED,
		CANCELLED,
	};
	std::atomic<State> state{ RECORDING };
	sl::ViewportHandle viewport{ 0 };
	Size2i input_size;
	Size2i output_size;
	void *device = nullptr;
	Thread worker;

	static void allocate(void *p_data) {
		auto &job = *static_cast<SRPreparation *>(p_data);
		Thread::set_name("DLSS SR setup");
		bool success = false;
#if defined(D3D12_ENABLED) && defined(THREADS_ENABLED)
		StreamlineContext &sl_ctx = StreamlineContext::get();
		{
			MutexLock lock(sl_ctx.configuration_mutex);
			if (sl_ctx.slAllocateResources && sl_ctx.slSetTag && !sl_ctx.dlssg_loaded) {
				success = sl_ctx.allocate_sr_d3d12(job.device, job.viewport, job.input_size, job.output_size);
			}
		}
#endif
		job.state.store(success ? SUCCEEDED : FAILED);
	}
};

static SRPreparation *sr_job = nullptr;
static bool sr_attempted = false;
static int dlss_contexts = 0;
static void poll_sr_preparation(bool p_shutdown = false);

// The graph usage in upscale() and the state announced to Streamline in _upscale_internal() must agree,
// or Streamline issues its barriers from a state the resource is not in.
static bool dlss_output_is_storage(RID p_output) {
	return p_output.is_valid() && (RD::get_singleton()->texture_get_format(p_output).usage_bits & RD::TEXTURE_USAGE_STORAGE_BIT);
}

namespace RendererRD {
class DLSSContextInner;

// A texture's format and native handles, resolved on the render thread. The DLSS callback may run on another
// thread after the render thread has moved on, so it must not look anything up through RenderingDevice.
struct DLSSResolvedTexture {
	bool valid = false;
	uint32_t width = 0;
	uint32_t height = 0;
	uint32_t array_layers = 0;
	uint32_t mipmaps = 0;
	uint64_t image = 0;
	uint64_t view = 0;
	uint64_t memory = 0;
	uint64_t format = 0;
	uint64_t usage = 0;
};

// Everything one recorded DLSS callback uses that the render thread may change before it runs: the frame's
// parameters, its Streamline token, the textures. Owned by the callback, which frees it.
struct DLSSCallbackPayload {
	DLSSContextInner *context = nullptr;
	uint64_t frame_number = 0;
	uint32_t frame_delay = 0;
	DLSSEffect *effect = nullptr;
	DLSSContext::Parameters params;
	bool drives_frame_generation = false; // DLSSEffect::drive_frame_generation()'s answer. params.dlss_g is false without it.
	bool warmup = false;
	bool configured = false;
	bool finish_setup = false;
	SRPreparation *preparation = nullptr;
	sl::FrameToken *frame_token = nullptr;
	bool output_storage = false;
	DLSSResolvedTexture color;
	DLSSResolvedTexture output;
	DLSSResolvedTexture depth;
	DLSSResolvedTexture velocity;
	DLSSResolvedTexture rr_diffuse_albedo;
	DLSSResolvedTexture rr_specular_albedo;
	DLSSResolvedTexture rr_normal_roughness;
	DLSSResolvedTexture rr_specular_hit_dist;
	DLSSResolvedTexture rr_specular_motion_vectors;
	DLSSResolvedTexture rr_color_before_transparency;
	DLSSResolvedTexture rr_transparency_layer;
	DLSSResolvedTexture rr_velocity; // Ray Reconstruction's own motion vectors, when it gets others than DLSS-G.
	DLSSResolvedTexture rr_responsivity; // Ray Reconstruction's responsivity mask, D3D12 only.
	// The compositor sets the HUD-less color and UI alpha after the 3D pass: they are captured when the frame's
	// recording ends, or by the callback itself if the graph is replayed earlier (a flush).
	bool hudless_final = false;
	DLSSResolvedTexture hudless;
	DLSSResolvedTexture ui_alpha;
};
} // namespace RendererRD

static RendererRD::DLSSResolvedTexture dlss_resolve_texture(RID p_texture) {
	RendererRD::DLSSResolvedTexture resolved;
	if (!p_texture.is_valid()) {
		return resolved;
	}
	RenderingDevice *rd = RD::get_singleton();
	const RD::TextureFormat texture_format = rd->texture_get_format(p_texture);
	resolved.valid = true;
	resolved.width = texture_format.width;
	resolved.height = texture_format.height;
	resolved.array_layers = texture_format.array_layers;
	resolved.mipmaps = texture_format.mipmaps;
	resolved.image = rd->get_driver_resource(RD::DriverResource::DRIVER_RESOURCE_TEXTURE, p_texture);
	resolved.view = rd->get_driver_resource(RD::DriverResource::DRIVER_RESOURCE_TEXTURE_VIEW, p_texture);
	resolved.memory = rd->get_driver_resource(RD::DriverResource::DRIVER_RESOURCE_TEXTURE_DEVICE_MEMORY, p_texture);
	resolved.format = rd->get_driver_resource(RD::DriverResource::DRIVER_RESOURCE_TEXTURE_DATA_FORMAT, p_texture);
	resolved.usage = rd->get_driver_resource(RD::DriverResource::DRIVER_RESOURCE_TEXTURE_USAGE_FLAGS, p_texture);
	return resolved;
}

// The DLSS callbacks recorded in the frame being recorded, waiting for its HUD-less capture. Render thread only.
static LocalVector<RendererRD::DLSSCallbackPayload *> dlss_pending_payloads;

static void dlss_capture_hudless(RendererRD::DLSSCallbackPayload *p_payload) {
	p_payload->hudless = dlss_resolve_texture(frame_generation_hudless);
	p_payload->ui_alpha = dlss_resolve_texture(frame_generation_ui_alpha);
	p_payload->hudless_final = true;
}

void RendererRD::DLSSEffect::finalize_frame_callbacks() {
	StreamlineContext &sl_ctx = StreamlineContext::get();
	if (!sl_ctx.sr_view_seen) {
		// A hidden view or a view that stopped drawing 3D cannot finish setup.
		// The worker still owns its queue and must drain normally.
		sl_ctx.cancel_sr_wait(sl_ctx.sr_pending_target);
	}
	sl_ctx.sr_view_seen = false;
	poll_sr_preparation();
	for (DLSSCallbackPayload *payload : dlss_pending_payloads) {
		dlss_capture_hudless(payload);
	}
	dlss_pending_payloads.clear();
}
static constexpr float DLSS_OPTIMAL_MODE_MAX_DISTANCE = 1000000.0f;
namespace RendererRD {
class DLSSContextInner : public DLSSContext {
public:
	sl::ViewportHandle viewport;
	Size2i input_size;
	bool mode_deferred = false;

	void resolve_mode() {
		MutexLock lock(StreamlineContext::get().configuration_mutex);
		currentDlssOptions.mode = find_optimal_mode(currentDlssOptions.outputWidth, currentDlssOptions.outputHeight, input_size.x, input_size.y, currentOptimalSettings);
		mode_deferred = false;
	}

	sl::Constants constants;
	sl::DLSSOptions currentDlssOptions;
	sl::DLSSOptimalSettings currentOptimalSettings;
	sl::DLSSDOptions currentDlssDOptions; // DLSS Ray Reconstruction options
	uint64_t sr_last_frame = UINT64_MAX; // Set on successful preparation, then owned by replay until the context is drained.
	bool evaluated = false; // Since the context was made; evaluated_rr: whether the last evaluation was Ray Reconstruction's.
	bool evaluated_rr = false;
	bool history_lost = false; // A frame was not evaluated (an error): the next one starts again.
	bool hudless_tagged = false; // kBufferTypeHUDLessColor currently tagged on this viewport.
	bool specular_motion_vectors_tagged = false; // kBufferTypeSpecularMotionVectors, in place of kBufferTypeSpecularHitDistance.

	DLSSContextInner();
	virtual ~DLSSContextInner();

	sl::DLSSMode find_optimal_mode(uint32_t outputWidth, uint32_t outputHeight, uint32_t desiredWidth, uint32_t desiredHeight, sl::DLSSOptimalSettings &out_optimalSettings, bool use_dlss_rr = false) {
		// For DLSS-RR, use the DLSS-D API; for regular DLSS, use the standard DLSS API
		if (use_dlss_rr) {
			if (StreamlineContext::get().slDLSSDGetOptimalSettings == nullptr) {
				return sl::DLSSMode::eOff;
			}
		} else {
			if (StreamlineContext::get().slDLSSGetOptimalSettings == nullptr) {
				return sl::DLSSMode::eOff;
			}
		}

		sl::DLSSMode modes[] = { sl::DLSSMode::eDLAA, sl::DLSSMode::eMaxQuality, sl::DLSSMode::eBalanced, sl::DLSSMode::eMaxPerformance, sl::DLSSMode::eUltraPerformance };
		sl::DLSSOptimalSettings settings[sizeof(modes) / sizeof(modes[0])];
		bool validSettings[sizeof(modes) / sizeof(modes[0])];
		Vector2 distance[sizeof(modes) / sizeof(modes[0])];
		memset(validSettings, 0, sizeof(validSettings));

		for (size_t i = 0; i < sizeof(modes) / sizeof(modes[0]); i++) {
			sl::Result result;

			if (use_dlss_rr) {
				sl::DLSSDOptions dlssDOptions = {};
				dlssDOptions.outputWidth = outputWidth;
				dlssDOptions.outputHeight = outputHeight;
				dlssDOptions.mode = modes[i];
				sl::DLSSDOptimalSettings dlssDSettings;
				result = StreamlineContext::get().slDLSSDGetOptimalSettings(dlssDOptions, dlssDSettings);
				if (result == sl::Result::eOk) {
					// Copy to common settings struct
					settings[i].optimalRenderWidth = dlssDSettings.optimalRenderWidth;
					settings[i].optimalRenderHeight = dlssDSettings.optimalRenderHeight;
					settings[i].optimalSharpness = dlssDSettings.optimalSharpness;
					settings[i].renderWidthMin = dlssDSettings.renderWidthMin;
					settings[i].renderHeightMin = dlssDSettings.renderHeightMin;
					settings[i].renderWidthMax = dlssDSettings.renderWidthMax;
					settings[i].renderHeightMax = dlssDSettings.renderHeightMax;
				}
			} else {
				sl::DLSSOptions dlssOptions = {};
				dlssOptions.outputWidth = outputWidth;
				dlssOptions.outputHeight = outputHeight;
				dlssOptions.mode = modes[i];
				result = StreamlineContext::get().slDLSSGetOptimalSettings(dlssOptions, settings[i]);
			}

			if (result != sl::Result::eOk) {
				continue;
			}

			sl::DLSSOptimalSettings &optimalSettings = settings[i];
			if (desiredWidth >= optimalSettings.renderWidthMin &&
					desiredWidth <= optimalSettings.renderWidthMax &&
					desiredHeight >= optimalSettings.renderHeightMin &&
					desiredHeight <= optimalSettings.renderHeightMax) {
				validSettings[i] = true;
				distance[i] = Vector2(fabsf((float)optimalSettings.optimalRenderWidth - (float)desiredWidth), fabsf((float)optimalSettings.optimalRenderHeight - (float)desiredHeight));
			}
		}

		// now select the closest match
		Vector2 closestDistance(DLSS_OPTIMAL_MODE_MAX_DISTANCE, DLSS_OPTIMAL_MODE_MAX_DISTANCE);
		int closestDistanceMatch = -1;
		for (size_t i = 0; i < sizeof(modes) / sizeof(modes[0]); i++) {
			if (validSettings[i]) {
				if (distance[i].length_squared() < closestDistance.length_squared()) {
					closestDistanceMatch = i;
					closestDistance = distance[i];
				}
			}
		}

		if (closestDistanceMatch != -1) {
			out_optimalSettings = settings[closestDistanceMatch];
			return modes[closestDistanceMatch];
		}

		ERR_FAIL_V_MSG(sl::DLSSMode::eOff, "Couldn't find an appropriate DLSS mode.");
	}
}; // end class
}; // end namespace RendererRD

static Vector<unsigned int> g_dlss_freeViewportIndices;
static unsigned int g_dlss_viewportIndex = 1;

// Render thread only, never passed to the worker. Null once the preparing view has been retired.
static RendererRD::DLSSContextInner *sr_job_owner = nullptr;

// Waiting for replay only covers submitted frames. A callback still in the
// current graph holds a pointer to both the context and the preparation.
static void drain_sr_recording(SRPreparation &p_job) {
	if (p_job.state.load() == SRPreparation::RECORDING) {
		RD::get_singleton()->_flush_and_stall_for_all_frames();
	}
}

// Only teardown joins an unfinished worker. A retired context keeps its
// viewport number reserved until allocation and the private GPU fence end.
static void poll_sr_preparation(bool p_shutdown) {
	if (!sr_job) {
		return;
	}
	StreamlineContext &sl_ctx = StreamlineContext::get();
	SRPreparation &job = *sr_job;
	SRPreparation::State state = job.state.load();
	if (p_shutdown) {
		RD::get_singleton()->wait_for_frame_threads();
		drain_sr_recording(job);
	} else if (state == SRPreparation::RECORDING || state == SRPreparation::ALLOCATING) {
		return;
	} else if (state == SRPreparation::QUEUED && sr_job_owner) {
		job.state.store(SRPreparation::ALLOCATING);
		print_verbose("DLSS SR: preparing resources on a worker.");
		job.worker.start(SRPreparation::allocate, &job);
		if (job.worker.is_started()) {
			return;
		}
		job.state.store(SRPreparation::FAILED);
	}

	if (job.worker.is_started()) {
		job.worker.wait_to_finish();
	}
	if (!sr_job_owner) {
		job.state.store(SRPreparation::CANCELLED);
	}
	state = job.state.load();
	// On shutdown a surviving context still owns its viewport and will free it.
	if (state == SRPreparation::SUCCEEDED) {
		// No evaluation can have been recorded yet. The first one may already be RR.
		sr_job_owner->sr_last_frame = RSG::rasterizer->get_frame_number();
		print_verbose("DLSS SR: resources ready for evaluation.");
	} else if (!sr_job_owner || !p_shutdown) {
		// A failed allocation may have created part of the feature. Let the
		// unmodified first evaluation retry lazily on a clean viewport.
		MutexLock lock(sl_ctx.configuration_mutex);
		if (sl_ctx.slFreeResources) {
			sl_ctx.slFreeResources(sl::kFeatureDLSS, job.viewport);
		}
		if (state == SRPreparation::CANCELLED) {
			print_verbose("DLSS SR: retired the cancelled preparation.");
			g_dlss_freeViewportIndices.push_back((uint32_t)job.viewport);
		} else {
			WARN_PRINT("DLSS SR setup failed. Falling back to allocation at first evaluation.");
		}
	}
	sl_ctx.sr_allocating = false;
	memdelete(sr_job);
	sr_job = nullptr;
	sr_job_owner = nullptr;
}

DLSSEffect::~DLSSEffect() {
	poll_sr_preparation(true);
	StreamlineContext &sl_ctx = StreamlineContext::get();
	sl_ctx.sr_pending_target = RID();
	sl_ctx.sr_initializing.store(false);
}

DLSSContextInner::~DLSSContextInner() {
	// Order matters: flush, null every resource tag, then free. The viewport index is reused by
	// the next context, and Streamline caches driver data per native resource.
	StreamlineContext &sl_ctx = StreamlineContext::get();

	// Frames already handed to the replay thread run their callbacks (which may enable DLSS-G) first.
	RD::get_singleton()->wait_for_frame_threads();
	--dlss_contexts;
	if (frame_generation_view == this) {
		frame_generation_view = nullptr;
	}
	if (sr_job_owner == this) {
		// This view has never evaluated or tagged any frame resource. Drop
		// the view now and return its ID only after the worker drains.
		drain_sr_recording(*sr_job);
		sr_job_owner = nullptr;
		return;
	}
	if (mode_deferred) {
		g_dlss_freeViewportIndices.push_back((uint32_t)viewport);
		return;
	}

	// DLSS-G must be off before the buffers it reads are recreated; nothing else turns it off
	// once this context is gone.
	if (sl_ctx.dlssg_viewport == viewport) {
		sl_ctx.dlssg_disable();
	}

	if (sl_ctx.slFreeResources != nullptr || sl_ctx.slSetTag != nullptr) {
		// slFreeResources requires command lists with a pending evaluation to be flushed first.
		// Contexts are only destroyed when the render buffers are reconfigured.
		RD::get_singleton()->_flush_and_stall_for_all_frames();
	}

	MutexLock config_lock(sl_ctx.configuration_mutex);
	if (sl_ctx.slSetTag != nullptr) {
		// eValidUntilPresent tags must be nulled before their resources are destroyed, so Streamline
		// releases its references. Untagging a type that was never tagged is a no-op.
		const sl::BufferType tagged_types[] = {
			sl::kBufferTypeScalingInputColor,
			sl::kBufferTypeScalingOutputColor,
			sl::kBufferTypeDepth,
			sl::kBufferTypeMotionVectors,
			sl::kBufferTypeAlbedo,
			sl::kBufferTypeSpecularAlbedo,
			sl::kBufferTypeNormalRoughness,
			sl::kBufferTypeSpecularHitDistance,
			sl::kBufferTypeSpecularMotionVectors,
			sl::kBufferTypeColorBeforeTransparency,
			sl::kBufferTypeTransparencyLayer,
			sl::kBufferTypeHUDLessColor,
			DLSS_BUFFER_TYPE_UI_ALPHA,
		};
		constexpr uint32_t tagged_count = sizeof(tagged_types) / sizeof(tagged_types[0]);
		sl::ResourceTag null_tags[tagged_count];
		for (uint32_t i = 0; i < tagged_count; i++) {
			null_tags[i] = sl::ResourceTag(nullptr, tagged_types[i], sl::ResourceLifecycle::eValidUntilPresent);
		}
		sl::Result result = sl_ctx.slSetTag(viewport, null_tags, tagged_count, nullptr);
		if (result != sl::Result::eOk) {
			WARN_PRINT("Streamline: failed to release resource tags on context destruction: " + String(StreamlineContext::result_to_string(result)));
		}
	}

	if (sl_ctx.slFreeResources != nullptr) {
		// DLSS-RR allocates under its own feature id. DLSS-G is not freed here: DLSSGMode::eOff
		// releases its resources, and slFreeResources(kFeatureDLSS_G) is only for eRetainResourcesWhenOff.
		if (rr_used) {
			sl_ctx.slFreeResources(sl::kFeatureDLSS_RR, viewport);
		}

		// NIS requires slFreeResources once its tagged resources are destroyed.
		if (sharpening_used) {
			sl_ctx.slFreeResources(sl::kFeatureNIS, viewport);
		}

		sl_ctx.slFreeResources(sl::kFeatureDLSS, viewport);
	}

	g_dlss_freeViewportIndices.push_back((unsigned int)viewport);
}

DLSSContextInner::DLSSContextInner() {
	++dlss_contexts;
	if (g_dlss_freeViewportIndices.size() == 0) {
		g_dlss_freeViewportIndices.push_back(g_dlss_viewportIndex++);
	}
	viewport = g_dlss_freeViewportIndices[g_dlss_freeViewportIndices.size() - 1];
	g_dlss_freeViewportIndices.remove_at(g_dlss_freeViewportIndices.size() - 1);
}

DLSSContext *DLSSEffect::create_context(Size2i p_internal_size, Size2i p_target_size) {
	DLSSContextInner *context = memnew(RendererRD::DLSSContextInner);

	context->input_size = p_internal_size;
	context->currentDlssOptions.outputWidth = p_target_size.width;
	context->currentDlssOptions.outputHeight = p_target_size.height;
	context->mode_deferred = sr_job != nullptr;
	if (!context->mode_deferred) {
		context->resolve_mode();
	}

	context->is_d3d12 = (RD::get_singleton()->get_device_api_name().to_lower() == "d3d12");

	return context;
}

static sl::float4x4 sl_make_identity_matrix() {
	sl::float4x4 ret;
	ret.setRow(0, sl::float4(1.0f, 0.0f, 0.0f, 0.0f));
	ret.setRow(1, sl::float4(0.0f, 1.0f, 0.0f, 0.0f));
	ret.setRow(2, sl::float4(0.0f, 0.0f, 1.0f, 0.0f));
	ret.setRow(3, sl::float4(0.0f, 0.0f, 0.0f, 1.0f));
	return ret;
}

// Streamline applies its matrices to row vectors (p' = p * M), Godot's Projection to column vectors:
// row i of the sl::float4x4 is column i of the Projection.
static sl::float4x4 sl_convert_matrix(const Projection &mtx) {
	sl::float4x4 ret;
	for (int i = 0; i < 4; i++) {
		ret.setRow(i, sl::float4(mtx.columns[i].x, mtx.columns[i].y, mtx.columns[i].z, mtx.columns[i].w));
	}
	return ret;
}

static sl::float3 sl_convert_vector(const Vector3 &vec) {
	return sl::float3(vec.x, vec.y, vec.z);
}

void DLSSEffect::upscale(const DLSSContext::Parameters &p_params) {
	DLSSContextInner *context = (DLSSContextInner *)p_params.context;

	// Asked before the warmup: the main window's view keeps its place while a change of quality makes its context again.
	const bool drives_frame_generation = drive_frame_generation(context, p_params.dlss_g, p_params.on_main_window);

	// No evaluation can overlap the private allocation. Keep the signal
	// with the preparing view even if it gets a new context on resize.
	StreamlineContext &sl_ctx = StreamlineContext::get();
	const bool owns_setup = p_params.on_main_window && sl_ctx.sr_pending_target.is_valid() && sl_ctx.sr_pending_target == p_params.render_target;
	if (owns_setup) {
		sl_ctx.sr_view_seen = true;
	}
	poll_sr_preparation();
	if (sr_job) {
		return;
	}
	if (context->mode_deferred) {
		context->resolve_mode();
	}

	bool warmup = false;
	if (context->delay > 0) {
		--context->delay;
#if defined(D3D12_ENABLED) && defined(THREADS_ENABLED)
		warmup = !sr_attempted && dlss_contexts == 1 && sl_ctx.is_game && context->is_d3d12 &&
				p_params.on_main_window && !p_params.dlss_rr && !p_params.dlss_g && !sl_ctx.dlssg_loaded &&
				!sl_ctx.reflex_is_running() && !FSRFrameGenerationD3D12::is_requested() &&
				sl_ctx.slDLSSSetOptions && sl_ctx.slAllocateResources && sl_ctx.slFreeResources &&
				sl_ctx.slSetConstants && sl_ctx.slSetTag && sl_ctx.streamline_capabilities.dlss_available &&
				context->currentDlssOptions.mode != sl::DLSSMode::eOff;
#endif
		if (!warmup || context->delay == 0) {
			return;
		}
	}

	// If DLSS is not loaded, escape early
	if (StreamlineContext::get().slDLSSSetOptions == nullptr) {
		return;
	}

	// Begin frame if needed.
	if (sl_frame_token() == nullptr) {
		StreamlineContext::get().get_new_frame_token();
	}

	if (p_params.dlss_rr) {
		context->rr_used = true;
		keep_ray_reconstruction(context);
	} else if (context->rr_used && RSG::rasterizer->get_frame_number() - context->rr_last_frame > RD::get_singleton()->get_frame_delay() &&
			OS::get_singleton()->get_ticks_usec() - context->rr_last_usec > DLSS_RR_UNUSED_USEC) {
		// The GPU finished the last frame that evaluated it: no flush. In a driver callback, as slFreeResources() is not thread safe.
		context->rr_used = false;
		const uintptr_t viewport = (uint32_t)context->viewport;
		RD::get_singleton()->driver_callback_add((RDD::DriverCallback)DLSSEffect::_free_ray_reconstruction_graph_callback, (void *)viewport, VectorView<RD::CallbackResource>());
	}
	context->sharpening_used = context->sharpening_used || (StreamlineContext::get().dlss_sharpening && p_params.sharpness > 0.0f);
	context->last_effect = this;

	// The compositor's HUD-less capture, later in this frame, follows the request of the view that drives frame generation.
	if (drives_frame_generation && !warmup) {
		frame_generation_dlssg_requested = p_params.dlss_g && dlssg_is_provider();
	}

	DLSSCallbackPayload *payload = memnew(DLSSCallbackPayload);
	payload->frame_number = RSG::rasterizer->get_frame_number();
	payload->frame_delay = RD::get_singleton()->get_frame_delay();
	payload->context = context;
	payload->effect = this;
	payload->params = p_params;
	payload->params.dlss_g = p_params.dlss_g && drives_frame_generation;
	payload->drives_frame_generation = drives_frame_generation;
	payload->frame_token = sl_frame_token();
	if (warmup) {
		// Options and constants use the real replay token. No image is read
		// or written here. The worker never receives the token or the view.
		payload->hudless_final = true;
		payload->warmup = true;
		if (context->delay == 1) {
			sr_attempted = true;
			sr_job = memnew(SRPreparation);
			sr_job_owner = context;
			sr_job->device = (void *)RD::get_singleton()->get_driver_resource(RD::DRIVER_RESOURCE_LOGICAL_DEVICE);
			sr_job->viewport = context->viewport;
			sr_job->input_size = context->input_size;
			sr_job->output_size = Size2i(context->currentDlssOptions.outputWidth, context->currentDlssOptions.outputHeight);
			payload->preparation = sr_job;
			sl_ctx.sr_pending_target = p_params.render_target;
			sl_ctx.sr_view_seen = true;
			sl_ctx.sr_allocating = true;
			sl_ctx.sr_initializing.store(true);
		}
		RD::get_singleton()->driver_callback_add((RDD::DriverCallback)DLSSEffect::_upscale_internal_graph_callback, payload, VectorView<RD::CallbackResource>());
		return;
	}
	payload->finish_setup = owns_setup;
	if (owns_setup) {
		sl_ctx.sr_pending_target = RID();
	}
	payload->output_storage = dlss_output_is_storage(p_params.output);
	payload->color = dlss_resolve_texture(p_params.color);
	payload->output = dlss_resolve_texture(p_params.output);
	payload->depth = dlss_resolve_texture(p_params.depth);
	payload->velocity = dlss_resolve_texture(p_params.velocity);
	if (p_params.dlss_rr) {
		payload->rr_diffuse_albedo = dlss_resolve_texture(p_params.dlss_rr_diffuse_albedo);
		payload->rr_specular_albedo = dlss_resolve_texture(p_params.dlss_rr_specular_albedo);
		payload->rr_normal_roughness = dlss_resolve_texture(p_params.dlss_rr_normal_roughness);
		// The specular motion vectors when given, else the hit distance: Streamline's ProgrammingGuideDLSS_RR.md, 4.1.8-4.1.9,
		// the hit distance is "Only needed if Specular Motion Vectors are not provided", and the guide never gives both.
		if (p_params.dlss_rr_specular_motion_vectors.is_valid()) {
			payload->rr_specular_motion_vectors = dlss_resolve_texture(p_params.dlss_rr_specular_motion_vectors);
		} else {
			payload->rr_specular_hit_dist = dlss_resolve_texture(p_params.dlss_rr_specular_hit_dist);
		}
		if (p_params.dlss_rr_color_before_transparency.is_valid()) {
			payload->rr_color_before_transparency = dlss_resolve_texture(p_params.dlss_rr_color_before_transparency);
		}
		if (p_params.dlss_rr_velocity.is_valid()) {
			payload->rr_velocity = dlss_resolve_texture(p_params.dlss_rr_velocity);
		}
		if (p_params.dlss_rr_responsivity.is_valid()) {
			payload->rr_responsivity = dlss_resolve_texture(p_params.dlss_rr_responsivity);
		}
		if (p_params.dlss_rr_transparency_layer.is_valid()) {
			payload->rr_transparency_layer = dlss_resolve_texture(p_params.dlss_rr_transparency_layer);
		}
	}
	dlss_pending_payloads.push_back(payload);

	// Inject DLSS into the render graph
	RD::CallbackResource res[12]; // Color, output, depth, motion, the five DLSS-RR guides, its motion vectors, responsivity and the transparency layer.
	int num_resources = 0;
	res[num_resources++].rid = p_params.color;
	res[num_resources++].rid = p_params.output;
	res[num_resources++].rid = p_params.depth;
	res[num_resources++].rid = p_params.velocity;

	// Add DLSS-RR buffers if provided
	if (p_params.dlss_rr) {
		if (p_params.dlss_rr_diffuse_albedo.is_valid()) {
			res[num_resources++].rid = p_params.dlss_rr_diffuse_albedo;
		}
		if (p_params.dlss_rr_specular_albedo.is_valid()) {
			res[num_resources++].rid = p_params.dlss_rr_specular_albedo;
		}
		if (p_params.dlss_rr_normal_roughness.is_valid()) {
			res[num_resources++].rid = p_params.dlss_rr_normal_roughness;
		}
		if (p_params.dlss_rr_specular_motion_vectors.is_valid()) {
			res[num_resources++].rid = p_params.dlss_rr_specular_motion_vectors;
		} else if (p_params.dlss_rr_specular_hit_dist.is_valid()) {
			res[num_resources++].rid = p_params.dlss_rr_specular_hit_dist;
		}
		if (p_params.dlss_rr_color_before_transparency.is_valid()) {
			res[num_resources++].rid = p_params.dlss_rr_color_before_transparency;
		}
		if (p_params.dlss_rr_velocity.is_valid()) {
			res[num_resources++].rid = p_params.dlss_rr_velocity;
		}
		if (p_params.dlss_rr_responsivity.is_valid()) {
			res[num_resources++].rid = p_params.dlss_rr_responsivity;
		}
		if (p_params.dlss_rr_transparency_layer.is_valid()) {
			res[num_resources++].rid = p_params.dlss_rr_transparency_layer;
		}
	}

	for (int i = 0; i < num_resources; i++) {
		res[i].usage = RD::CALLBACK_RESOURCE_USAGE_TEXTURE_SAMPLE;
	}
	// The callback writes the output: it must be declared as written, or the render graph may
	// run the passes that read it before the callback.
	if (payload->output_storage) {
		res[1].usage = RD::CALLBACK_RESOURCE_USAGE_STORAGE_IMAGE_READ_WRITE; // res[1] is p_params.output.
	}
	if (p_params.context->is_d3d12) {
		// GENERAL is a write usage for the graph: the output stays ordered before its readers.
		for (int i = 0; i < num_resources; i++) {
			res[i].usage = RD::CALLBACK_RESOURCE_USAGE_GENERAL;
		}
	}
	RD::get_singleton()->driver_callback_add((RDD::DriverCallback)DLSSEffect::_upscale_internal_graph_callback, payload, VectorView<RD::CallbackResource>(res, num_resources));
}

void DLSSEffect::keep_ray_reconstruction(DLSSContext *p_context) {
	p_context->rr_last_frame = RSG::rasterizer->get_frame_number();
	p_context->rr_last_usec = OS::get_singleton()->get_ticks_usec();
}

void DLSSEffect::_free_ray_reconstruction_graph_callback(RenderingDeviceDriver *p_driver, RDD::CommandBufferID p_command_buffer, void *p_userdata) {
	StreamlineContext &sl_ctx = StreamlineContext::get();
	if (sl_ctx.slFreeResources == nullptr) {
		return;
	}
	const sl::ViewportHandle viewport((uint32_t)(uintptr_t)p_userdata);
	MutexLock config_lock(sl_ctx.configuration_mutex);
	if (sl_ctx.slSetTag != nullptr) {
		// The buffers only Ray Reconstruction reads, freed when path tracing went off.
		const sl::BufferType tagged_types[] = {
			sl::kBufferTypeAlbedo,
			sl::kBufferTypeSpecularAlbedo,
			sl::kBufferTypeNormalRoughness,
			sl::kBufferTypeSpecularHitDistance,
			sl::kBufferTypeSpecularMotionVectors,
			sl::kBufferTypeColorBeforeTransparency,
			sl::kBufferTypeTransparencyLayer,
		};
		constexpr uint32_t tagged_count = sizeof(tagged_types) / sizeof(tagged_types[0]);
		sl::ResourceTag null_tags[tagged_count];
		for (uint32_t i = 0; i < tagged_count; i++) {
			null_tags[i] = sl::ResourceTag(nullptr, tagged_types[i], sl::ResourceLifecycle::eValidUntilPresent);
		}
		const sl::Result result = sl_ctx.slSetTag(viewport, null_tags, tagged_count, nullptr);
		if (result != sl::Result::eOk) {
			WARN_PRINT("Streamline: failed to release the Ray Reconstruction resource tags: " + String(StreamlineContext::result_to_string(result)));
		}
	}
	const sl::Result result = sl_ctx.slFreeResources(sl::kFeatureDLSS_RR, viewport);
	if (result != sl::Result::eOk) {
		WARN_PRINT("Streamline: failed to free Ray Reconstruction: " + String(StreamlineContext::result_to_string(result)));
		return;
	}
	print_verbose("DLSS RR: unused, its memory was freed.");
}

void DLSSEffect::pause_frame_generation(DLSSContext *p_context) {
	// In a driver callback, as DLSS-G's other options: after those of the frames recorded before.
	const uintptr_t viewport = (uint32_t)((DLSSContextInner *)p_context)->viewport;
	RD::get_singleton()->driver_callback_add((RDD::DriverCallback)DLSSEffect::_pause_frame_generation_graph_callback, (void *)viewport, VectorView<RD::CallbackResource>());
}

void DLSSEffect::_pause_frame_generation_graph_callback(RenderingDeviceDriver *p_driver, RDD::CommandBufferID p_command_buffer, void *p_userdata) {
	StreamlineContext &sl_ctx = StreamlineContext::get();
	if (sl_ctx.slDLSSGSetOptions == nullptr || !sl_ctx.dlssg_loaded || sl_ctx.dlssg_paused || (uint32_t)sl_ctx.dlssg_viewport != (uint32_t)(uintptr_t)p_userdata) {
		return;
	}
	// DLSS-G guide, section 6.4: off while no game frame is rendered, its resources kept for a short pause.
	sl::DLSSGOptions options{};
	options.mode = sl::DLSSGMode::eOff;
	options.flags = sl::DLSSGFlags::eRetainResourcesWhenOff;
	sl::Result result = sl_ctx.slDLSSGSetOptions(sl_ctx.dlssg_viewport, options);
	ERR_FAIL_COND_MSG(result != sl::Result::eOk, "Failed to call streamline slDLSSGSetOptions. Result: " + String(StreamlineContext::result_to_string(result)));
	sl_ctx.dlssg_paused = true;
}

void DLSSEffect::_upscale_internal(RDD::CommandBufferID cmdid, DLSSCallbackPayload &p_payload) {
	const DLSSContext::Parameters &p_params = p_payload.params;
	DLSSContextInner *context = p_payload.context;

	// Lost until this frame's evaluation succeeds, whichever call below fails first: the next evaluation then starts again.
	const bool history_lost = context->history_lost;
	context->history_lost = true;

	void *nativeCmdlist = RD::get_singleton()->get_device_driver()->command_buffer_get_native_handle(cmdid);

	// Helper function for tagging resources, resolved when the callback was recorded.
	auto assignResource = [context](sl::Resource *resources, sl::ResourceTag *resourceTags, int &numResources, const DLSSResolvedTexture &p_texture, sl::BufferType bufferType, sl::ResourceLifecycle lifecycle, bool p_storage = false) {
		if (!p_texture.valid) {
			return;
		}

		// The state the render graph put the resource in: with eDisableCLStateTracking, Streamline
		// issues its barriers from this.
		uint64_t texture_state = p_storage ? DLSS_VK_IMAGE_LAYOUT_GENERAL : DLSS_VK_IMAGE_LAYOUT_SHADER_READ_ONLY;
		if (context->is_d3d12) {
			texture_state = DLSS_D3D12_RESOURCE_STATE_COMMON;
		}
		auto &destinationResource = resources[numResources];
		if (context->is_d3d12) {
			destinationResource = sl::Resource(sl::ResourceType::eTex2d,
					(void *)p_texture.view, texture_state);
		} else {
			destinationResource = sl::Resource(sl::ResourceType::eTex2d,
					(void *)p_texture.image, (void *)p_texture.memory, (void *)p_texture.view, texture_state);
		}
		destinationResource.width = p_texture.width;
		destinationResource.height = p_texture.height;
		destinationResource.nativeFormat = p_texture.format;
		destinationResource.arrayLayers = p_texture.array_layers;
		destinationResource.flags = 0;
		destinationResource.mipLevels = p_texture.mipmaps;
		destinationResource.usage = p_texture.usage;

		resourceTags[numResources] = sl::ResourceTag(resources + numResources, bufferType, lifecycle, nullptr);
		++numResources;
	};

	// Set DLSS or DLSS-RR options depending on mode
	bool use_dlss_rr = p_params.dlss_rr && StreamlineContext::get().slDLSSDSetOptions != nullptr && StreamlineContext::get().streamline_capabilities.dlss_rr_available;
	if (p_params.dlss_rr && !use_dlss_rr) {
		WARN_PRINT_ONCE("DLSS Ray Reconstruction is not supported by Streamline on this device; falling back to DLSS without denoising.");
	}

	if (use_dlss_rr) {
		// Set DLSS-RR (Ray Reconstruction) options
		context->currentDlssDOptions.mode = context->currentDlssOptions.mode;
		context->currentDlssDOptions.outputWidth = context->currentDlssOptions.outputWidth;
		context->currentDlssDOptions.outputHeight = context->currentDlssOptions.outputHeight;
		context->currentDlssDOptions.colorBuffersHDR = sl::Boolean::eTrue;
		context->currentDlssDOptions.alphaUpscalingEnabled = p_params.alpha_upscaling ? sl::Boolean::eTrue : sl::Boolean::eFalse;
		context->currentDlssDOptions.normalRoughnessMode = sl::DLSSDNormalRoughnessMode::ePacked; // Normal XYZ + Roughness W

		// Set world-to-camera and camera-to-world matrices for DLSS-RR
		// worldToCameraView = view matrix (world-to-camera transformation)
		// cameraViewToWorld = inverse view matrix (camera-to-world transformation)
		Transform3D view_matrix = p_params.cam_transform.affine_inverse();
		context->currentDlssDOptions.worldToCameraView = sl_convert_matrix(Projection(view_matrix)); //
		context->currentDlssDOptions.cameraViewToWorld = sl_convert_matrix(Projection(view_matrix).inverse());
		char dlssPreset = p_params.preset;
		if (dlssPreset == '?') {
			dlssPreset = StreamlineContext::get().dlss_rr_default_preset;
		}

		if (dlssPreset == '?') {
			context->currentDlssDOptions.dlaaPreset = sl::DLSSDPreset::eDefault;
			context->currentDlssDOptions.qualityPreset = sl::DLSSDPreset::eDefault;
			context->currentDlssDOptions.balancedPreset = sl::DLSSDPreset::eDefault;
			context->currentDlssDOptions.performancePreset = sl::DLSSDPreset::eDefault;
			context->currentDlssDOptions.ultraPerformancePreset = sl::DLSSDPreset::eDefault;
		} else {
			int presetNo = ((int)dlssPreset - (int)'D');
			sl::DLSSDPreset preset = (sl::DLSSDPreset)((int)sl::DLSSDPreset::ePresetD + presetNo);
			context->currentDlssDOptions.dlaaPreset = preset;
			context->currentDlssDOptions.qualityPreset = preset;
			context->currentDlssDOptions.balancedPreset = preset;
			context->currentDlssDOptions.performancePreset = preset;
			context->currentDlssDOptions.ultraPerformancePreset = preset;
		}

		sl::Result result = StreamlineContext::get().slDLSSDSetOptions(context->viewport, context->currentDlssDOptions);
		if (result != sl::Result::eOk) {
			ERR_FAIL_MSG("Failed to call streamline slDLSSDSetOptions. Result: " + String(StreamlineContext::result_to_string(result)));
		}
	} else if (StreamlineContext::get().slDLSSSetOptions != nullptr && StreamlineContext::get().streamline_capabilities.dlss_available) {
		// Set regular DLSS options
		if (p_params.exposure.is_null() || !p_params.exposure.is_valid()) {
			context->currentDlssOptions.useAutoExposure = sl::Boolean::eTrue;
		} else {
			context->currentDlssOptions.useAutoExposure = sl::Boolean::eFalse;
		}

		context->currentDlssOptions.colorBuffersHDR = sl::Boolean::eTrue;
		context->currentDlssOptions.alphaUpscalingEnabled = p_params.alpha_upscaling ? sl::Boolean::eTrue : sl::Boolean::eFalse;
		char dlssPreset = p_params.preset;
		if (dlssPreset == '?') {
			dlssPreset = StreamlineContext::get().dlss_default_preset;
		}

		if (dlssPreset == '?') {
			context->currentDlssOptions.dlaaPreset = sl::DLSSPreset::eDefault;
			context->currentDlssOptions.qualityPreset = sl::DLSSPreset::eDefault;
			context->currentDlssOptions.balancedPreset = sl::DLSSPreset::eDefault;
			context->currentDlssOptions.performancePreset = sl::DLSSPreset::eDefault;
			context->currentDlssOptions.ultraPerformancePreset = sl::DLSSPreset::eDefault;
		} else {
			int presetNo = ((int)dlssPreset - (int)'F');
			sl::DLSSPreset preset = (sl::DLSSPreset)((int)sl::DLSSPreset::ePresetF + presetNo);
			context->currentDlssOptions.dlaaPreset = preset;
			context->currentDlssOptions.qualityPreset = preset;
			context->currentDlssOptions.balancedPreset = preset;
			context->currentDlssOptions.performancePreset = preset;
			context->currentDlssOptions.ultraPerformancePreset = preset;
		}

		sl::Result result = StreamlineContext::get().slDLSSSetOptions(context->viewport, context->currentDlssOptions);
		if (result != sl::Result::eOk) {
			ERR_FAIL_MSG("Failed to call streamline slDLSSSetOptions. Result: " + String(StreamlineContext::result_to_string(result)));
		}
	}

	dlss_callback_lap(DLSS_SECTION_OPTIONS);

	// Set SL Options
	if (StreamlineContext::get().slSetConstants != nullptr) {
		sl::float4x4 mtxIdentity = sl_make_identity_matrix();

		// Streamline's matrices must be in the tagged depth buffer's clip space (reverse-Z, [0,1]).
		// The motion vector decode pass has its own matrix, in [-1,1] (MotionVectorsStore::decode()).
		Projection sl_corr;
		sl_corr.set_depth_correction(false, true, true);
		Projection sl_proj = sl_corr * p_params.cam_projection;
		Projection sl_prev_proj = sl_corr * p_params.prev_cam_projection;
		// Relative camera motion first, see camera_view_delta().
		Projection sl_reproj = sl_prev_proj * Projection(camera_view_delta(p_params.prev_cam_transform, p_params.cam_transform)) * sl_proj.inverse();

		context->constants.cameraViewToClip = sl_convert_matrix(sl_proj); // projection mtx (unjittered)
		context->constants.clipToCameraView = sl_convert_matrix(sl_proj.inverse()); // projection mtx (unjittered, inverted)
		context->constants.clipToLensClip = mtxIdentity; // keep identity unless some lens distortion is applied
		context->constants.clipToPrevClip = sl_convert_matrix(sl_reproj); // reprojection matrix
		context->constants.prevClipToClip = sl_convert_matrix(sl_reproj.inverse()); // inverted reprojection matrix

		// Basis stores its axes as columns: rows[i] is not axis i.
		const Basis &cam_basis = p_params.cam_transform.get_basis();
		context->constants.cameraPos = sl_convert_vector(p_params.cam_transform.get_origin());
		context->constants.cameraFwd = sl_convert_vector(-cam_basis.get_column(2));
		context->constants.cameraUp = sl_convert_vector(cam_basis.get_column(1));
		context->constants.cameraRight = sl_convert_vector(cam_basis.get_column(0));

		context->constants.cameraNear = p_params.z_near;
		context->constants.cameraFar = p_params.z_far;
		context->constants.cameraFOV = Math::deg_to_rad(p_params.fovy);
		context->constants.cameraMotionIncluded = sl::Boolean::eTrue;
		context->constants.cameraAspectRatio = static_cast<float>(context->currentDlssOptions.outputWidth) / static_cast<float>(context->currentDlssOptions.outputHeight);
		context->constants.cameraPinholeOffset = sl::float2(0.0f, 0.0f);
		context->constants.depthInverted = p_params.reverse_depth ? sl::Boolean::eTrue : sl::Boolean::eFalse;
		context->constants.motionVectors3D = sl::Boolean::eFalse;
		context->constants.motionVectorsDilated = sl::Boolean::eFalse;
		context->constants.motionVectorsJittered = sl::Boolean::eFalse;
		context->constants.jitterOffset = sl::float2(p_params.jitter.x, p_params.jitter.y);
		context->constants.mvecScale = sl::float2(1.0f, 1.0f);
		// cameraFOV has no meaning then: Streamline describes none (sl_consts.h), it only stays finite and positive.
		context->constants.orthographicProjection = p_params.cam_projection.is_orthogonal() ? sl::Boolean::eTrue : sl::Boolean::eFalse;
		// Super Resolution and Ray Reconstruction are two features, each with its own history: the one that takes over (path tracing
		// switched on or off, a raster frame while its shaders compile) starts again instead of going on from the last frame it saw
		// (sl::Constants::reset: "previous frame has no connection to the current one").
		const bool feature_changed = context->evaluated && context->evaluated_rr != use_dlss_rr;
		context->constants.reset = p_params.reset_accumulation || feature_changed || history_lost ? sl::Boolean::eTrue : sl::Boolean::eFalse;
		sl::Result result = StreamlineContext::get().slSetConstants(context->constants, *p_payload.frame_token, context->viewport);
		if (result == sl::Result::eErrorDuplicatedConstants) {
			// Each draw normally gets its own token (get_frame_token_for_draw()); should one still be reused,
			// Streamline keeps the first constants, and this draw is upscaled with them.
			WARN_PRINT_ONCE("DLSS viewport drawn more than once per frame token; reusing first constants.");
		} else if (result != sl::Result::eOk) {
			ERR_FAIL_MSG("Failed to call streamline slSetConstants. Result: " + String(StreamlineContext::result_to_string(result)));
		}
	}

	dlss_callback_lap(DLSS_SECTION_CONSTANTS);

	if (p_payload.warmup) {
		p_payload.configured = true;
		return;
	}

	// Tag resources
	if (StreamlineContext::get().slSetTag != nullptr) {
		// Color, output, depth, motion, five DLSS-RR guides, the transparency layer, DLSS-G HUD-less color and UI alpha, and the
		// null tag of the specular guide not given.
		sl::Resource resources[14];
		sl::ResourceTag resourceTags[14];
		int numResources = 0;

		assignResource(resources, resourceTags, numResources, p_payload.color, sl::kBufferTypeScalingInputColor, sl::ResourceLifecycle::eValidUntilPresent);
		assignResource(resources, resourceTags, numResources, p_payload.output, sl::kBufferTypeScalingOutputColor, sl::ResourceLifecycle::eValidUntilPresent, p_payload.output_storage);
		assignResource(resources, resourceTags, numResources, p_payload.depth, sl::kBufferTypeDepth, sl::ResourceLifecycle::eValidUntilPresent);
		assignResource(resources, resourceTags, numResources, p_payload.velocity, sl::kBufferTypeMotionVectors, sl::ResourceLifecycle::eValidUntilPresent);

		// Tag DLSS-RR specific buffers if enabled
		if (use_dlss_rr) {
			// kBufferTypeAlbedo is used for diffuse albedo
			assignResource(resources, resourceTags, numResources, p_payload.rr_diffuse_albedo, sl::kBufferTypeAlbedo, sl::ResourceLifecycle::eValidUntilPresent);
			assignResource(resources, resourceTags, numResources, p_payload.rr_specular_albedo, sl::kBufferTypeSpecularAlbedo, sl::ResourceLifecycle::eValidUntilPresent);
			// kBufferTypeNormalRoughness for packed normal+roughness (XYZ=normal, W=roughness)
			assignResource(resources, resourceTags, numResources, p_payload.rr_normal_roughness, sl::kBufferTypeNormalRoughness, sl::ResourceLifecycle::eValidUntilPresent);
			// One of the two (see where the payload resolves them). When rendering/pathtracing/specular_motion_vectors
			// switches, the other's tag is nulled.
			if (p_payload.rr_specular_motion_vectors.valid) {
				assignResource(resources, resourceTags, numResources, p_payload.rr_specular_motion_vectors, sl::kBufferTypeSpecularMotionVectors, sl::ResourceLifecycle::eValidUntilPresent);
				if (!context->specular_motion_vectors_tagged) {
					resourceTags[numResources++] = sl::ResourceTag(nullptr, sl::kBufferTypeSpecularHitDistance, sl::ResourceLifecycle::eValidUntilPresent);
					context->specular_motion_vectors_tagged = true;
				}
			} else {
				assignResource(resources, resourceTags, numResources, p_payload.rr_specular_hit_dist, sl::kBufferTypeSpecularHitDistance, sl::ResourceLifecycle::eValidUntilPresent);
				if (context->specular_motion_vectors_tagged) {
					resourceTags[numResources++] = sl::ResourceTag(nullptr, sl::kBufferTypeSpecularMotionVectors, sl::ResourceLifecycle::eValidUntilPresent);
					context->specular_motion_vectors_tagged = false;
				}
			}
			if (p_payload.rr_color_before_transparency.valid) {
				assignResource(resources, resourceTags, numResources, p_payload.rr_color_before_transparency, sl::kBufferTypeColorBeforeTransparency, sl::ResourceLifecycle::eValidUntilPresent);
			}
			if (p_payload.rr_transparency_layer.valid) {
				// DLSS-RR Integration Guide 3.4.10: RGB premultiplied by alpha, alpha the blending factor; upscaled, not denoised.
				assignResource(resources, resourceTags, numResources, p_payload.rr_transparency_layer, sl::kBufferTypeTransparencyLayer, sl::ResourceLifecycle::eValidUntilPresent);
			}
		}

		// DLSS-G's HUD-less color and UI alpha, written later in this frame: eValidUntilPresent only
		// requires them to be right at Present. Without them, the tags are nulled.
		const bool dlssg_requested = StreamlineContext::get().dlssg_requested(p_params.dlss_g) && dlssg_is_provider();
		if ((dlssg_requested || StreamlineContext::get().dlssg_viewport == context->viewport) && p_payload.hudless.valid && p_payload.ui_alpha.valid) {
			assignResource(resources, resourceTags, numResources, p_payload.hudless, sl::kBufferTypeHUDLessColor, sl::ResourceLifecycle::eValidUntilPresent);
			assignResource(resources, resourceTags, numResources, p_payload.ui_alpha, DLSS_BUFFER_TYPE_UI_ALPHA, sl::ResourceLifecycle::eValidUntilPresent);
			context->hudless_tagged = true;
		} else if (context->hudless_tagged) {
			resourceTags[numResources++] = sl::ResourceTag(nullptr, sl::kBufferTypeHUDLessColor, sl::ResourceLifecycle::eValidUntilPresent);
			resourceTags[numResources++] = sl::ResourceTag(nullptr, DLSS_BUFFER_TYPE_UI_ALPHA, sl::ResourceLifecycle::eValidUntilPresent);
			context->hudless_tagged = false;
		}

		sl::Result result = StreamlineContext::get().slSetTag(context->viewport, resourceTags, numResources, nativeCmdlist);
		if (result != sl::Result::eOk) {
			ERR_FAIL_MSG("Failed to call streamline slSetTag. Result: " + String(StreamlineContext::result_to_string(result)));
		}
	}

	dlss_callback_lap(DLSS_SECTION_TAGS);

	// Toggle DLSS Frame Generation (only enabled in game mode). On D3D12, this waits until the swap
	// chain has been recreated with sl.dlss_g loaded. Only the view that drives it: Reflex's requirement, DLSS-G's
	// options and its unload below are the window's, not each view's.
	if (p_payload.drives_frame_generation && StreamlineContext::get().slDLSSGSetOptions != nullptr && dlssg_is_provider() && StreamlineContext::get().dlssg_loaded) {
		sl::DLSSGOptions dlssGOptions{};
		// Off while a switch to FSR frame generation waits for sl.dlss_g's unload.
		bool wantActivateDLSSG = StreamlineContext::get().dlssg_requested(p_params.dlss_g);
		bool canActivateDLSSG = StreamlineContext::get().dlssg_delay == 0;

		// DLSS-G presents magenta frames unless Reflex is running alongside it, so it needs both
		// Reflex and PCL (which provides the latency markers Reflex consumes) to be available.
		if (wantActivateDLSSG && !(StreamlineContext::get().streamline_capabilities.reflex_available && StreamlineContext::get().streamline_capabilities.pcl_available)) {
			WARN_PRINT_ONCE("DLSS Frame Generation was requested but Reflex is not available on this system. Frame generation requires Reflex and has been disabled.");
			wantActivateDLSSG = false;
		}

		// Reflex has to be turned on before frame generation starts, and stays on for as long as it runs.
		StreamlineContext::get().reflex_set_required_by_dlssg(wantActivateDLSSG);

		// The runtime refuses more generated frames than the device reports, so the count is clamped.
		uint32_t wantFrames = MAX(1, p_params.dlss_g_frames);
		// Only queried when applying a value: the query also resets the presented frames counter.
		bool applyFrames = wantActivateDLSSG && (StreamlineContext::get().dlssg_viewport != context->viewport || StreamlineContext::get().dlssg_frames != wantFrames);
		if (applyFrames && StreamlineContext::get().slDLSSGGetState != nullptr) {
			sl::DLSSGState dlssGState{};
			if (StreamlineContext::get().slDLSSGGetState(context->viewport, dlssGState, nullptr) == sl::Result::eOk && dlssGState.numFramesToGenerateMax > 0) {
				wantFrames = MIN(wantFrames, dlssGState.numFramesToGenerateMax);
			}
		}

		// UI recomposition needs the HUD-less color and the UI alpha tagged.
		const bool wantUiRecomposition = context->hudless_tagged;

		// Changing UI recomposition on a running DLSS-G leaks the previous NGX feature: turn DLSS-G
		// off instead (eOff releases its resources) and let the usual path re-enable it.
		if (wantActivateDLSSG && StreamlineContext::get().dlssg_viewport == context->viewport && StreamlineContext::get().dlssg_ui_recomposition != wantUiRecomposition) {
			WARN_PRINT(String("DLSS-G: UI recomposition ") + (wantUiRecomposition ? "available" : "unavailable") + ", restarting frame generation.");
			StreamlineContext::get().dlssg_disable();
			canActivateDLSSG = false; // Re-enabled after dlssg_disable()'s delay, not in this frame.
		}

		// A multiplier change while DLSS-G is on re-sets the options on the same viewport, and so does the end of a pause
		// (pause_frame_generation()).
		if (wantActivateDLSSG && StreamlineContext::get().dlssg_viewport == context->viewport && (StreamlineContext::get().dlssg_frames != wantFrames || StreamlineContext::get().dlssg_paused)) {
			if (StreamlineContext::get().dlssg_frames != wantFrames) {
				WARN_PRINT("DLSS-G on viewport " + itos((unsigned int)context->viewport) + ": " + itos(wantFrames + 1) + "x");
			}
			dlssGOptions.mode = sl::DLSSGMode::eOn;
			dlssGOptions.numFramesToGenerate = wantFrames;
			dlssGOptions.bReserved16 = wantUiRecomposition ? sl::Boolean::eTrue : sl::Boolean::eFalse; // enableUserInterfaceRecomposition
			sl::Result result = StreamlineContext::get().slDLSSGSetOptions(context->viewport, dlssGOptions);
			if (result != sl::Result::eOk) {
				ERR_FAIL_MSG("Failed to call streamline slDLSSGSetOptions. Result: " + String(StreamlineContext::result_to_string(result)));
			}
			StreamlineContext::get().dlssg_frames = wantFrames;
			StreamlineContext::get().dlssg_ui_recomposition = wantUiRecomposition;
			StreamlineContext::get().dlssg_paused = false;
		}

		// Disable previous DLSS-G context if needed
		if (StreamlineContext::get().dlssg_viewport != sl::ViewportHandle(-1) && ((!wantActivateDLSSG && StreamlineContext::get().dlssg_viewport == context->viewport) || (wantActivateDLSSG && StreamlineContext::get().dlssg_viewport != context->viewport))) {
			WARN_PRINT("Disabling DLSS-G on viewport: " + itos((unsigned int)StreamlineContext::get().dlssg_viewport));
			dlssGOptions.mode = sl::DLSSGMode::eOff;
			sl::Result result = StreamlineContext::get().slDLSSGSetOptions(StreamlineContext::get().dlssg_viewport, dlssGOptions);
			if (result != sl::Result::eOk) {
				ERR_FAIL_MSG("Failed to call streamline slDLSSGSetOptions. Result: " + String(StreamlineContext::result_to_string(result)));
			}

			StreamlineContext::get().dlssg_viewport = sl::ViewportHandle(-1);
			StreamlineContext::get().dlssg_paused = false;
			StreamlineContext::get().dlssg_last_status = 0;
		}

		// Wait for Reflex to be running before starting frame generation, otherwise the first
		// frames are presented as magenta. This costs at most one frame.
		canActivateDLSSG = canActivateDLSSG && StreamlineContext::get().reflex_is_running();

		// Enable new DLSS-G context if needed. Wait a few frames for the HUD-less color and UI alpha,
		// so DLSS-G starts with UI recomposition rather than being restarted for it.
		static constexpr int DLSSG_HUDLESS_WAIT_FRAMES = 5;
		bool waitForHudless = false;
		if (canActivateDLSSG && wantActivateDLSSG && StreamlineContext::get().dlssg_viewport != context->viewport && !wantUiRecomposition && StreamlineContext::get().dlssg_hudless_wait < DLSSG_HUDLESS_WAIT_FRAMES) {
			StreamlineContext::get().dlssg_hudless_wait++;
			waitForHudless = true;
		}
		if (canActivateDLSSG && wantActivateDLSSG && !waitForHudless && StreamlineContext::get().dlssg_viewport != context->viewport) {
			StreamlineContext::get().dlssg_hudless_wait = 0;
			WARN_PRINT("Enabling DLSS-G on viewport: " + itos((unsigned int)context->viewport) + " at " + itos(wantFrames + 1) + "x, UI recomposition " + (wantUiRecomposition ? "on" : "off"));

			dlssGOptions.mode = sl::DLSSGMode::eOn;
			dlssGOptions.numFramesToGenerate = wantFrames;
			dlssGOptions.bReserved16 = wantUiRecomposition ? sl::Boolean::eTrue : sl::Boolean::eFalse; // enableUserInterfaceRecomposition
			sl::Result result = StreamlineContext::get().slDLSSGSetOptions(context->viewport, dlssGOptions);
			if (result != sl::Result::eOk) {
				ERR_FAIL_MSG("Failed to call streamline slDLSSGSetOptions. Result: " + String(StreamlineContext::result_to_string(result)));
			}

			StreamlineContext::get().dlssg_viewport = context->viewport;
			StreamlineContext::get().dlssg_frames = wantFrames;
			StreamlineContext::get().dlssg_ui_recomposition = wantUiRecomposition;
		}

		// Report why frame generation is failing instead of silently presenting magenta frames.
		if (StreamlineContext::get().dlssg_viewport == context->viewport) {
			StreamlineContext::get().dlssg_report_status(context->viewport);
		}
	}

	// When DLSS-G is switched on, the swap chain is recreated with sl.dlss_g loaded. The D3D12 and
	// Vulkan drivers do it before the next frame. Switching it off is eOff (without
	// eRetainResourcesWhenOff, it frees DLSS-G's resources, guide section 6.4), then sl.dlss_g is
	// unloaded with another swap chain recreation (section 18), but only a while after eOff: unloading
	// it right away left the frame rate capped at the display limit divided by the generation factor
	// until quit. Switched on again before that, sl.dlss_g simply stays.
	if (p_payload.drives_frame_generation && dlssg_is_provider()) {
		StreamlineContext &sl = StreamlineContext::get();
		if (sl.dlssg_requested(p_params.dlss_g)) {
			sl.dlssg_unload_cancel();
			if (!sl.dlssg_wanted) {
				sl.dlssg_wanted = true;
				Streamline::get_singleton()->bump_swap_chain_serial();
			}
		} else if (sl.dlssg_wanted && (uint32_t)sl.dlssg_viewport == UINT_MAX) {
			sl.dlssg_unload_schedule();
		}
	}

	dlss_callback_lap(DLSS_SECTION_FRAME_GENERATION);

	// Evaluate DLSS Super Resolution or DLSS Ray Reconstruction
	if (context->currentDlssOptions.mode != sl::DLSSMode::eOff) {
		const sl::BaseStructure *inputs[3] = { &context->viewport };
		uint32_t num_inputs = 1;
		sl::Result result;

		if (use_dlss_rr && StreamlineContext::get().streamline_capabilities.dlss_rr_available) {
			// Its own motion vectors go with the evaluation, as a "local" tag: those "do NOT interact with same tags sent in the
			// global scope" (sl_core_api.h, slEvaluateFeature()), so DLSS-G still reads the view's, tagged above.
			sl::Resource velocity_resource;
			sl::ResourceTag velocity_tag;
			if (p_payload.rr_velocity.valid) {
				int num_resources = 0;
				assignResource(&velocity_resource, &velocity_tag, num_resources, p_payload.rr_velocity, sl::kBufferTypeMotionVectors, sl::ResourceLifecycle::eValidUntilEvaluate);
				inputs[num_inputs++] = &velocity_tag;
			}
			// Its responsivity mask, a local tag too: no other feature reads one.
			sl::Resource responsivity_resource;
			sl::ResourceTag responsivity_tag;
			if (p_payload.rr_responsivity.valid) {
				int num_resources = 0;
				assignResource(&responsivity_resource, &responsivity_tag, num_resources, p_payload.rr_responsivity, DLSS_BUFFER_TYPE_RESPONSIVITY_MASK, sl::ResourceLifecycle::eValidUntilEvaluate);
				inputs[num_inputs++] = &responsivity_tag;
			}
			// Use DLSS Ray Reconstruction
			result = StreamlineContext::get().slEvaluateFeature(sl::kFeatureDLSS_RR, *p_payload.frame_token, inputs, num_inputs, nativeCmdlist);
			if (!dlss_evaluation_done(result)) {
				ERR_FAIL_MSG("Failed to call streamline slEvaluateFeature for DLSS Ray Reconstruction. Result: " + String(StreamlineContext::result_to_string(result)));
			}
		} else if (StreamlineContext::get().streamline_capabilities.dlss_available) {
			// Use regular DLSS
			context->sr_last_frame = p_payload.frame_number;
			result = StreamlineContext::get().slEvaluateFeature(sl::kFeatureDLSS, *p_payload.frame_token, inputs, num_inputs, nativeCmdlist);
			if (!dlss_evaluation_done(result)) {
				ERR_FAIL_MSG("Failed to call streamline slEvaluateFeature for DLSS Super Resolution. Result: " + String(StreamlineContext::result_to_string(result)));
			}
		}
		if (use_dlss_rr && (!context->evaluated || !context->evaluated_rr)) {
			print_verbose("DLSS RR: first evaluation completed.");
		}
		context->evaluated = true;
		context->evaluated_rr = use_dlss_rr;
		context->history_lost = false;

		// SR and RR own independent allocations on the same viewport. Once RR has taken over and the
		// last SR frame has retired, return SR without a GPU stall. RR and FG still use the shared tags.
		StreamlineContext &sl_ctx = StreamlineContext::get();
		if (use_dlss_rr && context->sr_last_frame != UINT64_MAX && p_payload.frame_number - context->sr_last_frame > p_payload.frame_delay && sl_ctx.slFreeResources) {
			MutexLock config_lock(sl_ctx.configuration_mutex);
			const sl::Result free_result = sl_ctx.slFreeResources(sl::kFeatureDLSS, context->viewport);
			if (free_result != sl::Result::eOk) {
				WARN_PRINT("Streamline: failed to free Super Resolution: " + String(StreamlineContext::result_to_string(free_result)));
			} else {
				print_verbose("DLSS SR: unused, its memory was freed.");
			}
			context->sr_last_frame = UINT64_MAX;
		}
	}

	dlss_callback_lap(DLSS_SECTION_EVALUATE);

	// NIS sharpening, off unless rendering/streamline/dlss_sharpening is set. It runs in place on the
	// DLSS output, which can crash the D3D12 driver right after the render buffers are reconfigured.
	if (StreamlineContext::get().dlss_sharpening && p_params.sharpness > 0.0f && StreamlineContext::get().slNISSetOptions != nullptr && StreamlineContext::get().streamline_capabilities.nis_available) {
		{ // Set NIS settings
			sl::NISOptions options;
			options.hdrMode = sl::NISHDR::eNone;
			options.mode = sl::NISMode::eSharpen;
			options.sharpness = p_params.sharpness;
			StreamlineContext::get().slNISSetOptions(context->viewport, options);
		}

		{ // Tag NIS buffers
			sl::Resource resources[3];
			sl::ResourceTag resourceTags[3];
			int numResources = 0;

			// Still the DLSS output, in the same storage state the graph set for the whole callback.
			const bool output_storage = p_payload.output_storage;
			assignResource(resources, resourceTags, numResources, p_payload.output, sl::kBufferTypeScalingInputColor, sl::ResourceLifecycle::eOnlyValidNow, output_storage);
			assignResource(resources, resourceTags, numResources, p_payload.output, sl::kBufferTypeScalingOutputColor, sl::ResourceLifecycle::eValidUntilPresent, output_storage);

			sl::Result result = StreamlineContext::get().slSetTag(context->viewport, resourceTags, numResources, nativeCmdlist);
			if (result != sl::Result::eOk) {
				ERR_FAIL_MSG("Failed to call streamline slSetTag for NIS. Result: " + String(StreamlineContext::result_to_string(result)));
			}
		}

		{ // Evaluate NIS
			const sl::BaseStructure *inputs[] = { &context->viewport };
			sl::Result result = StreamlineContext::get().slEvaluateFeature(sl::kFeatureNIS, *p_payload.frame_token, inputs, 1, nativeCmdlist);
			if (!dlss_evaluation_done(result)) {
				ERR_FAIL_MSG("Failed to call streamline slEvaluateFeature for NIS. Result: " + String(StreamlineContext::result_to_string(result)));
			}
		}
	}

#ifdef D3D12_ENABLED
	// AMD FSR frame generation on top of DLSS upscaling: depth and the decoded motion vectors are final here.
	if (!p_payload.drives_frame_generation) {
		// Another view feeds the window's only FSR context.
	} else if (context->is_d3d12 && FSRFrameGenerationD3D12::is_requested() && !p_params.dlss_g) {
		// Viewport.frame_generation off: no generation, context released.
		FSRFrameGenerationD3D12::stop_generating();
	} else if (context->is_d3d12 && FSRFrameGenerationD3D12::is_requested()) {
		FSRFrameGenerationD3D12::PrepareParams fg;
		fg.native_command_list = nativeCmdlist;
		fg.depth_resource = p_payload.depth.image;
		fg.motion_vectors_resource = p_payload.velocity.image;
		fg.render_width = p_params.internal_size.width;
		fg.render_height = p_params.internal_size.height;
		fg.jitter_x = p_params.jitter.x;
		fg.jitter_y = p_params.jitter.y;
		fg.frame_time_delta_ms = p_params.delta_time * 1000.0f;
		fg.camera_near = p_params.z_near;
		fg.camera_far = p_params.z_far;
		fg.fov_vertical_radians = Math::deg_to_rad(p_params.fovy);
		fg.depth_inverted = p_params.reverse_depth;
		fg.reset = p_params.reset_accumulation; // A camera cut, as FSRFrameGenerationEffect::Parameters::reset.
		if (p_payload.hudless.valid) {
			fg.hudless_resource = p_payload.hudless.image;
		}
		const Basis &fg_basis = p_params.cam_transform.get_basis();
		const Vector3 fg_origin = p_params.cam_transform.get_origin();
		const Vector3 fg_up = fg_basis.get_column(1).normalized();
		const Vector3 fg_right = fg_basis.get_column(0).normalized();
		const Vector3 fg_forward = (-fg_basis.get_column(2)).normalized();
		for (int i = 0; i < 3; i++) {
			fg.camera_position[i] = fg_origin[i];
			fg.camera_up[i] = fg_up[i];
			fg.camera_right[i] = fg_right[i];
			fg.camera_forward[i] = fg_forward[i];
		}
		FSRFrameGenerationD3D12::prepare(fg);
	}
#endif
}

void RendererRD::DLSSEffect::_upscale_internal_graph_callback(RenderingDeviceDriver *p_driver, RDD::CommandBufferID p_command_buffer, void *p_userdata) {
	DLSSCallbackPayload *payload = (DLSSCallbackPayload *)p_userdata;
	if (!payload->hudless_final) {
		// Replayed before its frame's recording ended (a flush): take the HUD-less state as it is now.
		dlss_capture_hudless(payload);
		dlss_pending_payloads.erase(payload);
	}
	if (dlss_callback_stats.enabled < 0) {
		dlss_callback_stats.enabled = OS::get_singleton()->get_environment("GODOT_PARALLEL_RECORDING_STATS") == "1" ? 1 : 0;
	}
	dlss_callback_stats.lap_usec = OS::get_singleton()->get_ticks_usec();
	payload->effect->_upscale_internal(p_command_buffer, *payload);
	if (payload->preparation) {
		payload->preparation->state.store(payload->configured ? SRPreparation::QUEUED : SRPreparation::FAILED);
	}
	if (payload->finish_setup) {
		if (payload->context->evaluated) {
			print_verbose(vformat("DLSS SR: first evaluation completed at %dx%d.", payload->context->currentDlssOptions.outputWidth, payload->context->currentDlssOptions.outputHeight));
		}
		StreamlineContext::get().sr_initializing.store(false);
	}
	memdelete(payload);
	dlss_callback_lap(DLSS_SECTION_REST);
	if (dlss_callback_stats.enabled > 0 && ++dlss_callback_stats.calls == 240) {
		const uint64_t *u = dlss_callback_stats.usec;
		print_line(vformat("DLSS callback, per call: options %d us, constants %d us, tags %d us, frame generation %d us, evaluate %d us, rest %d us.",
				u[DLSS_SECTION_OPTIONS] / 240, u[DLSS_SECTION_CONSTANTS] / 240, u[DLSS_SECTION_TAGS] / 240, u[DLSS_SECTION_FRAME_GENERATION] / 240, u[DLSS_SECTION_EVALUATE] / 240, u[DLSS_SECTION_REST] / 240));
		dlss_callback_stats.calls = 0;
		for (uint64_t &usec : dlss_callback_stats.usec) {
			usec = 0;
		}
	}
}

bool DLSSEffect::frame_generation_wants_hudless() {
#ifdef D3D12_ENABLED
	if (FSRFrameGenerationD3D12::is_generating()) {
		return true;
	}
#endif
	// From the request on, so the HUD-less color is tagged by the time DLSS-G is enabled. Consumed:
	// the DLSS pass sets it again every frame, so switching to another scaler stops the capture.
	const bool requested = frame_generation_dlssg_requested;
	frame_generation_dlssg_requested = false;
	return requested || StreamlineContext::get().dlssg_viewport != sl::ViewportHandle(-1);
}

bool DLSSEffect::is_ready(DLSSContext *p_context) {
	DLSSContextInner *context = (DLSSContextInner *)p_context;
	if (context->currentDlssOptions.mode == sl::DLSSMode::eOff) {
		return false; // unsupported mode.
	}
	if (context->delay > 0) {
		return false; // still in delay mode
	}
	return true;
}

bool DLSSEffect::rr_reads_responsivity_mask() {
	return RD::get_singleton()->get_device_api_name().to_lower() == "d3d12";
}
#else
bool DLSSEffect::frame_generation_wants_hudless() {
	return false;
}
DLSSEffect::~DLSSEffect() = default;
DLSSContext *DLSSEffect::create_context(Size2i p_internal_size, Size2i p_target_size) {
	return nullptr;
}
void DLSSEffect::upscale(const DLSSContext::Parameters &p_params) {}
void DLSSEffect::keep_ray_reconstruction(DLSSContext *p_context) {}
void DLSSEffect::_free_ray_reconstruction_graph_callback(RenderingDeviceDriver *p_driver, RDD::CommandBufferID p_command_buffer, void *p_userdata) {}
void DLSSEffect::pause_frame_generation(DLSSContext *p_context) {}
void DLSSEffect::_pause_frame_generation_graph_callback(RenderingDeviceDriver *p_driver, RDD::CommandBufferID p_command_buffer, void *p_userdata) {}
bool DLSSEffect::is_ready(DLSSContext *p_context) {
	return false;
}
bool DLSSEffect::rr_reads_responsivity_mask() {
	return false;
}
void DLSSEffect::_upscale_internal(RDD::CommandBufferID cmdid, DLSSCallbackPayload &p_payload) {}
void DLSSEffect::_upscale_internal_graph_callback(RenderingDeviceDriver *p_driver, RDD::CommandBufferID p_command_buffer, void *p_userdata) {}
void DLSSEffect::finalize_frame_callbacks() {}
#endif
