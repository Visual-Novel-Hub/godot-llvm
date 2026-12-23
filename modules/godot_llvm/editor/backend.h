#pragma once

#include <stdint.h>

// Single-threaded, synchronous calls. begin_export owns all nested functions
// until end_export. Copy returned UTF-8 strings before the next mutation.
// -1 is fatal (sticky), 0 success, 1 VM fallback at finish_function only.
// godot_llvm_type returns a script-local descriptor ID, or zero on failure.
// Names and nested types in AotType are one-based, with zero meaning absent.
// finish_function returns symbol/reason via message. finish_script returns
// published path via message and newline-separated names via symbols.
// reject disables only the scalar specialization. vm_only also discards
// the frame body. Frame events are copied until analysis and LLVM lowering.
// emit receives fixed u32 operands (including interned names) and an
// optional address vector (argc < 0 omits the vector from the C prototype).
typedef struct AotExport AotExport;
typedef struct {
	uint32_t kind, index, type;
} AotAddress;

// A field view contains only slots touched by a single function. The target
// resolves them before entry. Never send editor pointers or byte offsets.
typedef struct {
	uint32_t base, index, script, type;
} AotField;

typedef struct {
	uint32_t kind, builtin, native_name, script, element, value;
} AotType;

typedef struct {
	int64_t key;
	uint32_t arm;
} AotCase;

#ifdef __cplusplus
extern "C" {
#endif
// Borrowed for the lifetime of the editor. Features may be empty.
const char *godot_llvm_host_cpu(void);
const char *godot_llvm_host_features(void);
int32_t godot_llvm_opt_level();
typedef enum { AOT_LTO_INVALID = -1, AOT_LTO_OFF, AOT_LTO_FULL, AOT_LTO_THIN } AotLto;
AotLto godot_llvm_lto();
int32_t godot_llvm_fast_math();
AotExport *godot_llvm_begin_export(const char *triple, const char *cpu, const char *features, uint32_t pic, uint32_t release);
int32_t godot_llvm_begin_script(AotExport *, const char *name);
int32_t godot_llvm_begin_function(AotExport *, const char *symbol, uint32_t result);
int32_t godot_llvm_fields(AotExport *, const AotField *, uint32_t count);
uint32_t godot_llvm_type(AotExport *, AotType);
int32_t godot_llvm_declaration(AotExport *, uint32_t slot, uint32_t type);
const char *godot_llvm_frame_reason(const AotExport *);
uint32_t godot_llvm_uses_frame(const AotExport *);
int32_t godot_llvm_vm_only(AotExport *, const char *reason);
int32_t godot_llvm_switch(AotExport *, uint32_t src, const AotCase *cases, uint32_t count, uint32_t arms, uint32_t fallback);
int32_t godot_llvm_control(AotExport *, const char *action, uint32_t target);
int32_t godot_llvm_emit(AotExport *, const char *helper, const uint32_t *fixed, uint32_t count, const uint32_t *args, int32_t argc);
int32_t godot_llvm_parameter(AotExport *, AotAddress);
int32_t godot_llvm_declare(AotExport *, AotAddress);
int32_t godot_llvm_pop_temporary(AotExport *);
int32_t godot_llvm_component(AotExport *, AotAddress vector, uint32_t lane, AotAddress scalar, uint32_t write);
int32_t godot_llvm_for_list(AotExport *, AotAddress);
int32_t godot_llvm_for_body(AotExport *, AotAddress);
int32_t godot_llvm_vector_constant(AotExport *, uint32_t index, uint32_t type, const float *values, uint32_t count);
int32_t godot_llvm_constant(AotExport *, uint32_t index, uint32_t type, uint64_t bits);
int32_t godot_llvm_assert(AotExport *, AotAddress test, uint32_t message, uint32_t line);
int32_t godot_llvm_assign(AotExport *, AotAddress, AotAddress);
int32_t godot_llvm_zero(AotExport *, AotAddress);
int32_t godot_llvm_boolean(AotExport *, AotAddress, uint32_t value);
int32_t godot_llvm_unary(AotExport *, AotAddress, uint32_t op, AotAddress);
int32_t godot_llvm_math(AotExport *, AotAddress dst, const char *name, uint32_t name_index, uint32_t method, const AotAddress *args, uint32_t count);
int32_t godot_llvm_binary(AotExport *, AotAddress, uint32_t op, AotAddress, AotAddress);
int32_t godot_llvm_call_self(AotExport *, AotAddress, const char *name);
int32_t godot_llvm_return_value(AotExport *, AotAddress);
int32_t godot_llvm_if_begin(AotExport *, AotAddress);
int32_t godot_llvm_else_begin(AotExport *);
int32_t godot_llvm_if_end(AotExport *);
int32_t godot_llvm_while_condition(AotExport *);
int32_t godot_llvm_while_body(AotExport *, AotAddress);
int32_t godot_llvm_while_end(AotExport *);
int32_t godot_llvm_loop_jump(AotExport *, uint32_t again);
int32_t godot_llvm_logic_begin(AotExport *, AotAddress, uint32_t is_or);
int32_t godot_llvm_logic_right(AotExport *, AotAddress);
int32_t godot_llvm_logic_end(AotExport *, AotAddress);
int32_t godot_llvm_line(AotExport *, uint32_t line);
int32_t godot_llvm_reject(AotExport *, const char *reason);
int32_t godot_llvm_finish_function(AotExport *);
int32_t godot_llvm_profile(AotExport *, const char *digest, AotLto lto);
int32_t godot_llvm_discard_script(AotExport *);
// Compiles textual IR for the export target. The caller owns the source.
int32_t godot_llvm_emit_ir(AotExport *, const char *ir, const char *path);
int32_t godot_llvm_link_project(AotExport *, const char *path);
// Group symbols are newline-separated. A step is an index into this group.
int32_t godot_llvm_tail_group(AotExport *, const char *symbols, uint32_t entry, bool guarded);
int32_t godot_llvm_tail_call(AotExport *, uint32_t step, const AotAddress *args, uint32_t count);
// script = UINT32_MAX for fixed dispatch, 0 for guarded self, otherwise
// a one-based script name. base = UINT32_MAX preserves super on fallback.
int32_t godot_llvm_direct(AotExport *, AotAddress dst, const char *symbol, uint32_t base, uint32_t method, uint32_t script, const AotAddress *args, uint32_t count);
// Calls a generated wrapper around one engine method. The kind selects the
// runtime helper for a rejected receiver, and the names are its operands.
// With slots, the wrapper has the signature of that helper.
int32_t godot_llvm_engine(AotExport *, AotAddress dst, const char *symbol, uint32_t base, uint32_t cls, uint32_t method, uint32_t kind, const AotAddress *args, uint32_t count, bool slots);
int32_t godot_llvm_finish_script(AotExport *, const char *path);
const char *godot_llvm_message(const AotExport *);
const char *godot_llvm_symbols(const AotExport *);
uint32_t godot_llvm_error_line(const AotExport *);
void godot_llvm_end_export(AotExport *);
#ifdef __cplusplus
}
#endif
