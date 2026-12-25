/**************************************************************************/
/*  main_submit_pacer.cpp                                                 */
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

#include "main_submit_pacer.h"

#include <algorithm>

// The work 95 % of the last frames stay within: it covers the frames with a physics tick, down to one frame in twenty,
// and leaves out the rare hitches, which must not delay every frame.
uint32_t MainSubmitPacer::_get_long_frame_work() const {
	uint32_t sorted[WINDOW_FRAMES];
	std::copy(work_usec, work_usec + work_count, sorted);
	const uint32_t index = (work_count - 1) * 95 / 100;
	std::nth_element(sorted, sorted + index, sorted + work_count);
	return sorted[index];
}

void MainSubmitPacer::begin_frame(uint64_t p_now_usec, uint64_t p_waited_usec) {
	// Holding a frame takes its time from the limiter's wait, so the idle time is both together. It falls at once, not to
	// slow down frames that no longer have any, and rises slowly, so that the time held stays steady.
	const double idle = double(p_waited_usec) + double(held_usec);
	if (idle < idle_usec) {
		idle_usec = idle;
	} else {
		idle_usec += (idle - idle_usec) * 0.1;
	}

	held_usec = 0;
	frame_start_usec = p_now_usec;
	frame_started = true;
}

uint64_t MainSubmitPacer::end_work(uint64_t p_now_usec) {
	if (!frame_started || p_now_usec < frame_start_usec) {
		return p_now_usec;
	}
	frame_started = false;

	const uint64_t work = p_now_usec - frame_start_usec;
	work_usec[work_next] = uint32_t(std::min<uint64_t>(work, UINT32_MAX));
	work_next = (work_next + 1) % WINDOW_FRAMES;
	work_count = std::min(work_count + 1, WINDOW_FRAMES);
	if (work_count < MIN_FRAMES) {
		return p_now_usec;
	}

	// Approached slowly: the offset moving is itself a change of the frame time.
	const double long_frame_work = double(_get_long_frame_work());
	if (submit_offset_usec == 0.0) {
		submit_offset_usec = long_frame_work;
	} else {
		submit_offset_usec += (long_frame_work - submit_offset_usec) * 0.05;
	}

	// Half of the idle time at most. It is the last frames' idle time: a frame that suddenly has less, because the GPU
	// slowed down, may still be made late by its wait, once. The other half is the margin for that.
	const double hold = std::min(submit_offset_usec - double(work), idle_usec * 0.5);
	if (hold <= 0.0) {
		return p_now_usec;
	}
	held_usec = uint64_t(hold);
	return p_now_usec + held_usec;
}

void MainSubmitPacer::reset() {
	*this = MainSubmitPacer();
}
