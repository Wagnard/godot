/**************************************************************************/
/*  rendering_device_driver_d3d12.cpp                                     */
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

#include "rendering_device_driver_d3d12.h"

#include "core/config/engine.h"
#include "core/config/project_settings.h"
#include "core/object/worker_thread_pool.h"
#include "core/os/os.h"
#include "drivers/aftermath/aftermath.h"
#include "drivers/aftermath/aftermath_context.h"
#include "drivers/d3d12/d3d12_hooks.h"
#include "drivers/d3d12/fsr_frame_generation_d3d12.h"
#include "drivers/d3d12/rendering_context_driver_d3d12.h"
#include "drivers/streamline/streamline.h"
#include "servers/rendering/rendering_compilation_pool.h"

#include <drivers/d3d12/godot_d3d12ma.h>
#include <drivers/d3d12/godot_nir.h>
#include <dxgi1_6.h>

#if !defined(_MSC_VER)
#include <thirdparty/directx_headers/include/dxguids/dxguids.h>

#include <guiddef.h>
#endif

using Microsoft::WRL::ComPtr;

// Mesa may define this.
#ifdef UNUSED
#undef UNUSED
#endif

#include "drivers/d3d12/d3d12_pix_markers.h"

#ifdef PIX_ENABLED
#if defined(__GNUC__)
#define _MSC_VER 1800
#endif
#define USE_PIX
#include <WinPixEventRuntime/pix3.h>
#if defined(__GNUC__)
#undef _MSC_VER
#endif
#endif

// Runs constant sanity checks on the structure of the descriptor heap pools to catch implementation errors.
#define D3D12_DESCRIPTOR_HEAP_VERIFICATION 0

// Tracks additional information and prints information about the allocation of descriptor heaps.
#define D3D12_DESCRIPTOR_HEAP_VERBOSE 0

static const D3D12_RANGE VOID_RANGE = {};

// "If you use CopyTextureRegion with a depth-stencil buffer or a multisampled resource, you must copy the entire
// subresource rectangle ... pass 0 to the DstX, DstY, and DstZ parameters and NULL to the pSrcBox parameter"
// (ID3D12GraphicsCommandList::CopyTextureRegion, Remarks).
static bool _copy_needs_whole_subresource(const CD3DX12_RESOURCE_DESC &p_desc) {
	return (p_desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) || p_desc.SampleDesc.Count > 1;
}

static bool _copy_box_is_whole_subresource(const CD3DX12_RESOURCE_DESC &p_desc, uint32_t p_mipmap, uint32_t p_x, uint32_t p_y, uint32_t p_z, uint32_t p_width, uint32_t p_height, uint32_t p_depth) {
	const uint64_t width = MAX(p_desc.Width >> p_mipmap, 1ull);
	const uint32_t height = MAX(p_desc.Height >> p_mipmap, 1u);
	const uint32_t depth = p_desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D ? MAX((uint32_t)p_desc.DepthOrArraySize >> p_mipmap, 1u) : 1u;
	return p_x == 0 && p_y == 0 && p_z == 0 && p_width == width && p_height == height && p_depth == depth;
}

// The reinterpreting copies CopyTextureRegion makes between type groups, by family: "Format Conversion using Direct3D
// 10.1" (Block Compression (Direct3D 10)), a table of 32, 64 and 128-bit uncompressed formats and their compressed
// counterparts. Same family is a plain copy.
static bool _copy_reinterprets_formats(DXGI_FORMAT p_family, DXGI_FORMAT p_other_family) {
	switch (p_family) {
		case DXGI_FORMAT_R32_TYPELESS:
			return p_other_family == DXGI_FORMAT_R9G9B9E5_SHAREDEXP;
		case DXGI_FORMAT_R16G16B16A16_TYPELESS:
		case DXGI_FORMAT_R32G32_TYPELESS:
			return p_other_family == DXGI_FORMAT_BC1_TYPELESS || p_other_family == DXGI_FORMAT_BC4_TYPELESS;
		case DXGI_FORMAT_R32G32B32A32_TYPELESS:
			return p_other_family == DXGI_FORMAT_BC2_TYPELESS || p_other_family == DXGI_FORMAT_BC3_TYPELESS || p_other_family == DXGI_FORMAT_BC5_TYPELESS;
		default:
			return false;
	}
}

static bool _dxgi_format_is_integer(DXGI_FORMAT p_format) {
	switch (p_format) {
		case DXGI_FORMAT_R32G32B32A32_UINT:
		case DXGI_FORMAT_R32G32B32A32_SINT:
		case DXGI_FORMAT_R32G32B32_UINT:
		case DXGI_FORMAT_R32G32B32_SINT:
		case DXGI_FORMAT_R16G16B16A16_UINT:
		case DXGI_FORMAT_R16G16B16A16_SINT:
		case DXGI_FORMAT_R32G32_UINT:
		case DXGI_FORMAT_R32G32_SINT:
		case DXGI_FORMAT_R10G10B10A2_UINT:
		case DXGI_FORMAT_R8G8B8A8_UINT:
		case DXGI_FORMAT_R8G8B8A8_SINT:
		case DXGI_FORMAT_R16G16_UINT:
		case DXGI_FORMAT_R16G16_SINT:
		case DXGI_FORMAT_R32_UINT:
		case DXGI_FORMAT_R32_SINT:
		case DXGI_FORMAT_R8G8_UINT:
		case DXGI_FORMAT_R8G8_SINT:
		case DXGI_FORMAT_R16_UINT:
		case DXGI_FORMAT_R16_SINT:
		case DXGI_FORMAT_R8_UINT:
		case DXGI_FORMAT_R8_SINT:
			return true;
		default:
			return false;
	}
}

static const uint32_t MAX_DYNAMIC_BUFFERS = 8u; // Minimum guaranteed by Vulkan.

/*****************/
/**** GENERIC ****/
/*****************/

// NOTE: RD's packed format names are reversed in relation to DXGI's; e.g.:.
// - DATA_FORMAT_A8B8G8R8_UNORM_PACK32 -> DXGI_FORMAT_R8G8B8A8_UNORM (packed; note ABGR vs. RGBA).
// - DATA_FORMAT_B8G8R8A8_UNORM -> DXGI_FORMAT_B8G8R8A8_UNORM (not packed; note BGRA order matches).
// TODO: Add YUV formats properly, which would require better support for planes in the RD API.

const RenderingDeviceDriverD3D12::D3D12Format RenderingDeviceDriverD3D12::RD_TO_D3D12_FORMAT[RDD::DATA_FORMAT_MAX] = {
	/* DATA_FORMAT_R4G4_UNORM_PACK8 */ {},
	// DXGI_FORMAT_B4G4R4A4_UNORM keeps its components from the lowest bits up: B 0-3, G 4-7, R 8-11, A 12-15. Vulkan's
	// R4G4B4A4_UNORM_PACK16 has R 12-15, G 8-11, B 4-7, A 0-3, and B4G4R4A4_UNORM_PACK16 has B 12-15, G 8-11, R 4-7, A 0-3.
	/* DATA_FORMAT_R4G4B4A4_UNORM_PACK16 */ { DXGI_FORMAT_B4G4R4A4_UNORM, DXGI_FORMAT_B4G4R4A4_UNORM, D3D12_ENCODE_SHADER_4_COMPONENT_MAPPING(3, 0, 1, 2) },
	/* DATA_FORMAT_B4G4R4A4_UNORM_PACK16 */ { DXGI_FORMAT_B4G4R4A4_UNORM, DXGI_FORMAT_B4G4R4A4_UNORM, D3D12_ENCODE_SHADER_4_COMPONENT_MAPPING(1, 0, 3, 2) },
	/* DATA_FORMAT_R5G6B5_UNORM_PACK16 */ { DXGI_FORMAT_B5G6R5_UNORM, DXGI_FORMAT_B5G6R5_UNORM },
	/* DATA_FORMAT_B5G6R5_UNORM_PACK16 */ { DXGI_FORMAT_B5G6R5_UNORM, DXGI_FORMAT_B5G6R5_UNORM, D3D12_ENCODE_SHADER_4_COMPONENT_MAPPING(2, 1, 0, 3) },
	/* DATA_FORMAT_R5G5B5A1_UNORM_PACK16 */ { DXGI_FORMAT_B5G6R5_UNORM, DXGI_FORMAT_B5G5R5A1_UNORM, D3D12_ENCODE_SHADER_4_COMPONENT_MAPPING(1, 2, 3, 0) },
	/* DATA_FORMAT_B5G5R5A1_UNORM_PACK16 */ { DXGI_FORMAT_B5G6R5_UNORM, DXGI_FORMAT_B5G5R5A1_UNORM, D3D12_ENCODE_SHADER_4_COMPONENT_MAPPING(3, 2, 1, 0) },
	/* DATA_FORMAT_A1R5G5B5_UNORM_PACK16 */ { DXGI_FORMAT_B5G6R5_UNORM, DXGI_FORMAT_B5G5R5A1_UNORM },
	/* DATA_FORMAT_R8_UNORM */ { DXGI_FORMAT_R8_TYPELESS, DXGI_FORMAT_R8_UNORM },
	/* DATA_FORMAT_R8_SNORM */ { DXGI_FORMAT_R8_TYPELESS, DXGI_FORMAT_R8_SNORM },
	/* DATA_FORMAT_R8_USCALED */ { DXGI_FORMAT_R8_TYPELESS, DXGI_FORMAT_R8_UINT },
	/* DATA_FORMAT_R8_SSCALED */ { DXGI_FORMAT_R8_TYPELESS, DXGI_FORMAT_R8_SINT },
	/* DATA_FORMAT_R8_UINT */ { DXGI_FORMAT_R8_TYPELESS, DXGI_FORMAT_R8_UINT },
	/* DATA_FORMAT_R8_SINT */ { DXGI_FORMAT_R8_TYPELESS, DXGI_FORMAT_R8_SINT },
	/* DATA_FORMAT_R8_SRGB */ {},
	/* DATA_FORMAT_R8G8_UNORM */ { DXGI_FORMAT_R8G8_TYPELESS, DXGI_FORMAT_R8G8_UNORM },
	/* DATA_FORMAT_R8G8_SNORM */ { DXGI_FORMAT_R8G8_TYPELESS, DXGI_FORMAT_R8G8_SNORM },
	/* DATA_FORMAT_R8G8_USCALED */ { DXGI_FORMAT_R8G8_TYPELESS, DXGI_FORMAT_R8G8_UINT },
	/* DATA_FORMAT_R8G8_SSCALED */ { DXGI_FORMAT_R8G8_TYPELESS, DXGI_FORMAT_R8G8_SINT },
	/* DATA_FORMAT_R8G8_UINT */ { DXGI_FORMAT_R8G8_TYPELESS, DXGI_FORMAT_R8G8_UINT },
	/* DATA_FORMAT_R8G8_SINT */ { DXGI_FORMAT_R8G8_TYPELESS, DXGI_FORMAT_R8G8_SINT },
	/* DATA_FORMAT_R8G8_SRGB */ {},
	/* DATA_FORMAT_R8G8B8_UNORM */ {},
	/* DATA_FORMAT_R8G8B8_SNORM */ {},
	/* DATA_FORMAT_R8G8B8_USCALED */ {},
	/* DATA_FORMAT_R8G8B8_SSCALED */ {},
	/* DATA_FORMAT_R8G8B8_UINT */ {},
	/* DATA_FORMAT_R8G8B8_SINT */ {},
	/* DATA_FORMAT_R8G8B8_SRGB */ {},
	/* DATA_FORMAT_B8G8R8_UNORM */ {},
	/* DATA_FORMAT_B8G8R8_SNORM */ {},
	/* DATA_FORMAT_B8G8R8_USCALED */ {},
	/* DATA_FORMAT_B8G8R8_SSCALED */ {},
	/* DATA_FORMAT_B8G8R8_UINT */ {},
	/* DATA_FORMAT_B8G8R8_SINT */ {},
	/* DATA_FORMAT_B8G8R8_SRGB */ {},
	/* DATA_FORMAT_R8G8B8A8_UNORM */ { DXGI_FORMAT_R8G8B8A8_TYPELESS, DXGI_FORMAT_R8G8B8A8_UNORM },
	/* DATA_FORMAT_R8G8B8A8_SNORM */ { DXGI_FORMAT_R8G8B8A8_TYPELESS, DXGI_FORMAT_R8G8B8A8_SNORM },
	/* DATA_FORMAT_R8G8B8A8_USCALED */ { DXGI_FORMAT_R8G8B8A8_TYPELESS, DXGI_FORMAT_R8G8B8A8_UINT },
	/* DATA_FORMAT_R8G8B8A8_SSCALED */ { DXGI_FORMAT_R8G8B8A8_TYPELESS, DXGI_FORMAT_R8G8B8A8_SINT },
	/* DATA_FORMAT_R8G8B8A8_UINT */ { DXGI_FORMAT_R8G8B8A8_TYPELESS, DXGI_FORMAT_R8G8B8A8_UINT },
	/* DATA_FORMAT_R8G8B8A8_SINT */ { DXGI_FORMAT_R8G8B8A8_TYPELESS, DXGI_FORMAT_R8G8B8A8_SINT },
	/* DATA_FORMAT_R8G8B8A8_SRGB */ { DXGI_FORMAT_R8G8B8A8_TYPELESS, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB },
	/* DATA_FORMAT_B8G8R8A8_UNORM */ { DXGI_FORMAT_B8G8R8A8_TYPELESS, DXGI_FORMAT_B8G8R8A8_UNORM },
	/* DATA_FORMAT_B8G8R8A8_SNORM */ { DXGI_FORMAT_R8G8B8A8_TYPELESS, DXGI_FORMAT_R8G8B8A8_SNORM },
	/* DATA_FORMAT_B8G8R8A8_USCALED */ { DXGI_FORMAT_R8G8B8A8_TYPELESS, DXGI_FORMAT_R8G8B8A8_UINT },
	/* DATA_FORMAT_B8G8R8A8_SSCALED */ { DXGI_FORMAT_R8G8B8A8_TYPELESS, DXGI_FORMAT_R8G8B8A8_SINT },
	/* DATA_FORMAT_B8G8R8A8_UINT */ { DXGI_FORMAT_R8G8B8A8_TYPELESS, DXGI_FORMAT_R8G8B8A8_UINT },
	/* DATA_FORMAT_B8G8R8A8_SINT */ { DXGI_FORMAT_R8G8B8A8_TYPELESS, DXGI_FORMAT_R8G8B8A8_SINT },
	/* DATA_FORMAT_B8G8R8A8_SRGB */ { DXGI_FORMAT_B8G8R8A8_TYPELESS, DXGI_FORMAT_B8G8R8A8_UNORM_SRGB },
	/* DATA_FORMAT_A8B8G8R8_UNORM_PACK32 */ { DXGI_FORMAT_R8G8B8A8_TYPELESS, DXGI_FORMAT_R8G8B8A8_UNORM },
	/* DATA_FORMAT_A8B8G8R8_SNORM_PACK32 */ { DXGI_FORMAT_R8G8B8A8_TYPELESS, DXGI_FORMAT_R8G8B8A8_SNORM },
	/* DATA_FORMAT_A8B8G8R8_USCALED_PACK32 */ { DXGI_FORMAT_R8G8B8A8_TYPELESS, DXGI_FORMAT_R8G8B8A8_UINT },
	/* DATA_FORMAT_A8B8G8R8_SSCALED_PACK32 */ { DXGI_FORMAT_R8G8B8A8_TYPELESS, DXGI_FORMAT_R8G8B8A8_SINT },
	/* DATA_FORMAT_A8B8G8R8_UINT_PACK32 */ { DXGI_FORMAT_R8G8B8A8_TYPELESS, DXGI_FORMAT_R8G8B8A8_UINT },
	/* DATA_FORMAT_A8B8G8R8_SINT_PACK32 */ { DXGI_FORMAT_R8G8B8A8_TYPELESS, DXGI_FORMAT_R8G8B8A8_SINT },
	/* DATA_FORMAT_A8B8G8R8_SRGB_PACK32 */ { DXGI_FORMAT_B8G8R8A8_TYPELESS, DXGI_FORMAT_B8G8R8A8_UNORM_SRGB },
	/* DATA_FORMAT_A2R10G10B10_UNORM_PACK32 */ { DXGI_FORMAT_R10G10B10A2_TYPELESS, DXGI_FORMAT_R10G10B10A2_UNORM, D3D12_ENCODE_SHADER_4_COMPONENT_MAPPING(2, 1, 0, 3) },
	/* DATA_FORMAT_A2R10G10B10_SNORM_PACK32 */ {},
	/* DATA_FORMAT_A2R10G10B10_USCALED_PACK32 */ { DXGI_FORMAT_R10G10B10A2_TYPELESS, DXGI_FORMAT_R10G10B10A2_UINT, D3D12_ENCODE_SHADER_4_COMPONENT_MAPPING(2, 1, 0, 3) },
	/* DATA_FORMAT_A2R10G10B10_SSCALED_PACK32 */ {},
	/* DATA_FORMAT_A2R10G10B10_UINT_PACK32 */ { DXGI_FORMAT_R10G10B10A2_TYPELESS, DXGI_FORMAT_R10G10B10A2_UINT, D3D12_ENCODE_SHADER_4_COMPONENT_MAPPING(2, 1, 0, 3) },
	/* DATA_FORMAT_A2R10G10B10_SINT_PACK32 */ {},
	/* DATA_FORMAT_A2B10G10R10_UNORM_PACK32 */ { DXGI_FORMAT_R10G10B10A2_TYPELESS, DXGI_FORMAT_R10G10B10A2_UNORM },
	/* DATA_FORMAT_A2B10G10R10_SNORM_PACK32 */ {},
	/* DATA_FORMAT_A2B10G10R10_USCALED_PACK32 */ { DXGI_FORMAT_R10G10B10A2_TYPELESS, DXGI_FORMAT_R10G10B10A2_UINT },
	/* DATA_FORMAT_A2B10G10R10_SSCALED_PACK32 */ {},
	/* DATA_FORMAT_A2B10G10R10_UINT_PACK32 */ { DXGI_FORMAT_R10G10B10A2_TYPELESS, DXGI_FORMAT_R10G10B10A2_UINT },
	/* DATA_FORMAT_A2B10G10R10_SINT_PACK32 */ {},
	/* DATA_FORMAT_R16_UNORM */ { DXGI_FORMAT_R16_TYPELESS, DXGI_FORMAT_R16_UNORM },
	/* DATA_FORMAT_R16_SNORM */ { DXGI_FORMAT_R16_TYPELESS, DXGI_FORMAT_R16_SNORM },
	/* DATA_FORMAT_R16_USCALED */ { DXGI_FORMAT_R16_TYPELESS, DXGI_FORMAT_R16_UINT },
	/* DATA_FORMAT_R16_SSCALED */ { DXGI_FORMAT_R16_TYPELESS, DXGI_FORMAT_R16_SINT },
	/* DATA_FORMAT_R16_UINT */ { DXGI_FORMAT_R16_TYPELESS, DXGI_FORMAT_R16_UINT },
	/* DATA_FORMAT_R16_SINT */ { DXGI_FORMAT_R16_TYPELESS, DXGI_FORMAT_R16_SINT },
	/* DATA_FORMAT_R16_SFLOAT */ { DXGI_FORMAT_R16_TYPELESS, DXGI_FORMAT_R16_FLOAT },
	/* DATA_FORMAT_R16G16_UNORM */ { DXGI_FORMAT_R16G16_TYPELESS, DXGI_FORMAT_R16G16_UNORM },
	/* DATA_FORMAT_R16G16_SNORM */ { DXGI_FORMAT_R16G16_TYPELESS, DXGI_FORMAT_R16G16_SNORM },
	/* DATA_FORMAT_R16G16_USCALED */ { DXGI_FORMAT_R16G16_TYPELESS, DXGI_FORMAT_R16G16_UINT },
	/* DATA_FORMAT_R16G16_SSCALED */ { DXGI_FORMAT_R16G16_TYPELESS, DXGI_FORMAT_R16G16_SINT },
	/* DATA_FORMAT_R16G16_UINT */ { DXGI_FORMAT_R16G16_TYPELESS, DXGI_FORMAT_R16G16_UINT },
	/* DATA_FORMAT_R16G16_SINT */ { DXGI_FORMAT_R16G16_TYPELESS, DXGI_FORMAT_R16G16_SINT },
	/* DATA_FORMAT_R16G16_SFLOAT */ { DXGI_FORMAT_R16G16_TYPELESS, DXGI_FORMAT_R16G16_FLOAT },
	/* DATA_FORMAT_R16G16B16_UNORM */ {},
	/* DATA_FORMAT_R16G16B16_SNORM */ {},
	/* DATA_FORMAT_R16G16B16_USCALED */ {},
	/* DATA_FORMAT_R16G16B16_SSCALED */ {},
	/* DATA_FORMAT_R16G16B16_UINT */ {},
	/* DATA_FORMAT_R16G16B16_SINT */ {},
	/* DATA_FORMAT_R16G16B16_SFLOAT */ {},
	/* DATA_FORMAT_R16G16B16A16_UNORM */ { DXGI_FORMAT_R16G16B16A16_TYPELESS, DXGI_FORMAT_R16G16B16A16_UNORM },
	/* DATA_FORMAT_R16G16B16A16_SNORM */ { DXGI_FORMAT_R16G16B16A16_TYPELESS, DXGI_FORMAT_R16G16B16A16_SNORM },
	/* DATA_FORMAT_R16G16B16A16_USCALED */ { DXGI_FORMAT_R16G16B16A16_TYPELESS, DXGI_FORMAT_R16G16B16A16_UINT },
	/* DATA_FORMAT_R16G16B16A16_SSCALED */ { DXGI_FORMAT_R16G16B16A16_TYPELESS, DXGI_FORMAT_R16G16B16A16_SINT },
	/* DATA_FORMAT_R16G16B16A16_UINT */ { DXGI_FORMAT_R16G16B16A16_TYPELESS, DXGI_FORMAT_R16G16B16A16_UINT },
	/* DATA_FORMAT_R16G16B16A16_SINT */ { DXGI_FORMAT_R16G16B16A16_TYPELESS, DXGI_FORMAT_R16G16B16A16_SINT },
	/* DATA_FORMAT_R16G16B16A16_SFLOAT */ { DXGI_FORMAT_R16G16B16A16_TYPELESS, DXGI_FORMAT_R16G16B16A16_FLOAT },
	/* DATA_FORMAT_R32_UINT */ { DXGI_FORMAT_R32_TYPELESS, DXGI_FORMAT_R32_UINT },
	/* DATA_FORMAT_R32_SINT */ { DXGI_FORMAT_R32_TYPELESS, DXGI_FORMAT_R32_SINT },
	/* DATA_FORMAT_R32_SFLOAT */ { DXGI_FORMAT_R32_TYPELESS, DXGI_FORMAT_R32_FLOAT },
	/* DATA_FORMAT_R32G32_UINT */ { DXGI_FORMAT_R32G32_TYPELESS, DXGI_FORMAT_R32G32_UINT },
	/* DATA_FORMAT_R32G32_SINT */ { DXGI_FORMAT_R32G32_TYPELESS, DXGI_FORMAT_R32G32_SINT },
	/* DATA_FORMAT_R32G32_SFLOAT */ { DXGI_FORMAT_R32G32_TYPELESS, DXGI_FORMAT_R32G32_FLOAT },
	/* DATA_FORMAT_R32G32B32_UINT */ { DXGI_FORMAT_R32G32B32_TYPELESS, DXGI_FORMAT_R32G32B32_UINT },
	/* DATA_FORMAT_R32G32B32_SINT */ { DXGI_FORMAT_R32G32B32_TYPELESS, DXGI_FORMAT_R32G32B32_SINT },
	/* DATA_FORMAT_R32G32B32_SFLOAT */ { DXGI_FORMAT_R32G32B32_TYPELESS, DXGI_FORMAT_R32G32B32_FLOAT },
	/* DATA_FORMAT_R32G32B32A32_UINT */ { DXGI_FORMAT_R32G32B32A32_TYPELESS, DXGI_FORMAT_R32G32B32A32_UINT },
	/* DATA_FORMAT_R32G32B32A32_SINT */ { DXGI_FORMAT_R32G32B32A32_TYPELESS, DXGI_FORMAT_R32G32B32A32_SINT },
	/* DATA_FORMAT_R32G32B32A32_SFLOAT */ { DXGI_FORMAT_R32G32B32A32_TYPELESS, DXGI_FORMAT_R32G32B32A32_FLOAT },
	/* DATA_FORMAT_R64_UINT */ {},
	/* DATA_FORMAT_R64_SINT */ {},
	/* DATA_FORMAT_R64_SFLOAT */ {},
	/* DATA_FORMAT_R64G64_UINT */ {},
	/* DATA_FORMAT_R64G64_SINT */ {},
	/* DATA_FORMAT_R64G64_SFLOAT */ {},
	/* DATA_FORMAT_R64G64B64_UINT */ {},
	/* DATA_FORMAT_R64G64B64_SINT */ {},
	/* DATA_FORMAT_R64G64B64_SFLOAT */ {},
	/* DATA_FORMAT_R64G64B64A64_UINT */ {},
	/* DATA_FORMAT_R64G64B64A64_SINT */ {},
	/* DATA_FORMAT_R64G64B64A64_SFLOAT */ {},
	/* DATA_FORMAT_B10G11R11_UFLOAT_PACK32 */ { DXGI_FORMAT_R11G11B10_FLOAT, DXGI_FORMAT_R11G11B10_FLOAT },
	/* DATA_FORMAT_E5B9G9R9_UFLOAT_PACK32 */ { DXGI_FORMAT_R9G9B9E5_SHAREDEXP, DXGI_FORMAT_R9G9B9E5_SHAREDEXP },
	/* DATA_FORMAT_D16_UNORM */ { DXGI_FORMAT_R16_TYPELESS, DXGI_FORMAT_R16_UNORM, 0, DXGI_FORMAT_D16_UNORM },
	/* DATA_FORMAT_X8_D24_UNORM_PACK32 */ { DXGI_FORMAT_R24G8_TYPELESS, DXGI_FORMAT_UNKNOWN, 0, DXGI_FORMAT_D24_UNORM_S8_UINT },
	/* DATA_FORMAT_D32_SFLOAT */ { DXGI_FORMAT_R32_TYPELESS, DXGI_FORMAT_R32_FLOAT, D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING, DXGI_FORMAT_D32_FLOAT },
	/* DATA_FORMAT_S8_UINT */ {},
	/* DATA_FORMAT_D16_UNORM_S8_UINT */ {},
	/* DATA_FORMAT_D24_UNORM_S8_UINT */ { DXGI_FORMAT_R24G8_TYPELESS, DXGI_FORMAT_UNKNOWN, 0, DXGI_FORMAT_D24_UNORM_S8_UINT },
	/* DATA_FORMAT_D32_SFLOAT_S8_UINT */ { DXGI_FORMAT_R32G8X24_TYPELESS, DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS, D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING, DXGI_FORMAT_D32_FLOAT_S8X24_UINT },
	/* DATA_FORMAT_BC1_RGB_UNORM_BLOCK */ { DXGI_FORMAT_BC1_TYPELESS, DXGI_FORMAT_BC1_UNORM, D3D12_ENCODE_SHADER_4_COMPONENT_MAPPING(0, 1, 2, D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_1) },
	/* DATA_FORMAT_BC1_RGB_SRGB_BLOCK */ { DXGI_FORMAT_BC1_TYPELESS, DXGI_FORMAT_BC1_UNORM_SRGB, D3D12_ENCODE_SHADER_4_COMPONENT_MAPPING(0, 1, 2, D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_1) },
	/* DATA_FORMAT_BC1_RGBA_UNORM_BLOCK */ { DXGI_FORMAT_BC1_TYPELESS, DXGI_FORMAT_BC1_UNORM },
	/* DATA_FORMAT_BC1_RGBA_SRGB_BLOCK */ { DXGI_FORMAT_BC1_TYPELESS, DXGI_FORMAT_BC1_UNORM_SRGB },
	/* DATA_FORMAT_BC2_UNORM_BLOCK */ { DXGI_FORMAT_BC2_TYPELESS, DXGI_FORMAT_BC2_UNORM },
	/* DATA_FORMAT_BC2_SRGB_BLOCK */ { DXGI_FORMAT_BC2_TYPELESS, DXGI_FORMAT_BC2_UNORM_SRGB },
	/* DATA_FORMAT_BC3_UNORM_BLOCK */ { DXGI_FORMAT_BC3_TYPELESS, DXGI_FORMAT_BC3_UNORM },
	/* DATA_FORMAT_BC3_SRGB_BLOCK */ { DXGI_FORMAT_BC3_TYPELESS, DXGI_FORMAT_BC3_UNORM_SRGB },
	/* DATA_FORMAT_BC4_UNORM_BLOCK */ { DXGI_FORMAT_BC4_TYPELESS, DXGI_FORMAT_BC4_UNORM },
	/* DATA_FORMAT_BC4_SNORM_BLOCK */ { DXGI_FORMAT_BC4_TYPELESS, DXGI_FORMAT_BC4_SNORM },
	/* DATA_FORMAT_BC5_UNORM_BLOCK */ { DXGI_FORMAT_BC5_TYPELESS, DXGI_FORMAT_BC5_UNORM },
	/* DATA_FORMAT_BC5_SNORM_BLOCK */ { DXGI_FORMAT_BC5_TYPELESS, DXGI_FORMAT_BC5_SNORM },
	/* DATA_FORMAT_BC6H_UFLOAT_BLOCK */ { DXGI_FORMAT_BC6H_TYPELESS, DXGI_FORMAT_BC6H_UF16 },
	/* DATA_FORMAT_BC6H_SFLOAT_BLOCK */ { DXGI_FORMAT_BC6H_TYPELESS, DXGI_FORMAT_BC6H_SF16 },
	/* DATA_FORMAT_BC7_UNORM_BLOCK */ { DXGI_FORMAT_BC7_TYPELESS, DXGI_FORMAT_BC7_UNORM },
	/* DATA_FORMAT_BC7_SRGB_BLOCK */ { DXGI_FORMAT_BC7_TYPELESS, DXGI_FORMAT_BC7_UNORM_SRGB },
	/* DATA_FORMAT_ETC2_R8G8B8_UNORM_BLOCK */ {},
	/* DATA_FORMAT_ETC2_R8G8B8_SRGB_BLOCK */ {},
	/* DATA_FORMAT_ETC2_R8G8B8A1_UNORM_BLOCK */ {},
	/* DATA_FORMAT_ETC2_R8G8B8A1_SRGB_BLOCK */ {},
	/* DATA_FORMAT_ETC2_R8G8B8A8_UNORM_BLOCK */ {},
	/* DATA_FORMAT_ETC2_R8G8B8A8_SRGB_BLOCK */ {},
	/* DATA_FORMAT_EAC_R11_UNORM_BLOCK */ {},
	/* DATA_FORMAT_EAC_R11_SNORM_BLOCK */ {},
	/* DATA_FORMAT_EAC_R11G11_UNORM_BLOCK */ {},
	/* DATA_FORMAT_EAC_R11G11_SNORM_BLOCK */ {},
	/* DATA_FORMAT_ASTC_4x4_UNORM_BLOCK */ {},
	/* DATA_FORMAT_ASTC_4x4_SRGB_BLOCK */ {},
	/* DATA_FORMAT_ASTC_5x4_UNORM_BLOCK */ {},
	/* DATA_FORMAT_ASTC_5x4_SRGB_BLOCK */ {},
	/* DATA_FORMAT_ASTC_5x5_UNORM_BLOCK */ {},
	/* DATA_FORMAT_ASTC_5x5_SRGB_BLOCK */ {},
	/* DATA_FORMAT_ASTC_6x5_UNORM_BLOCK */ {},
	/* DATA_FORMAT_ASTC_6x5_SRGB_BLOCK */ {},
	/* DATA_FORMAT_ASTC_6x6_UNORM_BLOCK */ {},
	/* DATA_FORMAT_ASTC_6x6_SRGB_BLOCK */ {},
	/* DATA_FORMAT_ASTC_8x5_UNORM_BLOCK */ {},
	/* DATA_FORMAT_ASTC_8x5_SRGB_BLOCK */ {},
	/* DATA_FORMAT_ASTC_8x6_UNORM_BLOCK */ {},
	/* DATA_FORMAT_ASTC_8x6_SRGB_BLOCK */ {},
	/* DATA_FORMAT_ASTC_8x8_UNORM_BLOCK */ {},
	/* DATA_FORMAT_ASTC_8x8_SRGB_BLOCK */ {},
	/* DATA_FORMAT_ASTC_10x5_UNORM_BLOCK */ {},
	/* DATA_FORMAT_ASTC_10x5_SRGB_BLOCK */ {},
	/* DATA_FORMAT_ASTC_10x6_UNORM_BLOCK */ {},
	/* DATA_FORMAT_ASTC_10x6_SRGB_BLOCK */ {},
	/* DATA_FORMAT_ASTC_10x8_UNORM_BLOCK */ {},
	/* DATA_FORMAT_ASTC_10x8_SRGB_BLOCK */ {},
	/* DATA_FORMAT_ASTC_10x10_UNORM_BLOCK */ {},
	/* DATA_FORMAT_ASTC_10x10_SRGB_BLOCK */ {},
	/* DATA_FORMAT_ASTC_12x10_UNORM_BLOCK */ {},
	/* DATA_FORMAT_ASTC_12x10_SRGB_BLOCK */ {},
	/* DATA_FORMAT_ASTC_12x12_UNORM_BLOCK */ {},
	/* DATA_FORMAT_ASTC_12x12_SRGB_BLOCK */ {},
	/* DATA_FORMAT_G8B8G8R8_422_UNORM */ {},
	/* DATA_FORMAT_B8G8R8G8_422_UNORM */ {},
	/* DATA_FORMAT_G8_B8_R8_3PLANE_420_UNORM */ {},
	/* DATA_FORMAT_G8_B8R8_2PLANE_420_UNORM */ {},
	/* DATA_FORMAT_G8_B8_R8_3PLANE_422_UNORM */ {},
	/* DATA_FORMAT_G8_B8R8_2PLANE_422_UNORM */ {},
	/* DATA_FORMAT_G8_B8_R8_3PLANE_444_UNORM */ {},
	/* DATA_FORMAT_R10X6_UNORM_PACK16 */ {},
	/* DATA_FORMAT_R10X6G10X6_UNORM_2PACK16 */ {},
	/* DATA_FORMAT_R10X6G10X6B10X6A10X6_UNORM_4PACK16 */ {},
	/* DATA_FORMAT_G10X6B10X6G10X6R10X6_422_UNORM_4PACK16 */ {},
	/* DATA_FORMAT_B10X6G10X6R10X6G10X6_422_UNORM_4PACK16 */ {},
	/* DATA_FORMAT_G10X6_B10X6_R10X6_3PLANE_420_UNORM_3PACK16 */ {},
	/* DATA_FORMAT_G10X6_B10X6R10X6_2PLANE_420_UNORM_3PACK16 */ {},
	/* DATA_FORMAT_G10X6_B10X6_R10X6_3PLANE_422_UNORM_3PACK16 */ {},
	/* DATA_FORMAT_G10X6_B10X6R10X6_2PLANE_422_UNORM_3PACK16 */ {},
	/* DATA_FORMAT_G10X6_B10X6_R10X6_3PLANE_444_UNORM_3PACK16 */ {},
	/* DATA_FORMAT_R12X4_UNORM_PACK16 */ {},
	/* DATA_FORMAT_R12X4G12X4_UNORM_2PACK16 */ {},
	/* DATA_FORMAT_R12X4G12X4B12X4A12X4_UNORM_4PACK16 */ {},
	/* DATA_FORMAT_G12X4B12X4G12X4R12X4_422_UNORM_4PACK16 */ {},
	/* DATA_FORMAT_B12X4G12X4R12X4G12X4_422_UNORM_4PACK16 */ {},
	/* DATA_FORMAT_G12X4_B12X4_R12X4_3PLANE_420_UNORM_3PACK16 */ {},
	/* DATA_FORMAT_G12X4_B12X4R12X4_2PLANE_420_UNORM_3PACK16 */ {},
	/* DATA_FORMAT_G12X4_B12X4_R12X4_3PLANE_422_UNORM_3PACK16 */ {},
	/* DATA_FORMAT_G12X4_B12X4R12X4_2PLANE_422_UNORM_3PACK16 */ {},
	/* DATA_FORMAT_G12X4_B12X4_R12X4_3PLANE_444_UNORM_3PACK16 */ {},
	/* DATA_FORMAT_G16B16G16R16_422_UNORM */ {},
	/* DATA_FORMAT_B16G16R16G16_422_UNORM */ {},
	/* DATA_FORMAT_G16_B16_R16_3PLANE_420_UNORM */ {},
	/* DATA_FORMAT_G16_B16R16_2PLANE_420_UNORM */ {},
	/* DATA_FORMAT_G16_B16_R16_3PLANE_422_UNORM */ {},
	/* DATA_FORMAT_G16_B16R16_2PLANE_422_UNORM */ {},
	/* DATA_FORMAT_G16_B16_R16_3PLANE_444_UNORM */ {},
	/* DATA_FORMAT_ASTC_4x4_SFLOAT_BLOCK */ {},
	/* DATA_FORMAT_ASTC_5x4_SFLOAT_BLOCK */ {},
	/* DATA_FORMAT_ASTC_5x5_SFLOAT_BLOCK */ {},
	/* DATA_FORMAT_ASTC_6x5_SFLOAT_BLOCK */ {},
	/* DATA_FORMAT_ASTC_6x6_SFLOAT_BLOCK */ {},
	/* DATA_FORMAT_ASTC_8x5_SFLOAT_BLOCK */ {},
	/* DATA_FORMAT_ASTC_8x6_SFLOAT_BLOCK */ {},
	/* DATA_FORMAT_ASTC_8x8_SFLOAT_BLOCK */ {},
	/* DATA_FORMAT_ASTC_10x5_SFLOAT_BLOCK*/ {},
	/* DATA_FORMAT_ASTC_10x6_SFLOAT_BLOCK */ {},
	/* DATA_FORMAT_ASTC_10x8_SFLOAT_BLOCK */ {},
	/* DATA_FORMAT_ASTC_10x10_SFLOAT_BLOCK */ {},
	/* DATA_FORMAT_ASTC_12x10_SFLOAT_BLOCK */ {},
	/* DATA_FORMAT_ASTC_12x12_SFLOAT_BLOCK */ {},
};

const DXGI_COLOR_SPACE_TYPE RenderingDeviceDriverD3D12::RD_TO_DXGI_COLOR_SPACE_TYPE[RDD::COLOR_SPACE_MAX]{
	/* COLOR_SPACE_REC709_LINEAR */ DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709,
	/* COLOR_SPACE_REC709_NONLINEAR_SRGB */ DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709,
};

static D3D12_CPU_DESCRIPTOR_HANDLE get_cpu_handle(D3D12_CPU_DESCRIPTOR_HANDLE p_handle, uint64_t p_index, uint32_t p_increment_size) {
	p_handle.ptr += p_index * p_increment_size;
	return p_handle;
}

static D3D12_GPU_DESCRIPTOR_HANDLE get_gpu_handle(D3D12_GPU_DESCRIPTOR_HANDLE p_handle, uint64_t p_index, uint32_t p_increment_size) {
	p_handle.ptr += p_index * p_increment_size;
	return p_handle;
}

Error RenderingDeviceDriverD3D12::DescriptorHeap::initialize(ID3D12Device *p_device, D3D12_DESCRIPTOR_HEAP_TYPE p_type, uint32_t p_num_descriptors, bool p_shader_visible) {
	D3D12MA::VIRTUAL_BLOCK_DESC block_desc = {};
	block_desc.Size = p_num_descriptors;

	HRESULT hr = D3D12MA::CreateVirtualBlock(&block_desc, virtual_block.GetAddressOf());
	ERR_FAIL_COND_V(FAILED(hr), ERR_CANT_CREATE);

	D3D12_DESCRIPTOR_HEAP_DESC heap_desc = {};
	heap_desc.Type = p_type;
	heap_desc.NumDescriptors = p_num_descriptors;
	heap_desc.Flags = p_shader_visible ? D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE : D3D12_DESCRIPTOR_HEAP_FLAG_NONE;

	hr = p_device->CreateDescriptorHeap(&heap_desc, IID_PPV_ARGS(heap.GetAddressOf()));
	ERR_FAIL_COND_V_MSG(FAILED(hr), ERR_CANT_CREATE, "CreateDescriptorHeap failed with error " + vformat("0x%08ux", (uint64_t)hr) + ".");

#if defined(_MSC_VER) || !defined(_WIN32)
	cpu_handle = heap->GetCPUDescriptorHandleForHeapStart();
	if (p_shader_visible) {
		gpu_handle = heap->GetGPUDescriptorHandleForHeapStart();
	}
#else
	heap->GetCPUDescriptorHandleForHeapStart(&cpu_handle);
	if (p_shader_visible) {
		heap->GetGPUDescriptorHandleForHeapStart(&gpu_handle);
	}
#endif

	increment_size = p_device->GetDescriptorHandleIncrementSize(p_type);

	return OK;
}

Error RenderingDeviceDriverD3D12::DescriptorHeap::allocate(uint32_t p_descriptor_count, Allocation &r_allocation) {
	if (mutex != nullptr) {
		MutexLock lock(*mutex);
		return _allocate(p_descriptor_count, r_allocation);
	}
	return _allocate(p_descriptor_count, r_allocation);
}

Error RenderingDeviceDriverD3D12::DescriptorHeap::_allocate(uint32_t p_descriptor_count, Allocation &r_allocation) {
	D3D12MA::VIRTUAL_ALLOCATION_DESC desc = {};
	desc.Size = p_descriptor_count;

	D3D12MA::VirtualAllocation virtual_alloc = {};
	uint64_t offset = 0;
	HRESULT hr = virtual_block->Allocate(&desc, &virtual_alloc, &offset);

	// This error is expected, and needs to be handled by the caller.
	if (hr == E_OUTOFMEMORY) {
		D3D12MA::DetailedStatistics detailed = {};
		virtual_block->CalculateStatistics(&detailed);
		failed_allocations++;
		last_failed_count = p_descriptor_count;
		last_failed_largest_free = detailed.UnusedRangeSizeMax;
		return ERR_OUT_OF_MEMORY;
	}

	ERR_FAIL_COND_V_MSG(FAILED(hr), ERR_CANT_CREATE, "Allocate failed with error " + vformat("0x%08ux", (uint64_t)hr) + ".");

	D3D12MA::Statistics stats = {};
	virtual_block->GetStatistics(&stats);
	peak_used = MAX(peak_used, stats.AllocationBytes);

	r_allocation.virtual_alloc_handle = virtual_alloc.AllocHandle;
	r_allocation.offset = offset;
	r_allocation.cpu_handle = get_cpu_handle(cpu_handle, offset, increment_size);
	r_allocation.gpu_handle = get_gpu_handle(gpu_handle, offset, increment_size);

	return OK;
}

Error RenderingDeviceDriverD3D12::DescriptorHeap::allocate_pair(Allocation &r_allocation) {
	ERR_FAIL_NULL_V(mutex, ERR_UNAVAILABLE); // Shader-visible heaps only.
	MutexLock lock(*mutex);

	uint32_t slab_index = pair_slab_with_room;
	if (slab_index >= pair_slabs.size() || pair_slabs[slab_index].free_slots.is_empty()) {
		slab_index = UINT32_MAX;
		for (uint32_t i = 0; i < pair_slabs.size(); i++) {
			if (!pair_slabs[i].free_slots.is_empty()) {
				slab_index = i;
				break;
			}
		}
	}
	if (slab_index == UINT32_MAX) {
		// A new slab, in place of an empty one if any (freed slabs keep their slot, so the indices in handles stay valid).
		Allocation slab_allocation;
		Error err = _allocate(PAIR_SLAB_SIZE * 2, slab_allocation);
		if (err != OK) {
			return _allocate(2, r_allocation); // No room for a slab: one pair at a time.
		}
		for (uint32_t i = 0; i < pair_slabs.size(); i++) {
			if (pair_slabs[i].virtual_alloc_handle == 0) {
				slab_index = i;
				break;
			}
		}
		if (slab_index == UINT32_MAX) {
			slab_index = pair_slabs.size();
			pair_slabs.push_back(PairSlab());
		}
		PairSlab &slab = pair_slabs[slab_index];
		slab.virtual_alloc_handle = slab_allocation.virtual_alloc_handle;
		slab.offset = uint32_t((slab_allocation.cpu_handle.ptr - cpu_handle.ptr) / increment_size);
		slab.free_slots.resize(PAIR_SLAB_SIZE);
		for (uint32_t i = 0; i < PAIR_SLAB_SIZE; i++) {
			slab.free_slots[i] = uint16_t(PAIR_SLAB_SIZE - 1 - i);
		}
	}

	PairSlab &slab = pair_slabs[slab_index];
	const uint32_t slot = slab.free_slots[slab.free_slots.size() - 1];
	slab.free_slots.resize(slab.free_slots.size() - 1);
	pair_slab_with_room = slab_index;

	const uint64_t offset = slab.offset + slot * 2;
	r_allocation.virtual_alloc_handle = PAIR_SLAB_HANDLE_BIT | slab_index;
	r_allocation.cpu_handle = get_cpu_handle(cpu_handle, offset, increment_size);
	r_allocation.gpu_handle = get_gpu_handle(gpu_handle, offset, increment_size);
	return OK;
}

Error RenderingDeviceDriverD3D12::DescriptorHeap::allocate_linear(uint32_t p_pool_index, uint32_t p_descriptor_count, Allocation &r_allocation) {
	ERR_FAIL_NULL_V(mutex, ERR_UNAVAILABLE); // Shader-visible heaps only.
	MutexLock lock(*mutex);

	if (p_pool_index >= linear_pools.size()) {
		linear_pools.resize(p_pool_index + 1);
	}
	LinearPool &pool = linear_pools[p_pool_index];
	while (pool.chunk < pool.chunks.size() && pool.used + p_descriptor_count > pool.chunks[pool.chunk].size) {
		pool.chunk++;
		pool.used = 0;
	}
	if (pool.chunk == pool.chunks.size()) {
		Allocation chunk_allocation;
		const uint32_t size = MAX(LINEAR_CHUNK_SIZE, p_descriptor_count);
		if (_allocate(size, chunk_allocation) != OK) {
			return _allocate(p_descriptor_count, r_allocation); // No room for a chunk: on its own, freed as usual.
		}
		LinearChunk chunk;
		chunk.virtual_alloc_handle = chunk_allocation.virtual_alloc_handle;
		chunk.offset = uint32_t((chunk_allocation.cpu_handle.ptr - cpu_handle.ptr) / increment_size);
		chunk.size = size;
		pool.chunks.push_back(chunk);
		pool.used = 0;
	}

	const uint64_t offset = pool.chunks[pool.chunk].offset + pool.used;
	pool.used += p_descriptor_count;
	r_allocation.virtual_alloc_handle = LINEAR_HANDLE_BIT;
	r_allocation.cpu_handle = get_cpu_handle(cpu_handle, offset, increment_size);
	r_allocation.gpu_handle = get_gpu_handle(gpu_handle, offset, increment_size);
	return OK;
}

void RenderingDeviceDriverD3D12::DescriptorHeap::reset_linear(uint32_t p_pool_index) {
	MutexLock lock(*mutex);
	if (p_pool_index >= linear_pools.size()) {
		return;
	}
	LinearPool &pool = linear_pools[p_pool_index];
	// The chunks the frame did not reach go back to the heap: a burst of sets must not keep its share of the heap.
	const uint32_t needed = pool.used > 0 ? pool.chunk + 1 : pool.chunk;
	while (pool.chunks.size() > needed) {
		D3D12MA::VirtualAllocation virtual_alloc = {};
		virtual_alloc.AllocHandle = pool.chunks[pool.chunks.size() - 1].virtual_alloc_handle;
		virtual_block->FreeAllocation(virtual_alloc);
		pool.chunks.resize(pool.chunks.size() - 1);
	}
	pool.chunk = 0;
	pool.used = 0;
}

void RenderingDeviceDriverD3D12::DescriptorHeap::free(const Allocation &p_allocation) {
	if (p_allocation.virtual_alloc_handle == LINEAR_HANDLE_BIT) {
		return; // Its pool's reset reuses it.
	}
	if (mutex == nullptr) {
		// The CPU heaps of the pools, which allocate no single descriptor.
		D3D12MA::VirtualAllocation virtual_alloc = {};
		virtual_alloc.AllocHandle = p_allocation.virtual_alloc_handle;
		virtual_block->FreeAllocation(virtual_alloc);
		return;
	}
	MutexLock lock(*mutex);

	if (p_allocation.virtual_alloc_handle & PAIR_SLAB_HANDLE_BIT) {
		const uint32_t slab_index = uint32_t(p_allocation.virtual_alloc_handle & ~PAIR_SLAB_HANDLE_BIT);
		ERR_FAIL_UNSIGNED_INDEX(slab_index, pair_slabs.size());
		PairSlab &slab = pair_slabs[slab_index];
		const uint64_t offset = (p_allocation.cpu_handle.ptr - cpu_handle.ptr) / increment_size;
		slab.free_slots.push_back(uint16_t((offset - slab.offset) / 2));
		if (slab.free_slots.size() == PAIR_SLAB_SIZE) {
			// Empty: back to the heap, unless it is the only slab with room (buffers come and go every frame).
			bool other_room = false;
			for (uint32_t i = 0; i < pair_slabs.size() && !other_room; i++) {
				other_room = i != slab_index && !pair_slabs[i].free_slots.is_empty();
			}
			if (other_room) {
				D3D12MA::VirtualAllocation virtual_alloc = {};
				virtual_alloc.AllocHandle = slab.virtual_alloc_handle;
				virtual_block->FreeAllocation(virtual_alloc);
				slab.virtual_alloc_handle = 0;
				slab.free_slots.clear();
			}
		}
		return;
	}

	D3D12MA::VirtualAllocation virtual_alloc = {};
	virtual_alloc.AllocHandle = p_allocation.virtual_alloc_handle;
	virtual_block->FreeAllocation(virtual_alloc);
}

void RenderingDeviceDriverD3D12::CPUDescriptorHeapPool::initialize(ID3D12Device *p_device, D3D12_DESCRIPTOR_HEAP_TYPE p_type) {
	type = p_type;
	increment_size = p_device->GetDescriptorHandleIncrementSize(p_type);
}

Error RenderingDeviceDriverD3D12::CPUDescriptorHeapPool::allocate(uint32_t p_descriptor_count, ID3D12Device *p_device, Allocation &r_allocation) {
	MutexLock lock(mutex);

	bool allocated = false;
	for (uint32_t i = 0; i < heaps.size(); i++) {
		Error err = heaps[i].allocate(p_descriptor_count, r_allocation);

		if (err == OK) {
			r_allocation.heap_index = i;
			allocated = true;
			break;
		}

		// Only "out of memory" error is expected.
		ERR_FAIL_COND_V(err != ERR_OUT_OF_MEMORY, err);
	}

	// Create new block.
	if (!allocated) {
		uint32_t heap_index = heaps.size();

		DescriptorHeap heap;
		Error err = heap.initialize(p_device, type, MAX(2048u, p_descriptor_count), false);
		ERR_FAIL_COND_V(err != OK, err);

		heaps.push_back(std::move(heap));

		err = heaps[heap_index].allocate(p_descriptor_count, r_allocation);
		ERR_FAIL_COND_V(err != OK, err);

		r_allocation.heap_index = heap_index;
	}

	return OK;
}

void RenderingDeviceDriverD3D12::CPUDescriptorHeapPool::free(const Allocation &p_allocation) {
	if (p_allocation.heap_index != UINT_MAX) {
		MutexLock lock(mutex);
		heaps[p_allocation.heap_index].free(p_allocation);
	}
}

static const D3D12_COMPARISON_FUNC RD_TO_D3D12_COMPARE_OP[RDD::COMPARE_OP_MAX] = {
	D3D12_COMPARISON_FUNC_NEVER,
	D3D12_COMPARISON_FUNC_LESS,
	D3D12_COMPARISON_FUNC_EQUAL,
	D3D12_COMPARISON_FUNC_LESS_EQUAL,
	D3D12_COMPARISON_FUNC_GREATER,
	D3D12_COMPARISON_FUNC_NOT_EQUAL,
	D3D12_COMPARISON_FUNC_GREATER_EQUAL,
	D3D12_COMPARISON_FUNC_ALWAYS,
};

uint32_t RenderingDeviceDriverD3D12::SubgroupCapabilities::supported_stages_flags_rd() const {
	// If there's a way to check exactly which are supported, I have yet to find it.
	return (
			RenderingDeviceCommons::ShaderStage::SHADER_STAGE_FRAGMENT_BIT |
			RenderingDeviceCommons::ShaderStage::SHADER_STAGE_COMPUTE_BIT);
}

uint32_t RenderingDeviceDriverD3D12::SubgroupCapabilities::supported_operations_flags_rd() const {
	if (!wave_ops_supported) {
		return 0;
	} else {
		return (
				RenderingDeviceCommons::SubgroupOperations::SUBGROUP_BASIC_BIT |
				RenderingDeviceCommons::SubgroupOperations::SUBGROUP_BALLOT_BIT |
				RenderingDeviceCommons::SubgroupOperations::SUBGROUP_VOTE_BIT |
				RenderingDeviceCommons::SubgroupOperations::SUBGROUP_SHUFFLE_BIT |
				RenderingDeviceCommons::SubgroupOperations::SUBGROUP_SHUFFLE_RELATIVE_BIT |
				RenderingDeviceCommons::SubgroupOperations::SUBGROUP_QUAD_BIT |
				RenderingDeviceCommons::SubgroupOperations::SUBGROUP_ARITHMETIC_BIT |
				RenderingDeviceCommons::SubgroupOperations::SUBGROUP_CLUSTERED_BIT);
	}
}

void RenderingDeviceDriverD3D12::_debug_message_func(D3D12_MESSAGE_CATEGORY p_category, D3D12_MESSAGE_SEVERITY p_severity, D3D12_MESSAGE_ID p_id, LPCSTR p_description, void *p_context) {
	String type_string;
	switch (p_category) {
		case D3D12_MESSAGE_CATEGORY_APPLICATION_DEFINED:
			type_string = "APPLICATION_DEFINED";
			break;
		case D3D12_MESSAGE_CATEGORY_MISCELLANEOUS:
			type_string = "MISCELLANEOUS";
			break;
		case D3D12_MESSAGE_CATEGORY_INITIALIZATION:
			type_string = "INITIALIZATION";
			break;
		case D3D12_MESSAGE_CATEGORY_CLEANUP:
			type_string = "CLEANUP";
			break;
		case D3D12_MESSAGE_CATEGORY_COMPILATION:
			type_string = "COMPILATION";
			break;
		case D3D12_MESSAGE_CATEGORY_STATE_CREATION:
			type_string = "STATE_CREATION";
			break;
		case D3D12_MESSAGE_CATEGORY_STATE_SETTING:
			type_string = "STATE_SETTING";
			break;
		case D3D12_MESSAGE_CATEGORY_STATE_GETTING:
			type_string = "STATE_GETTING";
			break;
		case D3D12_MESSAGE_CATEGORY_RESOURCE_MANIPULATION:
			type_string = "RESOURCE_MANIPULATION";
			break;
		case D3D12_MESSAGE_CATEGORY_EXECUTION:
			type_string = "EXECUTION";
			break;
		case D3D12_MESSAGE_CATEGORY_SHADER:
			type_string = "SHADER";
			break;
	}

	String error_message(type_string +
			" - Message Id Number: " + String::num_int64(p_id) +
			"\n\t" + p_description);

	// Convert D3D12 severity to our own log macros.
	switch (p_severity) {
		case D3D12_MESSAGE_SEVERITY_MESSAGE:
			print_verbose(error_message);
			break;
		case D3D12_MESSAGE_SEVERITY_INFO:
			print_line(error_message);
			break;
		case D3D12_MESSAGE_SEVERITY_WARNING:
			WARN_PRINT(error_message);
			break;
		case D3D12_MESSAGE_SEVERITY_ERROR:
		case D3D12_MESSAGE_SEVERITY_CORRUPTION:
			ERR_PRINT(error_message);
			CRASH_COND_MSG(Engine::get_singleton()->is_abort_on_gpu_errors_enabled(),
					"Crashing, because abort on GPU errors is enabled.");
			break;
	}
}

/******************/
/**** RESOURCE ****/
/******************/

static const D3D12_RESOURCE_DIMENSION RD_TEXTURE_TYPE_TO_D3D12_RESOURCE_DIMENSION[RDD::TEXTURE_TYPE_MAX] = {
	D3D12_RESOURCE_DIMENSION_TEXTURE1D,
	D3D12_RESOURCE_DIMENSION_TEXTURE2D,
	D3D12_RESOURCE_DIMENSION_TEXTURE3D,
	D3D12_RESOURCE_DIMENSION_TEXTURE2D,
	D3D12_RESOURCE_DIMENSION_TEXTURE1D,
	D3D12_RESOURCE_DIMENSION_TEXTURE2D,
	D3D12_RESOURCE_DIMENSION_TEXTURE2D,
};

void RenderingDeviceDriverD3D12::_resource_transition_batch(CommandBufferInfo *p_command_buffer, ResourceInfo *p_resource, uint32_t p_subresource, uint32_t p_num_planes, D3D12_RESOURCE_STATES p_new_state) {
	DEV_ASSERT(p_subresource != UINT32_MAX); // We don't support an "all-resources" command here.

	ResourceInfo::States *res_states = p_resource->states_ptr;
	D3D12_RESOURCE_STATES *curr_state = &res_states->subresource_states[p_subresource];

	// Transitions can be considered redundant if the current state has all the bits of the new state.
	// This check does not apply to the common state however, which must resort to checking if the state is the same (0).
	bool any_state_is_common = *curr_state == D3D12_RESOURCE_STATE_COMMON || p_new_state == D3D12_RESOURCE_STATE_COMMON;
	bool redundant_transition = any_state_is_common ? *curr_state == p_new_state : ((*curr_state) & p_new_state) == p_new_state;
	if (redundant_transition) {
		bool just_written = *curr_state == D3D12_RESOURCE_STATE_UNORDERED_ACCESS || *curr_state == D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE;
		bool needs_uav_barrier = just_written && res_states->last_batch_with_uav_barrier != p_command_buffer->res_barriers_batch;
		if (needs_uav_barrier) {
			if (p_command_buffer->res_barriers.size() < p_command_buffer->res_barriers_count + 1) {
				p_command_buffer->res_barriers.resize(p_command_buffer->res_barriers_count + 1);
			}
			p_command_buffer->res_barriers[p_command_buffer->res_barriers_count] = CD3DX12_RESOURCE_BARRIER::UAV(p_resource->resource);
			p_command_buffer->res_barriers_count++;
			res_states->last_batch_with_uav_barrier = p_command_buffer->res_barriers_batch;
		}
	} else {
		uint64_t subres_mask_piece = ((uint64_t)1 << (p_subresource & 0b111111));
		uint8_t subres_qword = p_subresource >> 6;

		if (p_command_buffer->res_barriers_requests.has(res_states)) {
			BarrierRequest &br = p_command_buffer->res_barriers_requests.get(res_states);
			DEV_ASSERT(br.dx_resource == p_resource->resource);
			DEV_ASSERT(br.subres_mask_qwords == STEPIFY(res_states->subresource_states.size(), 64) / 64);
			DEV_ASSERT(br.planes == p_num_planes);

			// First, find if the subresource already has a barrier scheduled.
			uint8_t curr_group_idx = 0;
			bool same_transition_scheduled = false;
			for (curr_group_idx = 0; curr_group_idx < br.groups_count; curr_group_idx++) {
				if (unlikely(br.groups[curr_group_idx].states == BarrierRequest::DELETED_GROUP)) {
					continue;
				}
				if ((br.groups[curr_group_idx].subres_mask[subres_qword] & subres_mask_piece)) {
					uint32_t state_mask = br.groups[curr_group_idx].states;
					same_transition_scheduled = (state_mask & (uint32_t)p_new_state) == (uint32_t)p_new_state;
					break;
				}
			}
			if (!same_transition_scheduled) {
				bool subres_already_there = curr_group_idx != br.groups_count;
				D3D12_RESOURCE_STATES final_states = {};
				if (subres_already_there) {
					final_states = br.groups[curr_group_idx].states;
					final_states |= p_new_state;
					bool subres_alone = true;
					for (uint8_t i = 0; i < br.subres_mask_qwords; i++) {
						if (i == subres_qword) {
							if (br.groups[curr_group_idx].subres_mask[i] != subres_mask_piece) {
								subres_alone = false;
								break;
							}
						} else {
							if (br.groups[curr_group_idx].subres_mask[i] != 0) {
								subres_alone = false;
								break;
							}
						}
					}
					bool relocated = false;
					if (subres_alone) {
						// Subresource is there by itself.
						for (uint8_t i = 0; i < br.groups_count; i++) {
							if (unlikely(i == curr_group_idx)) {
								continue;
							}
							if (unlikely(br.groups[i].states == BarrierRequest::DELETED_GROUP)) {
								continue;
							}
							// There's another group with the final states; relocate to it.
							if (br.groups[i].states == final_states) {
								br.groups[curr_group_idx].subres_mask[subres_qword] &= ~subres_mask_piece;
								relocated = true;
								break;
							}
						}
						if (relocated) {
							// Let's delete the group where it used to be by itself.
							if (curr_group_idx == br.groups_count - 1) {
								br.groups_count--;
							} else {
								br.groups[curr_group_idx].states = BarrierRequest::DELETED_GROUP;
							}
						} else {
							// Its current group, where it's alone, can extend its states.
							br.groups[curr_group_idx].states = final_states;
						}
					} else {
						// Already there, but not by itself and the state mask is different, so it now belongs to a different group.
						br.groups[curr_group_idx].subres_mask[subres_qword] &= ~subres_mask_piece;
						subres_already_there = false;
					}
				} else {
					final_states = p_new_state;
				}
				if (!subres_already_there) {
					// See if it fits exactly the states of some of the groups to fit it there.
					for (uint8_t i = 0; i < br.groups_count; i++) {
						if (unlikely(i == curr_group_idx)) {
							continue;
						}
						if (unlikely(br.groups[i].states == BarrierRequest::DELETED_GROUP)) {
							continue;
						}
						if (br.groups[i].states == final_states) {
							br.groups[i].subres_mask[subres_qword] |= subres_mask_piece;
							subres_already_there = true;
							break;
						}
					}
					if (!subres_already_there) {
						// Add a new group to accommodate this subresource.
						uint8_t group_to_fill = 0;
						if (br.groups_count < BarrierRequest::MAX_GROUPS) {
							// There are still free groups.
							group_to_fill = br.groups_count;
							br.groups_count++;
						} else {
							// Let's try to take over a deleted one.
							for (; group_to_fill < br.groups_count; group_to_fill++) {
								if (unlikely(br.groups[group_to_fill].states == BarrierRequest::DELETED_GROUP)) {
									break;
								}
							}
							CRASH_COND(group_to_fill == br.groups_count);
						}

						br.groups[group_to_fill].states = final_states;
						for (uint8_t i = 0; i < br.subres_mask_qwords; i++) {
							if (unlikely(i == subres_qword)) {
								br.groups[group_to_fill].subres_mask[i] = subres_mask_piece;
							} else {
								br.groups[group_to_fill].subres_mask[i] = 0;
							}
						}
					}
				}
			}
		} else {
			BarrierRequest &br = p_command_buffer->res_barriers_requests[res_states];
			br.dx_resource = p_resource->resource;
			br.subres_mask_qwords = STEPIFY(p_resource->states_ptr->subresource_states.size(), 64) / 64;
			CRASH_COND(p_resource->states_ptr->subresource_states.size() > BarrierRequest::MAX_SUBRESOURCES);
			br.planes = p_num_planes;
			br.groups[0].states = p_new_state;
			for (uint8_t i = 0; i < br.subres_mask_qwords; i++) {
				if (unlikely(i == subres_qword)) {
					br.groups[0].subres_mask[i] = subres_mask_piece;
				} else {
					br.groups[0].subres_mask[i] = 0;
				}
			}
			br.groups_count = 1;
		}
	}
}

// Legacy barriers only. On a COPY command list a texture must stay in COMMON: the copy promotes it implicitly
// and it decays back to COMMON once executed, so an explicit transition is invalid and must not be tracked.
bool RenderingDeviceDriverD3D12::_texture_copy_promotes_implicitly(CommandBufferInfo *p_command_buffer, ResourceInfo *p_texture, uint32_t p_subresource) const {
	if (p_command_buffer->list_type != D3D12_COMMAND_LIST_TYPE_COPY) {
		return false;
	}
	const TightLocalVector<D3D12_RESOURCE_STATES> &states = p_texture->states_ptr->subresource_states;
	// Planes are tracked together: a plane slice maps back onto its mip/layer entry.
	return states[p_subresource % states.size()] == D3D12_RESOURCE_STATE_COMMON;
}

void RenderingDeviceDriverD3D12::_resource_transitions_flush(CommandBufferInfo *p_command_buffer) {
	for (const KeyValue<ResourceInfo::States *, BarrierRequest> &E : p_command_buffer->res_barriers_requests) {
		ResourceInfo::States *res_states = E.key;
		const BarrierRequest &br = E.value;

		uint32_t num_subresources = res_states->subresource_states.size();

		// When there's not a lot of subresources, the empirical finding is that it's better
		// to avoid attempting the single-barrier optimization.
		static const uint32_t SINGLE_BARRIER_ATTEMPT_MAX_NUM_SUBRESOURCES = 48;

		bool may_do_single_barrier = br.groups_count == 1 && num_subresources * br.planes >= SINGLE_BARRIER_ATTEMPT_MAX_NUM_SUBRESOURCES;
		if (may_do_single_barrier) {
			// A single group means we may be able to do a single all-subresources barrier.

			{
				// First requisite is that all subresources are involved.

				uint8_t subres_mask_full_qwords = num_subresources / 64;
				for (uint32_t i = 0; i < subres_mask_full_qwords; i++) {
					if (br.groups[0].subres_mask[i] != UINT64_MAX) {
						may_do_single_barrier = false;
						break;
					}
				}
				if (may_do_single_barrier) {
					if (num_subresources % 64) {
						DEV_ASSERT(br.subres_mask_qwords == subres_mask_full_qwords + 1);
						uint64_t mask_tail_qword = 0;
						for (uint8_t i = 0; i < num_subresources % 64; i++) {
							mask_tail_qword |= ((uint64_t)1 << i);
						}
						if ((br.groups[0].subres_mask[subres_mask_full_qwords] & mask_tail_qword) != mask_tail_qword) {
							may_do_single_barrier = false;
						}
					}
				}
			}

			if (may_do_single_barrier) {
				// Second requisite is that the source state is the same for all.

				for (uint32_t i = 1; i < num_subresources; i++) {
					if (res_states->subresource_states[i] != res_states->subresource_states[0]) {
						may_do_single_barrier = false;
						break;
					}
				}

				if (may_do_single_barrier) {
					// Hurray!, we can do a single barrier (plus maybe a UAV one, too).

					bool just_written = res_states->subresource_states[0] == D3D12_RESOURCE_STATE_UNORDERED_ACCESS || res_states->subresource_states[0] == D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE;
					bool needs_uav_barrier = just_written && res_states->last_batch_with_uav_barrier != p_command_buffer->res_barriers_batch;

					uint32_t needed_barriers = (needs_uav_barrier ? 1 : 0) + 1;
					if (p_command_buffer->res_barriers.size() < p_command_buffer->res_barriers_count + needed_barriers) {
						p_command_buffer->res_barriers.resize(p_command_buffer->res_barriers_count + needed_barriers);
					}

					if (needs_uav_barrier) {
						p_command_buffer->res_barriers[p_command_buffer->res_barriers_count] = CD3DX12_RESOURCE_BARRIER::UAV(br.dx_resource);
						p_command_buffer->res_barriers_count++;
						res_states->last_batch_with_uav_barrier = p_command_buffer->res_barriers_batch;
					}

					if (res_states->subresource_states[0] != br.groups[0].states) {
						p_command_buffer->res_barriers[p_command_buffer->res_barriers_count] = CD3DX12_RESOURCE_BARRIER::Transition(br.dx_resource, res_states->subresource_states[0], br.groups[0].states, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES);
						p_command_buffer->res_barriers_count++;
					}

					for (uint32_t i = 0; i < num_subresources; i++) {
						res_states->subresource_states[i] = br.groups[0].states;
					}
				}
			}
		}

		if (!may_do_single_barrier) {
			for (uint8_t i = 0; i < br.groups_count; i++) {
				const BarrierRequest::Group &g = E.value.groups[i];

				if (unlikely(g.states == BarrierRequest::DELETED_GROUP)) {
					continue;
				}

				uint32_t subresource = 0;
				do {
					uint64_t subres_mask_piece = ((uint64_t)1 << (subresource % 64));
					uint8_t subres_qword = subresource / 64;

					if (likely(g.subres_mask[subres_qword] == 0)) {
						subresource += 64;
						continue;
					}

					if (likely(!(g.subres_mask[subres_qword] & subres_mask_piece))) {
						subresource++;
						continue;
					}

					D3D12_RESOURCE_STATES *curr_state = &res_states->subresource_states[subresource];

					bool just_written = *curr_state == D3D12_RESOURCE_STATE_UNORDERED_ACCESS || *curr_state == D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE;
					bool needs_uav_barrier = just_written && res_states->last_batch_with_uav_barrier != p_command_buffer->res_barriers_batch;

					uint32_t needed_barriers = (needs_uav_barrier ? 1 : 0) + br.planes;
					if (p_command_buffer->res_barriers.size() < p_command_buffer->res_barriers_count + needed_barriers) {
						p_command_buffer->res_barriers.resize(p_command_buffer->res_barriers_count + needed_barriers);
					}

					if (needs_uav_barrier) {
						p_command_buffer->res_barriers[p_command_buffer->res_barriers_count] = CD3DX12_RESOURCE_BARRIER::UAV(br.dx_resource);
						p_command_buffer->res_barriers_count++;
						res_states->last_batch_with_uav_barrier = p_command_buffer->res_barriers_batch;
					}

					if (*curr_state != g.states) {
						for (uint8_t k = 0; k < br.planes; k++) {
							p_command_buffer->res_barriers[p_command_buffer->res_barriers_count] = CD3DX12_RESOURCE_BARRIER::Transition(br.dx_resource, *curr_state, g.states, subresource + k * num_subresources);
							p_command_buffer->res_barriers_count++;
						}
					}

					*curr_state = g.states;

					subresource++;
				} while (subresource < num_subresources);
			}
		}
	}

	if (p_command_buffer->res_barriers_count) {
		p_command_buffer->cmd_list->ResourceBarrier(p_command_buffer->res_barriers_count, p_command_buffer->res_barriers.ptr());
		p_command_buffer->res_barriers_requests.clear();
	}

	p_command_buffer->res_barriers_count = 0;
	p_command_buffer->res_barriers_batch++;
}

/*****************/
/**** BUFFERS ****/
/*****************/

// Half of D3D12MA_DEFAULT_BLOCK_SIZE, the largest heap of a custom pool made with POOL_DESC::BlockSize 0.
static const uint64_t RAYTRACING_POOL_COMMITTED_MIN_SIZE = 32ull * 1024 * 1024;

RDD::BufferID RenderingDeviceDriverD3D12::buffer_create(uint64_t p_size, BitField<BufferUsageBits> p_usage, MemoryAllocationType p_allocation_type, uint64_t p_frames_drawn) {
	uint32_t alignment = D3D12_RAW_UAV_SRV_BYTE_ALIGNMENT; // 16 bytes is reasonable.
	if (p_usage.has_flag(BUFFER_USAGE_UNIFORM_BIT)) {
		// 256 bytes is absurd. Only use it when required.
		alignment = D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT;
	}

	// We don't have VMA like in Vulkan, that takes care of the details. We must align the size.
	p_size = STEPIFY(p_size, alignment);

	const size_t original_size = p_size;
	if (p_usage.has_flag(BUFFER_USAGE_DYNAMIC_PERSISTENT_BIT)) {
		p_size = p_size * frames.size();
	}

	// A buffer read through a GPU pointer is reached through a raw UAV, created on the first buffer_get_device_address().
	// Upstream refuses such a buffer at creation where GPU pointers are unsupported; here only reading its address fails,
	// as the fork's callers ask for the bit before knowing whether ray tracing runs.
	const bool buffer_device_address = p_usage.has_flag(RDD::BUFFER_USAGE_DEVICE_ADDRESS_BIT) && shader_capabilities.heap_indexing;

	// D3D12MA places every allocation at a multiple of D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT (its default alignment).
	// With tight alignment a buffer takes only its own size, so a smaller one would leave a hole after it that no other
	// buffer can use: thousands of them stayed in the heaps' free lists (Solfarer: 13,500 holes of 128 bytes), and every
	// allocation walked them, 50 to 100 us each.
	CD3DX12_RESOURCE_DESC1 resource_desc = CD3DX12_RESOURCE_DESC1::Buffer(STEPIFY(p_size, D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT));
	if (p_usage.has_flag(RDD::BUFFER_USAGE_STORAGE_BIT) || buffer_device_address) {
		resource_desc.Flags |= D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
	} else if (!p_usage.has_flag(BUFFER_USAGE_SHADER_BINDING_TABLE_BIT) && !p_usage.has_flag(RDD::BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT) && !p_usage.has_flag(RDD::BUFFER_USAGE_OPACITY_MICROMAP_BUILD_INPUT_READ_ONLY_BIT)) {
		resource_desc.Flags |= D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE;
	}

	if (p_usage.has_flag(RDD::BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT)) {
		resource_desc.Flags |= D3D12_RESOURCE_FLAG_RAYTRACING_ACCELERATION_STRUCTURE;
	}

	D3D12MA::ALLOCATION_DESC allocation_desc = {};
	allocation_desc.HeapType = D3D12_HEAP_TYPE_DEFAULT;
	D3D12_RESOURCE_STATES initial_state = D3D12_RESOURCE_STATE_COMMON;
	switch (p_allocation_type) {
		case MEMORY_ALLOCATION_TYPE_CPU: {
			bool is_src = p_usage.has_flag(BUFFER_USAGE_TRANSFER_FROM_BIT);
			bool is_dst = p_usage.has_flag(BUFFER_USAGE_TRANSFER_TO_BIT);
			if (is_src && !is_dst) {
				// Looks like a staging buffer: CPU maps, writes sequentially, then GPU copies to VRAM.
				if (buffer_device_address) {
					// Use the custom UPLOAD pool to bypass the runtime validation that prevents ALLOW_UNORDERED_ACCESS from being used.
					allocation_desc.CustomPool = custom_upload_pool.Get();
				} else {
					allocation_desc.HeapType = D3D12_HEAP_TYPE_UPLOAD;
				}
				initial_state = D3D12_RESOURCE_STATE_GENERIC_READ;
			}
			if (is_dst && !is_src) {
				// Looks like a readback buffer: GPU copies from VRAM, then CPU maps and reads.
				if (buffer_device_address) {
					// Use the custom READBACK pool to bypass the runtime validation that prevents ALLOW_UNORDERED_ACCESS from being used.
					allocation_desc.CustomPool = custom_readback_pool.Get();
				} else {
					allocation_desc.HeapType = D3D12_HEAP_TYPE_READBACK;
				}
				initial_state = D3D12_RESOURCE_STATE_COPY_DEST;
			}
		} break;
		case MEMORY_ALLOCATION_TYPE_GPU: {
			// Use default parameters.
			if (p_usage.has_flag(BUFFER_USAGE_DYNAMIC_PERSISTENT_BIT)) {
				allocation_desc.HeapType = dynamic_persistent_upload_heap;

				// D3D12_HEAP_TYPE_UPLOAD mandates D3D12_RESOURCE_STATE_GENERIC_READ.
				if (dynamic_persistent_upload_heap == D3D12_HEAP_TYPE_UPLOAD) {
					initial_state = D3D12_RESOURCE_STATE_GENERIC_READ;
				}

				// We can't use STORAGE for write access, just for read.
				resource_desc.Flags = resource_desc.Flags & ~D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
			}
			if (p_usage.has_flag(RDD::BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT)) {
				initial_state = D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE;
			}
			if (raytracing_pool && !p_usage.has_flag(BUFFER_USAGE_DYNAMIC_PERSISTENT_BIT) && (p_usage.has_flag(RDD::BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT) || p_usage.has_flag(RDD::BUFFER_USAGE_RAYTRACING_POOL_BIT))) {
				// A default heap pool: never the persistently mapped buffers above.
				allocation_desc.CustomPool = p_usage.has_flag(RDD::BUFFER_USAGE_RAYTRACING_TRANSIENT_POOL_BIT) ? raytracing_transient_pool.Get() : raytracing_pool.Get();
				// The default pools commit a resource above half of their 64 MB heaps (D3D12MA's CalcAllocationParams()
				// heuristic); custom pools do not, and would place it in a heap of its own of up to twice its size.
				if (resource_desc.Width > RAYTRACING_POOL_COMMITTED_MIN_SIZE) {
					allocation_desc.Flags = (D3D12MA::ALLOCATION_FLAGS)(allocation_desc.Flags | D3D12MA::ALLOCATION_FLAG_COMMITTED);
				}
			}
		} break;
		case MEMORY_ALLOCATION_TYPE_GPU_MAPPABLE: {
			if (misc_features_support.gpu_upload_heap_supported) {
				allocation_desc.HeapType = D3D12_HEAP_TYPE_GPU_UPLOAD;
			} else if (misc_features_support.uma_supported) {
				allocation_desc.CustomPool = custom_upload_pool.Get();
			} else {
				ERR_FAIL_V_MSG(BufferID(), "GPU mappable buffers are unsupported on this device.");
			}
		} break;
	}

	ComPtr<ID3D12Resource> buffer;
	ComPtr<D3D12MA::Allocation> allocation;
	HRESULT res;
	if (barrier_capabilities.enhanced_barriers_supported) {
		res = allocator->CreateResource3(
				&allocation_desc,
				&resource_desc,
				D3D12_BARRIER_LAYOUT_UNDEFINED,
				nullptr,
				0,
				nullptr,
				allocation.GetAddressOf(),
				IID_PPV_ARGS(buffer.GetAddressOf()));
	} else {
		res = allocator->CreateResource(
				&allocation_desc,
				reinterpret_cast<const D3D12_RESOURCE_DESC *>(&resource_desc),
				initial_state,
				nullptr,
				allocation.GetAddressOf(),
				IID_PPV_ARGS(buffer.GetAddressOf()));
	}

	ERR_FAIL_COND_V_MSG(!SUCCEEDED(res), BufferID(), "Can't create buffer of size: " + itos(p_size) + ", error " + vformat("0x%08ux", (uint64_t)res) + ".");

	// Bookkeep.

	BufferInfo *buf_info;
	if (p_usage.has_flag(BUFFER_USAGE_DYNAMIC_PERSISTENT_BIT)) {
		void *persistent_ptr = nullptr;
		res = buffer->Map(0, &VOID_RANGE, &persistent_ptr);
		ERR_FAIL_COND_V_MSG(!SUCCEEDED(res), BufferID(), "Map failed with error " + vformat("0x%08ux", (uint64_t)res) + ".");

		BufferDynamicInfo *dyn_buffer = VersatileResource::allocate<BufferDynamicInfo>(resources_allocator);
		buf_info = dyn_buffer;
#ifdef DEBUG_ENABLED
		dyn_buffer->last_frame_mapped = p_frames_drawn - 1ul;
#endif
		dyn_buffer->frame_idx = 0u;
		dyn_buffer->persistent_ptr = (uint8_t *)persistent_ptr;
	} else {
		buf_info = VersatileResource::allocate<BufferInfo>(resources_allocator);
	}
	buf_info->resource = buffer.Get();
	buf_info->owner_info.resource = buffer;
	buf_info->owner_info.allocation = allocation;
	buf_info->owner_info.states.subresource_states.push_back(initial_state);
	buf_info->states_ptr = &buf_info->owner_info.states;
	buf_info->gpu_virtual_address = buffer->GetGPUVirtualAddress();
	buf_info->size = original_size;
	buf_info->flags.is_dynamic = p_usage.has_flag(BUFFER_USAGE_DYNAMIC_PERSISTENT_BIT);

	return BufferID(buf_info);
}

bool RenderingDeviceDriverD3D12::buffer_set_texel_format(BufferID p_buffer, DataFormat p_format) {
	BufferInfo *buf_info = (BufferInfo *)p_buffer.id;
	buf_info->texel_format = p_format;
	return true;
}

void RenderingDeviceDriverD3D12::buffer_free(BufferID p_buffer) {
	BufferInfo *buf_info = (BufferInfo *)p_buffer.id;
	if (buf_info->has_device_address_descriptor) {
		device_address_descriptor_count--;
		resource_descriptor_heap.free(buf_info->device_address_descriptor);
	}
	if (buf_info->is_dynamic()) {
		buf_info->resource->Unmap(0, &VOID_RANGE);
		VersatileResource::free(resources_allocator, (BufferDynamicInfo *)buf_info);
	} else {
		VersatileResource::free(resources_allocator, buf_info);
	}
}

uint64_t RenderingDeviceDriverD3D12::buffer_get_allocation_size(BufferID p_buffer) {
	const BufferInfo *buf_info = (const BufferInfo *)p_buffer.id;
	return buf_info->owner_info.allocation ? buf_info->owner_info.allocation->GetSize() : 0;
}

uint8_t *RenderingDeviceDriverD3D12::buffer_map(BufferID p_buffer) {
	const BufferInfo *buf_info = (const BufferInfo *)p_buffer.id;
	void *data_ptr = nullptr;
	// Map's pReadRange / Unmap's pWrittenRange: the CPU reads a READBACK buffer and writes the others (UPLOAD staging).
	// nullptr is the whole buffer; VOID_RANGE told the runtime that nothing was read.
	HRESULT res = buf_info->resource->Map(0, _buffer_is_readback(buf_info) ? nullptr : &VOID_RANGE, &data_ptr);
	ERR_FAIL_COND_V_MSG(!SUCCEEDED(res), nullptr, "Map failed with error " + vformat("0x%08ux", (uint64_t)res) + ".");
	return (uint8_t *)data_ptr;
}

void RenderingDeviceDriverD3D12::buffer_unmap(BufferID p_buffer) {
	const BufferInfo *buf_info = (const BufferInfo *)p_buffer.id;
	buf_info->resource->Unmap(0, _buffer_is_readback(buf_info) ? &VOID_RANGE : nullptr);
}

bool RenderingDeviceDriverD3D12::_buffer_is_readback(const BufferInfo *p_buf_info) {
	D3D12_HEAP_PROPERTIES heap_properties = {};
	if (FAILED(p_buf_info->resource->GetHeapProperties(&heap_properties, nullptr))) {
		return false;
	}
	return heap_properties.Type == D3D12_HEAP_TYPE_READBACK || (heap_properties.Type == D3D12_HEAP_TYPE_CUSTOM && heap_properties.CPUPageProperty == D3D12_CPU_PAGE_PROPERTY_WRITE_BACK);
}

uint8_t *RenderingDeviceDriverD3D12::buffer_persistent_map_advance(BufferID p_buffer, uint64_t p_frames_drawn) {
	BufferDynamicInfo *buf_info = (BufferDynamicInfo *)p_buffer.id;
	ERR_FAIL_COND_V_MSG(!buf_info->is_dynamic(), nullptr, "Buffer must have BUFFER_USAGE_DYNAMIC_PERSISTENT_BIT. Use buffer_map() instead.");
#ifdef DEBUG_ENABLED
	ERR_FAIL_COND_V_MSG(buf_info->last_frame_mapped == p_frames_drawn, nullptr, "Buffers with BUFFER_USAGE_DYNAMIC_PERSISTENT_BIT must only be mapped once per frame. Otherwise there could be race conditions with the GPU. Amalgamate all data uploading into one map(), use an extra buffer or remove the bit.");
	buf_info->last_frame_mapped = p_frames_drawn;
#endif
	buf_info->frame_idx = (buf_info->frame_idx + 1u) % frames.size();
	return buf_info->persistent_ptr + buf_info->frame_idx * buf_info->size;
}

uint64_t RenderingDeviceDriverD3D12::buffer_get_dynamic_offsets(Span<BufferID> p_buffers) {
	uint64_t mask = 0u;
	uint64_t shift = 0u;

	for (const BufferID &buf : p_buffers) {
		const BufferInfo *buf_info = (const BufferInfo *)buf.id;
		if (!buf_info->is_dynamic()) {
			continue;
		}
		const BufferDynamicInfo *dyn_buf = (const BufferDynamicInfo *)buf.id;
		mask |= dyn_buf->frame_idx << shift;
		// We can encode the frame index in 2 bits since frame_count won't be > 4.
		shift += 2UL;
	}

	return mask;
}

uint64_t RenderingDeviceDriverD3D12::buffer_get_device_address(BufferID p_buffer) {
	// Shaders cannot dereference a D3D12 GPU virtual address. A GPU pointer is the index of a raw UAV of the buffer in the
	// shader-visible heap, shifted by 32 bits, plus an offset in the low bits, as Mesa's DXIL lowering of
	// SPV_KHR_physical_storage_buffer reads it (createHandleFromHeap, SM 6.6). A raw SRV of the buffer follows the UAV:
	// loads from a readonly buffer_reference block go through it (read_only_buffer_device_addresses_as_srvs), as reads of
	// a readonly storage buffer binding do.
	ERR_FAIL_COND_V_MSG(!shader_capabilities.heap_indexing, 0, "D3D12: buffer device addresses need resource binding tier 3 and Shader Model 6.6.");
	BufferInfo *buf_info = (BufferInfo *)p_buffer.id;
	if (!buf_info->has_device_address_descriptor) {
		ERR_FAIL_COND_V_MSG(!(buf_info->resource->GetDesc().Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS), 0, "D3D12: the device address of a buffer in CPU or upload memory cannot be read by shaders.");
		ERR_FAIL_COND_V(resource_descriptor_heap.allocate_pair(buf_info->device_address_descriptor) != OK, 0);

		const UINT num_elements = (UINT)(buf_info->resource->GetDesc().Width / 4);
		D3D12_UNORDERED_ACCESS_VIEW_DESC uav_desc = {};
		uav_desc.Format = DXGI_FORMAT_R32_TYPELESS;
		uav_desc.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
		uav_desc.Buffer.FirstElement = 0;
		uav_desc.Buffer.NumElements = num_elements;
		uav_desc.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
		device->CreateUnorderedAccessView(buf_info->resource, nullptr, &uav_desc, buf_info->device_address_descriptor.cpu_handle);

		D3D12_SHADER_RESOURCE_VIEW_DESC srv_desc = {};
		srv_desc.Format = DXGI_FORMAT_R32_TYPELESS;
		srv_desc.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
		srv_desc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
		srv_desc.Buffer.FirstElement = 0;
		srv_desc.Buffer.NumElements = num_elements;
		srv_desc.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
		device->CreateShaderResourceView(buf_info->resource, &srv_desc, get_cpu_handle(buf_info->device_address_descriptor.cpu_handle, 1, resource_descriptor_heap.increment_size));
		buf_info->has_device_address_descriptor = true;
		device_address_descriptor_count++;
	}
	const uint64_t heap_index = (buf_info->device_address_descriptor.gpu_handle.ptr - resource_descriptor_heap.gpu_handle.ptr) / resource_descriptor_heap.increment_size;
	// Upstream also tags bits 56-63 with 0xD3; Mesa's dxil_spirv_nir_lower_buffer_device_address reads only the index.
	return heap_index << 32;
}

/*****************/
/**** TEXTURE ****/
/*****************/

static const D3D12_SRV_DIMENSION RD_TEXTURE_TYPE_TO_D3D12_VIEW_DIMENSION_FOR_SRV[RDD::TEXTURE_TYPE_MAX] = {
	D3D12_SRV_DIMENSION_TEXTURE1D,
	D3D12_SRV_DIMENSION_TEXTURE2D,
	D3D12_SRV_DIMENSION_TEXTURE3D,
	D3D12_SRV_DIMENSION_TEXTURECUBE,
	D3D12_SRV_DIMENSION_TEXTURE1DARRAY,
	D3D12_SRV_DIMENSION_TEXTURE2DARRAY,
	D3D12_SRV_DIMENSION_TEXTURECUBEARRAY,
};

static const D3D12_SRV_DIMENSION RD_TEXTURE_TYPE_TO_D3D12_VIEW_DIMENSION_FOR_SRV_MS[RDD::TEXTURE_TYPE_MAX] = {
	D3D12_SRV_DIMENSION_UNKNOWN,
	D3D12_SRV_DIMENSION_TEXTURE2DMS,
	D3D12_SRV_DIMENSION_UNKNOWN,
	D3D12_SRV_DIMENSION_UNKNOWN,
	D3D12_SRV_DIMENSION_UNKNOWN,
	D3D12_SRV_DIMENSION_TEXTURE2DMSARRAY,
	D3D12_SRV_DIMENSION_UNKNOWN,
};

static const D3D12_UAV_DIMENSION RD_TEXTURE_TYPE_TO_D3D12_VIEW_DIMENSION_FOR_UAV[RDD::TEXTURE_TYPE_MAX] = {
	D3D12_UAV_DIMENSION_TEXTURE1D,
	D3D12_UAV_DIMENSION_TEXTURE2D,
	D3D12_UAV_DIMENSION_TEXTURE3D,
	D3D12_UAV_DIMENSION_TEXTURE2DARRAY,
	D3D12_UAV_DIMENSION_TEXTURE1DARRAY,
	D3D12_UAV_DIMENSION_TEXTURE2DARRAY,
	D3D12_UAV_DIMENSION_TEXTURE2DARRAY,
};

// Bit n set means (1 << n) samples are supported, matching TextureSamples.
uint32_t RenderingDeviceDriverD3D12::_find_common_supported_sample_counts_mask(VectorView<DXGI_FORMAT> p_formats) {
	uint32_t common = UINT32_MAX;

	MutexLock lock(format_sample_counts_mask_cache_mutex);
	for (uint32_t i = 0; i < p_formats.size(); i++) {
		if (format_sample_counts_mask_cache.has(p_formats[i])) {
			common &= format_sample_counts_mask_cache[p_formats[i]];
		} else {
			D3D12_FEATURE_DATA_MULTISAMPLE_QUALITY_LEVELS msql = {};
			msql.Format = p_formats[i];
			uint32_t mask = 0;
			for (int samples = 1 << (TEXTURE_SAMPLES_MAX - 1); samples >= 1; samples /= 2) {
				msql.SampleCount = (UINT)samples;
				HRESULT res = device->CheckFeatureSupport(D3D12_FEATURE_MULTISAMPLE_QUALITY_LEVELS, &msql, sizeof(msql));
				if (SUCCEEDED(res) && msql.NumQualityLevels) {
					int bit = Math::get_shift_from_power_of_2((uint32_t)samples);
					ERR_FAIL_COND_V(bit == -1, 1);
					mask |= (uint32_t)(1 << bit);
				}
			}
			format_sample_counts_mask_cache.insert(p_formats[i], mask);
			common &= mask;
		}
	}
	// No formats: 1x only.
	return common == UINT32_MAX ? 1 : common;
}

uint32_t RenderingDeviceDriverD3D12::_find_max_common_supported_sample_count(VectorView<DXGI_FORMAT> p_formats) {
	uint32_t mask = _find_common_supported_sample_counts_mask(p_formats);
	// nearest_shift() returns the highest set bit index plus 1.
	return mask ? ((uint32_t)1 << (Math::nearest_shift(mask) - 1)) : 1;
}

UINT RenderingDeviceDriverD3D12::_compute_component_mapping(const RDD::TextureView &p_view) {
	UINT base_swizzle = RD_TO_D3D12_FORMAT[p_view.format].swizzle;

	D3D12_SHADER_COMPONENT_MAPPING component_swizzles[TEXTURE_SWIZZLE_MAX] = {
		D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_0, // Unused.
		D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_0,
		D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_1,
		// These will be D3D12_SHADER_COMPONENT_MAPPING_FROM_MEMORY_COMPONENT_*.
		D3D12_DECODE_SHADER_4_COMPONENT_MAPPING(0, base_swizzle),
		D3D12_DECODE_SHADER_4_COMPONENT_MAPPING(1, base_swizzle),
		D3D12_DECODE_SHADER_4_COMPONENT_MAPPING(2, base_swizzle),
		D3D12_DECODE_SHADER_4_COMPONENT_MAPPING(3, base_swizzle),
	};

	return D3D12_ENCODE_SHADER_4_COMPONENT_MAPPING(
			p_view.swizzle_r == TEXTURE_SWIZZLE_IDENTITY ? component_swizzles[TEXTURE_SWIZZLE_R] : component_swizzles[p_view.swizzle_r],
			p_view.swizzle_g == TEXTURE_SWIZZLE_IDENTITY ? component_swizzles[TEXTURE_SWIZZLE_G] : component_swizzles[p_view.swizzle_g],
			p_view.swizzle_b == TEXTURE_SWIZZLE_IDENTITY ? component_swizzles[TEXTURE_SWIZZLE_B] : component_swizzles[p_view.swizzle_b],
			p_view.swizzle_a == TEXTURE_SWIZZLE_IDENTITY ? component_swizzles[TEXTURE_SWIZZLE_A] : component_swizzles[p_view.swizzle_a]);
}

UINT RenderingDeviceDriverD3D12::_compute_plane_slice(DataFormat p_format, BitField<TextureAspectBits> p_aspect_bits) {
	TextureAspect aspect = TEXTURE_ASPECT_MAX;

	if (p_aspect_bits.has_flag(TEXTURE_ASPECT_COLOR_BIT)) {
		DEV_ASSERT(aspect == TEXTURE_ASPECT_MAX);
		aspect = TEXTURE_ASPECT_COLOR;
	}
	if (p_aspect_bits.has_flag(TEXTURE_ASPECT_DEPTH_BIT)) {
		DEV_ASSERT(aspect == TEXTURE_ASPECT_MAX);
		aspect = TEXTURE_ASPECT_DEPTH;
	} else if (p_aspect_bits.has_flag(TEXTURE_ASPECT_STENCIL_BIT)) {
		DEV_ASSERT(aspect == TEXTURE_ASPECT_MAX);
		aspect = TEXTURE_ASPECT_STENCIL;
	}

	DEV_ASSERT(aspect != TEXTURE_ASPECT_MAX);

	return _compute_plane_slice(p_format, aspect);
}

UINT RenderingDeviceDriverD3D12::_compute_plane_slice(DataFormat p_format, TextureAspect p_aspect) {
	switch (p_aspect) {
		case TEXTURE_ASPECT_COLOR:
			// The plane must be 0 for the color aspect (assuming the format is a regular color one, which must be the case).
			return 0;
		case TEXTURE_ASPECT_DEPTH:
			// The plane must be 0 for the color or depth aspect
			return 0;
		case TEXTURE_ASPECT_STENCIL:
			// The plane may be 0 for the stencil aspect (if the format is stencil-only), or 1 (if the format is depth-stencil; other cases are ill).
			return format_get_plane_count(p_format) == 2 ? 1 : 0;
		default:
			DEV_ASSERT(false);
			return 0;
	}
}

UINT RenderingDeviceDriverD3D12::_compute_subresource_from_layers(TextureInfo *p_texture, const TextureSubresourceLayers &p_layers, uint32_t p_layer_offset) {
	return D3D12CalcSubresource(p_layers.mipmap, p_layers.base_layer + p_layer_offset, _compute_plane_slice(p_texture->format, p_layers.aspect), p_texture->desc.MipLevels, p_texture->desc.ArraySize());
}

void RenderingDeviceDriverD3D12::_discard_texture_subresources(const TextureInfo *p_tex_info, const CommandBufferInfo *p_cmd_buf_info) {
	uint32_t planes = 1;
	if ((p_tex_info->desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)) {
		planes = format_get_plane_count(p_tex_info->format);
	}
	D3D12_DISCARD_REGION dr = {};
	dr.NumRects = p_cmd_buf_info->render_pass_state.region_is_all ? 0 : 1;
	dr.pRects = p_cmd_buf_info->render_pass_state.region_is_all ? nullptr : &p_cmd_buf_info->render_pass_state.region_rect;
	dr.FirstSubresource = UINT_MAX;
	dr.NumSubresources = 0;
	for (uint32_t u = 0; u < planes; u++) {
		for (uint32_t v = 0; v < p_tex_info->layers; v++) {
			for (uint32_t w = 0; w < p_tex_info->mipmaps; w++) {
				UINT subresource = D3D12CalcSubresource(
						p_tex_info->base_mip + w,
						p_tex_info->base_layer + v,
						u,
						p_tex_info->desc.MipLevels,
						p_tex_info->desc.ArraySize());
				if (dr.NumSubresources == 0) {
					dr.FirstSubresource = subresource;
					dr.NumSubresources = 1;
				} else if (dr.FirstSubresource + dr.NumSubresources == subresource) {
					dr.NumSubresources++;
				} else {
					p_cmd_buf_info->cmd_list->DiscardResource(p_tex_info->resource, &dr);
					dr.FirstSubresource = subresource;
					dr.NumSubresources = 1;
				}
			}
		}
	}
	if (dr.NumSubresources) {
		p_cmd_buf_info->cmd_list->DiscardResource(p_tex_info->resource, &dr);
	}
}

bool RenderingDeviceDriverD3D12::_data_format_is_compressed(DataFormat p_format) {
	switch (p_format) {
		case DATA_FORMAT_BC1_RGB_UNORM_BLOCK:
		case DATA_FORMAT_BC1_RGB_SRGB_BLOCK:
		case DATA_FORMAT_BC1_RGBA_UNORM_BLOCK:
		case DATA_FORMAT_BC1_RGBA_SRGB_BLOCK:
		case DATA_FORMAT_BC2_UNORM_BLOCK:
		case DATA_FORMAT_BC2_SRGB_BLOCK:
		case DATA_FORMAT_BC3_UNORM_BLOCK:
		case DATA_FORMAT_BC3_SRGB_BLOCK:
		case DATA_FORMAT_BC4_UNORM_BLOCK:
		case DATA_FORMAT_BC4_SNORM_BLOCK:
		case DATA_FORMAT_BC5_UNORM_BLOCK:
		case DATA_FORMAT_BC5_SNORM_BLOCK:
		case DATA_FORMAT_BC6H_UFLOAT_BLOCK:
		case DATA_FORMAT_BC6H_SFLOAT_BLOCK:
		case DATA_FORMAT_BC7_UNORM_BLOCK:
		case DATA_FORMAT_BC7_SRGB_BLOCK:
		case DATA_FORMAT_ETC2_R8G8B8_UNORM_BLOCK:
		case DATA_FORMAT_ETC2_R8G8B8_SRGB_BLOCK:
		case DATA_FORMAT_ETC2_R8G8B8A1_UNORM_BLOCK:
		case DATA_FORMAT_ETC2_R8G8B8A1_SRGB_BLOCK:
		case DATA_FORMAT_ETC2_R8G8B8A8_UNORM_BLOCK:
		case DATA_FORMAT_ETC2_R8G8B8A8_SRGB_BLOCK:
		case DATA_FORMAT_EAC_R11_UNORM_BLOCK:
		case DATA_FORMAT_EAC_R11_SNORM_BLOCK:
		case DATA_FORMAT_EAC_R11G11_UNORM_BLOCK:
		case DATA_FORMAT_EAC_R11G11_SNORM_BLOCK:
		case DATA_FORMAT_ASTC_4x4_UNORM_BLOCK:
		case DATA_FORMAT_ASTC_4x4_SRGB_BLOCK:
		case DATA_FORMAT_ASTC_5x4_UNORM_BLOCK:
		case DATA_FORMAT_ASTC_5x4_SRGB_BLOCK:
		case DATA_FORMAT_ASTC_5x5_UNORM_BLOCK:
		case DATA_FORMAT_ASTC_5x5_SRGB_BLOCK:
		case DATA_FORMAT_ASTC_6x5_UNORM_BLOCK:
		case DATA_FORMAT_ASTC_6x5_SRGB_BLOCK:
		case DATA_FORMAT_ASTC_6x6_UNORM_BLOCK:
		case DATA_FORMAT_ASTC_6x6_SRGB_BLOCK:
		case DATA_FORMAT_ASTC_8x5_UNORM_BLOCK:
		case DATA_FORMAT_ASTC_8x5_SRGB_BLOCK:
		case DATA_FORMAT_ASTC_8x6_UNORM_BLOCK:
		case DATA_FORMAT_ASTC_8x6_SRGB_BLOCK:
		case DATA_FORMAT_ASTC_8x8_UNORM_BLOCK:
		case DATA_FORMAT_ASTC_8x8_SRGB_BLOCK:
		case DATA_FORMAT_ASTC_10x5_UNORM_BLOCK:
		case DATA_FORMAT_ASTC_10x5_SRGB_BLOCK:
		case DATA_FORMAT_ASTC_10x6_UNORM_BLOCK:
		case DATA_FORMAT_ASTC_10x6_SRGB_BLOCK:
		case DATA_FORMAT_ASTC_10x8_UNORM_BLOCK:
		case DATA_FORMAT_ASTC_10x8_SRGB_BLOCK:
		case DATA_FORMAT_ASTC_10x10_UNORM_BLOCK:
		case DATA_FORMAT_ASTC_10x10_SRGB_BLOCK:
		case DATA_FORMAT_ASTC_12x10_UNORM_BLOCK:
		case DATA_FORMAT_ASTC_12x10_SRGB_BLOCK:
		case DATA_FORMAT_ASTC_12x12_UNORM_BLOCK:
		case DATA_FORMAT_ASTC_12x12_SRGB_BLOCK:
		case DATA_FORMAT_ASTC_4x4_SFLOAT_BLOCK: // HDR variant.
		case DATA_FORMAT_ASTC_5x4_SFLOAT_BLOCK: // HDR variant.
		case DATA_FORMAT_ASTC_5x5_SFLOAT_BLOCK: // HDR variant.
		case DATA_FORMAT_ASTC_6x5_SFLOAT_BLOCK: // HDR variant.
		case DATA_FORMAT_ASTC_6x6_SFLOAT_BLOCK: // HDR variant.
		case DATA_FORMAT_ASTC_8x5_SFLOAT_BLOCK: // HDR variant.
		case DATA_FORMAT_ASTC_8x6_SFLOAT_BLOCK: // HDR variant.
		case DATA_FORMAT_ASTC_8x8_SFLOAT_BLOCK: // HDR variant.
		case DATA_FORMAT_ASTC_10x5_SFLOAT_BLOCK: // HDR variant.
		case DATA_FORMAT_ASTC_10x6_SFLOAT_BLOCK: // HDR variant.
		case DATA_FORMAT_ASTC_10x8_SFLOAT_BLOCK: // HDR variant.
		case DATA_FORMAT_ASTC_10x10_SFLOAT_BLOCK: // HDR variant.
		case DATA_FORMAT_ASTC_12x10_SFLOAT_BLOCK: // HDR variant.
		case DATA_FORMAT_ASTC_12x12_SFLOAT_BLOCK: // HDR variant.
			return true;
		default:
			return false;
	}
}

bool RenderingDeviceDriverD3D12::_unordered_access_supported_by_format(DataFormat p_format) {
	// Asked to the device: with ALLOW_UNORDERED_ACCESS "the texture format must support unordered access capabilities"
	// (D3D12_RESOURCE_FLAGS). A list of exclusions let compressed formats (BCn) through.
	D3D12_FEATURE_DATA_FORMAT_SUPPORT format_support = {};
	format_support.Format = RD_TO_D3D12_FORMAT[p_format].general_format;
	if (format_support.Format == DXGI_FORMAT_UNKNOWN) {
		return false;
	}
	if (FAILED(device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &format_support, sizeof(format_support)))) {
		return false;
	}
	return (format_support.Support1 & D3D12_FORMAT_SUPPORT1_TYPED_UNORDERED_ACCESS_VIEW);
}

RDD::TextureSamples RenderingDeviceDriverD3D12::texture_get_nearest_supported_samples(const TextureFormat &p_format) {
	bool depth_stencil = p_format.usage_bits & TEXTURE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
	bool unordered_access = (p_format.usage_bits & TEXTURE_USAGE_STORAGE_BIT) || (!(p_format.usage_bits & TEXTURE_USAGE_COLOR_ATTACHMENT_BIT) && (p_format.usage_bits & TEXTURE_USAGE_CAN_COPY_TO_BIT) && _unordered_access_supported_by_format(p_format.format));
	if (unordered_access) {
		// No MSAA in D3D12 if storage. May have become possible recently where supported, though.
		return TEXTURE_SAMPLES_1;
	}
	DXGI_FORMAT format_to_test = depth_stencil ? RD_TO_D3D12_FORMAT[p_format.format].dsv_format : RD_TO_D3D12_FORMAT[p_format.format].general_format;
	uint32_t mask = _find_common_supported_sample_counts_mask(format_to_test);
	for (int samples = p_format.samples; samples > TEXTURE_SAMPLES_1; samples--) {
		if (mask & (1u << samples)) {
			return TextureSamples(samples);
		}
	}
	return TEXTURE_SAMPLES_1;
}

RDD::TextureID RenderingDeviceDriverD3D12::texture_create(const TextureFormat &p_format, const TextureView &p_view) {
	// Using D3D12_RESOURCE_DESC1. Thanks to the layout, it's sliceable down to D3D12_RESOURCE_DESC if needed.
	CD3DX12_RESOURCE_DESC1 resource_desc = {};
	resource_desc.Dimension = RD_TEXTURE_TYPE_TO_D3D12_RESOURCE_DIMENSION[p_format.texture_type];
	resource_desc.Alignment = 0; // D3D12MA will override this to use a smaller alignment than the default if possible.

	resource_desc.Width = p_format.width;
	resource_desc.Height = p_format.height;
	resource_desc.DepthOrArraySize = p_format.depth * p_format.array_layers;
	resource_desc.MipLevels = p_format.mipmaps;

	// Format.
	bool cross_family_sharing = false;
	bool relaxed_casting_available = false;
	DXGI_FORMAT *relaxed_casting_formats = nullptr;
	uint32_t relaxed_casting_format_count = 0;
	{
		resource_desc.Format = RD_TO_D3D12_FORMAT[p_format.format].family;

		// If views of different families are wanted, special setup is needed for proper sharing among them.
		// If the driver reports relaxed casting is, leverage its new extended resource creation API (via D3D12MA).
		if (p_format.shareable_formats.size() && format_capabilities.relaxed_casting_supported) {
			relaxed_casting_available = true;
			relaxed_casting_formats = ALLOCA_ARRAY(DXGI_FORMAT, p_format.shareable_formats.size() + 1);
			relaxed_casting_formats[0] = RD_TO_D3D12_FORMAT[p_format.format].general_format;
			relaxed_casting_format_count++;
		}

		for (int i = 0; i < p_format.shareable_formats.size(); i++) {
			DataFormat curr_format = p_format.shareable_formats[i];
			String format_text = "'" + String(FORMAT_NAMES[p_format.format]) + "'";

			ERR_FAIL_COND_V_MSG(RD_TO_D3D12_FORMAT[curr_format].family == DXGI_FORMAT_UNKNOWN, TextureID(), "Format " + format_text + " is not supported.");

			if (RD_TO_D3D12_FORMAT[curr_format].family != RD_TO_D3D12_FORMAT[p_format.format].family) {
				cross_family_sharing = true;
			}

			if (relaxed_casting_available) {
				relaxed_casting_formats[relaxed_casting_format_count] = RD_TO_D3D12_FORMAT[curr_format].general_format;
				relaxed_casting_format_count++;
			}
		}

		if (cross_family_sharing && !relaxed_casting_available) {
			// Per https://docs.microsoft.com/en-us/windows/win32/api/d3d12/ne-d3d12-d3d12_texture_layout.
			if (p_format.texture_type == TEXTURE_TYPE_1D) {
				ERR_FAIL_V_MSG(TextureID(), "This texture's views require aliasing, but that's not supported for a 1D texture.");
			}
			if (p_format.samples != TEXTURE_SAMPLES_1) {
				ERR_FAIL_V_MSG(TextureID(), "This texture's views require aliasing, but that's not supported for a multi-sample texture.");
			}
			if ((p_format.usage_bits & TEXTURE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT)) {
				ERR_FAIL_V_MSG(TextureID(), "This texture's views require aliasing, but that's not supported for a depth-stencil texture.");
			}
			if (RD_TO_D3D12_FORMAT[p_format.format].family == DXGI_FORMAT_R32G32B32_TYPELESS) {
				ERR_FAIL_V_MSG(TextureID(), "This texture's views require aliasing, but that's not supported for an R32G32B32 texture.");
			}
		}
	}

	// Usage.
	if ((p_format.usage_bits & TEXTURE_USAGE_COLOR_ATTACHMENT_BIT)) {
		resource_desc.Flags |= D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
	} else if (!(p_format.usage_bits & TEXTURE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT)) {
		// For clearing via UAV. Never on a depth-stencil texture: ALLOW_DEPTH_STENCIL "can't be used with
		// D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS" (D3D12_RESOURCE_FLAGS); depth is cleared through its DSV.
		// Nor on a multisampled one: a SampleDesc.Count above 1 is unsupported with ALLOW_UNORDERED_ACCESS
		// (D3D12_RESOURCE_DESC, SampleDesc); it would have made the texture single-sampled.
		if ((p_format.usage_bits & TEXTURE_USAGE_CAN_COPY_TO_BIT) && p_format.samples == TEXTURE_SAMPLES_1 && _unordered_access_supported_by_format(p_format.format)) {
			resource_desc.Flags |= D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
		}
	}
	if ((p_format.usage_bits & TEXTURE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT)) {
		resource_desc.Flags |= D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
	}
	if ((p_format.usage_bits & TEXTURE_USAGE_STORAGE_BIT)) {
		ERR_FAIL_COND_V_MSG(_data_format_is_compressed(p_format.format), TextureID(), "Storage textures are not supported for this format.");
		resource_desc.Flags |= D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
	}
	if ((p_format.usage_bits & TEXTURE_USAGE_CPU_READ_BIT)) {
		ERR_FAIL_V_MSG(TextureID(), "CPU readable textures are unsupported on D3D12.");
	}
	if ((p_format.usage_bits & TEXTURE_USAGE_VRS_ATTACHMENT_BIT) && (p_format.usage_bits & TEXTURE_USAGE_VRS_FRAGMENT_SHADING_RATE_BIT)) {
		// For VRS images we can't use the typeless format.
		resource_desc.Format = DXGI_FORMAT_R8_UINT;
	}

	ERR_FAIL_COND_V_MSG(texture_get_nearest_supported_samples(p_format) != p_format.samples, TextureID(), "Unsupported sample count.");
	resource_desc.SampleDesc = {};
	resource_desc.SampleDesc.Count = TEXTURE_SAMPLES_COUNT[p_format.samples];
	resource_desc.SampleDesc.Quality = resource_desc.SampleDesc.Count == 1 ? 0 : DXGI_STANDARD_MULTISAMPLE_QUALITY_PATTERN;

	// Create.

	D3D12MA::ALLOCATION_DESC allocation_desc = {};
	allocation_desc.HeapType = D3D12_HEAP_TYPE_DEFAULT;
	if ((resource_desc.Flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL))) {
		allocation_desc.ExtraHeapFlags = D3D12_HEAP_FLAG_ALLOW_ONLY_RT_DS_TEXTURES;
	} else {
		allocation_desc.ExtraHeapFlags = D3D12_HEAP_FLAG_ALLOW_ONLY_NON_RT_DS_TEXTURES;
	}
	if ((resource_desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)) {
		allocation_desc.ExtraHeapFlags |= D3D12_HEAP_FLAG_ALLOW_SHADER_ATOMICS;
	}
	// D3D12MA only commits resources above half its 64 MB block: smaller textures share heaps, and a heap is released only
	// when every resource in it is gone (RenderingDeviceDriver::dedicated_texture_min_size()).
	const uint64_t dedicated_min_size = dedicated_texture_min_size();
	if (dedicated_min_size > 0 && device->GetResourceAllocationInfo(0, 1, (const D3D12_RESOURCE_DESC *)&resource_desc).SizeInBytes >= dedicated_min_size) {
		allocation_desc.Flags = (D3D12MA::ALLOCATION_FLAGS)(allocation_desc.Flags | D3D12MA::ALLOCATION_FLAG_COMMITTED);
	}

	D3D12_RESOURCE_STATES initial_state = {};
	ID3D12Resource *texture = nullptr;
	ComPtr<ID3D12Resource> main_texture;
	ComPtr<D3D12MA::Allocation> allocation;
	// The optimized clear value is "the value with which the clear operation will most commonly be called" for a render target
	// or a depth-stencil texture (ID3D12Device::CreateCommittedResource, pOptimizedClearValue). Depth: 0.0 and stencil 0,
	// what Godot's reverse-Z passes clear to.
	static const FLOAT black[4] = {};
	D3D12_CLEAR_VALUE clear_value = {};
	D3D12_CLEAR_VALUE *clear_value_ptr = nullptr;
	if ((resource_desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET)) {
		clear_value = CD3DX12_CLEAR_VALUE(RD_TO_D3D12_FORMAT[p_format.format].general_format, black);
		clear_value_ptr = &clear_value;
	} else if ((resource_desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)) {
		clear_value = CD3DX12_CLEAR_VALUE(RD_TO_D3D12_FORMAT[p_format.format].dsv_format, 0.0f, 0);
		clear_value_ptr = &clear_value;
	}
	{
		HRESULT res = E_FAIL;
		if (barrier_capabilities.enhanced_barriers_supported || (cross_family_sharing && relaxed_casting_available)) {
			// COMMON, also with enhanced barriers: the transfer workers write initial data on a COPY queue, where "subresources
			// used in Copy queues MUST be in the state D3D12_RESOURCE_STATE_COMMON" and "Copy queues do not support layout
			// transition Barriers" (D3D12EnhancedBarriers, "Copy Queues"). The first use on the main queue still discards
			// from UNDEFINED, which is valid whatever the current layout.
			D3D12_BARRIER_LAYOUT initial_layout = D3D12_BARRIER_LAYOUT_COMMON;
			res = allocator->CreateResource3(
					&allocation_desc,
					&resource_desc,
					initial_layout,
					clear_value_ptr,
					relaxed_casting_format_count,
					relaxed_casting_formats,
					allocation.GetAddressOf(),
					IID_PPV_ARGS(main_texture.GetAddressOf()));
			initial_state = D3D12_RESOURCE_STATE_COMMON;
		} else {
			// COMMON, not COPY_DEST: the transfer workers upload on a COPY queue, which only accepts textures
			// in COMMON and promotes them implicitly (see _texture_copy_promotes_implicitly()).
			res = allocator->CreateResource(
					&allocation_desc,
					(D3D12_RESOURCE_DESC *)&resource_desc,
					D3D12_RESOURCE_STATE_COMMON,
					clear_value_ptr,
					allocation.GetAddressOf(),
					IID_PPV_ARGS(main_texture.GetAddressOf()));
			initial_state = D3D12_RESOURCE_STATE_COMMON;
		}
		if (!SUCCEEDED(res)) {
			_report_device_removed("texture_create");
		}
		ERR_FAIL_COND_V_MSG(!SUCCEEDED(res), TextureID(), "CreateResource failed with error " + vformat("0x%08ux", (uint64_t)res) + ".");
		texture = main_texture.Get();
	}

	// Describe views.

	D3D12_SHADER_RESOURCE_VIEW_DESC srv_desc = {};
	{
		srv_desc.Format = RD_TO_D3D12_FORMAT[p_view.format].general_format;
		// The resource's sample count, not the requested one: it is lowered above (no MSAA with UAV access, or the format's
		// maximum), and a multisampled view of a single-sampled resource is invalid.
		srv_desc.ViewDimension = resource_desc.SampleDesc.Count == 1 ? RD_TEXTURE_TYPE_TO_D3D12_VIEW_DIMENSION_FOR_SRV[p_format.texture_type] : RD_TEXTURE_TYPE_TO_D3D12_VIEW_DIMENSION_FOR_SRV_MS[p_format.texture_type];
		srv_desc.Shader4ComponentMapping = _compute_component_mapping(p_view);

		switch (srv_desc.ViewDimension) {
			case D3D12_SRV_DIMENSION_TEXTURE1D: {
				srv_desc.Texture1D.MipLevels = p_format.mipmaps;
			} break;
			case D3D12_SRV_DIMENSION_TEXTURE1DARRAY: {
				srv_desc.Texture1DArray.MipLevels = p_format.mipmaps;
				srv_desc.Texture1DArray.ArraySize = p_format.array_layers;
			} break;
			case D3D12_SRV_DIMENSION_TEXTURE2D: {
				srv_desc.Texture2D.MipLevels = p_format.mipmaps;
			} break;
			case D3D12_SRV_DIMENSION_TEXTURE2DMS: {
			} break;
			case D3D12_SRV_DIMENSION_TEXTURE2DARRAY: {
				srv_desc.Texture2DArray.MipLevels = p_format.mipmaps;
				srv_desc.Texture2DArray.ArraySize = p_format.array_layers;
			} break;
			case D3D12_SRV_DIMENSION_TEXTURE2DMSARRAY: {
				srv_desc.Texture2DMSArray.ArraySize = p_format.array_layers;
			} break;
			case D3D12_SRV_DIMENSION_TEXTURECUBEARRAY: {
				srv_desc.TextureCubeArray.MipLevels = p_format.mipmaps;
				srv_desc.TextureCubeArray.NumCubes = p_format.array_layers / 6;
			} break;
			case D3D12_SRV_DIMENSION_TEXTURE3D: {
				srv_desc.Texture3D.MipLevels = p_format.mipmaps;
			} break;
			case D3D12_SRV_DIMENSION_TEXTURECUBE: {
				srv_desc.TextureCube.MipLevels = p_format.mipmaps;
			} break;
			default: {
			}
		}
	}

	D3D12_UNORDERED_ACCESS_VIEW_DESC main_uav_desc = {};
	{
		main_uav_desc.Format = RD_TO_D3D12_FORMAT[p_format.format].general_format;
		main_uav_desc.ViewDimension = resource_desc.SampleDesc.Count == 1 ? RD_TEXTURE_TYPE_TO_D3D12_VIEW_DIMENSION_FOR_UAV[p_format.texture_type] : D3D12_UAV_DIMENSION_UNKNOWN;

		switch (main_uav_desc.ViewDimension) {
			case D3D12_UAV_DIMENSION_TEXTURE1DARRAY: {
				main_uav_desc.Texture1DArray.ArraySize = p_format.array_layers;
			} break;
			case D3D12_UAV_DIMENSION_TEXTURE2DARRAY: {
				// Either for an actual 2D texture array, cubemap or cubemap array.
				main_uav_desc.Texture2DArray.ArraySize = p_format.array_layers;
			} break;
			case D3D12_UAV_DIMENSION_TEXTURE3D: {
				main_uav_desc.Texture3D.WSize = p_format.depth;
			} break;
			default: {
			}
		}
	}

	D3D12_UNORDERED_ACCESS_VIEW_DESC uav_desc = main_uav_desc;
	uav_desc.Format = RD_TO_D3D12_FORMAT[p_view.format].general_format;

	// Bookkeep.

	TextureInfo *tex_info = VersatileResource::allocate<TextureInfo>(resources_allocator);
	tex_info->resource = texture;
	tex_info->owner_info.resource = main_texture;
	tex_info->owner_info.allocation = allocation;
	tex_info->owner_info.states.subresource_states.resize(p_format.mipmaps * p_format.array_layers);
	for (uint32_t i = 0; i < tex_info->owner_info.states.subresource_states.size(); i++) {
		tex_info->owner_info.states.subresource_states[i] = initial_state;
	}
	tex_info->states_ptr = &tex_info->owner_info.states;
	tex_info->format = p_format.format;
	GODOT_GCC_WARNING_PUSH_AND_IGNORE("-Wstrict-aliasing")
	tex_info->desc = *(CD3DX12_RESOURCE_DESC *)&resource_desc;
	GODOT_GCC_WARNING_POP
	tex_info->base_layer = 0;
	tex_info->layers = resource_desc.ArraySize();
	tex_info->base_mip = 0;
	tex_info->mipmaps = resource_desc.MipLevels;
	tex_info->view_descs.srv = srv_desc;
	tex_info->view_descs.uav = uav_desc;

	// Workaround (INTEL-D3D12-PARALLEL-UAV-CLEAR-WA): on an Intel Arc Pro B50 (driver 32.0.101.9261),
	// recreating UAVs of the same volume on several threads while their command lists record clears of
	// it stalls the queue for seconds, then the device is removed (reproduced without Godot). SDFGI
	// clears the same volumes from several recording slices. Keeping one immutable CPU view per volume,
	// copied to the per-clear shader-visible slot, avoids it; MiniEngine and NVRHI clear this way too.
	// Removal condition: an Intel driver that passes the standalone repro kept with the record.
	if (uav_desc.ViewDimension == D3D12_UAV_DIMENSION_TEXTURE3D && tex_info->mipmaps == 1 &&
			(p_format.usage_bits & TEXTURE_USAGE_CAN_COPY_TO_BIT) && (p_format.usage_bits & TEXTURE_USAGE_STORAGE_BIT) &&
			!(resource_desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) && _unordered_access_supported_by_format(p_view.format)) {
		if (resource_descriptor_heap_pool.allocate(1, device.Get(), tex_info->clear_uav) == OK) {
			device->CreateUnorderedAccessView(tex_info->resource, nullptr, &uav_desc, tex_info->clear_uav.cpu_handle);
		}
	}

	if (relaxed_casting_available) {
		tex_info->castable_formats.resize(relaxed_casting_format_count);
		for (uint32_t i = 0; i < relaxed_casting_format_count; i++) {
			tex_info->castable_formats[i] = relaxed_casting_formats[i];
		}
	}

	return TextureID(tex_info);
}

RDD::TextureID RenderingDeviceDriverD3D12::texture_create_from_extension(uint64_t p_native_texture, TextureType p_type, DataFormat p_format, uint32_t p_array_layers, bool p_depth_stencil, uint32_t p_mipmaps) {
	ID3D12Resource *texture = (ID3D12Resource *)p_native_texture;

#if defined(_MSC_VER) || !defined(_WIN32)
	const D3D12_RESOURCE_DESC base_resource_desc = texture->GetDesc();
#else
	D3D12_RESOURCE_DESC base_resource_desc;
	texture->GetDesc(&base_resource_desc);
#endif
	CD3DX12_RESOURCE_DESC resource_desc(base_resource_desc);
	D3D12_SHADER_RESOURCE_VIEW_DESC srv_desc = {};
	{
		srv_desc.Format = RD_TO_D3D12_FORMAT[p_format].general_format;
		srv_desc.ViewDimension = resource_desc.SampleDesc.Count == 1 ? RD_TEXTURE_TYPE_TO_D3D12_VIEW_DIMENSION_FOR_SRV[p_type] : RD_TEXTURE_TYPE_TO_D3D12_VIEW_DIMENSION_FOR_SRV_MS[p_type];
		srv_desc.Shader4ComponentMapping = _compute_component_mapping(TextureView{ p_format });

		switch (srv_desc.ViewDimension) {
			case D3D12_SRV_DIMENSION_TEXTURE1D: {
				srv_desc.Texture1D.MipLevels = resource_desc.MipLevels;
			} break;
			case D3D12_SRV_DIMENSION_TEXTURE1DARRAY: {
				srv_desc.Texture1DArray.MipLevels = resource_desc.MipLevels;
				srv_desc.Texture1DArray.ArraySize = p_array_layers;
			} break;
			case D3D12_SRV_DIMENSION_TEXTURE2D: {
				srv_desc.Texture2D.MipLevels = resource_desc.MipLevels;
			} break;
			case D3D12_SRV_DIMENSION_TEXTURE2DMS: {
			} break;
			case D3D12_SRV_DIMENSION_TEXTURE2DARRAY: {
				srv_desc.Texture2DArray.MipLevels = resource_desc.MipLevels;
				srv_desc.Texture2DArray.ArraySize = p_array_layers;
			} break;
			case D3D12_SRV_DIMENSION_TEXTURE2DMSARRAY: {
				srv_desc.Texture2DMSArray.ArraySize = p_array_layers;
			} break;
			case D3D12_SRV_DIMENSION_TEXTURECUBEARRAY: {
				srv_desc.TextureCubeArray.MipLevels = resource_desc.MipLevels;
				srv_desc.TextureCubeArray.NumCubes = p_array_layers / 6;
			} break;
			case D3D12_SRV_DIMENSION_TEXTURE3D: {
				srv_desc.Texture3D.MipLevels = resource_desc.MipLevels;
			} break;
			case D3D12_SRV_DIMENSION_TEXTURECUBE: {
				srv_desc.TextureCube.MipLevels = resource_desc.MipLevels;
			} break;
			default: {
			}
		}
	}

	D3D12_UNORDERED_ACCESS_VIEW_DESC uav_desc = {};
	{
		uav_desc.Format = RD_TO_D3D12_FORMAT[p_format].general_format;
		uav_desc.ViewDimension = resource_desc.SampleDesc.Count == 1 ? RD_TEXTURE_TYPE_TO_D3D12_VIEW_DIMENSION_FOR_UAV[p_type] : D3D12_UAV_DIMENSION_UNKNOWN;

		switch (uav_desc.ViewDimension) {
			case D3D12_UAV_DIMENSION_TEXTURE1DARRAY: {
				uav_desc.Texture1DArray.ArraySize = p_array_layers;
			} break;
			case D3D12_UAV_DIMENSION_TEXTURE2DARRAY: {
				// Either for an actual 2D texture array, cubemap or cubemap array.
				uav_desc.Texture2DArray.ArraySize = p_array_layers;
			} break;
			case D3D12_UAV_DIMENSION_TEXTURE3D: {
				uav_desc.Texture3D.WSize = resource_desc.Depth();
			} break;
			default: {
			}
		}
	}

	TextureInfo *tex_info = VersatileResource::allocate<TextureInfo>(resources_allocator);
	tex_info->resource = texture;
	tex_info->owner_info.resource = nullptr; // Not allocated by us.
	tex_info->owner_info.allocation = nullptr; // Not allocated by us.
	tex_info->owner_info.states.subresource_states.resize(resource_desc.MipLevels * p_array_layers);
	for (uint32_t i = 0; i < tex_info->owner_info.states.subresource_states.size(); i++) {
		tex_info->owner_info.states.subresource_states[i] = !p_depth_stencil ? D3D12_RESOURCE_STATE_RENDER_TARGET : D3D12_RESOURCE_STATE_DEPTH_WRITE;
	}
	tex_info->states_ptr = &tex_info->owner_info.states;
	tex_info->format = p_format;
#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wstrict-aliasing"
#endif
	tex_info->desc = *(CD3DX12_RESOURCE_DESC *)&resource_desc;
#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic pop
#endif
	tex_info->base_layer = 0;
	tex_info->layers = p_array_layers;
	tex_info->base_mip = 0;
	tex_info->mipmaps = resource_desc.MipLevels;
	tex_info->view_descs.srv = srv_desc;
	tex_info->view_descs.uav = uav_desc;
#ifdef DEBUG_ENABLED
	tex_info->created_from_extension = true;
#endif
	return TextureID(tex_info);
}

RDD::TextureID RenderingDeviceDriverD3D12::texture_create_shared(TextureID p_original_texture, const TextureView &p_view) {
	return _texture_create_shared_from_slice(p_original_texture, p_view, (TextureSliceType)-1, 0, 0, 0, 0);
}

RDD::TextureID RenderingDeviceDriverD3D12::texture_create_shared_from_slice(TextureID p_original_texture, const TextureView &p_view, TextureSliceType p_slice_type, uint32_t p_layer, uint32_t p_layers, uint32_t p_mipmap, uint32_t p_mipmaps) {
	return _texture_create_shared_from_slice(p_original_texture, p_view, p_slice_type, p_layer, p_layers, p_mipmap, p_mipmaps);
}

RDD::TextureID RenderingDeviceDriverD3D12::_texture_create_shared_from_slice(TextureID p_original_texture, const TextureView &p_view, TextureSliceType p_slice_type, uint32_t p_layer, uint32_t p_layers, uint32_t p_mipmap, uint32_t p_mipmaps) {
	TextureInfo *owner_tex_info = (TextureInfo *)p_original_texture.id;
#ifdef DEBUG_ENABLED
	ERR_FAIL_COND_V(!owner_tex_info->owner_info.allocation, TextureID());
#endif

	ComPtr<ID3D12Resource> new_texture;
	ComPtr<D3D12MA::Allocation> new_allocation;
	ID3D12Resource *resource = owner_tex_info->resource;
	CD3DX12_RESOURCE_DESC new_tex_resource_desc = owner_tex_info->desc;

	// Describe views.

	D3D12_SHADER_RESOURCE_VIEW_DESC srv_desc = owner_tex_info->view_descs.srv;
	{
		srv_desc.Format = RD_TO_D3D12_FORMAT[p_view.format].general_format;
		srv_desc.Shader4ComponentMapping = _compute_component_mapping(p_view);
	}

	D3D12_UNORDERED_ACCESS_VIEW_DESC uav_desc = owner_tex_info->view_descs.uav;
	{
		uav_desc.Format = RD_TO_D3D12_FORMAT[p_view.format].general_format;
	}

	if (p_slice_type != (TextureSliceType)-1) {
		// Complete description with slicing.

		switch (p_slice_type) {
			case TEXTURE_SLICE_2D: {
				if (srv_desc.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2D && p_layer == 0) {
					srv_desc.Texture2D.MostDetailedMip = p_mipmap;
					srv_desc.Texture2D.MipLevels = p_mipmaps;

					DEV_ASSERT(uav_desc.ViewDimension == D3D12_UAV_DIMENSION_TEXTURE2D);
					uav_desc.Texture1D.MipSlice = p_mipmap;
				} else if (srv_desc.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2DMS && p_layer == 0) {
					DEV_ASSERT(uav_desc.ViewDimension == D3D12_UAV_DIMENSION_UNKNOWN);
				} else if ((srv_desc.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2DARRAY || (srv_desc.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2D && p_layer)) || srv_desc.ViewDimension == D3D12_SRV_DIMENSION_TEXTURECUBE || srv_desc.ViewDimension == D3D12_SRV_DIMENSION_TEXTURECUBEARRAY) {
					srv_desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
					srv_desc.Texture2DArray.MostDetailedMip = p_mipmap;
					srv_desc.Texture2DArray.MipLevels = p_mipmaps;
					srv_desc.Texture2DArray.FirstArraySlice = p_layer;
					srv_desc.Texture2DArray.ArraySize = 1;
					srv_desc.Texture2DArray.PlaneSlice = 0;
					srv_desc.Texture2DArray.ResourceMinLODClamp = 0.0f;

					uav_desc.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2DARRAY;
					uav_desc.Texture2DArray.MipSlice = p_mipmap;
					uav_desc.Texture2DArray.FirstArraySlice = p_layer;
					uav_desc.Texture2DArray.ArraySize = 1;
					uav_desc.Texture2DArray.PlaneSlice = 0;
				} else if ((srv_desc.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2DMSARRAY || (srv_desc.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2DMS && p_layer))) {
					srv_desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DMSARRAY;
					srv_desc.Texture2DMSArray.FirstArraySlice = p_layer;
					srv_desc.Texture2DMSArray.ArraySize = 1;

					uav_desc.ViewDimension = D3D12_UAV_DIMENSION_UNKNOWN;
				} else {
					DEV_ASSERT(false);
				}
			} break;
			case TEXTURE_SLICE_CUBEMAP: {
				if (srv_desc.ViewDimension == D3D12_SRV_DIMENSION_TEXTURECUBE || p_layer == 0) {
					srv_desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURECUBE;
					srv_desc.TextureCube.MostDetailedMip = p_mipmap;
					srv_desc.TextureCube.MipLevels = p_mipmaps;

					DEV_ASSERT(uav_desc.ViewDimension == D3D12_UAV_DIMENSION_TEXTURE2DARRAY);
					uav_desc.Texture2DArray.MipSlice = p_mipmap;
					uav_desc.Texture2DArray.FirstArraySlice = p_layer;
					uav_desc.Texture2DArray.ArraySize = 6;
					uav_desc.Texture2DArray.PlaneSlice = 0;
				} else if (srv_desc.ViewDimension == D3D12_SRV_DIMENSION_TEXTURECUBEARRAY || p_layer != 0) {
					srv_desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURECUBEARRAY;
					srv_desc.TextureCubeArray.MostDetailedMip = p_mipmap;
					srv_desc.TextureCubeArray.MipLevels = p_mipmaps;
					srv_desc.TextureCubeArray.First2DArrayFace = p_layer;
					srv_desc.TextureCubeArray.NumCubes = 1;
					srv_desc.TextureCubeArray.ResourceMinLODClamp = 0.0f;

					DEV_ASSERT(uav_desc.ViewDimension == D3D12_UAV_DIMENSION_TEXTURE2DARRAY);
					uav_desc.Texture2DArray.MipSlice = p_mipmap;
					uav_desc.Texture2DArray.FirstArraySlice = p_layer;
					uav_desc.Texture2DArray.ArraySize = 6;
					uav_desc.Texture2DArray.PlaneSlice = 0;
				} else {
					DEV_ASSERT(false);
				}
			} break;
			case TEXTURE_SLICE_3D: {
				DEV_ASSERT(srv_desc.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE3D);
				srv_desc.Texture3D.MostDetailedMip = p_mipmap;
				srv_desc.Texture3D.MipLevels = p_mipmaps;

				DEV_ASSERT(uav_desc.ViewDimension == D3D12_UAV_DIMENSION_TEXTURE3D);
				uav_desc.Texture3D.MipSlice = p_mipmap;
				uav_desc.Texture3D.WSize = -1;
			} break;
			case TEXTURE_SLICE_2D_ARRAY: {
				DEV_ASSERT(srv_desc.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2DARRAY);
				srv_desc.Texture2DArray.MostDetailedMip = p_mipmap;
				srv_desc.Texture2DArray.MipLevels = p_mipmaps;
				srv_desc.Texture2DArray.FirstArraySlice = p_layer;
				srv_desc.Texture2DArray.ArraySize = p_layers;

				DEV_ASSERT(uav_desc.ViewDimension == D3D12_UAV_DIMENSION_TEXTURE2DARRAY);
				uav_desc.Texture2DArray.MipSlice = p_mipmap;
				uav_desc.Texture2DArray.FirstArraySlice = p_layer;
				uav_desc.Texture2DArray.ArraySize = p_layers;
			} break;
			default:
				break;
		}
	}

	// Bookkeep.

	TextureInfo *tex_info = VersatileResource::allocate<TextureInfo>(resources_allocator);
	tex_info->resource = resource;
	tex_info->states_ptr = owner_tex_info->states_ptr;
	tex_info->format = p_view.format;
	tex_info->desc = new_tex_resource_desc;
	if (p_slice_type == (TextureSliceType)-1) {
		tex_info->base_layer = owner_tex_info->base_layer;
		tex_info->layers = owner_tex_info->layers;
		tex_info->base_mip = owner_tex_info->base_mip;
		tex_info->mipmaps = owner_tex_info->mipmaps;
	} else {
		tex_info->base_layer = p_layer;
		tex_info->layers = p_layers;
		tex_info->base_mip = p_mipmap;
		tex_info->mipmaps = p_mipmaps;
	}
	tex_info->view_descs.srv = srv_desc;
	tex_info->view_descs.uav = uav_desc;
	tex_info->main_texture = owner_tex_info;

	return TextureID(tex_info);
}

void RenderingDeviceDriverD3D12::texture_free(TextureID p_texture) {
	TextureInfo *tex_info = (TextureInfo *)p_texture.id;
	resource_descriptor_heap_pool.free(tex_info->clear_uav);
	VersatileResource::free(resources_allocator, tex_info);
}

uint64_t RenderingDeviceDriverD3D12::texture_get_allocation_size(TextureID p_texture) {
	const TextureInfo *tex_info = (const TextureInfo *)p_texture.id;
	return tex_info->owner_info.allocation ? tex_info->owner_info.allocation->GetSize() : 0;
}

void RenderingDeviceDriverD3D12::texture_get_copyable_layout(TextureID p_texture, const TextureSubresource &p_subresource, TextureCopyableLayout *r_layout) {
	TextureInfo *tex_info = (TextureInfo *)p_texture.id;

	UINT plane = _compute_plane_slice(tex_info->format, p_subresource.aspect);
	UINT subresource = tex_info->desc.CalcSubresource(p_subresource.mipmap, p_subresource.layer, plane);

	D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint = {};
	UINT64 subresource_total_size = 0;
	device->GetCopyableFootprints(
			&tex_info->desc,
			subresource,
			1,
			0,
			&footprint,
			nullptr,
			nullptr,
			&subresource_total_size);

	*r_layout = {};
	r_layout->size = subresource_total_size;
	r_layout->row_pitch = footprint.Footprint.RowPitch;
}

Vector<uint8_t> RenderingDeviceDriverD3D12::texture_get_data(TextureID p_texture, uint32_t p_layer) {
	ERR_FAIL_V_MSG(Vector<uint8_t>(), "Cannot get texture data. CPU readable textures are unsupported on D3D12.");
}

BitField<RDD::TextureUsageBits> RenderingDeviceDriverD3D12::texture_get_usages_supported_by_format(DataFormat p_format, bool p_cpu_readable) {
	if (p_cpu_readable) {
		// CPU readable textures are unsupported on D3D12.
		return 0;
	}

	// Format support is fixed for this device. Concurrent mesh loads may query the same
	// format on a cold cache. Publish only the complete mask after both queries succeed.
	const uint64_t cached = texture_format_usages[p_format].get();
	if (cached != 0) {
		return cached;
	}

	D3D12_FEATURE_DATA_FORMAT_SUPPORT srv_rtv_support = {};
	srv_rtv_support.Format = RD_TO_D3D12_FORMAT[p_format].general_format;
	if (srv_rtv_support.Format != DXGI_FORMAT_UNKNOWN) { // Some implementations (i.e., vkd3d-proton) error out instead of returning empty.
		HRESULT res = device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &srv_rtv_support, sizeof(srv_rtv_support));
		ERR_FAIL_COND_V_MSG(!SUCCEEDED(res), false, "CheckFeatureSupport failed with error " + vformat("0x%08ux", (uint64_t)res) + ".");
	}

	D3D12_FEATURE_DATA_FORMAT_SUPPORT &uav_support = srv_rtv_support; // Fine for now.

	D3D12_FEATURE_DATA_FORMAT_SUPPORT dsv_support = {};
	dsv_support.Format = RD_TO_D3D12_FORMAT[p_format].dsv_format;
	if (dsv_support.Format != DXGI_FORMAT_UNKNOWN) { // See above.
		HRESULT res = device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &dsv_support, sizeof(dsv_support));
		ERR_FAIL_COND_V_MSG(!SUCCEEDED(res), false, "CheckFeatureSupport failed with error " + vformat("0x%08ux", (uint64_t)res) + ".");
	}

	// Everything supported by default makes an all-or-nothing check easier for the caller.
	BitField<RDD::TextureUsageBits> supported = INT64_MAX;

	// Per https://docs.microsoft.com/en-us/windows/win32/api/d3d12/ne-d3d12-d3d12_format_support1,
	// as long as the resource can be used as a texture, Sample() will work with point filter at least.
	// However, we've empirically found that checking for at least D3D12_FORMAT_SUPPORT1_SHADER_LOAD is needed.
	// That's almost good for integer formats. The problem is that theoretically there may be
	// float formats that support LOAD but not SAMPLE fully, so this check will not detect
	// such a flaw in the format. Linearly interpolated sampling would just not work on them.
	if (!(srv_rtv_support.Support1 & (D3D12_FORMAT_SUPPORT1_SHADER_LOAD | D3D12_FORMAT_SUPPORT1_SHADER_SAMPLE)) ||
			RD_TO_D3D12_FORMAT[p_format].general_format == DXGI_FORMAT_UNKNOWN) {
		supported.clear_flag(TEXTURE_USAGE_SAMPLING_BIT);
	}

	if (!(srv_rtv_support.Support1 & D3D12_FORMAT_SUPPORT1_RENDER_TARGET)) {
		supported.clear_flag(TEXTURE_USAGE_COLOR_ATTACHMENT_BIT);
	}
	if (!(dsv_support.Support1 & D3D12_FORMAT_SUPPORT1_DEPTH_STENCIL)) {
		supported.clear_flag(TEXTURE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT);
	}
	if (!(uav_support.Support1 & D3D12_FORMAT_SUPPORT1_TYPED_UNORDERED_ACCESS_VIEW)) { // Maybe check LOAD/STORE, too?
		supported.clear_flag(TEXTURE_USAGE_STORAGE_BIT);
	}
	if (!(uav_support.Support2 & D3D12_FORMAT_SUPPORT2_UAV_ATOMIC_ADD)) { // Check a basic atomic at least.
		supported.clear_flag(TEXTURE_USAGE_STORAGE_ATOMIC_BIT);
	}
	if (RD_TO_D3D12_FORMAT[p_format].general_format != DXGI_FORMAT_R8_UINT) {
		supported.clear_flag(TEXTURE_USAGE_VRS_ATTACHMENT_BIT);
	}

	texture_format_usages[p_format].set(uint64_t(supported));
	return supported;
}

bool RenderingDeviceDriverD3D12::texture_can_make_shared_with_format(TextureID p_texture, DataFormat p_format, bool &r_raw_reinterpretation) {
	r_raw_reinterpretation = false;

	TextureInfo *tex_info = (TextureInfo *)p_texture.id;
	if (RD_TO_D3D12_FORMAT[tex_info->format].family == RD_TO_D3D12_FORMAT[p_format].family) {
		// Format family is the same and the view can just cast the format.
		return true;
	}

	// Another family only through the castable formats list given at creation (relaxed format casting): "Formats not
	// specified in the list during creation MAY NOT be used as view target formats for the resource" (DirectX-Specs,
	// VulkanOn12, "Format List Casting"). A texture created without it (from an extension, or before a shareable
	// format was added to it) takes the fallback.
	if (tex_info->castable_formats.has(RD_TO_D3D12_FORMAT[p_format].general_format)) {
		return true;
	}

	// The fallback copies the texture into an alias of the view's format. Across type groups CopyTextureRegion only
	// reinterprets the pairs of "Format Conversion using Direct3D 10.1" (Block Compression (Direct3D 10)); any other pair
	// of the same texel size goes through a buffer (r_raw_reinterpretation), whose footprints are untyped bytes. For
	// SDFGI: R32_UINT -> E5B9G9R9 is in the table, R16_UINT -> R4G4B4A4 is not.
	const DXGI_FORMAT family = RD_TO_D3D12_FORMAT[tex_info->format].family;
	const DXGI_FORMAT view_family = RD_TO_D3D12_FORMAT[p_format].family;
	if (!_copy_reinterprets_formats(family, view_family) && !_copy_reinterprets_formats(view_family, family)) {
		uint32_t block_w = 0, block_h = 0, view_block_w = 0, view_block_h = 0;
		get_compressed_image_format_block_dimensions(tex_info->format, block_w, block_h);
		get_compressed_image_format_block_dimensions(p_format, view_block_w, view_block_h);
		const bool uncompressed = block_w == 1 && block_h == 1 && view_block_w == 1 && view_block_h == 1;
		ERR_FAIL_COND_V_MSG(!uncompressed || get_image_format_pixel_size(tex_info->format) != get_image_format_pixel_size(p_format), false,
				vformat("D3D12: no way to view a %s texture as %s (different texel sizes, or a compressed format outside the copy conversion table).", FORMAT_NAMES[tex_info->format], FORMAT_NAMES[p_format]));
		r_raw_reinterpretation = true;
	}
	return false;
}

/*****************/
/**** SAMPLER ****/
/*****************/

static const D3D12_TEXTURE_ADDRESS_MODE RD_REPEAT_MODE_TO_D3D12_ADDRESS_MODE[RDD::SAMPLER_REPEAT_MODE_MAX] = {
	D3D12_TEXTURE_ADDRESS_MODE_WRAP,
	D3D12_TEXTURE_ADDRESS_MODE_MIRROR,
	D3D12_TEXTURE_ADDRESS_MODE_CLAMP,
	D3D12_TEXTURE_ADDRESS_MODE_BORDER,
	D3D12_TEXTURE_ADDRESS_MODE_MIRROR_ONCE,
};

static const FLOAT RD_TO_D3D12_SAMPLER_BORDER_COLOR[RDD::SAMPLER_BORDER_COLOR_MAX][4] = {
	{ 0, 0, 0, 0 },
	{ 0, 0, 0, 0 },
	{ 0, 0, 0, 1 },
	{ 0, 0, 0, 1 },
	{ 1, 1, 1, 1 },
	{ 1, 1, 1, 1 },
};

RDD::SamplerID RenderingDeviceDriverD3D12::sampler_create(const SamplerState &p_state) {
	uint32_t slot = UINT32_MAX;

	if (samplers.is_empty()) {
		// Adding a seemigly busy slot 0 makes things easier elsewhere.
		samplers.push_back({});
		samplers.push_back({});
		slot = 1;
	} else {
		for (uint32_t i = 1; i < samplers.size(); i++) {
			if ((int)samplers[i].Filter == INT_MAX) {
				slot = i;
				break;
			}
		}
		if (slot == UINT32_MAX) {
			slot = samplers.size();
			samplers.push_back({});
		}
	}

	D3D12_SAMPLER_DESC &sampler_desc = samplers[slot];

	// D3D12 does not support anisotropic nearest filtering.
	bool use_anisotropy = p_state.use_anisotropy && p_state.min_filter == RDD::SAMPLER_FILTER_LINEAR && p_state.mag_filter == RDD::SAMPLER_FILTER_LINEAR;

	// Nearest mipmap is a separate D3D12 capability.
	if (!sampler_capabilities.aniso_filter_with_point_mip_supported && p_state.mip_filter == RDD::SAMPLER_FILTER_NEAREST) {
		use_anisotropy = false;
	}

	D3D12_FILTER_REDUCTION_TYPE reduction_type = p_state.enable_compare ? D3D12_FILTER_REDUCTION_TYPE_COMPARISON : D3D12_FILTER_REDUCTION_TYPE_STANDARD;

	if (use_anisotropy) {
		if (p_state.mip_filter == RDD::SAMPLER_FILTER_NEAREST) {
			// This path is never going to be taken if the capability is unsupported.
			sampler_desc.Filter = D3D12_ENCODE_MIN_MAG_ANISOTROPIC_MIP_POINT_FILTER(reduction_type);
		} else {
			sampler_desc.Filter = D3D12_ENCODE_ANISOTROPIC_FILTER(reduction_type);
		}
		sampler_desc.MaxAnisotropy = p_state.anisotropy_max;
	} else {
		static const D3D12_FILTER_TYPE RD_FILTER_TYPE_TO_D3D12[] = {
			D3D12_FILTER_TYPE_POINT, // SAMPLER_FILTER_NEAREST.
			D3D12_FILTER_TYPE_LINEAR, // SAMPLER_FILTER_LINEAR.
		};
		sampler_desc.Filter = D3D12_ENCODE_BASIC_FILTER(
				RD_FILTER_TYPE_TO_D3D12[p_state.min_filter],
				RD_FILTER_TYPE_TO_D3D12[p_state.mag_filter],
				RD_FILTER_TYPE_TO_D3D12[p_state.mip_filter],
				reduction_type);
	}

	sampler_desc.AddressU = RD_REPEAT_MODE_TO_D3D12_ADDRESS_MODE[p_state.repeat_u];
	sampler_desc.AddressV = RD_REPEAT_MODE_TO_D3D12_ADDRESS_MODE[p_state.repeat_v];
	sampler_desc.AddressW = RD_REPEAT_MODE_TO_D3D12_ADDRESS_MODE[p_state.repeat_w];

	for (int i = 0; i < 4; i++) {
		sampler_desc.BorderColor[i] = RD_TO_D3D12_SAMPLER_BORDER_COLOR[p_state.border_color][i];
	}

	sampler_desc.MinLOD = p_state.min_lod;
	sampler_desc.MaxLOD = p_state.max_lod;
	sampler_desc.MipLODBias = p_state.lod_bias;

	sampler_desc.ComparisonFunc = p_state.enable_compare ? RD_TO_D3D12_COMPARE_OP[p_state.compare_op] : D3D12_COMPARISON_FUNC_NEVER;

	// TODO: Emulate somehow?
	if (p_state.unnormalized_uvw) {
		WARN_PRINT("Creating a sampler with unnormalized UVW, which is not supported.");
	}

	return SamplerID(slot);
}

void RenderingDeviceDriverD3D12::sampler_free(SamplerID p_sampler) {
	samplers[p_sampler.id].Filter = (D3D12_FILTER)INT_MAX;
}

bool RenderingDeviceDriverD3D12::sampler_is_format_supported_for_filter(DataFormat p_format, SamplerFilter p_filter) {
	D3D12_FEATURE_DATA_FORMAT_SUPPORT srv_rtv_support = {};
	srv_rtv_support.Format = RD_TO_D3D12_FORMAT[p_format].general_format;
	HRESULT res = device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &srv_rtv_support, sizeof(srv_rtv_support));
	ERR_FAIL_COND_V_MSG(!SUCCEEDED(res), false, "CheckFeatureSupport failed with error " + vformat("0x%08ux", (uint64_t)res) + ".");
	return (srv_rtv_support.Support1 & D3D12_FORMAT_SUPPORT1_SHADER_SAMPLE);
}

/**********************/
/**** VERTEX ARRAY ****/
/**********************/

RDD::VertexFormatID RenderingDeviceDriverD3D12::vertex_format_create(Span<VertexAttribute> p_vertex_attribs, const VertexAttributeBindingsMap &p_vertex_bindings) {
	VertexFormatInfo *vf_info = VersatileResource::allocate<VertexFormatInfo>(resources_allocator);
	vf_info->input_elem_descs.resize(p_vertex_attribs.size());

	uint32_t max_binding = 0;
	for (uint32_t i = 0; i < p_vertex_attribs.size(); i++) {
		D3D12_INPUT_ELEMENT_DESC &input_element_desc = vf_info->input_elem_descs[i];
		const VertexAttribute &vertex_attrib = p_vertex_attribs[i];
		const VertexAttributeBinding &vertex_binding = p_vertex_bindings[vertex_attrib.binding];

		input_element_desc = {};
		input_element_desc.SemanticName = "TEXCOORD";
		input_element_desc.SemanticIndex = vertex_attrib.location;
		input_element_desc.Format = RD_TO_D3D12_FORMAT[vertex_attrib.format].general_format;
		input_element_desc.InputSlot = vertex_attrib.binding;
		input_element_desc.AlignedByteOffset = vertex_attrib.offset;
		if (vertex_binding.frequency == VERTEX_FREQUENCY_INSTANCE) {
			input_element_desc.InputSlotClass = D3D12_INPUT_CLASSIFICATION_PER_INSTANCE_DATA;
			input_element_desc.InstanceDataStepRate = 1;
		} else {
			input_element_desc.InputSlotClass = D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA;
			input_element_desc.InstanceDataStepRate = 0;
		}

		max_binding = MAX(max_binding, vertex_attrib.binding + 1);
	}

	vf_info->vertex_buffer_strides.resize(max_binding);
	for (const VertexAttributeBindingsMap::KV &vertex_binding_pair : p_vertex_bindings) {
		vf_info->vertex_buffer_strides[vertex_binding_pair.key] = vertex_binding_pair.value.stride;
	}

	return VertexFormatID(vf_info);
}

void RenderingDeviceDriverD3D12::vertex_format_free(VertexFormatID p_vertex_format) {
	VertexFormatInfo *vf_info = (VertexFormatInfo *)p_vertex_format.id;
	VersatileResource::free(resources_allocator, vf_info);
}

/******************/
/**** BARRIERS ****/
/******************/

static D3D12_BARRIER_ACCESS _rd_texture_layout_access_mask(RDD::TextureLayout p_texture_layout) {
	switch (p_texture_layout) {
		case RDD::TEXTURE_LAYOUT_STORAGE_OPTIMAL:
			return D3D12_BARRIER_ACCESS_UNORDERED_ACCESS;
		case RDD::TEXTURE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL:
			return D3D12_BARRIER_ACCESS_RENDER_TARGET;
		case RDD::TEXTURE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL:
			return D3D12_BARRIER_ACCESS_DEPTH_STENCIL_READ | D3D12_BARRIER_ACCESS_DEPTH_STENCIL_WRITE;
		case RDD::TEXTURE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL:
			return D3D12_BARRIER_ACCESS_DEPTH_STENCIL_READ;
		case RDD::TEXTURE_LAYOUT_SHADER_READ_ONLY_OPTIMAL:
			return D3D12_BARRIER_ACCESS_SHADER_RESOURCE;
		case RDD::TEXTURE_LAYOUT_COPY_SRC_OPTIMAL:
			return D3D12_BARRIER_ACCESS_COPY_SOURCE;
		case RDD::TEXTURE_LAYOUT_COPY_DST_OPTIMAL:
			return D3D12_BARRIER_ACCESS_COPY_DEST;
		case RDD::TEXTURE_LAYOUT_RESOLVE_SRC_OPTIMAL:
			return D3D12_BARRIER_ACCESS_RESOLVE_SOURCE;
		case RDD::TEXTURE_LAYOUT_RESOLVE_DST_OPTIMAL:
			return D3D12_BARRIER_ACCESS_RESOLVE_DEST;
		case RDD::TEXTURE_LAYOUT_FRAGMENT_SHADING_RATE_ATTACHMENT_OPTIMAL:
			return D3D12_BARRIER_ACCESS_SHADING_RATE_SOURCE;
		case RDD::TEXTURE_LAYOUT_FRAGMENT_DENSITY_MAP_ATTACHMENT_OPTIMAL:
			DEV_ASSERT(false && "Fragment density maps are not supported in D3D12.");
			return D3D12_BARRIER_ACCESS_NO_ACCESS;
		default:
			return D3D12_BARRIER_ACCESS_NO_ACCESS;
	}
}

static void _rd_access_to_d3d12_and_mask(BitField<RDD::BarrierAccessBits> p_access, RDD::TextureLayout p_texture_layout, D3D12_BARRIER_ACCESS &r_access, D3D12_BARRIER_SYNC &r_sync_mask) {
	r_access = D3D12_BARRIER_ACCESS_COMMON;
	r_sync_mask = D3D12_BARRIER_SYNC_ALL;

	if (p_access.has_flag(RDD::BARRIER_ACCESS_INDIRECT_COMMAND_READ_BIT)) {
		r_access |= D3D12_BARRIER_ACCESS_INDIRECT_ARGUMENT;
		r_sync_mask |= D3D12_BARRIER_SYNC_EXECUTE_INDIRECT;
	}

	if (p_access.has_flag(RDD::BARRIER_ACCESS_INDEX_READ_BIT)) {
		r_access |= D3D12_BARRIER_ACCESS_INDEX_BUFFER;
		r_sync_mask |= D3D12_BARRIER_SYNC_INDEX_INPUT | D3D12_BARRIER_SYNC_DRAW;
	}

	if (p_access.has_flag(RDD::BARRIER_ACCESS_VERTEX_ATTRIBUTE_READ_BIT)) {
		r_access |= D3D12_BARRIER_ACCESS_VERTEX_BUFFER;
		r_sync_mask |= D3D12_BARRIER_SYNC_VERTEX_SHADING | D3D12_BARRIER_SYNC_DRAW | D3D12_BARRIER_SYNC_ALL_SHADING;
	}

	if (p_access.has_flag(RDD::BARRIER_ACCESS_UNIFORM_READ_BIT)) {
		r_access |= D3D12_BARRIER_ACCESS_CONSTANT_BUFFER;
		// Ray tracing shaders read uniforms too (the buffers a ray tracing list declares): without it, such a read before a
		// copy fell back to the common access, an invalid global barrier.
		r_sync_mask |= D3D12_BARRIER_SYNC_VERTEX_SHADING | D3D12_BARRIER_SYNC_PIXEL_SHADING | D3D12_BARRIER_SYNC_COMPUTE_SHADING |
				D3D12_BARRIER_SYNC_DRAW | D3D12_BARRIER_SYNC_ALL_SHADING | D3D12_BARRIER_SYNC_RAYTRACING;
	}

	if (p_access.has_flag(RDD::BARRIER_ACCESS_INPUT_ATTACHMENT_READ_BIT)) {
		r_access |= D3D12_BARRIER_ACCESS_RENDER_TARGET;
		r_sync_mask |= D3D12_BARRIER_SYNC_DRAW | D3D12_BARRIER_SYNC_RENDER_TARGET;
	}

	if (p_access.has_flag(RDD::BARRIER_ACCESS_COPY_READ_BIT)) {
		r_access |= D3D12_BARRIER_ACCESS_COPY_SOURCE;
		r_sync_mask |= D3D12_BARRIER_SYNC_COPY;
	}

	if (p_access.has_flag(RDD::BARRIER_ACCESS_COPY_WRITE_BIT)) {
		r_access |= D3D12_BARRIER_ACCESS_COPY_DEST;
		r_sync_mask |= D3D12_BARRIER_SYNC_COPY;
	}

	if (p_access.has_flag(RDD::BARRIER_ACCESS_RESOLVE_READ_BIT)) {
		r_access |= D3D12_BARRIER_ACCESS_RESOLVE_SOURCE;
		r_sync_mask |= D3D12_BARRIER_SYNC_RESOLVE;
	}

	if (p_access.has_flag(RDD::BARRIER_ACCESS_RESOLVE_WRITE_BIT)) {
		r_access |= D3D12_BARRIER_ACCESS_RESOLVE_DEST;
		r_sync_mask |= D3D12_BARRIER_SYNC_RESOLVE;
	}

	if (p_access.has_flag(RDD::BARRIER_ACCESS_FRAGMENT_SHADING_RATE_ATTACHMENT_READ_BIT)) {
		r_access |= D3D12_BARRIER_ACCESS_SHADING_RATE_SOURCE;
		r_sync_mask |= D3D12_BARRIER_SYNC_PIXEL_SHADING | D3D12_BARRIER_SYNC_ALL_SHADING;
	}

	const D3D12_BARRIER_SYNC unordered_access_mask = D3D12_BARRIER_SYNC_VERTEX_SHADING | D3D12_BARRIER_SYNC_PIXEL_SHADING | D3D12_BARRIER_SYNC_COMPUTE_SHADING |
			D3D12_BARRIER_SYNC_VERTEX_SHADING | D3D12_BARRIER_SYNC_DRAW | D3D12_BARRIER_SYNC_ALL_SHADING | D3D12_BARRIER_SYNC_CLEAR_UNORDERED_ACCESS_VIEW |
			D3D12_BARRIER_SYNC_EMIT_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO | D3D12_BARRIER_SYNC_RAYTRACING;

	if (p_access.has_flag(RDD::BARRIER_ACCESS_STORAGE_CLEAR_BIT)) {
		r_access |= D3D12_BARRIER_ACCESS_UNORDERED_ACCESS;
		r_sync_mask |= unordered_access_mask;
	}

	if (p_access.has_flag(RDD::BARRIER_ACCESS_ACCELERATION_STRUCTURE_READ_BIT)) {
		r_access |= D3D12_BARRIER_ACCESS_RAYTRACING_ACCELERATION_STRUCTURE_READ;
		r_sync_mask |= D3D12_BARRIER_SYNC_COMPUTE_SHADING | D3D12_BARRIER_SYNC_RAYTRACING | D3D12_BARRIER_SYNC_ALL_SHADING |
				D3D12_BARRIER_SYNC_BUILD_RAYTRACING_ACCELERATION_STRUCTURE | D3D12_BARRIER_SYNC_COPY_RAYTRACING_ACCELERATION_STRUCTURE | D3D12_BARRIER_SYNC_EMIT_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO;
	}

	if (p_access.has_flag(RDD::BARRIER_ACCESS_ACCELERATION_STRUCTURE_WRITE_BIT)) {
		r_access |= D3D12_BARRIER_ACCESS_RAYTRACING_ACCELERATION_STRUCTURE_WRITE;
		r_sync_mask |= D3D12_BARRIER_SYNC_COMPUTE_SHADING | D3D12_BARRIER_SYNC_RAYTRACING | D3D12_BARRIER_SYNC_ALL_SHADING | D3D12_BARRIER_SYNC_BUILD_RAYTRACING_ACCELERATION_STRUCTURE | D3D12_BARRIER_SYNC_COPY_RAYTRACING_ACCELERATION_STRUCTURE;
	}

	// These access bits only have compatibility with certain layouts unlike in Vulkan where they imply specific operations in the same layout.
	if (p_access.has_flag(RDD::BARRIER_ACCESS_SHADER_WRITE_BIT)) {
		r_access |= D3D12_BARRIER_ACCESS_UNORDERED_ACCESS;
		r_sync_mask |= unordered_access_mask;
	} else if (p_access.has_flag(RDD::BARRIER_ACCESS_SHADER_READ_BIT)) {
		if (p_texture_layout == RDD::TEXTURE_LAYOUT_STORAGE_OPTIMAL) {
			// Unordered access must be enforced if the texture is using the storage layout.
			r_access |= D3D12_BARRIER_ACCESS_UNORDERED_ACCESS;
			r_sync_mask |= unordered_access_mask;
		} else {
			r_access |= D3D12_BARRIER_ACCESS_SHADER_RESOURCE;
			r_sync_mask |= D3D12_BARRIER_SYNC_VERTEX_SHADING | D3D12_BARRIER_SYNC_PIXEL_SHADING | D3D12_BARRIER_SYNC_COMPUTE_SHADING | D3D12_BARRIER_SYNC_DRAW | D3D12_BARRIER_SYNC_ALL_SHADING |
					D3D12_BARRIER_SYNC_BUILD_RAYTRACING_ACCELERATION_STRUCTURE | D3D12_BARRIER_SYNC_RAYTRACING;
		}
	}

	if (p_access.has_flag(RDD::BARRIER_ACCESS_COLOR_ATTACHMENT_WRITE_BIT) || p_access.has_flag(RDD::BARRIER_ACCESS_COLOR_ATTACHMENT_READ_BIT)) {
		r_access |= D3D12_BARRIER_ACCESS_RENDER_TARGET;
		r_sync_mask |= D3D12_BARRIER_SYNC_DRAW | D3D12_BARRIER_SYNC_RENDER_TARGET;
	}

	if (p_access.has_flag(RDD::BARRIER_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT)) {
		r_access |= D3D12_BARRIER_ACCESS_DEPTH_STENCIL_WRITE;
		r_sync_mask |= D3D12_BARRIER_SYNC_DRAW | D3D12_BARRIER_SYNC_DEPTH_STENCIL;
	} else if (p_access.has_flag(RDD::BARRIER_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT)) {
		r_access |= D3D12_BARRIER_ACCESS_DEPTH_STENCIL_READ;
		r_sync_mask |= D3D12_BARRIER_SYNC_DRAW | D3D12_BARRIER_SYNC_DEPTH_STENCIL;
	}
}

static void _rd_stages_to_d3d12(BitField<RDD::PipelineStageBits> p_stages, D3D12_BARRIER_SYNC &r_sync) {
	if (p_stages.has_flag(RDD::PIPELINE_STAGE_ALL_COMMANDS_BIT)) {
		r_sync = D3D12_BARRIER_SYNC_ALL;
	} else {
		if (p_stages.has_flag(RDD::PIPELINE_STAGE_DRAW_INDIRECT_BIT)) {
			r_sync |= D3D12_BARRIER_SYNC_EXECUTE_INDIRECT;
		}

		if (p_stages.has_flag(RDD::PIPELINE_STAGE_VERTEX_INPUT_BIT)) {
			r_sync |= D3D12_BARRIER_SYNC_INDEX_INPUT;
		}

		if (p_stages.has_flag(RDD::PIPELINE_STAGE_VERTEX_SHADER_BIT)) {
			r_sync |= D3D12_BARRIER_SYNC_VERTEX_SHADING;
		}

		if (p_stages.has_flag(RDD::PIPELINE_STAGE_TESSELLATION_CONTROL_SHADER_BIT) || p_stages.has_flag(RDD::PIPELINE_STAGE_TESSELLATION_EVALUATION_SHADER_BIT) || p_stages.has_flag(RDD::PIPELINE_STAGE_GEOMETRY_SHADER_BIT)) {
			// There's no granularity for tessellation or geometry stages. The specification defines it as part of vertex shading.
			r_sync |= D3D12_BARRIER_SYNC_VERTEX_SHADING;
		}

		if (p_stages.has_flag(RDD::PIPELINE_STAGE_FRAGMENT_SHADER_BIT) || p_stages.has_flag(RDD::PIPELINE_STAGE_FRAGMENT_SHADING_RATE_ATTACHMENT_BIT)) {
			r_sync |= D3D12_BARRIER_SYNC_PIXEL_SHADING;
		}

		if (p_stages.has_flag(RDD::PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT) || p_stages.has_flag(RDD::PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT)) {
			// Covers both read and write operations for depth stencil.
			r_sync |= D3D12_BARRIER_SYNC_DEPTH_STENCIL;
		}

		if (p_stages.has_flag(RDD::PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT)) {
			r_sync |= D3D12_BARRIER_SYNC_RENDER_TARGET;
		}

		if (p_stages.has_flag(RDD::PIPELINE_STAGE_COMPUTE_SHADER_BIT)) {
			r_sync |= D3D12_BARRIER_SYNC_COMPUTE_SHADING;
		}

		if (p_stages.has_flag(RDD::PIPELINE_STAGE_COPY_BIT)) {
			r_sync |= D3D12_BARRIER_SYNC_COPY;
		}

		if (p_stages.has_flag(RDD::PIPELINE_STAGE_RESOLVE_BIT)) {
			r_sync |= D3D12_BARRIER_SYNC_RESOLVE;
		}

		if (p_stages.has_flag(RDD::PIPELINE_STAGE_CLEAR_STORAGE_BIT)) {
			r_sync |= D3D12_BARRIER_SYNC_CLEAR_UNORDERED_ACCESS_VIEW;
		}

		if (p_stages.has_flag(RDD::PIPELINE_STAGE_ALL_GRAPHICS_BIT)) {
			r_sync |= D3D12_BARRIER_SYNC_DRAW;
		}

		if (p_stages.has_flag(RDD::PIPELINE_STAGE_RAY_TRACING_SHADER_BIT)) {
			r_sync |= D3D12_BARRIER_SYNC_RAYTRACING;
		}

		if (p_stages.has_flag(RDD::PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT)) {
			r_sync |= D3D12_BARRIER_SYNC_EMIT_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO | D3D12_BARRIER_SYNC_BUILD_RAYTRACING_ACCELERATION_STRUCTURE | D3D12_BARRIER_SYNC_COPY_RAYTRACING_ACCELERATION_STRUCTURE;
		}
	}
}

// The synchronization scopes reserved to their own accesses (Enhanced Barriers spec, "Access Bits Barrier Sync
// Compatibility": UAV clears with D3D12_BARRIER_ACCESS_UNORDERED_ACCESS, acceleration structure operations with their own
// accesses). The runtime refuses them with any other access, D3D12_BARRIER_ACCESS_COMMON and _NO_ACCESS included: the
// command list then fails to close and the device is removed (DXGI_ERROR_INVALID_CALL).
static constexpr D3D12_BARRIER_SYNC RESERVED_SYNC_SCOPES = D3D12_BARRIER_SYNC_CLEAR_UNORDERED_ACCESS_VIEW | D3D12_BARRIER_SYNC_BUILD_RAYTRACING_ACCELERATION_STRUCTURE |
		D3D12_BARRIER_SYNC_COPY_RAYTRACING_ACCELERATION_STRUCTURE | D3D12_BARRIER_SYNC_EMIT_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO;

// A global barrier from the common access must go to it (D3D12 removes the device otherwise): a source access without a
// compatible stage falls back to it (_rd_stages_and_access_to_d3d12()). Toward no access, nothing after it waits: skipped.
// A reserved scope after it (a UAV clear) cannot take the common access: the whole queue waits instead.
static void _push_global_barrier(LocalVector<D3D12_GLOBAL_BARRIER> &r_barriers, D3D12_GLOBAL_BARRIER p_barrier) {
	if (p_barrier.AccessBefore == D3D12_BARRIER_ACCESS_COMMON && p_barrier.AccessAfter != D3D12_BARRIER_ACCESS_COMMON) {
		if (p_barrier.AccessAfter == D3D12_BARRIER_ACCESS_NO_ACCESS) {
			return;
		}
		p_barrier.AccessAfter = D3D12_BARRIER_ACCESS_COMMON;
		if (p_barrier.SyncAfter & RESERVED_SYNC_SCOPES) {
			p_barrier.SyncAfter = D3D12_BARRIER_SYNC_ALL;
		}
	}
	r_barriers.push_back(p_barrier);
}

// D3D12 requires every synchronization bit of a barrier to be compatible with every access bit, where Vulkan's stage and
// access masks are independent: a RenderingDeviceGraph barrier gathers the stages and accesses of several commands (a copy
// and a compute pass, or every command after a TLAS build: RenderingDeviceGraph), so its source side is split into one
// global barrier per group of accesses sharing a compatible scope. An access without a compatible stage among the source
// ones waits on its own stage instead, which only waits for more work.
static void _push_split_global_barrier(LocalVector<D3D12_GLOBAL_BARRIER> &r_barriers, const D3D12_GLOBAL_BARRIER &p_barrier) {
	if (p_barrier.SyncBefore == D3D12_BARRIER_SYNC_ALL || p_barrier.SyncBefore == D3D12_BARRIER_SYNC_NONE ||
			p_barrier.AccessBefore == D3D12_BARRIER_ACCESS_COMMON || (p_barrier.AccessBefore & D3D12_BARRIER_ACCESS_NO_ACCESS)) {
		_push_global_barrier(r_barriers, p_barrier);
		return;
	}

	struct AccessSyncs {
		D3D12_BARRIER_ACCESS access;
		D3D12_BARRIER_SYNC compatible;
		D3D12_BARRIER_SYNC own;
	};
	const D3D12_BARRIER_SYNC shading = D3D12_BARRIER_SYNC_VERTEX_SHADING | D3D12_BARRIER_SYNC_PIXEL_SHADING | D3D12_BARRIER_SYNC_COMPUTE_SHADING |
			D3D12_BARRIER_SYNC_RAYTRACING | D3D12_BARRIER_SYNC_DRAW | D3D12_BARRIER_SYNC_ALL_SHADING | D3D12_BARRIER_SYNC_NON_PIXEL_SHADING;
	const AccessSyncs table[] = {
		{ D3D12_BARRIER_ACCESS_VERTEX_BUFFER, D3D12_BARRIER_SYNC_VERTEX_SHADING | D3D12_BARRIER_SYNC_DRAW | D3D12_BARRIER_SYNC_ALL_SHADING, D3D12_BARRIER_SYNC_VERTEX_SHADING },
		{ D3D12_BARRIER_ACCESS_CONSTANT_BUFFER, shading, D3D12_BARRIER_SYNC_ALL_SHADING },
		{ D3D12_BARRIER_ACCESS_INDEX_BUFFER, D3D12_BARRIER_SYNC_INDEX_INPUT | D3D12_BARRIER_SYNC_DRAW, D3D12_BARRIER_SYNC_INDEX_INPUT },
		{ D3D12_BARRIER_ACCESS_RENDER_TARGET, D3D12_BARRIER_SYNC_RENDER_TARGET | D3D12_BARRIER_SYNC_DRAW, D3D12_BARRIER_SYNC_RENDER_TARGET },
		{ D3D12_BARRIER_ACCESS_UNORDERED_ACCESS, shading | D3D12_BARRIER_SYNC_CLEAR_UNORDERED_ACCESS_VIEW | D3D12_BARRIER_SYNC_EMIT_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO, D3D12_BARRIER_SYNC_ALL_SHADING },
		{ D3D12_BARRIER_ACCESS_DEPTH_STENCIL_WRITE | D3D12_BARRIER_ACCESS_DEPTH_STENCIL_READ, D3D12_BARRIER_SYNC_DEPTH_STENCIL | D3D12_BARRIER_SYNC_DRAW, D3D12_BARRIER_SYNC_DEPTH_STENCIL },
		{ D3D12_BARRIER_ACCESS_SHADER_RESOURCE, shading | D3D12_BARRIER_SYNC_BUILD_RAYTRACING_ACCELERATION_STRUCTURE, D3D12_BARRIER_SYNC_ALL_SHADING },
		{ D3D12_BARRIER_ACCESS_INDIRECT_ARGUMENT, D3D12_BARRIER_SYNC_EXECUTE_INDIRECT, D3D12_BARRIER_SYNC_EXECUTE_INDIRECT },
		{ D3D12_BARRIER_ACCESS_COPY_DEST | D3D12_BARRIER_ACCESS_COPY_SOURCE, D3D12_BARRIER_SYNC_COPY, D3D12_BARRIER_SYNC_COPY },
		{ D3D12_BARRIER_ACCESS_RESOLVE_DEST | D3D12_BARRIER_ACCESS_RESOLVE_SOURCE, D3D12_BARRIER_SYNC_RESOLVE, D3D12_BARRIER_SYNC_RESOLVE },
		{ D3D12_BARRIER_ACCESS_RAYTRACING_ACCELERATION_STRUCTURE_READ, D3D12_BARRIER_SYNC_COMPUTE_SHADING | D3D12_BARRIER_SYNC_RAYTRACING | D3D12_BARRIER_SYNC_ALL_SHADING | D3D12_BARRIER_SYNC_NON_PIXEL_SHADING | D3D12_BARRIER_SYNC_BUILD_RAYTRACING_ACCELERATION_STRUCTURE | D3D12_BARRIER_SYNC_COPY_RAYTRACING_ACCELERATION_STRUCTURE | D3D12_BARRIER_SYNC_EMIT_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO, D3D12_BARRIER_SYNC_ALL_SHADING },
		{ D3D12_BARRIER_ACCESS_RAYTRACING_ACCELERATION_STRUCTURE_WRITE, D3D12_BARRIER_SYNC_BUILD_RAYTRACING_ACCELERATION_STRUCTURE | D3D12_BARRIER_SYNC_COPY_RAYTRACING_ACCELERATION_STRUCTURE, D3D12_BARRIER_SYNC_BUILD_RAYTRACING_ACCELERATION_STRUCTURE },
		{ D3D12_BARRIER_ACCESS_SHADING_RATE_SOURCE, D3D12_BARRIER_SYNC_PIXEL_SHADING | D3D12_BARRIER_SYNC_ALL_SHADING, D3D12_BARRIER_SYNC_PIXEL_SHADING },
	};

	static_assert(sizeof(table) / sizeof(table[0]) < 16);
	D3D12_BARRIER_SYNC group_syncs[16];
	D3D12_BARRIER_ACCESS group_accesses[16];
	uint32_t group_count = 0;
	D3D12_BARRIER_ACCESS remaining = p_barrier.AccessBefore;
	auto add = [&](D3D12_BARRIER_SYNC p_sync, D3D12_BARRIER_ACCESS p_access) {
		for (uint32_t i = 0; i < group_count; i++) {
			if (group_syncs[i] == p_sync) {
				group_accesses[i] |= p_access;
				return;
			}
		}
		group_syncs[group_count] = p_sync;
		group_accesses[group_count] = p_access;
		group_count++;
	};
	for (const AccessSyncs &entry : table) {
		const D3D12_BARRIER_ACCESS access = p_barrier.AccessBefore & entry.access;
		if (access) {
			const D3D12_BARRIER_SYNC sync = p_barrier.SyncBefore & entry.compatible;
			add(sync ? sync : entry.own, access);
			remaining &= ~entry.access;
		}
	}
	if (remaining) {
		add(p_barrier.SyncBefore, remaining); // Not in the table: as before.
	}

	for (uint32_t i = 0; i < group_count; i++) {
		D3D12_GLOBAL_BARRIER barrier = p_barrier;
		barrier.SyncBefore = group_syncs[i];
		barrier.AccessBefore = group_accesses[i];
		_push_global_barrier(r_barriers, barrier);
	}
}

// The synchronization of a barrier that waits for stages without any access: D3D12_BARRIER_SYNC_NONE would state nothing
// accessed the resource earlier in the ExecuteCommandLists scope, which a resource the render graph starts tracking (or
// discards) may have been. The scopes reserved to their own accesses (UAV clears, acceleration structure builds) do not
// accept D3D12_BARRIER_ACCESS_NO_ACCESS: the whole queue is waited for instead.
static D3D12_BARRIER_SYNC _rd_stages_to_d3d12_without_access(BitField<RDD::PipelineStageBits> p_stages) {
	D3D12_BARRIER_SYNC sync = D3D12_BARRIER_SYNC_NONE;
	_rd_stages_to_d3d12(p_stages, sync);
	if (sync & RESERVED_SYNC_SCOPES) {
		sync = D3D12_BARRIER_SYNC_ALL;
	}
	return sync;
}

static void _rd_stages_and_access_to_d3d12(BitField<RDD::PipelineStageBits> p_stages, RDD::TextureLayout p_texture_layout, BitField<RDD::BarrierAccessBits> p_access, D3D12_BARRIER_SYNC &r_sync, D3D12_BARRIER_ACCESS &r_access) {
	D3D12_BARRIER_SYNC sync_mask;
	r_sync = D3D12_BARRIER_SYNC_NONE;

	if (p_texture_layout == RDD::TEXTURE_LAYOUT_UNDEFINED) {
		// Undefined texture layouts allow no access, but the barrier still waits for the stages ordered before it.
		r_access = D3D12_BARRIER_ACCESS_NO_ACCESS;
		r_sync = _rd_stages_to_d3d12_without_access(p_stages);
		return;
	}

	// Convert access bits to the D3D12 barrier access bits.
	_rd_access_to_d3d12_and_mask(p_access, p_texture_layout, r_access, sync_mask);

	if (p_texture_layout != RDD::TEXTURE_LAYOUT_MAX) {
		// Only allow the access bits compatible with the texture layout.
		r_access &= _rd_texture_layout_access_mask(p_texture_layout);
	}

	// Convert stage bits to the D3D12 synchronization scope bits.
	_rd_stages_to_d3d12(p_stages, r_sync);

	// Only enable synchronization stages compatible with the access bits that were used.
	r_sync &= sync_mask;

	if (r_sync == D3D12_BARRIER_SYNC_NONE) {
		if (p_access.is_empty()) {
			// No access in particular is required: an execution dependency on the stages alone, as in Vulkan.
			r_access = D3D12_BARRIER_ACCESS_NO_ACCESS;
			r_sync = _rd_stages_to_d3d12_without_access(p_stages);
		} else {
			// Access is required but the synchronization scope wasn't compatible. We fall back to the global synchronization scope and access.
			r_sync = D3D12_BARRIER_SYNC_ALL;
			r_access = D3D12_BARRIER_ACCESS_COMMON;
		}
	}
}

static D3D12_BARRIER_LAYOUT _rd_texture_layout_to_d3d12_barrier_layout(RDD::TextureLayout p_texture_layout, D3D12_COMMAND_LIST_TYPE p_list_type) {
	// Copy queues can only use COMMON or UNDEFINED layouts - they don't support COPY_SOURCE/COPY_DEST with enhanced barriers.
	if (p_list_type == D3D12_COMMAND_LIST_TYPE_COPY) {
		switch (p_texture_layout) {
			case RDD::TEXTURE_LAYOUT_UNDEFINED:
				return D3D12_BARRIER_LAYOUT_UNDEFINED;
			default:
				// All other layouts must be COMMON for copy queues.
				return D3D12_BARRIER_LAYOUT_COMMON;
		}
	}

	switch (p_texture_layout) {
		case RDD::TEXTURE_LAYOUT_UNDEFINED:
			return D3D12_BARRIER_LAYOUT_UNDEFINED;
		case RDD::TEXTURE_LAYOUT_GENERAL:
			return D3D12_BARRIER_LAYOUT_COMMON;
		case RDD::TEXTURE_LAYOUT_STORAGE_OPTIMAL:
			return D3D12_BARRIER_LAYOUT_UNORDERED_ACCESS;
		case RDD::TEXTURE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL:
			return D3D12_BARRIER_LAYOUT_RENDER_TARGET;
		case RDD::TEXTURE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL:
			return D3D12_BARRIER_LAYOUT_DEPTH_STENCIL_WRITE;
		case RDD::TEXTURE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL:
			return D3D12_BARRIER_LAYOUT_DEPTH_STENCIL_READ;
		case RDD::TEXTURE_LAYOUT_SHADER_READ_ONLY_OPTIMAL:
			return D3D12_BARRIER_LAYOUT_SHADER_RESOURCE;
		case RDD::TEXTURE_LAYOUT_COPY_SRC_OPTIMAL:
			return D3D12_BARRIER_LAYOUT_COPY_SOURCE;
		case RDD::TEXTURE_LAYOUT_COPY_DST_OPTIMAL:
			return D3D12_BARRIER_LAYOUT_COPY_DEST;
		case RDD::TEXTURE_LAYOUT_RESOLVE_SRC_OPTIMAL:
			return D3D12_BARRIER_LAYOUT_RESOLVE_SOURCE;
		case RDD::TEXTURE_LAYOUT_RESOLVE_DST_OPTIMAL:
			return D3D12_BARRIER_LAYOUT_RESOLVE_DEST;
		case RDD::TEXTURE_LAYOUT_FRAGMENT_SHADING_RATE_ATTACHMENT_OPTIMAL:
			return D3D12_BARRIER_LAYOUT_SHADING_RATE_SOURCE;
		case RDD::TEXTURE_LAYOUT_FRAGMENT_DENSITY_MAP_ATTACHMENT_OPTIMAL:
			DEV_ASSERT(false && "Fragment density maps are not supported in D3D12.");
			return D3D12_BARRIER_LAYOUT_UNDEFINED;
		default:
			DEV_ASSERT(false && "Unknown texture layout.");
			return D3D12_BARRIER_LAYOUT_UNDEFINED;
	}
}

static D3D12_RESOURCE_STATES _callback_layout_to_legacy_state(RDD::TextureLayout p_layout) {
	switch (p_layout) {
		case RDD::TEXTURE_LAYOUT_SHADER_READ_ONLY_OPTIMAL:
			// What Streamline's DLSS guide requires for inputs, and FidelityFX's COMPUTE_READ.
			return D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
		case RDD::TEXTURE_LAYOUT_STORAGE_OPTIMAL:
			return D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
		case RDD::TEXTURE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL:
			return D3D12_RESOURCE_STATE_RENDER_TARGET;
		case RDD::TEXTURE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL:
			return D3D12_RESOURCE_STATE_DEPTH_WRITE;
		case RDD::TEXTURE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL:
			return D3D12_RESOURCE_STATE_DEPTH_READ;
		case RDD::TEXTURE_LAYOUT_COPY_SRC_OPTIMAL:
			return D3D12_RESOURCE_STATE_COPY_SOURCE;
		case RDD::TEXTURE_LAYOUT_COPY_DST_OPTIMAL:
			return D3D12_RESOURCE_STATE_COPY_DEST;
		case RDD::TEXTURE_LAYOUT_RESOLVE_SRC_OPTIMAL:
			return D3D12_RESOURCE_STATE_RESOLVE_SOURCE;
		case RDD::TEXTURE_LAYOUT_RESOLVE_DST_OPTIMAL:
			return D3D12_RESOURCE_STATE_RESOLVE_DEST;
		case RDD::TEXTURE_LAYOUT_GENERAL:
			// Textures handed to Streamline and FidelityFX, announced in COMMON (see _check_capabilities()).
			return D3D12_RESOURCE_STATE_COMMON;
		default:
			return (D3D12_RESOURCE_STATES)-1;
	}
}

void RenderingDeviceDriverD3D12::command_prepare_callback_textures(CommandBufferID p_cmd_buffer, VectorView<CallbackTexture> p_textures) {
	if (barrier_capabilities.enhanced_barriers_supported) {
		return; // The render graph's barriers already did it.
	}

	CommandBufferInfo *cmd_buf_info = (CommandBufferInfo *)p_cmd_buffer.id;

	// The batched transitions are lazy and may merge states, but the callback needs the exact state it announces:
	// settle the pending batch, then transition explicitly. The callback restores that state before it returns.
	_resource_transitions_flush(cmd_buf_info);

	thread_local LocalVector<D3D12_RESOURCE_BARRIER> barriers;
	barriers.clear();
	for (uint32_t i = 0; i < p_textures.size(); i++) {
		const D3D12_RESOURCE_STATES wanted_state = _callback_layout_to_legacy_state(p_textures[i].layout);
		if (wanted_state == (D3D12_RESOURCE_STATES)-1) {
			continue;
		}
		TextureInfo *tex_info = (TextureInfo *)p_textures[i].texture.id;
		ResourceInfo::States *res_states = tex_info->states_ptr;
		const uint32_t num_subresources = res_states->subresource_states.size();
		uint32_t planes = 1;
		if ((tex_info->desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)) {
			planes = format_get_plane_count(tex_info->format);
		}
		for (uint32_t layer = 0; layer < tex_info->layers; layer++) {
			for (uint32_t mip = 0; mip < tex_info->mipmaps; mip++) {
				const uint32_t subresource = D3D12CalcSubresource(tex_info->base_mip + mip, tex_info->base_layer + layer, 0, tex_info->desc.MipLevels, tex_info->desc.ArraySize());
				D3D12_RESOURCE_STATES &curr_state = res_states->subresource_states[subresource];
				if (curr_state == wanted_state) {
					if (wanted_state == D3D12_RESOURCE_STATE_UNORDERED_ACCESS) {
						barriers.push_back(CD3DX12_RESOURCE_BARRIER::UAV(tex_info->resource));
					}
					continue;
				}
				for (uint32_t plane = 0; plane < planes; plane++) {
					barriers.push_back(CD3DX12_RESOURCE_BARRIER::Transition(tex_info->resource, curr_state, wanted_state, subresource + plane * num_subresources));
				}
				curr_state = wanted_state;
			}
		}
	}
	if (!barriers.is_empty()) {
		cmd_buf_info->cmd_list->ResourceBarrier(barriers.size(), barriers.ptr());
	}
}

void RenderingDeviceDriverD3D12::command_pipeline_barrier(CommandBufferID p_cmd_buffer,
		BitField<PipelineStageBits> p_src_stages,
		BitField<PipelineStageBits> p_dst_stages,
		VectorView<RDD::MemoryAccessBarrier> p_memory_barriers,
		VectorView<RDD::BufferBarrier> p_buffer_barriers,
		VectorView<RDD::TextureBarrier> p_texture_barriers,
		VectorView<AccelerationStructureBarrier> p_acceleration_structure_barriers) {
	if (!barrier_capabilities.enhanced_barriers_supported) {
		// The legacy path tracks resource states itself, so the graph only asks it for memory barriers between untracked
		// work (batched acceleration structure builds, untracked_barrier()). Their legacy equivalent is a UAV barrier
		// without a resource: "any UAV access could require the barrier" (D3D12_RESOURCE_UAV_BARRIER), which also orders
		// acceleration structure writes and reads (DXR spec, "Synchronizing acceleration structure memory writes/reads").
		if (p_memory_barriers.size() > 0) {
			CommandBufferInfo *cmd_buf_info = (CommandBufferInfo *)(p_cmd_buffer.id);
			_resource_transitions_flush(cmd_buf_info);
			const D3D12_RESOURCE_BARRIER uav_barrier = CD3DX12_RESOURCE_BARRIER::UAV(nullptr);
			cmd_buf_info->cmd_list->ResourceBarrier(1, &uav_barrier);
		}
		return;
	}

	if (p_memory_barriers.size() == 0 && p_buffer_barriers.size() == 0 && p_texture_barriers.size() == 0 && p_acceleration_structure_barriers.size() == 0) {
		// At least one barrier must be present in the arguments.
		return;
	}

	const CommandBufferInfo *cmd_buf_info = (const CommandBufferInfo *)(p_cmd_buffer.id);

	// Convert the RDD barriers to D3D12 enhanced barriers.
	thread_local LocalVector<D3D12_GLOBAL_BARRIER> global_barriers;
	thread_local LocalVector<D3D12_BUFFER_BARRIER> buffer_barriers;
	thread_local LocalVector<D3D12_TEXTURE_BARRIER> texture_barriers;
	global_barriers.clear();
	buffer_barriers.clear();
	texture_barriers.clear();

	D3D12_GLOBAL_BARRIER global_barrier = {};
	bool after_acceleration_structure_write = false;
	for (uint32_t i = 0; i < p_memory_barriers.size(); i++) {
		const MemoryAccessBarrier &memory_barrier = p_memory_barriers[i];
		_rd_stages_and_access_to_d3d12(p_src_stages, RDD::TEXTURE_LAYOUT_MAX, memory_barrier.src_access, global_barrier.SyncBefore, global_barrier.AccessBefore);
		_rd_stages_and_access_to_d3d12(p_dst_stages, RDD::TEXTURE_LAYOUT_MAX, memory_barrier.dst_access, global_barrier.SyncAfter, global_barrier.AccessAfter);
		_push_split_global_barrier(global_barriers, global_barrier);
		after_acceleration_structure_write = after_acceleration_structure_write || memory_barrier.src_access.has_flag(RDD::BARRIER_ACCESS_ACCELERATION_STRUCTURE_WRITE_BIT);
	}
	for (uint32_t i = 0; i < p_acceleration_structure_barriers.size(); i++) {
		after_acceleration_structure_write = after_acceleration_structure_write || p_acceleration_structure_barriers[i].src_access.has_flag(RDD::BARRIER_ACCESS_ACCELERATION_STRUCTURE_WRITE_BIT);
	}
	if (after_acceleration_structure_write && cmd_buf_info->list_type != D3D12_COMMAND_LIST_TYPE_COPY) {
		// After an acceleration structure build (BLAS, TLAS, refit, opacity micromap), also the barrier the DXR samples put
		// there, a UAV barrier, in the enhanced form the Enhanced Barriers spec gives as its equivalent ("UAV Barriers":
		// SyncBefore = SyncAfter = ALL_SHADING | BUILD | COPY | EMIT_POSTBUILD_INFO, AccessBefore = AccessAfter =
		// UNORDERED_ACCESS | RTAS_WRITE | RTAS_READ). The barrier converted above (e.g. BUILD -> RAYTRACING, RTAS_WRITE ->
		// RTAS_READ) is valid but Intel's D3D12 driver did not honor it (Arc B580, 32.0.101.9150 and .9175): the first
		// DispatchRays after a TLAS build in the same command list traced the unbuilt TLAS, even after a SYNC_ALL / COMMON
		// global barrier, and path tracing showed white dots and hung in DispatchRays; this form and a legacy UAV barrier
		// work (render-benches/raytcurrenttest, ptsnowtest; INTEL-D3D12-AS-BUILD-BARRIER-WA.md). Every vendor gets it.
		const D3D12_BARRIER_SYNC sync = D3D12_BARRIER_SYNC_ALL_SHADING | D3D12_BARRIER_SYNC_BUILD_RAYTRACING_ACCELERATION_STRUCTURE |
				D3D12_BARRIER_SYNC_COPY_RAYTRACING_ACCELERATION_STRUCTURE | D3D12_BARRIER_SYNC_EMIT_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO;
		const D3D12_BARRIER_ACCESS access = D3D12_BARRIER_ACCESS_UNORDERED_ACCESS | D3D12_BARRIER_ACCESS_RAYTRACING_ACCELERATION_STRUCTURE_WRITE |
				D3D12_BARRIER_ACCESS_RAYTRACING_ACCELERATION_STRUCTURE_READ;
		D3D12_GLOBAL_BARRIER uav_equivalent = {};
		uav_equivalent.SyncBefore = sync;
		uav_equivalent.SyncAfter = sync;
		uav_equivalent.AccessBefore = access;
		uav_equivalent.AccessAfter = access;
		global_barriers.push_back(uav_equivalent);
	}

	const bool copy_list = cmd_buf_info->list_type == D3D12_COMMAND_LIST_TYPE_COPY;

	D3D12_BUFFER_BARRIER buffer_barrier_d3d12 = {};
	buffer_barrier_d3d12.Offset = 0;
	buffer_barrier_d3d12.Size = UINT64_MAX; // The specification says this must be the size of the buffer barrier.
	for (uint32_t i = 0; i < p_buffer_barriers.size(); i++) {
		const BufferBarrier &buffer_barrier_rd = p_buffer_barriers[i];
		const BufferInfo *buffer_info = (const BufferInfo *)(buffer_barrier_rd.buffer.id);
		_rd_stages_and_access_to_d3d12(p_src_stages, RDD::TEXTURE_LAYOUT_MAX, buffer_barrier_rd.src_access, buffer_barrier_d3d12.SyncBefore, buffer_barrier_d3d12.AccessBefore);
		_rd_stages_and_access_to_d3d12(p_dst_stages, RDD::TEXTURE_LAYOUT_MAX, buffer_barrier_rd.dst_access, buffer_barrier_d3d12.SyncAfter, buffer_barrier_d3d12.AccessAfter);
		buffer_barrier_d3d12.pResource = buffer_info->resource;
		buffer_barriers.push_back(buffer_barrier_d3d12);
	}

	for (uint32_t i = 0; i < p_acceleration_structure_barriers.size(); i++) {
		const AccelerationStructureBarrier &acceleration_structure_barrier = p_acceleration_structure_barriers[i];
		const AccelerationStructureInfo *acceleration_structure_info = (const AccelerationStructureInfo *)(acceleration_structure_barrier.acceleration_structure.id);
		const BufferInfo *buffer_info = (const BufferInfo *)(acceleration_structure_info->buffer.id);
		_rd_stages_and_access_to_d3d12(p_src_stages, RDD::TEXTURE_LAYOUT_MAX, acceleration_structure_barrier.src_access, buffer_barrier_d3d12.SyncBefore, buffer_barrier_d3d12.AccessBefore);
		_rd_stages_and_access_to_d3d12(p_dst_stages, RDD::TEXTURE_LAYOUT_MAX, acceleration_structure_barrier.dst_access, buffer_barrier_d3d12.SyncAfter, buffer_barrier_d3d12.AccessAfter);
		buffer_barrier_d3d12.pResource = buffer_info->resource;
		buffer_barriers.push_back(buffer_barrier_d3d12);
	}

	for (uint32_t i = 0; i < p_texture_barriers.size(); i++) {
		// A new one per barrier: a whole-resource barrier leaves the range fields untouched, and stale values from the
		// previous texture would make D3D12 skip subresources of this one.
		D3D12_TEXTURE_BARRIER texture_barrier_d3d12 = {};
		const TextureBarrier &texture_barrier_rd = p_texture_barriers[i];
		const TextureInfo *texture_info = (const TextureInfo *)(texture_barrier_rd.texture.id);
		if (texture_info->main_texture) {
			texture_info = texture_info->main_texture;
		}
		// Textures created for simultaneous access do not need explicit transitions.
		if (texture_info->desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS) {
			continue;
		}
		_rd_stages_and_access_to_d3d12(p_src_stages, texture_barrier_rd.prev_layout, texture_barrier_rd.src_access, texture_barrier_d3d12.SyncBefore, texture_barrier_d3d12.AccessBefore);
		_rd_stages_and_access_to_d3d12(p_dst_stages, texture_barrier_rd.next_layout, texture_barrier_rd.dst_access, texture_barrier_d3d12.SyncAfter, texture_barrier_d3d12.AccessAfter);
		// The accesses a layout does not allow are masked out above, which can leave the common access (0) next to a scope
		// reserved to its own access: RenderingDeviceGraph returns a texture's slices to the layout of the whole texture
		// with the access and stages of the command that then uses the whole texture (a storage clear of a texture whose
		// mips were sampled: SYNC_CLEAR_UNORDERED_ACCESS_VIEW in LAYOUT_SHADER_RESOURCE). The runtime refuses a reserved
		// scope with ACCESS_COMMON (Enhanced Barriers, "Access Bits Barrier Sync Compatibility"; Close() fails E_INVALIDARG
		// and the device is removed): as in _push_global_barrier(), everything waits instead.
		if (texture_barrier_d3d12.AccessBefore == D3D12_BARRIER_ACCESS_COMMON && (texture_barrier_d3d12.SyncBefore & RESERVED_SYNC_SCOPES)) {
			texture_barrier_d3d12.SyncBefore = D3D12_BARRIER_SYNC_ALL;
		}
		if (texture_barrier_d3d12.AccessAfter == D3D12_BARRIER_ACCESS_COMMON && (texture_barrier_d3d12.SyncAfter & RESERVED_SYNC_SCOPES)) {
			texture_barrier_d3d12.SyncAfter = D3D12_BARRIER_SYNC_ALL;
		}
		texture_barrier_d3d12.LayoutBefore = _rd_texture_layout_to_d3d12_barrier_layout(texture_barrier_rd.prev_layout, cmd_buf_info->list_type);
		texture_barrier_d3d12.LayoutAfter = _rd_texture_layout_to_d3d12_barrier_layout(texture_barrier_rd.next_layout, cmd_buf_info->list_type);
		texture_barrier_d3d12.pResource = texture_info->resource;
		if (texture_barrier_rd.subresources.mipmap_count == texture_info->mipmaps && texture_barrier_rd.subresources.layer_count == texture_info->layers) {
			// So, all resources. Then, let's be explicit about it so D3D12 doesn't think
			// we are dealing with a subset of subresources.
			texture_barrier_d3d12.Subresources.IndexOrFirstMipLevel = 0xffffffff;
			texture_barrier_d3d12.Subresources.NumMipLevels = 0;
			// Because NumMipLevels == 0, all the other fields are ignored by D3D12.
		} else {
			texture_barrier_d3d12.Subresources.IndexOrFirstMipLevel = texture_barrier_rd.subresources.base_mipmap;
			texture_barrier_d3d12.Subresources.NumMipLevels = texture_barrier_rd.subresources.mipmap_count;
			texture_barrier_d3d12.Subresources.FirstArraySlice = texture_barrier_rd.subresources.base_layer;
			texture_barrier_d3d12.Subresources.NumArraySlices = texture_barrier_rd.subresources.layer_count;
			texture_barrier_d3d12.Subresources.FirstPlane = _compute_plane_slice(texture_info->format, texture_barrier_rd.subresources.aspect);
			texture_barrier_d3d12.Subresources.NumPlanes = format_get_plane_count(texture_info->format);
		}
		texture_barrier_d3d12.Flags = (texture_barrier_rd.prev_layout == RDD::TEXTURE_LAYOUT_UNDEFINED) ? D3D12_TEXTURE_BARRIER_FLAG_DISCARD : D3D12_TEXTURE_BARRIER_FLAG_NONE;
		if (copy_list) {
			// "Copy queues do not support layout transition Barriers": a texture stays in COMMON there (it is created
			// in it), so the barrier only orders the accesses.
			texture_barrier_d3d12.LayoutBefore = D3D12_BARRIER_LAYOUT_COMMON;
			texture_barrier_d3d12.LayoutAfter = D3D12_BARRIER_LAYOUT_COMMON;
			texture_barrier_d3d12.Flags = D3D12_TEXTURE_BARRIER_FLAG_NONE;
		}
		texture_barriers.push_back(texture_barrier_d3d12);
	}

	// Define the barrier groups and execute.

	D3D12_BARRIER_GROUP barrier_groups[3] = {};
	uint32_t barrier_groups_count = 0;

	if (!global_barriers.is_empty()) {
		D3D12_BARRIER_GROUP &barrier_group = barrier_groups[barrier_groups_count++];
		barrier_group.Type = D3D12_BARRIER_TYPE_GLOBAL;
		barrier_group.NumBarriers = global_barriers.size();
		barrier_group.pGlobalBarriers = global_barriers.ptr();
	}

	if (!buffer_barriers.is_empty()) {
		D3D12_BARRIER_GROUP &barrier_group = barrier_groups[barrier_groups_count++];
		barrier_group.Type = D3D12_BARRIER_TYPE_BUFFER;
		barrier_group.NumBarriers = buffer_barriers.size();
		barrier_group.pBufferBarriers = buffer_barriers.ptr();
	}

	if (!texture_barriers.is_empty()) {
		D3D12_BARRIER_GROUP &barrier_group = barrier_groups[barrier_groups_count++];
		barrier_group.Type = D3D12_BARRIER_TYPE_TEXTURE;
		barrier_group.NumBarriers = texture_barriers.size();
		barrier_group.pTextureBarriers = texture_barriers.ptr();
	}

	if (barrier_groups_count) {
		cmd_buf_info->cmd_list_7->Barrier(barrier_groups_count, barrier_groups);
	}
}

/****************/
/**** FENCES ****/
/****************/

RDD::FenceID RenderingDeviceDriverD3D12::fence_create() {
	ComPtr<ID3D12Fence> d3d_fence;
	HRESULT res = device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(d3d_fence.GetAddressOf()));
	ERR_FAIL_COND_V(!SUCCEEDED(res), FenceID());

	HANDLE event_handle = CreateEvent(nullptr, FALSE, FALSE, nullptr);
	ERR_FAIL_NULL_V(event_handle, FenceID());

	FenceInfo *fence = memnew(FenceInfo);
	fence->d3d_fence = d3d_fence;
	fence->event_handle = event_handle;
	return FenceID(fence);
}

const char *RenderingDeviceDriverD3D12::_device_removed_reason_name(HRESULT p_reason) {
	switch (p_reason) {
		case S_OK:
			return "S_OK (device is not removed)";
		case DXGI_ERROR_DEVICE_HUNG:
			return "DXGI_ERROR_DEVICE_HUNG (the GPU faulted or hung executing commands)";
		case DXGI_ERROR_DEVICE_REMOVED:
			return "DXGI_ERROR_DEVICE_REMOVED (adapter physically removed or driver upgraded)";
		case DXGI_ERROR_DEVICE_RESET:
			return "DXGI_ERROR_DEVICE_RESET (reset caused by another application or the system)";
		case DXGI_ERROR_DRIVER_INTERNAL_ERROR:
			return "DXGI_ERROR_DRIVER_INTERNAL_ERROR (driver crashed, e.g. while compiling a pipeline)";
		case DXGI_ERROR_INVALID_CALL:
			return "DXGI_ERROR_INVALID_CALL (invalid API usage; would be caught by the debug layer)";
		case DXGI_ERROR_ACCESS_DENIED:
			return "DXGI_ERROR_ACCESS_DENIED";
		default:
			return "unknown";
	}
}

void RenderingDeviceDriverD3D12::_report_device_removed(const char *p_where) {
	if (device_removed_reported || device == nullptr) {
		return;
	}
	HRESULT reason = device->GetDeviceRemovedReason();
	if (reason == S_OK) {
		return;
	}
	device_removed_reported = true;
	ERR_PRINT(vformat("D3D12: device removed, first observed in %s. GetDeviceRemovedReason() = 0x%08ux: %s. Every D3D12 error printed after this line is a consequence, not a cause.",
			p_where, (uint64_t)reason, _device_removed_reason_name(reason)));
	if (context_driver->is_dred_enabled()) {
		_print_dred_report();
	}

	// Godot cannot recreate a device, and every call made on a removed one fails: going on only reaches third-party
	// code that does not check (AMD's FSR 3.1 context creation dereferenced a descriptor heap it failed to create, and
	// the game froze in the crash handler). Stop here, as the Vulkan driver does when vkQueueSubmit() reports
	// VK_ERROR_DEVICE_LOST.
	CRASH_NOW_MSG("D3D12 device was removed. This could be due to invalid commands or shaders, a driver issue or a hardware issue. If Windows reset the driver because the GPU stopped responding (TDR), the Windows Event Viewer says so.");
}

static const char *_dred_op_name(D3D12_AUTO_BREADCRUMB_OP p_op) {
	static const char *names[] = { "SetMarker", "BeginEvent", "EndEvent", "DrawInstanced", "DrawIndexedInstanced", "ExecuteIndirect",
		"Dispatch", "CopyBufferRegion", "CopyTextureRegion", "CopyResource", "CopyTiles", "ResolveSubresource", "ClearRenderTargetView",
		"ClearUnorderedAccessView", "ClearDepthStencilView", "ResourceBarrier", "ExecuteBundle", "Present", "ResolveQueryData",
		"BeginSubmission", "EndSubmission", "DecodeFrame", "ProcessFrames", "AtomicCopyBufferUINT", "AtomicCopyBufferUINT64",
		"ResolveSubresourceRegion", "WriteBufferImmediate", "DecodeFrame1", "SetProtectedResourceSession", "DecodeFrame2",
		"ProcessFrames1", "BuildRaytracingAccelerationStructure", "EmitRaytracingAccelerationStructurePostbuildInfo",
		"CopyRaytracingAccelerationStructure", "DispatchRays", "InitializeMetaCommand", "ExecuteMetaCommand", "EstimateMotion",
		"ResolveMotionVectorHeap", "SetPipelineState1", "InitializeExtensionCommand", "ExecuteExtensionCommand", "DispatchMesh",
		"EncodeFrame", "ResolveEncoderOutputMetadata", "Barrier", "BeginCommandList", "DispatchGraph", "SetProgram" };
	static_assert(std_size(names) == D3D12_AUTO_BREADCRUMB_OP_SETPROGRAM + 1);
	return (uint32_t)p_op < std_size(names) ? names[p_op] : "(unknown operation)";
}

static String _dred_name(const wchar_t *p_name_w, const char *p_name_a) {
	if (p_name_w) {
		return String::utf16((const char16_t *)p_name_w);
	}
	return p_name_a ? String(p_name_a) : String("unnamed");
}

void RenderingDeviceDriverD3D12::_print_dred_report() {
	// Microsoft's DRED documentation ("Use DRED to diagnose GPU faults"): each command list's auto-breadcrumbs count the
	// operations the GPU completed; the first operation not counted, in a list the GPU started, is where it stopped.
	ComPtr<ID3D12DeviceRemovedExtendedData1> dred;
	if (!SUCCEEDED(device.As(&dred))) {
		ERR_PRINT("D3D12 DRED: the device has no ID3D12DeviceRemovedExtendedData1.");
		return;
	}
	ComPtr<ID3D12DeviceRemovedExtendedData2> dred2;
	device.As(&dred2);
	if (dred2) {
		print_line(vformat("D3D12 DRED: device state %d (3: hung, 6: fault, 7: page fault, 0: unknown).", (int)dred2->GetDeviceState()));
	}

	D3D12_DRED_AUTO_BREADCRUMBS_OUTPUT1 breadcrumbs = {};
	HRESULT res = dred->GetAutoBreadcrumbsOutput1(&breadcrumbs);
	if (!SUCCEEDED(res)) {
		print_line(vformat("D3D12 DRED: no auto-breadcrumbs (0x%08ux).", (uint64_t)res));
	} else {
		constexpr uint32_t MAX_DETAILED_LISTS = 12;
		uint32_t list_count = 0;
		uint32_t completed_count = 0;
		uint32_t detailed_count = 0;
		for (const D3D12_AUTO_BREADCRUMB_NODE1 *node = breadcrumbs.pHeadAutoBreadcrumbNode; node; node = node->pNext) {
			list_count++;
			const uint32_t count = node->BreadcrumbCount;
			const uint32_t last = node->pLastBreadcrumbValue ? *node->pLastBreadcrumbValue : 0;
			if (last >= count) {
				completed_count++;
				continue;
			}
			const String list_name = _dred_name(node->pCommandListDebugNameW, node->pCommandListDebugNameA);
			const String queue_name = _dred_name(node->pCommandQueueDebugNameW, node->pCommandQueueDebugNameA);
			if (last == 0) {
				print_line(vformat("D3D12 DRED: command list %s (queue %s, %x): not started, %d operations.", list_name, queue_name, (uint64_t)node->pCommandList, count));
				continue;
			}
			if (detailed_count++ >= MAX_DETAILED_LISTS) {
				print_line(vformat("D3D12 DRED: command list %s (queue %s, %x): %d of %d operations completed.", list_name, queue_name, (uint64_t)node->pCommandList, last, count));
				continue;
			}

			HashMap<uint32_t, String> contexts;
			for (uint32_t i = 0; i < node->BreadcrumbContextsCount; i++) {
				const D3D12_DRED_BREADCRUMB_CONTEXT &context = node->pBreadcrumbContexts[i];
				if (context.pContextString) {
					contexts[context.BreadcrumbIndex] = String::utf16((const char16_t *)context.pContextString);
				}
			}
			// The markers still open at the first operation the GPU did not complete.
			LocalVector<String> open_events;
			for (uint32_t i = 0; i < last; i++) {
				if (node->pCommandHistory[i] == D3D12_AUTO_BREADCRUMB_OP_BEGINEVENT) {
					open_events.push_back(contexts.has(i) ? contexts[i] : String("?"));
				} else if (node->pCommandHistory[i] == D3D12_AUTO_BREADCRUMB_OP_ENDEVENT && !open_events.is_empty()) {
					open_events.remove_at(open_events.size() - 1);
				}
			}
			String inside;
			for (const String &event : open_events) {
				inside += (inside.is_empty() ? "" : " > ") + event;
			}
			print_line(vformat("D3D12 DRED: command list %s (queue %s, %x): %d of %d operations completed, stopped inside [%s]:", list_name, queue_name, (uint64_t)node->pCommandList, last, count, inside));
			const uint32_t from = last > 16 ? last - 16 : 0;
			const uint32_t to = MIN(count, last + 8);
			for (uint32_t i = from; i < to; i++) {
				const D3D12_AUTO_BREADCRUMB_OP op = node->pCommandHistory[i];
				print_line(vformat("D3D12 DRED:   %s[%d] %s%s", i == last ? "-> " : "   ", i, _dred_op_name(op), contexts.has(i) ? " \"" + contexts[i] + "\"" : String()));
			}
		}
		print_line(vformat("D3D12 DRED: %d command lists recorded, %d of them completed.", list_count, completed_count));
	}

	D3D12_GPU_VIRTUAL_ADDRESS fault_va = 0;
	const D3D12_DRED_ALLOCATION_NODE1 *existing = nullptr;
	const D3D12_DRED_ALLOCATION_NODE1 *freed = nullptr;
	if (dred2) {
		D3D12_DRED_PAGE_FAULT_OUTPUT2 page_fault = {};
		res = dred2->GetPageFaultAllocationOutput2(&page_fault);
		fault_va = page_fault.PageFaultVA;
		existing = page_fault.pHeadExistingAllocationNode;
		freed = page_fault.pHeadRecentFreedAllocationNode;
	} else {
		D3D12_DRED_PAGE_FAULT_OUTPUT1 page_fault = {};
		res = dred->GetPageFaultAllocationOutput1(&page_fault);
		fault_va = page_fault.PageFaultVA;
		existing = page_fault.pHeadExistingAllocationNode;
		freed = page_fault.pHeadRecentFreedAllocationNode;
	}
	if (!SUCCEEDED(res)) {
		print_line(vformat("D3D12 DRED: no page fault output (0x%08ux).", (uint64_t)res));
		return;
	}
	if (fault_va == 0) {
		print_line("D3D12 DRED: no page fault recorded.");
		return;
	}
	print_line(vformat("D3D12 DRED: page fault at GPU virtual address 0x%x.", (uint64_t)fault_va));
	for (int pass = 0; pass < 2; pass++) {
		uint32_t shown = 0;
		for (const D3D12_DRED_ALLOCATION_NODE1 *alloc = pass == 0 ? existing : freed; alloc && shown < 32; alloc = alloc->pNext, shown++) {
			print_line(vformat("D3D12 DRED:   %s allocation at that address: %s (type %d).", pass == 0 ? "live" : "recently freed", _dred_name(alloc->ObjectNameW, alloc->ObjectNameA), (int)alloc->AllocationType));
		}
		if (shown == 0) {
			print_line(vformat("D3D12 DRED:   no %s allocation at that address.", pass == 0 ? "live" : "recently freed"));
		}
	}
}

Error RenderingDeviceDriverD3D12::fence_wait(FenceID p_fence) {
	FenceInfo *fence = (FenceInfo *)(p_fence.id);
	fence->d3d_fence->SetEventOnCompletion(fence->fence_value, fence->event_handle);
	DWORD res = WaitForSingleObjectEx(fence->event_handle, INFINITE, FALSE);
#ifdef PIX_ENABLED
	PIXNotifyWakeFromFenceSignal(fence->event_handle);
#endif

	// A lost device signals its fences, so this is the earliest place the CPU can notice a
	// TDR that happened while the previous frame was executing.
	_report_device_removed("fence_wait");

	return (res == WAIT_FAILED) ? FAILED : OK;
}

void RenderingDeviceDriverD3D12::fence_free(FenceID p_fence) {
	FenceInfo *fence = (FenceInfo *)(p_fence.id);
	CloseHandle(fence->event_handle);
	memdelete(fence);
}

/********************/
/**** SEMAPHORES ****/
/********************/

RDD::SemaphoreID RenderingDeviceDriverD3D12::semaphore_create() {
	ComPtr<ID3D12Fence> d3d_fence;
	HRESULT res = device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(d3d_fence.GetAddressOf()));
	ERR_FAIL_COND_V(!SUCCEEDED(res), SemaphoreID());

	SemaphoreInfo *semaphore = memnew(SemaphoreInfo);
	semaphore->d3d_fence = d3d_fence;
	return SemaphoreID(semaphore);
}

void RenderingDeviceDriverD3D12::semaphore_free(SemaphoreID p_semaphore) {
	SemaphoreInfo *semaphore = (SemaphoreInfo *)(p_semaphore.id);
	memdelete(semaphore);
}

/******************/
/**** COMMANDS ****/
/******************/

// ----- QUEUE FAMILY -----

RDD::CommandQueueFamilyID RenderingDeviceDriverD3D12::command_queue_family_get(BitField<CommandQueueFamilyBits> p_cmd_queue_family_bits, RenderingContextDriver::SurfaceID p_surface) {
	// Return the command list type encoded plus one so zero is an invalid value.
	// The only ones that support presenting to a surface are direct queues.
	if (p_cmd_queue_family_bits.has_flag(COMMAND_QUEUE_FAMILY_GRAPHICS_BIT) || (p_surface != 0)) {
		return CommandQueueFamilyID(D3D12_COMMAND_LIST_TYPE_DIRECT + 1);
	} else if (p_cmd_queue_family_bits.has_flag(COMMAND_QUEUE_FAMILY_COMPUTE_BIT)) {
		return CommandQueueFamilyID(D3D12_COMMAND_LIST_TYPE_COMPUTE + 1);
	} else if (p_cmd_queue_family_bits.has_flag(COMMAND_QUEUE_FAMILY_TRANSFER_BIT)) {
		return CommandQueueFamilyID(D3D12_COMMAND_LIST_TYPE_COPY + 1);
	} else {
		return CommandQueueFamilyID();
	}
}

// ----- QUEUE -----

RDD::CommandQueueID RenderingDeviceDriverD3D12::command_queue_create(CommandQueueFamilyID p_cmd_queue_family, bool p_identify_as_main_queue) {
	ComPtr<ID3D12CommandQueue> d3d_queue;
	D3D12_COMMAND_QUEUE_DESC queue_desc = {};
	queue_desc.Type = (D3D12_COMMAND_LIST_TYPE)(p_cmd_queue_family.id - 1);
	HRESULT res = device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(d3d_queue.GetAddressOf()));
	ERR_FAIL_COND_V(!SUCCEEDED(res), CommandQueueID());

	if (p_identify_as_main_queue && D3D12Hooks::get_singleton() != nullptr) {
		D3D12Hooks::get_singleton()->set_command_queue(d3d_queue.Get());
	}

	CommandQueueInfo *command_queue = memnew(CommandQueueInfo);
	command_queue->d3d_queue = d3d_queue;
	return CommandQueueID(command_queue);
}

Error RenderingDeviceDriverD3D12::command_queue_execute_and_present(CommandQueueID p_cmd_queue, VectorView<SemaphoreID> p_wait_semaphores, VectorView<CommandBufferID> p_cmd_buffers, VectorView<SemaphoreID> p_cmd_semaphores, FenceID p_cmd_fence, VectorView<SwapChainID> p_swap_chains) {
	CommandQueueInfo *command_queue = (CommandQueueInfo *)(p_cmd_queue.id);
	for (uint32_t i = 0; i < p_wait_semaphores.size(); i++) {
		const SemaphoreInfo *semaphore = (const SemaphoreInfo *)(p_wait_semaphores[i].id);
		command_queue->d3d_queue->Wait(semaphore->d3d_fence.Get(), semaphore->fence_value);
	}

	if (p_cmd_buffers.size() > 0) {
		thread_local LocalVector<ID3D12CommandList *> command_lists;
		command_lists.resize(p_cmd_buffers.size());
		for (uint32_t i = 0; i < p_cmd_buffers.size(); i++) {
			const CommandBufferInfo *cmd_buf_info = (const CommandBufferInfo *)(p_cmd_buffers[i].id);
			command_lists[i] = cmd_buf_info->cmd_list.Get();
		}

		command_queue->d3d_queue->ExecuteCommandLists(command_lists.size(), command_lists.ptr());

		for (uint32_t i = 0; i < p_cmd_semaphores.size(); i++) {
			SemaphoreInfo *semaphore = (SemaphoreInfo *)(p_cmd_semaphores[i].id);
			semaphore->fence_value++;
			command_queue->d3d_queue->Signal(semaphore->d3d_fence.Get(), semaphore->fence_value);
		}

		if (p_cmd_fence) {
			FenceInfo *fence = (FenceInfo *)(p_cmd_fence.id);
			fence->fence_value++;
			command_queue->d3d_queue->Signal(fence->d3d_fence.Get(), fence->fence_value);
		}
	}

	// Most calls only submit command lists. Reflex must see present markers around real presents only.
	if (p_swap_chains.size() == 0) {
		return OK;
	}

	Streamline::get_singleton()->emit_marker(STREAMLINE_MARKER_BEGIN_PRESENT);

	HRESULT res;
	bool any_present_failed = false;
	for (uint32_t i = 0; i < p_swap_chains.size(); i++) {
		SwapChain *swap_chain = (SwapChain *)(p_swap_chains[i].id);
		if (swap_chain->frame_generation_serial != Streamline::get_singleton()->get_swap_chain_serial()) {
			// Recreated by the next frame's swap_chain_resize(), after RenderingDevice's stall.
			context_driver->surface_set_needs_resize(swap_chain->surface, true);
		}
		// FSR frame generation: no generation from a stale configuration, and AMD's proxy Present
		// busy-waits for the previous frame, so block here instead.
		FSRFrameGenerationD3D12::before_present(swap_chain->d3d_swap_chain.Get());
		FSRFrameGenerationD3D12::wait_before_present(swap_chain->d3d_swap_chain.Get());
		res = swap_chain->d3d_swap_chain->Present(swap_chain->sync_interval, swap_chain->present_flags);
		if (!SUCCEEDED(res)) {
			print_verbose(vformat("D3D12: Presenting swapchain failed with error 0x%08ux.", (uint64_t)res));
			_report_device_removed("Present");
			any_present_failed = true;
		}
	}

	Streamline::get_singleton()->emit_marker(STREAMLINE_MARKER_END_PRESENT);

	return any_present_failed ? FAILED : OK;
}

void RenderingDeviceDriverD3D12::command_queue_free(CommandQueueID p_cmd_queue) {
	CommandQueueInfo *command_queue = (CommandQueueInfo *)(p_cmd_queue.id);
	memdelete(command_queue);
}

// ----- POOL -----

RDD::CommandPoolID RenderingDeviceDriverD3D12::command_pool_create(CommandQueueFamilyID p_cmd_queue_family, CommandBufferType p_cmd_buffer_type) {
	CommandPoolInfo *command_pool = memnew(CommandPoolInfo);
	command_pool->queue_family = p_cmd_queue_family;
	command_pool->buffer_type = p_cmd_buffer_type;
	return CommandPoolID(command_pool);
}

bool RenderingDeviceDriverD3D12::command_pool_reset(CommandPoolID p_cmd_pool) {
	return true;
}

void RenderingDeviceDriverD3D12::command_pool_free(CommandPoolID p_cmd_pool) {
	CommandPoolInfo *command_pool = (CommandPoolInfo *)(p_cmd_pool.id);

	// Destroy all command buffers associated with this command pool, mirroring Vulkan's behavior.
	SelfList<CommandBufferInfo> *cmd_buf_elem = command_pool->command_buffers.first();
	while (cmd_buf_elem != nullptr) {
		CommandBufferInfo *cmd_buf_info = cmd_buf_elem->self();
		cmd_buf_elem = cmd_buf_elem->next();

		cmd_buf_info->cmd_list.Reset();
		cmd_buf_info->cmd_list_1.Reset();
		cmd_buf_info->cmd_list_4.Reset();
		cmd_buf_info->cmd_list_5.Reset();
		cmd_buf_info->cmd_list_7.Reset();
		cmd_buf_info->cmd_allocator.Reset();

		resource_descriptor_heap_pool.free(cmd_buf_info->uav_alloc);
		rtv_descriptor_heap_pool.free(cmd_buf_info->rtv_alloc);
		dsv_descriptor_heap_pool.free(cmd_buf_info->dsv_alloc);
		for (const DescriptorHeap::Allocation &allocation : cmd_buf_info->clear_descriptor_allocations) {
			resource_descriptor_heap.free(allocation);
		}

		VersatileResource::free(resources_allocator, cmd_buf_info);
	}

	memdelete(command_pool);
}

// ----- BUFFER -----

RDD::CommandBufferID RenderingDeviceDriverD3D12::command_buffer_create(CommandPoolID p_cmd_pool) {
	DEV_ASSERT(p_cmd_pool);

	CommandPoolInfo *command_pool = (CommandPoolInfo *)(p_cmd_pool.id);
	D3D12_COMMAND_LIST_TYPE list_type;
	if (command_pool->buffer_type == COMMAND_BUFFER_TYPE_SECONDARY) {
		list_type = D3D12_COMMAND_LIST_TYPE_BUNDLE;
	} else {
		list_type = D3D12_COMMAND_LIST_TYPE(command_pool->queue_family.id - 1);
	}

	ComPtr<ID3D12CommandAllocator> cmd_allocator;
	{
		HRESULT res = device->CreateCommandAllocator(list_type, IID_PPV_ARGS(cmd_allocator.GetAddressOf()));
		ERR_FAIL_COND_V_MSG(!SUCCEEDED(res), CommandBufferID(), "CreateCommandAllocator failed with error " + vformat("0x%08ux", (uint64_t)res) + ".");
	}

	ComPtr<ID3D12GraphicsCommandList> cmd_list;
	{
		HRESULT res = device->CreateCommandList(0, list_type, cmd_allocator.Get(), nullptr, IID_PPV_ARGS(cmd_list.GetAddressOf()));
		ERR_FAIL_COND_V_MSG(!SUCCEEDED(res), CommandBufferID(), "CreateCommandList failed with error " + vformat("0x%08ux", (uint64_t)res) + ".");
		cmd_list->Close();
	}

	CPUDescriptorHeapPool::Allocation uav_alloc;
	CPUDescriptorHeapPool::Allocation rtv_alloc;
	CPUDescriptorHeapPool::Allocation dsv_alloc;

	if (list_type != D3D12_COMMAND_LIST_TYPE_COPY) {
		Error err = resource_descriptor_heap_pool.allocate(1, device.Get(), uav_alloc);
		ERR_FAIL_COND_V(err != OK, CommandBufferID());

		err = rtv_descriptor_heap_pool.allocate(1, device.Get(), rtv_alloc);
		if (unlikely(err != OK)) {
			resource_descriptor_heap_pool.free(uav_alloc);
			ERR_FAIL_V(CommandBufferID());
		}

		err = dsv_descriptor_heap_pool.allocate(1, device.Get(), dsv_alloc);
		if (unlikely(err != OK)) {
			resource_descriptor_heap_pool.free(uav_alloc);
			rtv_descriptor_heap_pool.free(rtv_alloc);
			ERR_FAIL_V(CommandBufferID());
		}
	}

	// Bookkeep

	CommandBufferInfo *cmd_buf_info = VersatileResource::allocate<CommandBufferInfo>(resources_allocator);
	cmd_buf_info->list_type = list_type;
	cmd_buf_info->cmd_allocator = cmd_allocator;
	cmd_buf_info->cmd_list = cmd_list;

	cmd_list->QueryInterface(cmd_buf_info->cmd_list_1.GetAddressOf());
	cmd_list->QueryInterface(cmd_buf_info->cmd_list_4.GetAddressOf());
	cmd_list->QueryInterface(cmd_buf_info->cmd_list_5.GetAddressOf());
	cmd_list->QueryInterface(cmd_buf_info->cmd_list_7.GetAddressOf());

	cmd_buf_info->uav_alloc = uav_alloc;
	cmd_buf_info->rtv_alloc = rtv_alloc;
	cmd_buf_info->dsv_alloc = dsv_alloc;

	// Add this command buffer to the command pool's list of command buffers.
	command_pool->command_buffers.add(&cmd_buf_info->command_buffer_info_elem);

	return CommandBufferID(cmd_buf_info);
}

bool RenderingDeviceDriverD3D12::command_buffer_begin(CommandBufferID p_cmd_buffer) {
	CommandBufferInfo *cmd_buf_info = (CommandBufferInfo *)p_cmd_buffer.id;
	cmd_buf_info->clear_descriptor_allocation_count = 0;
	HRESULT res = cmd_buf_info->cmd_allocator->Reset();
	ERR_FAIL_COND_V_MSG(!SUCCEEDED(res), false, "Reset failed with error " + vformat("0x%08ux", (uint64_t)res) + ".");
	res = cmd_buf_info->cmd_list->Reset(cmd_buf_info->cmd_allocator.Get(), nullptr);
	ERR_FAIL_COND_V_MSG(!SUCCEEDED(res), false, "Reset failed with error " + vformat("0x%08ux", (uint64_t)res) + ".");
	return true;
}

bool RenderingDeviceDriverD3D12::command_buffer_begin_secondary(CommandBufferID p_cmd_buffer, RenderPassID p_render_pass, uint32_t p_subpass, FramebufferID p_framebuffer) {
	CommandBufferInfo *cmd_buf_info = (CommandBufferInfo *)p_cmd_buffer.id;
	cmd_buf_info->clear_descriptor_allocation_count = 0;
	HRESULT res = cmd_buf_info->cmd_allocator->Reset();
	ERR_FAIL_COND_V_MSG(!SUCCEEDED(res), false, "Reset failed with error " + vformat("0x%08ux", (uint64_t)res) + ".");
	res = cmd_buf_info->cmd_list->Reset(cmd_buf_info->cmd_allocator.Get(), nullptr);
	ERR_FAIL_COND_V_MSG(!SUCCEEDED(res), false, "Reset failed with error " + vformat("0x%08ux", (uint64_t)res) + ".");
	return true;
}

void RenderingDeviceDriverD3D12::command_buffer_end(CommandBufferID p_cmd_buffer) {
	CommandBufferInfo *cmd_buf_info = (CommandBufferInfo *)p_cmd_buffer.id;
	HRESULT res = cmd_buf_info->cmd_list->Close();

	ERR_FAIL_COND_MSG(!SUCCEEDED(res), "Close failed with error " + vformat("0x%08ux", (uint64_t)res) + ".");
	cmd_buf_info->graphics_pso = nullptr;
	cmd_buf_info->graphics_root_signature_crc = 0;
	cmd_buf_info->compute_pso = nullptr;
	cmd_buf_info->raytracing_pso = nullptr;
	cmd_buf_info->compute_root_signature_crc = 0;
	cmd_buf_info->pending_dyn_params = true;
	cmd_buf_info->descriptor_heaps_set = false;
}

void RenderingDeviceDriverD3D12::command_buffer_execute_secondary(CommandBufferID p_cmd_buffer, VectorView<CommandBufferID> p_secondary_cmd_buffers) {
	CommandBufferInfo *cmd_buf_info = (CommandBufferInfo *)p_cmd_buffer.id;
	for (uint32_t i = 0; i < p_secondary_cmd_buffers.size(); i++) {
		const CommandBufferInfo *secondary_cb_info = (const CommandBufferInfo *)p_secondary_cmd_buffers[i].id;
		cmd_buf_info->cmd_list->ExecuteBundle(secondary_cb_info->cmd_list.Get());
	}

	// "Any state that is set within a bundle (the PSO itself, non-PSO-based state, and resource bindings) affects the
	// state of its parent direct command list" (Managing Graphics Pipeline State in Direct3D 12, Graphics pipeline
	// state inheritance). The bundles leave their own PSO, root signatures and dynamic state bound here, so the driver's
	// cache must be invalidated before later binds. No bundle is executed today (SECONDARY_COMMAND_BUFFERS_PER_FRAME is 0
	// in rendering_device.cpp); keep this invalidation if secondary command buffers are enabled again.
	// The descriptor heaps stay: a bundle must use its parent's (Creating and recording command lists and bundles,
	// Bundle restrictions).
	cmd_buf_info->graphics_pso = nullptr;
	cmd_buf_info->compute_pso = nullptr;
	cmd_buf_info->raytracing_pso = nullptr;
	cmd_buf_info->graphics_root_signature_crc = 0;
	cmd_buf_info->compute_root_signature_crc = 0;
	cmd_buf_info->nir_graphics_runtime_data_root_param_idx = UINT32_MAX;
	cmd_buf_info->nir_compute_runtime_data_root_param_idx = UINT32_MAX;
	cmd_buf_info->pending_dyn_params = true;
}

/********************/
/**** SWAP CHAIN ****/
/********************/

void RenderingDeviceDriverD3D12::_swap_chain_release(SwapChain *p_swap_chain) {
	_swap_chain_release_buffers(p_swap_chain);

	if (p_swap_chain->render_pass.id != 0) {
		render_pass_free(p_swap_chain->render_pass);
		p_swap_chain->render_pass = RenderPassID();
	}

	if (p_swap_chain->d3d_swap_chain) {
		// The FSR frame generation and swap chain contexts go first; dropping the reference below
		// then runs the AMD proxy's destructor.
		FSRFrameGenerationD3D12::release_swap_chain(p_swap_chain->d3d_swap_chain.Get());
	}
	p_swap_chain->d3d_swap_chain.Reset();
}

void RenderingDeviceDriverD3D12::_swap_chain_release_buffers(SwapChain *p_swap_chain) {
	for (ID3D12Resource *render_target : p_swap_chain->render_targets) {
		render_target->Release();
	}

	p_swap_chain->render_targets.clear();
	p_swap_chain->render_targets_info.clear();

	for (RDD::FramebufferID framebuffer : p_swap_chain->framebuffers) {
		framebuffer_free(framebuffer);
	}

	p_swap_chain->framebuffers.clear();
}

RDD::RenderPassID RenderingDeviceDriverD3D12::_swap_chain_create_render_pass(RDD::DataFormat p_format) {
	// Create the render pass that will be used to draw to the swap chain's framebuffers.
	RDD::Attachment attachment;
	attachment.format = p_format;
	attachment.samples = RDD::TEXTURE_SAMPLES_1;
	attachment.load_op = RDD::ATTACHMENT_LOAD_OP_CLEAR;
	attachment.store_op = RDD::ATTACHMENT_STORE_OP_STORE;

	RDD::Subpass subpass;
	RDD::AttachmentReference color_ref;
	color_ref.attachment = 0;
	color_ref.aspect.set_flag(RDD::TEXTURE_ASPECT_COLOR_BIT);
	subpass.color_references.push_back(color_ref);

	return render_pass_create(attachment, subpass, {}, 1, AttachmentReference());
}

void RenderingDeviceDriverD3D12::_determine_swap_chain_format(SwapChain *p_swap_chain, DataFormat &r_format, ColorSpace &r_color_space) {
	DEV_ASSERT(p_swap_chain);
	DEV_ASSERT(p_swap_chain->surface != 0);

	// Direct3D Hardware level 10 mandates support for all these formats.
	// Godot requires at least Hardware level 11, so these formats are guaranteed to be supported.
	if (context_driver->surface_get_hdr_output_enabled(p_swap_chain->surface)) {
		r_format = DATA_FORMAT_R16G16B16A16_SFLOAT;
		r_color_space = COLOR_SPACE_REC709_LINEAR;
	} else {
		r_format = DATA_FORMAT_R8G8B8A8_UNORM;
		r_color_space = COLOR_SPACE_REC709_NONLINEAR_SRGB;
	}
}

RDD::SwapChainID RenderingDeviceDriverD3D12::swap_chain_create(RenderingContextDriver::SurfaceID p_surface) {
	DEV_ASSERT(p_surface != 0);

	// Create an empty swap chain until it is resized.
	SwapChain *swap_chain = memnew(SwapChain);
	swap_chain->surface = p_surface;
	return SwapChainID(swap_chain);
}

Error RenderingDeviceDriverD3D12::swap_chain_resize(CommandQueueID p_cmd_queue, SwapChainID p_swap_chain, uint32_t p_desired_framebuffer_count) {
	DEV_ASSERT(p_cmd_queue.id != 0);
	DEV_ASSERT(p_swap_chain.id != 0);

	CommandQueueInfo *command_queue = (CommandQueueInfo *)(p_cmd_queue.id);
	SwapChain *swap_chain = (SwapChain *)(p_swap_chain.id);
	RenderingContextDriverD3D12::Surface *surface = (RenderingContextDriverD3D12::Surface *)(swap_chain->surface);
	if (surface->width == 0 || surface->height == 0) {
		// Very likely the window is minimized, don't create a swap chain.
		return ERR_SKIP;
	}

#ifdef STREAMLINE_ENABLED
	if (Streamline::get_singleton()) {
		Streamline::get_singleton()->emit_marker(STREAMLINE_MARKER_MODIFY_SWAPCHAIN);
	}
#endif

	HRESULT res;
	const bool is_tearing_supported = context_driver->get_tearing_supported();
	UINT sync_interval = 0;
	UINT present_flags = 0;
	UINT creation_flags = 0;
	switch (surface->vsync_mode) {
		case DisplayServerEnums::VSYNC_MAILBOX: {
			sync_interval = 1;
			present_flags = DXGI_PRESENT_RESTART;
		} break;
		case DisplayServerEnums::VSYNC_ENABLED: {
			sync_interval = 1;
			present_flags = 0;
		} break;
		case DisplayServerEnums::VSYNC_DISABLED: {
			sync_interval = 0;
			present_flags = is_tearing_supported ? DXGI_PRESENT_ALLOW_TEARING : 0;
			creation_flags = is_tearing_supported ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0;
		} break;
		case DisplayServerEnums::VSYNC_ADAPTIVE: // Unsupported.
		default:
			sync_interval = 1;
			present_flags = 0;
			break;
	}

	RDD::DataFormat new_data_format;
	RDD::ColorSpace new_color_space;
	_determine_swap_chain_format(swap_chain, new_data_format, new_color_space);

	if (swap_chain->d3d_swap_chain != nullptr && (creation_flags != swap_chain->creation_flags || new_data_format != swap_chain->data_format || swap_chain->frame_generation_serial != Streamline::get_singleton()->get_swap_chain_serial())) {
		// The swap chain must be recreated if the creation flags or data format are different, or
		// when frame generation needs another kind of swap chain (provider switched, DLSS-G on/off).
		_swap_chain_release(swap_chain);
	}

	swap_chain->data_format = new_data_format;

#ifdef DCOMP_ENABLED
	bool create_for_composition = OS::get_singleton()->is_layered_allowed();
#else
	if (OS::get_singleton()->is_layered_allowed()) {
		WARN_PRINT_ONCE("Window transparency is not supported without DirectComposition on D3D12.");
	}
	bool create_for_composition = false;
#endif

	DXGI_SWAP_CHAIN_DESC1 swap_chain_desc = {};
	if (swap_chain->d3d_swap_chain != nullptr) {
		_swap_chain_release_buffers(swap_chain);
		// AMD's frame generation context must be destroyed before ResizeBuffers().
		FSRFrameGenerationD3D12::before_resize(swap_chain->d3d_swap_chain.Get());
		res = swap_chain->d3d_swap_chain->ResizeBuffers(p_desired_framebuffer_count, surface->width, surface->height, DXGI_FORMAT_UNKNOWN, creation_flags);
		if (!SUCCEEDED(res)) {
			_report_device_removed("swap_chain_resize");
		}
		ERR_FAIL_COND_V(!SUCCEEDED(res), ERR_UNAVAILABLE);
	} else {
		DEV_ASSERT(swap_chain->render_pass.id == 0);
		swap_chain->render_pass = _swap_chain_create_render_pass(new_data_format);
		ERR_FAIL_COND_V(!swap_chain->render_pass, ERR_CANT_CREATE);

		swap_chain_desc.BufferCount = p_desired_framebuffer_count;
		swap_chain_desc.Format = RD_TO_D3D12_FORMAT[swap_chain->data_format].general_format;
		swap_chain_desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
		swap_chain_desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
		swap_chain_desc.SampleDesc.Count = 1;
		swap_chain_desc.Flags = creation_flags;

		swap_chain_desc.Scaling = DXGI_SCALING_STRETCH;
		if (create_for_composition) {
			swap_chain_desc.AlphaMode = DXGI_ALPHA_MODE_PREMULTIPLIED;
			has_comp_alpha[(uint64_t)p_cmd_queue.id] = true;
		} else {
			swap_chain_desc.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
			has_comp_alpha[(uint64_t)p_cmd_queue.id] = false;
		}
		swap_chain_desc.Width = surface->width;
		swap_chain_desc.Height = surface->height;

		// Streamline loads or unloads DLSS-G, Reflex and PCL for this swap chain.
		swap_chain->frame_generation_serial = Streamline::get_singleton()->get_swap_chain_serial();
		Streamline::get_singleton()->emit_marker(STREAMLINE_MARKER_BEFORE_SWAPCHAIN_CREATION);

		ComPtr<IDXGISwapChain1> swap_chain_1;
		if (create_for_composition) {
			res = context_driver->dxgi_factory_get()->CreateSwapChainForComposition(command_queue->d3d_queue.Get(), &swap_chain_desc, nullptr, swap_chain_1.GetAddressOf());
			if (!SUCCEEDED(res)) {
				WARN_PRINT_ONCE("Window transparency is not supported without DirectComposition on D3D12.");
				swap_chain_desc.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
				has_comp_alpha[(uint64_t)p_cmd_queue.id] = false;
				create_for_composition = false;

				res = context_driver->dxgi_factory_get()->CreateSwapChainForHwnd(command_queue->d3d_queue.Get(), surface->hwnd, &swap_chain_desc, nullptr, nullptr, swap_chain_1.GetAddressOf());
			}
		} else {
			// AMD's FSR frame generation proxy swap chain for this window, or a plain one.
			void *fsr_swap_chain = nullptr;
			if (FSRFrameGenerationD3D12::create_swap_chain(surface->hwnd, &swap_chain_desc, context_driver->dxgi_factory_get(), command_queue->d3d_queue.Get(), device.Get(), &fsr_swap_chain)) {
				swap_chain_1.Attach((IDXGISwapChain1 *)(IDXGISwapChain4 *)fsr_swap_chain);
				res = S_OK;
			} else {
				res = context_driver->dxgi_factory_get()->CreateSwapChainForHwnd(command_queue->d3d_queue.Get(), surface->hwnd, &swap_chain_desc, nullptr, nullptr, swap_chain_1.GetAddressOf());
			}
		}

		ERR_FAIL_COND_V(!SUCCEEDED(res), ERR_CANT_CREATE);

		swap_chain_1.As(&swap_chain->d3d_swap_chain);
		ERR_FAIL_NULL_V(swap_chain->d3d_swap_chain, ERR_CANT_CREATE);

		res = context_driver->dxgi_factory_get()->MakeWindowAssociation(surface->hwnd, DXGI_MWA_NO_ALT_ENTER | DXGI_MWA_NO_WINDOW_CHANGES);
		ERR_FAIL_COND_V(!SUCCEEDED(res), ERR_CANT_CREATE);
	}

	if (swap_chain->color_space != new_color_space) {
		res = swap_chain->d3d_swap_chain->SetColorSpace1(RD_TO_DXGI_COLOR_SPACE_TYPE[new_color_space]);
		ERR_FAIL_COND_V(!SUCCEEDED(res), ERR_CANT_CREATE);

		swap_chain->color_space = new_color_space;
	}

#ifdef DCOMP_ENABLED
	if (create_for_composition) {
		if (surface->composition_device.Get() == nullptr) {
			using PFN_DCompositionCreateDevice = HRESULT(WINAPI *)(IDXGIDevice *, REFIID, void **);
			PFN_DCompositionCreateDevice pfn_DCompositionCreateDevice = (PFN_DCompositionCreateDevice)(void *)GetProcAddress(context_driver->lib_dcomp, "DCompositionCreateDevice");
			ERR_FAIL_NULL_V(pfn_DCompositionCreateDevice, ERR_CANT_CREATE);

			res = pfn_DCompositionCreateDevice(nullptr, IID_PPV_ARGS(surface->composition_device.GetAddressOf()));
			ERR_FAIL_COND_V(!SUCCEEDED(res), ERR_CANT_CREATE);

			res = surface->composition_device->CreateTargetForHwnd(surface->hwnd, TRUE, surface->composition_target.GetAddressOf());
			ERR_FAIL_COND_V(!SUCCEEDED(res), ERR_CANT_CREATE);

			res = surface->composition_device->CreateVisual(surface->composition_visual.GetAddressOf());
			ERR_FAIL_COND_V(!SUCCEEDED(res), ERR_CANT_CREATE);

			res = surface->composition_visual->SetContent(swap_chain->d3d_swap_chain.Get());
			ERR_FAIL_COND_V(!SUCCEEDED(res), ERR_CANT_CREATE);

			res = surface->composition_target->SetRoot(surface->composition_visual.Get());
			ERR_FAIL_COND_V(!SUCCEEDED(res), ERR_CANT_CREATE);

			res = surface->composition_device->Commit();
			ERR_FAIL_COND_V(!SUCCEEDED(res), ERR_CANT_CREATE);
		} else {
			res = surface->composition_visual->SetContent(swap_chain->d3d_swap_chain.Get());
			ERR_FAIL_COND_V(!SUCCEEDED(res), ERR_CANT_CREATE);

			res = surface->composition_device->Commit();
			ERR_FAIL_COND_V(!SUCCEEDED(res), ERR_CANT_CREATE);
		}
	}
#endif

	res = swap_chain->d3d_swap_chain->GetDesc1(&swap_chain_desc);
	ERR_FAIL_COND_V(!SUCCEEDED(res), ERR_CANT_CREATE);
	ERR_FAIL_COND_V(swap_chain_desc.BufferCount == 0, ERR_CANT_CREATE);

	surface->width = swap_chain_desc.Width;
	surface->height = swap_chain_desc.Height;

	swap_chain->creation_flags = creation_flags;
	swap_chain->sync_interval = sync_interval;
	swap_chain->present_flags = present_flags;

	// Retrieve the render targets associated to the swap chain and recreate the framebuffers. The following code
	// relies on the address of the elements remaining static when new elements are inserted, so the container must
	// follow this restriction when reserving the right amount of elements beforehand.
	swap_chain->render_targets.reserve(swap_chain_desc.BufferCount);
	swap_chain->render_targets_info.reserve(swap_chain_desc.BufferCount);
	swap_chain->framebuffers.reserve(swap_chain_desc.BufferCount);

	for (uint32_t i = 0; i < swap_chain_desc.BufferCount; i++) {
		// Retrieve the resource corresponding to the swap chain's buffer.
		ID3D12Resource *render_target = nullptr;
		res = swap_chain->d3d_swap_chain->GetBuffer(i, IID_PPV_ARGS(&render_target));
		ERR_FAIL_COND_V(!SUCCEEDED(res), ERR_CANT_CREATE);
		swap_chain->render_targets.push_back(render_target);

		// Create texture information for the framebuffer to reference the resource. Since the states pointer must
		// reference an address of the element itself, we must insert it first and then modify it.
		swap_chain->render_targets_info.push_back(TextureInfo());
		TextureInfo &texture_info = swap_chain->render_targets_info[i];
		texture_info.owner_info.states.subresource_states.push_back(D3D12_RESOURCE_STATE_PRESENT);
		texture_info.states_ptr = &texture_info.owner_info.states;
		texture_info.format = swap_chain->data_format;
#if defined(_MSC_VER) || !defined(_WIN32)
		texture_info.desc = CD3DX12_RESOURCE_DESC(render_target->GetDesc());
#else
		render_target->GetDesc(&texture_info.desc);
#endif
		texture_info.layers = 1;
		texture_info.mipmaps = 1;
		texture_info.resource = render_target;
		texture_info.view_descs.srv.Format = texture_info.desc.Format;
		texture_info.view_descs.srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;

		// Create the framebuffer for this buffer.
		FramebufferID framebuffer = _framebuffer_create(swap_chain->render_pass, TextureID(&swap_chain->render_targets_info[i]), swap_chain_desc.Width, swap_chain_desc.Height, true);
		ERR_FAIL_COND_V(!framebuffer, ERR_CANT_CREATE);
		swap_chain->framebuffers.push_back(framebuffer);
	}

	// Once everything's been created correctly, indicate the surface no longer needs to be resized.
	context_driver->surface_set_needs_resize(swap_chain->surface, false);

	return OK;
}

RDD::FramebufferID RenderingDeviceDriverD3D12::swap_chain_acquire_framebuffer(CommandQueueID p_cmd_queue, SwapChainID p_swap_chain, bool &r_resize_required) {
	DEV_ASSERT(p_swap_chain.id != 0);

	const SwapChain *swap_chain = (const SwapChain *)(p_swap_chain.id);
	if (context_driver->surface_get_needs_resize(swap_chain->surface)) {
		r_resize_required = true;
		return FramebufferID();
	}

	const uint32_t buffer_index = swap_chain->d3d_swap_chain->GetCurrentBackBufferIndex();
	DEV_ASSERT(buffer_index < swap_chain->framebuffers.size());
	return swap_chain->framebuffers[buffer_index];
}

RDD::RenderPassID RenderingDeviceDriverD3D12::swap_chain_get_render_pass(SwapChainID p_swap_chain) {
	const SwapChain *swap_chain = (const SwapChain *)(p_swap_chain.id);
	return swap_chain->render_pass;
}

RDD::DataFormat RenderingDeviceDriverD3D12::swap_chain_get_format(SwapChainID p_swap_chain) {
	const SwapChain *swap_chain = (const SwapChain *)(p_swap_chain.id);
	return swap_chain->data_format;
}

RDD::ColorSpace RenderingDeviceDriverD3D12::swap_chain_get_color_space(SwapChainID p_swap_chain) {
	const SwapChain *swap_chain = (const SwapChain *)(p_swap_chain.id);
	return swap_chain->color_space;
}

bool RenderingDeviceDriverD3D12::swap_chain_get_hdr_output_supported(SwapChainID p_swap_chain) {
	// Our minimum supported version of D3D12 requires support for our HDR colorspaces.
	return true;
}

void RenderingDeviceDriverD3D12::swap_chain_free(SwapChainID p_swap_chain) {
	SwapChain *swap_chain = (SwapChain *)(p_swap_chain.id);
	_swap_chain_release(swap_chain);
	memdelete(swap_chain);
}

/*********************/
/**** FRAMEBUFFER ****/
/*********************/

D3D12_RENDER_TARGET_VIEW_DESC RenderingDeviceDriverD3D12::_make_rtv_for_texture(const TextureInfo *p_texture_info, uint32_t p_mipmap_offset, uint32_t p_layer_offset, uint32_t p_layers, bool p_add_bases) {
	D3D12_RENDER_TARGET_VIEW_DESC rtv_desc = {};
	rtv_desc.Format = p_texture_info->view_descs.srv.Format;

	switch (p_texture_info->view_descs.srv.ViewDimension) {
		case D3D12_SRV_DIMENSION_TEXTURE1D: {
			rtv_desc.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE1D;
			rtv_desc.Texture1D.MipSlice = p_texture_info->base_mip + p_mipmap_offset;
		} break;
		case D3D12_SRV_DIMENSION_TEXTURE1DARRAY: {
			rtv_desc.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE1DARRAY;
			rtv_desc.Texture1DArray.MipSlice = (p_add_bases ? p_texture_info->base_mip : 0) + p_mipmap_offset;
			rtv_desc.Texture1DArray.FirstArraySlice = (p_add_bases ? p_texture_info->base_layer : 0) + p_layer_offset;
			rtv_desc.Texture1DArray.ArraySize = p_layers == UINT32_MAX ? p_texture_info->view_descs.srv.Texture1DArray.ArraySize : p_layers;
		} break;
		case D3D12_SRV_DIMENSION_TEXTURE2D: {
			rtv_desc.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
			rtv_desc.Texture2D.MipSlice = (p_add_bases ? p_texture_info->base_mip : 0) + p_mipmap_offset;
			rtv_desc.Texture2D.PlaneSlice = p_texture_info->view_descs.srv.Texture2D.PlaneSlice;
		} break;
		case D3D12_SRV_DIMENSION_TEXTURE2DARRAY: {
			rtv_desc.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2DARRAY;
			rtv_desc.Texture2DArray.MipSlice = (p_add_bases ? p_texture_info->base_mip : 0) + p_mipmap_offset;
			rtv_desc.Texture2DArray.FirstArraySlice = (p_add_bases ? p_texture_info->base_layer : 0) + p_layer_offset;
			rtv_desc.Texture2DArray.ArraySize = p_layers == UINT32_MAX ? p_texture_info->view_descs.srv.Texture2DArray.ArraySize : p_layers;
			rtv_desc.Texture2DArray.PlaneSlice = p_texture_info->view_descs.srv.Texture2DArray.PlaneSlice;
		} break;
		case D3D12_SRV_DIMENSION_TEXTURE2DMS: {
			rtv_desc.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2DMS;
		} break;
		case D3D12_SRV_DIMENSION_TEXTURE2DMSARRAY: {
			rtv_desc.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2DMSARRAY;
			rtv_desc.Texture2DMSArray.FirstArraySlice = (p_add_bases ? p_texture_info->base_layer : 0) + p_layer_offset;
			rtv_desc.Texture2DMSArray.ArraySize = p_layers == UINT32_MAX ? p_texture_info->view_descs.srv.Texture2DMSArray.ArraySize : p_layers;
		} break;
		case D3D12_SRV_DIMENSION_TEXTURE3D: {
			rtv_desc.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE3D;
			rtv_desc.Texture3D.MipSlice = p_texture_info->view_descs.srv.Texture3D.MostDetailedMip + p_mipmap_offset;
			rtv_desc.Texture3D.FirstWSlice = 0;
			rtv_desc.Texture3D.WSize = -1;
		} break;
		case D3D12_SRV_DIMENSION_TEXTURECUBE:
		case D3D12_SRV_DIMENSION_TEXTURECUBEARRAY: {
			rtv_desc.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2DARRAY;
			rtv_desc.Texture2DArray.MipSlice = (p_add_bases ? p_texture_info->base_mip : 0) + p_mipmap_offset;
			rtv_desc.Texture2DArray.FirstArraySlice = (p_add_bases ? p_texture_info->base_layer : 0) + p_layer_offset;
			rtv_desc.Texture2DArray.ArraySize = p_layers == UINT32_MAX ? p_texture_info->layers : p_layers;
			rtv_desc.Texture2DArray.PlaneSlice = 0;
		} break;
		default: {
			DEV_ASSERT(false);
		}
	}

	return rtv_desc;
}

D3D12_UNORDERED_ACCESS_VIEW_DESC RenderingDeviceDriverD3D12::_make_ranged_uav_for_texture(const TextureInfo *p_texture_info, uint32_t p_mipmap_offset, uint32_t p_layer_offset, uint32_t p_layers, bool p_add_bases) {
	D3D12_UNORDERED_ACCESS_VIEW_DESC uav_desc = p_texture_info->view_descs.uav;

	uint32_t mip = (p_add_bases ? p_texture_info->base_mip : 0) + p_mipmap_offset;
	switch (p_texture_info->view_descs.uav.ViewDimension) {
		case D3D12_UAV_DIMENSION_TEXTURE1D: {
			uav_desc.Texture1DArray.MipSlice = mip;
		} break;
		case D3D12_UAV_DIMENSION_TEXTURE1DARRAY: {
			uav_desc.Texture1DArray.MipSlice = mip;
			uav_desc.Texture1DArray.FirstArraySlice = (p_add_bases ? p_texture_info->base_layer : 0) + p_layer_offset;
			uav_desc.Texture1DArray.ArraySize = p_layers;
		} break;
		case D3D12_UAV_DIMENSION_TEXTURE2D: {
			uav_desc.Texture2D.MipSlice = mip;
		} break;
		case D3D12_UAV_DIMENSION_TEXTURE2DARRAY: {
			uav_desc.Texture2DArray.MipSlice = mip;
			uav_desc.Texture2DArray.FirstArraySlice = (p_add_bases ? p_texture_info->base_layer : 0) + p_layer_offset;
			uav_desc.Texture2DArray.ArraySize = p_layers;
		} break;
		case D3D12_UAV_DIMENSION_TEXTURE3D: {
			uav_desc.Texture3D.MipSlice = mip;
			uav_desc.Texture3D.WSize = MAX(uav_desc.Texture3D.WSize >> p_mipmap_offset, 1U);
		} break;
		default:
			break;
	}

	return uav_desc;
}

D3D12_DEPTH_STENCIL_VIEW_DESC RenderingDeviceDriverD3D12::_make_dsv_for_texture(const TextureInfo *p_texture_info, uint32_t p_mipmap_offset, uint32_t p_layer_offset, uint32_t p_layers, bool p_add_bases) {
	D3D12_DEPTH_STENCIL_VIEW_DESC dsv_desc = {};
	dsv_desc.Format = RD_TO_D3D12_FORMAT[p_texture_info->format].dsv_format;
	dsv_desc.Flags = D3D12_DSV_FLAG_NONE;

	switch (p_texture_info->view_descs.srv.ViewDimension) {
		case D3D12_SRV_DIMENSION_TEXTURE1D: {
			dsv_desc.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE1D;
			dsv_desc.Texture1D.MipSlice = p_texture_info->base_mip + p_mipmap_offset;
		} break;
		case D3D12_SRV_DIMENSION_TEXTURE1DARRAY: {
			dsv_desc.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE1DARRAY;
			dsv_desc.Texture1DArray.MipSlice = (p_add_bases ? p_texture_info->base_mip : 0) + p_mipmap_offset;
			dsv_desc.Texture1DArray.FirstArraySlice = (p_add_bases ? p_texture_info->base_layer : 0) + p_layer_offset;
			dsv_desc.Texture1DArray.ArraySize = p_layers == UINT32_MAX ? p_texture_info->view_descs.srv.Texture1DArray.ArraySize : p_layers;
		} break;
		case D3D12_SRV_DIMENSION_TEXTURE2D: {
			dsv_desc.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
			dsv_desc.Texture2D.MipSlice = (p_add_bases ? p_texture_info->base_mip : 0) + p_mipmap_offset;
		} break;
		case D3D12_SRV_DIMENSION_TEXTURE2DARRAY: {
			dsv_desc.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2DARRAY;
			dsv_desc.Texture2DArray.MipSlice = (p_add_bases ? p_texture_info->base_mip : 0) + p_mipmap_offset;
			dsv_desc.Texture2DArray.FirstArraySlice = (p_add_bases ? p_texture_info->base_layer : 0) + p_layer_offset;
			dsv_desc.Texture2DArray.ArraySize = p_layers == UINT32_MAX ? p_texture_info->view_descs.srv.Texture2DArray.ArraySize : p_layers;
		} break;
		case D3D12_SRV_DIMENSION_TEXTURE2DMS: {
			dsv_desc.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2DMS;
			dsv_desc.Texture2DMS.UnusedField_NothingToDefine = p_texture_info->view_descs.srv.Texture2DMS.UnusedField_NothingToDefine;
		} break;
		case D3D12_SRV_DIMENSION_TEXTURE2DMSARRAY: {
			dsv_desc.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2DMSARRAY;
			dsv_desc.Texture2DMSArray.FirstArraySlice = (p_add_bases ? p_texture_info->base_layer : 0) + p_layer_offset;
			dsv_desc.Texture2DMSArray.ArraySize = p_layers == UINT32_MAX ? p_texture_info->view_descs.srv.Texture2DMSArray.ArraySize : p_layers;
		} break;
		case D3D12_SRV_DIMENSION_TEXTURECUBE: {
			dsv_desc.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2DARRAY;
			dsv_desc.Texture2DArray.MipSlice = (p_add_bases ? p_texture_info->base_mip : 0) + p_mipmap_offset;
			dsv_desc.Texture2DArray.FirstArraySlice = (p_add_bases ? p_texture_info->base_layer : 0) + p_layer_offset;
			dsv_desc.Texture2DArray.ArraySize = p_layers == UINT32_MAX ? 6 : p_layers;
		} break;
		case D3D12_SRV_DIMENSION_TEXTURECUBEARRAY: {
			dsv_desc.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2DARRAY;
			dsv_desc.Texture2DArray.MipSlice = (p_add_bases ? p_texture_info->base_mip : 0) + p_mipmap_offset;
			dsv_desc.Texture2DArray.FirstArraySlice = (p_add_bases ? p_texture_info->base_layer : 0) + p_layer_offset;
			dsv_desc.Texture2DArray.ArraySize = p_layers == UINT32_MAX ? (p_texture_info->view_descs.srv.TextureCubeArray.NumCubes * 6) : p_layers;
		} break;
		default: {
			DEV_ASSERT(false);
		}
	}

	return dsv_desc;
}

RDD::FramebufferID RenderingDeviceDriverD3D12::_framebuffer_create(RenderPassID p_render_pass, VectorView<TextureID> p_attachments, uint32_t p_width, uint32_t p_height, bool p_is_screen) {
	const RenderPassInfo *pass_info = (const RenderPassInfo *)p_render_pass.id;

	uint32_t num_color = 0;
	uint32_t num_depth_stencil = 0;
	for (uint32_t i = 0; i < p_attachments.size(); i++) {
		const TextureInfo *tex_info = (const TextureInfo *)p_attachments[i].id;
		if ((tex_info->desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET)) {
			num_color++;
		} else if ((tex_info->desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)) {
			num_depth_stencil++;
		}
	}

	uint32_t vrs_index = UINT32_MAX;
	for (const Subpass &E : pass_info->subpasses) {
		if (E.fragment_shading_rate_reference.attachment != AttachmentReference::UNUSED) {
			vrs_index = E.fragment_shading_rate_reference.attachment;
		}
	}

	CPUDescriptorHeapPool::Allocation rtv_alloc;
	if (num_color) {
		Error err = rtv_descriptor_heap_pool.allocate(num_color, device.Get(), rtv_alloc);
		ERR_FAIL_COND_V(err != OK, FramebufferID());
	}

	CPUDescriptorHeapPool::Allocation dsv_alloc;
	if (num_depth_stencil) {
		Error err = dsv_descriptor_heap_pool.allocate(num_depth_stencil, device.Get(), dsv_alloc);
		if (unlikely(err != OK)) {
			rtv_descriptor_heap_pool.free(rtv_alloc);
			ERR_FAIL_V(FramebufferID());
		}
	}

	// Bookkeep.
	FramebufferInfo *fb_info = VersatileResource::allocate<FramebufferInfo>(resources_allocator);
	fb_info->is_screen = p_is_screen;

	fb_info->rtv_alloc = rtv_alloc;
	fb_info->dsv_alloc = dsv_alloc;

	fb_info->attachments_handle_inds.resize(p_attachments.size());
	fb_info->attachments.reserve(num_color + num_depth_stencil);

	uint32_t color_idx = 0;
	uint32_t depth_stencil_idx = 0;
	for (uint32_t i = 0; i < p_attachments.size(); i++) {
		const TextureInfo *tex_info = (const TextureInfo *)p_attachments[i].id;

		if (fb_info->size.x == 0) {
			fb_info->size = Size2i(tex_info->desc.Width, tex_info->desc.Height);
		}

		if (i == vrs_index) {
			// First: the shading rate image is also a render target (VRS::update_vrs_texture() draws it), and taken for
			// a colour attachment it was never bound. Also in attachments: the render pass code indexes them with the
			// pass's attachment indices.
			fb_info->vrs_attachment = p_attachments[i];
			fb_info->attachments.push_back(p_attachments[i]);
		} else if ((tex_info->desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET)) {
			D3D12_RENDER_TARGET_VIEW_DESC rtv_desc = _make_rtv_for_texture(tex_info, 0, 0, UINT32_MAX);
			device->CreateRenderTargetView(tex_info->resource, &rtv_desc, get_cpu_handle(fb_info->rtv_alloc.cpu_handle, color_idx, rtv_descriptor_heap_pool.increment_size));

			fb_info->attachments_handle_inds[i] = color_idx;
			fb_info->attachments.push_back(p_attachments[i]);
			color_idx++;
		} else if ((tex_info->desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)) {
			D3D12_DEPTH_STENCIL_VIEW_DESC dsv_desc = _make_dsv_for_texture(tex_info, 0, 0, UINT32_MAX);
			device->CreateDepthStencilView(tex_info->resource, &dsv_desc, get_cpu_handle(fb_info->dsv_alloc.cpu_handle, depth_stencil_idx, dsv_descriptor_heap_pool.increment_size));

			fb_info->attachments_handle_inds[i] = depth_stencil_idx;
			fb_info->attachments.push_back(p_attachments[i]);
			depth_stencil_idx++;
		} else {
			DEV_ASSERT(false);
		}
	}

	DEV_ASSERT(fb_info->attachments.size() == color_idx + depth_stencil_idx + (vrs_index != UINT32_MAX ? 1 : 0));
	DEV_ASSERT((fb_info->vrs_attachment.id != 0) == (vrs_index != UINT32_MAX));

	return FramebufferID(fb_info);
}

RDD::FramebufferID RenderingDeviceDriverD3D12::framebuffer_create(RenderPassID p_render_pass, VectorView<TextureID> p_attachments, uint32_t p_width, uint32_t p_height, uint32_t p_layers) {
	// The render target and depth views already cover every layer of the attachments: nothing to do for p_layers.
	return _framebuffer_create(p_render_pass, p_attachments, p_width, p_height, false);
}

void RenderingDeviceDriverD3D12::framebuffer_free(FramebufferID p_framebuffer) {
	FramebufferInfo *fb_info = (FramebufferInfo *)p_framebuffer.id;

	rtv_descriptor_heap_pool.free(fb_info->rtv_alloc);
	dsv_descriptor_heap_pool.free(fb_info->dsv_alloc);

	VersatileResource::free(resources_allocator, fb_info);
}

/****************/
/**** SHADER ****/
/****************/

bool RenderingDeviceDriverD3D12::_shader_apply_specialization_constants(const ShaderInfo *p_shader_info, VectorView<PipelineSpecializationConstant> p_specialization_constants, ShaderStage p_stage, Vector<uint8_t> &r_bytecode) {
	bool re_sign = false;
	for (uint32_t i = 0; i < p_specialization_constants.size(); i++) {
		const PipelineSpecializationConstant &psc = p_specialization_constants[i];
		if (!(p_shader_info->spirv_specialization_constants_ids_mask & (1 << psc.constant_id))) {
			// This SC wasn't even in the original SPIR-V shader.
			continue;
		}
		for (const ShaderInfo::SpecializationConstant &sc : p_shader_info->specialization_constants) {
			if (psc.constant_id == sc.constant_id) {
				uint64_t offset = sc.stages_bit_offsets[RenderingShaderContainerD3D12::SHADER_STAGES_BIT_OFFSET_INDICES[p_stage]];
				if (offset != 0 && psc.int_value != sc.int_value) {
					RenderingDXIL::patch_specialization_constant(psc.type, &psc.int_value, offset, r_bytecode, false);
					re_sign = true;
				}
				break;
			}
		}
	}

	// Re-sign the patched stage.
	if (re_sign) {
		RenderingDXIL::sign_bytecode(p_stage, r_bytecode);
	}

	return true;
}

bool RenderingDeviceDriverD3D12::_shader_apply_specialization_constants(
		const ShaderInfo *p_shader_info,
		VectorView<PipelineSpecializationConstant> p_specialization_constants,
		HashMap<ShaderStage, Vector<uint8_t>> &r_final_stages_bytecode) {
	// If something needs to be patched, COW will do the trick.
	r_final_stages_bytecode = p_shader_info->stages_bytecode;
	uint32_t stages_re_sign_mask = 0;
	for (uint32_t i = 0; i < p_specialization_constants.size(); i++) {
		const PipelineSpecializationConstant &psc = p_specialization_constants[i];
		if (!(p_shader_info->spirv_specialization_constants_ids_mask & (1 << psc.constant_id))) {
			// This SC wasn't even in the original SPIR-V shader.
			continue;
		}
		for (const ShaderInfo::SpecializationConstant &sc : p_shader_info->specialization_constants) {
			if (psc.constant_id == sc.constant_id) {
				if (psc.int_value != sc.int_value) {
					stages_re_sign_mask |= RenderingDXIL::patch_specialization_constant(psc.type, &psc.int_value, sc.stages_bit_offsets, r_final_stages_bytecode, false);
				}
				break;
			}
		}
	}
	// Re-sign patched stages.
	for (KeyValue<ShaderStage, Vector<uint8_t>> &E : r_final_stages_bytecode) {
		ShaderStage stage = E.key;
		if ((stages_re_sign_mask & (1 << stage))) {
			Vector<uint8_t> &bytecode = E.value;
			RenderingDXIL::sign_bytecode(stage, bytecode);
		}
	}

	return true;
}

RDD::ShaderID RenderingDeviceDriverD3D12::shader_create_from_container(const Ref<RenderingShaderContainer> &p_shader_container, const Vector<ImmutableSampler> &p_immutable_samplers) {
	ShaderReflection shader_refl = p_shader_container->get_shader_reflection();
	ShaderInfo shader_info_in;
	const RenderingShaderContainerD3D12 *shader_container_d3d12 = Object::cast_to<RenderingShaderContainerD3D12>(p_shader_container.ptr());
	ERR_FAIL_NULL_V_MSG(shader_container_d3d12, ShaderID(), "Shader container is not a recognized format.");

	RenderingShaderContainerD3D12::ShaderReflectionD3D12 shader_refl_d3d12 = shader_container_d3d12->get_shader_reflection_d3d12();
	if (shader_refl_d3d12.dxil_push_constant_stages != 0) {
		shader_info_in.dxil_push_constant_size = shader_refl.push_constant_size;
	}

	shader_info_in.spirv_specialization_constants_ids_mask = shader_refl_d3d12.spirv_specialization_constants_ids_mask;
	shader_info_in.nir_runtime_data_root_param_idx = shader_refl_d3d12.nir_runtime_data_root_param_idx;
	shader_info_in.pipeline_type = shader_refl.pipeline_type;

	shader_info_in.sets.resize(shader_refl.uniform_sets.size());
	for (uint32_t i = 0; i < shader_info_in.sets.size(); i++) {
		const RenderingShaderContainerD3D12::ReflectionBindingSetDataD3D12 &set_d3d12 = shader_refl_d3d12.reflection_binding_sets_d3d12[i];

		ShaderInfo::UniformSet &set = shader_info_in.sets[i];
		set.resource_root_param_idx = set_d3d12.resource_root_param_idx;
		set.resource_descriptor_count = set_d3d12.resource_descriptor_count;
		set.sampler_root_param_idx = set_d3d12.sampler_root_param_idx;
		set.sampler_descriptor_count = set_d3d12.sampler_descriptor_count;

		set.bindings.resize(shader_refl.uniform_sets[i].size());
		for (uint32_t j = 0; j < set.bindings.size(); j++) {
			const ShaderUniform &uniform = shader_refl.uniform_sets[i][j];
			const RenderingShaderContainerD3D12::ReflectionBindingDataD3D12 &uniform_d3d12 = shader_refl_d3d12.reflection_binding_set_uniforms_d3d12[i][j];
			ShaderInfo::UniformBindingInfo &binding = set.bindings[j];
			binding.stages = uniform_d3d12.dxil_stages;
			binding.res_class = (ResourceClass)(uniform_d3d12.resource_class);
			binding.type = UniformType(uniform.type);
			binding.length = uniform.length;
			binding.writable = uniform.writable;
			binding.unbounded = uniform.unbounded;
			binding.resource_descriptor_offset = uniform_d3d12.resource_descriptor_offset;
			binding.sampler_descriptor_offset = uniform_d3d12.sampler_descriptor_offset;
			binding.root_param_idx = uniform_d3d12.root_param_idx;
		}
	}

	shader_info_in.specialization_constants.resize(shader_refl.specialization_constants.size());
	for (uint32_t i = 0; i < shader_info_in.specialization_constants.size(); i++) {
		ShaderInfo::SpecializationConstant &sc = shader_info_in.specialization_constants[i];
		const ShaderSpecializationConstant &src_sc = shader_refl.specialization_constants[i];
		const RenderingShaderContainerD3D12::ReflectionSpecializationDataD3D12 &src_sc_d3d12 = shader_refl_d3d12.reflection_specialization_data_d3d12[i];
		sc.constant_id = src_sc.constant_id;
		sc.int_value = src_sc.int_value;
		memcpy(sc.stages_bit_offsets, src_sc_d3d12.stages_bit_offsets, sizeof(sc.stages_bit_offsets));
	}

	Vector<uint8_t> decompressed_code;
	for (uint32_t i = 0; i < shader_refl.stages_vector.size(); i++) {
		const RenderingShaderContainer::Shader &shader = p_shader_container->shaders[i];
		bool requires_decompression = (shader.code_decompressed_size > 0);
		if (requires_decompression) {
			decompressed_code.resize(shader.code_decompressed_size);
			bool decompressed = p_shader_container->decompress_code(shader.code_compressed_bytes.ptr(), shader.code_compressed_bytes.size(), shader.code_compression_flags, decompressed_code.ptrw(), decompressed_code.size());
			ERR_FAIL_COND_V_MSG(!decompressed, ShaderID(), vformat("Failed to decompress code on shader stage %s.", String(SHADER_STAGE_NAMES[shader_refl.stages_vector[i]])));
		}

		if (requires_decompression) {
			shader_info_in.stages_bytecode[shader.shader_stage] = decompressed_code;
		} else {
			shader_info_in.stages_bytecode[shader.shader_stage] = shader.code_compressed_bytes;
		}

		ShaderInfo::ShaderConfig shader_config;
		shader_config.payload_size_in_bytes = shader_refl_d3d12.shader_config_data_d3d12[i].payload_size_in_bytes;
		shader_config.attribute_size_in_bytes = shader_refl_d3d12.shader_config_data_d3d12[i].attribute_size_in_bytes;
		shader_info_in.stages_shader_config[shader.shader_stage] = shader_config;
	}

	PFN_D3D12_CREATE_ROOT_SIGNATURE_DESERIALIZER d3d_D3D12CreateRootSignatureDeserializer = (PFN_D3D12_CREATE_ROOT_SIGNATURE_DESERIALIZER)(void *)GetProcAddress(context_driver->lib_d3d12, "D3D12CreateRootSignatureDeserializer");
	ERR_FAIL_NULL_V(d3d_D3D12CreateRootSignatureDeserializer, ShaderID());

	HRESULT res = d3d_D3D12CreateRootSignatureDeserializer(shader_refl_d3d12.root_signature_bytes.ptr(), shader_refl_d3d12.root_signature_bytes.size(), IID_PPV_ARGS(shader_info_in.root_signature_deserializer.GetAddressOf()));
	ERR_FAIL_COND_V_MSG(!SUCCEEDED(res), ShaderID(), "D3D12CreateRootSignatureDeserializer failed with error " + vformat("0x%08ux", (uint64_t)res) + ".");

	ComPtr<ID3D12RootSignature> root_signature;
	res = device->CreateRootSignature(0, shader_refl_d3d12.root_signature_bytes.ptr(), shader_refl_d3d12.root_signature_bytes.size(), IID_PPV_ARGS(shader_info_in.root_signature.GetAddressOf()));
	ERR_FAIL_COND_V_MSG(!SUCCEEDED(res), ShaderID(), "CreateRootSignature failed with error " + vformat("0x%08ux", (uint64_t)res) + ".");

	shader_info_in.root_signature_desc = shader_info_in.root_signature_deserializer->GetRootSignatureDesc();
	shader_info_in.root_signature_crc = shader_refl_d3d12.root_signature_crc;

	// Bookkeep.
	ShaderInfo *shader_info_ptr = VersatileResource::allocate<ShaderInfo>(resources_allocator);
	*shader_info_ptr = std::move(shader_info_in);
	return ShaderID(shader_info_ptr);
}

uint32_t RenderingDeviceDriverD3D12::shader_get_layout_hash(ShaderID p_shader) {
	const ShaderInfo *shader_info_in = (const ShaderInfo *)p_shader.id;
	return shader_info_in->root_signature_crc;
}

void RenderingDeviceDriverD3D12::shader_free(ShaderID p_shader) {
	ShaderInfo *shader_info_in = (ShaderInfo *)p_shader.id;
	VersatileResource::free(resources_allocator, shader_info_in);
}

void RenderingDeviceDriverD3D12::shader_destroy_modules(ShaderID p_shader) {
	ShaderInfo *shader_info_in = (ShaderInfo *)p_shader.id;
	shader_info_in->stages_bytecode.clear();
}

/*********************/
/**** UNIFORM SET ****/
/*********************/

// Shaders declare every 1D, 2D and cube texture as an array (see _declare_resources_as_arrays()), so the views
// bound to them become arrays of one layer or one cube to match.
static D3D12_SHADER_RESOURCE_VIEW_DESC _srv_desc_as_array(const D3D12_SHADER_RESOURCE_VIEW_DESC &p_desc) {
	D3D12_SHADER_RESOURCE_VIEW_DESC desc = p_desc;
	switch (p_desc.ViewDimension) {
		case D3D12_SRV_DIMENSION_TEXTURE1D: {
			desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE1DARRAY;
			desc.Texture1DArray.MostDetailedMip = p_desc.Texture1D.MostDetailedMip;
			desc.Texture1DArray.MipLevels = p_desc.Texture1D.MipLevels;
			desc.Texture1DArray.FirstArraySlice = 0;
			desc.Texture1DArray.ArraySize = 1;
			desc.Texture1DArray.ResourceMinLODClamp = p_desc.Texture1D.ResourceMinLODClamp;
		} break;
		case D3D12_SRV_DIMENSION_TEXTURE2D: {
			desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
			desc.Texture2DArray.MostDetailedMip = p_desc.Texture2D.MostDetailedMip;
			desc.Texture2DArray.MipLevels = p_desc.Texture2D.MipLevels;
			desc.Texture2DArray.FirstArraySlice = 0;
			desc.Texture2DArray.ArraySize = 1;
			desc.Texture2DArray.PlaneSlice = p_desc.Texture2D.PlaneSlice;
			desc.Texture2DArray.ResourceMinLODClamp = p_desc.Texture2D.ResourceMinLODClamp;
		} break;
		case D3D12_SRV_DIMENSION_TEXTURE2DMS: {
			desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DMSARRAY;
			desc.Texture2DMSArray.FirstArraySlice = 0;
			desc.Texture2DMSArray.ArraySize = 1;
		} break;
		case D3D12_SRV_DIMENSION_TEXTURECUBE: {
			desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURECUBEARRAY;
			desc.TextureCubeArray.MostDetailedMip = p_desc.TextureCube.MostDetailedMip;
			desc.TextureCubeArray.MipLevels = p_desc.TextureCube.MipLevels;
			desc.TextureCubeArray.First2DArrayFace = 0;
			desc.TextureCubeArray.NumCubes = 1;
			desc.TextureCubeArray.ResourceMinLODClamp = p_desc.TextureCube.ResourceMinLODClamp;
		} break;
		default: {
		}
	}
	return desc;
}

static D3D12_UNORDERED_ACCESS_VIEW_DESC _uav_desc_as_array(const D3D12_UNORDERED_ACCESS_VIEW_DESC &p_desc) {
	D3D12_UNORDERED_ACCESS_VIEW_DESC desc = p_desc;
	switch (p_desc.ViewDimension) {
		case D3D12_UAV_DIMENSION_TEXTURE1D: {
			desc.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE1DARRAY;
			desc.Texture1DArray.MipSlice = p_desc.Texture1D.MipSlice;
			desc.Texture1DArray.FirstArraySlice = 0;
			desc.Texture1DArray.ArraySize = 1;
		} break;
		case D3D12_UAV_DIMENSION_TEXTURE2D: {
			desc.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2DARRAY;
			desc.Texture2DArray.MipSlice = p_desc.Texture2D.MipSlice;
			desc.Texture2DArray.FirstArraySlice = 0;
			desc.Texture2DArray.ArraySize = 1;
			desc.Texture2DArray.PlaneSlice = p_desc.Texture2D.PlaneSlice;
		} break;
		default: {
		}
	}
	return desc;
}

RDD::UniformSetID RenderingDeviceDriverD3D12::uniform_set_create(VectorView<BoundUniform> p_uniforms, ShaderID p_shader, uint32_t p_set_index, int p_linear_pool_index) {
	// Pre-bookkeep.
	UniformSetInfo *uniform_set_info = VersatileResource::allocate<UniformSetInfo>(resources_allocator);

	const ShaderInfo *shader_info_in = (const ShaderInfo *)p_shader.id;
	const ShaderInfo::UniformSet &uniform_set = shader_info_in->sets[p_set_index];

	// We first gather dynamic arrays in a local array because TightLocalVector's
	// growth is not efficient when the number of elements is unknown.
	UniformSetInfo::DynamicBuffer dynamic_buffers[MAX_DYNAMIC_BUFFERS];
	uint32_t num_dynamic_buffers = 0u;

	// Allocate range for resource descriptors, an unbounded array's after the others.
	uint32_t resource_descriptor_count = uniform_set.resource_descriptor_count;
	for (uint32_t i = 0; i < p_uniforms.size(); i++) {
		if (uniform_set.bindings[i].unbounded) {
			resource_descriptor_count += p_uniforms[i].type == UNIFORM_TYPE_SAMPLER_WITH_TEXTURE ? p_uniforms[i].ids.size() / 2 : p_uniforms[i].ids.size();
		}
	}
	if (resource_descriptor_count > 0) {
		Error err = p_linear_pool_index >= 0
				? resource_descriptor_heap.allocate_linear(uint32_t(p_linear_pool_index), resource_descriptor_count, uniform_set_info->resource_descriptor_heap_alloc)
				: resource_descriptor_heap.allocate(resource_descriptor_count, uniform_set_info->resource_descriptor_heap_alloc);
		if (unlikely(err != OK)) {
			VersatileResource::free(resources_allocator, uniform_set_info);

			ERR_FAIL_COND_V_MSG(err == ERR_OUT_OF_MEMORY, UniformSetID(), vformat("Cannot create uniform set because there's not enough room in the RESOURCES descriptor heap (%d descriptors needed, largest free range %d).\n"
																				  "Please increase the value of the rendering/rendering_device/d3d12/max_resource_descriptors project setting.",
																				  resource_descriptor_count, resource_descriptor_heap.last_failed_largest_free));

			ERR_FAIL_V_MSG(UniformSetID(), "Failed to allocate resource descriptors.");
		}
	}

	// Allocate range for sampler descriptors. Since we do not have much space for samplers, and many uniform sets use identical ones, it's very beneficial to cache and reuse them.
	bool create_samplers = false;
	if (uniform_set.sampler_descriptor_count > 0) {
		uint32_t sampler_key = HASH_MURMUR3_SEED;
		for (uint32_t i = 0; i < p_uniforms.size(); i++) {
			const BoundUniform &uniform = p_uniforms[i];

			switch (uniform.type) {
				case UNIFORM_TYPE_SAMPLER: {
					for (uint32_t j = 0; j < uniform.ids.size(); j++) {
						sampler_key = hash_murmur3_one_64(uniform.ids[j].id, sampler_key);
					}
				} break;
				case UNIFORM_TYPE_SAMPLER_WITH_TEXTURE: {
					for (uint32_t j = 0; j < uniform.ids.size(); j += 2) {
						sampler_key = hash_murmur3_one_64(uniform.ids[j].id, sampler_key);
					}
				} break;
				default: {
				} break;
			}
		}
		sampler_key = hash_fmix32(sampler_key);

		MutexLock lock(sampler_descriptor_heap_mutex);

		RBMap<uint32_t, SamplerDescriptorHeapAllocation>::Iterator find_result = sampler_descriptor_heap_allocations.find(sampler_key);
		if (find_result != sampler_descriptor_heap_allocations.end()) {
			uniform_set_info->sampler_descriptor_heap_alloc = &find_result->value;
			++uniform_set_info->sampler_descriptor_heap_alloc->use_count;
		} else {
			uniform_set_info->sampler_descriptor_heap_alloc = &sampler_descriptor_heap_allocations.insert(sampler_key, SamplerDescriptorHeapAllocation())->get();
			uniform_set_info->sampler_descriptor_heap_alloc->key = sampler_key;

			Error err = sampler_descriptor_heap.allocate(uniform_set.sampler_descriptor_count, *uniform_set_info->sampler_descriptor_heap_alloc);
			if (unlikely(err != OK)) {
				resource_descriptor_heap.free(uniform_set_info->resource_descriptor_heap_alloc);

				VersatileResource::free(resources_allocator, uniform_set_info);

				ERR_FAIL_COND_V_MSG(err == ERR_OUT_OF_MEMORY, UniformSetID(), "Cannot create uniform set because there's not enough room in the SAMPLERS descriptors heap.\n"
																			  "Please increase the value of the rendering/rendering_device/d3d12/max_sampler_descriptors project setting.");

				ERR_FAIL_V_MSG(UniformSetID(), "Failed to allocate sampler descriptors.");
			}

			create_samplers = true;
		}
	}

	struct NeededState {
		bool is_buffer = false;
		uint64_t shader_uniform_idx_mask = 0;
		D3D12_RESOURCE_STATES states = {};
	};
	HashMap<ResourceInfo *, NeededState> resource_states;

	for (uint32_t i = 0; i < p_uniforms.size(); i++) {
		const BoundUniform &uniform = p_uniforms[i];
		const ShaderInfo::UniformBindingInfo &binding = uniform_set.bindings[i];

		switch (uniform.type) {
			case UNIFORM_TYPE_SAMPLER: {
				if (create_samplers) {
					for (uint32_t j = 0; j < uniform.ids.size(); j++) {
						const D3D12_SAMPLER_DESC &sampler_desc = samplers[uniform.ids[j].id];
						device->CreateSampler(&sampler_desc, get_cpu_handle(uniform_set_info->sampler_descriptor_heap_alloc->cpu_handle, binding.sampler_descriptor_offset + j, sampler_descriptor_heap.increment_size));
					}
				}
			} break;
			case UNIFORM_TYPE_SAMPLER_WITH_TEXTURE: {
				for (uint32_t j = 0; j < uniform.ids.size(); j += 2) {
					if (create_samplers) {
						const D3D12_SAMPLER_DESC &sampler_desc = samplers[uniform.ids[j].id];
						device->CreateSampler(&sampler_desc, get_cpu_handle(uniform_set_info->sampler_descriptor_heap_alloc->cpu_handle, binding.sampler_descriptor_offset + (j / 2), sampler_descriptor_heap.increment_size));
					}

					TextureInfo *texture_info = (TextureInfo *)uniform.ids[j + 1].id;
					const D3D12_SHADER_RESOURCE_VIEW_DESC srv_desc = _srv_desc_as_array(texture_info->view_descs.srv);
					device->CreateShaderResourceView(texture_info->resource, &srv_desc, get_cpu_handle(uniform_set_info->resource_descriptor_heap_alloc.cpu_handle, binding.resource_descriptor_offset + (j / 2), resource_descriptor_heap.increment_size));

					NeededState &ns = resource_states[texture_info];
					ns.shader_uniform_idx_mask |= ((uint64_t)1 << i);
					ns.states |= D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE;
				}
			} break;
			case UNIFORM_TYPE_TEXTURE: {
				for (uint32_t j = 0; j < uniform.ids.size(); j++) {
					TextureInfo *texture_info = (TextureInfo *)uniform.ids[j].id;
					const D3D12_SHADER_RESOURCE_VIEW_DESC srv_desc = _srv_desc_as_array(texture_info->view_descs.srv);
					device->CreateShaderResourceView(texture_info->resource, &srv_desc, get_cpu_handle(uniform_set_info->resource_descriptor_heap_alloc.cpu_handle, binding.resource_descriptor_offset + j, resource_descriptor_heap.increment_size));

					NeededState &ns = resource_states[texture_info];
					ns.shader_uniform_idx_mask |= ((uint64_t)1 << i);
					ns.states |= D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE;
				}
			} break;
			case UNIFORM_TYPE_IMAGE: {
				for (uint32_t j = 0; j < uniform.ids.size(); j++) {
					TextureInfo *texture_info = (TextureInfo *)uniform.ids[j].id;
					const D3D12_UNORDERED_ACCESS_VIEW_DESC uav_desc = _uav_desc_as_array(texture_info->view_descs.uav);
					device->CreateUnorderedAccessView(texture_info->resource, nullptr, &uav_desc, get_cpu_handle(uniform_set_info->resource_descriptor_heap_alloc.cpu_handle, binding.resource_descriptor_offset + j, resource_descriptor_heap.increment_size));

					NeededState &ns = resource_states[texture_info];
					ns.shader_uniform_idx_mask |= ((uint64_t)1 << i);
					ns.states |= D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
				}
			} break;
			case UNIFORM_TYPE_TEXTURE_BUFFER:
			case UNIFORM_TYPE_SAMPLER_WITH_TEXTURE_BUFFER: {
				CRASH_NOW_MSG("Unimplemented!");
			} break;
			case UNIFORM_TYPE_IMAGE_BUFFER: {
				CRASH_NOW_MSG("Unimplemented!");
			} break;
			case UNIFORM_TYPE_UNIFORM_BUFFER:
			case UNIFORM_TYPE_UNIFORM_BUFFER_DYNAMIC: {
				BufferInfo *buf_info = (BufferInfo *)uniform.ids[0].id;

				if (uniform.type == UNIFORM_TYPE_UNIFORM_BUFFER) {
					ERR_FAIL_COND_V_MSG(buf_info->is_dynamic(), UniformSetID(),
							"Sent a buffer with BUFFER_USAGE_DYNAMIC_PERSISTENT_BIT but binding (" + itos(uniform.binding) + "), set (" + itos(p_set_index) + ") is UNIFORM_TYPE_UNIFORM_BUFFER instead of UNIFORM_TYPE_UNIFORM_BUFFER_DYNAMIC.");

					D3D12_CONSTANT_BUFFER_VIEW_DESC cbv_desc = {};
					cbv_desc.BufferLocation = buf_info->gpu_virtual_address;
					cbv_desc.SizeInBytes = STEPIFY(buf_info->size, D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT);

					device->CreateConstantBufferView(&cbv_desc, get_cpu_handle(uniform_set_info->resource_descriptor_heap_alloc.cpu_handle, binding.resource_descriptor_offset, resource_descriptor_heap.increment_size));
				} else {
					ERR_FAIL_COND_V_MSG(!buf_info->is_dynamic(), UniformSetID(),
							"Sent a buffer without BUFFER_USAGE_DYNAMIC_PERSISTENT_BIT but binding (" + itos(uniform.binding) + "), set (" + itos(p_set_index) + ") is UNIFORM_TYPE_UNIFORM_BUFFER_DYNAMIC instead of UNIFORM_TYPE_UNIFORM_BUFFER.");
					ERR_FAIL_COND_V_MSG(num_dynamic_buffers >= MAX_DYNAMIC_BUFFERS, UniformSetID(),
							"Uniform set exceeded the limit of dynamic/persistent buffers. (" + itos(MAX_DYNAMIC_BUFFERS) + ").");

					UniformSetInfo::DynamicBuffer &dynamic_buffer = dynamic_buffers[num_dynamic_buffers++];
					dynamic_buffer.info = (const BufferDynamicInfo *)buf_info;
					dynamic_buffer.binding = i;
				}

				NeededState &ns = resource_states[buf_info];
				ns.is_buffer = true;
				ns.shader_uniform_idx_mask |= ((uint64_t)1 << i);
				ns.states |= D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER;
			} break;
			case UNIFORM_TYPE_STORAGE_BUFFER:
			case UNIFORM_TYPE_STORAGE_BUFFER_DYNAMIC: {
				BufferInfo *buf_info = (BufferInfo *)uniform.ids[0].id;

				if (uniform.type == UNIFORM_TYPE_STORAGE_BUFFER) {
					ERR_FAIL_COND_V_MSG(buf_info->is_dynamic(), UniformSetID(),
							"Sent a buffer with BUFFER_USAGE_DYNAMIC_PERSISTENT_BIT but binding (" + itos(uniform.binding) + "), set (" + itos(p_set_index) + ") is UNIFORM_TYPE_STORAGE_BUFFER instead of UNIFORM_TYPE_STORAGE_BUFFER_DYNAMIC.");

					// Create UAV or SRV depending on whether the uniform is writable.
					if (binding.writable) {
						D3D12_UNORDERED_ACCESS_VIEW_DESC uav_desc = {};
						uav_desc.Format = DXGI_FORMAT_R32_TYPELESS;
						uav_desc.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
						uav_desc.Buffer.FirstElement = 0;
						uav_desc.Buffer.NumElements = (buf_info->size + 3u) / 4u;
						uav_desc.Buffer.StructureByteStride = 0;
						uav_desc.Buffer.CounterOffsetInBytes = 0;
						uav_desc.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
						device->CreateUnorderedAccessView(buf_info->resource, nullptr, &uav_desc, get_cpu_handle(uniform_set_info->resource_descriptor_heap_alloc.cpu_handle, binding.resource_descriptor_offset, resource_descriptor_heap.increment_size));
					} else {
						D3D12_SHADER_RESOURCE_VIEW_DESC srv_desc = {};
						srv_desc.Format = DXGI_FORMAT_R32_TYPELESS;
						srv_desc.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
						srv_desc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
						srv_desc.Buffer.FirstElement = 0;
						srv_desc.Buffer.NumElements = (buf_info->size + 3u) / 4u;
						srv_desc.Buffer.StructureByteStride = 0;
						srv_desc.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
						device->CreateShaderResourceView(buf_info->resource, &srv_desc, get_cpu_handle(uniform_set_info->resource_descriptor_heap_alloc.cpu_handle, binding.resource_descriptor_offset, resource_descriptor_heap.increment_size));
					}

				} else {
					ERR_FAIL_COND_V_MSG(!buf_info->is_dynamic(), UniformSetID(),
							"Sent a buffer without BUFFER_USAGE_DYNAMIC_PERSISTENT_BIT but binding (" + itos(uniform.binding) + "), set (" + itos(p_set_index) + ") is UNIFORM_TYPE_STORAGE_BUFFER_DYNAMIC instead of UNIFORM_TYPE_STORAGE_BUFFER.");
					ERR_FAIL_COND_V_MSG(num_dynamic_buffers >= MAX_DYNAMIC_BUFFERS, UniformSetID(),
							"Uniform set exceeded the limit of dynamic/persistent buffers. (" + itos(MAX_DYNAMIC_BUFFERS) + ").");

					UniformSetInfo::DynamicBuffer &dynamic_buffer = dynamic_buffers[num_dynamic_buffers++];
					dynamic_buffer.info = (const BufferDynamicInfo *)buf_info;
					dynamic_buffer.binding = i;
				}

				NeededState &ns = resource_states[buf_info];
				ns.shader_uniform_idx_mask |= ((uint64_t)1 << i);
				ns.is_buffer = true;
				ns.states |= (binding.writable ? D3D12_RESOURCE_STATE_UNORDERED_ACCESS : D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE);
			} break;
			case UNIFORM_TYPE_INPUT_ATTACHMENT: {
				for (uint32_t j = 0; j < uniform.ids.size(); j++) {
					TextureInfo *texture_info = (TextureInfo *)uniform.ids[j].id;

					const D3D12_SHADER_RESOURCE_VIEW_DESC srv_desc = _srv_desc_as_array(texture_info->view_descs.srv);
					device->CreateShaderResourceView(texture_info->resource, &srv_desc, get_cpu_handle(uniform_set_info->resource_descriptor_heap_alloc.cpu_handle, binding.resource_descriptor_offset + j, resource_descriptor_heap.increment_size));

					NeededState &ns = resource_states[texture_info];
					ns.shader_uniform_idx_mask |= ((uint64_t)1 << i);
					ns.states |= D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
				}
			} break;
			case UNIFORM_TYPE_ACCELERATION_STRUCTURE: {
				AccelerationStructureInfo *acceleration_structure_info = (AccelerationStructureInfo *)uniform.ids[0].id;

				D3D12_SHADER_RESOURCE_VIEW_DESC srv_desc = {};
				srv_desc.ViewDimension = D3D12_SRV_DIMENSION_RAYTRACING_ACCELERATION_STRUCTURE;
				srv_desc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
				srv_desc.RaytracingAccelerationStructure.Location = acceleration_structure_info->build_desc.DestAccelerationStructureData;
				device->CreateShaderResourceView(nullptr, &srv_desc, get_cpu_handle(uniform_set_info->resource_descriptor_heap_alloc.cpu_handle, binding.resource_descriptor_offset, resource_descriptor_heap.increment_size));

				BufferInfo *acceleration_structure_buffer_info = (BufferInfo *)acceleration_structure_info->buffer.id;

				NeededState &ns = resource_states[acceleration_structure_buffer_info];
				ns.shader_uniform_idx_mask |= ((uint64_t)1 << i);
				ns.states |= D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE;
			} break;
			default: {
				DEV_ASSERT(false);
			}
		}
	}

	uniform_set_info->dynamic_buffers.resize(num_dynamic_buffers);
	for (size_t i = 0u; i < num_dynamic_buffers; ++i) {
		uniform_set_info->dynamic_buffers[i] = dynamic_buffers[i];
	}

	{
		uniform_set_info->resource_states.reserve(resource_states.size());
		for (const KeyValue<ResourceInfo *, NeededState> &E : resource_states) {
			UniformSetInfo::StateRequirement sr;
			sr.resource = E.key;
			sr.is_buffer = E.value.is_buffer;
			sr.states = E.value.states;
			sr.shader_uniform_idx_mask = E.value.shader_uniform_idx_mask;
			uniform_set_info->resource_states.push_back(sr);
		}
	}

	return UniformSetID(uniform_set_info);
}

void RenderingDeviceDriverD3D12::linear_uniform_set_pools_reset(int p_linear_pool_index) {
	resource_descriptor_heap.reset_linear(uint32_t(p_linear_pool_index));
}

void RenderingDeviceDriverD3D12::uniform_set_free(UniformSetID p_uniform_set) {
	UniformSetInfo *uniform_set_info = (UniformSetInfo *)p_uniform_set.id;

	if (uniform_set_info->resource_descriptor_heap_alloc.virtual_alloc_handle != 0) {
		resource_descriptor_heap.free(uniform_set_info->resource_descriptor_heap_alloc);
	}

	if (uniform_set_info->sampler_descriptor_heap_alloc != nullptr) {
		MutexLock lock(sampler_descriptor_heap_mutex);

		if ((--uniform_set_info->sampler_descriptor_heap_alloc->use_count) == 0) {
			sampler_descriptor_heap.free(*uniform_set_info->sampler_descriptor_heap_alloc);
			sampler_descriptor_heap_allocations.erase(uniform_set_info->sampler_descriptor_heap_alloc->key);
		}
	}

	VersatileResource::free(resources_allocator, uniform_set_info);
}

uint32_t RenderingDeviceDriverD3D12::uniform_sets_get_dynamic_offsets(VectorView<UniformSetID> p_uniform_sets, ShaderID p_shader, uint32_t p_first_set_index, uint32_t p_set_count) const {
	uint32_t mask = 0u;
	uint32_t shift = 0u;
#ifdef DEV_ENABLED
	uint32_t curr_dynamic_offset = 0u;
#endif

	for (uint32_t i = 0; i < p_set_count; i++) {
		const UniformSetInfo *usi = (const UniformSetInfo *)p_uniform_sets[i].id;
		// At this point this assert should already have been validated.
		DEV_ASSERT(curr_dynamic_offset + usi->dynamic_buffers.size() <= MAX_DYNAMIC_BUFFERS);

		for (const UniformSetInfo::DynamicBuffer &dynamic_buffer : usi->dynamic_buffers) {
			DEV_ASSERT(dynamic_buffer.info->frame_idx < 16u);
			mask |= dynamic_buffer.info->frame_idx << shift;
			shift += 4u;
		}
#ifdef DEV_ENABLED
		curr_dynamic_offset += usi->dynamic_buffers.size();
#endif
	}

	return mask;
}

// ----- COMMANDS -----

void RenderingDeviceDriverD3D12::command_uniform_set_prepare_for_use(CommandBufferID p_cmd_buffer, UniformSetID p_uniform_set, ShaderID p_shader, uint32_t p_set_index) {
	if (barrier_capabilities.enhanced_barriers_supported) {
		return;
	}

	CommandBufferInfo *cmd_buf_info = (CommandBufferInfo *)p_cmd_buffer.id;
	const UniformSetInfo *uniform_set_info = (const UniformSetInfo *)p_uniform_set.id;
	const ShaderInfo *shader_info_in = (const ShaderInfo *)p_shader.id;
	const ShaderInfo::UniformSet &shader_set = shader_info_in->sets[p_set_index];

	for (const UniformSetInfo::StateRequirement &sr : uniform_set_info->resource_states) {
#ifdef DEV_ENABLED
		{
			uint32_t stages = 0;
			D3D12_RESOURCE_STATES wanted_state = {};
			bool writable = false;
			// Doing the full loop for debugging since the real one below may break early,
			// but we want an exhaustive check
			uint64_t inv_uniforms_mask = ~sr.shader_uniform_idx_mask; // Inverting the mask saves operations.
			for (uint8_t bit = 0; inv_uniforms_mask != UINT64_MAX; bit++) {
				uint64_t bit_mask = ((uint64_t)1 << bit);
				if (likely((inv_uniforms_mask & bit_mask))) {
					continue;
				}
				inv_uniforms_mask |= bit_mask;

				const ShaderInfo::UniformBindingInfo &binding = shader_set.bindings[bit];
				if (unlikely(!binding.stages)) {
					continue;
				}

				if (stages) { // Second occurrence at least?
					CRASH_COND_MSG(binding.writable != writable, "A resource is used in the same uniform set both as R/O and R/W. That's not supported and shouldn't happen.");
					CRASH_COND_MSG(sr.states != wanted_state, "A resource is used in the same uniform set with different resource states. The code needs to be enhanced to support that.");
				} else {
					wanted_state = sr.states;
					stages |= binding.stages;
					writable = binding.writable;
				}

				DEV_ASSERT((wanted_state == D3D12_RESOURCE_STATE_UNORDERED_ACCESS) == (bool)(wanted_state & D3D12_RESOURCE_STATE_UNORDERED_ACCESS));
			}
		}
#endif

		// We may have assumed D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE for a resource,
		// because at uniform set creation time we couldn't know for sure which stages
		// it would be used in (due to the fact that a set can be created against a different,
		// albeit compatible, shader, which may make a different usage in the end).
		// However, now we know and can exclude up to one unneeded states.

		// TODO: If subresources involved already in the needed states, or scheduled for it,
		// maybe it's more optimal not to do anything here

		uint32_t stages = 0;
		D3D12_RESOURCE_STATES wanted_state = {};
		uint64_t inv_uniforms_mask = ~sr.shader_uniform_idx_mask; // Inverting the mask saves operations.
		for (uint8_t bit = 0; inv_uniforms_mask != UINT64_MAX; bit++) {
			uint64_t bit_mask = ((uint64_t)1 << bit);
			if (likely((inv_uniforms_mask & bit_mask))) {
				continue;
			}
			inv_uniforms_mask |= bit_mask;

			const ShaderInfo::UniformBindingInfo &binding = shader_set.bindings[bit];
			if (unlikely(!binding.stages)) {
				continue;
			}

			if (!stages) {
				wanted_state = sr.states;

				if (!(wanted_state & D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE)) {
					// By now, we already know the resource is used, and with no PS/NON_PS disjuntive; no need to check further.
					break;
				}
			}

			stages |= binding.stages;

			if (stages == (SHADER_STAGE_VERTEX_BIT | SHADER_STAGE_FRAGMENT_BIT) || stages == SHADER_STAGE_COMPUTE_BIT) {
				// By now, we already know the resource is used, and as both PS/NON_PS; no need to check further.
				break;
			}
		}

		if (likely(wanted_state)) {
			if ((wanted_state & D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE)) {
				if (stages == SHADER_STAGE_VERTEX_BIT || stages == SHADER_STAGE_COMPUTE_BIT) {
					D3D12_RESOURCE_STATES unneeded_states = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
					wanted_state &= ~unneeded_states;
				} else if (stages == SHADER_STAGE_FRAGMENT_BIT) {
					D3D12_RESOURCE_STATES unneeded_states = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
					wanted_state &= ~unneeded_states;
				}
			}

			if (likely(wanted_state)) {
				if (sr.is_buffer) {
					_resource_transition_batch(cmd_buf_info, sr.resource, 0, 1, wanted_state);
				} else {
					TextureInfo *tex_info = (TextureInfo *)sr.resource;
					uint32_t planes = 1;
					if ((tex_info->desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)) {
						planes = format_get_plane_count(tex_info->format);
					}
					for (uint32_t i = 0; i < tex_info->layers; i++) {
						for (uint32_t j = 0; j < tex_info->mipmaps; j++) {
							uint32_t subresource = D3D12CalcSubresource(tex_info->base_mip + j, tex_info->base_layer + i, 0, tex_info->desc.MipLevels, tex_info->desc.ArraySize());
							_resource_transition_batch(cmd_buf_info, tex_info, subresource, planes, wanted_state);
						}
					}
				}
			}
		}
	}

	if (p_set_index == shader_info_in->sets.size() - 1) {
		_resource_transitions_flush(cmd_buf_info);
	}
}

void RenderingDeviceDriverD3D12::_command_check_descriptor_sets(CommandBufferID p_cmd_buffer) {
	CommandBufferInfo *cmd_buf_info = (CommandBufferInfo *)p_cmd_buffer.id;
	if (!cmd_buf_info->descriptor_heaps_set) {
		// Set descriptor heaps for the command buffer if they haven't been set yet.
		ID3D12DescriptorHeap *heaps[] = {
			resource_descriptor_heap.heap.Get(),
			sampler_descriptor_heap.heap.Get(),
		};

		cmd_buf_info->cmd_list->SetDescriptorHeaps(2, heaps);
		cmd_buf_info->descriptor_heaps_set = true;
	}
}

/******************/
/**** TRANSFER ****/
/******************/

RenderingDeviceDriverD3D12::DescriptorHeap::Allocation RenderingDeviceDriverD3D12::_command_allocate_clear_descriptor(CommandBufferInfo *p_cmd_buf_info) {
	if (p_cmd_buf_info->clear_descriptor_allocation_count < p_cmd_buf_info->clear_descriptor_allocations.size()) {
		return p_cmd_buf_info->clear_descriptor_allocations[p_cmd_buf_info->clear_descriptor_allocation_count++];
	} else {
		DescriptorHeap::Allocation descriptor_allocation = {};

		Error err = resource_descriptor_heap.allocate(1, descriptor_allocation);

		ERR_FAIL_COND_V_MSG(err == ERR_OUT_OF_MEMORY, DescriptorHeap::Allocation(), "Cannot allocate per frame descriptor because there's not enough room in the RESOURCES descriptor heap.\n"
																					"Please increase the value of the rendering/rendering_device/d3d12/max_resource_descriptors project setting.");

		ERR_FAIL_COND_V_MSG(err != OK, DescriptorHeap::Allocation(), "Failed to allocate per frame descriptor.");

		p_cmd_buf_info->clear_descriptor_allocations.push_back(descriptor_allocation);
		p_cmd_buf_info->clear_descriptor_allocation_count = p_cmd_buf_info->clear_descriptor_allocations.size();

		return descriptor_allocation;
	}
}

void RenderingDeviceDriverD3D12::command_clear_buffer(CommandBufferID p_cmd_buffer, BufferID p_buffer, uint64_t p_offset, uint64_t p_size) {
	_command_check_descriptor_sets(p_cmd_buffer);

	CommandBufferInfo *cmd_buf_info = (CommandBufferInfo *)p_cmd_buffer.id;
	BufferInfo *buf_info = (BufferInfo *)p_buffer.id;

	if (!barrier_capabilities.enhanced_barriers_supported) {
		_resource_transition_batch(cmd_buf_info, buf_info, 0, 1, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
		_resource_transitions_flush(cmd_buf_info);
	}

	// UAVs require the offset to be aligned to 16 bytes
	const uint64_t view_offset = p_offset & ~uint64_t(D3D12_RAW_UAV_SRV_BYTE_ALIGNMENT - 1);
	const uint64_t view_size = (p_offset - view_offset) + p_size;

	D3D12_UNORDERED_ACCESS_VIEW_DESC uav_desc = {};
	uav_desc.Format = DXGI_FORMAT_R32_TYPELESS;
	uav_desc.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
	uav_desc.Buffer.FirstElement = view_offset / 4;
	uav_desc.Buffer.NumElements = (view_size + 3) / 4;
	uav_desc.Buffer.StructureByteStride = 0;
	uav_desc.Buffer.CounterOffsetInBytes = 0;
	uav_desc.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
	device->CreateUnorderedAccessView(
			buf_info->resource,
			nullptr,
			&uav_desc,
			cmd_buf_info->uav_alloc.cpu_handle);

	DescriptorHeap::Allocation shader_visible_descriptor_allocation = _command_allocate_clear_descriptor(cmd_buf_info);
	ERR_FAIL_COND(shader_visible_descriptor_allocation.virtual_alloc_handle == 0);

	device->CopyDescriptorsSimple(
			1,
			shader_visible_descriptor_allocation.cpu_handle,
			cmd_buf_info->uav_alloc.cpu_handle,
			D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

	// due to alignment rules the UAV is sometimes bigger than the area we want to clear, limit the clear
	D3D12_RECT clear_rect = {};
	bool clear_full_uav = view_offset == p_offset;

	if (!clear_full_uav) {
		clear_rect.left = LONG((p_offset - view_offset) / 4);
		clear_rect.right = LONG(clear_rect.left + p_size / 4);
		clear_rect.top = 0;
		clear_rect.bottom = 1;
	}

	static const UINT values[4] = {};
	cmd_buf_info->cmd_list->ClearUnorderedAccessViewUint(
			shader_visible_descriptor_allocation.gpu_handle,
			cmd_buf_info->uav_alloc.cpu_handle,
			buf_info->resource,
			values,
			clear_full_uav ? 0 : 1,
			clear_full_uav ? nullptr : &clear_rect);
}

void RenderingDeviceDriverD3D12::command_copy_buffer(CommandBufferID p_cmd_buffer, BufferID p_src_buffer, BufferID p_buf_locfer, VectorView<BufferCopyRegion> p_regions) {
	CommandBufferInfo *cmd_buf_info = (CommandBufferInfo *)p_cmd_buffer.id;
	BufferInfo *src_buf_info = (BufferInfo *)p_src_buffer.id;
	BufferInfo *buf_loc_info = (BufferInfo *)p_buf_locfer.id;

	if (!barrier_capabilities.enhanced_barriers_supported) {
		_resource_transition_batch(cmd_buf_info, src_buf_info, 0, 1, D3D12_RESOURCE_STATE_COPY_SOURCE);
		_resource_transition_batch(cmd_buf_info, buf_loc_info, 0, 1, D3D12_RESOURCE_STATE_COPY_DEST);
		_resource_transitions_flush(cmd_buf_info);
	}

	for (uint32_t i = 0; i < p_regions.size(); i++) {
		cmd_buf_info->cmd_list->CopyBufferRegion(buf_loc_info->resource, p_regions[i].dst_offset, src_buf_info->resource, p_regions[i].src_offset, p_regions[i].size);
	}
}

void RenderingDeviceDriverD3D12::command_copy_texture(CommandBufferID p_cmd_buffer, TextureID p_src_texture, TextureLayout p_src_texture_layout, TextureID p_dst_texture, TextureLayout p_dst_texture_layout, VectorView<TextureCopyRegion> p_regions) {
	CommandBufferInfo *cmd_buf_info = (CommandBufferInfo *)p_cmd_buffer.id;
	TextureInfo *src_tex_info = (TextureInfo *)p_src_texture.id;
	TextureInfo *dst_tex_info = (TextureInfo *)p_dst_texture.id;

	if (!barrier_capabilities.enhanced_barriers_supported) {
		// Batch all barrier transitions for the textures before performing the copies.
		for (uint32_t i = 0; i < p_regions.size(); i++) {
			uint32_t layer_count = MIN(p_regions[i].src_subresources.layer_count, p_regions[i].dst_subresources.layer_count);
			for (uint32_t j = 0; j < layer_count; j++) {
				UINT src_subresource = _compute_subresource_from_layers(src_tex_info, p_regions[i].src_subresources, j);
				UINT dst_subresource = _compute_subresource_from_layers(dst_tex_info, p_regions[i].dst_subresources, j);
				if (!_texture_copy_promotes_implicitly(cmd_buf_info, src_tex_info, src_subresource)) {
					_resource_transition_batch(cmd_buf_info, src_tex_info, src_subresource, 1, D3D12_RESOURCE_STATE_COPY_SOURCE);
				}
				if (!_texture_copy_promotes_implicitly(cmd_buf_info, dst_tex_info, dst_subresource)) {
					_resource_transition_batch(cmd_buf_info, dst_tex_info, dst_subresource, 1, D3D12_RESOURCE_STATE_COPY_DEST);
				}
			}
		}

		_resource_transitions_flush(cmd_buf_info);
	}

	CD3DX12_BOX src_box;
	for (uint32_t i = 0; i < p_regions.size(); i++) {
		uint32_t layer_count = MIN(p_regions[i].src_subresources.layer_count, p_regions[i].dst_subresources.layer_count);
		for (uint32_t j = 0; j < layer_count; j++) {
			UINT src_subresource = _compute_subresource_from_layers(src_tex_info, p_regions[i].src_subresources, j);
			UINT dst_subresource = _compute_subresource_from_layers(dst_tex_info, p_regions[i].dst_subresources, j);
			CD3DX12_TEXTURE_COPY_LOCATION src_location(src_tex_info->resource, src_subresource);
			CD3DX12_TEXTURE_COPY_LOCATION dst_location(dst_tex_info->resource, dst_subresource);
			if (_copy_needs_whole_subresource(src_tex_info->desc) || _copy_needs_whole_subresource(dst_tex_info->desc)) {
				const TextureCopyRegion &region = p_regions[i];
				ERR_CONTINUE_MSG(!_copy_box_is_whole_subresource(src_tex_info->desc, region.src_subresources.mipmap, region.src_offset.x, region.src_offset.y, region.src_offset.z, region.size.x, region.size.y, region.size.z) ||
								!_copy_box_is_whole_subresource(dst_tex_info->desc, region.dst_subresources.mipmap, region.dst_offset.x, region.dst_offset.y, region.dst_offset.z, region.size.x, region.size.y, region.size.z),
						"D3D12: a depth-stencil or multisampled texture can only be copied whole, subresource by subresource.");
				cmd_buf_info->cmd_list->CopyTextureRegion(&dst_location, 0, 0, 0, &src_location, nullptr);
				continue;
			}

			// Detect whole-subresource copies so we can pass nullptr instead of an
			// explicit box. Some D3D12 drivers reject full-box copies on the
			// smallest block-compressed mips. I think this is because for compressed formats you need copy
			// at block granularity, and the box calculation may end up with an invalid box.
			// Copying the full resource allows it to calculate the box itself and avoid the issue.
			const uint32_t src_mip_abs = src_tex_info->base_mip + p_regions[i].src_subresources.mipmap;
			const uint32_t src_sub_width = MAX(1U, uint32_t(src_tex_info->desc.Width >> src_mip_abs));
			const uint32_t src_sub_height = (src_tex_info->desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE1D)
					? 1U
					: MAX(1U, uint32_t(src_tex_info->desc.Height) >> src_mip_abs);
			const uint32_t src_sub_depth = (src_tex_info->desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D)
					? MAX(1U, uint32_t(src_tex_info->desc.DepthOrArraySize) >> src_mip_abs)
					: 1U;

			const bool full_subresource =
					p_regions[i].src_offset == Vector3i() &&
					p_regions[i].dst_offset == Vector3i() &&
					p_regions[i].size.x == int32_t(src_sub_width) &&
					p_regions[i].size.y == int32_t(src_sub_height) &&
					p_regions[i].size.z == int32_t(src_sub_depth);

			if (full_subresource) {
				cmd_buf_info->cmd_list->CopyTextureRegion(&dst_location, 0, 0, 0, &src_location, nullptr);
			} else {
				src_box.left = p_regions[i].src_offset.x;
				src_box.top = p_regions[i].src_offset.y;
				src_box.front = p_regions[i].src_offset.z;
				src_box.right = p_regions[i].src_offset.x + p_regions[i].size.x;
				src_box.bottom = p_regions[i].src_offset.y + p_regions[i].size.y;
				src_box.back = p_regions[i].src_offset.z + p_regions[i].size.z;
				cmd_buf_info->cmd_list->CopyTextureRegion(&dst_location, p_regions[i].dst_offset.x, p_regions[i].dst_offset.y, p_regions[i].dst_offset.z, &src_location, &src_box);
			}
		}
	}
}

void RenderingDeviceDriverD3D12::command_resolve_texture(CommandBufferID p_cmd_buffer, TextureID p_src_texture, TextureLayout p_src_texture_layout, uint32_t p_src_layer, uint32_t p_src_mipmap, TextureID p_dst_texture, TextureLayout p_dst_texture_layout, uint32_t p_dst_layer, uint32_t p_dst_mipmap) {
	CommandBufferInfo *cmd_buf_info = (CommandBufferInfo *)p_cmd_buffer.id;
	TextureInfo *src_tex_info = (TextureInfo *)p_src_texture.id;
	TextureInfo *dst_tex_info = (TextureInfo *)p_dst_texture.id;

	UINT src_subresource = D3D12CalcSubresource(p_src_mipmap, p_src_layer, 0, src_tex_info->desc.MipLevels, src_tex_info->desc.ArraySize());
	UINT dst_subresource = D3D12CalcSubresource(p_dst_mipmap, p_dst_layer, 0, dst_tex_info->desc.MipLevels, dst_tex_info->desc.ArraySize());
	if (!barrier_capabilities.enhanced_barriers_supported) {
		_resource_transition_batch(cmd_buf_info, src_tex_info, src_subresource, 1, D3D12_RESOURCE_STATE_RESOLVE_SOURCE);
		_resource_transition_batch(cmd_buf_info, dst_tex_info, dst_subresource, 1, D3D12_RESOURCE_STATE_RESOLVE_DEST);
		_resource_transitions_flush(cmd_buf_info);
	}

	cmd_buf_info->cmd_list->ResolveSubresource(dst_tex_info->resource, dst_subresource, src_tex_info->resource, src_subresource, RD_TO_D3D12_FORMAT[src_tex_info->format].general_format);
}

void RenderingDeviceDriverD3D12::command_clear_color_texture(CommandBufferID p_cmd_buffer, TextureID p_texture, TextureLayout p_texture_layout, const Color &p_color, const TextureSubresourceRange &p_subresources) {
	CommandBufferInfo *cmd_buf_info = (CommandBufferInfo *)p_cmd_buffer.id;
	TextureInfo *tex_info = (TextureInfo *)p_texture.id;
	if (tex_info->main_texture) {
		tex_info = tex_info->main_texture;
	}

	auto _transition_subresources = [&](D3D12_RESOURCE_STATES p_new_state) {
		for (uint32_t i = 0; i < p_subresources.layer_count; i++) {
			for (uint32_t j = 0; j < p_subresources.mipmap_count; j++) {
				UINT subresource = D3D12CalcSubresource(
						p_subresources.base_mipmap + j,
						p_subresources.base_layer + i,
						0,
						tex_info->desc.MipLevels,
						tex_info->desc.ArraySize());
				_resource_transition_batch(cmd_buf_info, tex_info, subresource, 1, p_new_state);
			}
		}
		_resource_transitions_flush(cmd_buf_info);
	};

	if ((tex_info->desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET)) {
		if (!barrier_capabilities.enhanced_barriers_supported) {
			_transition_subresources(D3D12_RESOURCE_STATE_RENDER_TARGET);
		}

		for (uint32_t i = 0; i < p_subresources.mipmap_count; i++) {
			D3D12_RENDER_TARGET_VIEW_DESC rtv_desc = _make_rtv_for_texture(tex_info, p_subresources.base_mipmap + i, p_subresources.base_layer, p_subresources.layer_count, false);
			rtv_desc.Format = tex_info->view_descs.uav.Format;
			device->CreateRenderTargetView(
					tex_info->resource,
					&rtv_desc,
					cmd_buf_info->rtv_alloc.cpu_handle);

			cmd_buf_info->cmd_list->ClearRenderTargetView(
					cmd_buf_info->rtv_alloc.cpu_handle,
					p_color.as_float4_buffer(),
					0,
					nullptr);
		}
	} else if (tex_info->desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) {
		// Clear via UAV.
		_command_check_descriptor_sets(p_cmd_buffer);

		if (!barrier_capabilities.enhanced_barriers_supported) {
			_transition_subresources(D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
		}

		for (uint32_t i = 0; i < p_subresources.mipmap_count; i++) {
			D3D12_UNORDERED_ACCESS_VIEW_DESC uav_desc = _make_ranged_uav_for_texture(tex_info, p_subresources.base_mipmap + i, p_subresources.base_layer, p_subresources.layer_count, false);
			D3D12_CPU_DESCRIPTOR_HANDLE cpu_handle = tex_info->clear_uav.cpu_handle;
			if (!cpu_handle.ptr) {
				cpu_handle = cmd_buf_info->uav_alloc.cpu_handle;
				device->CreateUnorderedAccessView(tex_info->resource, nullptr, &uav_desc, cpu_handle);
			}

			DescriptorHeap::Allocation shader_visible_descriptor_allocation = _command_allocate_clear_descriptor(cmd_buf_info);
			ERR_FAIL_COND(shader_visible_descriptor_allocation.virtual_alloc_handle == 0);

			device->CopyDescriptorsSimple(
					1,
					shader_visible_descriptor_allocation.cpu_handle,
					cpu_handle,
					D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

			if (_dxgi_format_is_integer(uav_desc.Format)) {
				// The float clear "only works on FLOAT, UNORM, and SNORM UAVs" (D3D11.3 functional spec, 5.2.3.2). The
				// colour's bits are the integer values, as Vulkan reads its VkClearColorValue union.
				UINT values[4];
				static_assert(sizeof(values) == sizeof(float) * 4);
				memcpy(values, p_color.as_float4_buffer(), sizeof(values));
				cmd_buf_info->cmd_list->ClearUnorderedAccessViewUint(
						shader_visible_descriptor_allocation.gpu_handle,
						cpu_handle,
						tex_info->resource,
						values,
						0,
						nullptr);
			} else {
				cmd_buf_info->cmd_list->ClearUnorderedAccessViewFloat(
						shader_visible_descriptor_allocation.gpu_handle,
						cpu_handle,
						tex_info->resource,
						p_color.as_float4_buffer(),
						0,
						nullptr);
			}
		}
	} else {
		ERR_FAIL_MSG("Cannot clear texture because its format does not support UAV writes. You'll need to update its contents through another method.");
	}
}

void RenderingDeviceDriverD3D12::command_clear_depth_stencil_texture(CommandBufferID p_cmd_buffer, TextureID p_texture, TextureLayout p_texture_layout, float p_depth, uint8_t p_stencil, const TextureSubresourceRange &p_subresources) {
	CommandBufferInfo *cmd_buf_info = (CommandBufferInfo *)p_cmd_buffer.id;
	TextureInfo *tex_info = (TextureInfo *)p_texture.id;
	if (tex_info->main_texture) {
		tex_info = tex_info->main_texture;
	}

	if ((tex_info->desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)) {
		if (!barrier_capabilities.enhanced_barriers_supported) {
			uint32_t num_planes = format_get_plane_count(tex_info->format);

			for (uint32_t i = 0; i < p_subresources.layer_count; i++) {
				for (uint32_t j = 0; j < p_subresources.mipmap_count; j++) {
					UINT subresource = D3D12CalcSubresource(
							p_subresources.base_mipmap + j,
							p_subresources.base_layer + i,
							0,
							tex_info->desc.MipLevels,
							tex_info->desc.ArraySize());
					_resource_transition_batch(cmd_buf_info, tex_info, subresource, num_planes, D3D12_RESOURCE_STATE_DEPTH_WRITE);
				}
			}
			_resource_transitions_flush(cmd_buf_info);
		}

		D3D12_CLEAR_FLAGS clear_flags = {};
		if (p_subresources.aspect.has_flag(RDD::TEXTURE_ASPECT_DEPTH_BIT)) {
			clear_flags |= D3D12_CLEAR_FLAG_DEPTH;
		}
		if (p_subresources.aspect.has_flag(RDD::TEXTURE_ASPECT_STENCIL_BIT)) {
			clear_flags |= D3D12_CLEAR_FLAG_STENCIL;
		}

		for (uint32_t i = 0; i < p_subresources.mipmap_count; i++) {
			D3D12_DEPTH_STENCIL_VIEW_DESC dsv_desc = _make_dsv_for_texture(tex_info, p_subresources.base_mipmap + i, p_subresources.base_layer, p_subresources.layer_count, false);
			device->CreateDepthStencilView(
					tex_info->resource,
					&dsv_desc,
					cmd_buf_info->dsv_alloc.cpu_handle);

			cmd_buf_info->cmd_list->ClearDepthStencilView(
					cmd_buf_info->dsv_alloc.cpu_handle,
					clear_flags,
					p_depth,
					p_stencil,
					0,
					nullptr);
		}
	} else {
		ERR_FAIL_MSG("Cannot clear depth because the texture was not created with the depth attachment bit. You'll need to update its contents through another method.");
	}
}

void RenderingDeviceDriverD3D12::command_copy_buffer_to_texture(CommandBufferID p_cmd_buffer, BufferID p_src_buffer, TextureID p_dst_texture, TextureLayout p_dst_texture_layout, VectorView<BufferTextureCopyRegion> p_regions) {
	CommandBufferInfo *cmd_buf_info = (CommandBufferInfo *)p_cmd_buffer.id;
	BufferInfo *buf_info = (BufferInfo *)p_src_buffer.id;
	TextureInfo *tex_info = (TextureInfo *)p_dst_texture.id;

	if (!barrier_capabilities.enhanced_barriers_supported) {
		_resource_transition_batch(cmd_buf_info, buf_info, 0, 1, D3D12_RESOURCE_STATE_COPY_SOURCE);
	}

	uint32_t block_w = 0, block_h = 0;
	get_compressed_image_format_block_dimensions(tex_info->format, block_w, block_h);

	for (uint32_t i = 0; i < p_regions.size(); i++) {
		DEV_ASSERT((p_regions[i].buffer_offset & (D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT - 1)) == 0 && "Buffer offset must be aligned to 512 bytes. See API_TRAIT_TEXTURE_TRANSFER_ALIGNMENT.");
		DEV_ASSERT((p_regions[i].row_pitch & (D3D12_TEXTURE_DATA_PITCH_ALIGNMENT - 1)) == 0 && "Row pitch must be aligned to 256 bytes. See API_TRAIT_TEXTURE_DATA_ROW_PITCH_STEP.");

		D3D12_PLACED_SUBRESOURCE_FOOTPRINT src_footprint = {};
		src_footprint.Offset = p_regions[i].buffer_offset;
		src_footprint.Footprint = CD3DX12_SUBRESOURCE_FOOTPRINT(
				RD_TO_D3D12_FORMAT[tex_info->format].family,
				STEPIFY(p_regions[i].texture_region_size.x, block_w),
				STEPIFY(p_regions[i].texture_region_size.y, block_h),
				p_regions[i].texture_region_size.z,
				p_regions[i].row_pitch);

		CD3DX12_TEXTURE_COPY_LOCATION copy_src(buf_info->resource, src_footprint);

		UINT dst_subresource = D3D12CalcSubresource(
				p_regions[i].texture_subresource.mipmap,
				p_regions[i].texture_subresource.layer,
				_compute_plane_slice(tex_info->format, p_regions[i].texture_subresource.aspect),
				tex_info->desc.MipLevels,
				tex_info->desc.ArraySize());

		if (!barrier_capabilities.enhanced_barriers_supported && !_texture_copy_promotes_implicitly(cmd_buf_info, tex_info, dst_subresource)) {
			_resource_transition_batch(cmd_buf_info, tex_info, dst_subresource, 1, D3D12_RESOURCE_STATE_COPY_DEST);
			_resource_transitions_flush(cmd_buf_info);
		}

		CD3DX12_TEXTURE_COPY_LOCATION copy_dst(tex_info->resource, dst_subresource);

		if (_copy_needs_whole_subresource(tex_info->desc)) {
			const BufferTextureCopyRegion &region = p_regions[i];
			ERR_CONTINUE_MSG(!_copy_box_is_whole_subresource(tex_info->desc, region.texture_subresource.mipmap, region.texture_offset.x, region.texture_offset.y, region.texture_offset.z, region.texture_region_size.x, region.texture_region_size.y, region.texture_region_size.z),
					"D3D12: a depth-stencil or multisampled texture can only be uploaded whole, subresource by subresource.");
		}
		cmd_buf_info->cmd_list->CopyTextureRegion(
				&copy_dst,
				p_regions[i].texture_offset.x,
				p_regions[i].texture_offset.y,
				p_regions[i].texture_offset.z,
				&copy_src,
				nullptr);
	}
}

void RenderingDeviceDriverD3D12::command_copy_texture_to_buffer(CommandBufferID p_cmd_buffer, TextureID p_src_texture, TextureLayout p_src_texture_layout, BufferID p_buf_locfer, VectorView<BufferTextureCopyRegion> p_regions) {
	CommandBufferInfo *cmd_buf_info = (CommandBufferInfo *)p_cmd_buffer.id;
	TextureInfo *tex_info = (TextureInfo *)p_src_texture.id;
	BufferInfo *buf_info = (BufferInfo *)p_buf_locfer.id;

	if (!barrier_capabilities.enhanced_barriers_supported) {
		_resource_transition_batch(cmd_buf_info, buf_info, 0, 1, D3D12_RESOURCE_STATE_COPY_DEST);
	}

	uint32_t block_w = 0, block_h = 0;
	get_compressed_image_format_block_dimensions(tex_info->format, block_w, block_h);

	for (uint32_t i = 0; i < p_regions.size(); i++) {
		DEV_ASSERT((p_regions[i].buffer_offset & (D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT - 1)) == 0 && "Buffer offset must be aligned to 512 bytes. See API_TRAIT_TEXTURE_TRANSFER_ALIGNMENT.");
		DEV_ASSERT((p_regions[i].row_pitch & (D3D12_TEXTURE_DATA_PITCH_ALIGNMENT - 1)) == 0 && "Row pitch must be aligned to 256 bytes. See API_TRAIT_TEXTURE_DATA_ROW_PITCH_STEP.");

		UINT src_subresource = D3D12CalcSubresource(
				p_regions[i].texture_subresource.mipmap,
				p_regions[i].texture_subresource.layer,
				_compute_plane_slice(tex_info->format, p_regions[i].texture_subresource.aspect),
				tex_info->desc.MipLevels,
				tex_info->desc.ArraySize());

		if (!barrier_capabilities.enhanced_barriers_supported && !_texture_copy_promotes_implicitly(cmd_buf_info, tex_info, src_subresource)) {
			_resource_transition_batch(cmd_buf_info, tex_info, src_subresource, 1, D3D12_RESOURCE_STATE_COPY_SOURCE);
			_resource_transitions_flush(cmd_buf_info);
		}

		CD3DX12_TEXTURE_COPY_LOCATION copy_src(tex_info->resource, src_subresource);

		CD3DX12_BOX src_box(
				p_regions[i].texture_offset.x,
				p_regions[i].texture_offset.y,
				p_regions[i].texture_offset.z,
				p_regions[i].texture_offset.x + STEPIFY(p_regions[i].texture_region_size.x, block_w),
				p_regions[i].texture_offset.y + STEPIFY(p_regions[i].texture_region_size.y, block_h),
				p_regions[i].texture_offset.z + p_regions[i].texture_region_size.z);

		// Compared with the copied mip level's size, not the base level's: a whole mip > 0 also gets no box.
		const BufferTextureCopyRegion &region = p_regions[i];
		const bool full_box = _copy_box_is_whole_subresource(tex_info->desc, region.texture_subresource.mipmap, src_box.left, src_box.top, src_box.front, src_box.right - src_box.left, src_box.bottom - src_box.top, src_box.back - src_box.front);
		ERR_CONTINUE_MSG(!full_box && _copy_needs_whole_subresource(tex_info->desc), "D3D12: a depth-stencil or multisampled texture can only be read back whole, subresource by subresource.");

		D3D12_PLACED_SUBRESOURCE_FOOTPRINT dst_footprint = {};
		dst_footprint.Offset = p_regions[i].buffer_offset;
		dst_footprint.Footprint.Format = RD_TO_D3D12_FORMAT[tex_info->format].family;
		dst_footprint.Footprint.Width = STEPIFY(p_regions[i].texture_region_size.x, block_w);
		dst_footprint.Footprint.Height = STEPIFY(p_regions[i].texture_region_size.y, block_h);
		dst_footprint.Footprint.Depth = p_regions[i].texture_region_size.z;
		dst_footprint.Footprint.RowPitch = p_regions[i].row_pitch;

		CD3DX12_TEXTURE_COPY_LOCATION copy_dst(buf_info->resource, dst_footprint);

		cmd_buf_info->cmd_list->CopyTextureRegion(
				&copy_dst,
				0,
				0,
				0,
				&copy_src,
				full_box ? nullptr : &src_box);
	}
}

/******************/
/**** PIPELINE ****/
/******************/

void RenderingDeviceDriverD3D12::pipeline_free(PipelineID p_pipeline) {
	PipelineInfo *pipeline_info = (PipelineInfo *)(p_pipeline.id);
	memdelete(pipeline_info);
}

// ----- BINDING -----

void RenderingDeviceDriverD3D12::command_bind_push_constants(CommandBufferID p_cmd_buffer, ShaderID p_shader, uint32_t p_dst_first_index, VectorView<uint32_t> p_data) {
	const CommandBufferInfo *cmd_buf_info = (const CommandBufferInfo *)p_cmd_buffer.id;
	const ShaderInfo *shader_info_in = (const ShaderInfo *)p_shader.id;
	if (!shader_info_in->dxil_push_constant_size) {
		return;
	}
	if (shader_info_in->pipeline_type == PIPELINE_TYPE_COMPUTE) {
		cmd_buf_info->cmd_list->SetComputeRoot32BitConstants(0, p_data.size(), p_data.ptr(), p_dst_first_index);
	} else if (shader_info_in->pipeline_type == PIPELINE_TYPE_RASTERIZATION) {
		cmd_buf_info->cmd_list->SetGraphicsRoot32BitConstants(0, p_data.size(), p_data.ptr(), p_dst_first_index);
	} else if (shader_info_in->pipeline_type == PIPELINE_TYPE_RAYTRACING) {
		ERR_FAIL_MSG("Ray tracing is not currently supported by the D3D12 driver.");
	} else {
		ERR_FAIL_MSG("This pipeline type is not currently supported by the D3D12 driver.");
	}
}

// ----- CACHE -----

bool RenderingDeviceDriverD3D12::pipeline_cache_create(const Vector<uint8_t> &p_data) {
	return false;
}

void RenderingDeviceDriverD3D12::pipeline_cache_free() {
	ERR_FAIL_MSG("Not implemented.");
}

size_t RenderingDeviceDriverD3D12::pipeline_cache_query_size() {
	ERR_FAIL_V_MSG(0, "Not implemented.");
}

Vector<uint8_t> RenderingDeviceDriverD3D12::pipeline_cache_serialize() {
	ERR_FAIL_V_MSG(Vector<uint8_t>(), "Not implemented.");
}

/*******************/
/**** RENDERING ****/
/*******************/

// ----- SUBPASS -----

RDD::RenderPassID RenderingDeviceDriverD3D12::render_pass_create(VectorView<Attachment> p_attachments, VectorView<Subpass> p_subpasses, VectorView<SubpassDependency> p_subpass_dependencies, uint32_t p_view_count, AttachmentReference p_fragment_density_map_attachment) {
	ERR_FAIL_COND_V_MSG(p_fragment_density_map_attachment.attachment != AttachmentReference::UNUSED, RenderPassID(), "Fragment density maps are not supported in D3D12.");

	// Pre-bookkeep.
	RenderPassInfo *pass_info = VersatileResource::allocate<RenderPassInfo>(resources_allocator);

	pass_info->attachments.resize(p_attachments.size());
	for (uint32_t i = 0; i < p_attachments.size(); i++) {
		pass_info->attachments[i] = p_attachments[i];
	}

	pass_info->subpasses.resize(p_subpasses.size());
	for (uint32_t i = 0; i < p_subpasses.size(); i++) {
		pass_info->subpasses[i] = p_subpasses[i];
	}

	pass_info->view_count = p_view_count;

	DXGI_FORMAT *formats = ALLOCA_ARRAY(DXGI_FORMAT, p_attachments.size());
	for (uint32_t i = 0; i < p_attachments.size(); i++) {
		const D3D12Format &format = RD_TO_D3D12_FORMAT[p_attachments[i].format];
		if (format.dsv_format != DXGI_FORMAT_UNKNOWN) {
			formats[i] = format.dsv_format;
		} else {
			formats[i] = format.general_format;
		}
	}
	pass_info->max_supported_sample_count = _find_max_common_supported_sample_count(VectorView(formats, p_attachments.size()));

	return RenderPassID(pass_info);
}

void RenderingDeviceDriverD3D12::render_pass_free(RenderPassID p_render_pass) {
	RenderPassInfo *pass_info = (RenderPassInfo *)p_render_pass.id;
	VersatileResource::free(resources_allocator, pass_info);
}

// ----- COMMANDS -----

void RenderingDeviceDriverD3D12::command_begin_render_pass(CommandBufferID p_cmd_buffer, RenderPassID p_render_pass, FramebufferID p_framebuffer, CommandBufferType p_cmd_buffer_type, const Rect2i &p_rect, VectorView<RenderPassClearValue> p_attachment_clears) {
	CommandBufferInfo *cmd_buf_info = (CommandBufferInfo *)p_cmd_buffer.id;
	const RenderPassInfo *pass_info = (const RenderPassInfo *)p_render_pass.id;
	const FramebufferInfo *fb_info = (const FramebufferInfo *)p_framebuffer.id;

	DEV_ASSERT(cmd_buf_info->render_pass_state.current_subpass == UINT32_MAX);

	auto _transition_subresources = [&](TextureInfo *p_texture_info, D3D12_RESOURCE_STATES p_states) {
		uint32_t planes = 1;
		if ((p_texture_info->desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)) {
			planes = format_get_plane_count(p_texture_info->format);
		}
		for (uint32_t i = 0; i < p_texture_info->layers; i++) {
			for (uint32_t j = 0; j < p_texture_info->mipmaps; j++) {
				uint32_t subresource = D3D12CalcSubresource(
						p_texture_info->base_mip + j,
						p_texture_info->base_layer + i,
						0,
						p_texture_info->desc.MipLevels,
						p_texture_info->desc.ArraySize());

				_resource_transition_batch(cmd_buf_info, p_texture_info, subresource, planes, p_states);
			}
		}
	};

	if (fb_info->is_screen || !barrier_capabilities.enhanced_barriers_supported) {
		// Screen framebuffers must perform this transition even if enhanced barriers are supported.
		for (uint32_t i = 0; i < fb_info->attachments.size(); i++) {
			TextureInfo *tex_info = (TextureInfo *)fb_info->attachments[i].id;
			if (fb_info->attachments[i] == fb_info->vrs_attachment) {
				continue; // Transitioned below.
			}
			if ((tex_info->desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET)) {
				_transition_subresources(tex_info, D3D12_RESOURCE_STATE_RENDER_TARGET);
			} else if ((tex_info->desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)) {
				_transition_subresources(tex_info, D3D12_RESOURCE_STATE_DEPTH_WRITE);
			} else {
				DEV_ASSERT(false);
			}
		}
		if (fb_info->vrs_attachment) {
			TextureInfo *tex_info = (TextureInfo *)fb_info->vrs_attachment.id;
			_transition_subresources(tex_info, D3D12_RESOURCE_STATE_SHADING_RATE_SOURCE);
		}

		_resource_transitions_flush(cmd_buf_info);
	}

	cmd_buf_info->render_pass_state.region_rect = CD3DX12_RECT(
			p_rect.position.x,
			p_rect.position.y,
			p_rect.position.x + p_rect.size.x,
			p_rect.position.y + p_rect.size.y);
	cmd_buf_info->render_pass_state.region_is_all = (cmd_buf_info->render_pass_state.region_rect.left == 0 &&
			cmd_buf_info->render_pass_state.region_rect.top == 0 &&
			cmd_buf_info->render_pass_state.region_rect.right == fb_info->size.x &&
			cmd_buf_info->render_pass_state.region_rect.bottom == fb_info->size.y);

	cmd_buf_info->render_pass_state.attachment_layouts.resize(pass_info->attachments.size());

	for (uint32_t i = 0; i < pass_info->attachments.size(); i++) {
		const Attachment &attachment = pass_info->attachments[i];

		for (RenderPassState::AttachmentLayout::AspectLayout &aspect_layout : cmd_buf_info->render_pass_state.attachment_layouts[i].aspect_layouts) {
			aspect_layout.cur_layout = attachment.initial_layout;
			aspect_layout.expected_layout = attachment.initial_layout;
		}

		if (attachment.load_op == ATTACHMENT_LOAD_OP_DONT_CARE) {
			const TextureInfo *tex_info = (const TextureInfo *)fb_info->attachments[i].id;
			_discard_texture_subresources(tex_info, cmd_buf_info);
		}
	}

	if (fb_info->vrs_attachment && fsr_capabilities.attachment_supported) {
		static const D3D12_SHADING_RATE_COMBINER COMBINERS[D3D12_RS_SET_SHADING_RATE_COMBINER_COUNT] = {
			D3D12_SHADING_RATE_COMBINER_PASSTHROUGH,
			D3D12_SHADING_RATE_COMBINER_OVERRIDE,
		};
		cmd_buf_info->cmd_list_5->RSSetShadingRate(D3D12_SHADING_RATE_1X1, COMBINERS);
		// The OVERRIDE combiner takes the rate from the image: without it bound every pixel stays 1x1.
		cmd_buf_info->cmd_list_5->RSSetShadingRateImage(((const TextureInfo *)fb_info->vrs_attachment.id)->resource);
	}

	cmd_buf_info->render_pass_state.current_subpass = UINT32_MAX;
	cmd_buf_info->render_pass_state.fb_info = fb_info;
	cmd_buf_info->render_pass_state.pass_info = pass_info;
	command_next_render_subpass(p_cmd_buffer, p_cmd_buffer_type);

	AttachmentClear *clears = ALLOCA_ARRAY(AttachmentClear, pass_info->attachments.size());
	uint32_t num_clears = 0;

	for (uint32_t i = 0; i < pass_info->attachments.size(); i++) {
		TextureInfo *tex_info = (TextureInfo *)fb_info->attachments[i].id;
		if (!tex_info) {
			continue;
		}

		AttachmentClear clear;
		if ((tex_info->desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET)) {
			if (pass_info->attachments[i].load_op == ATTACHMENT_LOAD_OP_CLEAR) {
				clear.aspect.set_flag(TEXTURE_ASPECT_COLOR_BIT);
				clear.color_attachment = i;
			}
		} else if ((tex_info->desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)) {
			if (pass_info->attachments[i].load_op == ATTACHMENT_LOAD_OP_CLEAR) {
				clear.aspect.set_flag(TEXTURE_ASPECT_DEPTH_BIT);
			}
			if (pass_info->attachments[i].stencil_load_op == ATTACHMENT_LOAD_OP_CLEAR) {
				clear.aspect.set_flag(TEXTURE_ASPECT_STENCIL_BIT);
			}
		}
		if (!clear.aspect.is_empty()) {
			clear.value = p_attachment_clears[i];
			clears[num_clears] = clear;
			num_clears++;
		}
	}

	if (num_clears) {
		command_render_clear_attachments(p_cmd_buffer, VectorView(clears, num_clears), VectorView(p_rect));
	}
}

// Subpass dependencies cannot be specified by the end user, and by default they are very aggressive.
// We can be more lenient by just looking at the texture layout and specifying appropriate access and stage bits.

// We specify full barrier for layouts we don't expect to see as fallback.
static const BitField<RDD::BarrierAccessBits> RD_RENDER_PASS_LAYOUT_TO_ACCESS_BITS[RDD::TEXTURE_LAYOUT_MAX] = {
	RDD::BARRIER_ACCESS_MEMORY_READ_BIT | RDD::BARRIER_ACCESS_MEMORY_WRITE_BIT, // TEXTURE_LAYOUT_UNDEFINED
	RDD::BARRIER_ACCESS_MEMORY_READ_BIT | RDD::BARRIER_ACCESS_MEMORY_WRITE_BIT, // TEXTURE_LAYOUT_GENERAL
	RDD::BARRIER_ACCESS_MEMORY_READ_BIT | RDD::BARRIER_ACCESS_MEMORY_WRITE_BIT, // TEXTURE_LAYOUT_STORAGE_OPTIMAL
	RDD::BARRIER_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, // TEXTURE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL
	RDD::BARRIER_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT, // TEXTURE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL
	RDD::BARRIER_ACCESS_MEMORY_READ_BIT | RDD::BARRIER_ACCESS_MEMORY_WRITE_BIT, // TEXTURE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL
	RDD::BARRIER_ACCESS_SHADER_READ_BIT, // TEXTURE_LAYOUT_SHADER_READ_ONLY_OPTIMAL
	RDD::BARRIER_ACCESS_MEMORY_READ_BIT | RDD::BARRIER_ACCESS_MEMORY_WRITE_BIT, // TEXTURE_LAYOUT_COPY_SRC_OPTIMAL
	RDD::BARRIER_ACCESS_MEMORY_READ_BIT | RDD::BARRIER_ACCESS_MEMORY_WRITE_BIT, // TEXTURE_LAYOUT_COPY_DST_OPTIMAL
	RDD::BARRIER_ACCESS_RESOLVE_READ_BIT, // TEXTURE_LAYOUT_RESOLVE_SRC_OPTIMAL
	RDD::BARRIER_ACCESS_RESOLVE_WRITE_BIT, // TEXTURE_LAYOUT_RESOLVE_DST_OPTIMAL
	RDD::BARRIER_ACCESS_MEMORY_READ_BIT | RDD::BARRIER_ACCESS_MEMORY_WRITE_BIT, // TEXTURE_LAYOUT_FRAGMENT_SHADING_RATE_ATTACHMENT_OPTIMAL
	RDD::BARRIER_ACCESS_MEMORY_READ_BIT | RDD::BARRIER_ACCESS_MEMORY_WRITE_BIT // TEXTURE_LAYOUT_FRAGMENT_DENSITY_MAP_ATTACHMENT_OPTIMAL
};

// We specify all commands for layouts we don't expect to see as fallback.
static const BitField<RDD::PipelineStageBits> RD_RENDER_PASS_LAYOUT_TO_STAGE_BITS[RDD::TEXTURE_LAYOUT_MAX] = {
	RDD::PIPELINE_STAGE_ALL_COMMANDS_BIT, // TEXTURE_LAYOUT_UNDEFINED
	RDD::PIPELINE_STAGE_ALL_COMMANDS_BIT, // TEXTURE_LAYOUT_GENERAL
	RDD::PIPELINE_STAGE_ALL_COMMANDS_BIT, // TEXTURE_LAYOUT_STORAGE_OPTIMAL
	RDD::PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, // TEXTURE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL
	RDD::PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | RDD::PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT, // TEXTURE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL
	RDD::PIPELINE_STAGE_ALL_COMMANDS_BIT, // TEXTURE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL
	RDD::PIPELINE_STAGE_FRAGMENT_SHADER_BIT, // TEXTURE_LAYOUT_SHADER_READ_ONLY_OPTIMAL
	RDD::PIPELINE_STAGE_ALL_COMMANDS_BIT, // TEXTURE_LAYOUT_COPY_SRC_OPTIMAL
	RDD::PIPELINE_STAGE_ALL_COMMANDS_BIT, // TEXTURE_LAYOUT_COPY_DST_OPTIMAL
	RDD::PIPELINE_STAGE_RESOLVE_BIT, // TEXTURE_LAYOUT_RESOLVE_SRC_OPTIMAL
	RDD::PIPELINE_STAGE_RESOLVE_BIT, // TEXTURE_LAYOUT_RESOLVE_DST_OPTIMAL
	RDD::PIPELINE_STAGE_ALL_COMMANDS_BIT, // TEXTURE_LAYOUT_FRAGMENT_SHADING_RATE_ATTACHMENT_OPTIMAL
	RDD::PIPELINE_STAGE_ALL_COMMANDS_BIT // TEXTURE_LAYOUT_FRAGMENT_DENSITY_MAP_ATTACHMENT_OPTIMAL
};

void RenderingDeviceDriverD3D12::_render_pass_enhanced_barriers_flush(CommandBufferID p_cmd_buffer) {
	if (!barrier_capabilities.enhanced_barriers_supported) {
		return;
	}

	BitField<PipelineStageBits> src_stages = {};
	BitField<PipelineStageBits> dst_stages = {};

	thread_local LocalVector<TextureBarrier> texture_barriers;
	texture_barriers.clear();

	CommandBufferInfo *cmd_buf_info = (CommandBufferInfo *)p_cmd_buffer.id;

	for (uint32_t i = 0; i < cmd_buf_info->render_pass_state.attachment_layouts.size(); i++) {
		RenderPassState::AttachmentLayout &attachment_layout = cmd_buf_info->render_pass_state.attachment_layouts[i];
		TextureID tex = cmd_buf_info->render_pass_state.fb_info->attachments[i];
		TextureInfo *tex_info = (TextureInfo *)tex.id;

		for (uint32_t j = 0; j < TEXTURE_ASPECT_MAX; j++) {
			RenderPassState::AttachmentLayout::AspectLayout &aspect_layout = attachment_layout.aspect_layouts[j];

			if (aspect_layout.cur_layout != aspect_layout.expected_layout) {
				src_stages = src_stages | RD_RENDER_PASS_LAYOUT_TO_STAGE_BITS[aspect_layout.cur_layout];
				dst_stages = dst_stages | RD_RENDER_PASS_LAYOUT_TO_STAGE_BITS[aspect_layout.expected_layout];

				TextureBarrier texture_barrier;
				texture_barrier.texture = tex;
				texture_barrier.src_access = RD_RENDER_PASS_LAYOUT_TO_ACCESS_BITS[aspect_layout.cur_layout];
				texture_barrier.dst_access = RD_RENDER_PASS_LAYOUT_TO_ACCESS_BITS[aspect_layout.expected_layout];
				texture_barrier.prev_layout = aspect_layout.cur_layout;
				texture_barrier.next_layout = aspect_layout.expected_layout;
				texture_barrier.subresources.aspect = (TextureAspectBits)(1 << j);
				texture_barrier.subresources.base_mipmap = tex_info->base_mip;
				texture_barrier.subresources.mipmap_count = tex_info->mipmaps;
				texture_barrier.subresources.base_layer = tex_info->base_layer;
				texture_barrier.subresources.layer_count = tex_info->layers;
				texture_barriers.push_back(texture_barrier);

				aspect_layout.cur_layout = aspect_layout.expected_layout;
			}
		}
	}

	if (!texture_barriers.is_empty()) {
		command_pipeline_barrier(p_cmd_buffer, src_stages, dst_stages, VectorView<MemoryAccessBarrier>(), VectorView<BufferBarrier>(), texture_barriers, VectorView<AccelerationStructureBarrier>());
	}
}

void RenderingDeviceDriverD3D12::_end_render_pass(CommandBufferID p_cmd_buffer) {
	CommandBufferInfo *cmd_buf_info = (CommandBufferInfo *)p_cmd_buffer.id;

	DEV_ASSERT(cmd_buf_info->render_pass_state.current_subpass != UINT32_MAX);

	const FramebufferInfo *fb_info = cmd_buf_info->render_pass_state.fb_info;
	const RenderPassInfo *pass_info = cmd_buf_info->render_pass_state.pass_info;
	const Subpass &subpass = pass_info->subpasses[cmd_buf_info->render_pass_state.current_subpass];

	if (fb_info->is_screen) {
		// Screen framebuffers must transition back to present state when the render pass is finished.
		for (uint32_t i = 0; i < fb_info->attachments.size(); i++) {
			TextureInfo *src_tex_info = (TextureInfo *)(fb_info->attachments[i].id);
			uint32_t src_subresource = D3D12CalcSubresource(src_tex_info->base_mip, src_tex_info->base_layer, 0, src_tex_info->desc.MipLevels, src_tex_info->desc.ArraySize());
			_resource_transition_batch(cmd_buf_info, src_tex_info, src_subresource, 1, D3D12_RESOURCE_STATE_PRESENT);
		}
	}

	struct Resolve {
		ID3D12Resource *src_res = nullptr;
		uint32_t src_subres = 0;
		ID3D12Resource *dst_res = nullptr;
		uint32_t dst_subres = 0;
		DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
	};

	thread_local LocalVector<Resolve> resolves;
	resolves.clear();

	for (uint32_t i = 0; i < subpass.resolve_references.size(); i++) {
		uint32_t color_index = subpass.color_references[i].attachment;
		uint32_t resolve_index = subpass.resolve_references[i].attachment;
		DEV_ASSERT((color_index == AttachmentReference::UNUSED) == (resolve_index == AttachmentReference::UNUSED));
		if (color_index == AttachmentReference::UNUSED || !fb_info->attachments[color_index]) {
			continue;
		}

		TextureInfo *src_tex_info = (TextureInfo *)fb_info->attachments[color_index].id;
		TextureInfo *dst_tex_info = (TextureInfo *)fb_info->attachments[resolve_index].id;

		DEV_ASSERT(src_tex_info->mipmaps == dst_tex_info->mipmaps && src_tex_info->layers == dst_tex_info->layers);

		for (uint32_t mip = 0; mip < src_tex_info->mipmaps; mip++) {
			for (uint32_t layer = 0; layer < src_tex_info->layers; layer++) {
				uint32_t src_subresource = D3D12CalcSubresource(src_tex_info->base_mip + mip, src_tex_info->base_layer + layer, 0, src_tex_info->desc.MipLevels, src_tex_info->desc.ArraySize());

				if (barrier_capabilities.enhanced_barriers_supported) {
					cmd_buf_info->render_pass_state.attachment_layouts[color_index].aspect_layouts[TEXTURE_ASPECT_COLOR].expected_layout = TEXTURE_LAYOUT_RESOLVE_SRC_OPTIMAL;
				} else {
					_resource_transition_batch(cmd_buf_info, src_tex_info, src_subresource, 1, D3D12_RESOURCE_STATE_RESOLVE_SOURCE);
				}

				uint32_t dst_subresource = D3D12CalcSubresource(dst_tex_info->base_mip + mip, dst_tex_info->base_layer + layer, 0, dst_tex_info->desc.MipLevels, dst_tex_info->desc.ArraySize());

				if (barrier_capabilities.enhanced_barriers_supported) {
					// This should have already been done when beginning the subpass.
					DEV_ASSERT(cmd_buf_info->render_pass_state.attachment_layouts[resolve_index].aspect_layouts[TEXTURE_ASPECT_COLOR].expected_layout == TEXTURE_LAYOUT_RESOLVE_DST_OPTIMAL);
				} else {
					_resource_transition_batch(cmd_buf_info, dst_tex_info, dst_subresource, 1, D3D12_RESOURCE_STATE_RESOLVE_DEST);
				}

				Resolve resolve = {};
				resolve.src_res = src_tex_info->resource;
				resolve.src_subres = src_subresource;
				resolve.dst_res = dst_tex_info->resource;
				resolve.dst_subres = dst_subresource;
				resolve.format = RD_TO_D3D12_FORMAT[src_tex_info->format].general_format;
				resolves.push_back(resolve);
			}
		}
	}

	_resource_transitions_flush(cmd_buf_info);

	// There can be enhanced barriers to flush only when we need to resolve textures.
	if (!resolves.is_empty()) {
		_render_pass_enhanced_barriers_flush(p_cmd_buffer);
	}

	for (const Resolve &resolve : resolves) {
		cmd_buf_info->cmd_list->ResolveSubresource(resolve.dst_res, resolve.dst_subres, resolve.src_res, resolve.src_subres, resolve.format);
	}
}

void RenderingDeviceDriverD3D12::command_end_render_pass(CommandBufferID p_cmd_buffer) {
	_end_render_pass(p_cmd_buffer);

	CommandBufferInfo *cmd_buf_info = (CommandBufferInfo *)p_cmd_buffer.id;
	DEV_ASSERT(cmd_buf_info->render_pass_state.current_subpass != UINT32_MAX);

	const FramebufferInfo *fb_info = cmd_buf_info->render_pass_state.fb_info;
	const RenderPassInfo *pass_info = cmd_buf_info->render_pass_state.pass_info;

	if (fb_info->vrs_attachment && fsr_capabilities.attachment_supported) {
		cmd_buf_info->cmd_list_5->RSSetShadingRateImage(nullptr);
	}

	auto _transition_subresources = [&](TextureInfo *p_texture_info, D3D12_RESOURCE_STATES p_states) {
		uint32_t planes = 1;
		if ((p_texture_info->desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)) {
			planes = format_get_plane_count(p_texture_info->format);
		}
		for (uint32_t i = 0; i < p_texture_info->layers; i++) {
			for (uint32_t j = 0; j < p_texture_info->mipmaps; j++) {
				uint32_t subresource = D3D12CalcSubresource(
						p_texture_info->base_mip + j,
						p_texture_info->base_layer + i,
						0,
						p_texture_info->desc.MipLevels,
						p_texture_info->desc.ArraySize());

				_resource_transition_batch(cmd_buf_info, p_texture_info, subresource, planes, p_states);
			}
		}
	};

	if (!barrier_capabilities.enhanced_barriers_supported) {
		for (uint32_t i = 0; i < pass_info->attachments.size(); i++) {
			if (pass_info->attachments[i].store_op == ATTACHMENT_STORE_OP_DONT_CARE && fb_info->attachments[i] != fb_info->vrs_attachment) {
				TextureInfo *tex_info = (TextureInfo *)fb_info->attachments[i].id;
				if ((tex_info->desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET)) {
					_transition_subresources(tex_info, D3D12_RESOURCE_STATE_RENDER_TARGET);
				} else if ((tex_info->desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)) {
					_transition_subresources(tex_info, D3D12_RESOURCE_STATE_DEPTH_WRITE);
				} else {
					DEV_ASSERT(false);
				}
			}
		}

		_resource_transitions_flush(cmd_buf_info);
	}

	for (uint32_t i = 0; i < pass_info->attachments.size(); i++) {
		const Attachment &attachment = pass_info->attachments[i];

		for (RenderPassState::AttachmentLayout::AspectLayout &aspect_layout : cmd_buf_info->render_pass_state.attachment_layouts[i].aspect_layouts) {
			aspect_layout.expected_layout = attachment.final_layout;
		}
	}

	_render_pass_enhanced_barriers_flush(p_cmd_buffer);

	for (uint32_t i = 0; i < pass_info->attachments.size(); i++) {
		// The shading rate image is only read by the pass (RD gives it DONT_CARE as its store op): discarding it would lose
		// the rates kept from frame to frame.
		if (pass_info->attachments[i].store_op == ATTACHMENT_STORE_OP_DONT_CARE && fb_info->attachments[i] != fb_info->vrs_attachment) {
			const TextureInfo *tex_info = (const TextureInfo *)fb_info->attachments[i].id;
			_discard_texture_subresources(tex_info, cmd_buf_info);
		}
	}

	cmd_buf_info->render_pass_state.current_subpass = UINT32_MAX;
}

void RenderingDeviceDriverD3D12::command_suspend_render_pass(CommandBufferID p_cmd_buffer) {
	CommandBufferInfo *cmd_buf_info = (CommandBufferInfo *)p_cmd_buffer.id;
	DEV_ASSERT(cmd_buf_info->render_pass_state.current_subpass != UINT32_MAX);

	const FramebufferInfo *fb_info = cmd_buf_info->render_pass_state.fb_info;
	if (fb_info->vrs_attachment && fsr_capabilities.attachment_supported) {
		cmd_buf_info->cmd_list_5->RSSetShadingRateImage(nullptr);
	}

	// The attachments stay in the subpass layouts for the command buffer that resumes the pass.
	cmd_buf_info->render_pass_state.current_subpass = UINT32_MAX;
}

void RenderingDeviceDriverD3D12::command_resume_render_pass(CommandBufferID p_cmd_buffer, RenderPassID p_render_pass, FramebufferID p_framebuffer, const Rect2i &p_rect) {
	CommandBufferInfo *cmd_buf_info = (CommandBufferInfo *)p_cmd_buffer.id;
	const RenderPassInfo *pass_info = (const RenderPassInfo *)p_render_pass.id;
	const FramebufferInfo *fb_info = (const FramebufferInfo *)p_framebuffer.id;

	DEV_ASSERT(cmd_buf_info->render_pass_state.current_subpass == UINT32_MAX);
	DEV_ASSERT(!fb_info->is_screen && "Screen framebuffers transition on the CPU-tracked path and can't be resumed.");

	cmd_buf_info->render_pass_state.region_rect = CD3DX12_RECT(
			p_rect.position.x,
			p_rect.position.y,
			p_rect.position.x + p_rect.size.x,
			p_rect.position.y + p_rect.size.y);
	cmd_buf_info->render_pass_state.region_is_all = (cmd_buf_info->render_pass_state.region_rect.left == 0 &&
			cmd_buf_info->render_pass_state.region_rect.top == 0 &&
			cmd_buf_info->render_pass_state.region_rect.right == fb_info->size.x &&
			cmd_buf_info->render_pass_state.region_rect.bottom == fb_info->size.y);

	cmd_buf_info->render_pass_state.attachment_layouts.resize(pass_info->attachments.size());
	for (uint32_t i = 0; i < pass_info->attachments.size(); i++) {
		for (RenderPassState::AttachmentLayout::AspectLayout &aspect_layout : cmd_buf_info->render_pass_state.attachment_layouts[i].aspect_layouts) {
			aspect_layout.cur_layout = pass_info->attachments[i].initial_layout;
			aspect_layout.expected_layout = pass_info->attachments[i].initial_layout;
		}
	}

	if (fb_info->vrs_attachment && fsr_capabilities.attachment_supported) {
		static const D3D12_SHADING_RATE_COMBINER COMBINERS[D3D12_RS_SET_SHADING_RATE_COMBINER_COUNT] = {
			D3D12_SHADING_RATE_COMBINER_PASSTHROUGH,
			D3D12_SHADING_RATE_COMBINER_OVERRIDE,
		};
		cmd_buf_info->cmd_list_5->RSSetShadingRate(D3D12_SHADING_RATE_1X1, COMBINERS);
		// The OVERRIDE combiner takes the rate from the image: without it bound every pixel stays 1x1.
		cmd_buf_info->cmd_list_5->RSSetShadingRateImage(((const TextureInfo *)fb_info->vrs_attachment.id)->resource);
	}

	cmd_buf_info->render_pass_state.current_subpass = 0;
	cmd_buf_info->render_pass_state.fb_info = fb_info;
	cmd_buf_info->render_pass_state.pass_info = pass_info;
	_render_pass_begin_subpass(p_cmd_buffer, true);
}

void RenderingDeviceDriverD3D12::command_next_render_subpass(CommandBufferID p_cmd_buffer, CommandBufferType p_cmd_buffer_type) {
	CommandBufferInfo *cmd_buf_info = (CommandBufferInfo *)p_cmd_buffer.id;

	if (cmd_buf_info->render_pass_state.current_subpass == UINT32_MAX) {
		cmd_buf_info->render_pass_state.current_subpass = 0;
	} else {
		_end_render_pass(p_cmd_buffer);
		cmd_buf_info->render_pass_state.current_subpass++;
	}

	_render_pass_begin_subpass(p_cmd_buffer, false);
}

void RenderingDeviceDriverD3D12::_render_pass_begin_subpass(CommandBufferID p_cmd_buffer, bool p_resumed) {
	CommandBufferInfo *cmd_buf_info = (CommandBufferInfo *)p_cmd_buffer.id;
	const FramebufferInfo *fb_info = cmd_buf_info->render_pass_state.fb_info;
	const RenderPassInfo *pass_info = cmd_buf_info->render_pass_state.pass_info;
	const Subpass &subpass = pass_info->subpasses[cmd_buf_info->render_pass_state.current_subpass];

	for (uint32_t i = 0; i < subpass.input_references.size(); i++) {
		const AttachmentReference &input_reference = subpass.input_references[i];
		uint32_t attachment = input_reference.attachment;

		if (attachment != AttachmentReference::UNUSED) {
			RenderPassState::AttachmentLayout &attachment_layout = cmd_buf_info->render_pass_state.attachment_layouts[attachment];

			// Vulkan cares about aspect bits only for input attachments.
			for (uint32_t j = 0; j < TEXTURE_ASPECT_MAX; j++) {
				if (input_reference.aspect & (1 << j)) {
					attachment_layout.aspect_layouts[j].expected_layout = input_reference.layout;
				}
			}
		}
	}

	D3D12_CPU_DESCRIPTOR_HANDLE *rtv_handles = ALLOCA_ARRAY(D3D12_CPU_DESCRIPTOR_HANDLE, subpass.color_references.size());
	for (uint32_t i = 0; i < subpass.color_references.size(); i++) {
		const AttachmentReference &color_reference = subpass.color_references[i];
		uint32_t attachment = color_reference.attachment;
		if (attachment == AttachmentReference::UNUSED) {
			rtv_handles[i] = null_rtv_alloc.cpu_handle;
		} else {
			uint32_t rt_index = fb_info->attachments_handle_inds[attachment];
			rtv_handles[i] = get_cpu_handle(fb_info->rtv_alloc.cpu_handle, rt_index, rtv_descriptor_heap_pool.increment_size);

			cmd_buf_info->render_pass_state.attachment_layouts[attachment].aspect_layouts[TEXTURE_ASPECT_COLOR].expected_layout = color_reference.layout;
		}
	}

	D3D12_CPU_DESCRIPTOR_HANDLE dsv_handle = {};
	{
		if (subpass.depth_stencil_reference.attachment != AttachmentReference::UNUSED) {
			uint32_t ds_index = fb_info->attachments_handle_inds[subpass.depth_stencil_reference.attachment];
			dsv_handle = get_cpu_handle(fb_info->dsv_alloc.cpu_handle, ds_index, dsv_descriptor_heap_pool.increment_size);

			RenderPassState::AttachmentLayout &attachment_layout = cmd_buf_info->render_pass_state.attachment_layouts[subpass.depth_stencil_reference.attachment];
			attachment_layout.aspect_layouts[TEXTURE_ASPECT_DEPTH].expected_layout = subpass.depth_stencil_reference.layout;
			attachment_layout.aspect_layouts[TEXTURE_ASPECT_STENCIL].expected_layout = subpass.depth_stencil_reference.layout;
		}
	}

	for (uint32_t i = 0; i < subpass.resolve_references.size(); i++) {
		const AttachmentReference &resolve_reference = subpass.resolve_references[i];
		uint32_t attachment = resolve_reference.attachment;

		if (attachment != AttachmentReference::UNUSED) {
			// Vulkan expects the layout to be in color attachment layout, but D3D12 wants resolve destination.
			DEV_ASSERT(resolve_reference.layout == TEXTURE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
			cmd_buf_info->render_pass_state.attachment_layouts[attachment].aspect_layouts[TEXTURE_ASPECT_COLOR].expected_layout = TEXTURE_LAYOUT_RESOLVE_DST_OPTIMAL;
		}
	}

	if (p_resumed) {
		// The command buffer that suspended the pass already moved the attachments to these layouts.
		for (RenderPassState::AttachmentLayout &attachment_layout : cmd_buf_info->render_pass_state.attachment_layouts) {
			for (RenderPassState::AttachmentLayout::AspectLayout &aspect_layout : attachment_layout.aspect_layouts) {
				aspect_layout.cur_layout = aspect_layout.expected_layout;
			}
		}
	} else {
		_render_pass_enhanced_barriers_flush(p_cmd_buffer);
	}

	cmd_buf_info->cmd_list->OMSetRenderTargets(subpass.color_references.size(), rtv_handles, false, dsv_handle.ptr ? &dsv_handle : nullptr);
}

void RenderingDeviceDriverD3D12::command_render_set_viewport(CommandBufferID p_cmd_buffer, VectorView<Rect2i> p_viewports) {
	CommandBufferInfo *cmd_buf_info = (CommandBufferInfo *)p_cmd_buffer.id;

	D3D12_VIEWPORT *d3d12_viewports = ALLOCA_ARRAY(D3D12_VIEWPORT, p_viewports.size());
	for (uint32_t i = 0; i < p_viewports.size(); i++) {
		d3d12_viewports[i] = CD3DX12_VIEWPORT(
				p_viewports[i].position.x,
				p_viewports[i].position.y,
				p_viewports[i].size.x,
				p_viewports[i].size.y);
	}

	cmd_buf_info->cmd_list->RSSetViewports(p_viewports.size(), d3d12_viewports);
	if (p_viewports.size()) {
		cmd_buf_info->viewport_size = p_viewports[0].size;
	}
}

void RenderingDeviceDriverD3D12::command_render_set_scissor(CommandBufferID p_cmd_buffer, VectorView<Rect2i> p_scissors) {
	const CommandBufferInfo *cmd_buf_info = (const CommandBufferInfo *)p_cmd_buffer.id;

	D3D12_RECT *d3d12_scissors = ALLOCA_ARRAY(D3D12_RECT, p_scissors.size());
	for (uint32_t i = 0; i < p_scissors.size(); i++) {
		d3d12_scissors[i] = CD3DX12_RECT(
				p_scissors[i].position.x,
				p_scissors[i].position.y,
				p_scissors[i].position.x + p_scissors[i].size.x,
				p_scissors[i].position.y + p_scissors[i].size.y);
	}

	cmd_buf_info->cmd_list->RSSetScissorRects(p_scissors.size(), d3d12_scissors);
}

void RenderingDeviceDriverD3D12::command_render_clear_attachments(CommandBufferID p_cmd_buffer, VectorView<AttachmentClear> p_attachment_clears, VectorView<Rect2i> p_rects) {
	const CommandBufferInfo *cmd_buf_info = (const CommandBufferInfo *)p_cmd_buffer.id;

	DEV_ASSERT(cmd_buf_info->render_pass_state.current_subpass != UINT32_MAX);
	const FramebufferInfo *fb_info = cmd_buf_info->render_pass_state.fb_info;
	const RenderPassInfo *pass_info = cmd_buf_info->render_pass_state.pass_info;

	for (uint32_t i = 0; i < p_attachment_clears.size(); i++) {
		uint32_t attachment = UINT32_MAX;
		bool is_render_target = false;
		if (p_attachment_clears[i].aspect.has_flag(TEXTURE_ASPECT_COLOR_BIT)) {
			attachment = p_attachment_clears[i].color_attachment;
			is_render_target = true;
		} else {
			attachment = pass_info->subpasses[cmd_buf_info->render_pass_state.current_subpass].depth_stencil_reference.attachment;
		}

		for (uint32_t j = 0; j < p_rects.size(); j++) {
			D3D12_RECT rect = CD3DX12_RECT(
					p_rects[j].position.x,
					p_rects[j].position.y,
					p_rects[j].position.x + p_rects[j].size.x,
					p_rects[j].position.y + p_rects[j].size.y);
			const D3D12_RECT *rect_ptr = cmd_buf_info->render_pass_state.region_is_all ? nullptr : &rect;

			if (is_render_target) {
				uint32_t color_idx = fb_info->attachments_handle_inds[attachment];
				cmd_buf_info->cmd_list->ClearRenderTargetView(
						get_cpu_handle(fb_info->rtv_alloc.cpu_handle, color_idx, rtv_descriptor_heap_pool.increment_size),
						p_attachment_clears[i].value.color.as_float4_buffer(),
						rect_ptr ? 1 : 0,
						rect_ptr);
			} else {
				uint32_t depth_stencil_idx = fb_info->attachments_handle_inds[attachment];
				D3D12_CLEAR_FLAGS flags = {};
				if (p_attachment_clears[i].aspect.has_flag(TEXTURE_ASPECT_DEPTH_BIT)) {
					flags |= D3D12_CLEAR_FLAG_DEPTH;
				}
				if (p_attachment_clears[i].aspect.has_flag(TEXTURE_ASPECT_STENCIL_BIT)) {
					flags |= D3D12_CLEAR_FLAG_STENCIL;
				}
				cmd_buf_info->cmd_list->ClearDepthStencilView(
						get_cpu_handle(fb_info->dsv_alloc.cpu_handle, depth_stencil_idx, dsv_descriptor_heap_pool.increment_size),
						flags,
						p_attachment_clears[i].value.depth,
						p_attachment_clears[i].value.stencil,
						rect_ptr ? 1 : 0,
						rect_ptr);
			}
		}
	}
}

void RenderingDeviceDriverD3D12::command_bind_render_pipeline(CommandBufferID p_cmd_buffer, PipelineID p_pipeline) {
	_command_check_descriptor_sets(p_cmd_buffer);

	CommandBufferInfo *cmd_buf_info = (CommandBufferInfo *)p_cmd_buffer.id;

	const PipelineInfo *pipeline_info = (const PipelineInfo *)p_pipeline.id;
	const ShaderInfo *shader_info_in = pipeline_info->shader_info;
	const RenderPipelineInfo &render_info = pipeline_info->render_info;

	if (cmd_buf_info->graphics_pso != pipeline_info->pso.Get()) {
		cmd_buf_info->cmd_list->SetPipelineState(pipeline_info->pso.Get());

		cmd_buf_info->graphics_pso = pipeline_info->pso.Get();
		cmd_buf_info->compute_pso = nullptr;
		cmd_buf_info->raytracing_pso = nullptr;

		cmd_buf_info->nir_graphics_runtime_data_root_param_idx = shader_info_in->nir_runtime_data_root_param_idx;
		cmd_buf_info->nir_compute_runtime_data_root_param_idx = UINT32_MAX;
	}

	if (cmd_buf_info->graphics_root_signature_crc != shader_info_in->root_signature_crc) {
		// The heaps first: D3D12 requires them before a root signature that indexes them directly (bindless).
		_command_check_descriptor_sets(p_cmd_buffer);
		cmd_buf_info->cmd_list->SetGraphicsRootSignature(shader_info_in->root_signature.Get());
		cmd_buf_info->graphics_root_signature_crc = shader_info_in->root_signature_crc;
	}

	if (cmd_buf_info->pending_dyn_params || (cmd_buf_info->dyn_params.primitive_topology != render_info.dyn_params.primitive_topology)) {
		cmd_buf_info->cmd_list->IASetPrimitiveTopology(render_info.dyn_params.primitive_topology);
		cmd_buf_info->dyn_params.primitive_topology = render_info.dyn_params.primitive_topology;
	}

	if (cmd_buf_info->pending_dyn_params || (cmd_buf_info->dyn_params.blend_constant != render_info.dyn_params.blend_constant)) {
		cmd_buf_info->cmd_list->OMSetBlendFactor(render_info.dyn_params.blend_constant.as_float4_buffer());
		cmd_buf_info->dyn_params.blend_constant = render_info.dyn_params.blend_constant;
	}

	if (cmd_buf_info->pending_dyn_params || (cmd_buf_info->dyn_params.stencil_reference != render_info.dyn_params.stencil_reference)) {
		cmd_buf_info->cmd_list->OMSetStencilRef(render_info.dyn_params.stencil_reference);
		cmd_buf_info->dyn_params.stencil_reference = render_info.dyn_params.stencil_reference;
	}

	if (misc_features_support.depth_bounds_supported && (cmd_buf_info->pending_dyn_params || (cmd_buf_info->dyn_params.depth_bounds_min != render_info.dyn_params.depth_bounds_min) || (cmd_buf_info->dyn_params.depth_bounds_max != render_info.dyn_params.depth_bounds_max))) {
		cmd_buf_info->cmd_list_1->OMSetDepthBounds(render_info.dyn_params.depth_bounds_min, render_info.dyn_params.depth_bounds_max);
		cmd_buf_info->dyn_params.depth_bounds_min = render_info.dyn_params.depth_bounds_min;
		cmd_buf_info->dyn_params.depth_bounds_max = render_info.dyn_params.depth_bounds_max;
	}

	cmd_buf_info->pending_dyn_params = false;
	cmd_buf_info->render_pass_state.vf_info = render_info.vf_info;
}

void RenderingDeviceDriverD3D12::command_bind_render_uniform_sets(CommandBufferID p_cmd_buffer, VectorView<UniformSetID> p_uniform_sets, ShaderID p_shader, uint32_t p_first_set_index, uint32_t p_set_count, uint32_t p_dynamic_offsets) {
	_command_check_descriptor_sets(p_cmd_buffer);

	const CommandBufferInfo *cmd_buf_info = (const CommandBufferInfo *)p_cmd_buffer.id;
	const ShaderInfo *shader_info_in = (const ShaderInfo *)p_shader.id;

	for (uint32_t i = 0u; i < p_set_count; ++i) {
		UniformSetInfo *uniform_set_info = (UniformSetInfo *)p_uniform_sets[i].id;
		const ShaderInfo::UniformSet &uniform_set_shader_info = shader_info_in->sets[p_first_set_index + i];

		for (const UniformSetInfo::DynamicBuffer &dynamic_buffer : uniform_set_info->dynamic_buffers) {
			uint32_t frame_index = p_dynamic_offsets & 0xF;
			p_dynamic_offsets >>= 4;

			const ShaderInfo::UniformBindingInfo &binding = uniform_set_shader_info.bindings[dynamic_buffer.binding];
			if (binding.root_param_idx != UINT_MAX) {
				D3D12_GPU_VIRTUAL_ADDRESS buffer_location = dynamic_buffer.info->gpu_virtual_address + (dynamic_buffer.info->size * frame_index);
				switch (binding.res_class) {
					case RES_CLASS_INVALID: {
					} break;
					case RES_CLASS_CBV: {
						cmd_buf_info->cmd_list->SetGraphicsRootConstantBufferView(binding.root_param_idx, buffer_location);
					} break;
					case RES_CLASS_SRV: {
						cmd_buf_info->cmd_list->SetGraphicsRootShaderResourceView(binding.root_param_idx, buffer_location);
					} break;
					case RES_CLASS_UAV: {
						cmd_buf_info->cmd_list->SetGraphicsRootUnorderedAccessView(binding.root_param_idx, buffer_location);
					} break;
				}
			}
		}

		if (uniform_set_shader_info.resource_root_param_idx != UINT_MAX) {
			cmd_buf_info->cmd_list->SetGraphicsRootDescriptorTable(uniform_set_shader_info.resource_root_param_idx, uniform_set_info->resource_descriptor_heap_alloc.gpu_handle);
		}
		if (uniform_set_shader_info.sampler_root_param_idx != UINT_MAX) {
			cmd_buf_info->cmd_list->SetGraphicsRootDescriptorTable(uniform_set_shader_info.sampler_root_param_idx, uniform_set_info->sampler_descriptor_heap_alloc->gpu_handle);
		}
	}
}

void RenderingDeviceDriverD3D12::command_render_draw(CommandBufferID p_cmd_buffer, uint32_t p_vertex_count, uint32_t p_instance_count, uint32_t p_base_vertex, uint32_t p_first_instance) {
	CommandBufferInfo *cmd_buf_info = (CommandBufferInfo *)p_cmd_buffer.id;
	_bind_vertex_buffers(cmd_buf_info);
	_set_graphics_runtime_data(cmd_buf_info, false);
	cmd_buf_info->cmd_list->DrawInstanced(p_vertex_count, p_instance_count, p_base_vertex, p_first_instance);
}

void RenderingDeviceDriverD3D12::command_render_draw_indexed(CommandBufferID p_cmd_buffer, uint32_t p_index_count, uint32_t p_instance_count, uint32_t p_first_index, int32_t p_vertex_offset, uint32_t p_first_instance) {
	CommandBufferInfo *cmd_buf_info = (CommandBufferInfo *)p_cmd_buffer.id;
	_bind_vertex_buffers(cmd_buf_info);
	_set_graphics_runtime_data(cmd_buf_info, true);
	cmd_buf_info->cmd_list->DrawIndexedInstanced(p_index_count, p_instance_count, p_first_index, p_vertex_offset, p_first_instance);
}

void RenderingDeviceDriverD3D12::command_render_draw_indexed_indirect(CommandBufferID p_cmd_buffer, BufferID p_indirect_buffer, uint64_t p_offset, uint32_t p_draw_count, uint32_t p_stride) {
	CommandBufferInfo *cmd_buf_info = (CommandBufferInfo *)p_cmd_buffer.id;
	_bind_vertex_buffers(cmd_buf_info);
	_set_graphics_runtime_data(cmd_buf_info, true);
	BufferInfo *indirect_buf_info = (BufferInfo *)p_indirect_buffer.id;
	if (!barrier_capabilities.enhanced_barriers_supported) {
		_resource_transition_batch(cmd_buf_info, indirect_buf_info, 0, 1, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT);
		_resource_transitions_flush(cmd_buf_info);
	}

	cmd_buf_info->cmd_list->ExecuteIndirect(indirect_cmd_signatures.draw_indexed.Get(), p_draw_count, indirect_buf_info->resource, p_offset, nullptr, 0);
}

void RenderingDeviceDriverD3D12::command_render_draw_indexed_indirect_count(CommandBufferID p_cmd_buffer, BufferID p_indirect_buffer, uint64_t p_offset, BufferID p_count_buffer, uint64_t p_count_buffer_offset, uint32_t p_max_draw_count, uint32_t p_stride) {
	CommandBufferInfo *cmd_buf_info = (CommandBufferInfo *)p_cmd_buffer.id;
	_bind_vertex_buffers(cmd_buf_info);
	_set_graphics_runtime_data(cmd_buf_info, true);
	BufferInfo *indirect_buf_info = (BufferInfo *)p_indirect_buffer.id;
	BufferInfo *count_buf_info = (BufferInfo *)p_count_buffer.id;
	if (!barrier_capabilities.enhanced_barriers_supported) {
		_resource_transition_batch(cmd_buf_info, indirect_buf_info, 0, 1, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT);
		_resource_transition_batch(cmd_buf_info, count_buf_info, 0, 1, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT);
		_resource_transitions_flush(cmd_buf_info);
	}

	cmd_buf_info->cmd_list->ExecuteIndirect(indirect_cmd_signatures.draw_indexed.Get(), p_max_draw_count, indirect_buf_info->resource, p_offset, count_buf_info->resource, p_count_buffer_offset);
}

void RenderingDeviceDriverD3D12::command_render_draw_indirect(CommandBufferID p_cmd_buffer, BufferID p_indirect_buffer, uint64_t p_offset, uint32_t p_draw_count, uint32_t p_stride) {
	CommandBufferInfo *cmd_buf_info = (CommandBufferInfo *)p_cmd_buffer.id;
	_bind_vertex_buffers(cmd_buf_info);
	_set_graphics_runtime_data(cmd_buf_info, false);
	BufferInfo *indirect_buf_info = (BufferInfo *)p_indirect_buffer.id;
	if (!barrier_capabilities.enhanced_barriers_supported) {
		_resource_transition_batch(cmd_buf_info, indirect_buf_info, 0, 1, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT);
		_resource_transitions_flush(cmd_buf_info);
	}

	cmd_buf_info->cmd_list->ExecuteIndirect(indirect_cmd_signatures.draw.Get(), p_draw_count, indirect_buf_info->resource, p_offset, nullptr, 0);
}

void RenderingDeviceDriverD3D12::command_render_draw_indirect_count(CommandBufferID p_cmd_buffer, BufferID p_indirect_buffer, uint64_t p_offset, BufferID p_count_buffer, uint64_t p_count_buffer_offset, uint32_t p_max_draw_count, uint32_t p_stride) {
	CommandBufferInfo *cmd_buf_info = (CommandBufferInfo *)p_cmd_buffer.id;
	_bind_vertex_buffers(cmd_buf_info);
	_set_graphics_runtime_data(cmd_buf_info, false);
	BufferInfo *indirect_buf_info = (BufferInfo *)p_indirect_buffer.id;
	BufferInfo *count_buf_info = (BufferInfo *)p_count_buffer.id;
	if (!barrier_capabilities.enhanced_barriers_supported) {
		_resource_transition_batch(cmd_buf_info, indirect_buf_info, 0, 1, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT);
		_resource_transition_batch(cmd_buf_info, count_buf_info, 0, 1, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT);
		_resource_transitions_flush(cmd_buf_info);
	}

	cmd_buf_info->cmd_list->ExecuteIndirect(indirect_cmd_signatures.draw.Get(), p_max_draw_count, indirect_buf_info->resource, p_offset, count_buf_info->resource, p_count_buffer_offset);
}

void RenderingDeviceDriverD3D12::command_render_bind_vertex_buffers(CommandBufferID p_cmd_buffer, uint32_t p_binding_count, const BufferID *p_buffers, const uint64_t *p_offsets, uint64_t p_dynamic_offsets) {
	CommandBufferInfo *cmd_buf_info = (CommandBufferInfo *)p_cmd_buffer.id;

	DEV_ASSERT(cmd_buf_info->render_pass_state.current_subpass != UINT32_MAX);

	// Vertex buffer views are set deferredly, to be sure we already know the strides by then,
	// which is only true once the pipeline has been bound. Otherwise, we'd need that the pipeline
	// is always bound first, which would be not kind of us. [[DEFERRED_VERTEX_BUFFERS]]
	DEV_ASSERT(p_binding_count <= ARRAY_SIZE(cmd_buf_info->render_pass_state.vertex_buffer_views));
	for (uint32_t i = 0; i < p_binding_count; i++) {
		BufferInfo *buffer_info = (BufferInfo *)p_buffers[i].id;

		uint32_t dynamic_offset = 0;
		if (buffer_info->is_dynamic()) {
			uint64_t buffer_frame_idx = p_dynamic_offsets & 0x3; // Assuming max 4 frames.
			p_dynamic_offsets >>= 2;
			dynamic_offset = buffer_frame_idx * buffer_info->size;
		}

		cmd_buf_info->render_pass_state.vertex_buffer_views[i] = {};
		cmd_buf_info->render_pass_state.vertex_buffer_views[i].BufferLocation = buffer_info->gpu_virtual_address + dynamic_offset + p_offsets[i];
		cmd_buf_info->render_pass_state.vertex_buffer_views[i].SizeInBytes = buffer_info->size - p_offsets[i];
		if (!barrier_capabilities.enhanced_barriers_supported) {
			_resource_transition_batch(cmd_buf_info, buffer_info, 0, 1, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
		}
	}

	if (!barrier_capabilities.enhanced_barriers_supported) {
		_resource_transitions_flush(cmd_buf_info);
	}

	cmd_buf_info->render_pass_state.vertex_buffer_count = p_binding_count;
}

void RenderingDeviceDriverD3D12::command_render_bind_index_buffer(CommandBufferID p_cmd_buffer, BufferID p_buffer, IndexBufferFormat p_format, uint64_t p_offset) {
	CommandBufferInfo *cmd_buf_info = (CommandBufferInfo *)p_cmd_buffer.id;
	BufferInfo *buffer_info = (BufferInfo *)p_buffer.id;

	D3D12_INDEX_BUFFER_VIEW d3d12_ib_view = {};
	d3d12_ib_view.BufferLocation = buffer_info->gpu_virtual_address + p_offset;
	d3d12_ib_view.SizeInBytes = buffer_info->size - p_offset;
	d3d12_ib_view.Format = p_format == INDEX_BUFFER_FORMAT_UINT16 ? DXGI_FORMAT_R16_UINT : DXGI_FORMAT_R32_UINT;

	if (!barrier_capabilities.enhanced_barriers_supported) {
		_resource_transition_batch(cmd_buf_info, buffer_info, 0, 1, D3D12_RESOURCE_STATE_INDEX_BUFFER);
		_resource_transitions_flush(cmd_buf_info);
	}

	cmd_buf_info->cmd_list->IASetIndexBuffer(&d3d12_ib_view);
}

// [[DEFERRED_VERTEX_BUFFERS]]
void RenderingDeviceDriverD3D12::_bind_vertex_buffers(CommandBufferInfo *p_cmd_buf_info) {
	RenderPassState &render_pass_state = p_cmd_buf_info->render_pass_state;
	if (render_pass_state.vertex_buffer_count && render_pass_state.vf_info) {
		for (uint32_t i = 0; i < render_pass_state.vertex_buffer_count; i++) {
			render_pass_state.vertex_buffer_views[i].StrideInBytes = render_pass_state.vf_info->vertex_buffer_strides[i];
		}
		p_cmd_buf_info->cmd_list->IASetVertexBuffers(0, render_pass_state.vertex_buffer_count, render_pass_state.vertex_buffer_views);
		render_pass_state.vertex_buffer_count = 0;
	}
}

void RenderingDeviceDriverD3D12::_set_graphics_runtime_data(CommandBufferInfo *p_cmd_buf_info, bool p_is_indexed_draw) {
	if (p_cmd_buf_info->nir_graphics_runtime_data_root_param_idx == UINT32_MAX) {
		return;
	}

	// A draw must find every root argument of its root signature set ("Using a Root Signature", Microsoft Learn). Mesa
	// gives the vertex stage this one when it lowers what DXIL has no system value for, chiefly gl_PointCoord, which needs
	// the viewport size. As Mesa's Vulkan driver (Dozen) does, it gets the first viewport's. First vertex and base instance
	// are lowered to zero (DXIL_SPIRV_SYSVAL_TYPE_ZERO); the draw ID stays zero, which no Godot shader reads.
	dxil_spirv_vertex_runtime_data runtime_data;
	memset(&runtime_data, 0, sizeof(runtime_data)); // The shader reads is_indexed_draw as 32 bits, padding included.
	runtime_data.is_indexed_draw = p_is_indexed_draw;
	runtime_data.viewport_width = p_cmd_buf_info->viewport_size.width;
	runtime_data.viewport_height = p_cmd_buf_info->viewport_size.height;
	p_cmd_buf_info->cmd_list->SetGraphicsRoot32BitConstants(p_cmd_buf_info->nir_graphics_runtime_data_root_param_idx, sizeof(dxil_spirv_vertex_runtime_data) / sizeof(uint32_t), &runtime_data, 0);
}

void RenderingDeviceDriverD3D12::command_render_set_blend_constants(CommandBufferID p_cmd_buffer, const Color &p_constants) {
	CommandBufferInfo *cmd_buf_info = (CommandBufferInfo *)p_cmd_buffer.id;
	cmd_buf_info->cmd_list->OMSetBlendFactor(p_constants.as_float4_buffer());
	// The bound blend factor changed: a pipeline bound next must not skip setting its own.
	cmd_buf_info->dyn_params.blend_constant = p_constants;
}

void RenderingDeviceDriverD3D12::command_render_set_line_width(CommandBufferID p_cmd_buffer, float p_width) {
	if (!Math::is_equal_approx(p_width, 1.0f)) {
		ERR_FAIL_MSG("Setting line widths other than 1.0 is not supported by the Direct3D 12 rendering driver.");
	}
}

// ----- PIPELINE -----

static const D3D12_PRIMITIVE_TOPOLOGY_TYPE RD_PRIMITIVE_TO_D3D12_TOPOLOGY_TYPE[RDD::RENDER_PRIMITIVE_MAX] = {
	D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT,
	D3D12_PRIMITIVE_TOPOLOGY_TYPE_LINE,
	D3D12_PRIMITIVE_TOPOLOGY_TYPE_LINE,
	D3D12_PRIMITIVE_TOPOLOGY_TYPE_LINE,
	D3D12_PRIMITIVE_TOPOLOGY_TYPE_LINE,
	D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE,
	D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE,
	D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE,
	D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE,
	D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE,
	D3D12_PRIMITIVE_TOPOLOGY_TYPE_PATCH,
};

static const D3D12_PRIMITIVE_TOPOLOGY RD_PRIMITIVE_TO_D3D12_TOPOLOGY[RDD::RENDER_PRIMITIVE_MAX] = {
	D3D_PRIMITIVE_TOPOLOGY_POINTLIST,
	D3D_PRIMITIVE_TOPOLOGY_LINELIST,
	D3D_PRIMITIVE_TOPOLOGY_LINELIST_ADJ,
	D3D_PRIMITIVE_TOPOLOGY_LINESTRIP,
	D3D_PRIMITIVE_TOPOLOGY_LINESTRIP_ADJ,
	D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST,
	D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST_ADJ,
	D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP,
	D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP_ADJ,
	D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP,
	D3D_PRIMITIVE_TOPOLOGY_1_CONTROL_POINT_PATCHLIST,
};

static const D3D12_CULL_MODE RD_POLYGON_CULL_TO_D3D12_CULL_MODE[RDD::POLYGON_CULL_MAX] = {
	D3D12_CULL_MODE_NONE,
	D3D12_CULL_MODE_FRONT,
	D3D12_CULL_MODE_BACK,
};

static const D3D12_STENCIL_OP RD_TO_D3D12_STENCIL_OP[RDD::STENCIL_OP_MAX] = {
	D3D12_STENCIL_OP_KEEP,
	D3D12_STENCIL_OP_ZERO,
	D3D12_STENCIL_OP_REPLACE,
	D3D12_STENCIL_OP_INCR_SAT,
	D3D12_STENCIL_OP_DECR_SAT,
	D3D12_STENCIL_OP_INVERT,
	D3D12_STENCIL_OP_INCR,
	D3D12_STENCIL_OP_DECR,
};

static const D3D12_LOGIC_OP RD_TO_D3D12_LOGIC_OP[RDD::LOGIC_OP_MAX] = {
	D3D12_LOGIC_OP_CLEAR,
	D3D12_LOGIC_OP_AND,
	D3D12_LOGIC_OP_AND_REVERSE,
	D3D12_LOGIC_OP_COPY,
	D3D12_LOGIC_OP_AND_INVERTED,
	D3D12_LOGIC_OP_NOOP,
	D3D12_LOGIC_OP_XOR,
	D3D12_LOGIC_OP_OR,
	D3D12_LOGIC_OP_NOR,
	D3D12_LOGIC_OP_EQUIV,
	D3D12_LOGIC_OP_INVERT,
	D3D12_LOGIC_OP_OR_REVERSE,
	D3D12_LOGIC_OP_COPY_INVERTED,
	D3D12_LOGIC_OP_OR_INVERTED,
	D3D12_LOGIC_OP_NAND,
	D3D12_LOGIC_OP_SET,
};

static const D3D12_BLEND RD_TO_D3D12_BLEND_FACTOR[RDD::BLEND_FACTOR_MAX] = {
	D3D12_BLEND_ZERO,
	D3D12_BLEND_ONE,
	D3D12_BLEND_SRC_COLOR,
	D3D12_BLEND_INV_SRC_COLOR,
	D3D12_BLEND_DEST_COLOR,
	D3D12_BLEND_INV_DEST_COLOR,
	D3D12_BLEND_SRC_ALPHA,
	D3D12_BLEND_INV_SRC_ALPHA,
	D3D12_BLEND_DEST_ALPHA,
	D3D12_BLEND_INV_DEST_ALPHA,
	D3D12_BLEND_BLEND_FACTOR,
	D3D12_BLEND_INV_BLEND_FACTOR,
	D3D12_BLEND_BLEND_FACTOR,
	D3D12_BLEND_INV_BLEND_FACTOR,
	D3D12_BLEND_SRC_ALPHA_SAT,
	D3D12_BLEND_SRC1_COLOR,
	D3D12_BLEND_INV_SRC1_COLOR,
	D3D12_BLEND_SRC1_ALPHA,
	D3D12_BLEND_INV_SRC1_ALPHA,
};

static const D3D12_BLEND_OP RD_TO_D3D12_BLEND_OP[RDD::BLEND_OP_MAX] = {
	D3D12_BLEND_OP_ADD,
	D3D12_BLEND_OP_SUBTRACT,
	D3D12_BLEND_OP_REV_SUBTRACT,
	D3D12_BLEND_OP_MIN,
	D3D12_BLEND_OP_MAX,
};

RDD::PipelineID RenderingDeviceDriverD3D12::render_pipeline_create(
		ShaderID p_shader,
		VertexFormatID p_vertex_format,
		RenderPrimitive p_render_primitive,
		PipelineRasterizationState p_rasterization_state,
		PipelineMultisampleState p_multisample_state,
		PipelineDepthStencilState p_depth_stencil_state,
		PipelineColorBlendState p_blend_state,
		VectorView<int32_t> p_color_attachments,
		BitField<PipelineDynamicStateFlags> p_dynamic_state,
		RenderPassID p_render_pass,
		uint32_t p_render_subpass,
		VectorView<PipelineSpecializationConstant> p_specialization_constants) {
	const ShaderInfo *shader_info_in = (const ShaderInfo *)p_shader.id;

	CD3DX12_PIPELINE_STATE_STREAM1 pipeline_desc = {};

	const RenderPassInfo *pass_info = (const RenderPassInfo *)p_render_pass.id;
	RenderPipelineInfo render_info;

	// Attachments.
	{
		const Subpass &subpass = pass_info->subpasses[p_render_subpass];

		for (uint32_t i = 0; i < ARRAY_SIZE((&pipeline_desc.RTVFormats)->RTFormats); i++) {
			(&pipeline_desc.RTVFormats)->RTFormats[i] = DXGI_FORMAT_UNKNOWN;
		}

		for (uint32_t i = 0; i < subpass.color_references.size(); i++) {
			const AttachmentReference &ref = subpass.color_references[i];
			if (ref.attachment != AttachmentReference::UNUSED) {
				const Attachment &attachment = pass_info->attachments[ref.attachment];
				DEV_ASSERT((&pipeline_desc.RTVFormats)->RTFormats[i] == DXGI_FORMAT_UNKNOWN);
				(&pipeline_desc.RTVFormats)->RTFormats[i] = RD_TO_D3D12_FORMAT[attachment.format].general_format;
			}
		}
		(&pipeline_desc.RTVFormats)->NumRenderTargets = p_color_attachments.size();

		if (subpass.depth_stencil_reference.attachment != AttachmentReference::UNUSED) {
			const Attachment &attachment = pass_info->attachments[subpass.depth_stencil_reference.attachment];
			pipeline_desc.DSVFormat = RD_TO_D3D12_FORMAT[attachment.format].dsv_format;
		} else {
			pipeline_desc.DSVFormat = DXGI_FORMAT_UNKNOWN;
		}
	}

	// Vertex.
	if (p_vertex_format) {
		const VertexFormatInfo *vf_info = (const VertexFormatInfo *)p_vertex_format.id;
		(&pipeline_desc.InputLayout)->pInputElementDescs = vf_info->input_elem_descs.ptr();
		(&pipeline_desc.InputLayout)->NumElements = vf_info->input_elem_descs.size();
		render_info.vf_info = vf_info;
	}

	// Input assembly & tessellation.

	pipeline_desc.PrimitiveTopologyType = RD_PRIMITIVE_TO_D3D12_TOPOLOGY_TYPE[p_render_primitive];
	if (p_render_primitive == RENDER_PRIMITIVE_TESSELATION_PATCH) {
		// Is there any way to get the true point count limit?
		ERR_FAIL_COND_V(p_rasterization_state.patch_control_points < 1 || p_rasterization_state.patch_control_points > 32, PipelineID());
		render_info.dyn_params.primitive_topology = (D3D12_PRIMITIVE_TOPOLOGY)((int)D3D_PRIMITIVE_TOPOLOGY_1_CONTROL_POINT_PATCHLIST + p_rasterization_state.patch_control_points);
	} else {
		render_info.dyn_params.primitive_topology = RD_PRIMITIVE_TO_D3D12_TOPOLOGY[p_render_primitive];
	}
	if (p_render_primitive == RENDER_PRIMITIVE_TRIANGLE_STRIPS_WITH_RESTART_INDEX) {
		// TODO: This is right for 16-bit indices; for 32-bit there's a different enum value to set, but we don't know at this point.
		pipeline_desc.IBStripCutValue = D3D12_INDEX_BUFFER_STRIP_CUT_VALUE_0xFFFF;
	} else {
		pipeline_desc.IBStripCutValue = D3D12_INDEX_BUFFER_STRIP_CUT_VALUE_DISABLED;
	}

	// Rasterization.
	(&pipeline_desc.RasterizerState)->DepthClipEnable = !p_rasterization_state.enable_depth_clamp;
	// In D3D12, discard can be supported with some extra effort (empty pixel shader + disable depth/stencil test); that said, unsupported by now.
	ERR_FAIL_COND_V(p_rasterization_state.discard_primitives, PipelineID());
	(&pipeline_desc.RasterizerState)->FillMode = p_rasterization_state.wireframe ? D3D12_FILL_MODE_WIREFRAME : D3D12_FILL_MODE_SOLID;
	(&pipeline_desc.RasterizerState)->CullMode = RD_POLYGON_CULL_TO_D3D12_CULL_MODE[p_rasterization_state.cull_mode];
	(&pipeline_desc.RasterizerState)->FrontCounterClockwise = p_rasterization_state.front_face == POLYGON_FRONT_FACE_COUNTER_CLOCKWISE;
	// In D3D12, there's still a point in setting up depth bias with no depth buffer, but just zeroing (disabling) it all in such case is closer to Vulkan.
	if (p_rasterization_state.depth_bias_enabled && pipeline_desc.DSVFormat != DXGI_FORMAT_UNKNOWN) {
		(&pipeline_desc.RasterizerState)->DepthBias = p_rasterization_state.depth_bias_constant_factor;
		(&pipeline_desc.RasterizerState)->DepthBiasClamp = p_rasterization_state.depth_bias_clamp;
		(&pipeline_desc.RasterizerState)->SlopeScaledDepthBias = p_rasterization_state.depth_bias_slope_factor;
		(&pipeline_desc.RasterizerState)->DepthBias = 0;
		(&pipeline_desc.RasterizerState)->DepthBiasClamp = 0.0f;
		(&pipeline_desc.RasterizerState)->SlopeScaledDepthBias = 0.0f;
	}
	(&pipeline_desc.RasterizerState)->ForcedSampleCount = 0;
	(&pipeline_desc.RasterizerState)->ConservativeRaster = D3D12_CONSERVATIVE_RASTERIZATION_MODE_OFF;
	(&pipeline_desc.RasterizerState)->MultisampleEnable = TEXTURE_SAMPLES_COUNT[p_multisample_state.sample_count] != 1;

	// In D3D12, there's no line width.
	ERR_FAIL_COND_V(!Math::is_equal_approx(p_rasterization_state.line_width, 1.0f), PipelineID());

	// Multisample.
	ERR_FAIL_COND_V(p_multisample_state.enable_sample_shading, PipelineID()); // How one enables this in D3D12?
	if ((&pipeline_desc.RTVFormats)->NumRenderTargets || pipeline_desc.DSVFormat != DXGI_FORMAT_UNKNOWN) {
		uint32_t sample_count = MIN(
				pass_info->max_supported_sample_count,
				TEXTURE_SAMPLES_COUNT[p_multisample_state.sample_count]);
		(&pipeline_desc.SampleDesc)->Count = sample_count;
	} else {
		(&pipeline_desc.SampleDesc)->Count = 1;
	}
	if ((&pipeline_desc.SampleDesc)->Count > 1) {
		(&pipeline_desc.SampleDesc)->Quality = DXGI_STANDARD_MULTISAMPLE_QUALITY_PATTERN;
	} else {
		(&pipeline_desc.SampleDesc)->Quality = 0;
	}
	if (p_multisample_state.sample_mask.size()) {
		for (int i = 1; i < p_multisample_state.sample_mask.size(); i++) {
			// In D3D12 there's a single sample mask for every pixel.
			ERR_FAIL_COND_V(p_multisample_state.sample_mask[i] != p_multisample_state.sample_mask[0], PipelineID());
		}
		pipeline_desc.SampleMask = p_multisample_state.sample_mask[0];
	} else {
		pipeline_desc.SampleMask = 0xffffffff;
	}

	// Depth stencil.

	if (pipeline_desc.DSVFormat == DXGI_FORMAT_UNKNOWN) {
		(&pipeline_desc.DepthStencilState)->DepthEnable = false;
		(&pipeline_desc.DepthStencilState)->StencilEnable = false;
	} else {
		(&pipeline_desc.DepthStencilState)->DepthEnable = p_depth_stencil_state.enable_depth_test;
		(&pipeline_desc.DepthStencilState)->DepthWriteMask = p_depth_stencil_state.enable_depth_write ? D3D12_DEPTH_WRITE_MASK_ALL : D3D12_DEPTH_WRITE_MASK_ZERO;
		(&pipeline_desc.DepthStencilState)->DepthFunc = RD_TO_D3D12_COMPARE_OP[p_depth_stencil_state.depth_compare_operator];
		(&pipeline_desc.DepthStencilState)->DepthBoundsTestEnable = p_depth_stencil_state.enable_depth_range;
		(&pipeline_desc.DepthStencilState)->StencilEnable = p_depth_stencil_state.enable_stencil;

		// In D3D12 some elements can't be different across front and back.
		ERR_FAIL_COND_V(p_depth_stencil_state.front_op.compare_mask != p_depth_stencil_state.back_op.compare_mask, PipelineID());
		ERR_FAIL_COND_V(p_depth_stencil_state.front_op.write_mask != p_depth_stencil_state.back_op.write_mask, PipelineID());
		ERR_FAIL_COND_V(p_depth_stencil_state.front_op.reference != p_depth_stencil_state.back_op.reference, PipelineID());
		(&pipeline_desc.DepthStencilState)->StencilReadMask = p_depth_stencil_state.front_op.compare_mask;
		(&pipeline_desc.DepthStencilState)->StencilWriteMask = p_depth_stencil_state.front_op.write_mask;

		(&pipeline_desc.DepthStencilState)->FrontFace.StencilFailOp = RD_TO_D3D12_STENCIL_OP[p_depth_stencil_state.front_op.fail];
		(&pipeline_desc.DepthStencilState)->FrontFace.StencilPassOp = RD_TO_D3D12_STENCIL_OP[p_depth_stencil_state.front_op.pass];
		(&pipeline_desc.DepthStencilState)->FrontFace.StencilDepthFailOp = RD_TO_D3D12_STENCIL_OP[p_depth_stencil_state.front_op.depth_fail];
		(&pipeline_desc.DepthStencilState)->FrontFace.StencilFunc = RD_TO_D3D12_COMPARE_OP[p_depth_stencil_state.front_op.compare];

		(&pipeline_desc.DepthStencilState)->BackFace.StencilFailOp = RD_TO_D3D12_STENCIL_OP[p_depth_stencil_state.back_op.fail];
		(&pipeline_desc.DepthStencilState)->BackFace.StencilPassOp = RD_TO_D3D12_STENCIL_OP[p_depth_stencil_state.back_op.pass];
		(&pipeline_desc.DepthStencilState)->BackFace.StencilDepthFailOp = RD_TO_D3D12_STENCIL_OP[p_depth_stencil_state.back_op.depth_fail];
		(&pipeline_desc.DepthStencilState)->BackFace.StencilFunc = RD_TO_D3D12_COMPARE_OP[p_depth_stencil_state.back_op.compare];

		if (misc_features_support.depth_bounds_supported) {
			render_info.dyn_params.depth_bounds_min = p_depth_stencil_state.enable_depth_range ? p_depth_stencil_state.depth_range_min : 0.0f;
			render_info.dyn_params.depth_bounds_max = p_depth_stencil_state.enable_depth_range ? p_depth_stencil_state.depth_range_max : 1.0f;
		} else {
			if (p_depth_stencil_state.enable_depth_range) {
				WARN_PRINT_ONCE("Depth bounds test is not supported by the GPU driver.");
			}
		}

		render_info.dyn_params.stencil_reference = p_depth_stencil_state.front_op.reference;
	}

	// Blend states.
	(&pipeline_desc.BlendState)->AlphaToCoverageEnable = p_multisample_state.enable_alpha_to_coverage;
	{
		bool all_attachments_same_blend = true;
		for (int i = 0; i < p_blend_state.attachments.size(); i++) {
			const PipelineColorBlendState::Attachment &bs = p_blend_state.attachments[i];
			D3D12_RENDER_TARGET_BLEND_DESC &bd = (&pipeline_desc.BlendState)->RenderTarget[i];

			// A logic op replaces blending (Vulkan ignores blendEnable then), and D3D12 requires BlendEnable to be FALSE with it.
			bd.BlendEnable = bs.enable_blend && !p_blend_state.enable_logic_op;
			bd.LogicOpEnable = p_blend_state.enable_logic_op;
			bd.LogicOp = RD_TO_D3D12_LOGIC_OP[p_blend_state.logic_op];

			bd.SrcBlend = RD_TO_D3D12_BLEND_FACTOR[bs.src_color_blend_factor];
			bd.DestBlend = RD_TO_D3D12_BLEND_FACTOR[bs.dst_color_blend_factor];
			bd.BlendOp = RD_TO_D3D12_BLEND_OP[bs.color_blend_op];

			bd.SrcBlendAlpha = RD_TO_D3D12_BLEND_FACTOR[bs.src_alpha_blend_factor];
			bd.DestBlendAlpha = RD_TO_D3D12_BLEND_FACTOR[bs.dst_alpha_blend_factor];
			bd.BlendOpAlpha = RD_TO_D3D12_BLEND_OP[bs.alpha_blend_op];

			// The stream's BlendState starts as CD3DX12_BLEND_DESC(D3D12_DEFAULT), every channel writable: the mask is built
			// from nothing, or a channel left out (write_a = false) would still be written.
			bd.RenderTargetWriteMask = 0;
			if (bs.write_r) {
				bd.RenderTargetWriteMask |= D3D12_COLOR_WRITE_ENABLE_RED;
			}
			if (bs.write_g) {
				bd.RenderTargetWriteMask |= D3D12_COLOR_WRITE_ENABLE_GREEN;
			}
			if (bs.write_b) {
				bd.RenderTargetWriteMask |= D3D12_COLOR_WRITE_ENABLE_BLUE;
			}
			if (bs.write_a) {
				bd.RenderTargetWriteMask |= D3D12_COLOR_WRITE_ENABLE_ALPHA;
			}

			if (i > 0 && all_attachments_same_blend) {
				// Compared field by field: this compared the two addresses, so any pipeline with several attachments used
				// independent blending, and refused a logic op.
				const D3D12_RENDER_TARGET_BLEND_DESC &bd0 = (&pipeline_desc.BlendState)->RenderTarget[0];
				all_attachments_same_blend = bd.BlendEnable == bd0.BlendEnable && bd.LogicOpEnable == bd0.LogicOpEnable &&
						bd.SrcBlend == bd0.SrcBlend && bd.DestBlend == bd0.DestBlend && bd.BlendOp == bd0.BlendOp &&
						bd.SrcBlendAlpha == bd0.SrcBlendAlpha && bd.DestBlendAlpha == bd0.DestBlendAlpha &&
						bd.BlendOpAlpha == bd0.BlendOpAlpha && bd.LogicOp == bd0.LogicOp &&
						bd.RenderTargetWriteMask == bd0.RenderTargetWriteMask;
			}
		}

		// Per D3D12 docs, if logic op used, independent blending is not supported.
		ERR_FAIL_COND_V(p_blend_state.enable_logic_op && !all_attachments_same_blend, PipelineID());

		(&pipeline_desc.BlendState)->IndependentBlendEnable = !all_attachments_same_blend;
	}

	render_info.dyn_params.blend_constant = p_blend_state.blend_constant;

	// Multiview
	// We are using render target slices for each view.
	const D3D12_VIEW_INSTANCE_LOCATION viewInstanceLocations[D3D12_MAX_VIEW_INSTANCE_COUNT] = { { 0, 0 }, { 0, 1 }, { 0, 2 }, { 0, 3 } };
	if (pass_info->view_count > 1) {
		(&pipeline_desc.ViewInstancingDesc)->ViewInstanceCount = pass_info->view_count;
		(&pipeline_desc.ViewInstancingDesc)->Flags = D3D12_VIEW_INSTANCING_FLAG_NONE;
		(&pipeline_desc.ViewInstancingDesc)->pViewInstanceLocations = viewInstanceLocations;
	}

	// Stages bytecodes + specialization constants.

	pipeline_desc.pRootSignature = shader_info_in->root_signature.Get();

	HashMap<ShaderStage, Vector<uint8_t>> final_stages_bytecode;
	bool ok = _shader_apply_specialization_constants(shader_info_in, p_specialization_constants, final_stages_bytecode);
	ERR_FAIL_COND_V(!ok, PipelineID());

	pipeline_desc.VS = D3D12_SHADER_BYTECODE{
		final_stages_bytecode[SHADER_STAGE_VERTEX].ptr(),
		(SIZE_T)final_stages_bytecode[SHADER_STAGE_VERTEX].size()
	};
	pipeline_desc.PS = D3D12_SHADER_BYTECODE{
		final_stages_bytecode[SHADER_STAGE_FRAGMENT].ptr(),
		(SIZE_T)final_stages_bytecode[SHADER_STAGE_FRAGMENT].size()
	};

	// Register each DXIL stage blob with Aftermath for crash-dump correlation.
	for (const KeyValue<ShaderStage, Vector<uint8_t>> &E : final_stages_bytecode) {
		if (E.value.size() > 0) {
			Aftermath::get_singleton()->register_shader(AFTERMATH_SHADER_DXIL, E.value.ptr(), E.value.size());
		}
	}

	ComPtr<ID3D12Device2> device_2;
	device->QueryInterface(device_2.GetAddressOf());
	ComPtr<ID3D12PipelineState> pso;
	HRESULT res = E_FAIL;
	if (device_2) {
		D3D12_PIPELINE_STATE_STREAM_DESC pssd = {};
		pssd.pPipelineStateSubobjectStream = &pipeline_desc;
		pssd.SizeInBytes = sizeof(pipeline_desc);
		res = device_2->CreatePipelineState(&pssd, IID_PPV_ARGS(pso.GetAddressOf()));
	} else {
		D3D12_GRAPHICS_PIPELINE_STATE_DESC desc = pipeline_desc.GraphicsDescV0();
		res = device->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(pso.GetAddressOf()));
	}
	if (!SUCCEEDED(res)) {
		_report_device_removed("CreateGraphicsPipelineState");
	}
	ERR_FAIL_COND_V_MSG(!SUCCEEDED(res), PipelineID(), "Create(Graphics)PipelineState failed with error " + vformat("0x%08ux", (uint64_t)res) + ".");

	PipelineInfo *pipeline_info = memnew(PipelineInfo);
	pipeline_info->pso = pso;
	pipeline_info->shader_info = shader_info_in;
	pipeline_info->render_info = render_info;

	return PipelineID(pipeline_info);
}

/*****************/
/**** COMPUTE ****/
/*****************/

// ----- COMMANDS -----

void RenderingDeviceDriverD3D12::command_bind_compute_pipeline(CommandBufferID p_cmd_buffer, PipelineID p_pipeline) {
	_command_check_descriptor_sets(p_cmd_buffer);

	CommandBufferInfo *cmd_buf_info = (CommandBufferInfo *)p_cmd_buffer.id;

	const PipelineInfo *pipeline_info = (const PipelineInfo *)p_pipeline.id;
	const ShaderInfo *shader_info_in = pipeline_info->shader_info;

	if (cmd_buf_info->compute_pso != pipeline_info->pso.Get()) {
		cmd_buf_info->cmd_list->SetPipelineState(pipeline_info->pso.Get());

		cmd_buf_info->graphics_pso = nullptr;
		cmd_buf_info->compute_pso = pipeline_info->pso.Get();
		cmd_buf_info->raytracing_pso = nullptr;

		cmd_buf_info->nir_compute_runtime_data_root_param_idx = shader_info_in->nir_runtime_data_root_param_idx;
		cmd_buf_info->nir_graphics_runtime_data_root_param_idx = UINT32_MAX;
	}

	if (cmd_buf_info->compute_root_signature_crc != shader_info_in->root_signature_crc) {
		// The heaps first: D3D12 requires them before a root signature that indexes them directly (bindless).
		_command_check_descriptor_sets(p_cmd_buffer);
		cmd_buf_info->cmd_list->SetComputeRootSignature(shader_info_in->root_signature.Get());
		cmd_buf_info->compute_root_signature_crc = shader_info_in->root_signature_crc;
	}
}

void RenderingDeviceDriverD3D12::command_bind_compute_uniform_sets(CommandBufferID p_cmd_buffer, VectorView<UniformSetID> p_uniform_sets, ShaderID p_shader, uint32_t p_first_set_index, uint32_t p_set_count, uint32_t p_dynamic_offsets) {
	_command_check_descriptor_sets(p_cmd_buffer);

	const CommandBufferInfo *cmd_buf_info = (const CommandBufferInfo *)p_cmd_buffer.id;
	const ShaderInfo *shader_info_in = (const ShaderInfo *)p_shader.id;

	for (uint32_t i = 0u; i < p_set_count; ++i) {
		UniformSetInfo *uniform_set_info = (UniformSetInfo *)p_uniform_sets[i].id;
		const ShaderInfo::UniformSet &uniform_set_shader_info = shader_info_in->sets[p_first_set_index + i];

		for (const UniformSetInfo::DynamicBuffer &dynamic_buffer : uniform_set_info->dynamic_buffers) {
			uint32_t frame_index = p_dynamic_offsets & 0xF;
			p_dynamic_offsets >>= 4;

			const ShaderInfo::UniformBindingInfo &binding = uniform_set_shader_info.bindings[dynamic_buffer.binding];
			if (binding.root_param_idx != UINT_MAX) {
				D3D12_GPU_VIRTUAL_ADDRESS buffer_location = dynamic_buffer.info->gpu_virtual_address + (dynamic_buffer.info->size * frame_index);
				switch (binding.res_class) {
					case RES_CLASS_INVALID: {
					} break;
					case RES_CLASS_CBV: {
						cmd_buf_info->cmd_list->SetComputeRootConstantBufferView(binding.root_param_idx, buffer_location);
					} break;
					case RES_CLASS_SRV: {
						cmd_buf_info->cmd_list->SetComputeRootShaderResourceView(binding.root_param_idx, buffer_location);
					} break;
					case RES_CLASS_UAV: {
						cmd_buf_info->cmd_list->SetComputeRootUnorderedAccessView(binding.root_param_idx, buffer_location);
					} break;
				}
			}
		}

		if (uniform_set_shader_info.resource_root_param_idx != UINT_MAX) {
			cmd_buf_info->cmd_list->SetComputeRootDescriptorTable(uniform_set_shader_info.resource_root_param_idx, uniform_set_info->resource_descriptor_heap_alloc.gpu_handle);
		}
		if (uniform_set_shader_info.sampler_root_param_idx != UINT_MAX) {
			cmd_buf_info->cmd_list->SetComputeRootDescriptorTable(uniform_set_shader_info.sampler_root_param_idx, uniform_set_info->sampler_descriptor_heap_alloc->gpu_handle);
		}
	}
}

void RenderingDeviceDriverD3D12::command_compute_dispatch(CommandBufferID p_cmd_buffer, uint32_t p_x_groups, uint32_t p_y_groups, uint32_t p_z_groups) {
	CommandBufferInfo *cmd_buf_info = (CommandBufferInfo *)p_cmd_buffer.id;
	if (!barrier_capabilities.enhanced_barriers_supported) {
		_resource_transitions_flush(cmd_buf_info);
	}

	if (cmd_buf_info->nir_compute_runtime_data_root_param_idx != UINT32_MAX) {
		dxil_spirv_compute_runtime_data runtime_data = {};
		runtime_data.group_count_x = p_x_groups;
		runtime_data.group_count_y = p_y_groups;
		runtime_data.group_count_z = p_z_groups;
		cmd_buf_info->cmd_list->SetComputeRoot32BitConstants(cmd_buf_info->nir_compute_runtime_data_root_param_idx, sizeof(dxil_spirv_compute_runtime_data) / sizeof(uint32_t), &runtime_data, 0);
	}

	cmd_buf_info->cmd_list->Dispatch(p_x_groups, p_y_groups, p_z_groups);
}

void RenderingDeviceDriverD3D12::command_compute_dispatch_indirect(CommandBufferID p_cmd_buffer, BufferID p_indirect_buffer, uint64_t p_offset) {
	CommandBufferInfo *cmd_buf_info = (CommandBufferInfo *)p_cmd_buffer.id;
	BufferInfo *indirect_buf_info = (BufferInfo *)p_indirect_buffer.id;
	if (!barrier_capabilities.enhanced_barriers_supported) {
		_resource_transition_batch(cmd_buf_info, indirect_buf_info, 0, 1, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT);
		_resource_transitions_flush(cmd_buf_info);
	}

	cmd_buf_info->cmd_list->ExecuteIndirect(indirect_cmd_signatures.dispatch.Get(), 1, indirect_buf_info->resource, p_offset, nullptr, 0);
}

// ----- PIPELINE -----

RDD::PipelineID RenderingDeviceDriverD3D12::compute_pipeline_create(ShaderID p_shader, VectorView<PipelineSpecializationConstant> p_specialization_constants) {
	const ShaderInfo *shader_info_in = (const ShaderInfo *)p_shader.id;

	CD3DX12_PIPELINE_STATE_STREAM pipeline_desc = {};

	// Stages bytecodes + specialization constants.

	pipeline_desc.pRootSignature = shader_info_in->root_signature.Get();

	HashMap<ShaderStage, Vector<uint8_t>> final_stages_bytecode;
	bool ok = _shader_apply_specialization_constants(shader_info_in, p_specialization_constants, final_stages_bytecode);
	ERR_FAIL_COND_V(!ok, PipelineID());

	pipeline_desc.CS = D3D12_SHADER_BYTECODE{
		final_stages_bytecode[SHADER_STAGE_COMPUTE].ptr(),
		(SIZE_T)final_stages_bytecode[SHADER_STAGE_COMPUTE].size()
	};

	// Register the compute DXIL blob with Aftermath for crash-dump correlation.
	{
		const Vector<uint8_t> &cs_bytes = final_stages_bytecode[SHADER_STAGE_COMPUTE];
		if (cs_bytes.size() > 0) {
			Aftermath::get_singleton()->register_shader(AFTERMATH_SHADER_DXIL, cs_bytes.ptr(), cs_bytes.size());
		}
	}

	ComPtr<ID3D12Device2> device_2;
	device->QueryInterface(device_2.GetAddressOf());
	ComPtr<ID3D12PipelineState> pso;
	HRESULT res = E_FAIL;
	if (device_2) {
		D3D12_PIPELINE_STATE_STREAM_DESC pssd = {};
		pssd.pPipelineStateSubobjectStream = &pipeline_desc;
		pssd.SizeInBytes = sizeof(pipeline_desc);
		res = device_2->CreatePipelineState(&pssd, IID_PPV_ARGS(pso.GetAddressOf()));
	} else {
		D3D12_COMPUTE_PIPELINE_STATE_DESC desc = pipeline_desc.ComputeDescV0();
		res = device->CreateComputePipelineState(&desc, IID_PPV_ARGS(pso.GetAddressOf()));
	}
	if (!SUCCEEDED(res)) {
		_report_device_removed("CreateComputePipelineState");
	}
	ERR_FAIL_COND_V_MSG(!SUCCEEDED(res), PipelineID(), "Create(Compute)PipelineState failed with error " + vformat("0x%08ux", (uint64_t)res) + ".");

	PipelineInfo *pipeline_info = memnew(PipelineInfo);
	pipeline_info->pso = pso;
	pipeline_info->shader_info = shader_info_in;

	return PipelineID(pipeline_info);
}

/********************/
/**** RAYTRACING ****/
/********************/

// RDD::AccelerationStructureFlagBits == D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAGS.
static_assert(ENUM_MEMBERS_EQUAL(RDD::ACCELERATION_STRUCTURE_ALLOW_UPDATE_BIT, D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_ALLOW_UPDATE));
static_assert(ENUM_MEMBERS_EQUAL(RDD::ACCELERATION_STRUCTURE_ALLOW_COMPACTION_BIT, D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_ALLOW_COMPACTION));
static_assert(ENUM_MEMBERS_EQUAL(RDD::ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT, D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE));
static_assert(ENUM_MEMBERS_EQUAL(RDD::ACCELERATION_STRUCTURE_PREFER_FAST_BUILD_BIT, D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_BUILD));
static_assert(ENUM_MEMBERS_EQUAL(RDD::ACCELERATION_STRUCTURE_LOW_MEMORY_BIT, D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_MINIMIZE_MEMORY));

// RDD::AccelerationStructureGeometryBits == D3D12_RAYTRACING_GEOMETRY_FLAGS.
static_assert(ENUM_MEMBERS_EQUAL(RDD::ACCELERATION_STRUCTURE_GEOMETRY_OPAQUE_BIT, D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE));
static_assert(ENUM_MEMBERS_EQUAL(RDD::ACCELERATION_STRUCTURE_GEOMETRY_NO_DUPLICATE_ANY_HIT_INVOCATION_BIT, D3D12_RAYTRACING_GEOMETRY_FLAG_NO_DUPLICATE_ANYHIT_INVOCATION));

// ---- ACCELERATION STRUCTURES ----

bool RenderingDeviceDriverD3D12::_acceleration_structure_create(AccelerationStructureInfo *r_acceleration_structure_info) {
	ComPtr<ID3D12Device5> device_5;
	device->QueryInterface(device_5.GetAddressOf());

	D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO prebuild_info = {};
	device_5->GetRaytracingAccelerationStructurePrebuildInfo(&r_acceleration_structure_info->build_desc.Inputs, &prebuild_info);

	BitField<BufferUsageBits> usage = BUFFER_USAGE_STORAGE_BIT | BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT;
	if (r_acceleration_structure_info->build_desc.Inputs.Flags & D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_ALLOW_COMPACTION) {
		usage.set_flag(BUFFER_USAGE_RAYTRACING_TRANSIENT_POOL_BIT);
	}
	r_acceleration_structure_info->buffer = buffer_create(prebuild_info.ResultDataMaxSizeInBytes, usage, MEMORY_ALLOCATION_TYPE_GPU, UINT64_MAX);
	if (!r_acceleration_structure_info->buffer) {
		return false;
	}

	// One scratch buffer serves the builds and, when it allows them, the updates, which have their own size.
	r_acceleration_structure_info->scratch_buffer_size = prebuild_info.ScratchDataSizeInBytes;
	if (r_acceleration_structure_info->build_desc.Inputs.Flags & D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_ALLOW_UPDATE) {
		r_acceleration_structure_info->scratch_buffer_size = MAX(r_acceleration_structure_info->scratch_buffer_size, prebuild_info.UpdateScratchDataSizeInBytes);
	}

	const BufferInfo *buffer_info = (const BufferInfo *)r_acceleration_structure_info->buffer.id;
	r_acceleration_structure_info->build_desc.DestAccelerationStructureData = buffer_info->gpu_virtual_address;

	return true;
}

RDD::AccelerationStructureID RenderingDeviceDriverD3D12::blas_create(VectorView<AccelerationStructureGeometry> p_geometries, BitField<AccelerationStructureFlagBits> p_flags) {
	AccelerationStructureInfo blas_info;

	blas_info.geometries.resize_initialized(p_geometries.size());
	// Sized once: the geometries point into them until the BLAS is freed.
	for (uint32_t i = 0; i < p_geometries.size(); i++) {
		if (p_geometries[i].type == AccelerationStructureGeometry::TYPE_TRIANGLES && p_geometries[i].geometry.triangles.opacity_micromap) {
			blas_info.omm_triangles.resize_initialized(p_geometries.size());
			blas_info.omm_linkages.resize_initialized(p_geometries.size());
			break;
		}
	}
	for (uint32_t i = 0; i < p_geometries.size(); i++) {
		const AccelerationStructureGeometry &geometry = p_geometries[i];

		D3D12_RAYTRACING_GEOMETRY_DESC &d3d12_geometry = blas_info.geometries[i];
		d3d12_geometry.Flags = (D3D12_RAYTRACING_GEOMETRY_FLAGS)(uint64_t)geometry.flags;

		if (geometry.type == AccelerationStructureGeometry::TYPE_AABBS) {
			const AccelerationStructureGeometry::Aabbs &aabbs = geometry.geometry.aabbs;
			BufferInfo *aabb_buffer = (BufferInfo *)aabbs.buffer.id;
			d3d12_geometry.Type = D3D12_RAYTRACING_GEOMETRY_TYPE_PROCEDURAL_PRIMITIVE_AABBS;
			d3d12_geometry.AABBs.AABBCount = aabbs.count;
			d3d12_geometry.AABBs.AABBs.StartAddress = aabb_buffer->gpu_virtual_address + aabbs.offset;
			d3d12_geometry.AABBs.AABBs.StrideInBytes = aabbs.stride ? aabbs.stride : sizeof(D3D12_RAYTRACING_AABB);

			if (!barrier_capabilities.enhanced_barriers_supported) {
				blas_info.input_buffer_infos.push_back(aabb_buffer);
			}
			continue;
		}

		const AccelerationStructureGeometry::Triangles &triangles = geometry.geometry.triangles;
		d3d12_geometry.Type = D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES;

		BufferInfo *vertex_buffer = (BufferInfo *)triangles.vertex_buffer.id;
		d3d12_geometry.Triangles.VertexFormat = RD_TO_D3D12_FORMAT[triangles.vertex_format].general_format;
		d3d12_geometry.Triangles.VertexCount = triangles.vertex_count;
		d3d12_geometry.Triangles.VertexBuffer.StartAddress = vertex_buffer->gpu_virtual_address + triangles.vertex_offset;
		d3d12_geometry.Triangles.VertexBuffer.StrideInBytes = triangles.vertex_stride;

		if (!barrier_capabilities.enhanced_barriers_supported) {
			blas_info.input_buffer_infos.push_back(vertex_buffer);
		}

		if (triangles.index_buffer) {
			BufferInfo *index_buffer = (BufferInfo *)triangles.index_buffer.id;
			d3d12_geometry.Triangles.IndexFormat = (triangles.index_format == INDEX_BUFFER_FORMAT_UINT16 ? DXGI_FORMAT_R16_UINT : DXGI_FORMAT_R32_UINT);
			d3d12_geometry.Triangles.IndexCount = triangles.index_count;
			d3d12_geometry.Triangles.IndexBuffer = index_buffer->gpu_virtual_address + triangles.index_offset;

			if (!barrier_capabilities.enhanced_barriers_supported) {
				blas_info.input_buffer_infos.push_back(index_buffer);
			}
		}

		if (triangles.transform_buffer) {
			// A row-major 3x4 affine matrix applied to the vertices during the build, as Vulkan's VkTransformMatrixKHR
			// (DXR spec, D3D12_RAYTRACING_GEOMETRY_TRIANGLES_DESC). RenderingDevice checked the 16-byte alignment.
			BufferInfo *transform_buffer = (BufferInfo *)triangles.transform_buffer.id;
			d3d12_geometry.Triangles.Transform3x4 = transform_buffer->gpu_virtual_address + triangles.transform_offset;

			if (!barrier_capabilities.enhanced_barriers_supported) {
				// Must be in NON_PIXEL_SHADER_RESOURCE, the state the legacy build transitions its inputs to.
				blas_info.input_buffer_infos.push_back(transform_buffer);
			}
		}

		if (triangles.opacity_micromap) {
			// The triangles move out of the union into the OMM triangles' own description.
			const AccelerationStructureInfo *micromap_info = (const AccelerationStructureInfo *)triangles.opacity_micromap.id;
			BufferInfo *micromap_index_buffer = (BufferInfo *)triangles.opacity_micromap_index_buffer.id;
			blas_info.omm_triangles[i] = d3d12_geometry.Triangles;

			D3D12_RAYTRACING_GEOMETRY_OMM_LINKAGE_DESC &linkage = blas_info.omm_linkages[i];
			if (micromap_index_buffer) {
				linkage.OpacityMicromapIndexFormat = triangles.opacity_micromap_index_format == INDEX_BUFFER_FORMAT_UINT16 ? DXGI_FORMAT_R16_UINT : DXGI_FORMAT_R32_UINT;
				linkage.OpacityMicromapIndexBuffer.StartAddress = micromap_index_buffer->gpu_virtual_address + triangles.opacity_micromap_index_offset;
				linkage.OpacityMicromapIndexBuffer.StrideInBytes = triangles.opacity_micromap_index_format == INDEX_BUFFER_FORMAT_UINT16 ? sizeof(uint16_t) : sizeof(uint32_t);
			} else {
				// Each triangle uses the entry of its index (plus the base location).
				linkage.OpacityMicromapIndexFormat = DXGI_FORMAT_UNKNOWN;
			}
			linkage.OpacityMicromapBaseLocation = triangles.opacity_micromap_base_triangle;
			linkage.OpacityMicromapArray = micromap_info->build_desc.DestAccelerationStructureData;

			d3d12_geometry.Type = D3D12_RAYTRACING_GEOMETRY_TYPE_OMM_TRIANGLES;
			d3d12_geometry.OmmTriangles.pTriangles = &blas_info.omm_triangles[i];
			d3d12_geometry.OmmTriangles.pOmmLinkage = &linkage;

			if (!barrier_capabilities.enhanced_barriers_supported && micromap_index_buffer) {
				blas_info.input_buffer_infos.push_back(micromap_index_buffer);
			}
		}
	}

	blas_info.build_desc.Inputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;
	blas_info.build_desc.Inputs.Flags = (D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAGS)(uint64_t)p_flags;
	blas_info.build_desc.Inputs.NumDescs = p_geometries.size();
	blas_info.build_desc.Inputs.pGeometryDescs = blas_info.geometries.ptr();

	bool ok = _acceleration_structure_create(&blas_info);
	ERR_FAIL_COND_V(!ok, RDD::AccelerationStructureID());

	// Bookkeep.
	AccelerationStructureInfo *blas_info_ptr = VersatileResource::allocate<AccelerationStructureInfo>(resources_allocator);
	*blas_info_ptr = std::move(blas_info);
	return AccelerationStructureID(blas_info_ptr);
}

RDD::AccelerationStructureID RenderingDeviceDriverD3D12::tlas_create(uint32_t p_max_instance_count, BitField<AccelerationStructureFlagBits> p_flags) {
	AccelerationStructureInfo tlas_info;

	tlas_info.build_desc.Inputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL;
	tlas_info.build_desc.Inputs.Flags = (D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAGS)(uint64_t)p_flags;
	tlas_info.build_desc.Inputs.NumDescs = p_max_instance_count;

	bool ok = _acceleration_structure_create(&tlas_info);
	ERR_FAIL_COND_V(!ok, RDD::AccelerationStructureID());

	// Bookkeep.
	AccelerationStructureInfo *tlas_info_ptr = VersatileResource::allocate<AccelerationStructureInfo>(resources_allocator);
	*tlas_info_ptr = std::move(tlas_info);
	return AccelerationStructureID(tlas_info_ptr);
}

static _FORCE_INLINE_ void _store_transform_transposed_3x4(const Transform3D &p_mtx, FLOAT r_mtx[3][4]) {
	r_mtx[0][0] = p_mtx.basis.rows[0][0];
	r_mtx[0][1] = p_mtx.basis.rows[0][1];
	r_mtx[0][2] = p_mtx.basis.rows[0][2];
	r_mtx[0][3] = p_mtx.origin.x;
	r_mtx[1][0] = p_mtx.basis.rows[1][0];
	r_mtx[1][1] = p_mtx.basis.rows[1][1];
	r_mtx[1][2] = p_mtx.basis.rows[1][2];
	r_mtx[1][3] = p_mtx.origin.y;
	r_mtx[2][0] = p_mtx.basis.rows[2][0];
	r_mtx[2][1] = p_mtx.basis.rows[2][1];
	r_mtx[2][2] = p_mtx.basis.rows[2][2];
	r_mtx[2][3] = p_mtx.origin.z;
}

void RenderingDeviceDriverD3D12::acceleration_structure_instance_write(uint8_t *r_driver_instance, const AccelerationStructureInstance &p_instance) {
	D3D12_RAYTRACING_INSTANCE_DESC *instance_desc = (D3D12_RAYTRACING_INSTANCE_DESC *)r_driver_instance;

	_store_transform_transposed_3x4(p_instance.transform, instance_desc->Transform);
	instance_desc->InstanceID = p_instance.id;
	instance_desc->InstanceMask = p_instance.mask;
	instance_desc->InstanceContributionToHitGroupIndex = p_instance.hit_sbt_offset;
	instance_desc->Flags = p_instance.flags;

	if (p_instance.blas) {
		AccelerationStructureInfo *blas_info = (AccelerationStructureInfo *)p_instance.blas.id;
		instance_desc->AccelerationStructure = blas_info->build_desc.DestAccelerationStructureData;
	} else {
		instance_desc->AccelerationStructure = 0;
	}
}

void RenderingDeviceDriverD3D12::acceleration_structure_free(AccelerationStructureID p_acceleration_structure) {
	AccelerationStructureInfo *acceleration_structure_info = (AccelerationStructureInfo *)p_acceleration_structure.id;
	buffer_free(acceleration_structure_info->buffer);

	VersatileResource::free(resources_allocator, acceleration_structure_info);
}

uint32_t RenderingDeviceDriverD3D12::acceleration_structure_get_scratch_size_bytes(AccelerationStructureID p_acceleration_structure) {
	AccelerationStructureInfo *acceleration_structure_info = (AccelerationStructureInfo *)p_acceleration_structure.id;
	return acceleration_structure_info->scratch_buffer_size;
}

uint64_t RenderingDeviceDriverD3D12::acceleration_structure_get_size_bytes(AccelerationStructureID p_acceleration_structure) {
	const AccelerationStructureInfo *acceleration_structure_info = (const AccelerationStructureInfo *)p_acceleration_structure.id;
	ERR_FAIL_NULL_V(acceleration_structure_info, 0);
	// The ResultDataMaxSizeInBytes of its prebuild info, as Vulkan reports accelerationStructureSize.
	return acceleration_structure_info->buffer ? ((const BufferInfo *)acceleration_structure_info->buffer.id)->size : 0;
}

// RDD's opacity micromap values are D3D12's (and Vulkan's).
static_assert(ENUM_MEMBERS_EQUAL(RDD::OPACITY_MICROMAP_FORMAT_2_STATE, D3D12_RAYTRACING_OPACITY_MICROMAP_FORMAT_OC1_2_STATE));
static_assert(ENUM_MEMBERS_EQUAL(RDD::OPACITY_MICROMAP_FORMAT_4_STATE, D3D12_RAYTRACING_OPACITY_MICROMAP_FORMAT_OC1_4_STATE));
static_assert(ENUM_MEMBERS_EQUAL(RDD::OPACITY_MICROMAP_SPECIAL_INDEX_FULLY_TRANSPARENT, D3D12_RAYTRACING_OPACITY_MICROMAP_SPECIAL_INDEX_FULLY_TRANSPARENT));
static_assert(ENUM_MEMBERS_EQUAL(RDD::OPACITY_MICROMAP_SPECIAL_INDEX_FULLY_OPAQUE, D3D12_RAYTRACING_OPACITY_MICROMAP_SPECIAL_INDEX_FULLY_OPAQUE));
static_assert(ENUM_MEMBERS_EQUAL(RDD::OPACITY_MICROMAP_SPECIAL_INDEX_FULLY_UNKNOWN_TRANSPARENT, D3D12_RAYTRACING_OPACITY_MICROMAP_SPECIAL_INDEX_FULLY_UNKNOWN_TRANSPARENT));
static_assert(ENUM_MEMBERS_EQUAL(RDD::OPACITY_MICROMAP_SPECIAL_INDEX_FULLY_UNKNOWN_OPAQUE, D3D12_RAYTRACING_OPACITY_MICROMAP_SPECIAL_INDEX_FULLY_UNKNOWN_OPAQUE));
static_assert(sizeof(D3D12_RAYTRACING_OPACITY_MICROMAP_DESC) == 8, "An entry's description is 8 bytes in RD's layout.");

RDD::AccelerationStructureID RenderingDeviceDriverD3D12::opacity_micromap_create(VectorView<OpacityMicromapUsage> p_usages, BufferID p_data_buffer, uint64_t p_data_offset, BufferID p_triangle_buffer, uint64_t p_triangle_offset) {
	ERR_FAIL_COND_V_MSG(!raytracing_capabilities.opacity_micromap_supported, AccelerationStructureID(), "Opacity micromaps are not supported.");

	// Made in place: its build inputs point to its own description.
	AccelerationStructureInfo *omm_info = VersatileResource::allocate<AccelerationStructureInfo>(resources_allocator);

	omm_info->omm_histogram.resize_initialized(p_usages.size());
	for (uint32_t i = 0; i < p_usages.size(); i++) {
		D3D12_RAYTRACING_OPACITY_MICROMAP_HISTOGRAM_ENTRY &entry = omm_info->omm_histogram[i];
		entry.Count = p_usages[i].count;
		entry.SubdivisionLevel = p_usages[i].subdivision_level;
		entry.Format = (D3D12_RAYTRACING_OPACITY_MICROMAP_FORMAT)p_usages[i].format;
	}

	BufferInfo *data_buffer = (BufferInfo *)p_data_buffer.id;
	BufferInfo *triangle_buffer = (BufferInfo *)p_triangle_buffer.id;
	D3D12_RAYTRACING_OPACITY_MICROMAP_ARRAY_DESC &array_desc = omm_info->omm_array_desc;
	array_desc.NumOmmHistogramEntries = p_usages.size();
	array_desc.pOmmHistogram = omm_info->omm_histogram.ptr();
	array_desc.InputBuffer = data_buffer->gpu_virtual_address + p_data_offset;
	array_desc.PerOmmDescs.StartAddress = triangle_buffer->gpu_virtual_address + p_triangle_offset;
	array_desc.PerOmmDescs.StrideInBytes = sizeof(D3D12_RAYTRACING_OPACITY_MICROMAP_DESC);

	omm_info->build_desc.Inputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_OPACITY_MICROMAP_ARRAY;
	omm_info->build_desc.Inputs.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE;
	omm_info->build_desc.Inputs.NumDescs = 1;
	omm_info->build_desc.Inputs.pOpacityMicromapArrayDesc = &array_desc;

	if (!barrier_capabilities.enhanced_barriers_supported) {
		omm_info->input_buffer_infos.push_back(data_buffer);
		omm_info->input_buffer_infos.push_back(triangle_buffer);
	}

	if (!_acceleration_structure_create(omm_info)) {
		VersatileResource::free(resources_allocator, omm_info);
		ERR_FAIL_V_MSG(AccelerationStructureID(), "Couldn't create the D3D12 opacity micromap array.");
	}
	return AccelerationStructureID(omm_info);
}

static_assert(sizeof(D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_COMPACTED_SIZE_DESC) == sizeof(uint64_t), "A compacted size is one 64-bit value.");

RDD::QueryPoolID RenderingDeviceDriverD3D12::blas_compacted_size_query_pool_create(uint32_t p_query_count) {
	// The sizes are written in the UNORDERED_ACCESS state, outside the acceleration structures' buffers, which a buffer the
	// CPU reads cannot be in (DXR spec, "EmitRaytracingAccelerationStructurePostbuildInfo").
	const uint64_t size = sizeof(uint64_t) * p_query_count;
	BufferID sizes_buffer = buffer_create(size, BUFFER_USAGE_STORAGE_BIT | BUFFER_USAGE_TRANSFER_FROM_BIT, MEMORY_ALLOCATION_TYPE_GPU, UINT64_MAX);
	ERR_FAIL_COND_V(!sizes_buffer, QueryPoolID());
	BufferID readback_buffer = buffer_create(size, BUFFER_USAGE_TRANSFER_TO_BIT, MEMORY_ALLOCATION_TYPE_CPU, UINT64_MAX);
	if (!readback_buffer) {
		buffer_free(sizes_buffer);
		ERR_FAIL_V(QueryPoolID());
	}

	CompactedSizeQueryPoolInfo *pool_info = VersatileResource::allocate<CompactedSizeQueryPoolInfo>(resources_allocator);
	pool_info->sizes_buffer = sizes_buffer;
	pool_info->readback_buffer = readback_buffer;
	pool_info->query_count = p_query_count;
	return QueryPoolID(pool_info);
}

void RenderingDeviceDriverD3D12::blas_compacted_size_query_pool_free(QueryPoolID p_pool_id) {
	CompactedSizeQueryPoolInfo *pool_info = (CompactedSizeQueryPoolInfo *)p_pool_id.id;
	buffer_free(pool_info->sizes_buffer);
	buffer_free(pool_info->readback_buffer);
	VersatileResource::free(resources_allocator, pool_info);
}

bool RenderingDeviceDriverD3D12::blas_compacted_size_query_pool_get_results(QueryPoolID p_pool_id, uint32_t p_query_count, uint64_t *r_results) {
	const CompactedSizeQueryPoolInfo *pool_info = (const CompactedSizeQueryPoolInfo *)p_pool_id.id;
	ERR_FAIL_COND_V(p_query_count > pool_info->query_count, false);
	const uint8_t *data = buffer_map(pool_info->readback_buffer);
	if (data == nullptr) {
		return false;
	}
	memcpy(r_results, data, sizeof(uint64_t) * p_query_count);
	buffer_unmap(pool_info->readback_buffer);
	return true;
}

RDD::AccelerationStructureID RenderingDeviceDriverD3D12::blas_create_compacted(uint64_t p_compacted_size) {
	BufferID buffer = buffer_create(p_compacted_size, BUFFER_USAGE_STORAGE_BIT | BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT, MEMORY_ALLOCATION_TYPE_GPU, UINT64_MAX);
	ERR_FAIL_COND_V(!buffer, AccelerationStructureID());

	// Without build inputs: it only receives a copy.
	AccelerationStructureInfo *blas_info = VersatileResource::allocate<AccelerationStructureInfo>(resources_allocator);
	blas_info->build_desc.Inputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;
	blas_info->build_desc.DestAccelerationStructureData = ((const BufferInfo *)buffer.id)->gpu_virtual_address;
	blas_info->buffer = buffer;
	return AccelerationStructureID(blas_info);
}

// ----- PIPELINE -----

void RenderingDeviceDriverD3D12::_raytracing_state_object_add_configs(CD3DX12_STATE_OBJECT_DESC &r_desc, const RaytracingPipelineInfo &p_pipeline) {
	// Owned by the desc, which keeps a pointer to each helper's data: a helper local to this function would be gone before
	// CreateStateObject / AddToStateObject reads it (d3dx12_state_object.h, CreateSubobject).
	CD3DX12_RAYTRACING_SHADER_CONFIG_SUBOBJECT *shader_config_subobject = r_desc.CreateSubobject<CD3DX12_RAYTRACING_SHADER_CONFIG_SUBOBJECT>();
	shader_config_subobject->Config(p_pipeline.max_payload_size, p_pipeline.max_attribute_size);

	if (raytracing_capabilities.opacity_micromap_supported || p_pipeline.skip_procedural_primitives) {
		D3D12_RAYTRACING_PIPELINE_FLAGS flags = D3D12_RAYTRACING_PIPELINE_FLAG_NONE;
		if (raytracing_capabilities.opacity_micromap_supported) {
			// Without it, the pipeline's rays must not meet a geometry that references an opacity micromap array.
			flags |= D3D12_RAYTRACING_PIPELINE_FLAG_ALLOW_OPACITY_MICROMAPS;
		}
		if (p_pipeline.skip_procedural_primitives) {
			// "Implementations may be able to optimize pipelines" (DXR spec, D3D12_RAYTRACING_PIPELINE_FLAGS); NVIDIA's RTX
			// best practices: "Use SKIP_PROCEDURAL_PRIMITIVES ... whenever possible". Every TraceRay of the pipeline then
			// skips procedural primitives, which no hit group of it could intersect.
			flags |= D3D12_RAYTRACING_PIPELINE_FLAG_SKIP_PROCEDURAL_PRIMITIVES;
		}
		CD3DX12_RAYTRACING_PIPELINE_CONFIG1_SUBOBJECT *pipeline_config_subobject = r_desc.CreateSubobject<CD3DX12_RAYTRACING_PIPELINE_CONFIG1_SUBOBJECT>();
		pipeline_config_subobject->Config(p_pipeline.max_recursion_depth, flags);
	} else {
		CD3DX12_RAYTRACING_PIPELINE_CONFIG_SUBOBJECT *pipeline_config_subobject = r_desc.CreateSubobject<CD3DX12_RAYTRACING_PIPELINE_CONFIG_SUBOBJECT>();
		pipeline_config_subobject->Config(p_pipeline.max_recursion_depth);
	}

	CD3DX12_GLOBAL_ROOT_SIGNATURE_SUBOBJECT *root_signature_subobject = r_desc.CreateSubobject<CD3DX12_GLOBAL_ROOT_SIGNATURE_SUBOBJECT>();
	root_signature_subobject->SetRootSignature(p_pipeline.layout_defining_shader_info->root_signature.Get());

	if (p_pipeline.allows_additions) {
		// What is added later is not compiled with the rest again (DXR spec, "Incremental additions to existing state
		// objects"); every version keeps the flag so it can grow again.
		CD3DX12_STATE_OBJECT_CONFIG_SUBOBJECT *state_object_config_subobject = r_desc.CreateSubobject<CD3DX12_STATE_OBJECT_CONFIG_SUBOBJECT>();
		state_object_config_subobject->SetFlags(D3D12_STATE_OBJECT_FLAG_ALLOW_STATE_OBJECT_ADDITIONS);
	}
}

RDD::RaytracingPipelineID RenderingDeviceDriverD3D12::raytracing_pipeline_create(VectorView<PipelineShader> p_shaders, VectorView<uint32_t> p_raygen_shader_indices, VectorView<uint32_t> p_miss_shader_indices, VectorView<HitGroup> p_hit_groups, uint32_t p_max_trace_recursion_depth, ShaderID p_layout_defining_shader) {
	// This RAII helper is to free patched shader bytecodes when the function returns.
	thread_local LocalVector<Vector<uint8_t>> shader_bytecodes;
	struct ClearShaderBytecodes {
		~ClearShaderBytecodes() {
			shader_bytecodes.clear();
		}
	} clear_shader_bytecodes;

	thread_local LocalVector<LPCWSTR> export_names;
	export_names.clear();
	TightLocalVector<String> group_names;

	CD3DX12_STATE_OBJECT_DESC state_object_desc(D3D12_STATE_OBJECT_TYPE_RAYTRACING_PIPELINE);
	uint32_t max_payload_size_in_bytes = 0;
	uint32_t max_attribute_size_in_bytes = 0;

	static_assert(sizeof(char16_t) == sizeof(wchar_t)); // For export names.

	// Names from content (_raytracing_export_name()).
	HashSet<String> used_names;
	LocalVector<uint64_t> shader_hashes;
	LocalVector<String> shader_names;
	TightLocalVector<String> library_names;

	// The pipeline's pieces (each ray generation and miss shader, each hit group that has a shader) compiled by the driver
	// as collections of their own, in parallel, then linked: the driver compiles one call's shaders one after another, and
	// an Arc Pro B50 took the sum of them (DXR spec, "Collection state object"). The hit groups added later are compiled the
	// same way (raytracing_pipeline_add_hit_groups()). GODOT_D3D12_RT_COLLECTIONS=0: one call, for comparisons.
	static const bool collections_disabled = OS::get_singleton()->get_environment("GODOT_D3D12_RT_COLLECTIONS") == "0";
	// The hit groups without shaders go in the first ray generation or miss shader's collection: one is needed.
	const bool use_collections = !collections_disabled && WorkerThreadPool::get_singleton() && WorkerThreadPool::get_singleton()->get_thread_count() > 1 &&
			(p_raygen_shader_indices.size() + p_miss_shader_indices.size()) > 0;

	for (uint32_t i = 0; i < p_shaders.size(); i++) {
		const PipelineShader &shader = p_shaders[i];
		const ShaderInfo *shader_info_in = (const ShaderInfo *)shader.shader.id;
		shader_names.push_back(shader_info_in->name);

		const Vector<uint8_t> *shader_bytecode_ptr = shader_info_in->stages_bytecode.getptr(shader.shader_stage);
		ERR_FAIL_NULL_V(shader_bytecode_ptr, RaytracingPipelineID());

		Vector<uint8_t> shader_bytecode = *shader_bytecode_ptr;
		bool ok = _shader_apply_specialization_constants(shader_info_in, shader.specialization_constants, shader.shader_stage, shader_bytecode);
		ERR_FAIL_COND_V(!ok, RaytracingPipelineID());

		shader_hashes.push_back(_raytracing_bytecode_hash(shader_bytecode));
		const String export_name = _raytracing_export_name("lib", shader_hashes[i], used_names);
		library_names.push_back(export_name);
		if (!use_collections) {
			CD3DX12_DXIL_LIBRARY_SUBOBJECT *dxil_library_subobject = state_object_desc.CreateSubobject<CD3DX12_DXIL_LIBRARY_SUBOBJECT>();
			D3D12_SHADER_BYTECODE d3d12_shader_bytecode = { shader_bytecode.ptr(), (SIZE_T)shader_bytecode.size() };
			dxil_library_subobject->SetDXILLibrary(&d3d12_shader_bytecode);
			dxil_library_subobject->DefineExport((LPCWSTR)export_name.utf16().ptr(), L"main");
			export_names.push_back(((const D3D12_DXIL_LIBRARY_DESC &)*dxil_library_subobject).pExports[0].Name);
		}
		shader_bytecodes.push_back(std::move(shader_bytecode)); // Store the shader bytecode to prevent stale pointers.

		const ShaderInfo::ShaderConfig *shader_config = shader_info_in->stages_shader_config.getptr(shader.shader_stage);
		if (shader_config) {
			max_payload_size_in_bytes = MAX(max_payload_size_in_bytes, shader_config->payload_size_in_bytes);
			max_attribute_size_in_bytes = MAX(max_attribute_size_in_bytes, shader_config->attribute_size_in_bytes);
		}
	}

	// Each group's identifier is queried by its export name (group_names, in group order).
	LocalVector<uint32_t> collection_library_shaders;
	for (uint32_t i = 0; i < p_raygen_shader_indices.size(); i++) {
		group_names.push_back(library_names[p_raygen_shader_indices[i]]);
		collection_library_shaders.push_back(p_raygen_shader_indices[i]);
	}
	for (uint32_t i = 0; i < p_miss_shader_indices.size(); i++) {
		group_names.push_back(library_names[p_miss_shader_indices[i]]);
		collection_library_shaders.push_back(p_miss_shader_indices[i]);
	}

	LocalVector<HitGroup> collection_hit_groups;
	LocalVector<String> collection_hit_group_names;
	LocalVector<HitGroup> empty_hit_groups;
	LocalVector<String> empty_hit_group_names;
	for (uint32_t i = 0; i < p_hit_groups.size(); i++) {
		const HitGroup &hit_group = p_hit_groups[i];
		const String hit_group_export_name = _raytracing_export_name("hg", _raytracing_hit_group_hash(hit_group, shader_hashes), used_names);
		group_names.push_back(hit_group_export_name);
		const bool has_shader = hit_group.closest_hit_shader_index != UINT32_MAX || hit_group.any_hit_shader_index != UINT32_MAX || hit_group.intersection_shader_index != UINT32_MAX;
		if (use_collections && !collection_library_shaders.is_empty()) {
			// A collection of its own, or, without shaders, in the first library's collection (RaytracingCollectionBuild).
			if (has_shader) {
				collection_hit_groups.push_back(hit_group);
				collection_hit_group_names.push_back(hit_group_export_name);
			} else {
				empty_hit_groups.push_back(hit_group);
				empty_hit_group_names.push_back(hit_group_export_name);
			}
			continue;
		}

		// Without collections: in the pipeline's own description.
		CD3DX12_HIT_GROUP_SUBOBJECT *hit_group_subobject = state_object_desc.CreateSubobject<CD3DX12_HIT_GROUP_SUBOBJECT>();
		hit_group_subobject->SetHitGroupExport((LPCWSTR)hit_group_export_name.utf16().ptr());
		hit_group_subobject->SetHitGroupType(hit_group.intersection_shader_index != UINT32_MAX ? D3D12_HIT_GROUP_TYPE_PROCEDURAL_PRIMITIVE : D3D12_HIT_GROUP_TYPE_TRIANGLES);

		if (hit_group.closest_hit_shader_index != UINT32_MAX) {
			hit_group_subobject->SetClosestHitShaderImport(export_names[hit_group.closest_hit_shader_index]);
		}

		if (hit_group.any_hit_shader_index != UINT32_MAX) {
			hit_group_subobject->SetAnyHitShaderImport(export_names[hit_group.any_hit_shader_index]);
		}

		if (hit_group.intersection_shader_index != UINT32_MAX) {
			hit_group_subobject->SetIntersectionShaderImport(export_names[hit_group.intersection_shader_index]);
		}
	}

	const ShaderInfo *layout_defining_shader_info = (const ShaderInfo *)p_layout_defining_shader.id;
	RaytracingPipelineInfo config;
	config.layout_defining_shader_info = layout_defining_shader_info;
	config.max_payload_size = max_payload_size_in_bytes;
	config.max_attribute_size = STEPIFY(max_attribute_size_in_bytes, raytracing_capabilities.attribute_size_granularity);
	config.max_recursion_depth = p_max_trace_recursion_depth;
	config.allows_additions = raytracing_capabilities.state_object_additions_supported;
	// SKIP_PROCEDURAL_PRIMITIVES (D3D12_RAYTRACING_PIPELINE_CONFIG1, ray tracing tier 1.1) when no hit group intersects
	// procedural primitives (_raytracing_state_object_add_configs()). GODOT_D3D12_RT_SKIP_PROCEDURAL=0: never (comparisons).
	static const bool skip_procedural_disabled = OS::get_singleton()->get_environment("GODOT_D3D12_RT_SKIP_PROCEDURAL") == "0";
	config.skip_procedural_primitives = !skip_procedural_disabled && raytracing_capabilities.ray_query_supported; // Tier 1.1.
	for (uint32_t i = 0; i < p_hit_groups.size() && config.skip_procedural_primitives; i++) {
		if (p_hit_groups[i].intersection_shader_index != UINT32_MAX) {
			config.skip_procedural_primitives = false;
		}
	}

	// The collections: they keep the compiled code alive until the pipeline that links them exists.
	RaytracingCollectionBuild build;
	if (use_collections && !collection_library_shaders.is_empty()) {
		build.empty_hit_groups = &empty_hit_groups;
		build.empty_hit_group_names = &empty_hit_group_names;
		build.base = &config;
		build.hit_group_names = &collection_hit_group_names;
		build.hit_groups = VectorView<HitGroup>(collection_hit_groups.ptr(), collection_hit_groups.size());
		build.shader_bytecodes = &shader_bytecodes;
		build.shader_names = &shader_names;
		build.library_shader_indices = &collection_library_shaders;
		build.library_export_names = &library_names;
		const uint32_t collection_count = collection_hit_groups.size() + collection_library_shaders.size();
		build.collections.resize(collection_count);
		build.results.resize(collection_count);
		build.compile_usec.resize(collection_count);
		const uint64_t collections_begin = OS::get_singleton()->get_ticks_usec();
		WorkerThreadPool *pool = RenderingCompilationPool::get();
		WorkerThreadPool::GroupID group = pool->add_template_group_task(this, &RenderingDeviceDriverD3D12::_raytracing_collection_create, &build, collection_count, MIN((int)collection_count, pool->get_thread_count()), true, SNAME("D3D12 raytracing collection compile"));
		pool->wait_for_group_task_completion(group);
		for (uint32_t i = 0; i < collection_count; i++) {
			if (FAILED(build.results[i])) {
				_report_device_removed("CreateStateObject (collection)");
				ERR_FAIL_V_MSG(RaytracingPipelineID(), "CreateStateObject failed for a raytracing collection with error " + vformat("0x%08ux", (uint64_t)build.results[i]) + ".");
			}
			CD3DX12_EXISTING_COLLECTION_SUBOBJECT *collection_subobject = state_object_desc.CreateSubobject<CD3DX12_EXISTING_COLLECTION_SUBOBJECT>();
			collection_subobject->SetExistingCollection(build.collections[i].Get());
		}
		// The hit groups' libraries, as _raytracing_collection_create() names them: an addition's names must differ.
		for (uint32_t i = 0; i < collection_hit_groups.size(); i++) {
			const HitGroup &hit_group = collection_hit_groups[i];
			const uint32_t stages[3] = { hit_group.closest_hit_shader_index, hit_group.any_hit_shader_index, hit_group.intersection_shader_index };
			const char *stage_names[3] = { "closest_hit", "any_hit", "intersection" };
			for (uint32_t s = 0; s < 3; s++) {
				if (stages[s] != UINT32_MAX) {
					library_names.push_back(collection_hit_group_names[i] + "_" + stage_names[s]);
				}
			}
		}
		print_verbose(vformat("D3D12: raytracing pipeline: %d collections compiled in %d ms.", collection_count, int((OS::get_singleton()->get_ticks_usec() - collections_begin) / 1000)));
		if (OS::get_singleton()->is_stdout_verbose()) {
			for (uint32_t i = 0; i < collection_count; i++) {
				uint32_t named_index = UINT32_MAX;
				if (i < collection_hit_groups.size()) {
					named_index = collection_hit_groups[i].closest_hit_shader_index != UINT32_MAX ? collection_hit_groups[i].closest_hit_shader_index : collection_hit_groups[i].any_hit_shader_index;
				} else {
					named_index = collection_library_shaders[i - collection_hit_groups.size()];
				}
				const String name = named_index != UINT32_MAX && !shader_names[named_index].is_empty() ? shader_names[named_index] : String("unnamed");
				print_line(vformat("D3D12: raytracing pipeline collection %d (%s): driver compile %d ms.", i, name, int(build.compile_usec[i] / 1000)));
			}
		}
	}

	_raytracing_state_object_add_configs(state_object_desc, config);

	ComPtr<ID3D12Device5> device_5;
	device->QueryInterface(device_5.GetAddressOf());

	const uint64_t link_begin = OS::get_singleton()->get_ticks_usec();
	ComPtr<ID3D12StateObject> state_object;
	HRESULT hr = device_5->CreateStateObject(state_object_desc, IID_PPV_ARGS(state_object.GetAddressOf()));
	if (FAILED(hr)) {
		_report_device_removed("CreateStateObject");
	}
	ERR_FAIL_COND_V_MSG(FAILED(hr), RaytracingPipelineID(), "CreateStateObject failed with error " + vformat("0x%08ux", (uint64_t)hr) + ".");
	if (use_collections && !collection_library_shaders.is_empty()) {
		print_verbose(vformat("D3D12: raytracing pipeline linked from its collections in %d ms.", int((OS::get_singleton()->get_ticks_usec() - link_begin) / 1000)));
	}

	ComPtr<ID3D12StateObjectProperties> state_object_properties;
	state_object->QueryInterface(state_object_properties.GetAddressOf());

	TightLocalVector<const void *> shader_identifiers;
	shader_identifiers.resize(group_names.size());

	for (uint32_t i = 0; i < group_names.size(); i++) {
		shader_identifiers[i] = state_object_properties->GetShaderIdentifier((LPCWSTR)group_names[i].utf16().ptr());
		if (shader_identifiers[i] == nullptr) {
			// Which group, and how the pipeline was made: Intel's driver gave none to a hit group without shaders defined in
			// the pipeline that links collections (RaytracingCollectionBuild::empty_hit_groups).
			const uint32_t first_hit_group = p_raygen_shader_indices.size() + p_miss_shader_indices.size();
			String what = "a ray generation or miss shader";
			if (i >= first_hit_group) {
				const HitGroup &hg = p_hit_groups[i - first_hit_group];
				what = vformat("hit group %d of %d (closest hit %d, any-hit %d, intersection %d)", i - first_hit_group, p_hit_groups.size(), (int)hg.closest_hit_shader_index, (int)hg.any_hit_shader_index, (int)hg.intersection_shader_index);
			}
			ERR_FAIL_V_MSG(RaytracingPipelineID(), "CreateStateObject: no identifier for " + group_names[i] + ", " + what + (use_collections ? ", linked from collections." : "."));
		}
	}

	// The system gives this pipeline its default stack size; the per type maxima are kept for the additions to it.
	RaytracingPipelineInfo::StackSizes stack_sizes;
	if (config.allows_additions) {
		uint32_t group_index = 0;
		for (uint32_t i = 0; i < p_raygen_shader_indices.size(); i++) {
			ERR_FAIL_COND_V(!_raytracing_stack_size_add(state_object_properties.Get(), group_names[group_index++], stack_sizes.raygen), RaytracingPipelineID());
		}
		for (uint32_t i = 0; i < p_miss_shader_indices.size(); i++) {
			ERR_FAIL_COND_V(!_raytracing_stack_size_add(state_object_properties.Get(), group_names[group_index++], stack_sizes.miss), RaytracingPipelineID());
		}
		for (uint32_t i = 0; i < p_hit_groups.size(); i++) {
			ERR_FAIL_COND_V(!_raytracing_stack_sizes_add_hit_group(state_object_properties.Get(), group_names[group_index++], p_hit_groups[i], stack_sizes), RaytracingPipelineID());
		}
		print_verbose(vformat("D3D12: raytracing pipeline stack size %d bytes (DXR default over its shaders: %d).", state_object_properties->GetPipelineStackSize(), _raytracing_pipeline_stack_size(stack_sizes, p_max_trace_recursion_depth)));
	}

	// Bookkeep.
	RaytracingPipelineInfo *raytracing_pipeline_info = VersatileResource::allocate<RaytracingPipelineInfo>(resources_allocator);
	raytracing_pipeline_info->pso = std::move(state_object);
	raytracing_pipeline_info->layout_defining_shader_info = layout_defining_shader_info;
	raytracing_pipeline_info->shader_identifiers = std::move(shader_identifiers);
	raytracing_pipeline_info->allows_additions = config.allows_additions;
	raytracing_pipeline_info->skip_procedural_primitives = config.skip_procedural_primitives;
	raytracing_pipeline_info->max_payload_size = config.max_payload_size;
	raytracing_pipeline_info->max_attribute_size = config.max_attribute_size;
	raytracing_pipeline_info->max_recursion_depth = config.max_recursion_depth;
	raytracing_pipeline_info->group_names = std::move(group_names);
	raytracing_pipeline_info->library_names = std::move(library_names);
	raytracing_pipeline_info->stack_sizes = stack_sizes;

	return RaytracingPipelineID(raytracing_pipeline_info);
}

bool RenderingDeviceDriverD3D12::_raytracing_stack_size_add(ID3D12StateObjectProperties *p_properties, const String &p_export, uint64_t &r_max) {
	const UINT64 size = p_properties->GetShaderStackSize((LPCWSTR)p_export.utf16().ptr());
	// 0xffffffff: the shader is unknown or not fully resolved in the state object (DXR spec, GetShaderStackSize).
	ERR_FAIL_COND_V_MSG(size == 0xffffffff, false, "GetShaderStackSize failed for " + p_export + ".");
	r_max = MAX(r_max, (uint64_t)size);
	return true;
}

bool RenderingDeviceDriverD3D12::_raytracing_stack_sizes_add_hit_group(ID3D12StateObjectProperties *p_properties, const String &p_hit_group_export, const HitGroup &p_hit_group, RaytracingPipelineInfo::StackSizes &r_sizes) {
	// A hit group's shaders are queried one by one, as "hitGroupName::shaderType" (DXR spec, GetShaderStackSize).
	if (p_hit_group.closest_hit_shader_index != UINT32_MAX && !_raytracing_stack_size_add(p_properties, p_hit_group_export + "::closesthit", r_sizes.closest_hit)) {
		return false;
	}
	if (p_hit_group.any_hit_shader_index != UINT32_MAX && !_raytracing_stack_size_add(p_properties, p_hit_group_export + "::anyhit", r_sizes.any_hit)) {
		return false;
	}
	if (p_hit_group.intersection_shader_index != UINT32_MAX && !_raytracing_stack_size_add(p_properties, p_hit_group_export + "::intersection", r_sizes.intersection)) {
		return false;
	}
	return true;
}

uint64_t RenderingDeviceDriverD3D12::_raytracing_pipeline_stack_size(const RaytracingPipelineInfo::StackSizes &p_sizes, uint32_t p_max_recursion_depth) {
	// DXR spec, "Default pipeline stack size", without callable shaders (this driver creates none):
	// RGSMax + max(CHSMax, MSMax, ISMax + AHSMax) * min(1, depth) + max(CHSMax, MSMax) * max(depth - 1, 0).
	const uint64_t closest_hit_or_miss = MAX(p_sizes.closest_hit, p_sizes.miss);
	const uint64_t first_level = MAX(closest_hit_or_miss, p_sizes.intersection + p_sizes.any_hit);
	return p_sizes.raygen + first_level * MIN(p_max_recursion_depth, 1u) + closest_hit_or_miss * (p_max_recursion_depth > 1 ? p_max_recursion_depth - 1 : 0);
}

bool RenderingDeviceDriverD3D12::raytracing_pipeline_can_add_hit_groups(RaytracingPipelineID p_pipeline) {
	return p_pipeline && ((const RaytracingPipelineInfo *)p_pipeline.id)->allows_additions;
}

// Raytracing export names are made from what they name, never from a position. A driver's cache of compiled shaders
// recognizes a state object or a collection by its description, export names included: on an Arc Pro B50 (driver
// 32.0.101.9175), a collection named after its rank in an addition was compiled again whenever the load order moved it
// (2-8 s each, Terrain3D's 15 s), and the same collection under the same name came back in milliseconds. A name must be
// unique in the whole state object, its additions included (DXR spec): content met twice gets a counter.
uint64_t RenderingDeviceDriverD3D12::_raytracing_bytecode_hash(const Vector<uint8_t> &p_bytecode) {
	const uint64_t low = hash_murmur3_buffer(p_bytecode.ptr(), p_bytecode.size(), 0x9e3779b9);
	const uint64_t high = hash_murmur3_buffer(p_bytecode.ptr(), p_bytecode.size(), 0x85ebca6b);
	return (high << 32) | low;
}

uint64_t RenderingDeviceDriverD3D12::_raytracing_hit_group_hash(const HitGroup &p_hit_group, const LocalVector<uint64_t> &p_shader_hashes) {
	uint64_t hash = hash64_murmur3_64(p_hit_group.intersection_shader_index != UINT32_MAX ? 1 : 0, 0x2545f4914f6cdd1d);
	const uint32_t stages[3] = { p_hit_group.closest_hit_shader_index, p_hit_group.any_hit_shader_index, p_hit_group.intersection_shader_index };
	for (uint32_t index : stages) {
		hash = hash64_murmur3_64(index != UINT32_MAX ? p_shader_hashes[index] : 0, hash);
	}
	return hash;
}

String RenderingDeviceDriverD3D12::_raytracing_export_name(const char *p_prefix, uint64_t p_hash, HashSet<String> &r_used) {
	const String name = String(p_prefix) + "_" + String::num_uint64(p_hash, 16).lpad(16, "0");
	String unique = name;
	for (uint32_t count = 1; r_used.has(unique); count++) {
		unique = name + "_" + itos(count);
	}
	r_used.insert(unique);
	return unique;
}

void RenderingDeviceDriverD3D12::_raytracing_collection_create(uint32_t p_index, RaytracingCollectionBuild *p_build) {
	ComPtr<ID3D12Device5> device_5;
	device->QueryInterface(device_5.GetAddressOf());

	if (p_index >= p_build->hit_groups.size()) {
		// A new pipeline's ray generation or miss shader alone, under the export name the pipeline queries it by.
		const uint32_t shader_index = (*p_build->library_shader_indices)[p_index - p_build->hit_groups.size()];
		CD3DX12_STATE_OBJECT_DESC collection_desc(D3D12_STATE_OBJECT_TYPE_COLLECTION);
		const Vector<uint8_t> &bytecode = (*p_build->shader_bytecodes)[shader_index];
		CD3DX12_DXIL_LIBRARY_SUBOBJECT *dxil_library_subobject = collection_desc.CreateSubobject<CD3DX12_DXIL_LIBRARY_SUBOBJECT>();
		D3D12_SHADER_BYTECODE d3d12_shader_bytecode = { bytecode.ptr(), (SIZE_T)bytecode.size() };
		dxil_library_subobject->SetDXILLibrary(&d3d12_shader_bytecode);
		dxil_library_subobject->DefineExport((LPCWSTR)(*p_build->library_export_names)[shader_index].utf16().ptr(), L"main");
		if (p_index == p_build->hit_groups.size() && p_build->empty_hit_groups) {
			for (uint32_t i = 0; i < p_build->empty_hit_groups->size(); i++) {
				CD3DX12_HIT_GROUP_SUBOBJECT *hit_group_subobject = collection_desc.CreateSubobject<CD3DX12_HIT_GROUP_SUBOBJECT>();
				hit_group_subobject->SetHitGroupExport((LPCWSTR)(*p_build->empty_hit_group_names)[i].utf16().ptr());
				hit_group_subobject->SetHitGroupType((*p_build->empty_hit_groups)[i].intersection_shader_index != UINT32_MAX ? D3D12_HIT_GROUP_TYPE_PROCEDURAL_PRIMITIVE : D3D12_HIT_GROUP_TYPE_TRIANGLES);
			}
		}
		_raytracing_state_object_add_configs(collection_desc, *p_build->base);
		const uint64_t compile_begin = OS::get_singleton()->get_ticks_usec();
		p_build->results[p_index] = device_5->CreateStateObject(collection_desc, IID_PPV_ARGS(p_build->collections[p_index].GetAddressOf()));
		p_build->compile_usec[p_index] = OS::get_singleton()->get_ticks_usec() - compile_begin;
		if (SUCCEEDED(p_build->results[p_index]) && !(*p_build->shader_names)[shader_index].is_empty()) {
			_set_object_name(p_build->collections[p_index].Get(), (*p_build->shader_names)[shader_index]);
		}
		return;
	}

	const HitGroup &hit_group = p_build->hit_groups[p_index];
	CD3DX12_STATE_OBJECT_DESC collection_desc(D3D12_STATE_OBJECT_TYPE_COLLECTION);

	// Its own library per shader, exported under its hit group's name and stage: a shader several hit groups share (the
	// base's any-hit) is in each of their collections, and an export name must be unique in the whole state object.
	const String &hit_group_name = (*p_build->hit_group_names)[p_index];
	auto add_library = [&](uint32_t p_shader_index, const char *p_stage) -> String {
		const Vector<uint8_t> &bytecode = (*p_build->shader_bytecodes)[p_shader_index];
		CD3DX12_DXIL_LIBRARY_SUBOBJECT *dxil_library_subobject = collection_desc.CreateSubobject<CD3DX12_DXIL_LIBRARY_SUBOBJECT>();
		D3D12_SHADER_BYTECODE d3d12_shader_bytecode = { bytecode.ptr(), (SIZE_T)bytecode.size() };
		dxil_library_subobject->SetDXILLibrary(&d3d12_shader_bytecode);
		const String export_name = hit_group_name + "_" + p_stage;
		dxil_library_subobject->DefineExport((LPCWSTR)export_name.utf16().ptr(), L"main");
		return export_name;
	};

	CD3DX12_HIT_GROUP_SUBOBJECT *hit_group_subobject = collection_desc.CreateSubobject<CD3DX12_HIT_GROUP_SUBOBJECT>();
	hit_group_subobject->SetHitGroupExport((LPCWSTR)hit_group_name.utf16().ptr());
	hit_group_subobject->SetHitGroupType(hit_group.intersection_shader_index != UINT32_MAX ? D3D12_HIT_GROUP_TYPE_PROCEDURAL_PRIMITIVE : D3D12_HIT_GROUP_TYPE_TRIANGLES);
	if (hit_group.closest_hit_shader_index != UINT32_MAX) {
		hit_group_subobject->SetClosestHitShaderImport((LPCWSTR)add_library(hit_group.closest_hit_shader_index, "closest_hit").utf16().ptr());
	}
	if (hit_group.any_hit_shader_index != UINT32_MAX) {
		hit_group_subobject->SetAnyHitShaderImport((LPCWSTR)add_library(hit_group.any_hit_shader_index, "any_hit").utf16().ptr());
	}
	if (hit_group.intersection_shader_index != UINT32_MAX) {
		hit_group_subobject->SetIntersectionShaderImport((LPCWSTR)add_library(hit_group.intersection_shader_index, "intersection").utf16().ptr());
	}

	// Every dependency resolved in the collection (its configs and global root signature, the pipeline's), so that the
	// driver compiles it now; with ALLOW_STATE_OBJECT_ADDITIONS, as the pipeline that imports it (DXR spec,
	// D3D12_STATE_OBJECT_FLAGS).
	_raytracing_state_object_add_configs(collection_desc, *p_build->base);

	const uint64_t compile_begin = OS::get_singleton()->get_ticks_usec();
	p_build->results[p_index] = device_5->CreateStateObject(collection_desc, IID_PPV_ARGS(p_build->collections[p_index].GetAddressOf()));
	p_build->compile_usec[p_index] = OS::get_singleton()->get_ticks_usec() - compile_begin;

	// Named after its closest hit's shader (the material's, set by the caller), as DRED and PIX show it.
	const uint32_t named_index = hit_group.closest_hit_shader_index != UINT32_MAX ? hit_group.closest_hit_shader_index : hit_group.any_hit_shader_index;
	if (SUCCEEDED(p_build->results[p_index]) && named_index != UINT32_MAX && !(*p_build->shader_names)[named_index].is_empty()) {
		_set_object_name(p_build->collections[p_index].Get(), (*p_build->shader_names)[named_index]);
	}
}

RDD::RaytracingPipelineID RenderingDeviceDriverD3D12::raytracing_pipeline_add_hit_groups(RaytracingPipelineID p_pipeline, VectorView<PipelineShader> p_shaders, VectorView<HitGroup> p_hit_groups) {
	const RaytracingPipelineInfo *base = (const RaytracingPipelineInfo *)p_pipeline.id;
	ERR_FAIL_COND_V(!base || !base->allows_additions, RaytracingPipelineID());

	// Every name the grown state object already exports: the addition's must differ from them.
	HashSet<String> used_names;
	for (const String &name : base->group_names) {
		used_names.insert(name);
	}
	for (const String &name : base->library_names) {
		used_names.insert(name);
	}
	// GODOT_D3D12_RT_COLLECTIONS=0: every hit group compiled by the AddToStateObject call, on one thread (comparisons).
	static const bool collections_disabled = OS::get_singleton()->get_environment("GODOT_D3D12_RT_COLLECTIONS") == "0";
	const bool use_collections = !collections_disabled && p_hit_groups.size() > 1 && WorkerThreadPool::get_singleton() && WorkerThreadPool::get_singleton()->get_thread_count() > 1;
	CD3DX12_STATE_OBJECT_DESC addition_desc(D3D12_STATE_OBJECT_TYPE_RAYTRACING_PIPELINE);
	LocalVector<Vector<uint8_t>> shader_bytecodes; // Alive until the state objects are made: the descs point to them.
	LocalVector<uint64_t> shader_hashes;
	LocalVector<String> shader_names;
	LocalVector<String> library_names; // Per shader, without collections.
	uint32_t max_payload_size_in_bytes = 0;
	uint32_t max_attribute_size_in_bytes = 0;

	for (uint32_t i = 0; i < p_shaders.size(); i++) {
		const PipelineShader &shader = p_shaders[i];
		const ShaderInfo *shader_info_in = (const ShaderInfo *)shader.shader.id;
		shader_names.push_back(shader_info_in->name);

		const Vector<uint8_t> *shader_bytecode_ptr = shader_info_in->stages_bytecode.getptr(shader.shader_stage);
		ERR_FAIL_NULL_V(shader_bytecode_ptr, RaytracingPipelineID());
		Vector<uint8_t> shader_bytecode = *shader_bytecode_ptr;
		bool ok = _shader_apply_specialization_constants(shader_info_in, shader.specialization_constants, shader.shader_stage, shader_bytecode);
		ERR_FAIL_COND_V(!ok, RaytracingPipelineID());
		shader_hashes.push_back(_raytracing_bytecode_hash(shader_bytecode));

		if (!use_collections) {
			CD3DX12_DXIL_LIBRARY_SUBOBJECT *dxil_library_subobject = addition_desc.CreateSubobject<CD3DX12_DXIL_LIBRARY_SUBOBJECT>();
			D3D12_SHADER_BYTECODE d3d12_shader_bytecode = { shader_bytecode.ptr(), (SIZE_T)shader_bytecode.size() };
			dxil_library_subobject->SetDXILLibrary(&d3d12_shader_bytecode);
			const String export_name = _raytracing_export_name("lib", shader_hashes[i], used_names);
			dxil_library_subobject->DefineExport((LPCWSTR)export_name.utf16().ptr(), L"main");
			library_names.push_back(export_name);
		}
		shader_bytecodes.push_back(std::move(shader_bytecode));

		const ShaderInfo::ShaderConfig *shader_config = shader_info_in->stages_shader_config.getptr(shader.shader_stage);
		if (shader_config) {
			max_payload_size_in_bytes = MAX(max_payload_size_in_bytes, shader_config->payload_size_in_bytes);
			max_attribute_size_in_bytes = MAX(max_attribute_size_in_bytes, shader_config->attribute_size_in_bytes);
		}
	}
	max_attribute_size_in_bytes = STEPIFY(max_attribute_size_in_bytes, raytracing_capabilities.attribute_size_granularity);
	if (max_payload_size_in_bytes > base->max_payload_size || max_attribute_size_in_bytes > base->max_attribute_size) {
		// An addition declares the pipeline's shader config: the caller makes the whole pipeline again.
		print_verbose(vformat("D3D12: hit groups not added to a raytracing pipeline: payload %d / attribute %d bytes, the pipeline's are %d / %d.", max_payload_size_in_bytes, max_attribute_size_in_bytes, base->max_payload_size, base->max_attribute_size));
		return RaytracingPipelineID();
	}
	if (base->skip_procedural_primitives) {
		for (uint32_t i = 0; i < p_hit_groups.size(); i++) {
			if (p_hit_groups[i].intersection_shader_index != UINT32_MAX) {
				// Its pipeline config skips procedural primitives, and an addition keeps the pipeline config (DXR spec,
				// AddToStateObject): the caller makes the whole pipeline again, without the flag.
				print_verbose("D3D12: a procedural hit group is not added to a raytracing pipeline that skips procedural primitives.");
				return RaytracingPipelineID();
			}
		}
	}

	TightLocalVector<String> group_names;
	group_names = base->group_names;
	TightLocalVector<String> all_library_names;
	all_library_names = base->library_names;
	for (const String &name : library_names) {
		all_library_names.push_back(name);
	}

	LocalVector<String> hit_group_names;
	for (uint32_t i = 0; i < p_hit_groups.size(); i++) {
		hit_group_names.push_back(_raytracing_export_name("hg", _raytracing_hit_group_hash(p_hit_groups[i], shader_hashes), used_names));
		if (use_collections) {
			// _raytracing_collection_create()'s library names.
			const HitGroup &hit_group = p_hit_groups[i];
			const uint32_t stages[3] = { hit_group.closest_hit_shader_index, hit_group.any_hit_shader_index, hit_group.intersection_shader_index };
			const char *stage_names[3] = { "closest_hit", "any_hit", "intersection" };
			for (uint32_t s = 0; s < 3; s++) {
				if (stages[s] != UINT32_MAX) {
					all_library_names.push_back(hit_group_names[i] + "_" + stage_names[s]);
				}
			}
		}
	}

	if (use_collections) {
		// Each hit group compiled by the driver on a thread of its own, as a collection: the addition then only links them
		// (DXR spec, "Collection state object", "AddToStateObject"). One call compiling them all ran on one thread for
		// seconds when a zone brought dozens of materials.
		RaytracingCollectionBuild build;
		build.base = base;
		build.hit_group_names = &hit_group_names;
		build.hit_groups = p_hit_groups;
		build.shader_bytecodes = &shader_bytecodes;
		build.shader_names = &shader_names;
		build.collections.resize(p_hit_groups.size());
		build.results.resize(p_hit_groups.size());
		build.compile_usec.resize(p_hit_groups.size());
		const uint64_t collections_begin = OS::get_singleton()->get_ticks_usec();
		// In the compilation pool, which leaves a quarter of the cores to the rest of the machine (RenderingCompilationPool).
		WorkerThreadPool *pool = RenderingCompilationPool::get();
		const int collection_tasks = MIN((int)p_hit_groups.size(), pool->get_thread_count());
		WorkerThreadPool::GroupID group = pool->add_template_group_task(this, &RenderingDeviceDriverD3D12::_raytracing_collection_create, &build, p_hit_groups.size(), collection_tasks, true, SNAME("D3D12 raytracing collection compile"));
		pool->wait_for_group_task_completion(group);
		for (uint32_t i = 0; i < p_hit_groups.size(); i++) {
			if (FAILED(build.results[i])) {
				_report_device_removed("CreateStateObject (collection)");
				ERR_FAIL_V_MSG(RaytracingPipelineID(), "CreateStateObject failed for a raytracing collection with error " + vformat("0x%08ux", (uint64_t)build.results[i]) + ".");
			}
			CD3DX12_EXISTING_COLLECTION_SUBOBJECT *collection_subobject = addition_desc.CreateSubobject<CD3DX12_EXISTING_COLLECTION_SUBOBJECT>();
			collection_subobject->SetExistingCollection(build.collections[i].Get());
			group_names.push_back(hit_group_names[i]);
		}
		print_verbose(vformat("D3D12: %d raytracing collections compiled in %d ms.", p_hit_groups.size(), int((OS::get_singleton()->get_ticks_usec() - collections_begin) / 1000)));
		if (OS::get_singleton()->is_stdout_verbose()) {
			// The addition waits for the slowest: name each one's driver compilation time.
			for (uint32_t i = 0; i < p_hit_groups.size(); i++) {
				const HitGroup &hit_group = p_hit_groups[i];
				const uint32_t named_index = hit_group.closest_hit_shader_index != UINT32_MAX ? hit_group.closest_hit_shader_index : hit_group.any_hit_shader_index;
				const String name = named_index != UINT32_MAX && !shader_names[named_index].is_empty() ? shader_names[named_index] : String("unnamed");
				print_line(vformat("D3D12: raytracing collection %d (%s): driver compile %d ms.", i, name, int(build.compile_usec[i] / 1000)));
			}
		}
	}

	for (uint32_t i = 0; i < p_hit_groups.size() && !use_collections; i++) {
		const HitGroup &hit_group = p_hit_groups[i];
		CD3DX12_HIT_GROUP_SUBOBJECT *hit_group_subobject = addition_desc.CreateSubobject<CD3DX12_HIT_GROUP_SUBOBJECT>();
		const String &hit_group_export_name = hit_group_names[i];
		hit_group_subobject->SetHitGroupExport((LPCWSTR)hit_group_export_name.utf16().ptr());
		hit_group_subobject->SetHitGroupType(hit_group.intersection_shader_index != UINT32_MAX ? D3D12_HIT_GROUP_TYPE_PROCEDURAL_PRIMITIVE : D3D12_HIT_GROUP_TYPE_TRIANGLES);
		if (hit_group.closest_hit_shader_index != UINT32_MAX) {
			hit_group_subobject->SetClosestHitShaderImport((LPCWSTR)library_names[hit_group.closest_hit_shader_index].utf16().ptr());
		}
		if (hit_group.any_hit_shader_index != UINT32_MAX) {
			hit_group_subobject->SetAnyHitShaderImport((LPCWSTR)library_names[hit_group.any_hit_shader_index].utf16().ptr());
		}
		if (hit_group.intersection_shader_index != UINT32_MAX) {
			hit_group_subobject->SetIntersectionShaderImport((LPCWSTR)library_names[hit_group.intersection_shader_index].utf16().ptr());
		}
		group_names.push_back(hit_group_export_name);
	}

	// The same configs and global root signature as the pipeline it grows (DXR spec, AddToStateObject).
	_raytracing_state_object_add_configs(addition_desc, *base);

	ComPtr<ID3D12Device7> device_7;
	device->QueryInterface(device_7.GetAddressOf());
	ERR_FAIL_NULL_V(device_7, RaytracingPipelineID());
	ComPtr<ID3D12StateObject> state_object;
	const uint64_t addition_begin = OS::get_singleton()->get_ticks_usec();
	HRESULT hr = device_7->AddToStateObject(addition_desc, base->pso.Get(), IID_PPV_ARGS(state_object.GetAddressOf()));
	if (FAILED(hr)) {
		_report_device_removed("AddToStateObject");
		ERR_FAIL_V_MSG(RaytracingPipelineID(), "AddToStateObject failed with error " + vformat("0x%08ux", (uint64_t)hr) + ".");
	}
	print_verbose(vformat("D3D12: %d hit groups added to a raytracing pipeline (%s) in %d ms.", p_hit_groups.size(), use_collections ? "collections" : "DXIL libraries", int((OS::get_singleton()->get_ticks_usec() - addition_begin) / 1000)));

	// Every identifier queried from the grown state object: the base's point into the base, which may be freed first.
	ComPtr<ID3D12StateObjectProperties> state_object_properties;
	state_object->QueryInterface(state_object_properties.GetAddressOf());
	TightLocalVector<const void *> shader_identifiers;
	shader_identifiers.resize(group_names.size());
	for (uint32_t i = 0; i < group_names.size(); i++) {
		shader_identifiers[i] = state_object_properties->GetShaderIdentifier((LPCWSTR)group_names[i].utf16().ptr());
		ERR_FAIL_NULL_V_MSG(shader_identifiers[i], RaytracingPipelineID(), "AddToStateObject: no identifier for " + group_names[i] + ".");
	}

	// The grown state object starts with its parent's pipeline stack size (DXR spec, AddToStateObject), computed by the
	// system from the parent's shaders only. An added hit group that needs more stack than that would overflow it, and
	// exceeding the stack size removes the device (DXR spec, "Pipeline stack limit behavior"): set it again to the default
	// over every shader of the grown pipeline, before any command list uses it. Never smaller than the inherited size.
	RaytracingPipelineInfo::StackSizes stack_sizes = base->stack_sizes;
	for (uint32_t i = 0; i < p_hit_groups.size(); i++) {
		ERR_FAIL_COND_V(!_raytracing_stack_sizes_add_hit_group(state_object_properties.Get(), hit_group_names[i], p_hit_groups[i], stack_sizes), RaytracingPipelineID());
	}
	const uint64_t inherited_stack_size = state_object_properties->GetPipelineStackSize();
	const uint64_t required_stack_size = _raytracing_pipeline_stack_size(stack_sizes, base->max_recursion_depth);
	if (required_stack_size > inherited_stack_size) {
		state_object_properties->SetPipelineStackSize(required_stack_size);
	}
	print_verbose(vformat("D3D12: raytracing pipeline stack size: inherited %d bytes, the added hit groups need %d (%s).", inherited_stack_size, required_stack_size, required_stack_size > inherited_stack_size ? "grown" : "kept"));

	RaytracingPipelineInfo *raytracing_pipeline_info = VersatileResource::allocate<RaytracingPipelineInfo>(resources_allocator);
	raytracing_pipeline_info->pso = std::move(state_object);
	raytracing_pipeline_info->layout_defining_shader_info = base->layout_defining_shader_info;
	raytracing_pipeline_info->shader_identifiers = std::move(shader_identifiers);
	raytracing_pipeline_info->allows_additions = true;
	raytracing_pipeline_info->skip_procedural_primitives = base->skip_procedural_primitives;
	raytracing_pipeline_info->max_payload_size = base->max_payload_size;
	raytracing_pipeline_info->max_attribute_size = base->max_attribute_size;
	raytracing_pipeline_info->max_recursion_depth = base->max_recursion_depth;
	raytracing_pipeline_info->group_names = std::move(group_names);
	raytracing_pipeline_info->library_names = std::move(all_library_names);
	raytracing_pipeline_info->stack_sizes = stack_sizes;
	return RaytracingPipelineID(raytracing_pipeline_info);
}

void RenderingDeviceDriverD3D12::raytracing_pipeline_free(RDD::RaytracingPipelineID p_pipeline) {
	const RaytracingPipelineInfo *raytracing_pipeline_info = (const RaytracingPipelineInfo *)p_pipeline.id;
	VersatileResource::free(resources_allocator, raytracing_pipeline_info);
}

bool RenderingDeviceDriverD3D12::raytracing_pipeline_get_shader_group_handles(RaytracingPipelineID p_pipeline, uint32_t p_group_index_offset, VectorView<uint32_t> p_group_indices, uint8_t *r_data, uint32_t p_data_stride_bytes) {
	const RaytracingPipelineInfo *raytracing_pipeline_info = (const RaytracingPipelineInfo *)p_pipeline.id;

	for (uint32_t i = 0; i < p_group_indices.size(); i++) {
		uint32_t group_index = p_group_index_offset + p_group_indices[i];
#ifdef DEBUG_ENABLED
		ERR_FAIL_COND_V_MSG(group_index >= raytracing_pipeline_info->shader_identifiers.size(), false, "Shader group index is out of bounds.");
#endif
		memcpy(r_data, raytracing_pipeline_info->shader_identifiers[group_index], D3D12_SHADER_IDENTIFIER_SIZE_IN_BYTES);
		r_data += p_data_stride_bytes;
	}

	return true;
}

// ----- COMMANDS -----

void RenderingDeviceDriverD3D12::_command_build_blas(CommandBufferID p_cmd_buffer, const AccelerationStructureInfo *p_acceleration_structure_info, BufferID p_scratch_buffer, uint64_t p_scratch_offset, bool p_update) {
	CommandBufferInfo *cmd_buffer_info = (CommandBufferInfo *)p_cmd_buffer.id;
	const BufferInfo *scratch_buffer_info = (const BufferInfo *)p_scratch_buffer.id;

	// A copy: the render graph may record two builds of one structure in a frame, on two threads.
	D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC build_desc = p_acceleration_structure_info->build_desc;
	DEV_ASSERT(p_scratch_offset % D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BYTE_ALIGNMENT == 0);
	build_desc.ScratchAccelerationStructureData = scratch_buffer_info->gpu_virtual_address + p_scratch_offset;
	if (p_update) {
		// A refit in place: the structure is its own source.
		build_desc.Inputs.Flags |= D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PERFORM_UPDATE;
		build_desc.SourceAccelerationStructureData = build_desc.DestAccelerationStructureData;
	}

	if (!barrier_capabilities.enhanced_barriers_supported) {
		for (BufferInfo *input_buffer_info : p_acceleration_structure_info->input_buffer_infos) {
			_resource_transition_batch(cmd_buffer_info, input_buffer_info, 0, 1, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
		}

		BufferInfo *acceleration_structure_buffer_info = (BufferInfo *)p_acceleration_structure_info->buffer.id;
		_resource_transition_batch(cmd_buffer_info, acceleration_structure_buffer_info, 0, 1, D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE);
		_resource_transitions_flush(cmd_buffer_info);
	}

	cmd_buffer_info->cmd_list_4->BuildRaytracingAccelerationStructure(&build_desc, 0, nullptr);
}

void RenderingDeviceDriverD3D12::command_build_blas(CommandBufferID p_cmd_buffer, AccelerationStructureID p_acceleration_structure, BufferID p_scratch_buffer, uint64_t p_scratch_offset) {
	_command_build_blas(p_cmd_buffer, (const AccelerationStructureInfo *)p_acceleration_structure.id, p_scratch_buffer, p_scratch_offset, false);
}

void RenderingDeviceDriverD3D12::command_build_opacity_micromap(CommandBufferID p_cmd_buffer, AccelerationStructureID p_opacity_micromap, BufferID p_scratch_buffer, uint64_t p_scratch_offset) {
	// The same call, stage and accesses as an acceleration structure's build (the graph's barriers cover it as one).
	command_build_blas(p_cmd_buffer, p_opacity_micromap, p_scratch_buffer, p_scratch_offset);
}

void RenderingDeviceDriverD3D12::command_update_blas(CommandBufferID p_cmd_buffer, AccelerationStructureID p_acceleration_structure, BufferID p_scratch_buffer, uint64_t p_scratch_offset) {
	const AccelerationStructureInfo *acceleration_structure_info = (const AccelerationStructureInfo *)p_acceleration_structure.id;
	ERR_FAIL_COND_MSG(!(acceleration_structure_info->build_desc.Inputs.Flags & D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_ALLOW_UPDATE), "A BLAS can only be refitted if it was created with ACCELERATION_STRUCTURE_ALLOW_UPDATE_BIT.");
	_command_build_blas(p_cmd_buffer, acceleration_structure_info, p_scratch_buffer, p_scratch_offset, true);
}

void RenderingDeviceDriverD3D12::command_write_blas_compacted_sizes(CommandBufferID p_cmd_buffer, QueryPoolID p_pool_id, VectorView<AccelerationStructureID> p_blases) {
	CommandBufferInfo *cmd_buffer_info = (CommandBufferInfo *)p_cmd_buffer.id;
	const CompactedSizeQueryPoolInfo *pool_info = (const CompactedSizeQueryPoolInfo *)p_pool_id.id;
	BufferInfo *sizes_buffer_info = (BufferInfo *)pool_info->sizes_buffer.id;
	BufferInfo *readback_buffer_info = (BufferInfo *)pool_info->readback_buffer.id;
	ERR_FAIL_COND(p_blases.size() == 0 || p_blases.size() > pool_info->query_count);

	thread_local LocalVector<D3D12_GPU_VIRTUAL_ADDRESS> addresses;
	addresses.resize(p_blases.size());
	for (uint32_t i = 0; i < p_blases.size(); i++) {
		const AccelerationStructureInfo *blas_info = (const AccelerationStructureInfo *)p_blases[i].id;
		addresses[i] = blas_info->build_desc.DestAccelerationStructureData;
		if (!barrier_capabilities.enhanced_barriers_supported) {
			// With the UAV barrier that a structure just built needs.
			_resource_transition_batch(cmd_buffer_info, (BufferInfo *)blas_info->buffer.id, 0, 1, D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE);
		}
	}
	if (!barrier_capabilities.enhanced_barriers_supported) {
		_resource_transition_batch(cmd_buffer_info, sizes_buffer_info, 0, 1, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
		_resource_transitions_flush(cmd_buffer_info);
	}

	D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_DESC postbuild_info_desc = {};
	postbuild_info_desc.DestBuffer = sizes_buffer_info->gpu_virtual_address;
	postbuild_info_desc.InfoType = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_COMPACTED_SIZE;
	cmd_buffer_info->cmd_list_4->EmitRaytracingAccelerationStructurePostbuildInfo(&postbuild_info_desc, addresses.size(), addresses.ptr());

	if (barrier_capabilities.enhanced_barriers_supported) {
		D3D12_BUFFER_BARRIER buffer_barrier = {};
		buffer_barrier.SyncBefore = D3D12_BARRIER_SYNC_EMIT_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO;
		buffer_barrier.SyncAfter = D3D12_BARRIER_SYNC_COPY;
		buffer_barrier.AccessBefore = D3D12_BARRIER_ACCESS_UNORDERED_ACCESS;
		buffer_barrier.AccessAfter = D3D12_BARRIER_ACCESS_COPY_SOURCE;
		buffer_barrier.pResource = sizes_buffer_info->resource;
		buffer_barrier.Offset = 0;
		buffer_barrier.Size = UINT64_MAX;
		D3D12_BARRIER_GROUP barrier_group = {};
		barrier_group.Type = D3D12_BARRIER_TYPE_BUFFER;
		barrier_group.NumBarriers = 1;
		barrier_group.pBufferBarriers = &buffer_barrier;
		cmd_buffer_info->cmd_list_7->Barrier(1, &barrier_group);
	} else {
		_resource_transition_batch(cmd_buffer_info, sizes_buffer_info, 0, 1, D3D12_RESOURCE_STATE_COPY_SOURCE);
		_resource_transitions_flush(cmd_buffer_info);
	}
	cmd_buffer_info->cmd_list->CopyBufferRegion(readback_buffer_info->resource, 0, sizes_buffer_info->resource, 0, sizeof(uint64_t) * p_blases.size());
}

void RenderingDeviceDriverD3D12::command_compact_blas(CommandBufferID p_cmd_buffer, AccelerationStructureID p_source, AccelerationStructureID p_destination) {
	CommandBufferInfo *cmd_buffer_info = (CommandBufferInfo *)p_cmd_buffer.id;
	const AccelerationStructureInfo *source_info = (const AccelerationStructureInfo *)p_source.id;
	const AccelerationStructureInfo *destination_info = (const AccelerationStructureInfo *)p_destination.id;

	if (!barrier_capabilities.enhanced_barriers_supported) {
		_resource_transition_batch(cmd_buffer_info, (BufferInfo *)source_info->buffer.id, 0, 1, D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE);
		_resource_transition_batch(cmd_buffer_info, (BufferInfo *)destination_info->buffer.id, 0, 1, D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE);
		_resource_transitions_flush(cmd_buffer_info);
	}

	cmd_buffer_info->cmd_list_4->CopyRaytracingAccelerationStructure(destination_info->build_desc.DestAccelerationStructureData, source_info->build_desc.DestAccelerationStructureData, D3D12_RAYTRACING_ACCELERATION_STRUCTURE_COPY_MODE_COMPACT);
}

void RenderingDeviceDriverD3D12::command_build_tlas(CommandBufferID p_cmd_buffer, AccelerationStructureID p_acceleration_structure, BufferID p_scratch_buffer, uint64_t p_scratch_offset, BufferID p_instance_buffer, uint32_t p_instance_offset, uint32_t p_instance_count, VectorView<AccelerationStructureID> p_blases) {
	CommandBufferInfo *cmd_buffer_info = (CommandBufferInfo *)p_cmd_buffer.id;

	const AccelerationStructureInfo *acceleration_structure_info = (const AccelerationStructureInfo *)p_acceleration_structure.id;
	const BufferInfo *scratch_buffer_info = (const BufferInfo *)p_scratch_buffer.id;
	const BufferInfo *instance_buffer_info = (const BufferInfo *)p_instance_buffer.id;

	D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC build_desc = acceleration_structure_info->build_desc; // A copy, as in _command_build_blas().
	build_desc.Inputs.NumDescs = p_instance_count;
	build_desc.Inputs.InstanceDescs = instance_buffer_info->gpu_virtual_address + p_instance_offset;
	DEV_ASSERT(p_scratch_offset % D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BYTE_ALIGNMENT == 0);
	build_desc.ScratchAccelerationStructureData = scratch_buffer_info->gpu_virtual_address + p_scratch_offset;

	if (!barrier_capabilities.enhanced_barriers_supported) {
		for (uint32_t i = 0; i < p_blases.size(); i++) {
			AccelerationStructureInfo *blas_info = (AccelerationStructureInfo *)p_blases[i].id;
			BufferInfo *blas_buffer_info = (BufferInfo *)blas_info->buffer.id;
			_resource_transition_batch(cmd_buffer_info, blas_buffer_info, 0, 1, D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE);
		}
		// Instances a shader wrote (tlas_build_from_buffer()); an upload heap's GENERIC_READ already includes this state.
		_resource_transition_batch(cmd_buffer_info, (BufferInfo *)instance_buffer_info, 0, 1, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);

		BufferInfo *acceleration_structure_buffer_info = (BufferInfo *)acceleration_structure_info->buffer.id;
		_resource_transition_batch(cmd_buffer_info, acceleration_structure_buffer_info, 0, 1, D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE);
		_resource_transitions_flush(cmd_buffer_info);
	}

	cmd_buffer_info->cmd_list_4->BuildRaytracingAccelerationStructure(&build_desc, 0, nullptr);

	if (!barrier_capabilities.enhanced_barriers_supported) {
		// Legacy barriers: the DXR samples' UAV barrier on the TLAS itself (a NULL UAV barrier did not order the next
		// DispatchRays on Intel; INTEL-D3D12-AS-BUILD-BARRIER-WA.md). Enhanced barriers get theirs in command_pipeline_barrier().
		const D3D12_RESOURCE_BARRIER uav_barrier = CD3DX12_RESOURCE_BARRIER::UAV(((const BufferInfo *)acceleration_structure_info->buffer.id)->resource);
		cmd_buffer_info->cmd_list->ResourceBarrier(1, &uav_barrier);
	}
}

void RenderingDeviceDriverD3D12::command_bind_raytracing_pipeline(CommandBufferID p_cmd_buffer, RaytracingPipelineID p_pipeline) {
	CommandBufferInfo *cmd_buf_info = (CommandBufferInfo *)p_cmd_buffer.id;

	const RaytracingPipelineInfo *pipeline_info = (const RaytracingPipelineInfo *)p_pipeline.id;
	const ShaderInfo *shader_info_in = pipeline_info->layout_defining_shader_info;

	if (cmd_buf_info->raytracing_pso != pipeline_info->pso.Get()) {
		cmd_buf_info->cmd_list_4->SetPipelineState1(pipeline_info->pso.Get());

		cmd_buf_info->graphics_pso = nullptr;
		cmd_buf_info->compute_pso = nullptr;
		cmd_buf_info->raytracing_pso = pipeline_info->pso.Get();
	}

	if (cmd_buf_info->compute_root_signature_crc != shader_info_in->root_signature_crc) {
		// The heaps first: D3D12 requires them before a root signature that indexes them directly (bindless).
		_command_check_descriptor_sets(p_cmd_buffer);
		cmd_buf_info->cmd_list->SetComputeRootSignature(shader_info_in->root_signature.Get());
		cmd_buf_info->compute_root_signature_crc = shader_info_in->root_signature_crc;
	}
}

void RenderingDeviceDriverD3D12::command_bind_raytracing_uniform_set(CommandBufferID p_cmd_buffer, UniformSetID p_uniform_set, ShaderID p_shader, uint32_t p_set_index) {
	command_bind_compute_uniform_sets(p_cmd_buffer, VectorView(p_uniform_set), p_shader, p_set_index, 1, 0);
}

D3D12_GPU_VIRTUAL_ADDRESS_RANGE RenderingDeviceDriverD3D12::_sbt_to_gpu_virtual_address_range(const ShaderBindingTable &p_sbt) {
	D3D12_GPU_VIRTUAL_ADDRESS_RANGE gpu_virtual_address_range = {};
	if (p_sbt.buffer) {
		const BufferInfo *buffer_info = (const BufferInfo *)p_sbt.buffer.id;

		gpu_virtual_address_range.StartAddress = buffer_info->gpu_virtual_address + p_sbt.offset;
		gpu_virtual_address_range.SizeInBytes = p_sbt.size;

		DEV_ASSERT((gpu_virtual_address_range.StartAddress & (D3D12_RAYTRACING_SHADER_TABLE_BYTE_ALIGNMENT - 1)) == 0 && "Shader binding table address must be aligned to API_TRAIT_SHADER_GROUP_BASE_ALIGNMENT.");
	}
	return gpu_virtual_address_range;
}

D3D12_GPU_VIRTUAL_ADDRESS_RANGE_AND_STRIDE RenderingDeviceDriverD3D12::_sbt_to_gpu_virtual_address_range_and_stride(const ShaderBindingTable &p_sbt) {
	D3D12_GPU_VIRTUAL_ADDRESS_RANGE_AND_STRIDE gpu_virtual_address_range_and_stride = {};
	if (p_sbt.buffer) {
		const BufferInfo *buffer_info = (const BufferInfo *)p_sbt.buffer.id;

		gpu_virtual_address_range_and_stride.StartAddress = buffer_info->gpu_virtual_address + p_sbt.offset;
		gpu_virtual_address_range_and_stride.SizeInBytes = p_sbt.size;
		gpu_virtual_address_range_and_stride.StrideInBytes = p_sbt.stride;

		DEV_ASSERT((gpu_virtual_address_range_and_stride.StartAddress & (D3D12_RAYTRACING_SHADER_TABLE_BYTE_ALIGNMENT - 1)) == 0 && "Shader binding table address must be aligned to API_TRAIT_SHADER_GROUP_BASE_ALIGNMENT.");
		DEV_ASSERT((gpu_virtual_address_range_and_stride.StrideInBytes & (D3D12_RAYTRACING_SHADER_RECORD_BYTE_ALIGNMENT - 1)) == 0 && "Shader binding table stride must be aligned to API_TRAIT_SHADER_GROUP_HANDLE_ALIGNMENT.");
	}
	return gpu_virtual_address_range_and_stride;
}

void RenderingDeviceDriverD3D12::command_trace_rays(CommandBufferID p_cmd_buffer, const ShaderBindingTable &p_raygen_sbt, const ShaderBindingTable &p_miss_sbt, const ShaderBindingTable &p_hit_sbt, uint32_t p_width, uint32_t p_height, uint32_t p_depth) {
	CommandBufferInfo *cmd_buffer_info = (CommandBufferInfo *)p_cmd_buffer.id;

	if (!barrier_capabilities.enhanced_barriers_supported) {
		BufferInfo *hit_sbt_buffer_info = (BufferInfo *)p_hit_sbt.buffer.id;
		_resource_transition_batch(cmd_buffer_info, hit_sbt_buffer_info, 0, 1, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
		_resource_transitions_flush(cmd_buffer_info);
	}

	D3D12_DISPATCH_RAYS_DESC desc = {};
	desc.RayGenerationShaderRecord = _sbt_to_gpu_virtual_address_range(p_raygen_sbt);
	desc.MissShaderTable = _sbt_to_gpu_virtual_address_range_and_stride(p_miss_sbt);
	desc.HitGroupTable = _sbt_to_gpu_virtual_address_range_and_stride(p_hit_sbt);
	desc.Width = p_width;
	desc.Height = p_height;
	desc.Depth = p_depth;
	cmd_buffer_info->cmd_list_4->DispatchRays(&desc);
}

/*****************/
/**** QUERIES ****/
/*****************/

// ----- TIMESTAMP -----

RDD::QueryPoolID RenderingDeviceDriverD3D12::timestamp_query_pool_create(uint32_t p_query_count) {
	ComPtr<ID3D12QueryHeap> query_heap;
	{
		D3D12_QUERY_HEAP_DESC qh_desc = {};
		qh_desc.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
		qh_desc.Count = p_query_count;
		qh_desc.NodeMask = 0;
		HRESULT res = device->CreateQueryHeap(&qh_desc, IID_PPV_ARGS(query_heap.GetAddressOf()));
		ERR_FAIL_COND_V_MSG(!SUCCEEDED(res), QueryPoolID(), "CreateQueryHeap failed with error " + vformat("0x%08ux", (uint64_t)res) + ".");
	}

	ComPtr<D3D12MA::Allocation> results_buffer_allocation;
	{
		D3D12MA::ALLOCATION_DESC allocation_desc = {};
		allocation_desc.HeapType = D3D12_HEAP_TYPE_READBACK;

		CD3DX12_RESOURCE_DESC resource_desc = CD3DX12_RESOURCE_DESC::Buffer(sizeof(uint64_t) * p_query_count);

		ComPtr<ID3D12Resource> results_buffer;
		HRESULT res = allocator->CreateResource(
				&allocation_desc,
				&resource_desc,
				D3D12_RESOURCE_STATE_COPY_DEST,
				nullptr,
				results_buffer_allocation.GetAddressOf(),
				IID_PPV_ARGS(results_buffer.GetAddressOf()));
		ERR_FAIL_COND_V_MSG(!SUCCEEDED(res), QueryPoolID(), "D3D12MA::CreateResource failed with error " + vformat("0x%08ux", (uint64_t)res) + ".");
	}

	// Bookkeep.

	TimestampQueryPoolInfo *tqp_info = VersatileResource::allocate<TimestampQueryPoolInfo>(resources_allocator);
	tqp_info->query_heap = query_heap;
	tqp_info->query_count = p_query_count;
	tqp_info->results_buffer_allocation = results_buffer_allocation;

	return RDD::QueryPoolID(tqp_info);
}

void RenderingDeviceDriverD3D12::timestamp_query_pool_free(QueryPoolID p_pool_id) {
	TimestampQueryPoolInfo *tqp_info = (TimestampQueryPoolInfo *)p_pool_id.id;
	VersatileResource::free(resources_allocator, tqp_info);
}

void RenderingDeviceDriverD3D12::timestamp_query_pool_get_results(QueryPoolID p_pool_id, uint32_t p_query_count, uint64_t *r_results) {
	TimestampQueryPoolInfo *tqp_info = (TimestampQueryPoolInfo *)p_pool_id.id;

	ID3D12Resource *results_buffer = tqp_info->results_buffer_allocation->GetResource();

	// The CPU reads the results: the read range covers them (Map, pReadRange), and nothing was written back.
	const D3D12_RANGE read_range = { 0, sizeof(uint64_t) * p_query_count };
	void *results_buffer_data = nullptr;
	HRESULT res = results_buffer->Map(0, &read_range, &results_buffer_data);
	if (!SUCCEEDED(res) || results_buffer_data == nullptr) {
		// A removed device fails here first when timestamps are on: no results rather than a read through null.
		memset(r_results, 0, sizeof(uint64_t) * p_query_count);
		ERR_FAIL_MSG("Map of the timestamp results failed with error " + vformat("0x%08ux", (uint64_t)res) + ".");
	}
	memcpy(r_results, results_buffer_data, sizeof(uint64_t) * p_query_count);
	results_buffer->Unmap(0, &VOID_RANGE);
}

uint64_t RenderingDeviceDriverD3D12::timestamp_query_result_to_time(uint64_t p_result) {
	return p_result / (double)device_limits.timestamp_frequency * 1000000000.0;
}

void RenderingDeviceDriverD3D12::command_timestamp_query_pool_reset(CommandBufferID p_cmd_buffer, QueryPoolID p_pool_id, uint32_t p_query_count) {
}

void RenderingDeviceDriverD3D12::command_timestamp_write(CommandBufferID p_cmd_buffer, QueryPoolID p_pool_id, uint32_t p_index) {
	const CommandBufferInfo *cmd_buf_info = (const CommandBufferInfo *)p_cmd_buffer.id;
	TimestampQueryPoolInfo *tqp_info = (TimestampQueryPoolInfo *)p_pool_id.id;
	ID3D12Resource *results_buffer = tqp_info->results_buffer_allocation->GetResource();
	cmd_buf_info->cmd_list->EndQuery(tqp_info->query_heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, p_index);
	cmd_buf_info->cmd_list->ResolveQueryData(tqp_info->query_heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, p_index, 1, results_buffer, p_index * sizeof(uint64_t));
}

void RenderingDeviceDriverD3D12::command_begin_label(CommandBufferID p_cmd_buffer, const char *p_label_name, const Color &p_color) {
	const CommandBufferInfo *cmd_buf_info = (const CommandBufferInfo *)p_cmd_buffer.id;
	d3d12_pix_begin_event(cmd_buf_info->cmd_list.Get(), p_color.to_argb32(), p_label_name);
}

void RenderingDeviceDriverD3D12::command_end_label(CommandBufferID p_cmd_buffer) {
	const CommandBufferInfo *cmd_buf_info = (const CommandBufferInfo *)p_cmd_buffer.id;
	d3d12_pix_end_event(cmd_buf_info->cmd_list.Get());
}

void RenderingDeviceDriverD3D12::command_insert_breadcrumb(CommandBufferID p_cmd_buffer, uint32_t p_data) {
	// TODO: Implement via DRED.
}

void *RenderingDeviceDriverD3D12::command_buffer_get_native_handle(CommandBufferID p_cmd_buffer) {
	const CommandBufferInfo *cmd_buf_info = (const CommandBufferInfo *)p_cmd_buffer.id;
	return cmd_buf_info->cmd_list.Get();
}

void RenderingDeviceDriverD3D12::command_buffer_invalidate_state_cache(CommandBufferID p_cmd_buffer) {
	// Everything the bind functions use to skip a redundant bind. Driver callbacks (such as Streamline's)
	// bind their own heaps, root signature and PSO and restore none of them.
	CommandBufferInfo *cmd_buf_info = (CommandBufferInfo *)p_cmd_buffer.id;
	cmd_buf_info->graphics_pso = nullptr;
	cmd_buf_info->compute_pso = nullptr;
	cmd_buf_info->raytracing_pso = nullptr;
	cmd_buf_info->graphics_root_signature_crc = 0;
	cmd_buf_info->compute_root_signature_crc = 0;
	cmd_buf_info->nir_graphics_runtime_data_root_param_idx = UINT32_MAX;
	cmd_buf_info->nir_compute_runtime_data_root_param_idx = UINT32_MAX;
	cmd_buf_info->pending_dyn_params = true;
	cmd_buf_info->descriptor_heaps_set = false;
}

/********************/
/**** SUBMISSION ****/
/********************/

void RenderingDeviceDriverD3D12::begin_segment(uint32_t p_frame_index, uint32_t p_frames_drawn) {
	frame_idx = p_frame_index;

	frames_drawn = p_frames_drawn;
	allocator->SetCurrentFrameIndex(p_frames_drawn);
}

void RenderingDeviceDriverD3D12::end_segment() {
	// Nothing to do: the command buffers carry their own descriptors (clear_descriptor_allocations), and with the
	// replay thread the next frame's segment is begun on the render thread before this one ends on the replay thread.
}

/**************/
/**** MISC ****/
/**************/

void RenderingDeviceDriverD3D12::_set_object_name(ID3D12Object *p_object, String p_object_name) {
	ERR_FAIL_NULL(p_object);
	int name_len = p_object_name.size();
	WCHAR *name_w = (WCHAR *)alloca(sizeof(WCHAR) * (name_len + 1));
	MultiByteToWideChar(CP_UTF8, 0, p_object_name.utf8().get_data(), -1, name_w, name_len);
	p_object->SetName(name_w);
}

void RenderingDeviceDriverD3D12::set_object_name(ObjectType p_type, ID p_driver_id, const String &p_name) {
	switch (p_type) {
		case OBJECT_TYPE_TEXTURE: {
			const TextureInfo *tex_info = (const TextureInfo *)p_driver_id.id;
			if (tex_info->owner_info.allocation) {
				_set_object_name(tex_info->resource, p_name);
			}
		} break;
		case OBJECT_TYPE_SAMPLER: {
		} break;
		case OBJECT_TYPE_BUFFER: {
			const BufferInfo *buf_info = (const BufferInfo *)p_driver_id.id;
			_set_object_name(buf_info->resource, p_name);
		} break;
		case OBJECT_TYPE_SHADER: {
			ShaderInfo *shader_info_in = (ShaderInfo *)p_driver_id.id;
			_set_object_name(shader_info_in->root_signature.Get(), p_name);
			shader_info_in->name = p_name;
		} break;
		case OBJECT_TYPE_UNIFORM_SET: {
			// Descriptor heaps are suballocated from bigger heaps and can therefore not be given unique names.
		} break;
		case OBJECT_TYPE_PIPELINE: {
			const PipelineInfo *pipeline_info = (const PipelineInfo *)p_driver_id.id;
			_set_object_name(pipeline_info->pso.Get(), p_name);
		} break;
		case OBJECT_TYPE_ACCELERATION_STRUCTURE: {
			const AccelerationStructureInfo *acceleration_structure_info = (const AccelerationStructureInfo *)p_driver_id.id;
			const BufferInfo *buffer_info = (const BufferInfo *)acceleration_structure_info->buffer.id;
			_set_object_name(buffer_info->resource, p_name);
		} break;
		case OBJECT_TYPE_RAYTRACING_PIPELINE: {
			const RaytracingPipelineInfo *pipeline_info = (const RaytracingPipelineInfo *)p_driver_id.id;
			_set_object_name(pipeline_info->pso.Get(), p_name);
		} break;
		default: {
			DEV_ASSERT(false);
		}
	}
}

uint64_t RenderingDeviceDriverD3D12::get_resource_native_handle(DriverResource p_type, ID p_driver_id) {
	switch (p_type) {
		case DRIVER_RESOURCE_LOGICAL_DEVICE: {
			return (uint64_t)device.Get();
		}
		case DRIVER_RESOURCE_PHYSICAL_DEVICE: {
			return (uint64_t)adapter.Get();
		}
		case DRIVER_RESOURCE_TOPMOST_OBJECT: {
			return 0;
		}
		case DRIVER_RESOURCE_COMMAND_QUEUE: {
			const CommandQueueInfo *cmd_queue_info = (const CommandQueueInfo *)p_driver_id.id;
			return (uint64_t)cmd_queue_info->d3d_queue.Get();
		}
		case DRIVER_RESOURCE_QUEUE_FAMILY: {
			return 0;
		}
		case DRIVER_RESOURCE_TEXTURE: {
			const TextureInfo *tex_info = (const TextureInfo *)p_driver_id.id;
			if (tex_info->main_texture) {
				tex_info = tex_info->main_texture;
			}
			return (uint64_t)tex_info->resource;
		} break;
		case DRIVER_RESOURCE_TEXTURE_VIEW: {
			const TextureInfo *tex_info = (const TextureInfo *)p_driver_id.id;
			return (uint64_t)tex_info->resource;
		}
		case DRIVER_RESOURCE_TEXTURE_DATA_FORMAT: {
			const TextureInfo *tex_info = (const TextureInfo *)p_driver_id.id;
			return (uint64_t)tex_info->desc.Format;
		}
		case DRIVER_RESOURCE_SAMPLER:
		case DRIVER_RESOURCE_UNIFORM_SET:
			return 0;
		case DRIVER_RESOURCE_BUFFER: {
			const TextureInfo *tex_info = (const TextureInfo *)p_driver_id.id;
			return (uint64_t)tex_info->resource;
		} break;
		case DRIVER_RESOURCE_COMPUTE_PIPELINE:
		case DRIVER_RESOURCE_RENDER_PIPELINE: {
			return p_driver_id.id;
		}
		default: {
			return 0;
		}
	}
}

uint64_t RenderingDeviceDriverD3D12::get_total_memory_used() {
	D3D12MA::Budget local_budget;
	D3D12MA::Budget non_local_budget;
	allocator->GetBudget(&local_budget, &non_local_budget);

	return local_budget.Stats.AllocationBytes + non_local_budget.Stats.AllocationBytes;
}

uint64_t RenderingDeviceDriverD3D12::get_total_memory_reserved() {
	// D3D12MA::Statistics::BlockBytes, "Number of bytes allocated in memory blocks" (heaps and committed allocations):
	// "(BlockBytes - AllocationBytes) is the amount of memory allocated from D3D12 but unused by any D3D12MA::Allocation".
	D3D12MA::Budget local_budget;
	D3D12MA::Budget non_local_budget;
	allocator->GetBudget(&local_budget, &non_local_budget);

	return local_budget.Stats.BlockBytes + non_local_budget.Stats.BlockBytes;
}

void RenderingDeviceDriverD3D12::get_video_memory_budget(uint64_t &r_budget, uint64_t &r_usage) {
	// D3D12MA::Budget::BudgetBytes / UsageBytes come from IDXGIAdapter3::QueryVideoMemoryInfo(): the local segment group
	// is the video memory on a discrete GPU, all the memory D3D12 may use on an integrated one (D3D12MA::Allocator::GetBudget()).
	D3D12MA::Budget local_budget;
	allocator->GetBudget(&local_budget, nullptr);
	r_budget = local_budget.BudgetBytes;
	r_usage = local_budget.UsageBytes;
}

uint64_t RenderingDeviceDriverD3D12::get_lazily_memory_used() {
	return 0;
}

String RenderingDeviceDriverD3D12::get_descriptor_report() {
	// May be called from any thread, racing with uniform_set_create()/free(). GetStatistics() only reads
	// counters, so the worst case is a slightly stale number; CalculateStatistics() walks the block and is not safe.
	if (resource_descriptor_heap.virtual_block == nullptr) {
		return String();
	}

	D3D12MA::Statistics stats = {};
	resource_descriptor_heap.virtual_block->GetStatistics(&stats);

	const uint64_t used = stats.AllocationBytes;
	const uint32_t capacity = resource_descriptor_heap_capacity;
	const double percent = capacity > 0 ? (double)used * 100.0 / (double)capacity : 0.0;

	const uint64_t peak = resource_descriptor_heap.peak_used;
	String report = vformat("D3D12 RESOURCES heap: %d / %d descriptors (%.1f%%), %d allocations, peak %d (%.1f%%), GPU pointers %d",
			used, capacity, percent, stats.AllocationCount, peak, capacity > 0 ? (double)peak * 100.0 / (double)capacity : 0.0,
			device_address_descriptor_count);
	if (resource_descriptor_heap.failed_allocations > 0) {
		report += vformat(", %d failed (last needed %d, largest free range %d)", resource_descriptor_heap.failed_allocations,
				resource_descriptor_heap.last_failed_count, resource_descriptor_heap.last_failed_largest_free);
	}
	return report;
}

uint64_t RenderingDeviceDriverD3D12::limit_get(Limit p_limit) {
	uint64_t safe_unbounded = ((uint64_t)1 << 30);
	switch (p_limit) {
		case LIMIT_MAX_BOUND_UNIFORM_SETS:
			return safe_unbounded;
		case LIMIT_MAX_TEXTURE_ARRAY_LAYERS:
			return D3D12_REQ_TEXTURE2D_ARRAY_AXIS_DIMENSION;
		case LIMIT_MAX_TEXTURE_SIZE_1D:
			return D3D12_REQ_TEXTURE1D_U_DIMENSION;
		case LIMIT_MAX_TEXTURE_SIZE_2D:
			return D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION;
		case LIMIT_MAX_TEXTURE_SIZE_3D:
			return D3D12_REQ_TEXTURE3D_U_V_OR_W_DIMENSION;
		case LIMIT_MAX_TEXTURE_SIZE_CUBE:
			return D3D12_REQ_TEXTURECUBE_DIMENSION;
		case LIMIT_MAX_TEXTURES_PER_SHADER_STAGE:
			return device_limits.max_srvs_per_shader_stage;
		case LIMIT_MAX_UNIFORM_BUFFER_SIZE:
			return 65536;
		case LIMIT_MAX_VIEWPORT_DIMENSIONS_X:
		case LIMIT_MAX_VIEWPORT_DIMENSIONS_Y:
			return 16384; // Based on max. texture size. Maybe not correct.
		case LIMIT_MAX_COMPUTE_WORKGROUP_COUNT_X:
			return D3D12_CS_DISPATCH_MAX_THREAD_GROUPS_PER_DIMENSION;
		case LIMIT_MAX_COMPUTE_WORKGROUP_COUNT_Y:
			return D3D12_CS_DISPATCH_MAX_THREAD_GROUPS_PER_DIMENSION;
		case LIMIT_MAX_COMPUTE_WORKGROUP_COUNT_Z:
			return D3D12_CS_DISPATCH_MAX_THREAD_GROUPS_PER_DIMENSION;
		case LIMIT_MAX_COMPUTE_WORKGROUP_SIZE_X:
			return D3D12_CS_THREAD_GROUP_MAX_X;
		case LIMIT_MAX_COMPUTE_WORKGROUP_SIZE_Y:
			return D3D12_CS_THREAD_GROUP_MAX_Y;
		case LIMIT_MAX_COMPUTE_WORKGROUP_SIZE_Z:
			return D3D12_CS_THREAD_GROUP_MAX_Z;
		case LIMIT_MAX_COMPUTE_SHARED_MEMORY_SIZE:
			return D3D12_CS_TGSM_REGISTER_COUNT * sizeof(float);
		case LIMIT_SUBGROUP_SIZE:
		// Note in min/max. Shader model 6.6 supports it (see https://microsoft.github.io/DirectX-Specs/d3d/HLSL_SM_6_6_WaveSize.html),
		// but at this time I don't know the implications on the transpilation to DXIL, etc.
		case LIMIT_SUBGROUP_MIN_SIZE:
		case LIMIT_SUBGROUP_MAX_SIZE:
			return subgroup_capabilities.size;
		case LIMIT_SUBGROUP_IN_SHADERS:
			return subgroup_capabilities.supported_stages_flags_rd();
		case LIMIT_SUBGROUP_OPERATIONS:
			return subgroup_capabilities.supported_operations_flags_rd();
		case LIMIT_MAX_SHADER_VARYINGS:
			return MIN(D3D12_VS_OUTPUT_REGISTER_COUNT, D3D12_PS_INPUT_REGISTER_COUNT);
		case LIMIT_MAX_RAYTRACING_RECURSION_DEPTH:
			return D3D12_RAYTRACING_MAX_DECLARABLE_TRACE_RECURSION_DEPTH;
		case LIMIT_MAX_RAYTRACING_DISPATCH_SIZE_X:
		case LIMIT_MAX_RAYTRACING_DISPATCH_SIZE_Y:
		case LIMIT_MAX_RAYTRACING_DISPATCH_SIZE_Z:
			// DispatchRays() limits only the product of the three.
		case LIMIT_MAX_RAYTRACING_DISPATCH_INVOCATIONS:
			return D3D12_RAYTRACING_MAX_RAY_GENERATION_SHADER_THREADS;
		default: {
#ifdef DEV_ENABLED
			WARN_PRINT("Returning maximum value for unknown limit " + itos(p_limit) + ".");
#endif
			return safe_unbounded;
		}
	}
}

uint64_t RenderingDeviceDriverD3D12::api_trait_get(ApiTrait p_trait) {
	switch (p_trait) {
		case API_TRAIT_HONORS_PIPELINE_BARRIERS:
			return barrier_capabilities.enhanced_barriers_supported;
		case API_TRAIT_RESUMABLE_RENDER_PASSES:
			// The legacy path tracks resource states on the CPU in recording order.
			return barrier_capabilities.enhanced_barriers_supported;
		case API_TRAIT_SHADER_CHANGE_INVALIDATION:
			return (uint64_t)SHADER_CHANGE_INVALIDATION_ALL_OR_NONE_ACCORDING_TO_LAYOUT_HASH;
		case API_TRAIT_TEXTURE_TRANSFER_ALIGNMENT:
			return D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT;
		case API_TRAIT_TEXTURE_DATA_ROW_PITCH_STEP:
			return D3D12_TEXTURE_DATA_PITCH_ALIGNMENT;
		case API_TRAIT_SECONDARY_VIEWPORT_SCISSOR:
			return false;
		case API_TRAIT_BUFFER_CLEARS_WITH_COPY_ENGINE:
			return false;
		case API_TRAIT_TEXTURE_CLEARS_WITH_COPY_ENGINE:
			return false;
		case API_TRAIT_USE_GENERAL_IN_COPY_QUEUES:
			return true;
		case API_TRAIT_BUFFERS_REQUIRE_TRANSITIONS:
			return !barrier_capabilities.enhanced_barriers_supported;
		case API_TRAIT_TEXTURE_OUTPUTS_REQUIRE_CLEARS:
			return true;
		case API_TRAIT_ACCELERATION_STRUCTURE_INSTANCE_SIZE:
			return sizeof(D3D12_RAYTRACING_INSTANCE_DESC);
		case API_TRAIT_ACCELERATION_STRUCTURE_INSTANCE_STANDARD_LAYOUT:
			static_assert(sizeof(D3D12_RAYTRACING_INSTANCE_DESC) == 64 && offsetof(D3D12_RAYTRACING_INSTANCE_DESC, AccelerationStructure) == 56);
			return true;
		case API_TRAIT_SHADER_GROUP_HANDLE_SIZE:
			return D3D12_SHADER_IDENTIFIER_SIZE_IN_BYTES;
		case API_TRAIT_SHADER_GROUP_BASE_ALIGNMENT:
			return D3D12_RAYTRACING_SHADER_TABLE_BYTE_ALIGNMENT;
		case API_TRAIT_SHADER_GROUP_HANDLE_ALIGNMENT:
			return D3D12_RAYTRACING_SHADER_RECORD_BYTE_ALIGNMENT;
		default:
			return RenderingDeviceDriver::api_trait_get(p_trait);
	}
}

bool RenderingDeviceDriverD3D12::has_feature(Features p_feature) {
	switch (p_feature) {
		case SUPPORTS_HALF_FLOAT:
			return shader_capabilities.native_16bit_ops;
		case SUPPORTS_FRAGMENT_SHADER_WITH_ONLY_SIDE_EFFECTS:
			return true;
		case SUPPORTS_BUFFER_DEVICE_ADDRESS:
			// A GPU pointer is read through the descriptor heap (buffer_get_device_address()): "must be supported on
			// devices that support both D3D12_RESOURCE_BINDING_TIER_3 and D3D_SHADER_MODEL_6_6" (HLSL SM 6.6 Dynamic
			// Resources, "Device Capability").
			return shader_capabilities.heap_indexing;
		case SUPPORTS_IMAGE_ATOMIC_32_BIT:
			return true;
		case SUPPORTS_VULKAN_MEMORY_MODEL:
			return false;
		case SUPPORTS_POINT_SIZE:
			return false;
		case SUPPORTS_RAY_QUERY:
			return raytracing_capabilities.ray_query_supported;
		case SUPPORTS_RAYTRACING_PIPELINE:
			return raytracing_capabilities.raytracing_pipeline_supported;
		case SUPPORTS_SHADER_EXECUTION_REORDERING:
			return raytracing_capabilities.shader_execution_reordering_supported;
		case SUPPORTS_OPACITY_MICROMAP:
			return raytracing_capabilities.opacity_micromap_supported;
		case SUPPORTS_HDR_OUTPUT:
			return true;
		case SUPPORTS_SHADER_OUTPUT_LAYER:
			return misc_features_support.shader_output_layer_supported;
		case SUPPORTS_GPU_MAPPABLE_BUFFER:
			return misc_features_support.uma_supported || misc_features_support.gpu_upload_heap_supported;
		default:
			return false;
	}
}

const RDD::MultiviewCapabilities &RenderingDeviceDriverD3D12::get_multiview_capabilities() {
	return multiview_capabilities;
}

const RDD::FragmentShadingRateCapabilities &RenderingDeviceDriverD3D12::get_fragment_shading_rate_capabilities() {
	return fsr_capabilities;
}

const RDD::FragmentDensityMapCapabilities &RenderingDeviceDriverD3D12::get_fragment_density_map_capabilities() {
	return fdm_capabilities;
}

String RenderingDeviceDriverD3D12::get_api_name() const {
	return "D3D12";
}

RDD::DriverWorkarounds RenderingDeviceDriverD3D12::get_driver_workarounds() const {
	DriverWorkarounds workarounds;
	// Intel's D3D12 driver (Arc B580): an inline ray query in a draw recorded in a command list of its own, one of the
	// parallel recording's, page faults near address 0 (DXGI_ERROR_DEVICE_HUNG, DRED page fault); the same draws in one
	// command list never do. Ray queries are allowed in any shader of any command list (DXR 1.1, "Inline raytracing"), and
	// the debug layer and NVIDIA find nothing to fault: INTEL-D3D12-PARALLEL-RAY-QUERY-WA.md. Such frames were recorded in
	// one command list. Off by default since 2026-11-30: an Arc Pro B50 (driver 32.0.101.9175) held the minimal repro and
	// godot3d with ray queries in parallel command lists. GODOT_D3D12_INTEL_SERIAL_RAY_QUERIES=1 turns it back on (Intel
	// only), for an older Intel driver that faults.
	workarounds.avoid_parallel_ray_queries = context_device.vendor == RenderingContextDriver::Vendor::VENDOR_INTEL &&
			OS::get_singleton()->get_environment("GODOT_D3D12_INTEL_SERIAL_RAY_QUERIES") == "1";
	// Intel's D3D12 driver (Arc Pro B50, driver 32.0.101.9175): with SER, the path tracer's ray generation shader reading a
	// hit's vertex data at hitObjectGetPrimitiveIndexEXT()'s index (a deformed mesh's or merged MultiMesh's motion) gave
	// ~240 non-finite radiance pixels per frame, in values that code never writes, whenever the stage held that code, run or
	// not; valid DXIL (dxv), the vertex reads and the motion they give finite, NVIDIA unaffected:
	// PT-SER-MOTION-RAYS-INTEL-WA.md. The stage is compiled without it (RT_SER_MOTION_RAYS) and a motion ray's closest hit
	// reads them, as without SER. GODOT_D3D12_SER_MOTION_RAYS=0|1 turns it off or on for any vendor (comparisons, retests).
	const String ser_motion_rays = OS::get_singleton()->get_environment("GODOT_D3D12_SER_MOTION_RAYS");
	workarounds.ser_motion_rays = ser_motion_rays.is_empty() ? context_device.vendor == RenderingContextDriver::Vendor::VENDOR_INTEL : ser_motion_rays == "1";
	return workarounds;
}

String RenderingDeviceDriverD3D12::get_api_version() const {
	return vformat("%d_%d", feature_level / 10, feature_level % 10);
}

String RenderingDeviceDriverD3D12::get_pipeline_cache_uuid() const {
	return pipeline_cache_id;
}

const RDD::Capabilities &RenderingDeviceDriverD3D12::get_capabilities() const {
	return device_capabilities;
}

const RenderingShaderContainerFormat &RenderingDeviceDriverD3D12::get_shader_container_format() const {
	return shader_container_format;
}

bool RenderingDeviceDriverD3D12::is_composite_alpha_supported(CommandQueueID p_queue) const {
	if (has_comp_alpha.has((uint64_t)p_queue.id)) {
		return has_comp_alpha[(uint64_t)p_queue.id];
	}
	return false;
}

/******************/

RenderingDeviceDriverD3D12::RenderingDeviceDriverD3D12(RenderingContextDriverD3D12 *p_context_driver) {
	DEV_ASSERT(p_context_driver != nullptr);

	this->context_driver = p_context_driver;
}

RenderingDeviceDriverD3D12::~RenderingDeviceDriverD3D12() {
	rtv_descriptor_heap_pool.free(null_rtv_alloc);

	if (main_device && Streamline::get_singleton()) {
		Streamline::get_singleton()->emit_marker(STREAMLINE_MARKER_BEFORE_DEVICE_DESTROY);
	}
	Aftermath::get_singleton()->emit_marker(AFTERMATH_MARKER_BEFORE_DEVICE_DESTROY);

	if (D3D12Hooks::get_singleton() != nullptr) {
		D3D12Hooks::get_singleton()->cleanup_device();
	}

	glsl_type_singleton_decref();
}

bool RenderingDeviceDriverD3D12::is_in_developer_mode() {
	HKEY hkey = nullptr;
	LSTATUS result = RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\AppModelUnlock", 0, KEY_READ, &hkey);
	if (result != ERROR_SUCCESS) {
		return false;
	}

	DWORD value = 0;
	DWORD dword_size = sizeof(DWORD);
	result = RegQueryValueExW(hkey, L"AllowDevelopmentWithoutDevLicense", nullptr, nullptr, (PBYTE)&value, &dword_size);
	RegCloseKey(hkey);

	if (result != ERROR_SUCCESS) {
		return false;
	}

	return (value != 0);
}

Error RenderingDeviceDriverD3D12::_initialize_device() {
	HRESULT res;

	if (is_in_developer_mode()) {
		typedef HRESULT(WINAPI * PFN_D3D12_ENABLE_EXPERIMENTAL_FEATURES)(_In_ UINT, _In_count_(NumFeatures) const IID *, _In_opt_count_(NumFeatures) void *, _In_opt_count_(NumFeatures) UINT *);
		PFN_D3D12_ENABLE_EXPERIMENTAL_FEATURES d3d_D3D12EnableExperimentalFeatures = (PFN_D3D12_ENABLE_EXPERIMENTAL_FEATURES)(void *)GetProcAddress(context_driver->lib_d3d12, "D3D12EnableExperimentalFeatures");
		ERR_FAIL_NULL_V(d3d_D3D12EnableExperimentalFeatures, ERR_CANT_CREATE);

		UUID experimental_features[] = { D3D12ExperimentalShaderModels };
		d3d_D3D12EnableExperimentalFeatures(1, experimental_features, nullptr, nullptr);
	}

	D3D_FEATURE_LEVEL requested_feature_level = D3D_FEATURE_LEVEL_11_0;
	// Override the adapter and feature level if needed by the XR backend.
	if (D3D12Hooks::get_singleton() != nullptr) {
		const LUID adapter_luid = D3D12Hooks::get_singleton()->get_adapter_luid();
		requested_feature_level = D3D12Hooks::get_singleton()->get_feature_level();
		ComPtr<IDXGIAdapter1> desired_adapter;
		for (UINT adapter_index = 0;; adapter_index++) {
			// EnumAdapters1 will fail with DXGI_ERROR_NOT_FOUND when there are no more adapters to
			// enumerate.
			if (context_driver->dxgi_factory_get()->EnumAdapters1(adapter_index, desired_adapter.ReleaseAndGetAddressOf()) == DXGI_ERROR_NOT_FOUND) {
				break;
			}
			DXGI_ADAPTER_DESC1 desc;
			desired_adapter->GetDesc1(&desc);
			if (!memcmp(&desc.AdapterLuid, &adapter_luid, sizeof(LUID))) {
				break;
			}
		}
		ERR_FAIL_NULL_V(desired_adapter, ERR_CANT_CREATE);
		adapter = desired_adapter;
	}

	ID3D12DeviceFactory *device_factory = context_driver->device_factory_get();
	if (device_factory != nullptr) {
		res = device_factory->CreateDevice(adapter.Get(), requested_feature_level, IID_PPV_ARGS(device.GetAddressOf()));

		// Streamline did not create this device: replace it with Streamline's proxy, which takes over its reference.
		// Streamline works with one device (ProgrammingGuide.md, 2.5): a local device stays a plain one.
		typedef int (*SLUpgradeInterface)(void **r_interface);
		SLUpgradeInterface sl_upgrade_interface = (SLUpgradeInterface)Streamline::get_singleton()->get_internal_parameter(STREAMLINE_INTERNAL_PARAMETER_FUNC_slUpgradeInterface);
		if (SUCCEEDED(res) && main_device && sl_upgrade_interface) {
			void *device_interface = device.Detach();
			const int sl_result = sl_upgrade_interface(&device_interface);
			device.Attach((ID3D12Device *)device_interface);
			ERR_FAIL_COND_V_MSG(sl_result != 0, ERR_CANT_CREATE, vformat("slUpgradeInterface failed with error %d.", sl_result));
		}
	} else {
		PFN_D3D12_CREATE_DEVICE d3d_D3D12CreateDevice = (PFN_D3D12_CREATE_DEVICE)(void *)GetProcAddress(context_driver->lib_d3d12, "D3D12CreateDevice");
		ERR_FAIL_NULL_V(d3d_D3D12CreateDevice, ERR_CANT_CREATE);

		if (main_device && Streamline::get_singleton()->get_internal_parameter(STREAMLINE_INTERNAL_PARAMETER_FUNC_D3D12CreateDevice)) {
			d3d_D3D12CreateDevice = (PFN_D3D12_CREATE_DEVICE)Streamline::get_singleton()->get_internal_parameter(STREAMLINE_INTERNAL_PARAMETER_FUNC_D3D12CreateDevice);
		}

		res = d3d_D3D12CreateDevice(adapter.Get(), requested_feature_level, IID_PPV_ARGS(device.GetAddressOf()));
	}
	ERR_FAIL_COND_V_MSG(!SUCCEEDED(res), ERR_CANT_CREATE, "D3D12CreateDevice failed with error " + vformat("0x%08ux", (uint64_t)res) + ".");

	if (D3D12Hooks::get_singleton() != nullptr) {
		D3D12Hooks::get_singleton()->set_device(device.Get());
	}

	if (context_driver->use_validation_layers()) {
		ComPtr<ID3D12InfoQueue> info_queue;
		res = device.As(&info_queue);
		ERR_FAIL_COND_V(!SUCCEEDED(res), ERR_CANT_CREATE);

#if CUSTOM_INFO_QUEUE_ENABLED
		ComPtr<ID3D12InfoQueue1> info_queue_1;
		device.As(&info_queue_1);
		if (info_queue_1) {
			// Custom printing supported (added in Windows 10 Release Preview build 20236). Even if the callback cookie is unused, it seems the
			// argument is not optional and the function will fail if it's not specified.
			DWORD callback_cookie;
			info_queue_1->SetMuteDebugOutput(TRUE);
			res = info_queue_1->RegisterMessageCallback(&_debug_message_func, D3D12_MESSAGE_CALLBACK_IGNORE_FILTERS, nullptr, &callback_cookie);
			ERR_FAIL_COND_V(!SUCCEEDED(res), ERR_CANT_CREATE);
		} else
#endif
		{
			// Rely on D3D12's own debug printing.
			if (Engine::get_singleton()->is_abort_on_gpu_errors_enabled()) {
				res = info_queue->SetBreakOnSeverity(D3D12_MESSAGE_SEVERITY_WARNING, TRUE);
				ERR_FAIL_COND_V(!SUCCEEDED(res), ERR_CANT_CREATE);
				res = info_queue->SetBreakOnSeverity(D3D12_MESSAGE_SEVERITY_ERROR, TRUE);
				ERR_FAIL_COND_V(!SUCCEEDED(res), ERR_CANT_CREATE);
				res = info_queue->SetBreakOnSeverity(D3D12_MESSAGE_SEVERITY_CORRUPTION, TRUE);
				ERR_FAIL_COND_V(!SUCCEEDED(res), ERR_CANT_CREATE);
			}
		}

		// Object creation and destruction notices (CREATE_* / DESTROY_*): every INFO message the layer stores for us.
		D3D12_MESSAGE_SEVERITY severities_to_mute[] = {
			D3D12_MESSAGE_SEVERITY_INFO,
		};

		D3D12_MESSAGE_ID messages_to_mute[] = {
			// Performance hints only: a clear whose value differs from the resource's optimized clear value "is typically
			// slower ... but will still clear to the desired value" (the messages), as ID3D12Device::CreateCommittedResource
			// documents (pOptimizedClearValue: other values "won't be as efficient"). A render target's clear color (a
			// scene's background) is unknown when the texture is created, as for depth cleared to 1.0 (2D light shadows);
			// texture_create() passes the most common values. Dawn denies both for the same reason (crbug.com/dawn/418).
			D3D12_MESSAGE_ID_CLEARRENDERTARGETVIEW_MISMATCHINGCLEARVALUE,
			D3D12_MESSAGE_ID_CLEARDEPTHSTENCILVIEW_MISMATCHINGCLEARVALUE,
			// Reported when the Forward+ cluster builder's state uniform buffer, read only through a graphics table, is
			// updated between the faces of a reflection probe while the previous face's table is still set, at the cluster
			// store's compute dispatch, which reads no graphics table; the next draw list binds a new table before any draw
			// (D3D12-CONVENTIONAL-ROOT-SIGNATURE-FIXES.md).
			D3D12_MESSAGE_ID_DATA_STATIC_WHILE_SET_AT_EXECUTE_DESCRIPTOR_INVALID_DATA_CHANGE,
		};

		D3D12_INFO_QUEUE_FILTER filter = {};
		filter.DenyList.NumSeverities = ARRAY_SIZE(severities_to_mute);
		filter.DenyList.pSeverityList = severities_to_mute;
		filter.DenyList.NumIDs = ARRAY_SIZE(messages_to_mute);
		filter.DenyList.pIDList = messages_to_mute;

		res = info_queue->PushStorageFilter(&filter);
		ERR_FAIL_COND_V(!SUCCEEDED(res), ERR_CANT_CREATE);
	}

	return OK;
}

Error RenderingDeviceDriverD3D12::_check_capabilities() {
	// Check feature levels.
	const D3D_FEATURE_LEVEL FEATURE_LEVELS[] = {
		D3D_FEATURE_LEVEL_11_0,
		D3D_FEATURE_LEVEL_11_1,
		D3D_FEATURE_LEVEL_12_0,
		D3D_FEATURE_LEVEL_12_1,
		D3D_FEATURE_LEVEL_12_2,
	};

	D3D12_FEATURE_DATA_FEATURE_LEVELS feat_levels = {};
	feat_levels.NumFeatureLevels = ARRAY_SIZE(FEATURE_LEVELS);
	feat_levels.pFeatureLevelsRequested = FEATURE_LEVELS;

	HRESULT res = device->CheckFeatureSupport(D3D12_FEATURE_FEATURE_LEVELS, &feat_levels, sizeof(feat_levels));
	ERR_FAIL_COND_V_MSG(!SUCCEEDED(res), ERR_UNAVAILABLE, "CheckFeatureSupport failed with error " + vformat("0x%08ux", (uint64_t)res) + ".");

	// Example: D3D_FEATURE_LEVEL_12_1 = 0xc100.
	uint32_t feat_level_major = feat_levels.MaxSupportedFeatureLevel >> 12;
	uint32_t feat_level_minor = (feat_levels.MaxSupportedFeatureLevel >> 8) & 0xf;
	feature_level = feat_level_major * 10 + feat_level_minor;

	// Fill device capabilities.
	device_capabilities.device_family = DEVICE_DIRECTX;
	device_capabilities.version_major = feature_level / 10;
	device_capabilities.version_minor = feature_level % 10;

	// Assume not supported until proven otherwise.
	multiview_capabilities.is_supported = false;
	multiview_capabilities.geometry_shader_is_supported = false;
	multiview_capabilities.tessellation_shader_is_supported = false;
	multiview_capabilities.max_view_count = 0;
	multiview_capabilities.max_instance_count = 0;
	multiview_capabilities.is_supported = false;
	subgroup_capabilities.size = 0;
	subgroup_capabilities.wave_ops_supported = false;
	shader_capabilities.shader_model = (D3D_SHADER_MODEL)0;
	shader_capabilities.native_16bit_ops = false;
	format_capabilities.relaxed_casting_supported = false;

	{
		static const D3D_SHADER_MODEL SMS_TO_CHECK[] = {
			D3D_SHADER_MODEL_6_9,
			D3D_SHADER_MODEL_6_8,
			D3D_SHADER_MODEL_6_7,
			D3D_SHADER_MODEL_6_6,
			D3D_SHADER_MODEL_6_5,
			D3D_SHADER_MODEL_6_4,
			D3D_SHADER_MODEL_6_3,
			D3D_SHADER_MODEL_6_2,
			D3D_SHADER_MODEL_6_1,
			D3D_SHADER_MODEL_6_0, // Determined by NIR (dxil_min_shader_model).
		};

		D3D12_FEATURE_DATA_SHADER_MODEL shader_model = {};
		for (uint32_t i = 0; i < ARRAY_SIZE(SMS_TO_CHECK); i++) {
			shader_model.HighestShaderModel = SMS_TO_CHECK[i];
			res = device->CheckFeatureSupport(D3D12_FEATURE_SHADER_MODEL, &shader_model, sizeof(shader_model));
			if (SUCCEEDED(res)) {
				shader_capabilities.shader_model = shader_model.HighestShaderModel;
				break;
			}
			if (res == E_INVALIDARG) {
				continue; // Must assume the device doesn't know about the SM just checked.
			}
			ERR_FAIL_COND_V_MSG(!SUCCEEDED(res), ERR_CANT_CREATE, "CheckFeatureSupport failed with error " + vformat("0x%08ux", (uint64_t)res) + ".");
		}

#define D3D_SHADER_MODEL_TO_STRING(m_sm) vformat("%d.%d", (m_sm >> 4), (m_sm & 0xf))

		ERR_FAIL_COND_V_MSG(shader_capabilities.shader_model < SMS_TO_CHECK[ARRAY_SIZE(SMS_TO_CHECK) - 1], ERR_UNAVAILABLE,
				vformat("No support for any of the suitable shader models (%s-%s) has been found.", D3D_SHADER_MODEL_TO_STRING(SMS_TO_CHECK[ARRAY_SIZE(SMS_TO_CHECK) - 1]), D3D_SHADER_MODEL_TO_STRING(SMS_TO_CHECK[0])));

		print_verbose("- Shader:");
		print_verbose("  model: " + D3D_SHADER_MODEL_TO_STRING(shader_capabilities.shader_model));
		if (shader_capabilities.shader_model < D3D_SHADER_MODEL_6_9) {
			// Not an error, but a path traced frame several times slower: without 6.9, no shader execution reordering
			// nor opacity micromaps. The usual cause is an Agility SDK older than 1.619 next to the executable.
			print_line(vformat("Direct3D 12: shader model %s. Path tracing runs without shader execution reordering and opacity micromaps, which need 6.9 (Agility SDK 1.619 or later, and a recent driver).", D3D_SHADER_MODEL_TO_STRING(shader_capabilities.shader_model)));
		}
	}

	shader_container_format.set_lib_d3d12(context_driver->lib_d3d12);

	D3D12_FEATURE_DATA_D3D12_OPTIONS options = {};
	res = device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS, &options, sizeof(options));
	ERR_FAIL_COND_V_MSG(!SUCCEEDED(res), ERR_UNAVAILABLE, "CheckFeatureSupport failed with error " + vformat("0x%08ux", (uint64_t)res) + ".");
	ERR_FAIL_COND_V_MSG(!options.TypedUAVLoadAdditionalFormats, ERR_UNAVAILABLE, "No support for Typed UAV Load Additional Formats has been found.");
	misc_features_support.shader_output_layer_supported = options.VPAndRTArrayIndexFromAnyShaderFeedingRasterizerSupportedWithoutGSEmulation;

	D3D12_FEATURE_DATA_D3D12_OPTIONS1 options1 = {};
	res = device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS1, &options1, sizeof(options1));
	if (SUCCEEDED(res)) {
		subgroup_capabilities.size = options1.WaveLaneCountMin;
		subgroup_capabilities.wave_ops_supported = options1.WaveOps;
	}

	D3D12_FEATURE_DATA_D3D12_OPTIONS2 options2 = {};
	res = device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS2, &options2, sizeof(options2));
	if (SUCCEEDED(res)) {
		misc_features_support.depth_bounds_supported = options2.DepthBoundsTestSupported;
	}

	D3D12_FEATURE_DATA_D3D12_OPTIONS3 options3 = {};
	res = device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS3, &options3, sizeof(options3));
	if (SUCCEEDED(res)) {
		// https://docs.microsoft.com/en-us/windows/win32/api/d3d12/ne-d3d12-d3d12_view_instancing_tier
		// https://microsoft.github.io/DirectX-Specs/d3d/ViewInstancing.html#sv_viewid
		if (options3.ViewInstancingTier >= D3D12_VIEW_INSTANCING_TIER_1) {
			multiview_capabilities.is_supported = true;
			multiview_capabilities.geometry_shader_is_supported = options3.ViewInstancingTier >= D3D12_VIEW_INSTANCING_TIER_3;
			multiview_capabilities.tessellation_shader_is_supported = options3.ViewInstancingTier >= D3D12_VIEW_INSTANCING_TIER_3;
			multiview_capabilities.max_view_count = D3D12_MAX_VIEW_INSTANCE_COUNT;
			multiview_capabilities.max_instance_count = UINT32_MAX;
		}
	}

	D3D12_FEATURE_DATA_D3D12_OPTIONS4 options4 = {};
	res = device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS4, &options4, sizeof(options4));
	if (SUCCEEDED(res)) {
		shader_capabilities.native_16bit_ops = options4.Native16BitShaderOpsSupported;
	}

	D3D12_FEATURE_DATA_D3D12_OPTIONS5 options5 = {};
	res = device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS5, &options5, sizeof(options5));
	// Ray tracing shaders are translated for Shader Model 6.6 and read GPU pointers through the descriptor heap, which
	// needs resource binding tier 3 (see RenderingShaderContainerD3D12::_convert_nir_to_dxil()).
	const bool heap_indexing = options.ResourceBindingTier >= D3D12_RESOURCE_BINDING_TIER_3 && shader_capabilities.shader_model >= D3D_SHADER_MODEL_6_6;
	shader_capabilities.heap_indexing = heap_indexing;
	if (SUCCEEDED(res) && heap_indexing) {
		raytracing_capabilities.ray_query_supported = options5.RaytracingTier >= D3D12_RAYTRACING_TIER_1_1;
		raytracing_capabilities.raytracing_pipeline_supported = options5.RaytracingTier >= D3D12_RAYTRACING_TIER_1_0;
		// Every device with ray tracing and Shader Model 6.9 accepts hit objects; reordering itself may do nothing.
		raytracing_capabilities.shader_execution_reordering_supported = raytracing_capabilities.raytracing_pipeline_supported && shader_capabilities.shader_model >= D3D_SHADER_MODEL_6_9;
		// Opacity micromap arrays need tier 1.2; Shader Model 6.9 for the ray queries that may meet them (AllocateRayQuery2).
		raytracing_capabilities.opacity_micromap_supported = options5.RaytracingTier >= D3D12_RAYTRACING_TIER_1_2 && shader_capabilities.shader_model >= D3D_SHADER_MODEL_6_9;
		// GODOT_RT_STATE_OBJECT_ADDITIONS=0 makes every ray tracing pipeline in one piece, for comparisons.
		ComPtr<ID3D12Device7> device_7;
		raytracing_capabilities.state_object_additions_supported = options5.RaytracingTier >= D3D12_RAYTRACING_TIER_1_1 &&
				SUCCEEDED(device->QueryInterface(device_7.GetAddressOf())) &&
				OS::get_singleton()->get_environment("GODOT_RT_STATE_OBJECT_ADDITIONS") != "0";
		// Intel's D3D12 driver (Arc Pro B50, driver 32.0.101.9175) removes the device (DXGI_ERROR_DRIVER_INTERNAL_ERROR) while
		// compiling a ray tracing pipeline whose MaxAttributeSizeInBytes is not a multiple of 8 (12, 20, 28 bytes; 8, 16, 24,
		// 32 compile), although the DXR spec counts it in 4-byte scalars: the procedural hit groups' 20-byte attributes never
		// compiled there. A larger maximum than the attributes is valid: D3D12-RT-ATTRIBUTE-SIZE-INTEL-WA.md.
		// GODOT_D3D12_RT_ATTRIBUTE_SIZE_ROUND=0|1 turns it off or on for any vendor (comparisons, retests).
		const String attribute_size_round = OS::get_singleton()->get_environment("GODOT_D3D12_RT_ATTRIBUTE_SIZE_ROUND");
		if (attribute_size_round.is_empty() ? context_device.vendor == RenderingContextDriver::Vendor::VENDOR_INTEL : attribute_size_round == "1") {
			raytracing_capabilities.attribute_size_granularity = 8;
		}
		print_verbose(vformat("D3D12: ray tracing tier %d.%d, opacity micromaps %s.", options5.RaytracingTier / 10, options5.RaytracingTier % 10, raytracing_capabilities.opacity_micromap_supported ? "supported" : "unsupported"));
	}

	D3D12_FEATURE_DATA_D3D12_OPTIONS6 options6 = {};
	res = device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS6, &options6, sizeof(options6));
	if (SUCCEEDED(res)) {
		if (options6.VariableShadingRateTier >= D3D12_VARIABLE_SHADING_RATE_TIER_1) {
			fsr_capabilities.pipeline_supported = true;
			if (options6.VariableShadingRateTier >= D3D12_VARIABLE_SHADING_RATE_TIER_2) {
				fsr_capabilities.primitive_supported = true;
				fsr_capabilities.attachment_supported = true;
				// One tile size, square: "Tiles are square", "One dimension is retrieved, since the horizontal and
				// vertical dimensions are always the same" (VariableRateShading, "Querying the tile size"). A max of 8
				// made RD pick 8 on a GPU with 16x16 tiles.
				fsr_capabilities.min_texel_size = Size2i(options6.ShadingRateImageTileSize, options6.ShadingRateImageTileSize);
				fsr_capabilities.max_texel_size = fsr_capabilities.min_texel_size;
			}
		}
	}

	D3D12_FEATURE_DATA_D3D12_OPTIONS12 options12 = {};
	res = device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS12, &options12, sizeof(options12));
	if (SUCCEEDED(res)) {
		format_capabilities.relaxed_casting_supported = options12.RelaxedFormatCastingSupported;
		barrier_capabilities.enhanced_barriers_supported = options12.EnhancedBarriersSupported;
	}

	// Streamline and FidelityFX transition the textures they are handed with legacy barriers, which may only meet
	// enhanced ones in the COMMON layout: such textures are declared CALLBACK_RESOURCE_USAGE_GENERAL (layout COMMON)
	// and announced in D3D12_RESOURCE_STATE_COMMON. Enhanced barriers stay on, as legacy state tracking costs more CPU.

	D3D12_FEATURE_DATA_D3D12_OPTIONS19 options19 = {};
	res = device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS19, &options19, sizeof(options19));
	if (SUCCEEDED(res)) {
		sampler_capabilities.aniso_filter_with_point_mip_supported = options19.AnisoFilterWithPointMipSupported;
	}

	if (fsr_capabilities.pipeline_supported || fsr_capabilities.primitive_supported || fsr_capabilities.attachment_supported) {
		print_verbose("- D3D12 Variable Rate Shading supported:");
		if (fsr_capabilities.pipeline_supported) {
			print_verbose("  Draw call");
		}
		if (fsr_capabilities.primitive_supported) {
			print_verbose("  Primitive");
		}
		if (fsr_capabilities.attachment_supported) {
			print_verbose(String("  Screen-space image (tile size: ") + itos(fsr_capabilities.min_texel_size.x) + ")");
		}
	} else {
		print_verbose("- D3D12 Variable Rate Shading not supported");
	}

	if (multiview_capabilities.is_supported) {
		print_verbose("- D3D12 multiview supported:");
		print_verbose("  max view count: " + itos(multiview_capabilities.max_view_count));
		//print_verbose("  max instances: " + itos(multiview_capabilities.max_instance_count)); // Hardcoded; not very useful at the moment.
	} else {
		print_verbose("- D3D12 multiview not supported");
	}

	if (format_capabilities.relaxed_casting_supported) {
		// GODOT_D3D12_RELAXED_CASTING=0 takes the fallback copies anyway (what a device without the feature runs).
		if (OS::get_singleton()->get_environment("GODOT_D3D12_RELAXED_CASTING") == "0") {
			format_capabilities.relaxed_casting_supported = false;
			print_line("GODOT_D3D12_RELAXED_CASTING=0: relaxed format casting is supported but not used.");
		} else {
			print_verbose("- Relaxed casting supported");
		}
	} else {
		print_verbose("- Relaxed casting not supported");
	}

	print_verbose(String("- D3D12 16-bit ops supported: ") + (shader_capabilities.native_16bit_ops ? "yes" : "no"));

	if (misc_features_support.depth_bounds_supported) {
		print_verbose("- Depth bounds test supported");
	} else {
		print_verbose("- Depth bounds test not supported");
	}

	return OK;
}

Error RenderingDeviceDriverD3D12::_get_device_limits() {
	D3D12_FEATURE_DATA_D3D12_OPTIONS options = {};
	HRESULT res = device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS, &options, sizeof(options));
	ERR_FAIL_COND_V_MSG(!SUCCEEDED(res), ERR_UNAVAILABLE, "CheckFeatureSupport failed with error " + vformat("0x%08ux", (uint64_t)res) + ".");

	// https://docs.microsoft.com/en-us/windows/win32/direct3d12/hardware-support
	device_limits.max_srvs_per_shader_stage = options.ResourceBindingTier == D3D12_RESOURCE_BINDING_TIER_1 ? 128 : UINT64_MAX;
	device_limits.max_cbvs_per_shader_stage = options.ResourceBindingTier <= D3D12_RESOURCE_BINDING_TIER_2 ? 14 : UINT64_MAX;
	device_limits.max_samplers_across_all_stages = options.ResourceBindingTier == D3D12_RESOURCE_BINDING_TIER_1 ? 16 : 2048;
	if (options.ResourceBindingTier == D3D12_RESOURCE_BINDING_TIER_1) {
		device_limits.max_uavs_across_all_stages = feature_level <= 110 ? 8 : 64;
	} else if (options.ResourceBindingTier == D3D12_RESOURCE_BINDING_TIER_2) {
		device_limits.max_uavs_across_all_stages = 64;
	} else {
		device_limits.max_uavs_across_all_stages = UINT64_MAX;
	}

	// Retrieving the timestamp frequency requires creating a command queue that will be discarded immediately.
	ComPtr<ID3D12CommandQueue> unused_command_queue;
	D3D12_COMMAND_QUEUE_DESC queue_desc = {};
	queue_desc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
	res = device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(unused_command_queue.GetAddressOf()));
	ERR_FAIL_COND_V(!SUCCEEDED(res), ERR_CANT_CREATE);

	res = unused_command_queue->GetTimestampFrequency(&device_limits.timestamp_frequency);
	if (!SUCCEEDED(res)) {
		print_verbose("D3D12: GetTimestampFrequency failed with error " + vformat("0x%08ux", (uint64_t)res) + ". Timestamps will be inaccurate.");
	}

	return OK;
}

Error RenderingDeviceDriverD3D12::_initialize_allocator() {
	D3D12MA::ALLOCATOR_DESC allocator_desc = {};
	allocator_desc.pDevice = device.Get();
	allocator_desc.pAdapter = adapter.Get();
	allocator_desc.Flags = D3D12MA_RECOMMENDED_ALLOCATOR_FLAGS | D3D12MA::ALLOCATOR_FLAG_DONT_PREFER_SMALL_BUFFERS_COMMITTED;

	HRESULT res = D3D12MA::CreateAllocator(&allocator_desc, &allocator);
	ERR_FAIL_COND_V_MSG(!SUCCEEDED(res), ERR_CANT_CREATE, "D3D12MA::CreateAllocator failed with error " + vformat("0x%08ux", (uint64_t)res) + ".");

	if (allocator->IsGPUUploadHeapSupported()) {
		dynamic_persistent_upload_heap = D3D12_HEAP_TYPE_GPU_UPLOAD;
		print_verbose("D3D12: Device supports GPU UPLOAD heap.");
	} else {
		dynamic_persistent_upload_heap = D3D12_HEAP_TYPE_UPLOAD;
		// Print it as a warning (instead of verbose) because in the rare chance this lesser-used code path
		// causes bugs, we get an inkling of what's going on (i.e. in order to repro bugs locally).
		print_verbose("D3D12: Device does NOT support GPU UPLOAD heap. ReBAR must be enabled for this feature. Regular UPLOAD heaps will be used as fallback.");
	}

	misc_features_support.uma_supported = allocator->IsUMA();
	misc_features_support.gpu_upload_heap_supported = allocator->IsGPUUploadHeapSupported();

	// If UMA is supported but GPU upload heap isn't, the same functionality can be achieved
	// by creating resources from a pool with the same properties as an upload heap.
	//
	// We also create this pool to support buffer device addresses for UPLOAD heaps.
	// The limitation preventing UPLOAD heaps from being used for unordered access is a
	// runtime validation that GPUs normally support with the same heap properties.
	if (shader_capabilities.buffer_device_address_supported() || (misc_features_support.uma_supported && !misc_features_support.gpu_upload_heap_supported)) {
		D3D12MA::POOL_DESC pool_desc = {};
#if defined(_MSC_VER) || !defined(_WIN32)
		pool_desc.HeapProperties = device->GetCustomHeapProperties(0, D3D12_HEAP_TYPE_UPLOAD);
#else
		device->GetCustomHeapProperties(&pool_desc.HeapProperties, 0, D3D12_HEAP_TYPE_UPLOAD);
#endif
		pool_desc.HeapFlags = D3D12MA_RECOMMENDED_HEAP_FLAGS | D3D12_HEAP_FLAG_ALLOW_ONLY_BUFFERS;
		res = allocator->CreatePool(&pool_desc, custom_upload_pool.GetAddressOf());

		ERR_FAIL_COND_V_MSG(!SUCCEEDED(res), ERR_CANT_CREATE, "D3D12MA::Allocator::CreatePool failed with error " + vformat("0x%08ux", (uint64_t)res) + ".");
	}

	// Also create a pool for READBACK heaps.
	if (shader_capabilities.buffer_device_address_supported()) {
		D3D12MA::POOL_DESC pool_desc = {};
#if defined(_MSC_VER) || !defined(_WIN32)
		pool_desc.HeapProperties = device->GetCustomHeapProperties(0, D3D12_HEAP_TYPE_READBACK);
#else
		device->GetCustomHeapProperties(&pool_desc.HeapProperties, 0, D3D12_HEAP_TYPE_READBACK);
#endif
		pool_desc.HeapFlags = D3D12MA_RECOMMENDED_HEAP_FLAGS | D3D12_HEAP_FLAG_ALLOW_ONLY_BUFFERS;
		res = allocator->CreatePool(&pool_desc, custom_readback_pool.GetAddressOf());

		ERR_FAIL_COND_V_MSG(!SUCCEEDED(res), ERR_CANT_CREATE, "D3D12MA::Allocator::CreatePool failed with error " + vformat("0x%08ux", (uint64_t)res) + ".");
	}

	// Acceleration structures, their scratch and the buffers that live only while ray tracing runs
	// (BUFFER_USAGE_RAYTRACING_POOL_BIT), in a pool of their own ("To keep some resources separate from others in
	// memory", D3D12MA "Custom memory pools"). MinBlockCount 0 "allow[s] the pool be completely empty"; BlockSize 0 keeps
	// the default pools' variable block sizes (1/8, 1/4, 1/2 of 64 MB first). Like every D3D12MA block vector it keeps one
	// empty heap after frees (BlockVector::Free), unless the budget is exceeded.
	if (raytracing_capabilities.raytracing_pipeline_supported || raytracing_capabilities.ray_query_supported) {
		D3D12MA::POOL_DESC pool_desc = {};
		pool_desc.Flags = D3D12MA_RECOMMENDED_POOL_FLAGS;
		pool_desc.HeapProperties.Type = D3D12_HEAP_TYPE_DEFAULT;
		pool_desc.HeapFlags = D3D12MA_RECOMMENDED_HEAP_FLAGS | D3D12_HEAP_FLAG_ALLOW_ONLY_BUFFERS;
		pool_desc.MinBlockCount = 0;
		pool_desc.MaxBlockCount = 0; // No limit.
		res = allocator->CreatePool(&pool_desc, raytracing_pool.GetAddressOf());

		ERR_FAIL_COND_V_MSG(!SUCCEEDED(res), ERR_CANT_CREATE, "D3D12MA::Allocator::CreatePool failed with error " + vformat("0x%08ux", (uint64_t)res) + ".");

		// The BLASes that wait for their compaction, freed soon after a loading (BUFFER_USAGE_RAYTRACING_TRANSIENT_POOL_BIT).
		res = allocator->CreatePool(&pool_desc, raytracing_transient_pool.GetAddressOf());

		ERR_FAIL_COND_V_MSG(!SUCCEEDED(res), ERR_CANT_CREATE, "D3D12MA::Allocator::CreatePool failed with error " + vformat("0x%08ux", (uint64_t)res) + ".");
	}

	return OK;
}

static Error create_command_signature(ID3D12Device *device, D3D12_INDIRECT_ARGUMENT_TYPE p_type, uint32_t p_stride, ComPtr<ID3D12CommandSignature> *r_cmd_sig) {
	D3D12_INDIRECT_ARGUMENT_DESC iarg_desc = {};
	iarg_desc.Type = p_type;
	D3D12_COMMAND_SIGNATURE_DESC cs_desc = {};
	cs_desc.ByteStride = p_stride;
	cs_desc.NumArgumentDescs = 1;
	cs_desc.pArgumentDescs = &iarg_desc;
	cs_desc.NodeMask = 0;
	HRESULT res = device->CreateCommandSignature(&cs_desc, nullptr, IID_PPV_ARGS(r_cmd_sig->GetAddressOf()));
	ERR_FAIL_COND_V_MSG(!SUCCEEDED(res), ERR_CANT_CREATE, "CreateCommandSignature failed with error " + vformat("0x%08ux", (uint64_t)res) + ".");
	return OK;
}

Error RenderingDeviceDriverD3D12::_initialize_frames(uint32_t p_frame_count) {
	uint32_t num_resource_descriptors = GLOBAL_GET("rendering/rendering_device/d3d12/max_resource_descriptors");
	uint32_t num_sampler_descriptors = GLOBAL_GET("rendering/rendering_device/d3d12/max_sampler_descriptors");

	resource_descriptor_heap.mutex = &shader_visible_heaps_mutex;
	sampler_descriptor_heap.mutex = &shader_visible_heaps_mutex;
	Error err = resource_descriptor_heap.initialize(device.Get(), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, num_resource_descriptors, true);
	ERR_FAIL_COND_V(err != OK, ERR_CANT_CREATE);
	resource_descriptor_heap_capacity = num_resource_descriptors;

	err = sampler_descriptor_heap.initialize(device.Get(), D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, num_sampler_descriptors, true);
	ERR_FAIL_COND_V(err != OK, ERR_CANT_CREATE);

	resource_descriptor_heap_pool.initialize(device.Get(), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
	rtv_descriptor_heap_pool.initialize(device.Get(), D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
	dsv_descriptor_heap_pool.initialize(device.Get(), D3D12_DESCRIPTOR_HEAP_TYPE_DSV);

	err = rtv_descriptor_heap_pool.allocate(1, device.Get(), null_rtv_alloc);
	ERR_FAIL_COND_V(err != OK, ERR_CANT_CREATE);

	D3D12_RENDER_TARGET_VIEW_DESC rtv_desc_null = {};
	rtv_desc_null.Format = DXGI_FORMAT_R8_UINT;
	rtv_desc_null.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
	device->CreateRenderTargetView(nullptr, &rtv_desc_null, null_rtv_alloc.cpu_handle);

	frames.resize(p_frame_count);

	return OK;
}

Error RenderingDeviceDriverD3D12::_initialize_command_signatures() {
	Error err = create_command_signature(device.Get(), D3D12_INDIRECT_ARGUMENT_TYPE_DRAW, sizeof(D3D12_DRAW_ARGUMENTS), &indirect_cmd_signatures.draw);
	ERR_FAIL_COND_V(err != OK, ERR_CANT_CREATE);

	err = create_command_signature(device.Get(), D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED, sizeof(D3D12_DRAW_INDEXED_ARGUMENTS), &indirect_cmd_signatures.draw_indexed);
	ERR_FAIL_COND_V(err != OK, ERR_CANT_CREATE);

	err = create_command_signature(device.Get(), D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH, sizeof(D3D12_DISPATCH_ARGUMENTS), &indirect_cmd_signatures.dispatch);
	ERR_FAIL_COND_V(err != OK, ERR_CANT_CREATE);

	return OK;
}

Error RenderingDeviceDriverD3D12::initialize(uint32_t p_device_index, uint32_t p_frame_count, bool p_main_device) {
	glsl_type_singleton_init_or_ref();

	// Streamline supports one device and must be given it right after its creation (slSetD3DDevice(), ProgrammingGuide.md,
	// 2.5): a local device (the editor's texture compression, RenderingServer.create_local_rendering_device()) is refused
	// with eErrorInvalidIntegration, and its destruction would shut Streamline down for the main device.
	main_device = p_main_device;

	context_device = context_driver->device_get(p_device_index);
	adapter.Attach(context_driver->create_adapter(p_device_index));
	ERR_FAIL_NULL_V(adapter, ERR_CANT_CREATE);

	DXGI_ADAPTER_DESC adapter_desc;
	HRESULT res = adapter->GetDesc(&adapter_desc);
	ERR_FAIL_COND_V(!SUCCEEDED(res), ERR_CANT_CREATE);

	// Streamline's D3D12CreateDevice / slUpgradeInterface only for a GPU it supports (ProgrammingGuide.md, 2.4): AMD and
	// Intel devices, or the integrated GPU of a hybrid laptop chosen with --gpu-index, are created plainly, through a
	// plain DXGI factory.
	if (main_device && Streamline::get_singleton()->is_active(true) &&
			!Streamline::get_singleton()->select_adapter_d3d12(&adapter_desc.AdapterLuid, sizeof(LUID), adapter_desc.VendorId, context_device.name)) {
		adapter.Reset();
		Error err = context_driver->shutdown_streamline();
		ERR_FAIL_COND_V(err != OK, ERR_CANT_CREATE);
		adapter.Attach(context_driver->create_adapter(p_device_index));
		ERR_FAIL_NULL_V(adapter, ERR_CANT_CREATE);
		res = adapter->GetDesc(&adapter_desc);
		ERR_FAIL_COND_V(!SUCCEEDED(res), ERR_CANT_CREATE);
	} else if (main_device && Streamline::get_singleton()->is_active(false)) {
		// Initialized for Vulkan, which failed: the device is created with Direct3D 12 instead.
		Streamline::get_singleton()->select_adapter_d3d12(&adapter_desc.AdapterLuid, sizeof(LUID), adapter_desc.VendorId, context_device.name);
		Streamline::get_singleton()->shutdown();
	}

	// Set the pipeline cache ID based on the adapter information.
	pipeline_cache_id = String::hex_encode_buffer((uint8_t *)&adapter_desc.AdapterLuid, sizeof(LUID));
	pipeline_cache_id += "-driver-" + itos(adapter_desc.Revision);

	Error err = _initialize_device();
	ERR_FAIL_COND_V(err != OK, ERR_CANT_CREATE);

	if (main_device) {
		Streamline::get_singleton()->set_internal_parameter("d3d12_device", (void *)device.Get());
	}

	Aftermath::get_singleton()->emit_marker(AFTERMATH_MARKER_INITIALIZE_D3D12);
	AftermathContext::get().initialize_d3d12((void *)device.Get());

	err = _check_capabilities();
	ERR_FAIL_COND_V(err != OK, ERR_CANT_CREATE);

	err = _get_device_limits();
	ERR_FAIL_COND_V(err != OK, ERR_CANT_CREATE);

	err = _initialize_allocator();
	ERR_FAIL_COND_V(err != OK, ERR_CANT_CREATE);

	err = _initialize_frames(p_frame_count);
	ERR_FAIL_COND_V(err != OK, ERR_CANT_CREATE);

	err = _initialize_command_signatures();
	ERR_FAIL_COND_V(err != OK, ERR_CANT_CREATE);

	if (main_device) {
		Streamline::get_singleton()->emit_marker(STREAMLINE_MARKER_AFTER_DEVICE_CREATION);
	}

	return OK;
}
