#include "library.h"
#include "../library.h"
#include "../runtime.h"

#include "core/io/file_access.h"
#include "core/os/os.h"

// Emits the tables and adapters of one game as LLVM IR and links them with the
// script objects. The user needs no compiler, SDK or template sources.
namespace {
using GodotLLVM::Lane;

Error store(const String &path, const String &text) {
	Ref<FileAccess> file = FileAccess::open(path, FileAccess::WRITE);
	ERR_FAIL_COND_V(file.is_null() || !file->store_string(text), ERR_FILE_CANT_WRITE);
	file->flush();
	return file->get_error();
}

PackedStringArray runtime_names(const String &platform, const String &arch) {
	PackedStringArray names;
#define GODOT_LLVM_RUNTIME(name) names.push_back(#name);
#include "../runtime.gen.inc"
#undef GODOT_LLVM_RUNTIME
#define NAME(name) names.push_back(#name);
#define PAIR(name) names.push_back(#name); names.push_back(#name "f");
	GODOT_LLVM_MATH_UNARY(PAIR)
	GODOT_LLVM_MATH_BINARY(PAIR)
	NAME(fma) NAME(fmaf) NAME(memcpy) NAME(memmove) NAME(memset) NAME(memcmp) NAME(bcmp) NAME(strlen)
	if (platform == "macos") {
		GODOT_LLVM_SUPPORT_APPLE(NAME)
	} else if (platform == "windows") {
		GODOT_LLVM_SUPPORT_WINDOWS(NAME)
	} else {
		GODOT_LLVM_SUPPORT_LINUX(NAME)
		if (arch == "x86_32") {
			GODOT_LLVM_SUPPORT_X86_32(NAME)
		} else if (arch == "arm32") {
			GODOT_LLVM_SUPPORT_ARM32(NAME)
		}
	}
#undef PAIR
#undef NAME
	return names;
}

// A jump through the table keeps every register, so one stub serves any
// signature, including the aggregates of __sincos_stret and __chkstk.
String stub(const String &name, int index, const AotTarget &target) {
	const bool apple = target.platform == "macos";
	const String symbol = (apple ? "_" : "") + name;
	const String table = apple ? "_godot_llvm_runtime" : "godot_llvm_runtime";
	const bool wide = target.arch == "arm64" || target.arch == "x86_64";
	const String slot = table + "+" + itos(index * (wide ? 8 : 4));
	String text;
	if (apple) {
		text = ".private_extern " + symbol + "\n";
	} else if (target.platform == "windows") {
		text = ".def " + symbol + "; .scl 2; .type 32; .endef\n";
	} else {
		text = ".hidden " + symbol + "\n.type " + symbol + ", %function\n";
	}
	text += ".globl " + symbol + "\n.p2align 2\n" + symbol + ":\n";
	if (target.arch == "arm64") {
		if (apple) {
			const String offset = "+" + itos(index * 8);
			text += "adrp x16, " + table + "@PAGE" + offset + "\nldr x16, [x16, " + table + "@PAGEOFF" + offset + "]\n";
		} else {
			text += "adrp x16, " + slot + "\nldr x16, [x16, :lo12:" + slot + "]\n";
		}
		text += "br x16\n";
	} else if (target.arch == "x86_64") {
		text += "jmpq *" + slot + "(%rip)\n";
	} else if (target.arch == "x86_32") {
		text += "calll 1f\n1: popl %ecx\nmovl " + slot + "-1b(%ecx), %ecx\njmpl *%ecx\n";
	} else {
		text += "ldr ip, 1f\n0: add ip, pc, ip\nldr pc, [ip]\n1: .long " + slot + "-(0b+8)\n";
	}
	return text;
}

String quoted(const char *bytes, int size) {
	const char hex[] = "0123456789ABCDEF";
	Vector<char> text;
	text.resize(size * 3 + 1);
	char *dst = text.ptrw();
	for (int i = 0; i < size; ++i) {
		*dst++ = '\\';
		*dst++ = hex[uint8_t(bytes[i]) >> 4];
		*dst++ = hex[uint8_t(bytes[i]) & 15];
	}
	*dst = 0;
	return "c\"" + String::utf8(text.ptr()) + "\"";
}

struct Emitter {
	String declarations, globals, body;
	int strings = 0;

	String text(const String &value) {
		const CharString utf8 = value.utf8();
		const String name = "@s" + itos(strings++);
		globals += vformat("%s = private unnamed_addr constant [%d x i8] ", name, utf8.length() + 1) + quoted(utf8.get_data(), utf8.length() + 1) + "\n";
		return name;
	}

