/**************************************************************************/
/*  rt_shader_derivatives.cpp                                             */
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

#include "rt_shader_derivatives.h"

#include "core/string/char_utils.h"
#include "core/templates/hash_map.h"
#include "core/templates/hash_set.h"
#include "core/templates/local_vector.h"

namespace {

typedef HashSet<String> Names;

constexpr int AXIS_COUNT = 2;
const char *axis_prefix[AXIS_COUNT] = { "rt_nx_", "rt_ny_" };
const char *axis_derivative[AXIS_COUNT] = { "dFdx", "dFdy" };

struct Call {
	String name;
	int start = 0;
	int end = 0; // After its closing parenthesis.
	Vector<String> args;
};

struct Parameter {
	String type; // Empty: no neighbor value (a sampler, an array, an integer, an output...).
	String name;
	bool is_output = false;
};

struct Function {
	struct Gradient {
		int parameter;
		String operation;
	};
	LocalVector<Gradient> gradients; // Inputs to the pure variant used when the result needs neighbor values.
	String return_type;
	LocalVector<Parameter> parameters;
	LocalVector<int> differentiated; // The parameters its derivatives depend on: the calls add their neighbor values.
	bool reads = false; // Has a derivative or a texture read of its own.
	bool has_output = false;
};

struct Declarator {
	String name;
	String array;
	String value;
};

struct Statement {
	enum Kind {
		OTHER, // Only its calls are rewritten.
		LOOP, // As OTHER, but nothing can be written before it.
		DECLARATION,
		ASSIGNMENT,
	};
	Kind kind = OTHER;
	String line;
	String indent;
	String qualifiers;
	String type;
	LocalVector<Declarator> declarators;
	String target;
	String selector;
	String op;
	String value;
};

bool is_float_type(const String &p_type) {
	return p_type == "float" || p_type == "vec2" || p_type == "vec3" || p_type == "vec4" || p_type == "mat2" || p_type == "mat3" || p_type == "mat4";
}

bool is_built_in_type(const String &p_type) {
	return is_float_type(p_type) || p_type == "bool" || p_type == "int" || p_type == "uint" || p_type.begins_with("bvec") || p_type.begins_with("ivec") || p_type.begins_with("uvec");
}

int identifier_end(const String &p_code, int p_from) {
	int end = p_from;
	while (end < p_code.length() && is_ascii_identifier_char(p_code[end])) {
		end++;
	}
	return end;
}

// Splits at the commas outside any parenthesis or bracket, up to p_end or to the parenthesis that closes the list: its
// position, -1 if there is none.
int split_list(const String &p_code, int p_from, Vector<String> &r_items) {
	int depth = 0;
	int begin = p_from;
	for (int i = p_from; i < p_code.length(); i++) {
		const char32_t c = p_code[i];
		if (c == '(' || c == '[') {
			depth++;
		} else if (c == ')' || c == ']') {
			if (depth == 0) {
				r_items.push_back(p_code.substr(begin, i - begin).strip_edges());
				return i;
			}
			depth--;
		} else if (c == ',' && depth == 0) {
			r_items.push_back(p_code.substr(begin, i - begin).strip_edges());
			begin = i + 1;
		}
	}
	r_items.push_back(p_code.substr(begin).strip_edges());
	return -1;
}

bool find_call(const String &p_code, int p_from, const Names &p_names, Call &r_call) {
	int i = p_from;
	while (i < p_code.length()) {
		if (!is_ascii_identifier_char(p_code[i])) {
			i++;
			continue;
		}
		const int end = identifier_end(p_code, i);
		if (end < p_code.length() && p_code[end] == '(' && (i == 0 || p_code[i - 1] != '.')) {
			const String name = p_code.substr(i, end - i);
			if (p_names.has(name)) {
				r_call.args.clear();
				const int close = split_list(p_code, end + 1, r_call.args);
				if (close >= 0) {
					r_call.name = name;
					r_call.start = i;
					r_call.end = close + 1;
					return true;
				}
			}
		}
		i = end;
	}
	return false;
}

// The expression with the neighbor's values of these variables.
String at_neighbor(const String &p_expression, const Names &p_names, int p_axis) {
	if (p_names.is_empty()) {
		return p_expression;
	}
	String result;
	int from = 0;
	int i = 0;
	while (i < p_expression.length()) {
		if (!is_ascii_identifier_char(p_expression[i])) {
			i++;
			continue;
		}
		const int end = identifier_end(p_expression, i);
		if ((i == 0 || p_expression[i - 1] != '.') && p_names.has(p_expression.substr(i, end - i))) {
			result += p_expression.substr(from, i - from) + axis_prefix[p_axis];
			from = i;
		}
		i = end;
	}
	return result + p_expression.substr(from);
}

// An assignment inside an expression, or an increment: it cannot be evaluated again.
bool has_side_effect(const String &p_expression) {
	if (p_expression.contains("++") || p_expression.contains("--")) {
		return true;
	}
	for (int i = 0; i < p_expression.length(); i++) {
		if (p_expression[i] != '=') {
			continue;
		}
		if (i + 1 < p_expression.length() && p_expression[i + 1] == '=') {
			i++;
			continue;
		}
		const char32_t before = i > 0 ? p_expression[i - 1] : U' ';
		if (before != '<' && before != '>' && before != '!') {
			return true;
		}
	}
	return false;
}

class Writer {
	HashMap<String, Function> functions;
	Names derivative_calls; // dFdx() and the like.
	Names read_calls; // Texture reads, and the functions that have some.
	Names rewritten_calls;
	Names output_calls; // Functions with an output parameter.
	int temporaries = 0;

