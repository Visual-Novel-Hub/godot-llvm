#include "generator.h"
#include "core/object/method_bind.h"
#include <initializer_list>
#include "../runtime.h"
#include "modules/gdscript/gdscript_byte_codegen.h"
#include "modules/gdscript/gdscript_compiler.h"

namespace {
using Address = GDScriptCodeGenerator::Address;
static_assert(Address::CONSTANT == 3 && Address::LOCAL_VARIABLE == 4 && Address::FUNCTION_PARAMETER == 5 && Address::TEMPORARY == 6);
static_assert(Variant::BOOL == 1 && Variant::INT == 2 && Variant::FLOAT == 3);
static_assert(Variant::OP_DIVIDE == 9 && Variant::OP_MODULE == 12 && Variant::OP_POWER == 13 && Variant::OP_SHIFT_LEFT == 14 && Variant::OP_SHIFT_RIGHT == 15);
static_assert(Variant::OP_EQUAL == 0 && Variant::OP_ADD == 6 && Variant::OP_NEGATE == 10 && Variant::OP_BIT_AND == 16 && Variant::OP_NOT == 23);

uint32_t tag(const GDScriptDataType &type) {
	return type.kind == GDScriptDataType::BUILTIN ? uint32_t(type.builtin_type) : 0;
}

static_assert(Variant::VECTOR2 == 5 && Variant::VECTOR3 == 9 && Variant::VECTOR4 == 12);
static_assert(Variant::PACKED_BYTE_ARRAY == 29 && Variant::PACKED_FLOAT64_ARRAY == 33 &&
		Variant::PACKED_VECTOR2_ARRAY == 35 && Variant::PACKED_VECTOR3_ARRAY == 36 && Variant::PACKED_VECTOR4_ARRAY == 38);
static_assert(Variant::VARIANT_MAX <= 256);

bool vector_type(uint32_t type) {
	return type == Variant::VECTOR2 || type == Variant::VECTOR3 || type == Variant::VECTOR4;
}

// The low byte is the bit width. Only ABI tags use these values, never
// Variant tags, addresses, script signatures or bytecode constants.
enum CompactType : uint32_t {
	U8 = 0x108, U16 = 0x110, U32 = 0x120,
	I8 = 0x208, I16 = 0x210, I32 = 0x220,
	TYPE_TAG = 0x308,
};

uint32_t enum_repr(const GDScriptParser::DataType &type) {
	if (type.kind != GDScriptParser::DataType::ENUM || type.is_meta_type || type.enum_values.is_empty()) {
		return 0;
	}
	int64_t lo = 0, hi = 0;
	for (const auto &item : type.enum_values) {
		lo = MIN(lo, item.value);
		hi = MAX(hi, item.value);
	}
	if (lo >= 0) {
		return hi <= UINT8_MAX ? U8 : hi <= UINT16_MAX ? U16 : hi <= UINT32_MAX ? U32 : 0;
	}
	if (lo >= INT8_MIN && hi <= INT8_MAX) {
		return I8;
	}
	if (lo >= INT16_MIN && hi <= INT16_MAX) {
		return I16;
	}
	return lo >= INT32_MIN && hi <= INT32_MAX ? I32 : 0;
}

String abi_type(uint32_t type) {
	switch (type) {
		case Variant::BOOL: return "int32_t";
		case Variant::INT: return "int64_t";
		case Variant::FLOAT: return "double";
		case Variant::VECTOR2: return "Vector2";
		case Variant::VECTOR3: return "Vector3";
		case Variant::VECTOR4: return "Vector4";
		case U8: return "uint8_t";
		case U16: return "uint16_t";
		case U32: return "uint32_t";
		case I8: return "int8_t";
		case I16: return "int16_t";
		case I32: return "GodotLLVM::Signed32";
		case TYPE_TAG: return "GodotLLVM::VariantTag";
		default: return String();
	}
}

class Generator final : public GDScriptCodeGenerator {
	GDScriptByteCodeGenerator vm;
	ScriptExport &unit;
	AotExport *out;
	Binding binding;
	int lambda_id;
	GDScript *owner = nullptr;
	HashMap<uint32_t, GDScript *> classes;
	StringName method;
	int line = 0;
	int current_line = 0;
	int optional = 0;
	Vector<uint32_t> ternary;
	Vector<uint32_t> counters;
	uint32_t rhs = 0;
	bool pattern_only = false;
	Vector<uint32_t> parameter_repr;
	uint32_t result_repr = 0;
	uint32_t projected_slot = UINT32_MAX;

