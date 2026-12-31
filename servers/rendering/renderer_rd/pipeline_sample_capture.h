/**************************************************************************/
/*  pipeline_sample_capture.h                                             */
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

#if defined(TOOLS_ENABLED) && defined(RD_ENABLED) && !defined(_3D_DISABLED)
#include "core/string/ustring.h"
#include "core/templates/hash_set.h"
#include "core/templates/safe_refcount.h"

namespace RendererRD::PipelineSampleCapture {
extern SafeFlag active;
void begin();
void register_resource(const String &p_code, const String &p_path);
void register_material(const String &p_code, const Vector<uint8_t> &p_description);
void observe(const String &p_code, const String &p_path, uint64_t p_format, uint64_t p_shadow, int p_primitive, int p_shadow_primitive, bool p_particles, bool p_instanced, bool p_fades);
bool snapshot(HashSet<String> &r_samples, uint32_t &r_unresolved, bool p_finish);
} // namespace RendererRD::PipelineSampleCapture
#endif
