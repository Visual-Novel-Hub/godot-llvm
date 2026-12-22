#include "../metadata.h"

#include "core/io/marshalls.h"
#include "core/object/method_bind.h"
#include "modules/gdscript/gdscript_utility_callable.h"

#include <zstd.h>

template <int Size = 0, typename... Args>
static Array record(const Args &...args) {
	static_assert(!Size || sizeof...(args) == Size);
	Array data;
	(data.push_back(args), ...);
	return data;
}

// No object IDs are portable across runs. Keep resource and class references
// symbolic, including those nested inside typed or read-only containers.
Variant GodotLLVMMetadata::constant(const Variant &value) {
	if (value.get_type() == Variant::OBJECT) {
		Object *object = value;
		if (!object) {
			return record("null");
		}
		if (GDScript *script = Object::cast_to<GDScript>(object)) {
			referenced_scripts.insert(script->get_script_path());
			return record("script", script->get_script_path(), script->get_fully_qualified_name());
		}
		if (GDScriptNativeClass *native = Object::cast_to<GDScriptNativeClass>(object)) {
			return record("global", native->get_name());
		}
		Resource *resource = Object::cast_to<Resource>(object);
		if (resource && !resource->get_path().is_empty()) {
			return record("resource", resource->get_path());
		}
		GDScriptLanguage *language = GDScriptLanguage::get_singleton();
		for (const auto &global : language->get_global_map()) {
			if (language->get_global_array()[global.value] == value) {
				return record("global", global.key);
			}
		}
		error = "unresolved object constant " + object->get_class();
		return Variant();
	}
	if (value.get_type() == Variant::ARRAY) {
		const Array array = value;
		Array items;
		for (const Variant &item : array) {
			items.push_back(constant(item));
		}
		return record("array", items, array.is_read_only(), array.get_typed_builtin(),
				array.get_typed_class_name(), constant(array.get_typed_script()));
	}
	if (value.get_type() == Variant::DICTIONARY) {
		const Dictionary dict = value;
		Array items;
		for (const auto &item : dict) {
			items.push_back(constant(item.key));
			items.push_back(constant(item.value));
		}
		return record("dict", items, dict.is_read_only(), dict.get_typed_key_builtin(),
				dict.get_typed_key_class_name(), constant(dict.get_typed_key_script()),
				dict.get_typed_value_builtin(), dict.get_typed_value_class_name(), constant(dict.get_typed_value_script()));
	}
	if (value.get_type() == Variant::CALLABLE && !Callable(value).is_null()) {
		const Callable callable = value;
		const StringName name = callable.get_method();
		if ((Variant::has_utility_function(name) || GDScriptUtilityFunctions::function_exists(name)) &&
				callable == Callable(memnew(GDScriptUtilityCallable(name)))) {
			return record("utility", name);
		}
		error = "unsupported Callable constant " + String(name);
	}
	return value;
}

Array GodotLLVMMetadata::type(const GDScriptDataType &value) {
	Array elements;
	for (const auto &part : value.container_element_types) {
		elements.push_back(type(part));
	}
	return record(int(value.kind), int(value.builtin_type), value.native_type,
			value.script_type ? constant(value.script_type) : Variant(), elements);
}

Dictionary GodotLLVMMetadata::method(const MethodInfo &info) {
	Dictionary data = info;
	// MethodInfo::from_dict ignores these. The compatibility hash can include
	// process-specific object IDs from default arguments such as fonts.
	data.erase("hash");
	data.erase("id");
	Array defaults;
	for (const Variant &value : info.default_arguments) {
		defaults.push_back(constant(value));
	}
	data["default_args"] = defaults;
	return data;
}

// Capture before reload can run static initializers and populate the VM's
// inline operator caches with editor addresses.
void GodotLLVMMetadata::capture(GDScriptFunction *fn, Dictionary &links, const Vector<int> &globals) {
	links["code"] = fn->code.duplicate();
	links["defaults"] = fn->default_arguments;
	links["args"] = fn->_instruction_args_size;
	Array names, methods, offsets;
	for (const StringName &name : fn->global_names) {
		names.push_back(name);
	}
	for (const MethodBind *method : fn->methods) {
		methods.push_back(record(method->get_instance_class(), method->get_name()));
	}
	if (!globals.is_empty() && global_names.is_empty()) {
		for (const auto &global : GDScriptLanguage::get_singleton()->get_global_map()) {
			global_names.insert(global.value, global.key);
		}
	}
	for (int pos : globals) {
		const StringName *name = global_names.getptr(fn->code[pos]);
		if (!name) {
			error = "unknown VM global in " + String(fn->name);
			return;
		}
		offsets.push_back(record(pos, *name));
	}
	links["names"] = names;
	links["methods"] = methods;
	links["globals"] = offsets;
	bytecode.insert(fn, links);
	vm_count++;
}

Array GodotLLVMMetadata::function(GDScriptFunction *fn) {
	const Pair<int, int> *entry = entries.getptr(fn);
	if (!entry) {
		error = "missing native entry " + String(fn->name);
		return Array();
	}
	Array args, constants, slots, lambdas, locals;
	for (const auto &arg : fn->argument_types) {
		args.push_back(type(arg));
	}
	for (const Variant &v : fn->constants) {
		constants.push_back(constant(v));
	}
	for (const auto &slot : fn->temporary_slots) {
		slots.push_back(slot.first);
		slots.push_back(int(slot.second));
	}
	for (GDScriptFunction *lambda : fn->lambdas) {
		const auto &info = fn->_script->lambda_info[lambda];
		lambdas.push_back(record(function(lambda), info.capture_count, info.use_self));
	}
	Dictionary named;
	if (debug) {
		for (const auto &item : fn->stack_debug) {
			locals.push_back(record(item.line, item.pos, item.added, item.identifier));
		}
		for (const auto &item : fn->constant_map) {
			named[item.key] = constant(item.value);
		}
	}
	return record<FN_SIZE>(entry->first, entry->second, fn->name, fn->_initial_line, fn->_static,
			fn->_default_arg_count, fn->_vararg_index, fn->_stack_size, fn->aot_temporaries,
			type(fn->return_type), args, method(fn->method_info), fn->rpc_config,
			constants, slots, lambdas, locals, named, bytecode.has(fn) ? Variant(bytecode[fn]) : Variant());
}

