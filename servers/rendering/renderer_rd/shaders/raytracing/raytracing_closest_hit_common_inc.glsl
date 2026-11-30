// Common closest_hit utilities shared by all hit groups.
//
// Required includes (before this file):
//   raytracing_inc.glsl, brdf_inc.glsl, raytracing_hit_inc.glsl, raytracing_lights_inc.glsl,
//   raytracing_material_eval_inc.glsl
//
// Required bindings (before this file):
//   tlas, payload, scene_data_block, geometries[], motion_indices[], materials[], motion_transforms[], bindless_textures[],
//   SAMPLER_* (12 material samplers), rt_params, rt_depth_image,
//   DLSS-RR images (ifdef DLSS_RR_ENABLED)

// ============================================================================
// HIT DATA
// ============================================================================

struct HitData {
	vec3 hit_pos;
	vec3 geometry_normal; // World space, flipped for back-face hits of a material with DO_SIDE_CHECK (rt_side_checked_normal()).
	vec3 tangent; // World space.
	vec3 bitangent; // World space.
	vec3 mesh_pos; // Mesh space: the instance transform of a compressed mesh also scales by its AABB.
	vec3 mesh_normal; // Mesh space, not flipped.
	vec2 uv; // Raw UV (no material scale/offset applied).
	vec4 color; // Vertex color (white if not present).
	bool is_front_face;
	uint geometry_idx;
};

/// Fetch vertex attributes and transform to world space.
/// Requires hitAttributeEXT HitAttribs and GeometryBuffer/MaterialBuffer bindings.
HitData compute_hit_data() {
	HitData h;
	h.geometry_idx = gl_InstanceCustomIndexEXT;
	GeometryData geom = geometries[h.geometry_idx];

	// Custom hit groups may reference vertex color in their fragment code, so
	// pull all attributes; default HGs can skip color for perf.
#ifdef RT_CUSTOM_HIT_GROUP
	VertexAttributes attrs = fetch_vertex_attributes(geom, attribs, FETCH_ALL);
#else
	VertexAttributes attrs = fetch_vertex_attributes(geom, attribs, FETCH_UV | FETCH_TBN);
#endif
	h.uv = attrs.uv;
	h.color = attrs.color;

	mat3 model_rotation = mat3(gl_ObjectToWorldEXT);
	mat3 normal_matrix = mat3(
			normalize(model_rotation[0]),
			normalize(model_rotation[1]),
			normalize(model_rotation[2]));

#ifdef ENABLE_INTERSECTION_SHADERS
	if ((geom.flags & FLAG_PROCEDURAL) != 0u) {
		h.uv = hit_attribs.bary_or_uv;
		vec3 obj_normal = normalize(unpackSnorm4x8(hit_attribs.packed_normal).xyz);
		h.mesh_normal = obj_normal;
		vec3 obj_tangent = normalize(unpackSnorm4x8(hit_attribs.packed_tangent).xyz);
		h.geometry_normal = normalize(normal_matrix * obj_normal);
		h.tangent = normalize(normal_matrix * obj_tangent);
		h.bitangent = cross(h.geometry_normal, h.tangent);

		h.is_front_face = (dot(h.geometry_normal, -gl_WorldRayDirectionEXT) > 0.0);
		if (!h.is_front_face) {
			h.geometry_normal = -h.geometry_normal;
		}
	} else
#endif
	{
		// Triangle hit: reuse `attrs` from the top-level fetch (already has
		// UV / TBN from FETCH_UV | FETCH_TBN or FETCH_ALL).
		h.mesh_normal = attrs.normal;
		h.geometry_normal = normalize(normal_matrix * attrs.normal);
		h.tangent = normalize(normal_matrix * attrs.tangent);
		h.bitangent = cross(h.geometry_normal, h.tangent) * attrs.bitangent_sign;

		// FRONT_FACING and the side of the normal as raster has them: a front-culled material, or a mirrored instance,
		// reports the other face, and only a material with DO_SIDE_CHECK turns the normal of its back faces.
		h.is_front_face = rt_triangle_front_facing(geom);
		h.geometry_normal = rt_side_checked_normal(geom, h.geometry_normal, h.is_front_face);
	}

	h.hit_pos = gl_WorldRayOriginEXT + gl_WorldRayDirectionEXT * gl_HitTEXT;
	h.mesh_pos = gl_ObjectRayOriginEXT + gl_ObjectRayDirectionEXT * gl_HitTEXT;
	if ((geom.flags & FLAG_COMPRESSED) != 0u) {
		h.mesh_pos = h.mesh_pos * vec3(geom.aabb_size_x, geom.aabb_size_y, geom.aabb_size_z) + vec3(geom.aabb_pos_x, geom.aabb_pos_y, geom.aabb_pos_z);
	}

	if ((geom.flags & FLAG_DISPLACED) != 0u) {
		// The TBN block holds the rest frame (vertex()'s input); the geometric normal comes from the displaced triangle.
		uint i0, i1, i2;
		get_triangle_indices(geom, i0, i1, i2);
		FloatBuffer vb = FloatBuffer(geom.vertex_address);
		vec3 p0 = vec3(vb.v[i0 * 3u], vb.v[i0 * 3u + 1u], vb.v[i0 * 3u + 2u]);
		vec3 p1 = vec3(vb.v[i1 * 3u], vb.v[i1 * 3u + 1u], vb.v[i1 * 3u + 2u]);
		vec3 p2 = vec3(vb.v[i2 * 3u], vb.v[i2 * 3u + 1u], vb.v[i2 * 3u + 2u]);
		vec3 face_normal = transpose(mat3(gl_WorldToObjectEXT)) * cross(p1 - p0, p2 - p0);
		if (dot(face_normal, face_normal) > 1e-20) {
			face_normal = normalize(face_normal);
			h.geometry_normal = dot(face_normal, gl_WorldRayDirectionEXT) > 0.0 ? -face_normal : face_normal;
		}
	}

	return h;
}

