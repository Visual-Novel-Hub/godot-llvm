#pragma once

#include "settings.h"

#include <array>
#include <limits>
#include <type_traits>
#include "core/variant/variant_internal.h"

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
