// The motion of a hit point since the previous frame, for the motion vectors (rt_motion_vector(), raytracing_common_inc.glsl).
//
// Two stages compute it, from the same hit data, never through an image that one writes and the other reads back:
//   - the ray generation shader, from the hit object of a ray it traced with SER (hitObjectGetObjectToWorldEXT,
//     hitObjectGetWorldToObjectEXT, hitObjectGetPrimitiveIndexEXT, hitObjectGetAttributesEXT; HLSL SER proposal 0027,
//     HitObject::GetObjectToWorld3x4 / GetWorldToObject3x4 / GetAttributes);
//   - without SER, and with SER for the hits that need vertex data under RD::DriverWorkarounds::ser_motion_rays (Intel
//     D3D12, rt_motion_reads_vertices()), the shadow ray type's closest hit (RT_SHADOW_HIT_GROUP) of a motion ray, from
//     its built-ins, returned in the payload (payload_write_hit_motion()); a procedural slot's is its own closest hit.
// The camera ray's closest hit used to write the velocity image, which the raygen read back across TraceRay
// (PT-PRIMARY-OUTPUTS-RAYGEN-FIXES).
//
// Required includes: raytracing_common_inc.glsl, raytracing_hit_inc.glsl. Required bindings: geometries[], motion_indices[],
// motion_transforms[].

/// The previous frame's object-to-world transform of an instance that moved, from its motion record.
mat4 decode_prev_object_to_world(int motion_idx) {
	InstanceMotionData m = motion_transforms[motion_idx];
	return transpose(mat4(
			vec4(m.prev_xform[0], m.prev_xform[1], m.prev_xform[2], m.prev_xform[3]),
			vec4(m.prev_xform[4], m.prev_xform[5], m.prev_xform[6], m.prev_xform[7]),
			vec4(m.prev_xform[8], m.prev_xform[9], m.prev_xform[10], m.prev_xform[11]),
			vec4(0.0, 0.0, 0.0, 1.0)));
}

/// The FP16-compressed PREV_POSITION delta a procedural hit reports in its attributes (HitAttribs, raytracing_common_inc.glsl):
/// x in the high bytes of the packed normal (low byte) and tangent (high byte), y and z as a half pair.
vec3 rt_procedural_prev_delta(uint p_packed_normal, uint p_packed_tangent, uint p_prev_pos_delta_yz) {
	const uint dx_low = (p_packed_normal >> 24u) & 0xFFu;
	const uint dx_high = (p_packed_tangent >> 24u) & 0xFFu;
	const float delta_x = unpackHalf2x16(dx_low | (dx_high << 8u)).x;
	const vec2 delta_yz = unpackHalf2x16(p_prev_pos_delta_yz);
	return vec3(delta_x, delta_yz.x, delta_yz.y);
}

/// Whether the points of geometry p_geometry_idx may have moved since the previous frame: its instance moved, its mesh is
/// deformed (it has previous vertices), it is a merged MultiMesh whose instances moved, or it is procedural (its
/// intersection shader reports the previous position). Everything else is still, with nothing computed.
bool rt_geometry_has_motion(uint p_geometry_idx) {
	const GeometryData geom = geometries[p_geometry_idx];
	const bool deformed = (geom.flags & FLAG_DEFORMED) != 0u && (geom.prev_vertex_address_lo | geom.prev_vertex_address_hi) != 0u;
	return motion_indices[p_geometry_idx] >= 0 || deformed || geom.multimesh_previous_offset != geom.multimesh_offset || (geom.flags & FLAG_PROCEDURAL) != 0u;
}

/// Whether the motion of geometry p_geom's points needs its vertex data (rt_point_motion()): a deformed mesh's previous
/// vertices, or a merged MultiMesh's previous instance transforms (found through its index data).
bool rt_motion_reads_vertices(in GeometryData p_geom) {
	const bool deformed = (p_geom.flags & FLAG_DEFORMED) != 0u && (p_geom.prev_vertex_address_lo | p_geom.prev_vertex_address_hi) != 0u;
	return deformed || p_geom.multimesh_previous_offset != p_geom.multimesh_offset;
}

/// The motion (previous world position minus current, rt_instance_motion()) of the point at camera-relative position p_pos
/// on triangle p_primitive of geometry p_geometry_idx, at barycentrics p_barycentrics (the hit attributes), whose instance
/// transforms are p_object_to_world / p_world_to_object. p_procedural_delta: the previous position's offset a procedural
/// hit reports (its intersection shader's PREV_POSITION), 0 for a triangle. As raster's motion vectors see it:
///   - the instance's previous transform where it moved;
///   - a deformed mesh's previous vertices, at the same barycentrics (vertices that did not move give exactly no motion);
///   - a merged MultiMesh's previous instance transforms.
vec3 rt_point_motion(uint p_geometry_idx, uint p_primitive, vec2 p_barycentrics, mat4x3 p_object_to_world, mat4x3 p_world_to_object, vec3 p_pos, vec3 p_procedural_delta) {
	const GeometryData geom = geometries[p_geometry_idx];
	const int mi = motion_indices[p_geometry_idx];
	const bool deformed = (geom.flags & FLAG_DEFORMED) != 0u && (geom.prev_vertex_address_lo | geom.prev_vertex_address_hi) != 0u;
	if (mi < 0 && !deformed && geom.multimesh_previous_offset == geom.multimesh_offset && (geom.flags & FLAG_PROCEDURAL) == 0u) {
		return vec3(0.0);
	}
	// The previous transform where the instance moved, the current one otherwise.
	const mat4x3 prev_object_to_world = (mi >= 0) ? mat4x3(decode_prev_object_to_world(mi)) : p_object_to_world;
	vec3 obj_pos = rt_camera_relative_to_object(p_pos, p_object_to_world, p_world_to_object);
	// The point's motion in object space (previous position minus current).
	vec3 obj_motion = vec3(0.0);
	if ((geom.flags & FLAG_PROCEDURAL) != 0u) {
		obj_motion = p_procedural_delta;
	}
#ifndef RT_SER_MOTION_RAYS
	// A ray generation stage with RT_SER_MOTION_RAYS (Intel D3D12) calls this for rigid motion only and holds no vertex
	// read (rt_hit_object_motion()); the closest hits never have the define.
	if (deformed) {
		uint i0, i1, i2;
		get_triangle_indices_ex(geom, p_primitive, i0, i1, i2);
		const vec3 bary = vec3(1.0 - p_barycentrics.x - p_barycentrics.y, p_barycentrics.x, p_barycentrics.y);
		const uint stride_floats = geom.position_stride >> 2;
		obj_pos = interpolate_deformed_position(geom.vertex_address, stride_floats, i0, i1, i2, bary);
		// A triangle that comes back, one of its vertices removed by vertex() until now, has no previous position: only its
		// instance and the camera move it.
		const uint64_t prev_address = packUint2x32(uvec2(geom.prev_vertex_address_lo, geom.prev_vertex_address_hi));
		if (deformed_triangle_has_positions(prev_address, stride_floats, i0, i1, i2)) {
			precise vec3 vertex_motion = interpolate_deformed_position(prev_address, stride_floats, i0, i1, i2, bary) - obj_pos;
			obj_motion = vertex_motion;
		}
	} else if (geom.multimesh_previous_offset != geom.multimesh_offset) {
		uint i0, i1, i2;
		get_triangle_indices_ex(geom, p_primitive, i0, i1, i2);
		obj_motion = multimesh_motion(geom, i0, obj_pos);
	}
#endif
	return rt_instance_motion(p_object_to_world, prev_object_to_world, obj_pos, obj_motion);
}
