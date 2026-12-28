/**************************************************************************/
/*  shader_baker_export_plugin.cpp                                        */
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

#include "shader_baker_export_plugin.h"

#include "core/config/engine.h"
#include "core/config/project_settings.h"
#include "core/io/dir_access.h"
#include "core/string/string_builder.h"
#include "core/version.h"
#include "editor/editor_node.h"
#include "scene/3d/label_3d.h"
#include "scene/3d/sprite_3d.h"
#include "scene/3d/trail_3d.h"
#include "servers/rendering/renderer_rd/effects/nrd_denoiser.h"
#include "servers/rendering/renderer_rd/forward_clustered/render_forward_clustered_pt.h"
#include "servers/rendering/renderer_rd/forward_clustered/render_raytracing.h"
#include "servers/rendering/renderer_rd/forward_clustered/scene_shader_raytracing.h"
#include "servers/rendering/renderer_rd/renderer_scene_render_rd.h"
#include "servers/rendering/renderer_rd/storage_rd/material_storage.h"
#include "servers/rendering/rendering_shader_container.h"

// Ensure that AlphaCut is the same between the two classes so we can share the code to detect transparency.
static_assert(ENUM_MEMBERS_EQUAL(SpriteBase3D::ALPHA_CUT_DISABLED, Label3D::ALPHA_CUT_DISABLED));
static_assert(ENUM_MEMBERS_EQUAL(SpriteBase3D::ALPHA_CUT_DISCARD, Label3D::ALPHA_CUT_DISCARD));
static_assert(ENUM_MEMBERS_EQUAL(SpriteBase3D::ALPHA_CUT_OPAQUE_PREPASS, Label3D::ALPHA_CUT_OPAQUE_PREPASS));
static_assert(ENUM_MEMBERS_EQUAL(SpriteBase3D::ALPHA_CUT_HASH, Label3D::ALPHA_CUT_HASH));
static_assert(ENUM_MEMBERS_EQUAL(SpriteBase3D::ALPHA_CUT_MAX, Label3D::ALPHA_CUT_MAX));

String ShaderBakerExportPlugin::get_name() const {
	return "ShaderBaker";
}

bool ShaderBakerExportPlugin::_is_active(const Vector<String> &p_features) const {
	// Shader baker should only work when a RendererRD driver is active, as the embedded shaders won't be found otherwise.
	return RendererSceneRenderRD::get_singleton() != nullptr && RendererRD::MaterialStorage::get_singleton() != nullptr && p_features.has("shader_baker");
}

bool ShaderBakerExportPlugin::_initialize_container_format(const Ref<EditorExportPlatform> &p_platform, const Ref<EditorExportPreset> &p_preset) {
	shader_container_driver = p_preset->get_project_setting("rendering/rendering_device/driver");
	ERR_FAIL_COND_V_MSG(shader_container_driver.is_empty(), false, "Invalid `rendering/rendering_device/driver` setting, disabling shader baking.");

	for (Ref<ShaderBakerExportPluginPlatform> platform : platforms) {
		if (platform->matches_driver(shader_container_driver)) {
			shader_container_format = platform->create_shader_container_format(p_platform, p_preset);
			ERR_FAIL_NULL_V_MSG(shader_container_format, false, "Unable to create shader container format for the export platform.");
			return true;
		}
	}

	return false;
}

void ShaderBakerExportPlugin::_cleanup_container_format() {
	if (shader_container_format != nullptr) {
		memdelete(shader_container_format);
		shader_container_format = nullptr;
	}
}

Error ShaderBakerExportPlugin::_initialize_cache_directory() {
	shader_cache_export_path = get_export_base_path().path_join("shader_baker").path_join(shader_cache_platform_name).path_join(shader_container_driver);

	if (!DirAccess::dir_exists_absolute(shader_cache_export_path)) {
		Error err = DirAccess::make_dir_recursive_absolute(shader_cache_export_path);
		ERR_FAIL_COND_V_MSG(err != OK, err, "Can't create shader cache folder for exporting.");
	}

	return OK;
}

Error ShaderBakerExportPlugin::_store_cache_file(const String &p_path, const PackedByteArray &p_bytes) {
	const String path = shader_cache_export_path.path_join(p_path);
	const String directory = path.get_base_dir();
	if (!DirAccess::dir_exists_absolute(directory)) {
		const Error err = DirAccess::make_dir_recursive_absolute(directory);
		ERR_FAIL_COND_V_MSG(err != OK, err, vformat("Can't create shader cache directory '%s'.", directory));
	}

	Error err = OK;
	Ref<FileAccess> file = FileAccess::open(path, FileAccess::WRITE, &err);
	ERR_FAIL_COND_V_MSG(err != OK, err, vformat("Can't open shader cache file '%s'.", path));
	ERR_FAIL_COND_V_MSG(!file->store_buffer(p_bytes), ERR_FILE_CANT_WRITE, vformat("Can't write shader cache file '%s'.", path));
	add_file(ShaderRD::get_shader_cache_user_dir().path_join(p_path), p_bytes, false);
	return OK;
}

