#include "export_plugin.h"
#include "backend.h"
#include "compile.h"
#include "../runtime.h"
#ifdef GODOT_LLVM_GLES3_BAKER
#include "../compatibility/bake.h"
#endif

#include "core/config/engine.h"
#include "core/config/project_settings.h"
#include "core/os/os.h"
#include "core/string/char_utils.h"

static PackedStringArray architectures(const String &os) {
	if (os == "ios") {
		return { "arm64" };
	}
	if (os == "web") {
		return { "wasm32" };
	}
	return { "arm64", "arm32", "x86_64", "x86_32" };
}

static bool valid_feature(const String &feature) {
	if (feature.length() < 2 || (feature[0] != '+' && feature[0] != '-') || !is_ascii_alphanumeric_char(feature[1])) {
		return false;
	}
	for (int i = 2; i < feature.length(); ++i) {
		const char32_t c = feature[i];
		if (!is_ascii_alphanumeric_char(c) && c != '-' && c != '_' && c != '.') {
			return false;
		}
	}
	return true;
}

void AotExportPlugin::_get_export_options(const Ref<EditorExportPlatform> &p_platform, List<EditorExportPlatform::ExportOption> *r_options) const {
#ifdef GODOT_LLVM_GLES3_BAKER
	r_options->push_back(EditorExportPlatform::ExportOption(PropertyInfo(Variant::BOOL, "godot_llvm/compatibility_shaders"), true));
#endif
	const String os = p_platform->get_os_name().to_lower();
	if (os == "ios") {
		r_options->push_back(EditorExportPlatform::ExportOption(PropertyInfo(Variant::BOOL, "godot_llvm/ios_simulator"), true));
	}
	for (const String &arch : architectures(os)) {
		r_options->push_back(EditorExportPlatform::ExportOption(PropertyInfo(Variant::STRING, "godot_llvm/" + arch + "/cpu"), "generic"));
		r_options->push_back(EditorExportPlatform::ExportOption(PropertyInfo(Variant::STRING, "godot_llvm/" + arch + "/features"), ""));
	}
}

void AotExportPlugin::_export_begin(const HashSet<String> &p_features, bool p_debug, const String &p_path, int p_flags) {
	status = OK;
	const bool strict = GLOBAL_GET(GodotLLVM::SETTING_STRICT);
	const bool full = GLOBAL_GET(GodotLLVM::SETTING_FULL_BYTECODE);
	if (strict && full) {
		status = ERR_UNCONFIGURED;
		get_export_platform()->add_message(EditorExportPlatform::EXPORT_MESSAGE_ERROR, "godot-llvm", "Strict mode excludes full_bytecode.");
	} else if (!bool(GLOBAL_GET(SETTING_ENABLED)) && (strict || full)) {
		status = ERR_UNCONFIGURED;
		get_export_platform()->add_message(EditorExportPlatform::EXPORT_MESSAGE_ERROR, "godot-llvm", "Strict mode and full_bytecode require godot_llvm/export/enabled.");
	}
}

Error AotExportPlugin::_export_paths(const HashSet<String> &p_features, bool p_debug, HashSet<String> &r_paths) {
	if (status != OK) {
		return status;
	}
#ifdef GODOT_LLVM_GLES3_BAKER
	if (bool(get_option("godot_llvm/compatibility_shaders")) &&
			get_export_preset()->get_project_setting("rendering/renderer/rendering_method") == "gl_compatibility") {
		const auto files = compatibility::bake(*get_export_preset().ptr(), get_export_platform()->get_os_name().to_lower(), r_paths);
		for (const KeyValue<String, String> &file : files) {
			add_file(file.key, file.value.to_utf8_buffer(), false);
		}
	}
#endif
	if (!bool(GLOBAL_GET(SETTING_ENABLED))) {
		return status;
	}
	status = compile_targets(p_features, p_debug, r_paths);
	if (status != OK) {
		get_export_platform()->add_message(EditorExportPlatform::EXPORT_MESSAGE_ERROR, "godot-llvm", "LLVM export failed.");
		return status;
	}
	PackedStringArray scripts;
	for (const String &path : r_paths) {
		if (path.has_extension("gd")) {
			scripts.push_back(path);
		}
	}
	for (const String &path : scripts) {
		r_paths.erase(path);
	}
	return OK;
}

