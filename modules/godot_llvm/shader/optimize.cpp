#include "../settings.h"
#include "profile.h"
#include "stage.h"
#include "tools.h"

#include "core/config/project_settings.h"
#include "core/io/file_access.h"
#include "core/os/os.h"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace {
enum class Mode { Disabled,
	Normal,
	Strict };

Mode shader_mode() {
	if (bool(GLOBAL_GET(GodotLLVM::SETTING_STRICT))) {
		return Mode::Strict;
	}
	return shader_profile::options().enabled ? Mode::Normal : Mode::Disabled;
}

bool write_words(const String &path, const std::vector<uint32_t> &words) {
	auto file = FileAccess::open(path, FileAccess::WRITE);
	return file.is_valid() && file->store_buffer(reinterpret_cast<const uint8_t *>(words.data()), words.size() * sizeof(uint32_t));
}

void dump_ir(const String &path, const std::string &text) {
	auto file = FileAccess::open(path, FileAccess::WRITE);
	if (file.is_null() || !file->store_buffer(reinterpret_cast<const uint8_t *>(text.data()), text.size())) {
		fprintf(stderr, "godot-llvm MLIR dump failed\n");
	}
}

// SPIRV-Tools environment for glslang's client and SPIR-V versions, or null
// for a combination outside the Vulkan or WebGPU targets.
const char *environment(const glslang::TIntermediate &ir, bool webgpu) {
	const auto spv = ir.getSpv().spv;
	const auto vulkan = ir.getSpv().vulkan;
	if (webgpu) {
		return vulkan == glslang::EShTargetVulkan_1_1 && spv == glslang::EShTargetSpv_1_3 ? "vulkan1.1" : nullptr;
	}
	if (spv < glslang::EShTargetSpv_1_3 || spv > glslang::EShTargetSpv_1_6) {
		return nullptr;
	}
	switch (vulkan) {
		case glslang::EShTargetVulkan_1_1:
			if (spv == glslang::EShTargetSpv_1_4) {
				return "vulkan1.1spv1.4";
			}
			return spv == glslang::EShTargetSpv_1_3 ? "vulkan1.1" : nullptr;
		case glslang::EShTargetVulkan_1_2:
			return spv <= glslang::EShTargetSpv_1_5 ? "vulkan1.2" : nullptr;
		case glslang::EShTargetVulkan_1_3:
			return "vulkan1.3";
		default:
			return nullptr;
	}
}

struct Plan {
	String key;
	int64_t binds = -1;
	bool inline_functions = false;
};