bool ShaderBakerExportPlugin::_begin_customize_resources(const Ref<EditorExportPlatform> &p_platform, const Vector<String> &p_features) {
	if (!_is_active(p_features)) {
		return false;
	}

	if (!_initialize_container_format(p_platform, get_export_preset())) {
		return false;
	}

	if (Engine::get_singleton()->is_generate_spirv_debug_info_enabled()) {
		WARN_PRINT("Shader baker can't generate a compatible shader when run with --debug-shaders (or --generate-spirv-debug-info). Restart the editor without this argument if you want to bake shaders.");
		return false;
	}

	shader_cache_platform_name = p_platform->get_os_name();
	shader_cache_renderer_name = RendererSceneRenderRD::get_singleton()->get_name();
	tasks_processed = 0;
	tasks_total = 0;
	failed_shaders = 0;
	tasks_cancelled = false;

	StringBuilder to_hash;
	to_hash.append("[GodotVersionNumber]");
	to_hash.append(GODOT_VERSION_NUMBER);
	to_hash.append("[GodotVersionHash]");
	to_hash.append(GODOT_VERSION_HASH);
	to_hash.append("[Renderer]");
	to_hash.append(shader_cache_renderer_name);
	// The binaries are the driver's: resources customized for another one would not be visited again.
	to_hash.append("[Driver]");
	to_hash.append(shader_container_driver);
	// The path tracer's variants follow these (SceneShaderRaytracing::get_bake_programs()).
	raytracing_simple_shadows = get_export_preset()->get_project_setting("rendering/pathtracing/use_simple_shadows");
	raytracing_ser = get_export_preset()->get_project_setting("rendering/pathtracing/use_shader_execution_reordering");
	raytracing_specular_motion_vectors = get_export_preset()->get_project_setting("rendering/pathtracing/specular_motion_vectors");
	raytracing_transparent_shadows = get_export_preset()->get_project_setting("rendering/pathtracing/transparent_shadows");
	raytracing_decal_mode = int(get_export_preset()->get_project_setting("rendering/pathtracing/decals")) != RendererSceneRenderImplementation::SceneShaderRaytracing::RT_DECAL_MODE_ALL_HITS;
	raytracing_transparency_peeling = int(get_export_preset()->get_project_setting("rendering/pathtracing/max_transparency_layers")) > 0;
	raytracing_shadow_groups = get_export_preset()->get_project_setting("rendering/pathtracing/shadow_groups");
	raytracing_specular_energy_compensation = get_export_preset()->get_project_setting("rendering/pathtracing/specular_energy_compensation");
	raytracing_raster_brdf = get_export_preset()->get_project_setting("rendering/pathtracing/raster_brdf");
	// The NRD variant with the direct light signal, as SceneShaderRaytracing::nrd_direct_light_flag() picks it at run time.
	raytracing_nrd_direct_light = RendererRD::NRDDenoiser::is_direct_light_available() && bool(get_export_preset()->get_project_setting("rendering/pathtracing/nrd_direct_light_denoising"));
	raytracing_ray_cones = get_export_preset()->get_project_setting("rendering/pathtracing/ray_cones");
	raytracing_auto_reflect_effects = get_export_preset()->get_project_setting("rendering/pathtracing/auto_reflect_effects");
	to_hash.append("[PathTracing]");
	to_hash.append(itos(bool(get_option("shader_baker/path_tracing"))) + itos(raytracing_simple_shadows) + itos(raytracing_ser) + itos(raytracing_specular_motion_vectors) + itos(raytracing_transparent_shadows) + itos(raytracing_decal_mode) + itos(raytracing_transparency_peeling) + itos(raytracing_shadow_groups) + itos(raytracing_specular_energy_compensation) + itos(raytracing_raster_brdf) + itos(raytracing_nrd_direct_light) + itos(raytracing_ray_cones));
	if (raytracing_auto_reflect_effects) {
		to_hash.append("[AutoReflectEffects]");
	}

	// The export cache reuses the previous file list and skips unchanged resources.
	// Keep separate lists when the requested groups change between exports.
	BitField<RenderingShaderLibrary::FeatureBits> renderer_features = {};
#ifndef XR_DISABLED
	bool xr_enabled = GLOBAL_GET("xr/shaders/enabled");
	renderer_features.set_flag(RenderingShaderLibrary::FEATURE_ADVANCED_BIT);
	if (xr_enabled) {
		renderer_features.set_flag(RenderingShaderLibrary::FEATURE_MULTIVIEW_BIT);
		to_hash.append("[Multiview]");
	}
#endif // XR_DISABLED

	int vrs_mode = GLOBAL_GET("rendering/vrs/mode");
	if (vrs_mode != 0) {
		renderer_features.set_flag(RenderingShaderLibrary::FEATURE_VRS_BIT);
		to_hash.append("[VRS]");
	}
	customization_configuration_hash = to_hash.as_string().hash64();

	// Both FP16 and FP32 variants should be included.
	renderer_features.set_flag(RenderingShaderLibrary::FEATURE_FP16_BIT);
	renderer_features.set_flag(RenderingShaderLibrary::FEATURE_FP32_BIT);

	bake_groups = RendererSceneRenderRD::get_singleton()->get_shader_bake_groups(renderer_features);

	// The path tracer's shaders are set up at its first traced frame, which an exporting editor may never have had:
	// set up now, its ShaderRD shaders and the transparent pass' ray traced shadow variants are baked below with the
	// others, and its own programs (_customize_raytracing_programs()) from their templates. Forward+ always runs
	// RenderForwardClusteredPT.
	raytracing_baked = false;
	if (bool(get_option("shader_baker/path_tracing"))) {
		RendererSceneRenderImplementation::RenderForwardClustered *forward_clustered = RendererSceneRenderImplementation::RenderForwardClustered::get_singleton();
		raytracing_baked = forward_clustered != nullptr && static_cast<RendererSceneRenderImplementation::RenderForwardClusteredPT *>(forward_clustered)->setup_raytracing_for_shader_baker();
	}

	// Included all shaders created by renderers and effects.
	ShaderRD::shaders_embedded_set_lock();
	const ShaderRD::ShaderVersionPairSet &pair_set = ShaderRD::shaders_embedded_set_get();
	for (Pair<ShaderRD *, RID> pair : pair_set) {
		_customize_shader_version(pair.first, pair.second);
	}

	ShaderRD::shaders_embedded_set_unlock();

	// Include all shaders created by embedded materials.
	RendererRD::MaterialStorage *material_storage = RendererRD::MaterialStorage::get_singleton();
	material_storage->shader_embedded_set_lock();
	const HashSet<RID> &rid_set = material_storage->shader_embedded_set_get();
	for (RID rid : rid_set) {
		RendererRD::MaterialStorage::ShaderData *shader_data = material_storage->shader_get_data(rid);
		if (shader_data != nullptr) {
			Pair<ShaderRD *, RID> shader_version_pair = shader_data->get_native_shader_and_version();
			if (shader_version_pair.first != nullptr) {
				_customize_shader_version(shader_version_pair.first, shader_version_pair.second);
			}
		}
	}

	material_storage->shader_embedded_set_unlock();

	// The path tracer's programs that belong to no material, and its NRD denoiser's.
	_customize_raytracing_programs(RID());
	_customize_nrd_programs();

	return true;
}

