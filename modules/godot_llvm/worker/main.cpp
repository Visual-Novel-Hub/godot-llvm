// Keep LLVM's experimental target in a separate process. A fatal diagnostic
// must not bring down the editor or another compilation on the same thread.
#include "protocol.h"

#include <llvm-c/BitReader.h>
#include <llvm-c/Core.h>
#include <llvm-c/Target.h>
#include <llvm-c/TargetMachine.h>

#ifdef GODOT_LLVM_WORKER_SPIRV
#include <spirv-tools/libspirv.h>
#endif

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

static LLVMMemoryBufferRef emit(const char *data, size_t size) {
	auto context = LLVMContextCreate();
	// LLVM 23's SPIRV::getMemScope caches context-local IDs in process
	// statics. Register them before parsing bitcode so they cannot depend
	// on whether a different shader used shared or device atomics first.
	for (const char *scope : { "subgroup", "workgroup", "device" }) {
		LLVMGetSyncScopeID(context, scope, strlen(scope));
	}
	auto input = LLVMCreateMemoryBufferWithMemoryRange(data, size, "shader", false);
	LLVMModuleRef module = nullptr;
	LLVMMemoryBufferRef result = nullptr;
	char *message = nullptr;
	if (!LLVMParseBitcodeInContext2(context, input, &module)) {
		const char *triple = LLVMGetTarget(module);
		LLVMTargetRef target;
		if (!LLVMGetTargetFromTriple(triple, &target, &message)) {
			auto machine = LLVMCreateTargetMachine(target, triple, "", "", LLVMCodeGenLevelNone, LLVMRelocDefault, LLVMCodeModelDefault);
			if (machine) {
				if (LLVMTargetMachineEmitToMemoryBuffer(machine, module, LLVMObjectFile, &message, &result) && result) {
					LLVMDisposeMemoryBuffer(result);
					result = nullptr;
				}
				LLVMDisposeTargetMachine(machine);
			}
		}
		LLVMDisposeModule(module);
	}
	LLVMDisposeMessage(message);
	LLVMDisposeMemoryBuffer(input);
	LLVMContextDispose(context);
	return result;
}

static bool reply(const void *data, uint32_t size) {
	return fwrite(&size, sizeof(size), 1, stdout) == 1 &&
			(!size || fwrite(data, 1, size, stdout) == size) && fflush(stdout) == 0;
}

#ifdef GODOT_LLVM_WORKER_SPIRV
// Pass the original optimizer flags in order. Preserve the CLI's input
// validation and run the standalone validator again after legalization.
static bool process_spirv(const std::vector<char> &args, const uint32_t *words, size_t count) {
	const char *option = args.data();
	const char *end = option + args.size();
	spv_target_env env;
	if (strcmp(option, "--target-env") == 0) {
		option += strlen(option) + 1;
		if (option >= end || option + strlen(option) + 1 != end || !spvParseTargetEnv(option, &env)) {
			return false;
		}
		auto context = spvContextCreate(env);
		spv_diagnostic diagnostic = nullptr;
		auto status = spvValidateBinary(context, words, count, &diagnostic);
		spvDiagnosticDestroy(diagnostic);
		spvContextDestroy(context);
		return status == SPV_SUCCESS && reply(nullptr, 0);
	}

	constexpr char prefix[] = "--target-env=";
	if (strncmp(option, prefix, sizeof(prefix) - 1) != 0 || !spvParseTargetEnv(option + sizeof(prefix) - 1, &env)) {
		return false;
	}
	auto optimizer = spvOptimizerCreate(env);
	auto options = spvOptimizerOptionsCreate();
	bool valid = true;
	for (option += strlen(option) + 1; valid && option < end; option += strlen(option) + 1) {
		if (strcmp(option, "--preserve-bindings") == 0) {
			spvOptimizerOptionsSetPreserveBindings(options, true);
		} else if (strcmp(option, "--preserve-spec-constants") == 0) {
			spvOptimizerOptionsSetPreserveSpecConstants(options, true);
		} else {
			valid = spvOptimizerRegisterPassFromFlag(optimizer, option);
		}
	}
	spv_binary result = nullptr;
	bool ok = valid && spvOptimizerRun(optimizer, words, count, &result, options) == SPV_SUCCESS &&
			result && result->wordCount <= shader_worker::max_payload / 4 && reply(result->code, result->wordCount * sizeof(uint32_t));
	spvBinaryDestroy(result);
	spvOptimizerOptionsDestroy(options);
	spvOptimizerDestroy(optimizer);
	return ok;
}
#endif

int main() {
	LLVMInitializeSPIRVTargetInfo();
	LLVMInitializeSPIRVTarget();
	LLVMInitializeSPIRVTargetMC();
	LLVMInitializeSPIRVAsmPrinter();
	if (fwrite(&shader_worker::version, sizeof(uint32_t), 1, stdout) != 1 || fflush(stdout) != 0) {
		return 1;
	}

	// Two native byte counts, NUL-terminated flags, then a word-aligned
	// payload. Empty flags select llc -O0. Each shader has its own context.
	uint32_t header[2];
	while (fread(header, sizeof(header), 1, stdin) == 1) {
		auto [size, flags] = header;
		if (!size || size > shader_worker::max_payload || size % 4 || flags > shader_worker::max_flags) {
			return 1;
		}
		std::vector<char> args(flags);
		std::vector<uint32_t> data(size / 4);
		if ((flags && (fread(args.data(), 1, flags, stdin) != flags || args.back())) ||
				fread(data.data(), 1, size, stdin) != size) {
			return 1;
		}
		if (flags) {
#ifdef GODOT_LLVM_WORKER_SPIRV
			if (process_spirv(args, data.data(), data.size())) {
				continue;
			}
#endif
			return 1;
		}
		auto result = emit(reinterpret_cast<const char *>(data.data()), size);
		if (!result || LLVMGetBufferSize(result) > shader_worker::max_payload) {
			return 1;
		}
		bool ok = reply(LLVMGetBufferStart(result), LLVMGetBufferSize(result));
		LLVMDisposeMemoryBuffer(result);
		if (!ok) {
			return 1;
		}
	}
	return 0;
}