	AotAddress addr(const Address &value) const {
		const bool projected = value.mode == Address::FUNCTION_PARAMETER && value.address == projected_slot;
		return { uint32_t(value.mode), value.address, projected ? uint32_t(Variant::INT) : tag(value.type) };
	}

	// Enum values are open integers in GDScript. Narrow an output only for
	// an identity projection of a range-checked parameter. Arithmetic stays
	// i64, even if the script annotates the result with an enum name.
	void aot_function(const GDScriptParser::FunctionNode *fn) override {
		using Node = GDScriptParser::Node;
		if (fn->source_lambda || fn->rest_parameter || fn->is_coroutine) {
			return;
		}
		for (const auto *param : fn->parameters) {
			parameter_repr.push_back(enum_repr(param->type_constraint));
		}
		if (!fn->body || fn->body->statements.size() != 1 || fn->body->statements[0]->type != Node::RETURN) {
			return;
		}
		const auto &ret = fn->return_type_constraint;
		if (ret.is_hard_type() && ret.kind != GDScriptParser::DataType::VARIANT && ret.builtin_type != Variant::INT) {
			return;
		}
		const auto *expr = static_cast<const GDScriptParser::ReturnNode *>(fn->body->statements[0])->return_value;
		uint32_t repr = enum_repr(ret);
		bool type_query = false;
		while (expr) {
			if (expr->type == Node::CAST && expr->type_constraint.builtin_type == Variant::INT) {
				if (uint32_t cast = enum_repr(expr->type_constraint)) {
					repr = cast;
				}
				expr = static_cast<const GDScriptParser::CastNode *>(expr)->operand;
			} else if (expr->type == Node::CALL) {
				const auto *call = static_cast<const GDScriptParser::CallNode *>(expr);
				if (call->get_callee_type() != Node::IDENTIFIER || call->arguments.size() != 1 || call->is_super) {
					return;
				}
				if (call->function_name == SNAME("typeof")) {
					type_query = true;
				} else if (call->function_name != SNAME("int")) {
					return;
				}
				expr = call->arguments[0];
				if (type_query) {
					break;
				}
			} else {
				break;
			}
		}
		if (!expr || expr->type != Node::IDENTIFIER) {
			return;
		}
		const auto *ident = static_cast<const GDScriptParser::IdentifierNode *>(expr);
		if (ident->source != GDScriptParser::IdentifierNode::FUNCTION_PARAMETER) {
			return;
		}
		const uint32_t *index = fn->parameters_indices.getptr(ident->name);
		if (!index) {
			return;
		}
		const auto &src = fn->parameters[*index]->type_constraint;
		const bool dynamic = !src.is_hard_type() || src.kind == GDScriptParser::DataType::VARIANT;
		if (type_query) {
			if (!dynamic) {
				return;
			}
			parameter_repr.write[*index] = TYPE_TAG;
			result_repr = U8;
		} else if (dynamic || src.builtin_type == Variant::INT) {
			if (parameter_repr[*index]) {
				repr = parameter_repr[*index];
			}
			if (repr) {
				parameter_repr.write[*index] = repr;
				result_repr = repr;
			}
		}
	}

	// The high byte describes keys, the low byte describes values. Keep
	// class and script constraints in Godot's container type descriptor.
	static uint32_t dictionary_type(const Address &base) {
		const auto key = base.type.get_container_element_type_or_variant(0);
		const auto value = base.type.get_container_element_type_or_variant(1);
		return (uint32_t(key.builtin_type) << 8) | uint32_t(value.builtin_type);
	}