bool ShaderBakerExportPlugin::_begin_customize_scenes(const Ref<EditorExportPlatform> &p_platform, const Vector<String> &p_features) {
	if (!_is_active(p_features)) {
		return false;
	}

	if (shader_container_format == nullptr) {
		// Resource customization failed to initialize.
		return false;
	}

	return true;
}

void ShaderBakerExportPlugin::_clear_customization() {
	bake_groups = {};
	shader_paths_processed.clear();
	shaders_customized.clear();
	raytracing_materials_processed.clear();
	shader_work_results.clear();
	shader_group_items.clear();
	raytracing_items.clear();
	raytracing_work_results.clear();

	_cleanup_container_format();
}

void ShaderBakerExportPlugin::_abort_customize_resources() {
	// The tasks not started yet skip their work (_process_work_item() and _process_raytracing_work_item() test
	// tasks_cancelled); the ones running write into this plugin's state, so they are waited for (one compilation each at
	// most) before it is cleared.
	tasks_cancelled = true;
	for (const ShaderGroupItem &group_item : shader_group_items) {
		for (WorkerThreadPool::TaskID task_id : group_item.variant_tasks) {
			WorkerThreadPool::get_singleton()->wait_for_task_completion(task_id);
		}
	}
	for (const RaytracingItem &item : raytracing_items) {
		WorkerThreadPool::get_singleton()->wait_for_task_completion(item.task);
	}

	_clear_customization();
}

