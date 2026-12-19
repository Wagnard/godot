/**************************************************************************/
/*  test_rt_shader_derivatives.cpp                                        */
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

TEST_FORCE_LINK(test_rt_shader_derivatives)

#ifdef RD_ENABLED

#include "servers/rendering/renderer_rd/forward_clustered/rt_shader_derivatives.h"

namespace TestRTShaderDerivatives {

#define SAMPLER "sampler2D(m_t, SAMPLER_LINEAR_WITH_MIPMAPS_REPEAT)"

static String fragment(const String &p_code, const String &p_functions = String()) {
	String functions = p_functions;
	String code = p_code;
	RTShaderDerivatives::apply(functions, code);
	return code;
}

TEST_CASE("[RTShaderDerivatives] Coordinates without a local variable") {
	CHECK(fragment("{\n\talbedo=texture(" SAMPLER ", uv_interp).rgb;\n}\n") ==
			"{\n\talbedo=textureGrad(" SAMPLER ", uv_interp, dFdx(uv_interp), dFdy(uv_interp)).rgb;\n}\n");
	CHECK(fragment("{\n\talbedo=texture(" SAMPLER ", uv_interp, m_bias).rgb;\n}\n") ==
			"{\n\talbedo=textureGrad(" SAMPLER ", uv_interp, dFdx(uv_interp) * exp2(m_bias), dFdy(uv_interp) * exp2(m_bias)).rgb;\n}\n");
	CHECK(fragment("{\n\tvec2 m_a=uv_interp;\n\talbedo=vec3(m_a, 0.0);\n}\n") == "{\n\tvec2 m_a=uv_interp;\n\talbedo=vec3(m_a, 0.0);\n}\n");
}

TEST_CASE("[RTShaderDerivatives] Coordinates in a local variable") {
	const String code = fragment("{\n\tvec2 m_uv=uv_interp;\n\tm_uv*=2.0;\n\tfloat m_other=1.0;\n\talbedo=texture(" SAMPLER ", m_uv).rgb;\n}\n");
	CHECK(code.contains("rt_push_neighbor(0); vec2 rt_nx_m_uv = uv_interp; rt_pop_neighbor();"));
	CHECK(code.contains("rt_push_neighbor(1); rt_ny_m_uv *= 2.0; rt_pop_neighbor();"));
	CHECK(code.contains("textureGrad(" SAMPLER ", m_uv, rt_dFdx(rt_nx_m_uv, m_uv), rt_dFdy(rt_ny_m_uv, m_uv)).rgb"));
	CHECK_FALSE(code.contains("rt_nx_m_other"));
}

TEST_CASE("[RTShaderDerivatives] Coordinates that depend on a read") {
	const String code = fragment("{\n\tvec2 m_uv=uv_interp + texture(" SAMPLER ", uv_interp).xy;\n\talbedo=texture(" SAMPLER ", m_uv).rgb;\n}\n");
	// Read once, then a constant.
	CHECK(code.contains("vec4 rt_read0 = textureGrad(" SAMPLER ", uv_interp, dFdx(uv_interp), dFdy(uv_interp));"));
	CHECK(code.contains("vec2 m_uv = uv_interp + rt_read0.xy;"));
	CHECK(code.contains("vec2 rt_nx_m_uv = uv_interp + rt_read0.xy;"));
	CHECK(code.count("textureGrad(") == 2);
}

TEST_CASE("[RTShaderDerivatives] dFdx() of a read") {
	const String code = fragment("{\n\tfloat m_h=texture(" SAMPLER ", uv_interp).r;\n\talbedo=vec3(dFdx(m_h));\n}\n");
	CHECK(code.contains("float rt_nx_m_h = textureGrad(" SAMPLER ", uv_interp, rt_gradient0, rt_gradient1).r;"));
	CHECK(code.contains("vec3(rt_dFdx(rt_nx_m_h, m_h))"));
}

TEST_CASE("[RTShaderDerivatives] Functions") {
	String functions = "uniform int m_x;\nvec4 m_read(sampler2D m_s, vec2 m_p)\n\t{\n\t\tvec2 m_q=m_p * 2.0;\n\t\treturn texture(sampler2D(m_s, SAMPLER_LINEAR_WITH_MIPMAPS_REPEAT), m_q);\t}\n";
	String code = "{\n\tvec2 m_uv=uv_interp;\n\talbedo=m_read(m_t, m_uv).rgb;\n}\n";
	RTShaderDerivatives::apply(functions, code);
	CHECK(functions.begins_with("uniform int m_x;\nvec4 m_read(sampler2D m_s, vec2 m_p)\n"));
	CHECK(functions.contains("vec4 rt_d_m_read(sampler2D m_s, vec2 m_p, vec2 rt_nx_m_p, vec2 rt_ny_m_p)\n"));
	CHECK(functions.contains("rt_ny_m_q = rt_ny_m_p * 2.0;"));
	CHECK(code.contains("rt_d_m_read(m_t, m_uv, rt_at(rt_push_neighbor(0), rt_value(rt_nx_m_uv), rt_pop_neighbor()), rt_at(rt_push_neighbor(1), rt_value(rt_ny_m_uv), rt_pop_neighbor()))"));
}

TEST_CASE("[RTShaderDerivatives] A coordinate offset in pixels preserves the underlying UV gradient") {
	String functions = "vec2 m_shift(vec2 m_uv, vec2 m_offset)\n\t{\n\t\tvec2 m_px=m_offset * 2.0;\n\t\treturn m_uv + dFdx(m_uv) * m_px.x + dFdy(m_uv) * m_px.y;\t}\n";
	String code = "{\n\tvec2 m_p=uv_interp;\n\tvec2 m_coord=m_shift(m_p, vec2(0.0));\n\tfloat m_r=length(m_coord);\n\talbedo=vec3(fwidth(m_r));\n}\n";
	const String texture_code = fragment("{\n\tvec2 m_p=uv_interp;\n\talbedo=texture(" SAMPLER ", m_shift(m_p, vec2(1.0))).rgb;\n}\n", functions);
	RTShaderDerivatives::apply(functions, code);
	CHECK(functions.contains("return m_uv + rt_grad0 * m_px.x + rt_grad1 * m_px.y;"));
	CHECK(code.contains("rt_dFdx(rt_nx_m_p, m_p)"));
	CHECK(code.contains("rt_dFdy(rt_ny_m_p, m_p)"));
	CHECK(code.contains("rt_nx_m_coord = rt_g_m_shift(rt_nx_m_p, vec2(0.0), rt_gradient"));
	CHECK(code.contains("rt_ny_m_r = length(rt_ny_m_coord)"));
	CHECK(code.contains("rt_dFdx(rt_nx_m_r, m_r)"));
	CHECK(texture_code.contains("rt_g_m_shift(rt_ny_m_p, vec2(1.0), rt_gradient"));
	CHECK(texture_code.count("textureGrad(") == 1);
}

TEST_CASE("[RTShaderDerivatives] Helpers with writes or texture reads are not replayed") {
	const String code = "{\n\tvec2 m_coord=m_shift(uv_interp);\n\talbedo=vec3(fwidth(m_coord), 0.0);\n}\n";
	for (const char *body : { "m_uv*=2.0;\n\t\treturn m_uv + dFdx(m_uv);", "return texture(" SAMPLER ", m_uv).xy + dFdx(m_uv);" }) {
		const String functions = String("vec2 m_shift(vec2 m_uv)\n\t{\n\t\t") + body + "\t}\n";
		const String result = fragment(code, functions);
		CHECK_FALSE(result.contains("rt_g_m_shift"));
		CHECK(result.count("rt_d_m_shift(") == 1);
	}
}

TEST_CASE("[RTShaderDerivatives] Overloads never give two variants the same signature") {
	// With its gradients added, each would be rt_g_m_shift(vec2, vec2, vec2).
	String functions = "vec2 m_shift(vec2 m_uv)\n\t{\n\t\treturn m_uv + dFdx(m_uv) + dFdy(m_uv);\t}\nvec2 m_shift(vec2 m_uv, vec2 m_offset)\n\t{\n\t\treturn m_uv + fwidth(m_uv) * m_offset;\t}\n";
	String code = "{\n\tvec2 m_coord=m_shift(uv_interp, vec2(1.0));\n\talbedo=vec3(fwidth(m_coord), 0.0);\n}\n";
	RTShaderDerivatives::apply(functions, code);
	CHECK(functions.count("vec2 m_shift(") == 2);
	CHECK(functions.count("vec2 rt_g_m_shift(") == 1);
	CHECK(functions.count("vec2 rt_d_m_shift(") == 1);
	CHECK_FALSE(code.contains("rt_g_m_shift"));
	CHECK_FALSE(code.contains("rt_d_m_shift"));
}

TEST_CASE("[RTShaderDerivatives] What has no neighbor value keeps the pixel's") {
	// A loop's variable, an array, an output, an increment.
	const String code = fragment("{\n\tvec2 m_uv=uv_interp;\n\tfor (float m_i=0.0;m_i < 2.0;m_i++)\n\t{\n\t\tm_uv+=vec2(m_i);\n\t}\n\tfloat m_f=0.0;\n\tm_uv+=vec2(modf(m_uv.x, m_f));\n\talbedo=texture(" SAMPLER ", m_uv * m_f).rgb;\n}\n");
	CHECK(code.contains("rt_nx_m_uv += vec2(m_i);"));
	CHECK_FALSE(code.contains("rt_nx_m_i"));
	CHECK(code.contains("vec2 rt_old0 = m_uv;"));
	CHECK(code.contains("rt_nx_m_uv += m_uv - rt_old0;"));
	CHECK(code.contains("rt_nx_m_f = m_f; rt_ny_m_f = m_f;"));
}

TEST_CASE("[RTShaderDerivatives] textureQueryLod() and other samplers") {
	CHECK(fragment("{\n\tfloat m_l=textureQueryLod(" SAMPLER ", uv_interp).y;\n}\n") ==
			"{\n\tfloat m_l=rt_query_lod(vec2(textureSize(" SAMPLER ", 0)), dFdx(uv_interp), dFdy(uv_interp), textureQueryLevels(" SAMPLER ")).y;\n}\n");
	const String other = "{\n\tfloat m_l=texture(sampler2DShadow(m_t, SAMPLER_X), m_v);\n}\n";
	CHECK(fragment(other) == other);
}

} // namespace TestRTShaderDerivatives

#endif // RD_ENABLED
