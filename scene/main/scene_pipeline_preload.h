/**************************************************************************/
/*  scene_pipeline_preload.h                                              */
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

#if defined(RD_ENABLED) && !defined(_3D_DISABLED)

#include "core/io/resource_loader.h"
#include "core/templates/hash_set.h"
#include "scene/resources/material.h"
#include "scene/resources/shader.h"
#include "servers/rendering/rendering_server_types.h"

class RenderingServer;

// Owned by the SceneTree. Collect private loader results on the main
// thread, including dependency connections.
class ScenePipelinePreload {
	friend class Shader;
	struct IncludeJob;
	IncludeJob *include_job = nullptr;
	static Ref<Shader> _take_embedded_shader(const Shader *p_shader);
	Ref<Shader> _prepare_embedded_shader(const PackedStringArray &p_description);

	struct Request {
		Variant shader; // External path, embedded shader, native material or NIL for the default.
		RenderingServerTypes::PipelineSurface surface;
	};
	struct Group {
		String name;
		LocalVector<Request> requests;
		Ref<RenderingServerTypes::PipelinePreload> progress;
		// Export coverage stays the same across generations of render settings.
		uint32_t unsupported_materials = 0;
		uint32_t uninspected_scenes = 0;
		uint32_t unavailable_scenes = 0;
		uint32_t issued = 0;
		bool requested = false;
	};

	LocalVector<Group> groups;
	LocalVector<uint32_t> request_order;
	// Pipeline maps belong to ShaderData. Keep the cached resource alive so
	// loading the real material reuses its shader and its pipeline map.
	HashMap<String, Ref<Shader>> shaders;
	HashMap<Variant, Ref<BaseMaterial3D>> materials;
	Dictionary native_inventory;
	LocalVector<Request> native_requests;
	uint32_t native_next = 0;
	void _update_native(RenderingServer *p_rs);
	// Resource paths do not change when pipeline settings are invalidated.
	HashMap<String, Ref<ResourceLoader::LoadToken>> pending_loads;
	uint32_t load_group = 0;
	uint32_t load_request = 0;
	bool _collect_shader(const String &p_path, const Ref<ResourceLoader::LoadToken> &p_token);
	void _update_shader_loads();
	uint32_t group_index = 0;
	uint64_t generation = 0;
	bool preparing = false; // Whether the compilation pool gives the groups their larger share of its threads.
	void _set_preparing(bool p_preparing);

public:
	bool request_group(const String &p_name);
	void update(RenderingServer *p_rs);
	Dictionary get_status(RenderingServer *p_rs) const;
	explicit ScenePipelinePreload(const Dictionary &p_catalog);
	~ScenePipelinePreload();
};

#endif