Error AotExportPlugin::compile_targets(const HashSet<String> &p_features, bool p_debug, const HashSet<String> &p_paths) {
	const String root = ProjectSettings::get_singleton()->globalize_path(GLOBAL_GET(SETTING_GENERATED_DIRECTORY));
	String os = get_export_platform()->get_os_name().to_lower();
	if (os == "linux") {
		os = "linuxbsd";
	}
	const String features = OS::get_singleton()->get_environment("GODOT_LLVM_FEATURES").strip_edges();
	const bool native = features == "native";
	const PackedStringArray arches = architectures(os);
	if (native) {
		ERR_FAIL_COND_V_MSG(os == "ios", ERR_INVALID_PARAMETER, "Use a portable CPU for iOS instead of GODOT_LLVM_FEATURES=native.");
		// Check the whole preset before writing the first architecture.
		const String host = Engine::get_singleton()->get_architecture_name();
		for (const String &arch : arches) {
			ERR_FAIL_COND_V_MSG(p_features.has(arch) && arch != host, ERR_INVALID_PARAMETER,
					"GODOT_LLVM_FEATURES=native requires the editor architecture " + host + ", got " + arch + ".");
		}
	} else if (!features.is_empty()) {
		for (const String &feature : features.split(",")) {
			ERR_FAIL_COND_V_MSG(!valid_feature(feature), ERR_INVALID_PARAMETER,
					"GODOT_LLVM_FEATURES expects native or a comma-separated list of +feature and -feature flags.");
		}
	}
	String fingerprint;
	for (const String &arch : arches) {
		if (!p_features.has(arch)) {
			continue;
		}
		AotTarget target{ p_paths };
		target.debug = p_debug;
		target.strict = GLOBAL_GET(GodotLLVM::SETTING_STRICT);
		target.full_bytecode = GLOBAL_GET(GodotLLVM::SETTING_FULL_BYTECODE);
		target.arch = arch;
		target.platform = os;
		target.directory = root.path_join(os).path_join(arch);
		target.native = native;
		if (native) {
			target.cpu = String::utf8(godot_llvm_host_cpu());
			target.features = String::utf8(godot_llvm_host_features());
			ERR_FAIL_COND_V_MSG(target.cpu.is_empty() || (target.cpu == "generic" && target.features.is_empty()),
					ERR_UNAVAILABLE, "GODOT_LLVM_FEATURES=native could not detect the host CPU.");
		} else {
			target.cpu = get_option("godot_llvm/" + arch + "/cpu");
			target.features = features.is_empty() ? String(get_option("godot_llvm/" + arch + "/features")) : features;
			ERR_FAIL_COND_V_MSG(target.cpu == "native" || target.cpu.begins_with("native:") || target.cpu.is_empty() || target.cpu.contains("\n") || target.features.contains("\n"),
					ERR_INVALID_PARAMETER, "godot-llvm requires explicit preset settings. Use GODOT_LLVM_FEATURES=native for the host CPU.");
		}
		const String cpu_arch = arch == "arm64" ? "aarch64" : arch == "arm32" ? "armv7a" : arch == "x86_32" ? "i686" : "x86_64";
		if (os == "web") {
			target.triple = "wasm32-unknown-emscripten";
			const bool threads = get_export_preset()->get("variant/thread_support");
			target.directory = target.directory.path_join(threads ? "threads" : "nothreads");
			// Match Emscripten's -pthread requirements after user CPU features.
			if (!target.features.is_empty()) {
				target.features += ",";
			}
			target.features += threads ? "+atomics,+bulk-memory" : "-atomics";
		} else if (os == "macos" && (arch == "arm64" || arch == "x86_64")) {
			target.triple = arch == "arm64" ? "arm64-apple-macosx13.0" : "x86_64-apple-macosx11.0";
		} else if (os == "ios") {
			// Match the deployment floor in platform/ios/detect.py, even for
			// apps which set a higher minimum version in their Xcode project.
			target.triple = "arm64-apple-ios15.0";
		} else if (os == "android") {
			String api = get_export_preset()->get("gradle_build/min_sdk");
			if (api.is_empty()) {
				api = "24";
			}
			ERR_FAIL_COND_V(!api.is_valid_int() || api.to_int() < 24, ERR_INVALID_PARAMETER);
			target.triple = cpu_arch + (arch == "arm32" ? "-linux-androideabi" : "-linux-android") + api;
		} else if (os == "linuxbsd") {
			target.triple = cpu_arch + (arch == "arm32" ? "-unknown-linux-gnueabihf" : "-unknown-linux-gnu");
		} else if (os == "windows" && arch != "arm32") {
			target.triple = cpu_arch + "-pc-windows-msvc";
		} else {
			ERR_FAIL_V_MSG(ERR_UNAVAILABLE, "Unsupported godot-llvm target " + os + "/" + arch);
		}
		const bool include_simulator = os == "ios" && bool(get_option("godot_llvm/ios_simulator"));
		for (int slice = 0; slice < (include_simulator ? 2 : 1); ++slice) {
			AotTarget output = target;
			if (os == "ios") {
				output.directory = output.directory.path_join(slice == 0 ? "device" : "simulator");
				if (slice == 1) {
					output.triple += "-simulator";
				}
			}
			output.directory = output.directory.path_join(p_debug ? "debug" : "release");
			String digest;
			Error err = compile_project(output, digest);
			ERR_FAIL_COND_V(err != OK, err);
			ERR_FAIL_COND_V(!fingerprint.is_empty() && fingerprint != digest, ERR_INVALID_DATA);
			fingerprint = digest;
		}
	}
	ERR_FAIL_COND_V_MSG(fingerprint.is_empty(), ERR_UNAVAILABLE, "No supported godot-llvm architecture selected.");
	add_file(GodotLLVM::fingerprint_path(), fingerprint.to_utf8_buffer(), false);
	return OK;
}
