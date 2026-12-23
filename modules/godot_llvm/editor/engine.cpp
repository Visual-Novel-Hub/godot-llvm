#include "generator.h"

#include "core/object/class_db.h"

namespace {
struct EngineClass {
	const char *name, *qualified, *guard, *headers, *methods;
};
const EngineClass classes[] = {
#include "engine_methods.gen.inc"
};

struct Methods {
	const EngineClass *cls;
	HashMap<String, String> names;
};

// Maps the script names of one class to its C++ names.
const Methods *find(const StringName &name) {
	static HashMap<StringName, Methods> parsed;
	if (parsed.is_empty()) {
		for (const EngineClass &cls : classes) {
			Methods entry = { &cls, {} };
			for (const String &item : String(cls.methods).split(" ")) {
				entry.names.insert(item.get_slicec('=', 0), item.get_slicec('=', item.contains_char('=') ? 1 : 0));
			}
			parsed.insert(StringName(cls.name), entry);
		}
	}
	return parsed.getptr(name);
}
} // namespace

// The C++ compiler decides whether the registry may name the method. Private,
// overloaded and missing methods select the second overload.
String NamePool::engine_reference(const StringName &cls, const StringName &method) {
	const Methods *methods = find(cls);
	const String *cpp = methods ? methods->names.getptr(method) : nullptr;
	if (!cpp) {
		return String();
	}
	const String symbol = "godot_llvm_engine_" + String(cls) + "_" + String(method);
	if (!engine_references.has(symbol)) {
		String source;
		for (const String &header : String(methods->cls->headers).split(" ")) {
			source += "#include \"" + header + "\"\n";
		}
		source = vformat("#if %s\n%s", methods->cls->guard, source);
		source += vformat("template <class C> static auto %s_find(int) -> GodotLLVM::EngineCall<&C::%s>;\n", symbol, *cpp);
		source += vformat("template <class C> static GodotLLVM::NoEngineCall %s_find(...);\n", symbol);
		source += vformat("using %s_ref = decltype(%s_find<%s>(0));\n", symbol, symbol, methods->cls->qualified);
		source += vformat("#else\nusing %s_ref = GodotLLVM::NoEngineCall;\n#endif\n", symbol);
		engine_references.insert(symbol, source);
	}
	return symbol;
}

String NamePool::engine_wrapper(const StringName &cls, const StringName &method, const char *access, uint32_t property, const String &parameters, const String &arguments) {
	const String reference = engine_reference(cls, method);
	if (reference.is_empty()) {
		return reference;
	}
	const bool plain = access == String("METHOD");
	const String symbol = plain ? reference : vformat("%s_%s%d", reference, String(access).to_lower(), property);
	if (!engine_wrappers.has(symbol)) {
		engine_wrappers.insert(symbol, vformat("extern \"C\" int32_t %s(%s) { return %s_ref::call<GodotLLVM::EngineAccess::%s, %d>(%s); }\n",
				symbol, parameters, reference, access, property, arguments));
	}
	return symbol;
}

String NamePool::engine_helper(const MethodBind *bind, const char *helper) {
	const StringName &cls = bind->get_instance_class();
	// The runtime caches compiled patterns.
	if (!engine_calls || bind->is_vararg() || cls == SNAME("RegEx") || cls == SNAME("RegExMatch")) {
		return String();
	}
	const String reference = engine_reference(cls, bind->get_name());
	if (reference.is_empty()) {
		return reference;
	}
	const String symbol = reference + "_" + helper;
	if (!engine_wrappers.has(symbol)) {
		const String name = helper;
		String parameters, arguments;
		if (name == "bound") {
			parameters = "uint32_t dst, uint32_t base, uint32_t cls, uint32_t method, uint32_t kind, const uint32_t *args, uint32_t n";
			arguments = "dst, base, cls, method, kind, args, n";
		} else if (name == "native_static") {
			parameters = "uint32_t dst, uint32_t cls, uint32_t method, uint32_t validated, const uint32_t *args, uint32_t n";
			arguments = "dst, cls, method, validated, args, n";
		} else if (name.ends_with("_named")) {
			parameters = "uint32_t a, uint32_t b, uint32_t name";
			arguments = "a, b, name";
		} else {
			parameters = "uint32_t a, uint32_t name";
			arguments = "a, name";
		}
		engine_wrappers.insert(symbol, vformat("extern \"C\" int32_t %s(void *f, %s) { return %s_ref::%s(f, %s); }\n",
				symbol, parameters, reference, name, arguments));
	}
	return symbol;
}

const MethodBind *NamePool::engine_static(const StringName &cls, const StringName &method) {
	const MethodBind *bind = engine_calls ? ClassDB::get_method(cls, method) : nullptr;
	return bind && bind->is_static() ? bind : nullptr;
}

const MethodBind *NamePool::engine_accessor(const StringName &cls, const StringName &property, bool write) {
	const String key = String(cls) + "|" + String(property) + (write ? "=" : "");
	if (const MethodBind *const *known = engine_accessors.getptr(key)) {
		return *known;
	}
	const MethodBind *&bind = engine_accessors.insert(key, nullptr)->value;
	bool valid = false;
	if (!ClassDB::class_exists(cls) || ClassDB::get_api_type(cls) != ClassDB::API_CORE ||
			ClassDB::get_property_index(cls, property, &valid) != -1 || !valid) {
		return nullptr;
	}
	const StringName accessor = write ? ClassDB::get_property_setter(cls, property) : ClassDB::get_property_getter(cls, property);
	if (!accessor) {
		return nullptr;
	}
	LocalVector<StringName> derived;
	ClassDB::get_inheriters_from_class(cls, derived);
	for (const StringName &name : derived) {
		if (ClassDB::has_property(name, property, true) || ClassDB::has_method(name, accessor, true)) {
			return nullptr;
		}
	}
	bind = ClassDB::get_method(cls, accessor);
	return bind;
}

String NamePool::engine_source() const {
	String source;
	for (const KeyValue<String, String> &item : engine_references) {
		source += item.value;
	}
	for (const KeyValue<String, String> &item : engine_wrappers) {
		source += item.value;
	}
	return source;
}
