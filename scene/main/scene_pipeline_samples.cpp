/**************************************************************************/
/*  scene_pipeline_samples.cpp                                            */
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

#include "scene_pipeline_samples.h"

#if defined(TOOLS_ENABLED) && defined(RD_ENABLED) && !defined(_3D_DISABLED)

#include "core/config/project_settings.h"
#include "core/io/dir_access.h"
#include "core/io/file_access.h"
#include "core/object/callable_mp.h"
#include "core/os/os.h"
#include "scene/3d/mesh_instance_3d.h"
#include "scene/3d/multimesh_instance_3d.h"
#include "scene/resources/packed_scene.h"
#include "servers/rendering/renderer_rd/pipeline_sample_capture.h"

namespace ScenePipelineSamples {
namespace {
bool recording = false;
HashSet<String> roots;
HashSet<String> samples;

String directory() {
	return ProjectSettings::get_singleton()->get_project_data_path().path_join("pipeline_samples/v1");
}

bool valid_path(const String &p_path) {
	return p_path.is_resource_file() && p_path.simplify_path() == p_path && !p_path.contains("\t") && !p_path.contains("\n") && !p_path.contains("\r");
}

bool supported_format(uint64_t p_format) {
	// Only describe ordinary static 3D attributes. Don't guess how skinning
	// or per-instance deformation will change the buffers.
	constexpr uint64_t attributes = ((1ULL << RSE::ARRAY_FORMAT_CUSTOM_BASE) - 1) | RSE::ARRAY_FLAG_COMPRESS_ATTRIBUTES | RSE::ARRAY_FLAG_USE_DYNAMIC_UPDATE | RSE::ARRAY_FLAG_USE_STORAGE_BUFFER;
	constexpr uint64_t excluded = RSE::ARRAY_FORMAT_BONES | RSE::ARRAY_FORMAT_WEIGHTS | RSE::ARRAY_FORMAT_CUSTOM0 | RSE::ARRAY_FORMAT_CUSTOM1 | RSE::ARRAY_FORMAT_CUSTOM2 | RSE::ARRAY_FORMAT_CUSTOM3;
	return (p_format & RSE::ARRAY_FORMAT_VERTEX) && !(p_format & excluded) && (p_format & ~attributes) == RSE::ARRAY_FLAG_FORMAT_CURRENT_VERSION;
}

void observe(uint64_t p_id) {
	if (!recording) {
		return;
	}
	const GeometryInstance3D *instance = Object::cast_to<GeometryInstance3D>(ObjectDB::get_instance(ObjectID(p_id)));
	if (!instance || !instance->is_inside_tree() || instance->is_queued_for_deletion()) {
		return;
	}
	const MeshInstance3D *single = Object::cast_to<MeshInstance3D>(instance);
	const MultiMeshInstance3D *multi = Object::cast_to<MultiMeshInstance3D>(instance);
	if (!single && !multi) {
		return;
	}
	const Node *owner = instance;
	while (owner && !roots.has(owner->get_scene_file_path())) {
		owner = owner->get_parent();
	}
	if (!owner) {
		return;
	}
	const Variant resource = single ? Variant(single->get_mesh()) : Variant(multi->get_multimesh());
	RenderingServerTypes::PipelineSurface primitive;
	const Ref<Mesh> mesh = SceneState::get_pipeline_mesh(resource, primitive);
	const ArrayMesh *array = Object::cast_to<ArrayMesh>(mesh.ptr());
	if (mesh.is_null() || (array && (array->get_shadow_mesh().is_valid() || array->get_blend_shape_count()))) {
		return;
	}
	const int count = primitive.format ? 1 : mesh->get_surface_count();
	for (int i = 0; i < count; i++) {
		if (!primitive.format && mesh->surface_get_format(i).has_flag(Mesh::ARRAY_FORMAT_BONES)) {
			return;
		}
	}
	for (int i = 0; i < count; i++) {
		const uint64_t format = primitive.format ? primitive.format : uint64_t(mesh->surface_get_format(i));
		if (!supported_format(format)) {
			continue;
		}
		const auto collect = [&](Ref<Material> p_material) {
			for (; SceneState::is_pipeline_material(p_material.ptr()); p_material = p_material->get_next_pass()) {
				const ShaderMaterial *material = Object::cast_to<ShaderMaterial>(p_material.ptr());
				if (!material || material->get_shader()->is_local_to_scene()) {
					continue;
				}
				const String path = material->get_shader()->get_path();
				if (valid_path(path) && path.has_extension("gdshader")) {
					samples.insert(owner->get_scene_file_path() + "\t" + path + "\t" + uitos(format) + "\t" + itos(mesh->surface_get_primitive_type(i)) + (instance->can_fade() ? "\t4" : ""));
				}
			}
		};
		Ref<Material> active = instance->get_material_override();
		if (active.is_null() && single && i < single->get_surface_override_material_count()) {
			active = single->get_surface_override_material(i);
		}
		collect(active.is_valid() ? active : mesh->surface_get_material(i));
		collect(instance->get_material_overlay());
	}
}
} // namespace

void begin() {
	if (ProjectSettings::get_singleton()->is_using_datapack() || !bool(GLOBAL_GET("rendering/pipeline_compilation/use_development_samples"))) {
		return;
	}
	const Dictionary groups = GLOBAL_GET("rendering/pipeline_compilation/scene_groups");
	for (const KeyValue<Variant, Variant> &group : groups) {
		if (group.value.get_type() == Variant::PACKED_STRING_ARRAY || group.value.get_type() == Variant::ARRAY) {
			const Array scenes = group.value;
			for (const Variant &scene : scenes) {
				if (scene.get_type() == Variant::STRING && valid_path(scene)) {
					roots.insert(scene);
				}
			}
		}
	}
	recording = !roots.is_empty();
	if (recording) {
		RendererRD::PipelineSampleCapture::begin();
	}
}

void queue(ObjectID p_id) {
	// The main thread observes the resolved node after scene construction.
	// A queued ID cannot keep a short-lived object or its material alive.
	if (RendererRD::PipelineSampleCapture::active.is_set()) {
		callable_mp_static(&observe).call_deferred(uint64_t(p_id));
	}
}

namespace {
// Keep one recoverable checkpoint per running process. The editor's Stop
// button can terminate the game without running SceneTree::finalize().
HashSet<String> renderer_samples;
String session_path;
String saved_digest;
uint64_t next_save_msec = 0;
uint32_t saved_node_count = 0;
uint32_t unresolved = 0;
bool retry_save = false;

bool save_checkpoint(const String &p_body, const String &p_digest) {
	const String dir = directory();
	if (DirAccess::make_dir_recursive_absolute(dir) != OK) {
		return false;
	}
	if (session_path.is_empty()) {
		const OS *os = OS::get_singleton();
		session_path = dir.path_join(vformat("session-%d-%d.txt", os->get_process_id(), uint64_t(os->get_unix_time() * 1'000'000)));
	}
	const String temp = session_path + ".tmp";
	Ref<FileAccess> file = FileAccess::open(temp, FileAccess::WRITE);
	if (file.is_null() || !file->store_string(p_digest + "\n" + p_body)) {
		return false;
	}
	file->flush();
	if (file->get_error() != OK) {
		return false;
	}
	file.unref();
	return DirAccess::rename_absolute(temp, session_path) == OK;
}

void checkpoint(bool p_finish) {
	const uint32_t previous = unresolved;
	const bool changed = RendererRD::PipelineSampleCapture::snapshot(renderer_samples, unresolved, p_finish);
	if (unresolved && (p_finish || unresolved != previous)) {
		print_line(vformat("Pipeline samples skipped %d renderer layouts without an unambiguous shader or native material.", unresolved));
	}
	if (!changed && samples.size() == saved_node_count && !retry_save) {
		return;
	}

	// File I/O, hashing and sorting happen outside the renderer's lock.
	PackedStringArray rows;
	for (const String &row : samples) {
		rows.push_back(row);
	}
	for (const String &row : renderer_samples) {
		rows.push_back(row);
	}
	rows.sort();
	const String body = String("\n").join(rows);
	const String digest = body.sha256_text();
	if (digest != saved_digest && (!rows.is_empty() || !session_path.is_empty())) {
		if (!save_checkpoint(body, digest)) {
			WARN_PRINT_ONCE("Could not save development pipeline samples.");
			retry_save = true;
			return;
		}
		saved_digest = digest;
	}
	saved_node_count = samples.size();
	retry_save = false;
}
} // namespace

void update() {
	if (!recording) {
		return;
	}
	const uint64_t now = OS::get_singleton()->get_ticks_msec();
	if (now >= next_save_msec) {
		next_save_msec = now + 1000;
		checkpoint(false);
	}
}

void finish() {
	if (!recording) {
		return;
	}
	recording = false;
	checkpoint(true);
	roots.clear();
	samples.clear();
	renderer_samples.clear();
	session_path = String();
	saved_digest = String();
	next_save_msec = 0;
	saved_node_count = 0;
	unresolved = 0;
	retry_save = false;
}

Dictionary read_for_export(const HashSet<String> &p_exported_paths) {
	Dictionary result;
	const String dir = directory();
	if (!DirAccess::dir_exists_absolute(dir)) {
		return result;
	}
	// Sort by content, never by session ID or filesystem iteration order.
	HashMap<String, String> recordings;
	PackedStringArray digests;
	for (const String &name : DirAccess::get_files_at(dir)) {
		const String path = dir.path_join(name);
		String digest;
		String body;
		if (name.begins_with("session-")) {
			// A rename may remove the old destination first (Windows).
			// Recover a complete temporary file only if there is no target.
			if (!name.ends_with(".txt") && !(name.ends_with(".txt.tmp") && !FileAccess::exists(path.get_basename()))) {
				continue;
			}
			const String contents = FileAccess::get_file_as_string(path);
			if (contents.find_char('\n') != 64) {
				continue;
			}
			digest = contents.left(64);
			body = contents.substr(65);
		} else if (name.length() == 68 && name.ends_with(".txt")) {
			// Earlier recordings use the digest as their filename.
			digest = name.get_basename();
			body = FileAccess::get_file_as_string(path);
		} else {
			continue;
		}
		if (!recordings.has(digest) && body.sha256_text() == digest) {
			recordings.insert(digest, body);
			digests.push_back(digest);
		}
	}
	digests.sort();
	HashSet<String> seen;
	uint32_t accepted = 0;
	for (const String &digest : digests) {
		const String &body = recordings[digest];
		for (const String &row : body.split("\n", false)) {
			if (seen.has(row)) {
				continue;
			}
			seen.insert(row);
			const Vector<String> fields = row.split("\t");
			const bool shared = fields.size() == 7 && fields[0] == "@rd";
			// A node row names its mode only when the instance can fade.
			if (!shared && ((fields.size() != 4 && fields.size() != 5) || !p_exported_paths.has(fields[0]) || !valid_path(fields[0]))) {
				continue;
			}
			Variant shader;
			if (shared && fields[1].begins_with("native:")) {
				const String encoded = fields[1].substr(7);
				if (encoded.is_empty() || encoded.length() > 256 || encoded.length() % 2 || encoded[0] == '+' || encoded[0] == '-' || !encoded.is_valid_hex_number(false)) {
					continue;
				}
				const PackedByteArray description = encoded.hex_decode();
				if (BaseMaterial3D::from_pipeline_shader_description(description).is_null()) {
					continue;
				}
				shader = description;
			} else {
				if (!p_exported_paths.has(fields[1]) || !valid_path(fields[1]) || !fields[1].has_extension("gdshader")) {
					continue;
				}
				shader = fields[1];
			}
			const auto parse = [&](int p_index, int p_length) -> int64_t {
				const String &field = fields[p_index];
				return field.length() <= p_length && field.is_valid_int() ? field.to_int() : -1;
			};
			const int64_t format = parse(2, 16);
			const int64_t shadow = shared ? parse(3, 16) : format;
			const int64_t primitive = parse(shared ? 4 : 3, 1);
			const int64_t shadow_primitive = shared ? parse(5, 1) : primitive;
			const int64_t mode = shared ? parse(6, 1) : (fields.size() == 5 ? parse(4, 1) : 0);
			if (!supported_format(format) || !supported_format(shadow) || primitive < 0 || primitive >= RSE::PRIMITIVE_MAX ||
					shadow_primitive < 0 || shadow_primitive >= RSE::PRIMITIVE_MAX || mode < 0 || mode > 6 || mode == 3) {
				continue;
			}
			accepted++;
			Array entries = result.get(fields[0], Array());
			Dictionary data;
			data["version"] = 4;
			data["unsupported_materials"] = 0;
			data["uninspected_scenes"] = 0;
			data["unavailable_scenes"] = 0;
			data["shaders"] = Array{ shader };
			data["surfaces"] = PackedInt64Array{ 0, format, shadow, primitive, shadow_primitive, mode };
			entries.push_back(data);
			result[fields[0]] = entries;
		}
	}
	if (seen.size() > accepted) {
		print_line(vformat("Pipeline samples skipped %d distinct rows for excluded resources or unsupported descriptions.", seen.size() - accepted));
	}
	return result;
}
} // namespace ScenePipelineSamples

#endif
