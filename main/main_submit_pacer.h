/**************************************************************************/
/*  main_submit_pacer.h                                                   */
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

#include <cstdint>

// Hands every frame to the renderer at the same time after the frame limiter (or Reflex) released the main thread.
//
// The main thread's work differs from frame to frame: physics ticks run in some frames only and _process() varies. A
// frame handed over as soon as that work ends carries the difference to the GPU, and to the screen. Here a short frame
// waits until a long one would have been ready, using time the limiter would have spent waiting anyway: a small constant
// latency for an even frame rate, the trade Unreal's rhi.SyncSlackMS makes. Without such idle time nothing is held.
class MainSubmitPacer {
	static const uint32_t WINDOW_FRAMES = 128;
	static const uint32_t MIN_FRAMES = 32;

	// Time from the release of the main thread to the end of its work, over the last frames.
	uint32_t work_usec[WINDOW_FRAMES] = {};
	uint32_t work_count = 0;
	uint32_t work_next = 0;

	bool frame_started = false;
	uint64_t frame_start_usec = 0;
	uint64_t held_usec = 0; // In the current frame.

	double submit_offset_usec = 0.0; // The offset from the release every frame aims at.
	double idle_usec = 0.0; // Per frame, what the limiter waits plus what is held here.

	uint32_t _get_long_frame_work() const;

public:
	// The limiter released the main thread at p_now_usec, after making it wait for p_waited_usec.
	void begin_frame(uint64_t p_now_usec, uint64_t p_waited_usec);

	// The work of the frame ended at p_now_usec. Returns the time to hand it to the renderer at, p_now_usec at the earliest.
	uint64_t end_work(uint64_t p_now_usec);

	// Forget everything, for frames that are not paced.
	void reset();
};
