/**************************************************************************/
/*  scene_shader_forward_clustered.h                                      */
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

#include "core/os/rw_lock.h"
#include "core/templates/hash_set.h"
#include "core/templates/local_vector.h"
#include "servers/rendering/renderer_rd/pipeline_hash_map_rd.h"
#include "servers/rendering/renderer_rd/shaders/forward_clustered/scene_forward_clustered.glsl.gen.h"
#include "servers/rendering/renderer_rd/storage_rd/material_storage.h"
#include "servers/rendering/rendering_billboard.h"
#include "servers/rendering/rendering_server_types.h"

namespace RendererSceneRenderImplementation {

class SceneShaderForwardClustered {
private:
	static SceneShaderForwardClustered *singleton;
	static Mutex singleton_mutex;

public:
	enum ShaderGroup {
		SHADER_GROUP_BASE, // Always compiled at the beginning.
		// The colour pass with motion vectors. The other single-view advanced passes have groups of their own (after
		// SHADER_GROUP_RT_CAPTURE): see AdvancedFeature.
		SHADER_GROUP_ADVANCED,
		SHADER_GROUP_MULTIVIEW,
		SHADER_GROUP_ADVANCED_MULTIVIEW,
		SHADER_GROUP_CUBE_LAYERED, // Cube shadows in one pass, when the device lets the vertex shader choose the layer.
		SHADER_GROUP_RT_SHADOWS, // The path tracer's transparent pass: shadows from rays through its TLAS.
		// The same where the device has opacity micromaps: its ray queries are allowed to meet them (D3D12 Shader Model
		// 6.9, VK_EXT_opacity_micromap). A group of its own, so the other's cache keys do not depend on the device and
		// the shader baker bakes both, as for Forward Mobile's FP16 and FP32 groups.
		SHADER_GROUP_RT_SHADOWS_OPACITY_MICROMAPS,
		SHADER_GROUP_OIT, // Compiled on first blend_oit material.
		SHADER_GROUP_OIT_MULTIVIEW,
		SHADER_GROUP_OIT_UNUSED, // OIT combos that are never requested; never enabled.
		// The path tracer's vertex capture (rendering/pathtracing/vertex_capture_mode), once it is on: compiled for every
		// material then.
		SHADER_GROUP_RT_CAPTURE,
		// The single-view advanced passes other than motion vectors, one group per feature (AdvancedFeature).
		SHADER_GROUP_ADVANCED_SEPARATE_SPECULAR, // Colour pass with separate specular, with and without motion vectors.
		SHADER_GROUP_ADVANCED_LIGHTMAP, // Every colour pass with the lightmap flag. On demand, per material.
		SHADER_GROUP_ADVANCED_VOXEL_GI, // The depth pre-pass writing VoxelGI's buffers.
		SHADER_GROUP_ADVANCED_MATERIAL, // The material pass (GI / lightmap bakes, the path tracer's cards' RR guides). On demand.
		SHADER_GROUP_ADVANCED_SDF, // SDFGI's voxelization pass.
		// RT_SHADOWS with separate specular: only raster's opaque pass draws it, for the materials that write LIGHT_VERTEX
		// (ShaderData::traces_opaque_shadows()). Compiled and baked for those only.
		SHADER_GROUP_RT_SHADOWS_SEPARATE_SPECULAR,
		SHADER_GROUP_RT_SHADOWS_SEPARATE_SPECULAR_OPACITY_MICROMAPS,
	};

	// The features of the advanced passes, each compiled for every material once a view uses it (upstream's model, "Reducing
	// stutter from shader (pipeline) compilations"), but each in a group of its own: a godot3d material used 2 to 4 of the 20
	// variants the single advanced group held (motion vectors; SDFGI in raster), the lightmap, separate specular, VoxelGI and
	// material pass variants were compiled for nothing. Unity strips its lightmap and fog modes the same way, per mode
	// ("Shader stripping"); Unreal compiles a material's lightmap permutations per usage (ShouldCompilePermutation()).
	// Who enables which (enable_advanced_shader_groups()), the one list of the triggers:
	// - MOTION_VECTORS: a view drawing motion vectors (RenderForwardClustered::_render_scene(), the path tracer's view),
	//   and a project that resolves temporally (TAA or a temporal 3D scaling mode) from the start.
	// - SEPARATE_SPECULAR: SSS (a material using it, or a view drawing it) or a compositor effect asking for it.
	// - LIGHTMAP: a scene with lightmaps or lightmap captures; a path traced view (its rasterized cards are lit by their
	//   PTProbes as lightmap captures). On demand: compiled only for the materials of surfaces that can be lightmapped
	//   (ShaderData::request_advanced_groups(), RenderForwardClustered::_request_advanced_groups_for_surface()).
	// - VOXEL_GI: a view with VoxelGI.
	// - MATERIAL: the GI / lightmap bakes (_render_material(), _render_uv2()); DLSS-RR's guides of the path tracer's cards.
	//   On demand: compiled for the materials those draw (the bakes ask for theirs before drawing).
	// - SDF: SDFGI.
	// The shader baker includes them all, even on-demand groups, for every material.
	// Multiview keeps one SHADER_GROUP_ADVANCED_MULTIVIEW for all of them.
	// GODOT_ADVANCED_GROUPS_SPLIT=0: any of them enables all of them, for every material (the single group's behavior,
	// for comparisons).
	enum AdvancedFeature : uint32_t {
		ADVANCED_FEATURE_MOTION_VECTORS = 1 << 0,
		ADVANCED_FEATURE_SEPARATE_SPECULAR = 1 << 1,
		ADVANCED_FEATURE_LIGHTMAP = 1 << 2,
		ADVANCED_FEATURE_VOXEL_GI = 1 << 3,
		ADVANCED_FEATURE_MATERIAL = 1 << 4,
		ADVANCED_FEATURE_SDF = 1 << 5,
		ADVANCED_FEATURE_ALL = (1 << 6) - 1,
	};

