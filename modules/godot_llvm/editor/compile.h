#pragma once
#include "core/string/ustring.h"

struct AotTarget {
	String directory, platform, arch, triple, cpu, features;
	bool debug;
};

Error compile_project(const AotTarget &target, String &digest);
