#pragma once

#include "settings.h"

#include <array>
#include <limits>
#include <type_traits>
#include "core/variant/variant_internal.h"
#include "core/variant/binder_common.h"

#include "core/config/project_settings.h"
#include "modules/gdscript/gdscript.h"

namespace GodotLLVM {

inline String fingerprint_path() {
	return ProjectSettings::get_singleton()->get_project_data_path().path_join("godot-llvm.sha256");
}

inline String key(const GDScript *script, const StringName &method, int line, int lambda_id) {
	return script->get_fully_qualified_name() + "::" + String(method) + ":" + itos(line) + (lambda_id ? "." + itos(lambda_id) : String());
}

struct Entry {
	GDScriptFunction::NativeCall call;
	GDScriptFunction::NativeBody body;
};

struct Field {
	uint32_t base, index, script, type;
};

struct Site {
	uint32_t kind, type, name;
};

// ABI 17. Specializations still carry the original class and method for
// runtime type mismatches and builds without the corresponding engine class.
enum class BoundCall : uint32_t {
	GENERIC, VALIDATED, INPUT_PRESSED, INPUT_VECTOR, SHADER_PARAMETER,
	ROTATE_Y, LOOK_AT, PROJECT_RAY_NORMAL, MOVE_AND_SLIDE, STRING_SIZE,
};

struct Table {
	const char *digest;
	const Entry *entries;
	const char *const *names;
	const Site *sites;
	const uint8_t *metadata;
	uint32_t compressed_size, raw_size, entry_count;
	bool full_bytecode;
	const struct LibraryEntry *library = nullptr;
};
Table linked_scripts();

// The exporter names the file and the template opens it.
inline String library_file(const String &platform, const String &arch, bool debug) {
	const String name = String(debug ? "template_debug." : "template_release.") + arch;
	return platform == "windows" ? "godot_llvm." + name + ".dll" :
			"libgodot_llvm." + name + (platform == "macos" ? ".dylib" : ".so");
}
#ifdef GODOT_LLVM_DYNAMIC
bool open_library(Table &table);
void clear_library();
#endif

#ifdef GODOT_LLVM_LINKED
#define GODOT_LLVM_HAS_FIELD_PAYLOAD
#define GODOT_LLVM_HAS_FRAME_OPERANDS
#define GODOT_LLVM_HAS_STRING_OPERANDS
// Immutable from activation until shutdown.
extern LocalVector<StringName> names;
// Allocated once. Worker threads may resolve the same autoload concurrently.
extern LocalVector<SafeNumeric<uint32_t>> autoload_indices;
enum class MethodOp : uint8_t {
	OTHER, SIZE, EMPTY, MIN, MAX, APPEND, APPEND_ARRAY, ENCODE16, DUPLICATE,
	FIND, KEYS, GET, MERGE, STRIP_EDGES, BEGINS_WITH, TRIM_PREFIX, PATH_JOIN, REPLACE,
	CALL, CALL_DEFERRED, EMIT, IS_CONNECTED, CONNECT, DISCONNECT, BIND, NEW,
};
extern LocalVector<MethodOp> method_ops;
extern LocalVector<bool> canvas_properties;

struct Resolved {
	uint32_t name = 0;
	Variant::Type type = Variant::NIL, result = Variant::NIL;
	Vector<Variant::Type> arguments;
	Vector<Variant> defaults;
	bool is_static = false;
	Variant::ValidatedBuiltInMethod method = nullptr;
	Variant::ValidatedUtilityFunction utility = nullptr;
	Variant::ValidatedGetter get = nullptr;
	Variant::ValidatedSetter set = nullptr;
};
extern LocalVector<Resolved> resolved;
extern HashMap<uint64_t, Resolved> builtin_methods;

inline bool native_builtin(Variant::Type type) {
	return (type >= Variant::VECTOR2 && type <= Variant::COLOR) ||
			(type >= Variant::DICTIONARY && type <= Variant::PACKED_VECTOR4_ARRAY);
}

inline uint64_t method_key(Variant::Type type, uint32_t name) {
	return (uint64_t(type) << 32) | name;
}

// Scoped only around code that needs engine dispatch. The object ID remains
// safe to query after a callback frees its owner or replaces the script.
struct Receiver {
	static thread_local Receiver *top;
	Receiver *outer = top;
	GDScriptInstance *instance;
	ObjectID id;
	Callable::CallError &error;
	GDScriptFunction::NativeFrame *frame;
	Receiver(GDScriptInstance *self, Callable::CallError &err, GDScriptFunction::NativeFrame *p_frame = nullptr) :
			instance(self), id(self ? self->get_owner()->get_instance_id() : ObjectID()), error(err), frame(p_frame) {
		top = this;
	}
	~Receiver() { top = outer; }
	Receiver(const Receiver &) = delete;
};

// Borrows the payloads of member fields. Fails for any other field and for
// a member that does not hold its declared type.
bool borrow_members(GDScriptInstance *self, const Field *fields, size_t n, void **out);
Variant &invalid_slot(GDScriptFunction::NativeFrame *f);
Variant &indirect_slot(GDScriptFunction::NativeFrame *f, uint32_t mode, int i);

// The high nibble is GDScriptCodeGenerator::AddressMode. Temporary offsets
// become final only when the bytecode generator has seen every block.
static _FORCE_INLINE_ Variant &slot(GDScriptFunction::NativeFrame *f, uint32_t address) {
	const int i = address & 0x0fffffff;
	const uint32_t mode = address >> 28;
	if (mode >= 4 && mode <= 6) {
		const int pos = i + (mode == 6 ? f->function->aot_temp_base() : 0);
		return likely(pos < f->function->get_max_stack_size()) ? f->stack[pos] : invalid_slot(f);
	}
	if (mode == 3) {
		Variant *value = f->function->aot_constant(i);
		return likely(value) ? *value : invalid_slot(f);
	}
	if (!mode) {
		return f->stack[GDScriptFunction::ADDR_STACK_SELF];
	}
	return indirect_slot(f, mode, i);
}

// An extension class can replace the properties of its engine base.
struct EngineExtension : Object {
	static _FORCE_INLINE_ bool has(const Object *object) { return (object->*&EngineExtension::_get_extension)(); }
};
// True if neither a script nor an extension can intercept this property.
bool engine_property(Object *object, uint32_t name, bool write);
const Vector<Variant> &engine_defaults(uint32_t cls, uint32_t method);

template <class C>
static _FORCE_INLINE_ C *engine_receiver(GDScriptFunction::NativeFrame *f, uint32_t address) {
	const Variant &value = slot(f, address);
	if (value.get_type() != Variant::OBJECT) {
		return nullptr;
	}
	return Object::cast_to<C>(ObjectDB::get_instance(VariantInternal::get_object_id(&value)));
}

enum class EngineAccess { METHOD, MEMBER, READ, WRITE };

// How an engine method takes one argument from a slot. A Variant of the
// declared type lends its payload. Objects and containers use the same cast
// as MethodBind, which also accepts null.
template <class P>
struct EngineArgument {
	static constexpr Variant::Type type = GetTypeInfo<P>::VARIANT_TYPE;
	static constexpr bool cast = type == Variant::NIL || type == Variant::OBJECT || type == Variant::ARRAY || type == Variant::DICTIONARY;

