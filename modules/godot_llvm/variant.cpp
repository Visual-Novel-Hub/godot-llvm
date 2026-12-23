#ifdef GODOT_LLVM_LINKED
#include "runtime.h"
#include "metadata.h"

#include "core/debugger/engine_debugger.h"
#include "core/object/class_db.h"
#include "core/io/file_access.h"
#include "core/io/image.h"
#include "core/io/marshalls.h"
#include "core/input/input.h"
#include "core/object/message_queue.h"
#include "core/os/mutex.h"
#include "core/os/os.h"
#include "core/string/regex.h"
#include "core/variant/container_type_validate.h"
#include "core/variant/variant_internal.h"
#include "core/variant/variant_parser.h"
#include "core/variant/variant_utility.h"
#include "modules/gdscript/gdscript_lambda_callable.h"
#include "modules/gdscript/gdscript_helper.h"
#include "modules/gdscript/gdscript_utility_functions.h"
#include "scene/resources/material.h"
#include "scene/resources/font.h"
#include "scene/gui/control.h"
#include "scene/gui/label.h"
#ifndef _3D_DISABLED
#include "scene/3d/camera_3d.h"
#ifndef PHYSICS_3D_DISABLED
#include "scene/3d/physics/character_body_3d.h"
#endif
#endif