Error ShaderBakerExportPlugin::_end_customize_resources(bool &r_cacheable) {
	Error err = _initialize_cache_directory();
	if (err != OK) {
		// Nowhere to bake to: the queued compilations are stopped as for an export that did not finish.
		_abort_customize_resources();
		return err;
	}

	// A single long compile must not prevent the editor from handling events or Cancel.
	// Snapshot the oldest running job, never hold the workers' lock during an editor iteration.
	EditorProgress editor_progress("baking_shaders", TTR("Baking shaders"), tasks_total + 1, true);
	uint64_t next_update = 0;
	while (true) {
		uint32_t done;
		ActiveShader oldest;
		{
			MutexLock lock(tasks_mutex);
			done = tasks_processed;
			if (done >= tasks_total) {
				break;
			}
			if (!active_shaders.is_empty()) {
				oldest = active_shaders.front()->get();
			}
		}
		const uint64_t now = OS::get_singleton()->get_ticks_msec();
		if (now >= next_update) {
			String status = tasks_cancelled ? TTR("Canceling shader compilation…") : TTR("Waiting for shader workers…");
			if (!oldest.name.is_empty()) {
				status = vformat(tasks_cancelled ? TTR("Canceling %s (%d s)") : TTR("Compiling %s (%d s)"), oldest.name, (now - oldest.started_ms) / 1000);
			}
			if (editor_progress.step(vformat("%d/%d  %s", done, tasks_total, status), done)) {
				tasks_cancelled = true;
			}
			next_update = now + 200;
		}
		OS::get_singleton()->delay_usec(20000);
	}

	// Cancel skips pending tasks and packs no shader. Still join every worker before clearing its data.
	if (!tasks_cancelled && editor_progress.step(TTR("Writing shader cache…"), tasks_total)) {
		tasks_cancelled = true;
	}
	const auto update_cache_progress = [&](const String &p_path) {
		const uint64_t now = OS::get_singleton()->get_ticks_msec();
		if (!tasks_cancelled && now >= next_update) {
			next_update = now + 200;
			// The file itself is a hash. The first directory identifies the shader family.
			if (editor_progress.step(vformat(TTR("Caching %s"), p_path.get_slice("/", 0)), tasks_total)) {
				tasks_cancelled = true;
			}
		}
	};
	// Even on failure, join every queued task before clearing the results.
	RBSet<String> failed_paths;
	for (const ShaderGroupItem &group_item : shader_group_items) {
		// Wait for all shader compilation tasks of the group to be finished.
		for (WorkerThreadPool::TaskID task_id : group_item.variant_tasks) {
			WorkerThreadPool::get_singleton()->wait_for_task_completion(task_id);
		}

		if (err != OK) {
			continue;
		}
		update_cache_progress(group_item.cache_path);
		if (!tasks_cancelled) {
			WorkResult work_result;
			{
				MutexLock lock(shader_work_results_mutex);
				work_result = shader_work_results[group_item.cache_path];
			}

			// Disabled variants have no task and intentionally leave an empty slot.
			uint32_t compiled = 0;
			for (int variant : group_item.variants) {
				if (!work_result.variant_data[variant].is_empty()) {
					compiled++;
				}
			}
			if (compiled != group_item.variant_tasks.size()) {
				ERR_PRINT(vformat("Failed to bake %s. Omitting incomplete shader group '%s'.", group_item.name, group_item.cache_path));
				failed_paths.insert(group_item.cache_path);
				continue;
			}
			err = _store_cache_file(group_item.cache_path, ShaderRD::save_shader_cache_bytes(group_item.variants, work_result.variant_data));
		}
	}

	for (const RaytracingItem &item : raytracing_items) {
		WorkerThreadPool::get_singleton()->wait_for_task_completion(item.task);
		if (err != OK) {
			continue;
		}
		update_cache_progress(item.cache_path);
		if (tasks_cancelled) {
			continue;
		}

		PackedByteArray binary;
		{
			MutexLock lock(shader_work_results_mutex);
			binary = raytracing_work_results[item.cache_path];
		}
		if (binary.is_empty()) {
			ERR_PRINT(vformat("Failed to bake %s. Omitting shader '%s'.", item.name, item.cache_path));
			failed_paths.insert(item.cache_path);
			continue;
		}

		const PackedByteArray cache_file_bytes = item.nrd ? RendererRD::NRDDenoiser::make_cache_file(binary) : RendererSceneRenderImplementation::SceneShaderRaytracing::make_binary_cache_file(binary);
		err = _store_cache_file(item.cache_path, cache_file_bytes);
	}

	if (err == OK && !tasks_cancelled) {
		String file_cache_path = shader_cache_export_path.path_join("file_cache");
		Ref<FileAccess> cache_list_access = FileAccess::open(file_cache_path, FileAccess::exists(file_cache_path) ? FileAccess::READ_WRITE : FileAccess::WRITE_READ, &err);

		if (cache_list_access.is_null()) {
			ERR_PRINT(vformat("Can't open shader cache list '%s'.", file_cache_path));
		} else {
			String cache_list_line;
			StringBuilder retained;
			bool rewrite_list = false;
			while (cache_list_line = cache_list_access->get_line(), !cache_list_line.is_empty()) {
				if (failed_paths.has(cache_list_line)) {
					rewrite_list = true;
					continue;
				}
				if (!failed_paths.is_empty()) {
					retained.append(cache_list_line);
					retained.append("\n");
				}
				// Only add if it wasn't already added.
				update_cache_progress(cache_list_line);
				if (tasks_cancelled) {
					break;
				}
				if (!shader_paths_processed.has(cache_list_line)) {
					Ref<FileAccess> cached = FileAccess::open(shader_cache_export_path.path_join(cache_list_line), FileAccess::READ);
					const int64_t length = cached.is_valid() ? cached->get_length() : 0;
					const PackedByteArray cache_file_bytes = length > 0 ? cached->get_buffer(length) : PackedByteArray();
					if (cache_file_bytes.is_empty() || cache_file_bytes.size() != length) {
						ERR_PRINT(vformat("Can't read cached shader '%s'.", cache_list_line));
						err = ERR_FILE_CANT_READ;
						break;
					}
					add_file(ShaderRD::get_shader_cache_user_dir().path_join(cache_list_line), cache_file_bytes, false);
				}

				shader_paths_processed.erase(cache_list_line);
			}

			if (cache_list_access->get_error() != OK && cache_list_access->get_error() != ERR_FILE_EOF) {
				ERR_PRINT(vformat("Can't read shader cache list '%s'.", file_cache_path));
				err = ERR_FILE_CANT_READ;
			}
			if (rewrite_list && !tasks_cancelled && err == OK) {
				cache_list_access->seek(0);
				if (!cache_list_access->store_string(retained.as_string()) || cache_list_access->resize(cache_list_access->get_position()) != OK) {
					ERR_PRINT(vformat("Can't update shader cache list '%s'.", file_cache_path));
					err = ERR_FILE_CANT_WRITE;
				}
			}
			for (const String &shader_path : shader_paths_processed) {
				if (err != OK || tasks_cancelled) {
					break;
				}
				if (failed_paths.has(shader_path)) {
					continue;
				}
				if (!cache_list_access->store_line(shader_path)) {
					ERR_PRINT(vformat("Can't write shader cache list '%s'.", file_cache_path));
					err = ERR_FILE_CANT_WRITE;
					break;
				}
			}

			cache_list_access->close();
		}
	}

	failed_shaders += failed_paths.size();
	if (failed_shaders && !tasks_cancelled) {
		// Do not publish new resource cache hits that would skip the failed materials next time.
		r_cacheable = false;
		ERR_PRINT(vformat("Shader baking skipped %d failed shaders or groups. The game will compile them on demand. The next export will retry.", failed_shaders));
	}
	_clear_customization();
	return tasks_cancelled ? ERR_SKIP : err;
}

