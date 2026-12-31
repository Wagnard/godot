/**************************************************************************/
/*  scene_shader_raytracing.h                                             */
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

#include "core/object/worker_thread_pool.h"
#include "core/templates/local_vector.h"
#include "servers/rendering/renderer_rd/pipeline_hash_map_rd.h"
#include "servers/rendering/renderer_rd/renderer_scene_render_rd.h" // IWYU pragma: keep
#include "servers/rendering/renderer_rd/shaders/raytracing/raytracing_displace.glsl.gen.h"
#include "servers/rendering/renderer_rd/shaders/raytracing/raytracing_omm_bake.glsl.gen.h"
#include "servers/rendering/renderer_rd/shaders/raytracing/scene_raytracing_raygen.glsl.gen.h"

namespace RendererSceneRenderImplementation {

class SceneShaderRaytracing {
private:
	static SceneShaderRaytracing *singleton;
	static Mutex singleton_mutex;

public:
	enum ShaderGroup {
		SHADER_GROUP_BASE, // Always compiled at the beginning.
		SHADER_GROUP_ADVANCED,
		SHADER_GROUP_MULTIVIEW,
		SHADER_GROUP_ADVANCED_MULTIVIEW,
	};

	enum ShaderVersion {
		SHADER_VERSION_OPAQUE, // Single simplified opaque pass
		SHADER_VERSION_MAX
	};

	enum ShaderColorPassFlags {
		SHADER_COLOR_PASS_FLAG_NONE = 0 // Simplified: no flags needed
	};

	enum PipelineVersion {
		PIPELINE_VERSION_OPAQUE, // Single simplified opaque pass
		PIPELINE_VERSION_MAX
	};

	// A member of the material's uniform buffer, as raster's MaterialData::update_uniform_buffer() fills it: instance
	// uniforms live in the global buffer (the parser leaves their order at 0, the first material uniform's slot).
	static inline bool is_material_buffer_uniform(const ShaderLanguage::ShaderNode::Uniform &p_uniform, const Vector<uint32_t> &p_uniform_offsets) {
		return !ShaderLanguage::is_sampler_type(p_uniform.type) && p_uniform.scope != ShaderLanguage::ShaderNode::Uniform::SCOPE_INSTANCE &&
				p_uniform.order >= 0 && p_uniform.order < (int)p_uniform_offsets.size();
	}

	// Its size in that buffer, as ShaderCompiler lays it out: a global is an index into the global buffer, an array is
	// padded to 16 bytes per element.
	static inline uint32_t material_buffer_uniform_size(const ShaderLanguage::ShaderNode::Uniform &p_uniform) {
		if (p_uniform.scope == ShaderLanguage::ShaderNode::Uniform::SCOPE_GLOBAL) {
			return ShaderLanguage::get_datatype_size(ShaderLanguage::TYPE_UINT);
		}
		const uint32_t size = ShaderLanguage::get_datatype_size(p_uniform.type);
		if (p_uniform.array_size <= 0) {
			return size;
		}
		const uint32_t array_bytes = size * p_uniform.array_size;
		const uint32_t granule = 16 * p_uniform.array_size;
		return (array_bytes + granule - 1) / granule * granule;
	}

	enum PipelineColorPassFlags {
		PIPELINE_COLOR_PASS_FLAG_NONE = 0 // Simplified: no flags needed
	};

	// Raytracing specialization constant flags (must match shader RT_FLAG_* defines): each combination is a pipeline of its
	// own, its hit groups compiled again. Only what changes the code goes here; the sample count and the bounces are read
	// from the parameters buffer (RT_PARAM_*) and the fog from the scene data, so changing them keeps the pipeline.
	enum RaytracingFlags {
		RT_FLAG_NONE = 0,
		RT_FLAG_DEBUG_VIS_ENABLED = (1 << 0),
		RT_FLAG_DLSS_RR_ENABLED = (1 << 1),
		// The raygen splits the light of the surfaces the camera sees into diffuse and specular for NRD (PT_DENOISER_NRD_REBLUR).
		// (1 << 2) was the fog until it was read from the scene data (SCENE_DATA_FLAGS_USE_FOG).
		RT_FLAG_NRD_ENABLED = (1 << 2),
		RT_FLAG_SER_ENABLED = (1 << 3),
		// rendering/pathtracing/use_simple_shadows (USE_RAY_QUERY_SHADOWS, a historical name: no ray query since
		// PT-FAST-SHADOWS-SBT-FIXES): the shadow rays take the shadow ray type, hit group 0's generic alpha test
		// (hit_sbt_records_per_slot()). Changes the ray generation shader, the hit SBT's layout and the pipeline (the shadow
		// hit group), not the hit stages of the slots.
		RT_FLAG_RAY_QUERY_SHADOWS_ENABLED = (1 << 4),
		// The device has opacity micromaps: rays and ray queries are allowed to meet them (RT_OPACITY_MICROMAPS). A flag,
		// not a define of every program, so the shader baker bakes both (an editor's device is not the player's).
		RT_FLAG_OPACITY_MICROMAPS = (1 << 5),
		// With RT_FLAG_DLSS_RR_ENABLED only: the raygen writes Ray Reconstruction's specular motion vectors
		// (rendering/pathtracing/specular_motion_vectors, DLSS_RR_SPECULAR_MOTION_VECTORS). A project setting, as
		// RT_FLAG_RAY_QUERY_SHADOWS_ENABLED: off, the other variants keep their code unchanged.
		RT_FLAG_DLSS_RR_SPECULAR_MOTION_VECTORS = (1 << 6),
		// Transparent surfaces filter the light of the shadow rays (rendering/pathtracing/transparent_shadows,
		// RT_TRANSPARENT_SHADOWS): their any-hit shaders and the shadow rays carry a transmittance. A project setting too.
		RT_FLAG_TRANSPARENT_SHADOWS = (1 << 7),
		// rendering/pathtracing/decals is not All Hits (RT_DECAL_MODE): the closest hits leave the decals out past the path
		// vertices the mode keeps (RT_PARAM_FLAG_DECALS_SINGULAR_ONLY picks which); All Hits keeps the other variants'
		// code unchanged. A project setting too.
		RT_FLAG_DECAL_MODE = (1 << 8),
		// Environment.RT_DEBUG_TIMING_HEATMAP where the device has a shader clock (Vulkan's shaderDeviceClock): the raygen
		// writes the clock ticks each pixel took (RT_TIMING_ENABLED, binding 46) over normal path tracing. As
		// RT_FLAG_DEBUG_VIS_ENABLED, a define of its own variant, never baked.
		RT_FLAG_TIMING_ENABLED = (1 << 9),
		// rendering/pathtracing/max_transparency_layers above 0 (RT_TRANSPARENCY_PEELING): the camera rays peel the front
		// layer's transparent surfaces into the image (how many: RT_PARAM_FLAG_PEEL_LAYERS), which the raster transparent pass
		// then leaves out; 0 keeps the other variants' code unchanged. A project setting too.
		RT_FLAG_TRANSPARENCY_PEELING = (1 << 10),
		// rendering/pathtracing/shadow_groups (RT_SHADOW_GROUPS): Light3D.shadow_caster_mask and SELF_SHADOWING; each light's
		// shadow rays take its instance inclusion mask (RT_LightData::shadow_ray_masks, RTShadowGroups) instead of
		// RT_MASK_SHADOW. A project setting too, on by default (raster follows both).
		RT_FLAG_SHADOW_GROUPS = (1 << 11),
		// rendering/pathtracing/specular_energy_compensation (RT_SPECULAR_ENERGY_COMPENSATION): the specular lobe gets
		// raster's multiple scattering energy compensation from its DFG LUT (binding 47). A project setting too, off by
		// default: the other variants keep their code unchanged.
		RT_FLAG_SPECULAR_ENERGY_COMPENSATION = (1 << 12),
		// rendering/pathtracing/raster_brdf (RT_RASTER_BRDF): raster's BRDF, the materials' diffuse and specular modes
		// (material flags RT_MAT_DIFFUSE_MODE_SHIFT / RT_MAT_SPECULAR_MODE_SHIFT), Hammon's G2 (raster's V_GGX), diffuse and
		// specular added without (1 - F). A project setting too, off by default: the other variants keep their code unchanged.
		RT_FLAG_RASTER_BRDF = (1 << 13),
		// rendering/pathtracing/nrd_direct_light_denoising (NRD_DIRECT_LIGHT), with RT_FLAG_NRD_ENABLED: the light choice's
		// diffuse light at the primary hits in a signal of its own (binding 49), denoised by NRD's second ReBLUR. Injected
		// into the raygen stage only (_build_variant_compile_context()): the hit groups and every other variant keep their
		// code. A project setting too, on by default; the shader baker bakes the variant the export preset picks.
		RT_FLAG_NRD_DIRECT_LIGHT = (1 << 14),
		// rendering/pathtracing/ray_cones (RT_RAY_CONES): the raygen carries each path's ray cone (its pixel's footprint,
		// changed by the lobes it bounced in and the curvature of the surfaces it bounced on) and sends it in the
		// payload's hit_t; the closest hits read their textures at the mip level of its footprint and return their
		// surface's curvature spread in 8 bits of the payload's AO word. A project setting too, on by default; without it
		// the variants keep the code they had before it. The shader baker bakes the variant the export preset picks.
		RT_FLAG_RAY_CONES = (1 << 15),
	};