	static int _derivative_axis(const String &p_name) {
		return p_name.begins_with("dFdx") ? 0 : (p_name.begins_with("dFdy") ? 1 : -1);
	}

	static String _derivative(const String &p_expression, const Names &p_names, int p_axis) {
		const String neighbor = at_neighbor(p_expression, p_names, p_axis);
		const String function = axis_derivative[p_axis];
		return neighbor == p_expression ? function + "(" + p_expression + ")" : "rt_" + function + "(" + neighbor + ", " + p_expression + ")";
	}

	static String _neighbor_value(const String &p_expression, const Names &p_names, int p_axis) {
		const String axis = itos(p_axis);
		return "rt_at(rt_push_neighbor(" + axis + "), rt_value(" + at_neighbor(p_expression, p_names, p_axis) + "), rt_pop_neighbor())";
	}

	// The type a read returns, empty if it cannot be kept in a variable.
	String _read_type(const Call &p_call) const {
		const Function *function = functions.getptr(p_call.name);
		if (function) {
			return function->has_output ? String() : function->return_type;
		}
		if (p_call.name == "textureQueryLod") {
			return "vec2";
		}
		const String &sampler = p_call.args[0];
		return sampler.begins_with("usampler") ? "uvec4" : (sampler.begins_with("isampler") ? "ivec4" : "vec4");
	}

	// The expression with its reads moved to variables, written to r_before.
	String _pull_reads(const String &p_expression, const Names &p_names, const String &p_indent, String &r_before, bool p_textures = true) {
		String result;
		int from = 0;
		Call call;
		while (find_call(p_expression, from, read_calls, call)) {
			result += p_expression.substr(from, call.start - from);
			from = call.end;
			const String code = p_expression.substr(call.start, call.end - call.start);
			const String type = p_textures || functions.has(call.name) ? _read_type(call) : String();
			if (type.is_empty()) {
				result += code;
				continue;
			}
			const Function *function = functions.getptr(call.name);
			Call nested;
			if (function && !function->gradients.is_empty() && !has_side_effect(code) && !find_call(code, 0, output_calls, nested) && !find_call(code, 0, derivative_calls, nested)) {
				// Keep the first differences fixed across the footprint. Only ordinary arguments vary.
				Vector<String> args;
				for (const String &arg : call.args) {
					args.push_back(_pull_reads(arg, p_names, p_indent, r_before));
				}
				for (const Function::Gradient &gradient : function->gradients) {
					const String name = "rt_gradient" + itos(temporaries++);
					const String expression = gradient.operation + "(" + args[gradient.parameter] + ")";
					const String value = _rewrite(expression, p_names, p_indent, &r_before);
					r_before += p_indent + function->parameters[gradient.parameter].type + " " + name + " = " + value + ";\n";
					args.push_back(name);
				}
				result += "rt_g_" + call.name + "(" + String(", ").join(args) + ")";
				continue;
			}
			const String read = _rewrite(code, p_names, p_indent, &r_before);
			const String name = "rt_read" + itos(temporaries++);
			r_before += p_indent + type + " " + name + " = " + read + ";\n";
			result += name;
		}
		return result + p_expression.substr(from);
	}