namespace GodotLLVM {
using Frame = GDScriptFunction::NativeFrame;
using Id = uint32_t;

static int32_t fail(Frame *f, const String &reason) {
	f->error = reason;
	return -1;
}

// A nested call can free the owner or replace its script instance.
static Object *owner_of(Frame *f) {
	Object *owner = f->stack[GDScriptFunction::ADDR_STACK_SELF].get_validated_object();
	return owner && f->instance && owner->get_script_instance() == f->instance &&
			f->instance->aot_owns_members(f->member_epoch, f->members) ? owner : nullptr;
}

static bool refresh_members(Frame *f, uint64_t epoch) {
	if (!owner_of(f)) {
		return false;
	}
	f->member_epoch = epoch;
	return true;
}

Variant &invalid_slot(Frame *f) {
	f->error = "Invalid native frame address.";
	return f->result;
}

_NO_INLINE_ Variant &indirect_slot(Frame *f, Id mode, int i) {
	switch (mode) {
		case 1: return f->stack[GDScriptFunction::ADDR_STACK_CLASS];
		case 2: {
			const uint64_t epoch = GDScriptFunction::aot_member_epoch.get();
			if (i < f->member_count && (likely(f->member_epoch == epoch) || refresh_members(f, epoch))) {
				return f->members[i];
			}
		} break;
		case 7: return f->stack[GDScriptFunction::ADDR_STACK_NIL];
	}
	return invalid_slot(f);
}

// Only instrumented objects call these counters. Protect training runs
// that execute scripts on worker threads as well as the main thread.
static Mutex profile_lock;
static HashMap<uint64_t, uint32_t> samples;
static void record_sample(Id site, Id value) {
	MutexLock lock(profile_lock);
	uint32_t &count = samples[(uint64_t(site) << 32) | value];
	if (count < UINT32_MAX) {
		++count;
	}
}
extern "C" void godot_llvm_profile_branch(Id site, Id value) {
	record_sample(site, value != 0);
}
extern "C" int32_t godot_llvm_rt_pair(Frame *f, Id left, Id right) {
	return (Id(slot(f, left).get_type()) << 8) | Id(slot(f, right).get_type());
}
extern "C" int32_t godot_llvm_rt_profile_tags(Frame *f, Id site, Id left, Id right) {
	record_sample(site, godot_llvm_rt_pair(f, left, right));
	return 0;
}

// Keep in sync with Miss in native.rs. Only instrumented release objects
// call the profiling entry point. Never retain a frame or script pointer.
static const char *const binary_reasons[] = {
	"unsupported_pair", "result_type", "destination", "isolated_dynamic",
	"temporary_guard", "operand_guard", "field_guard", "packed_guard",
	"lookup_guard", "arithmetic_guard", "null_guard", "receiver_guard",
	"output_guard", "return_guard", "string_guard",
};
struct BinarySample {
	String path, method;
	int line = 0;
	uint64_t count = 0;
};
static HashMap<uint64_t, BinarySample> binary_samples;

static void save_binary_profile() {
	const String path = OS::get_singleton()->get_environment("GODOT_LLVM_BINARY_OUT");
	if (path.is_empty()) {
		return;
	}
	Ref<FileAccess> file = FileAccess::open(path, FileAccess::WRITE);
	ERR_FAIL_COND_MSG(file.is_null(), "Cannot write binary profile " + path);
	file->store_line("site\tpath\tmethod\tline\toperator\tleft\tright\treason\tcount");
	for (const auto &row : binary_samples) {
		const BinarySample &s = row.value;
		const Id reason = (row.key >> 24) & 255;
		const auto op = Variant::Operator((row.key >> 16) & 255);
		const auto left = Variant::Type((row.key >> 8) & 255);
		const auto right = Variant::Type(row.key & 255);
		file->store_csv_line({ itos(row.key >> 32), s.path, s.method, itos(s.line), Variant::get_operator_name(op),
				Variant::get_type_name(left), Variant::get_type_name(right), binary_reasons[reason], uitos(s.count) }, "\t");
	}
	file->flush();
	ERR_FAIL_COND_MSG(file->get_error() != OK, "Incomplete binary profile " + path);
}

void save_profile() {
	MutexLock lock(profile_lock);
	if (!binary_samples.is_empty()) {
		save_binary_profile();
		binary_samples.clear();
	}
	if (samples.is_empty()) {
		return;
	}
	const String path = OS::get_singleton()->get_environment("GODOT_LLVM_PROFILE_OUT");
	if (!path.is_empty()) {
		Ref<FileAccess> file = FileAccess::open(path, FileAccess::WRITE);
		ERR_FAIL_COND_MSG(file.is_null(), "Cannot write AOT profile " + path);
		file->store_line(String::utf8(linked_scripts().digest));
		for (const auto &row : samples) {
			file->store_line(itos(row.key >> 32) + " " + itos(uint32_t(row.key)) + " " + itos(row.value));
		}
		file->flush();
		ERR_FAIL_COND_MSG(file->get_error() != OK, "Incomplete AOT profile " + path);
	}
	samples.clear();
}

static int32_t store(Frame *f, Id dst, const Variant &value) {
	if (dst >> 28 != 7) {
		slot(f, dst) = value;
	}
	return f->error.is_empty() ? 0 : -1;
}

// Only for fresh results. Move the owned reference into the frame without
// incrementing and immediately decrementing its reference count.
static int32_t store_owned(Frame *f, Id dst, Variant value) {
	if (dst >> 28 != 7) {
		slot(f, dst) = std::move(value);
	}
	return f->error.is_empty() ? 0 : -1;
}

static int32_t convert(Frame *f, Variant &dst, const Variant &src, Id type) {
	if (type == Variant::NIL || type == uint32_t(src.get_type())) {
		dst = src;
	} else {
		Callable::CallError err;
		const Variant *arg = &src;
		Variant converted;
		Variant::construct(Variant::Type(type), converted, &arg, 1, err);
		if (err.error != Callable::CallError::CALL_OK) {
			return fail(f, "Cannot convert value to " + Variant::get_type_name(Variant::Type(type)));
		}
		dst = converted;
	}
	return f->error.is_empty() ? 0 : -1;
}

extern "C" int64_t godot_llvm_float_to_int(double value) {
	const Variant source(value);
	const Variant *arg = &source;
	Variant result;
	Callable::CallError err;
	Variant::construct(Variant::INT, result, &arg, 1, err);
	return result;
}

extern "C" int64_t godot_llvm_rt_match_int(Frame *f, Id src, int64_t miss) {
	const Variant &v = slot(f, src);
	return v.get_type() == Variant::INT ? *VariantInternal::get_int(&v) : miss;
}

extern "C" int32_t godot_llvm_rt_line(Frame *f, Id line) {
	f->line = line;
	return 0;
}
extern "C" int32_t godot_llvm_rt_breakpoint(Frame *f) {
#ifdef DEBUG_ENABLED
	if (EngineDebugger::is_active()) {
		GDScriptLanguage::get_singleton()->debug_break("Breakpoint Statement", true);
	}
#endif
	return 0;
}

extern "C" int32_t godot_llvm_rt_assert_failed(Frame *f, Id message) {
	const Variant &value = slot(f, message);
	const String text = value.get_type() == Variant::NIL ? String() : value.stringify();
	return fail(f, text.is_empty() ? String("Assertion failed.") : "Assertion failed: " + text);
}

extern "C" void godot_llvm_scalar_assert_failed(Id message, Id line) {
	Frame *f = Receiver::top->frame;
	f->line = line;
	godot_llvm_rt_assert_failed(f, message);
}

extern "C" int32_t godot_llvm_rt_assign(Frame *f, Id dst, Id src, Id type) {
	const Variant &v = slot(f, src);
#ifdef DEBUG_ENABLED
	// A constructor may accept values that GDScript cannot assign implicitly.
	if (type && !Variant::can_convert_strict(v.get_type(), Variant::Type(type))) {
		return fail(f, "Trying to assign value of type '" + Variant::get_type_name(v.get_type()) +
				"' to a variable of type '" + Variant::get_type_name(Variant::Type(type)) + "'.");
	}
#endif
	return convert(f, slot(f, dst), v, type);
}
extern "C" int32_t godot_llvm_rt_result(Frame *f, Id src, Id conversion) {
	const GDScriptDataType &expected = f->function->aot_result_type();
	const Variant &value = slot(f, src);
	if (expected.kind == GDScriptDataType::BUILTIN && expected.builtin_type == Variant::NIL) {
		f->result = Variant();
		return 0;
	}
	if (expected.has_type() && !expected.is_type(value, false)) {
		if (!expected.is_type(value, true)) {
			return fail(f, "Invalid type returned from native function.");
		}
		conversion = true;
	}
	return convert(f, f->result, value, conversion ? expected.builtin_type : 0);
}
extern "C" int32_t godot_llvm_rt_truth(Frame *f, Id src) {
	return slot(f, src).booleanize();
}
extern "C" int32_t godot_llvm_rt_shared(Frame *f, Id src) {
	return slot(f, src).is_shared();
}
extern "C" int32_t godot_llvm_rt_missing(Frame *f, Id remaining) {
	return f->missing >= int(remaining);
}
// Copy before touching dst: compound assignments can alias either operand.
// Only trivial, inline Variant payloads may use this path.
template <class T>
static _FORCE_INLINE_ int32_t store_inline(Frame *f, Id dst, T value) {
	static_assert(VariantInternalAccessor<T>::is_local && std::is_trivially_destructible_v<T>);
	if (dst >> 28 != 7) {
		Variant &target = slot(f, dst);
		if (target.get_type() != GetTypeInfo<T>::VARIANT_TYPE) {
			VariantInternal::initialize(&target, GetTypeInfo<T>::VARIANT_TYPE);
		}
		VariantInternalAccessor<T>::set(&target, value);
	}
	return f->error.is_empty() ? 0 : -1;
}

extern "C" int32_t godot_llvm_rt_typeof(Frame *f, Id dst, Id src) {
	return store_inline(f, dst, int64_t(slot(f, src).get_type()));
}

// var_to_str uses multiline strings. Only quotes and backslashes are
// escaped. Append runs of already valid UTF-32 directly to the result.
static void append_quoted(String &out, const String &text) {
	out += '"';
	int start = 0;
	for (int i = 0; i < text.length(); ++i) {
		if (text[i] == '"' || text[i] == '\\') {
			out.append_utf32_unchecked(Span(text.ptr() + start, i - start));
			out += '\\';
			start = i;
		}
	}
	if (start < text.length()) {
		out.append_utf32_unchecked(Span(text.ptr() + start, text.length() - start));
	}
	out += '"';
}

static Error append_token(void *data, const String &token) {
	*static_cast<String *>(data) += token;
	return OK;
}

static void append_variant(String &out, const Variant &value, int depth) {
	if (value.get_type() == Variant::STRING) {
		append_quoted(out, *VariantInternal::get_string(&value));
		return;
	}
	if (depth <= MAX_RECURSION && value.get_type() == Variant::DICTIONARY) {
		Dictionary dict = value;
		if (!dict.is_typed()) {
			LocalVector<Variant> keys = dict.get_key_list();
			keys.sort_custom<StringLikeVariantOrder>();
			out += "{";
			for (uint32_t i = 0; i < keys.size(); ++i) {
				out += i ? ",\n" : "\n";
				append_variant(out, keys[i], depth + 1);
				out += ": ";
				append_variant(out, dict[keys[i]], depth + 1);
			}
			out += keys.is_empty() ? "}" : "\n}";
			return;
		}
	}
	if (depth <= MAX_RECURSION && value.get_type() == Variant::ARRAY) {
		const Array array = value;
		if (!array.is_typed()) {
			out += "[";
			for (int i = 0; i < array.size(); ++i) {
				if (i) {
					out += ", ";
				}
				append_variant(out, array[i], depth + 1);
			}
			out += "]";
			return;
		}
	}
	// Preserve Godot's typed containers, numeric formatting, resources and
	// recursion limit, including when nested in a specialized container.
	VariantWriter::write(value, append_token, &out, nullptr, nullptr, false, depth);
}

extern "C" int32_t godot_llvm_rt_var_to_str(Frame *f, Id dst, Id src) {
	String result;
	append_variant(result, slot(f, src), 0);
	return store(f, dst, result);
}

extern "C" int32_t godot_llvm_rt_boolean(Frame *f, Id dst, Id value) {
	return store_inline(f, dst, bool(value));
}
extern "C" int32_t godot_llvm_rt_to_bool(Frame *f, Id dst, Id src) {
	return store_inline(f, dst, slot(f, src).booleanize());
}
extern "C" int32_t godot_llvm_rt_reset(Frame *f, Id dst, Id type) {
	if (type == Variant::NIL || type == Variant::OBJECT) {
		if (dst >> 28 != 7) {
			VariantInternal::initialize(&slot(f, dst), Variant::NIL);
		}
		return f->error.is_empty() ? 0 : -1;
	}
	Variant value;
	Callable::CallError err;
	Variant::construct(Variant::Type(type), value, nullptr, 0, err);
	return err.error == Callable::CallError::CALL_OK ? store(f, dst, value) : fail(f, "Invalid default constructor.");
}

// A single signed decimal conversion can be formatted without constructing
// an argument Array or allocating intermediate Strings. Keep other formats
// (including errors, multiple values, precision and flags) on Godot's path.
static bool format_decimal(const String &format, int64_t value, Variant &out) {
	char32_t buffer[128];
	const int length = format.length();
	if (length > 64) {
		return false;
	}
	const char32_t *s = format.get_data();
	int count = 0;
	bool used = false;
	for (int pos = 0; pos < length; ++pos) {
		if (!s[pos]) {
			return false;
		}
		if (s[pos] != '%' || s[++pos] == '%') {
			buffer[count++] = s[pos];
			continue;
		}
		const bool zeros = s[pos] == '0';
		int width = 0;
		while (s[pos] >= '0' && s[pos] <= '9') {
			width = width * 10 + int(s[pos++] - '0');
			if (width > 64) {
				return false;
			}
		}
		if (s[pos] != 'd' || used) {
			return false;
		}
		used = true;
		uint64_t magnitude = value < 0 ? 0 - uint64_t(value) : uint64_t(value);
		char32_t digits[20];
		int size = 0;
		do {
			digits[size++] = '0' + magnitude % 10;
			magnitude /= 10;
		} while (magnitude);
		if (value < 0 && zeros) {
			buffer[count++] = '-';
		}
		for (int i = size + (value < 0); i < width; ++i) {
			buffer[count++] = zeros ? '0' : ' ';
		}
		if (value < 0 && !zeros) {
			buffer[count++] = '-';
		}
		while (size) {
			buffer[count++] = digits[--size];
		}
	}
	if (used) {
		out = String::utf32(Span(buffer, count));
	}
	return used;
}

static int32_t evaluate_generic(Frame *f, Id dst, Variant::Operator op, const Variant &lhs, const Variant &rhs) {
	bool valid = false;
	Variant value;
	if (op == Variant::OP_MODULE && lhs.get_type() == Variant::STRING && rhs.get_type() == Variant::INT &&
			format_decimal(*VariantInternal::get_string(&lhs), *VariantInternal::get_int(&rhs), value)) {
		return store(f, dst, value);
	}
	Variant::evaluate(op, lhs, rhs, value, valid);
	return valid ? store(f, dst, value) : fail(f, "Invalid operands for " + Variant::get_operator_name(op));
}

static _FORCE_INLINE_ bool numeric(const Variant &v) {
	return v.get_type() == Variant::FLOAT || v.get_type() == Variant::INT;
}

static _FORCE_INLINE_ double number(const Variant &v) {
	return v.get_type() == Variant::FLOAT ? *VariantInternal::get_float(&v) : double(*VariantInternal::get_int(&v));
}

template <class T>
static _FORCE_INLINE_ int32_t vector_op(Frame *f, Id dst, Variant::Operator op, const Variant &lhs, const Variant &rhs) {
	const T &a = VariantInternalAccessor<T>::get(&lhs);
	if (lhs.get_type() == rhs.get_type()) {
		const T &b = VariantInternalAccessor<T>::get(&rhs);
		switch (op) {
			case Variant::OP_ADD: return store_inline(f, dst, a + b);
			case Variant::OP_SUBTRACT: return store_inline(f, dst, a - b);
			case Variant::OP_MULTIPLY: return store_inline(f, dst, a * b);
			default: break;
		}
	} else if (op == Variant::OP_MULTIPLY && numeric(rhs)) {
		const real_t scale = rhs.get_type() == Variant::INT ? real_t(*VariantInternal::get_int(&rhs)) : real_t(*VariantInternal::get_float(&rhs));
		return store_inline(f, dst, a * scale);
	}
	return evaluate_generic(f, dst, op, lhs, rhs);
}

static int32_t evaluate(Frame *f, Id dst, Variant::Operator op, const Variant &lhs, const Variant &rhs) {
	if (lhs.get_type() == Variant::INT && rhs.get_type() == Variant::INT) {
		const int64_t a = *VariantInternal::get_int(&lhs), b = *VariantInternal::get_int(&rhs);
		switch (op) {
			case Variant::OP_DIVIDE:
				return b ? store_inline(f, dst, Math::division_no_overflow(a, b)) : fail(f, "Division by zero error");
			case Variant::OP_MODULE:
				return b ? store_inline(f, dst, Math::modulo_no_overflow(a, b)) : fail(f, "Modulo by zero error");
			case Variant::OP_SHIFT_LEFT:
			case Variant::OP_SHIFT_RIGHT: {
				if (b < 0 || b >= 64) {
					return fail(f, "Invalid shift count.");
				}
				return store_inline(f, dst, op == Variant::OP_SHIFT_LEFT ? int64_t(uint64_t(a) << b) : a >> b);
			}
			case Variant::OP_ADD: return store_inline(f, dst, int64_t(uint64_t(a) + uint64_t(b)));
			case Variant::OP_SUBTRACT: return store_inline(f, dst, int64_t(uint64_t(a) - uint64_t(b)));
			case Variant::OP_MULTIPLY: return store_inline(f, dst, int64_t(uint64_t(a) * uint64_t(b)));
			case Variant::OP_EQUAL: return store_inline(f, dst, a == b);
			case Variant::OP_NOT_EQUAL: return store_inline(f, dst, a != b);
			case Variant::OP_LESS: return store_inline(f, dst, a < b);
			case Variant::OP_LESS_EQUAL: return store_inline(f, dst, a <= b);
			case Variant::OP_GREATER: return store_inline(f, dst, a > b);
			case Variant::OP_GREATER_EQUAL: return store_inline(f, dst, a >= b);
			default: break;
		}
	} else if (numeric(lhs) && numeric(rhs)) {
		const double a = number(lhs), b = number(rhs);
		switch (op) {
			case Variant::OP_ADD: return store_inline(f, dst, a + b);
			case Variant::OP_SUBTRACT: return store_inline(f, dst, a - b);
			case Variant::OP_MULTIPLY: return store_inline(f, dst, a * b);
			case Variant::OP_DIVIDE: return store_inline(f, dst, a / b);
			case Variant::OP_EQUAL: return store_inline(f, dst, a == b);
			case Variant::OP_NOT_EQUAL: return store_inline(f, dst, a != b);
			case Variant::OP_LESS: return store_inline(f, dst, a < b);
			case Variant::OP_LESS_EQUAL: return store_inline(f, dst, a <= b);
			case Variant::OP_GREATER: return store_inline(f, dst, a > b);
			case Variant::OP_GREATER_EQUAL: return store_inline(f, dst, a >= b);
			default: break;
		}
	} else {
		switch (lhs.get_type()) {
			case Variant::OBJECT:
			case Variant::NIL:
				if ((op == Variant::OP_EQUAL || op == Variant::OP_NOT_EQUAL) &&
						(rhs.get_type() == Variant::OBJECT || rhs.get_type() == Variant::NIL)) {
					// Like Godot's object evaluators, compare freed instances as null.
					const Object *a = lhs.get_type() == Variant::OBJECT ? lhs.get_validated_object() : nullptr;
					const Object *b = rhs.get_type() == Variant::OBJECT ? rhs.get_validated_object() : nullptr;
					return store_inline(f, dst, op == Variant::OP_EQUAL ? a == b : a != b);
				}
				break;
			case Variant::VECTOR2: return vector_op<Vector2>(f, dst, op, lhs, rhs);
			case Variant::VECTOR3: return vector_op<Vector3>(f, dst, op, lhs, rhs);
			case Variant::VECTOR4: return vector_op<Vector4>(f, dst, op, lhs, rhs);
			case Variant::COLOR: return vector_op<Color>(f, dst, op, lhs, rhs);
			default: break;
		}
	}
	return evaluate_generic(f, dst, op, lhs, rhs);
}

// The Rust backend reads contiguous real_t coordinates. Transform2D uses
// columns, Basis uses rows and Transform3D appends the origin to its Basis.
static_assert(Variant::TRANSFORM2D == 11 && Variant::BASIS == 17 && Variant::TRANSFORM3D == 18);
static_assert(sizeof(Transform2D) == 6 * sizeof(real_t) && sizeof(Basis) == 9 * sizeof(real_t));
static_assert(sizeof(Transform3D) == 12 * sizeof(real_t) && offsetof(Transform3D, origin) == sizeof(Basis));

static _FORCE_INLINE_ void *math_payload(Variant &v, Id tag) {
	switch (tag) {
		case Variant::BOOL: return VariantInternal::get_bool(&v);
		case Variant::INT: return VariantInternal::get_int(&v);
		case Variant::FLOAT: return VariantInternal::get_float(&v);
		case Variant::VECTOR2: return VariantInternal::get_vector2(&v);
		case Variant::VECTOR3: return VariantInternal::get_vector3(&v);
		case Variant::VECTOR4: return VariantInternal::get_vector4(&v);
		case Variant::COLOR: return VariantInternal::get_color(&v);
		case Variant::RECT2: return VariantInternal::get_rect2(&v);
		case Variant::AABB: return VariantInternal::get_aabb(&v);
		case Variant::PLANE: return VariantInternal::get_plane(&v);
		case Variant::QUATERNION: return VariantInternal::get_quaternion(&v);
		case Variant::TRANSFORM2D: return VariantInternal::get_transform2d(&v);
		case Variant::BASIS: return VariantInternal::get_basis(&v);
		case Variant::TRANSFORM3D: return VariantInternal::get_transform(&v);
		default: return nullptr;
	}
}

// No callback or write may intervene between obtaining and loading a payload.
extern "C" void *godot_llvm_rt_payload(Frame *f, Id address, Id tag) {
	Variant &v = slot(f, address);
	if (!f->error.is_empty() || (tag > Variant::FLOAT && sizeof(real_t) != 4)) {
		return nullptr;
	}
	if (tag & 0x100) {
		return v.get_type() == Variant::NIL || v.get_type() == Variant::Type(tag & 0xff) ? &v : nullptr;
	}
	if (tag == Variant::NIL) {
		// Guard only. Skipping a dynamic temporary must not postpone
		// the destruction of an object that used its slot previously.
		return v.get_type() <= Variant::FLOAT ? &v : nullptr;
	}
	return v.get_type() == Variant::Type(tag) ? math_payload(v, tag) : nullptr;
}

// Called after all input guards. Never release a reference here.
extern "C" void *godot_llvm_rt_output(Frame *f, Id address, Id tag) {
	Variant &v = slot(f, address);
	if (!f->error.is_empty() || (tag > Variant::FLOAT && sizeof(real_t) != 4)) {
		return nullptr;
	}
	if (v.get_type() == Variant::NIL) {
		VariantInternal::initialize(&v, Variant::Type(tag));
	}
	return v.get_type() == Variant::Type(tag) ? math_payload(v, tag) : nullptr;
}

// An unconstrained Variant return also accepts an exact guarded payload.
extern "C" void *godot_llvm_rt_result_payload(Frame *f, Id tag) {
	const GDScriptDataType &expected = f->function->aot_result_type();
	if (!f->error.is_empty() || (expected.has_type() && (expected.kind != GDScriptDataType::BUILTIN || uint32_t(expected.builtin_type) != tag)) ||
			f->result.get_type() != Variant::NIL || (tag > Variant::FLOAT && sizeof(real_t) != 4)) {
		return nullptr;
	}
	VariantInternal::initialize(&f->result, Variant::Type(tag));
	return math_payload(f->result, tag);
}

// Match Godot's Object/Nil operators, including dangling non-refcounted objects.
// A negative result asks the caller to evaluate the original Variant operator.
extern "C" int32_t godot_llvm_rt_is_null(Frame *f, Id address) {
	const Variant &v = slot(f, address);
	if (v.get_type() == Variant::OBJECT) {
		return v.get_validated_object() == nullptr;
	}
	return v.get_type() == Variant::NIL ? 1 : -1;
}

// A negative result falls back to the full operator (including StringName).
extern "C" int32_t godot_llvm_rt_string_test(Frame *f, Id op, Id lhs, Id rhs) {
	const Variant &a = slot(f, lhs);
	const Variant &b = slot(f, rhs);
	if (a.get_type() != Variant::STRING) {
		return -1;
	}
	const String &left = *VariantInternal::get_string(&a);
	if (op == Variant::OP_IN) {
		switch (b.get_type()) {
			case Variant::STRING: return VariantInternal::get_string(&b)->find(left) != -1;
			case Variant::ARRAY: return VariantInternal::get_array(&b)->find(a) != -1;
			case Variant::PACKED_STRING_ARRAY: return VariantInternal::get_string_array(&b)->find(left) != -1;
			case Variant::DICTIONARY: return VariantInternal::get_dictionary(&b)->has(a);
			default: return -1;
		}
	}
	if (b.get_type() != Variant::STRING) {
		return -1;
	}
	const String &right = *VariantInternal::get_string(&b);
	switch (op) {
		case Variant::OP_EQUAL: return left == right;
		case Variant::OP_NOT_EQUAL: return left != right;
		default: return -1;
	}
}

// Compute before updating the destination: either operand can alias it.
extern "C" int32_t godot_llvm_rt_string_concat(Frame *f, Id dst, Id lhs, Id rhs) {
	const Variant &a = slot(f, lhs);
	const Variant &b = slot(f, rhs);
	if (a.get_type() != Variant::STRING || b.get_type() != Variant::STRING || dst >> 28 == 7) {
		return 0;
	}
	Variant &target = slot(f, dst);
	if (!f->error.is_empty() || (target.get_type() != Variant::STRING && target.get_type() != Variant::NIL)) {
		return 0;
	}
	String value = *VariantInternal::get_string(&a) + *VariantInternal::get_string(&b);
	if (target.get_type() == Variant::NIL) {
		VariantInternal::initialize(&target, Variant::STRING);
	}
	*VariantInternal::get_string(&target) = std::move(value);
	return 1;
}

extern "C" int32_t godot_llvm_rt_binary(Frame *f, Id dst, Id op, Id lhs, Id rhs) {
	return evaluate(f, dst, Variant::Operator(op), slot(f, lhs), slot(f, rhs));
}
extern "C" int32_t godot_llvm_rt_profile_binary(Frame *f, Id dst, Id op, Id lhs, Id rhs, Id site, Id reason) {
	static_assert(Variant::VARIANT_MAX <= 256 && Variant::OP_MAX <= 256);
	if (reason < std::size(binary_reasons)) {
		const uint64_t key = (uint64_t(site) << 32) | (reason << 24) | (op << 16) | godot_llvm_rt_pair(f, lhs, rhs);
		MutexLock lock(profile_lock);
		BinarySample &sample = binary_samples[key];
		if (!sample.count) {
			sample.path = f->function->get_source();
			sample.method = f->function->get_script()->get_fully_qualified_name() + "::" + String(f->function->get_name());
			sample.line = f->line;
		}
		++sample.count;
	}
	return godot_llvm_rt_binary(f, dst, op, lhs, rhs);
}
extern "C" int32_t godot_llvm_rt_unary(Frame *f, Id dst, Id op, Id src) {
	return evaluate(f, dst, Variant::Operator(op), slot(f, src), Variant());
}
// The caller either loads immediately or runs a read-only typed loop.
// No pointer survives a callback, a COW mutation or suspension.
template <class V, class F>
static _FORCE_INLINE_ auto with_packed(V &v, F visit) {
	switch (v.get_type()) {
		case Variant::PACKED_BYTE_ARRAY: return visit(*VariantInternal::get_byte_array(&v));
		case Variant::PACKED_INT32_ARRAY: return visit(*VariantInternal::get_int32_array(&v));
		case Variant::PACKED_INT64_ARRAY: return visit(*VariantInternal::get_int64_array(&v));
		case Variant::PACKED_FLOAT32_ARRAY: return visit(*VariantInternal::get_float32_array(&v));
		case Variant::PACKED_FLOAT64_ARRAY: return visit(*VariantInternal::get_float64_array(&v));
		case Variant::PACKED_STRING_ARRAY: return visit(*VariantInternal::get_string_array(&v));
		case Variant::PACKED_VECTOR2_ARRAY: return visit(*VariantInternal::get_vector2_array(&v));
		case Variant::PACKED_VECTOR3_ARRAY: return visit(*VariantInternal::get_vector3_array(&v));
		case Variant::PACKED_COLOR_ARRAY: return visit(*VariantInternal::get_color_array(&v));
		case Variant::PACKED_VECTOR4_ARRAY: return visit(*VariantInternal::get_vector4_array(&v));
		default: CRASH_NOW();
	}
}

static _FORCE_INLINE_ bool packed(const Variant &v) {
	return v.get_type() >= Variant::PACKED_BYTE_ARRAY && v.get_type() <= Variant::PACKED_VECTOR4_ARRAY;
}

// A generated load or store consumes this pointer immediately. Keep the
// bounds check and COW transition in Godot, without exposing Vector's layout.
extern "C" const void *godot_llvm_rt_packed_at(Frame *f, Id base, Id tag, int64_t index, Id write) {
	// With a nonnegative prediction a single unsigned comparison rejects
	// negative indices too. The generic operation normalizes them on a miss.
	const bool nonnegative = (tag & 0x100) != 0;
	tag &= ~0x100u;
	Variant &v = slot(f, base);
	if (unlikely(v.get_type() != tag || !packed(v) || tag == Variant::PACKED_STRING_ARRAY || sizeof(real_t) != 4)) {
		return nullptr;
	}
	return with_packed(v, [&](auto &array) -> const void * {
		const int64_t size = array.size();
		if (!nonnegative && index < 0) {
			index += size;
		}
		if (unlikely(uint64_t(index) >= uint64_t(size))) {
			return nullptr;
		}
		return (write ? array.ptrw() : array.ptr()) + index;
	});
}

extern "C" const void *godot_llvm_packed_data(const Variant *value, int64_t *size) {
	if (!packed(*value) || value->get_type() == Variant::PACKED_STRING_ARRAY) {
		*size = 0;
		return nullptr;
	}
	return with_packed(*value, [size](const auto &array) -> const void * {
		*size = array.size();
		return array.ptr();
	});
}

// GDScriptDataType::is_type has already checked the typed array. Godot
// stores a contiguous Vector<Variant>. Borrow only in a read-only function.
extern "C" const void *godot_llvm_array_data(const Variant *value, int64_t *size, int64_t *stride) {
	const Array &array = *VariantInternal::get_array(value);
	*size = array.size();
	*stride = sizeof(Variant);
	return array.is_empty() ? nullptr : VariantInternal::get_opaque_pointer(&array.get(0));
}

// Copy before writing dst, including when dst aliases the container.
template <class T>
static _FORCE_INLINE_ int32_t store_packed(Frame *f, Id dst, T item) {
	if constexpr (std::is_integral_v<T>) {
		return store_inline(f, dst, int64_t(item));
	} else if constexpr (std::is_floating_point_v<T>) {
		return store_inline(f, dst, double(item));
	} else if constexpr (std::is_same_v<T, String>) {
		return store(f, dst, Variant(item));
	} else {
		return store_inline(f, dst, item);
	}
}

// Read the element by value before touching a possibly aliased destination.
// Managed values still require a strong reference during the assignment.
static _FORCE_INLINE_ int32_t store_element(Frame *f, Id dst, const Variant &item) {
	switch (item.get_type()) {
		case Variant::INT: return store_inline(f, dst, *VariantInternal::get_int(&item));
		case Variant::FLOAT: return store_inline(f, dst, *VariantInternal::get_float(&item));
		case Variant::BOOL: return store_inline(f, dst, *VariantInternal::get_bool(&item));
		case Variant::VECTOR2: return store_inline(f, dst, *VariantInternal::get_vector2(&item));
		case Variant::VECTOR3: return store_inline(f, dst, *VariantInternal::get_vector3(&item));
		case Variant::VECTOR4: return store_inline(f, dst, *VariantInternal::get_vector4(&item));
		case Variant::COLOR: return store_inline(f, dst, *VariantInternal::get_color(&item));
		case Variant::VECTOR2I: return store_inline(f, dst, *VariantInternal::get_vector2i(&item));
		case Variant::VECTOR3I: return store_inline(f, dst, *VariantInternal::get_vector3i(&item));
		case Variant::VECTOR4I: return store_inline(f, dst, *VariantInternal::get_vector4i(&item));
		case Variant::RECT2: return store_inline(f, dst, *VariantInternal::get_rect2(&item));
		case Variant::RECT2I: return store_inline(f, dst, *VariantInternal::get_rect2i(&item));
		case Variant::PLANE: return store_inline(f, dst, *VariantInternal::get_plane(&item));
		case Variant::QUATERNION: return store_inline(f, dst, *VariantInternal::get_quaternion(&item));
		default: return store_owned(f, dst, item);
	}
}

extern "C" int32_t godot_llvm_rt_get(Frame *f, Id dst, Id base, Id index) {
	const Variant &container = slot(f, base);
	const Variant &key = slot(f, index);
	if (key.get_type() == Variant::INT && container.get_type() == Variant::ARRAY) {
		const Array &array = *VariantInternal::get_array(&container);
		const int64_t size = array.size();
		int64_t i = *VariantInternal::get_int(&key);
		if (i < 0) {
			i += size;
		}
		if (i >= 0 && i < size) {
			return store_element(f, dst, array.get(int(i)));
		}
	}
	if (key.get_type() == Variant::INT && packed(container)) {
		return with_packed(container, [&](const auto &array) -> int32_t {
			int64_t i = *VariantInternal::get_int(&key);
			if (i < 0) {
				i += array.size();
			}
			return i >= 0 && i < array.size() ? store_packed(f, dst, array[i]) : fail(f, "Invalid index.");
		});
	}
	bool valid = false;
	const Variant value = container.get(key, &valid);
	return valid ? store(f, dst, value) : fail(f, "Invalid index.");
}
extern "C" int32_t godot_llvm_rt_array_index(Frame *f, Id dst, Id base, Id index, Id key) {
	const Variant &v = slot(f, base);
	if (likely(v.get_type() == Variant::ARRAY)) {
		const Array &array = *VariantInternal::get_array(&v);
		// UINT32_MAX denotes a predicted nonnegative dynamic index.
		if (index == UINT32_MAX && slot(f, key).get_type() == Variant::INT) {
			const int64_t i = *VariantInternal::get_int(&slot(f, key));
			if (uint64_t(i) < uint64_t(array.size())) {
				return store_element(f, dst, array.get(int(i)));
			}
		} else if (likely(index < uint32_t(array.size()))) {
			return store_element(f, dst, array.get(index));
		}
	}
	return godot_llvm_rt_get(f, dst, base, key);
}

#ifdef DEBUG_ENABLED
static String dictionary_name(const Dictionary &map) {
	if (!map.is_typed()) {
		return "Dictionary";
	}
	auto element = [](Id type, const StringName &native, const Ref<Script> &script) {
		if (script.is_valid() && script->is_script_valid()) {
			return GDScript::debug_get_script_name(script);
		}
		return native != StringName() ? String(native) : Variant::get_type_name(Variant::Type(type));
	};
	return "Dictionary[" + element(map.get_typed_key_builtin(), map.get_typed_key_class_name(), map.get_typed_key_script()) +
			", " + element(map.get_typed_value_builtin(), map.get_typed_value_class_name(), map.get_typed_value_script()) + "]";
}

static String key_description(const Variant &key) {
	const String text = key;
	return text.is_empty() ? "of type '" + Variant::get_type_name(key.get_type()) + "'" : "'" + text + "'";
}
#endif

static int32_t store_item(Frame *f, Id dst, const Variant &item, Id shape) {
	if (item.get_type() == (shape & 255)) {
		switch (item.get_type()) {
			case Variant::INT: return store_inline(f, dst, *VariantInternal::get_int(&item));
			case Variant::BOOL: return store_inline(f, dst, *VariantInternal::get_bool(&item));
			case Variant::FLOAT: return store_inline(f, dst, *VariantInternal::get_float(&item));
			default: break;
		}
	}
	// Copy before releasing a destination that might own the dictionary.
	const Variant copy = item;
	return store(f, dst, copy);
}

// The caller loads the numeric value immediately. A resize or a call
// between reads always requires a fresh length and tag check.
extern "C" const void *godot_llvm_rt_array_payload(Frame *f, Id base, Id index, Id shape) {
	const Variant &v = slot(f, base);
	const Variant &key = slot(f, index);
	const Id tag = shape & 255;
	if (v.get_type() != Variant::ARRAY || key.get_type() != Variant::INT ||
			(tag > Variant::FLOAT && sizeof(real_t) != 4)) {
		return nullptr;
	}
	const Array &array = *VariantInternal::get_array(&v);
	const int64_t size = array.size();
	int64_t i = *VariantInternal::get_int(&key);
	if (!(shape & 256) && i < 0) {
		i += size;
	}
	if (uint64_t(i) >= uint64_t(size)) {
		return nullptr;
	}
	const Variant &item = array.get(int(i));
	return item.get_type() == tag ? VariantInternal::get_opaque_pointer(&item) : nullptr;
}

// Read a typed numeric payload only until the immediate LLVM load.
// Never retain a bucket pointer across a call, write, or suspension.
extern "C" const void *godot_llvm_rt_dict_payload(Frame *f, Id base, Id index, Id shape) {
	const Variant &v = slot(f, base);
	const Variant &key = slot(f, index);
	const Id tag = shape & 255;
	if (v.get_type() != Variant::DICTIONARY || key.get_type() != ((shape >> 8) & 255) ||
			(tag > Variant::FLOAT && sizeof(real_t) != 4)) {
		return nullptr;
	}
	const Dictionary &map = *VariantInternal::get_dictionary(&v);
	const Variant *item = map.getptr(key);
	return item && item->get_type() == tag ? VariantInternal::get_opaque_pointer(item) : nullptr;
}

extern "C" int32_t godot_llvm_rt_dict_get(Frame *f, Id dst, Id base, Id index, Id shape) {
	const Variant &v = slot(f, base);
	const Variant &key = slot(f, index);
	if (v.get_type() != Variant::DICTIONARY) {
		return godot_llvm_rt_get(f, dst, base, index);
	}
	const Dictionary &map = *VariantInternal::get_dictionary(&v);
	if (const Variant *value = map.getptr(key)) {
		return store_element(f, dst, *value);
	}
#ifdef DEBUG_ENABLED
	if (shape & 0x10000u) {
		return fail(f, "Out of bounds get index " + key_description(key) + " (on base: '" + dictionary_name(map) + "')");
	}
	return fail(f, "Invalid access to property or key " + key_description(key) + " on a base object of type '" + dictionary_name(map) + "'.");
#else
	// The release validated keyed getter leaves its target unchanged on miss.
	return 0;
#endif
}

extern "C" int32_t godot_llvm_rt_set(Frame *f, Id base, Id index, Id src) {
	Variant &target = slot(f, base);
	const Variant &key = slot(f, index);
	const Variant &item = slot(f, src);
	if (packed(target) && key.get_type() == Variant::INT) {
		const bool written = with_packed(target, [&](auto &array) {
			using T = std::decay_t<decltype(*array.ptr())>;
			int64_t i = *VariantInternal::get_int(&key);
			if (i < 0) {
				i += array.size();
			}
			if (i < 0 || i >= array.size() || item.get_type() != GetTypeInfo<T>::VARIANT_TYPE) {
				return false;
			}
			// Vector::set keeps Godot's copy-on-write and reference semantics.
			array.set(i, VariantInternalAccessor<T>::get(&item));
			return true;
		});
		if (written) {
			return 0;
		}
	}
	bool valid = false;
	target.set(key, item, &valid);
	return valid ? 0 : fail(f, "Invalid indexed assignment.");
}
extern "C" int32_t godot_llvm_rt_dict_set(Frame *f, Id src, Id base, Id index, Id shape) {
	Variant &v = slot(f, base);
	if (v.get_type() != Variant::DICTIONARY) {
		return godot_llvm_rt_set(f, base, index, src);
	}
	Dictionary &map = *VariantInternal::get_dictionary(&v);
	const Variant &key = slot(f, index);
	const Variant &value = slot(f, src);
	// Dictionary::set owns key coercion, class checks and read-only state.
	if (!map.set(key, value)) {
#ifdef DEBUG_ENABLED
		if (map.is_read_only()) {
			return fail(f, "Invalid assignment on read-only value (on base: '" + dictionary_name(map) + "').");
		}
		return fail(f, "Invalid assignment of property or key " + key_description(key) + " with value of type '" +
				Variant::get_type_name(value.get_type()) + "' on a base object of type '" + dictionary_name(map) + "'.");
#endif
	}
	return 0;
}

// ClassDB owns core bindings for the lifetime of the template. Extension
// classes can be reloaded, so never retain their MethodBind pointers.
static const MethodBind *cached_method(Id cls, Id method) {
	struct Cache {
		Id cls, method;
		const MethodBind *bind;
	};
	static thread_local Cache cache[256] = {};
	Cache &hit = cache[(cls * 31 + method) % std::size(cache)];
	if (hit.bind && hit.cls == cls && hit.method == method) {
		return hit.bind;
	}
	const MethodBind *bind = ClassDB::get_method(names[cls], names[method]);
	if (bind && ClassDB::get_api_type(names[cls]) == ClassDB::API_CORE) {
		hit = { cls, method, bind };
	}
	return bind;
}

static bool ptr_type(Variant::Type type) {
	return type == Variant::BOOL || type == Variant::FLOAT || type == Variant::VECTOR2 || type == Variant::VECTOR3 || type == Variant::VECTOR4;
}

// The Godot ptrcall ABI widens float to double. bool is encoded as uint8_t.
// Other exact builtins can use validated_call without guessing their ABI.
static bool exact_call(const MethodBind *bind, Object *receiver, const Variant **args, Id n, Variant &result) {
	if (bind->is_vararg() || int(n) != bind->get_argument_count()) {
		return false;
	}
	const Variant::Type ret = bind->get_argument_type(-1);
	bool raw = n <= 8 && (!bind->has_return() || ptr_type(ret));
	for (Id i = 0; i < n; ++i) {
		const Variant::Type t = bind->get_argument_type(i);
		if (t != args[i]->get_type() || t == Variant::OBJECT || t == Variant::NIL || t == Variant::ARRAY || t == Variant::DICTIONARY) {
			return false;
		}
		raw &= ptr_type(t);
	}
	if (!raw) {
		if (bind->has_return() && (ret == Variant::OBJECT || ret == Variant::NIL)) {
			return false;
		}
		VariantInternal::initialize(&result, ret);
		bind->validated_call(receiver, args, bind->has_return() ? &result : nullptr);
		return true;
	}
	const void *ptrs[8];
	uint8_t bits[8];
	for (Id i = 0; i < n; ++i) {
		if (args[i]->get_type() == Variant::BOOL) {
			bits[i] = *VariantInternal::get_bool(args[i]);
			ptrs[i] = &bits[i];
		} else {
			ptrs[i] = VariantInternal::get_opaque_pointer(args[i]);
		}
	}
	uint8_t boolean = 0;
	VariantInternal::initialize(&result, ret);
	void *out = ret == Variant::BOOL ? static_cast<void *>(&boolean) : bind->has_return() ? VariantInternal::get_opaque_pointer(&result) : nullptr;
	bind->ptrcall(receiver, ptrs, out);
	if (ret == Variant::BOOL) {
		*VariantInternal::get_bool(&result) = boolean != 0;
	}
	return true;
}

struct Accessor {
	const void *cls;
	Id name;
	const MethodBind *get;
	const MethodBind *set;
	Variant::Type read_type;
	Variant::Type write_type;
	int32_t (*direct_get)(Frame *, Id, Object *) = nullptr;
	void (*direct_set)(Object *, const Variant *) = nullptr;