	// rendering/pathtracing/decals: which path vertices receive decals.
	enum RTDecalMode {
		RT_DECAL_MODE_ALL_HITS = 0, // Every hit, as raster applies them wherever it shades (the default).
		RT_DECAL_MODE_SKIP_AFTER_DIFFUSE = 1, // Until the path's first diffuse bounce.
		RT_DECAL_MODE_SINGULAR_ONLY = 2, // Camera hits and mirror-like reflections only (SINGULAR_ROUGHNESS_MAX).
	};

	// Only the ray generation shaders trace (every path, shadow, motion and front layer ray, and hit object invokes): no
	// closest hit, any-hit or miss shader traces since the raygen shades (PT-SHADE-IN-RAYGEN-FIXES). The DXR spec asks for
	// the lowest limit the pipeline needs ("Ray recursion limit"), as RTXPT, Falcor and Cycles set it.
	constexpr static uint32_t RT_MAX_RECURSION_DEPTH = 1;

	// Pathtracing parameter indices for the float[16] params buffer.
	// Must match RT_PARAM_* defines in raytracing_inc.glsl.
	static constexpr int RT_PARAM_VIS_MODE = 0;
	static constexpr int RT_PARAM_SAMPLE_COUNT = 1;
	static constexpr int RT_PARAM_MAX_BOUNCES = 2;
	static constexpr int RT_PARAM_DENOISER = 3;
	static constexpr int RT_PARAM_FRONT_LAYER_COUNT = 4;
	static constexpr int RT_PARAM_DECAL_COUNT = 5;
	static constexpr int RT_PARAM_PROCEDURAL_MASKS = 6; // RT_INSTANCE_MASK_PROCEDURAL_* bits in the TLAS this frame.
	static constexpr int RT_PARAM_ENV_SAMPLING = 7; // 1: the sky sampling distribution (binding 40) was built this frame.
	static constexpr int RT_PARAM_BACKGROUND_COLOR = 8; // 8-10: linear RGB, with the background energy.
	static constexpr int RT_PARAM_BACKGROUND_COLOR_USED = 11;
	static constexpr int RT_PARAM_REFLECTION_BACKGROUND = 12; // 1: REFLECTION_SOURCE_BG with a color background.
	// RT_PARAM_FLAG_* bits: switches changed at runtime, read by the shaders (not in the pipeline variant key, so toggling
	// one rebuilds nothing). The 16 slots are all taken: a later live switch takes the next bit here.
	static constexpr int RT_PARAM_FLAGS = 13;
	static constexpr uint32_t RT_PARAM_FLAG_LIGHT_SAMPLING_RIS = 1u << 0; // rendering/pathtracing/light_sampling_ris.
	static constexpr uint32_t RT_PARAM_FLAG_RUSSIAN_ROULETTE = 1u << 1; // rendering/pathtracing/russian_roulette.
	// rendering/pathtracing/decals Singular Only, else Skip After Diffuse: read in the RT_FLAG_DECAL_MODE variant only.
	static constexpr uint32_t RT_PARAM_FLAG_DECALS_SINGULAR_ONLY = 1u << 2;
	// rendering/pathtracing/quality_preset Performance: the path rays after a diffuse or rough bounce, the sky visibility
	// rays and the shadow rays of the hits they reach are traced opaque (no any-hit shader). Raygen only.
	static constexpr uint32_t RT_PARAM_FLAG_PERFORMANCE = 1u << 3;
	// Bits 4-7: the light buffer index + 1 of the sun whose shadow NRD's SIGMA denoises (0: none), read in the
	// RT_FLAG_NRD_ENABLED variant only (RenderRaytracing::update_uniform_set()).
	static constexpr uint32_t RT_PARAM_FLAG_NRD_SUN_SHIFT = 4;
	static constexpr uint32_t RT_PARAM_FLAG_NRD_SUN_MASK = 0xFu;
	// Bits 8-14: rendering/pathtracing/max_transparency_layers (0-64), read in the RT_FLAG_TRANSPARENCY_PEELING variant only.
	static constexpr uint32_t RT_PARAM_FLAG_PEEL_LAYERS_SHIFT = 8;
	static constexpr uint32_t RT_PARAM_FLAG_PEEL_LAYERS_MASK = 0x7Fu;
	static constexpr int RT_PARAM_LIGHT_COUNT = 14;
	static constexpr int RT_PARAM_FRAME_INDEX = 15;