Ref<Resource> ShaderBakerExportPlugin::_customize_resource(const Ref<Resource> &p_resource, const String &p_path) {
	RendererRD::MaterialStorage *singleton = RendererRD::MaterialStorage::get_singleton();
	DEV_ASSERT(singleton != nullptr);

	Ref<Shader> shader = p_resource;
	if (shader.is_valid()) {
		// A shader no saved material uses is only met here: the game builds its material at run time
		// (`ShaderMaterial.shader = load(...)`). Its versions and hit groups follow its code and render modes, not a
		// material's parameters, so a material made for the bake compiles what the game's will.
		const RID shader_rid = shader->get_rid();
		if (shader_rid.is_valid() && !shaders_customized.has(shader_rid)) {
			Ref<ShaderMaterial> shader_material;
			shader_material.instantiate();
			shader_material->set_shader(shader);
			_customize_resource(shader_material, String());
		}
		return Ref<Resource>();
	}

	Ref<Material> material = p_resource;
	if (material.is_valid()) {
		RID material_rid = material->get_rid();
		// The export also visits a built-in material's shader: baked here already.
		const Ref<ShaderMaterial> shader_material = material;
		String resource_name = material->get_path().get_file();
		if (shader_material.is_valid() && shader_material->get_shader().is_valid()) {
			shaders_customized.insert(shader_material->get_shader()->get_rid());
			const String shader_file = shader_material->get_shader()->get_path().get_file();
			if (!shader_file.is_empty()) {
				resource_name = shader_file;
			}
		}
		if (material_rid.is_valid()) {
			RendererRD::MaterialStorage::ShaderData *shader_data = singleton->material_get_shader_data(material_rid);
			if (shader_data != nullptr) {
				Pair<ShaderRD *, RID> shader_version_pair = shader_data->get_native_shader_and_version();
				if (shader_version_pair.first != nullptr && shader_version_pair.second.is_valid()) {
					_customize_shader_version(shader_version_pair.first, shader_version_pair.second, resource_name);
				} else if (shader_material.is_valid() && shader_material->get_shader().is_valid() && !shader_material->get_shader()->get_code().is_empty()) {
					ERR_PRINT(vformat("Failed to bake '%s': the shader has no compiled version.", resource_name));
					failed_shaders++;
					return Ref<Resource>();
				}
			}
			_customize_raytracing_programs(material_rid, resource_name);
		}
	}

	return Ref<Resource>();
}

