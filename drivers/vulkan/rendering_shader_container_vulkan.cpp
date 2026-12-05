/**************************************************************************/
/*  rendering_shader_container_vulkan.cpp                                 */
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

#include "rendering_shader_container_vulkan.h"

#include "core/os/os.h"

#include <thirdparty/misc/smolv.h>

#include <spirv-tools/optimizer.hpp>

// SPIR-V optimization.
//
// glslang emits SPIR-V without optimizing it (every local is a Function variable, every if a branch). The other paths
// optimize before the driver sees the code (Mesa's NIR passes on D3D12), and engines that target Vulkan commonly run
// SPIRV-Tools' optimizer on their modules. Fed glslang's SPIR-V, NVIDIA's Vulkan compiler capped Forward+'s scene
// shader at 96 registers and spilled to local memory (D3D12: 128 registers, no spill); the opaque pass was ~13 % faster
// once inlined and in SSA form (VULKAN-SPIRV-OPT-FIXES.md).
//
// Only the vertex, fragment and compute stages are optimized: the ray tracing stages gained nothing in measurements,
// and their shape is tuned around Vulkan driver defects (VK-SER-PAYLOAD-AUDIT.md).

bool RenderingShaderContainerVulkan::is_spirv_optimization_enabled() {
	static const bool enabled = OS::get_singleton()->get_environment("GODOT_VK_SPIRV_OPT") != "0";
	return enabled;
}

static spv_target_env _spirv_target_env(uint32_t p_spirv_version_word) {
	// The SPIR-V header's version word is 0x00MMmm00.
	const uint32_t minor = (p_spirv_version_word >> 8) & 0xFF;
	if (minor >= 6) {
		return SPV_ENV_VULKAN_1_3;
	} else if (minor == 5) {
		return SPV_ENV_VULKAN_1_2;
	} else if (minor == 4) {
		return SPV_ENV_VULKAN_1_1_SPIRV_1_4;
	}
	return SPV_ENV_VULKAN_1_1;
}

// Returns an empty vector when the module is kept as it is.
static std::vector<uint32_t> _optimize_spirv(Span<uint32_t> p_spirv, RenderingDeviceCommons::ShaderStage p_stage) {
	if (p_stage != RenderingDeviceCommons::SHADER_STAGE_VERTEX && p_stage != RenderingDeviceCommons::SHADER_STAGE_FRAGMENT && p_stage != RenderingDeviceCommons::SHADER_STAGE_COMPUTE) {
		return std::vector<uint32_t>();
	}
	if (p_spirv.size() < 5) {
		return std::vector<uint32_t>();
	}

	String messages;
	spvtools::Optimizer optimizer(_spirv_target_env(p_spirv[1]));
	optimizer.SetMessageConsumer([&messages](spv_message_level_t p_level, const char *, const spv_position_t &, const char *p_message) {
		if (p_level <= SPV_MSG_ERROR) {
			messages += String::utf8(p_message) + " ";
		}
	});
	// The opening passes of SPIRV-Tools' performance recipe (RegisterPerformancePasses()): inline every function, then
	// promote function-scope variables to SSA values. The whole recipe cost twice the CPU time for a slower opaque pass
	// on NVIDIA (scalar replacement, constant propagation and redundancy elimination leave the driver's compiler less
	// to work with); see VULKAN-SPIRV-OPT-FIXES.md. The bindings, specialization constants and stage interface the
	// reflection was made from must stay as they are: re-spirv applies the specialization constants when a pipeline is
	// created.
	const bool preserve_interface = true;
	optimizer.RegisterPass(spvtools::CreateWrapOpKillPass())
			.RegisterPass(spvtools::CreateMergeReturnPass())
			.RegisterPass(spvtools::CreateInlineExhaustivePass())
			.RegisterPass(spvtools::CreateEliminateDeadFunctionsPass())
			.RegisterPass(spvtools::CreatePrivateToLocalPass())
			.RegisterPass(spvtools::CreateLocalSingleBlockLoadStoreElimPass())
			.RegisterPass(spvtools::CreateLocalSingleStoreElimPass())
			.RegisterPass(spvtools::CreateSSARewritePass())
			.RegisterPass(spvtools::CreateAggressiveDCEPass(preserve_interface))
			.RegisterPass(spvtools::CreateBlockMergePass());

	spvtools::ValidatorOptions validator_options;
	// GLSL's std430 / scalar layouts and buffer references (GL_EXT_scalar_block_layout) are valid Vulkan layouts.
	validator_options.SetScalarBlockLayout(true);
	spvtools::OptimizerOptions options;
	options.set_preserve_bindings(true);
	options.set_preserve_spec_constants(true);
	options.set_validator_options(validator_options);

	std::vector<uint32_t> optimized;
	if (!optimizer.Run(p_spirv.ptr(), p_spirv.size(), &optimized, options) || optimized.empty()) {
		print_verbose(vformat("Vulkan: SPIR-V optimization skipped for a %s stage: %s", RenderingDeviceCommons::SHADER_STAGE_NAMES[p_stage], messages));
		return std::vector<uint32_t>();
	}
	return optimized;
}

