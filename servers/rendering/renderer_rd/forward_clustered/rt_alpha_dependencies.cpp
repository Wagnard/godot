/**************************************************************************/
/*  rt_alpha_dependencies.cpp                                             */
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

#include "rt_alpha_dependencies.h"

namespace {

using SL = ShaderLanguage;

// Symbols:
//   "<function>::<name>"  a local variable or argument of a function; "<function>::@return", "@discard", "@control"
//                         (the conditions of its early returns, breaks and continues), "@context" (of its call sites).
//   "IN:<name>"           a vertex attribute as the mesh stores it (vertex() reads it, or reads what it wrote).
//   "V:<name>"            what vertex() writes to a built-in.
//   "F:<name>"            a fragment() built-in: its outputs, and its inputs (UV, UV2 and COLOR come from vertex()).
//   "B:<name>"            a built-in read outside the stage functions.
//   "VAR:<name>"          a varying.
//   "U:<name>"            a uniform.
//   "C:<name>"            a constant.
//
// Kinds (what a value of fragment() is made of over a triangle, flags; none: the same over the whole triangle):
//   KIND_VARYING   interpolated from the vertices (UV, UV2, COLOR, a varying): affine in the barycentrics, then combined
//                  by sums and by products with uniform values only.
//   KIND_TEXEL     a texture lookup at such coordinates, then combined with the above by sums, products with values the
//                  same over the triangle, mix(), dot(), clamp(), min(), max(), step(), smoothstep(), comparisons and
//                  monotonic functions (pow(), sqrt(), exp(), log()).
//   KIND_COMPUTED  anything else: a function of the coordinates that no texture holds (sin(), fract(), noise, a dependent
//                  lookup), a threshold on varyings alone (`UV.x > 0.5`), the product, min() or max() of two values that
//                  vary over the triangle (`tex.a * COLOR.a`, two lookups): its extremes may lie between the points
//                  evaluated. BaseMaterial3D's vertex color alpha is bounded by the standard bake instead.
// The bake (raytracing_omm_bake.glsl) classifies a micro-triangle from the alpha at the texel grid of the textures it
// reads and at its corners and edges, which follows a texture lookup chain, as NVIDIA's OMM SDK, whose input is an alpha
// texture ("a generalized form of resampling for arbitrary functions does not exist"). A computed alpha can hold
// features between those points that no sample sees (a hole smaller than a micro-triangle): it is not baked.
enum : uint8_t {
	KIND_VARYING = 1,
	KIND_TEXEL = 2,
	KIND_COMPUTED = 4,
};

class Analyzer {
	const SL::ShaderNode *shader = nullptr;
	HashMap<String, HashSet<String>> deps;
	String function; // The function being visited.
	enum Stage {
		STAGE_OTHER,
		STAGE_VERTEX,
		STAGE_FRAGMENT,
	};
	Stage stage = STAGE_OTHER;
	LocalVector<HashSet<String>> conditions; // Of the enclosing control flows.
	LocalVector<uint8_t> condition_kinds; // Their kinds.
	HashSet<String> function_targets; // Assigned in the function being visited.
	HashMap<String, uint8_t> kinds; // Of the symbols assigned outside vertex(), joined over their assignments.

	static uint8_t _kind_product(uint8_t p_a, uint8_t p_b) {
		// Two values that vary over the triangle multiplied: two varyings make a quadratic, a lookup by a varying (COLOR.a)
		// or by another lookup a cubic or a biquadratic, whose extremes may lie between the points the bake evaluates
		// (along a grid line, where each factor is linear, their product peaks between two half-grid points).
		const uint8_t varies = KIND_VARYING | KIND_TEXEL;
		return ((p_a & varies) && (p_b & varies)) ? (p_a | p_b | KIND_COMPUTED) : (p_a | p_b);
	}

	static uint8_t _kind_threshold(uint8_t p_kind) {
		// A threshold or a monotonic function of a texture lookup chain keeps it; of varyings alone, a region of the
		// coordinates that no texture holds.
		return ((p_kind & KIND_VARYING) && !(p_kind & KIND_TEXEL)) ? (p_kind | KIND_COMPUTED) : p_kind;
	}

	static uint8_t _kind_other(uint8_t p_kind) {
		return p_kind ? (p_kind | KIND_COMPUTED) : 0;
	}