	// Only installed for a matching pair of core MethodBinds. The cache
	// key includes the actual class, so the downcast is valid on every hit.
	template <class C, auto Getter, auto Setter>
	void specialize() {
		using T = std::decay_t<decltype((std::declval<C &>().*Getter)())>;
		if (read_type != GetTypeInfo<T>::VARIANT_TYPE || write_type != read_type) {
			return;
		}
		direct_get = [](Frame *f, Id dst, Object *obj) -> int32_t {
			// Take the value before replacing any slot which may own the receiver.
			const T value = (static_cast<C *>(obj)->*Getter)();
			if constexpr (std::is_same_v<T, bool> || std::is_same_v<T, Color> || std::is_same_v<T, Vector2> || std::is_same_v<T, Vector3>) {
				return store_inline(f, dst, value);
			} else {
				static_assert(std::is_same_v<T, Basis> || std::is_same_v<T, Transform3D>);
				if (dst >> 28 != 7) {
					Variant &target = slot(f, dst);
					if (target.get_type() != GetTypeInfo<T>::VARIANT_TYPE) {
						VariantInternal::initialize(&target, GetTypeInfo<T>::VARIANT_TYPE);
					}
					VariantInternalAccessor<T>::set(&target, value);
				}
				return f->error.is_empty() ? 0 : -1;
			}
		};
		direct_set = [](Object *obj, const Variant *v) {
			(static_cast<C *>(obj)->*Setter)(VariantInternalAccessor<T>::get(v));
		};
	}

