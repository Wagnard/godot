/**************************************************************************/
/*  scene_pipeline_preload.cpp                                            */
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

#include "scene_pipeline_preload.h"

#if defined(RD_ENABLED) && !defined(_3D_DISABLED)

#include "core/config/project_settings.h"
#include "core/io/resource_load_observer.h"
#include "core/object/worker_thread_pool.h"
#include "servers/rendering/rendering_compilation_pool.h"
#include "servers/rendering/rendering_server.h"
#include "servers/rendering/shader_language.h"
#include "servers/rendering/shader_preprocessor.h"

// Use the player's renderer defines and the public resource path, exactly
// like Shader::set_code(). Never subscribe the temporary RID owner to
// include changes. Only the real shader can edit the RID after handoff.
struct ScenePipelinePreload::IncludeJob {
	WorkerThreadPool::TaskID task = WorkerThreadPool::INVALID_TASK_ID;
	String path;
	String code;
	String raster;
	String rt;
	HashSet<Ref<ShaderInclude>> includes;
	bool valid = false;

	static void run(void *p_job) {
		IncludeJob &job = *static_cast<IncludeJob *>(p_job);
		ShaderPreprocessor raster;
		ShaderPreprocessor rt;
		rt.add_define("RT", "1");
		HashSet<Ref<ShaderInclude>> rt_includes;
		job.valid = raster.preprocess(job.code, job.path, job.raster, &job.includes) == OK &&
				ShaderLanguage::get_shader_type(job.raster) == "spatial" &&
				rt.preprocess(job.code, job.path, job.rt, &rt_includes) == OK;
		for (const Ref<ShaderInclude> &dependency : rt_includes) {
			job.includes.insert(dependency);
		}
	}
};

namespace {
// Never seed ResourceCache with a substitute. The scene loader must deserialize
// the actual Shader and all of its properties, even when it finds a prepared RID.
struct PendingShader {
	const ScenePipelinePreload *tree;
	Ref<Shader> owner;
	String raster;
	String rt;
	// ResourceCache is weak. Pin dependencies through the real shader's
	// preprocessing, without connecting them to the temporary owner.
	Vector<Ref<ShaderInclude>> includes;
};
Mutex pending_mutex;
HashMap<String, PendingShader> pending_shaders;
SafeFlag has_pending_shaders;

// Only paths cross threads. Material construction, RID use and ownership
// stay with the SceneTree, just like explicit preload groups.
Mutex native_mutex;
HashSet<String> native_scenes;
LocalVector<String> native_pending;
SafeFlag has_native_pending;
void request_native_scene(const String &p_path) {
	MutexLock lock(native_mutex);
	if (native_scenes.erase(p_path)) {
		native_pending.push_back(p_path);
		has_native_pending.set();
	}
}
} // namespace

Ref<Shader> ScenePipelinePreload::_take_embedded_shader(const Shader *p_shader) {
	if (!has_pending_shaders.is_set()) {
		return Ref<Shader>();
	}
	const String path = p_shader->get_path();
	if (!path.contains("::") || p_shader->get_class_name() != SNAME("Shader") || p_shader->get_script_instance() || p_shader->is_local_to_scene() ||
			ResourceCache::get_ref(path).ptr() != p_shader) {
		return Ref<Shader>();
	}
	PendingShader claimed;
	{
		MutexLock lock(pending_mutex);
		const PendingShader *pending = pending_shaders.getptr(path);
		if (!pending) {
			return Ref<Shader>();
		}
		claimed = *pending;
		pending_shaders.erase(path); // Never share a mutable RID with another load.
		has_pending_shaders.set_to(!pending_shaders.is_empty());
	}
	if (claimed.raster != p_shader->preprocessed_code || claimed.rt != p_shader->preprocessed_code_rt) {
		return Ref<Shader>();
	}
	return claimed.owner;
}