	String _rewrite_texture(const Call &p_call, const Names &p_names, const String &p_indent, String *r_before, bool p_gradients_first) {
		const String &sampler = p_call.args[0];
		const bool proj = p_call.name == "textureProj";
		const bool sampler_2d = sampler.begins_with("sampler2D(") || sampler.begins_with("usampler2D(") || sampler.begins_with("isampler2D(");
		const bool sampler_array = sampler.begins_with("sampler2DArray(") || sampler.begins_with("usampler2DArray(") || sampler.begins_with("isampler2DArray(");
		const bool sampler_3d = sampler.begins_with("sampler3D(") || sampler.begins_with("samplerCube(");
		if (p_call.args.size() < 2 || p_call.args.size() > 3 || !(sampler_2d || (!proj && (sampler_array || sampler_3d)))) {
			return String();
		}
		const String coord = r_before ? _pull_reads(p_call.args[1], p_names, p_indent, *r_before) : _rewrite(p_call.args[1], p_names, p_indent, nullptr);
		// A bias scales the footprint the way it offsets the LOD.
		const String scale = p_call.args.size() == 3 ? " * exp2(" + _rewrite(p_call.args[2], p_names, p_indent, r_before) + ")" : String();
		const String point = proj ? "rt_texture_proj_coord(" + coord + ")" : coord;
		String result = String(proj ? "textureProjGrad(" : "textureGrad(") + _rewrite(sampler, p_names, p_indent, r_before) + ", " + coord;
		for (int axis = 0; axis < AXIS_COUNT; axis++) {
			String gradient = _derivative(point, p_names, axis) + (sampler_array ? ".xy" : "") + scale;
			if (p_gradients_first && r_before) {
				const String name = "rt_gradient" + itos(temporaries++);
				*r_before += p_indent + (sampler_3d ? "vec3 " : "vec2 ") + name + " = " + gradient + ";\n";
				gradient = name;
			}
			result += ", " + gradient;
		}
		return result + ")";
	}

	String _rewrite_query_lod(const Call &p_call, const Names &p_names, const String &p_indent, String *r_before) {
		if (p_call.args.size() != 2) {
			return String();
		}
		const String &sampler = p_call.args[0];
		String size;
		if (sampler.begins_with("sampler2D(") || sampler.begins_with("usampler2D(") || sampler.begins_with("isampler2D(")) {
			size = "vec2(textureSize(" + sampler + ", 0))";
		} else if (sampler.begins_with("sampler2DArray(") || sampler.begins_with("usampler2DArray(") || sampler.begins_with("isampler2DArray(")) {
			size = "vec2(textureSize(" + sampler + ", 0).xy)";
		} else if (sampler.begins_with("sampler3D(")) {
			size = "vec3(textureSize(" + sampler + ", 0))";
		} else {
			return String();
		}
		const String coord = r_before ? _pull_reads(p_call.args[1], p_names, p_indent, *r_before) : _rewrite(p_call.args[1], p_names, p_indent, nullptr);
		return "rt_query_lod(" + size + ", " + _derivative(coord, p_names, 0) + ", " + _derivative(coord, p_names, 1) + ", textureQueryLevels(" + sampler + "))";
	}

