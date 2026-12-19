#pragma once

#include "modules/gdscript/gdscript.h"

// The linked archive holds class declarations, frames and optional VM bodies.
// The archive is generated alongside the native entry array and linked into the
// same executable. No data from a pack is interpreted as a frame layout.
class GodotLLVMMetadata {
	// Positions in the two variable-content records shared by the exporter
	// and loader. Keep this order in sync with describe() and function().
	enum ClassSlot {
		CLASS_LOCAL, CLASS_GLOBAL, CLASS_QUALIFIED, CLASS_NATIVE, CLASS_TOOL,
		CLASS_ABSTRACT, CLASS_ICON, CLASS_CHILDREN, CLASS_BASE, CLASS_DECLARED,
		CLASS_FIELDS, CLASS_STATICS, CLASS_CONSTANTS, CLASS_SIGNALS, CLASS_RPC,
		CLASS_FUNCTIONS, CLASS_SIZE
	};
	enum FunctionSlot {
		FN_ENTRY, FN_LAMBDA_ID, FN_NAME, FN_LINE, FN_STATIC, FN_DEFAULT_COUNT,
		FN_VARARG, FN_STACK, FN_TEMPORARIES, FN_RETURN, FN_ARGUMENTS, FN_METHOD,
		FN_RPC, FN_CONSTANTS, FN_SLOTS, FN_LAMBDAS, FN_LOCALS, FN_NAMED, FN_BYTECODE, FN_SIZE
	};

#ifdef TOOLS_ENABLED
	Dictionary records;
	HashSet<String> referenced_scripts;
	HashMap<GDScriptFunction *, Pair<int, int>> entries;
	HashMap<GDScriptFunction *, Dictionary> bytecode;
	HashMap<int, StringName> global_names;
	int vm_count = 0;
	bool debug = false;
	String error;

	Variant constant(const Variant &value);
	Array type(const GDScriptDataType &value);
	Dictionary method(const MethodInfo &info);
	Array function(GDScriptFunction *fn);
	Array members(const HashMap<StringName, GDScript::MemberInfo> &fields);
	Array describe(GDScript *script);

public:
	void capture(GDScriptFunction *fn, Dictionary &links, const Vector<int> &globals);
	void bind(GDScriptFunction *fn, int index, int lambda_id);
	Error add(GDScript *script, bool p_debug);
	Error emit(String &source, int count) const;
#elif defined(GODOT_LLVM_LINKED)
	GDScript *root = nullptr;
	Error error = OK;

	Variant constant(const Variant &value);
	GDScriptDataType type(const Array &data);
	MethodInfo method(const Dictionary &data);
#ifndef GODOT_LLVM_STRICT
	Error restore(GDScriptFunction *fn, const Dictionary &data);
#endif
	GDScriptFunction *function(GDScript *script, const Array &data);
	void members(GDScript *script, const Array &fields, bool shared);
	void declare(GDScript *script, const Array &data);
	static void bind_dispatch(GDScript *script);
	void populate(GDScript *script, const Array &data);

public:
	static Error activate();
	static void clear();
	static Error load(GDScript *script);
	// Recursive frame steps use the same validated metadata as VM entry.
	static GDScriptFunction::NativeBody body(GDScriptFunction *fn) { return fn->native_body; }
	static bool accepts(GDScriptFunction *fn, int index, const Variant &arg) {
		const auto &type = fn->argument_types[index];
		return !type.has_type() || type.is_type(arg, false);
	}
	static void init_temporaries(GDScriptFunction *fn, Variant *stack);
#endif
};
