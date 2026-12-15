#include "register_types.h"
#include "runtime.h"

#include "modules/gdscript/gdscript_compiler.h"

#ifdef TOOLS_ENABLED
#include "editor/export_plugin.h"
#include "editor/editor_node.h"
#include "editor/export/editor_export.h"

static void install_exporter() {
	Ref<AotExportPlugin> plugin;
	plugin.instantiate();
	EditorExport::get_singleton()->add_export_plugin(plugin);
}
#endif

#ifdef GODOT_LLVM_LINKED
#include "core/io/file_access.h"
#include "core/os/os.h"

namespace GodotLLVM {
static HashMap<String, const Entry *> index;
LocalVector<StringName> names;
LocalVector<SafeNumeric<uint32_t>> autoload_indices;
LocalVector<ArrayOp> array_ops;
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

static bool trace_bindings() {
	static const bool enabled = OS::get_singleton()->get_environment("GODOT_LLVM_TRACE_BINDINGS") == "1";
	return enabled;
}

void trace(GDScriptFunction *fn) {
	static const bool enabled = OS::get_singleton()->get_environment("GODOT_LLVM_TRACE") == "1";
	if (enabled) {
		const String prefix = trace_bindings() ? fn->get_script()->get_fully_qualified_name() + "::" : String();
		print_line("godot-llvm returned " + prefix + String(fn->get_name()));
	}
}

static void resolve(GDScriptFunction *fn, int line, int lambda_id) {
	const Entry *const *entry = index.getptr(key(fn->get_script(), fn->get_name(), line, lambda_id));
	if (!entry || fn->aot_signature() != (*entry)->signature) {
		if (trace_bindings() || OS::get_singleton()->get_environment("GODOT_LLVM_TRACE") == "1") {
			print_line("godot-llvm unbound " + key(fn->get_script(), fn->get_name(), line, lambda_id) + " " + fn->aot_signature());
		}
		return;
	}
	fn->set_native_call((*entry)->call);
	fn->set_native_body((*entry)->body);
	if (trace_bindings()) {
		print_line("godot-llvm bound " + String::utf8((*entry)->key));
	}
}

static void activate() {
	const Table table = linked_scripts();
	inline_slots = supports_inline_slots();
	if (OS::get_singleton()->get_environment("GODOT_LLVM_DISABLE") == "1") {
		return;
	}
	if (!FileAccess::exists(fingerprint_path()) || FileAccess::get_file_as_string(fingerprint_path()) != table.digest) {
		WARN_PRINT("godot-llvm fingerprint mismatch, running bytecode.");
		return;
	}
	for (const char *const *name = table.names; *name; ++name) {
		names.push_back(StringName(String::utf8(*name)));
		const StringName &n = names[names.size() - 1];
		canvas_properties.push_back(n == SNAME("visible") || n == SNAME("modulate") || n == SNAME("z_index") ||
				n == SNAME("scale") || n == SNAME("rotation") || n == SNAME("position"));
		array_ops.push_back(n == SNAME("size") ? ArrayOp::SIZE :
				n == SNAME("is_empty") ? ArrayOp::EMPTY :
				n == SNAME("min") ? ArrayOp::MIN :
				n == SNAME("max") ? ArrayOp::MAX :
				n == SNAME("append") || n == SNAME("push_back") ? ArrayOp::APPEND :
				n == SNAME("append_array") ? ArrayOp::APPEND_ARRAY :
				n == SNAME("encode_s16") || n == SNAME("encode_u16") ? ArrayOp::ENCODE16 :
				n == SNAME("duplicate") ? ArrayOp::DUPLICATE : ArrayOp::OTHER);
	}
	autoload_indices.resize_initialized(names.size());
	bind_dynamic_methods();
	for (const Site *s = table.sites; s->kind; ++s) {
		bind_site(*s);
	}
	for (const Entry *e = table.entries; e->key; ++e) {
		index.insert(String::utf8(e->key), e);
	}
	GDScriptCompiler::aot_resolver = resolve;
}
} // namespace GodotLLVM
#endif

void initialize_godot_llvm_module(ModuleInitializationLevel level) {
	if (level != MODULE_INITIALIZATION_LEVEL_SERVERS) {
		return;
	}
#ifdef TOOLS_ENABLED
	GLOBAL_DEF(AotExportPlugin::SETTING_ENABLED, true);
	GLOBAL_DEF(AotExportPlugin::SETTING_GENERATED_DIRECTORY, "res://.godot/godot-llvm");
	EditorNode::add_init_callback(install_exporter);
#elif defined(GODOT_LLVM_LINKED)
	GodotLLVM::activate();
#endif
}

void uninitialize_godot_llvm_module(ModuleInitializationLevel level) {
#ifdef GODOT_LLVM_LINKED
	if (level == MODULE_INITIALIZATION_LEVEL_SERVERS) {
		GDScriptCompiler::aot_resolver = nullptr;
		GodotLLVM::save_profile();
		GodotLLVM::index.clear();
		GodotLLVM::resolved.clear();
		GodotLLVM::builtin_methods.clear();
		GodotLLVM::autoload_indices.clear();
		GodotLLVM::names.clear();
		GodotLLVM::array_ops.clear();
		GodotLLVM::canvas_properties.clear();
	}
#endif
}
