/**************************************************************************/
/*  rendering_shader_container_d3d12.cpp                                  */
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

#include "rendering_shader_container_d3d12.h"

#include "core/config/engine.h"
#include "core/os/os.h"
#include "core/templates/sort_array.h"
#include "drivers/d3d12/dxil_hash.h"

#include <drivers/d3d12/godot_d3d12ma.h>
#include <drivers/d3d12/godot_d3dx12.h>
#include <drivers/d3d12/godot_nir.h>
#include <wrl/client.h>
#include <zlib.h>

GODOT_GCC_WARNING_PUSH_AND_IGNORE("-Wnon-virtual-dtor")
GODOT_CLANG_WARNING_PUSH_AND_IGNORE("-Wnon-virtual-dtor")
#include <dxcapi.h>
GODOT_GCC_WARNING_POP
GODOT_CLANG_WARNING_POP

extern "C" {
void dxil_reassign_driver_locations(nir_shader *s, nir_variable_mode modes,
		uint64_t other_stage_mask, const BITSET_WORD *other_stage_frac_mask);
}

// SPIR-V to DXIL does way too many allocations, which causes worker threads
// to bottleneck each other due to sharing the same global process heap.
// This can be solved by making each thread allocate from its own heap.
#define SPIRV_TO_DXIL_ENABLE_HEAP_PER_THREAD

#ifdef SPIRV_TO_DXIL_ENABLE_HEAP_PER_THREAD

namespace {
struct Win32Heap {
	HANDLE handle;
	SafeRefCount ref_count;

	Win32Heap() {
		handle = HeapCreate(0, 0, 0);
		ref_count.init();
	}

	~Win32Heap() {
		HeapDestroy(handle);
	}
};

constexpr size_t ALLOC_HEADER_SIZE = sizeof(Win32Heap *) * 2;
} //namespace

extern "C" {
void *godot_nir_malloc(size_t p_size) {
	// This RAII helper is for allowing the heap to be destroyed when the thread quits.
	struct Win32HeapHolder {
		Win32Heap *win32_heap = nullptr;

		Win32HeapHolder() {
			win32_heap = memnew(Win32Heap);
		}

		~Win32HeapHolder() {
			if (win32_heap->ref_count.unref()) {
				memdelete(win32_heap);
			}
		}
	};

	thread_local Win32HeapHolder holder;

	void *block = HeapAlloc(holder.win32_heap->handle, 0, p_size + ALLOC_HEADER_SIZE);

	// Store the heap in the allocation for the realloc/free operations.
	*(Win32Heap **)block = holder.win32_heap;
	holder.win32_heap->ref_count.ref();

	return (uint8_t *)block + ALLOC_HEADER_SIZE;
}

void *godot_nir_realloc(void *p_block, size_t p_size) {
	uint8_t *actual_block = (uint8_t *)p_block - ALLOC_HEADER_SIZE;
	Win32Heap *win32_heap = *(Win32Heap **)actual_block;
	return (uint8_t *)HeapReAlloc(win32_heap->handle, 0, actual_block, p_size + ALLOC_HEADER_SIZE) + ALLOC_HEADER_SIZE;
}

void godot_nir_free(void *p_block) {
	if (p_block != nullptr) {
		uint8_t *actual_block = (uint8_t *)p_block - ALLOC_HEADER_SIZE;
		Win32Heap *win32_heap = *(Win32Heap **)actual_block;
		HeapFree(win32_heap->handle, 0, actual_block);

		// Allocations can outlive the threads they were created in if they were stored globally.
		if (win32_heap->ref_count.unref()) {
			memdelete(win32_heap);
		}
	}
}
}

#else

extern "C" {
void *godot_nir_malloc(size_t p_size) {
	return malloc(p_size);
}

void *godot_nir_realloc(void *p_block, size_t p_size) {
	return realloc(p_block, p_size);
}

void godot_nir_free(void *p_block) {
	return free(p_block);
}
}

#endif

static D3D12_SHADER_VISIBILITY stages_to_d3d12_visibility(uint32_t p_stages_mask) {
	switch (p_stages_mask) {
		case RenderingDeviceCommons::SHADER_STAGE_VERTEX_BIT:
			return D3D12_SHADER_VISIBILITY_VERTEX;
		case RenderingDeviceCommons::SHADER_STAGE_FRAGMENT_BIT:
			return D3D12_SHADER_VISIBILITY_PIXEL;
		default:
			return D3D12_SHADER_VISIBILITY_ALL;
	}
}

static int64_t _get_specialization_constant_patch_value(
		RenderingDeviceCommons::PipelineSpecializationConstantType p_type,
		const void *p_value) {
	int64_t patch_val = 0;
	switch (p_type) {
		case RenderingDeviceCommons::PIPELINE_SPECIALIZATION_CONSTANT_TYPE_INT: {
			patch_val = *((const int32_t *)p_value);
		} break;
		case RenderingDeviceCommons::PIPELINE_SPECIALIZATION_CONSTANT_TYPE_BOOL: {
			bool bool_value = *((const bool *)p_value);
			patch_val = (int32_t)bool_value;
		} break;
		case RenderingDeviceCommons::PIPELINE_SPECIALIZATION_CONSTANT_TYPE_FLOAT: {
			patch_val = *((const int32_t *)p_value);
		} break;
	}

	// Encode to signed VBR.
	if (patch_val >= 0) {
		patch_val <<= 1;
	} else {
		patch_val = ((-patch_val) << 1) | 1;
	}

	return patch_val;
}

static uint64_t _tamper_bits(uint8_t *p_start, uint64_t p_bit_offset, uint64_t p_tb_value) {
	uint64_t original = 0;
	uint32_t curr_input_byte = p_bit_offset / 8;
	uint8_t curr_input_bit = p_bit_offset % 8;
	auto get_curr_input_bit = [&]() -> bool {
		return ((p_start[curr_input_byte] >> curr_input_bit) & 1);
	};
	auto move_to_next_input_bit = [&]() {
		if (curr_input_bit == 7) {
			curr_input_bit = 0;
			curr_input_byte++;
		} else {
			curr_input_bit++;
		}
	};
	auto tamper_input_bit = [&](bool p_new_bit) {
		p_start[curr_input_byte] &= ~((uint8_t)1 << curr_input_bit);
		if (p_new_bit) {
			p_start[curr_input_byte] |= (uint8_t)1 << curr_input_bit;
		}
	};
	uint8_t value_bit_idx = 0;
	for (uint32_t i = 0; i < 5; i++) { // 32 bits take 5 full bytes in VBR.
		for (uint32_t j = 0; j < 7; j++) {
			bool input_bit = get_curr_input_bit();
			original |= (uint64_t)(input_bit ? 1 : 0) << value_bit_idx;
			tamper_input_bit((p_tb_value >> value_bit_idx) & 1);
			move_to_next_input_bit();
			value_bit_idx++;
		}
#ifdef DEV_ENABLED
		bool input_bit = get_curr_input_bit();
		DEV_ASSERT((i < 4 && input_bit) || (i == 4 && !input_bit));
#endif
		move_to_next_input_bit();
	}
	return original;
}

static void _patch_specialization_constant(
		int64_t p_patch_value,
		const uint64_t p_bit_offset,
		Vector<uint8_t> &r_bytecode,
		bool p_is_first_patch) {
#ifdef DEV_ENABLED
	uint64_t orig_patch_val = _tamper_bits(r_bytecode.ptrw(), p_bit_offset, (uint64_t)p_patch_value);
	// Checking against the value the NIR patch should have set.
	DEV_ASSERT(!p_is_first_patch || ((orig_patch_val >> 1) & GODOT_NIR_SC_SENTINEL_MAGIC_MASK) == GODOT_NIR_SC_SENTINEL_MAGIC);
	uint64_t readback_patch_val = _tamper_bits(r_bytecode.ptrw(), p_bit_offset, (uint64_t)p_patch_value);
	DEV_ASSERT(readback_patch_val == (uint64_t)p_patch_value);
#else
	_tamper_bits(r_bytecode.ptrw(), p_bit_offset, (uint64_t)p_patch_value);
#endif
}

void RenderingDXIL::patch_specialization_constant(
		RenderingDeviceCommons::PipelineSpecializationConstantType p_type,
		const void *p_value,
		const uint64_t p_bit_offset,
		Vector<uint8_t> &r_bytecode,
		bool p_is_first_patch) {
	int64_t patch_val = _get_specialization_constant_patch_value(p_type, p_value);
	_patch_specialization_constant(patch_val, p_bit_offset, r_bytecode, p_is_first_patch);
}

uint32_t RenderingDXIL::patch_specialization_constant(
		RenderingDeviceCommons::PipelineSpecializationConstantType p_type,
		const void *p_value,
		const uint64_t (&p_stages_bit_offsets)[D3D12_BITCODE_OFFSETS_NUM_STAGES],
		HashMap<RenderingDeviceCommons::ShaderStage, Vector<uint8_t>> &r_stages_bytecodes,
		bool p_is_first_patch) {
	int64_t patch_val = _get_specialization_constant_patch_value(p_type, p_value);
	uint32_t stages_patched_mask = 0;
	for (int stage = 0; stage < RenderingDeviceCommons::SHADER_STAGE_MAX; stage++) {
		if (!r_stages_bytecodes.has((RenderingDeviceCommons::ShaderStage)stage)) {
			continue;
		}

		uint64_t offset = p_stages_bit_offsets[RenderingShaderContainerD3D12::SHADER_STAGES_BIT_OFFSET_INDICES[stage]];
		if (offset == 0) {
			// This constant does not appear at this stage.
			continue;
		}

		Vector<uint8_t> &bytecode = r_stages_bytecodes[(RenderingDeviceCommons::ShaderStage)stage];
		_patch_specialization_constant(patch_val, offset, bytecode, p_is_first_patch);

		stages_patched_mask |= (1 << stage);
	}

	return stages_patched_mask;
}

void RenderingDXIL::sign_bytecode(RenderingDeviceCommons::ShaderStage p_stage, Vector<uint8_t> &r_dxil_blob) {
	uint8_t *w = r_dxil_blob.ptrw();
	compute_dxil_hash(w + 20, r_dxil_blob.size() - 20, w + 4);
}

// DXIL validation, a development aid. Godot builds DXIL with Mesa (NO_DXIL_VALIDATION) and signs it itself, so nothing
// checks it: with GODOT_D3D12_DXIL_VALIDATION=1 or --gpu-validation, every container this compiles (at run time or by
// the export baker) goes through Microsoft's validator (IDxcValidator, dxil.dll), as DXC does after each compilation.
// dxil.dll is not shipped: GODOT_D3D12_DXIL_VALIDATOR names it (a DXC release's, for Shader Model 6.9), otherwise the
// one in the search path. Validation only reports: the shader is kept either way.