	uint8_t _kind_of(const String &p_symbol) const {
		const uint8_t *kind = kinds.getptr(p_symbol);
		uint8_t result = kind ? *kind : 0;
		if (stage == STAGE_FRAGMENT && (p_symbol == "F:UV" || p_symbol == "F:UV2" || p_symbol == "F:COLOR" || p_symbol.begins_with("VAR:"))) {
			// Whatever vertex() computed, per vertex: interpolated.
			result |= KIND_VARYING;
		}
		return result;
	}

	void _add_kind(const String &p_symbol, uint8_t p_kind) {
		// vertex() computes per vertex: its values reach fragment() interpolated (_kind_of()).
		if (stage == STAGE_VERTEX || !p_kind) {
			return;
		}
		uint8_t &kind = kinds[p_symbol];
		if ((kind | p_kind) != kind) {
			kind |= p_kind;
			kinds_changed = true;
		}
	}

	uint8_t _current_condition_kind() const {
		uint8_t result = _kind_of(function + "::@context");
		for (uint8_t k : condition_kinds) {
			result |= k;
		}
		return result;
	}

	void _add(const String &p_target, const HashSet<String> &p_sources) {
		HashSet<String> &d = deps[p_target];
		for (const String &s : p_sources) {
			d.insert(s);
		}
	}

	void _add(const String &p_target, const String &p_source) {
		deps[p_target].insert(p_source);
	}

	HashSet<String> _current_conditions() const {
		HashSet<String> result;
		for (const HashSet<String> &c : conditions) {
			for (const String &s : c) {
				result.insert(s);
			}
		}
		// Whether the function runs at all.
		result.insert(function + "::@context");
		return result;
	}

	String _symbol(const StringName &p_name, bool p_is_local) {
		if (p_is_local) {
			return function + "::" + String(p_name);
		}
		if (shader->uniforms.has(p_name)) {
			return "U:" + String(p_name);
		}
		if (shader->varyings.has(p_name)) {
			return "VAR:" + String(p_name);
		}
		if (shader->constants.has(p_name)) {
			return "C:" + String(p_name);
		}
		switch (stage) {
			case STAGE_VERTEX: {
				// What vertex() reads of a built-in: the mesh's value, or what it wrote before.
				const String written = "V:" + String(p_name);
				deps[written].insert("IN:" + String(p_name));
				return written;
			}
			case STAGE_FRAGMENT: {
				const String name = "F:" + String(p_name);
				if (p_name == SNAME("UV") || p_name == SNAME("UV2") || p_name == SNAME("COLOR")) {
					deps[name].insert("V:" + String(p_name));
					deps["V:" + String(p_name)].insert("IN:" + String(p_name));
				}
				return name;
			}
			default:
				return "B:" + String(p_name);
		}
	}

	// The symbol an assignment writes, and what selects the written part (indices), with its kind.
	bool _target(const SL::Node *p_node, String &r_target, HashSet<String> &r_selectors, uint8_t &r_selector_kind) {
		uint8_t kind = 0;
		switch (p_node->type) {
			case SL::Node::NODE_TYPE_VARIABLE: {
				const SL::VariableNode *v = static_cast<const SL::VariableNode *>(p_node);
				r_target = _symbol(v->name, v->is_local);
				return true;
			}
			case SL::Node::NODE_TYPE_ARRAY: {
				const SL::ArrayNode *a = static_cast<const SL::ArrayNode *>(p_node);
				r_target = _symbol(a->name, a->is_local);
				if (a->index_expression) {
					_merge(r_selectors, _reads(a->index_expression, kind));
					r_selector_kind |= kind;
				}
				return true;
			}
			case SL::Node::NODE_TYPE_MEMBER: {
				const SL::MemberNode *m = static_cast<const SL::MemberNode *>(p_node);
				if (m->index_expression) {
					_merge(r_selectors, _reads(m->index_expression, kind));
					r_selector_kind |= kind;
				}
				return _target(m->owner, r_target, r_selectors, r_selector_kind);
			}
			case SL::Node::NODE_TYPE_OPERATOR: {
				const SL::OperatorNode *op = static_cast<const SL::OperatorNode *>(p_node);
				if (op->op == SL::OP_INDEX && op->arguments.size() == 2) {
					_merge(r_selectors, _reads(op->arguments[1], kind));
					r_selector_kind |= kind;
					return _target(op->arguments[0], r_target, r_selectors, r_selector_kind);
				}
			} break;
			default:
				break;
		}
		return false;
	}