// ============================================================================
// HELPERS
// ============================================================================

vec4 sample_bindless_texture(uint tex_idx, vec2 uv) {
	return texture(sampler2D(bindless_textures[nonuniformEXT(tex_idx)], SAMPLER_LINEAR_WITH_MIPMAPS_REPEAT), uv);
}

/// Sample with point/nearest filtering (for pixel art textures).
vec4 sample_bindless_texture_point(uint tex_idx, vec2 uv) {
	return texture(sampler2D(bindless_textures[nonuniformEXT(tex_idx)], SAMPLER_NEAREST_REPEAT), uv);
}

/// Sample with the appropriate filter based on material flags (bit 2 = point filtering).
vec4 sample_material_texture(uint tex_idx, vec2 uv, uint mat_flags) {
	if ((mat_flags & 4u) != 0u) {
		return sample_bindless_texture_point(tex_idx, uv);
	}
	return sample_bindless_texture(tex_idx, uv);
}

/// With the screen derivatives of the coordinates, for the mip level raster picks.
vec4 sample_material_texture_grad(uint tex_idx, vec2 uv, vec2 uv_ddx, vec2 uv_ddy, uint mat_flags) {
	if ((mat_flags & 4u) != 0u) {
		return sample_bindless_texture_point(tex_idx, uv);
	}
	if ((mat_flags & MAT_FLAG_ANISOTROPIC_FILTER) != 0u) {
		return textureGrad(sampler2D(bindless_textures[nonuniformEXT(tex_idx)], SAMPLER_LINEAR_WITH_MIPMAPS_ANISOTROPIC_REPEAT), uv, uv_ddx, uv_ddy);
	}
	return textureGrad(sampler2D(bindless_textures[nonuniformEXT(tex_idx)], SAMPLER_LINEAR_WITH_MIPMAPS_REPEAT), uv, uv_ddx, uv_ddy);
}

/// BaseMaterial3D's triplanar_texture().
vec4 sample_material_triplanar(uint tex_idx, vec3 weights, vec3 triplanar_pos, vec3 pos_ddx, vec3 pos_ddy, uint mat_flags) {
	vec4 samp = sample_material_texture_grad(tex_idx, triplanar_pos.xy, pos_ddx.xy, pos_ddy.xy, mat_flags) * weights.z;
	samp += sample_material_texture_grad(tex_idx, triplanar_pos.xz, pos_ddx.xz, pos_ddy.xz, mat_flags) * weights.y;
	samp += sample_material_texture_grad(tex_idx, triplanar_pos.zy * vec2(-1.0, 1.0), pos_ddx.zy * vec2(-1.0, 1.0), pos_ddy.zy * vec2(-1.0, 1.0), mat_flags) * weights.x;
	return samp;
}

/// Apply tangent-space normal map to geometry normal.
vec3 apply_normal_map(HitData h, vec3 tangent_space_normal, float normal_map_depth) {
	vec3 mapped = h.tangent * tangent_space_normal.x + h.bitangent * tangent_space_normal.y + h.geometry_normal * tangent_space_normal.z;
	return normalize(mix(h.geometry_normal, mapped, normal_map_depth));
}

