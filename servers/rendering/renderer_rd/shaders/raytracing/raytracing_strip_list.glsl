#[compute]

#version 450

#VERSION_DEFINES

#extension GL_EXT_buffer_reference : require
#extension GL_ARB_gpu_shader_int64 : require

layout(local_size_x = 64, local_size_y = 1, local_size_z = 1) in;

// The triangles of an indexed triangle strip as a triangle list, as MeshStorage::_mesh_surface_strip_to_list() makes it, for a
// strip whose indices the game may write on the GPU (RenderRaytracing::_update_gpu_written_strip()). Both have the
// surface's index format; with 16 bits, a thread writes two indices.

layout(buffer_reference, std430) readonly buffer StripBuf {
	uint v[];
};

// Bound so that the render graph orders the game's writes before this pass; read through its address, as the last index of
// an odd count is in a word the buffer only holds half of.
layout(set = 0, binding = 0, std430) restrict readonly buffer Strip {
	uint v[];
}
strip;

layout(set = 0, binding = 1, std430) restrict writeonly buffer List {
	uint v[];
}
list;

layout(push_constant, std430) uniform Params {
	uint strip_lo;
	uint strip_hi;
	uint word_count; // Of the list.
	uint is_16bit;
	uint never; // Always 0: keeps the strip's binding statically used.
	uint pad[3];
}
params;

uint list_index(uint p_position) {
	uint triangle = p_position / 3u;
	uint corner = p_position % 3u;
	if ((triangle & 1u) != 0u && corner > 0u) {
		corner = 3u - corner; // An odd triangle is (i, i + 2, i + 1).
	}
	uint at = triangle + corner;
	StripBuf src = StripBuf(packUint2x32(uvec2(params.strip_lo, params.strip_hi)));
	if (params.is_16bit != 0u) {
		uint word = src.v[at >> 1u];
		return (at & 1u) != 0u ? (word >> 16u) : (word & 0xFFFFu);
	}
	return src.v[at];
}

void main() {
	// _rt_dispatch_linear(): the groups beyond the device's X limit go on Y.
	uint i = gl_GlobalInvocationID.x + gl_GlobalInvocationID.y * gl_NumWorkGroups.x * gl_WorkGroupSize.x;
	if (i >= params.word_count) {
		return;
	}
	if (params.never != 0u) {
		list.v[0] = strip.v[0];
	}
	list.v[i] = params.is_16bit != 0u ? (list_index(i * 2u) | (list_index(i * 2u + 1u) << 16u)) : list_index(i);
}
