#ifdef GODOT_LLVM_LINKED
#include "metadata.h"
#include "runtime.h"
#include "library.h"
#include "swiss.h"

#include "core/io/compression.h"
#include "core/io/file_access_memory.h"
#include "core/io/file_access_pack.h"
#include "core/io/marshalls.h"
#include "core/io/resource_loader.h"
#include "core/object/class_db.h"
#include "core/os/os.h"
#include "modules/gdscript/gdscript_cache.h"
#include "modules/gdscript/gdscript_utility_callable.h"

// Defined by gdscript_vm.cpp. Match the VM's initial values, including
// nonzero defaults such as the identity transform.
extern void (*type_init_function_table[])(Variant *);

void GodotLLVMMetadata::init_temporaries(GDScriptFunction *fn, Variant *stack) {
	for (const auto &item : fn->temporary_slots) {
		type_init_function_table[item.second](&stack[item.first]);
	}
}

// Same probe as GDScript::aot_lookup, which the engine keeps inline in its
// own translation unit. Returns the member code, or MISSING for no entry.
int GodotLLVMMetadata::lookup(const GDScript *script, const StringName &name) {
	const uint32_t capacity = script->aot_tags.size();
	const GDScript::AOTDispatch *entries = script->aot_dispatch.ptr();
	const uint32_t hash = name.hash();
	const void *key = name.data_unique_pointer();
	const GDScript::AOTDispatch *entry = &entries[GodotLLVM::Swiss::home(capacity, hash)];
	if (entry->key != key) {
		if (!entry->key) {
			return MISSING;
		}
		const uint32_t index = GodotLLVM::Swiss::find(script->aot_tags.ptr(), capacity, hash, key,
				[entries](uint32_t i) { return entries[i].key; });
		if (index >= capacity) {
			return MISSING;
		}
		entry = entries + index;
	}
	return entry->member;
}

GodotLLVMMetadata::Reference GodotLLVMMetadata::reference(const GDScript *script, const StringName &name) {
	const uint64_t bit = uint64_t(1) << (name.hash() & 63);
	for (const GDScript *current = script; current; current = current->base.ptr()) {
		if (!current->valid || current->aot_tags.is_empty()) {
			break;
		}
		const int member = lookup(current, name);
		if (member == GDScript::AOTDispatch::METHOD) {
			return METHOD;
		}
		if (member == GDScript::AOTDispatch::SIGNAL) {
			return SIGNAL;
		}
		if (member != MISSING || (current->aot_slow_names & bit)) {
			break;
		}
	}
	return UNRESOLVED;
}

bool GodotLLVMMetadata::declines(const GDScript *script, const StringName &name, bool write) {
	const uint64_t bit = uint64_t(1) << (name.hash() & 63);
	const StringName &hook = SNAME("_set");
	for (const GDScript *current = script; current; current = current->base.ptr()) {
		// Without a complete index GDScriptInstance uses its ordinary lookup.
		// A set bit can name a constant, a static variable or a _get target.
		if (!current->valid || current->aot_tags.is_empty() || (current->aot_slow_names & bit) ||
				lookup(current, name) != MISSING) {
			return false;
		}
		if (write && lookup(current, hook) == GDScript::AOTDispatch::METHOD) {
			return false;
		}
	}
	return true;
}

namespace {
HashMap<String, PackedByteArray> records;
GodotLLVM::Table table;
bool vm_only = false;

// Keep resource paths discoverable by scenes, autoloads and directory scans.
// Only the linked registry supplies class data. Opening a path yields no source.
class EmptyScriptFile : public FileAccessMemory {
public:
	// Resource format probes routinely read past the end of empty files.
	uint64_t get_buffer(uint8_t *, uint64_t) const override { return 0; }
};

class NativeScripts : public PackSource {
public:
	bool try_open_pack(const String &, bool, uint64_t, const Vector<uint8_t> &) override { return false; }
	Ref<FileAccess> get_file(const String &, PackedData::PackedFile *, const Vector<uint8_t> &) override {
		static const uint8_t empty = 0;
		Ref<EmptyScriptFile> file;
		file.instantiate();
		file->open_custom(&empty, 0);
		return file;
	}
};
} // namespace

