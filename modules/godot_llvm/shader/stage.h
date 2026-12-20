#pragma once

#include <glslang/MachineIndependent/localintermediate.h>

#include <functional>
#include <string>
#include <vector>

namespace shader_ir {
enum class MathMode { Strict, Balanced, Fast };

struct Stage {
	const glslang::TIntermediate &source;
	const char *environment;
	unsigned version;
	std::string error;
	unsigned folded = 0;
	unsigned shared = 0;
	const char *backend = "none";
	// Tint consumes the module, not a Vulkan driver.
	bool webgpu = false;
	std::string local_ir, ssa_ir, spirv_ir;
	int level = 0;
	bool scalar_layout = false;
	bool loop_break = false;
	MathMode math = MathMode::Balanced;
	bool has_float16 = false;
	bool partial_matrix_store = false;
	unsigned inlined = 0, promoted = 0, scheduled = 0, rematerialized = 0, fused = 0, narrowed = 0;

	// The profile lookup happens after import, before any optional rewrite.
	bool compile(std::vector<uint32_t> &words,
			const std::function<int(const std::string &)> &plan, bool capture, std::string &after);
};
} // namespace shader_ir
