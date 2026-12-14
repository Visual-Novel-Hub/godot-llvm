#ifdef GODOT_LLVM_LINKED
#include "runtime.h"

#include "core/debugger/engine_debugger.h"
#include "core/object/class_db.h"
#include "core/os/os.h"
#include "core/io/file_access.h"
#include "core/input/input.h"
#include "core/os/mutex.h"
#include "core/variant/variant_internal.h"
#include "modules/gdscript/gdscript_lambda_callable.h"
#include "modules/gdscript/gdscript_utility_functions.h"
#include "scene/resources/material.h"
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

static Variant &invalid_slot(Frame *f) {
	f->error = "Invalid native frame address.";
	return f->result;
}

// The high nibble is GDScriptCodeGenerator::AddressMode. Temporary offsets
// become final only when the bytecode generator has seen every block.
static _FORCE_INLINE_ Variant &slot(Frame *f, Id address) {
	const int i = address & 0x0fffffff;
	const Id mode = address >> 28;
	if (mode >= 4 && mode <= 6) {
		const int pos = i + (mode == 6 ? f->function->aot_temp_base() : 0);
		return likely(pos < f->function->get_max_stack_size()) ? f->stack[pos] : invalid_slot(f);
	}
	switch (mode) {
		case 0: return f->stack[GDScriptFunction::ADDR_STACK_SELF];
		case 1: return f->stack[GDScriptFunction::ADDR_STACK_CLASS];
		case 2: {
			const uint64_t epoch = GDScriptFunction::aot_member_epoch.get();
			if (i < f->member_count && (likely(f->member_epoch == epoch) || refresh_members(f, epoch))) {
				return f->members[i];
			}
		} break;
		case 3: {
			Variant *value = f->function->aot_constant(i);
			if (value) {
				return *value;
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
void save_profile() {
	MutexLock lock(profile_lock);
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
	if (!expected.is_type(value, false) && expected.has_type()) {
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
		VariantInternal::initialize(&target, GetTypeInfo<T>::VARIANT_TYPE);
		VariantInternalAccessor<T>::set(&target, value);
	}
	return f->error.is_empty() ? 0 : -1;
}

extern "C" int32_t godot_llvm_rt_typeof(Frame *f, Id dst, Id src) {
	return store_inline(f, dst, int64_t(slot(f, src).get_type()));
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
			case Variant::VECTOR2: return vector_op<Vector2>(f, dst, op, lhs, rhs);
			case Variant::VECTOR3: return vector_op<Vector3>(f, dst, op, lhs, rhs);
			case Variant::VECTOR4: return vector_op<Vector4>(f, dst, op, lhs, rhs);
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

extern "C" int32_t godot_llvm_rt_binary(Frame *f, Id dst, Id op, Id lhs, Id rhs) {
	return evaluate(f, dst, Variant::Operator(op), slot(f, lhs), slot(f, rhs));
}
extern "C" int32_t godot_llvm_rt_unary(Frame *f, Id dst, Id op, Id src) {
	return evaluate(f, dst, Variant::Operator(op), slot(f, src), Variant());
}
// The caller either loads immediately or runs a read-only typed loop.
// No pointer survives a callback, a COW mutation or suspension.
extern "C" const void *godot_llvm_packed_data(const Variant *value, int64_t *size) {
	auto data = [size](const auto *array) -> const void * {
		*size = array->size();
		return array->ptr();
	};
	switch (value->get_type()) {
		case Variant::PACKED_BYTE_ARRAY: return data(VariantInternal::get_byte_array(value));
		case Variant::PACKED_INT32_ARRAY: return data(VariantInternal::get_int32_array(value));
		case Variant::PACKED_INT64_ARRAY: return data(VariantInternal::get_int64_array(value));
		case Variant::PACKED_FLOAT32_ARRAY: return data(VariantInternal::get_float32_array(value));
		case Variant::PACKED_FLOAT64_ARRAY: return data(VariantInternal::get_float64_array(value));
		case Variant::PACKED_VECTOR2_ARRAY: return data(VariantInternal::get_vector2_array(value));
		case Variant::PACKED_VECTOR3_ARRAY: return data(VariantInternal::get_vector3_array(value));
		case Variant::PACKED_VECTOR4_ARRAY: return data(VariantInternal::get_vector4_array(value));
		default: *size = 0; return nullptr;
	}
}

// GDScriptDataType::is_type has already checked the typed array. Godot
// stores a contiguous Vector<Variant>. Borrow only in a read-only function.
extern "C" const void *godot_llvm_array_data(const Variant *value, int64_t *size, int64_t *stride) {
	const Array &array = *VariantInternal::get_array(value);
	*size = array.size();
	*stride = sizeof(Variant);
	return array.is_empty() ? nullptr : VariantInternal::get_opaque_pointer(&array.get(0));
}

static bool packed_number(Variant::Type type) {
	return (type >= Variant::PACKED_BYTE_ARRAY && type <= Variant::PACKED_FLOAT64_ARRAY) ||
			type == Variant::PACKED_VECTOR2_ARRAY || type == Variant::PACKED_VECTOR3_ARRAY || type == Variant::PACKED_VECTOR4_ARRAY;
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
		default: return store(f, dst, Variant(item));
	}
}

static Variant packed_item(Variant::Type type, const void *ptr, int64_t index) {
	switch (type) {
		case Variant::PACKED_BYTE_ARRAY: return static_cast<const uint8_t *>(ptr)[index];
		case Variant::PACKED_INT32_ARRAY: return static_cast<const int32_t *>(ptr)[index];
		case Variant::PACKED_INT64_ARRAY: return static_cast<const int64_t *>(ptr)[index];
		case Variant::PACKED_FLOAT32_ARRAY: return static_cast<const float *>(ptr)[index];
		case Variant::PACKED_FLOAT64_ARRAY: return static_cast<const double *>(ptr)[index];
		case Variant::PACKED_VECTOR2_ARRAY: return static_cast<const Vector2 *>(ptr)[index];
		case Variant::PACKED_VECTOR3_ARRAY: return static_cast<const Vector3 *>(ptr)[index];
		case Variant::PACKED_VECTOR4_ARRAY: return static_cast<const Vector4 *>(ptr)[index];
		default: return Variant();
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
	if (key.get_type() == Variant::INT && packed_number(container.get_type())) {
		int64_t count;
		const void *ptr = godot_llvm_packed_data(&container, &count);
		int64_t i = *VariantInternal::get_int(&key);
		if (i < 0) {
			i += count;
		}
		if (i >= 0 && i < count) {
			return store(f, dst, packed_item(container.get_type(), ptr, i));
		}
	}
	bool valid = false;
	const Variant value = container.get(key, &valid);
	return valid ? store(f, dst, value) : fail(f, "Invalid index.");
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
		return store_item(f, dst, *value, shape);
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
	bool valid = false;
	slot(f, base).set(slot(f, index), slot(f, src), &valid);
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
			if constexpr (std::is_same_v<T, Vector3>) {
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

extern "C" int32_t godot_llvm_rt_get_named(Frame *f, Id dst, Id base, Id name) {
	const Variant &v = slot(f, base);
	Variant result;
	const Resolved *r = site_for(name);
	if (r && r->get && v.get_type() == r->type) {
		VariantInternal::initialize(&result, r->result);
		r->get(&v, &result);
		return store(f, dst, result);
	}
	if (v.get_type() == Variant::OBJECT) {
		Object *obj = v.get_validated_object();
		const Accessor *a = obj && !obj->get_script_instance() ? property(obj, name) : nullptr;
		if (a && a->read_type != Variant::NIL) {
			return a->read(f, dst, obj);
		}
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
		const Accessor *a = obj && !obj->get_script_instance() ? property(obj, name) : nullptr;
		if (a && a->write(obj, value)) {
			return 0;
		}
	} else if (const BuiltinMember *a = member(v.get_type(), name); a && a->set && a->value == value->get_type()) {
		a->set(&v, value);
		return 0;
	}
	bool valid = false;
	v.set_named(names[name], *value, valid);
	return valid ? 0 : fail(f, "Cannot write " + String(names[name]));
}
static Variant *static_slot(Frame *f, Id base, Id index) {
	GDScript *script = Object::cast_to<GDScript>(slot(f, base).get_validated_object());
	return script ? script->aot_static_slot(index) : nullptr;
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
	GDScriptDataType type;
	type.kind = GDScriptDataType::SCRIPT;
	type.script_type = Object::cast_to<Script>(slot(f, script).get_validated_object());
	return type.script_type && type.is_type(v);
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
		return store(f, dst, matches_object(f, v, script, native) ? v : Variant());
	}
	return convert(f, slot(f, dst), v, type);
}
extern "C" int32_t godot_llvm_rt_assign_object(Frame *f, Id dst, Id src, Id type, Id script, Id native) {
	const Variant &v = slot(f, src);
	if (v.get_type() == Variant::NIL || (v.get_type() == Variant::OBJECT && !ObjectID(v).is_valid())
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
		VariantInternal::initialize(&counter, Variant::INT);
		*VariantInternal::get_int(&counter) = i;
		const Variant &item = array.get(int(i));
		if (!type || type == item.get_type()) {
			return store_element(f, dst, item) == 0 ? 1 : -1;
		}
		return convert(f, slot(f, dst), Variant(item), type) == 0 ? 1 : -1;
	}
	if (packed_number(values.get_type()) && (first || counter.get_type() == Variant::INT)) {
		int64_t count;
		const void *ptr = godot_llvm_packed_data(&values, &count);
		const int64_t i = first ? 0 : *VariantInternal::get_int(&counter) + 1;
		if (i >= count) {
			return 0;
		}
		counter = i;
		const Variant item = packed_item(values.get_type(), ptr, i);
		return convert(f, slot(f, dst), item, type) == 0 ? 1 : -1;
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
		const Array a = v;
		matches = a.get_typed_builtin() == key && a.get_typed_class_name() == names[key_class]
				&& a.get_typed_script() == script_ref(f, key_script);
	} else if (type == Variant::DICTIONARY && v.get_type() == Variant::DICTIONARY) {
		const Dictionary d = v;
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
		if (key) {
			result.set_typed(key, names[key_class], script_ref(f, key_script));
		}
		for (Id i = 0; i < n; ++i) {
			result.push_back(slot(f, args[i]));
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

	int32_t failure(Frame *f, const String &method) const {
		return fail(f, "Call to " + method + " failed (error " + itos(error.error) + ", argument " + itos(error.argument) + ").");
	}

	int32_t finish(Frame *f, Id dst, const StringName &method) const {
		return error.error == Callable::CallError::CALL_OK ? store(f, dst, result) : failure(f, method);
	}
};

extern "C" int32_t godot_llvm_rt_construct(Frame *f, Id dst, Id type, const Id *args, Id n) {
	Arguments a(f, args, n);
	Variant::construct(Variant::Type(type), a.result, a.values, n, a.error);
	if (a.error.error != Callable::CallError::CALL_OK) {
		return a.failure(f, Variant::get_type_name(Variant::Type(type)));
	}
	return store(f, dst, a.result);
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

extern "C" int32_t godot_llvm_rt_call(Frame *f, Id dst, Id base, Id method, const Id *args, Id n) {
	Variant &target = slot(f, base);
	const Resolved *r = site_for(method);
	if (target.get_type() == Variant::ARRAY) {
		Array &array = *VariantInternal::get_array(&target);
		const ArrayOp op = array_ops[method];
		if (n == 0) {
			switch (op) {
				case ArrayOp::SIZE: return store_inline(f, dst, int64_t(array.size()));
				case ArrayOp::EMPTY: return store_inline(f, dst, array.is_empty());
				case ArrayOp::DUPLICATE: return store(f, dst, array.duplicate());
				case ArrayOp::MIN:
				case ArrayOp::MAX:
					if (array.get_typed_builtin() == Variant::FLOAT) {
						return extrema<double>(f, dst, array, op == ArrayOp::MAX);
					}
					if (array.get_typed_builtin() == Variant::INT) {
						return extrema<int64_t>(f, dst, array, op == ArrayOp::MAX);
					}
					break;
				default: break;
			}
		} else if (op == ArrayOp::APPEND && n == 1 && !array.is_read_only()) {
			const Variant &item = slot(f, args[0]);
			if (item.get_type() <= Variant::FLOAT && array.get_typed_builtin() == item.get_type()) {
				array.push_back(item);
				return store(f, dst, Variant());
			}
		}
	}
	Arguments a(f, args, n);
	if (r && r->method && target.get_type() == r->type && a.exact(*r, n)) {
		VariantInternal::initialize(&a.result, r->result);
		r->method(&target, a.values, n, &a.result);
		return store(f, dst, a.result);
	}
	const StringName &name = names[method];
	target.callp(name, a.values, n, a.result, a.error);
	return a.finish(f, dst, name);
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
	Variant::call_static(Variant::Type(type), name, a.values, n, a.result, a.error);
	return a.finish(f, dst, name);
}
// Only compiler-resolved method binds enter this switch. A dynamic receiver
// calling a script method of the same name must go through Object::callp.
extern "C" int32_t godot_llvm_rt_bound(Frame *f, Id dst, Id base, Id cls, Id method, Id kind, const Id *args, Id n) {
	Object *receiver = slot(f, base).get_validated_object();
	const BoundCall call = BoundCall(kind);
	switch (call) {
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
	return store(f, dst, a.result);
}
extern "C" int32_t godot_llvm_rt_native_static(Frame *f, Id dst, Id cls, Id method, Id validated, const Id *args, Id n) {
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
	Arguments a(f, args, n);
	const Resolved *r = site_for(method);
	if (r && r->utility && a.exact(*r, n)) {
		VariantInternal::initialize(&a.result, r->result);
		r->utility(&a.result, a.values, n);
		return store(f, dst, a.result);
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