	static void _merge(HashSet<String> &r_into, const HashSet<String> &p_from) {
		for (const String &s : p_from) {
			r_into.insert(s);
		}
	}

	void _assign(const String &p_target, const HashSet<String> &p_sources, uint8_t p_kind) {
		_add(p_target, p_sources);
		_add(p_target, _current_conditions());
		_add_kind(p_target, p_kind | _current_condition_kind());
		function_targets.insert(p_target);
	}

	// The kind of a built-in function's value from its arguments' (p_kinds[i]: argument i + 1 of the call node).
	static uint8_t _builtin_kind(const StringName &p_name, const LocalVector<uint8_t> &p_kinds) {
		uint8_t all = 0;
		for (uint8_t k : p_kinds) {
			all |= k;
		}
		const String name = p_name;
		if (name == "texture" || name == "textureLod" || name == "textureGrad" || name == "texelFetch" || name == "textureGather") {
			// A lookup at coordinates interpolated over the triangle; at coordinates read from a texture or computed, a
			// dependent lookup.
			return (all & (KIND_TEXEL | KIND_COMPUTED)) ? (all | KIND_COMPUTED) : KIND_TEXEL;
		}
		if (name == "textureProj" || name == "textureProjLod" || name == "textureProjGrad") {
			// The coordinates divided by an interpolated value.
			return all ? (all | KIND_COMPUTED) : KIND_TEXEL;
		}
		if (name == "mix" && p_kinds.size() == 3) {
			return _kind_product(p_kinds[0] | p_kinds[1], p_kinds[2]);
		}
		if (name == "dot" && p_kinds.size() == 2) {
			return _kind_product(p_kinds[0], p_kinds[1]);
		}
		if (name == "pow" && p_kinds.size() == 2) {
			return p_kinds[1] ? _kind_other(all) : _kind_threshold(p_kinds[0]);
		}
		if (name == "clamp" || name == "min" || name == "max" || name == "smoothstep") {
			// Of two values that vary over the triangle, the lower or the higher peaks where they cross, between the
			// points the bake evaluates; smoothstep() divides by its edges.
			uint32_t varying_arguments = 0;
			for (uint8_t k : p_kinds) {
				varying_arguments += (k & (KIND_VARYING | KIND_TEXEL)) ? 1 : 0;
			}
			if (varying_arguments > 1) {
				return all | KIND_COMPUTED;
			}
		}
		if (name == "clamp" || name == "min" || name == "max" || name == "step" || name == "smoothstep" || name == "sqrt" ||
				name == "exp" || name == "exp2" || name == "log" || name == "log2" || name == "lessThan" ||
				name == "lessThanEqual" || name == "greaterThan" || name == "greaterThanEqual" || name == "equal" ||
				name == "notEqual" || name == "any" || name == "all" || name == "not") {
			return _kind_threshold(all);
		}
		return _kind_other(all);
	}

public:
	bool failed = false;
	String failure;
	bool kinds_changed = false; // By the last visits.

	HashSet<String> _reads(const SL::Node *p_node) {
		uint8_t kind = 0;
		return _reads(p_node, kind);
	}