	// The expression with the derivatives its calls need. r_before receives the statements to run before it, nullptr where
	// there is no place for them (a loop's header): the calls nested in coordinates then stay there.
	// p_gradients_first: the textures' derivatives go there too, for an expression that is evaluated for the neighbors (one
	// derivative cannot be taken inside another).
	String _rewrite(const String &p_expression, const Names &p_names, const String &p_indent, String *r_before, bool p_gradients_first = false) {
		String result;
		int from = 0;
		Call call;
		while (find_call(p_expression, from, rewritten_calls, call)) {
			result += p_expression.substr(from, call.start - from);
			from = call.end;
			String code;
			const Function *function = functions.getptr(call.name);
			if (function && r_before) {
				code = "rt_d_" + call.name + "(";
				Vector<String> args;
				for (const String &arg : call.args) {
					args.push_back(_pull_reads(arg, p_names, p_indent, *r_before));
				}
				for (int i : function->differentiated) {
					for (int axis = 0; axis < AXIS_COUNT; axis++) {
						args.push_back(_neighbor_value(args[i], p_names, axis));
					}
				}
				code += String(", ").join(args) + ")";
			} else if (call.name == "texture" || call.name == "textureProj") {
				code = _rewrite_texture(call, p_names, p_indent, r_before, p_gradients_first);
			} else if (call.name == "textureQueryLod") {
				code = _rewrite_query_lod(call, p_names, p_indent, r_before);
			} else if (derivative_calls.has(call.name) && call.args.size() == 1) {
				const String value = r_before ? _rewrite(_pull_reads(call.args[0], p_names, p_indent, *r_before, false), p_names, p_indent, r_before, true) : _rewrite(call.args[0], p_names, p_indent, nullptr);
				const int axis = _derivative_axis(call.name);
				if (axis >= 0) {
					code = _derivative(value, p_names, axis);
				} else {
					code = "(abs(" + _derivative(value, p_names, 0) + ") + abs(" + _derivative(value, p_names, 1) + "))"; // fwidth().
				}
			}
			if (code.is_empty()) {
				Vector<String> args;
				for (const String &arg : call.args) {
					args.push_back(_rewrite(arg, p_names, p_indent, r_before, p_gradients_first));
				}
				code = call.name + "(" + String(", ").join(args) + ")";
			}
			result += code;
		}
		return result + p_expression.substr(from);
	}

	static Statement _parse_statement(const String &p_line) {
		Statement statement;
		statement.line = p_line;
		const String code = p_line.strip_edges();
		int tabs = 0;
		while (tabs < p_line.length() && p_line[tabs] == '\t') {
			tabs++;
		}
		statement.indent = p_line.substr(0, tabs);
		if (code.begins_with("for (") || code.begins_with("while (") || code.begins_with("}")) {
			statement.kind = Statement::LOOP;
			return statement;
		}
		if (!code.ends_with(";") || code.begins_with("const ")) {
			return statement;
		}
		int begin = 0;
		for (const char *precision : { "lowp ", "mediump ", "highp " }) {
			if (code.begins_with(precision)) {
				begin = strlen(precision);
				statement.qualifiers = precision;
			}
		}
		const int first_end = identifier_end(code, begin);
		const String first = code.substr(begin, first_end - begin);
		if (is_built_in_type(first) && code[first_end] == ' ') {
			Vector<String> items;
			split_list(code.substr(first_end + 1, code.length() - first_end - 2), 0, items);
			for (const String &item : items) {
				Declarator declarator;
				const int name_end = identifier_end(item, 0);
				declarator.name = item.substr(0, name_end);
				const int equal = item.find_char('=', name_end);
				declarator.array = item.substr(name_end, (equal < 0 ? item.length() : equal) - name_end).strip_edges();
				if (equal >= 0) {
					declarator.value = item.substr(equal + 1).strip_edges();
				}
				statement.declarators.push_back(declarator);
			}
			statement.type = first;
			statement.kind = Statement::DECLARATION;
			return statement;
		}
		if (begin != 0 || !first.begins_with("m_")) {
			return statement;
		}
		int depth = 0;
		for (int i = first_end; i < code.length(); i++) {
			const char32_t c = code[i];
			if (c == '[') {
				depth++;
			} else if (c == ']') {
				depth--;
			} else if (depth == 0 && !is_ascii_identifier_char(c) && c != '.') {
				const int op_length = c == '=' ? 1 : 2;
				const String op = code.substr(i, op_length);
				if (op == "=" || op == "+=" || op == "-=" || op == "*=" || op == "/=") {
					statement.kind = Statement::ASSIGNMENT;
					statement.target = first;
					statement.selector = code.substr(first_end, i - first_end);
					statement.op = op;
					statement.value = code.substr(i + op_length, code.length() - i - op_length - 1).strip_edges();
				}
				break;
			}
		}
		return statement;
	}

	static void _collect(const String &p_expression, const HashMap<String, String> &p_candidates, Names &r_names) {
		int i = 0;
		while (i < p_expression.length()) {
			if (!is_ascii_identifier_char(p_expression[i])) {
				i++;
				continue;
			}
			const int end = identifier_end(p_expression, i);
			if (i == 0 || p_expression[i - 1] != '.') {
				const String name = p_expression.substr(i, end - i);
				if (p_candidates.has(name)) {
					r_names.insert(name);
				}
			}
			i = end;
		}
	}

