/**************************************************************************/
/*  test_worker_thread_pool.cpp                                           */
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

#include "tests/test_macros.h"

TEST_FORCE_LINK(test_worker_thread_pool)

#include "core/object/callable_mp.h"
#include "core/object/worker_thread_pool.h"
#include "core/os/os.h"

namespace TestWorkerThreadPool {

static LocalVector<SafeNumeric<int>> counter;
static SafeFlag exit;

static void static_test(void *p_arg) {
	counter[(uint64_t)p_arg].increment();
	counter[0].add(2);
}
static void static_callable_test() {
	counter[0].sub(2);
}
TEST_CASE("[WorkerThreadPool] Process threads using individual tasks") {
	for (int iterations = 0; iterations < 500; iterations++) {
		const int count = Math::pow(2.0f, Math::random(0.0f, 5.0f));
		const bool low_priority = Math::rand() % 2;

		LocalVector<WorkerThreadPool::TaskID> tasks1;
		LocalVector<WorkerThreadPool::TaskID> tasks2;
		tasks1.resize(count);
		tasks2.resize(count);

		counter.clear();
		counter.resize(count);
		for (int i = 0; i < count; i++) {
			tasks1[i] = WorkerThreadPool::get_singleton()->add_native_task(static_test, (void *)(uintptr_t)i, low_priority);
			tasks2[i] = WorkerThreadPool::get_singleton()->add_task(callable_mp_static(static_callable_test), !low_priority);
		}
		for (int i = 0; i < count; i++) {
			WorkerThreadPool::get_singleton()->wait_for_task_completion(tasks1[i]);
			WorkerThreadPool::get_singleton()->wait_for_task_completion(tasks2[i]);
		}

		bool all_run_once = true;
		for (int i = 0; i < count; i++) {
			//Reduce number of check messages
			all_run_once &= counter[i].get() == 1;
		}
		CHECK(all_run_once);
	}
}

static void static_group_test(void *p_arg, uint32_t p_index) {
	counter[p_index].increment();
	counter[0].add((uintptr_t)p_arg);
}
static void static_callable_group_test(uint32_t p_index) {
	counter[p_index].increment();
	counter[0].sub(2);
}
TEST_CASE("[WorkerThreadPool] Process elements using group tasks") {
	for (int iterations = 0; iterations < 500; iterations++) {
		const int count = Math::pow(2.0f, Math::random(0.0f, 5.0f));
		const int tasks = Math::pow(2.0f, Math::random(0.0f, 5.0f));
		const bool low_priority = Math::rand() % 2;

		counter.clear();
		counter.resize(count);
		WorkerThreadPool::GroupID group1 = WorkerThreadPool::get_singleton()->add_native_group_task(static_group_test, (void *)2, count, tasks, !low_priority);
		WorkerThreadPool::GroupID group2 = WorkerThreadPool::get_singleton()->add_group_task(callable_mp_static(static_callable_group_test), count, tasks, low_priority);
		WorkerThreadPool::get_singleton()->wait_for_group_task_completion(group1);
		WorkerThreadPool::get_singleton()->wait_for_group_task_completion(group2);

		bool all_run_once = true;
		for (int i = 0; i < count; i++) {
			//Reduce number of check messages
			all_run_once &= counter[i].get() == 2;
		}
		CHECK(all_run_once);
	}
}

static void static_test_daemon(void *p_arg) {
	while (!exit.is_set()) {
		counter[0].add(1);
		WorkerThreadPool::get_singleton()->yield();
	}
}

static void static_busy_task(void *p_arg) {
	while (!exit.is_set()) {
		OS::get_singleton()->delay_usec(1);
	}
}

static void static_legit_task(void *p_arg) {
	*((bool *)p_arg) = counter[0].get() > 0;
	counter[1].add(1);
}

TEST_CASE("[WorkerThreadPool] Run a yielding daemon as the only hope for other tasks to run") {
	exit.clear();
	counter.clear();
	counter.resize(2);

	WorkerThreadPool::TaskID daemon_task_id = WorkerThreadPool::get_singleton()->add_native_task(static_test_daemon, nullptr, true);

	int num_threads = WorkerThreadPool::get_singleton()->get_thread_count();

	// Keep all the other threads busy.
	LocalVector<WorkerThreadPool::TaskID> task_ids;
	for (int i = 0; i < num_threads - 1; i++) {
		task_ids.push_back(WorkerThreadPool::get_singleton()->add_native_task(static_busy_task, nullptr, true));
	}

	LocalVector<bool> legit_task_needed_yield;
	int legit_tasks_count = num_threads * 4;
	legit_task_needed_yield.resize(legit_tasks_count);
	for (int i = 0; i < legit_tasks_count; i++) {
		legit_task_needed_yield[i] = false;
		task_ids.push_back(WorkerThreadPool::get_singleton()->add_native_task(static_legit_task, &legit_task_needed_yield[i], i >= legit_tasks_count / 2));
	}

	while (counter[1].get() != legit_tasks_count) {
		OS::get_singleton()->delay_usec(1);
	}

	exit.set();
	for (uint32_t i = 0; i < task_ids.size(); i++) {
		WorkerThreadPool::get_singleton()->wait_for_task_completion(task_ids[i]);
	}
	WorkerThreadPool::get_singleton()->notify_yield_over(daemon_task_id);
	WorkerThreadPool::get_singleton()->wait_for_task_completion(daemon_task_id);

	CHECK_MESSAGE(counter[0].get() > 0, "Daemon task should have looped at least once.");
	CHECK_MESSAGE(counter[1].get() == legit_tasks_count, "All legit tasks should have been able to run.");

	bool all_needed_yield = true;
	for (int i = 0; i < legit_tasks_count; i++) {
		if (!legit_task_needed_yield[i]) {
			all_needed_yield = false;
			break;
		}
	}
	CHECK_MESSAGE(all_needed_yield, "All legit tasks should have needed the daemon yielding to run.");
}

static const int NESTED_GROUP_ELEMENTS = 16;
static SafeNumeric<int> busy_threads;
static Mutex blocking_mutex;

static void static_nested_group_element(void *p_arg, uint32_t p_index) {
	counter[p_index].increment();
}

static void static_task_waiting_for_group(void *p_arg) {
	const int num_threads = WorkerThreadPool::get_singleton()->get_thread_count();
	busy_threads.increment();
	// Until every pool thread runs one of these tasks: no thread is left for the groups they wait for.
	while (busy_threads.get() < num_threads) {
		OS::get_singleton()->delay_usec(1);
	}
	WorkerThreadPool::GroupID group = WorkerThreadPool::get_singleton()->add_native_group_task(static_nested_group_element, nullptr, NESTED_GROUP_ELEMENTS, -1, true);
	WorkerThreadPool::get_singleton()->wait_for_group_task_completion(group);
}

TEST_CASE("[WorkerThreadPool] Every pool thread waits for a group task of its own") {
	const int num_threads = WorkerThreadPool::get_singleton()->get_thread_count();
	counter.clear();
	counter.resize(NESTED_GROUP_ELEMENTS);
	busy_threads.set(0);

	LocalVector<WorkerThreadPool::TaskID> task_ids;
	for (int i = 0; i < num_threads; i++) {
		task_ids.push_back(WorkerThreadPool::get_singleton()->add_native_task(static_task_waiting_for_group, nullptr, true));
	}
	for (uint32_t i = 0; i < task_ids.size(); i++) {
		WorkerThreadPool::get_singleton()->wait_for_task_completion(task_ids[i]);
	}

	bool all_run_once_per_group = true;
	for (int i = 0; i < NESTED_GROUP_ELEMENTS; i++) {
		all_run_once_per_group &= counter[i].get() == num_threads;
	}
	CHECK_MESSAGE(all_run_once_per_group, "Each thread should have run the elements of the group it waited for.");
}

static void static_task_waiting_for_mutex(void *p_arg) {
	busy_threads.increment();
	MutexLock lock(blocking_mutex);
}

TEST_CASE("[WorkerThreadPool] A thread outside the pool waits for a group task while it blocks every pool thread") {
	const int num_threads = WorkerThreadPool::get_singleton()->get_thread_count();
	counter.clear();
	counter.resize(NESTED_GROUP_ELEMENTS);
	busy_threads.set(0);

	blocking_mutex.lock();

	LocalVector<WorkerThreadPool::TaskID> task_ids;
	for (int i = 0; i < num_threads; i++) {
		task_ids.push_back(WorkerThreadPool::get_singleton()->add_native_task(static_task_waiting_for_mutex, nullptr, true));
	}
	while (busy_threads.get() < num_threads) {
		OS::get_singleton()->delay_usec(1);
	}

	// Every pool thread now waits for the mutex this thread holds: only this thread can run the group.
	WorkerThreadPool::GroupID group = WorkerThreadPool::get_singleton()->add_native_group_task(static_nested_group_element, nullptr, NESTED_GROUP_ELEMENTS, -1, true);
	WorkerThreadPool::get_singleton()->wait_for_group_task_completion(group);

	bool all_run_once = true;
	for (int i = 0; i < NESTED_GROUP_ELEMENTS; i++) {
		all_run_once &= counter[i].get() == 1;
	}
	CHECK_MESSAGE(all_run_once, "The waiting thread should have run every element of the group.");

	blocking_mutex.unlock();
	for (uint32_t i = 0; i < task_ids.size(); i++) {
		WorkerThreadPool::get_singleton()->wait_for_task_completion(task_ids[i]);
	}
}

#ifdef THREADS_ENABLED

struct CancellationTest {
	Semaphore started;
	Semaphore resume;
	SafeNumeric<uint32_t> calls;