	static uint8_t lane(String type) {
		type = type.trim_prefix("const ").trim_suffix(" *");
		const struct {
			const char *name;
			Lane lane;
		} scalars[] = {
			{ "void", Lane::VOID }, { "int32_t", Lane::TRUTH }, { "int64_t", Lane::INT64 }, { "double", Lane::DOUBLE },
			{ "uint8_t", Lane::UINT8 }, { "uint16_t", Lane::UINT16 }, { "uint32_t", Lane::UINT32 },
			{ "int8_t", Lane::INT8 }, { "int16_t", Lane::INT16 }, { "GodotLLVM::Signed32", Lane::INT32 },
			{ "GodotLLVM::VariantTag", Lane::TAG }, { "Variant", Lane::VARIANT },
		};
		for (const auto &item : scalars) {
			if (type == item.name) {
				return uint8_t(item.lane);
			}
		}
		for (int i = 0; i < Variant::VARIANT_MAX; ++i) {
			if (type == Variant::get_type_name(Variant::Type(i))) {
				return uint8_t(Lane::MATH) + i;
			}
		}
		return 0;
	}

	// The C ABI of some targets makes the caller extend narrow integers.
	static String value_type(uint8_t code, bool parameter) {
		switch (Lane(MIN(code, uint8_t(Lane::MATH)))) {
			case Lane::VOID: return "void";
			case Lane::TRUTH:
			case Lane::UINT32:
			case Lane::INT32: return "i32";
			case Lane::INT64: return "i64";
			case Lane::DOUBLE: return "double";
			case Lane::UINT8:
			case Lane::TAG: return parameter ? "i8 zeroext" : "i8";
			case Lane::UINT16: return parameter ? "i16 zeroext" : "i16";
			case Lane::INT8: return parameter ? "i8 signext" : "i8";
			case Lane::INT16: return parameter ? "i16 signext" : "i16";
			default: return "ptr";
		}
	}