Error GodotLLVMMetadata::activate() {
	table = GodotLLVM::linked_scripts();
	vm_only = OS::get_singleton()->get_environment("GODOT_LLVM_DISABLE") == "1";
	ERR_FAIL_COND_V_MSG(vm_only && !table.full_bytecode, ERR_UNAVAILABLE,
			"godot-llvm: GODOT_LLVM_DISABLE=1 requires godot_llvm/export/full_bytecode. Export and relink.");
	PackedByteArray raw;
	Error err = raw.resize(table.raw_size);
	ERR_FAIL_COND_V(err != OK, err);
	ERR_FAIL_COND_V(Compression::decompress(raw.ptrw(), raw.size(), table.metadata, table.compressed_size) != raw.size(), ERR_INVALID_DATA);
	Variant value;
	err = decode_variant(value, raw.ptr(), raw.size());
	ERR_FAIL_COND_V(err != OK, err);
	const Dictionary scripts = value;
	PackedData *packed = PackedData::get_singleton();
	NativeScripts *source = memnew(NativeScripts);
	packed->add_pack_source(source);
	const uint8_t hash[16] = {};
	for (const auto &item : scripts) {
		const String path = item.key;
		records.insert(path, item.value);
		packed->add_path(String(), path, 1, 0, hash, source, true);
	}
	GDScriptCache::aot_load = load;
	GDScriptCache::aot_has = [](const String &path) { return records.has(path); };
	return OK;
}

void GodotLLVMMetadata::clear() {
	GDScriptCache::aot_has = nullptr;
	GDScriptCache::aot_load = nullptr;
	records.clear();
}

Variant GodotLLVMMetadata::constant(const Variant &value) {
	if (value.get_type() != Variant::ARRAY) {
		return value;
	}
	const Array data = value;
	const String tag = data[0];
	if (tag == "null") {
		return Variant((Object *)nullptr);
	}
	if (tag == "utility") {
		return Callable(memnew(GDScriptUtilityCallable(data[1])));
	}
	if (tag == "global") {
		return GDScriptLanguage::get_singleton()->get_any_global_constant(data[1]);
	}
	if (tag == "resource") {
		Ref<Resource> resource = ResourceLoader::load(data[1]);
		if (resource.is_null()) {
			error = ERR_FILE_NOT_FOUND;
		}
		return resource;
	}
	if (tag == "script") {
		const String path = data[1];
		Ref<GDScript> target = root;
		if (path != root->get_script_path()) {
			Error err;
			target = GDScriptCache::get_full_script(path, err);
			if (err != OK || target.is_null()) {
				error = ERR_FILE_MISSING_DEPENDENCIES;
				return Variant();
			}
		}
		GDScript *script = target->find_class(data[2]);
		if (!script) {
			error = ERR_DOES_NOT_EXIST;
			ERR_FAIL_V_MSG(Variant(), "godot-llvm: missing class " + String(data[2]));
		}
		return script;
	}
	const Array items = data[1];
	if (tag == "array") {
		Array result;
		if (int(data[3]) != Variant::NIL) {
			result.set_typed(data[3], data[4], constant(data[5]));
		}
		for (const Variant &item : items) {
			result.push_back(constant(item));
		}
		if (bool(data[2])) {
			result.make_read_only();
		}
		return result;
	}
	Dictionary result;
	if (int(data[3]) != Variant::NIL || int(data[6]) != Variant::NIL) {
		result.set_typed(data[3], data[4], constant(data[5]), data[6], data[7], constant(data[8]));
	}
	for (int i = 0; i < items.size(); i += 2) {
		result[constant(items[i])] = constant(items[i + 1]);
	}
	if (bool(data[2])) {
		result.make_read_only();
	}
	return result;
}