// ============================================================================
// DEPTH WRITE (primary ray only)
// ============================================================================

/// The hit's camera-relative position, from the ray (rt_camera_relative()): what its depth and motion are made of.
vec3 hit_camera_relative_position() {
	return rt_camera_relative(gl_WorldRayOriginEXT, gl_WorldRayDirectionEXT, gl_HitTEXT);
}

/// Write NDC depth for primary ray hits (bounce 0, sample 0 only), from the hit's camera-relative position.
void write_primary_hit_depth(vec3 p_camera_relative) {
	if (get_total_bounces(payload.packed_bounces_flags) == 0u && is_sample_zero(payload.packed_bounces_flags)) {
		imageStore(rt_depth_image, ivec2(gl_LaunchIDEXT.xy), vec4(rt_ndc_depth(p_camera_relative)));
		rt_primary_outputs_barrier(); // The raygen reads it back (RT_PRIMARY_OUTPUT).
	}
}

// ============================================================================
// VELOCITY WRITE (primary ray only, MV-gated)
// ============================================================================

#ifdef ENABLE_INTERSECTION_SHADERS
/// Decode the FP16-compressed PREV_POSITION delta from HitAttribs.
vec3 decode_prev_pos_delta() {
	uint dx_low = (hit_attribs.packed_normal >> 24u) & 0xFFu;
	uint dx_high = (hit_attribs.packed_tangent >> 24u) & 0xFFu;
	float delta_x = unpackHalf2x16(dx_low | (dx_high << 8u)).x;
	vec2 delta_yz = unpackHalf2x16(hit_attribs.prev_pos_delta_yz);
	return vec3(delta_x, delta_yz.x, delta_yz.y);
}
#endif

/// Reconstruct previous-frame mat4 from a compact motion transform entry.
mat4 decode_prev_object_to_world(int motion_idx) {
	InstanceMotionData m = motion_transforms[motion_idx];
	return transpose(mat4(
			vec4(m.prev_xform[0], m.prev_xform[1], m.prev_xform[2], m.prev_xform[3]),
			vec4(m.prev_xform[4], m.prev_xform[5], m.prev_xform[6], m.prev_xform[7]),
			vec4(m.prev_xform[8], m.prev_xform[9], m.prev_xform[10], m.prev_xform[11]),
			vec4(0.0, 0.0, 0.0, 1.0)));
}

/// Write motion vectors for primary ray hits (bounce 0, sample 0 only), at the hit's camera-relative position, with the
/// unjittered matrices of raster's motion_vectors_store convention. The point's motion since the previous frame comes from
/// the instance's previous transform (moved), a deformed mesh's previous vertices, a merged MultiMesh's previous instance
/// transforms or a procedural hit's previous position, as raster's motion vectors see them, and is zero, with nothing
/// computed, for geometry that has none of them.
void write_primary_hit_velocity(vec3 p_camera_relative) {
	if (get_total_bounces(payload.packed_bounces_flags) != 0u || !is_sample_zero(payload.packed_bounces_flags)) {
		return;
	}

	uint geom_idx = gl_InstanceCustomIndexEXT;
	int mi = motion_indices[geom_idx];
	GeometryData geom = geometries[geom_idx];
	const bool deformed = (geom.flags & FLAG_DEFORMED) != 0u && (geom.prev_vertex_address_lo | geom.prev_vertex_address_hi) != 0u;

	vec3 motion = vec3(0.0);
	if (mi >= 0 || deformed || geom.multimesh_previous_offset != geom.multimesh_offset || (geom.flags & FLAG_PROCEDURAL) != 0u) {
		// The previous transform where the instance moved, the current one otherwise.
		const mat4x3 prev_object_to_world = (mi >= 0) ? mat4x3(decode_prev_object_to_world(mi)) : gl_ObjectToWorldEXT;
		vec3 obj_pos = rt_camera_relative_to_object(p_camera_relative, gl_ObjectToWorldEXT, gl_WorldToObjectEXT);
		vec3 prev_obj_pos = obj_pos;

#ifdef ENABLE_INTERSECTION_SHADERS
		if ((geom.flags & FLAG_PROCEDURAL) != 0u) {
			prev_obj_pos += decode_prev_pos_delta();
		}
#endif

#ifdef RT_HIT_ATTRIBS_DECLARED
		if (deformed) {
			// The current and the previous point from the vertices, at the same barycentrics: vertices that did not move
			// give exactly no motion.
			uint i0, i1, i2;
			get_triangle_indices(geom, i0, i1, i2);
			const vec3 bary = vec3(1.0 - attribs.x - attribs.y, attribs.x, attribs.y);
			const uint stride_floats = geom.position_stride >> 2;
			obj_pos = interpolate_deformed_position(geom.vertex_address, stride_floats, i0, i1, i2, bary);
			prev_obj_pos = interpolate_deformed_position(packUint2x32(uvec2(geom.prev_vertex_address_lo, geom.prev_vertex_address_hi)), stride_floats, i0, i1, i2, bary);
		} else if (geom.multimesh_previous_offset != geom.multimesh_offset) {
			// A merged MultiMesh whose instances moved, as raster's motion vectors see them.
			uint i0, i1, i2;
			get_triangle_indices(geom, i0, i1, i2);
			prev_obj_pos = multimesh_previous_position(geom, i0, obj_pos);
		}
#endif
		motion = rt_instance_motion(gl_ObjectToWorldEXT, prev_object_to_world, obj_pos, prev_obj_pos);
	}

	imageStore(rt_velocity_image, ivec2(gl_LaunchIDEXT.xy), vec4(rt_motion_vector(p_camera_relative, motion), 0.0, 0.0));
	rt_primary_outputs_barrier(); // The raygen reads it back (RT_PRIMARY_OUTPUT).
}