	// The bounces a path may take (RT_PARAM_MAX_BOUNCES).
	static constexpr int RT_MAX_BOUNCES = 8;

	// The rt_flags from pathtracing environment settings.
	// `p_environment` may be invalid (RT active with no pathtracing environment).
	static uint32_t compute_rt_flags(RID p_environment);

	struct ShaderSpecialization {
		union {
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

			uint32_t packed_0;
		};

		union {
			struct {
				uint32_t multimesh : 1;
				uint32_t multimesh_format_2d : 1;
				uint32_t multimesh_has_color : 1;
				uint32_t multimesh_has_custom_data : 1;
			};

			uint32_t packed_1;
		};

		uint32_t packed_2;
	};

	struct UbershaderConstants {
		union {
			struct {
				uint32_t cull_mode : 2;
			};

			uint32_t packed_0;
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
			DEPTH_TEST_ENABLED
		};

		enum Cull {
			CULL_DISABLED,
			CULL_FRONT,
			CULL_BACK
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

		struct PipelineKey {
			RD::VertexFormatID vertex_format_id = 0;
			RD::FramebufferFormatID framebuffer_format_id = 0;
			RD::PolygonCullMode cull_mode = RD::POLYGON_CULL_MAX;
			RSE::PrimitiveType primitive_type = RSE::PRIMITIVE_MAX;
			PipelineVersion version = PipelineVersion::PIPELINE_VERSION_MAX;
			uint32_t color_pass_flags = 0;
			ShaderSpecialization shader_specialization = {};
			uint32_t wireframe = false;
			uint32_t ubershader = false;

			uint32_t hash() const {
				uint32_t h = hash_murmur3_one_64(vertex_format_id);
				h = hash_murmur3_one_32(framebuffer_format_id, h);
				h = hash_murmur3_one_32(cull_mode, h);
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

		RID version;
		RID raygen_version;

		static const uint32_t VERTEX_INPUT_MASKS_SIZE = SHADER_VERSION_MAX; // Simplified to just one shader version
		std::atomic<uint64_t> vertex_input_masks[VERTEX_INPUT_MASKS_SIZE] = {};

		Vector<ShaderCompiler::GeneratedCode::Texture> texture_uniforms;

		Vector<uint32_t> ubo_offsets;
		uint32_t ubo_size = 0;

		String code;

		DepthDraw depth_draw = DEPTH_DRAW_OPAQUE;
		DepthTest depth_test = DEPTH_TEST_ENABLED;

		int blend_mode = BLEND_MODE_MIX;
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
		bool uses_particle_trails = false;
		bool uses_normal_map = false;
		bool wireframe = false;

		bool unshaded = false;
		bool uses_vertex = false;
		bool uses_position = false;
		bool uses_sss = false;
		bool uses_transmittance = false;
		bool uses_screen_texture = false;
		bool uses_depth_texture = false;
		bool uses_normal_texture = false;
		bool uses_time = false;
		bool uses_vertex_time = false;
		bool uses_fragment_time = false;
		bool writes_modelview_or_projection = false;
		bool uses_world_coordinates = false;
		bool uses_screen_texture_mipmaps = false;
		Cull cull_mode = CULL_DISABLED;

		uint64_t last_pass = 0;
		uint32_t index = 0;

		_FORCE_INLINE_ bool uses_alpha_pass() const {
			bool has_read_screen_alpha = uses_screen_texture || uses_depth_texture || uses_normal_texture;
			bool has_base_alpha = (uses_alpha && (!uses_alpha_clip || uses_alpha_antialiasing)) || has_read_screen_alpha;
			bool has_blend_alpha = uses_blend_alpha;
			bool has_alpha = has_base_alpha || has_blend_alpha;
			bool no_depth_draw = depth_draw == DEPTH_DRAW_DISABLED;
			bool no_depth_test = depth_test == DEPTH_TEST_DISABLED;
			return has_alpha || has_read_screen_alpha || no_depth_draw || no_depth_test;
		}

		_FORCE_INLINE_ bool uses_depth_in_alpha_pass() const {
			bool no_depth_draw = depth_draw == DEPTH_DRAW_DISABLED;
			bool no_depth_test = depth_test == DEPTH_TEST_DISABLED;
			return (uses_depth_prepass_alpha || uses_alpha_antialiasing) && !(no_depth_draw || no_depth_test);
		}

		_FORCE_INLINE_ bool uses_shared_shadow_material() const {
			bool backface_culling = cull_mode == CULL_BACK;
			return !uses_particle_trails && !writes_modelview_or_projection && !uses_vertex && !uses_position && !uses_discard && !uses_depth_prepass_alpha && !uses_alpha_clip && !uses_alpha_antialiasing && backface_culling && !uses_point_size && !uses_world_coordinates && !wireframe;
		}

		virtual void set_code(const String &p_Code);

		virtual bool is_animated() const;
		virtual bool casts_shadows() const;
		virtual RenderingServerTypes::ShaderNativeSourceCode get_native_source_code() const;
		virtual Pair<ShaderRD *, RID> get_native_shader_and_version() const;
		ShaderVersion _get_shader_version(PipelineVersion p_pipeline_version, uint32_t p_color_pass_flags, bool p_ubershader) const;
		RID _get_shader_variant(ShaderVersion p_shader_version) const;
		void _clear_vertex_input_mask_cache();
		RID get_shader_variant(PipelineVersion p_pipeline_version, uint32_t p_color_pass_flags, bool p_ubershader) const;
		RID get_raygen_shader_variant() const;
		uint64_t get_vertex_input_mask(PipelineVersion p_pipeline_version, uint32_t p_color_pass_flags, bool p_ubershader);
		RD::PolygonCullMode get_cull_mode_from_cull_variant(CullVariant p_cull_variant);
		bool is_valid() const;

		SelfList<ShaderData> shader_list_element;
		ShaderData();
		virtual ~ShaderData();
	};

	SelfList<ShaderData>::List shader_list;

	RendererRD::MaterialStorage::ShaderData *_create_shader_func();
	static RendererRD::MaterialStorage::ShaderData *_create_shader_funcs() {
		return static_cast<SceneShaderRaytracing *>(singleton)->_create_shader_func();
	}