	static constexpr struct {
		uint32_t feature;
		ShaderGroup group;
	} advanced_shader_groups[] = {
		{ ADVANCED_FEATURE_MOTION_VECTORS, SHADER_GROUP_ADVANCED },
		{ ADVANCED_FEATURE_SEPARATE_SPECULAR, SHADER_GROUP_ADVANCED_SEPARATE_SPECULAR },
		{ ADVANCED_FEATURE_LIGHTMAP, SHADER_GROUP_ADVANCED_LIGHTMAP },
		{ ADVANCED_FEATURE_VOXEL_GI, SHADER_GROUP_ADVANCED_VOXEL_GI },
		{ ADVANCED_FEATURE_MATERIAL, SHADER_GROUP_ADVANCED_MATERIAL },
		{ ADVANCED_FEATURE_SDF, SHADER_GROUP_ADVANCED_SDF },
	};

	// Not an enum because these values are constants that are processed as numbers
	// to arrive at a unique version for a particular shader.
	struct ShaderVersion {
		constexpr static uint16_t SHADER_VERSION_DEPTH_PASS = 0;
		constexpr static uint16_t SHADER_VERSION_DEPTH_PASS_DP = 1;
		constexpr static uint16_t SHADER_VERSION_DEPTH_PASS_WITH_NORMAL_AND_ROUGHNESS = 2;
		constexpr static uint16_t SHADER_VERSION_DEPTH_PASS_WITH_NORMAL_AND_ROUGHNESS_AND_VOXEL_GI = 3;
		constexpr static uint16_t SHADER_VERSION_DEPTH_PASS_MULTIVIEW = 4;
		constexpr static uint16_t SHADER_VERSION_DEPTH_PASS_WITH_NORMAL_AND_ROUGHNESS_MULTIVIEW = 5;
		constexpr static uint16_t SHADER_VERSION_DEPTH_PASS_WITH_NORMAL_AND_ROUGHNESS_AND_VOXEL_GI_MULTIVIEW = 6;
		constexpr static uint16_t SHADER_VERSION_DEPTH_PASS_WITH_MATERIAL = 7;
		constexpr static uint16_t SHADER_VERSION_DEPTH_PASS_WITH_SDF = 8;
		constexpr static uint16_t SHADER_VERSION_DEPTH_PASS_CUBE_LAYERED = 9;
		constexpr static uint16_t SHADER_VERSION_COLOR_PASS = 10;
	};

	enum ShaderColorPassFlags {
		SHADER_COLOR_PASS_FLAG_UBERSHADER = 1 << 0,
		SHADER_COLOR_PASS_FLAG_SEPARATE_SPECULAR = 1 << 1,
		SHADER_COLOR_PASS_FLAG_LIGHTMAP = 1 << 2,
		SHADER_COLOR_PASS_FLAG_MULTIVIEW = 1 << 3,
		SHADER_COLOR_PASS_FLAG_MOTION_VECTORS = 1 << 4,
		SHADER_COLOR_PASS_FLAG_RT_SHADOWS = 1 << 5,
		SHADER_COLOR_PASS_FLAG_RT_OPACITY_MICROMAPS = 1 << 6, // With RT_SHADOWS only.
		SHADER_COLOR_PASS_FLAG_OIT = 1 << 7, // Never with RT_SHADOWS, SEPARATE_SPECULAR or MOTION_VECTORS.
		SHADER_COLOR_PASS_FLAG_COUNT = 1 << 8
	};

	// After the color pass variants: the vertex stage stores vertex()'s output (rt_capture_inc.glsl), nothing is rasterized.
	static constexpr uint16_t SHADER_VERSION_RT_CAPTURE = ShaderVersion::SHADER_VERSION_COLOR_PASS * 2 + SHADER_COLOR_PASS_FLAG_COUNT;

	enum PipelineVersion {
		PIPELINE_VERSION_DEPTH_PASS,
		PIPELINE_VERSION_DEPTH_PASS_DP,
		PIPELINE_VERSION_DEPTH_PASS_WITH_NORMAL_AND_ROUGHNESS,
		PIPELINE_VERSION_DEPTH_PASS_WITH_NORMAL_AND_ROUGHNESS_AND_VOXEL_GI,
		PIPELINE_VERSION_DEPTH_PASS_WITH_MATERIAL,
		PIPELINE_VERSION_DEPTH_PASS_WITH_SDF,
		PIPELINE_VERSION_DEPTH_PASS_MULTIVIEW,
		PIPELINE_VERSION_DEPTH_PASS_WITH_NORMAL_AND_ROUGHNESS_MULTIVIEW,
		PIPELINE_VERSION_DEPTH_PASS_WITH_NORMAL_AND_ROUGHNESS_AND_VOXEL_GI_MULTIVIEW,
		PIPELINE_VERSION_DEPTH_PASS_CUBE_LAYERED,
		PIPELINE_VERSION_COLOR_PASS,
		PIPELINE_VERSION_RT_CAPTURE, // SHADER_VERSION_RT_CAPTURE, drawn as points outside the clip volume.
		PIPELINE_VERSION_MAX
	};