Ref<Shader> ScenePipelinePreload::_prepare_embedded_shader(const PackedStringArray &p_description) {
	const String &path = p_description[0];
	const String &code = p_description[1];
	{
		MutexLock lock(pending_mutex);
		if (const PendingShader *pending = pending_shaders.getptr(path)) {
			return pending->owner->code == code ? pending->owner : Ref<Shader>();
		}
	}
	// A subresource can become visible in the cache before its properties
	// have been set. Only reuse one whose RID has already been initialized.
	const auto reusable = [&](const Ref<Shader> &p_loaded) {
		return p_loaded->shader_rid.is_valid() && p_loaded->get_class_name() == SNAME("Shader") &&
				!p_loaded->get_script_instance() && !p_loaded->is_local_to_scene() && p_loaded->code == code;
	};
	Ref<Shader> loaded = ResourceCache::get_ref(path);
	if (loaded.is_valid()) {
		MutexLock lock(loaded->shader_rid_mutex);
		return reusable(loaded) ? loaded : Ref<Shader>();
	}
	Ref<Shader> owner;
	if (code.contains("#") && code.contains("include")) {
		if (!include_job) {
			include_job = memnew(IncludeJob);
			include_job->code = code;
			include_job->path = path;
			include_job->task = WorkerThreadPool::get_singleton()->try_add_native_task(IncludeJob::run, include_job, false, "Preprocess scene shader");
			return Ref<Shader>();
		}
		if (!include_job->valid || include_job->path != path || include_job->code != code) {
			return Ref<Shader>();
		}
		owner.instantiate();
		owner->code = code;
		owner->preprocessed_code = include_job->raster;
		owner->preprocessed_code_rt = include_job->rt;
	} else {
		owner.instantiate();
		owner->set_include_path(path);
		owner->set_code(code);
		if (owner->get_mode() != Shader::MODE_SPATIAL) {
			return Ref<Shader>();
		}
	}
	PendingShader entry{ this, owner, owner->preprocessed_code, owner->preprocessed_code_rt, {} };
	if (include_job) {
		for (const Ref<ShaderInclude> &dependency : include_job->includes) {
			entry.includes.push_back(dependency);
		}
	}
	const RID rid = owner->get_rid();
	if (rid.is_null()) {
		return Ref<Shader>();
	}
	RenderingServer::get_singleton()->shader_set_path_hint(rid, path);
	{
		MutexLock lock(pending_mutex);
		pending_shaders.insert(path, entry);
		has_pending_shaders.set();
	}
	// A threaded scene load may have initialized the shader while we were
	// creating its RID. Follow the same lock order as _check_shader_rid().
	loaded = ResourceCache::get_ref(path);
	if (loaded.is_valid()) {
		MutexLock shader_lock(loaded->shader_rid_mutex);
		if (loaded->shader_rid.is_valid()) {
			MutexLock lock(pending_mutex);
			pending_shaders.erase(path);
			has_pending_shaders.set_to(!pending_shaders.is_empty());
			return reusable(loaded) ? loaded : Ref<Shader>();
		}
	}
	return owner;
}

ScenePipelinePreload::~ScenePipelinePreload() {
	_set_preparing(false);
	if (!native_inventory.is_empty()) {
		ResourceLoadObserver::scene_request.store(nullptr);
		MutexLock native_lock(native_mutex);
		native_scenes.clear();
		native_pending.clear();
		has_native_pending.clear();
	}
	if (include_job) {
		WorkerThreadPool *pool = WorkerThreadPool::get_singleton();
		if (include_job->task != WorkerThreadPool::INVALID_TASK_ID && !pool->try_cancel_task(include_job->task)) {
			pool->wait_for_task_completion(include_job->task);
		}
		memdelete(include_job);
	}
	// Release unclaimed RIDs outside the lock, before the server shuts down.
	LocalVector<PendingShader> release;
	MutexLock lock(pending_mutex);
	for (auto it = pending_shaders.begin(); it;) {
		if (it->value.tree == this) {
			release.push_back(it->value);
			const auto current = it;
			++it;
			pending_shaders.remove(current);
		} else {
			++it;
		}
	}
	has_pending_shaders.set_to(!pending_shaders.is_empty());
}

