/**************************************************************************/
/*  pipeline_hash_map_rd.h                                                */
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
#include "core/os/condition_variable.h"
#include "core/os/mutex.h"
#include "core/os/rw_lock.h"
#include "core/templates/hash_map.h"
#include "core/templates/local_vector.h"
#include "core/templates/rb_map.h"
#include "core/templates/rb_set.h"
#include "core/templates/rid.h"
#include "core/templates/vector.h"
#include "servers/rendering/rendering_compilation_pool.h"
#include "servers/rendering/rendering_device.h"
#include "servers/rendering/rendering_server_enums.h"
#include "servers/rendering/rendering_server_types.h"

#define PRINT_PIPELINE_COMPILATION_KEYS 0

// Background pipeline compilations of every PipelineHashMapRD that haven't finished yet.
inline SafeNumeric<uint32_t> pipeline_hash_map_rd_compilations_in_flight;

template <typename Key, typename CreationClass, typename CreationFunction>
class PipelineHashMapRD {
private:
	CreationClass *creation_object = nullptr;
	CreationFunction creation_function = nullptr;
	Mutex *compilations_mutex = nullptr;
	uint32_t *compilations = nullptr;
	RBMap<uint32_t, RID> hash_map;
	RWLock hash_map_lock; // Lets several threads look pipelines up while one of them adds the compiled ones.
	LocalVector<Pair<uint32_t, RID>> compiled_queue;
	Mutex compiled_queue_mutex;
	RBSet<uint32_t> compilation_set;
	// A task may still use this object after publishing its pipeline. Keep its ID until the task finishes or
	// invalidation cancels it. Once the pipeline is in hash_map, its task's ID is in published_tasks.
	// Threads waiting for a pipeline never take its ID: another thread may wait for the same pipeline.
	HashMap<uint32_t, WorkerThreadPool::TaskID> compilation_tasks;
	LocalVector<WorkerThreadPool::TaskID> published_tasks;
	uint32_t unfinished_tasks = 0; // Those that may still use this object, whoever waits for them.
	uint32_t invalidations = 0; // While above zero, compile_pipeline() refuses.
	// A compilation runs once, in its task or in the first thread that needs the pipeline before the task starts (the task
	// does nothing then, or is cancelled on invalidation).
	// Threads wait for the running compilation, never for a queued task: blocking several pool threads on a task still
	// queued could leave no thread to run it.
	RBSet<uint32_t> started_compilations;
	RBSet<uint32_t> running_compilations;
	ConditionVariable compilations_condition; // With local_mutex: running_compilations or unfinished_tasks shrank.
	BinaryMutex local_mutex;

	// Under local_mutex. Only preloads add observers. A batch owns no shader, map or worker task.
	using PreloadObservers = LocalVector<Ref<RenderingServerTypes::PipelinePreload>>;
	HashMap<uint32_t, PreloadObservers> preload_observers;

	// The creation callback returns void and can fail without publishing anything.
	// Hold the queue lock across both lookups so a concurrent transfer into hash_map
	// cannot hide a result. _add_new_pipelines_to_map() drops both locks before taking local_mutex.
	bool _pipeline_published(uint32_t p_hash) {
		MutexLock queue_lock(compiled_queue_mutex);
		RID pipeline;
		if (_find_pipeline(p_hash, pipeline)) {
			return pipeline.is_valid();
		}
		for (uint32_t i = compiled_queue.size(); i > 0; i--) {
			if (compiled_queue[i - 1].first == p_hash) {
				return compiled_queue[i - 1].second.is_valid();
			}
		}
		return false;
	}

	void _compile_task(Key p_key) {
		const uint32_t key_hash = p_key.hash();
		bool compile = false;
		{
			MutexLock local_lock(local_mutex);
			if (!started_compilations.has(key_hash)) { // Else compiled by the thread that needed it.
				started_compilations.insert(key_hash);
				running_compilations.insert(key_hash);
				compile = true;
			}
		}
		if (compile) {
			_compile_and_finish(p_key, key_hash);
		}

		// The last use of this object: it may be deleted as soon as the lock is released.
		MutexLock local_lock(local_mutex);
		unfinished_tasks--;
		compilations_condition.notify_all();
	}