	enum PipelineColorPassFlags {
		PIPELINE_COLOR_PASS_FLAG_TRANSPARENT = 1 << 0, // Can't combine with SEPARATE_SPECULAR.
		PIPELINE_COLOR_PASS_FLAG_SEPARATE_SPECULAR = 1 << 1, // Can't combine with TRANSPARENT.
		PIPELINE_COLOR_PASS_FLAG_LIGHTMAP = 1 << 2,
		PIPELINE_COLOR_PASS_FLAG_MULTIVIEW = 1 << 3,
		PIPELINE_COLOR_PASS_FLAG_MOTION_VECTORS = 1 << 4,
		// Never with MULTIVIEW. The transparent pass (MOTION_VECTORS: the rasterized cards), and raster's opaque pass for the
		// materials that write LIGHT_VERTEX (ShaderData::traces_opaque_shadows()), the only ones with SEPARATE_SPECULAR.
		PIPELINE_COLOR_PASS_FLAG_RT_SHADOWS = 1 << 5,
		PIPELINE_COLOR_PASS_FLAG_OIT = 1 << 6, // Only combines with TRANSPARENT (+ LIGHTMAP/MULTIVIEW).
		PIPELINE_COLOR_PASS_FLAG_OPTIONS = 7,
		PIPELINE_COLOR_PASS_FLAG_COMBINATIONS = 1 << PIPELINE_COLOR_PASS_FLAG_OPTIONS,
	};

	struct ShaderSpecialization {
		union {
			uint32_t packed_0;

			struct {
				uint32_t use_forward_gi : 1;
				uint32_t use_light_projector : 1;
				uint32_t use_light_soft_shadows : 1;
				uint32_t use_directional_soft_shadows : 1;
				uint32_t decal_use_mipmaps : 1;
				uint32_t projector_use_mipmaps : 1;
				uint32_t use_depth_fog : 1;
				uint32_t use_lightmap_bicubic_filter : 1;
				uint32_t soft_shadow_samples : 6;
				uint32_t penumbra_shadow_samples : 6;
				uint32_t directional_soft_shadow_samples : 6;
				uint32_t directional_penumbra_shadow_samples : 6;
			};
		};

		union {
			uint32_t packed_1;

			struct {
				uint32_t multimesh : 1;
				uint32_t multimesh_format_2d : 1;
				uint32_t multimesh_has_color : 1;
				uint32_t multimesh_has_custom_data : 1;
				uint32_t fog_use_legacy_blending : 1;
				uint32_t cluster_has_area_light : 1;
				uint32_t use_lightmap_specular : 1;
				uint32_t material_feedback : 1;
				uint32_t material_debug_mode : 5; // See material_debug_mode_from_environment().
				uint32_t volumetric_fog_sampling : 2; // RSE::EnvironmentVolumetricFogSampling.
				uint32_t use_dither_fade : 1; // The draw's instance fade is a dithered discard (rendering/visibility_range/dithered_fade).
				uint32_t disable_alpha_antialiasing : 1; // The draw's alpha scissor / alpha hash material is drawn without its alpha antialiasing (rendering/anti_aliasing/quality/material_alpha_antialiasing).
				uint32_t transparent_motion_vectors_pass : 1; // Bit 17: the transparent motion vector pass (render_mode transparent_motion_vectors; read only by shaders with it).
			};
		};

		uint32_t packed_2;
	};

	static uint32_t material_debug_mode_from_environment(int p_pathtracing_debug_mode);

	struct UbershaderConstants {
		union {
			uint32_t packed_0;

			struct {
				uint32_t cull_mode : 2;
			};
		};
	};

	struct ShaderData : public RendererRD::MaterialStorage::ShaderData {
		enum DepthDraw {
			DEPTH_DRAW_DISABLED,
			DEPTH_DRAW_OPAQUE,
			DEPTH_DRAW_ALWAYS
		};

		enum DepthTest {
			DEPTH_TEST_DISABLED,
			DEPTH_TEST_ENABLED,
			DEPTH_TEST_ENABLED_INVERTED,
		};

		enum CullVariant {
			CULL_VARIANT_NORMAL,
			CULL_VARIANT_REVERSED,
			CULL_VARIANT_DOUBLE_SIDED,
			CULL_VARIANT_MAX

		};

		enum AlphaAntiAliasing {
			ALPHA_ANTIALIASING_OFF,
			ALPHA_ANTIALIASING_ALPHA_TO_COVERAGE,
			ALPHA_ANTIALIASING_ALPHA_TO_COVERAGE_AND_TO_ONE
		};

		enum DiffuseMode {
			DIFFUSE_LAMBERT,
			DIFFUSE_BURLEY,
			DIFFUSE_LAMBERT_WRAP,
			DIFFUSE_TOON,
		};

		enum SpecularMode {
			SPECULAR_SCHLICK_GGX,
			SPECULAR_TOON,
			SPECULAR_DISABLED,
		};

		enum StencilFlags {
			STENCIL_FLAG_READ = 1,
			STENCIL_FLAG_WRITE = 2,
			STENCIL_FLAG_WRITE_DEPTH_FAIL = 4,
		};

		enum StencilCompare {
			STENCIL_COMPARE_LESS,
			STENCIL_COMPARE_EQUAL,
			STENCIL_COMPARE_LESS_OR_EQUAL,
			STENCIL_COMPARE_GREATER,
			STENCIL_COMPARE_NOT_EQUAL,
			STENCIL_COMPARE_GREATER_OR_EQUAL,
			STENCIL_COMPARE_ALWAYS,
			STENCIL_COMPARE_MAX // Not an actual operator, just the amount of operators.
		};