	// The expression without its reads: what remains is evaluated for the neighbors.
	String _without_reads(const String &p_expression) const {
		String result;
		int from = 0;
		Call call;
		while (find_call(p_expression, from, read_calls, call)) {
			result += p_expression.substr(from, call.start - from);
			const Function *function = functions.getptr(call.name);
			if (function && !function->gradients.is_empty()) {
				for (const String &arg : call.args) {
					result += " " + _without_reads(arg) + " ";
				}
			}
			from = call.end;
		}
		return result + p_expression.substr(from);
	}

	// The variables the derivatives in this code start from: r_names where the reads are constants, r_read where they are not.
	void _collect_roots(const String &p_code, const HashMap<String, String> &p_candidates, Names &r_names, Names &r_read) const {
		int from = 0;
		Call call;
		while (find_call(p_code, from, rewritten_calls, call)) {
			from = call.end;
			const Function *function = functions.getptr(call.name);
			if (function) {
				for (int i : function->differentiated) {
					_collect(_without_reads(call.args[i]), p_candidates, r_names);
				}
			} else if (derivative_calls.has(call.name)) {
				_collect(call.args[0], p_candidates, r_read);
			} else if (call.args.size() >= 2 && (call.name == "textureQueryLod" || call.args[0].contains("MIPMAPS"))) {
				_collect(_without_reads(call.args[1]), p_candidates, r_names);
			}
			for (const String &arg : call.args) {
				_collect_roots(arg, p_candidates, r_names, r_read);
			}
		}
	}

	bool _is_opaque(const String &p_expression) const {
		Call call;
		if (has_side_effect(p_expression) || find_call(p_expression, 0, derivative_calls, call) || find_call(p_expression, 0, output_calls, call)) {
			return true;
		}
		int from = 0;
		while (find_call(p_expression, from, read_calls, call)) {
			if (_read_type(call).is_empty()) {
				return true;
			}
			from = call.end;
		}
		return false;
	}

	void _write_neighbors(const String &p_declaration, const String &p_target, const String &p_selector, const String &p_op, const String &p_value, const Names &p_names, const String &p_indent, String &r_code) const {
		for (int axis = 0; axis < AXIS_COUNT; axis++) {
			r_code += p_indent + "rt_push_neighbor(" + itos(axis) + "); " + p_declaration + axis_prefix[axis] + p_target + at_neighbor(p_selector, p_names, axis) + p_op + at_neighbor(p_value, p_names, axis) + "; rt_pop_neighbor();\n";
		}
	}

	// What an output argument of a call wrote has no derivative.
	void _write_outputs(const String &p_line, const Names &p_names, const String &p_indent, String &r_code) const {
		int from = 0;
		Call call;
		while (find_call(p_line, from, output_calls, call)) {
			from = call.end;
			const Function *function = functions.getptr(call.name);
			for (int i = 0; i < call.args.size(); i++) {
				if (function ? (i >= int(function->parameters.size()) || !function->parameters[i].is_output) : i == 0) { // modf() writes its second argument.
					continue;
				}
				const String name = call.args[i].substr(0, identifier_end(call.args[i], 0));
				if (p_names.has(name)) {
					r_code += p_indent + axis_prefix[0] + name + " = " + name + "; " + axis_prefix[1] + name + " = " + name + ";\n";
				}
			}
		}
	}

	String _value(const String &p_expression, const Names &p_names, bool p_reads, const String &p_indent, String &r_before) {
		if (p_reads) {
			return _rewrite(_pull_reads(p_expression, p_names, p_indent, r_before, false), p_names, p_indent, &r_before, true);
		}
		return _pull_reads(p_expression, p_names, p_indent, r_before);
	}

