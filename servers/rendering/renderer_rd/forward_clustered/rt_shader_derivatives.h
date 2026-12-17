/**************************************************************************/
/*  rt_shader_derivatives.h                                               */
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

#include "core/string/ustring.h"

// The screen derivatives of a material's fragment code in the path tracer's hit shaders.
//
// Ray tracing stages have no implicit derivatives (implicit level of detail sampling is defined for the Fragment execution
// model and those with workgroups only: SPV_KHR_compute_shader_derivatives), so texture() and textureProj() read mip 0
// there, and textureQueryLod() does not exist. This rewrites the code ShaderCompiler generated (one statement per line):
// - texture() becomes textureGrad(), textureProj() on 2D samplers textureProjGrad() with the derivatives of the projected
//   coordinates (GLSL 4.60 section 8.9.2: they "are assumed to be already projected"), textureQueryLod() rt_query_lod()
//   (section 8.14.1). Shadow and other samplers are left as they are.
// - dFdx() and dFdy() are macros (raytracing_custom_globals_inc.glsl) that evaluate their argument again with the varyings
//   of the neighboring pixel. What a local variable or a function's parameter holds at that pixel is evaluated next to it,
//   in two more variables (rt_nx_<name>, rt_ny_<name>), for the variables some derivative depends on. As in a quad of
//   raster, the neighbors follow the pixel's own control flow.
// - The texture reads coordinates depend on are read once, for the pixel: the derivatives take them as constants. Those a
//   dFdx() or dFdy() of the material depends on are read for the neighbors too.
namespace RTShaderDerivatives {

// r_functions: the functions of the stage, r_fragment: the body of fragment().
void apply(String &r_functions, String &r_fragment);

} // namespace RTShaderDerivatives