	void block(int p_unused) {
		started.post();
		resume.wait();
	}

	void count(int p_unused) {
		calls.increment();
	}
};

TEST_CASE("[WorkerThreadPool] Canceling queued tasks preserves low priority slots") {
	WorkerThreadPool *pool = memnew(WorkerThreadPool(false));
	pool->init(2, 0.5f);
	CancellationTest high;
	CancellationTest low;
	CancellationTest next;
	const WorkerThreadPool::TaskID high_id = pool->add_template_task(&high, &CancellationTest::block, 0, true);
	const WorkerThreadPool::TaskID low_id = pool->add_template_task(&low, &CancellationTest::block, 0);
	high.started.wait();
	low.started.wait();
	CHECK_FALSE(pool->try_cancel_task(low_id));

	// Both workers and the only low priority slot are occupied.
	const WorkerThreadPool::TaskID queued = pool->add_template_task(&low, &CancellationTest::count, 0);
	const WorkerThreadPool::TaskID promoted = pool->add_template_task(&low, &CancellationTest::count, 0);
	const WorkerThreadPool::TaskID last = pool->add_template_task(&low, &CancellationTest::count, 0);
	const WorkerThreadPool::TaskID queued_high = pool->add_template_task(&high, &CancellationTest::count, 0, true);
	const WorkerThreadPool::TaskID next_id = pool->add_template_task(&next, &CancellationTest::block, 0, true);
	CHECK(pool->try_cancel_task(queued));
	CHECK_FALSE(pool->try_cancel_task(queued));
	CHECK(pool->try_cancel_task(queued_high));

	// Completing low promotes the next low priority task behind the high priority blocker.
	low.resume.post();
	next.started.wait();
	CHECK_FALSE(pool->try_cancel_task(low_id)); // Completed but not yet reclaimed.
	CHECK(pool->wait_for_task_completion(low_id) == OK);
	CHECK(pool->try_cancel_task(promoted));
	high.resume.post();
	next.resume.post();
	CHECK(pool->wait_for_task_completion(high_id) == OK);
	CHECK(pool->wait_for_task_completion(next_id) == OK);
	CHECK(pool->wait_for_task_completion(last) == OK);
	CHECK(low.calls.get() == 1);
	CHECK(high.calls.get() == 0);
	memdelete(pool);
}

TEST_CASE("[WorkerThreadPool] Changing the number of low priority threads") {
	WorkerThreadPool *pool = memnew(WorkerThreadPool(false));
	pool->init(4, 0.25f);
	CancellationTest test;
	WorkerThreadPool::TaskID ids[4];
	for (WorkerThreadPool::TaskID &id : ids) {
		id = pool->add_template_task(&test, &CancellationTest::block, 0);
	}
	test.started.wait();
	CHECK(pool->get_max_low_priority_thread_count() == 1);
	OS::get_singleton()->delay_usec(20000);
	CHECK_FALSE_MESSAGE(test.started.try_wait(), "Only one low priority task should run.");

	// The queued tasks start without waiting for the first one to end. One thread stays free for the others.
	pool->set_max_low_priority_thread_count(100);
	CHECK(pool->get_max_low_priority_thread_count() == 3);
	test.started.wait();
	test.started.wait();
	OS::get_singleton()->delay_usec(20000);
	CHECK_FALSE_MESSAGE(test.started.try_wait(), "The last thread should not take a low priority task.");
	CancellationTest high;
	const WorkerThreadPool::TaskID high_id = pool->add_template_task(&high, &CancellationTest::count, 0, true);
	CHECK(pool->wait_for_task_completion(high_id) == OK);
	CHECK(high.calls.get() == 1);

	// Back to one: nothing is lost, and a single task runs once the queue has emptied.
	pool->set_max_low_priority_thread_count(0);
	CHECK(pool->get_max_low_priority_thread_count() == 1);
	test.resume.post(4);
	for (const WorkerThreadPool::TaskID &id : ids) {
		CHECK(pool->wait_for_task_completion(id) == OK);
	}
	test.started.wait();
	for (int i = 0; i < 2; i++) {
		ids[i] = pool->add_template_task(&test, &CancellationTest::block, 0);
	}
	test.started.wait();
	OS::get_singleton()->delay_usec(20000);
	CHECK_FALSE_MESSAGE(test.started.try_wait(), "Only one low priority task should run again.");
	test.resume.post(2);
	CHECK(pool->wait_for_task_completion(ids[0]) == OK);
	CHECK(pool->wait_for_task_completion(ids[1]) == OK);
	memdelete(pool);
}

// A pool of its own for the tests that end one: exit_languages_threads() must come back, and run every task posted by
// the tasks that still ran when it was called.
struct ExitingPool {
	// Long enough for the threads that have nothing left to do to sleep, and for exit_languages_threads() to go on if it
	// wrongly takes the pool for idle.
	static const uint32_t SETTLE_USEC = 50000;
	static const uint64_t TIMEOUT_MSEC = 10000;