	static _FORCE_INLINE_ bool exact(const Variant &value) { return cast || value.get_type() == type; }

	static _FORCE_INLINE_ decltype(auto) get(const Variant &value) {
		if constexpr (std::is_same_v<std::decay_t<P>, Variant>) {
			return static_cast<const Variant &>(value);
		} else if constexpr (cast) {
			return VariantCaster<P>::cast(value);
		} else {
			return VariantInternalAccessor<std::decay_t<P>>::get(&value);
		}
	}
};

// Numbers and vectors as they are stored in a Variant.
template <class T>
static constexpr auto engine_payload(const T &value) {
	if constexpr (std::is_same_v<T, bool>) {
		return uint8_t(value);
	} else if constexpr (std::is_floating_point_v<T>) {
		return double(value);
	} else if constexpr (std::is_integral_v<T> || std::is_enum_v<T> || (std::is_class_v<T> && GetTypeInfo<T>::VARIANT_TYPE == Variant::INT)) {
		return static_cast<int64_t>(value);
	} else {
		return value;
	}
}

// The slot is resolved after the call, which can run scripts.
template <class T>
static _FORCE_INLINE_ int32_t engine_store(GDScriptFunction::NativeFrame *f, uint32_t dst, T &&value) {
	using V = std::decay_t<T>;
	if (dst >> 28 != 7) {
		constexpr Variant::Type type = GetTypeInfo<V>::VARIANT_TYPE;
		Variant &out = slot(f, dst);
		constexpr bool number = type == Variant::BOOL || type == Variant::INT || type == Variant::FLOAT;
		constexpr bool text = std::is_same_v<V, String> || std::is_same_v<V, StringName> || std::is_same_v<V, NodePath>;
		constexpr bool vector = !number && type != Variant::NIL && type <= Variant::COLOR && std::is_trivially_copyable_v<V>;
		if constexpr (number || text || vector) {
			if (out.get_type() != type) {
				VariantInternal::initialize(&out, type);
			}
			if constexpr (type == Variant::BOOL) {
				*VariantInternal::get_bool(&out) = value;
			} else if constexpr (type == Variant::INT) {
				*VariantInternal::get_int(&out) = engine_payload<V>(value);
			} else if constexpr (type == Variant::FLOAT) {
				*VariantInternal::get_float(&out) = value;
			} else {
				VariantInternalAccessor<V>::get(&out) = std::forward<T>(value);
			}
		} else {
			Variant result = VariantInternal::make(value);
			slot(f, dst) = std::move(result);
		}
	}
	return f->error.is_empty() ? 0 : -1;
}

extern "C" {
int32_t godot_llvm_rt_bound(GDScriptFunction::NativeFrame *f, uint32_t dst, uint32_t base, uint32_t cls, uint32_t method, uint32_t kind, const uint32_t *args, uint32_t n);
int32_t godot_llvm_rt_native_static(GDScriptFunction::NativeFrame *f, uint32_t dst, uint32_t cls, uint32_t method, uint32_t validated, const uint32_t *args, uint32_t n);
int32_t godot_llvm_rt_get_named(GDScriptFunction::NativeFrame *f, uint32_t dst, uint32_t base, uint32_t name);
int32_t godot_llvm_rt_set_named(GDScriptFunction::NativeFrame *f, uint32_t base, uint32_t src, uint32_t name);
int32_t godot_llvm_rt_get_member(GDScriptFunction::NativeFrame *f, uint32_t dst, uint32_t name);
int32_t godot_llvm_rt_set_member(GDScriptFunction::NativeFrame *f, uint32_t src, uint32_t name);
}

// Stands for a method that the registry cannot name, because it is private,
// overloaded or absent from this template. These are the runtime helpers.
struct NoEngineCall {
	using Frame = GDScriptFunction::NativeFrame;
	static constexpr bool named = false;

