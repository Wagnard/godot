/**************************************************************************/
/*  sprite_pipeline.h                                                     */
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

#include "scene/3d/label_3d.h"
#include "scene/3d/sprite_3d.h"

// Export only. Use the same material selection for shader baking, scene
// requests and preload groups, including groups inspected without a renderer.
struct SpritePipeline {
	// SpriteBase3D's quad and Label3D's glyph surfaces have the same indexed
	// layout. mesh_create_surface_data_from_arrays() adds the current version.
	static constexpr uint64_t FORMAT = RSE::ARRAY_FORMAT_VERTEX | RSE::ARRAY_FORMAT_NORMAL | RSE::ARRAY_FORMAT_TANGENT |
			RSE::ARRAY_FORMAT_COLOR | RSE::ARRAY_FORMAT_TEX_UV | RSE::ARRAY_FORMAT_INDEX | RSE::ARRAY_FLAG_FORMAT_CURRENT_VERSION;

	// Defaults match SpriteBase3D and Label3D. Labels always use transparency.
	bool transparent = true;
	bool shaded = false;
	bool double_sided = true;
	bool no_depth_test = false;
	bool fixed_size = false;
	int alpha_cut = SpriteBase3D::ALPHA_CUT_DISABLED;
	int billboard = BaseMaterial3D::BILLBOARD_DISABLED;
	int filter = BaseMaterial3D::TEXTURE_FILTER_LINEAR_WITH_MIPMAPS;
	int antialiasing = BaseMaterial3D::ALPHA_ANTIALIASING_OFF;

	using Materials = Pair<Ref<Material>, Ref<Material>>;

	static bool affects_material(const StringName &p_name) {
		return p_name == SNAME("transparent") || p_name == SNAME("shaded") || p_name == SNAME("double_sided") ||
				p_name == SNAME("no_depth_test") || p_name == SNAME("fixed_size") || p_name == SNAME("alpha_cut") ||
				p_name == SNAME("billboard") || p_name == SNAME("texture_filter") || p_name == SNAME("alpha_antialiasing_mode");
	}

	bool read_property(const StringName &p_name, const Variant &p_value) {
		if (p_name == SNAME("alpha_cut") || p_name == SNAME("billboard") || p_name == SNAME("texture_filter") || p_name == SNAME("alpha_antialiasing_mode")) {
			if (p_value.get_type() != Variant::INT || int64_t(p_value) < 0) {
				return false;
			}
			const int64_t value = p_value;
			if (p_name == SNAME("alpha_cut") && value < SpriteBase3D::ALPHA_CUT_MAX) {
				alpha_cut = int(value);
			} else if (p_name == SNAME("billboard") && value <= BaseMaterial3D::BILLBOARD_FIXED_Y) {
				billboard = int(value);
			} else if (p_name == SNAME("texture_filter") && value < BaseMaterial3D::TEXTURE_FILTER_MAX) {
				filter = int(value);
			} else if (p_name == SNAME("alpha_antialiasing_mode") && value < BaseMaterial3D::ALPHA_ANTIALIASING_MAX) {
				antialiasing = int(value);
			} else {
				return false;
			}
		} else if (p_value.get_type() != Variant::BOOL) {
			return false;
		} else if (p_name == SNAME("transparent")) {
			transparent = p_value;
		} else if (p_name == SNAME("shaded")) {
			shaded = p_value;
		} else if (p_name == SNAME("double_sided")) {
			double_sided = p_value;
		} else if (p_name == SNAME("no_depth_test")) {
			no_depth_test = p_value;
		} else if (p_name == SNAME("fixed_size")) {
			fixed_size = p_value;
		}
		return true;
	}

	Materials get_materials(bool p_label) const {
		BaseMaterial3D::Transparency mode = BaseMaterial3D::TRANSPARENCY_DISABLED;
		if (p_label || transparent) {
			switch (alpha_cut) {
				case SpriteBase3D::ALPHA_CUT_DISCARD:
					mode = BaseMaterial3D::TRANSPARENCY_ALPHA_SCISSOR;
					break;
				case SpriteBase3D::ALPHA_CUT_OPAQUE_PREPASS:
					mode = BaseMaterial3D::TRANSPARENCY_ALPHA_DEPTH_PRE_PASS;
					break;
				case SpriteBase3D::ALPHA_CUT_HASH:
					mode = BaseMaterial3D::TRANSPARENCY_ALPHA_HASH;
					break;
				default:
					mode = BaseMaterial3D::TRANSPARENCY_ALPHA;
					break;
			}
		}
		const auto make_material = [&](bool p_msdf, bool p_repeat) {
			return BaseMaterial3D::get_material_for_2d(shaded, mode, double_sided,
					billboard == BaseMaterial3D::BILLBOARD_ENABLED, billboard == BaseMaterial3D::BILLBOARD_FIXED_Y,
					p_msdf, no_depth_test, fixed_size, BaseMaterial3D::TextureFilter(filter),
					BaseMaterial3D::AlphaAntiAliasing(antialiasing), p_repeat);
		};
		// Repeat depends on the final frame UVs. MSDF depends on the font.
		return { make_material(false, false), make_material(p_label, !p_label) };
	}

	template <typename T>
	static Materials from_node(const T *p_node, bool p_transparent, bool p_label) {
		SpritePipeline settings;
		settings.transparent = p_transparent;
		settings.shaded = p_node->get_draw_flag(T::FLAG_SHADED);
		settings.double_sided = p_node->get_draw_flag(T::FLAG_DOUBLE_SIDED);
		settings.no_depth_test = p_node->get_draw_flag(T::FLAG_DISABLE_DEPTH_TEST);
		settings.fixed_size = p_node->get_draw_flag(T::FLAG_FIXED_SIZE);
		settings.alpha_cut = p_node->get_alpha_cut_mode();
		settings.billboard = p_node->get_billboard_mode();
		settings.filter = p_node->get_texture_filter();
		settings.antialiasing = p_node->get_alpha_antialiasing();
		return settings.get_materials(p_label);
	}

	static Materials from_node(const Node *p_node) {
		if (const SpriteBase3D *sprite = Object::cast_to<SpriteBase3D>(p_node)) {
			return from_node(sprite, sprite->get_draw_flag(SpriteBase3D::FLAG_TRANSPARENT), false);
		}
		if (const Label3D *label = Object::cast_to<Label3D>(p_node)) {
			return from_node(label, true, true);
		}
		return {};
	}
};