namespace {
// The validator reads the container through IDxcBlob; it only lives for the call.
class DXILValidationBlob : public IDxcBlob {
	const void *data = nullptr;
	SIZE_T size = 0;

public:
	DXILValidationBlob(const void *p_data, SIZE_T p_size) :
			data(p_data), size(p_size) {}
	HRESULT STDMETHODCALLTYPE QueryInterface(REFIID p_riid, void **r_object) override {
		if (p_riid == __uuidof(IUnknown) || p_riid == __uuidof(IDxcBlob)) {
			*r_object = static_cast<IDxcBlob *>(this);
			return S_OK;
		}
		*r_object = nullptr;
		return E_NOINTERFACE;
	}
	ULONG STDMETHODCALLTYPE AddRef() override { return 1; }
	ULONG STDMETHODCALLTYPE Release() override { return 1; }
	LPVOID STDMETHODCALLTYPE GetBufferPointer() override { return const_cast<void *>(data); }
	SIZE_T STDMETHODCALLTYPE GetBufferSize() override { return size; }
	virtual ~DXILValidationBlob() = default;
};
} //namespace

static DxcCreateInstanceProc _dxil_validator_create_instance() {
	// Loaded once; every compilation thread then creates its own validator (IDxcValidator is not documented thread-safe).
	static const DxcCreateInstanceProc create_instance = []() -> DxcCreateInstanceProc {
		const bool enabled = OS::get_singleton()->get_environment("GODOT_D3D12_DXIL_VALIDATION") == "1" || Engine::get_singleton()->is_validation_layers_enabled();
		if (!enabled) {
			return nullptr;
		}
		const String path = OS::get_singleton()->get_environment("GODOT_D3D12_DXIL_VALIDATOR");
		HMODULE module = LoadLibraryW(path.is_empty() ? L"dxil.dll" : (LPCWSTR)path.utf16().get_data());
		if (module == nullptr) {
			WARN_PRINT(vformat("D3D12: DXIL validation is on, but %s could not be loaded: shaders are not validated. Set GODOT_D3D12_DXIL_VALIDATOR to the dxil.dll of a DXC release.", path.is_empty() ? String("dxil.dll") : path));
			return nullptr;
		}
		DxcCreateInstanceProc proc = (DxcCreateInstanceProc)(void *)GetProcAddress(module, "DxcCreateInstance");
		ERR_FAIL_NULL_V_MSG(proc, nullptr, "D3D12: dxil.dll has no DxcCreateInstance: shaders are not validated.");

		Microsoft::WRL::ComPtr<IDxcValidator> validator;
		Microsoft::WRL::ComPtr<IDxcVersionInfo> version_info;
		UINT32 major = 0;
		UINT32 minor = 0;
		if (SUCCEEDED(proc(CLSID_DxcValidator, IID_PPV_ARGS(validator.GetAddressOf()))) && SUCCEEDED(validator.As(&version_info))) {
			version_info->GetVersion(&major, &minor);
		}
		print_line(vformat("D3D12: validating every compiled shader with dxil.dll %d.%d (%s).", major, minor, path.is_empty() ? String("search path") : path));
		return proc;
	}();
	return create_instance;
}

static void _dxil_validate(const CharString &p_shader_name, RenderingDeviceCommons::ShaderStage p_stage, const Vector<uint8_t> &p_dxil_blob) {
	DxcCreateInstanceProc create_instance = _dxil_validator_create_instance();
	if (create_instance == nullptr) {
		return;
	}
	Microsoft::WRL::ComPtr<IDxcValidator> validator;
	ERR_FAIL_COND(FAILED(create_instance(CLSID_DxcValidator, IID_PPV_ARGS(validator.GetAddressOf()))));

	DXILValidationBlob blob(p_dxil_blob.ptr(), p_dxil_blob.size());
	Microsoft::WRL::ComPtr<IDxcOperationResult> result;
	ERR_FAIL_COND(FAILED(validator->Validate(&blob, DxcValidatorFlags_Default, result.GetAddressOf())));
	HRESULT status = S_OK;
	result->GetStatus(&status);
	if (SUCCEEDED(status)) {
		return;
	}
	String message;
	Microsoft::WRL::ComPtr<IDxcBlobEncoding> errors;
	if (SUCCEEDED(result->GetErrorBuffer(errors.GetAddressOf())) && errors && errors->GetBufferSize() > 0) {
		message = String::utf8((const char *)errors->GetBufferPointer(), errors->GetBufferSize());
	}
	ERR_PRINT(vformat("D3D12: DXIL validation failed for shader '%s', stage %s:\n%s", String::utf8(p_shader_name.get_data()), RenderingDeviceCommons::SHADER_STAGE_NAMES[p_stage], message.strip_edges()));
}

// RenderingShaderContainerD3D12

uint32_t RenderingShaderContainerD3D12::_format() const {
	return 0x43443344;
}

uint32_t RenderingShaderContainerD3D12::_format_version() const {
	return FORMAT_VERSION;
}

uint32_t RenderingShaderContainerD3D12::_from_bytes_reflection_extra_data(const uint8_t *p_bytes) {
	reflection_data_d3d12 = *(const ReflectionDataD3D12 *)(p_bytes);
	reflection_binding_set_data_d3d12.resize(reflection_data.set_count);
	for (uint32_t i = 0; i < reflection_binding_set_data_d3d12.size(); i++) {
		reflection_binding_set_data_d3d12.ptrw()[i] = *(const ReflectionBindingSetDataD3D12 *)(p_bytes + sizeof(ReflectionDataD3D12) + (i * sizeof(ReflectionBindingSetDataD3D12)));
	}
	return sizeof(ReflectionDataD3D12) + (reflection_binding_set_data_d3d12.size() * sizeof(ReflectionBindingSetDataD3D12));
}

uint32_t RenderingShaderContainerD3D12::_from_bytes_reflection_binding_uniform_extra_data_start(const uint8_t *p_bytes) {
	reflection_binding_set_uniforms_data_d3d12.resize(reflection_binding_set_uniforms_data.size());
	return 0;
}

uint32_t RenderingShaderContainerD3D12::_from_bytes_reflection_binding_uniform_extra_data(const uint8_t *p_bytes, uint32_t p_index) {
	reflection_binding_set_uniforms_data_d3d12.ptrw()[p_index] = *(const ReflectionBindingDataD3D12 *)(p_bytes);
	return sizeof(ReflectionBindingDataD3D12);
}

uint32_t RenderingShaderContainerD3D12::_from_bytes_reflection_specialization_extra_data_start(const uint8_t *p_bytes) {
	reflection_specialization_data_d3d12.resize(reflection_specialization_data.size());
	return 0;
}

uint32_t RenderingShaderContainerD3D12::_from_bytes_reflection_specialization_extra_data(const uint8_t *p_bytes, uint32_t p_index) {
	reflection_specialization_data_d3d12.ptrw()[p_index] = *(const ReflectionSpecializationDataD3D12 *)(p_bytes);
	return sizeof(ReflectionSpecializationDataD3D12);
}

uint32_t RenderingShaderContainerD3D12::_from_bytes_footer_extra_data(const uint8_t *p_bytes) {
	ContainerFooterD3D12 footer = *(const ContainerFooterD3D12 *)(p_bytes);

	root_signature_crc = footer.root_signature_crc;
	root_signature_bytes.resize(footer.root_signature_length);
	memcpy(root_signature_bytes.ptrw(), p_bytes + sizeof(ContainerFooterD3D12), root_signature_bytes.size());

	shader_config_data_d3d12.resize(shaders.size());
	memcpy(shader_config_data_d3d12.ptrw(), p_bytes + sizeof(ContainerFooterD3D12) + footer.root_signature_length, shader_config_data_d3d12.size() * sizeof(ShaderConfigDataD3D12));

	return sizeof(ContainerFooterD3D12) + footer.root_signature_length + (shader_config_data_d3d12.size() * sizeof(ShaderConfigDataD3D12));
}

uint32_t RenderingShaderContainerD3D12::_to_bytes_reflection_extra_data(uint8_t *p_bytes) const {
	if (p_bytes != nullptr) {
		*(ReflectionDataD3D12 *)(p_bytes) = reflection_data_d3d12;
		for (uint32_t i = 0; i < reflection_binding_set_data_d3d12.size(); i++) {
			*(ReflectionBindingSetDataD3D12 *)(p_bytes + sizeof(ReflectionDataD3D12) + (i * sizeof(ReflectionBindingSetDataD3D12))) = reflection_binding_set_data_d3d12[i];
		}
	}

	return sizeof(ReflectionDataD3D12) + (reflection_binding_set_data_d3d12.size() * sizeof(ReflectionBindingSetDataD3D12));
}

uint32_t RenderingShaderContainerD3D12::_to_bytes_reflection_binding_uniform_extra_data(uint8_t *p_bytes, uint32_t p_index) const {
	if (p_bytes != nullptr) {
		*(ReflectionBindingDataD3D12 *)(p_bytes) = reflection_binding_set_uniforms_data_d3d12[p_index];
	}

	return sizeof(ReflectionBindingDataD3D12);
}

uint32_t RenderingShaderContainerD3D12::_to_bytes_reflection_specialization_extra_data(uint8_t *p_bytes, uint32_t p_index) const {
	if (p_bytes != nullptr) {
		*(ReflectionSpecializationDataD3D12 *)(p_bytes) = reflection_specialization_data_d3d12[p_index];
	}

	return sizeof(ReflectionSpecializationDataD3D12);
}

uint32_t RenderingShaderContainerD3D12::_to_bytes_footer_extra_data(uint8_t *p_bytes) const {
	if (p_bytes != nullptr) {
		ContainerFooterD3D12 &footer = *(ContainerFooterD3D12 *)(p_bytes);
		footer.root_signature_length = root_signature_bytes.size();
		footer.root_signature_crc = root_signature_crc;
		memcpy(p_bytes + sizeof(ContainerFooterD3D12), root_signature_bytes.ptr(), root_signature_bytes.size());
		memcpy(p_bytes + sizeof(ContainerFooterD3D12) + root_signature_bytes.size(), shader_config_data_d3d12.ptr(), shader_config_data_d3d12.size() * sizeof(ShaderConfigDataD3D12));
	}

	return sizeof(ContainerFooterD3D12) + root_signature_bytes.size() + (shader_config_data_d3d12.size() * sizeof(ShaderConfigDataD3D12));
}

#if NIR_ENABLED
// Mesa's SPIR-V options for DXIL, plus the layer written by a vertex shader (gl_Layer), which they leave out although
// nir_to_dxil writes it as SV_RenderTargetArrayIndex, and hit objects (shader execution reordering). Allowing a
// capability changes no other shader's DXIL.
static const spirv_to_nir_options *_dxil_spirv_options() {
	struct Options {
		spirv_capabilities capabilities;
		spirv_to_nir_options options;

		Options() {
			options = *dxil_spirv_nir_get_spirv_options();
			capabilities = *options.capabilities;
			capabilities.ShaderLayer = true;
			capabilities.ShaderViewportIndexLayerEXT = true;
			capabilities.ShaderInvocationReorderEXT = true;
			options.capabilities = &capabilities;
			// A release build of Mesa says nothing about why it refuses a SPIR-V module.
			options.debug.func = [](void *p_private_data, enum nir_spirv_debug_level p_level, size_t p_spirv_offset, const char *p_message) {
				if (p_level >= NIR_SPIRV_DEBUG_LEVEL_ERROR) {
					ERR_PRINT(vformat("SPIR-V to NIR, at byte offset %d: %s", (uint64_t)p_spirv_offset, p_message));
				}
			};
		}
	};
	static const Options options;
	return &options.options;
}

