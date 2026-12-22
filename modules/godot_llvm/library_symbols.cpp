#ifdef GODOT_LLVM_DYNAMIC
// Only addresses matter here. Keep this file apart from runtime.h, which
// declares some of these functions with their real types.
#include "library.h"

#include <math.h>
#include <string.h>

extern "C" {
#define GODOT_LLVM_RUNTIME(name) void name();
#include "runtime.gen.inc"
#undef GODOT_LLVM_RUNTIME

#define DECLARE(name) void name();
// Apple declares its functions in math.h.
#if defined(_WIN32)
GODOT_LLVM_SUPPORT_WINDOWS(DECLARE)
#endif
#if !defined(_WIN32) && defined(__i386__)
GODOT_LLVM_SUPPORT_X86_32(DECLARE)
#elif defined(__arm__)
GODOT_LLVM_SUPPORT_ARM32(DECLARE)
#endif
#undef DECLARE
}

#if defined(__APPLE__) || defined(__linux__)
#include <strings.h>
#endif

namespace GodotLLVM {
template <class T>
static void *address(T *function) {
	return reinterpret_cast<void *>(function);
}

const RuntimeSymbol runtime_symbols[] = {
#define GODOT_LLVM_RUNTIME(name) { #name, address(&name) },
#include "runtime.gen.inc"
#undef GODOT_LLVM_RUNTIME
#define UNARY(name) { #name, address(static_cast<double (*)(double)>(&name)) }, { #name "f", address(&name##f) },
	GODOT_LLVM_MATH_UNARY(UNARY)
#undef UNARY
#define BINARY(name) { #name, address(static_cast<double (*)(double, double)>(&name)) }, { #name "f", address(&name##f) },
	GODOT_LLVM_MATH_BINARY(BINARY)
#undef BINARY
	{ "fma", address(static_cast<double (*)(double, double, double)>(&fma)) },
	{ "fmaf", address(&fmaf) },
	{ "memcpy", address(static_cast<void *(*)(void *, const void *, size_t)>(&memcpy)) },
	{ "memmove", address(static_cast<void *(*)(void *, const void *, size_t)>(&memmove)) },
	{ "memset", address(static_cast<void *(*)(void *, int, size_t)>(&memset)) },
	{ "memcmp", address(static_cast<int (*)(const void *, const void *, size_t)>(&memcmp)) },
	// A weaker memcmp. Android has it only as a macro.
	{ "bcmp", address(static_cast<int (*)(const void *, const void *, size_t)>(&memcmp)) },
	{ "strlen", address(static_cast<size_t (*)(const char *)>(&strlen)) },
#define SUPPORT(name) { #name, address(&name) },
#if defined(__APPLE__)
	GODOT_LLVM_SUPPORT_APPLE(SUPPORT)
#elif defined(_WIN32)
	GODOT_LLVM_SUPPORT_WINDOWS(SUPPORT)
#elif defined(__linux__)
	GODOT_LLVM_SUPPORT_LINUX(SUPPORT)
#endif
#if !defined(_WIN32) && defined(__i386__)
	GODOT_LLVM_SUPPORT_X86_32(SUPPORT)
#elif defined(__arm__)
	GODOT_LLVM_SUPPORT_ARM32(SUPPORT)
#endif
#undef SUPPORT
	{ nullptr, nullptr },
};
} // namespace GodotLLVM
#endif