	// A function's body. p_parameters: the parameters that have a neighbor value, r_used: those the derivatives depend on.
	String _write_body(const String &p_body, const LocalVector<Parameter> &p_parameters, Names *r_used) {
		LocalVector<Statement> statements;
		HashMap<String, String> candidates; // Their types.
		Names excluded;
		for (const Parameter &parameter : p_parameters) {
			if (r_used && !parameter.type.is_empty()) {
				candidates[parameter.name] = parameter.type;
			} else {
				excluded.insert(parameter.name);
			}
		}
		// What follows a `return`, `break`, `continue` or `discard` is on its line.
		for (const String &line : p_body.replace(";\t", ";\n\t").split("\n")) {
			const Statement statement = _parse_statement(line);
			for (const Declarator &declarator : statement.declarators) {
				const String *type = candidates.getptr(declarator.name);
				if (!is_float_type(statement.type) || !declarator.array.is_empty() || (type && *type != statement.type)) {
					excluded.insert(declarator.name);
				} else {
					candidates[declarator.name] = statement.type;
				}
			}
			const String code = line.strip_edges();
			const bool structure = statement.kind == Statement::OTHER && code.begins_with("m_") && code[identifier_end(code, 0)] == ' ';
			if (statement.kind == Statement::LOOP || structure || line.contains("const ")) {
				// A loop's own variables, structures and constants: whatever is declared there has no neighbor value.
				const int begin = line.find("for (");
				const String header = begin >= 0 ? line.substr(begin + 5, line.find_char(';', begin) - begin - 5) : line;
				const int space = header.strip_edges().find_char(' ');
				if (space >= 0) {
					const String rest = header.strip_edges().trim_prefix("const ");
					const int name = rest.find_char(' ') + 1;
					if (name > 0) {
						Vector<String> items;
						split_list(rest, name, items);
						for (const String &item : items) {
							excluded.insert(item.substr(0, identifier_end(item, 0)));
						}
					}
				}
			}
			statements.push_back(statement);
		}
		for (const String &name : excluded) {
			candidates.erase(name);
		}

		// The variables the derivatives depend on, directly or through others.
		Names names;
		Names read;
		for (const Statement &statement : statements) {
			_collect_roots(statement.line, candidates, names, read);
		}
		uint32_t count;
		do {
			count = names.size() + read.size();
			for (const Statement &statement : statements) {
				for (const Declarator &declarator : statement.declarators) {
					if (read.has(declarator.name)) {
						_collect(declarator.value, candidates, read);
					} else if (names.has(declarator.name)) {
						_collect(_without_reads(declarator.value), candidates, names);
					}
				}
				if (statement.kind == Statement::ASSIGNMENT) {
					if (read.has(statement.target)) {
						_collect(statement.value, candidates, read);
					} else if (names.has(statement.target)) {
						_collect(_without_reads(statement.value), candidates, names);
					}
				}
			}
		} while (count != names.size() + read.size());
		for (const String &name : read) {
			names.insert(name);
		}
		if (r_used) {
			for (const Parameter &parameter : p_parameters) {
				if (names.has(parameter.name)) {
					r_used->insert(parameter.name);
				}
			}
		}

		String result;
		for (uint32_t i = 0; i < statements.size(); i++) {
			const Statement &statement = statements[i];
			const String &indent = statement.indent;
			String before;
			String code;
			bool written = false;
			if (statement.kind == Statement::DECLARATION) {
				for (const Declarator &declarator : statement.declarators) {
					written = written || names.has(declarator.name);
				}
				if (written) {
					// One declaration each: a value may need statements before it.
					const String type = statement.qualifiers + statement.type + " ";
					for (const Declarator &declarator : statement.declarators) {
						const String &name = declarator.name;
						const bool neighbors = names.has(name);
						if (declarator.value.is_empty()) {
							code += indent + type + name + declarator.array + ";\n";
							if (neighbors) {
								code += indent + type + axis_prefix[0] + name + ", " + axis_prefix[1] + name + ";\n";
							}
							continue;
						}
						const bool opaque = !neighbors || _is_opaque(declarator.value);
						String first;
						const String value = opaque ? _rewrite(declarator.value, names, indent, &first) : _value(declarator.value, names, read.has(name), indent, first);
						code += first + indent + type + name + declarator.array + " = " + value + ";\n";
						_write_outputs(declarator.value, names, indent, code);
						if (neighbors && opaque) {
							code += indent + type + axis_prefix[0] + name + " = " + name + ", " + axis_prefix[1] + name + " = " + name + ";\n";
						} else if (neighbors) {
							_write_neighbors(type, name, String(), " = ", value, names, indent, code);
						}
					}
				}
			} else if (statement.kind == Statement::ASSIGNMENT && names.has(statement.target)) {
				written = true;
				const String op = " " + statement.op + " ";
				if (_is_opaque(statement.value) || _is_opaque(statement.selector)) {
					// The neighbors move with the pixel.
					const String old = "rt_old" + itos(temporaries++);
					code = indent + "{ " + candidates[statement.target] + " " + old + " = " + statement.target + ";\n";
					const String value = _rewrite(statement.value, names, indent, &before);
					code += indent + statement.target + statement.selector + op + value + ";\n";
					for (int axis = 0; axis < AXIS_COUNT; axis++) {
						code += indent + axis_prefix[axis] + statement.target + " += " + statement.target + " - " + old + ";\n";
					}
					code += indent + "}\n";
					_write_outputs(statement.value, names, indent, code);
				} else {
					const String value = _value(statement.value, names, read.has(statement.target), indent, before);
					code = indent + statement.target + statement.selector + op + value + ";\n";
					_write_neighbors(String(), statement.target, statement.selector, op, value, names, indent, code);
				}
			}
			if (!written) {
				code = _rewrite(statement.line, names, indent, statement.kind == Statement::LOOP ? nullptr : &before);
				if (i + 1 < statements.size()) {
					code += "\n";
				}
				if (statement.line.strip_edges().ends_with(";")) {
					_write_outputs(statement.line, names, indent, code);
				}
			}
			result += before + code;
		}
		return result;
	}

