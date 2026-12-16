#include "../settings.h"
#include "profile.h"
#include "stage.h"

#include "core/config/project_settings.h"
#include "core/io/file_access.h"
#include "core/io/marshalls.h"
#include "core/os/os.h"

#include <llvm-c/Analysis.h>
#include <llvm-c/Transforms/PassBuilder.h>

#include <spirv.hpp11>

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace {
enum class Mode { Disabled,
	Normal,
	Strict };

// Even 32-bit GLSL can acquire narrow or wide temporaries in LLVM. In a
// WebGPU bake these would be discarded as "unused variants" by the WGSL
// converter. Retry from the original GLSL while it is still available.
bool webgpu_compatible(const std::vector<uint32_t> &words) {
	using spv::Op;
	for (size_t i = 5; i < words.size();) {
		const auto n = words[i] >> 16;
		if (!n || n > words.size() - i) {
			return false;
		}
		const auto op = Op(words[i] & 0xffff);
		if ((op == Op::OpTypeInt || op == Op::OpTypeFloat) && n >= 3 && words[i + 2] != 32) {
			return false;
		}
		i += n;
	}
	return true;
}

Mode shader_mode() {
	if (bool(GLOBAL_GET(GodotLLVM::SETTING_STRICT))) {
		return Mode::Strict;
	}
	const char *mode = std::getenv("GODOT_LLVM_SHADER_IR");
	return mode && strcmp(mode, "0") == 0 ? Mode::Disabled : Mode::Normal;
}

bool run_tool(const String &tool, const List<String> &args, std::string &reason) {
	int status = -1;
	String output;
	auto result = OS::get_singleton()->execute(tool, args, &output, &status, true);
	if (result == OK && status == 0) {
		return true;
	}
	reason = (tool.get_file() + " failed " + output.get_slice("\n", 0).left(200)).utf8().get_data();
	return false;
}

bool write_words(const String &path, const std::vector<uint32_t> &words) {
	auto file = FileAccess::open(path, FileAccess::WRITE);
	return file.is_valid() && file->store_buffer(reinterpret_cast<const uint8_t *>(words.data()), words.size() * sizeof(uint32_t));
}

void dump_ir(LLVMModuleRef module, const String &path) {
	char *message = nullptr;
	if (LLVMPrintModuleToFile(module, path.utf8().get_data(), &message)) {
		fprintf(stderr, "godot-llvm shader dump failed %s\n", message);
		LLVMDisposeMessage(message);
	}
}

bool prefer_structured(const shader_ir::Stage &stage) {
	// Input attachments use a decorated global. Helpers can stay out of
	// line and retain multiple exits even in loop-free fragment shaders.
	if (stage.uses_subpass && (stage.multiple_exits || stage.shared_merge)) {
		return true;
	}
	if (stage.multiple_exits) {
		// In loop-free graphics helpers, inlining already joins early returns.
		return stage.has_loop || stage.source.getStage() == EShLangCompute;
	}
	return stage.shared_merge && !stage.nested_layout && !stage.uses_gather;
}

const char *function_passes(const shader_ir::Stage &stage, int level) {
	if (stage.structured) {
		return "sroa";
	}
	// InstCombine and EarlyCSE can lose typed GEPs needed for nested layouts.
	if (!stage.nested_layout && !stage.uses_gather) {
		// Inlined early returns need InstCombine even at low levels to keep
		// their shared merge representable by LLVM 23's SPIR-V backend.
		if (stage.multiple_exits || level >= 2) {
			return "sroa,instcombine<no-verify-fixpoint>,simplifycfg,early-cse";
		}
		// Dead reads must not mask a missing fragment binding at O0 either.
		const bool cleanup = stage.source.getStage() == EShLangFragment && !stage.resources.empty();
		return level == 0 && !cleanup ? "sroa,simplifycfg" : "sroa,simplifycfg,dce";
	}
	// Keep loop boundaries intact in compute kernels and shaders using gathers.
	if (stage.source.getStage() == EShLangCompute || stage.uses_gather) {
		return "sroa";
	}
	if (stage.source.getStage() == EShLangFragment) {
		// Dead texture reads can leave empty branches in depth-only variants.
		// Remove the reads, fold the branches, then drop unused conditions
		// before keep_resources() decides which bindings need an accessor.
		return "sroa,dce,simplifycfg,dce";
	}
	return level == 0 ? "sroa" : "sroa,simplifycfg";
}

// Forward individual fields of a reconstructed storage value. A full
// EarlyCSE run can erase the zero-offset GEP for a nested first member.
// Match only the single-index inserts produced by the layout converter.
void fold_field_loads(LLVMBuilderRef builder, LLVMValueRef fn) {
	for (auto block = LLVMGetFirstBasicBlock(fn); block; block = LLVMGetNextBasicBlock(block)) {
		for (auto inst = LLVMGetFirstInstruction(block); inst; inst = LLVMGetNextInstruction(inst)) {
			if (!LLVMIsAExtractValueInst(inst) || !LLVMGetFirstUse(inst) || !LLVMGetNumIndices(inst)) {
				continue;
			}
			auto src = LLVMGetOperand(inst, 0);
			unsigned index = 0;
			while (LLVMIsAInsertValueInst(src) && LLVMGetNumIndices(src) == 1) {
				if (LLVMGetIndices(inst)[index] != LLVMGetIndices(src)[0]) {
					src = LLVMGetOperand(src, 0);
					continue;
				}
				src = LLVMGetOperand(src, 1);
				if (++index == LLVMGetNumIndices(inst)) {
					LLVMReplaceAllUsesWith(inst, src);
					break;
				}
			}
			if (index && index < LLVMGetNumIndices(inst)) {
				LLVMPositionBuilderBefore(builder, inst);
				while (index < LLVMGetNumIndices(inst)) {
					src = LLVMBuildExtractValue(builder, src, LLVMGetIndices(inst)[index++], "");
				}
				LLVMReplaceAllUsesWith(inst, src);
			}
		}
	}
}

// Multiple early exits in an out-of-line helper can leave llc with
// conditional branches that lack an OpSelectionMerge. Give StructurizeCFG
// a single post-dominating exit, preserving the value on each edge.
void merge_returns(LLVMValueRef fn, LLVMBuilderRef builder) {
	std::vector<LLVMValueRef> returns;
	for (auto block = LLVMGetFirstBasicBlock(fn); block; block = LLVMGetNextBasicBlock(block)) {
		auto end = LLVMGetBasicBlockTerminator(block);
		if (LLVMIsAReturnInst(end)) {
			returns.push_back(end);
		}
	}
	if (returns.size() < 3) {
		return;
	}
	auto exit = LLVMAppendBasicBlockInContext(LLVMGetTypeContext(LLVMTypeOf(fn)), fn, "return");
	LLVMPositionBuilderAtEnd(builder, exit);
	LLVMValueRef phi = nullptr;
	if (LLVMGetNumOperands(returns.front())) {
		phi = LLVMBuildPhi(builder, LLVMTypeOf(LLVMGetOperand(returns.front(), 0)), "");
		LLVMBuildRet(builder, phi);
	} else {
		LLVMBuildRetVoid(builder);
	}
	for (auto ret : returns) {
		if (phi) {
			auto block = LLVMGetInstructionParent(ret);
			auto value = LLVMGetOperand(ret, 0);
			LLVMAddIncoming(phi, &value, &block, 1);
		}
		LLVMPositionBuilderBefore(builder, ret);
		LLVMBuildBr(builder, exit);
		LLVMInstructionEraseFromParent(ret);
	}
	LLVMClearInsertionPosition(builder);
}

// LLVM's StructurizeCFG expects binary branches. A switch surviving
// SimplifyCFG must either stay structured or be lowered before that pass.
// Passing it through directly can leave literal undef branch conditions.
LLVMErrorRef structure_function(LLVMValueRef fn, LLVMBuilderRef builder, LLVMPassBuilderOptionsRef options, bool simplify) {
	if (simplify) {
		if (auto error = LLVMRunPassesOnFunction(fn, "simplifycfg", nullptr, options)) {
			return error;
		}
	}
	merge_returns(fn, builder);
	unsigned branches = 0, switches = 0;
	for (auto block = LLVMGetFirstBasicBlock(fn); block; block = LLVMGetNextBasicBlock(block)) {
		auto end = LLVMGetBasicBlockTerminator(block);
		branches += LLVMIsACondBrInst(end) != nullptr;
		switches += LLVMIsASwitchInst(end) != nullptr;
	}
	if (switches == 1 && !branches) {
		return LLVMRunPassesOnFunction(fn, "dce", nullptr, options);
	}
	return LLVMRunPassesOnFunction(fn, switches ? "lower-switch,structurizecfg,dce" : "structurizecfg,dce", nullptr, options);
}

// InstCombine rewrites constant GEPs as byte offsets. A filter may share a
// block with arrays used only by other functions. Allow direct nonzero
// fields of that block here, and keep typed paths to nested members intact.
bool direct_filter_fields(LLVMValueRef fn) {
	for (auto block = LLVMGetFirstBasicBlock(fn); block; block = LLVMGetNextBasicBlock(block)) {
		for (auto v = LLVMGetFirstInstruction(block); v; v = LLVMGetNextInstruction(v)) {
			if (LLVMIsAGetElementPtrInst(v) || LLVMIsAStoreInst(v)) {
				return false;
			}
			if (!LLVMIsALoadInst(v)) {
				continue;
			}
			auto ptr = LLVMGetOperand(v, 0);
			if (!LLVMIsAConstantExpr(ptr) || LLVMGetConstOpcode(ptr) != LLVMGetElementPtr ||
					LLVMGetPointerAddressSpace(LLVMTypeOf(ptr)) != 13 || !LLVMIsAGlobalVariable(LLVMGetOperand(ptr, 0)) ||
					LLVMGetNumOperands(ptr) != 3 || !LLVMIsNull(LLVMGetOperand(ptr, 1)) || LLVMIsNull(LLVMGetOperand(ptr, 2)) ||
					LLVMGetTypeKind(LLVMGetGEPSourceElementType(ptr)) != LLVMStructTypeKind) {
				return false;
			}
		}
	}
	return true;
}

bool defined_conditions(LLVMModuleRef module) {
	for (auto f = LLVMGetFirstFunction(module); f; f = LLVMGetNextFunction(f)) {
		for (auto block = LLVMGetFirstBasicBlock(f); block; block = LLVMGetNextBasicBlock(block)) {
			for (auto inst = LLVMGetFirstInstruction(block); inst; inst = LLVMGetNextInstruction(inst)) {
				if (LLVMIsACondBrInst(inst) || LLVMIsASwitchInst(inst) || LLVMIsASelectInst(inst)) {
					auto cond = LLVMGetOperand(inst, 0);
					if (LLVMIsUndef(cond) || LLVMIsPoison(cond)) {
						return false;
					}
				}
			}
		}
	}
	return true;
}

struct Plan {
	String key;
	int64_t binds = -1;
	std::string passes;
	bool interprocedural = false;
	bool separate = false;
};

bool compile(shader_ir::Stage &stage, std::vector<uint32_t> &out, const String &dump, Plan &plan, bool &invalid, bool retry = false) {
	stage.optimize_flow = !retry && shader_profile::options().level >= 2;
	if (!stage.lower()) {
		return false;
	}
	char *message = nullptr;
	if (LLVMVerifyModule(stage.module, LLVMReturnStatusAction, &message)) {
		stage.error = message;
		LLVMDisposeMessage(message);
		return false;
	}
	LLVMDisposeMessage(message);
	if (!dump.is_empty()) {
		dump_ir(stage.module, dump + ".before.ll");
	}
	const auto &config = shader_profile::options();
	if (!retry && (config.training || !config.digest.is_empty())) {
		char *ir = LLVMPrintModuleToString(stage.module);
		plan.key = String::utf8(ir).sha256_text();
		LLVMDisposeMessage(ir);
		auto found = config.binds.find(plan.key);
		if (found != config.binds.end()) {
			plan.binds = found->second;
		}
	}
	// Scalarize aggregates before SPIR-V structurization. LLVM 23 can produce
	// invalid phi nodes with the full O2 pipeline or llc machine optimizations.
	auto options = LLVMCreatePassBuilderOptions();
	stage.structured = prefer_structured(stage) != (retry && !plan.interprocedural && !plan.separate);
	// Do not clone a texture filter at every tap. Even loop-free callers
	// can repeat a gather helper dozens of times. Keep the descriptor
	// local to that helper when all calls use the same binding.
	const bool filter = stage.uses_gather && stage.signatures.size() > 1;
	plan.separate = stage.optimize_flow && plan.binds != 0 && !stage.resources.empty() && (filter || (stage.structured && stage.has_loop));
	if (plan.separate) {
		stage.bind_resource_parameters();
	} else {
		stage.inline_resource_users();
	}
	// Each linked stage is already one module. Run interprocedural passes
	// within it. Different stages have distinct entry points and ABIs.
	plan.passes = plan.separate ? "always-inline,deadargelim," : "always-inline,";
	// Inlining a switch into a loop can leave a case targeting the latch.
	// Also preserve branches controlled by pipeline specialization constants.
	const bool simple = !plan.separate && !stage.has_loop && !stage.shared_merge && !stage.multiple_exits && !stage.uses_spec_constant;
	// A zero count means the renderer compiled the variant but never bound
	// it during training. An unseen variant (-1) keeps the requested defaults.
	plan.interprocedural = !retry && simple && config.level > 0 && plan.binds != 0 &&
			(config.lto || config.level == 3 || plan.binds > 0);
	if (plan.interprocedural && config.lto) {
		plan.passes += "ipsccp,";
	}
	if (plan.interprocedural) {
		plan.passes += "cgscc(inline),";
		if (plan.binds > 0) {
			LLVMPassBuilderOptionsSetInlinerThreshold(options, plan.binds > 1 ? 325 : 75);
		}
	}
	plan.passes += "function(";
	plan.passes += plan.separate ? (stage.nested_layout || stage.uses_gather ? "sroa,dce" : "sroa,early-cse,dce") : function_passes(stage, config.level);
	plan.passes += ")";
	auto error = LLVMRunPasses(stage.module, plan.passes.c_str(), nullptr, options);
	if (!error && stage.structured) {
		const unsigned limit = stage.source.getStage() == EShLangCompute ? 1 : 2;
		for (auto f = LLVMGetFirstFunction(stage.module); f && !error; f = LLVMGetNextFunction(f)) {
			if (!LLVMCountBasicBlocks(f)) {
				continue;
			}
			if (plan.separate) {
				fold_field_loads(stage.b, f);
				unsigned exits = 0;
				for (auto block = LLVMGetFirstBasicBlock(f); block; block = LLVMGetNextBasicBlock(block)) {
					exits += LLVMIsAReturnInst(LLVMGetBasicBlockTerminator(block)) != nullptr;
				}
				if (exits <= limit) {
					error = LLVMRunPassesOnFunction(f, "dce", nullptr, options);
					continue;
				}
			}
			error = structure_function(f, stage.b, options, !stage.uses_gather);
		}
		plan.passes += plan.separate ? " [multi-return" : " [all functions";
		if (!stage.uses_gather) {
			plan.passes += " simplifycfg";
		}
		plan.passes += " lower-switch when mixed, structurizecfg, dce]";
	}
	if (!error && plan.separate && stage.structured && config.level == 3) {
		auto filters = stage.fold_cached_samples();
		if (!filters.empty()) {
			error = LLVMRunPasses(stage.module, "always-inline,function(dce)", nullptr, options);
			plan.passes += " [cached samples, always-inline, dce]";
			for (auto fn : filters) {
				if (error) {
					break;
				}
				const char *passes = !stage.nested_layout || direct_filter_fields(fn) ?
						"loop(loop-rotate),simplifycfg,instcombine,simplifycfg" : "loop(loop-rotate),simplifycfg";
				error = LLVMRunPassesOnFunction(fn, passes, nullptr, options);
				plan.passes += std::string(" [filter ") + passes + "]";
			}
		}
	}
	LLVMDisposePassBuilderOptions(options);
	if (error) {
		char *reason = LLVMGetErrorMessage(error);
		stage.error = reason;
		LLVMDisposeErrorMessage(reason);
		return false;
	}

	if (!defined_conditions(stage.module)) {
		stage.error = "undefined LLVM condition";
		invalid = true;
		return false;
	}
	if (!stage.keep_resources()) {
		return false;
	}
	if (LLVMVerifyModule(stage.module, LLVMReturnStatusAction, &message)) {
		stage.error = message;
		LLVMDisposeMessage(message);
		return false;
	}
	LLVMDisposeMessage(message);

	// Run the experimental target in its own process. Unsupported patterns can
	// cause a fatal LLVM diagnostic, which must not terminate the Godot editor.
	// The macOS temp path is initialized lazily by Godot. Serialize its
	// first lookup before several shader workers start creating files.
	static const auto temp_dir = OS::get_singleton()->get_temp_path();
	if (temp_dir.is_empty()) {
		stage.error = "temporary directory";
		return false;
	}
	Error err;
	static std::atomic_uint serial{ 0 };
	String prefix = "godot-llvm-" + itos(serial++);
	auto input = FileAccess::create_temp(FileAccess::WRITE, prefix, "ll", false, &err);
	auto output = FileAccess::create_temp(FileAccess::READ, prefix, "spv", false, &err);
	if (input.is_null() || output.is_null()) {
		stage.error = "temporary file";
		return false;
	}
	auto src = input->get_path_absolute(), dst = output->get_path_absolute();
	input->close();
	output->close();
	if (LLVMPrintModuleToFile(stage.module, src.utf8().get_data(), &message)) {
		stage.error = message;
		LLVMDisposeMessage(message);
		return false;
	}
	if (!dump.is_empty()) {
		dump_ir(stage.module, dump + ".ll");
	}
	if (!run_tool(GODOT_LLVM_LLC, { "-filetype=obj", "-O0", src, "-o", dst }, stage.error)) {
		invalid = stage.structured || plan.interprocedural || plan.separate;
		return false;
	}
	std::vector<uint32_t> words;
	auto read_words = [&]() {
		auto bytes = FileAccess::get_file_as_bytes(dst);
		if (bytes.size() < 20 || bytes.size() % 4 || decode_uint32(bytes.ptr()) != 0x07230203) {
			stage.error = "SPIR-V header";
			return false;
		}
		if (decode_uint32(bytes.ptr() + 4) != stage.spv_target.version) {
			stage.error = std::string("SPIR-V version mismatch for ") + stage.spv_target.triple;
			return false;
		}
		words.resize(bytes.size() / 4);
		memcpy(words.data(), bytes.ptr(), bytes.size());
		return true;
	};
	if (!read_words()) {
		return false;
	}
	if (!stage.glsl_ops.empty() && !stage.legalize_glsl(words)) {
		stage.error = "GLSL extended instruction import";
		return false;
	}
	if ((!stage.native_ops.empty() || stage.matrix_ext) && !stage.legalize_native(words)) {
		stage.error = "SPIR-V native operation";
		return false;
	}
	if (stage.uses_image_atomics && !stage.legalize_texel_pointer(words)) {
		stage.error = "SPIR-V image atomic pointer";
		return false;
	}
	if (stage.runtime_header && !stage.flatten_storage_blocks(words)) {
		stage.error = "SPIR-V runtime array wrapper";
		return false;
	}
	if (stage.fix_image_operands && !stage.legalize_images(words)) {
		stage.error = "SPIR-V image operand";
		return false;
	}
	bool modified = !stage.native_ops.empty() || !stage.glsl_ops.empty() || stage.fix_image_operands || stage.runtime_header || stage.uses_image_atomics;
	// Preserve the renderer's binding and specialization ABI. A second
	// if-conversion sees diamonds exposed by merging empty branches.
	const bool optimize = plan.separate || (!retry && config.level >= 2 && plan.binds != 0 && stage.combined.empty());
	if (optimize || !stage.combined.empty() || !stage.storage_caps.empty()) {
		if (!stage.narrow_indices(words)) {
			stage.error = "SPIR-V access chain";
			return false;
		}
		modified = true;
		List<String> args{ String("--target-env=") + stage.spv_target.environment, "--preserve-bindings", "--preserve-spec-constants" };
		if (optimize) {
			for (auto pass : { "--if-conversion", "--simplify-instructions", "--eliminate-dead-branches", "--merge-blocks",
						 "--if-conversion", "--eliminate-dead-inserts", "--vector-dce", "--simplify-instructions" }) {
				args.push_back(pass);
			}
			// A demotion changes HelperInvocation. SPIRV-Tools can treat the
			// volatile input as invariant and reuse an earlier lane state.
			if (!stage.helper_input || !LLVMGetNamedFunction(stage.module, "llvm.spv.discard")) {
				args.push_back("--loop-invariant-code-motion");
				args.push_back("--redundancy-elimination");
			}
			args.push_back("--eliminate-dead-code-aggressive");
			args.push_back("--cfg-cleanup");
		}
		if (!stage.combined.empty()) {
			// Restore one descriptor per combined image sampler, limited to
			// the bindings declared in the linked tree.
			String pairs;
			for (auto [set, binding] : stage.combined) {
				if (!pairs.is_empty()) {
					pairs += " ";
				}
				pairs += itos(set) + ":" + itos(binding);
			}
			args.push_back("--convert-to-sampled-image=" + pairs);
			args.push_back("--eliminate-dead-code-aggressive");
		} else if (!optimize) {
			args.push_back("--eliminate-dead-code-aggressive");
		}
		args.push_back(dst);
		args.push_back("-o");
		args.push_back(dst);
		if (modified && !write_words(dst, words)) {
			stage.error = "SPIR-V temporary file";
			return false;
		}
		if (!run_tool(GODOT_LLVM_SPIRV_OPT, args, stage.error)) {
			invalid = true;
			return false;
		}
		if (!read_words()) {
			return false;
		}
		modified = false;
	}
	auto before = words.size();
	if (!stage.finalize_bindings(words)) {
		invalid = true;
		stage.error = "descriptor set mismatch";
		return false;
	}
	if (!stage.finalize_capabilities(words)) {
		stage.error = "SPIR-V capabilities";
		return false;
	}
	modified |= !stage.storage_caps.empty() || !stage.volatile_buffers.empty();
#ifdef METAL_ENABLED
	modified |= words.size() != before;
	before = words.size();
	shader_ir::Stage::keep_subgroup_results(words);
#endif
	const char *environment = stage.spv_target.environment;
	if (stage.source.getSpv().spv == glslang::EShTargetSpv_1_3) {
		if (!shader_ir::Stage::lower_spirv13(words)) {
			stage.error = "SPIR-V 1.3 legalization";
			invalid = true;
			return false;
		}
		environment = "vulkan1.1";
		modified = true;
	}
	if ((modified || words.size() != before) && !write_words(dst, words)) {
		stage.error = "SPIR-V temporary file";
		return false;
	}
	if (!run_tool(GODOT_LLVM_SPIRV_VAL, { "--target-env", environment, dst }, stage.error)) {
		invalid = true;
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
	if (config.training || !config.error.is_empty()) {
		return false;
	}
	key = vformat("[godot-llvm/9/%d/O%d/%d/%s]", int(mode), config.level, int(config.lto), config.digest);
	return true;
}

Error godot_llvm_shader(const glslang::TIntermediate &ir, std::vector<uint32_t> &out, bool debug, String *r_error, bool webgpu) {
	const auto mode = shader_mode();
	if (mode == Mode::Disabled) {
		return ERR_SKIP;
	}
	const auto &config = shader_profile::options();
	if (!config.error.is_empty()) {
		if (r_error) {
			*r_error = "godot-llvm: " + config.error;
		} else {
			ERR_PRINT(config.error);
		}
		return ERR_INVALID_PARAMETER;
	}
	Plan plan;
	shader_ir::Stage stage(ir);
	static std::atomic_uint id{ 0 };
	auto n = id++;
	String dump;
	if (auto *dir = std::getenv("GODOT_LLVM_SHADER_DUMP"); dir && *dir) {
		dump = String::utf8(dir).path_join(itos(n));
	}
	// LLVM 23 can produce non-structured branches with or without SimplifyCFG.
	// Retry validation failures once from the original tree using the other CFG.
	bool invalid = false;
	bool ok = false;
	if (debug || !ir.getTreeRoot()) {
		stage.error = debug ? "SPIR-V debug info" : "missing intermediate tree";
	} else {
		ok = compile(stage, out, dump, plan, invalid);
	}
	bool retried = !ok && invalid;
	const auto *trace = std::getenv("GODOT_LLVM_SHADER_TRACE");
	const bool tracing = trace && strcmp(trace, "1") == 0;
	if (retried) {
		if (tracing) {
			fprintf(stderr, "godot-llvm retry %u %s\n", n, stage.error.c_str());
		}
		shader_ir::Stage retry(ir);
		ok = compile(retry, out, dump, plan, invalid, true);
		if (!ok) {
			stage.error = retry.error;
		}
	}
	if (ok && webgpu && !webgpu_compatible(out)) {
		stage.error = "WebGPU requires 32-bit arithmetic";
		ok = false;
	}
	const char *kind = stage.kind ? stage.kind : glslang::StageName(ir.getStage());
	const bool strict = mode == Mode::Strict;
	if (tracing) {
		const char *detail = retried ? "retry" : (stage.structured ? "structured" : "");
		const char *status = ok ? "direct" : (strict ? "rejected" : "fallback");
		fprintf(stderr, "godot-llvm passes %u O%d lto=%d binds=%lld %s\n", n, config.level, int(config.lto), (long long)plan.binds, plan.passes.c_str());
		fprintf(stderr, "godot-llvm shader %u %s %s %s\n", n, kind, status, ok ? detail : stage.error.c_str());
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