	void indexed(bool write, const Address &base, const Address &key, const Address &value) {
		if (tag(base.type) == Variant::DICTIONARY) {
			emit(write ? "dict_set" : "dict_get", { id(value), id(base), id(key), dictionary_type(base) | (tag(key.type) == Variant::INT ? 0x10000u : 0u) });
		} else if (write) {
			emit("set", { id(base), id(key), id(value) });
		} else {
			emit("get", { id(value), id(base), id(key) });
		}
	}

	// The same event feeds the typed body and the guarded frame body.
	// An instance method includes the receiver as its first operand.
	void math_call(const Address &dst, const StringName &name, const Vector<Address> &args, const Address *base = nullptr) {
		if (pattern_only) {
			return;
		}
		if (base && tag(base->type) == Variant::DICTIONARY) {
			const uint32_t op = name == SNAME("has") && args.size() == 1 ? 1 :
					name == SNAME("get") && (args.size() == 1 || args.size() == 2) ? 2 :
					name == SNAME("size") && args.is_empty() ? 3 :
					name == SNAME("is_empty") && args.is_empty() ? 4 : 0;
			if (op) {
				godot_llvm_reject(out, "dictionary method uses frame");
				emit("dict_method", { id(dst), id(*base), op, intern(name), dictionary_type(*base) }, &args);
				return;
			}
		}
		if (!base && name == SNAME("typeof") && args.size() == 1) {
			if (args[0].mode == Address::FUNCTION_PARAMETER && args[0].address == projected_slot) {
				godot_llvm_assign(out, addr(dst), addr(args[0]));
			} else {
				godot_llvm_reject(out, "dynamic typeof");
			}
			emit("typeof", { id(dst), id(args[0]) });
			return;
		}
		LocalVector<AotAddress> inputs;
		if (base) {
			inputs.push_back(addr(*base));
		}
		for (const Address &a : args) {
			inputs.push_back(addr(a));
		}
		const Variant::Type type = base ? Variant::Type(tag(base->type)) : Variant::NIL;
		bool exact = base ? type != Variant::NIL && !Variant::is_builtin_method_vararg(type, name) &&
				Variant::get_builtin_method_argument_count(type, name) == args.size() && Variant::get_validated_builtin_method(type, name) :
				!Variant::is_utility_function_vararg(name) && Variant::get_utility_function_argument_count(name) == args.size() && Variant::get_validated_utility_function(name);
		for (int i = 0; exact && i < args.size(); ++i) {
			const auto t = base ? Variant::get_builtin_method_argument_type(type, name, i) : Variant::get_utility_function_argument_type(name, i);
			exact = t != Variant::NIL && tag(args[i].type) == t;
		}
		const uint32_t site = exact ? unit.names.validated(base ? 1 : 2, type, name) : intern(name);
		godot_llvm_math(out, addr(dst), String(name).utf8().get_data(), site, base != nullptr, inputs.ptr(), inputs.size());
	}

	static uint32_t id(const Address &a) {
		return (uint32_t(a.mode) << 28) | a.address;
	}
	static uint32_t local(int index) {
		return (uint32_t(Address::LOCAL_VARIABLE) << 28) | uint32_t(index);
	}

	uint32_t intern(const StringName &name) {
		return unit.names.intern(name);
	}

	void emit(const char *helper, std::initializer_list<uint32_t> fixed, const Vector<Address> *args = nullptr) {
		if (pattern_only) {
			return;
		}
		LocalVector<uint32_t> indices;
		if (args) {
			for (const Address &a : *args) {
				indices.push_back(id(a));
			}
		}
		godot_llvm_emit(out, helper, fixed.begin(), fixed.size(),
				indices.ptr(), args ? int(indices.size()) : -1);
	}

	void flow(const char *action, uint32_t target = 0) {
		if (!pattern_only) {
			godot_llvm_control(out, action, target);
		}
	}