Node *ShaderBakerExportPlugin::_customize_scene(Node *p_root, const String &p_path) {
	LocalVector<Node *> nodes_to_visit;
	nodes_to_visit.push_back(p_root);
	while (!nodes_to_visit.is_empty()) {
		// Visit all nodes recursively in the scene to find the Label3Ds, Sprite3Ds and AnimatedSprite3Ds.
		Node *node = nodes_to_visit[nodes_to_visit.size() - 1];
		nodes_to_visit.remove_at(nodes_to_visit.size() - 1);

		Label3D *label_3d = Object::cast_to<Label3D>(node);
		// Sprite3D and AnimatedSprite3D: SpriteBase3D::draw_texture_rect() picks the material of both.
		SpriteBase3D *sprite_3d = Object::cast_to<SpriteBase3D>(node);
		if (label_3d != nullptr || sprite_3d != nullptr) {
			// Create materials for Label3D and SpriteBase3D, which are normally generated at runtime on demand.
			HashMap<StringName, Variant> properties;

			// These must match the defaults set by SpriteBase3D/Label3D.
			properties["transparent"] = true; // Label3D doesn't have this property, but it is always true anyway.
			properties["shaded"] = false;
			properties["double_sided"] = true;
			properties["no_depth_test"] = false;
			properties["fixed_size"] = false;
			properties["billboard"] = StandardMaterial3D::BILLBOARD_DISABLED;
			properties["texture_filter"] = StandardMaterial3D::TEXTURE_FILTER_LINEAR_WITH_MIPMAPS;
			properties["alpha_antialiasing_mode"] = StandardMaterial3D::ALPHA_ANTIALIASING_OFF;
			properties["alpha_cut"] = SpriteBase3D::ALPHA_CUT_DISABLED;

			// Read only the properties used below. Reading the whole property list would also read
			// getters that error on a scene outside the tree, such as Node3D's global_transform.
			for (KeyValue<StringName, Variant> &E : properties) {
				bool valid = false;
				Variant property = node->get(E.key, &valid);
				if (valid) {
					E.value = property;
				}
			}

			// This must follow the logic in SpriteBase3D::draw_texture_rect().
			BaseMaterial3D::Transparency mat_transparency = BaseMaterial3D::Transparency::TRANSPARENCY_DISABLED;
			if (properties["transparent"]) {
				SpriteBase3D::AlphaCutMode acm = SpriteBase3D::AlphaCutMode(int(properties["alpha_cut"]));
				if (acm == SpriteBase3D::ALPHA_CUT_DISCARD) {
					mat_transparency = BaseMaterial3D::Transparency::TRANSPARENCY_ALPHA_SCISSOR;
				} else if (acm == SpriteBase3D::ALPHA_CUT_OPAQUE_PREPASS) {
					mat_transparency = BaseMaterial3D::Transparency::TRANSPARENCY_ALPHA_DEPTH_PRE_PASS;
				} else if (acm == SpriteBase3D::ALPHA_CUT_HASH) {
					mat_transparency = BaseMaterial3D::Transparency::TRANSPARENCY_ALPHA_HASH;
				} else {
					mat_transparency = BaseMaterial3D::Transparency::TRANSPARENCY_ALPHA;
				}
			}

			StandardMaterial3D::BillboardMode billboard_mode = StandardMaterial3D::BillboardMode(int(properties["billboard"]));
			Ref<Material> sprite_3d_material = StandardMaterial3D::get_material_for_2d(bool(properties["shaded"]), mat_transparency, bool(properties["double_sided"]), billboard_mode == StandardMaterial3D::BILLBOARD_ENABLED, billboard_mode == StandardMaterial3D::BILLBOARD_FIXED_Y, false, bool(properties["no_depth_test"]), bool(properties["fixed_size"]), BaseMaterial3D::TextureFilter(int(properties["texture_filter"])), BaseMaterial3D::AlphaAntiAliasing(int(properties["alpha_antialiasing_mode"])));
			_customize_resource(sprite_3d_material, String());

			if (sprite_3d != nullptr) {
				// SpriteBase3D picks texture repeat at draw time, when its UVs leave [0, 1] (a Sprite3D region, or an
				// AtlasTexture region, reaching outside its texture): bake that version too.
				sprite_3d_material = StandardMaterial3D::get_material_for_2d(bool(properties["shaded"]), mat_transparency, bool(properties["double_sided"]), billboard_mode == StandardMaterial3D::BILLBOARD_ENABLED, billboard_mode == StandardMaterial3D::BILLBOARD_FIXED_Y, false, bool(properties["no_depth_test"]), bool(properties["fixed_size"]), BaseMaterial3D::TextureFilter(int(properties["texture_filter"])), BaseMaterial3D::AlphaAntiAliasing(int(properties["alpha_antialiasing_mode"])), true);
				_customize_resource(sprite_3d_material, String());
			}

			if (label_3d != nullptr) {
				// Generate variants with and without MSDF support since we don't have access to the font here.
				Ref<Material> label_3d_material = StandardMaterial3D::get_material_for_2d(bool(properties["shaded"]), mat_transparency, bool(properties["double_sided"]), billboard_mode == StandardMaterial3D::BILLBOARD_ENABLED, billboard_mode == StandardMaterial3D::BILLBOARD_FIXED_Y, true, bool(properties["no_depth_test"]), bool(properties["fixed_size"]), BaseMaterial3D::TextureFilter(int(properties["texture_filter"])), BaseMaterial3D::AlphaAntiAliasing(int(properties["alpha_antialiasing_mode"])));
				_customize_resource(label_3d_material, String());
			}
		}

		if (Object::cast_to<Trail3D>(node) != nullptr) {
			// Trail3D draws with default materials made at run time on demand: the one of its material mode and alignment,
			// the default mode's when it is made (before its properties are set) and whichever a script switches to. The
			// four are baked (a version already queued is skipped).
			for (const LineBase3D::MaterialMode material_mode : { LineBase3D::MATERIAL_MODE_MIX, LineBase3D::MATERIAL_MODE_ADD }) {
				for (const LineBase3D::MeshAlignment alignment : { LineBase3D::MESH_ALIGNMENT_LOCAL, LineBase3D::MESH_ALIGNMENT_BILLBOARD }) {
					_customize_resource(Trail3D::get_default_material(material_mode, alignment), String());
				}
			}
		}

		// Visit children.
		int child_count = node->get_child_count();
		for (int i = 0; i < child_count; i++) {
			nodes_to_visit.push_back(node->get_child(i));
		}
	}

	return nullptr;
}

void ShaderBakerExportPlugin::_get_export_options(const Ref<EditorExportPlatform> &p_export_platform, List<EditorExportPlatform::ExportOption> *r_options) const {
	// Forward+ only: the path tracer's shaders (Environment.pathtracing_enabled). Off for a project that never path
	// traces, which would bake every custom material's hit groups for nothing.
	r_options->push_back(EditorExportPlatform::ExportOption(PropertyInfo(Variant::BOOL, "shader_baker/path_tracing"), true));
}

uint64_t ShaderBakerExportPlugin::_get_customization_configuration_hash() const {
	return customization_configuration_hash;
}

void ShaderBakerExportPlugin::_customize_shader_version(ShaderRD *p_shader, RID p_version, const String &p_resource_name) {
	const int64_t variant_count = p_shader->get_variant_count();
	const int64_t group_count = p_shader->get_group_count();
	LocalVector<ShaderGroupItem> group_items;
	group_items.resize(group_count);

	RBSet<uint32_t> groups_to_compile;
	const uint64_t bake_mask = bake_groups.get(p_shader);
	for (int64_t i = 0; i < group_count; i++) {
		if (!p_shader->version_is_group_baked(p_version, i, bake_mask, shader_container_driver)) {
			continue;
		}

		String cache_path = p_shader->version_get_cache_file_relative_path(p_version, i, shader_container_driver);
		if (shader_paths_processed.has(cache_path)) {
			continue;
		}

		shader_paths_processed.insert(cache_path);
		groups_to_compile.insert(i);

		group_items[i].name = p_resource_name.is_empty() ? p_shader->get_name() : p_resource_name;
		group_items[i].cache_path = cache_path;
		group_items[i].variants = p_shader->get_group_to_variants(i);

		{
			MutexLock lock(shader_work_results_mutex);
			shader_work_results[cache_path].variant_data.resize(variant_count);
		}
	}

	for (int64_t i = 0; i < variant_count; i++) {
		int group = p_shader->get_variant_to_group(i);
		if (!p_shader->is_variant_enabled(i) || !groups_to_compile.has(group)) {
			continue;
		}

		WorkItem work_item;
		work_item.cache_path = group_items[group].cache_path;
		work_item.shader_name = p_shader->get_name();
		work_item.resource_name = p_resource_name;
		work_item.stage_sources = p_shader->version_build_variant_stage_sources(p_version, i, shader_container_driver);
		work_item.dynamic_buffers = p_shader->get_dynamic_buffers();
		work_item.variant = i;

		WorkerThreadPool::TaskID task_id = WorkerThreadPool::get_singleton()->add_template_task(this, &ShaderBakerExportPlugin::_process_work_item, work_item);
		group_items[group].variant_tasks.push_back(task_id);
		tasks_total++;
	}

	for (uint32_t i : groups_to_compile) {
		shader_group_items.push_back(group_items[i]);
	}
}