// ============================================================================
// DEBUG VISUALIZATION
// ============================================================================

#ifdef RT_DEBUG_ENABLED
// Environment.RT_DEBUG_TEXTURE_MIP (RT_VIS_TEXTURE_MIP, drawn by the raygen: debug_texture_mip_view()): the mip level a
// texture of p_size texels and p_levels levels is read at with the gradients p_ddx / p_ddy, as the GLSL specification
// computes it (8.14.1, the isotropic level of detail; rt_query_lod()), without the sampler's mip bias and before an
// anisotropic sampler's own choice. -1 without mipmaps.
float rt_debug_mip_level(ivec2 p_size, int p_levels, vec2 p_ddx, vec2 p_ddy) {
	if (p_levels <= 1) {
		return -1.0;
	}
	const vec2 dx = p_ddx * vec2(p_size);
	const vec2 dy = p_ddy * vec2(p_size);
	const float rho2 = max(dot(dx, dx), dot(dy, dy));
	return clamp(rho2 > 0.0 ? 0.5 * log2(rho2) : 0.0, 0.0, float(p_levels - 1));
}

#ifdef RT_CUSTOM_HIT_GROUP
// A custom shader's level: that of the first texture with mipmaps its fragment code reads. Its texture() calls are
// textureGrad() calls (scene_shader_raytracing.cpp), which a macro in the closest hit stage passes through
// rt_debug_record_mip() as raytracing_omm_bake.glsl measures its footprint: the x gradient goes through unchanged.
// Overloads by the size's and the gradients' types: 2D, 2D array (its layers ignored); 3D and cube textures are not shown.
float rt_debug_texture_mip = -1.0;
vec2 rt_debug_record_mip(ivec2 p_size, int p_levels, vec2 p_dx, vec2 p_dy) {
	if (rt_debug_texture_mip < 0.0) {
		rt_debug_texture_mip = rt_debug_mip_level(p_size, p_levels, p_dx, p_dy);
	}
	return p_dx;
}
vec2 rt_debug_record_mip(ivec3 p_size, int p_levels, vec2 p_dx, vec2 p_dy) {
	return rt_debug_record_mip(p_size.xy, p_levels, p_dx, p_dy);
}
vec3 rt_debug_record_mip(ivec3 p_size, int p_levels, vec3 p_dx, vec3 p_dy) {
	return p_dx;
}
vec3 rt_debug_record_mip(ivec2 p_size, int p_levels, vec3 p_dx, vec3 p_dy) {
	return p_dx;
}
#endif

// Environment.RT_DEBUG_DYNAMIC_GEOMETRY (NVIDIA's view, 49a825dc52 raytracing_closest_hit_common_inc.glsl:383-411): the
// instance's recent BLAS work, RTDynamicGeometryDebug::pack() in its geometry record (multimesh_pad0). Must match
// RTDynamicGeometryDebug.
#define RT_VIS_DYNAMIC_GEOMETRY 29
#define RT_DYNAMIC_GEOMETRY_CATEGORY_MAX 7u
#define RT_DYNAMIC_GEOMETRY_CATEGORY_MASK 15u
#define RT_DYNAMIC_GEOMETRY_REST_SHIFT 4u
#define RT_DYNAMIC_GEOMETRY_AGE_SHIFT 8u
#define RT_DYNAMIC_GEOMETRY_FADE_FRAMES 60.0