	static SceneShaderRaytracing *get_singleton();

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
		return static_cast<SceneShaderRaytracing *>(singleton)->_create_material_func(static_cast<ShaderData *>(p_shader));
	}

	SceneRaytracingRaygenShaderRD raygen_shader;

	struct TextureUniformInfo {
		StringName name;
		ShaderLanguage::ShaderNode::Uniform::Hint hint = ShaderLanguage::ShaderNode::Uniform::HINT_NONE;
		bool use_color = false;
		bool is_global = false;
		bool is_array = false; // sampler2DArray: index into the texture array table.
		uint32_t buffer_offset = 0; // Stored as bindless index in UBO
	};

	// Preprocessed custom HG GLSL (templates filled per compile). One entry per slot, all variants.
	struct CustomShaderEntry {
		String name; // The shader's path, for messages.
		String defines; // The compiler's defines the RT templates honor (vertex space).
		String vertex_code;
		String fragment_code;
		String fragment_globals;
		String intersection_code;
		String intersection_globals;
		String uniform_members; // GLSL struct members for uniform buffer
		uint32_t uniform_total_size = 0;
		Vector<uint32_t> uniform_offsets;
		HashMap<StringName, ShaderLanguage::ShaderNode::Uniform> uniforms;
		Vector<TextureUniformInfo> texture_uniforms; // Sampler2D packed as bindless indices after UBO
		bool uses_alpha_clip = false; // Writes ALPHA_SCISSOR_THRESHOLD; needs per-HG any-hit
		bool uses_alpha = false; // Uses ALPHA: with RT_FLAG_TRANSPARENT_SHADOWS, its any-hit filters the shadow rays.
		bool writes_vertex = false; // vertex() moves VERTEX or writes MODELVIEW_MATRIX: the BLAS needs the displaced positions.
		bool writes_modelview = false; // vertex() writes MODELVIEW_MATRIX (billboards): raster draws VERTEX through it.
		bool uses_vertex_time = false;
		bool vertex_reads_camera = false; // vertex() reads the view or projection.
		// vertex() reads a mesh attribute (UV, UV2, COLOR, CUSTOM0-3): the displaced positions follow a game's GPU writes to
		// the attribute buffer (RendererRD::MeshStorage::RT_GPU_WRITTEN_ATTRIBUTE).
		bool vertex_reads_attributes = false;
		Vector<StringName> vertex_global_uniforms; // The global shader parameters (not textures) vertex() may read.
		// The material uniforms (values and textures) vertex() may read: their values key the displaced geometry
		// (RTMaterialData::vertex_inputs_key).
		HashSet<StringName> vertex_material_uniforms;
		Vector<ShaderCompiler::GeneratedCode::Varying> varyings; // Interpolated by the hit shaders on displaced geometry.
		bool is_procedural = false; // Uses intersection shader instead of triangle geometry
		uint32_t alpha_texture_buffer_offset = UINT32_MAX; // Byte offset of hint_alpha texture index in CustomMaterialUniforms UBO; UINT32_MAX if absent
		// Its cut-out can be baked into an opacity micromap per surface (rt_alpha_dependencies()); COLOR reaches it.
		bool alpha_bakeable = false;
		bool alpha_reads_color = false;
		// The material uniforms its cut-out reads (rt_alpha_dependencies()): their values key its opacity micromaps.
		HashSet<StringName> alpha_uniforms;
	};

	// 128-bit identity (dual hash64 with distinct salt). Treated as source equality.
	struct SourceHash128 {
		uint64_t a = 0;
		uint64_t b = 0;
		bool operator==(const SourceHash128 &p_o) const { return a == p_o.a && b == p_o.b; }
		bool is_zero() const { return a == 0 && b == 0; }
	};
	struct SourceHash128Hasher {
		static _FORCE_INLINE_ uint32_t hash(const SourceHash128 &p_h) {
			// Mix both halves so a-only collisions don't create bucket pile-ups.
			// Constant: integral part of the Golden Ratio's fractional part 0.61803398875… multiplied by 2^64
			return hash_one_uint64(p_h.a ^ (p_h.b * 0x9E3779B97F4A7C15ULL));
		}
	};

	enum class HGState : uint8_t {
		Empty,
		Pending, // Preprocessed; SPIR-V compile not done for this bundle yet.
		Ready, // Per-HG RID valid; next rebuild will publish.
		Failed, // Permanent compile failure for this slot in this bundle.
	};

	// Append-only by source hash. Index 0 = default HG.
	struct HitGroupSlot {
		SourceHash128 source_hash;
		HGState state = HGState::Empty;
		CustomShaderEntry entry;
		// The TLAS met an instance of it (in or near the view) before its hit group was in the pipeline: built before the
		// slots only precached, the nearest first (request_hit_group()).
		bool requested = false;
		float requested_distance = 0.0f;
		uint64_t requested_frame = 0;
	};

	LocalVector<HitGroupSlot> hit_group_slots;
	uint32_t pipeline_swap_count = 0; // Pipelines rebuilt and swapped in (GODOT_RT_LOG_CACHES).
	// init()'s probe (the RT_FLAG_NONE variant's base) decides it: until its build is done, usable (the views wait for their
	// own variant's base meanwhile, rasterized).
	enum class UsableState : uint8_t {
		PENDING,
		USABLE,
		UNUSABLE,
	};
	UsableState usable_state = UsableState::PENDING;
	HashMap<SourceHash128, uint32_t, SourceHash128Hasher> source_hash_to_slot;

	// One RD RT pipeline variant (rt_flags key). Owns base + per-slot HG shaders (each with the layout stub's RG + miss).
	struct PipelineBundle {
		RID pipeline; // RD::free_rid on swap (deferred internally).
		RID hit_sbt; // RD::free_rid on swap.
		RID base_shader; // Immutable for variant lifetime; uniform_set is bound to this.

		// Parallel to hit_group_slots.
		LocalVector<RID> per_hg_shaders;
		LocalVector<HGState> per_hg_states;

		// Baked into current pipeline (TLAS skip / is_hg_ready_in_bundle).
		LocalVector<bool> live_ready_mask;
		uint32_t live_hg_count = 0;