	// Only side-effect-free, disjoint integer labels may bypass the VM's
	// comparison chain. Its events still build the bytecode and frame layout.
	bool aot_begin_match(const Address &value, const GDScriptParser::MatchNode *match) override {
		using Pattern = GDScriptParser::PatternNode;
		LocalVector<AotCase> cases;
		HashSet<int64_t> seen;
		const uint32_t count = match->branches.size();
		uint32_t fallback = count;
		for (uint32_t i = 0; i < count; ++i) {
			const auto *branch = match->branches[i];
			if (branch->guard_body) {
				return false;
			}
			for (const auto *pattern : branch->patterns) {
				if (pattern->pattern_type == Pattern::PT_WILDCARD && i + 1 == count && branch->patterns.size() == 1) {
					fallback = i;
					continue;
				}
				const Variant *key = nullptr;
				if (pattern->pattern_type == Pattern::PT_LITERAL) {
					key = &pattern->literal->value;
				} else if (pattern->pattern_type == Pattern::PT_EXPRESSION && pattern->expression->is_constant) {
					key = &pattern->expression->reduced_value;
				}
				if (!key || key->get_type() != Variant::INT || seen.has(int64_t(*key))) {
					return false;
				}
				seen.insert(int64_t(*key));
				cases.push_back({ int64_t(*key), i });
			}
		}
		if (cases.is_empty()) {
			return false;
		}
		godot_llvm_reject(out, "integer match uses frame");
		godot_llvm_switch(out, id(value), cases.ptr(), cases.size(), count, fallback);
		pattern_only = true;
		return true;
	}

	void aot_begin_case(uint32_t index) override {
		pattern_only = false;
		flow("case", index);
		emit("line", { uint32_t(current_line) });
	}

	void aot_end_case() override {
		pattern_only = true;
	}

	void aot_end_match() override {
		pattern_only = false;
		flow("endmatch");
	}

	void binary(const Address &dst, Variant::Operator op, const Address &lhs, const Address &rhs) {
		emit("math_binary", { id(dst), uint32_t(op), id(lhs), id(rhs), tag(dst.type), tag(lhs.type), tag(rhs.type) });
	}

	void condition(const Address &a, const char *action) {
		emit("truth", { id(a) });
		flow(action);
	}

	void clear_pending() {
		for (int index : vm.aot_pending()) {
			emit("reset", { id(Address(Address::TEMPORARY, index)), 0 });
		}
	}

	void clear(const Address &a) {
		if (a.type.has_container_element_types()) {
			Vector<Address> empty;
			container(a, a.type.get_container_element_type_or_variant(0), a.type.get_container_element_type_or_variant(1), empty, a.type.builtin_type == Variant::DICTIONARY);
		} else {
			emit("reset", { id(a), tag(a.type) });
		}
	}

	// The bytecode generator has already interned these exact script constants.
	// Keep the index, since raw Script pointers cannot cross the export boundary.
	uint32_t script_constant(const GDScriptDataType &type) {
		return type.script_type ? id(Address(Address::CONSTANT, vm.add_or_get_constant(type.script_type))) : 0;
	}

	void container(const Address &dst, const GDScriptDataType &key, const GDScriptDataType &value, const Vector<Address> &items, bool dict) {
		emit("container", { id(dst), uint32_t(dict), uint32_t(key.builtin_type), uint32_t(value.builtin_type),
				script_constant(key), script_constant(value), intern(key.native_type), intern(value.native_type) }, &items);
	}

	void check_container(const Address &dst, const Address &src, const GDScriptDataType &type, bool assign) {
		const auto key = type.get_container_element_type_or_variant(0);
		const auto value = type.get_container_element_type_or_variant(1);
		emit("check_container", { id(dst), id(src), uint32_t(assign), uint32_t(type.builtin_type),
				uint32_t(key.builtin_type), uint32_t(value.builtin_type), script_constant(key), script_constant(value),
				intern(key.native_type), intern(value.native_type) });
	}