// Indexed by RTDynamicGeometryDebug::Category: static, moved, refit, build, captured refit, captured build, built idle,
// captured built idle.
const vec3 RT_DYNAMIC_GEOMETRY_COLORS[8] = vec3[](vec3(0.0), vec3(0.0, 1.0, 0.0), vec3(1.0, 1.0, 0.0), vec3(1.0, 0.0, 0.0), vec3(0.05, 0.15, 1.0), vec3(1.0, 0.0, 1.0),
		vec3(0.25, 0.015, 0.015), vec3(0.22, 0.015, 0.22));
const float RT_DYNAMIC_GEOMETRY_STRENGTH[8] = float[](0.0, 0.4, 1.0, 1.0, 1.0, 1.0, 1.0, 1.0);

// The color of the category packed at p_shift, over p_base.
vec3 debug_dynamic_geometry_tint(uint p_state, uint p_shift, vec3 p_base, float p_recency) {
	const uint category = min((p_state >> p_shift) & RT_DYNAMIC_GEOMETRY_CATEGORY_MASK, RT_DYNAMIC_GEOMETRY_CATEGORY_MAX);
	return mix(p_base, RT_DYNAMIC_GEOMETRY_COLORS[category], RT_DYNAMIC_GEOMETRY_STRENGTH[category] * p_recency);
}

// The category's color over the rest category's, itself over dim grayscale shading. This frame's work (age 0) is opaque;
// earlier work starts well below that and fades out over RT_DYNAMIC_GEOMETRY_FADE_FRAMES.
vec3 debug_dynamic_geometry(uint p_state, vec3 p_albedo, float p_NdotV) {
	const uint age = p_state >> RT_DYNAMIC_GEOMETRY_AGE_SHIFT;
	const vec3 gray = vec3((0.02 + 0.13 * luminance(p_albedo)) * (0.3 + 0.7 * p_NdotV));
	const vec3 rest = debug_dynamic_geometry_tint(p_state, RT_DYNAMIC_GEOMETRY_REST_SHIFT, gray, 1.0);
	const float recency = age == 0u ? 1.0 : mix(0.6, 0.1, float(age) / RT_DYNAMIC_GEOMETRY_FADE_FRAMES);
	return debug_dynamic_geometry_tint(p_state, 0u, rest, recency);
}

