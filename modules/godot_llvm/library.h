#pragma once

#include <stdint.h>

// Layout shared by the exporter, which emits it as LLVM IR, and the templates,
// which load it. The library imports nothing from the system or the engine:
// it lists the runtime functions by name and calls them through a table that
// the template fills. One linker without any SDK can build it for each target.
namespace GodotLLVM {

// Change this with the structures below or the meaning of a runtime function.
#define GODOT_LLVM_LIBRARY_ABI "godot-llvm/17-library1"
// Installed next to the templates that can load a game library.
#define GODOT_LLVM_LIBRARY_MARKER "godot_llvm.txt"

enum class Lane : uint8_t {
	// Zero terminates the signature.
	END, VOID, TRUTH, INT64, DOUBLE, UINT8, UINT16, UINT32, INT8, INT16, INT32, TAG, VARIANT,
	// Passed by address. The Variant type follows as an offset.
	MATH,
};

enum LibraryFlags : uint32_t {
	ENTRY_RECEIVER = 1,
	ENTRY_CHECKED = 2,
	ENTRY_EXACT_SELF = 4,
	ENTRY_RECURSIVE = 8,
};

constexpr int LIBRARY_MAX_ARGUMENTS = 128;
constexpr int LIBRARY_MAX_FIELDS = 64; // Matches the generator.

struct LibraryEntry {
	// Loads each argument from its address and stores the result.
	void (*call)(void **fields, const void *const *args, void *result);
	int32_t (*frame)(void *, uint32_t, void *, void *, int *);
	const uint8_t *signature; // Result, then parameters.
	const struct Field *fields;
	uint32_t field_count, flags;
};

struct Library {
	const char *abi, *digest;
	const LibraryEntry *entries;
	const char *const *names;
	const struct Site *sites;
	const uint8_t *metadata;
	const char *const *imports;
	void **runtime;
	uint32_t compressed_size, raw_size, entry_count, full_bytecode;
};

struct RuntimeSymbol {
	const char *name;
	void *address;
};

// Null-terminated. Defined only in templates that load game libraries.
extern const RuntimeSymbol runtime_symbols[];
} // namespace GodotLLVM

// LLVM lowers intrinsics to these C library functions.
#define GODOT_LLVM_MATH_UNARY(F) \
	F(sin) F(cos) F(tan) F(asin) F(acos) F(atan) F(sinh) F(cosh) F(tanh) F(asinh) F(acosh) F(atanh) \
	F(exp) F(exp2) F(expm1) F(log) F(log2) F(log10) F(log1p) F(sqrt) F(cbrt) F(fabs) \
	F(floor) F(ceil) F(trunc) F(round) F(rint) F(nearbyint)
#define GODOT_LLVM_MATH_BINARY(F) \
	F(atan2) F(pow) F(fmod) F(hypot) F(fmin) F(fmax) F(copysign)

// Compiler support functions differ by target. The first argument is the C name.
#define GODOT_LLVM_SUPPORT_APPLE(F) F(bcmp) F(bzero) F(__sincos_stret) F(__sincosf_stret)
#define GODOT_LLVM_SUPPORT_LINUX(F) F(bcmp) F(sincos) F(sincosf)
#define GODOT_LLVM_SUPPORT_WINDOWS(F) F(__chkstk)
#define GODOT_LLVM_SUPPORT_X86_32(F) F(__divdi3) F(__moddi3) F(__udivdi3) F(__umoddi3)
#define GODOT_LLVM_SUPPORT_ARM32(F) \
	F(__aeabi_idiv) F(__aeabi_uidiv) F(__aeabi_idivmod) F(__aeabi_uidivmod) F(__aeabi_ldivmod) F(__aeabi_uldivmod) \
	F(__aeabi_f2lz) F(__aeabi_f2ulz) F(__aeabi_d2ulz) F(__aeabi_d2lz) F(__aeabi_l2d) F(__aeabi_ul2d) F(__aeabi_l2f) \
	F(__aeabi_ul2f) F(__aeabi_memcpy) F(__aeabi_memcpy4) F(__aeabi_memcpy8) F(__aeabi_memmove) F(__aeabi_memmove4) \
	F(__aeabi_memmove8) F(__aeabi_memset) F(__aeabi_memset4) F(__aeabi_memset8) F(__aeabi_memclr) F(__aeabi_memclr4) \
	F(__aeabi_memclr8)