ScenePipelinePreload::ScenePipelinePreload(const Dictionary &p_catalog) {
	const Variant inventory = ProjectSettings::get_singleton()->get_setting("rendering/pipeline_compilation/_native_inventory", Variant());
	if (inventory.get_type() == Variant::DICTIONARY) {
		native_inventory = inventory;
		if (!native_inventory.is_empty()) {
			MutexLock lock(native_mutex);
			for (const KeyValue<Variant, Variant> &entry : native_inventory) {
				if (entry.key.get_type() == Variant::STRING && entry.value.get_type() == Variant::ARRAY) {
					native_scenes.insert(entry.key);
				}
			}
			ResourceLoadObserver::scene_request.store(&request_native_scene);
		}
	}
	// A shared layout counts towards each group's progress. The pipeline
	// map still compiles each key only once.
	using Layout = Pair<Pair<uint64_t, uint64_t>, uint32_t>;

	const auto add_count = [](const Variant &p_count, uint32_t &r_total) {
		if (p_count.get_type() != Variant::INT || int64_t(p_count) < 0 || int64_t(p_count) > int64_t(INT32_MAX) - r_total) {
			return false;
		}
		r_total += uint32_t(p_count);
		return true;
	};

	for (const KeyValue<Variant, Variant> &item : p_catalog) {
		if (item.key.get_type() != Variant::STRING || item.value.get_type() != Variant::ARRAY) {
			continue;
		}
		HashMap<Variant, HashSet<Layout>> seen;
		Group group;
		group.name = item.key;
		group.progress.instantiate();
		const Array scenes = item.value;
		if (scenes.is_empty()) {
			group.unavailable_scenes++;
		}
		for (const Variant &value : scenes) {
			if (value.get_type() != Variant::DICTIONARY) {
				group.unavailable_scenes++;
				continue;
			}
			const Dictionary data = value;
			const bool legacy = data.get("version", 0) == Variant(1);
			// Version 4 adds 4 to the mode of a surface whose instance can fade.
			const bool fading = data.get("version", 0) == Variant(4);
			const bool embedded = fading || data.get("version", 0) == Variant(3);
			if ((!legacy && !embedded && data.get("version", 0) != Variant(2)) ||
					data.get("shaders", Variant()).get_type() != (legacy ? Variant::PACKED_STRING_ARRAY : Variant::ARRAY) ||
					data.get("surfaces", Variant()).get_type() != Variant::PACKED_INT64_ARRAY) {
				group.unavailable_scenes++;
				continue;
			}
			// Older version 1 catalogs did not report coverage. Keep their
			// usable layouts without promising that the scene was fully inspected.
			bool coverage_known = add_count(data.get("unsupported_materials", Variant()), group.unsupported_materials);
			coverage_known &= add_count(data.get("uninspected_scenes", Variant()), group.uninspected_scenes);
			coverage_known &= add_count(data.get("unavailable_scenes", Variant()), group.unavailable_scenes);
			if (!coverage_known) {
				group.uninspected_scenes++;
			}
			const Array shaders_in_scene = data["shaders"];
			const PackedInt64Array entries = data["surfaces"];
			if (entries.size() % 6 != 0) {
				group.unavailable_scenes++;
				continue;
			}
			bool invalid_entry = false;
			for (int i = 0; i < entries.size(); i += 6) {
				const int64_t index = entries[i];
				if (index < -1 || index >= shaders_in_scene.size() ||
						entries[i + 3] < 0 || entries[i + 3] >= RSE::PRIMITIVE_MAX ||
						entries[i + 4] < 0 || entries[i + 4] >= RSE::PRIMITIVE_MAX ||
						entries[i + 5] < 0 || entries[i + 5] > (fading ? 6 : 2) || entries[i + 5] == 3) {
					invalid_entry = true;
					continue;
				}
				Variant shader;
				if (index != -1) {
					shader = shaders_in_scene[index];
					if (shader.get_type() == Variant::STRING) {
						const String path = shader;
						if (!path.is_resource_file() || !path.has_extension("gdshader")) {
							invalid_entry = true;
							continue;
						}
					} else if (embedded && shader.get_type() == Variant::PACKED_STRING_ARRAY) {
						const PackedStringArray description = shader;
						if (description.size() != 2 || !description[0].begins_with("res://") || !description[0].contains("::") ||
								description[1].is_empty()) {
							invalid_entry = true;
							continue;
						}
					} else if (shader.get_type() != Variant::PACKED_BYTE_ARRAY || PackedByteArray(shader).is_empty()) {
						invalid_entry = true;
						continue;
					}
				}

				RenderingServerTypes::PipelineSurface surface;
				surface.format = entries[i + 1];
				surface.shadow_format = entries[i + 2];
				surface.primitive = RSE::PrimitiveType(entries[i + 3]);
				surface.shadow_primitive = RSE::PrimitiveType(entries[i + 4]);
				surface.instanced = (entries[i + 5] & 3) == 1;
				surface.particles = (entries[i + 5] & 3) == 2;
				surface.fades = entries[i + 5] & 4;
				const Layout layout({ surface.format, surface.shadow_format }, uint32_t(surface.primitive) | (uint32_t(surface.shadow_primitive) << 8) | (uint32_t(entries[i + 5]) << 16));
				HashSet<Layout> &layouts = seen[shader];
				if (!layouts.has(layout)) {
					layouts.insert(layout);
					group.requests.push_back({ shader, surface });
				}
			}
			if (invalid_entry) {
				group.unavailable_scenes++;
			}
		}
		// Preserve a group even when every item was unavailable. The caller
		// must be able to distinguish that from an unknown group name.
		groups.push_back(std::move(group));
	}
}

