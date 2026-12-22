#ifdef GODOT_LLVM_DYNAMIC
// Loads the compiled scripts of one game into a template shared by all games.
#include "library.h"
#include "runtime.h"

#include "core/io/file_access.h"
#include "core/os/os.h"

namespace GodotLLVM {
namespace {
void *handle = nullptr;
LocalVector<Entry> entries;

// The exporter rejects larger signatures in link_library().
constexpr int MAX_ARGUMENTS = LIBRARY_MAX_ARGUMENTS;
constexpr int MAX_FIELDS = LIBRARY_MAX_FIELDS;

union Value {
	int32_t truth;
	int64_t integer;
	double number;
	uint8_t bytes[sizeof(Transform3D)];
	Value() {}
};

const LibraryEntry &entry_of(const GDScriptFunction *fn) {
	return *static_cast<const LibraryEntry *>(fn->get_native_entry());
}

Lane lane(uint8_t code) {
	return code >= uint8_t(Lane::MATH) ? Lane::MATH : Lane(code);
}

template <class T>
bool in_range(const Variant &value) {
	if (value.get_type() != Variant::INT) {
		return false;
	}
	const int64_t n = *VariantInternal::get_int(&value);
	return n >= int64_t(std::numeric_limits<T>::min()) && n <= int64_t(std::numeric_limits<T>::max());
}

// These match fits(), argument() and boxed() of the linked adapters.
bool accepts(uint8_t code, const Variant &value) {
	switch (lane(code)) {
		case Lane::UINT8: return in_range<uint8_t>(value);
		case Lane::UINT16: return in_range<uint16_t>(value);
		case Lane::UINT32: return in_range<uint32_t>(value);
		case Lane::INT8: return in_range<int8_t>(value);
		case Lane::INT16: return in_range<int16_t>(value);
		case Lane::INT32: return in_range<int32_t>(value);
		default: return true;
	}
}

const void *load(uint8_t code, const Variant &value, Value &storage) {
	switch (lane(code)) {
		case Lane::TRUTH:
			storage.truth = static_cast<int32_t>(value);
			return &storage;
		case Lane::DOUBLE:
			if (value.get_type() == Variant::FLOAT) {
				return VariantInternal::get_float(&value);
			}
			storage.number = static_cast<double>(value);
			return &storage;
		case Lane::TAG:
			storage.bytes[0] = value.get_type();
			return &storage;
		case Lane::VARIANT:
			return &value;
		case Lane::MATH:
			return VariantInternal::get_opaque_pointer(&value);
		default: {
			// Narrow through the value instead of the address. The template
			// can run on a big-endian host only if this stays independent.
			const int64_t n = *VariantInternal::get_int(&value);
			switch (lane(code)) {
				case Lane::UINT8:
				case Lane::INT8: {
					const uint8_t v = uint8_t(n);
					memcpy(storage.bytes, &v, sizeof(v));
				} break;
				case Lane::UINT16:
				case Lane::INT16: {
					const uint16_t v = uint16_t(n);
					memcpy(storage.bytes, &v, sizeof(v));
				} break;
				case Lane::UINT32:
				case Lane::INT32: {
					const uint32_t v = uint32_t(n);
					memcpy(storage.bytes, &v, sizeof(v));
				} break;
				default:
					storage.integer = n;
			}
			return &storage;
		}
	}
}

template <class T>
T read(const Value &value) {
	T result;
	memcpy(static_cast<void *>(&result), value.bytes, sizeof(T));
	return result;
}

Variant box(uint8_t code, const Value &value) {
	switch (lane(code)) {
		case Lane::TRUTH: return value.truth != 0;
		case Lane::INT64: return value.integer;
		case Lane::DOUBLE: return value.number;
		case Lane::UINT8: return int64_t(read<uint8_t>(value));
		case Lane::UINT16: return int64_t(read<uint16_t>(value));
		case Lane::UINT32: return int64_t(read<uint32_t>(value));
		case Lane::INT8: return int64_t(read<int8_t>(value));
		case Lane::INT16: return int64_t(read<int16_t>(value));
		case Lane::INT32: return int64_t(read<int32_t>(value));
		case Lane::MATH:
			switch (Variant::Type(code - uint8_t(Lane::MATH))) {
				case Variant::VECTOR2: return read<Vector2>(value);
				case Variant::VECTOR3: return read<Vector3>(value);
				case Variant::VECTOR4: return read<Vector4>(value);
				case Variant::COLOR: return read<Color>(value);
				case Variant::RECT2: return read<Rect2>(value);
				case Variant::TRANSFORM2D: return read<Transform2D>(value);
				case Variant::PLANE: return read<Plane>(value);
				case Variant::QUATERNION: return read<Quaternion>(value);
				case Variant::AABB: return read<AABB>(value);
				case Variant::BASIS: return read<Basis>(value);
				case Variant::TRANSFORM3D: return read<Transform3D>(value);
				default: return Variant();
			}
		default: return Variant();
	}
}

int32_t run_frame(const LibraryEntry &entry, GDScriptFunction::NativeFrame &frame, uint32_t pc) {
	Variant *stack = inline_slots ? frame.stack : nullptr;
	Variant *temps = stack ? stack + frame.function->aot_temp_base() : nullptr;
	return entry.frame(&frame, pc, stack, temps, &frame.line);
}

int32_t frame_body(void *data, uint32_t pc) {
	auto &frame = *static_cast<GDScriptFunction::NativeFrame *>(data);
	const int32_t result = run_frame(entry_of(frame.function), frame, pc);
	if (result == 0) {
		trace(frame.function);
	}
	return result;
}

int32_t recursive_body(void *data, uint32_t pc) {
	auto &frame = *static_cast<GDScriptFunction::NativeFrame *>(data);
	if (!(pc & RECURSIVE_STEP)) {
		return run_recursive(frame);
	}
	return run_frame(entry_of(frame.function), frame, pc & ~RECURSIVE_STEP);
}

int32_t field_body(void *data, uint32_t pc) {
	auto &frame = *static_cast<GDScriptFunction::NativeFrame *>(data);
	const LibraryEntry &entry = entry_of(frame.function);
	const uint8_t *types = entry.signature + 1;
	const int count = strlen(reinterpret_cast<const char *>(types));
	if (pc || frame.missing || frame.function->get_argument_count() != count) {
		return frame_body(data, pc);
	}
	const Variant *args = frame.stack + GDScriptFunction::FIXED_ADDRESSES_MAX;
	for (int i = 0; i < count; ++i) {
		if (!accepts(types[i], args[i])) {
			return frame_body(data, 0);
		}
	}
	void *fields[MAX_FIELDS];
	for (uint32_t i = 0; i < entry.field_count; ++i) {
		fields[i] = godot_llvm_rt_borrow(&frame, &entry.fields[i]);
		if (!fields[i]) {
			return frame_body(data, 0);
		}
	}
	Value storage[MAX_ARGUMENTS], result;
	const void *values[MAX_ARGUMENTS];
	for (int i = 0; i < count; ++i) {
		values[i] = load(types[i], args[i], storage[i]);
	}
	entry.call(fields, values, &result);
	frame.result = box(entry.signature[0], result);
	trace(frame.function);
	return 0;
}

int32_t typed_body(void *data, uint32_t pc) {
	auto &frame = *static_cast<GDScriptFunction::NativeFrame *>(data);
	const LibraryEntry &entry = entry_of(frame.function);
	if (entry.frame) {
		return frame_body(data, pc);
	}
	const uint8_t *types = entry.signature + 1;
	const int count = strlen(reinterpret_cast<const char *>(types));
	if (pc != 0 || frame.missing != 0 || frame.function->get_argument_count() != count) {
		frame.error = "Invalid scalar call frame.";
		return -1;
	}
	Value storage[MAX_ARGUMENTS], result;
	const void *values[MAX_ARGUMENTS];
	for (int i = 0; i < count; ++i) {
		values[i] = load(types[i], frame.stack[GDScriptFunction::FIXED_ADDRESSES_MAX + i], storage[i]);
	}
	Callable::CallError err;
	Receiver scope(frame.instance, err, &frame);
	entry.call(nullptr, values, &result);
	if (err.error != Callable::CallError::CALL_OK) {
		frame.error = "Scalar method call failed.";
	}
	if (!frame.error.is_empty()) {
		return -1;
	}
	frame.result = box(entry.signature[0], result);
	trace(frame.function);
	return 0;
}

bool typed_call(GDScriptFunction *fn, GDScriptInstance *self, const Variant **args, int, Callable::CallError &err, GDScriptFunction::CallState *, Variant &out) {
	const LibraryEntry &entry = entry_of(fn);
	if ((entry.flags & ENTRY_EXACT_SELF) && (!self || self->get_script() != fn->get_script())) {
		return false;
	}
	const uint8_t *types = entry.signature + 1;
	Value storage[MAX_ARGUMENTS], result;
	const void *values[MAX_ARGUMENTS];
	for (int i = 0; types[i]; ++i) {
		if (entry.frame && !accepts(types[i], *args[i])) {
			return false;
		}
		values[i] = load(types[i], *args[i], storage[i]);
	}
	if (entry.flags & ENTRY_RECEIVER) {
		Receiver scope(self, err);
		entry.call(nullptr, values, &result);
		if (err.error != Callable::CallError::CALL_OK) {
			out = Variant();
			return true;
		}
	} else {
		entry.call(nullptr, values, &result);
	}
	trace(fn);
	out = box(entry.signature[0], result);
	return true;
}

bool bind_entries(const Library &library) {
	entries.resize(library.entry_count);
	for (uint32_t i = 0; i < library.entry_count; ++i) {
		const LibraryEntry &entry = library.entries[i];
		Entry &bound = entries[i];
		bound.call = nullptr;
		if (!entry.call) {
			bound.body = entry.flags & ENTRY_RECURSIVE ? recursive_body : frame_body;
			continue;
		}
		ERR_FAIL_COND_V(strlen(reinterpret_cast<const char *>(entry.signature)) > MAX_ARGUMENTS || entry.field_count > MAX_FIELDS, false);
		if (entry.field_count) {
			bound.body = field_body;
			continue;
		}
		bound.body = typed_body;
		if (!(entry.flags & ENTRY_CHECKED)) {
			bound.call = typed_call;
		}
	}
	return true;
}

bool bind_runtime(const Library &library) {
	HashMap<String, void *> symbols;
	for (const RuntimeSymbol *symbol = runtime_symbols; symbol->name; ++symbol) {
		symbols.insert(symbol->name, symbol->address);
	}
	for (int i = 0; library.imports[i]; ++i) {
		void *const *found = symbols.getptr(library.imports[i]);
		ERR_FAIL_NULL_V_MSG(found, false, vformat("godot-llvm: this template lacks the runtime function %s.", library.imports[i]));
		library.runtime[i] = *found;
	}
	return true;
}
} // namespace

bool open_library(Table &table) {
#if defined(MACOS_ENABLED)
	const String platform = "macos";
#elif defined(WINDOWS_ENABLED)
	const String platform = "windows";
#elif defined(ANDROID_ENABLED)
	const String platform = "android";
#else
	const String platform = "linuxbsd";
#endif
#ifdef DEBUG_ENABLED
	const bool debug = true;
#else
	const bool debug = false;
#endif
	const String file = library_file(platform, Engine::get_singleton()->get_architecture_name(), debug);
	OS *os = OS::get_singleton();
	const String path = platform == "android" ? file : os->get_executable_path().get_base_dir().path_join(file);
	ERR_FAIL_COND_V_MSG(os->open_dynamic_library(path, handle) != OK, false,
			vformat("godot-llvm: cannot load the compiled scripts from %s. Keep the library next to the game.", file));
	void *symbol = nullptr;
	ERR_FAIL_COND_V_MSG(os->get_dynamic_library_symbol_handle(handle, "godot_llvm_game", symbol) != OK, false,
			"godot-llvm: not a game library: " + file);
	const Library &library = *static_cast<const Library *>(symbol);
	const String abi = String(GODOT_LLVM_LIBRARY_ABI) + (sizeof(real_t) == 8 ? "-double" : "");
	ERR_FAIL_COND_V_MSG(abi != library.abi, false,
			vformat("godot-llvm: %s uses %s, this template needs %s. Export with the matching release.", file, library.abi, abi));
	if (!bind_runtime(library) || !bind_entries(library)) {
		return false;
	}
	table = { library.digest, entries.ptr(), library.names, library.sites, library.metadata,
		library.compressed_size, library.raw_size, library.entry_count, library.full_bytecode != 0, library.entries };
	return true;
}

void clear_library() {
	// Scripts can still run during shutdown, so the code stays loaded.
	entries.reset();
}
} // namespace GodotLLVM
#endif