// The array form of a 1D, 2D (single- or multisampled) or cube texture, or of a 1D or 2D image, keeping arrays of
// descriptors around it; nullptr when the type stays as it is.
static const glsl_type *_arrayed_resource_type(const glsl_type *p_type) {
	if (glsl_type_is_array(p_type)) {
		const glsl_type *element = _arrayed_resource_type(glsl_get_array_element(p_type));
		return element ? glsl_array_type(element, glsl_get_length(p_type), glsl_get_explicit_stride(p_type)) : nullptr;
	}

	const bool is_image = glsl_type_is_image(p_type);
	const bool is_texture = glsl_type_is_texture(p_type) || (glsl_type_is_sampler(p_type) && !glsl_type_is_bare_sampler(p_type));
	if ((!is_image && !is_texture) || glsl_sampler_type_is_array(p_type)) {
		return nullptr;
	}

	const glsl_sampler_dim dim = glsl_get_sampler_dim(p_type);
	switch (dim) {
		case GLSL_SAMPLER_DIM_1D:
		case GLSL_SAMPLER_DIM_2D:
			break;
		case GLSL_SAMPLER_DIM_MS:
		case GLSL_SAMPLER_DIM_CUBE:
			// D3D12 has neither multisampled nor cube UAVs; nir_to_dxil handles those images its own way.
			if (is_image) {
				return nullptr;
			}
			break;
		default:
			return nullptr;
	}

	const glsl_base_type result_type = glsl_get_sampler_result_type(p_type);
	if (is_image) {
		return glsl_image_type(dim, true, result_type);
	} else if (glsl_type_is_texture(p_type)) {
		return glsl_texture_type(dim, true, result_type);
	}
	return glsl_sampler_type(dim, glsl_sampler_type_is_shadow(p_type), true, result_type);
}

// Declares every 1D, 2D and cube texture, and every 1D and 2D image, as an array read at layer 0. Only an array view
// can select a slice of a texture array, and D3D12 requires the view dimension to match the declaration, so the
// driver binds array views everywhere (see RenderingDeviceDriverD3D12::uniform_set_create()).
static bool _declare_resources_as_arrays(nir_shader *p_shader) {
	bool changed = false;
	nir_foreach_variable_with_modes(var, p_shader, nir_var_uniform | nir_var_image) {
		const glsl_type *type = _arrayed_resource_type(var->type);
		if (type) {
			var->type = type;
			changed = true;
		}
	}
	if (!changed) {
		return false;
	}
	nir_fixup_deref_types(p_shader);

	nir_foreach_function_impl(impl, p_shader) {
		nir_builder b = nir_builder_create(impl);
		nir_foreach_block(block, impl) {
			nir_foreach_instr_safe(instr, block) {
				if (instr->type == nir_instr_type_tex) {
					nir_tex_instr *tex = nir_instr_as_tex(instr);
					const int deref_index = nir_tex_instr_src_index(tex, nir_tex_src_texture_deref);
					if (tex->is_array || deref_index < 0) {
						continue;
					}
					const glsl_type *type = glsl_without_array(nir_src_as_deref(tex->src[deref_index].src)->type);
					if (!(glsl_type_is_texture(type) || glsl_type_is_sampler(type)) || !glsl_sampler_type_is_array(type)) {
						continue;
					}
					const unsigned old_dest_size = nir_tex_instr_dest_size(tex);
					tex->is_array = true;

					// A size query of an array also returns the layer count: the users keep reading what they did.
					const unsigned dest_size = nir_tex_instr_dest_size(tex);
					if (dest_size != old_dest_size) {
						tex->def.num_components = dest_size;
						b.cursor = nir_after_instr(instr);
						nir_def *trimmed = nir_trim_vector(&b, &tex->def, old_dest_size);
						nir_def_rewrite_uses_after(&tex->def, trimmed);
					}

					// Queries take no coordinate, and a LOD query's coordinate has no layer.
					const int coord_index = nir_tex_instr_src_index(tex, nir_tex_src_coord);
					if (coord_index < 0 || tex->op == nir_texop_lod) {
						continue;
					}
					b.cursor = nir_before_instr(instr);
					nir_def *coord = tex->src[coord_index].src.ssa;
					nir_def *components[NIR_MAX_VEC_COMPONENTS];
					for (unsigned i = 0; i < coord->num_components; i++) {
						components[i] = nir_channel(&b, coord, i);
					}
					components[coord->num_components] = nir_imm_zero(&b, 1, coord->bit_size);
					nir_src_rewrite(&tex->src[coord_index].src, nir_vec(&b, components, coord->num_components + 1));
					tex->coord_components++;
				} else if (instr->type == nir_instr_type_intrinsic) {
					nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
					bool has_coord = true;
					switch (intr->intrinsic) {
						case nir_intrinsic_image_deref_load:
						case nir_intrinsic_image_deref_sparse_load:
						case nir_intrinsic_image_deref_store:
						case nir_intrinsic_image_deref_atomic:
						case nir_intrinsic_image_deref_atomic_swap:
							break;
						case nir_intrinsic_image_deref_size:
						case nir_intrinsic_image_deref_samples:
							has_coord = false;
							break;
						default:
							continue;
					}
					const glsl_type *type = nir_src_as_deref(intr->src[0])->type;
					if (!glsl_type_is_image(type) || !glsl_sampler_type_is_array(type) || nir_intrinsic_image_array(intr)) {
						continue;
					}
					nir_intrinsic_set_image_array(intr, true);

					// Image coordinates always have four components; the layer follows the used ones.
					if (has_coord) {
						b.cursor = nir_before_instr(instr);
						nir_def *coord = intr->src[1].ssa;
						const unsigned layer = glsl_get_sampler_dim_coordinate_components(glsl_get_sampler_dim(type));
						nir_src_rewrite(&intr->src[1], nir_vector_insert_imm(&b, coord, nir_imm_zero(&b, 1, coord->bit_size), layer));
					}
				}
			}
		}
		nir_progress(true, impl, nir_metadata_control_flow);
	}
	return true;
}

// Moves the constant arrays a shader indexes at run time into global constants of the DXIL module, as DXC does with a
// `static const` array: glslang copies a constant array into a local one before every dynamic read, which nir_to_dxil
// keeps as an `alloca`. Only arrays whose elements are only ever stored with the same constant qualify.
static bool _move_constant_arrays_to_globals(nir_shader *p_shader) {
	nir_function_impl *impl = nir_shader_get_entrypoint(p_shader);

	struct ConstantArray {
		nir_constant *initializer = nullptr;
		LocalVector<bool> written;
		bool constant = true;
		bool read = false;
	};
	HashMap<nir_variable *, ConstantArray> arrays;
	nir_foreach_function_temp_variable(var, impl) {
		if (!glsl_type_is_array(var->type) || !glsl_type_is_scalar(glsl_get_array_element(var->type)) || glsl_get_bit_size(glsl_get_array_element(var->type)) != 32) {
			continue;
		}
		const uint32_t length = glsl_get_length(var->type);
		ConstantArray array;
		array.initializer = rzalloc(p_shader, nir_constant);
		array.initializer->num_elements = length;
		array.initializer->elements = rzalloc_array(p_shader, nir_constant *, length);
		for (uint32_t i = 0; i < length; i++) {
			array.initializer->elements[i] = rzalloc(p_shader, nir_constant);
		}
		array.written.resize_initialized(length);
		arrays.insert(var, array);
	}
	if (arrays.is_empty()) {
		return false;
	}

	// The element indices and stored values are only constants once these have run.
	nir_copy_prop(p_shader);
	nir_opt_constant_folding(p_shader);
	nir_opt_dce(p_shader);

	nir_foreach_block(block, impl) {
		nir_foreach_instr(instr, block) {
			if (instr->type == nir_instr_type_deref) {
				nir_deref_instr *deref = nir_instr_as_deref(instr);
				if (deref->deref_type == nir_deref_type_var && arrays.has(deref->var) && nir_deref_instr_has_complex_use(deref, nir_deref_instr_has_complex_use_options(0))) {
					arrays[deref->var].constant = false;
				}
				continue;
			}
			if (instr->type != nir_instr_type_intrinsic) {
				continue;
			}
			nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
			for (uint32_t i = 0; i < nir_intrinsic_infos[intr->intrinsic].num_srcs; i++) {
				nir_deref_instr *deref = nir_src_as_deref(intr->src[i]);
				ConstantArray *array = deref ? arrays.getptr(nir_deref_instr_get_variable(deref)) : nullptr;
				if (!array) {
					continue;
				}
				if (intr->intrinsic == nir_intrinsic_load_deref) {
					array->read = true;
				} else if (intr->intrinsic == nir_intrinsic_store_deref && i == 0 && deref->deref_type == nir_deref_type_array && nir_src_is_const(deref->arr.index) && nir_src_is_const(intr->src[1])) {
					const uint64_t index = nir_src_as_uint(deref->arr.index);
					const uint32_t value = uint32_t(nir_src_as_uint(intr->src[1]));
					if (index >= array->written.size() || (array->written[index] && array->initializer->elements[index]->values[0].u32 != value)) {
						array->constant = false;
					} else {
						array->written[index] = true;
						array->initializer->elements[index]->values[0].u32 = value;
					}
				} else {
					array->constant = false;
				}
			}
		}
	}

	bool changed = false;
	for (KeyValue<nir_variable *, ConstantArray> &E : arrays) {
		if (!E.value.constant || !E.value.read) {
			continue;
		}
		nir_variable *var = E.key;
		exec_node_remove(&var->node);
		var->data.mode = nir_var_mem_constant;
		var->constant_initializer = E.value.initializer;
		nir_shader_add_variable(p_shader, var);
		changed = true;
	}
	if (!changed) {
		return false;
	}

	nir_foreach_block(block, impl) {
		nir_foreach_instr_safe(instr, block) {
			if (instr->type != nir_instr_type_intrinsic) {
				continue;
			}
			nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
			if (intr->intrinsic == nir_intrinsic_store_deref) {
				nir_variable *var = nir_deref_instr_get_variable(nir_src_as_deref(intr->src[0]));
				if (var && var->data.mode == nir_var_mem_constant) {
					nir_instr_remove(instr);
				}
			}
		}
	}
	nir_progress(true, impl, nir_metadata_control_flow);
	nir_fixup_deref_modes(p_shader);
	nir_opt_dce(p_shader);
	return true;
}

