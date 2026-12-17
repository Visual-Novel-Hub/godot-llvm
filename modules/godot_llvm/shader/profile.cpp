#include "profile.h"
#include "../editor/backend.h"

#include "core/crypto/crypto_core.h"
#include "core/io/file_access.h"
#include "core/os/os.h"
#include "modules/glslang/shader_compile.h"

#include <mutex>
#include <set>

namespace {
constexpr const char *header = "godot-llvm/shader-binds/1";

// The driver converts a set of stages to a native binary before assigning
// its RID. Follow that conversion without changing any descriptor layouts.
using Stages = std::set<String>;
struct Training {
	std::mutex mutex;
	std::map<String, Stages> spirv, binaries;
	std::map<uint64_t, Stages> shaders;
	std::map<String, uint64_t> counts;
};

Training &training() {
	static Training data;
	return data;
}

String hash_bytes(const uint8_t *bytes, size_t size) {
	uint8_t digest[32];
	CryptoCore::sha256(bytes, size, digest);
	return String::hex_encode_buffer(digest, 32);
}

String hash_bytes(const Vector<uint8_t> &bytes) {
	return hash_bytes(bytes.ptr(), bytes.size());
}
} // namespace

namespace shader_profile {
Options::Options() {
	auto *os = OS::get_singleton();
	level = godot_llvm_opt_level();
	math = godot_llvm_fast_math();
	const String shader_ir = os->has_environment("GODOT_LLVM_SHADER_IR") ? os->get_environment("GODOT_LLVM_SHADER_IR") : "on";
	enabled = shader_ir != "off";
	const auto mode = godot_llvm_lto();
	lto = mode != AOT_LTO_OFF;
	training = os->get_environment("GODOT_LLVM_PROFILE_GENERATE") == "1";
	const String input = os->get_environment("GODOT_LLVM_PROFILE_USE");
	if (shader_ir != "on" && shader_ir != "off") {
		error = "GODOT_LLVM_SHADER_IR must be on or off";
	} else if (mode == AOT_LTO_INVALID) {
		error = "GODOT_LLVM_LTO must be off, thin, full or on (0 and 1 are also accepted)";
	} else if (math < 0) {
		error = "GODOT_LLVM_FAST_MATH must be strict, balanced or fast";
	} else if (level < 0) {
		error = "GODOT_LLVM_OPT_LEVEL must be 0, 1, 2 or 3";
	} else if (training && !input.is_empty()) {
		error = "select either shader profile generation or use";
	} else if (training) {
		output = os->get_environment("GODOT_LLVM_PROFILE_OUT");
		if (output.is_empty()) {
			output = "user://godot-llvm.prof";
		}
		output += ".shaders";
	} else if (!input.is_empty()) {
		const String path = input + ".shaders";
		auto file = FileAccess::open(path, FileAccess::READ);
		if (file.is_null()) {
			error = "cannot read shader profile " + path;
			return;
		}
		const String text = file->get_as_text();
		const auto rows = text.split("\n", false);
		if (rows.is_empty() || rows[0] != header) {
			error = "incompatible shader profile " + path;
			return;
		}
		for (int i = 1; i < rows.size(); ++i) {
			const auto fields = rows[i].split(" ");
			if (fields.size() != 2 || fields[0].length() != 64 || !fields[0].is_valid_hex_number(false) ||
					!fields[1].is_valid_int() || fields[1].to_int() < 0 || !binds.emplace(fields[0], fields[1].to_int()).second) {
				error = "invalid shader profile row " + itos(i + 1);
				return;
			}
		}
		digest = text.sha256_text();
	}
}

const Options &options() {
	static const Options config;
	return config;
}

void record_stage(const String &key, const std::vector<uint32_t> &words) {
	auto &data = training();
	const String hash = hash_bytes(reinterpret_cast<const uint8_t *>(words.data()), words.size() * sizeof(uint32_t));
	std::lock_guard lock(data.mutex);
	data.spirv[hash].insert(key);
	data.counts.emplace(key, 0);
}
} // namespace shader_profile

void godot_llvm_profile_binary(const Vector<RenderingDeviceCommons::ShaderStageSPIRVData> &stages, const Vector<uint8_t> &binary) {
	if (!shader_profile::options().training || binary.is_empty()) {
		return;
	}
	auto &data = training();
	const String hash = hash_bytes(binary);
	std::lock_guard lock(data.mutex);
	auto &keys = data.binaries[hash];
	for (const auto &stage : stages) {
		const auto found = data.spirv.find(hash_bytes(stage.spirv));
		if (found != data.spirv.end()) {
			keys.insert(found->second.begin(), found->second.end());
		}
	}
}

void godot_llvm_profile_shader(uint64_t id, const Vector<uint8_t> &binary) {
	if (!shader_profile::options().training) {
		return;
	}
	auto &data = training();
	const String hash = hash_bytes(binary);
	std::lock_guard lock(data.mutex);
	auto found = data.binaries.find(hash);
	if (found != data.binaries.end()) {
		data.shaders[id] = found->second;
	} else {
		data.shaders.erase(id);
	}
}

void godot_llvm_profile_bind(uint64_t id) {
	if (!shader_profile::options().training) {
		return;
	}
	auto &data = training();
	std::lock_guard lock(data.mutex);
	auto found = data.shaders.find(id);
	if (found != data.shaders.end()) {
		for (const String &key : found->second) {
			++data.counts[key];
		}
	}
}

void godot_llvm_save_shader_profile() {
	auto &data = training();
	std::lock_guard lock(data.mutex);
	if (data.counts.empty()) {
		return;
	}
	const String &path = shader_profile::options().output;
	auto file = FileAccess::open(path, FileAccess::WRITE);
	ERR_FAIL_COND_MSG(file.is_null(), "Cannot write shader profile " + path);
	file->store_line(header);
	for (const auto &[key, count] : data.counts) {
		file->store_line(key + " " + uitos(count));
	}
	file->flush();
	ERR_FAIL_COND_MSG(file->get_error() != OK, "Incomplete shader profile " + path);
	data.counts.clear();
}