		struct PipelineKey {
			RD::VertexFormatID vertex_format_id;
			RD::FramebufferFormatID framebuffer_format_id;
			RD::PolygonCullMode cull_mode = RD::POLYGON_CULL_MAX;
			RD::PolygonFrontFace front_face = RD::POLYGON_FRONT_FACE_CLOCKWISE;
			RSE::PrimitiveType primitive_type = RSE::PRIMITIVE_MAX;
			PipelineVersion version = PipelineVersion::PIPELINE_VERSION_MAX;
			uint32_t color_pass_flags = 0;
			ShaderSpecialization shader_specialization = {};
			uint32_t wireframe = false;
			uint32_t ubershader = false;
			// Drawn into the path tracer's DLSS-RR transparency layer: additive blending writes no alpha there.
			uint32_t rr_transparency_layer = false;
			// A surface with render_mode reactive_mask_disabled in the transparent pass, under an upscaler that reads the
			// color's alpha as its reactive mask: it writes no alpha (RenderListParameters::no_reactive_alpha).
			uint32_t no_reactive_alpha = false;
			// The transparent motion vector pass (render_mode transparent_motion_vectors): only the motion vectors are
			// written, the color and the depth are left as the transparent pass drew them.
			uint32_t motion_vectors_only = false;
			// With motion_vectors_only, under an upscaler that reads the color's alpha as its reactive mask: the color's
			// alpha takes the surface's reduced reactive value too (the maximum of both).
			uint32_t motion_vectors_reactive_alpha = false;

			uint32_t hash() const {
				uint32_t h = hash_murmur3_one_64(vertex_format_id);
				h = hash_murmur3_one_32(rr_transparency_layer, h);
				h = hash_murmur3_one_32(no_reactive_alpha, h);
				h = hash_murmur3_one_32(motion_vectors_only, h);
				h = hash_murmur3_one_32(motion_vectors_reactive_alpha, h);
				h = hash_murmur3_one_32(framebuffer_format_id, h);
				h = hash_murmur3_one_32(cull_mode, h);
				h = hash_murmur3_one_32(front_face, h);
				h = hash_murmur3_one_32(primitive_type, h);
				h = hash_murmur3_one_32(version, h);
				h = hash_murmur3_one_32(color_pass_flags, h);
				h = hash_murmur3_one_32(shader_specialization.packed_0, h);
				h = hash_murmur3_one_32(shader_specialization.packed_1, h);
				h = hash_murmur3_one_32(shader_specialization.packed_2, h);
				h = hash_murmur3_one_32(wireframe, h);
				h = hash_murmur3_one_32(ubershader, h);
				return hash_fmix32(h);
			}
		};

		void _create_pipeline(PipelineKey p_pipeline_key);
		PipelineHashMapRD<PipelineKey, ShaderData, void (ShaderData::*)(PipelineKey)> pipeline_hash_map;
		virtual void stop_pipeline_compilations() override { pipeline_hash_map.stop_compilations(); }

		// set_code() holds it for writing. A mesh load reads the members below, the version and the vertex input masks from its
		// own thread with a read lock, so it never keeps a mask of the previous code for the new one.
		RWLock code_lock;
		RendererRD::MaterialStorage::IncrementalPipelineLayout last_incremental_layout;

		RID version;

		static const uint32_t VERTEX_INPUT_MASKS_SIZE = SHADER_VERSION_RT_CAPTURE + 1;
		std::atomic<uint64_t> vertex_input_masks[VERTEX_INPUT_MASKS_SIZE] = {};

		Vector<ShaderCompiler::GeneratedCode::Texture> texture_uniforms;

		Vector<uint32_t> ubo_offsets;
		uint32_t ubo_size = 0;

		String code;

		DepthDraw depth_draw = DEPTH_DRAW_OPAQUE;
		DepthTest depth_test = DEPTH_TEST_ENABLED;

		int blend_mode = BLEND_MODE_MIX;
		int depth_test_disabledi = 0;
		int depth_test_invertedi = 0;
		int alpha_antialiasing_mode = ALPHA_ANTIALIASING_OFF;

		bool uses_point_size = false;
		bool uses_alpha = false;
		bool uses_blend_alpha = false;
		bool uses_alpha_clip = false;
		bool uses_alpha_antialiasing = false;
		bool uses_depth_prepass_alpha = false;
		bool uses_discard = false;
		bool uses_roughness = false;
		bool uses_normal = false;
		bool uses_tangent = false;
		bool writes_tangent = false;
		bool uses_particle_trails = false;
		bool uses_normal_map = false;
		bool uses_bent_normal_map = false;
		bool uses_msdf = false;
		bool uses_vertex_color = false;
		bool uses_instance_custom = false;
		bool uses_instance_id = false;
		bool skips_vertex_transform = false;
		bool wireframe = false;

