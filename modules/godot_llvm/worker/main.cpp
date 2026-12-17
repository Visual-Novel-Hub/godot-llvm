// Persistent SPIRV-Tools process for validation and optimization.
#include "protocol.h"

#include <spirv-tools/libspirv.h>

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

static bool reply(const void *data, uint32_t size) {
	return fwrite(&size, sizeof(size), 1, stdout) == 1 &&
			(!size || fwrite(data, 1, size, stdout) == size) && fflush(stdout) == 0;
}

// Pass the original optimizer flags in order. Preserve the CLI's input
// validation and run the standalone validator again after optimization.
static bool process_spirv(const std::vector<char> &args, const uint32_t *words, size_t count) {
	const char *option = args.data();
	const char *end = option + args.size();
	spv_target_env env;
	if (strcmp(option, "--target-env") == 0) {
		option += strlen(option) + 1;
		if (option >= end || !spvParseTargetEnv(option, &env)) {
			return false;
		}
		option += strlen(option) + 1;
		bool scalar = option < end && strcmp(option, "--scalar-block-layout") == 0;
		if (option != end && (!scalar || option + strlen(option) + 1 != end)) {
			return false;
		}
		auto context = spvContextCreate(env);
		spv_diagnostic diagnostic = nullptr;
		auto validation = spvValidatorOptionsCreate();
		spvValidatorOptionsSetScalarBlockLayout(validation, scalar);
		spv_const_binary_t binary{ words, count };
		auto status = spvValidateWithOptions(context, validation, &binary, &diagnostic);
		spvValidatorOptionsDestroy(validation);
		spvDiagnosticDestroy(diagnostic);
		spvContextDestroy(context);
		return status == SPV_SUCCESS && reply(nullptr, 0);
	}

	constexpr char prefix[] = "--target-env=";
	if (strncmp(option, prefix, sizeof(prefix) - 1) != 0 || !spvParseTargetEnv(option + sizeof(prefix) - 1, &env)) {
		return false;
	}
	auto optimizer = spvOptimizerCreate(env);
	// The inliner reports non-fatal diagnostics for functions it cannot
	// inline. An empty SPIRV-Tools callback can abort a no-exceptions build.
	// Keep stdout binary. Failed requests are rerun by the CLI for diagnostics.
	spvOptimizerSetMessageConsumer(optimizer, [](spv_message_level_t, const char *, const spv_position_t *, const char *) {});
	auto options = spvOptimizerOptionsCreate();
	auto validation = spvValidatorOptionsCreate();
	bool valid = true;
	for (option += strlen(option) + 1; valid && option < end; option += strlen(option) + 1) {
		if (strcmp(option, "--scalar-block-layout") == 0) {
			spvValidatorOptionsSetScalarBlockLayout(validation, true);
			spvOptimizerOptionsSetValidatorOptions(options, validation);
		} else if (strcmp(option, "--preserve-bindings") == 0) {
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
	spvValidatorOptionsDestroy(validation);
	spvOptimizerDestroy(optimizer);
	return ok;
}

int main() {
	if (fwrite(&shader_worker::version, sizeof(uint32_t), 1, stdout) != 1 || fflush(stdout) != 0) {
		return 1;
	}

	// Two native byte counts, NUL-terminated flags, then a word-aligned
	// SPIR-V payload.
	uint32_t header[2];
	while (fread(header, sizeof(header), 1, stdin) == 1) {
		auto [size, flags] = header;
		if (!size || size > shader_worker::max_payload || size % 4 || !flags || flags > shader_worker::max_flags) {
			return 1;
		}
		std::vector<char> args(flags);
		std::vector<uint32_t> data(size / 4);
		if ((flags && (fread(args.data(), 1, flags, stdin) != flags || args.back())) ||
				fread(data.data(), 1, size, stdin) != size) {
			return 1;
		}
		bool ok = process_spirv(args, data.data(), data.size());
		if (!ok) {
			return 1;
		}
	}
	return 0;
}