	void assign_value(const Address &dst, const Address &src, bool convert) {
		if (dst.type.has_container_element_types()) {
			check_container(dst, src, dst.type, true);
		} else if (convert && dst.type.kind != GDScriptDataType::BUILTIN && dst.type.has_type()) {
			type_op("assign_object", dst, src, dst.type);
		} else {
			const bool different = tag(dst.type) && tag(src.type) && tag(dst.type) != tag(src.type);
			if (!convert && !different && tag(dst.type) && tag(dst.type) == tag(src.type) && (dst.mode == Address::LOCAL_VARIABLE || (src.mode == Address::TEMPORARY && dst.mode == Address::MEMBER))) {
				emit("typed_assign", { id(dst), id(src), tag(dst.type) });
			} else {
				emit("assign", { id(dst), id(src), convert || different ? tag(dst.type) : 0 });
			}
		}
	}

	void range(const Address &from, const Address &to, const Address &step) {
		uint32_t base = counters[counters.size() - 1];
		emit("assign", { base + 1, id(from), Variant::INT });
		emit("assign", { base + 2, id(to), Variant::INT });
		emit("assign", { base + 3, id(step), Variant::INT });
	}

	void iterate(const Address &variable, bool convert, bool is_range) {
		const uint32_t base = counters[counters.size() - 1];
		const uint32_t type = convert ? tag(variable.type) : 0;
		const char *helper = is_range ? "range" : "iterate";
		emit(helper, { base, id(variable), type, 1 });
		flow("for");
		emit(helper, { base, id(variable), type, 0 });
		flow("for_next");
	}

	void defaults() {
		if (optional) {
			emit("missing", { uint32_t(optional) });
			flow("if");
		}
	}
	void default_value(const Address &dst, const Address &src, bool convert) {
		assign_value(dst, src, convert);
		flow("endif");
		--optional;
		defaults();
	}

	void type_op(const char *helper, const Address &dst, const Address &src, const GDScriptDataType &type) {
		if (type.has_container_element_types() && strcmp(helper, "test") == 0) {
			check_container(dst, src, type, false);
			return;
		}
		emit(helper, { id(dst), id(src), uint32_t(type.builtin_type), script_constant(type), intern(type.native_type) });
	}

	void global(const Address &dst, int index) {
		for (const auto &pair : GDScriptLanguage::get_singleton()->get_global_map()) {
			if (pair.value == index) {
				emit("global", { id(dst), intern(pair.key) });
				return;
			}
		}
		godot_llvm_vm_only(out, "unknown global");
	}

	void begin(GDScript *script, const StringName &name, bool is_static, const GDScriptDataType &result) {
		owner = script;
		method = name;
		binding.signature = String(is_static ? "S" : "I") + itos(tag(result));
		const uint32_t abi = result_repr ? result_repr : tag(result);
		binding.vector_result = vector_type(abi);
		binding.result = abi_type(abi);
		const String symbol = unit.prefix + itos(unit.next++);
		godot_llvm_begin_function(out, symbol.utf8().get_data(), abi);
		check_precision(abi);
	}

	void check_precision(uint32_t type) {
		// Double precision builds retain Godot's Variant vector operators.
		if (sizeof(real_t) != 4 && vector_type(type)) {
			godot_llvm_reject(out, "double precision vectors");
		}
	}

	void declare(Address::AddressMode mode, uint32_t slot, const GDScriptDataType &type) {
		check_precision(tag(type));
		godot_llvm_declare(out, { uint32_t(mode), slot, tag(type) });
	}

