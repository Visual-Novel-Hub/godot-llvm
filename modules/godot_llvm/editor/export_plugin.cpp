#include "export_plugin.h"
#include "backend.h"
#include "compile.h"
#include "library.h"
#include "../library.h"
#include "../runtime.h"
#ifdef GODOT_LLVM_GLES3_BAKER
#include "../compatibility/bake.h"
#endif

#include "core/config/engine.h"
#include "core/config/project_settings.h"
#include "core/io/file_access.h"
#include "core/os/os.h"
#include "core/string/char_utils.h"
#include "core/version.h"
#include "editor/export/export_template_manager.h"
#include "editor/file_system/editor_paths.h"

Vector<Ref<Resource>> godot_llvm_script_shader_resources(const String &path);
// Only the editor library calls this function. GNU ld reads that library after this one
// and does not come back, so the reference here loads the object in time.
extern Vector<Ref<Resource>> (*const godot_llvm_load_shader_resources)(const String &);
Vector<Ref<Resource>> (*const godot_llvm_load_shader_resources)(const String &) = godot_llvm_script_shader_resources;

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

// The user linked this template for one game with scripts/build.py.
static bool has_linked_template(const Ref<EditorExportPreset> &p_preset, const String &p_os, bool p_debug) {
	if ((p_os == "web" && !OS::get_singleton()->get_environment("GODOT_LLVM_WEB_TEMPLATE").is_empty()) ||
			(p_os == "ios" && !OS::get_singleton()->get_environment("GODOT_LLVM_IOS_TEMPLATE").is_empty())) {
		return true;
	}
	const bool gradle = p_os == "android" && bool(p_preset->get("gradle_build/use_gradle_build"));
	const String option = gradle ? "gradle_build/android_source_template" : p_debug ? "custom_template/debug" : "custom_template/release";
	return !String(p_preset->get(option)).strip_edges().is_empty();
}

// Templates from a godot-llvm release load compiled scripts from a library.
// The official ones share the same folder and would start without any scripts.
static String missing_library_support(const Ref<EditorExportPreset> &p_preset, const String &p_os, const HashSet<String> &p_features) {
	const String platform = p_os == "linux" ? String("linuxbsd") : p_os;
	for (const String &arch : architectures(platform)) {
		if (p_features.has(arch) && !library_supported(platform, arch)) {
			return vformat("compiled scripts for %s need a template linked for this game", platform);
		}
	}
	if (library_linker().is_empty()) {
		return "this editor has no LLD linker";
	}
	String marker = EditorPaths::get_singleton()->get_export_templates_dir().path_join(GODOT_VERSION_FULL_CONFIG).path_join(GODOT_LLVM_LIBRARY_MARKER);
	if (p_os == "android" && bool(p_preset->get("gradle_build/use_gradle_build"))) {
		marker = ExportTemplateManager::get_android_build_directory(p_preset).path_join(GODOT_LLVM_LIBRARY_MARKER);
	}
	if (!FileAccess::exists(marker) || FileAccess::get_file_as_string(marker).strip_edges() != GODOT_LLVM_LIBRARY_ABI) {
		return "the installed export templates are not from this godot-llvm release";
	}
	return String();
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
	const bool enabled = GLOBAL_GET(SETTING_ENABLED);
	output = enabled ? TEMPLATE : VM;
	const bool strict = GLOBAL_GET(GodotLLVM::SETTING_STRICT);
	const bool full = GLOBAL_GET(GodotLLVM::SETTING_FULL_BYTECODE);
	if (strict && full) {
		status = ERR_UNCONFIGURED;
		get_export_platform()->add_message(EditorExportPlatform::EXPORT_MESSAGE_ERROR, "godot-llvm", "Strict mode excludes full_bytecode.");
	} else if (!enabled && (strict || full)) {
		status = ERR_UNCONFIGURED;
		get_export_platform()->add_message(EditorExportPlatform::EXPORT_MESSAGE_ERROR, "godot-llvm", "Strict mode and full_bytecode require godot_llvm/export/enabled.");
	} else if (enabled && !get_export_platform()->is_pack_only()) {
		const Ref<EditorExportPlatform> platform = get_export_platform();
		const String os = platform->get_os_name().to_lower();
		if (has_linked_template(get_export_preset(), os, p_debug)) {
			return;
		}
		// One-click deploy attaches the script debugger, which needs the VM.
		const String reason = p_debug && !strict && (p_flags & EditorExportPlatform::DEBUG_FLAG_REMOTE_DEBUG) ?
				String("the script debugger is attached") :
				missing_library_support(get_export_preset(), os, p_features);
		if (reason.is_empty()) {
			output = LIBRARY;
		} else if (strict) {
			status = ERR_UNCONFIGURED;
			platform->add_message(EditorExportPlatform::EXPORT_MESSAGE_ERROR, "godot-llvm", vformat("Strict mode requires native scripts, but %s.", reason));
		} else {
			output = VM;
			print_line(vformat("godot-llvm: GDScript runs on the VM because %s.", reason));
		}
	}
}

Error AotExportPlugin::_export_paths(const HashSet<String> &p_features, bool p_debug, HashSet<String> &r_paths) {
	if (status != OK) {
		return status;
	}
#ifdef GODOT_LLVM_GLES3_BAKER
	if (bool(get_option("godot_llvm/compatibility_shaders")) &&
			get_export_preset()->get_project_setting("rendering/renderer/rendering_method") == "gl_compatibility") {
		const Vector<uint8_t> shaders = compatibility::bake(*get_export_preset().ptr(), get_export_platform()->get_os_name().to_lower(), r_paths);
		if (!shaders.is_empty()) {
			add_file(compatibility::FILE_PATH, shaders, false);
		}
	}
#endif
	if (output == VM) {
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
	const bool host_cpu = features == "native";
	const PackedStringArray arches = architectures(os);
	if (host_cpu) {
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
		target.native = host_cpu;
		target.library = output == LIBRARY;
		if (host_cpu) {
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
			AotTarget slice_target = target;
			if (os == "ios") {
				slice_target.directory = slice_target.directory.path_join(slice == 0 ? "device" : "simulator");
				if (slice == 1) {
					slice_target.triple += "-simulator";
				}
			}
			slice_target.directory = slice_target.directory.path_join(target.library ? "library" : "").path_join(p_debug ? "debug" : "release");
			String digest;
			Error err = compile_project(slice_target, digest);
			ERR_FAIL_COND_V(err != OK, err);
			ERR_FAIL_COND_V(!fingerprint.is_empty() && fingerprint != digest, ERR_INVALID_DATA);
			fingerprint = digest;
			if (target.library) {
				add_shared_object(slice_target.directory.path_join(GodotLLVM::library_file(os, arch, p_debug)), { arch }, String());
			}
		}
	}
	ERR_FAIL_COND_V_MSG(fingerprint.is_empty(), ERR_UNAVAILABLE, "No supported godot-llvm architecture selected.");
	add_file(GodotLLVM::fingerprint_path(), fingerprint.to_utf8_buffer(), false);
	return OK;
}