	// Runs once per submitted pipeline (in its task or inline), so it ends the compilation counted by compile_pipeline().
	void _compile_and_finish(const Key &p_key, uint32_t p_key_hash) {
		(creation_object->*creation_function)(p_key);
		pipeline_hash_map_rd_compilations_in_flight.decrement();

		MutexLock local_lock(local_mutex);
		running_compilations.erase(p_key_hash);
		if (unlikely(!preload_observers.is_empty())) {
			PreloadObservers *observers = preload_observers.getptr(p_key_hash);
			if (observers) {
				const bool published = _pipeline_published(p_key_hash);
				for (const Ref<RenderingServerTypes::PipelinePreload> &batch : *observers) {
					batch->finish_pipeline(published);
				}
				preload_observers.erase(p_key_hash);
			}
		}
		compilations_condition.notify_all();
	}

	// Waits for a task whose ID was taken. The pool refuses (ERR_BUSY) when the caller is one of its own threads and runs a
	// newer task: the ID goes back to those _add_new_pipelines_to_map() frees once their task is over.
	void _wait_for_task(WorkerThreadPool::TaskID p_task_id) {
		if (RenderingCompilationPool::get()->wait_for_task_completion(p_task_id) != OK) {
			MutexLock local_lock(local_mutex);
			published_tasks.push_back(p_task_id);
		}
	}

	// Compiles a submitted pipeline here if its task hasn't started yet, else waits for the running compilation.
	// Returns false if the pipeline was never submitted.
	bool _wait_for_compilation(const Key &p_key, uint32_t p_key_hash) {
		{
			MutexLock local_lock(local_mutex);
			if (!compilation_set.has(p_key_hash)) {
				return false;
			}

			if (started_compilations.has(p_key_hash)) {
				while (running_compilations.has(p_key_hash)) {
					compilations_condition.wait(local_lock);
				}
				return true;
			}

			started_compilations.insert(p_key_hash);
			running_compilations.insert(p_key_hash);
		}

		_compile_and_finish(p_key, p_key_hash);
		return true;
	}

	bool _add_new_pipelines_to_map() {
		thread_local Vector<uint32_t> hashes_added;
		hashes_added.clear();

		{
			MutexLock lock(compiled_queue_mutex);
			if (compiled_queue.is_empty()) {
				return false;
			}

			RWLockWrite write_lock(hash_map_lock);
			for (const Pair<uint32_t, RID> &pair : compiled_queue) {
				hash_map[pair.first] = pair.second;
				hashes_added.push_back(pair.first);
			}

			compiled_queue.clear();
		}

		{
			MutexLock local_lock(local_mutex);
			for (uint32_t hash : hashes_added) {
				HashMap<uint32_t, WorkerThreadPool::TaskID>::Iterator task_it = compilation_tasks.find(hash);
				if (task_it != compilation_tasks.end()) {
					published_tasks.push_back(task_it->value);
					compilation_tasks.remove(task_it);
				}
			}

			// Waiting for a completed task returns at once and frees it. One that published its pipeline but is not over yet
			// (or not started, its pipeline compiled by the thread that needed it) is left for the next call: no stall here.
			for (uint32_t i = 0; i < published_tasks.size();) {
				if (RenderingCompilationPool::get()->is_task_completed(published_tasks[i])) {
					RenderingCompilationPool::get()->wait_for_task_completion(published_tasks[i]);
					published_tasks.remove_at_unordered(i);
				} else {
					i++;
				}
			}
		}

		return !hashes_added.is_empty();
	}

	bool _find_pipeline(uint32_t p_key_hash, RID &r_pipeline) const {
		RWLockRead read_lock(hash_map_lock);
		const RBMap<uint32_t, RID>::Element *e = hash_map.find(p_key_hash);
		if (e == nullptr) {
			return false;
		}

		r_pipeline = e->value();
		return true;
	}