		bool unshaded = false;
		// render_mode front_layer_reflection_disabled: the path tracer's front layer leaves this transparent surface out.
		bool front_layer_reflection_disabled = false;
		// render_mode reactive_mask_disabled: in the transparent pass, this surface's alpha stays out of the temporal
		// upscaler's reactive mask (PipelineKey::no_reactive_alpha).
		bool reactive_mask_disabled = false;
		// render_mode rr_transparency_layer_disabled: path traced with DLSS-RR, this unshaded transparent surface is drawn
		// into the color RR denoises, not into RR's transparency layer (RenderForwardClustered::_rr_transparency_layer_shader()).
		bool rr_transparency_layer_disabled = false;
		// render_mode transparent_motion_vectors: in a view with motion vectors, this transparent surface writes its own in
		// a pass after the transparent pass (PipelineKey::motion_vectors_only) and stays out of the reactive mask.
		bool transparent_motion_vectors = false;
		// render_mode draw_after_upscaler, where it applies (an unshaded surface without depth test, set_code()): in a view
		// with a temporal resolve, drawn after it at the resolve's resolution instead of in the transparent pass
		// (RenderForwardClustered::_render_after_temporal_resolve()).
		bool draw_after_upscaler = false;
		// render_mode pathtracing_rasterized: path traced, the raster transparent pass draws this surface over the traced
		// image (lit there, so with no path tracing noise); the camera rays leave it out, the other rays keep it.
		bool pathtracing_rasterized = false;
		bool pathtracing_reflected = false;
		bool pathtracing_reflected_disabled = false;
		enum RTReflection {
			RT_REFLECTION_NONE,
			RT_REFLECTION_LINKED,
			RT_REFLECTION_ALWAYS,
		};
		RTReflection reflected_effect = RT_REFLECTION_NONE;
		bool uses_emission = false;
		bool fog_disabled = false;
		DiffuseMode diffuse_mode = DIFFUSE_LAMBERT;
		SpecularMode specular_mode = SPECULAR_SCHLICK_GGX;
		bool uses_vertex = false;
		bool uses_position = false;
		bool uses_light_vertex = false;
		bool uses_sss = false;
		bool uses_transmittance = false;
		bool uses_screen_texture = false;
		bool uses_depth_texture = false;
		bool uses_normal_texture = false;
		bool uses_time = false;
		bool uses_vertex_time = false;
		bool uses_fragment_time = false;
		bool vertex_follows_camera = false; // Where vertex() puts the surface may depend on the camera (a billboard).
		// The depth it draws into a shadow map may change while its instance, mesh, material and parameters do not (TIME, the
		// view's camera, a screen texture): never cached (GeometryInstanceForwardClustered::get_shadow_caster_state()).
		bool shadow_depends_on_frame = false;
		bool uses_global_uniforms = false; // Values: a global texture is told as a material's own.
		bool uses_instance_uniforms = false;
		bool writes_modelview_or_projection = false;
		bool uses_world_coordinates = false;
		RenderingBillboard::Settings billboard;
		RSE::RTBlasUpdate rt_blas_update = RSE::RT_BLAS_UPDATE_AUTO;
		// render_mode rt_vertex_*, in the order of its options: how the path tracer takes what vertex() makes of the mesh.
		enum RTVertexMode {
			RT_VERTEX_AUTO, // Evaluated when vertex() moves VERTEX or writes MODELVIEW_MATRIX.
			RT_VERTEX_DYNAMIC, // As auto; captured from the raster vertex shader in vertex_capture_mode Opt-in.
			RT_VERTEX_STATIC, // Never evaluated: traced as the mesh is.
			RT_VERTEX_FROZEN, // Evaluated once, again only when the surface or its shader changes (not for TIME, the camera, the transform or parameters).
		};
		RTVertexMode rt_vertex_mode = RT_VERTEX_AUTO;
		bool uses_screen_texture_mipmaps = false;
		bool uses_z_clip_scale = false;
		RSE::CullMode cull_mode = RSE::CULL_MODE_DISABLED;

		bool stencil_enabled = false;
		uint32_t stencil_flags = 0;
		StencilCompare stencil_compare = STENCIL_COMPARE_LESS;
		uint32_t stencil_reference = 0;

		uint64_t last_pass = 0;
		uint32_t index = 0;

		// RT Classification. Lazily allocated only when the shader has `#if defined(RT)` divergence.
		struct RTClassification {
			String code;
			DepthDraw depth_draw = DEPTH_DRAW_OPAQUE;
			DepthTest depth_test = DEPTH_TEST_ENABLED;
			int blend_mode = BLEND_MODE_MIX;
			int alpha_antialiasing_mode = ALPHA_ANTIALIASING_OFF;
			RSE::CullMode cull_mode = RSE::CULL_MODE_BACK;
			bool uses_alpha = false;
			bool uses_blend_alpha = false;
			bool uses_alpha_clip = false;
			bool uses_alpha_antialiasing = false;
			bool uses_depth_prepass_alpha = false;
			bool uses_screen_texture = false;
			bool uses_depth_texture = false;
			bool uses_normal_texture = false;
			bool pathtracing_reflected = false;
			bool pathtracing_reflected_disabled = false;
			RTReflection reflected_effect = RT_REFLECTION_NONE;
			bool uses_emission = false;
			bool unshaded = false;
			bool force_opaque = false; // render_mode rt_force_opaque
			bool force_transparent = false; // render_mode rt_force_transparent
		};
		RTClassification *rt = nullptr;
		// set_code_rt() changes it under this mutex, and the mesh loads read it under it from their own threads. Not under
		// code_lock: a load holds that one while the shader compiles, which set_code_rt() (render thread) must not wait for.
		Mutex rt_mutex;

		enum RTBlendClass {
			RT_BLEND_OPAQUE,
			RT_BLEND_MIX,
			RT_BLEND_ACCUM,
			RT_BLEND_OIT,
		};

		_FORCE_INLINE_ bool uses_alpha_pass() const {
			bool has_read_screen_alpha = uses_screen_texture || uses_depth_texture || uses_normal_texture;
			bool has_base_alpha = (uses_alpha && (!uses_alpha_clip || uses_alpha_antialiasing)) || has_read_screen_alpha;
			bool has_blend_alpha = uses_blend_alpha;
			bool has_alpha = has_base_alpha || has_blend_alpha;
			bool no_depth_draw = depth_draw == DEPTH_DRAW_DISABLED;
			bool no_depth_test = depth_test != DEPTH_TEST_ENABLED;
			return has_alpha || has_read_screen_alpha || no_depth_draw || no_depth_test;
		}

