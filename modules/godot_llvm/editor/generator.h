#pragma once

#include "backend.h"
#include "modules/gdscript/gdscript.h"

struct Binding {
	GDScriptFunction *function = nullptr;
	int lambda_id = 0;
	String key, symbol, signature, qualified;
	PackedStringArray parameters;
	String result;
	bool frame = false;
	bool receiver = false;
	bool checked = false;
	bool guarded = false;
	bool vector_result = false;
	Vector<AotField> fields;
};

// Shared by all objects emitted for one linked project.
struct NamePool {
	String vm_only;
	bool report_types = false;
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

	Error run(GDScript *script, bool debug);
};
