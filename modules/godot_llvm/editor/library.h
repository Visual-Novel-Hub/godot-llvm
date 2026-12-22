#pragma once

#include "compile.h"
#include "generator.h"

// Everything a linked template would compile from bindings.gen.cpp.
struct LibraryInputs {
	const Vector<Binding> &bindings;
	const NamePool &names;
	const PackedStringArray &objects;
	PackedByteArray metadata;
	int raw_size = 0;
	String digest;
};

// Empty if this editor has no LLD.
String library_linker();
bool library_supported(const String &platform, const String &arch);
Error link_library(AotExport *out, const AotTarget &target, const LibraryInputs &inputs);