List<ShaderBakerExportPlugin::ActiveShader>::Element *ShaderBakerExportPlugin::_start_shader(const String &p_name) {
	MutexLock lock(tasks_mutex);
	return active_shaders.push_back({ p_name, OS::get_singleton()->get_ticks_msec() });
}

void ShaderBakerExportPlugin::_finish_shader(List<ActiveShader>::Element *p_shader) {
	MutexLock lock(tasks_mutex);
	if (p_shader) {
		active_shaders.erase(p_shader);
	}
	tasks_processed++;
}

void ShaderBakerExportPlugin::_process_work_item(WorkItem p_work_item) {
	List<ActiveShader>::Element *job = nullptr;
	if (!tasks_cancelled) {
		job = _start_shader(vformat("%s #%d", p_work_item.resource_name.is_empty() ? p_work_item.shader_name : p_work_item.resource_name, p_work_item.variant));
		// Only process the item if the tasks haven't been cancelled by the user yet.
		Vector<RD::ShaderStageSPIRVData> spirv_data = ShaderRD::compile_stages(p_work_item.stage_sources, p_work_item.dynamic_buffers);
		if (unlikely(spirv_data.is_empty())) {
			ERR_PRINT("Unable to retrieve SPIR-V data for shader.");
		} else {
			Ref<RenderingShaderContainer> shader_container = shader_container_format->create_container();

			// Compile shader binary from SPIR-V.
			bool code_compiled = shader_container->set_code_from_spirv(p_work_item.shader_name, spirv_data);
			if (unlikely(!code_compiled)) {
				ERR_PRINT("Failed to compile code to native for SPIR-V.");
			} else {
				PackedByteArray shader_bytes = shader_container->to_bytes();
				{
					MutexLock lock(shader_work_results_mutex);
					shader_work_results[p_work_item.cache_path].variant_data.ptrw()[p_work_item.variant] = shader_bytes;
				}
			}
		}
	}

	_finish_shader(job);
}

void ShaderBakerExportPlugin::_customize_raytracing_programs(RID p_material, const String &p_resource_name) {
	using RendererSceneRenderImplementation::SceneShaderRaytracing;
	if (!raytracing_baked) {
		return;
	}
	SceneShaderRaytracing *raytracing = SceneShaderRaytracing::get_singleton_if_initialized();
	if (raytracing == nullptr) {
		return;
	}

	LocalVector<SceneShaderRaytracing::BakeProgram> programs;
	if (p_material.is_valid()) {
		using namespace RendererSceneRenderImplementation;

		// Recheck eligibility on every visit. A plugin can change the material in place, and
		// even a parameter change can move a BaseMaterial3D in or out of hit group 0.
		RendererRD::MaterialStorage *storage = RendererRD::MaterialStorage::get_singleton();
		if (!storage->owns_material(p_material)) {
			return;
		}
		const SceneShaderForwardClustered::MaterialData *data = static_cast<const SceneShaderForwardClustered::MaterialData *>(storage->material_get_data(p_material, RendererRD::MaterialStorage::SHADER_TYPE_3D));
		if (!data || RenderRaytracing::is_base_material(p_material, storage->material_get_param(p_material, "albedo"))) {
			return;
		}

		// The same shader can be visited once per mesh instance. Use the runtime's two source
		// hashes before assembling any variants. Visibility can also depend on the raster code.
		const RenderForwardClustered *renderer = RenderForwardClustered::get_singleton();
		const RaytracingMaterialKey key = {
			storage->material_get_shader_code_rt_hash(p_material),
			storage->material_get_shader_code_rt_hash_b(p_material),
			renderer && data->shader_data && renderer->rt_never_traced(data->shader_data, raytracing_auto_reflect_effects),
		};
		if (raytracing_materials_processed.has(key)) {
			return;
		}
		if (raytracing->get_material_bake_programs(shader_container_driver, p_material, raytracing_simple_shadows, raytracing_ser, raytracing_specular_motion_vectors, raytracing_transparent_shadows, raytracing_decal_mode, raytracing_transparency_peeling, raytracing_shadow_groups, raytracing_specular_energy_compensation, raytracing_raster_brdf, raytracing_nrd_direct_light, raytracing_ray_cones, key.never_traced, programs)) {
			raytracing_materials_processed.insert(key);
		}
	} else {
		raytracing->get_bake_programs(shader_container_driver, raytracing_simple_shadows, raytracing_ser, raytracing_specular_motion_vectors, raytracing_transparent_shadows, raytracing_decal_mode, raytracing_transparency_peeling, raytracing_shadow_groups, raytracing_specular_energy_compensation, raytracing_raster_brdf, raytracing_nrd_direct_light, raytracing_ray_cones, programs);
	}

	for (const SceneShaderRaytracing::BakeProgram &program : programs) {
		// Where SceneShaderRaytracing's binary cache keeps it, under the shader cache.
		const String cache_path = String("SceneShaderRaytracing").path_join(SceneShaderRaytracing::get_binary_cache_file_name(program.cache_key, shader_container_driver));
		if (shader_paths_processed.has(cache_path)) {
			continue;
		}
		shader_paths_processed.insert(cache_path);

		RaytracingWorkItem work_item;
		work_item.cache_path = cache_path;
		work_item.shader_name = program.name;
		work_item.resource_name = p_resource_name;
		for (const RD::ShaderStage stage : program.stages) {
			work_item.stages.push_back(stage);
		}
		work_item.stage_sources = program.sources;

		RaytracingItem item;
		item.name = p_resource_name.is_empty() ? program.name : p_resource_name + " (" + program.name + ")";
		item.cache_path = cache_path;
		item.task = WorkerThreadPool::get_singleton()->add_template_task(this, &ShaderBakerExportPlugin::_process_raytracing_work_item, work_item);
		raytracing_items.push_back(item);
		tasks_total++;
	}
}