	// Everything an expression reads, and the kind of its value; records the assignments it makes.
	HashSet<String> _reads(const SL::Node *p_node, uint8_t &r_kind) {
		HashSet<String> result;
		r_kind = 0;
		if (!p_node) {
			return result;
		}
		uint8_t kind = 0;
		switch (p_node->type) {
			case SL::Node::NODE_TYPE_CONSTANT: {
				const SL::ConstantNode *c = static_cast<const SL::ConstantNode *>(p_node);
				for (const SL::VariableDeclarationNode::Declaration &d : c->array_declarations) {
					for (const SL::Node *init : d.initializer) {
						_merge(result, _reads(init, kind));
						r_kind |= kind;
					}
				}
			} break;
			case SL::Node::NODE_TYPE_VARIABLE: {
				const SL::VariableNode *v = static_cast<const SL::VariableNode *>(p_node);
				const String symbol = _symbol(v->name, v->is_local);
				result.insert(symbol);
				r_kind = _kind_of(symbol);
			} break;
			case SL::Node::NODE_TYPE_ARRAY: {
				const SL::ArrayNode *a = static_cast<const SL::ArrayNode *>(p_node);
				const String symbol = _symbol(a->name, a->is_local);
				result.insert(symbol);
				uint8_t index_kind = 0;
				_merge(result, _reads(a->index_expression, index_kind));
				_merge(result, _reads(a->call_expression, kind));
				r_kind = _kind_of(symbol) | index_kind | kind;
				if (a->assign_expression) {
					HashSet<String> sources = _reads(a->assign_expression, kind);
					_merge(sources, _reads(a->index_expression));
					_assign(symbol, sources, kind | index_kind);
					r_kind |= kind;
				}
			} break;
			case SL::Node::NODE_TYPE_ARRAY_CONSTRUCT: {
				const SL::ArrayConstructNode *ac = static_cast<const SL::ArrayConstructNode *>(p_node);
				for (const SL::Node *init : ac->initializer) {
					_merge(result, _reads(init, kind));
					r_kind |= kind;
				}
			} break;
			case SL::Node::NODE_TYPE_MEMBER: {
				const SL::MemberNode *m = static_cast<const SL::MemberNode *>(p_node);
				_merge(result, _reads(m->owner, kind));
				r_kind |= kind;
				_merge(result, _reads(m->index_expression, kind));
				r_kind |= kind;
				_merge(result, _reads(m->call_expression, kind));
				r_kind |= kind;
				if (m->assign_expression) {
					String target;
					HashSet<String> selectors;
					uint8_t selector_kind = 0;
					if (_target(m->owner, target, selectors, selector_kind)) {
						_merge(selectors, _reads(m->assign_expression, kind));
						_assign(target, selectors, kind | selector_kind);
						r_kind |= kind;
					} else {
						failed = true;
						failure = "an assignment to a member it cannot follow";
					}
				}
			} break;
			case SL::Node::NODE_TYPE_OPERATOR: {
				const SL::OperatorNode *op = static_cast<const SL::OperatorNode *>(p_node);
				switch (op->op) {
					case SL::OP_ASSIGN:
					case SL::OP_ASSIGN_ADD:
					case SL::OP_ASSIGN_SUB:
					case SL::OP_ASSIGN_MUL:
					case SL::OP_ASSIGN_DIV:
					case SL::OP_ASSIGN_MOD:
					case SL::OP_ASSIGN_SHIFT_LEFT:
					case SL::OP_ASSIGN_SHIFT_RIGHT:
					case SL::OP_ASSIGN_BIT_AND:
					case SL::OP_ASSIGN_BIT_OR:
					case SL::OP_ASSIGN_BIT_XOR:
					case SL::OP_INCREMENT:
					case SL::OP_DECREMENT:
					case SL::OP_POST_INCREMENT:
					case SL::OP_POST_DECREMENT: {
						String target;
						HashSet<String> sources;
						uint8_t selector_kind = 0;
						if (op->arguments.is_empty() || !_target(op->arguments[0], target, sources, selector_kind)) {
							failed = true;
							failure = "an assignment it cannot follow";
							break;
						}
						uint8_t value_kind = 0;
						for (int i = 1; i < op->arguments.size(); i++) {
							_merge(sources, _reads(op->arguments[i], kind));
							value_kind |= kind;
						}
						if (op->op != SL::OP_ASSIGN) {
							sources.insert(target); // A compound assignment reads its target.
						}
						const uint8_t target_kind = _kind_of(target);
						switch (op->op) {
							case SL::OP_ASSIGN:
								break;
							case SL::OP_ASSIGN_ADD:
							case SL::OP_ASSIGN_SUB:
							case SL::OP_INCREMENT:
							case SL::OP_DECREMENT:
							case SL::OP_POST_INCREMENT:
							case SL::OP_POST_DECREMENT:
								value_kind |= target_kind;
								break;
							case SL::OP_ASSIGN_MUL:
								value_kind = _kind_product(target_kind, value_kind);
								break;
							case SL::OP_ASSIGN_DIV:
								value_kind = value_kind ? _kind_other(target_kind | value_kind) : target_kind;
								break;
							default:
								value_kind = _kind_other(target_kind | value_kind);
								break;
						}
						value_kind |= selector_kind;
						_assign(target, sources, value_kind);
						_merge(result, sources);
						result.insert(target);
						r_kind = value_kind;
					} break;
					case SL::OP_CALL: {
						if (op->arguments.is_empty() || op->arguments[0]->type != SL::Node::NODE_TYPE_VARIABLE) {
							failed = true;
							failure = "a call it cannot follow";
							break;
						}
						const StringName name = static_cast<const SL::VariableNode *>(op->arguments[0])->name;
						const SL::ShaderNode::Function *callee = shader->functions.getptr(name);
						if (!callee || !callee->function) {
							// A built-in function: its value depends on its arguments.
							LocalVector<uint8_t> argument_kinds;
							for (int i = 1; i < op->arguments.size(); i++) {
								_merge(result, _reads(op->arguments[i], kind));
								argument_kinds.push_back(kind);
							}
							r_kind = _builtin_kind(name, argument_kinds);
							break;
						}
						const String callee_name = String(name);
						_add(callee_name + "::@context", _current_conditions());
						_add_kind(callee_name + "::@context", _current_condition_kind());
						const SL::FunctionNode *fn = callee->function;
						for (int i = 1; i < op->arguments.size(); i++) {
							const HashSet<String> argument = _reads(op->arguments[i], kind);
							_merge(result, argument);
							if (i - 1 >= fn->arguments.size()) {
								continue;
							}
							const SL::FunctionNode::Argument &parameter = fn->arguments[i - 1];
							const String parameter_symbol = callee_name + "::" + String(parameter.name);
							if (parameter.qualifier != SL::ARGUMENT_QUALIFIER_OUT) {
								_add(parameter_symbol, argument);
								_add_kind(parameter_symbol, kind);
							}
							if (parameter.qualifier != SL::ARGUMENT_QUALIFIER_IN) {
								String target;
								HashSet<String> selectors;
								uint8_t selector_kind = 0;
								if (!_target(op->arguments[i], target, selectors, selector_kind)) {
									failed = true;
									failure = "an out argument it cannot follow";
									continue;
								}
								selectors.insert(parameter_symbol);
								_assign(target, selectors, _kind_of(parameter_symbol) | selector_kind);
							}
						}
						result.insert(callee_name + "::@return");
						r_kind = _kind_of(callee_name + "::@return");
					} break;
					case SL::OP_CONSTRUCT:
					case SL::OP_STRUCT: {
						// The first argument names the type.
						for (int i = 1; i < op->arguments.size(); i++) {
							_merge(result, _reads(op->arguments[i], kind));
							r_kind |= kind;
						}
					} break;
					default: {
						LocalVector<uint8_t> argument_kinds;
						uint8_t all = 0;
						for (const SL::Node *argument : op->arguments) {
							_merge(result, _reads(argument, kind));
							argument_kinds.push_back(kind);
							all |= kind;
						}
						switch (op->op) {
							case SL::OP_NEGATE:
							case SL::OP_ADD:
							case SL::OP_SUB:
							case SL::OP_SELECT_IF:
							case SL::OP_INDEX:
								r_kind = all;
								break;
							case SL::OP_MUL:
								r_kind = argument_kinds.size() == 2 ? _kind_product(argument_kinds[0], argument_kinds[1]) : _kind_other(all);
								break;
							case SL::OP_DIV:
								r_kind = (argument_kinds.size() == 2 && !argument_kinds[1]) ? argument_kinds[0] : _kind_other(all);
								break;
							case SL::OP_EQUAL:
							case SL::OP_NOT_EQUAL:
							case SL::OP_LESS:
							case SL::OP_LESS_EQUAL:
							case SL::OP_GREATER:
							case SL::OP_GREATER_EQUAL:
							case SL::OP_AND:
							case SL::OP_OR:
							case SL::OP_NOT:
								r_kind = _kind_threshold(all);
								break;
							default:
								r_kind = _kind_other(all);
								break;
						}
					} break;
				}
			} break;
			default: {
				failed = true;
				failure = "an expression it cannot follow";
			} break;
		}
		return result;
	}

