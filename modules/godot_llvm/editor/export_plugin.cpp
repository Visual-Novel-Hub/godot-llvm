#include "export_plugin.h"
#include "compile.h"
#include "../runtime.h"

#include "core/config/project_settings.h"

static PackedStringArray architectures(const String &os) {
	if (os == "web") {
		return { "wasm32" };
	}
	return { "arm64", "arm32", "x86_64", "x86_32" };
}

void AotExportPlugin::_get_export_options(const Ref<EditorExportPlatform> &p_platform, List<EditorExportPlatform::ExportOption> *r_options) const {
	for (const String &arch : architectures(p_platform->get_os_name().to_lower())) {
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
	if (status != OK || !bool(GLOBAL_GET(SETTING_ENABLED))) {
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
	String fingerprint;
	for (const String &arch : architectures(os)) {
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
		target.cpu = get_option("godot_llvm/" + arch + "/cpu");
		target.features = get_option("godot_llvm/" + arch + "/features");
		ERR_FAIL_COND_V_MSG(target.cpu == "native" || target.cpu.is_empty() || target.cpu.contains("\n") || target.features.contains("\n"), ERR_INVALID_PARAMETER, "godot-llvm requires explicit target settings.");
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
		target.directory = target.directory.path_join(p_debug ? "debug" : "release");
		String digest;
		Error err = compile_project(target, digest);
		ERR_FAIL_COND_V(err != OK, err);
		ERR_FAIL_COND_V(!fingerprint.is_empty() && fingerprint != digest, ERR_INVALID_DATA);
		fingerprint = digest;
	}
	ERR_FAIL_COND_V_MSG(fingerprint.is_empty(), ERR_UNAVAILABLE, "No supported godot-llvm architecture selected.");
	add_file(GodotLLVM::fingerprint_path(), fingerprint.to_utf8_buffer(), false);
	return OK;
}