		// An alpha scissor or alpha hash material that the transparent pass draws for its alpha antialiasing only: without
		// it, the opaque passes would draw it. What rendering/anti_aliasing/quality/material_alpha_antialiasing may send
		// back to them, in the views where alpha to coverage has no samples to work with.
		_FORCE_INLINE_ bool uses_alpha_pass_for_alpha_antialiasing_only() const {
			if (!uses_alpha || !uses_alpha_clip || !uses_alpha_antialiasing) {
				return false;
			}
			bool has_read_screen_alpha = uses_screen_texture || uses_depth_texture || uses_normal_texture;
			bool no_depth_draw = depth_draw == DEPTH_DRAW_DISABLED;
			bool no_depth_test = depth_test != DEPTH_TEST_ENABLED;
			// A material that reads the stencil buffer must stay in the alpha pass; depth_prepass_alpha asks for the blend.
			bool reads_stencil = stencil_enabled && (stencil_flags & STENCIL_FLAG_READ);
			return !uses_blend_alpha && !uses_depth_prepass_alpha && !has_read_screen_alpha && !no_depth_draw && !no_depth_test && !reads_stencil;
		}

		_FORCE_INLINE_ bool uses_depth_in_alpha_pass() const {
			bool no_depth_draw = depth_draw == DEPTH_DRAW_DISABLED;
			bool no_depth_test = depth_test != DEPTH_TEST_ENABLED;
			return (uses_depth_prepass_alpha || uses_alpha_antialiasing) && !(no_depth_draw || no_depth_test);
		}

		// RT-side alpha-pass helpers; fall back to raster when no divergence.
		_FORCE_INLINE_ bool rt_uses_alpha_pass() const {
			if (!rt) {
				return uses_alpha_pass();
			}
			if (rt->force_opaque) {
				return false;
			}
			if (rt->force_transparent) {
				return true;
			}
			// Screen/depth reads are shimmed in RT; they do not force transparency.
			bool has_base_alpha = rt->uses_alpha && (!rt->uses_alpha_clip || rt->uses_alpha_antialiasing);
			bool has_blend_alpha = rt->uses_blend_alpha;
			bool has_alpha = has_base_alpha || has_blend_alpha;
			bool no_depth_draw = rt->depth_draw == DEPTH_DRAW_DISABLED;
			bool no_depth_test = rt->depth_test != DEPTH_TEST_ENABLED;
			return has_alpha || no_depth_draw || no_depth_test;
		}

		// uses_alpha_pass_for_alpha_antialiasing_only() as the path tracer classifies the material: an alpha scissor or
		// alpha hash material that rt_uses_alpha_pass() gives to the raster transparent pass for its alpha antialiasing
		// only. Without it, the path tracer would trace it as any other cut-out.
		_FORCE_INLINE_ bool rt_uses_alpha_pass_for_alpha_antialiasing_only() const {
			if (!rt) {
				return uses_alpha_pass_for_alpha_antialiasing_only();
			}
			if (rt->force_opaque || rt->force_transparent || !rt->uses_alpha || !rt->uses_alpha_clip || !rt->uses_alpha_antialiasing) {
				return false;
			}
			bool no_depth_draw = rt->depth_draw == DEPTH_DRAW_DISABLED;
			bool no_depth_test = rt->depth_test != DEPTH_TEST_ENABLED;
			return !rt->uses_blend_alpha && !rt->uses_depth_prepass_alpha && !no_depth_draw && !no_depth_test;
		}

		_FORCE_INLINE_ RTBlendClass rt_blend_class() const {
			if (!rt_uses_alpha_pass()) {
				return RT_BLEND_OPAQUE;
			}
			const int bm = rt ? rt->blend_mode : blend_mode;
			const DepthDraw rt_depth_draw = rt ? rt->depth_draw : depth_draw;
			// Depth-writing transparency must be visited in deterministic
			// front-to-back order so its nearest hit can stop traversal.
			if (rt_depth_draw == DEPTH_DRAW_ALWAYS) {
				return RT_BLEND_MIX;
			}
			switch (bm) {
				case BLEND_MODE_ADD:
				case BLEND_MODE_SUB:
					return RT_BLEND_ACCUM;
				case BLEND_MODE_OIT:
					return RT_BLEND_OIT;
				case BLEND_MODE_MUL: // Orders against Mix; peels as tinted transmittance.
				default: // MIX / PREMULT / A2C / depth-prepass.
					return RT_BLEND_MIX;
			}
		}

		_FORCE_INLINE_ bool rt_depth_draw_always() const {
			return (rt ? rt->depth_draw : depth_draw) == DEPTH_DRAW_ALWAYS;
		}

		_FORCE_INLINE_ bool rt_uses_depth_in_alpha_pass() const {
			if (!rt) {
				return uses_depth_in_alpha_pass();
			}
			bool no_depth_draw = rt->depth_draw == DEPTH_DRAW_DISABLED;
			bool no_depth_test = rt->depth_test != DEPTH_TEST_ENABLED;
			return (rt->uses_depth_prepass_alpha || rt->uses_alpha_antialiasing) && !(no_depth_draw || no_depth_test);
		}

		_FORCE_INLINE_ RSE::CullMode rt_cull_mode() const {
			return rt ? rt->cull_mode : cull_mode;
		}

		_FORCE_INLINE_ bool rt_reflection_disabled(const RTClassification *p_rt) const {
			return pathtracing_reflected_disabled || (p_rt && p_rt->pathtracing_reflected_disabled);
		}