	void parameter(uint32_t slot, const GDScriptDataType &type, bool optional) {
		if (optional) {
			++this->optional;
			godot_llvm_reject(out, "default argument");
		}
		binding.signature += "," + itos(tag(type));
		const int index = binding.parameters.size();
		uint32_t abi = tag(type);
		if (index < parameter_repr.size() && parameter_repr[index]) {
			abi = parameter_repr[index];
			binding.guarded = true;
			if (!type.has_type()) {
				projected_slot = slot;
			}
		}
		check_precision(abi);
		const bool packed_vector = abi == Variant::PACKED_VECTOR2_ARRAY || abi == Variant::PACKED_VECTOR3_ARRAY || abi == Variant::PACKED_VECTOR4_ARRAY;
		if (packed_vector && sizeof(real_t) != 4) {
			godot_llvm_reject(out, "double precision packed vectors");
		}
		const bool packed = (abi >= Variant::PACKED_BYTE_ARRAY && abi <= Variant::PACKED_FLOAT64_ARRAY) || packed_vector;
		if (abi == Variant::ARRAY && type.has_container_element_type(0)) {
			const auto elem = tag(type.get_container_element_type_or_variant(0));
			if (elem == Variant::INT || elem == Variant::FLOAT || (sizeof(real_t) == 4 && vector_type(elem))) {
				// Let Godot check the element type before borrowing the buffer.
				binding.checked = true;
				abi = 0x400 | elem;
			}
		}
		const String cpp = (packed || (abi & 0x400)) ? String("const Variant *") : abi_type(abi);
		binding.parameters.push_back(vector_type(abi) ? "const " + cpp + " *" : cpp);
		godot_llvm_parameter(out, { Address::FUNCTION_PARAMETER, slot, abi });
	}

	void literal(uint32_t slot, const Variant &value) {
		if (value.get_type() == Variant::OBJECT) {
			if (auto *script = Object::cast_to<GDScript>(value.get_validated_object())) {
				classes.insert(slot, script);
			}
		}
		if (value.get_type() == Variant::DICTIONARY) {
			const Dictionary map = value;
			if (map.is_read_only() && map.size() >= 16 && map.size() <= 65536) {
				LocalVector<uint32_t> pairs;
				for (const KeyValue<Variant, Variant> &item : map) {
					if (item.key.get_type() != Variant::INT || item.value.get_type() != Variant::INT) {
						pairs.clear();
						break;
					}
					const uint64_t k = uint64_t(int64_t(item.key)), v = uint64_t(int64_t(item.value));
					pairs.push_back(uint32_t(k));
					pairs.push_back(uint32_t(k >> 32));
					pairs.push_back(uint32_t(v));
					pairs.push_back(uint32_t(v >> 32));
				}
				if (!pairs.is_empty()) {
					godot_llvm_emit(out, "frozen", &slot, 1, pairs.ptr(), pairs.size());
				}
			}
		}
		check_precision(value.get_type());
		uint64_t bits = 0;
		switch (value.get_type()) {
			case Variant::VECTOR2: {
				const Vector2 v = value;
				godot_llvm_vector_constant(out, slot, Variant::VECTOR2, v.x, v.y, 0, 0);
				return;
			}
			case Variant::VECTOR3: {
				const Vector3 v = value;
				godot_llvm_vector_constant(out, slot, Variant::VECTOR3, v.x, v.y, v.z, 0);
				return;
			}
			case Variant::VECTOR4: {
				const Vector4 v = value;
				godot_llvm_vector_constant(out, slot, Variant::VECTOR4, v.x, v.y, v.z, v.w);
				return;
			}
			case Variant::INT: bits = uint64_t(int64_t(value)); break;
			case Variant::BOOL: bits = bool(value); break;
			case Variant::FLOAT: {
				double number = value;
				memcpy(&bits, &number, sizeof(bits));
			} break;
			default: break;
		}
		godot_llvm_constant(out, slot, value.get_type(), bits);
	}

	void assertion(const Address &test, const Address &message) {
		binding.checked = true;
		if (message.mode != Address::NIL && message.mode != Address::CONSTANT) {
			godot_llvm_reject(out, "dynamic assertion message");
			return;
		}
		godot_llvm_assert(out, addr(test), id(message), current_line);
	}

	void component(const Address &vector, const StringName &name, const Address &scalar, bool write) {
		const int lane = name == SNAME("x") ? 0 : name == SNAME("y") ? 1 : name == SNAME("z") ? 2 : name == SNAME("w") ? 3 : -1;
		if (lane < 0 || !vector_type(tag(vector.type))) {
			godot_llvm_reject(out, "named property");
			return;
		}
		godot_llvm_component(out, addr(vector), lane, addr(scalar), write);
	}