	void _statement(const SL::Node *p_node) {
		if (!p_node || failed) {
			return;
		}
		switch (p_node->type) {
			case SL::Node::NODE_TYPE_BLOCK: {
				const SL::BlockNode *block = static_cast<const SL::BlockNode *>(p_node);
				for (const SL::Node *statement : block->statements) {
					_statement(statement);
				}
			} break;
			case SL::Node::NODE_TYPE_VARIABLE_DECLARATION: {
				const SL::VariableDeclarationNode *declaration = static_cast<const SL::VariableDeclarationNode *>(p_node);
				for (const SL::VariableDeclarationNode::Declaration &d : declaration->declarations) {
					uint8_t kind = 0;
					uint8_t value_kind = 0;
					HashSet<String> sources = _reads(d.size_expression, kind);
					value_kind |= kind;
					for (const SL::Node *init : d.initializer) {
						_merge(sources, _reads(init, kind));
						value_kind |= kind;
					}
					_assign(function + "::" + String(d.name), sources, value_kind);
				}
			} break;
			case SL::Node::NODE_TYPE_CONTROL_FLOW: {
				const SL::ControlFlowNode *flow = static_cast<const SL::ControlFlowNode *>(p_node);
				HashSet<String> condition;
				uint8_t condition_kind = 0;
				for (const SL::Node *expression : flow->expressions) {
					uint8_t kind = 0;
					_merge(condition, _reads(expression, kind));
					condition_kind |= kind;
				}
				switch (flow->flow_op) {
					case SL::FLOW_OP_RETURN: {
						HashSet<String> returned(condition);
						_merge(returned, _current_conditions());
						_add(function + "::@return", returned);
						_add_kind(function + "::@return", condition_kind | _current_condition_kind());
						// What comes after an early return depends on whether it was taken.
						_add(function + "::@control", _current_conditions());
						_add_kind(function + "::@control", _current_condition_kind());
					} break;
					case SL::FLOW_OP_BREAK:
					case SL::FLOW_OP_CONTINUE: {
						_add(function + "::@control", _current_conditions());
						_add_kind(function + "::@control", _current_condition_kind());
					} break;
					case SL::FLOW_OP_DISCARD: {
						_add(function + "::@discard", _current_conditions());
						_add_kind(function + "::@discard", _current_condition_kind());
					} break;
					case SL::FLOW_OP_FOR: {
						// The condition block is read by every iteration: it conditions the whole loop.
						HashSet<String> loop_condition(condition);
						if (flow->blocks.size() > 1 && flow->blocks[1]) {
							for (const SL::Node *statement : flow->blocks[1]->statements) {
								uint8_t kind = 0;
								_merge(loop_condition, _reads(statement, kind));
								condition_kind |= kind;
							}
						}
						conditions.push_back(HashSet<String>(loop_condition));
						condition_kinds.push_back(condition_kind);
						for (const SL::BlockNode *block : flow->blocks) {
							_statement(block);
						}
						conditions.resize(conditions.size() - 1);
						condition_kinds.resize(condition_kinds.size() - 1);
					} break;
					default: {
						// if, while, do, switch, case, default: their expressions condition their blocks.
						conditions.push_back(HashSet<String>(condition));
						condition_kinds.push_back(condition_kind);
						for (const SL::BlockNode *block : flow->blocks) {
							_statement(block);
						}
						conditions.resize(conditions.size() - 1);
						condition_kinds.resize(condition_kinds.size() - 1);
					} break;
				}
			} break;
			default: {
				_reads(p_node);
			} break;
		}
	}