void debug_visualize(
		int vis_mode,
		vec3 geometry_normal,
		vec3 final_normal,
		vec3 tangent_space_normal,
		vec3 world_tangent,
		vec3 world_bitangent,
		vec2 uv,
		vec3 albedo,
		vec3 orm,
		float metalness,
		float roughness,
		float specular,
		vec3 emissive,
		vec3 V,
		float NdotV) {
	// The views that trace a second ray (1, 13) are the raygen's (debug_reflection_view()). The random sequence is the
	// one the raygen starts sample 0 with, which the primary hit's shading used.
	PathState ps;
	ps.radiance = vec3(0.0);
	ps.rng_state = init_rng(gl_LaunchIDEXT.xy, uint(get_rt_param(RT_PARAM_FRAME_INDEX)), 0u);

	if (vis_mode == 2) {
		ps.radiance = geometry_normal * 0.5 + 0.5;
	} else if (vis_mode == 3) {
		ps.radiance = final_normal * 0.5 + 0.5;
	} else if (vis_mode == 4) {
		ps.radiance = tangent_space_normal * 0.5 + 0.5;
	} else if (vis_mode == 5) {
		ps.radiance = world_tangent * 0.5 + 0.5;
	} else if (vis_mode == 6) {
		ps.radiance = world_bitangent * 0.5 + 0.5;
	} else if (vis_mode == 7) {
		ps.radiance = vec3(fract(uv), 0.0);
	} else if (vis_mode == 8) {
		ps.radiance = albedo;
	} else if (vis_mode == 9) {
		ps.radiance = orm;
	} else if (vis_mode == 10) {
		ps.radiance = DLSSRR_computeDiffuseAlbedo(albedo, metalness);
	} else if (vis_mode == 11) {
		ps.radiance = DLSSRR_computeSpecularAlbedo(albedo, metalness, specular_to_f0(specular), roughness, NdotV);
	} else if (vis_mode == 12) {
		ps.radiance = (final_normal * 0.5 + 0.5) * (1.0 - roughness * 0.5);
	} else if (vis_mode == 14) {
		ps.radiance = vec3(metalness);
	} else if (vis_mode == 15) {
		ps.radiance = vec3(roughness);
	} else if (vis_mode == 16) {
		mat3 world_to_view = mat3(scene_data_block.data.inv_view_matrix);
		ps.radiance = normalize(world_to_view * final_normal) * 0.5 + 0.5;
	} else if (vis_mode == 17) {
		vec3 diffuse_albedo = DLSSRR_computeDiffuseAlbedo(albedo, metalness);
		vec3 specular_albedo = DLSSRR_computeSpecularAlbedo(albedo, metalness, specular_to_f0(specular), roughness, NdotV);
		ps.radiance = mix(diffuse_albedo, specular_albedo, metalness);
	} else if (vis_mode == 18) {
		ps.radiance = baseColorToSpecularF0(albedo, metalness, specular_to_f0(specular));
	} else if (vis_mode == 19) {
		bool is_front_face = rt_triangle_front_facing(geometries[gl_InstanceCustomIndexEXT]);
		ps.radiance = is_front_face ? vec3(0.0, 1.0, 0.0) : vec3(1.0, 0.0, 0.0);
	} else if (vis_mode == 20) {
		float depth_range = scene_data_block.data.z_far - scene_data_block.data.z_near;
		float d = clamp(gl_HitTEXT / depth_range, 0.0, 1.0);
		ps.radiance = vec3(d);
	} else if (vis_mode == 21) {
		ps.radiance = emissive;
	} else if (vis_mode == RT_VIS_DYNAMIC_GEOMETRY) {
		ps.radiance = debug_dynamic_geometry(geometries[gl_InstanceCustomIndexEXT].multimesh_pad0, albedo, NdotV);
	} else if (vis_mode == 22) {
		// Environment.RT_DEBUG_BRDF_REJECTION: what shade_and_bounce() does with this hit's shading normal and with one
		// sample of each lobe, drawn from it as the shading draws them (consistentShadingNormal(), the same random pair):
		//   green  = the material's normal is used as it is and both lobes' directions leave the surface;
		//   blue   = the normal was turned toward the geometry (its reflection of V went below the surface) and both
		//            lobes' directions leave the surface;
		//   yellow = one lobe's direction falls below the surface (that lobe's path would end there);
		//   red    = both lobes' directions fall below the surface.
		MaterialProperties dbg_mat;
		dbg_mat.baseColor = albedo;
		dbg_mat.metalness = metalness;
		dbg_mat.roughness = roughness;
		dbg_mat.dielectricF0 = specular_to_f0(specular);
		dbg_mat.emissive = vec3(0.0);
		dbg_mat.transmissivness = 0.0;
		dbg_mat.opacity = 1.0;
#ifdef RT_RASTER_BRDF
		// Which directions are rejected does not depend on the modes.
		dbg_mat.diffuseMode = GODOT_DIFFUSE_LAMBERT;
		dbg_mat.specularMode = GODOT_SPECULAR_SCHLICK_GGX;
#endif

		vec3 dbg_dir;
		vec3 dbg_weight;
		vec2 u_spec_rng = rand2(ps.rng_state);
		vec2 u_diff_rng = rand2(ps.rng_state);

		const vec3 N_consistent = consistentShadingNormal(final_normal, geometry_normal, V);
		// The Fresnel pair changes only the diffuse weight, not whether the direction is valid: the same pair.
		const bool spec_ok = evalIndirectCombinedBRDF(u_spec_rng, u_spec_rng, N_consistent, geometry_normal, V, dbg_mat, SPECULAR_TYPE, dbg_dir, dbg_weight, vec4(0.0));
		const bool diff_ok = evalIndirectCombinedBRDF(u_diff_rng, u_diff_rng, N_consistent, geometry_normal, V, dbg_mat, DIFFUSE_TYPE, dbg_dir, dbg_weight, vec4(0.0));

		if (spec_ok && diff_ok) {
			ps.radiance = N_consistent == final_normal ? vec3(0.0, 1.0, 0.0) : vec3(0.0, 0.4, 1.0);
		} else if (spec_ok || diff_ok) {
			ps.radiance = vec3(1.0, 1.0, 0.0);
		} else {
			ps.radiance = vec3(1.0, 0.0, 0.0);
		}
	}

	payload.hit_t = gl_HitTEXT;
	payload_write_light(payload, ps.radiance, HIT_FLAG_DEBUG);
}
#endif // RT_DEBUG_ENABLED