	template <EngineAccess, uint32_t, class... Args>
	static int32_t call(void *, uint32_t, void *, Args...) { return 0; }

	static int32_t bound(void *f, uint32_t dst, uint32_t base, uint32_t cls, uint32_t method, uint32_t kind, const uint32_t *args, uint32_t n) {
		return godot_llvm_rt_bound(static_cast<Frame *>(f), dst, base, cls, method, kind, args, n);
	}
	static int32_t native_static(void *f, uint32_t dst, uint32_t cls, uint32_t method, uint32_t validated, const uint32_t *args, uint32_t n) {
		return godot_llvm_rt_native_static(static_cast<Frame *>(f), dst, cls, method, validated, args, n);
	}
	static int32_t get_named(void *f, uint32_t dst, uint32_t base, uint32_t name) { return godot_llvm_rt_get_named(static_cast<Frame *>(f), dst, base, name); }
	static int32_t set_named(void *f, uint32_t base, uint32_t src, uint32_t name) { return godot_llvm_rt_set_named(static_cast<Frame *>(f), base, src, name); }
	static int32_t get_member(void *f, uint32_t dst, uint32_t name) { return godot_llvm_rt_get_member(static_cast<Frame *>(f), dst, name); }
	static int32_t set_member(void *f, uint32_t src, uint32_t name) { return godot_llvm_rt_set_member(static_cast<Frame *>(f), src, name); }
};

// Typed calls to one public engine method. C is void for a static method.
// call() passes numbers in registers. The other entry points replace the
// runtime helper of the same name and read their operands from slots. They
// all repeat the access through the MethodBind, before any effect, if the
// receiver is not a live instance of the class or an argument needs a
// conversion.
template <auto Method, class C, class R, class... Parameters>
struct EngineMethod : NoEngineCall {
	static constexpr bool named = true;
	static constexpr size_t count = sizeof...(Parameters);