	void frame_bound(const Address &dst, const Address &base, const MethodBind *bind, const Vector<Address> &args, bool validated) {
		if (pattern_only) {
			return;
		}
		using Call = GodotLLVM::BoundCall;
		Call call = validated ? Call::VALIDATED : Call::GENERIC;
		const StringName &cls = bind->get_instance_class();
		const StringName &name = bind->get_name();
		const int n = args.size();
		if (cls == SNAME("Input")) {
			if (name == SNAME("is_action_pressed") && n == 1) {
				call = Call::INPUT_PRESSED;
			} else if (name == SNAME("get_vector") && n == 4) {
				call = Call::INPUT_VECTOR;
			}
		} else if (cls == SNAME("ShaderMaterial") && name == SNAME("set_shader_parameter") && n == 2) {
			call = Call::SHADER_PARAMETER;
		} else if (cls == SNAME("Node3D") && n == 1) {
			if (name == SNAME("rotate_y")) {
				call = Call::ROTATE_Y;
			} else if (name == SNAME("look_at")) {
				call = Call::LOOK_AT;
			}
		} else if (cls == SNAME("Camera3D") && name == SNAME("project_ray_normal") && n == 1) {
			call = Call::PROJECT_RAY_NORMAL;
		} else if (cls == SNAME("CharacterBody3D") && name == SNAME("move_and_slide") && !n) {
			call = Call::MOVE_AND_SLIDE;
		}
		emit("bound", { id(dst), id(base), intern(cls), intern(name), uint32_t(call) }, &args);
	}

	void frame_set(const Address &base, const Address &src, const StringName &name) {
		const auto type = Variant::Type(tag(base.type));
		const bool exact = type && Variant::get_member_validated_setter(type, name) && tag(src.type) == Variant::get_member_type(type, name);
		emit("set_named", { id(base), id(src), exact ? unit.names.validated(4, type, name) : intern(name) });
	}

	void frame_get(const Address &dst, const Address &base, const StringName &name) {
		const auto type = Variant::Type(tag(base.type));
		const uint32_t site = type && Variant::get_member_validated_getter(type, name) ? unit.names.validated(3, type, name) : intern(name);
		const int lane = name == SNAME("x") ? 0 : name == SNAME("y") ? 1 : name == SNAME("z") ? 2 : name == SNAME("w") ? 3 : -1;
		if (sizeof(real_t) == 4 && lane >= 0 && vector_type(tag(base.type)) && tag(dst.type) == Variant::FLOAT) {
			emit("component", { id(dst), id(base), site, tag(base.type), uint32_t(lane) });
		} else {
			emit("get_named", { id(dst), id(base), site });
		}
	}

	void frame_construct(const Address &dst, Variant::Type type, const Vector<Address> &args) {
		if (sizeof(real_t) == 4 && vector_type(type) && type == tag(dst.type) && args.size() <= 4) {
			uint32_t tags = 0;
			for (int i = 0; i < args.size(); ++i) {
				tags |= tag(args[i].type) << (8 * i);
			}
			emit("vector_init", { id(dst), uint32_t(type), tags }, &args);
		} else {
			emit("construct", { id(dst), uint32_t(type) }, &args);
		}
	}

	void scalar_construct(const Address &dst, Variant::Type type, const Vector<Address> &args) {
		const int lanes = type == Variant::VECTOR2 ? 2 : type == Variant::VECTOR3 ? 3 : type == Variant::VECTOR4 ? 4 : 0;
		if (lanes && tag(dst.type) == uint32_t(type) && (args.is_empty() || args.size() == lanes)) {
			godot_llvm_zero(out, addr(dst));
			for (int i = 0; i < args.size(); ++i) {
				godot_llvm_component(out, addr(dst), i, addr(args[i]), true);
			}
		} else if (args.size() == 1 && tag(dst.type) == uint32_t(type)) {
			godot_llvm_assign(out, addr(dst), addr(args[0]));
		} else {
			godot_llvm_reject(out, "Variant constructor");
		}
	}