	// Functions of the same name: the calls do not tell which one they mean. They keep the function as it was, and nothing a
	// derivative depends on is evaluated through them.
	void _merge_overload(Function &r_function, const String &p_name) {
		r_function.gradients.clear();
		const Function &other = functions[p_name];
		r_function.return_type = String();
		r_function.differentiated.clear();
		r_function.reads = true;
		r_function.has_output = r_function.has_output || other.has_output;
		while (r_function.parameters.size() < other.parameters.size()) {
			r_function.parameters.push_back(Parameter());
		}
		for (Parameter &parameter : r_function.parameters) {
			parameter.is_output = r_function.has_output;
		}
		read_calls.insert(p_name);
		rewritten_calls.erase(p_name);
	}

	// A helper such as uv + dFdx(uv) * offset still varies with uv. Treating the entire call
	// as a read would make a downstream fwidth() zero. Lift direct parameter derivatives out
	// of straight-line arithmetic so reevaluating it never nests rt_push_neighbor() calls.
	void _write_gradient_function(const String &p_header, const String &p_body, Function &r_function, String &r_code) const {
		Call call;
		if (r_function.has_output || !is_float_type(r_function.return_type) || find_call(p_body, 0, read_calls, call) || find_call(p_body, 0, output_calls, call)) {
			return;
		}
		for (const String &line : p_body.replace(";\t", ";\n\t").split("\n")) {
			const String code = line.strip_edges();
			if (code.is_empty() || code == "{" || code == "}") {
				continue;
			}
			if (code.begins_with("return ")) {
				if (has_side_effect(code)) {
					return;
				}
				continue;
			}
			const Statement statement = _parse_statement(line);
			if (statement.kind != Statement::DECLARATION) {
				return;
			}
			for (const Declarator &declarator : statement.declarators) {
				if (has_side_effect(declarator.value)) {
					return;
				}
			}
		}
		LocalVector<Function::Gradient> gradients;
		String body;
		String extra;
		int from = 0;
		while (find_call(p_body, from, derivative_calls, call)) {
			int i = 0;
			while (i < int(r_function.parameters.size()) && r_function.parameters[i].name != call.args[0]) {
				i++;
			}
			if (i == int(r_function.parameters.size()) || r_function.parameters[i].type.is_empty()) {
				return;
			}
			const String name = "rt_grad" + itos(gradients.size());
			gradients.push_back({ i, call.name });
			body += p_body.substr(from, call.start - from) + name;
			extra += ", " + r_function.parameters[i].type + " " + name;
			from = call.end;
		}
		if (!gradients.is_empty()) {
			r_function.gradients = std::move(gradients);
			r_code += "\n" + p_header.trim_suffix(")") + extra + ")\n" + body + p_body.substr(from);
		}
	}