		bool rt_reflection_compatible(const RTClassification *p_rt) const;
		RTReflection classify_reflection(const RTClassification *p_rt, bool p_auto_reflect_effects) const;

		_FORCE_INLINE_ RTReflection rt_reflection() const {
			return rt ? rt->reflected_effect : reflected_effect;
		}

		_FORCE_INLINE_ bool rt_reflected() const {
			return rt_reflection() == RT_REFLECTION_ALWAYS;
		}

		// Whether a GPUParticles3D draw pass with this shader can be a reflected effect. Nothing evaluates vertex() for a
		// particle: one it turns to the camera, resizes or moves would be reflected as its bare mesh (a 3 cm ember drawn in
		// a 1 m quad, as 1 m). It is left out, unless a billboard render mode says how the particles are placed.
		_FORCE_INLINE_ bool rt_reflects_particles() const {
			return (rt ? rt->blend_mode : blend_mode) == BLEND_MODE_ADD && (billboard.is_camera_dependent() || !(uses_vertex || uses_position || writes_modelview_or_projection));
		}

		_FORCE_INLINE_ bool rt_emitter() const {
			return (rt ? rt->uses_emission : uses_emission) && !rt_reflection_disabled(rt);
		}

		_FORCE_INLINE_ DepthTest rt_depth_test() const {
			return rt ? rt->depth_test : depth_test;
		}

		// A surface of the raster transparent pass with this shader is left out of the path tracer's TLAS
		// (RenderRaytracing::_front_layer_skipped()): unshaded, it has no reflection; drawn without the depth test, it is not
		// where its triangles are (a volume or decal projected from the depth buffer); or its shader opts out.
		_FORCE_INLINE_ bool rt_front_layer_skipped(RTReflection p_reflection) const {
			return unshaded || p_reflection == RT_REFLECTION_ALWAYS || (rt && rt->unshaded && rt_reflection_disabled(rt)) || front_layer_reflection_disabled || rt_depth_test() != DEPTH_TEST_ENABLED;
		}

		_FORCE_INLINE_ bool rt_front_layer_skipped() const {
			return rt_front_layer_skipped(rt_reflection());
		}

		_FORCE_INLINE_ bool uses_unmodified_shadow_geometry() const {
			return !uses_particle_trails && !writes_modelview_or_projection && !uses_vertex && !uses_position && !uses_discard && !uses_depth_prepass_alpha && !uses_alpha_clip && !uses_alpha_antialiasing && !uses_point_size && !uses_world_coordinates && !billboard.is_camera_dependent() && !wireframe && !uses_z_clip_scale && !stencil_enabled;
		}

		_FORCE_INLINE_ bool uses_shared_shadow_material() const {
			return cull_mode == RSE::CULL_MODE_BACK && uses_unmodified_shadow_geometry();
		}

		// The surfaces RenderForwardClustered::_mesh_compile_pipelines_for_surface() compiled this shader's pipelines for,
		// with what their pipeline keys take from them (formats, primitives and the surface's passes) and no pointer to
		// them: when a global requirement appears later (motion vectors, once a view resolves temporally), their pipelines
		// are compiled for it too, though the meshes and instances that asked may be gone (a game's prewarm under its
		// loading screen, before its upscaler runs). Their pipelines would otherwise be compiled at the next draw.
		struct PrecompiledSurface {
			uint64_t format = 0;
			uint64_t shadow_format = 0;
			uint32_t flags = 0; // RenderForwardClustered::SurfacePipelineData's primitives and booleans, packed.

			bool operator==(const PrecompiledSurface &p_other) const {
				return format == p_other.format && shadow_format == p_other.shadow_format && flags == p_other.flags;
			}
			static uint32_t hash(const PrecompiledSurface &p_surface) {
				uint32_t h = hash_murmur3_one_64(p_surface.format);
				h = hash_murmur3_one_64(p_surface.shadow_format, h);
				return hash_fmix32(hash_murmur3_one_32(p_surface.flags, h));
			}
		};
		Mutex precompiled_surfaces_mutex; // Mesh loads add to the set from their own threads.
		HashSet<PrecompiledSurface, PrecompiledSurface> precompiled_surfaces;
		// The surfaces' pipelines are to be compiled for the requirements that changed, once the shader is compiled
		// (RenderForwardClustered::_update_precompiled_surfaces(), render thread).
		bool precompiled_surfaces_update = false;

		virtual void set_code(const String &p_Code) override;
		virtual void set_code_rt(const String &p_code_rt) override;
		virtual bool requires_custom_rt_hit_group() const override;

		virtual bool is_animated() const override;
		virtual bool casts_shadows() const override;
		virtual RenderingServerTypes::ShaderNativeSourceCode get_native_source_code() const override;
		virtual Pair<ShaderRD *, RID> get_native_shader_and_version() const override;
		uint16_t _get_shader_version(PipelineVersion p_pipeline_version, uint32_t p_color_pass_flags, bool p_ubershader) const;
		RID _get_shader_variant(uint16_t p_shader_version) const;
		void _clear_vertex_input_mask_cache();
		RID get_shader_variant(PipelineVersion p_pipeline_version, uint32_t p_color_pass_flags, bool p_ubershader) const;
		uint64_t get_vertex_input_mask(PipelineVersion p_pipeline_version, uint32_t p_color_pass_flags, bool p_ubershader);
		RD::PolygonCullMode get_cull_mode_from_cull_variant(CullVariant p_cull_variant);
		bool is_valid() const;
		// A surface of this material can be drawn by the path tracer's transparent pass: its on-demand RT shadow group is
		// compiled (now if a view traces already, else once one does). Never waits. True the first time.
		bool request_rt_shadows_groups();
		// Viewport.ray_traced_shadows traces the opaque surfaces' shadows from the depth buffer, so from the drawn point: a
		// material that lights another one (LIGHT_VERTEX) traces its own in the opaque pass, as the transparent surfaces do.
		_FORCE_INLINE_ bool traces_opaque_shadows() const {
			return uses_light_vertex && !unshaded;
		}
		// Its surfaces can be drawn with a lightmap / by the material pass: those on-demand advanced groups are compiled for
		// it (now if enabled, else once they are). Never waits.
		void request_advanced_groups(bool p_lightmap, bool p_material);