bool ScenePipelinePreload::request_group(const String &p_name) {
	for (uint32_t i = 0; i < groups.size(); i++) {
		Group &group = groups[i];
		if (group.name == p_name) {
			if (!group.requested) {
				group.requested = true;
				request_order.push_back(i);
			}
			return true;
		}
	}
	return false;
}

void ScenePipelinePreload::_update_native(RenderingServer *p_rs) {
	LocalVector<String> requested;
	{
		MutexLock lock(native_mutex);
		requested = std::move(native_pending);
		has_native_pending.clear();
	}
	for (const String &path : requested) {
		const Array layouts = native_inventory[path];
		for (const Variant &layout : layouts) {
			if (layout.get_type() != Variant::ARRAY) {
				continue;
			}
			const Array fields = layout;
			if ((fields.size() != 3 && fields.size() != 4) || fields[0].get_type() != Variant::PACKED_BYTE_ARRAY ||
					fields[1].get_type() != Variant::INT || fields[2].get_type() != Variant::INT ||
					int64_t(fields[2]) < 0 || int64_t(fields[2]) >= RSE::PRIMITIVE_MAX || int64_t(fields[1]) <= 0) {
				continue;
			}
			RenderingServerTypes::PipelineSurface surface;
			surface.prefer_offscreen_msaa = true;
			surface.format = surface.shadow_format = uint64_t(fields[1]);
			surface.primitive = surface.shadow_primitive = RSE::PrimitiveType(int64_t(fields[2]));
			surface.fades = fields.size() == 4 && fields[3] == Variant(true);
			native_requests.push_back({ fields[0], surface });
		}
	}
	// The real meshes may be decoding textures on another thread. No
	// resources are loaded here and no scene is marked ready by these hints.
	for (uint32_t i = 0; i < 16 && native_next < native_requests.size(); i++) {
		const Request &request = native_requests[native_next++];
		const Ref<BaseMaterial3D> *material = materials.getptr(request.shader);
		if (!material) {
			material = &materials.insert(request.shader, BaseMaterial3D::from_pipeline_shader_description(request.shader))->value;
		}
		if (material->is_valid()) {
			const RID shader = (*material)->get_shader_rid();
			if (shader.is_valid()) {
				p_rs->mesh_precompile_surface(shader, request.surface);
			}
		}
	}
	if (native_next == native_requests.size()) {
		native_requests.clear();
		native_next = 0;
	}
}