	template <class T, class A>
	static constexpr bool accepts = std::is_pointer_v<A> ? std::is_same_v<T, std::remove_cv_t<std::remove_pointer_t<A>>> :
			std::is_arithmetic_v<T> || std::is_enum_v<T> || (std::is_class_v<T> && std::is_constructible_v<T, A>);

	template <class T, class A>
	static _FORCE_INLINE_ T parameter(A value) {
		if constexpr (std::is_pointer_v<A>) {
			return *value;
		} else {
			return static_cast<T>(value);
		}
	}

	template <EngineAccess access, uint32_t name, class... Args>
	static _FORCE_INLINE_ int32_t call(void *data, uint32_t base, void *out, Args... args) {
		if constexpr (std::is_void_v<C> || sizeof...(Args) != count) {
			return 0;
		} else if constexpr (!(accepts<std::decay_t<Parameters>, Args> && ...)) {
			return 0;
		} else {
			C *object = engine_receiver<C>(static_cast<Frame *>(data), base);
			if (unlikely(!object || !reachable<access>(object, name))) {
				return 0;
			}
			if constexpr (std::is_void_v<R>) {
				(object->*Method)(parameter<std::decay_t<Parameters>>(args)...);
			} else {
				const auto result = engine_payload<std::decay_t<R>>((object->*Method)(parameter<std::decay_t<Parameters>>(args)...));
				static_assert(sizeof(result) <= 16 && std::is_trivially_copyable_v<decltype(result)>);
				memcpy(out, &result, sizeof(result));
			}
			return 1;
		}
	}

	static int32_t bound(void *data, uint32_t dst, uint32_t base, uint32_t cls, uint32_t method, uint32_t kind, const uint32_t *args, uint32_t n) {
		Frame *f = static_cast<Frame *>(data);
		if constexpr (!std::is_void_v<C>) {
			const Variant *values[count + 1];
			C *object = engine_receiver<C>(f, base);
			if (likely(object) && operands(f, values, cls, method, args, n)) {
				return invoke(f, dst, object, values, std::index_sequence_for<Parameters...>{});
			}
		}
		return godot_llvm_rt_bound(f, dst, base, cls, method, kind, args, n);
	}