bool RenderingShaderContainerD3D12::_convert_spirv_to_nir(Span<ReflectShaderStage> p_spirv, const nir_shader_compiler_options *p_compiler_options, HashMap<int, nir_shader *> &r_stages_nir_shaders, Vector<RenderingDeviceCommons::ShaderStage> &r_stages, BitField<RenderingDeviceCommons::ShaderStage> &r_stages_processed, Vector<ShaderConfigDataD3D12> &r_shader_configs) {
	r_stages_processed.clear();

	dxil_spirv_runtime_conf dxil_runtime_conf = {};
	dxil_runtime_conf.runtime_data_cbv.register_space = ROOT_CONSTANT_SPACE;
	dxil_runtime_conf.runtime_data_cbv.base_shader_register = RUNTIME_DATA_REGISTER;
	dxil_runtime_conf.push_constant_cbv.register_space = ROOT_CONSTANT_SPACE;
	dxil_runtime_conf.push_constant_cbv.base_shader_register = ROOT_CONSTANT_REGISTER;
	dxil_runtime_conf.first_vertex_and_base_instance_mode = DXIL_SPIRV_SYSVAL_TYPE_ZERO;
	dxil_runtime_conf.workgroup_id_mode = DXIL_SPIRV_SYSVAL_TYPE_ZERO;

	// Explicitly keeping these false because converting UAV descriptors to SRVs do not seem to have real performance benefits on desktop GPUs.
	// It also makes it easier to implement descriptor heaps and enhanced barriers.
	dxil_runtime_conf.declared_read_only_images_as_srvs = false;
	dxil_runtime_conf.inferred_read_only_images_as_srvs = false;

	// Loads from a readonly buffer_reference block go through a raw SRV, as reads of a readonly storage buffer binding do
	// (buffer_get_device_address() places it after the buffer's raw UAV). The render graph declares these reads as
	// shader resource access, which matches the SRV.
	dxil_runtime_conf.read_only_buffer_device_addresses_as_srvs = true;

	// Translate SPIR-V to NIR.
	LocalVector<KeyValue<RenderingDeviceCommons::ShaderStage, nir_shader *>> translated;
	for (uint64_t i = 0; i < p_spirv.size(); i++) {
		RenderingDeviceCommons::ShaderStage stage = p_spirv[i].shader_stage;
		RenderingDeviceCommons::ShaderStage stage_flag = (RenderingDeviceCommons::ShaderStage)(1 << stage);
		r_stages.push_back(stage);
		r_stages_processed.set_flag(stage_flag);

		const char *entry_point = "main";
		static const mesa_shader_stage SPIRV_TO_MESA_STAGES[RenderingDeviceCommons::SHADER_STAGE_MAX] = {
			MESA_SHADER_VERTEX, // SHADER_STAGE_VERTEX
			MESA_SHADER_FRAGMENT, // SHADER_STAGE_FRAGMENT
			MESA_SHADER_TESS_CTRL, // SHADER_STAGE_TESSELATION_CONTROL
			MESA_SHADER_TESS_EVAL, // SHADER_STAGE_TESSELATION_EVALUATION
			MESA_SHADER_COMPUTE, // SHADER_STAGE_COMPUTE
			MESA_SHADER_RAYGEN, // SHADER_STAGE_RAYGEN,
			MESA_SHADER_ANY_HIT, // SHADER_STAGE_ANY_HIT
			MESA_SHADER_CLOSEST_HIT, // SHADER_STAGE_CLOSEST_HIT
			MESA_SHADER_MISS, // SHADER_STAGE_MISS
			MESA_SHADER_INTERSECTION, // SHADER_STAGE_INTERSECTION
		};

		const Vector<uint32_t> code = _remap_spirv_bindings(p_spirv[i].spirv());
		if (_declares_opacity_micromaps(code)) {
			opacity_micromap_stages.set_flag(stage_flag);
		}
		nir_shader *shader = spirv_to_nir(
				code.ptr(),
				code.size(),
				nullptr,
				0,
				SPIRV_TO_MESA_STAGES[stage],
				entry_point,
				_dxil_spirv_options(),
				p_compiler_options);

		ERR_FAIL_NULL_V_MSG(shader, false, "Shader translation (step 1) at stage " + String(RenderingDeviceCommons::SHADER_STAGE_NAMES[stage]) + " failed.");
		_place_unbounded_arrays(shader);
		translated.push_back({ stage, shader });
	}

	// spirv_to_nir drops the ray payload a stage declares without using it, and DXIL then has no type for the payload
	// parameter that DXR requires of any-hit, closest-hit and miss shaders. They get back the type a sibling stage of
	// this shader declares, the same type then for every stage of the pipeline. Likewise for the hit attributes.
	const glsl_type *payload_type = nullptr;
	const glsl_type *attribute_type = nullptr;
	for (const KeyValue<RenderingDeviceCommons::ShaderStage, nir_shader *> &E : translated) {
		nir_foreach_variable_with_modes(var, E.value, nir_var_shader_call_data) {
			payload_type = payload_type ? payload_type : var->type;
		}
		nir_foreach_variable_with_modes(var, E.value, nir_var_ray_hit_attrib) {
			attribute_type = attribute_type ? attribute_type : var->type;
		}
	}
	auto has_variable = [](nir_shader *p_shader, nir_variable_mode p_mode) -> bool {
		nir_foreach_variable_with_modes(var, p_shader, p_mode) {
			return true;
		}
		return false;
	};
	for (const KeyValue<RenderingDeviceCommons::ShaderStage, nir_shader *> &E : translated) {
		const bool needs_payload = E.key == RenderingDeviceCommons::SHADER_STAGE_ANY_HIT || E.key == RenderingDeviceCommons::SHADER_STAGE_CLOSEST_HIT || E.key == RenderingDeviceCommons::SHADER_STAGE_MISS;
		const bool needs_attributes = E.key == RenderingDeviceCommons::SHADER_STAGE_ANY_HIT || E.key == RenderingDeviceCommons::SHADER_STAGE_CLOSEST_HIT;
		if (needs_payload && payload_type && !has_variable(E.value, nir_var_shader_call_data)) {
			nir_variable_create(E.value, nir_var_shader_call_data, payload_type, "payload");
		}
		if (needs_attributes && attribute_type && !has_variable(E.value, nir_var_ray_hit_attrib)) {
			nir_variable_create(E.value, nir_var_ray_hit_attrib, attribute_type, "hit_attribs");
		}
	}

	for (const KeyValue<RenderingDeviceCommons::ShaderStage, nir_shader *> &E : translated) {
		const RenderingDeviceCommons::ShaderStage stage = E.key;
		nir_shader *shader = E.value;

		if (stage == RenderingDeviceCommons::SHADER_STAGE_VERTEX) {
			dxil_runtime_conf.yz_flip.y_mask = 0xffff;
			dxil_runtime_conf.yz_flip.mode = DXIL_SPIRV_Y_FLIP_UNCONDITIONAL;
		} else {
			dxil_runtime_conf.yz_flip.y_mask = 0;
			dxil_runtime_conf.yz_flip.mode = DXIL_SPIRV_YZ_FLIP_NONE;
		}

		dxil_spirv_nir_prep(shader);
		dxil_spirv_metadata dxil_metadata = {};
		dxil_spirv_nir_passes(shader, &dxil_runtime_conf, &dxil_metadata);

		bool has_payload = stage == RenderingDeviceCommons::SHADER_STAGE_ANY_HIT ||
				stage == RenderingDeviceCommons::SHADER_STAGE_CLOSEST_HIT ||
				stage == RenderingDeviceCommons::SHADER_STAGE_MISS;

		bool has_attribute = stage == RenderingDeviceCommons::SHADER_STAGE_ANY_HIT ||
				stage == RenderingDeviceCommons::SHADER_STAGE_CLOSEST_HIT;

		ShaderConfigDataD3D12 shader_config = {};
		if (has_payload) {
			shader_config.payload_size_in_bytes = sizeof(uint32_t);

			nir_foreach_variable_with_modes(var, shader, nir_var_shader_call_data) {
				unsigned size, alignment;
				glsl_get_natural_size_align_bytes(var->type, &size, &alignment);
				shader_config.payload_size_in_bytes = size;
			}
		}

		if (has_attribute) {
			shader_config.attribute_size_in_bytes = sizeof(uint32_t);

			nir_foreach_variable_with_modes(var, shader, nir_var_ray_hit_attrib) {
				unsigned size, alignment;
				glsl_get_natural_size_align_bytes(var->type, &size, &alignment);
				shader_config.attribute_size_in_bytes = size;
			}
		}

		r_shader_configs.push_back(shader_config);

		r_stages_nir_shaders[stage] = shader;
	}

	// Link NIR shaders.
	for (int i = RenderingDeviceCommons::SHADER_STAGE_MAX - 1; i >= 0; i--) {
		if (!r_stages_nir_shaders.has(i)) {
			continue;
		}
		nir_shader *shader = r_stages_nir_shaders[i];
		nir_shader *prev_shader = nullptr;
		for (int j = i - 1; j >= 0; j--) {
			if (r_stages_nir_shaders.has(j)) {
				prev_shader = r_stages_nir_shaders[j];
				break;
			}
		}
		if (prev_shader) {
			dxil_spirv_metadata dxil_metadata = {};
			dxil_spirv_nir_link(shader, prev_shader, &dxil_runtime_conf, &dxil_metadata);
		}
		// There is a bug in the Direct3D runtime during creation of a PSO with view instancing. If a fragment
		// shader uses front/back face detection (SV_IsFrontFace), its signature must include the pixel position
		// builtin variable (SV_Position), otherwise an Internal Runtime error will occur.
		if (i == RenderingDeviceCommons::SHADER_STAGE_FRAGMENT) {
			const bool use_front_face =
					nir_find_variable_with_location(shader, nir_var_shader_in, VARYING_SLOT_FACE) ||
					(shader->info.inputs_read & VARYING_BIT_FACE) ||
					nir_find_variable_with_location(shader, nir_var_system_value, SYSTEM_VALUE_FRONT_FACE) ||
					BITSET_TEST(shader->info.system_values_read, SYSTEM_VALUE_FRONT_FACE);
			const bool use_position =
					nir_find_variable_with_location(shader, nir_var_shader_in, VARYING_SLOT_POS) ||
					(shader->info.inputs_read & VARYING_BIT_POS) ||
					nir_find_variable_with_location(shader, nir_var_system_value, SYSTEM_VALUE_FRAG_COORD) ||
					BITSET_TEST(shader->info.system_values_read, SYSTEM_VALUE_FRAG_COORD);
			if (use_front_face && !use_position) {
				nir_variable *const pos = nir_variable_create(shader, nir_var_shader_in, glsl_vec4_type(), "gl_FragCoord");
				pos->data.location = VARYING_SLOT_POS;
				shader->info.inputs_read |= VARYING_BIT_POS;

				if (prev_shader) {
					dxil_reassign_driver_locations(shader, nir_var_shader_in, prev_shader->info.outputs_written, nullptr);
					dxil_reassign_driver_locations(prev_shader, nir_var_shader_out, shader->info.inputs_read, nullptr);
				}
			}
		}
	}

	return true;
}

struct GodotNirCallbackUserData {
	RenderingShaderContainerD3D12 *container;
	RenderingDeviceCommons::ShaderStage stage;
};

static dxil_shader_model shader_model_d3d_to_dxil(D3D_SHADER_MODEL p_d3d_shader_model) {
	static_assert(SHADER_MODEL_6_0 == 0x60000);
	static_assert(SHADER_MODEL_6_3 == 0x60003);
	static_assert(D3D_SHADER_MODEL_6_0 == 0x60);
	static_assert(D3D_SHADER_MODEL_6_3 == 0x63);
	return (dxil_shader_model)((p_d3d_shader_model >> 4) * 0x10000 + (p_d3d_shader_model & 0xf));
}