	void _write_function(const String &p_header, const String &p_body, String &r_code) {
		Function function;
		const int open = p_header.find_char('(');
		const int name_begin = p_header.rfind_char(' ', open) + 1;
		const String name = p_header.substr(name_begin, open - name_begin);
		function.return_type = p_header.substr(0, name_begin).strip_edges();
		if (function.return_type.contains_char('[') || function.return_type == "void") {
			function.return_type = String();
		}
		Vector<String> parameters;
		const int close = split_list(p_header, open + 1, parameters);
		for (const String &code : parameters) {
			if (code.is_empty()) {
				continue;
			}
			const Vector<String> words = code.split(" ", false);
			Parameter parameter;
			parameter.name = words[words.size() - 1];
			parameter.is_output = words.has("out") || words.has("inout");
			const String type = words.size() > 1 ? words[words.size() - 2] : String();
			if (is_float_type(type) && !type.begins_with("mat") && !parameter.is_output && !parameter.name.contains_char('[')) {
				parameter.type = type;
			}
			parameter.name = parameter.name.get_slicec('[', 0);
			function.has_output = function.has_output || parameter.is_output;
			function.parameters.push_back(parameter);
		}
		Call call;
		function.reads = find_call(p_body, 0, read_calls, call) || find_call(p_body, 0, derivative_calls, call);

		// As it was, for vertex() and for the calls in a loop's header.
		r_code += p_header + "\n" + _write_body(p_body, function.parameters, nullptr);
		if (function.reads) {
			Names used;
			const String body = _write_body(p_body, function.parameters, &used);
			String more;
			for (uint32_t i = 0; i < function.parameters.size(); i++) {
				const Parameter &parameter = function.parameters[i];
				if (used.has(parameter.name)) {
					function.differentiated.push_back(i);
					for (int axis = 0; axis < AXIS_COUNT; axis++) {
						more += ", " + parameter.type + " " + axis_prefix[axis] + parameter.name;
					}
				}
			}
			// Nothing calls the variants of an overloaded name (_merge_overload()), and with their added parameters those of
			// two overloads may have the same signature: only the first one gets them.
			if (!function.differentiated.is_empty() && !functions.has(name)) {
				_write_gradient_function(p_header.substr(0, name_begin) + "rt_g_" + p_header.substr(name_begin), p_body, function, r_code);
				r_code += "\n" + p_header.substr(0, name_begin) + "rt_d_" + p_header.substr(name_begin, close - name_begin) + more + ")\n" + body;
				rewritten_calls.insert(name);
			}
			read_calls.insert(name);
		}
		if (functions.has(name)) {
			_merge_overload(function, name);
		}
		if (function.has_output) {
			output_calls.insert(name);
		}
		functions[name] = function;
	}

public:
	Writer() {
		for (const char *function : { "dFdx", "dFdy", "fwidth" }) {
			for (const char *suffix : { "", "Coarse", "Fine" }) {
				derivative_calls.insert(String(function) + suffix);
				rewritten_calls.insert(String(function) + suffix);
			}
		}
		for (const char *function : { "texture", "textureProj", "textureQueryLod" }) {
			read_calls.insert(function);
			rewritten_calls.insert(function);
		}
		for (const char *function : { "textureLod", "textureProjLod", "textureGrad", "textureProjGrad", "textureGather", "texelFetch" }) {
			read_calls.insert(function);
		}
		output_calls.insert("modf");
	}

	void write_functions(String &r_functions) {
		const Vector<String> lines = r_functions.split("\n");
		String result;
		for (int i = 0; i < lines.size(); i++) {
			const String &line = lines[i];
			const bool header = line.ends_with(")") && i + 1 < lines.size() && lines[i + 1].strip_edges() == "{" && line.contains_char('(');
			if (!header) {
				result += line + (i + 1 < lines.size() ? "\n" : "");
				continue;
			}
			String body;
			int depth = 0;
			do {
				i++;
				body += lines[i] + "\n";
				depth += lines[i].count("{") - lines[i].count("}");
			} while (depth > 0 && i + 1 < lines.size());
			_write_function(line, body, result);
		}
		r_functions = result;
	}

	void write_fragment(String &r_code) {
		r_code = _write_body(r_code, LocalVector<Parameter>(), nullptr);
	}
};

} // namespace

void RTShaderDerivatives::apply(String &r_functions, String &r_fragment) {
	Writer writer;
	writer.write_functions(r_functions);
	writer.write_fragment(r_fragment);
}