GDScriptDataType GodotLLVMMetadata::type(const Array &data) {
	GDScriptDataType result;
	result.kind = GDScriptDataType::Kind(int(data[0]));
	result.builtin_type = Variant::Type(int(data[1]));
	result.native_type = data[2];
	if (data[3].get_type() != Variant::NIL) {
		Ref<Script> script = constant(data[3]);
		result.script_type = script.ptr();
		GDScript *gd = Object::cast_to<GDScript>(script.ptr());
		if (!gd || gd->get_root_script() != root) {
			result.script_type_ref = script;
		}
	}
	const Array elements = data[4];
	for (const Variant &element : elements) {
		result.container_element_types.push_back(type(element));
	}
	return result;
}

MethodInfo GodotLLVMMetadata::method(const Dictionary &data) {
	Dictionary copy = data.duplicate();
	const Array args = data["default_args"];
	Array defaults;
	for (const Variant &arg : args) {
		defaults.push_back(constant(arg));
	}
	copy["default_args"] = defaults;
	return MethodInfo::from_dict(copy);
}

#ifndef GODOT_LLVM_STRICT
// Each operand indexes its own table. Resolve by name/type in the target
// engine and reject a missing method before the VM can dereference it.
template <typename T, typename Resolve>
static Error resolve_table(const Dictionary &data, const char *key, Vector<T> &values, const T *&ptr, int &count, Resolve resolve) {
	const Array rows = data.get(key, Array());
	for (const Array row : rows) {
		const T value = resolve(row);
		ERR_FAIL_NULL_V_MSG(value, ERR_DOES_NOT_EXIST, vformat("godot-llvm: missing VM binding in %s: %s", key, row));
		values.push_back(value);
	}
	count = values.size();
	ptr = values.ptr();
	return OK;
}

Error GodotLLVMMetadata::restore(GDScriptFunction *fn, const Dictionary &data) {
	fn->code = data["code"];
	fn->_code_size = fn->code.size();
	ERR_FAIL_COND_V(!fn->_code_size, ERR_INVALID_DATA);
	fn->_code_ptr = fn->code.ptrw();
	fn->_instruction_args_size = data["args"];
	fn->default_arguments = data["defaults"];
	fn->_default_arg_ptr = fn->default_arguments.ptr();
	const Array globals = data["globals"];
	for (const Array global : globals) {
		const int *index = GDScriptLanguage::get_singleton()->get_global_map().getptr(global[1]);
		ERR_FAIL_NULL_V_MSG(index, ERR_DOES_NOT_EXIST, "godot-llvm: missing VM global " + String(global[1]));
		fn->_code_ptr[int(global[0])] = *index;
	}
	const Array names = data["names"];
	for (const Variant &name : names) {
		fn->global_names.push_back(name);
	}
	fn->_global_names_ptr = fn->global_names.ptr();
	fn->_global_names_count = fn->global_names.size();

#define RESOLVE(m_table, m_expr) \
	ERR_FAIL_COND_V(resolve_table(data, #m_table, fn->m_table, fn->_##m_table##_ptr, fn->_##m_table##_count, \
			[](const Array &row) { return m_expr; }) != OK, ERR_DOES_NOT_EXIST)
	RESOLVE(operator_funcs, Variant::get_validated_operator_evaluator(Variant::Operator(int(row[0])), Variant::Type(int(row[1])), Variant::Type(int(row[2]))));
	RESOLVE(setters, Variant::get_member_validated_setter(Variant::Type(int(row[0])), row[1]));
	RESOLVE(getters, Variant::get_member_validated_getter(Variant::Type(int(row[0])), row[1]));
	RESOLVE(indexed_setters, Variant::get_member_validated_indexed_setter(Variant::Type(int(row[0]))));
	RESOLVE(indexed_getters, Variant::get_member_validated_indexed_getter(Variant::Type(int(row[0]))));
	RESOLVE(keyed_setters, Variant::get_member_validated_keyed_setter(Variant::Type(int(row[0]))));
	RESOLVE(keyed_getters, Variant::get_member_validated_keyed_getter(Variant::Type(int(row[0]))));
	RESOLVE(builtin_methods, Variant::get_validated_builtin_method(Variant::Type(int(row[0])), row[1]));
	RESOLVE(constructors, Variant::get_validated_constructor(Variant::Type(int(row[0])), row[1]));
	RESOLVE(utilities, Variant::get_validated_utility_function(row[0]));
	RESOLVE(gds_utilities, GDScriptUtilityFunctions::get_function(row[0]));
	RESOLVE(methods, ClassDB::get_method(row[0], row[1]));
#undef RESOLVE
#ifdef DEBUG_ENABLED
	const Array utilities = data.get("gds_utilities", Array());
	for (const Array row : utilities) {
		fn->gds_utilities_names.push_back(row[0]);
	}
#endif
	return OK;
}
#endif