bool RenderingShaderContainerD3D12::_convert_nir_to_dxil(const HashMap<int, nir_shader *> &p_stages_nir_shaders, BitField<RenderingDeviceCommons::ShaderStage> p_stages_processed, HashMap<RenderingDeviceCommons::ShaderStage, Vector<uint8_t>> &r_dxil_blobs) {
	// Translate NIR to DXIL.
	for (KeyValue<int, nir_shader *> it : p_stages_nir_shaders) {
		RenderingDeviceCommons::ShaderStage stage = (RenderingDeviceCommons::ShaderStage)(it.key);
		GodotNirCallbackUserData godot_nir_callback_user_data;
		godot_nir_callback_user_data.container = this;
		godot_nir_callback_user_data.stage = stage;

		GodotNirCallbacks godot_nir_callbacks = {};
		godot_nir_callbacks.data = &godot_nir_callback_user_data;
		godot_nir_callbacks.report_resource = _nir_report_resource;
		godot_nir_callbacks.report_sc_bit_offset_fn = _nir_report_sc_bit_offset;
		godot_nir_callbacks.report_bitcode_bit_offset_fn = _nir_report_bitcode_bit_offset;

		nir_to_dxil_options nir_to_dxil_options = {};
		nir_to_dxil_options.environment = DXIL_ENVIRONMENT_VULKAN;
		nir_to_dxil_options.shader_model_max = shader_model_d3d_to_dxil(D3D_SHADER_MODEL(REQUIRED_SHADER_MODEL));
		nir_to_dxil_options.validator_version_max = NO_DXIL_VALIDATION;
		nir_to_dxil_options.godot_nir_callbacks = &godot_nir_callbacks;

		// Ray tracing stages: 6.3 for the libraries, 6.5 for ray queries, 6.6 for GPU pointers (descriptor heap indexing).
		// The driver only reports ray tracing on devices with Shader Model 6.6.
		switch (stage) {
			case RDC::SHADER_STAGE_RAYGEN:
			case RDC::SHADER_STAGE_ANY_HIT:
			case RDC::SHADER_STAGE_CLOSEST_HIT:
			case RDC::SHADER_STAGE_MISS:
			case RDC::SHADER_STAGE_INTERSECTION: {
				nir_to_dxil_options.shader_model_max = MAX(nir_to_dxil_options.shader_model_max, SHADER_MODEL_6_6);
			} break;
			default: {
			}
		}

		// For buffer device address, minimum 6.6 is required.
		if (reflection_data.has_physical_storage_buffer_addresses) {
			nir_to_dxil_options.shader_model_max = MAX(nir_to_dxil_options.shader_model_max, SHADER_MODEL_6_6);
		}

		dxil_logger logger = {};
		logger.log = [](void *p_priv, const char *p_msg) {
#ifdef DEBUG_ENABLED
			print_verbose(p_msg);
#endif
		};

		// A GLSL `discard` reaches DXIL as a divergent branch, which hangs Intel GPUs when a loop follows it.
		// `discard_ok` turns it into a conditional discard. Applied on every GPU: the shader cache is not keyed on it.
		{
			nir_opt_peephole_select_options peephole_options = {};
			peephole_options.limit = 8;
			peephole_options.indirect_load_ok = true;
			peephole_options.expensive_alu_ok = true;
			peephole_options.discard_ok = true;
			nir_opt_peephole_select(it.value, &peephole_options);
		}

		_declare_resources_as_arrays(it.value);
		_move_constant_arrays_to_globals(it.value);
		if (_uses_descriptor_heap_indexing(it.value)) {
			// Other stages stay at the required shader model: their DXIL does not change.
			uses_descriptor_heap_indexing = true;
			nir_to_dxil_options.shader_model_max = MAX(nir_to_dxil_options.shader_model_max, SHADER_MODEL_6_6);
		}
		if (_uses_ray_queries(it.value)) {
			// Ray queries outside the ray tracing stages (the path tracer's transparent pass): 6.5, and 6.6 where the device
			// reports ray tracing.
			nir_to_dxil_options.shader_model_max = MAX(nir_to_dxil_options.shader_model_max, SHADER_MODEL_6_6);
		}
		if (_uses_hit_objects(it.value)) {
			// Shader execution reordering: only compiled when the device has Shader Model 6.9.
			nir_to_dxil_options.shader_model_max = MAX(nir_to_dxil_options.shader_model_max, SHADER_MODEL_6_9);
		}
		if (opacity_micromap_stages.has_flag((RenderingDeviceCommons::ShaderStage)(1 << stage)) && _uses_ray_queries(it.value)) {
			// Ray queries that may meet opacity micromaps (AllocateRayQuery2): only compiled when the device has them, which
			// implies Shader Model 6.9.
			nir_to_dxil_options.ray_query_allow_opacity_micromaps = true;
			nir_to_dxil_options.shader_model_max = MAX(nir_to_dxil_options.shader_model_max, SHADER_MODEL_6_9);
		}

		blob dxil_blob = {};
		bool ok = nir_to_dxil(it.value, &nir_to_dxil_options, &logger, &dxil_blob);
		ERR_FAIL_COND_V_MSG(!ok, false, "Shader translation at stage " + String(RenderingDeviceCommons::SHADER_STAGE_NAMES[stage]) + " failed.");

		Vector<uint8_t> blob_copy;
		blob_copy.resize(dxil_blob.size);
		memcpy(blob_copy.ptrw(), dxil_blob.data, dxil_blob.size);
		blob_finish(&dxil_blob);
		r_dxil_blobs.insert(stage, blob_copy);
	}

	return true;
}

bool RenderingShaderContainerD3D12::_convert_spirv_to_dxil(Span<ReflectShaderStage> p_spirv, HashMap<RenderingDeviceCommons::ShaderStage, Vector<uint8_t>> &r_dxil_blobs, Vector<RenderingDeviceCommons::ShaderStage> &r_stages, BitField<RenderingDeviceCommons::ShaderStage> &r_stages_processed, Vector<ShaderConfigDataD3D12> &r_shader_configs) {
	r_dxil_blobs.clear();

	HashMap<int, nir_shader *> stages_nir_shaders;
	auto free_nir_shaders = [&]() {
		for (KeyValue<int, nir_shader *> &E : stages_nir_shaders) {
			ralloc_free(E.value);
		}
		stages_nir_shaders.clear();
	};

	// This structure must live as long as the shaders are alive.
	nir_shader_compiler_options compiler_options = {};
	const unsigned supported_bit_sizes = 16 | 32 | 64;
	dxil_get_nir_compiler_options(&compiler_options, shader_model_d3d_to_dxil(D3D_SHADER_MODEL(REQUIRED_SHADER_MODEL)), supported_bit_sizes, supported_bit_sizes);
	compiler_options.lower_base_vertex = false;

	// This is based on spirv2dxil.c. May need updates when it changes.
	// Also, this has to stay around until after linking.
	if (!_convert_spirv_to_nir(p_spirv, &compiler_options, stages_nir_shaders, r_stages, r_stages_processed, r_shader_configs)) {
		free_nir_shaders();
		return false;
	}

	if (!_convert_nir_to_dxil(stages_nir_shaders, r_stages_processed, r_dxil_blobs)) {
		free_nir_shaders();
		return false;
	}

	free_nir_shaders();
	return true;
}

void RenderingShaderContainerD3D12::_assign_dxil_slots() {
	const uint32_t uniform_count = reflection_binding_set_uniforms_data.size();
	dxil_binding_slots.resize(uniform_count);
	dxil_binding_spaces.resize(uniform_count);
	uint32_t next_slot = FIRST_RESOURCE_SLOT;
	uint32_t next_unbounded_space = UNBOUNDED_ARRAY_SPACE_BASE;
	// First the dynamic buffers (root descriptors: GPU-based validation's cost grows with their register), then the rest.
	for (uint32_t pass = 0; pass < 2; pass++) {
		for (uint32_t i = 0; i < uniform_count; i++) {
			const ReflectionBindingData &uniform = reflection_binding_set_uniforms_data[i];
			const bool root_descriptor = uniform.type == RDC::UNIFORM_TYPE_UNIFORM_BUFFER_DYNAMIC || uniform.type == RDC::UNIFORM_TYPE_STORAGE_BUFFER_DYNAMIC;
			if (root_descriptor != (pass == 0)) {
				continue;
			}

			dxil_binding_slots[i] = next_slot;
			dxil_binding_spaces[i] = 0;
			uint32_t slots = 1;
			if (uniform.unbounded) {
				ERR_FAIL_COND_MSG(next_unbounded_space > UNBOUNDED_ARRAY_SPACE_MAX, "Too many unbounded arrays in one shader for D3D12.");
				dxil_binding_spaces[i] = next_unbounded_space++;
			} else if (uniform.type == RDC::UNIFORM_TYPE_SAMPLER || uniform.type == RDC::UNIFORM_TYPE_SAMPLER_WITH_TEXTURE || uniform.type == RDC::UNIFORM_TYPE_TEXTURE || uniform.type == RDC::UNIFORM_TYPE_IMAGE || uniform.type == RDC::UNIFORM_TYPE_INPUT_ATTACHMENT) {
				// Arrays take one register per element.
				slots = (MAX(1u, uniform.length) + GODOT_NIR_BINDING_MULTIPLIER - 1) / GODOT_NIR_BINDING_MULTIPLIER;
			}
			next_slot += slots;
		}
	}
	dxil_binding_slots_end = next_slot;
}

bool RenderingShaderContainerD3D12::_uses_descriptor_heap_indexing(nir_shader *p_shader) {
	// A descriptor not loaded from a binding (vulkan_resource_index) comes from a GPU pointer's heap index
	// (dxil_spirv_nir_lower_buffer_device_address).
	nir_foreach_function_impl(impl, p_shader) {
		nir_foreach_block(block, impl) {
			nir_foreach_instr(instr, block) {
				if (instr->type != nir_instr_type_intrinsic) {
					continue;
				}
				nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
				if (intr->intrinsic != nir_intrinsic_load_vulkan_descriptor) {
					continue;
				}
				nir_instr *source = intr->src[0].ssa->parent_instr;
				if (source->type != nir_instr_type_intrinsic || nir_instr_as_intrinsic(source)->intrinsic != nir_intrinsic_vulkan_resource_index) {
					return true;
				}
			}
		}
	}
	return false;
}

bool RenderingShaderContainerD3D12::_uses_ray_queries(nir_shader *p_shader) {
	nir_foreach_function_impl(impl, p_shader) {
		nir_foreach_block(block, impl) {
			nir_foreach_instr(instr, block) {
				if (instr->type == nir_instr_type_intrinsic && nir_instr_as_intrinsic(instr)->intrinsic == nir_intrinsic_rq_initialize) {
					return true;
				}
			}
		}
	}
	return false;
}

