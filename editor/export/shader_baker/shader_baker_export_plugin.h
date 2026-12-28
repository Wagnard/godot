/**************************************************************************/
/*  shader_baker_export_plugin.h                                          */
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

#include "core/object/object.h"
#include "core/object/worker_thread_pool.h"
#include "core/templates/hash_set.h"
#include "core/templates/list.h"
#include "core/templates/rb_set.h"
#include "editor/export/editor_export_plugin.h"
#include "servers/rendering/rendering_shader_library.h"

class ShaderRD;
class RenderingShaderContainerFormat;

class ShaderBakerExportPluginPlatform : public RefCounted {
	GDCLASS(ShaderBakerExportPluginPlatform, RefCounted);

public:
	virtual RenderingShaderContainerFormat *create_shader_container_format(const Ref<EditorExportPlatform> &p_platform, const Ref<EditorExportPreset> &p_preset) = 0;
	virtual bool matches_driver(const String &p_driver) = 0;
	virtual ~ShaderBakerExportPluginPlatform() {}
};

class ShaderBakerExportPlugin : public EditorExportPlugin {
	GDSOFTCLASS(ShaderBakerExportPlugin, EditorExportPlugin);

protected:
	struct WorkItem {
		String cache_path;
		String shader_name;
		String resource_name;
		Vector<String> stage_sources;
		Vector<uint64_t> dynamic_buffers;
		int64_t variant = 0;
	};

	struct WorkResult {
		// Since this result is per group, this vector will have gaps in the data it covers as the indices must stay relative to all variants.
		Vector<PackedByteArray> variant_data;
	};

	struct ShaderGroupItem {
		String name;
		String cache_path;
		LocalVector<int> variants;
		LocalVector<WorkerThreadPool::TaskID> variant_tasks;
	};

	// A program the path tracer builds outside ShaderRD (SceneShaderRaytracing::BakeProgram, and its denoiser's
	// NRDDenoiser::BakeProgram): one binary per file.
	struct RaytracingWorkItem {
		String cache_path; // Relative to the shader cache.
		String shader_name;
		String resource_name;
		Vector<int> stages; // RD::ShaderStage, in the order the run time compiles them.
		Vector<String> stage_sources;
		PackedByteArray spirv; // NRD's: a compute stage already in SPIR-V, instead of stages and stage_sources.
	};

	struct RaytracingItem {
		String name;
		String cache_path;
		WorkerThreadPool::TaskID task = WorkerThreadPool::INVALID_TASK_ID;
		bool nrd = false; // In NRDDenoiser's cache file format, else SceneShaderRaytracing's.
	};

	String shader_cache_platform_name;
	String shader_cache_renderer_name;
	String shader_cache_export_path;
	RenderingShaderLibrary::BakeGroups bake_groups;
	RBSet<String> shader_paths_processed;
	HashSet<RID> shaders_customized; // Shaders whose material was customized.

	struct RaytracingMaterialKey {
		uint64_t source_a;
		uint64_t source_b;
		bool never_traced;

		bool operator==(const RaytracingMaterialKey &p_other) const {
			return source_a == p_other.source_a && source_b == p_other.source_b && never_traced == p_other.never_traced;
		}

		uint32_t hash() const {
			uint32_t h = hash_murmur3_one_64(source_a);
			h = hash_murmur3_one_64(source_b, h);
			return hash_fmix32(hash_murmur3_one_32(never_traced, h));
		}
	};
	HashSet<RaytracingMaterialKey> raytracing_materials_processed;

	HashMap<String, WorkResult> shader_work_results;
	Mutex shader_work_results_mutex;
	LocalVector<ShaderGroupItem> shader_group_items;
	LocalVector<RaytracingItem> raytracing_items;
	HashMap<String, PackedByteArray> raytracing_work_results;
	bool raytracing_baked = false; // shader_baker/path_tracing, on a device that can path trace.
	bool raytracing_simple_shadows = false;
	bool raytracing_ser = false;
	bool raytracing_specular_motion_vectors = false;
	bool raytracing_transparent_shadows = false;
	bool raytracing_decal_mode = false; // rendering/pathtracing/decals other than All Hits.
	bool raytracing_transparency_peeling = false; // rendering/pathtracing/max_transparency_layers above 0.
	bool raytracing_shadow_groups = false;
	bool raytracing_specular_energy_compensation = false;
	bool raytracing_raster_brdf = false;
	bool raytracing_nrd_direct_light = false; // rendering/pathtracing/nrd_direct_light_denoising, where NRD has its programs.
	bool raytracing_ray_cones = false;
	bool raytracing_auto_reflect_effects = false;
	RenderingShaderContainerFormat *shader_container_format = nullptr;
	String shader_container_driver;
	Vector<Ref<ShaderBakerExportPluginPlatform>> platforms;
	uint64_t customization_configuration_hash = 0;
	uint32_t tasks_processed = 0;
	uint32_t tasks_total = 0;
	uint32_t failed_shaders = 0;
	std::atomic<bool> tasks_cancelled;
	BinaryMutex tasks_mutex;
	struct ActiveShader {
		String name;
		uint64_t started_ms = 0;
	};
	List<ActiveShader> active_shaders;
	List<ActiveShader>::Element *_start_shader(const String &p_name);
	void _finish_shader(List<ActiveShader>::Element *p_shader);

	virtual String get_name() const override;
	virtual bool _is_active(const Vector<String> &p_features) const;
	virtual bool _initialize_container_format(const Ref<EditorExportPlatform> &p_platform, const Ref<EditorExportPreset> &p_preset);
	virtual void _cleanup_container_format();
	Error _initialize_cache_directory();
	Error _store_cache_file(const String &p_path, const PackedByteArray &p_bytes);
	virtual bool _begin_customize_resources(const Ref<EditorExportPlatform> &p_platform, const Vector<String> &p_features) override;
	virtual bool _begin_customize_scenes(const Ref<EditorExportPlatform> &p_platform, const Vector<String> &p_features) override;
	virtual Error _end_customize_resources(bool &r_cacheable) override;
	virtual void _abort_customize_resources() override;
	void _clear_customization();
	virtual Ref<Resource> _customize_resource(const Ref<Resource> &p_resource, const String &p_path) override;
	virtual Node *_customize_scene(Node *p_root, const String &p_path) override;
	virtual void _get_export_options(const Ref<EditorExportPlatform> &p_export_platform, List<EditorExportPlatform::ExportOption> *r_options) const override;
	virtual uint64_t _get_customization_configuration_hash() const override;
	virtual void _customize_shader_version(ShaderRD *p_shader, RID p_version, const String &p_resource_name = String());
	void _process_work_item(WorkItem p_work_item);
	// The path tracer's programs for p_material (invalid: those of no material, each variant's base).
	void _customize_raytracing_programs(RID p_material, const String &p_resource_name = String());
	void _customize_nrd_programs();
	void _process_raytracing_work_item(RaytracingWorkItem p_work_item);

public:
	ShaderBakerExportPlugin();
	virtual ~ShaderBakerExportPlugin() override;
	void add_platform(Ref<ShaderBakerExportPluginPlatform> p_platform);
	void remove_platform(Ref<ShaderBakerExportPluginPlatform> p_platform);
};