bool ScenePipelinePreload::_collect_shader(const String &p_path, const Ref<ResourceLoader::LoadToken> &p_token) {
	Ref<Shader> shader;
	if (p_token.is_valid()) {
		const ResourceLoader::ThreadLoadStatus status = p_token->get_status();
		if (status == ResourceLoader::THREAD_LOAD_IN_PROGRESS) {
			return false;
		}
		if (status != ResourceLoader::THREAD_LOAD_INVALID_RESOURCE) {
			shader = ResourceLoader::_load_complete(*p_token.ptr(), nullptr);
		}
		// A concurrent private load can have won the race on this path.
		// Only the cached shader has a reusable pipeline map.
		if (shader.is_valid() && ResourceCache::get_ref(p_path).ptr() != shader.ptr()) {
			shader.unref();
		}
	}
	// Remember failures too. Each layout that uses this path reports a skip.
	shaders.insert(p_path, shader);
	return true;
}

void ScenePipelinePreload::_update_shader_loads() {
	for (auto it = pending_loads.begin(); it;) {
		const auto current = it;
		++it;
		if (_collect_shader(current->key, current->value)) {
			pending_loads.remove(current);
		}
	}

	// Bound both the number of outstanding loads and the work per frame,
	// even when every resource is cached or many layouts share one path.
	constexpr uint32_t max_loads = 8;
	uint32_t budget = max_loads;
	uint32_t lookahead = 64;
	while (load_group < request_order.size() && pending_loads.size() < max_loads && budget && lookahead) {
		lookahead--;
		const Group &group = groups[request_order[load_group]];
		if (load_request == group.requests.size()) {
			load_group++;
			load_request = 0;
			continue;
		}
		const Request &request = group.requests[load_request++];
		if (request.shader.get_type() != Variant::STRING) {
			continue;
		}
		const String path = request.shader;
		if (shaders.has(path) || pending_loads.has(path)) {
			continue;
		}
		// Private tokens do not consume a script's public load request.
		budget--;
		Ref<ResourceLoader::LoadToken> token = ResourceLoader::_load_start(path, "Shader", ResourceLoader::LOAD_THREAD_SPAWN_SINGLE, ResourceLoader::CACHE_MODE_REUSE);
		if (!_collect_shader(path, token)) {
			pending_loads.insert(path, token);
		}
	}
}

void ScenePipelinePreload::_set_preparing(bool p_preparing) {
	if (preparing != p_preparing) {
		preparing = p_preparing;
		RenderingCompilationPool::set_preparing_groups(p_preparing, GLOBAL_GET("rendering/pipeline_compilation/scene_groups_thread_ratio"));
	}
}