bool RenderingShaderContainerD3D12::_declares_opacity_micromaps(Span<uint32_t> p_spirv) {
	// The capabilities come first, after the 5-word header: stop at the first other instruction.
	const uint32_t OP_CAPABILITY = 17;
	const uint32_t CAPABILITY_RAY_TRACING_OPACITY_MICROMAP_EXT = 5381;
	uint32_t i = 5;
	while (i < p_spirv.size()) {
		const uint32_t word_count = p_spirv[i] >> 16;
		const uint32_t opcode = p_spirv[i] & 0xffff;
		if (word_count == 0 || opcode != OP_CAPABILITY) {
			return false;
		}
		if (word_count >= 2 && i + 1 < p_spirv.size() && p_spirv[i + 1] == CAPABILITY_RAY_TRACING_OPACITY_MICROMAP_EXT) {
			return true;
		}
		i += word_count;
	}
	return false;
}

bool RenderingShaderContainerD3D12::_uses_hit_objects(nir_shader *p_shader) {
	nir_foreach_function_impl(impl, p_shader) {
		nir_foreach_function_temp_variable(var, impl) {
			if (var->data.hit_object) {
				return true;
			}
		}
	}
	return false;
}

void RenderingShaderContainerD3D12::_place_unbounded_arrays(nir_shader *p_shader) const {
	// nir_to_dxil declares no resource for a runtime-sized array. Each one goes to the register space _assign_dxil_slots()
	// gave it, at register 0, sized so that its range covers every index a shader can reach; the root signature range of
	// that space has no bound.
	bool changed = false;
	nir_foreach_variable_with_modes(var, p_shader, nir_var_uniform | nir_var_image) {
		if (!glsl_type_is_unsized_array(var->type)) {
			continue;
		}
		const uint32_t slot = var->data.binding / GODOT_NIR_BINDING_MULTIPLIER;
		for (uint32_t i = 0; i < dxil_binding_slots.size(); i++) {
			if (dxil_binding_slots[i] == slot && dxil_binding_spaces[i] != 0) {
				var->data.descriptor_set = dxil_binding_spaces[i];
				var->data.binding = 0;
				var->type = glsl_array_type(glsl_get_array_element(var->type), UNBOUNDED_ARRAY_DECLARED_LENGTH, glsl_get_explicit_stride(var->type));
				changed = true;
				break;
			}
		}
	}
	if (changed) {
		nir_fixup_deref_types(p_shader);
	}
}

uint32_t RenderingShaderContainerD3D12::_find_binding(uint32_t p_set, uint32_t p_binding) const {
	if (p_set >= (uint32_t)reflection_binding_set_uniforms_count.size()) {
		return UINT32_MAX;
	}
	uint32_t binding_start = 0;
	for (uint32_t i = 0; i < p_set; i++) {
		binding_start += reflection_binding_set_uniforms_count[i];
	}
	for (uint32_t i = 0; i < reflection_binding_set_uniforms_count[p_set]; i++) {
		if (reflection_binding_set_uniforms_data[binding_start + i].binding == p_binding) {
			return binding_start + i;
		}
	}
	return UINT32_MAX;
}

Vector<uint32_t> RenderingShaderContainerD3D12::_remap_spirv_bindings(Span<uint32_t> p_spirv) const {
	// Mesa (godot-nir-static) turns descriptor set S, binding B into register S * GODOT_NIR_DESCRIPTOR_SET_MULTIPLIER +
	// B * GODOT_NIR_BINDING_MULTIPLIER, all in space 0. Every resource is given set 0 and its slot as binding instead.
	static constexpr uint32_t SPV_OP_DECORATE = 71;
	static constexpr uint32_t SPV_DECORATION_BINDING = 33;
	static constexpr uint32_t SPV_DECORATION_DESCRIPTOR_SET = 34;
	static constexpr int64_t SPV_HEADER_WORDS = 5;

	Vector<uint32_t> code;
	code.resize(p_spirv.size());
	memcpy(code.ptrw(), p_spirv.ptr(), p_spirv.size() * sizeof(uint32_t));
	uint32_t *words = code.ptrw();

	struct Decorated {
		uint32_t set = 0;
		uint32_t binding = 0;
		int64_t set_word = -1;
		int64_t binding_word = -1;
	};
	HashMap<uint32_t, Decorated> decorated;
	for (int64_t i = SPV_HEADER_WORDS; i < code.size();) {
		const uint32_t opcode = words[i] & 0xffff;
		const uint32_t word_count = words[i] >> 16;
		ERR_FAIL_COND_V_MSG(word_count == 0 || i + word_count > code.size(), code, "Malformed SPIR-V.");
		if (opcode == SPV_OP_DECORATE && word_count >= 4) {
			const uint32_t decoration = words[i + 2];
			if (decoration == SPV_DECORATION_DESCRIPTOR_SET) {
				Decorated &d = decorated[words[i + 1]];
				d.set = words[i + 3];
				d.set_word = i + 3;
			} else if (decoration == SPV_DECORATION_BINDING) {
				Decorated &d = decorated[words[i + 1]];
				d.binding = words[i + 3];
				d.binding_word = i + 3;
			}
		}
		i += word_count;
	}

	uint32_t unreflected_slot = dxil_binding_slots_end;
	for (const KeyValue<uint32_t, Decorated> &E : decorated) {
		const Decorated &d = E.value;
		if (d.binding_word < 0) {
			continue;
		}
		const uint32_t index = _find_binding(d.set, d.binding);
		// A declared binding the reflection dropped (unused) still needs a register of its own.
		words[d.binding_word] = index != UINT32_MAX ? dxil_binding_slots[index] : unreflected_slot++;
		if (d.set_word >= 0) {
			words[d.set_word] = 0;
		}
	}
	return code;
}