	void visit_function(const SL::FunctionNode *p_function) {
		function = String(p_function->name);
		stage = p_function->name == SNAME("vertex") ? STAGE_VERTEX : (p_function->name == SNAME("fragment") ? STAGE_FRAGMENT : STAGE_OTHER);
		function_targets.clear();
		conditions.clear();
		condition_kinds.clear();
		_statement(p_function->body);
		// Early returns, breaks and continues: every value the function assigns may depend on them.
		const uint8_t control_kind = _kind_of(function + "::@control");
		for (const String &target : function_targets) {
			deps[target].insert(function + "::@control");
			_add_kind(target, control_kind);
		}
	}

	explicit Analyzer(const SL::ShaderNode *p_shader) :
			shader(p_shader) {}

	// The kind of what the roots are made of (KIND_*).
	uint8_t root_kind(const Vector<String> &p_roots) const {
		uint8_t result = 0;
		for (const String &root : p_roots) {
			const uint8_t *k = kinds.getptr(root);
			if (k) {
				result |= *k;
			}
		}
		return result;
	}

	// The inputs the roots depend on, transitively.
	HashSet<String> leaves(const Vector<String> &p_roots) const {
		HashSet<String> visited;
		HashSet<String> result;
		LocalVector<String> stack;
		for (const String &root : p_roots) {
			stack.push_back(root);
		}
		while (!stack.is_empty()) {
			const String symbol = stack[stack.size() - 1];
			stack.resize(stack.size() - 1);
			if (visited.has(symbol)) {
				continue;
			}
			visited.insert(symbol);
			const HashSet<String> *sources = deps.getptr(symbol);
			if (!sources) {
				result.insert(symbol);
				continue;
			}
			for (const String &source : *sources) {
				stack.push_back(source);
			}
		}
		return result;
	}
};

} //namespace