	Error add(const Binding &fn, String &entry) {
		if (fn.frame) {
			declarations += vformat("declare i32 @%s(ptr, i32, ptr, ptr, ptr)\n", fn.symbol);
			entry = vformat("{ ptr null, ptr @%s, ptr null, ptr null, i32 0, i32 %d }", fn.symbol,
					fn.recursive_frame ? int(GodotLLVM::ENTRY_RECURSIVE) : 0);
			return OK;
		}
		const uint8_t result = lane(fn.result);
		ERR_FAIL_COND_V_MSG(!result, ERR_BUG, "godot-llvm: unknown native type " + fn.result);
		ERR_FAIL_COND_V_MSG(fn.parameters.size() >= GodotLLVM::LIBRARY_MAX_ARGUMENTS || fn.fields.size() > GodotLLVM::LIBRARY_MAX_FIELDS,
				ERR_UNAVAILABLE, "godot-llvm: too many parameters or fields in " + fn.key);
		Vector<uint8_t> signature;
		signature.push_back(result);
		PackedStringArray parameters, arguments;
		if (fn.vector_result) {
			parameters.push_back("ptr");
			arguments.push_back("ptr %result");
		}
		if (!fn.fields.is_empty()) {
			parameters.push_back("ptr");
			arguments.push_back("ptr %fields");
		}
		String loads;
		for (int i = 0; i < fn.parameters.size(); ++i) {
			const uint8_t code = lane(fn.parameters[i]);
			ERR_FAIL_COND_V_MSG(!code, ERR_BUG, "godot-llvm: unknown native type " + fn.parameters[i]);
			signature.push_back(code);
			const String type = value_type(code, true);
			parameters.push_back(type);
			loads += vformat("  %%q%d = getelementptr inbounds ptr, ptr %%args, i32 %d\n  %%p%d = load ptr, ptr %%q%d\n", i, i, i, i);
			if (type == "ptr") {
				arguments.push_back(vformat("ptr %%p%d", i));
			} else {
				loads += vformat("  %%v%d = load %s, ptr %%p%d\n", i, value_type(code, false), i);
				arguments.push_back(type + vformat(" %%v%d", i));
			}
		}
		signature.push_back(0);
		const String returned = fn.vector_result ? String("void") : value_type(result, false);
		declarations += vformat("declare %s @%s(%s)\n", returned, fn.symbol, String(", ").join(parameters));
		const String adapter = "@call_" + fn.symbol;
		body += vformat("define internal void %s(ptr %%fields, ptr %%args, ptr %%result) nounwind {\n", adapter) + loads;
		body += (returned == "void" ? String("  ") : String("  %r = ")) + vformat("call %s @%s(%s)\n", returned, fn.symbol, String(", ").join(arguments));
		if (returned != "void") {
			body += vformat("  store %s %%r, ptr %%result\n", returned);
		}
		body += "  ret void\n}\n";
		const String types = "@types_" + fn.symbol;
		globals += vformat("%s = private unnamed_addr constant [%d x i8] ", types, signature.size()) +
				quoted(reinterpret_cast<const char *>(signature.ptr()), signature.size()) + "\n";
		String wide = "null", fields = "null";
		if (fn.guarded || fn.tail_guard) {
			wide = "@" + fn.symbol + "_wide";
			declarations += vformat("declare i32 %s(ptr, i32, ptr, ptr, ptr)\n", wide);
		}
		if (!fn.fields.is_empty()) {
			fields = "@fields_" + fn.symbol;
			PackedStringArray items;
			for (const AotField &field : fn.fields) {
				items.push_back(vformat("{ i32, i32, i32, i32 } { i32 %d, i32 %d, i32 %d, i32 %d }", field.base, field.index, field.script, field.type));
			}
			globals += vformat("%s = private constant [%d x { i32, i32, i32, i32 }] [%s]\n", fields, items.size(), String(", ").join(items));
		}
		const int flags = (fn.receiver ? int(GodotLLVM::ENTRY_RECEIVER) : 0) | (fn.checked ? int(GodotLLVM::ENTRY_CHECKED) : 0) |
				(fn.tail_guard ? int(GodotLLVM::ENTRY_EXACT_SELF) : 0);
		entry = vformat("{ ptr %s, ptr %s, ptr %s, ptr %s, i32 %d, i32 %d }", adapter, wide, types, fields, fn.fields.size(), flags);
		return OK;
	}
};

String pointers(const String &name, const PackedStringArray &values) {
	PackedStringArray items;
	for (const String &value : values) {
		items.push_back("ptr " + value);
	}
	items.push_back("ptr null");
	return vformat("%s = private constant [%d x ptr] [", name, items.size()) + String(", ").join(items) + "]\n";
}

Error run(const String &linker, const PackedStringArray &arguments, const String &response) {
	// The full list can exceed the Windows command line limit.
	String text;
	for (int i = 2; i < arguments.size(); ++i) {
		text += "\"" + arguments[i].replace("\\", "/") + "\"\n";
	}
	Error err = store(response, text);
	ERR_FAIL_COND_V(err != OK, err);
	String output;
	int code = -1;
	err = OS::get_singleton()->execute(linker, { arguments[0], arguments[1], "@" + response }, &output, &code, true);
	ERR_FAIL_COND_V_MSG(err != OK, err, "godot-llvm: cannot start " + linker);
	ERR_FAIL_COND_V_MSG(code != 0, ERR_COMPILATION_FAILED, "godot-llvm: LLD failed\n" + output);
	return OK;
}
} // namespace

String library_linker() {
	const String name = OS::get_singleton()->get_name() == "Windows" ? "lld.exe" : "lld";
	const String bundled = OS::get_singleton()->get_executable_path().get_base_dir().path_join(name);
	if (FileAccess::exists(bundled)) {
		return bundled;
	}
#ifdef GODOT_LLVM_LLD
	if (FileAccess::exists(GODOT_LLVM_LLD)) {
		return GODOT_LLVM_LLD;
	}
#endif
	return String();
}

bool library_supported(const String &platform, const String &arch) {
	return platform == "macos" || platform == "linuxbsd" || platform == "android" || (platform == "windows" && arch != "x86_32");
}