bool RenderingShaderContainerD3D12::_generate_root_signature(BitField<RenderingDeviceCommons::ShaderStage> p_stages_processed) {
	// Root (push) constants.
	LocalVector<D3D12_ROOT_PARAMETER1> root_params;
	if (reflection_data_d3d12.dxil_push_constant_stages) {
		CD3DX12_ROOT_PARAMETER1 push_constant;
		push_constant.InitAsConstants(
				reflection_data.push_constant_size / sizeof(uint32_t),
				ROOT_CONSTANT_REGISTER,
				ROOT_CONSTANT_SPACE,
				stages_to_d3d12_visibility(reflection_data_d3d12.dxil_push_constant_stages));

		root_params.push_back(push_constant);
	}

	// NIR-DXIL runtime data.
	if (reflection_data_d3d12.nir_runtime_data_root_param_idx == 1) { // Set above to 1 when discovering runtime data is needed.
		bool is_compute = (reflection_data.pipeline_type == RDC::PIPELINE_TYPE_COMPUTE);
		uint32_t runtime_data_size = (is_compute ? sizeof(dxil_spirv_compute_runtime_data) : sizeof(dxil_spirv_vertex_runtime_data));
		D3D12_SHADER_VISIBILITY visibility = (is_compute ? D3D12_SHADER_VISIBILITY_ALL : D3D12_SHADER_VISIBILITY_VERTEX);

		reflection_data_d3d12.nir_runtime_data_root_param_idx = root_params.size();
		CD3DX12_ROOT_PARAMETER1 nir_runtime_data;
		nir_runtime_data.InitAsConstants(
				runtime_data_size / sizeof(uint32_t),
				RUNTIME_DATA_REGISTER,
				ROOT_CONSTANT_SPACE,
				visibility);
		root_params.push_back(nir_runtime_data);
	}

	// Descriptor tables (up to two per uniform set, for resources and/or samplers).
	// These have to stay around until serialization!
	struct TraceableDescriptorTable {
		uint32_t stages_mask = {};
		Vector<D3D12_DESCRIPTOR_RANGE1> ranges;
		uint32_t set = UINT_MAX;
	};

	uint32_t binding_start = 0;
	Vector<TraceableDescriptorTable> resource_tables_maps;
	Vector<TraceableDescriptorTable> sampler_tables_maps;
	for (uint32_t i = 0; i < reflection_binding_set_uniforms_count.size(); i++) {
		bool first_resource_in_set = true;
		bool first_sampler_in_set = true;
		uint32_t uniform_count = reflection_binding_set_uniforms_count[i];
		for (uint32_t j = 0; j < uniform_count; j++) {
			const ReflectionBindingData &uniform = reflection_binding_set_uniforms_data[binding_start + j];
			ReflectionBindingDataD3D12 &uniform_d3d12 = reflection_binding_set_uniforms_data_d3d12.ptrw()[binding_start + j];
#ifdef DEV_ENABLED
			bool really_used = uniform_d3d12.dxil_stages != 0;
			bool anybody_home = (ResourceClass)(uniform_d3d12.resource_class) != RES_CLASS_INVALID || uniform_d3d12.has_sampler;
			DEV_ASSERT(anybody_home == really_used);
#endif

			auto insert_range = [i](D3D12_DESCRIPTOR_RANGE_TYPE p_range_type,
										uint32_t p_num_descriptors,
										uint32_t p_dxil_register,
										uint32_t p_dxil_space,
										uint32_t p_dxil_stages_mask,
										uint32_t &r_descriptor_offset,
										uint32_t &r_descriptor_count,
										bool &r_first_in_set,
										Vector<TraceableDescriptorTable> &r_tables) {
				r_descriptor_offset = r_descriptor_count;

				if (r_first_in_set) {
					r_tables.resize(r_tables.size() + 1);
					r_first_in_set = false;
				}

				TraceableDescriptorTable &table = r_tables.write[r_tables.size() - 1];
				DEV_ASSERT(table.set == UINT_MAX || table.set == i);

				table.stages_mask |= p_dxil_stages_mask;
				table.set = i;

				CD3DX12_DESCRIPTOR_RANGE1 range;

				// Due to the aliasing hack for SRV-UAV of different families,
				// we can be causing an unintended change of data (sometimes the validation layers catch it).
				D3D12_DESCRIPTOR_RANGE_FLAGS flags = D3D12_DESCRIPTOR_RANGE_FLAG_NONE;
				if (p_range_type == D3D12_DESCRIPTOR_RANGE_TYPE_SRV || p_range_type == D3D12_DESCRIPTOR_RANGE_TYPE_UAV) {
					flags = D3D12_DESCRIPTOR_RANGE_FLAG_DATA_VOLATILE;
				} else if (p_range_type == D3D12_DESCRIPTOR_RANGE_TYPE_CBV) {
					flags = D3D12_DESCRIPTOR_RANGE_FLAG_DATA_STATIC_WHILE_SET_AT_EXECUTE;
				}

				if (p_num_descriptors == UINT_MAX) {
					// An unbounded array: as many descriptors as the uniform set gives it, not all of them initialized.
					flags |= D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE;
				}
				range.Init(p_range_type, p_num_descriptors, p_dxil_register, p_dxil_space, flags, r_descriptor_offset);
				if (p_num_descriptors != UINT_MAX) {
					r_descriptor_count += p_num_descriptors;
				}
				table.ranges.push_back(range);
			};

			D3D12_DESCRIPTOR_RANGE_TYPE range_type = (D3D12_DESCRIPTOR_RANGE_TYPE)UINT_MAX;
			bool has_sampler = false;
			uint32_t num_descriptors = 1;

			switch (uniform.type) {
				case RDC::UNIFORM_TYPE_SAMPLER: {
					has_sampler = true;
					num_descriptors = uniform.length;
				} break;
				case RDC::UNIFORM_TYPE_SAMPLER_WITH_TEXTURE: {
					range_type = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
					has_sampler = true;
					num_descriptors = MAX(1u, uniform.length);
				} break;
				case RDC::UNIFORM_TYPE_TEXTURE: {
					range_type = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
					num_descriptors = MAX(1u, uniform.length);
				} break;
				case RDC::UNIFORM_TYPE_IMAGE: {
					range_type = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
					num_descriptors = MAX(1u, uniform.length);
				} break;
				case RDC::UNIFORM_TYPE_TEXTURE_BUFFER: {
					CRASH_NOW_MSG("Unimplemented!");
				} break;
				case RDC::UNIFORM_TYPE_SAMPLER_WITH_TEXTURE_BUFFER: {
					CRASH_NOW_MSG("Unimplemented!");
				} break;
				case RDC::UNIFORM_TYPE_IMAGE_BUFFER: {
					CRASH_NOW_MSG("Unimplemented!");
				} break;
				case RDC::UNIFORM_TYPE_UNIFORM_BUFFER: {
					range_type = D3D12_DESCRIPTOR_RANGE_TYPE_CBV;
				} break;
				case RDC::UNIFORM_TYPE_UNIFORM_BUFFER_DYNAMIC: {
					range_type = D3D12_DESCRIPTOR_RANGE_TYPE_CBV;
				} break;
				case RDC::UNIFORM_TYPE_STORAGE_BUFFER: {
					range_type = uniform.writable ? D3D12_DESCRIPTOR_RANGE_TYPE_UAV : D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
				} break;
				case RDC::UNIFORM_TYPE_STORAGE_BUFFER_DYNAMIC: {
					range_type = uniform.writable ? D3D12_DESCRIPTOR_RANGE_TYPE_UAV : D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
				} break;
				case RDC::UNIFORM_TYPE_INPUT_ATTACHMENT: {
					range_type = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
				} break;
				case RDC::UNIFORM_TYPE_ACCELERATION_STRUCTURE: {
					range_type = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
				} break;
				default: {
					DEV_ASSERT(false);
				}
			}

			uint32_t dxil_register = dxil_binding_slots[binding_start + j] * GODOT_NIR_BINDING_MULTIPLIER;
			const uint32_t dxil_space = dxil_binding_spaces[binding_start + j];
			if (uniform.unbounded) {
				dxil_register = 0;
				num_descriptors = UINT_MAX;
			}
			if (range_type != (D3D12_DESCRIPTOR_RANGE_TYPE)UINT_MAX) {
				// Dynamic buffers are converted to root descriptors to prevent copying descriptors during command recording.
				// Out of bounds accesses are not a concern because that's already undefined behavior on Vulkan.
				if (uniform.type == RDC::UNIFORM_TYPE_UNIFORM_BUFFER_DYNAMIC || uniform.type == RDC::UNIFORM_TYPE_STORAGE_BUFFER_DYNAMIC) {
					CD3DX12_ROOT_PARAMETER1 root_param = {};
					D3D12_SHADER_VISIBILITY visibility = stages_to_d3d12_visibility(uniform.stages);

					switch (range_type) {
						case D3D12_DESCRIPTOR_RANGE_TYPE_CBV: {
							root_param.InitAsConstantBufferView(dxil_register, 0, D3D12_ROOT_DESCRIPTOR_FLAG_DATA_STATIC_WHILE_SET_AT_EXECUTE, visibility);
						} break;
						case D3D12_DESCRIPTOR_RANGE_TYPE_SRV: {
							root_param.InitAsShaderResourceView(dxil_register, 0, D3D12_ROOT_DESCRIPTOR_FLAG_DATA_VOLATILE, visibility);
						} break;
						case D3D12_DESCRIPTOR_RANGE_TYPE_UAV: {
							root_param.InitAsUnorderedAccessView(dxil_register, 0, D3D12_ROOT_DESCRIPTOR_FLAG_DATA_VOLATILE, visibility);
						} break;
						default: {
							DEV_ASSERT(false && "Unrecognized range type.");
						} break;
					}

					uniform_d3d12.root_param_idx = root_params.size();
					root_params.push_back(root_param);
				} else {
					insert_range(
							range_type,
							num_descriptors,
							dxil_register,
							dxil_space,
							uniform.stages,
							uniform_d3d12.resource_descriptor_offset,
							reflection_binding_set_data_d3d12.ptrw()[i].resource_descriptor_count,
							first_resource_in_set,
							resource_tables_maps);
				}
			}

			if (has_sampler) {
				insert_range(
						D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER,
						num_descriptors,
						dxil_register,
						dxil_space,
						uniform.stages,
						uniform_d3d12.sampler_descriptor_offset,
						reflection_binding_set_data_d3d12.ptrw()[i].sampler_descriptor_count,
						first_sampler_in_set,
						sampler_tables_maps);
			}
		}

		binding_start += uniform_count;
	}

	for (const TraceableDescriptorTable &table : resource_tables_maps) {
		for (uint32_t r = 0; r + 1 < (uint32_t)table.ranges.size(); r++) {
			// The uniform set appends its elements after the other descriptors of the set.
			ERR_FAIL_COND_V_MSG(table.ranges[r].NumDescriptors == UINT_MAX, false, "D3D12: an unbounded array must be the last uniform of its set.");
		}
		CD3DX12_ROOT_PARAMETER1 root_table = {};
		root_table.InitAsDescriptorTable(table.ranges.size(), table.ranges.ptr(), stages_to_d3d12_visibility(table.stages_mask));
		reflection_binding_set_data_d3d12.ptrw()[table.set].resource_root_param_idx = root_params.size();
		root_params.push_back(root_table);
	}

	for (const TraceableDescriptorTable &table : sampler_tables_maps) {
		CD3DX12_ROOT_PARAMETER1 root_table = {};
		root_table.InitAsDescriptorTable(table.ranges.size(), table.ranges.ptr(), stages_to_d3d12_visibility(table.stages_mask));
		reflection_binding_set_data_d3d12.ptrw()[table.set].sampler_root_param_idx = root_params.size();
		root_params.push_back(root_table);
	}

	CD3DX12_VERSIONED_ROOT_SIGNATURE_DESC root_sig_desc = {};
	D3D12_ROOT_SIGNATURE_FLAGS root_sig_flags =
			D3D12_ROOT_SIGNATURE_FLAG_DENY_HULL_SHADER_ROOT_ACCESS |
			D3D12_ROOT_SIGNATURE_FLAG_DENY_DOMAIN_SHADER_ROOT_ACCESS |
			D3D12_ROOT_SIGNATURE_FLAG_DENY_GEOMETRY_SHADER_ROOT_ACCESS;

	if (!p_stages_processed.has_flag(RenderingDeviceCommons::SHADER_STAGE_VERTEX_BIT)) {
		root_sig_flags |= D3D12_ROOT_SIGNATURE_FLAG_DENY_VERTEX_SHADER_ROOT_ACCESS;
	}

	if (!p_stages_processed.has_flag(RenderingDeviceCommons::SHADER_STAGE_FRAGMENT_BIT)) {
		root_sig_flags |= D3D12_ROOT_SIGNATURE_FLAG_DENY_PIXEL_SHADER_ROOT_ACCESS;
	}

	if (reflection_data.vertex_input_mask) {
		root_sig_flags |= D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;
	}

	if (uses_descriptor_heap_indexing || reflection_data.has_physical_storage_buffer_addresses) {
		root_sig_flags |= D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED;
	}

	root_sig_desc.Init_1_1(root_params.size(), root_params.ptr(), 0, nullptr, root_sig_flags);

	// Create and store the root signature and its CRC32.
	ID3DBlob *error_blob = nullptr;
	ID3DBlob *root_sig_blob = nullptr;
	HRESULT res = D3DX12SerializeVersionedRootSignature(HMODULE(lib_d3d12), &root_sig_desc, D3D_ROOT_SIGNATURE_VERSION_1_1, &root_sig_blob, &error_blob);
	if (SUCCEEDED(res)) {
		root_signature_bytes.resize(root_sig_blob->GetBufferSize());
		memcpy(root_signature_bytes.ptrw(), root_sig_blob->GetBufferPointer(), root_sig_blob->GetBufferSize());

		root_signature_crc = crc32(0, nullptr, 0);
		root_signature_crc = crc32(root_signature_crc, (const Bytef *)root_sig_blob->GetBufferPointer(), root_sig_blob->GetBufferSize());

		return true;
	} else {
		if (root_sig_blob != nullptr) {
			root_sig_blob->Release();
		}

		String error_string;
		if (error_blob != nullptr) {
			error_string = vformat("Serialization of root signature failed with error 0x%08ux and the following message:\n%s", uint32_t(res), String::ascii(Span((char *)error_blob->GetBufferPointer(), error_blob->GetBufferSize())));
			error_blob->Release();
		} else {
			error_string = vformat("Serialization of root signature failed with error 0x%08ux", uint32_t(res));
		}

		ERR_FAIL_V_MSG(false, error_string);
	}
}

void RenderingShaderContainerD3D12::_nir_report_resource(uint32_t p_register, uint32_t p_space, uint32_t p_dxil_type, void *p_data) {
	const GodotNirCallbackUserData &user_data = *(GodotNirCallbackUserData *)p_data;

	// Types based on Mesa's dxil_container.h.
	static const uint32_t DXIL_RES_SAMPLER = 1;
	static const ResourceClass DXIL_TYPE_TO_CLASS[] = {
		RES_CLASS_INVALID, // DXIL_RES_INVALID
		RES_CLASS_INVALID, // DXIL_RES_SAMPLER
		RES_CLASS_CBV, // DXIL_RES_CBV
		RES_CLASS_SRV, // DXIL_RES_SRV_TYPED
		RES_CLASS_SRV, // DXIL_RES_SRV_RAW
		RES_CLASS_SRV, // DXIL_RES_SRV_STRUCTURED
		RES_CLASS_UAV, // DXIL_RES_UAV_TYPED
		RES_CLASS_UAV, // DXIL_RES_UAV_RAW
		RES_CLASS_UAV, // DXIL_RES_UAV_STRUCTURED
		RES_CLASS_INVALID, // DXIL_RES_UAV_STRUCTURED_WITH_COUNTER
	};

	DEV_ASSERT(p_dxil_type < ARRAY_SIZE(DXIL_TYPE_TO_CLASS));
	ResourceClass resource_class = DXIL_TYPE_TO_CLASS[p_dxil_type];

	if (p_register == ROOT_CONSTANT_REGISTER && p_space == ROOT_CONSTANT_SPACE) {
		DEV_ASSERT(resource_class == RES_CLASS_CBV);
		user_data.container->reflection_data_d3d12.dxil_push_constant_stages |= (1 << user_data.stage);
	} else if (p_register == RUNTIME_DATA_REGISTER && p_space == ROOT_CONSTANT_SPACE) {
		DEV_ASSERT(resource_class == RES_CLASS_CBV);
		user_data.container->reflection_data_d3d12.nir_runtime_data_root_param_idx = 1; // Temporary, to be determined later.
	} else {
		const uint32_t slot = p_space == 0 ? p_register / GODOT_NIR_BINDING_MULTIPLIER : 0;
		const LocalVector<uint32_t> &slots = user_data.container->dxil_binding_slots;
		const LocalVector<uint32_t> &spaces = user_data.container->dxil_binding_spaces;

		[[maybe_unused]] bool found = false;
		for (uint32_t i = 0; i < slots.size(); i++) {
			ReflectionBindingDataD3D12 &uniform_d3d12 = user_data.container->reflection_binding_set_uniforms_data_d3d12.ptrw()[i];
			if (spaces[i] != p_space || (p_space == 0 && slots[i] != slot)) {
				continue;
			}

			uniform_d3d12.dxil_stages |= (1 << user_data.stage);
			if (resource_class != RES_CLASS_INVALID) {
				DEV_ASSERT(uniform_d3d12.resource_class == (uint32_t)RES_CLASS_INVALID || uniform_d3d12.resource_class == (uint32_t)resource_class);
				uniform_d3d12.resource_class = resource_class;
			} else if (p_dxil_type == DXIL_RES_SAMPLER) {
				uniform_d3d12.has_sampler = (uint32_t)true;
			} else {
				DEV_ASSERT(false && "Unknown resource class.");
			}
			found = true;
		}

		DEV_ASSERT(found);
	}
}