bool compile(shader_ir::Stage &stage, std::vector<uint32_t> &out, const String &dump, Plan &plan) {
	const auto &config = shader_profile::options();
	stage.math = shader_ir::MathMode(config.math);
	const bool profile = config.training || !config.digest.is_empty();
	auto choose = [&](const std::string &before) {
		if (!dump.is_empty()) {
			dump_ir(dump + ".before.mlir", before);
		}
		if (profile) {
			plan.key = (itos(config.math) + ":" + String::utf8(before.c_str())).sha256_text();
			auto found = config.binds.find(plan.key);
			if (found != config.binds.end()) {
				plan.binds = found->second;
			}
		}
		plan.inline_functions = config.level > 0 && plan.binds != 0 && (config.lto || config.level == 3 || plan.binds > 0);
		return plan.binds == 0 ? std::min(config.level, 1) : config.level;
	};
	std::vector<uint32_t> words;
	std::string after;
	const bool compiled = stage.compile(words, choose, profile || !dump.is_empty(), after);
	if (!dump.is_empty()) {
		dump_ir(dump + ".mlir", after);
		if (!stage.local_ir.empty()) {
			dump_ir(dump + ".scf.mlir", stage.local_ir);
			dump_ir(dump + ".ssa.mlir", stage.ssa_ir);
		}
		if (!stage.spirv_ir.empty()) {
			dump_ir(dump + ".spirv.mlir", stage.spirv_ir);
		}
	}

	if (!compiled) {
		return false;
	}
	shader_tools::Tools tools(stage.error, stage.version);
	const bool optimize = config.level >= 2 && plan.binds != 0;
	if (stage.source.usingVulkanMemoryModel() || plan.inline_functions || optimize) {
		List<String> args{ String("--target-env=") + stage.environment, "--preserve-bindings", "--preserve-spec-constants" };
		if (stage.scalar_layout) {
			args.push_back("--scalar-block-layout");
		}
		// The pragma changes the semantics of volatile atomics and barriers.
		// Upgrade before optimization, including at O0 and for cold profiles.
		if (stage.source.usingVulkanMemoryModel()) {
			args.push_back("--upgrade-memory-model");
		}
		if (plan.inline_functions) {
			args.push_back("--inline-entry-points-exhaustive");
			args.push_back("--eliminate-dead-functions");
		}
		if (optimize) {
			for (auto pass : { "--eliminate-local-single-store", "--eliminate-local-single-block", "--simplify-instructions",
						 "--eliminate-dead-branches", "--eliminate-dead-code-aggressive", "--cfg-cleanup",
						 // Inlined SceneData parameters exceed 32 members. Splitting
						 // the outer struct lets DCE drop entire unused array fields.
						 "--scalar-replacement=64", "--ssa-rewrite", "--eliminate-dead-code-aggressive",
						 "--simplify-instructions", "--cfg-cleanup", "--combine-access-chains", "--eliminate-dead-code-aggressive",
						 // After inlining and promotion, some branches only pick between
						 // dominating values. Collapse these joins and clean up empty blocks.
						 "--if-conversion", "--eliminate-dead-inserts", "--vector-dce", "--simplify-instructions",
						 "--eliminate-dead-branches", "--eliminate-dead-code-aggressive", "--cfg-cleanup", "--merge-blocks",
						 // Keep the late promotion block-local. A second SSA rewrite
						 // can carry whole vectors through fragment lighting loops.
						 "--convert-local-access-chains", "--eliminate-local-single-block", "--eliminate-dead-code-aggressive",
						 "--simplify-instructions", "--eliminate-dead-inserts", "--vector-dce", "--eliminate-dead-code-aggressive",
						 // Fold extracts exposed by vector DCE. Leave load sharing to
						 // MLIR so even block-local CSE cannot extend wide live ranges.
						 "--simplify-instructions", "--eliminate-dead-code-aggressive",
						 // Close ID gaps after DCE to improve SMOL-V delta encoding.
						 "--compact-ids" }) {
				// In vertex and compute loops a lane read can become an extract
				// from a vec4 that now stays live alongside its narrower shuffle.
				// A partial matrix store can similarly keep two matrices live.
				if (strcmp(pass, "--convert-local-access-chains") == 0 &&
						(stage.source.getStage() != EShLangFragment || stage.partial_matrix_store)) {
					continue;
				}
				// Tint can lose the scope of a loop result at a break after
				// promotion or CFG merging (e.g. SdfgiDebugShaderRD).
				if (stage.webgpu && stage.loop_break &&
						(strcmp(pass, "--ssa-rewrite") == 0 || strcmp(pass, "--merge-blocks") == 0)) {
					continue;
				}
				// A phi at each loop exit becomes another variable in MSL. In long
				// fragment loops these copies cost more on Apple GPUs than they save.
				if (stage.source.getStage() == EShLangFragment && stage.loop_break && strcmp(pass, "--ssa-rewrite") == 0) {
					continue;
				}
				if (stage.moltenvk && strcmp(pass, "--if-conversion") == 0) {
					continue;
				}
				args.push_back(pass);
			}
		}
		static const String optimizer = shader_tools::locate(GODOT_LLVM_SPIRV_OPT);
		if (!tools.run(optimizer, args, reinterpret_cast<const uint8_t *>(words.data()), words.size() * sizeof(uint32_t), &words)) {
			return false;
		}
	}
	List<String> validation{ "--target-env", stage.environment };
	if (stage.scalar_layout) {
		validation.push_back("--scalar-block-layout");
	}
	static const String validator = shader_tools::locate(GODOT_LLVM_SPIRV_VAL);
	if (!tools.run(validator, validation,
				reinterpret_cast<const uint8_t *>(words.data()), words.size() * sizeof(uint32_t))) {
		return false;
	}
	if (!dump.is_empty() && !write_words(dump + ".spv", words)) {
		fprintf(stderr, "godot-llvm shader binary dump failed\n");
	}
	if (config.training) {
		shader_profile::record_stage(plan.key, words);
	}
	out.swap(words);
	return true;
}
} // namespace