// RenderingShaderContainerVulkan

const uint32_t RenderingShaderContainerVulkan::FORMAT_VERSION = 1;

uint32_t RenderingShaderContainerVulkan::_format() const {
	return 0x43565053;
}

uint32_t RenderingShaderContainerVulkan::_format_version() const {
	return FORMAT_VERSION;
}

bool RenderingShaderContainerVulkan::_set_code_from_spirv(const ReflectShader &p_shader) {
	const LocalVector<ReflectShaderStage> &p_spirv = p_shader.shader_stages;

	PackedByteArray code_bytes;
	shaders.resize(p_spirv.size());
	for (uint64_t i = 0; i < p_spirv.size(); i++) {
		RenderingShaderContainer::Shader &shader = shaders.ptrw()[i];
		if (debug_info_enabled) {
			// Store SPIR-V as is when debug info is required.
			shader.code_compressed_bytes = p_spirv[i].spirv_data();
			shader.code_compression_flags = 0;
			shader.code_decompressed_size = 0;
		} else {
			std::vector<uint32_t> optimized;
			if (is_spirv_optimization_enabled()) {
				optimized = _optimize_spirv(p_spirv[i].spirv(), p_spirv[i].shader_stage);
			}

			// Encode into smolv.
			Span<uint8_t> spirv = optimized.empty() ? p_spirv[i].spirv().reinterpret<uint8_t>() : Span<uint32_t>(optimized.data(), optimized.size()).reinterpret<uint8_t>();
			smolv::ByteArray smolv_bytes;
			bool smolv_encoded = smolv::Encode(spirv.ptr(), spirv.size(), smolv_bytes, smolv::kEncodeFlagStripDebugInfo);
			ERR_FAIL_COND_V_MSG(!smolv_encoded, false, "Failed to compress SPIR-V into smolv.");

			code_bytes.resize(smolv_bytes.size());
			memcpy(code_bytes.ptrw(), smolv_bytes.data(), code_bytes.size());

			// Compress.
			uint32_t compressed_size = 0;
			shader.code_decompressed_size = code_bytes.size();
			shader.code_compressed_bytes.resize(code_bytes.size());

			bool compressed = compress_code(code_bytes.ptr(), code_bytes.size(), shader.code_compressed_bytes.ptrw(), &compressed_size, &shader.code_compression_flags);
			ERR_FAIL_COND_V_MSG(!compressed, false, vformat("Failed to compress native code to native for SPIR-V #%d.", i));

			shader.code_compressed_bytes.resize(compressed_size);

			// Indicate it uses smolv for compression.
			shader.code_compression_flags |= COMPRESSION_FLAG_SMOLV;
		}

		shader.shader_stage = p_spirv[i].shader_stage;
	}

	return true;
}

RenderingShaderContainerVulkan::RenderingShaderContainerVulkan(bool p_debug_info_enabled) {
	debug_info_enabled = p_debug_info_enabled;
}

// RenderingShaderContainerFormatVulkan

Ref<RenderingShaderContainer> RenderingShaderContainerFormatVulkan::create_container() const {
	return memnew(RenderingShaderContainerVulkan(debug_info_enabled));
}

RenderingDeviceCommons::ShaderLanguageVersion RenderingShaderContainerFormatVulkan::get_shader_language_version() const {
	return SHADER_LANGUAGE_VULKAN_VERSION_1_1;
}

RenderingDeviceCommons::ShaderSpirvVersion RenderingShaderContainerFormatVulkan::get_shader_spirv_version(ShaderStage p_stage) const {
	if (p_stage >= SHADER_STAGE_RAYGEN && p_stage <= SHADER_STAGE_INTERSECTION) {
		return SHADER_SPIRV_VERSION_1_4;
	} else {
		return SHADER_SPIRV_VERSION_1_3;
	}
}

void RenderingShaderContainerFormatVulkan::set_debug_info_enabled(bool p_debug_info_enabled) {
	debug_info_enabled = p_debug_info_enabled;
}

bool RenderingShaderContainerFormatVulkan::get_debug_info_enabled() const {
	return debug_info_enabled;
}

RenderingShaderContainerFormatVulkan::RenderingShaderContainerFormatVulkan() {}

RenderingShaderContainerFormatVulkan::~RenderingShaderContainerFormatVulkan() {}