void RenderingShaderContainerD3D12::_nir_report_sc_bit_offset(uint32_t p_sc_id, uint64_t p_bit_offset, void *p_data) {
	const GodotNirCallbackUserData &user_data = *(GodotNirCallbackUserData *)p_data;
	[[maybe_unused]] bool found = false;
	for (int64_t i = 0; i < user_data.container->reflection_specialization_data.size(); i++) {
		const ReflectionSpecializationData &sc = user_data.container->reflection_specialization_data[i];
		ReflectionSpecializationDataD3D12 &sc_d3d12 = user_data.container->reflection_specialization_data_d3d12.ptrw()[i];
		if (sc.constant_id != p_sc_id) {
			continue;
		}

		uint32_t offset_idx = SHADER_STAGES_BIT_OFFSET_INDICES[user_data.stage];
		DEV_ASSERT(sc_d3d12.stages_bit_offsets[offset_idx] == 0);
		sc_d3d12.stages_bit_offsets[offset_idx] = p_bit_offset;
		found = true;
		break;
	}

	DEV_ASSERT(found);
}

void RenderingShaderContainerD3D12::_nir_report_bitcode_bit_offset(uint64_t p_bit_offset, void *p_data) {
	DEV_ASSERT(p_bit_offset % 8 == 0);

	const GodotNirCallbackUserData &user_data = *(GodotNirCallbackUserData *)p_data;
	uint32_t offset_idx = SHADER_STAGES_BIT_OFFSET_INDICES[user_data.stage];
	for (int64_t i = 0; i < user_data.container->reflection_specialization_data.size(); i++) {
		ReflectionSpecializationDataD3D12 &sc_d3d12 = user_data.container->reflection_specialization_data_d3d12.ptrw()[i];
		if (sc_d3d12.stages_bit_offsets[offset_idx] == 0) {
			// This SC has been optimized out from this stage.
			continue;
		}

		sc_d3d12.stages_bit_offsets[offset_idx] += p_bit_offset;
	}
}
#endif

void RenderingShaderContainerD3D12::_set_from_shader_reflection_post(const ReflectShader &p_shader) {
	reflection_binding_set_data_d3d12.resize(reflection_binding_set_uniforms_count.size());
	reflection_binding_set_uniforms_data_d3d12.resize(reflection_binding_set_uniforms_data.size());
	reflection_specialization_data_d3d12.resize(reflection_specialization_data.size());

	// Sort bindings inside each uniform set. This guarantees the root signature will be generated in the correct order.
	SortArray<ReflectionBindingData> sorter;
	uint32_t binding_start = 0;
	for (uint32_t i = 0; i < reflection_binding_set_uniforms_count.size(); i++) {
		uint32_t uniform_count = reflection_binding_set_uniforms_count[i];
		if (uniform_count > 0) {
			sorter.sort(&reflection_binding_set_uniforms_data.ptrw()[binding_start], uniform_count);
			binding_start += uniform_count;
		}
	}
}

bool RenderingShaderContainerD3D12::_set_code_from_spirv(const ReflectShader &p_shader) {
#if NIR_ENABLED
	const LocalVector<ReflectShaderStage> &p_spirv = p_shader.shader_stages;
	reflection_data_d3d12.nir_runtime_data_root_param_idx = UINT32_MAX;
	_assign_dxil_slots();

	for (int64_t i = 0; i < reflection_specialization_data.size(); i++) {
		DEV_ASSERT(reflection_specialization_data[i].constant_id < (sizeof(reflection_data_d3d12.spirv_specialization_constants_ids_mask) * 8) && "Constant IDs with values above 31 are not supported.");
		reflection_data_d3d12.spirv_specialization_constants_ids_mask |= (1 << reflection_specialization_data[i].constant_id);
	}

	// Translate SPIR-V shaders to DXIL, and collect shader info from the new representation.
	HashMap<RenderingDeviceCommons::ShaderStage, Vector<uint8_t>> dxil_blobs;
	Vector<RenderingDeviceCommons::ShaderStage> stages;
	BitField<RenderingDeviceCommons::ShaderStage> stages_processed = {};
	if (!_convert_spirv_to_dxil(p_spirv, dxil_blobs, stages, stages_processed, shader_config_data_d3d12)) {
		return false;
	}

	// Patch with default values of specialization constants.
	DEV_ASSERT(reflection_specialization_data.size() == reflection_specialization_data_d3d12.size());
	for (int32_t i = 0; i < reflection_specialization_data.size(); i++) {
		const ReflectionSpecializationData &sc = reflection_specialization_data[i];
		const ReflectionSpecializationDataD3D12 &sc_d3d12 = reflection_specialization_data_d3d12[i];
		RenderingDXIL::patch_specialization_constant((RenderingDeviceCommons::PipelineSpecializationConstantType)(sc.type), &sc.int_value, sc_d3d12.stages_bit_offsets, dxil_blobs, true);
	}

	// Sign.
	uint32_t shader_index = 0;
	for (KeyValue<RenderingDeviceCommons::ShaderStage, Vector<uint8_t>> &E : dxil_blobs) {
		RenderingDXIL::sign_bytecode(E.key, E.value);
		_dxil_validate(shader_name, E.key, E.value);
	}

	// Store compressed DXIL blobs as the shaders.
	shaders.resize(p_spirv.size());
	for (int64_t i = 0; i < shaders.size(); i++) {
		const PackedByteArray &dxil_bytes = dxil_blobs[stages[i]];
		RenderingShaderContainer::Shader &shader = shaders.ptrw()[i];
		uint32_t compressed_size = 0;
		shader.shader_stage = stages[i];
		shader.code_decompressed_size = dxil_bytes.size();
		shader.code_compressed_bytes.resize(dxil_bytes.size());

		bool compressed = compress_code(dxil_bytes.ptr(), dxil_bytes.size(), shader.code_compressed_bytes.ptrw(), &compressed_size, &shader.code_compression_flags);
		ERR_FAIL_COND_V_MSG(!compressed, false, vformat("Failed to compress native code to native for SPIR-V #%d.", shader_index));

		shader.code_compressed_bytes.resize(compressed_size);
	}

	if (!_generate_root_signature(stages_processed)) {
		return false;
	}

	return true;
#else
	ERR_FAIL_V_MSG(false, "Shader compilation is not supported at runtime without NIR.");
#endif
}

RenderingShaderContainerD3D12::RenderingShaderContainerD3D12() {
	// Default empty constructor.
}

RenderingShaderContainerD3D12::RenderingShaderContainerD3D12(void *p_lib_d3d12) {
	lib_d3d12 = p_lib_d3d12;
}

RenderingShaderContainerD3D12::ShaderReflectionD3D12 RenderingShaderContainerD3D12::get_shader_reflection_d3d12() const {
	ShaderReflectionD3D12 reflection;
	reflection.spirv_specialization_constants_ids_mask = reflection_data_d3d12.spirv_specialization_constants_ids_mask;
	reflection.dxil_push_constant_stages = reflection_data_d3d12.dxil_push_constant_stages;
	reflection.nir_runtime_data_root_param_idx = reflection_data_d3d12.nir_runtime_data_root_param_idx;
	reflection.reflection_binding_sets_d3d12 = reflection_binding_set_data_d3d12;
	reflection.reflection_specialization_data_d3d12 = reflection_specialization_data_d3d12;
	reflection.root_signature_bytes = root_signature_bytes;
	reflection.root_signature_crc = root_signature_crc;
	reflection.shader_config_data_d3d12 = shader_config_data_d3d12;

	// Transform data vector into a vector of vectors that's easier to user.
	uint32_t uniform_index = 0;
	reflection.reflection_binding_set_uniforms_d3d12.resize(reflection_binding_set_uniforms_count.size());
	for (int64_t i = 0; i < reflection.reflection_binding_set_uniforms_d3d12.size(); i++) {
		Vector<ReflectionBindingDataD3D12> &uniforms = reflection.reflection_binding_set_uniforms_d3d12.ptrw()[i];
		uniforms.resize(reflection_binding_set_uniforms_count[i]);
		for (int64_t j = 0; j < uniforms.size(); j++) {
			uniforms.ptrw()[j] = reflection_binding_set_uniforms_data_d3d12[uniform_index];
			uniform_index++;
		}
	}

	return reflection;
}

// RenderingShaderContainerFormatD3D12

void RenderingShaderContainerFormatD3D12::set_lib_d3d12(void *p_lib_d3d12) {
	lib_d3d12 = p_lib_d3d12;
}

Ref<RenderingShaderContainer> RenderingShaderContainerFormatD3D12::create_container() const {
	return memnew(RenderingShaderContainerD3D12(lib_d3d12));
}

RenderingDeviceCommons::ShaderLanguageVersion RenderingShaderContainerFormatD3D12::get_shader_language_version() const {
	// NIR-DXIL is Vulkan 1.1-conformant.
	return SHADER_LANGUAGE_VULKAN_VERSION_1_1;
}

RenderingDeviceCommons::ShaderSpirvVersion RenderingShaderContainerFormatD3D12::get_shader_spirv_version(ShaderStage p_stage) const {
	// The SPIR-V part of Mesa supports 1.6, but:
	// - SPIRV-Reflect won't be able to parse the compute workgroup size.
	// - We want to play it safe with NIR-DXIL.
	return SHADER_SPIRV_VERSION_1_5;
}

RenderingShaderContainerFormatD3D12::RenderingShaderContainerFormatD3D12() {
	glsl_type_singleton_init_or_ref();
}

RenderingShaderContainerFormatD3D12::~RenderingShaderContainerFormatD3D12() {
	glsl_type_singleton_decref();
}