		// The pipeline's hit group behind each slot's SBT record: the slot's own index after a full build; for hit groups
		// added since (RD::raytracing_pipeline_add_hit_groups()), the index they were appended at. Slots not in the
		// pipeline use empty_group, a hit group with no shader.
		LocalVector<uint32_t> slot_groups;
		uint32_t pipeline_group_count = 0;
		uint32_t empty_group = 0;
		// The variants with a shadow ray type (hit_sbt_records_per_slot() 2): its closest hit's program (its ray generation
		// and miss the layout stub's), and the pipeline's hit group that records 2s + 1 hold (after the slots' and the
		// sentinel in a full build, after the initial pipeline's first two in the initial one).
		RID shadow_hit_group_shader;
		uint32_t shadow_group = 0;
		// Parallel to slot_groups: the pipeline's hit group behind record 2s + 1 of a triangle slot whose cut-out has an
		// any-hit of its own (_material_shadow_any_hit()), that any-hit with the shadow closest hit; UINT32_MAX for the
		// others, which take shadow_group.
		LocalVector<uint32_t> slot_shadow_groups;
		// The front layer pass's program (has_front_layer_pass()): its ray generation stage, its other stages those of a
		// custom hit group's binary (the layout). Null in the peeling variant.
		RID front_layer_shader;
		RID probe_shader; // RT_PROBE_PASS, with the same layout as the camera.
		RD::HitShaderBindingTableRange hit_sbt_range = 0;
		uint32_t hit_sbt_capacity = 0; // Material slots in hit_sbt_range, hit_sbt_records_per_slot() records each.

		bool dirty = false;
		bool initial_pipeline_built = false;
		// The frame a view last traced with it (-1: never, as init()'s probe); only bundles in use are rebuilt.
		int64_t last_used_frame = -1;
		// The frame a view last asked for it (request_pipeline_bundle()) while it could not trace with it yet (its base still
		// building): the view traced another variant or was rasterized. Counted as pending until a view traces with it.
		int64_t last_requested_frame = -1;
	};

	HashMap<uint32_t, PipelineBundle> pipeline_bundles;

	// A variant's base built on RenderingCompilationPool (_base_build_worker()): its program (ray generation, miss and hit
	// group 0, through the binary cache) and its first pipeline, with hit group 0 only. Adopted by the render thread
	// (_finish_base_build()), which makes its shader binding table. Unreal's non-blocking ray tracing pipeline creation
	// (ERayTracingPipelineCacheFlags::NonBlocking): the frame never waits for it.
	struct BaseBuild;
	HashMap<uint32_t, BaseBuild *> base_builds; // In flight, by variant.
	HashSet<uint32_t> failed_base_variants; // Their base failed: not built again (the views stay rasterized).
	void _start_base_build(uint32_t p_rt_flags);
	void _build_base(BaseBuild *p_build) const;
	static void _base_build_worker(void *p_userdata);
	// Waits for its worker if needed (only at shutdown: drain_completed_compiles() adopts finished builds), then installs
	// its result into its variant's bundle.
	void _finish_base_build(BaseBuild *p_build);
	void _join_base_builds_for_shutdown();
	static bool _async_base_builds();

	// Single-lane async bundle rebuild (worker: SPIR-V + raytracing_pipeline_create; main: SBT + swap).
	struct PipelineBuildTask;
	struct CompileLane {
		Mutex mutex;
		PipelineBuildTask *current = nullptr;
		LocalVector<PipelineBuildTask *> queue;
	};

	// 0 for the default hit group; r_failed: the material's shader cannot run in a hit group (an unsupported texture type,
	// a compile error), so the default one stands in for it.
	uint32_t register_custom_shader(uint32_t p_shader_id, RID p_material, bool *r_failed = nullptr);
	uint32_t register_procedural_shader(uint32_t p_shader_id, RID p_material);

	const CustomShaderEntry *get_custom_shader_entry(uint32_t p_slot_index) const;
	uint32_t get_hit_group_slot_count() const { return hit_group_slots.size(); }
	uint32_t get_pipeline_swap_count() const { return pipeline_swap_count; }

	bool is_hg_ready_in_bundle(uint32_t p_slot_index, uint32_t p_rt_flags) const;
	// The slot's hit group failed to compile for this variant: it will never be ready there (the default one stands in).
	bool is_hg_failed_in_bundle(uint32_t p_slot_index, uint32_t p_rt_flags) const;
	// An instance in the TLAS, p_distance from the camera, waits for this slot's hit group: the next builds take it first.
	void request_hit_group(uint32_t p_slot_index, float p_distance);
	// Hit groups registered but not yet in the pipeline of the variant a view traced with last (0 before any trace):
	// their surfaces trace with the compiling fallback, or not at all for cut-outs. A variant a view waits for (its base
	// still building) counts as its base plus every hit group it will add.
	uint32_t get_pending_hit_group_count() const;

	// Compute pipeline running the slot's vertex() on every vertex (raytracing_displace.glsl); invalid if the slot
	// does not displace or failed to compile, and while it compiles (r_pending then true): these never wait. The compile
	// is started on RenderingCompilationPool at the hit group's precache (precompile_slot_programs()), else here, at
	// first use; until it is done the surface is traced undisplaced, as with a program that failed.
	RID get_displace_pipeline(uint32_t p_slot_index, RID &r_shader, bool *r_pending = nullptr);
	// The program baking a slot's cut-out into opacity micromaps (raytracing_omm_bake.glsl); invalid when the slot's
	// cut-out cannot be baked (CustomShaderEntry::alpha_bakeable) or failed to compile, and while it compiles (r_pending
	// then true: the bake is tried again on a later frame).
	RID get_omm_bake_pipeline(uint32_t p_slot_index, RID &r_shader, bool *r_pending = nullptr);
	// Starts compiling, on a worker, the slot's displacement program and (p_omm_bake) its opacity micromap bake program,
	// those it needs: compiled on the render thread at first use, they stalled the frame its surfaces first appeared in.
	void precompile_slot_programs(uint32_t p_slot_index, bool p_omm_bake);
	void drain_completed_compiles();
	void finalize_custom_shaders();

	// Whether p_rt_flags' base pipeline is built: a view can trace with it. Never waits.
	bool is_pipeline_bundle_ready(uint32_t p_rt_flags) const;
	// Its base failed to build: it never will be.
	bool is_pipeline_bundle_failed(uint32_t p_rt_flags) const { return failed_base_variants.has(p_rt_flags); }
	// A view would trace with p_rt_flags this frame: starts building its base on RenderingCompilationPool unless it is
	// built, building or failed; the view traces another variant or is rasterized meanwhile
	// (RenderForwardClusteredPT::_view_trace_rt_flags()). Built here, waited for, when
	// rendering/pathtracing/async_shader_compilation is off or GODOT_RT_ASYNC_BASE=0.
	void request_pipeline_bundle(uint32_t p_rt_flags);
	// The variant's bundle, invalid (no pipeline) while its base builds (requested then, never waited for).
	// p_mark_used: a view traces with it this frame (its hit groups are then compiled first).
	const PipelineBundle &ensure_pipeline_bundle(uint32_t p_rt_flags, bool p_mark_used = true);