	// Until no task or thread compiles for this object any more. Called while compile_pipeline() refuses.
	void _wait_for_all_pipelines() {
		LocalVector<WorkerThreadPool::TaskID> tasks_to_wait;
		{
			MutexLock local_lock(local_mutex);
			// Cancel all queued work before waiting for any worker. A pipeline compiled inline can
			// already be published while its now redundant task is still queued.
			for (WorkerThreadPool::TaskID id : published_tasks) {
				if (RenderingCompilationPool::get()->try_cancel_task(id)) {
					unfinished_tasks--;
				} else {
					tasks_to_wait.push_back(id);
				}
			}
			published_tasks.clear();
			for (const KeyValue<uint32_t, WorkerThreadPool::TaskID> &key_value : compilation_tasks) {
				if (!RenderingCompilationPool::get()->try_cancel_task(key_value.value)) {
					tasks_to_wait.push_back(key_value.value);
					continue;
				}
				unfinished_tasks--;
				if (!started_compilations.has(key_value.key)) {
					// Prevent _wait_for_compilation() from starting it inline after we release local_mutex.
					compilation_set.erase(key_value.key);
					pipeline_hash_map_rd_compilations_in_flight.decrement();
				}
			}
			compilation_tasks.clear();
			if (unfinished_tasks == 0) {
				compilations_condition.notify_all();
			}
		}

		for (WorkerThreadPool::TaskID task_id : tasks_to_wait) {
			_wait_for_task(task_id);
		}

		// The tasks whose ID another call took, or that the pool refused to wait for, and the compilations that run in other threads.
		MutexLock local_lock(local_mutex);
		while (unfinished_tasks > 0 || !running_compilations.is_empty()) {
			compilations_condition.wait(local_lock);
		}
	}

	void _begin_invalidation() {
		MutexLock local_lock(local_mutex);
		invalidations++;
		// Both queued and running results will be discarded. Detach before cancellation
		// or an inline takeover can finish, including when the shader is being destroyed.
		if (!preload_observers.is_empty()) {
			for (const KeyValue<uint32_t, PreloadObservers> &entry : preload_observers) {
				for (const Ref<RenderingServerTypes::PipelinePreload> &batch : entry.value) {
					batch->cancel_pipeline();
				}
			}
			preload_observers.clear();
		}
	}

	void _end_invalidation() {
		MutexLock local_lock(local_mutex);
		invalidations--;
	}

public:
	// Deletes the pipelines, as clear_pipelines(), then refuses new compilations for its lifetime. For the code that
	// changes what the creation function reads (a shader's set_code()): hold one from before the first change to after the
	// last. Meshes loading in other threads ask for pipelines meanwhile: theirs are compiled when they are needed instead.
	class Invalidation {
		PipelineHashMapRD &pipelines;

	public:
		explicit Invalidation(PipelineHashMapRD &p_pipelines) :
				pipelines(p_pipelines) {
			pipelines._begin_invalidation();
			pipelines.clear_pipelines();
		}
		~Invalidation() {
			pipelines._end_invalidation();
		}

		Invalidation(const Invalidation &) = delete;
		Invalidation &operator=(const Invalidation &) = delete;
	};

	// Called on the render thread after compile_pipeline(), including cache hits and
	// requests made earlier by another source. Never run or wait for a task here.
	void observe_preload(RID p_version, uint32_t p_hash, const Ref<RenderingServerTypes::PipelinePreload> &p_batch) {
		if (!p_batch->register_pipeline(p_version, p_hash)) {
			return;
		}
		MutexLock local_lock(local_mutex);
		if (invalidations > 0 || !compilation_set.has(p_hash)) {
			p_batch->cancel_pipeline();
		} else if (started_compilations.has(p_hash) && !running_compilations.has(p_hash)) {
			p_batch->finish_pipeline(_pipeline_published(p_hash));
		} else {
			preload_observers[p_hash].push_back(p_batch);
		}
	}

	void add_compiled_pipeline(uint32_t p_hash, RID p_pipeline) {
		compiled_queue_mutex.lock();
		compiled_queue.push_back({ p_hash, p_pipeline });
		compiled_queue_mutex.unlock();
	}