Array GodotLLVMMetadata::members(const HashMap<StringName, GDScript::MemberInfo> &fields) {
	Array result;
	for (const auto &field : fields) {
		const auto &info = field.value;
		result.push_back(record(field.key, info.index, info.setter, info.getter, type(info.data_type), Dictionary(info.property_info)));
	}
	return result;
}

Array GodotLLVMMetadata::describe(GDScript *script) {
	Array subclasses, declared, functions;
	Dictionary constants, signals;
	for (const auto &sub : script->subclasses) {
		subclasses.push_back(describe(sub.value.ptr()));
	}
	for (const StringName &field : script->members) {
		declared.push_back(field);
	}
	for (const auto &pair : script->constants) {
		constants[pair.key] = constant(pair.value);
	}
	for (const auto &signal : script->_signals) {
		signals[signal.key] = method(signal.value);
	}
	for (const auto &fn : script->member_functions) {
		functions.push_back(function(fn.value));
	}
	for (GDScriptFunction *fn : { script->implicit_initializer, script->implicit_ready, script->static_initializer }) {
		if (fn) {
			functions.push_back(function(fn));
		}
	}
	return record<CLASS_SIZE>(script->local_name, script->global_name, script->fully_qualified_name,
			script->native->get_name(), script->tool, script->_is_abstract, script->simplified_icon_path,
			subclasses, script->base.is_valid() ? constant(script->base) : Variant(), declared,
			members(script->member_indices), members(script->static_variables_indices), constants, signals,
			script->rpc_config, functions);
}

void GodotLLVMMetadata::bind(GDScriptFunction *fn, int index, int lambda_id) {
	entries.insert(fn, Pair(index, lambda_id));
}

static Error serialize(const Variant &v, PackedByteArray &bytes) {
	int size = 0;
	Error err = encode_variant(v, nullptr, size);
	ERR_FAIL_COND_V(err != OK, err);
	err = bytes.resize(size);
	ERR_FAIL_COND_V(err != OK, err);
	return encode_variant(v, bytes.ptrw(), size);
}

Error GodotLLVMMetadata::add(GDScript *script, bool p_debug) {
	debug = p_debug;
	const Array data = describe(script);
	entries.clear();
	bytecode.clear();
	ERR_FAIL_COND_V_MSG(!error.is_empty(), ERR_UNAVAILABLE, "godot-llvm: " + error + " in " + script->get_script_path());
	PackedByteArray bytes;
	Error err = serialize(data, bytes);
	ERR_FAIL_COND_V(err != OK, err);
	records[script->get_script_path()] = bytes;
	return OK;
}

Error GodotLLVMMetadata::pack(PackedByteArray &packed, int &raw_size) const {
	for (const String &path : referenced_scripts) {
		ERR_FAIL_COND_V_MSG(!records.has(path), ERR_FILE_MISSING_DEPENDENCIES,
				"godot-llvm: referenced script missing from export: " + path);
	}
	print_line(vformat("godot-llvm retained %d VM %s", vm_count, vm_count == 1 ? "body" : "bodies"));
	// Compress across scripts so repeated property descriptions and types share
	// a dictionary. Each record can still be decoded lazily by the loader.
	PackedByteArray raw;
	Error err = serialize(records, raw);
	ERR_FAIL_COND_V(err != OK, err);
	// Spend compression time once at export. Use a local compression level to
	// avoid changing Godot's project settings or other concurrent exporters.
	err = packed.resize(ZSTD_compressBound(raw.size()));
	ERR_FAIL_COND_V(err != OK, err);
	const size_t size = ZSTD_compress(packed.ptrw(), packed.size(), raw.ptr(), raw.size(), 18);
	ERR_FAIL_COND_V_MSG(ZSTD_isError(size), ERR_CANT_CREATE, ZSTD_getErrorName(size));
	raw_size = raw.size();
	return packed.resize(size);
}

Error GodotLLVMMetadata::emit(String &source, int count) const {
	PackedByteArray packed;
	int raw_size = 0;
	Error err = pack(packed, raw_size);
	ERR_FAIL_COND_V(err != OK, err);
	const size_t size = packed.size();
	const char hex[] = "0123456789abcdef";
	Vector<char> literals;
	err = literals.resize(size * 5 + size / 32 + 1);
	ERR_FAIL_COND_V(err != OK, err);
	char *dst = literals.ptrw();
	for (size_t i = 0; i < size; ++i) {
		*dst++ = '0';
		*dst++ = 'x';
		*dst++ = hex[packed[i] >> 4];
		*dst++ = hex[packed[i] & 15];
		*dst++ = ',';
		if (i % 32 == 31) {
			*dst++ = '\n';
		}
	}
	*dst = 0;
	source += "static const uint8_t metadata[] = {\n";
	source += String::utf8(literals.ptr());
	source += vformat("\n};\nstatic constexpr uint32_t raw_size = %d, entry_count = %d;\n", raw_size, count);
	return OK;
}