// ============================================================================
// SPAWN OFFSET (self-intersection avoidance)
// ============================================================================
// NVIDIA's method: van Antwerpen, "Solving Self-Intersection Artifacts in DirectX Raytracing", NVIDIA Technical Blog,
// 2023, and its sample github.com/NVIDIA/self-intersection-avoidance, SelfIntersectionAvoidance.glsl (safeSpawnOffset()),
// whose computation this follows:
//   SPDX-FileCopyrightText: Copyright (c) 2023 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
//   SPDX-License-Identifier: BSD-3-Clause
//   Redistribution and use in source and binary forms, with or without modification, are permitted provided that the
//   following conditions are met: 1. Redistributions of source code must retain the above copyright notice, this list of
//   conditions and the following disclaimer. 2. Redistributions in binary form must reproduce the above copyright notice,
//   this list of conditions and the following disclaimer in the documentation and/or other materials provided with the
//   distribution. 3. Neither the name of the copyright holder nor the names of its contributors may be used to endorse
//   or promote products derived from this software without specific prior written permission.
//   THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS" AND ANY EXPRESS OR IMPLIED WARRANTIES,
//   INCLUDING, BUT NOT LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE
//   DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT HOLDER OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL,
//   SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR
//   SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY,
//   WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
//   OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
//
// The hit is rebuilt from its triangle's vertices as the BLAS has them and its barycentrics, in object space (the base
// vertex added last), then in world space (the translation added last), and the error of that position is bounded:
// reconstruction and intersection in object space (c0, c1, the triangle's extent), the object-to-world transform (c1, c2)
// and the world-to-object transform the traversal applied to the ray (c2). The bound, along the triangle's normal, is
// what a ray must start off the surface: about 1 mm per 4 km from the world origin (the blog), against 256 ulps of each
// coordinate with Ray Tracing Gems' method (25 cm at 8-16 km).
//
// The shading is in the raygen, which has the ray but not the triangle, and starts from origin + hit_t * direction
// (rt_hit_point(), the same floats in both stages). So the offset returned also covers how far that point lies from the
// rebuilt one along the normal (measured here), one ulp of it for the rounding of the spawn point itself, and it is
// measured along the payload's geometry normal, which the raygen offsets along. 8 bits of the payload
// (rt_spawn_offset_encode()).