// NRD's compute programs, from the SPIR-V the engine embeds, as NRDDenoiser makes them at their first use. Only with the path
// tracer's shaders: NRD denoises it alone.
void ShaderBakerExportPlugin::_customize_nrd_programs() {
	if (!bool(get_option("shader_baker/path_tracing"))) {
		return;
	}
	LocalVector<RendererRD::NRDDenoiser::BakeProgram> programs;
	RendererRD::NRDDenoiser::get_bake_programs(programs);
	for (const RendererRD::NRDDenoiser::BakeProgram &program : programs) {
		const String cache_path = RendererRD::NRDDenoiser::get_cache_file_name(program.cache_key, shader_container_driver);
		if (shader_paths_processed.has(cache_path)) {
			continue;
		}
		shader_paths_processed.insert(cache_path);

		RaytracingWorkItem work_item;
		work_item.cache_path = cache_path;
		work_item.shader_name = program.name;
		work_item.spirv = program.spirv;

		RaytracingItem item;
		item.name = program.name;
		item.cache_path = cache_path;
		item.nrd = true;
		item.task = WorkerThreadPool::get_singleton()->add_template_task(this, &ShaderBakerExportPlugin::_process_raytracing_work_item, work_item);
		raytracing_items.push_back(item);
		tasks_total++;
	}
}

void ShaderBakerExportPlugin::_process_raytracing_work_item(RaytracingWorkItem p_work_item) {
	List<ActiveShader>::Element *job = nullptr;
	if (!tasks_cancelled) {
		job = _start_shader(p_work_item.resource_name.is_empty() ? p_work_item.shader_name : "RT " + p_work_item.resource_name);
		// As SceneShaderRaytracing compiles them at run time: each stage on its own, the binary from all of them.
		Vector<RD::ShaderStageSPIRVData> spirv_data;
		if (!p_work_item.spirv.is_empty()) {
			RD::ShaderStageSPIRVData stage;
			stage.shader_stage = RD::SHADER_STAGE_COMPUTE;
			stage.spirv = p_work_item.spirv;
			spirv_data.push_back(stage);
		}
		for (int i = 0; i < p_work_item.stages.size(); i++) {
			RD::ShaderStageSPIRVData stage;
			String error;
			stage.shader_stage = RD::ShaderStage(p_work_item.stages[i]);
			stage.spirv = RD::get_singleton()->shader_compile_spirv_from_source(stage.shader_stage, p_work_item.stage_sources[i], RD::SHADER_LANGUAGE_GLSL, &error);
			if (stage.spirv.is_empty()) {
				ERR_PRINT(vformat("Unable to compile the %s stage of the path tracing shader %s: %s", RD::SHADER_STAGE_NAMES[stage.shader_stage], p_work_item.shader_name, error));
				spirv_data.clear();
				break;
			}
			spirv_data.push_back(stage);
		}

		if (!spirv_data.is_empty()) {
			Ref<RenderingShaderContainer> shader_container = shader_container_format->create_container();
			if (unlikely(!shader_container->set_code_from_spirv(p_work_item.shader_name, spirv_data))) {
				ERR_PRINT(vformat("Failed to compile the path tracing shader %s to native code.", p_work_item.shader_name));
			} else {
				PackedByteArray shader_bytes = shader_container->to_bytes();
				MutexLock lock(shader_work_results_mutex);
				raytracing_work_results[p_work_item.cache_path] = shader_bytes;
			}
		}
	}

	_finish_shader(job);
}

ShaderBakerExportPlugin::ShaderBakerExportPlugin() {
	// Do nothing.
}

ShaderBakerExportPlugin::~ShaderBakerExportPlugin() {
	// Do nothing.
}

void ShaderBakerExportPlugin::add_platform(Ref<ShaderBakerExportPluginPlatform> p_platform) {
	platforms.push_back(p_platform);
}

void ShaderBakerExportPlugin::remove_platform(Ref<ShaderBakerExportPluginPlatform> p_platform) {
	platforms.erase(p_platform);
}