	// Start compilation of a pipeline ahead of time in the background, unless it was already submitted or the pipelines are being invalidated. Source is only used for collecting statistics.
	void compile_pipeline(const Key &p_key, uint32_t p_key_hash, RSE::PipelineSource p_source, bool p_high_priority) {
		DEV_ASSERT((creation_object != nullptr) && (creation_function != nullptr) && "Creation object and function was not set before attempting to compile a pipeline.");

		MutexLock local_lock(local_mutex);
		if (invalidations > 0) {
			return;
		}
		if (compilation_set.has(p_key_hash)) {
			// Check if the pipeline was already submitted.
			return;
		}

		// Record the pipeline as submitted, a task can't be started for it again.
		compilation_set.insert(p_key_hash);

		if (compilations_mutex != nullptr) {
			MutexLock compilations_lock(*compilations_mutex);
			compilations[p_source]++;
		}

#if PRINT_PIPELINE_COMPILATION_KEYS
		String source_name = "UNKNOWN";
		switch (p_source) {
			case RSE::PIPELINE_SOURCE_CANVAS:
				source_name = "CANVAS";
				break;
			case RSE::PIPELINE_SOURCE_MESH:
				source_name = "MESH";
				break;
			case RSE::PIPELINE_SOURCE_SURFACE:
				source_name = "SURFACE";
				break;
			case RSE::PIPELINE_SOURCE_DRAW:
				source_name = "DRAW";
				break;
			case RSE::PIPELINE_SOURCE_SPECIALIZATION:
				source_name = "SPECIALIZATION";
				break;
		}

		print_line("HASH:", p_key_hash, "SOURCE:", source_name);
#endif

		// Queue a background compilation task (its ID is the compilation pool's, as every task of compilation_tasks).
		unfinished_tasks++;
		pipeline_hash_map_rd_compilations_in_flight.increment();
		WorkerThreadPool::TaskID task_id = RenderingCompilationPool::get()->add_template_task(this, &PipelineHashMapRD::_compile_task, p_key, p_high_priority, "PipelineCompilation");
		compilation_tasks.insert(p_key_hash, task_id);
	}

	// For a pipeline given to compile_pipeline(): returns once it is compiled, by this thread if its task has not started yet.
	void wait_for_pipeline(const Key &p_key, uint32_t p_key_hash) {
		_wait_for_compilation(p_key, p_key_hash);
	}

	// Retrieve a pipeline. It'll return an empty pipeline if it's not available yet, but it'll be guaranteed to succeed if 'wait for compilation' is true and stall as necessary. Source is just an optional number to aid debugging.
	RID get_pipeline(const Key &p_key, uint32_t p_key_hash, bool p_wait_for_compilation, RSE::PipelineSource p_source) {
		RID pipeline;
		if (_find_pipeline(p_key_hash, pipeline)) {
			return pipeline;
		}

		// Check if there's any new pipelines that need to be added and try again. This method triggers a mutex lock.
		if (_add_new_pipelines_to_map() && _find_pipeline(p_key_hash, pipeline)) {
			return pipeline;
		}

		// Request compilation. The method will ignore the request if it's already being compiled.
		compile_pipeline(p_key, p_key_hash, p_source, p_wait_for_compilation);

		if (!p_wait_for_compilation) {
			return RID();
		}

		if (!_wait_for_compilation(p_key, p_key_hash)) {
			return RID(); // Refused, not failed: a later call compiles it.
		}
		_add_new_pipelines_to_map();

		if (!_find_pipeline(p_key_hash, pipeline)) {
			// Pipeline could not be compiled due to an internal error. Store an empty RID so compilation is not attempted again.
			RWLockWrite write_lock(hash_map_lock);
			if (!hash_map.has(p_key_hash)) {
				hash_map.insert(p_key_hash, RID());
			}
		}

		return pipeline;
	}

	// Delete all cached pipelines. Can stall if background compilation is in progress.
	void clear_pipelines() {
		// A pipeline submitted from another thread between the wait and the clear would be forgotten with its task running.
		_begin_invalidation();

		_wait_for_all_pipelines();
		_add_new_pipelines_to_map();

		{
			RWLockWrite write_lock(hash_map_lock);
			for (const KeyValue<uint32_t, RID> &entry : hash_map) {
				if (entry.value.is_valid()) { // Null if its compilation failed.
					RD::get_singleton()->free_rid(entry.value);
				}
			}
			hash_map.clear();
		}
		{
			MutexLock local_lock(local_mutex);
			compilation_set.clear();
			started_compilations.clear();
		}

		_end_invalidation();
	}

	// For the end of the renderer. A shader the game never freed outlives the objects the creation function uses: cancel
	// what is queued, wait for what runs, and refuse any other compilation from now on.
	void stop_compilations() {
		_begin_invalidation();
		_wait_for_all_pipelines();
	}

	// Set the external pipeline compilations array to increase the counters on every time a pipeline is compiled.
	void set_compilations(uint32_t *p_compilations, Mutex *p_compilations_mutex) {
		compilations = p_compilations;
		compilations_mutex = p_compilations_mutex;
	}

	void set_creation_object_and_function(CreationClass *p_creation_object, CreationFunction p_creation_function) {
		creation_object = p_creation_object;
		creation_function = p_creation_function;
	}

	PipelineHashMapRD() {}

	~PipelineHashMapRD() {
		clear_pipelines();
	}
};