GDScriptFunction *GodotLLVMMetadata::function(GDScript *script, const Array &data) {
	GDScriptFunction *fn = memnew(GDScriptFunction);
	fn->_script = script;
	fn->source = script->get_script_path();
	fn->name = data[FN_NAME];
	fn->_initial_line = data[FN_LINE];
	fn->_static = data[FN_STATIC];
	fn->_default_arg_count = data[FN_DEFAULT_COUNT];
	fn->_vararg_index = data[FN_VARARG];
	fn->_stack_size = data[FN_STACK];
	fn->aot_temporaries = data[FN_TEMPORARIES];
	fn->return_type = type(data[FN_RETURN]);
	const Array args = data[FN_ARGUMENTS];
	for (const Variant &arg : args) {
		fn->argument_types.push_back(type(arg));
	}
	fn->_argument_count = args.size();
	fn->method_info = method(data[FN_METHOD]);
	fn->rpc_config = data[FN_RPC];
	const Array constants = data[FN_CONSTANTS];
	for (const Variant &v : constants) {
		fn->constants.push_back(constant(v));
	}
	fn->_constant_count = fn->constants.size();
	fn->_constants_ptr = fn->constants.ptrw();
	const Array slots = data[FN_SLOTS];
	for (int i = 0; i < slots.size(); i += 2) {
		fn->temporary_slots.push_back(Pair(int(slots[i]), Variant::Type(int(slots[i + 1]))));
	}
	const Array lambdas = data[FN_LAMBDAS];
	for (const Array lambda : lambdas) {
		GDScriptFunction *child = function(script, lambda[0]);
		fn->lambdas.push_back(child);
		script->lambda_info.insert(child, { int(lambda[1]), bool(lambda[2]) });
	}
	fn->_lambdas_count = fn->lambdas.size();
	fn->_lambdas_ptr = fn->lambdas.ptrw();
#ifdef DEBUG_ENABLED
	fn->func_cname = (String(fn->source) + " - " + String(fn->name)).utf8();
	fn->_func_cname = fn->func_cname.get_data();
	fn->profile.signature = String(fn->source) + "::" + String(fn->name);
	const Array locals = data[FN_LOCALS];
	for (const Array local : locals) {
		fn->stack_debug.push_back({ int(local[0]), int(local[1]), bool(local[2]), local[3] });
	}
	const Dictionary named = data[FN_NAMED];
	for (const auto &item : named) {
		fn->constant_map[item.key] = constant(item.value);
	}
#endif
#ifndef GODOT_LLVM_STRICT
	if (vm_only || int(data[FN_ENTRY]) == -1) {
		if (data[FN_BYTECODE].get_type() != Variant::DICTIONARY || restore(fn, data[FN_BYTECODE]) != OK) {
			error = ERR_INVALID_DATA;
			ERR_PRINT("godot-llvm: failed to load VM body for " + String(fn->name));
		}
		return fn;
	}
#endif
	const uint32_t index = data[FN_ENTRY];
	if (index >= table.entry_count || !table.entries[index].body) {
		error = ERR_INVALID_DATA;
		return fn;
	}
	fn->native_call = table.entries[index].call;
	fn->native_body = table.entries[index].body;
	fn->native_entry = table.library ? &table.library[index] : nullptr;
	static const bool trace = OS::get_singleton()->get_environment("GODOT_LLVM_TRACE_BINDINGS") == "1";
	if (trace) {
		print_line("godot-llvm bound " + GodotLLVM::key(script, fn->name, fn->_initial_line, data[FN_LAMBDA_ID]));
	}
	return fn;
}