	WorkerThreadPool *pool = nullptr;
	Thread exit_thread;
	SafeFlag exited;
	SafeFlag first_started; // The first task the test posts.
	SafeFlag second_started;
	SafeFlag last_run;
	WorkerThreadPool::TaskID first_task = WorkerThreadPool::INVALID_TASK_ID;

	static void exit_thread_function(void *p_self) {
		ExitingPool *self = static_cast<ExitingPool *>(p_self);
		self->pool->exit_languages_threads();
		self->exited.set();
	}

	static void last_task(void *p_self) {
		static_cast<ExitingPool *>(p_self)->last_run.set();
	}

	static void wait_for_flag(const SafeFlag &p_flag) {
		while (!p_flag.is_set()) {
			OS::get_singleton()->delay_usec(100);
		}
	}

	// From a task: until exit_languages_threads() waits for the pool to be idle, and the idle threads sleep.
	void wait_for_exit_started() {
		while (pool->is_accepting_tasks()) {
			OS::get_singleton()->delay_usec(100);
		}
		OS::get_singleton()->delay_usec(SETTLE_USEC);
	}

	void post_last_task_late() {
		OS::get_singleton()->delay_usec(SETTLE_USEC);
		pool->add_native_task(&last_task, this, true);
	}

	explicit ExitingPool(int p_threads) {
		pool = memnew(WorkerThreadPool(false));
		pool->init(p_threads);
	}