void ScenePipelinePreload::update(RenderingServer *p_rs) {
	if (has_native_pending.is_set() || native_next < native_requests.size()) {
		_update_native(p_rs);
	}
	if (request_order.is_empty()) {
		return;
	}
	bool compiling = false;
	for (uint32_t index : request_order) {
		if (groups[index].progress->pending_pipelines.get() > 0) {
			compiling = true;
			break;
		}
	}
	_set_preparing(compiling);
	if (load_group < request_order.size() || !pending_loads.is_empty()) {
		_update_shader_loads();
	}

	const uint64_t current = p_rs->mesh_get_pipeline_preload_generation();
	if (include_job) {
		WorkerThreadPool *pool = WorkerThreadPool::get_singleton();
		if (!pool->is_task_completed(include_job->task)) {
			return;
		}
		pool->wait_for_task_completion(include_job->task);
		include_job->task = WorkerThreadPool::INVALID_TASK_ID;
		if (generation != current) {
			memdelete(include_job);
			include_job = nullptr;
		}
	}
	if (generation != current) {
		// Previous tasks can still publish results. Never charge those
		// callbacks to the new configuration or change a live ticket.
		for (uint32_t index : request_order) {
			Group &item = groups[index];
			item.progress.instantiate();
			item.issued = 0;
		}
		generation = current;
		group_index = 0;
	}
	if (group_index == request_order.size()) {
		return;
	}
	Group &group = groups[request_order[group_index]];
	uint32_t &request_index = group.issued;
	// A cached shader can appear on many vertex layouts. Bound the number
	// of render commands even when all the dependencies are already loaded.
	constexpr uint32_t max_requests_per_frame = 32;
	uint32_t new_external_shaders_left = 8;
	for (uint32_t n = 0; n < max_requests_per_frame && request_index < group.requests.size(); n++) {
		const Request &request = group.requests[request_index];
		RID shader;
		Ref<Shader> embedded;
		if (request.shader.get_type() == Variant::PACKED_STRING_ARRAY) {
			embedded = _prepare_embedded_shader(request.shader);
			if (include_job) {
				if (include_job->task != WorkerThreadPool::INVALID_TASK_ID) {
					return; // The job owns the current request until its result is collected.
				}
				memdelete(include_job);
				include_job = nullptr;
			}
			if (embedded.is_null() || (shader = embedded->get_rid()).is_null()) {
				group.progress->skipped.increment();
				request_index++;
				continue;
			}
		} else if (request.shader.get_type() == Variant::PACKED_BYTE_ARRAY) {
			// Keep a single owner of the shared shader key. No scene, texture or
			// gameplay resource is needed to prepare this material's pipelines.
			const Ref<BaseMaterial3D> *material = materials.getptr(request.shader);
			if (!material) {
				material = &materials.insert(request.shader, BaseMaterial3D::from_pipeline_shader_description(request.shader))->value;
			}
			if (material->is_null() || (shader = (*material)->get_shader_rid()).is_null()) {
				group.progress->skipped.increment();
				request_index++;
				continue;
			}
		} else if (request.shader.get_type() == Variant::STRING) {
			const String path = request.shader;
			const Ref<Shader> *loaded = shaders.getptr(path);
			if (!loaded) {
				return; // Only the reads run ahead. Submit layouts in request order.
			}
			if (loaded->is_null() || !(*loaded)->is_text_shader() || (*loaded)->get_mode() != Shader::MODE_SPATIAL) {
				group.progress->skipped.increment();
				request_index++;
				continue;
			}
			// Reads can finish while an earlier group is still being submitted.
			// Bound first-use shader creation separately from layouts sharing a RID.
			{
				MutexLock lock((*loaded)->shader_rid_mutex);
				if ((*loaded)->shader_rid.is_null()) {
					if (new_external_shaders_left == 0) {
						return;
					}
					new_external_shaders_left--;
				}
			}
			shader = (*loaded)->get_rid();
			if (shader.is_null()) {
				group.progress->skipped.increment();
				request_index++;
				continue;
			}
		}
		RenderingServerTypes::PipelineSurface surface = request.surface;
		surface.progress = group.progress;
		p_rs->mesh_precompile_surface(shader, surface);
		request_index++;
	}

	// The next group can submit once all earlier descriptions have been
	// handled. Do not serialize the groups' driver calls.
	if (request_index == group.requests.size() && group.progress->pending.get() == 0) {
		group_index++;
	}
}

Dictionary ScenePipelinePreload::get_status(RenderingServer *p_rs) const {
	Dictionary result;
	for (const Group &group : groups) {
		const RenderingServerTypes::PipelinePreload &progress = *group.progress.ptr();
		const uint32_t pending = progress.pending.get();
		const bool finished = group.requested && group.issued == group.requests.size() && pending == 0 && progress.pending_pipelines.get() == 0;
		Dictionary entry;
		entry["requested"] = group.requested;
		entry["generation"] = generation;
		const bool complete = !group.unsupported_materials && !group.uninspected_scenes && !group.unavailable_scenes;
		entry["coverage_complete"] = complete;
		entry["unsupported_materials"] = group.unsupported_materials;
		entry["uninspected_scenes"] = group.uninspected_scenes;
		entry["unavailable_scenes"] = group.unavailable_scenes;
		entry["layouts_total"] = group.requests.size();
		entry["layouts_processed"] = group.issued - pending;
		entry["layouts_skipped"] = progress.skipped.get();
		entry["pipelines_created"] = progress.published.get();
		entry["pipelines_failed"] = progress.failed.get();
		entry["pipelines_cancelled"] = progress.cancelled.get();
		entry["pipelines_total"] = progress.pipelines.get();
		const bool current = generation == p_rs->mesh_get_pipeline_preload_generation();
		entry["finished"] = finished && current;
		entry["ready"] = finished && current && complete && !progress.skipped.get() && !progress.failed.get() &&
				!progress.cancelled.get() && progress.published.get() == progress.pipelines.get();
		result[group.name] = entry;
	}
	return result;
}

#endif