	static int32_t native_static(void *data, uint32_t dst, uint32_t cls, uint32_t method, uint32_t validated, const uint32_t *args, uint32_t n) {
		Frame *f = static_cast<Frame *>(data);
		if constexpr (std::is_void_v<C>) {
			const Variant *values[count + 1];
			if (operands(f, values, cls, method, args, n)) {
				return invoke(f, dst, static_cast<Object *>(nullptr), values, std::index_sequence_for<Parameters...>{});
			}
		}
		return godot_llvm_rt_native_static(f, dst, cls, method, validated, args, n);
	}

	static int32_t get_named(void *data, uint32_t dst, uint32_t base, uint32_t name) {
		Frame *f = static_cast<Frame *>(data);
		int32_t status;
		return read<EngineAccess::READ>(f, dst, base, name, status) ? status : godot_llvm_rt_get_named(f, dst, base, name);
	}
	static int32_t set_named(void *data, uint32_t base, uint32_t src, uint32_t name) {
		Frame *f = static_cast<Frame *>(data);
		int32_t status;
		return write<EngineAccess::WRITE>(f, base, src, name, status) ? status : godot_llvm_rt_set_named(f, base, src, name);
	}
	static int32_t get_member(void *data, uint32_t dst, uint32_t name) {
		Frame *f = static_cast<Frame *>(data);
		int32_t status;
		return read<EngineAccess::MEMBER>(f, dst, 0, name, status) ? status : godot_llvm_rt_get_member(f, dst, name);
	}
	static int32_t set_member(void *data, uint32_t src, uint32_t name) {
		Frame *f = static_cast<Frame *>(data);
		int32_t status;
		return write<EngineAccess::MEMBER>(f, 0, src, name, status) ? status : godot_llvm_rt_set_member(f, src, name);
	}

private:
	template <EngineAccess access>
	static _FORCE_INLINE_ bool reachable(Object *object, uint32_t name) {
		if constexpr (access == EngineAccess::METHOD) {
			return true;
		} else if constexpr (access == EngineAccess::MEMBER) {
			// Scripts never intercept their own members, but an extension
			// class can replace the property.
			return !EngineExtension::has(object);
		} else {
			return engine_property(object, name, access == EngineAccess::WRITE);
		}
	}

	template <size_t... I>
	static _FORCE_INLINE_ bool exact([[maybe_unused]] const Variant **values, std::index_sequence<I...>) {
		return (EngineArgument<Parameters>::exact(*values[I]) && ...);
	}

	static _FORCE_INLINE_ bool operands(Frame *f, const Variant **values, uint32_t cls, uint32_t method, const uint32_t *args, uint32_t n) {
		if (unlikely(n > count)) {
			return false;
		}
		for (uint32_t i = 0; i < n; ++i) {
			values[i] = &slot(f, args[i]);
		}
		if (n < count) {
			// A core MethodBind and its defaults live as long as the engine.
			static const Vector<Variant> &defaults = engine_defaults(cls, method);
			const uint32_t missing = count - n, size = defaults.size();
			if (unlikely(missing > size)) {
				return false;
			}
			for (uint32_t i = 0; i < missing; ++i) {
				values[n + i] = &defaults[size - missing + i];
			}
		}
		return exact(values, std::index_sequence_for<Parameters...>{});
	}

	template <class T, size_t... I>
	static _FORCE_INLINE_ int32_t invoke(Frame *f, uint32_t dst, [[maybe_unused]] T *object, [[maybe_unused]] const Variant **values, std::index_sequence<I...>) {
		const auto run = [&]() -> R {
			if constexpr (std::is_void_v<C>) {
				return Method(EngineArgument<Parameters>::get(*values[I])...);
			} else {
				return (object->*Method)(EngineArgument<Parameters>::get(*values[I])...);
			}
		};
		if constexpr (std::is_void_v<R>) {
			run();
			if (dst >> 28 != 7) {
				slot(f, dst) = Variant();
			}
			return f->error.is_empty() ? 0 : -1;
		} else {
			// Copy a returned reference. Its owner can be the old slot value.
			std::decay_t<R> result = run();
			return engine_store(f, dst, std::move(result));
		}
	}