	RID get_raytracing_pipeline(uint32_t p_rt_flags) { return ensure_pipeline_bundle(p_rt_flags).pipeline; }
	RID get_hit_sbt(uint32_t p_rt_flags) { return ensure_pipeline_bundle(p_rt_flags).hit_sbt; }
	// The hit SBT records each material slot has: one per ray type that selects its own hit group (DXR spec "Hit group
	// table indexing", Vulkan "Hit Shader Binding Table Indexing"). The TLAS instance of slot s starts at record
	// s * hit_sbt_records_per_slot() (InstanceContributionToHitGroupIndex / instanceShaderBindingTableRecordOffset); a
	// ray type adds its index (RayContributionToHitGroupIndex / sbtRecordOffset), the geometry multiplier is 0 (every
	// geometry of a BLAS takes its instance's records). Every variant has a second record per slot, the shadow ray type
	// (RT_SHADOW_RAY_TYPE, raytracing_lights_inc.glsl): the shadow hit group (PipelineBundle::shadow_group), a closest hit
	// that writes the hit's distance (and a motion ray's motion) and hit group 0's any-hit, the generic alpha test, instead
	// of the material's own hit group; a cut-out with an any-hit of its own, that any-hit with the same closest hit
	// (PipelineBundle::slot_shadow_groups, _material_shadow_any_hit()); a procedural slot's own (an AABB needs its
	// intersection shader). The ray types
	// adjacent per instance, as the DXR spec lays them out. rendering/pathtracing/use_simple_shadows
	// (RT_FLAG_RAY_QUERY_SHADOWS_ENABLED) traces its shadow rays with it; NRD (RT_FLAG_NRD_ENABLED) its occluder distances
	// (nrd_sigma_occluder_distance()); Ray Reconstruction (RT_FLAG_DLSS_RR_ENABLED) its reflection rays
	// (rt_specular_trace(): the specular hit distance and motion vectors); the variants without SER, and the SER ones under
	// RD::DriverWorkarounds::ser_motion_rays (Intel D3D12, RT_SER_MOTION_RAYS), their motion rays (rt_motion_trace(): the
	// primary motion vectors; PT-SER-MOTION-RAYS-INTEL-WA.md). Kept as a function: the SBT writers handle any count.
	static constexpr uint32_t hit_sbt_records_per_slot(uint32_t /*p_rt_flags*/) {
		return 2u;
	}
	// SBT order. The probe raygen is present even with transparency peeling, which omits the front layer pass.
	static constexpr uint32_t RAYGEN_CAMERA = 0;
	static constexpr uint32_t RAYGEN_PROBE = 1;
	static constexpr uint32_t RAYGEN_FRONT_LAYER = 2;
	static constexpr bool has_front_layer_pass(uint32_t p_rt_flags) {
		return !(p_rt_flags & RT_FLAG_TRANSPARENCY_PEELING);
	}
	RID get_pipeline_base_shader(uint32_t p_rt_flags) { return ensure_pipeline_bundle(p_rt_flags).base_shader; }

	// Uniform set layout shader (same as base_shader).
	RID get_pipeline_shader_rd(uint32_t p_rt_flags) { return ensure_pipeline_bundle(p_rt_flags).base_shader; }

private:
	// Source-hash slot management.
	uint32_t _register_slot(uint32_t p_shader_id, RID p_material, bool p_is_procedural, bool *r_failed = nullptr);
	bool _preprocess_shader(RID p_material, bool p_is_procedural, CustomShaderEntry &r_entry);
	void _strip_texture_globals(String &r_globals, const String &p_tex_name);
	bool _finalize_uniforms_with_textures(CustomShaderEntry &r_entry, const ShaderCompiler::GeneratedCode &p_gen_code, const HashMap<StringName, ShaderLanguage::ShaderNode::Uniform> &p_uniforms, bool p_strip_intersection_globals);

	// Bundle build / rebuild.
	void _bundle_resize_for_slots(PipelineBundle &r_bundle);
	// A variant's first pipeline, hit group 0 only (any thread: RenderingDevice's pipeline creation is thread safe).
	// p_shadow_shader: the shadow hit group's closest hit (PipelineBundle::shadow_hit_group_shader), null without one;
	// p_front_layer_shader: the front layer pass's ray generation (PipelineBundle::front_layer_shader), null without one.
	static RID _create_initial_pipeline(RID p_base_shader, uint32_t p_rt_flags, RID p_shadow_shader, RID p_probe_shader, RID p_front_layer_shader);
	// The pipeline's ray generation shaders, in RAYGEN_* order.
	static LocalVector<RD::PipelineShader> _raygen_shaders(RID p_base_shader, RID p_probe_shader, RID p_front_layer_shader, const Vector<RD::PipelineSpecializationConstant> &p_spec_constants);
	// Its shader binding table, on the render thread; takes p_pipeline (freed on failure).
	bool _install_initial_pipeline(uint32_t p_rt_flags, PipelineBundle &r_bundle, RID p_pipeline);
	// Writes the hit SBT records of p_slot_groups (the pipeline's hit group behind each material slot) from record 0 of
	// p_range, hit_sbt_records_per_slot() records per slot; p_shadow_group: the shadow hit group's index in the pipeline;
	// p_slot_shadow_groups (PipelineBundle::slot_shadow_groups, may be shorter): a slot's own shadow hit group, UINT32_MAX
	// where it takes p_shadow_group.
	Error _hit_sbt_write(RID p_hit_sbt, RD::HitShaderBindingTableRange p_range, uint32_t p_rt_flags, Span<uint32_t> p_slot_groups, uint32_t p_empty_group, uint32_t p_shadow_group, Span<uint32_t> p_slot_shadow_groups = Span<uint32_t>(), RID p_new_pipeline = RID()) const;
	// Whether the shadow ray type of p_rt_flags runs a cut-out's own any-hit (a shadow hit group per such slot), rather than
	// hit group 0's generic alpha test: every variant but rendering/pathtracing/use_simple_shadows', whose shadows trade the
	// material's own cut-out for the generic test on purpose (PT-FAST-SHADOWS-SBT).
	static bool _material_shadow_any_hit(uint32_t p_rt_flags) {
		return !(p_rt_flags & RT_FLAG_RAY_QUERY_SHADOWS_ENABLED);
	}
	void _kick_rebuild_if_idle();
	const PipelineBundle *_get_last_traced_bundle() const;
	// Hit groups compiled or compiling whose slot is not live in p_bundle's pipeline yet.
	uint32_t _get_bundle_pending_hit_group_count(const PipelineBundle &p_bundle) const;

