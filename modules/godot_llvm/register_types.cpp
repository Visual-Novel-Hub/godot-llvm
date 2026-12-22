#include "register_types.h"
#include "runtime.h"

#include "metadata.h"
#include "core/io/file_access.h"

#ifdef TOOLS_ENABLED
#include "editor/export_plugin.h"
#include "editor/editor_node.h"
#include "editor/export/editor_export.h"

static void install_exporter() {
	Ref<AotExportPlugin> plugin;
	plugin.instantiate();
	EditorExport::get_singleton()->add_export_plugin(plugin);
}
#else
static bool startup_ok = false;

bool godot_llvm_startup_ok() {
	return startup_ok;
}
#endif

#ifdef GODOT_LLVM_LINKED
#include "core/os/os.h"

namespace GodotLLVM {
LocalVector<StringName> names;
LocalVector<SafeNumeric<uint32_t>> autoload_indices;
LocalVector<MethodOp> method_ops;
LocalVector<bool> canvas_properties;
LocalVector<Resolved> resolved;
HashMap<uint64_t, Resolved> builtin_methods;
bool inline_slots = false;

// Keep the portable runtime path for other layouts, including real_t=double.
static bool supports_inline_slots() {
	static_assert(Variant::NIL == 0 && Variant::BOOL == 1 && Variant::INT == 2 && Variant::FLOAT == 3);
	static_assert(Variant::VECTOR2 == 5 && Variant::VECTOR3 == 9 && Variant::VECTOR4 == 12 && Variant::COLOR == 20);
	static_assert(sizeof(Color) == 4 * sizeof(float));
	Variant probe = int64_t(17);
	uint32_t tag;
	memcpy(&tag, &probe, sizeof(tag));
	return sizeof(real_t) == 4 && sizeof(Variant) == 24 && sizeof(Variant::Type) == 4 &&
			tag == Variant::INT && reinterpret_cast<const uint8_t *>(VariantInternal::get_int(&probe)) == reinterpret_cast<const uint8_t *>(&probe) + 8;
}

static void bind_method_site(Resolved &r, const StringName &name) {
	r.method = Variant::get_validated_builtin_method(r.type, name);
	r.result = Variant::get_builtin_method_return_type(r.type, name);
	r.is_static = Variant::is_builtin_method_static(r.type, name);
	r.defaults = Variant::get_builtin_method_default_arguments(r.type, name);
	const int count = Variant::get_builtin_method_argument_count(r.type, name);
	for (int i = 0; i < count; ++i) {
		r.arguments.push_back(Variant::get_builtin_method_argument_type(r.type, name, i));
	}
}

// A dynamically typed receiver has no site in the export table. Resolve only
// names used by this project, once, before scripts can run on worker threads.
static void bind_dynamic_methods() {
	HashMap<StringName, uint32_t> ids;
	for (uint32_t i = 0; i < names.size(); ++i) {
		ids.insert(names[i], i);
	}
	for (int t = 0; t < Variant::VARIANT_MAX; ++t) {
		const Variant::Type type = Variant::Type(t);
		if (!native_builtin(type)) {
			continue;
		}
		List<StringName> methods;
		Variant::get_builtin_method_list(type, &methods);
		for (const StringName &name : methods) {
			const uint32_t *id = ids.getptr(name);
			if (id && !Variant::is_builtin_method_vararg(type, name)) {
				Resolved r;
				r.name = *id;
				r.type = type;
				bind_method_site(r, name);
				builtin_methods.insert(method_key(type, *id), r);
			}
		}
	}
}

static void bind_site(const Site &site) {
	Resolved r;
	r.name = site.name;
	r.type = Variant::Type(site.type);
	const StringName &name = names[r.name];
	switch (site.kind) {
		case 1:
			bind_method_site(r, name);
			break;
		case 2:
			r.utility = Variant::get_validated_utility_function(name);
			r.result = Variant::has_utility_function_return_value(name) ? Variant::get_utility_function_return_type(name) : Variant::NIL;
			for (int i = 0; i < Variant::get_utility_function_argument_count(name); i++) {
				r.arguments.push_back(Variant::get_utility_function_argument_type(name, i));
			}
			break;
		case 3:
		case 4:
			r.result = Variant::get_member_type(r.type, name);
			r.get = Variant::get_member_validated_getter(r.type, name);
			r.set = Variant::get_member_validated_setter(r.type, name);
			break;
	}
	resolved.push_back(r);
}
thread_local Receiver *Receiver::top = nullptr;

extern "C" int32_t godot_llvm_dispatch_bool(const char *method) {
	Receiver &receiver = *Receiver::top;
	Object *owner = ObjectDB::get_instance(receiver.id);
	if (!owner || owner->get_script_instance() != receiver.instance) {
		receiver.error.error = Callable::CallError::CALL_ERROR_INSTANCE_IS_NULL;
		return -1;
	}
	const Variant value = receiver.instance->callp(StringName(String::utf8(method)), nullptr, 0, receiver.error);
	if (receiver.error.error != Callable::CallError::CALL_OK) {
		return -1;
	}
	if (value.get_type() != Variant::BOOL) {
		receiver.error.error = Callable::CallError::CALL_ERROR_INVALID_METHOD;
		return -1;
	}
	return bool(value);
}

void trace(GDScriptFunction *fn, uint64_t count) {
	static const bool enabled = OS::get_singleton()->get_environment("GODOT_LLVM_TRACE") == "1";
	if (enabled) {
		static const bool qualified = OS::get_singleton()->get_environment("GODOT_LLVM_TRACE_BINDINGS") == "1";
		const String prefix = qualified ? fn->get_script()->get_fully_qualified_name() + "::" : String();
		const String event = "godot-llvm returned " + prefix + String(fn->get_name());
		for (uint64_t i = 0; i < count; ++i) {
			print_line(event);
		}
	}
}

#ifdef GODOT_LLVM_DYNAMIC
static Table library_table;
Table linked_scripts() {
	return library_table;
}
#endif

static bool activate() {
#ifdef GODOT_LLVM_DYNAMIC
	if (!FileAccess::exists(fingerprint_path())) {
		// An ordinary pack. Its scripts run on the VM.
		return true;
	}
	if (!open_library(library_table)) {
		return false;
	}
#endif
	const Table table = linked_scripts();
	inline_slots = supports_inline_slots();
	ERR_FAIL_COND_V_MSG(!FileAccess::exists(fingerprint_path()) || FileAccess::get_file_as_string(fingerprint_path()) != table.digest,
			false, "godot-llvm: fingerprint mismatch. Export the game again and keep the pack with its own template or library.");
	const HashMap<StringName, MethodOp> methods = {
		{ SNAME("size"), MethodOp::SIZE },
		{ SNAME("is_empty"), MethodOp::EMPTY },
		{ SNAME("min"), MethodOp::MIN },
		{ SNAME("max"), MethodOp::MAX },
		{ SNAME("append"), MethodOp::APPEND },
		{ SNAME("push_back"), MethodOp::APPEND },
		{ SNAME("append_array"), MethodOp::APPEND_ARRAY },
		{ SNAME("encode_s16"), MethodOp::ENCODE16 },
		{ SNAME("encode_u16"), MethodOp::ENCODE16 },
		{ SNAME("duplicate"), MethodOp::DUPLICATE },
		{ SNAME("find"), MethodOp::FIND },
		{ SNAME("keys"), MethodOp::KEYS },
		{ SNAME("get"), MethodOp::GET },
		{ SNAME("merge"), MethodOp::MERGE },
		{ SNAME("strip_edges"), MethodOp::STRIP_EDGES },
		{ SNAME("begins_with"), MethodOp::BEGINS_WITH },
		{ SNAME("trim_prefix"), MethodOp::TRIM_PREFIX },
		{ SNAME("path_join"), MethodOp::PATH_JOIN },
		{ SNAME("replace"), MethodOp::REPLACE },
		{ SNAME("call"), MethodOp::CALL },
		{ SNAME("call_deferred"), MethodOp::CALL_DEFERRED },
		{ SNAME("emit"), MethodOp::EMIT },
		{ SNAME("is_connected"), MethodOp::IS_CONNECTED },
		{ SNAME("connect"), MethodOp::CONNECT },
		{ SNAME("disconnect"), MethodOp::DISCONNECT },
		{ SNAME("bind"), MethodOp::BIND },
		{ SNAME("new"), MethodOp::NEW },
	};
	for (const char *const *name = table.names; *name; ++name) {
		names.push_back(StringName(String::utf8(*name)));
		const StringName &n = names[names.size() - 1];
		canvas_properties.push_back(n == SNAME("visible") || n == SNAME("modulate") || n == SNAME("z_index") ||
				n == SNAME("scale") || n == SNAME("rotation") || n == SNAME("position"));
		const MethodOp *op = methods.getptr(n);
		method_ops.push_back(op ? *op : MethodOp::OTHER);
	}
	autoload_indices.resize_initialized(names.size());
	bind_dynamic_methods();
	for (const Site *s = table.sites; s->kind; ++s) {
		bind_site(*s);
	}
	return GodotLLVMMetadata::activate() == OK;
}
} // namespace GodotLLVM
#endif