	bool direct(const Address &dst, const Address &base, const StringName &name, const Vector<Address> &args) {
		if (!unit.targets || unit.targets->is_empty() || pattern_only || name == SNAME("_ready")) {
			return false;
		}
		GDScript *script = nullptr;
		const bool self = base.mode == Address::SELF || base.mode == Address::CLASS;
		const bool constant = base.mode == Address::CONSTANT && classes.has(base.address);
		if (self) {
			script = owner;
		} else if (constant) {
			script = classes[base.address];
		} else {
			script = Object::cast_to<GDScript>(base.type.script_type);
		}
		if (!script) {
			return false;
		}
		const Binding *fn = unit.targets->getptr(script->get_fully_qualified_name() + "::" + String(name));
		if (!fn || fn->parameters.size() != args.size() || fn->result != abi_type(tag(dst.type))) {
			return false;
		}
		const bool is_static = fn->signature.begins_with("S");
		if (is_static != (constant || base.mode == Address::CLASS)) {
			return false;
		}
		LocalVector<AotAddress> inputs;
		for (int i = 0; i < args.size(); ++i) {
			const uint32_t type = tag(args[i].type);
			if ((type != Variant::INT && type != Variant::FLOAT) || abi_type(type) != fn->parameters[i]) {
				return false;
			}
			inputs.push_back(addr(args[i]));
		}
		const uint32_t expected = is_static ? UINT32_MAX : self ? 0 : intern(script->get_fully_qualified_name()) + 1;
		godot_llvm_direct(out, addr(dst), fn->symbol.utf8().get_data(), id(base), intern(name), expected, inputs.ptr(), inputs.size());
		return true;
	}

	void script_call(const Address &dst, const Address &base, const StringName &name, const Vector<Address> &args) {
		if (direct(dst, base, name, args)) {
			return;
		}
		if (base.mode == Address::SELF) {
			dispatch(dst, name, args);
		} else {
			godot_llvm_reject(out, "dynamic script call");
		}
		emit("call", { id(dst), id(base), intern(name) }, &args);
	}

	void dispatch(const Address &dst, const StringName &name, const Vector<Address> &args) {
		if (!args.is_empty() || binding.signature.begins_with("S")) {
			godot_llvm_reject(out, "unsupported method arguments or receiver");
			return;
		}
		binding.receiver = true;
		godot_llvm_call_self(out, addr(dst), String(name).utf8().get_data());
	}

	void finish(GDScriptFunction *fn) {
		binding.signature = fn->aot_signature();
		emit("layout", { uint32_t(fn->aot_temp_base()), uint32_t(fn->get_max_stack_size()) });
		const int status = godot_llvm_finish_function(out);
		binding.qualified = lambda_id ? String() : owner->get_fully_qualified_name() + "::" + String(method);
		binding.key = GodotLLVM::key(owner, method, line, lambda_id);
		const String message = String::utf8(godot_llvm_message(out));
		if (status == 0) {
			binding.frame = godot_llvm_uses_frame(out);
			binding.symbol = message;
			unit.bindings.push_back(binding);
		} else if (status > 0 && unit.targets) {
			const int at = godot_llvm_error_line(out);
			print_line(vformat("godot-llvm VM %s at line %d (%s)", binding.key, at ? at : line, message));
		}
	}

public:
	Generator(ScriptExport &script, int nested) : unit(script), out(script.out), lambda_id(nested) {}
#include "events.gen.inc"
};

thread_local ScriptExport *current = nullptr;

GDScriptCodeGenerator *observe(GDScript *script, int nested) {
	if (script->get_script_path() != current->path) {
		return nullptr;
	}
	return memnew(Generator(*current, nested));
}
} // namespace

Error ScriptExport::run(GDScript *script, bool debug) {
	ERR_FAIL_COND_V(current || GDScriptCompiler::aot_generator, ERR_BUSY);
	current = this;
	GDScriptCompiler::aot_generator = observe;
	GDScriptCompiler::aot_strip_debug = !debug;
	const Error result = script->reload(true);
	GDScriptCompiler::aot_generator = nullptr;
	GDScriptCompiler::aot_strip_debug = false;
	current = nullptr;
	return result;
}
