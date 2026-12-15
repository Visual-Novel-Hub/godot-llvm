#pragma once
#include "core/string/ustring.h"
#include "core/templates/hash_set.h"

struct AotTarget {
	const HashSet<String> &selection;
	String directory, platform, arch, triple, cpu, features;
	bool debug, strict, full_bytecode, native;
};

Error compile_project(const AotTarget &target, String &digest);