/// The spawn offset of this hit, along p_normal (the payload's geometry normal, which may be a smooth normal).
float hit_spawn_offset(vec3 p_normal) {
	const float c0 = 5.9604644775390625E-8;
	const float c1 = 1.788139769587360206060111522674560546875E-7;
	const float c2 = 1.19209317972490680404007434844970703125E-7;
	const mat4x3 o2w = gl_ObjectToWorldEXT;
	const mat4x3 w2o = gl_WorldToObjectEXT;
	precise vec3 obj_position;
	vec3 obj_normal;
	vec3 obj_err;
#ifdef ENABLE_INTERSECTION_SHADERS
	if ((geometries[gl_InstanceCustomIndexEXT].flags & FLAG_PROCEDURAL) != 0u) {
		// No triangle: the point the intersection shader reported, whose error its own code decides. Ray Tracing Gems'
		// 256 ulps, in object space, where that code computed it.
		obj_position = gl_ObjectRayOriginEXT + gl_ObjectRayDirectionEXT * gl_HitTEXT;
		obj_normal = transpose(mat3(o2w)) * p_normal; // So that the world normal below is p_normal.
		obj_err = (256.0 * c2) * abs(obj_position) + c1;
	} else
#endif
	{
		const GeometryData geom = geometries[gl_InstanceCustomIndexEXT];
		uint i0, i1, i2;
		get_triangle_indices(geom, i0, i1, i2);
		const vec3 v0 = fetch_blas_position(geom, i0);
		const vec3 v1 = fetch_blas_position(geom, i1);
		const vec3 v2 = fetch_blas_position(geom, i2);
		precise vec3 edge1 = v1 - v0;
		precise vec3 edge2 = v2 - v0;
		// Interpolate with the barycentrics, the base vertex added last.
		obj_position = v0 + fma(vec3(attribs.x), edge1, vec3(attribs.y) * edge2);
		obj_normal = cross(edge1, edge2);
		const vec3 extent3 = abs(edge1) + abs(edge2) + abs(edge1 - edge2);
		const float extent = max(max(extent3.x, extent3.y), extent3.z);
		// Object space error of the reconstruction and the intersection.
		obj_err = fma(vec3(c0), abs(v0), vec3(c1 * extent));
	}
	// To world space, the translation added last.
	precise vec3 wld_position;
	wld_position.x = o2w[3][0] + fma(o2w[0][0], obj_position.x, fma(o2w[1][0], obj_position.y, o2w[2][0] * obj_position.z));
	wld_position.y = o2w[3][1] + fma(o2w[0][1], obj_position.x, fma(o2w[1][1], obj_position.y, o2w[2][1] * obj_position.z));
	wld_position.z = o2w[3][2] + fma(o2w[0][2], obj_position.x, fma(o2w[1][2], obj_position.y, o2w[2][2] * obj_position.z));
	// The normal by the inverse transpose, normalized here: its inverse length scales the object space bound.
	vec3 wld_normal = transpose(mat3(w2o)) * obj_normal;
	const float wld_scale = inversesqrt(dot(wld_normal, wld_normal));
	wld_normal *= wld_scale;
	// World space error of the object-to-world transform.
	const mat4x3 abs_o2w = mat4x3(abs(o2w[0]), abs(o2w[1]), abs(o2w[2]), abs(o2w[3]));
	const vec3 wld_err = fma(vec3(c1), mat3(abs_o2w) * abs(obj_position), c2 * abs(o2w[3]));
	// Object space error of the world-to-object transform of the ray during traversal.
	const mat4x3 abs_w2o = mat4x3(abs(w2o[0]), abs(w2o[1]), abs(w2o[2]), abs(w2o[3]));
	obj_err = fma(vec3(c2), abs_w2o * vec4(abs(wld_position), 1.0), obj_err);
	float wld_offset = fma(wld_scale, dot(obj_err, abs(obj_normal)), dot(wld_err, abs(wld_normal)));

	// The raygen's point: its distance to the rebuilt point along the normal, and one ulp for the spawn point's rounding.
	const vec3 ray_point = rt_hit_point(gl_WorldRayOriginEXT, gl_WorldRayDirectionEXT, gl_HitTEXT);
	wld_offset += abs(dot(ray_point - wld_position, wld_normal)) + c2 * dot(abs(ray_point), abs(wld_normal));
	// Along the payload's normal: as far again as it leans from the triangle's (at most 4 times, past 75 degrees).
	const float along = wld_offset / max(abs(dot(p_normal, wld_normal)), 0.25);
	if (along >= 0.0 && along < 16.0) {
		return along;
	}
	// A degenerate triangle (no normal): 256 ulps of the point, as Ray Tracing Gems' method offset every hit.
	return (256.0 * c2) * dot(abs(ray_point), abs(p_normal)) + c1;
}

// ============================================================================
// THE HIT'S MATERIAL, FOR THE RAYGEN
// ============================================================================

/// The material evaluated at the hit, which the raygen shades (raytracing_shade_inc.glsl).
void hit_pack(HitData h, MaterialResult m) {
	payload.hit_t = gl_HitTEXT;
#ifdef RT_RAY_CONES
	{
		// What the surface's curvature adds to the cone the raygen reflects here (path_cone_bounce()).
		const GeometryData geom = geometries[h.geometry_idx];
		uint i0, i1, i2;
		get_triangle_indices(geom, i0, i1, i2);
		rt_payload_cone_curvature = rt_cone_curvature_pack(hit_cone_curvature_spread(geom, i0, i1, i2, vec3(1.0 - attribs.x - attribs.y, attribs.x, attribs.y)));
	}
#endif
	payload_write_material(payload, h.geometry_normal, m.normal, m.albedo, m.roughness, m.metalness, m.specular, m.emissive, m.backlight, m.ao, m.ao_light_affect,
			h.geometry_idx, (m.unshaded ? HIT_FLAG_UNSHADED : 0u) | (m.specular_disabled ? HIT_FLAG_SPECULAR_DISABLED : 0u), hit_spawn_offset(h.geometry_normal));
#ifdef RT_TRANSPARENCY_PEELING
	if (is_front_layer_ray(payload.packed_bounces_flags)) {
		payload_write_peel_alpha(payload, m.ao, m.ao_light_affect, m.alpha);
	}
#endif
}