	template <EngineAccess access>
	static _FORCE_INLINE_ bool read(Frame *f, uint32_t dst, uint32_t base, uint32_t name, int32_t &status) {
		if constexpr (!std::is_void_v<C> && !std::is_void_v<R> && count == 0) {
			C *object = engine_receiver<C>(f, base);
			if (likely(object && reachable<access>(object, name))) {
				status = invoke(f, dst, object, nullptr, std::index_sequence<>{});
				return true;
			}
		}
		return false;
	}

	template <EngineAccess access>
	static _FORCE_INLINE_ bool write(Frame *f, uint32_t base, uint32_t src, uint32_t name, int32_t &status) {
		if constexpr (!std::is_void_v<C> && count == 1) {
			C *object = engine_receiver<C>(f, base);
			if (likely(object && reachable<access>(object, name))) {
				const Variant *value = &slot(f, src);
				if (likely(exact(&value, std::index_sequence_for<Parameters...>{}))) {
					status = invoke(f, 7u << 28, object, &value, std::index_sequence_for<Parameters...>{});
					return true;
				}
			}
		}
		return false;
	}
};

template <auto Method, class Signature = decltype(Method)>
struct EngineCall : NoEngineCall {};
template <auto Method, class C, class R, class... Parameters>
struct EngineCall<Method, R (C::*)(Parameters...)> : EngineMethod<Method, C, R, Parameters...> {};
template <auto Method, class C, class R, class... Parameters>
struct EngineCall<Method, R (C::*)(Parameters...) const> : EngineMethod<Method, C, R, Parameters...> {};
template <auto Method, class R, class... Parameters>
struct EngineCall<Method, R (*)(Parameters...)> : EngineMethod<Method, void, R, Parameters...> {};

void trace(GDScriptFunction *fn, uint64_t count = 1);
void save_profile();
void clear_call_caches();

using FrameBody = int32_t (*)(void *, uint32_t, void *, void *, int *);
extern bool inline_slots;

// Only non-suspending frame groups use this entry. The high bit selects
// a single step from the dispatcher, never a GDScript await resume point.
inline constexpr uint32_t RECURSIVE_STEP = 1u << 31;
int32_t run_recursive(GDScriptFunction::NativeFrame &frame);

template <FrameBody Symbol>
int32_t invoke_recursive(void *data, uint32_t pc) {
	auto &frame = *static_cast<GDScriptFunction::NativeFrame *>(data);
	if (!(pc & RECURSIVE_STEP)) {
		return run_recursive(frame);
	}
	Variant *stack = inline_slots ? frame.stack : nullptr;
	Variant *temps = stack ? stack + frame.function->aot_temp_base() : nullptr;
	return Symbol(data, pc & ~RECURSIVE_STEP, stack, temps, &frame.line);
}

template <FrameBody Symbol>
int32_t invoke_frame(void *data, uint32_t pc) {
	auto &frame = *static_cast<GDScriptFunction::NativeFrame *>(data);
	// aot_signature includes both stack size and temporary base. Never
	// hold a member pointer over a callback or an await.
	Variant *stack = inline_slots ? frame.stack : nullptr;
	Variant *temps = stack ? stack + frame.function->aot_temp_base() : nullptr;
	const int32_t result = Symbol(data, pc, stack, temps, &frame.line);
	if (result == 0) {
		trace(frame.function);
	}
	return result;
}

// Distinguish an enum with an i32 representation from the bool ABI.
enum class Signed32 : int32_t {};
enum class VariantTag : uint8_t {};

// Pass vectors by address so the C ABI never depends on LLVM's native
// vector register convention or the padding of a three-lane aggregate.
template <auto Symbol>
struct VectorReturn;

template <class R, class... Args, void (*Symbol)(R *, Args...)>
struct VectorReturn<Symbol> {
	static R call(Args... args) {
		R result;
		Symbol(&result, args...);
		return result;
	}
};

template <class T>
static bool fits(const Variant &value) {
	if constexpr (std::is_same_v<T, Signed32>) {
		return value.get_type() == Variant::INT && int64_t(value) >= INT32_MIN && int64_t(value) <= INT32_MAX;
	} else if constexpr (std::is_integral_v<T> && !std::is_same_v<T, int32_t> && sizeof(T) < 8) {
		if (value.get_type() != Variant::INT) {
			return false;
		}
		const int64_t n = *VariantInternal::get_int(&value);
		return n >= int64_t(std::numeric_limits<T>::min()) && n <= int64_t(std::numeric_limits<T>::max());
	} else {
		return true;
	}
}

template <class T>
static T argument(const Variant &value) {
	if constexpr (std::is_same_v<T, const Variant *>) {
		return &value;
	} else if constexpr (std::is_pointer_v<T>) {
		using V = std::remove_cv_t<std::remove_pointer_t<T>>;
		constexpr size_t lanes = std::is_same_v<V, Vector2> ? 2 : std::is_same_v<V, Vector3> ? 3 :
				(std::is_same_v<V, Transform2D> || std::is_same_v<V, AABB>) ? 6 :
				std::is_same_v<V, Basis> ? 9 : std::is_same_v<V, Transform3D> ? 12 : 4;
		static_assert(sizeof(V) == lanes * sizeof(float));
		return &VariantInternalAccessor<V>::get(&value);
	} else if constexpr (std::is_same_v<T, VariantTag>) {
		return T(value.get_type());
	} else if constexpr ((std::is_integral_v<T> && !std::is_same_v<T, int32_t>) || std::is_same_v<T, Signed32>) {
		return T(*VariantInternal::get_int(&value));
	} else {
		return static_cast<T>(value);
	}
}

template <class R>
static Variant boxed(R value) {
	if constexpr (std::is_same_v<R, int32_t>) {
		return value != 0;
	} else if constexpr (std::is_integral_v<R> || std::is_same_v<R, Signed32>) {
		return int64_t(value);
	} else {
		return value;
	}
}

// The pointer table is private to this invocation. The typed body cannot
// dispatch script calls, suspend, or change a borrowed slot's Variant tag.
extern "C" void *godot_llvm_rt_borrow(GDScriptFunction::NativeFrame *, const Field *);

template <auto Symbol, auto &Fields, FrameBody Wide>
struct FieldAdapter;

template <class R, class... Args, R (*Symbol)(void **, Args...), auto &Fields, FrameBody Wide>
struct FieldAdapter<Symbol, Fields, Wide> {
	template <size_t... I>
	static int32_t run(GDScriptFunction::NativeFrame &frame, std::index_sequence<I...>) {
		const Variant *args = frame.stack + GDScriptFunction::FIXED_ADDRESSES_MAX;
		if (!(fits<Args>(args[I]) && ...)) {
			return invoke_frame<Wide>(&frame, 0);
		}
		void *fields[std::size(Fields)];
		for (size_t i = 0; i < std::size(Fields); ++i) {
			fields[i] = godot_llvm_rt_borrow(&frame, &Fields[i]);
			if (!fields[i]) {
				return invoke_frame<Wide>(&frame, 0);
			}
		}
		if constexpr (std::is_void_v<R>) {
			Symbol(fields, argument<Args>(args[I])...);
			frame.result = Variant();
		} else {
			frame.result = boxed(Symbol(fields, argument<Args>(args[I])...));
		}
		trace(frame.function);
		return 0;
	}