	// Returns false if exit_languages_threads() hangs. The pool's threads are stuck then: the test ends and leaks everything.
	bool exit_languages() {
		exit_thread.start(&exit_thread_function, this);
		const uint64_t start = OS::get_singleton()->get_ticks_msec();
		while (!exited.is_set()) {
			if (OS::get_singleton()->get_ticks_msec() - start > TIMEOUT_MSEC) {
				FAIL_CHECK("exit_languages_threads() should not hang.");
				return false;
			}
			OS::get_singleton()->delay_usec(100);
		}
		exit_thread.wait_to_finish();
		return true;
	}

	void finish() {
		memdelete(pool);
		pool = nullptr;
	}
};

static void static_exit_second_task(void *p_arg) {
	ExitingPool *ep = static_cast<ExitingPool *>(p_arg);
	ep->second_started.set();
	ep->post_last_task_late();
}

static void static_exit_first_task(void *p_arg) {
	ExitingPool *ep = static_cast<ExitingPool *>(p_arg);
	ep->wait_for_exit_started();
	ep->pool->add_native_task(&static_exit_second_task, ep, true);
	ExitingPool::wait_for_flag(ep->second_started); // On the other thread, which had nothing left to do.
}

TEST_CASE("[WorkerThreadPool] Exiting the languages waits for the tasks that running tasks post") {
	ExitingPool *ep = memnew(ExitingPool(2));
	ep->pool->add_native_task(&static_exit_first_task, ep, true);
	if (!ep->exit_languages()) {
		return;
	}
	CHECK_MESSAGE(ep->last_run.is_set(), "The last task should have run before the languages exited.");
	ep->finish();
	memdelete(ep);
}

static void static_exit_yielding_task(void *p_arg) {
	ExitingPool *ep = static_cast<ExitingPool *>(p_arg);
	ep->first_started.set();
	ep->pool->yield();
	ep->post_last_task_late();
}

static void static_exit_notifying_task(void *p_arg) {
	ExitingPool *ep = static_cast<ExitingPool *>(p_arg);
	ep->wait_for_exit_started();
	ep->pool->notify_yield_over(ep->first_task);
}

TEST_CASE("[WorkerThreadPool] Exiting the languages waits for a task whose yield is over") {
	ExitingPool *ep = memnew(ExitingPool(2));
	ep->first_task = ep->pool->add_native_task(&static_exit_yielding_task, ep, true);
	ExitingPool::wait_for_flag(ep->first_started);
	ep->pool->add_native_task(&static_exit_notifying_task, ep, true);
	if (!ep->exit_languages()) {
		return;
	}
	CHECK_MESSAGE(ep->last_run.is_set(), "The last task should have run before the languages exited.");
	ep->finish();
	memdelete(ep);
}

static void static_exit_awaited_task(void *p_arg) {
	ExitingPool *ep = static_cast<ExitingPool *>(p_arg);
	ep->second_started.set();
	ep->wait_for_exit_started();
}

static void static_exit_awaiting_task(void *p_arg) {
	ExitingPool *ep = static_cast<ExitingPool *>(p_arg);
	WorkerThreadPool::TaskID awaited = ep->pool->add_native_task(&static_exit_awaited_task, ep, true);
	ExitingPool::wait_for_flag(ep->second_started); // On the other thread: this one does not run it while it waits.
	ep->pool->wait_for_task_completion(awaited);
	ep->post_last_task_late();
}

TEST_CASE("[WorkerThreadPool] Exiting the languages waits for a task whose awaited task is over") {
	ExitingPool *ep = memnew(ExitingPool(2));
	ep->pool->add_native_task(&static_exit_awaiting_task, ep, true);
	if (!ep->exit_languages()) {
		return;
	}
	CHECK_MESSAGE(ep->last_run.is_set(), "The last task should have run before the languages exited.");
	ep->finish();
	memdelete(ep);
}

static ExitingPool *pump_exiting_pool = nullptr; // Pump tasks are only posted as callables.

static void static_exit_pump_task() {
	pump_exiting_pool->first_started.set();
	pump_exiting_pool->pool->yield();
}

TEST_CASE("[WorkerThreadPool] Exiting the languages does not wait for a task that yields with nothing to do") {
	ExitingPool *ep = memnew(ExitingPool(2));
	pump_exiting_pool = ep;
	ep->first_task = ep->pool->add_task(callable_mp_static(&static_exit_pump_task), true, "Pump", true);
	ExitingPool::wait_for_flag(ep->first_started);
	if (!ep->exit_languages()) {
		return;
	}
	ep->pool->notify_yield_over(ep->first_task);
	ep->pool->wait_for_task_completion(ep->first_task);
	ep->finish();
	memdelete(ep);
}

static void static_exit_posting_chain(void *p_arg) {
	ExitingPool *ep = static_cast<ExitingPool *>(p_arg);
	// Around the moment exit_languages_threads() looks at the pool: no delay here.
	if (counter[0].increment() < 200) {
		ep->pool->add_native_task(&static_exit_posting_chain, ep, true);
	}
}

TEST_CASE("[WorkerThreadPool] Exiting the languages while tasks post one another") {
	bool all_run = true;
	for (int iterations = 0; iterations < 200; iterations++) {
		counter.clear();
		counter.resize(1);
		ExitingPool *ep = memnew(ExitingPool(2 + iterations % 4));
		ep->pool->add_native_task(&static_exit_posting_chain, ep, true);
		if (!ep->exit_languages()) {
			return;
		}
		all_run &= counter[0].get() == 200;
		ep->finish();
		memdelete(ep);
	}
	CHECK_MESSAGE(all_run, "Every task should have run before the languages exited.");
}

static void static_thread_index_task(void *p_arg) {
	WorkerThreadPool *pool = static_cast<WorkerThreadPool *>(p_arg);
	const int index = pool->get_thread_index();
	if (index >= 0 && index < pool->get_thread_count() && WorkerThreadPool::get_singleton()->get_thread_index() == -1) {
		counter[0].increment();
	}
}

static void static_thread_index_pump_task() {
	static_thread_index_task(pump_exiting_pool->pool);
}

TEST_CASE("[WorkerThreadPool] A pool's threads know their index in this pool only") {
	// Posted while the pool starts its threads, and while a pump task makes it start another one.
	const int tasks = 100;
	counter.clear();
	counter.resize(1);
	ExitingPool *ep = memnew(ExitingPool(2));
	pump_exiting_pool = ep;
	for (int i = 0; i < tasks; i++) {
		ep->pool->add_native_task(&static_thread_index_task, ep->pool, true);
	}
	for (int i = 0; i < 2; i++) {
		ep->pool->add_task(callable_mp_static(&static_thread_index_pump_task), true, "Pump", true);
	}
	CHECK_MESSAGE(ep->pool->get_thread_index() == -1, "The test's thread is not one of the pool's.");
	if (!ep->exit_languages()) {
		return;
	}
	CHECK(counter[0].get() == tasks + 2);
	ep->finish();
	memdelete(ep);
}

#endif // THREADS_ENABLED

} // namespace TestWorkerThreadPool