	int32_t read(Frame *f, Id dst, Object *object) const {
		if (direct_get) {
			return direct_get(f, dst, object);
		}
		Variant out;
		VariantInternal::initialize(&out, read_type);
		get->validated_call(object, nullptr, &out);
		return store(f, dst, out);
	}

	bool write(Object *object, const Variant *value) const {
		if (write_type == Variant::NIL || write_type != value->get_type()) {
			return false;
		}
		if (direct_set) {
			direct_set(object, value);
		} else {
			set->validated_call(object, &value, nullptr);
		}
		return true;
	}
};

static const Accessor *property(Object *object, Id name) {
	const StringName &cls = object->get_class_name();
	static thread_local Accessor cache[256] = {};
	Accessor &a = cache[(cls.hash() + name) % std::size(cache)];
	if (a.cls == cls.data_unique_pointer() && a.name == name) {
		return &a;
	}
	bool valid = false;
	if (ClassDB::get_property_index(cls, names[name], &valid) != -1 || !valid || ClassDB::get_api_type(cls) != ClassDB::API_CORE) {
		return nullptr;
	}
	auto resolve = [&](const StringName &method) -> const MethodBind * {
		return method == StringName() ? nullptr : ClassDB::get_method(cls, method);
	};
	const MethodBind *get = resolve(ClassDB::get_property_getter(cls, names[name]));
	const MethodBind *set = resolve(ClassDB::get_property_setter(cls, names[name]));
	// Cache the signature only for plain core properties. Object and typed
	// container setters still need class and element validation.
	Variant::Type read = Variant::NIL, write = Variant::NIL;
	if (get && !get->is_vararg() && !get->get_argument_count() && get->has_return()) {
		read = get->get_argument_type(-1);
		if (read == Variant::OBJECT) {
			read = Variant::NIL;
		}
	}
	if (set && !set->is_vararg() && set->get_argument_count() == 1 && !set->has_return()) {
		write = set->get_argument_type(0);
		if (write == Variant::OBJECT || write == Variant::ARRAY || write == Variant::DICTIONARY) {
			write = Variant::NIL;
		}
	}
	a = { cls.data_unique_pointer(), name, get, set, read, write };
	if (get && set && get->get_instance_class() == CanvasItem::get_class_static() &&
			set->get_instance_class() == CanvasItem::get_class_static()) {
		if (names[name] == SNAME("material") && get->get_argument_type(-1) == Variant::OBJECT) {
			a.read_type = Variant::OBJECT;
			a.direct_get = [](Frame *f, Id dst, Object *obj) {
				return store_owned(f, dst, static_cast<CanvasItem *>(obj)->get_material());
			};
		} else if (names[name] == SNAME("visible")) {
			a.specialize<CanvasItem, &CanvasItem::is_visible, &CanvasItem::set_visible>();
		} else if (names[name] == SNAME("modulate")) {
			a.specialize<CanvasItem, &CanvasItem::get_modulate, &CanvasItem::set_modulate>();
		} else if (names[name] == SNAME("z_index") && write == Variant::INT) {
			a.direct_set = [](Object *o, const Variant *v) { static_cast<CanvasItem *>(o)->set_z_index(*VariantInternal::get_int(v)); };
		}
		return &a;
	}
	if (get && set && get->get_instance_class() == Label::get_class_static() &&
			set->get_instance_class() == Label::get_class_static()) {
		if (names[name] == SNAME("text") && read == Variant::STRING) {
			a.direct_get = [](Frame *f, Id dst, Object *obj) {
				return store_owned(f, dst, static_cast<Label *>(obj)->get_text());
			};
		} else if (names[name] == SNAME("horizontal_alignment") && read == Variant::INT) {
			a.direct_get = [](Frame *f, Id dst, Object *obj) {
				return store_inline(f, dst, int64_t(static_cast<Label *>(obj)->get_horizontal_alignment()));
			};
		}
		return &a;
	}
	if (get && set && get->get_instance_class() == Control::get_class_static() &&
			set->get_instance_class() == Control::get_class_static()) {
		if (names[name] == SNAME("size") && read == Variant::VECTOR2) {
			a.direct_get = [](Frame *f, Id dst, Object *obj) {
				return store_inline(f, dst, static_cast<Control *>(obj)->get_size());
			};
		} else if (names[name] == SNAME("scale")) {
			a.specialize<Control, &Control::get_scale, &Control::set_scale>();
		} else if (names[name] == SNAME("rotation") && write == Variant::FLOAT) {
			a.direct_set = [](Object *o, const Variant *v) { static_cast<Control *>(o)->set_rotation(*VariantInternal::get_float(v)); };
		} else if (names[name] == SNAME("position") && write == Variant::VECTOR2) {
			a.direct_set = [](Object *o, const Variant *v) { static_cast<Control *>(o)->set_position(*VariantInternal::get_vector2(v)); };
		}
		return &a;
	}
#ifndef _3D_DISABLED
	if (get && set && get->get_instance_class() == set->get_instance_class()) {
		if (get->get_instance_class() == Node3D::get_class_static()) {
#define NODE_PROPERTY(field) \
	if (names[name] == SNAME(#field)) { \
		a.specialize<Node3D, &Node3D::get_##field, &Node3D::set_##field>(); \
		return &a; \
	}
			NODE_PROPERTY(position)
			NODE_PROPERTY(global_position)
			NODE_PROPERTY(rotation)
			NODE_PROPERTY(global_rotation)
			NODE_PROPERTY(scale)
			NODE_PROPERTY(basis)
			NODE_PROPERTY(global_basis)
			NODE_PROPERTY(transform)
			NODE_PROPERTY(global_transform)
#undef NODE_PROPERTY
		}
#ifndef PHYSICS_3D_DISABLED
		if (get->get_instance_class() == CharacterBody3D::get_class_static() && names[name] == SNAME("velocity")) {
			a.specialize<CharacterBody3D, &CharacterBody3D::get_velocity, &CharacterBody3D::set_velocity>();
		}
#endif
	}
#endif
	return &a;
}

// GET_MEMBER/SET_MEMBER target ClassDB directly, even when the owner has
// a script. Named access on an arbitrary receiver must still run its hooks.
extern "C" int32_t godot_llvm_rt_get_member(Frame *f, Id dst, Id name) {
	Object *obj = owner_of(f);
	if (!obj) {
		return fail(f, "Missing property owner.");
	}
	const Accessor *a = property(obj, name);
	if (a && a->read_type != Variant::NIL) {
		return a->read(f, dst, obj);
	}
	Variant result;
	if (ClassDB::get_property(obj, names[name], result)) {
		return store(f, dst, result);
	}
	return fail(f, "Cannot read " + String(names[name]));
}

extern "C" int32_t godot_llvm_rt_set_member(Frame *f, Id src, Id name) {
	Object *obj = owner_of(f);
	if (!obj) {
		return fail(f, "Missing property owner.");
	}
	const Variant *value = &slot(f, src);
	const Accessor *a = property(obj, name);
	if (a && a->write(obj, value)) {
		return 0;
	}
	bool valid = false;
	return ClassDB::set_property(obj, names[name], *value, &valid) && valid ? 0 : fail(f, "Cannot write " + String(names[name]));
}

struct BuiltinMember {
	Variant::Type type;
	Id name;
	Variant::Type value;
	Variant::ValidatedGetter get;
	Variant::ValidatedSetter set;
};

static const BuiltinMember *member(Variant::Type type, Id name) {
	if (type < Variant::VECTOR2 || type > Variant::COLOR) {
		return nullptr;
	}
	static thread_local BuiltinMember cache[128] = {};
	BuiltinMember &a = cache[(type * 31 + name) % std::size(cache)];
	if (a.type != type || a.name != name) {
		if (!Variant::has_member(type, names[name])) {
			return nullptr;
		}
		a = { type, name, Variant::get_member_type(type, names[name]), Variant::get_member_validated_getter(type, names[name]), Variant::get_member_validated_setter(type, names[name]) };
	}
	return &a;
}

static const Resolved *site_for(Id &name) {
	if (!(name & 0x80000000u)) {
		return nullptr;
	}
	const Resolved &r = resolved[name & 0x7fffffffu];
	name = r.name;
	return &r;
}

// Only strict templates can cache offsets. Other templates validate the
// declaration on every borrow, including after a script reload.
extern "C" void *godot_llvm_rt_field_payload(Frame *f, Id base, Id name, Id expected, Id tag) {
	const Variant &receiver = slot(f, base);
	if (receiver.get_type() != Variant::OBJECT || (tag > Variant::FLOAT && sizeof(real_t) != 4)) {
		return nullptr;
	}
	Object *object = receiver.get_validated_object();
	ScriptInstance *instance = object ? object->get_script_instance() : nullptr;
	if (!instance || instance->is_placeholder() || instance->get_language() != GDScriptLanguage::get_singleton()) {
		return nullptr;
	}
	auto *script = static_cast<GDScript *>(instance->get_script());
	if (!script || !script->is_script_valid()) {
		return nullptr;
	}
	struct CachedField {
		ObjectID owner;
		Id name, expected, tag, index;
	};
#ifdef GODOT_LLVM_STRICT
	static thread_local CachedField cache[128] = {};
	CachedField &hit = cache[(expected * 31 + name) % std::size(cache)];
#else
	CachedField hit{};
#endif
	if (hit.owner != script->get_instance_id() || hit.name != name || hit.expected != expected || hit.tag != tag) {
		if (script->get_fully_qualified_name() != names[expected].string()) {
			return nullptr;
		}
		const auto *member = script->debug_get_member_indices().getptr(names[name]);
		if (!member || member->getter || member->setter || member->data_type.kind != GDScriptDataType::BUILTIN ||
				uint32_t(member->data_type.builtin_type) != tag) {
			return nullptr;
		}
		hit = { script->get_instance_id(), name, expected, tag, uint32_t(member->index) };
	}
	Variant *value = static_cast<GDScriptInstance *>(instance)->aot_member_slot(hit.index);
	return value && uint32_t(value->get_type()) == tag ? math_payload(*value, tag) : nullptr;
}

// A GDScript receiver whose dispatch index rules out a script member reads
// and writes the property like an object without a script.
static bool plain_property(Object *obj, Id name, bool write) {
	ScriptInstance *instance = obj->get_script_instance();
	if (!instance) {
		return true;
	}
	if (instance->is_placeholder() || instance->get_language() != GDScriptLanguage::get_singleton()) {
		return false;
	}
	return GodotLLVMMetadata::declines(static_cast<GDScript *>(instance->get_script()), names[name], write);
}

bool engine_property(Object *obj, Id name, bool write) {
	return !EngineExtension::has(obj) && plain_property(obj, name, write);
}

const Vector<Variant> &engine_defaults(Id cls, Id method) {
	return ClassDB::get_method(names[cls], names[method])->get_default_arguments();
}

extern "C" int32_t godot_llvm_rt_get_named(Frame *f, Id dst, Id base, Id name) {
	const Variant &v = slot(f, base);
	if (!base && f->instance) {
		// A method or signal named on self reads like a property. Resolve it
		// through the receiver's dispatch index, as GDScriptInstance::get does.
		Object *owner = v.get_validated_object();
		if (owner && owner->get_script_instance() == f->instance) {
			const auto *script = static_cast<GDScript *>(f->instance->get_script());
			switch (GodotLLVMMetadata::reference(script, names[name])) {
				case GodotLLVMMetadata::METHOD: return store_owned(f, dst, Callable(owner, names[name]));
				case GodotLLVMMetadata::SIGNAL: return store_owned(f, dst, Signal(owner, names[name]));
				default: break;
			}
		}
	}
	const Resolved *r = site_for(name);
	if (v.get_type() == Variant::DICTIONARY) {
		if (const Variant *item = VariantInternal::get_dictionary(&v)->getptr(names[name])) {
			return store_element(f, dst, *item);
		}
	}
	if (v.get_type() == Variant::COLOR && names[name] == SNAME("a")) {
		return store_inline(f, dst, double(VariantInternal::get_color(&v)->a));
	}
	Variant result;
	if (r && r->get && v.get_type() == r->type) {
		// A validated getter can reuse a typed temporary. Keep the copy
		// when the destination aliases the receiver or changes type.
		if (dst >> 28 == 6) {
			Variant &target = slot(f, dst);
			if (&target != &v && target.get_type() == r->result) {
				r->get(&v, &target);
				return f->error.is_empty() ? 0 : -1;
			}
		}
		VariantInternal::initialize(&result, r->result);
		r->get(&v, &result);
		return store(f, dst, result);
	}
	if (v.get_type() == Variant::OBJECT) {
		Object *obj = v.get_validated_object();
		const bool plain = obj && plain_property(obj, name, false);
		const Accessor *a = obj && (plain || canvas_properties[name]) ? property(obj, name) : nullptr;
		if (a && a->read_type != Variant::NIL) {
			if (plain) {
				return a->read(f, dst, obj);
			}
			ScriptInstance *script = obj->get_script_instance();
			// Preserve Object::get's script-first order. A script hook can
			// evict the cache entry or even free the original receiver.
			if (auto read = a->direct_get) {
				const ObjectID id = obj->get_instance_id();
				if (script->get(names[name], result)) {
					return store(f, dst, result);
				}
				return ObjectDB::get_instance(id) == obj ? read(f, dst, obj) : fail(f, "Freed property receiver.");
			}
		}
		// Variant::get_named would repeat the ObjectDB lookup here. No
		// script code has run on this branch, so the receiver is still valid.
		bool valid = false;
		if (obj) {
			result = obj->get(names[name], &valid);
		}
		return valid ? store_owned(f, dst, std::move(result)) : fail(f, "Cannot read " + String(names[name]));
	} else if (const BuiltinMember *a = member(v.get_type(), name); a && a->get) {
		VariantInternal::initialize(&result, a->value);
		a->get(&v, &result);
		return store(f, dst, result);
	}
	bool valid = false;
	result = v.get_named(names[name], valid);
	return valid ? store(f, dst, result) : fail(f, "Cannot read " + String(names[name]));
}
extern "C" int32_t godot_llvm_rt_set_named(Frame *f, Id base, Id src, Id name) {
	Variant &v = slot(f, base);
	const Variant *value = &slot(f, src);
	const Resolved *r = site_for(name);
	if (r && r->set && v.get_type() == r->type && value->get_type() == r->result) {
		r->set(&v, value);
		return 0;
	}
	if (v.get_type() == Variant::OBJECT) {
		Object *obj = v.get_validated_object();
		const bool plain = obj && plain_property(obj, name, true);
		const Accessor *a = obj && (plain || canvas_properties[name]) ? property(obj, name) : nullptr;
		if (a && a->write_type != Variant::NIL && a->write_type == value->get_type()) {
			if (plain) {
				a->write(obj, value);
				return 0;
			}
			ScriptInstance *script = obj->get_script_instance();
			if (auto write = a->direct_set) {
				const ObjectID id = obj->get_instance_id();
				const Variant copy = *value;
				if (script->set(names[name], copy)) {
					return 0;
				}
				if (ObjectDB::get_instance(id) != obj) {
					return fail(f, "Freed property receiver.");
				}
				write(obj, &copy);
				return 0;
			}
		}
		bool valid = false;
		if (obj) {
			obj->set(names[name], *value, &valid);
		}
		return valid ? 0 : fail(f, "Cannot write " + String(names[name]));
	} else if (const BuiltinMember *a = member(v.get_type(), name); a && a->set && a->value == value->get_type()) {
		a->set(&v, value);
		return 0;
	}
	bool valid = false;
	v.set_named(names[name], *value, valid);
	return valid ? 0 : fail(f, "Cannot write " + String(names[name]));
}
static Variant *static_slot(Frame *f, Id base, Id index) {
	if (base >> 28 == 1) {
		return f->function->get_script()->aot_static_slot(index);
	}
	// A script constant owns a reference. Never cache its storage pointer
	// across calls, reloads or changes to the static variable array.
	Variant &v = slot(f, base);
	Object *obj = base >> 28 == 3 && v.get_type() == Variant::OBJECT && VariantInternal::get_object_id(&v).is_ref_counted()
			? *VariantInternal::get_object(&v) : v.get_validated_object();
	GDScript *script = Object::cast_to<GDScript>(obj);
	return script ? script->aot_static_slot(index) : nullptr;
}
bool borrow_members(GDScriptInstance *self, const Field *fields, size_t n, void **out) {
	for (size_t i = 0; i < n; ++i) {
		const Field &field = fields[i];
		Variant *value = field.base >> 28 == 2 ? self->aot_member_slot(field.index) : nullptr;
		if (!value || uint32_t(value->get_type()) != field.type || (field.type > Variant::FLOAT && sizeof(real_t) != 4)) {
			return false;
		}
		out[i] = math_payload(*value, field.type);
	}
	return true;
}
extern "C" void *godot_llvm_rt_borrow(Frame *f, const GodotLLVM::Field *field) {
	switch (field->base >> 28) {
		case 1:
		case 3: {
			Variant *value = static_slot(f, field->base, field->index);
			return value && uint32_t(value->get_type()) == field->type ? math_payload(*value, field->type) : nullptr;
		}
		case 2:
			// An unused branch may refer to a field that is unavailable on
			// this receiver. Let the original path decide whether to report it.
			if (field->index >= uint32_t(f->member_count)) {
				return nullptr;
			}
			return godot_llvm_rt_payload(f, field->base | field->index, field->type);
		case 5:
			return godot_llvm_rt_field_payload(f, field->base, field->index, field->script, field->type);
		default:
			return nullptr;
	}
}

extern "C" int32_t godot_llvm_rt_get_static(Frame *f, Id dst, Id base, Id index) {
	Variant *value = static_slot(f, base, index);
	return value ? store(f, dst, *value) : fail(f, "Missing static variable.");
}
extern "C" int32_t godot_llvm_rt_set_static(Frame *f, Id src, Id base, Id index) {
	Variant *value = static_slot(f, base, index);
	if (!value) {
		return fail(f, "Missing static variable.");
	}
	*value = slot(f, src);
	return 0;
}
// STORE_GLOBAL is emitted only for autoload singletons. Their slot is
// reserved before instantiation and filled in place. Resolve on first use
// since activation precedes registration and editor indices may differ.
static _FORCE_INLINE_ const Variant *autoload_value(Id name) {
	auto *lang = GDScriptLanguage::get_singleton();
	uint32_t slot_plus_one = autoload_indices[name].get();
	if (unlikely(!slot_plus_one)) {
		const int *index = lang->get_global_map().getptr(names[name]);
		if (!index || *index < 0) {
			return nullptr;
		}
		slot_plus_one = uint32_t(*index) + 1;
		autoload_indices[name].set(slot_plus_one);
	}
	if (unlikely(slot_plus_one > uint32_t(lang->get_global_array_size()))) {
		return nullptr;
	}
	return &lang->get_global_array()[slot_plus_one - 1];
}

extern "C" int32_t godot_llvm_rt_autoload(Frame *f, Id dst, Id name) {
	const Variant *value = autoload_value(name);
	return value ? store(f, dst, *value) : fail(f, "Missing global " + String(names[name]));
}

extern "C" int32_t godot_llvm_rt_autoload_property(Frame *f, Id dst, Id receiver, Id name, Id property) {
	const Variant *value = autoload_value(name);
	if (!value) {
		return fail(f, "Missing global " + String(names[name]));
	}
	// Autoload Nodes are non-owning. Hold no pointers into the global array
	// across Object::get, which may call a script getter. A live temporary
	// must be overwritten normally to preserve destruction order.
	if (value->get_type() == Variant::OBJECT && !VariantInternal::get_object_id(value).is_ref_counted() &&
			slot(f, receiver).get_type() == Variant::NIL) {
		Object *obj = value->get_validated_object();
		bool valid = false;
		if (obj) {
			const Variant result = obj->get(names[property], &valid);
			return valid ? store(f, dst, result) : fail(f, "Cannot read " + String(names[property]));
		}
	}
	if (store(f, receiver, *value) < 0) {
		return -1;
	}
	return godot_llvm_rt_get_named(f, dst, receiver, property);
}

extern "C" int32_t godot_llvm_rt_global(Frame *f, Id dst, Id name) {
	const StringName &key = names[name];
	auto *lang = GDScriptLanguage::get_singleton();
	return lang->has_any_global_constant(key) ? store(f, dst, lang->get_any_global_constant(key)) : fail(f, "Missing global " + String(key));
}

static bool matches_object(Frame *f, const Variant &v, Id script, Id native) {
	bool freed;
	Object *obj = v.get_validated_object_with_check(freed);
	if (freed) {
		f->error = "Type check on a freed instance.";
	}
	if (!obj) {
		return false;
	}
	if (!script) {
		return obj->is_class(names[native]);
	}
	// Follow GDScriptDataType::is_type's SCRIPT check on the already validated object.
	Script *expected = Object::cast_to<Script>(slot(f, script).get_validated_object());
	ScriptInstance *instance = obj->get_script_instance();
	if (expected && instance) {
		for (Script *base = instance->get_script(); base; base = base->get_base_script().ptr()) {
			if (base == expected) {
				return true;
			}
		}
	}
	return false;
}

extern "C" int32_t godot_llvm_rt_test(Frame *f, Id dst, Id src, Id type, Id script, Id native) {
	const Variant &v = slot(f, src);
	return store(f, dst, type == Variant::OBJECT ? matches_object(f, v, script, native) : uint32_t(v.get_type()) == type);
}
extern "C" int32_t godot_llvm_rt_cast(Frame *f, Id dst, Id src, Id type, Id script, Id native) {
	const Variant &v = slot(f, src);
#ifdef DEBUG_ENABLED
	bool freed;
	v.get_validated_object_with_check(freed);
	if (freed) {
		return fail(f, "Trying to cast a freed object.");
	}
	if (type == Variant::OBJECT && v.get_type() != Variant::OBJECT && v.get_type() != Variant::NIL) {
		return fail(f, "Invalid cast: can't convert a non-object value to an object type.");
	}
#endif
	if (type == Variant::OBJECT) {
		// A temporary owns its RefCounted value. The self/class slots
		// can be borrowed and must keep the normal lifetime check.
		if (!script && src >> 28 == 6 && dst >> 28 == 6 && v.get_type() == Variant::OBJECT &&
				VariantInternal::get_object_id(&v).is_ref_counted()) {
			const Object *object = *VariantInternal::get_object(&v);
			return object && object->is_class(names[native]) ? store(f, dst, v) : store(f, dst, Variant());
		}
		return matches_object(f, v, script, native) ? store(f, dst, v) : store(f, dst, Variant());
	}
	return convert(f, slot(f, dst), v, type);
}
extern "C" int32_t godot_llvm_rt_assign_object(Frame *f, Id dst, Id src, Id type, Id script, Id native) {
	const Variant &v = slot(f, src);
	if (v.get_type() == Variant::NIL || (v.get_type() == Variant::OBJECT && !VariantInternal::get_object_id(&v).is_valid())
			|| matches_object(f, v, script, native)) {
		return store(f, dst, v);
	}
	return fail(f, "Incompatible object assignment.");
}

// The counter and its container/range bounds are consecutive compiler-owned
// locals. Keeping them in the frame also preserves nested iterators on await.
extern "C" int32_t godot_llvm_rt_iterate(Frame *f, Id base, Id dst, Id type, Id first) {
	Variant &counter = slot(f, base);
	const Variant &values = slot(f, base + 1);
	if (values.get_type() == Variant::DICTIONARY) {
		const Dictionary &map = *VariantInternal::get_dictionary(&values);
		const Variant *key = map.next(first ? nullptr : &counter);
		if (!key) {
			return 0;
		}
		counter = *key;
		return convert(f, slot(f, dst), counter, type) == 0 ? 1 : -1;
	}
	if (values.get_type() == Variant::ARRAY && (first || counter.get_type() == Variant::INT)) {
		// Reacquire on every step. The previous loop body could have mutated
		// or resized the array, or yielded control to a different script.
		const Array &array = *VariantInternal::get_array(&values);
		const int64_t i = first ? 0 : *VariantInternal::get_int(&counter) + 1;
		if (i >= array.size()) {
			return 0;
		}
		if (first) {
			VariantInternal::initialize(&counter, Variant::INT);
		}
		*VariantInternal::get_int(&counter) = i;
		const Variant &item = array.get(int(i));
		if (!type || type == item.get_type()) {
			return store_element(f, dst, item) == 0 ? 1 : -1;
		}
		return convert(f, slot(f, dst), Variant(item), type) == 0 ? 1 : -1;
	}
	if (packed(values) && (first || counter.get_type() == Variant::INT)) {
		// Reacquire after each body. A method call or await can resize the array.
		return with_packed(values, [&](const auto &array) -> int32_t {
			using T = std::decay_t<decltype(*array.ptr())>;
			const int64_t i = first ? 0 : *VariantInternal::get_int(&counter) + 1;
			if (i >= array.size()) {
				return 0;
			}
			if (first) {
				VariantInternal::initialize(&counter, Variant::INT);
			}
			*VariantInternal::get_int(&counter) = i;
			if (!type || type == GetTypeInfo<T>::VARIANT_TYPE) {
				return store_packed(f, dst, array[i]) == 0 ? 1 : -1;
			}
			return convert(f, slot(f, dst), Variant(array[i]), type) == 0 ? 1 : -1;
		});
	}
	if (values.get_type() == Variant::INT && (!type || type == Variant::INT) && (first || counter.get_type() == Variant::INT)) {
		const int64_t limit = *VariantInternal::get_int(&values);
		int64_t index = 0;
		if (first) {
			VariantInternal::initialize(&counter, Variant::INT);
			*VariantInternal::get_int(&counter) = 0;
			if (limit <= 0) {
				return 0;
			}
		} else {
			index = *VariantInternal::get_int(&counter);
			if (index >= limit || index + 1 >= limit) {
				return 0;
			}
			*VariantInternal::get_int(&counter) = ++index;
		}
		return store_inline(f, dst, index) == 0 ? 1 : -1;
	}
	bool valid = false;
	bool more = first ? values.iter_init(counter, valid) : values.iter_next(counter, valid);
	if (!valid) {
		return fail(f, "Invalid iterator.");
	}
	if (!more) {
		return 0;
	}
	const Variant item = values.iter_get(counter, valid);
	if (!valid) {
		return fail(f, "Invalid iteration value.");
	}
	return convert(f, slot(f, dst), item, type) == 0 ? 1 : -1;
}
extern "C" int32_t godot_llvm_rt_range(Frame *f, Id base, Id dst, Id type, Id first) {
	const int64_t limit = slot(f, base + 2);
	const int64_t step = slot(f, base + 3);
	int64_t n = slot(f, first ? base + 1 : base);
	if (!first) {
		if ((step > 0 && n > INT64_MAX - step) || (step < 0 && n < INT64_MIN - step)) {
			return 0;
		}
		n += step;
	}
	if (step > 0 ? n >= limit : step == 0 || n <= limit) {
		return 0;
	}
	slot(f, base) = n;
	return convert(f, slot(f, dst), n, type) == 0 ? 1 : -1;
}

static Variant script_ref(Frame *f, Id script) {
	return script ? slot(f, script) : Variant(static_cast<Script *>(nullptr));
}

extern "C" int32_t godot_llvm_rt_check_container(Frame *f, Id dst, Id src, Id assign, Id type, Id key, Id value,
		Id key_script, Id value_script, Id key_class, Id value_class) {
	const Variant &v = slot(f, src);
	bool matches = false;
	if (type == Variant::ARRAY && v.get_type() == Variant::ARRAY) {
		const Array &a = *VariantInternal::get_array(&v);
		matches = a.get_typed_builtin() == key && a.get_typed_class_name() == names[key_class]
				&& a.get_typed_script() == script_ref(f, key_script);
	} else if (type == Variant::DICTIONARY && v.get_type() == Variant::DICTIONARY) {
		const Dictionary &d = *VariantInternal::get_dictionary(&v);
		matches = d.get_typed_key_builtin() == key && d.get_typed_key_class_name() == names[key_class]
				&& d.get_typed_key_script() == script_ref(f, key_script) && d.get_typed_value_builtin() == value
				&& d.get_typed_value_class_name() == names[value_class] && d.get_typed_value_script() == script_ref(f, value_script);
	}
	if (assign) {
		return matches ? store(f, dst, v) : fail(f, "Incompatible container assignment.");
	}
	return store(f, dst, matches);
}

extern "C" int32_t godot_llvm_rt_container(Frame *f, Id dst, Id dict, Id key, Id value,
		Id key_script, Id value_script, Id key_class, Id value_class, const Id *args, Id n) {
	if (!dict) {
		Array result;
		// Untyped literals accept every element. Typed arrays still
		// validate each insertion and perform implicit conversions.
		if (key) {
			result.set_typed(key, names[key_class], script_ref(f, key_script));
			result.reserve(n);
			for (Id i = 0; i < n; ++i) {
				result.push_back(slot(f, args[i]));
			}
		} else {
			if (result.resize(n) != OK) {
				return fail(f, "Cannot allocate array literal.");
			}
			for (Id i = 0; i < n; ++i) {
				result[i] = slot(f, args[i]);
			}
		}
		return store(f, dst, result);
	}
	Dictionary result;
	if (key || value) {
		result.set_typed(key, names[key_class], script_ref(f, key_script), value, names[value_class], script_ref(f, value_script));
	}
	for (Id i = 0; i + 1 < n; i += 2) {
		result[slot(f, args[i])] = slot(f, args[i + 1]);
	}
	return store(f, dst, result);
}

static int32_t call_failure(Frame *f, const String &method, const Callable::CallError &error) {
	return fail(f, "Call to " + method + " failed (error " + itos(error.error) + ", argument " + itos(error.argument) + ").");
}

struct Arguments {
	// Most Godot calls need only a handful of pointers. Keep the unbounded
	// fallback for varargs and generated constructors.
	const Variant *local[8];
	LocalVector<const Variant *> overflow;
	const Variant **values = local;
	Variant result;
	Callable::CallError error;
	Arguments(Frame *f, const Id *args, Id n) {
		if (n > std::size(local)) {
			overflow.resize(n);
			values = overflow.ptr();
		}
		for (Id i = 0; i < n; ++i) {
			values[i] = &slot(f, args[i]);
		}
	}

	bool exact(const Resolved &site, Id n) const {
		if (int(n) != site.arguments.size()) {
			return false;
		}
		for (Id i = 0; i < n; ++i) {
			if (values[i]->get_type() != site.arguments[i]) {
				return false;
			}
		}
		return true;
	}

	// Godot validated calls do not perform arity checks or supply defaults.
	// Keep conversions, varargs and unexpected receivers on the regular path.
	bool invoke(Frame *f, Id dst, Variant *receiver, const Resolved &site, Id n) {
		const Id count = site.arguments.size();
		if (!site.method || (!receiver && !site.is_static) || n > count ||
				count - n > site.defaults.size() || (count > n && count > std::size(local))) {
			return false;
		}
		for (Id i = 0; i < count; ++i) {
			if (i >= n) {
				values[i] = &site.defaults[site.defaults.size() - (count - i)];
			}
			const Variant::Type expected = site.arguments[i];
			if (expected != values[i]->get_type() && !(expected == Variant::NIL &&
					(site.type == Variant::ARRAY || site.type == Variant::DICTIONARY))) {
				return false;
			}
		}
		// Math methods have no script callbacks. A distinct pretyped
		// temporary can receive the result without a second Variant copy.
		if (dst >> 28 == 6 && site.type >= Variant::VECTOR2 && site.type <= Variant::COLOR &&
				site.result != Variant::NIL && site.result <= Variant::COLOR && site.result != Variant::STRING) {
			Variant *out = &slot(f, dst);
			bool separate = out != receiver && out->get_type() == site.result;
			for (Id i = 0; separate && i < n; ++i) {
				separate = out != values[i];
			}
			if (separate) {
				site.method(receiver, values, count, out);
				return true;
			}
		}
		VariantInternal::initialize(&result, site.result);
		site.method(receiver, values, count, &result);
		store_owned(f, dst, std::move(result));
		return true;
	}

	int32_t failure(Frame *f, const String &method) const {
		return call_failure(f, method, error);
	}

	int32_t finish(Frame *f, Id dst, const StringName &method) {
		return error.error == Callable::CallError::CALL_OK ? store_owned(f, dst, std::move(result)) : failure(f, method);
	}
};

extern "C" int32_t godot_llvm_rt_construct(Frame *f, Id dst, Id type, const Id *args, Id n) {
	if (n == 1) {
		const Variant &v = slot(f, args[0]);
		if (type == Variant::FLOAT && v.get_type() == Variant::INT) {
			return store_inline(f, dst, double(*VariantInternal::get_int(&v)));
		}
		if (type == Variant::INT && v.get_type() == Variant::FLOAT) {
			const double x = *VariantInternal::get_float(&v);
			// Non-finite and out-of-range conversions belong to Godot.
			if (x >= -0x1p63 && x < 0x1p63) {
				return store_inline(f, dst, int64_t(x));
			}
		}
	}
	if (n == 2 && (type == Variant::RECT2 || type == Variant::COLOR || type == Variant::VECTOR2)) {
		const Variant &x = slot(f, args[0]), &y = slot(f, args[1]);
		if (type == Variant::RECT2 && x.get_type() == Variant::VECTOR2 && y.get_type() == Variant::VECTOR2) {
			return store_inline(f, dst, Rect2(*VariantInternal::get_vector2(&x), *VariantInternal::get_vector2(&y)));
		}
		if (type == Variant::COLOR && x.get_type() == Variant::COLOR && numeric(y)) {
			return store_inline(f, dst, Color(*VariantInternal::get_color(&x), number(y)));
		}
		if (type == Variant::VECTOR2 && numeric(x) && numeric(y)) {
			return store_inline(f, dst, Vector2(number(x), number(y)));
		}
	}
	if (type == Variant::COLOR && (n == 3 || n == 4)) {
		const Variant &r = slot(f, args[0]), &g = slot(f, args[1]), &b = slot(f, args[2]);
		const Variant *alpha = n == 4 ? &slot(f, args[3]) : nullptr;
		if (numeric(r) && numeric(g) && numeric(b) && (!alpha || numeric(*alpha))) {
			return store_inline(f, dst, Color(number(r), number(g), number(b), alpha ? number(*alpha) : 1.0));
		}
	}
	Arguments a(f, args, n);
	Variant::construct(Variant::Type(type), a.result, a.values, n, a.error);
	if (a.error.error != Callable::CallError::CALL_OK) {
		return a.failure(f, Variant::get_type_name(Variant::Type(type)));
	}
	return store_owned(f, dst, std::move(a.result));
}
// A subclass can override a method even when its declared receiver is
// statically typed. Traced calls retain the normal adapter and its events.
extern "C" int32_t godot_llvm_rt_exact_script(Frame *f, Id base, Id expected) {
	static const bool tracing = OS::get_singleton()->get_environment("GODOT_LLVM_TRACE") == "1";
	Object *obj = base ? slot(f, base).get_validated_object() : owner_of(f);
	if (tracing || !obj || !obj->get_script_instance()) {
		return 0;
	}
	auto *script = Object::cast_to<GDScript>(obj->get_script_instance()->get_script());
	if (!script || !script->is_script_valid()) {
		return 0;
	}
	return expected ? script->get_fully_qualified_name() == String(names[expected - 1]) : script == f->function->get_script();
}

// Like Array::min/max, retain the first item on ties and unordered comparisons.
// Typed numeric arrays admit no callbacks while the storage is borrowed.
template <typename T>
static int32_t extrema(Frame *f, Id dst, const Array &array, bool maximum) {
	auto it = array.begin();
	const auto end = array.end();
	if (it == end) {
		return store(f, dst, Variant());
	}
	T best = VariantInternalAccessor<T>::get(&*it);
	for (++it; it != end; ++it) {
		const T v = VariantInternalAccessor<T>::get(&*it);
		if (maximum ? v > best : v < best) {
			best = v;
		}
	}
	return store_inline(f, dst, best);
}

// A short literal like append_array([x, y, z, w]) otherwise constructs
// a second packed buffer. Validate the entire input before mutating dst.
template <class T>
static bool append_literal(Vector<T> &dst, const Array &src) {
	T values[8];
	if (src.size() > int(std::size(values))) {
		return false;
	}
	for (int i = 0; i < src.size(); ++i) {
		const Variant &item = src.get(i);
		if (item.get_type() != GetTypeInfo<T>::VARIANT_TYPE) {
			return false;
		}
		values[i] = VariantInternalAccessor<T>::get(&item);
	}
	dst.append_array(Span<T>(values, src.size()));
	return true;
}

static int64_t array_find(const Array &array, const Variant &needle) {
	// A live RefCounted can only compare equal to the same instance. Its
	// full ID includes the generation, so stale entries cannot match.
	if (!array.is_typed() && needle.is_ref_counted() && needle.get_validated_object()) {
		const ObjectID id = VariantInternal::get_object_id(&needle);
		int index = 0;
		for (const Variant &item : array) {
			if (item.get_type() == Variant::OBJECT && VariantInternal::get_object_id(&item) == id) {
				return index;
			}
			index++;
		}
		return -1;
	}
	return array.find(needle);
}

// Keep the large packed-array and math dispatch off the small-call path.
static _NO_INLINE_ int32_t call_builtin(Frame *f, Id dst, Variant &target, Id method, const Resolved *r, const Id *args, Id n) {
	if (packed(target)) {
		const MethodOp op = method_ops[method];
		if (!n && (op == MethodOp::SIZE || op == MethodOp::EMPTY)) {
			const int64_t size = with_packed(target, [](const auto &array) { return array.size(); });
			return op == MethodOp::SIZE ? store_inline(f, dst, size) : store_inline(f, dst, size == 0);
		}
		if (n == 2 && op == MethodOp::ENCODE16 && target.get_type() == Variant::PACKED_BYTE_ARRAY) {
			const Variant &offset = slot(f, args[0]), &value = slot(f, args[1]);
			if (offset.get_type() == Variant::INT && value.get_type() == Variant::INT) {
				PackedByteArray &bytes = *VariantInternal::get_byte_array(&target);
				const int64_t i = *VariantInternal::get_int(&offset);
				if (i >= 0 && i <= int64_t(bytes.size()) - 2) {
					encode_uint16(uint16_t(*VariantInternal::get_int(&value)), bytes.ptrw() + i);
					return store(f, dst, Variant());
				}
			}
		}
		if (n == 1 && op == MethodOp::APPEND_ARRAY) {
			const Variant &src = slot(f, args[0]);
			if (src.get_type() == Variant::ARRAY && with_packed(target, [&](auto &array) {
				return append_literal(array, *VariantInternal::get_array(&src));
			})) {
				return store(f, dst, Variant());
			}
		}
		if (n == 1 && op == MethodOp::APPEND) {
			const Variant &item = slot(f, args[0]);
			bool result = false;
			const bool matched = with_packed(target, [&](auto &array) {
				using T = std::decay_t<decltype(*array.ptr())>;
				if (item.get_type() != GetTypeInfo<T>::VARIANT_TYPE) {
					return false;
				}
				result = array.append(VariantInternalAccessor<T>::get(&item));
				return true;
			});
			if (matched) {
				return store_inline(f, dst, result);
			}
		}
	}
	if (target.get_type() == Variant::RECT2 && !n && names[method] == SNAME("get_center")) {
		return store_inline(f, dst, VariantInternal::get_rect2(&target)->get_center());
	}
	if (target.get_type() == Variant::VECTOR2 && n == 2 && names[method] == SNAME("clamp")) {
		const Variant &lo = slot(f, args[0]), &hi = slot(f, args[1]);
		if (lo.get_type() == Variant::VECTOR2 && hi.get_type() == Variant::VECTOR2) {
			return store_inline(f, dst, VariantInternal::get_vector2(&target)->clamp(*VariantInternal::get_vector2(&lo), *VariantInternal::get_vector2(&hi)));
		}
	}
	if (target.get_type() == Variant::COLOR && n == 2 && names[method] == SNAME("lerp")) {
		const Variant &to = slot(f, args[0]), &weight = slot(f, args[1]);
		if (to.get_type() == Variant::COLOR && weight.get_type() == Variant::FLOAT) {
			return store_inline(f, dst, VariantInternal::get_color(&target)->lerp(*VariantInternal::get_color(&to), *VariantInternal::get_float(&weight)));
		}
	}
	if (target.get_type() == Variant::ARRAY) {
		Array &array = *VariantInternal::get_array(&target);
		const MethodOp op = method_ops[method];
		if (n == 0) {
			switch (op) {
				case MethodOp::SIZE: return store_inline(f, dst, int64_t(array.size()));
				case MethodOp::EMPTY: return store_inline(f, dst, array.is_empty());
				case MethodOp::DUPLICATE: return store(f, dst, array.duplicate());
				case MethodOp::MIN:
				case MethodOp::MAX:
					if (array.get_typed_builtin() == Variant::FLOAT) {
						return extrema<double>(f, dst, array, op == MethodOp::MAX);
					}
					if (array.get_typed_builtin() == Variant::INT) {
						return extrema<int64_t>(f, dst, array, op == MethodOp::MAX);
					}
					break;
				default: break;
			}
		} else if (op == MethodOp::FIND && n == 1) {
			return store_inline(f, dst, array_find(array, slot(f, args[0])));
		} else if (op == MethodOp::APPEND && n == 1 && !array.is_read_only()) {
			const Variant &item = slot(f, args[0]);
			// push_back performs the native class and script checks for Object elements.
			if (!array.is_typed() || array.get_typed_builtin() == item.get_type()) {
				array.push_back(item);
				return store(f, dst, Variant());
			}
		}
	}
	Arguments a(f, args, n);
	if ((!r || r->type != target.get_type()) && native_builtin(target.get_type())) {
		r = builtin_methods.getptr(method_key(target.get_type(), method));
	}
	if (r && target.get_type() == r->type && a.invoke(f, dst, &target, *r, n)) {
		return f->error.is_empty() ? 0 : -1;
	}
	const StringName &name = names[method];
	target.callp(name, a.values, n, a.result, a.error);
	return a.finish(f, dst, name);
}

// Compute the string before writing the destination, which may alias an operand.
static int32_t store_string(Frame *f, Id dst, String value) {
	if (dst >> 28 != 7) {
		Variant &out = slot(f, dst);
		if (out.get_type() != Variant::STRING) {
			VariantInternal::initialize(&out, Variant::STRING);
		}
		*VariantInternal::get_string(&out) = std::move(value);
	}
	return f->error.is_empty() ? 0 : -1;
}

extern "C" int32_t godot_llvm_rt_call(Frame *f, Id dst, Id base, Id method, const Id *args, Id n) {
	Variant &target = slot(f, base);
	const Resolved *r = site_for(method);
	const MethodOp op = method_ops[method];
	if (op == MethodOp::NEW && !n && target.get_type() == Variant::OBJECT && VariantInternal::get_object_id(&target).is_ref_counted()) {
		// The slot holds a reference to the class constant. Object::callp would
		// reach the same bound method through the class's member table.
		if (auto *native = Object::cast_to<GDScriptNativeClass>(*VariantInternal::get_object(&target))) {
			return store_owned(f, dst, native->_new());
		}
	}
	// Longer calls keep the general argument buffer and Godot's vararg binding.
	if (n <= 2 && (target.get_type() == Variant::OBJECT || target.get_type() == Variant::CALLABLE || target.get_type() == Variant::SIGNAL)) {
		const Variant *values[2];
		if (n > 0) {
			values[0] = &slot(f, args[0]);
		}
		if (n > 1) {
			values[1] = &slot(f, args[1]);
		}
		Callable::CallError error;
#ifndef DEBUG_ENABLED
		// Leave debug lifetime checks to Variant::callp. Release can pass the
		// receiver directly to Object's virtual call, including overrides.
		if (target.get_type() == Variant::OBJECT) {
			if (Object *obj = *VariantInternal::get_object(&target)) {
				Variant result = obj->callp(names[method], values, n, error);
				return error.error == Callable::CallError::CALL_OK ? store_owned(f, dst, std::move(result)) : call_failure(f, names[method], error);
			}
		}
#endif
		Variant result;
		if (target.get_type() == Variant::CALLABLE && op == MethodOp::CALL) {
			VariantInternal::get_callable(&target)->callp(values, n, result, error);
		} else if (target.get_type() == Variant::CALLABLE && op == MethodOp::CALL_DEFERRED) {
			VariantInternal::get_callable(&target)->call_deferredp(values, n);
		} else if (target.get_type() == Variant::SIGNAL && op == MethodOp::EMIT) {
			VariantInternal::get_signal(&target)->emit(values, n);
		} else if (target.get_type() == Variant::SIGNAL && op == MethodOp::IS_CONNECTED && n == 1 && values[0]->get_type() == Variant::CALLABLE) {
			return store_inline(f, dst, VariantInternal::get_signal(&target)->is_connected(*VariantInternal::get_callable(values[0])));
		} else if (target.get_type() == Variant::SIGNAL && op == MethodOp::CONNECT && n >= 1 && values[0]->get_type() == Variant::CALLABLE &&
				(n == 1 || values[1]->get_type() == Variant::INT)) {
			const uint32_t flags = n == 2 ? uint32_t(*VariantInternal::get_int(values[1])) : 0;
			return store_inline(f, dst, int64_t(VariantInternal::get_signal(&target)->connect(*VariantInternal::get_callable(values[0]), flags)));
		} else if (target.get_type() == Variant::SIGNAL && op == MethodOp::DISCONNECT && n == 1 && values[0]->get_type() == Variant::CALLABLE) {
			VariantInternal::get_signal(&target)->disconnect(*VariantInternal::get_callable(values[0]));
		} else if (target.get_type() == Variant::CALLABLE && op == MethodOp::BIND) {
			// The new Callable exists before the store replaces an aliasing slot.
			return store_owned(f, dst, VariantInternal::get_callable(&target)->bindp(values, n));
		} else {
			// Object receivers keep Godot's normal script dispatch, including overrides.
			target.callp(names[method], values, n, result, error);
		}
		return error.error == Callable::CallError::CALL_OK ? store_owned(f, dst, std::move(result)) : call_failure(f, names[method], error);
	}
	if (target.get_type() == Variant::STRING) {
		const String &text = *VariantInternal::get_string(&target);
		if (!n) {
			if (op == MethodOp::STRIP_EDGES) {
				return store_string(f, dst, text.strip_edges());
			}
			if (op == MethodOp::EMPTY) {
				return store_inline(f, dst, text.is_empty());
			}
		} else if (n == 1) {
			const Variant &arg = slot(f, args[0]);
			if (arg.get_type() == Variant::STRING) {
				const String &value = *VariantInternal::get_string(&arg);
				switch (op) {
					case MethodOp::BEGINS_WITH: return store_inline(f, dst, text.begins_with(value));
					case MethodOp::TRIM_PREFIX: return store_string(f, dst, text.trim_prefix(value));
					case MethodOp::PATH_JOIN: return store_string(f, dst, text.path_join(value));
					default: break;
				}
			}
		} else if (op == MethodOp::REPLACE && n == 2) {
			const Variant &from = slot(f, args[0]), &to = slot(f, args[1]);
			if (from.get_type() == Variant::STRING && to.get_type() == Variant::STRING) {
				return store_string(f, dst, text.replace(*VariantInternal::get_string(&from), *VariantInternal::get_string(&to)));
			}
		}
	} else if (target.get_type() == Variant::DICTIONARY) {
		Dictionary &map = *VariantInternal::get_dictionary(&target);
		if (!n && op == MethodOp::KEYS) {
			return store_owned(f, dst, map.keys());
		}
		if (n == 2 && op == MethodOp::GET) {
			return store_owned(f, dst, map.get(slot(f, args[0]), slot(f, args[1])));
		}
		if (n == 1 && op == MethodOp::MERGE && !map.is_read_only()) {
			const Variant &other = slot(f, args[0]);
			if (other.get_type() == Variant::DICTIONARY) {
				map.merge(*VariantInternal::get_dictionary(&other));
				return store(f, dst, Variant());
			}
		}
	}
	return call_builtin(f, dst, target, method, r, args, n);
}

// A recursive edge yields to run_recursive after publishing all LLVM locals.
// The dispatcher owns the argument copies, so growing its stack cannot
// invalidate an argument and assignments such as f(b, a) run in parallel.
struct RecursiveFrame : Frame {
	GDScriptFunction *next = nullptr;
	Id dst = 0, pc = 0;
	LocalVector<Variant> inputs;

	explicit RecursiveFrame(Frame &root) : Frame(root) {}

	bool can_drop_container(const Variant &value) const {
		for (const Variant &input : inputs) {
			if (input.identity_compare(value)) {
				return true;
			}
		}
		// A for-loop can leave a temporary list of neighbors in a slot.
		// A native Node array cannot own its elements. A script-typed
		// array can also hold the last reference to the script itself.
		if (value.get_type() != Variant::ARRAY) {
			return false;
		}
		const Array &items = *VariantInternal::get_array(&value);
		if (items.is_typed()) {
			const ContainerType &type = items.get_element_type();
			return type.variant_type < Variant::OBJECT || (type.variant_type == Variant::OBJECT &&
					type.script.is_null() && ClassDB::is_parent_class(type.class_name, SNAME("Node")));
		}
		for (const Variant &item : items) {
			if (item.get_type() > Variant::OBJECT || item.is_ref_counted()) {
				return false;
			}
		}
		return true;
	}

	bool can_reuse() const {
		if (!(pc & RECURSIVE_STEP) || next != function) {
			return false;
		}
		// Dropping the last reference before the nested call could run a
		// destructor early. Retain the continuation in that case.
		for (int i = GDScriptFunction::FIXED_ADDRESSES_MAX; i < function->get_max_stack_size(); ++i) {
			const Variant &v = stack[i];
			switch (v.get_type()) {
				case Variant::OBJECT:
					// Uses the ObjectID flag, including for previously freed nodes.
					if (v.is_ref_counted()) {
						return false;
					}
					break;
				case Variant::CALLABLE:
				case Variant::SIGNAL:
					return false;
				case Variant::ARRAY:
				case Variant::DICTIONARY:
					if (!can_drop_container(v)) {
						return false;
					}
					break;
				default: break;
			}
		}
		return true;
	}
};

extern "C" int32_t godot_llvm_rt_recurse(Frame *f, Id dst, Id base, Id method, Id pc, const Id *args, Id n) {
	auto fallback = [&]() { return godot_llvm_rt_call(f, dst, base, method, args, n); };
	GDScript *script = f->function->get_script();
	if (script != f->script || bool(base) != f->function->is_static() ||
			(!base && (!owner_of(f) || f->instance->get_script() != script || !script->is_script_valid()))) {
		return fallback();
	}
	const auto *target = script->get_member_functions().getptr(names[method]);
	if (!target || (*target)->is_static() != bool(base) || (*target)->get_argument_count() != int(n) ||
			!GodotLLVMMetadata::body(*target)) {
		return fallback();
	}
	for (Id i = 0; i < n; ++i) {
		if (!GodotLLVMMetadata::accepts(*target, i, slot(f, args[i]))) {
			return fallback();
		}
	}
	auto &frame = *static_cast<RecursiveFrame *>(f);
	frame.next = *target;
	frame.dst = dst;
	frame.pc = pc;
	frame.inputs.resize(n);
	for (Id i = 0; i < n; ++i) {
		frame.inputs[i] = slot(f, args[i]);
	}
	return 1;
}

int32_t run_recursive(Frame &root) {
	static const bool report = OS::get_singleton()->get_environment("GODOT_LLVM_TRACE_RECURSION") == "1";
	uint64_t reused = 0, saved = 0;
	Id peak = 0;
	struct Continuation {
		GDScriptFunction *function;
		Id dst, pc;
		int line;
		uint64_t returns;
	};
	LocalVector<Continuation> callers;
	LocalVector<Variant> values;
	RecursiveFrame frame(root);
	Id pc = 0;
	// Frame tracing reports logical returns in order, even after reuse.
	uint64_t returns = 1;
	constexpr int fixed = GDScriptFunction::FIXED_ADDRESSES_MAX;
	for (;;) {
		const int32_t status = GodotLLVMMetadata::body(frame.function)(static_cast<Frame *>(&frame), pc | RECURSIVE_STEP);
		if (status == -2) {
			if (frame.can_reuse()) {
				if (report) {
					++reused;
				}
				++returns;
				// The argument moves below overwrite the parameter slots.
				for (int i = fixed + frame.inputs.size(); i < frame.function->get_max_stack_size(); ++i) {
					frame.stack[i] = Variant();
				}
			} else {
				const Id start = values.size();
				const Id size = frame.next->get_max_stack_size();
				if (size > UINT32_MAX / sizeof(Variant) - start) {
					return fail(&root, "Recursive frame stack exhausted.");
				}
				callers.push_back({ frame.function, frame.dst, frame.pc & ~RECURSIVE_STEP, frame.line, returns });
				if (report) {
					++saved;
					peak = MAX(peak, callers.size());
				}
				returns = 1;
				values.resize(start + size);
				frame.stack = values.ptr() + start;
				frame.stack[GDScriptFunction::ADDR_STACK_SELF] = root.stack[GDScriptFunction::ADDR_STACK_SELF];
				frame.stack[GDScriptFunction::ADDR_STACK_CLASS] = root.stack[GDScriptFunction::ADDR_STACK_CLASS];
			}
			frame.function = frame.next;
			for (Id i = 0; i < frame.inputs.size(); ++i) {
				frame.stack[fixed + i] = std::move(frame.inputs[i]);
			}
			GodotLLVMMetadata::init_temporaries(frame.function, frame.stack);
			pc = 0;
			continue;
		}
		if (status == 0) {
			trace(frame.function, returns);
		}
		if (callers.is_empty()) {
			if (report) {
				print_line(vformat("godot-llvm recursion %s reused=%d saved=%d peak=%d", root.function->get_name(), reused, saved, peak));
			}
			root.error = frame.error;
			return status;
		}
		if (status < 0 || !frame.error.is_empty()) {
			_err_print_error(String(frame.function->get_name()).utf8().get_data(), String(frame.function->get_source()).utf8().get_data(),
					frame.line, frame.error.utf8().get_data(), false, ERR_HANDLER_SCRIPT);
			frame.result = GDScriptHelper::construct_empty_value_for_data_type(frame.function->aot_result_type());
			frame.error = String();
		}
		const Continuation caller = callers[callers.size() - 1];
		callers.resize(callers.size() - 1);
		values.resize(values.size() - frame.function->get_max_stack_size());
		frame.function = caller.function;
		frame.stack = callers.is_empty() ? root.stack : values.ptr() + values.size() - frame.function->get_max_stack_size();
		frame.line = caller.line;
		returns = caller.returns;
		pc = caller.pc;
		store_owned(&frame, caller.dst, std::move(frame.result));
		frame.result = Variant();
	}
}

// Release-only static self calls. The class slot identifies the declaring
// script. Preserve normal dispatch for traced calls and every explicit arm.
extern "C" int32_t godot_llvm_rt_recursive(Frame *f, Id dst, Id arg, Id method, Id low, Id high) {
	static const bool tracing = OS::get_singleton()->get_environment("GODOT_LLVM_TRACE") == "1";
	const Variant &value = slot(f, arg);
	const uint64_t types = low | (uint64_t(high) << 24);
	if (!tracing && !(types & (uint64_t(1) << value.get_type()))) {
		return store_element(f, dst, value);
	}
	return godot_llvm_rt_call(f, dst, 1u << 28, method, &arg, 1);
}

// A subclass can replace the recursive call even when entering the
// original implementation through super. Revalidate self at each leaf.
extern "C" int32_t godot_llvm_rt_recursive_self(Frame *f, Id dst, Id arg, Id method, Id low, Id high) {
	const Variant &value = slot(f, arg);
	const uint64_t types = low | (uint64_t(high) << 24);
	if (!(types & (uint64_t(1) << value.get_type())) && godot_llvm_rt_exact_script(f, 0, 0)) {
		return store_element(f, dst, value);
	}
	return godot_llvm_rt_call(f, dst, 0, method, &arg, 1);
}

extern "C" int32_t godot_llvm_rt_dict_method(Frame *f, Id dst, Id base, Id op, Id method, Id shape, const Id *args, Id n) {
	const Variant &v = slot(f, base);
	if (v.get_type() != Variant::DICTIONARY) {
		return godot_llvm_rt_call(f, dst, base, method, args, n);
	}
	const Dictionary &map = *VariantInternal::get_dictionary(&v);
	if (op == 3) {
		return store_inline(f, dst, int64_t(map.size()));
	}
	if (op == 4) {
		return store_inline(f, dst, map.is_empty());
	}
	const Variant &key = slot(f, args[0]);
	if (op == 1) {
		return store_inline(f, dst, map.has(key));
	}
	if (key.get_type() == ((shape >> 8) & 255)) {
		if (const Variant *hit = map.getptr(key)) {
			return store_item(f, dst, *hit, shape);
		}
		const Variant fallback = n == 2 ? slot(f, args[1]) : Variant();
		return store(f, dst, fallback);
	}
	const Variant value = map.get(key, n == 2 ? slot(f, args[1]) : Variant());
	return store(f, dst, value);
}

extern "C" int32_t godot_llvm_rt_builtin_static(Frame *f, Id dst, Id type, Id method, const Id *args, Id n) {
	Arguments a(f, args, n);
	const StringName &name = names[method];
	if (const Resolved *r = builtin_methods.getptr(method_key(Variant::Type(type), method))) {
		if (a.invoke(f, dst, nullptr, *r, n)) {
			return f->error.is_empty() ? 0 : -1;
		}
	}
	Variant::call_static(Variant::Type(type), name, a.values, n, a.result, a.error);
	return a.finish(f, dst, name);
}
// Only compiler-resolved method binds enter this switch. A dynamic receiver
// calling a script method of the same name must go through Object::callp.
// ShaderMaterial is RefCounted. The Variant holds a strong reference, so
// loading it needs no ObjectDB lock. The editor interned the literal name.
extern "C" int32_t godot_llvm_rt_shader_parameter(Frame *f, Id base, Id name, Id src) {
	Variant &v = slot(f, base);
	if (v.get_type() == Variant::OBJECT && VariantInternal::get_object_id(&v).is_ref_counted()) {
		if (auto *material = Object::cast_to<ShaderMaterial>(*VariantInternal::get_object(&v))) {
			material->set_shader_parameter(names[name], slot(f, src));
			return f->error.is_empty() ? 0 : -1;
		}
	}
	return fail(f, "Invalid ShaderMaterial receiver.");
}

extern "C" int32_t godot_llvm_rt_theme_font(Frame *f, Id dst, Id base, Id key, Id size) {
	auto *control = Object::cast_to<Control>(slot(f, base).get_validated_object());
	if (!control) {
		return fail(f, "Invalid Control receiver.");
	}
	return size ? store_inline(f, dst, int64_t(control->get_theme_font_size(names[key])))
				: store_owned(f, dst, control->get_theme_font(names[key]));
}

// Cache only the conversion, never a Node. Always resolve against the current
// tree. Return by value so callbacks can replace a cache entry during lookup.
struct PathEntry {
	String text;
	NodePath path;
};
static std::array<PathEntry, 64> node_paths;

// Only immutable script literals on the main thread use the cache. PCRE2
// programs are copied, so clear() and compile() affect only their receiver.
static RegEx::CompiledPattern *patterns = nullptr;
static constexpr uint32_t PATTERN_COUNT = 32;

static Error compile_pattern(RegEx &regex, Id address, const String &pattern) {
	if (address >> 28 != 3 || pattern.length() > 1024 || !Thread::is_main_thread()) {
		return regex.compile(pattern);
	}
	if (!patterns) {
		patterns = memnew_arr(RegEx::CompiledPattern, PATTERN_COUNT);
	}
	return regex.compile_cached(pattern, patterns[pattern.hash() % PATTERN_COUNT]);
}

void clear_call_caches() {
	if (patterns) {
		memdelete_arr(patterns);
		patterns = nullptr;
	}
	node_paths = {};
}

static NodePath node_path(const String &text) {
	if (!Thread::is_main_thread() || text.length() > 128 || text.contains_char(':')) {
		return NodePath(text);
	}
	PathEntry &entry = node_paths[text.hash() % node_paths.size()];
	if (entry.text != text) {
		entry = { text, NodePath(text) };
	}
	return entry.path;
}

extern "C" int32_t godot_llvm_rt_bound(Frame *f, Id dst, Id base, Id cls, Id method, Id kind, const Id *args, Id n) {
	const Variant &target = slot(f, base);
	if (!n && names[method] == SNAME("get_instance_id") && names[cls] == Object::get_class_static() && target.get_type() == Variant::OBJECT) {
		// The Variant already holds the full ID, including its high bit.
		// A Node can have been freed while the slot still contains its ID.
		const ObjectID id = VariantInternal::get_object_id(&target);
		if (!id.is_ref_counted() && !target.get_validated_object()) {
			return fail(f, "Invalid receiver for Object|get_instance_id");
		}
		return store_inline(f, dst, int64_t(id));
	}
	Object *receiver = target.get_validated_object();
	if (n == 1) {
		const Variant &arg = slot(f, args[0]);
		if (names[cls] == Node::get_class_static() && arg.get_type() == Variant::STRING &&
				(names[method] == SNAME("get_node") || names[method] == SNAME("has_node") || names[method] == SNAME("get_node_or_null"))) {
			if (Node *node = Object::cast_to<Node>(receiver)) {
				const NodePath path = node_path(*VariantInternal::get_string(&arg));
				if (names[method] == SNAME("has_node")) {
					return store_inline(f, dst, node->has_node(path));
				}
				return store_owned(f, dst, names[method] == SNAME("get_node") ? node->get_node(path) : node->get_node_or_null(path));
			}
		}
		if (names[cls] == RegEx::get_class_static() && arg.get_type() == Variant::STRING) {
			if (RegEx *regex = Object::cast_to<RegEx>(receiver)) {
				const String &text = *VariantInternal::get_string(&arg);
				if (names[method] == SNAME("compile")) {
					return store_inline(f, dst, int64_t(compile_pattern(*regex, args[0], text)));
				}
				if (names[method] == SNAME("search_all")) {
					return store_owned(f, dst, regex->search_all(text));
				}
				if (names[method] == SNAME("search")) {
					return store_owned(f, dst, regex->search(text));
				}
			}
		}
		if (names[cls] == RegExMatch::get_class_static() && names[method] == SNAME("get_string")) {
			if (RegExMatch *match = Object::cast_to<RegExMatch>(receiver)) {
				return store_string(f, dst, match->get_string(arg));
			}
		}
	}
	if (n && receiver && names[cls] == Object::get_class_static() &&
			(method_ops[method] == MethodOp::CALL_DEFERRED || names[method] == SNAME("emit_signal"))) {
		const Variant &arg = slot(f, args[0]);
		if (arg.is_string()) {
			const StringName name = arg;
			Arguments rest(f, args + 1, n - 1);
			if (method_ops[method] == MethodOp::CALL_DEFERRED) {
				// Match Object::_call_deferred_bind, including reporting errors at delivery.
				MessageQueue::get_singleton()->push_callp(receiver->get_instance_id(), name, rest.values, n - 1, true);
				return store(f, dst, Variant());
			}
			return store_inline(f, dst, int64_t(receiver->emit_signalp(name, n == 1 ? nullptr : rest.values, n - 1)));
		}
	}
	const BoundCall call = BoundCall(kind);
	switch (call) {
		case BoundCall::STRING_SIZE: {
			auto *font = Object::cast_to<Font>(receiver);
			if (!font || n < 1 || n > 4) {
				break;
			}
			const Variant &text = slot(f, args[0]);
			if (text.get_type() != Variant::STRING) {
				break;
			}
			HorizontalAlignment alignment = HORIZONTAL_ALIGNMENT_LEFT;
			float width = -1;
			int size = Font::DEFAULT_FONT_SIZE;
			if (n > 1) {
				const Variant &arg = slot(f, args[1]);
				if (arg.get_type() != Variant::INT || int64_t(arg) < HORIZONTAL_ALIGNMENT_LEFT || int64_t(arg) > HORIZONTAL_ALIGNMENT_FILL) {
					break;
				}
				alignment = HorizontalAlignment(int64_t(arg));
			}
			if (n > 2) {
				const Variant &arg = slot(f, args[2]);
				if (arg.get_type() != Variant::INT && arg.get_type() != Variant::FLOAT) {
					break;
				}
				width = float(arg);
			}
			if (n > 3) {
				const Variant &arg = slot(f, args[3]);
				if (arg.get_type() != Variant::INT) {
					break;
				}
				size = int(arg);
			}
			return store_inline(f, dst, font->get_string_size(*VariantInternal::get_string(&text), alignment, width, size));
		}
		case BoundCall::INPUT_PRESSED:
		case BoundCall::INPUT_VECTOR: {
			auto *input = Object::cast_to<Input>(receiver);
			if (!input || n != (call == BoundCall::INPUT_PRESSED ? 1u : 4u)) {
				break;
			}
			const StringName *actions[4];
			Id i = 0;
			for (; i < n; ++i) {
				const Variant &arg = slot(f, args[i]);
				if (arg.get_type() != Variant::STRING_NAME) {
					break;
				}
				actions[i] = VariantInternal::get_string_name(&arg);
			}
			if (i != n) {
				break;
			}
			if (n == 1) {
				return store_inline(f, dst, input->is_action_pressed(*actions[0]));
			}
			return store_inline(f, dst, input->get_vector(*actions[0], *actions[1], *actions[2], *actions[3]));
		}
		case BoundCall::SHADER_PARAMETER: {
			auto *material = Object::cast_to<ShaderMaterial>(receiver);
			if (material && n == 2) {
				const Variant &param = slot(f, args[0]);
				if (param.get_type() == Variant::STRING_NAME) {
					material->set_shader_parameter(*VariantInternal::get_string_name(&param), slot(f, args[1]));
					return store(f, dst, Variant());
				}
			}
			break;
		}
#ifndef _3D_DISABLED
		case BoundCall::ROTATE_Y:
		case BoundCall::LOOK_AT: {
			auto *node = Object::cast_to<Node3D>(receiver);
			if (node && n == 1) {
				const Variant &arg = slot(f, args[0]);
				if (call == BoundCall::ROTATE_Y && arg.get_type() == Variant::FLOAT) {
					node->rotate_y(*VariantInternal::get_float(&arg));
					return store(f, dst, Variant());
				}
				if (call == BoundCall::LOOK_AT && arg.get_type() == Variant::VECTOR3) {
					node->look_at(*VariantInternal::get_vector3(&arg));
					return store(f, dst, Variant());
				}
			}
			break;
		}
		case BoundCall::PROJECT_RAY_NORMAL: {
			auto *camera = Object::cast_to<Camera3D>(receiver);
			if (camera && n == 1) {
				const Variant &point = slot(f, args[0]);
				if (point.get_type() == Variant::VECTOR2) {
					return store_inline(f, dst, camera->project_ray_normal(*VariantInternal::get_vector2(&point)));
				}
			}
			break;
		}
#ifndef PHYSICS_3D_DISABLED
		case BoundCall::MOVE_AND_SLIDE: {
			auto *body = Object::cast_to<CharacterBody3D>(receiver);
			if (body && !n) {
				return store_inline(f, dst, body->move_and_slide());
			}
			break;
		}
#endif
#endif
		default: break;
	}
	if (!n && names[cls] == CanvasItem::get_class_static() && names[method] == SNAME("queue_redraw")) {
		if (auto *canvas = Object::cast_to<CanvasItem>(receiver)) {
			canvas->queue_redraw();
			return store(f, dst, Variant());
		}
	}
	if (n == 1 && names[cls] == Node::get_class_static() && names[method] == SNAME("set_process")) {
		const Variant &enabled = slot(f, args[0]);
		if (auto *node = Object::cast_to<Node>(receiver); node && enabled.get_type() == Variant::BOOL) {
			node->set_process(*VariantInternal::get_bool(&enabled));
			return store(f, dst, Variant());
		}
	}
	if (n == 1 && names[cls] == Control::get_class_static() &&
			(names[method] == SNAME("get_theme_font") || names[method] == SNAME("get_theme_font_size"))) {
		const Variant &key = slot(f, args[0]);
		if (auto *control = Object::cast_to<Control>(receiver); control && (key.get_type() == Variant::STRING_NAME || key.get_type() == Variant::STRING)) {
			if (names[method] == SNAME("get_theme_font_size")) {
				return store_inline(f, dst, int64_t(control->get_theme_font_size(key)));
			}
			return store_owned(f, dst, control->get_theme_font(key));
		}
	}
	if (names[cls] == Image::get_class_static()) {
		if (Image *image = Object::cast_to<Image>(receiver)) {
			if (n == 0 && names[method] == SNAME("get_width")) {
				return store_inline(f, dst, int64_t(image->get_width()));
			}
			if (n == 0 && names[method] == SNAME("get_height")) {
				return store_inline(f, dst, int64_t(image->get_height()));
			}
			if (n == 2 && names[method] == SNAME("get_pixel")) {
				const Variant &x = slot(f, args[0]), &y = slot(f, args[1]);
				if (x.get_type() == Variant::INT && y.get_type() == Variant::INT) {
					return store_inline(f, dst, image->get_pixel(*VariantInternal::get_int(&x), *VariantInternal::get_int(&y)));
				}
			}
		}
	}
	const MethodBind *bind = cached_method(cls, method);
	if (!bind || !receiver || !receiver->is_class(names[cls])) {
		return fail(f, "Invalid receiver for " + String(names[cls]) + "|" + String(names[method]));
	}
	Arguments a(f, args, n);
	if (call != BoundCall::VALIDATED || !exact_call(bind, receiver, a.values, n, a.result)) {
		a.result = bind->call(receiver, a.values, n, a.error);
	}
	if (a.error.error != Callable::CallError::CALL_OK) {
		return a.failure(f, String(names[cls]) + "|" + String(names[method]));
	}
	return store_owned(f, dst, std::move(a.result));
}
extern "C" int32_t godot_llvm_rt_native_static(Frame *f, Id dst, Id cls, Id method, Id validated, const Id *args, Id n) {
	if (n == 1 && names[cls] == RegEx::get_class_static() && names[method] == SNAME("create_from_string")) {
		const Variant &pattern = slot(f, args[0]);
		if (pattern.get_type() == Variant::STRING) {
			Ref<RegEx> regex;
			regex.instantiate();
			compile_pattern(*regex.ptr(), args[0], *VariantInternal::get_string(&pattern));
			return store_owned(f, dst, regex);
		}
	}
	const MethodBind *bind = cached_method(cls, method);
	if (!bind || !bind->is_static()) {
		return fail(f, "Missing static method " + String(names[cls]) + "|" + String(names[method]));
	}
	Arguments a(f, args, n);
	if (!validated || !exact_call(bind, nullptr, a.values, n, a.result)) {
		a.result = bind->call(nullptr, a.values, n, a.error);
	}
	return a.finish(f, dst, names[method]);
}
extern "C" int32_t godot_llvm_rt_utility(Frame *f, Id dst, Id method, const Id *args, Id n) {
	const Resolved *r = site_for(method);
	if (n == 1 && names[method] == SNAME("weakref")) {
		// Each call must create a distinct WeakRef. Use Godot's constructor
		// directly and transfer the result, including for null/freed inputs.
		Callable::CallError error;
		Variant result = VariantUtilityFunctions::weakref(slot(f, args[0]), error);
		return error.error == Callable::CallError::CALL_OK ? store_owned(f, dst, std::move(result)) : call_failure(f, names[method], error);
	}
	Arguments a(f, args, n);
	if (r && r->utility && a.exact(*r, n)) {
		VariantInternal::initialize(&a.result, r->result);
		r->utility(&a.result, a.values, n);
		return store_owned(f, dst, std::move(a.result));
	}
	const StringName &name = names[method];
	Variant::call_utility_function(name, &a.result, a.values, n, a.error);
	return a.finish(f, dst, name);
}
extern "C" int32_t godot_llvm_rt_gd_utility(Frame *f, Id dst, Id method, const Id *args, Id n) {
	Arguments a(f, args, n);
	const StringName &name = names[method];
	auto utility = GDScriptUtilityFunctions::get_function(name);
	if (!utility) {
		return fail(f, "Unknown GDScript utility " + String(name));
	}
	utility(&a.result, a.values, n, a.error);
	return a.finish(f, dst, name);
}
extern "C" int32_t godot_llvm_rt_super(Frame *f, Id dst, Id method, const Id *args, Id n) {
	Arguments a(f, args, n);
	const StringName &name = names[method];
	GDScript *script = f->function->get_script();
	for (Ref<GDScript> base = script->get_base(); base.is_valid(); base = base->get_base()) {
		if (auto *fn = base->get_member_functions().getptr(name)) {
			a.result = (*fn)->call(f->instance, a.values, n, a.error);
			return a.finish(f, dst, name);
		}
	}
	if (name == SNAME("_init")) {
		return store(f, dst, Variant());
	}
	const MethodBind *bind = ClassDB::get_method(script->get_instance_base_type(), name);
	Object *owner = owner_of(f);
	if (!bind || !owner) {
		return fail(f, "No base method " + String(name));
	}
	a.result = bind->call(owner, a.values, n, a.error);
	return a.finish(f, dst, name);
}
extern "C" int32_t godot_llvm_rt_lambda(Frame *f, Id dst, Id index, Id use_self, const Id *args, Id n) {
	GDScriptFunction *lambda = f->function->aot_lambda(index);
	if (!lambda || (use_self && !f->instance)) {
		return fail(f, "Invalid closure.");
	}
	Vector<Variant> captures;
	captures.resize(n);
	for (Id i = 0; i < n; ++i) {
		captures.write[i] = slot(f, args[i]);
	}
	if (!use_self) {
		return store(f, dst, Callable(memnew(GDScriptLambdaCallable(Ref<GDScript>(f->script), lambda, captures))));
	}
	Object *owner = owner_of(f);
	if (!owner) {
		return fail(f, "Invalid closure owner.");
	}
	if (RefCounted *rc = Object::cast_to<RefCounted>(owner)) {
		return store(f, dst, Callable(memnew(GDScriptLambdaSelfCallable(Ref<RefCounted>(rc), lambda, captures))));
	}
	return store(f, dst, Callable(memnew(GDScriptLambdaSelfCallable(owner, lambda, captures))));
}
extern "C" int32_t godot_llvm_rt_await(Frame *f, Id dst, Id src) {
	Variant value = slot(f, src);
	if (value.get_type() == Variant::OBJECT) {
		bool freed = false;
		Object *obj = value.get_validated_object_with_check(freed);
		if (freed) {
			return fail(f, "Trying to await on a freed object.");
		}
		if (Object::cast_to<GDScriptFunctionState>(obj)) {
			value = Signal(obj, SNAME("completed"));
		}
	}
	if (value.get_type() != Variant::SIGNAL) {
		return store(f, dst, value);
	}
	f->signal = value;
	return 1;
}
extern "C" int32_t godot_llvm_rt_resume(Frame *f, Id dst) {
	return f->resumed ? store(f, dst, *f->resumed) : fail(f, "Missing coroutine result.");
}
} // namespace GodotLLVM
#endif