	static int32_t body(void *data, uint32_t pc) {
		auto &frame = *static_cast<GDScriptFunction::NativeFrame *>(data);
		if (pc || frame.missing || frame.function->get_argument_count() != int(sizeof...(Args))) {
			return invoke_frame<Wide>(data, pc);
		}
		return run(frame, std::index_sequence_for<Args...>{});
	}

	// Calls from the engine, such as _process and signals, need no frame if
	// the function only touches numbers of its own instance.
	static bool call(GDScriptFunction *fn, GDScriptInstance *self, const Variant **args, int, Callable::CallError &, GDScriptFunction::CallState *, Variant &out) {
		void *fields[std::size(Fields)];
		return self && borrow_members(self, Fields, std::size(Fields), fields) &&
				enter(fn, fields, args, out, std::index_sequence_for<Args...>{});
	}

	template <size_t... I>
	static bool enter(GDScriptFunction *fn, void **fields, [[maybe_unused]] const Variant **args, Variant &out, std::index_sequence<I...>) {
		if (!(fits<Args>(*args[I]) && ...)) {
			return false;
		}
		if constexpr (std::is_void_v<R>) {
			Symbol(fields, argument<Args>(*args[I])...);
			out = Variant();
		} else {
			out = boxed(Symbol(fields, argument<Args>(*args[I])...));
		}
		trace(fn);
		return true;
	}
};

// A rejected fast call reaches normal Godot argument preparation followed
// by the full-width native frame, without having executed the script twice.
template <auto Symbol, bool UsesSelf, FrameBody Wide = nullptr, bool ExactSelf = false>
struct Adapter;

template <class R, class... Args, R (*Symbol)(Args...), bool UsesSelf, FrameBody Wide, bool ExactSelf>
struct Adapter<Symbol, UsesSelf, Wide, ExactSelf> {
	template <size_t... I>
	static bool accepts(const Variant **args, std::index_sequence<I...>) {
		return (fits<Args>(*args[I]) && ...);
	}