RTAlphaDependencies rt_alpha_dependencies(const ShaderLanguage::ShaderNode *p_shader) {
	RTAlphaDependencies result;
	if (!p_shader) {
		result.reason = "no shader";
		return result;
	}

	Analyzer analyzer(p_shader);
	// The kinds flow from a call to the function's parameters, from a loop's later statements to its earlier ones: the
	// visits repeat until they no longer change (a few times: each adds a flag to a symbol or ends).
	const int max_visits = 16;
	bool kinds_settled = false;
	for (int visit = 0; visit < max_visits && !kinds_settled && !analyzer.failed; visit++) {
		analyzer.kinds_changed = false;
		for (const ShaderLanguage::ShaderNode::Function &f : p_shader->vfunctions) {
			if (f.function && f.name != SNAME("light")) {
				analyzer.visit_function(f.function);
			}
		}
		kinds_settled = !analyzer.kinds_changed;
	}
	if (analyzer.failed) {
		result.reason = analyzer.failure;
		return result;
	}

	// What the any-hit shaders test: ALPHA against ALPHA_SCISSOR_THRESHOLD, and the discards of fragment() and of the
	// functions it calls.
	Vector<String> roots = { "F:ALPHA", "F:ALPHA_SCISSOR_THRESHOLD", "fragment::@discard" };
	for (const ShaderLanguage::ShaderNode::Function &f : p_shader->vfunctions) {
		if (f.function && f.function->can_discard) {
			roots.push_back(String(f.name) + "::@discard");
		}
	}

	const bool world_vertex_coords = p_shader->render_modes.has(SNAME("world_vertex_coords"));
	for (const String &leaf : analyzer.leaves(roots)) {
		bool fixed = false;
		const int colon = leaf.find(":");
		const String unprefixed = colon >= 0 ? leaf.substr(colon + 1) : leaf;
		if (unprefixed == "PI" || unprefixed == "TAU" || unprefixed == "E" || unprefixed == "OUTPUT_IS_SRGB") {
			fixed = true; // Constants, in any stage.
		} else if (leaf.contains("::")) {
			fixed = true; // A local never assigned, a parameter never passed, a function never called.
		} else if (leaf == "F:ALPHA" || leaf == "F:ALPHA_SCISSOR_THRESHOLD") {
			fixed = true; // Never written: its default.
		} else if (leaf.begins_with("U:")) {
			const ShaderLanguage::ShaderNode::Uniform *uniform = p_shader->uniforms.getptr(StringName(leaf.substr(2)));
			fixed = uniform && uniform->scope == ShaderLanguage::ShaderNode::Uniform::SCOPE_LOCAL &&
					uniform->hint != ShaderLanguage::ShaderNode::Uniform::HINT_SCREEN_TEXTURE &&
					uniform->hint != ShaderLanguage::ShaderNode::Uniform::HINT_DEPTH_TEXTURE &&
					uniform->hint != ShaderLanguage::ShaderNode::Uniform::HINT_NORMAL_ROUGHNESS_TEXTURE &&
					uniform->hint < ShaderLanguage::ShaderNode::Uniform::HINT_BLIT_SOURCE0;
			if (fixed) {
				result.uniforms.push_back(StringName(leaf.substr(2)));
			}
		} else if (leaf.begins_with("C:")) {
			fixed = true;
		} else if (leaf.begins_with("IN:")) {
			const String name = leaf.substr(3);
			// The mesh's attributes, in its own space (world_vertex_coords gives VERTEX and the vectors in world space).
			fixed = name == "UV" || name == "UV2" || name == "COLOR" || name == "VERTEX_ID" || name.begins_with("CUSTOM") ||
					(!world_vertex_coords && (name == "VERTEX" || name == "NORMAL" || name == "TANGENT" || name == "BINORMAL"));
			if (name == "COLOR") {
				result.reads_color = true;
			}
		}
		if (!fixed) {
			result.reason = leaf;
			return result;
		}
	}
	// Only a texture lookup chain is baked; a computed cut-out is left to the any-hit shaders.
	if (!kinds_settled || (analyzer.root_kind(roots) & KIND_COMPUTED)) {
		result.reason = "a computed cut-out, not a texture lookup chain";
		return result;
	}
	result.bakeable = true;
	return result;
}