void initialize_godot_llvm_module(ModuleInitializationLevel level) {
	if (level != MODULE_INITIALIZATION_LEVEL_SERVERS) {
		return;
	}
	GLOBAL_DEF(GodotLLVM::SETTING_STRICT, false);
	GLOBAL_DEF(GodotLLVM::SETTING_FULL_BYTECODE, false);
	GLOBAL_DEF_RST(PropertyInfo(Variant::STRING, GodotLLVM::SETTING_VULKAN_VERSION, PROPERTY_HINT_ENUM, "1.1,1.2,1.3"), "1.3");
	GLOBAL_DEF_RST(PropertyInfo(Variant::STRING, GodotLLVM::SETTING_SPIRV_VERSION, PROPERTY_HINT_ENUM, "auto,1.3,1.4,1.5,1.6"), "auto");
#ifdef TOOLS_ENABLED
	GLOBAL_DEF(AotExportPlugin::SETTING_ENABLED, true);
	GLOBAL_DEF(AotExportPlugin::SETTING_GENERATED_DIRECTORY, "res://.godot/godot-llvm");
	EditorNode::add_init_callback(install_exporter);
#else
#ifdef GODOT_LLVM_LINKED
	startup_ok = GodotLLVM::activate();
#else
	ERR_FAIL_COND_MSG(FileAccess::exists(GodotLLVM::fingerprint_path()), "godot-llvm: this pack requires a linked template.");
	startup_ok = true;
#endif
#endif
}

void uninitialize_godot_llvm_module(ModuleInitializationLevel level) {
#ifdef GODOT_LLVM_LINKED
	if (level == MODULE_INITIALIZATION_LEVEL_SERVERS) {
		GodotLLVMMetadata::clear();
		GodotLLVM::save_profile();
		GodotLLVM::clear_call_caches();
		GodotLLVM::resolved.clear();
		GodotLLVM::builtin_methods.clear();
		GodotLLVM::autoload_indices.clear();
		GodotLLVM::names.clear();
		GodotLLVM::method_ops.clear();
		GodotLLVM::canvas_properties.clear();
#ifdef GODOT_LLVM_DYNAMIC
		GodotLLVM::clear_library();
#endif
	}
#endif
}