	template <size_t... I>
	static R invoke(const Variant **args, std::index_sequence<I...>) {
		return Symbol(argument<Args>(*args[I])...);
	}

	static int32_t body(void *data, uint32_t pc) {
		if constexpr (Wide != nullptr) {
			return invoke_frame<Wide>(data, pc);
		}
		auto &frame = *static_cast<GDScriptFunction::NativeFrame *>(data);
		if (pc != 0 || frame.missing != 0 || frame.function->get_argument_count() != int(sizeof...(Args))) {
			frame.error = "Invalid scalar call frame.";
			return -1;
		}
		std::array<const Variant *, sizeof...(Args)> args;
		for (size_t i = 0; i < args.size(); ++i) {
			args[i] = &frame.stack[GDScriptFunction::FIXED_ADDRESSES_MAX + i];
		}
		Callable::CallError err;
		Receiver scope(frame.instance, err, &frame);
		const R result = invoke(args.data(), std::index_sequence_for<Args...>{});
		if (err.error != Callable::CallError::CALL_OK) {
			frame.error = "Scalar method call failed.";
		}
		if (!frame.error.is_empty()) {
			return -1;
		}
		frame.result = boxed(result);
		trace(frame.function);
		return 0;
	}

	static bool call(GDScriptFunction *fn, GDScriptInstance *self, const Variant **args, int, Callable::CallError &err, GDScriptFunction::CallState *, Variant &out) {
		// A pure tail loop cannot replace its own script. Check once before
		// entering it, including calls to a base implementation via super.
		if constexpr (ExactSelf) {
			if (!self || self->get_script() != fn->get_script()) {
				return false;
			}
		}
		if constexpr (Wide != nullptr) {
			if (!accepts(args, std::index_sequence_for<Args...>{})) {
				return false;
			}
		}
		R result;
		if constexpr (UsesSelf) {
			Receiver scope(self, err);
			result = invoke(args, std::index_sequence_for<Args...>{});
			if (err.error != Callable::CallError::CALL_OK) {
				out = Variant();
				return true;
			}
		} else {
			result = invoke(args, std::index_sequence_for<Args...>{});
		}
		trace(fn);
		out = boxed(result);
		return true;
	}
};
#endif
} // namespace GodotLLVM