bool godot_llvm_shader_cache_key(String &key) {
	const auto mode = shader_mode();
	if (mode == Mode::Disabled) {
		return true;
	}
	const auto &config = shader_profile::options();
	if (!config.error.is_empty()) {
		return false;
	}
	key = vformat("[godot-llvm/mlir-24/%d/O%d/%d/math%d/%s]", int(mode), config.level, int(config.lto), config.math, config.digest);
	// Training must visit each stage, but exported groups still need the
	// identity of the compiler that produced their (unprofiled) bytecode.
	return !config.training;
}

Error godot_llvm_shader(const glslang::TIntermediate &ir, std::vector<uint32_t> &out, bool /*generate_debug_info*/, String *r_error, bool webgpu, bool moltenvk) {
	const auto mode = shader_mode();
	if (mode == Mode::Disabled) {
		return ERR_SKIP;
	}
	const auto &config = shader_profile::options();
	if (!config.error.is_empty()) {
		if (r_error) {
			*r_error = "godot-llvm: " + config.error;
		}
		// Headless imports can store the shader error without printing it.
		ERR_PRINT_ONCE(config.error);
		return ERR_INVALID_PARAMETER;
	}
	Plan plan;
	const char *target = environment(ir, webgpu);
	shader_ir::Stage stage{ ir, target ? target : "unsupported", ir.getSpv().spv, {} };
	stage.webgpu = webgpu;
	stage.moltenvk = moltenvk;
	static std::atomic_uint id{ 0 };
	auto n = id++;
	String dump;
	if (auto *dir = std::getenv("GODOT_LLVM_SHADER_DUMP"); dir && *dir) {
		dump = String::utf8(dir).path_join(itos(n));
	}
	bool ok = false;
	if (!ir.getTreeRoot()) {
		stage.error = "missing intermediate tree";
	} else if (!target) {
		stage.error = "unsupported shader target";
	} else {
		ok = compile(stage, out, dump, plan);
	}
	const char *kind = ir.getStage() == EShLangFragment ? "pixel" : glslang::StageName(ir.getStage());
	const bool strict = mode == Mode::Strict;
	const auto *trace = std::getenv("GODOT_LLVM_SHADER_TRACE");
	if (trace && strcmp(trace, "1") == 0) {
		const char *status = ok ? "direct" : (strict ? "rejected" : "fallback");
		fprintf(stderr, "godot-llvm passes %u O%d lto=%d binds=%lld mlir fold=%u share=%u inline=%d math=%d small=%u promoted=%u scheduled=%u remat=%u fused=%u half=%u select=%u moltenvk=%d backend=%s\n",
				n, config.level, int(config.lto), (long long)plan.binds, stage.folded, stage.shared, int(plan.inline_functions), config.math,
				stage.inlined, stage.promoted, stage.scheduled, stage.rematerialized, stage.fused, stage.narrowed, stage.selected, int(stage.moltenvk), stage.backend);
		fprintf(stderr, "godot-llvm shader %u %s %s %s\n", n, kind, status, ok ? stage.environment : stage.error.c_str());
	}
	if (ok) {
		return OK;
	}
	if (!strict) {
		return ERR_SKIP;
	}
	String reason = vformat("godot-llvm strict: %s shader rejected (%s)", kind, String::utf8(stage.error.c_str()));
	if (r_error) {
		*r_error = reason;
	} else {
		ERR_PRINT(reason);
	}
	return ERR_COMPILATION_FAILED;
}
