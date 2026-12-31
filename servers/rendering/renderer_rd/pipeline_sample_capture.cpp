/**************************************************************************/
/*  pipeline_sample_capture.cpp                                           */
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

#include "pipeline_sample_capture.h"

#if defined(TOOLS_ENABLED) && defined(RD_ENABLED) && !defined(_3D_DISABLED)
#include "core/os/mutex.h"
#include "core/templates/hash_map.h"

namespace RendererRD::PipelineSampleCapture {
SafeFlag active;
namespace {
Mutex capture_mutex;
bool changed = false;

// The renderer can see a private copy of a shader created by an extension.
// Match its full preprocessed source against named resources in this session.
// Only a path or a native material description may leave the process.
struct Observation {
	String code;
	String path;
	HashSet<String> layouts;
};
HashMap<String, String> resources;
HashMap<String, String> materials;
// Keep the String alive for every recorded buffer. No RID or shader pointer
// crosses a frame, and the hot path need not rehash an entire shader.
HashMap<const char32_t *, Observation> observations;

bool is_external(const String &p_path) {
	return p_path.is_resource_file() && p_path.has_extension("gdshader") && !p_path.contains("::") && !p_path.contains("\t") && !p_path.contains("\n") && !p_path.contains("\r");
}
} // namespace

void begin() {
	MutexLock lock(capture_mutex);
	active.set();
}

void register_resource(const String &p_code, const String &p_path) {
	if (p_code.is_empty() || !is_external(p_path)) {
		return;
	}
	MutexLock lock(capture_mutex);
	if (!active.is_set()) {
		return;
	}
	String *previous = resources.getptr(p_code);
	if (!previous) {
		resources.insert(p_code, p_path);
		changed = true;
	} else if (!previous->is_empty() && *previous != p_path) {
		changed = true;
		*previous = String(); // Do not guess which of two identical files owns a clone.
	}
}

void register_material(const String &p_code, const Vector<uint8_t> &p_description) {
	if (p_code.is_empty() || p_description.is_empty()) {
		return;
	}
	MutexLock lock(capture_mutex);
	if (active.is_set()) {
		materials.insert(p_code, "native:" + String::hex_encode_buffer(p_description.ptr(), p_description.size()));
		changed = true;
	}
}

void observe(const String &p_code, const String &p_path, uint64_t p_format, uint64_t p_shadow, int p_primitive, int p_shadow_primitive, bool p_particles, bool p_instanced, bool p_fades) {
	if (p_code.is_empty()) {
		return;
	}
	MutexLock lock(capture_mutex);
	if (!active.is_set()) {
		return;
	}
	Observation &sample = observations[p_code.ptr()];
	sample.code = p_code;
	if (is_external(p_path) && sample.path != p_path) {
		sample.path = p_path;
		changed = true;
	}
	const uint32_t count = sample.layouts.size();
	const int mode = (p_particles ? 2 : (p_instanced ? 1 : 0)) | (p_fades ? 4 : 0); // As in the scene group catalog.
	sample.layouts.insert(uitos(p_format) + "\t" + uitos(p_shadow) + "\t" + itos(p_primitive) + "\t" + itos(p_shadow_primitive) + "\t" + itos(mode));
	changed |= count != sample.layouts.size();
}

bool snapshot(HashSet<String> &r_samples, uint32_t &r_unresolved, bool p_finish) {
	MutexLock lock(capture_mutex);
	if (p_finish) {
		active.clear();
	}
	if (!changed && !p_finish) {
		return false;
	}

	// A resource may register late, or a second path can make a previously
	// unique match ambiguous. Resolve again instead of appending stale rows.
	r_samples.clear();
	r_unresolved = 0;
	for (const KeyValue<const char32_t *, Observation> &item : observations) {
		const Observation &sample = item.value;
		const String *name = &sample.path;
		if (name->is_empty()) {
			name = materials.getptr(sample.code);
			if (!name) {
				name = resources.getptr(sample.code);
			}
		}
		if (!name || name->is_empty()) {
			r_unresolved += sample.layouts.size();
			continue;
		}
		for (const String &layout : sample.layouts) {
			r_samples.insert("@rd\t" + *name + "\t" + layout);
		}
	}
	changed = false;
	if (p_finish) {
		observations.clear();
		resources.clear();
		materials.clear();
	}
	return true;
}
} // namespace RendererRD::PipelineSampleCapture
#endif