	// Compile lane / worker.
	void _enqueue_build(PipelineBuildTask *p_task);
	void _dispatch_next_locked(); // CompileLane::mutex MUST be held.
	void _build_pipeline_worker(PipelineBuildTask *p_task);
	static void _build_pipeline_worker_static(void *p_userdata);
	void _load_hit_group_from_cache(uint32_t p_index, PipelineBuildTask *p_task);
	void _compile_hit_group(uint32_t p_index, PipelineBuildTask *p_task);
	void _finalize_pipeline_build(PipelineBuildTask *p_task);
	void _free_unused_build_outputs(PipelineBuildTask *p_task);
	void _drain_lane_inline_main_thread();
	void _join_lane_for_shutdown();
	PipelineBuildTask *_make_pipeline_build_task(uint32_t p_rt_flags, PipelineBundle &p_bundle);

	// Eager/late stage assembly bits cached per variant for compile workers.
	struct VariantCompileContext {
		// The variant's own stages: its base shader (ray generation, miss, hit group 0's CH and AH).
		Vector<String> base_sources;
		String base_sources_key;
		// What a custom hit group's binary holds besides its own stages, from the variant's hit stage options alone
		// (_hit_stage_flags()), so that every variant with the same ones shares it: the ray generation and miss stages
		// reduced to their declarations (RT_LAYOUT_STUB), which give the binary the pipeline's layout, and the AH of hit
		// groups without their own. Their SPIR-V is compiled by the first worker that misses the binary cache.
		Vector<String> hit_group_base_sources;
		String hit_group_base_key; // Their hash, part of every hit group's cache key.
		String ch_template; // Template GLSL with /* RT_CUSTOM_* */ markers, from the hit stage options.
		String ah_template;
		String is_template; // With ENABLE_INTERSECTION_SHADERS.
		// The base any-hit for procedural hit groups without their own: their hit attributes are the intersection
		// shader's (ENABLE_INTERSECTION_SHADERS), hit group 0's are a triangle's.
		String ah_procedural_src;
		// The variants with a shadow ray type (hit_sbt_records_per_slot()): its closest hit's program (RT_SHADOW_HIT_GROUP,
		// with hit_group_base_sources' layout stub), shared by the variants with the same hit stages. Empty otherwise.
		Vector<String> shadow_hit_group_sources;
		String shadow_hit_group_key;
		// The front layer pass's program (has_front_layer_pass()): the variant's ray generation stage with
		// RT_FRONT_LAYER_PASS, its other stages hit_group_base_sources' (the layout). Empty in the peeling variant.
		Vector<String> front_layer_sources;
		String front_layer_key;
		Vector<String> probe_sources;
		String probe_key;
	};
	HashMap<uint32_t, VariantCompileContext> variant_compile_contexts;
	HashMap<uint32_t, VariantCompileContext> bake_compile_contexts; // The shader baker's, which create no bundle.
	String bake_driver;
	String bake_displace_template;
	String bake_omm_template;
	void _set_bake_driver(const String &p_driver);

	// The flags of a variant that its hit stages (closest hit, any-hit, intersection) depend on: the others change only its
	// ray generation and miss stages (RT_RAYGEN_ONLY_FLAGS).
	static uint32_t _hit_stage_flags(uint32_t p_rt_flags);
	// A variant's stage sources, with the defines its flags inject; p_layout_stub: its ray generation and miss stages
	// reduced to their declarations. p_ser_motion_rays: RT_SER_MOTION_RAYS in a SER variant's ray generation stage
	// (RD::DriverWorkarounds::ser_motion_rays: the run's device decides it, the shader baker bakes both).
	Vector<String> _variant_stage_sources(uint32_t p_rt_flags, bool p_layout_stub, bool p_ser_motion_rays, const String &p_driver = String());
	bool _build_variant_compile_context(uint32_t p_rt_flags, VariantCompileContext &r_ctx, bool p_ser_motion_rays, const String &p_driver = String());
	// RD::DriverWorkarounds::ser_motion_rays of the run's device (Intel D3D12).
	static bool _device_ser_motion_rays();
	// Its sources only (strings, on the render thread): its base is built by _start_base_build().
	bool _ensure_variant_compile_context(uint32_t p_rt_flags);

	// A custom hit group's own stages, from the variant's templates (ah: empty without the slot's own any-hit, is: empty
	// for a triangle hit group).
	struct HitGroupSources {
		String ch;
		String ah;
		String is;
	};
	// Whether the hit group has an any-hit of its own (the material's fragment code), in the variant of p_rt_flags.
	static bool _custom_any_hit(const CustomShaderEntry &p_entry, uint32_t p_rt_flags);
	static HitGroupSources _hit_group_sources(const CustomShaderEntry &p_entry, const VariantCompileContext &p_ctx, bool p_custom_any_hit);
	String _displace_source(const CustomShaderEntry &p_entry, const String &p_template) const;
	String _omm_bake_source(const CustomShaderEntry *p_entry, const String &p_template) const; // Null: hit group 0's (BaseMaterial3D's alpha).

	RaytracingDisplaceShaderRD displace_shader;
	RID displace_shader_version;
	String displace_template;
	// A compute program compiled and created by a worker (precompile_slot_programs()), adopted by the render thread.
	struct ProgramBuild {
		String source;
		String name;
		RID shader;
		RID pipeline;
		bool succeeded = false;
		bool omm_bake = false; // Its list: omm_bake_programs, else displace_programs.
		uint32_t slot = 0;
		WorkerThreadPool::TaskID task = WorkerThreadPool::INVALID_TASK_ID;
	};
	struct DisplaceProgram {
		RID shader;
		RID pipeline;
		bool failed = false;
		ProgramBuild *build = nullptr; // In flight.
	};
	LocalVector<DisplaceProgram> displace_programs; // Parallel to hit_group_slots.

	// Opacity micromap bakes: the template, and its program per hit group slot (slot 0: BaseMaterial3D's alpha).
	RaytracingOmmBakeShaderRD omm_bake_shader;
	RID omm_bake_shader_version;
	String omm_bake_template;
	LocalVector<DisplaceProgram> omm_bake_programs; // Parallel to hit_group_slots.

	LocalVector<ProgramBuild *> program_builds; // In flight.
	// The binary (through the disk cache), its shader and pipeline: false if any fails.
	bool _create_compute_program(const String &p_source, const String &p_name, RID &r_shader, RID &r_pipeline) const;
	static void _program_build_worker(void *p_userdata);
	void _start_program_build(LocalVector<DisplaceProgram> &r_programs, bool p_omm_bake, uint32_t p_slot_index, const String &p_source, const String &p_name);
	// Waits for its worker if needed (only at shutdown: the frame's callers adopt finished builds), then installs its
	// result into its program.
	void _finish_program_build(ProgramBuild *p_build);
	// get_displace_pipeline() / get_omm_bake_pipeline() after their slot checks: never waits.
	RID _get_program_pipeline(LocalVector<DisplaceProgram> &r_programs, bool p_omm_bake, uint32_t p_slot_index, const CustomShaderEntry *p_entry, RID &r_shader, bool *r_pending);