		SelfList<ShaderData> shader_list_element;
		ShaderData();
		virtual ~ShaderData();
	};

	SelfList<ShaderData>::List shader_list; // Under singleton_mutex: the loading threads add the shaders they create.
	// The shaders that exist now, to go through in the render thread without the mutex, which compile_pipeline() and set_code()
	// take too. Only the render thread frees a shader's data, so they stay valid there. A loading thread may still be creating
	// one (ShaderData::code_lock).
	LocalVector<ShaderData *> get_shaders() const;

	RendererRD::MaterialStorage::ShaderData *_create_shader_func();
	static RendererRD::MaterialStorage::ShaderData *_create_shader_funcs() {
		return static_cast<SceneShaderForwardClustered *>(singleton)->_create_shader_func();
	}

	struct MaterialData : public RendererRD::MaterialStorage::MaterialData {
		ShaderData *shader_data = nullptr;
		RID uniform_set;
		uint64_t last_pass = 0;
		uint32_t index = 0;
		RID next_pass;
		uint8_t priority;
		virtual void set_render_priority(int p_priority);
		virtual void set_next_pass(RID p_pass);
		virtual bool update_parameters(const HashMap<StringName, Variant> &p_parameters, bool p_uniform_dirty, bool p_textures_dirty);
		virtual ~MaterialData();
	};

	RendererRD::MaterialStorage::MaterialData *_create_material_func(ShaderData *p_shader);
	static RendererRD::MaterialStorage::MaterialData *_create_material_funcs(RendererRD::MaterialStorage::ShaderData *p_shader) {
		return static_cast<SceneShaderForwardClustered *>(singleton)->_create_material_func(static_cast<ShaderData *>(p_shader));
	}

	SceneForwardClusteredShaderRD shader;
	ShaderCompiler compiler;
	bool emulate_point_size = false;
	// The device has opacity micromaps: the transparent pass' ray queries use SHADER_GROUP_RT_SHADOWS_OPACITY_MICROMAPS.
	bool rt_shadows_opacity_micromaps = false;
	bool depth_prepass_enabled = false;
	// GODOT_ADVANCED_GROUPS_SPLIT=0 (AdvancedFeature).
	bool advanced_groups_split = true;

	RID default_shader;
	RID default_material;
	RID overdraw_material_shader;
	RID overdraw_material;
	RID debug_shadow_splits_material_shader;
	RID debug_shadow_splits_material;
	RID default_shader_rd;
	RID default_shader_rt_shadows_rd; // Its render pass uniform set has the TLAS; set by enable_rt_shadows_shader_group().
	RID default_multiview_shader_rd; // This is lazily initialized, use "get_default_shader_rd" instead.
	RID default_shader_sdfgi_rd;

	RID default_vec4_xform_buffer;
	RID default_vec4_xform_uniform_set;
	RID default_material_feedback_buffer;

	RID shadow_sampler;

	RID default_material_uniform_set;
	ShaderData *default_material_shader_ptr = nullptr;

	RID overdraw_material_uniform_set;
	ShaderData *overdraw_material_shader_ptr = nullptr;

	RID debug_shadow_splits_material_uniform_set;
	ShaderData *debug_shadow_splits_material_shader_ptr = nullptr;

	ShaderSpecialization default_specialization = {};

	uint32_t pipeline_compilations[RSE::PIPELINE_SOURCE_MAX] = {};

	SceneShaderForwardClustered();
	~SceneShaderForwardClustered();

	void init(const String p_defines);
	void set_default_specialization(const ShaderSpecialization &p_specialization);
	// p_features: AdvancedFeature bits (see there for who enables which). p_needs_multiview: the multiview group too.
	void enable_advanced_shader_groups(uint32_t p_features, bool p_needs_multiview = false);
	void enable_oit_shader_group(bool p_needs_multiview = false);
	bool is_multiview_shader_group_enabled() const;
	bool is_cube_layered_shader_group_enabled() const;
	// The transparent pass of the path tracer, once a view traces: compiled for every material then. Needs ray queries.
	// p_for_baking: the shader baker's, both groups (with and without opacity micromaps), whatever this device has.
	void enable_rt_shadows_shader_group(bool p_for_baking = false);
	bool is_rt_shadows_shader_group_enabled() const;
	// The same with separate specular, for raster's opaque pass (ShaderData::traces_opaque_shadows()).
	void enable_rt_shadows_separate_specular_shader_group(bool p_for_baking = false);
	// The path tracer's vertex capture: compiled for every material once it is on. Needs vertex pipeline stores.
	void enable_rt_capture_shader_group();
	bool is_rt_capture_shader_group_enabled() const;
	uint32_t get_pipeline_compilations(RSE::PipelineSource p_source);
	RID get_default_shader_rd(bool p_is_multiview = false);
};

} // namespace RendererSceneRenderImplementation