void GodotLLVMMetadata::members(GDScript *script, const Array &fields, bool shared) {
	auto &indices = shared ? script->static_variables_indices : script->member_indices;
	for (const Array field : fields) {
		GDScript::MemberInfo info;
		info.index = field[1];
		info.setter = field[2];
		info.getter = field[3];
		info.data_type = type(field[4]);
		info.property_info = PropertyInfo::from_dict(field[5]);
		indices.insert(field[0], info);
	}
}

// Declare all nested names before resolving types, including cyclic references.
void GodotLLVMMetadata::declare(GDScript *script, const Array &data) {
	script->local_name = data[CLASS_LOCAL];
	script->global_name = data[CLASS_GLOBAL];
	script->fully_qualified_name = data[CLASS_QUALIFIED];
	script->native = GDScriptLanguage::get_singleton()->get_any_global_constant(data[CLASS_NATIVE]);
	if (script->native.is_null()) {
		error = ERR_DOES_NOT_EXIST;
		ERR_FAIL_MSG("godot-llvm: missing native base " + String(data[CLASS_NATIVE]));
	}
	script->tool = data[CLASS_TOOL];
	script->_is_abstract = data[CLASS_ABSTRACT];
	script->simplified_icon_path = data[CLASS_ICON];
	const Array subclasses = data[CLASS_CHILDREN];
	for (const Array sub : subclasses) {
		Ref<GDScript> child;
		child.instantiate();
		child->_owner = script;
		child->set_path_cache(root->get_script_path());
		declare(child.ptr(), sub);
		script->subclasses.insert(child->local_name, child);
	}
}

// A negative lookup skips this class in callp. Publish only a complete
// method index and keep ambiguous names on Godot's normal path.
void GodotLLVMMetadata::bind_dispatch(GDScript *script) {
	const uint32_t count = script->member_indices.size() + script->member_functions.size() + script->_signals.size();
	if (!count) {
		return;
	}
	const uint32_t size = MAX(GodotLLVM::Swiss::WIDTH, Math::next_power_of_2((count * 8 + 6) / 7));
	Vector<uint8_t> control;
	Vector<GDScript::AOTDispatch> table;
	if (control.resize(size) != OK || table.resize(size) != OK) {
		return;
	}
	control.fill(GodotLLVM::Swiss::EMPTY);
	auto *entries = table.ptrw();
	auto *tags = control.ptrw();

	// A custom _get can handle any miss. For other dynamic lookups a
	// matching bit only requests the normal GDScript resolution path.
	script->aot_slow_names = script->member_functions.has(SNAME("_get")) ? UINT64_MAX : 0;
	auto slow = [&](const StringName &name) {
		script->aot_slow_names |= uint64_t(1) << (name.hash() & 63);
	};
	for (const auto &item : script->constants) {
		slow(item.key);
	}
	for (const auto &item : script->static_variables_indices) {
		slow(item.key);
	}
	for (const auto &item : script->subclasses) {
		slow(item.key);
	}

	bool complete = true;
	auto bind = [&](const StringName &name, GDScriptFunction *fn, int member) {
		const void *key = name.data_unique_pointer();
		const uint32_t index = GodotLLVM::Swiss::insert(tags, size, name.hash());
		if (key && index < size) {
			entries[index] = { key, fn, member };
		} else {
			complete = false;
		}
	};
	for (const auto &method : script->member_functions) {
		if (script->member_indices.has(method.key) || script->constants.has(method.key) ||
				script->static_variables_indices.has(method.key) || script->_signals.has(method.key)) {
			return;
		}
		bind(method.key, method.value, GDScript::AOTDispatch::METHOD);
	}
	for (const auto &signal : script->_signals) {
		if (!script->member_indices.has(signal.key) && !script->constants.has(signal.key) &&
				!script->static_variables_indices.has(signal.key)) {
			bind(signal.key, nullptr, GDScript::AOTDispatch::SIGNAL);
		}
	}
	for (const auto &item : script->member_indices) {
		GDScriptFunction *getter = nullptr;
		if (item.value.getter) {
			auto *fn = script->member_functions.getptr(item.value.getter);
			if (!fn || item.value.getter == SNAME("_ready")) {
				slow(item.key);
				continue;
			}
			getter = *fn;
		}
		bind(item.key, getter, item.value.index);
	}
	if (complete) {
		script->aot_dispatch = std::move(table);
		script->aot_tags = std::move(control);
	}
}

