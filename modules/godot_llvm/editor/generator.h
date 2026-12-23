#pragma once

#include "backend.h"
#include "modules/gdscript/gdscript.h"

struct Binding {
	GDScriptFunction *function = nullptr;
	int lambda_id = 0;
	String key, symbol, signature, qualified, abi;
	struct Dependency {
		String key;
		bool needs_receiver = false;
		bool tail = false;
		bool reduction = false;
	};
	Vector<Dependency> dependencies;
	Vector<Dependency> frame_calls;
	bool resumable = false;
	bool recursive_frame = false;
	PackedStringArray tail_group;
	int tail_index = -1;
	bool tail_guard = false;
	PackedStringArray parameters;
	String result;
	bool frame = false;
	bool receiver = false;
	bool checked = false;
	bool guarded = false;
	bool vector_result = false;
	bool direct_types = false;
	Vector<AotField> fields;

	bool direct_candidate() const {
		return direct_types && !qualified.is_empty() && !frame && !receiver && !guarded && !checked && fields.is_empty();
	}
};

struct ClassIndex {
	bool strict = false;
	HashMap<String, String> parents;
	HashSet<String> methods, overridden;

	// Snapshot the linked classes before reload clears their method tables.
	void add(GDScript *script) {
		const String owner = script->get_fully_qualified_name();
		if (script->get_base().is_valid()) {
			parents.insert(owner, script->get_base()->get_fully_qualified_name());
		}
		for (const auto &method : script->get_member_functions()) {
			const String suffix = "::" + String(method.key);
			methods.insert(owner + suffix);
			if (strict) {
				for (Ref<GDScript> base = script->get_base(); base.is_valid(); base = base->get_base()) {
					overridden.insert(base->get_fully_qualified_name() + suffix);
				}
			}
		}
		for (const auto &child : script->get_subclasses()) {
			add(child.value.ptr());
		}
	}

	String resolve(String owner, const StringName &method, bool super) const {
		const String suffix = "::" + String(method);
		while (super || !methods.has(owner + suffix)) {
			const String *base = parents.getptr(owner);
			if (!base) {
				return {};
			}
			owner = *base;
			super = false;
		}
		return owner + suffix;
	}
};

// Shared by all objects emitted for one linked project.
struct NamePool {
	String vm_only;
	bool report_types = false;
	ClassIndex classes;
	// Compiler-only identities shared between discovery and lowering.
	HashMap<String, uint32_t> inference_ids;
	HashSet<uint32_t> described_classes;
	uint32_t inference_id(const String &key) {
		if (const uint32_t *id = inference_ids.getptr(key)) {
			return *id;
		}
		const uint32_t id = inference_ids.size() + 1;
		inference_ids.insert(key, id);
		return id;
	}

	// Experimental. C++ wrappers for the engine methods that scripts call.
	// Only linked templates can compile them. See engine.cpp.
	bool engine_calls = false;
	String engine_wrapper(const StringName &cls, const StringName &method, const char *access, uint32_t property, const String &parameters, const String &arguments);
	// Replaces a runtime helper, which gets its operands in slots.
	String engine_helper(const MethodBind *bind, const char *helper);
	const MethodBind *engine_static(const StringName &cls, const StringName &method);
	const MethodBind *engine_accessor(const StringName &cls, const StringName &property, bool write);
	String engine_source() const;

private:
	String engine_reference(const StringName &cls, const StringName &method);
	HashMap<String, String> engine_wrappers;
	HashMap<String, String> engine_references;
	HashMap<String, const MethodBind *> engine_accessors;

public:

	HashMap<String, int> frame_groups;
	HashMap<String, Vector<AotField>> layouts;
	HashMap<StringName, uint32_t> ids;
	PackedStringArray values;
	// Stable indices only. The target resolves the pointers at startup.
	HashMap<uint64_t, uint32_t> lookup;
	PackedStringArray sites;

	uint32_t validated(int kind, Variant::Type type, const StringName &name) {
		const uint32_t index = intern(name);
		const uint64_t key = (uint64_t(kind) << 40) | (uint64_t(type) << 32) | index;
		if (const uint32_t *found = lookup.getptr(key)) {
			return *found;
		}
		const uint32_t site = uint32_t(sites.size()) | 0x80000000u;
		sites.push_back(vformat("{%d, %d, %d}", kind, int(type), index));
		lookup.insert(key, site);
		return site;
	}


	uint32_t intern(const StringName &name) {
		if (const uint32_t *index = ids.getptr(name)) {
			return *index;
		}
		const uint32_t index = values.size();
		values.push_back(name);
		ids.insert(name, index);
		return index;
	}
};

struct ScriptExport {
	NamePool &names;
	AotExport *out;
	String path, prefix;
	int next = 0;
	Vector<Binding> bindings;
	const HashMap<String, Binding> *targets = nullptr;
	String fallback;
	class GodotLLVMMetadata *metadata = nullptr;
	bool full_bytecode = false;
	bool direct_fields = false;
	int probe_calls = 0;

	Error run(GDScript *script, bool debug);
};