	bool async_compilation_enabled = true;
	CompileLane compile_lane;

	// The binaries compiled from material code (hit groups, displacement and opacity micromap bake programs) and the
	// variants' base, which ShaderRD does not cache: in <shader cache>/SceneShaderRaytracing, keyed on their full
	// sources, the engine version and the API, as ShaderRD keys its own. Translating them (Mesa's SPIR-V to DXIL on
	// D3D12) took seconds at every launch, the materials traced with a neutral fallback meanwhile.
	String binary_cache_dir; // Empty: no cache (shader cache disabled).
	// Read only, after binary_cache_dir: the binaries the shader baker put in an exported project (ShaderRD's res dir).
	String binary_cache_res_dir;
	String binary_cache_api; // In the file names, as ShaderRD's.
	static String _binary_cache_key(const String &p_name, const Vector<String> &p_sources, const String &p_extra = String());
	Vector<uint8_t> _binary_cache_load(const String &p_key) const;
	void _binary_cache_save(const String &p_key, const Vector<uint8_t> &p_binary) const;
	// One compute program from p_source, through the cache.
	Vector<uint8_t> _compile_compute_binary(const String &p_source, const String &p_name) const;

public:
	// The shader baker (editor/export/shader_baker_export_plugin.cpp) compiles ahead of time the binaries this class
	// builds from GLSL it assembles itself, outside ShaderRD: each variant's base, the hit group of every material, its
	// displacement and opacity micromap bake programs. An exported project reads them from ShaderRD's res dir
	// (res://.godot/shader_cache) under the names the binary cache gives them, after the user's cache.
	struct BakeProgram {
		String cache_key; // _binary_cache_key().
		String name;
		LocalVector<RD::ShaderStage> stages; // In the order the run time compiles them.
		Vector<String> sources; // Parallel to stages.
	};
	// The variants' base programs and hit group 0's opacity micromap bake. p_simple_shadows, p_ser,
	// p_specular_motion_vectors, p_transparent_shadows, p_decal_mode, p_transparency_peeling, p_shadow_groups,
	// p_specular_energy_compensation and p_raster_brdf: the project's rendering/pathtracing/use_simple_shadows,
	// use_shader_execution_reordering, specular_motion_vectors, transparent_shadows, decals other than All Hits,
	// max_transparency_layers above 0, shadow_groups, specular_energy_compensation and raster_brdf.
	// p_nrd_direct_light: the project's rendering/pathtracing/nrd_direct_light_denoising (the NRD variant baked with it).
	// p_ray_cones: the project's rendering/pathtracing/ray_cones.
	void get_bake_programs(const String &p_driver, bool p_simple_shadows, bool p_ser, bool p_specular_motion_vectors, bool p_transparent_shadows, bool p_decal_mode, bool p_transparency_peeling, bool p_shadow_groups, bool p_specular_energy_compensation, bool p_raster_brdf, bool p_nrd_direct_light, bool p_ray_cones, LocalVector<BakeProgram> &r_programs);
	// Assemble programs for a custom spatial material. False leaves this source eligible for
	// another visit if a variant context failed. Already assembled programs can still be baked.
	bool get_material_bake_programs(const String &p_driver, RID p_material, bool p_simple_shadows, bool p_ser, bool p_specular_motion_vectors, bool p_transparent_shadows, bool p_decal_mode, bool p_transparency_peeling, bool p_shadow_groups, bool p_specular_energy_compensation, bool p_raster_brdf, bool p_nrd_direct_light, bool p_ray_cones, bool p_never_traced, LocalVector<BakeProgram> &r_programs);
	// RT_FLAG_NRD_DIRECT_LIGHT when the NRD variant takes it (rendering/pathtracing/nrd_direct_light_denoising, and an NRD
	// install with its programs), else 0. Read every frame.
	static uint32_t nrd_direct_light_flag();
	// rendering/textures/streaming/enabled (read at startup, as the rasterizer's TEXTURE_STREAMING define): the closest hits
	// write texture streaming feedback.
	static bool texture_streaming_feedback();
	static String get_binary_cache_file_name(const String &p_key, const String &p_api);
	static Vector<uint8_t> make_binary_cache_file(const Vector<uint8_t> &p_binary);
	// Null when the path tracer's shaders were never initialized (no Forward+ renderer).
	static SceneShaderRaytracing *get_singleton_if_initialized();

	void invalidate_pipeline_bundles();

	ShaderCompiler compiler;

	RID default_shader;
	RID default_material;
	RID overdraw_material_shader;
	RID overdraw_material;
	RID debug_shadow_splits_material_shader;
	RID debug_shadow_splits_material;
	RID default_shader_rd;
	RID raygen_shader_version;
	bool probe_started = false;
	RID default_shader_sdfgi_rd;

	RID default_vec4_xform_buffer;
	RID default_vec4_xform_uniform_set;

	RID shadow_sampler;

	RID default_material_uniform_set;
	ShaderData *default_material_shader_ptr = nullptr;

	RID overdraw_material_uniform_set;
	ShaderData *overdraw_material_shader_ptr = nullptr;

	RID debug_shadow_splits_material_uniform_set;
	ShaderData *debug_shadow_splits_material_shader_ptr = nullptr;

	ShaderSpecialization default_specialization = {};

	uint32_t pipeline_compilations[RSE::PIPELINE_SOURCE_MAX] = {};

	~SceneShaderRaytracing();

	// p_start_probe: build the probe's base now (path tracing wanted); otherwise only once start_probe() is called (the
	// acceleration structures of the ray traced shadows of rasterized views need none of the pipelines).
	void init(const String p_defines, bool p_start_probe = true);
	// Builds the probe's base (RT_FLAG_NONE), which decides is_usable(), once.
	void start_probe();
	// False when the base ray tracing pipeline could not be built (shader translation or pipeline creation failed):
	// the path tracer then stays off and the views are rasterized. True while init()'s probe still builds.
	bool is_usable() const { return usable_state != UsableState::UNUSABLE; }
	void set_default_specialization(const ShaderSpecialization &p_specialization);
	void enable_advanced_shader_group(bool p_needs_multiview = false);
	bool is_multiview_shader_group_enabled() const;
	bool is_advanced_shader_group_enabled(bool p_multiview) const;
	uint32_t get_pipeline_compilations(RSE::PipelineSource p_source);

protected:
	SceneShaderRaytracing();
};

} // namespace RendererSceneRenderImplementation