void GodotLLVMMetadata::populate(GDScript *script, const Array &data) {
	if (data[CLASS_BASE].get_type() != Variant::NIL) {
		script->base = constant(data[CLASS_BASE]);
	}
	const Array declared = data[CLASS_DECLARED];
	for (const Variant &field : declared) {
		script->members.insert(field);
	}
	members(script, data[CLASS_FIELDS], false);
	members(script, data[CLASS_STATICS], true);
	script->static_variables.resize(script->static_variables_indices.size());
	const Dictionary constants = data[CLASS_CONSTANTS];
	for (const auto &item : constants) {
		script->constants[item.key] = constant(item.value);
	}
	const Dictionary signals = data[CLASS_SIGNALS];
	for (const auto &signal : signals) {
		script->_signals[signal.key] = method(signal.value);
	}
	script->rpc_config = data[CLASS_RPC];
	const Array functions = data[CLASS_FUNCTIONS];
	for (const Array f : functions) {
		GDScriptFunction *fn = function(script, f);
		if (fn->name == SNAME("@implicit_new")) {
			script->implicit_initializer = fn;
		} else if (fn->name == SNAME("@implicit_ready")) {
			script->implicit_ready = fn;
		} else if (fn->name == SNAME("@static_initializer")) {
			script->static_initializer = fn;
		} else {
			script->member_functions.insert(fn->name, fn);
			if (fn->name == SNAME("_init")) {
				script->initializer = fn;
			}
		}
	}
	const Array subclasses = data[CLASS_CHILDREN];
	for (const Array sub : subclasses) {
		populate(script->subclasses[sub[CLASS_LOCAL]].ptr(), sub);
	}
	if (!vm_only && error == OK) {
		bind_dispatch(script);
	}
	script->_static_default_init();
	script->valid = error == OK;
}

Error GodotLLVMMetadata::load(GDScript *script) {
	const PackedByteArray *bytes = records.getptr(script->get_script_path());
	ERR_FAIL_NULL_V(bytes, ERR_FILE_NOT_FOUND);
	Variant data;
	Error err = decode_variant(data, bytes->ptr(), bytes->size());
	ERR_FAIL_COND_V(err != OK, err);
	GodotLLVMMetadata loader;
	loader.root = script;
	loader.declare(script, data);
	ERR_FAIL_COND_V(loader.error != OK, loader.error);
	loader.populate(script, data);
	ERR_FAIL_COND_V(loader.error != OK, loader.error);
	return script->_static_init();
}
#endif