Error link_library(AotExport *out, const AotTarget &target, const LibraryInputs &inputs) {
	Emitter emitter;
	PackedStringArray entries;
	for (const Binding &fn : inputs.bindings) {
		String entry;
		Error err = emitter.add(fn, entry);
		ERR_FAIL_COND_V(err != OK, err);
		entries.push_back("%Entry " + entry);
	}
	PackedStringArray names, imports, sites;
	for (const String &name : inputs.names.values) {
		names.push_back(emitter.text(name));
	}
	const PackedStringArray runtime = runtime_names(target.platform, target.arch);
	String assembly = ".text\n";
	for (int i = 0; i < runtime.size(); ++i) {
		imports.push_back(emitter.text(runtime[i]));
		assembly += stub(runtime[i], i, target);
	}
	for (const String &site : inputs.names.sites) {
		const PackedStringArray parts = site.trim_prefix("{").trim_suffix("}").split(", ");
		ERR_FAIL_COND_V(parts.size() != 3, ERR_BUG);
		sites.push_back(vformat("%%Site { i32 %s, i32 %s, i32 %s }", parts[0], parts[1], parts[2]));
	}
	sites.push_back("%Site zeroinitializer");
	entries.push_back("%Entry zeroinitializer");

	String ir = "%Entry = type { ptr, ptr, ptr, ptr, i32, i32 }\n%Site = type { i32, i32, i32 }\n";
	for (const String &line : assembly.split("\n", false)) {
		ir += "module asm \"" + line + "\"\n";
	}
	// C references _fltused in objects with floating-point code on Windows.
	if (target.platform == "windows") {
		ir += "@_fltused = global i32 39029\n";
	}
	const String abi = emitter.text(String(GODOT_LLVM_LIBRARY_ABI) + (sizeof(real_t) == 8 ? "-double" : ""));
	const String digest = emitter.text(inputs.digest);
	ir += emitter.globals + emitter.declarations;
	ir += pointers("@names", names) + pointers("@imports", imports);
	ir += vformat("@godot_llvm_runtime = hidden global [%d x ptr] zeroinitializer\n", runtime.size());
	ir += vformat("@sites = private constant [%d x %%Site] [", sites.size()) + String(", ").join(sites) + "]\n";
	ir += vformat("@entries = private constant [%d x %%Entry] [", entries.size()) + String(", ").join(entries) + "]\n";
	ir += vformat("@metadata = private constant [%d x i8] ", inputs.metadata.size()) +
			quoted(reinterpret_cast<const char *>(inputs.metadata.ptr()), inputs.metadata.size()) + "\n";
	ir += vformat("@godot_llvm_game = constant { ptr, ptr, ptr, ptr, ptr, ptr, ptr, ptr, i32, i32, i32, i32 } "
				  "{ ptr %s, ptr %s, ptr @entries, ptr @names, ptr @sites, ptr @metadata, ptr @imports, ptr @godot_llvm_runtime, "
				  "i32 %d, i32 %d, i32 %d, i32 %d }\n",
			abi, digest, inputs.metadata.size(), inputs.raw_size, inputs.bindings.size(), target.full_bytecode ? 1 : 0);
	ir += emitter.body;

	const String table = target.directory.path_join("library" + String(target.platform == "windows" ? ".obj" : ".o"));
	const CharString source = ir.utf8();
	ERR_FAIL_COND_V_MSG(godot_llvm_emit_ir(out, source.get_data(), table.utf8().get_data()) != 0, FAILED, String::utf8(godot_llvm_message(out)));

	const String file = GodotLLVM::library_file(target.platform, target.arch, target.debug);
	const String library = target.directory.path_join(file);
	PackedStringArray args;
	if (target.platform == "macos") {
		const String minimum = target.arch == "arm64" ? "13.0" : "11.0";
		args = { "-flavor", "darwin", "-dylib", "-arch", target.arch, "-platform_version", "macos", minimum, minimum,
			"-install_name", "@rpath/" + file, "-dead_strip", "-adhoc_codesign", "-exported_symbol", "_godot_llvm_game", "-o", library };
	} else if (target.platform == "windows") {
		args = { "-flavor", "link", "/nologo", "/dll", "/noentry", "/nodefaultlib", "/opt:ref", "/Brepro",
			target.arch == "arm64" ? "/machine:arm64" : "/machine:x64", "/export:godot_llvm_game,DATA",
			"/implib:" + target.directory.path_join("library.lib"), "/out:" + library };
	} else {
		const String script = target.directory.path_join("library.map");
		Error err = store(script, "{ global: godot_llvm_game; local: *; };\n");
		ERR_FAIL_COND_V(err != OK, err);
		// Android 15 devices can use 16 KiB pages.
		args = { "-flavor", "gnu", "-shared", "-soname", file, "-z", "max-page-size=16384", "-z", "relro", "-z", "now",
			"-z", "defs", "-z", "noexecstack", "--hash-style=both", "--gc-sections", "--version-script=" + script, "-o", library };
	}
	args.push_back(table);
	for (const String &object : inputs.objects) {
		args.push_back(target.directory.path_join(object));
	}
	return run(library_linker(), args, target.directory.path_join("library.rsp"));
}
