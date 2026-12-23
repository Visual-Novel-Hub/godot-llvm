#include "generator.h"
#include "../metadata.h"
#include "core/object/method_bind.h"
#include <initializer_list>
#include "../runtime.h"
#include "modules/gdscript/gdscript_byte_codegen.h"
#include "modules/gdscript/gdscript_compiler.h"
#include "scene/main/node.h"

namespace {
using Address = GDScriptCodeGenerator::Address;
static_assert(Address::CONSTANT == 3 && Address::LOCAL_VARIABLE == 4 && Address::FUNCTION_PARAMETER == 5 && Address::TEMPORARY == 6);
static_assert(Variant::BOOL == 1 && Variant::INT == 2 && Variant::FLOAT == 3);
static_assert(Variant::STRING == 4 && Variant::OP_AND == 20 && Variant::OP_OR == 21 && Variant::OP_XOR == 22 && Variant::OP_IN == 24);
static_assert(Variant::OP_DIVIDE == 9 && Variant::OP_MODULE == 12 && Variant::OP_POWER == 13 && Variant::OP_SHIFT_LEFT == 14 && Variant::OP_SHIFT_RIGHT == 15);
static_assert(Variant::OP_EQUAL == 0 && Variant::OP_ADD == 6 && Variant::OP_NEGATE == 10 && Variant::OP_BIT_AND == 16 && Variant::OP_NOT == 23);

uint32_t tag(const GDScriptDataType &type) {
	return type.kind == GDScriptDataType::BUILTIN ? uint32_t(type.builtin_type) : 0;
}

static_assert(Variant::VECTOR2 == 5 && Variant::VECTOR3 == 9 && Variant::VECTOR4 == 12 && Variant::COLOR == 20);
static_assert(Variant::ARRAY == 28 && Variant::PACKED_BYTE_ARRAY == 29 && Variant::PACKED_FLOAT64_ARRAY == 33 &&
		Variant::PACKED_VECTOR2_ARRAY == 35 && Variant::PACKED_VECTOR3_ARRAY == 36 && Variant::PACKED_COLOR_ARRAY == 37 && Variant::PACKED_VECTOR4_ARRAY == 38);
static_assert(Variant::OBJECT == 24 && Variant::DICTIONARY == 27 && Variant::VARIANT_MAX <= 64);

static_assert(Variant::RECT2 == 7 && Variant::TRANSFORM2D == 11 && Variant::PLANE == 14 && Variant::QUATERNION == 15 &&
		Variant::AABB == 16 && Variant::BASIS == 17 && Variant::TRANSFORM3D == 18);

bool vector_type(uint32_t type) {
	return type == Variant::VECTOR2 || type == Variant::VECTOR3 || type == Variant::VECTOR4 || type == Variant::COLOR;
}

bool aggregate_type(uint32_t type) {
	return vector_type(type) || type == Variant::RECT2 || type == Variant::TRANSFORM2D ||
			(type >= Variant::PLANE && type <= Variant::TRANSFORM3D);
}

bool direct_type(uint32_t type) {
	return type == Variant::BOOL || type == Variant::INT || type == Variant::FLOAT ||
			(sizeof(real_t) == 4 && aggregate_type(type));
}

// Compact integers encode their bit width in the low byte. These ABI
// tags never replace Variant tags in script signatures or bytecode.
enum AbiType : uint32_t {
	U8 = 0x108, U16 = 0x110, U32 = 0x120,
	I8 = 0x208, I16 = 0x210, I32 = 0x220,
	TYPE_TAG = 0x308, VOID_RESULT = 0x501,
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
		case Variant::COLOR: return "Color";
		case Variant::RECT2: return "Rect2";
		case Variant::TRANSFORM2D: return "Transform2D";
		case Variant::PLANE: return "Plane";
		case Variant::QUATERNION: return "Quaternion";
		case Variant::AABB: return "AABB";
		case Variant::BASIS: return "Basis";
		case Variant::TRANSFORM3D: return "Transform3D";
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
	Dictionary links;
	ScriptExport &unit;
	AotExport *out;
	Binding binding;
	int lambda_id;
	GDScript *owner = nullptr;
	HashMap<uint32_t, GDScript *> classes;
	HashMap<uint32_t, StringName> literal_names;
	HashMap<uint32_t, uint32_t> literal_indices;
	const GDScriptParser::MatchNode *identity_match = nullptr;
	uint64_t recursive_types = 0;
	uint32_t pending_call = UINT32_MAX;
	const Binding *caller = nullptr;

	void finish_call(uint32_t returned = UINT32_MAX) {
		if (pending_call == UINT32_MAX) {
			return;
		}
		if (!unit.targets) {
			binding.dependencies.write[binding.dependencies.size() - 1].tail = returned == pending_call;
		} else if (returned != pending_call) {
			godot_llvm_reject(out, "tail call changed after discovery");
		}
		pending_call = UINT32_MAX;
	}

	struct PendingAutoload {
		uint32_t receiver = UINT32_MAX;
		uint32_t name = 0;
		uint32_t dst = UINT32_MAX;
		uint32_t property = 0;
	} autoload;
	StringName method;
	int line = 0;
	int current_line = 0;
	int optional = 0;
	Vector<uint32_t> ternary;
	struct LoopCounter {
		uint32_t base;
		bool integer;
	};
	Vector<LoopCounter> counters;
	uint32_t rhs = 0;
	bool pattern_only = false;
	Vector<uint32_t> parameter_repr;
	uint32_t result_repr = 0;
	bool implicit_result = false;
	bool inline_dynamic = false;
	bool explicit_void = false;
	uint32_t projected_slot = UINT32_MAX;

	uint32_t describe(const GDScriptDataType &type) {
		uint32_t script = 0;
		if (auto *gd = Object::cast_to<GDScript>(type.script_type)) {
			script = intern(gd->get_fully_qualified_name()) + 1;
		} else if (type.script_type) {
			script = intern(type.script_type->get_path()) + 1;
		}
		return godot_llvm_type(out, { uint32_t(type.kind), uint32_t(type.builtin_type),
				type.native_type ? intern(type.native_type) + 1 : 0, script,
				type.has_container_element_type(0) ? describe(type.container_element_types[0]) : 0,
				type.has_container_element_type(1) ? describe(type.container_element_types[1]) : 0 });
	}

	void declaration(uint32_t slot, const GDScriptDataType &type) {
		if (unit.targets || type.script_type || type.has_container_element_types() || slot == UINT32_MAX) {
			godot_llvm_declaration(out, slot, describe(type));
		}
	}

	// Match TypeInfo's project-wide script names. Member indices here only
	// identify self slots in the analysis, never offsets in the template.
	uint32_t script_id(const GDScript *script) {
		return script ? intern(script->get_fully_qualified_name()) + 1 : 0;
	}

	void describe_class(uint32_t script) {
		if (unit.targets || unit.names.described_classes.has(script)) {
			return;
		}
		unit.names.described_classes.insert(script);
		for (const auto &entry : owner->debug_get_member_indices()) {
			const auto &member = entry.value;
			const auto &type = member.data_type;
			const auto element = type.get_container_element_type_or_variant(tag(type) == Variant::DICTIONARY ? 1 : 0);
			emit("infer_member", { intern(entry.key), id(Address(Address::MEMBER, member.index)),
					member.getter ? intern(member.getter) + 1 : 0, uint32_t(bool(member.setter)),
					tag(type), script_id(Object::cast_to<GDScript>(type.script_type)),
					tag(element), script_id(Object::cast_to<GDScript>(element.script_type)) });
		}
	}

	// Discovery records addresses, never offsets. The second pass must use
	// exactly the same view. A miss rejects only the typed candidate.
	int borrow(AotField field) {
		for (int i = 0; i < binding.fields.size(); ++i) {
			const auto &item = binding.fields[i];
			if (item.base == field.base && item.index == field.index && item.script == field.script && item.type == field.type) {
				return i;
			}
		}
		if (!unit.targets && binding.fields.size() < 64) {
			binding.fields.push_back(field);
		}
		godot_llvm_reject(out, "unresolved field");
		return -1;
	}

	AotAddress addr(const Address &value) {
		if (value.mode == Address::MEMBER) {
			declaration(id(value), value.type);
			check_precision(tag(value.type));
			borrow({ id(Address(Address::MEMBER)), value.address, 0, tag(value.type) });
		}
		const bool projected = value.mode == Address::FUNCTION_PARAMETER && value.address == projected_slot;
		return { uint32_t(value.mode), value.address, projected ? uint32_t(Variant::INT) : tag(value.type) };
	}

	// Only a whole-function type switch with a bare parameter return can
	// skip a recursive frame. The match hook checks guards and labels.
	static const GDScriptParser::MatchNode *identity_default(const GDScriptParser::FunctionNode *fn) {
		using Node = GDScriptParser::Node;
		using Ident = GDScriptParser::IdentifierNode;
		auto dynamic = [](const GDScriptParser::DataType &t) {
			return !t.is_hard_type() || t.kind == GDScriptParser::DataType::VARIANT;
		};
		if (fn->parameters.size() != 1 || !dynamic(fn->parameters[0]->type_constraint) ||
				!dynamic(fn->return_type_constraint) || !fn->body || fn->body->statements.size() != 1 ||
				fn->body->statements[0]->type != Node::MATCH) {
			return nullptr;
		}
		const auto *match = static_cast<const GDScriptParser::MatchNode *>(fn->body->statements[0]);
		if (match->test->type != Node::CALL || match->branches.is_empty()) {
			return nullptr;
		}
		const auto *call = static_cast<const GDScriptParser::CallNode *>(match->test);
		auto parameter = [](const Node *expr) {
			return expr && expr->type == Node::IDENTIFIER && static_cast<const Ident *>(expr)->source == Ident::FUNCTION_PARAMETER;
		};
		if (call->get_callee_type() != Node::IDENTIFIER || call->is_super || call->function_name != SNAME("typeof") ||
				call->arguments.size() != 1 || !parameter(call->arguments[0])) {
			return nullptr;
		}
		const auto &body = match->branches[match->branches.size() - 1]->block->statements;
		if (body.size() != 1 || body[0]->type != Node::RETURN) {
			return nullptr;
		}
		const auto *ret = static_cast<const GDScriptParser::ReturnNode *>(body[0]);
		return parameter(ret->return_value) ? match : nullptr;
	}

	// Enum values are open integers in GDScript. Narrow an output only for
	// an identity projection of a range-checked parameter. Arithmetic stays
	// i64, even if the script annotates the result with an enum name.
	void aot_function(const GDScriptParser::FunctionNode *fn) override {
		using Node = GDScriptParser::Node;
		// Only the tools analyzer inherits a parent method's result when
		// an override omits its return annotation. Templates use Variant.
		// Generated accessors inherit the property's type in both builds.
		explicit_void = fn->return_type && !fn->is_coroutine && fn->return_type_constraint.kind == GDScriptParser::DataType::BUILTIN &&
				fn->return_type_constraint.builtin_type == Variant::NIL;
		implicit_result = !fn->return_type && fn->identifier && !fn->source_lambda &&
				!String(fn->identifier->name).begins_with("@") &&
				fn->identifier->name != SNAME("_init") && fn->identifier->name != SNAME("_static_init");
		if (fn->source_lambda || fn->rest_parameter || fn->is_coroutine) {
			return;
		}
		binding.resumable = true;
		if (GDScriptCompiler::aot_strip_debug) {
			identity_match = identity_default(fn);
		}
		// Inlining a dynamic static call skips the parameter adapter.
		// A zero builtin tag can also mean a constrained object parameter.
		inline_dynamic = fn->is_static && implicit_result;
		for (const auto *param : fn->parameters) {
			inline_dynamic &= !param->type_constraint.is_hard_type() || param->type_constraint.kind == GDScriptParser::DataType::VARIANT;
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
		} else if (sizeof(real_t) == 4 && tag(base.type) >= Variant::PACKED_BYTE_ARRAY &&
				tag(base.type) <= Variant::PACKED_VECTOR4_ARRAY && tag(base.type) != Variant::PACKED_STRING_ARRAY &&
				(base.mode == Address::LOCAL_VARIABLE || base.mode == Address::FUNCTION_PARAMETER) && tag(key.type) == Variant::INT) {
			emit(write ? "packed_set" : "packed_get", { id(value), id(base), id(key), tag(base.type), tag(value.type) });
		} else if (write) {
			emit("set", { id(base), id(key), id(value) });
		} else {
			if (tag(base.type) == Variant::ARRAY && key.mode == Address::CONSTANT) {
				if (const uint32_t *index = literal_indices.getptr(key.address)) {
					emit("array_index", { id(value), id(base), *index, id(key) });
					return;
				}
			}
			emit("get", { id(value), id(base), id(key) });
		}
	}

	// The same event feeds the typed body and the guarded frame body.
	// An instance method includes the receiver as its first operand.
	void math_call(const Address &dst, const StringName &name, const Vector<Address> &args, const Address *base = nullptr) {
		if (pattern_only) {
			return;
		}
		if (!base && name == SNAME("var_to_str") && args.size() == 1) {
			godot_llvm_reject(out, "Variant serialization uses frame");
			emit("var_to_str", { id(dst), id(args[0]) });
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
		// Native methods guard the receiver, argument types and default
		// arguments at the call site. A Variant parameter accepts any tag.
		bool exact = base ? type != Variant::NIL && Variant::has_builtin_method(type, name) &&
				!Variant::is_builtin_method_vararg(type, name) && Variant::get_validated_builtin_method(type, name) :
				!Variant::is_utility_function_vararg(name) && Variant::get_utility_function_argument_count(name) == args.size() && Variant::get_validated_utility_function(name);
		for (int i = 0; !base && exact && i < args.size(); ++i) {
			const auto t = Variant::get_utility_function_argument_type(name, i);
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
		if (match == identity_match && fallback < count) {
			static_assert(Variant::VARIANT_MAX <= 48);
			for (int64_t key : seen) {
				if (key >= 0 && key < Variant::VARIANT_MAX) {
					recursive_types |= uint64_t(1) << key;
				}
			}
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
			if (!convert && !different && tag(dst.type) && tag(dst.type) == tag(src.type) && (dst.mode == Address::LOCAL_VARIABLE ||
					(src.mode == Address::TEMPORARY && (dst.mode == Address::MEMBER || dst.mode == Address::FUNCTION_PARAMETER)))) {
				emit("typed_assign", { id(dst), id(src), tag(dst.type) });
			} else {
				emit("assign", { id(dst), id(src), convert || different ? tag(dst.type) : 0 });
			}
		}
	}

	void for_list(const Address &list) {
		LoopCounter &counter = counters.write[counters.size() - 1];
		counter.integer = tag(list.type) == Variant::INT;
		emit("assign", { counter.base + 1, id(list), 0 });
	}

	void range(const Address &from, const Address &to, const Address &step) {
		uint32_t base = counters[counters.size() - 1].base;
		emit("assign", { base + 1, id(from), Variant::INT });
		emit("assign", { base + 2, id(to), Variant::INT });
		emit("assign", { base + 3, id(step), Variant::INT });
	}

	void iterate(const Address &variable, bool convert, bool is_range) {
		const LoopCounter counter = counters[counters.size() - 1];
		const uint32_t base = counter.base;
		const uint32_t type = convert ? tag(variable.type) : 0;
		const char *helper = is_range ? "range" : (counter.integer ? "iterate_int" : "iterate");
		emit(helper, { base, id(variable), type, 1 });
		flow("for");
		emit(helper, { base, id(variable), type, 0 });
		flow("for_next");
	}

	void defaults() {
		if (optional) {
			binding.resumable = false;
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

	// The CLASS marker here denotes the declaring script, even if an
	// inherited method runs on a subclass. Other classes keep their slot.
	uint32_t static_base(const Address &base) const {
		if (base.mode == Address::CONSTANT) {
			const auto *script = classes.getptr(base.address);
			if (script && *script == owner) {
				return id(Address(Address::CLASS));
			}
		}
		return id(base);
	}

	void flush_autoload(bool pop = false) {
		if (autoload.receiver == UINT32_MAX) {
			return;
		}
		if (pop && autoload.dst != UINT32_MAX) {
			emit("autoload_property", { autoload.dst, autoload.receiver, autoload.name, autoload.property });
		} else {
			emit("autoload", { autoload.receiver, autoload.name });
			if (autoload.dst != UINT32_MAX) {
				emit("get_named", { autoload.dst, autoload.receiver, autoload.property });
			}
		}
		autoload = {};
	}

	// The editor may expose an autoload as a named global. Templates
	// reserve an indexed slot for that same singleton before loading it.
	void global(const Address &dst, const StringName &name) {
		ProjectSettings *settings = ProjectSettings::get_singleton();
		if (!settings->has_autoload(name) || !settings->get_autoload(name).is_singleton) {
			emit("global", { id(dst), intern(name) });
		} else if (!pattern_only && GDScriptCompiler::aot_strip_debug && dst.mode == Address::TEMPORARY) {
			autoload = { id(dst), intern(name) };
		} else {
			emit("autoload", { id(dst), intern(name) });
		}
	}

	void global(const Address &dst, int index) {
		for (const auto &pair : GDScriptLanguage::get_singleton()->get_global_map()) {
			if (pair.value == index) {
				global(dst, pair.key);
				return;
			}
		}
		godot_llvm_vm_only(out, "unknown global");
	}

	void begin(GDScript *script, const StringName &name, bool is_static, const GDScriptDataType &result) {
		owner = script;
		method = name;
		binding.abi = String(is_static ? "S" : "I") + itos(tag(result));
		if (!lambda_id) {
			binding.qualified = owner->get_fully_qualified_name() + "::" + String(method);
		}
		if (unit.targets && !lambda_id) {
			if (const auto *fields = unit.names.layouts.getptr(binding.qualified)) {
				binding.fields = *fields;
				binding.guarded = true;
			}
		}
		const bool no_result = explicit_void && !binding.fields.is_empty();
		const uint32_t abi = no_result ? uint32_t(VOID_RESULT) : result_repr ? result_repr : tag(result);
		binding.direct_types = direct_type(abi);
		binding.vector_result = aggregate_type(abi);
		binding.result = no_result ? String("void") : abi_type(abi);
		const String symbol = unit.prefix + itos(unit.next++);
		binding.symbol = symbol;
		godot_llvm_begin_function(out, symbol.utf8().get_data(), abi);
		if (GDScriptCompiler::aot_strip_debug && !binding.qualified.is_empty()) {
			const uint32_t script_id_owner = script_id(owner);
			emit("infer_function", { unit.names.inference_id(binding.qualified), script_id_owner, uint32_t(inline_dynamic),
					lambda_id ? 0 : intern(name) + 1, script_id(owner->get_base().ptr()) });
			describe_class(script_id_owner);
		}
		if (unit.targets && !lambda_id) {
			caller = unit.targets->getptr(binding.qualified);
			if (caller && caller->tail_index >= 0) {
				binding.tail_guard = caller->tail_guard;
				godot_llvm_tail_group(out, String("\n").join(caller->tail_group).utf8().get_data(), caller->tail_index, binding.tail_guard);
			}
		}
		declaration(UINT32_MAX, result);
		if (!binding.fields.is_empty()) {
			godot_llvm_fields(out, binding.fields.ptr(), binding.fields.size());
		}
		check_precision(abi);
	}

	void check_precision(uint32_t type) {
		// Double precision builds retain Godot's Variant vector operators.
		if (sizeof(real_t) != 4 && aggregate_type(type)) {
			godot_llvm_reject(out, "double precision vectors");
		}
	}

	void declare(Address::AddressMode mode, uint32_t slot, const GDScriptDataType &type) {
		check_precision(tag(type));
		declaration(id(Address(mode, slot)), type);
		godot_llvm_declare(out, { uint32_t(mode), slot, tag(type) });
	}

	void parameter(uint32_t slot, const GDScriptDataType &type, bool optional) {
		if (optional) {
			++this->optional;
			godot_llvm_reject(out, "default argument");
		}
		binding.abi += "," + itos(tag(type));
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
		binding.direct_types &= direct_type(abi);
		const bool packed_vector = abi == Variant::PACKED_VECTOR2_ARRAY || abi == Variant::PACKED_VECTOR3_ARRAY || abi == Variant::PACKED_VECTOR4_ARRAY;
		if (packed_vector && sizeof(real_t) != 4) {
			godot_llvm_reject(out, "double precision packed vectors");
		}
		const bool packed = (abi >= Variant::PACKED_BYTE_ARRAY && abi <= Variant::PACKED_FLOAT64_ARRAY) || packed_vector || abi == Variant::PACKED_COLOR_ARRAY;
		if (abi == Variant::ARRAY && type.has_container_element_type(0)) {
			const auto elem = tag(type.get_container_element_type_or_variant(0));
			// Only inline Variant payloads have the same stride as the array.
			const bool inline_math = vector_type(elem) || elem == Variant::RECT2 || elem == Variant::PLANE || elem == Variant::QUATERNION;
			if (elem == Variant::BOOL || elem == Variant::INT || elem == Variant::FLOAT || (sizeof(real_t) == 4 && inline_math)) {
				// Let Godot check the element type before borrowing the buffer.
				binding.checked = true;
				abi = 0x400 | elem;
			}
		}
		declaration(id(Address(Address::FUNCTION_PARAMETER, slot)), type);
		const String cpp = (packed || (abi & 0x400) || type.kind == GDScriptDataType::GDSCRIPT) ? String("const Variant *") : abi_type(abi);
		binding.parameters.push_back(aggregate_type(abi) ? "const " + cpp + " *" : cpp);
		godot_llvm_parameter(out, { Address::FUNCTION_PARAMETER, slot, abi });
	}

	template <typename T>
	void literal_components(uint32_t slot, const Variant &value) {
		if constexpr (sizeof(real_t) == 4) {
			float components[sizeof(T) / sizeof(float)];
			memcpy(components, &VariantInternalAccessor<T>::get(&value), sizeof(T));
			godot_llvm_vector_constant(out, slot, value.get_type(), components, std::size(components));
		}
	}

	void literal(uint32_t slot, const Variant &value) {
		if (value.get_type() == Variant::INT && int64_t(value) >= 0 && int64_t(value) <= 0xffff) {
			literal_indices.insert(slot, uint32_t(int64_t(value)));
		}
		if (value.get_type() == Variant::STRING_NAME || value.get_type() == Variant::STRING) {
			literal_names.insert(slot, StringName(value));
		}
		if (value.get_type() == Variant::OBJECT) {
			if (auto *script = Object::cast_to<GDScript>(value.get_validated_object())) {
				classes.insert(slot, script);
				if (GDScriptCompiler::aot_strip_debug) {
					emit("infer_class", { id(Address(Address::CONSTANT, slot)), script_id(script), intern(SNAME("new")) });
				}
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
			case Variant::VECTOR2: return literal_components<Vector2>(slot, value);
			case Variant::VECTOR3: return literal_components<Vector3>(slot, value);
			case Variant::VECTOR4: return literal_components<Vector4>(slot, value);
			case Variant::COLOR: return literal_components<Color>(slot, value);
			case Variant::RECT2: return literal_components<Rect2>(slot, value);
			case Variant::PLANE: return literal_components<Plane>(slot, value);
			case Variant::QUATERNION: return literal_components<Quaternion>(slot, value);
			case Variant::AABB: return literal_components<AABB>(slot, value);
			case Variant::BASIS: return literal_components<Basis>(slot, value);
			case Variant::TRANSFORM2D: return literal_components<Transform2D>(slot, value);
			case Variant::TRANSFORM3D: return literal_components<Transform3D>(slot, value);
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

	static int component_lane(uint32_t type, const StringName &name) {
		if (type == Variant::COLOR) {
			return name == SNAME("r") ? 0 : name == SNAME("g") ? 1 : name == SNAME("b") ? 2 : name == SNAME("a") ? 3 : -1;
		}
		return name == SNAME("x") ? 0 : name == SNAME("y") ? 1 : name == SNAME("z") ? 2 : name == SNAME("w") ? 3 : -1;
	}

	void access(AotField field, const Address &value, bool write) {
		check_precision(field.type);
		const int index = borrow(field);
		if (index >= 0) {
			const AotAddress slot{ 8, uint32_t(index), field.type };
			const AotAddress operand = addr(value);
			godot_llvm_assign(out, write ? slot : operand, write ? operand : slot);
		}
	}

	void static_access(const Address &value, const Address &base, int index, bool write) {
		const uint32_t source = static_base(base);
		if ((source >> 28) != Address::CLASS && (source >> 28) != Address::CONSTANT) {
			godot_llvm_reject(out, "dynamic static receiver");
			return;
		}
		access({ source, uint32_t(index), 0, tag(value.type) }, value, write);
	}

	void component(const Address &vector, const StringName &name, const Address &scalar, bool write) {
		if (vector.mode == Address::FUNCTION_PARAMETER && vector.type.kind == GDScriptDataType::GDSCRIPT) {
			if (const auto *script = plain_field(vector, name, tag(scalar.type))) {
				access({ id(vector), intern(name), intern(script->get_fully_qualified_name()), tag(scalar.type) }, scalar, write);
				return;
			}
		}
		const uint32_t type = tag(vector.type);
		int lane = component_lane(type, name);
		if (type == Variant::RECT2 || type == Variant::AABB) {
			lane = name == SNAME("position") ? 0 : name == SNAME("size") ? (type == Variant::RECT2 ? 2 : 3) : -1;
		} else if (type == Variant::PLANE) {
			lane = name == SNAME("normal") ? 0 : name == SNAME("d") ? 3 : -1;
		} else if (type == Variant::TRANSFORM2D) {
			lane = name == SNAME("x") ? 0 : name == SNAME("y") ? 2 : name == SNAME("origin") ? 4 : -1;
		} else if (type == Variant::TRANSFORM3D) {
			lane = name == SNAME("basis") ? 0 : name == SNAME("origin") ? 9 : -1;
		}
		if (lane < 0 || !aggregate_type(type)) {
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
		} else if (cls == SNAME("Control") && n == 1 && args[0].mode == Address::CONSTANT &&
				(name == SNAME("get_theme_font") || name == SNAME("get_theme_font_size"))) {
			if (const StringName *key = literal_names.getptr(args[0].address)) {
				emit("theme_font", { id(dst), id(base), intern(*key), uint32_t(name == SNAME("get_theme_font_size")) });
				return;
			}
		} else if (cls == SNAME("Font") && name == SNAME("get_string_size") && n >= 1 && n <= 4) {
			call = Call::STRING_SIZE;
		} else if (cls == SNAME("ShaderMaterial") && name == SNAME("set_shader_parameter") && n == 2) {
			if (dst.mode == Address::NIL && args[0].mode == Address::CONSTANT) {
				if (const StringName *param = literal_names.getptr(args[0].address)) {
					emit("shader_parameter", { id(base), intern(*param), id(args[1]) });
					return;
				}
			}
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
		if (validated && engine_call(dst, base, bind, args, "METHOD", StringName(), uint32_t(call))) {
			return;
		}
		// The runtime converts and caches the paths that arrive as strings.
		const bool path = cls == SNAME("Node") && n == 1 && tag(args[0].type) != Variant::NODE_PATH &&
				(name == SNAME("get_node") || name == SNAME("has_node") || name == SNAME("get_node_or_null"));
		// The slot already holds the ID.
		const bool known = cls == SNAME("Object") && name == SNAME("get_instance_id");
		if (!path && !known && engine_slots(dst, base, bind, "bound", intern(cls), intern(name), uint32_t(call), args)) {
			return;
		}
		emit("bound", { id(dst), id(base), intern(cls), intern(name), uint32_t(call) }, &args);
	}

	void frame_static(const Address &dst, const StringName &cls, const StringName &name, const Vector<Address> &args, bool validated) {
		const MethodBind *bind = unit.names.engine_static(cls, name);
		if (bind && engine_slots(dst, Address(), bind, "native_static", intern(cls), intern(name), uint32_t(STATIC) + validated, args)) {
			return;
		}
		emit("native_static", { id(dst), intern(cls), intern(name), validated }, &args);
	}

	enum { PROPERTY_GET = 0xfffffff0, PROPERTY_SET, MEMBER_GET, MEMBER_SET, STATIC };

	// Strings, objects, conversions and defaults. The wrapper has the
	// signature of the runtime helper and repeats the call through it.
	bool engine_slots(const Address &dst, const Address &base, const MethodBind *bind, const char *helper, uint32_t name, uint32_t method, uint32_t kind, const Vector<Address> &args) {
		const String symbol = pattern_only ? String() : unit.names.engine_helper(bind, helper);
		if (symbol.is_empty()) {
			return false;
		}
		LocalVector<AotAddress> inputs;
		for (const Address &arg : args) {
			inputs.push_back({ uint32_t(arg.mode), arg.address, 0 });
		}
		godot_llvm_engine(out, { uint32_t(dst.mode), dst.address, 0 }, symbol.utf8().get_data(), id(base), name, method, kind, inputs.ptr(), inputs.size(), true);
		return true;
	}

	// A call whose arguments and result all fit in registers. Everything else
	// keeps its Variants and goes through engine_slots().
	bool engine_call(const Address &dst, const Address &base, const MethodBind *bind, const Vector<Address> &args, const char *access, const StringName &property, uint32_t kind) {
		if (pattern_only || !unit.names.engine_calls || bind->is_vararg() || bind->is_static() || bind->get_argument_count() != args.size()) {
			return false;
		}
		const uint32_t result = bind->has_return() ? uint32_t(bind->get_argument_type(-1)) : 0;
		const auto supported = [](uint32_t type) {
			return type == Variant::BOOL || type == Variant::INT || type == Variant::FLOAT || (sizeof(real_t) == 4 && vector_type(type));
		};
		if (bind->has_return() ? dst.mode != Address::TEMPORARY || tag(dst.type) != result || !supported(result) : dst.mode != Address::NIL) {
			return false;
		}
		String parameters = "void *f, uint32_t base, void *out", values = "f, base, out";
		LocalVector<AotAddress> inputs;
		for (int i = 0; i < args.size(); ++i) {
			const uint32_t type = tag(args[i].type);
			if (!supported(type) || type != uint32_t(bind->get_argument_type(i))) {
				return false;
			}
			inputs.push_back({ uint32_t(args[i].mode), args[i].address, type });
			parameters += vformat(vector_type(type) ? ", const %s *a%d" : ", %s a%d", abi_type(type), i);
			values += ", a" + itos(i);
		}
		const StringName &cls = bind->get_instance_class();
		const StringName &name = bind->get_name();
		const uint32_t field = property ? intern(property) : 0;
		const String symbol = unit.names.engine_wrapper(cls, name, access, field, parameters, values);
		if (symbol.is_empty()) {
			return false;
		}
		const bool method_call = !property;
		godot_llvm_engine(out, { uint32_t(dst.mode), dst.address, result }, symbol.utf8().get_data(), id(base),
				method_call ? intern(cls) : field, method_call ? intern(name) : 0, kind, inputs.ptr(), inputs.size(), false);
		return true;
	}

	// An indexed accessor needs the lookup at run time. So does a property
	// that a class below cls replaces, or whose accessor it replaces.
	bool engine_property(const Address &value, const Address &base, const StringName &cls, const StringName &property, bool write, bool member) {
		const MethodBind *bind = unit.names.engine_calls && cls ? unit.names.engine_accessor(cls, property, write) : nullptr;
		if (!bind) {
			return false;
		}
		const uint32_t kind = uint32_t(member ? MEMBER_GET : PROPERTY_GET) + write;
		const char *access = member ? "MEMBER" : write ? "WRITE" : "READ";
		if (write ? engine_call(Address(), base, bind, { value }, access, property, kind) :
						engine_call(value, base, bind, {}, access, property, kind)) {
			return true;
		}
		const char *helper = member ? (write ? "set_member" : "get_member") : write ? "set_named" : "get_named";
		return write ? engine_slots(Address(), base, bind, helper, intern(property), 0, kind, { value }) :
				engine_slots(value, base, bind, helper, intern(property), 0, kind, {});
	}

	void frame_member(bool write, const Address &value, const StringName &name) {
		if (!engine_property(value, Address(Address::SELF), owner->get_instance_base_type(), name, write, true)) {
			emit(write ? "set_member" : "get_member", { id(value), intern(name) });
		}
	}

	// Pass names, never editor member offsets. The template checks the actual
	// script and resolves its own layout before lending a numeric payload.
	const GDScript *plain_field(const Address &base, const StringName &name, uint32_t type) {
		if (base.type.kind != GDScriptDataType::GDSCRIPT) {
			return nullptr;
		}
		if (type != Variant::FLOAT && type != Variant::INT && type != Variant::BOOL && !(sizeof(real_t) == 4 && aggregate_type(type))) {
			return nullptr;
		}
		const GDScript *script = Object::cast_to<GDScript>(base.type.script_type);
		if (!script || script->get_fully_qualified_name().is_empty()) {
			return nullptr;
		}
		const auto *member = script->debug_get_member_indices().getptr(name);
		return member && !member->getter && !member->setter && tag(member->data_type) == type ? script : nullptr;
	}

	bool field(bool write, const Address &base, const Address &value, const StringName &name) {
		// An indexed Array[Class] expression owns its element in a temporary.
		// Keep the normal index operation and its reference lifetime intact.
		if (!unit.direct_fields || (base.mode != Address::LOCAL_VARIABLE && base.mode != Address::FUNCTION_PARAMETER && base.mode != Address::TEMPORARY) ||
				(!write && value.mode != Address::TEMPORARY)) {
			return false;
		}
		const uint32_t type = tag(value.type);
		const auto *script = plain_field(base, name, type);
		if (!script || (aggregate_type(type) && !vector_type(type))) {
			return false;
		}
		emit(write ? "field_set" : "field_get", { id(value), id(base), intern(name), intern(script->get_fully_qualified_name()), type });
		return true;
	}

	void frame_set(const Address &base, const Address &src, const StringName &name) {
		if (field(true, base, src, name) || engine_property(src, base, base.type.native_type, name, true, false)) {
			return;
		}
		const auto type = Variant::Type(tag(base.type));
		const bool exact = type && Variant::get_member_validated_setter(type, name) && tag(src.type) == Variant::get_member_type(type, name);
		emit("set_named", { id(base), id(src), exact ? unit.names.validated(4, type, name) : intern(name) });
	}

	void frame_get(const Address &dst, const Address &base, const StringName &name) {
		if (autoload.receiver == id(base) && autoload.dst == UINT32_MAX && dst.mode == Address::TEMPORARY && id(dst) != id(base)) {
			autoload.dst = id(dst);
			autoload.property = intern(name);
			return;
		}
		flush_autoload();
		if (field(false, base, dst, name) || engine_property(dst, base, base.type.native_type, name, false, false)) {
			return;
		}
		const auto type = Variant::Type(tag(base.type));
		const uint32_t site = type && Variant::get_member_validated_getter(type, name) ? unit.names.validated(3, type, name) : intern(name);
		const int lane = component_lane(tag(base.type), name);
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
		} else if (args.size() == 1 && type == tag(dst.type) && (type == Variant::FLOAT || type == Variant::INT)) {
			emit("numeric_cast", { id(dst), uint32_t(type), id(args[0]), tag(args[0].type) });
		} else {
			emit("construct", { id(dst), uint32_t(type) }, &args);
		}
	}

	// Only constructors that copy components directly are eligible. Rotation,
	// axis-angle and other computed overloads keep Godot's implementation.
	bool construct_parts(const Address &dst, Variant::Type type, const Vector<Address> &args) {
		if (!aggregate_type(type) || vector_type(type) || tag(dst.type) != uint32_t(type)) {
			return false;
		}
		auto matches = [&](std::initializer_list<Variant::Type> signature) {
			if (int(signature.size()) != args.size()) {
				return false;
			}
			int i = 0;
			for (auto expected : signature) {
				const uint32_t actual = tag(args[i++].type);
				if (actual != uint32_t(expected) && !(expected == Variant::FLOAT && actual == Variant::INT)) {
					return false;
				}
			}
			return true;
		};
		using V = Variant;
		uint32_t step = 0;
		if ((type == V::RECT2 || type == V::PLANE || type == V::QUATERNION) && matches({ V::FLOAT, V::FLOAT, V::FLOAT, V::FLOAT })) {
			step = 1;
		} else if (type == V::BASIS && matches({ V::VECTOR3, V::VECTOR3, V::VECTOR3 })) {
			step = 1; // The LLVM component writer scatters columns into rows.
		} else if ((type == V::RECT2 && matches({ V::VECTOR2, V::VECTOR2 })) ||
				(type == V::TRANSFORM2D && matches({ V::VECTOR2, V::VECTOR2, V::VECTOR2 }))) {
			step = 2;
		} else if ((type == V::AABB && matches({ V::VECTOR3, V::VECTOR3 })) ||
				(type == V::PLANE && (matches({ V::VECTOR3 }) || matches({ V::VECTOR3, V::FLOAT })))) {
			step = 3;
		} else if (type == V::TRANSFORM3D && matches({ V::BASIS, V::VECTOR3 })) {
			step = 9;
		} else if (!args.is_empty()) {
			return false;
		}
		godot_llvm_zero(out, addr(dst));
		for (int i = 0; i < args.size(); ++i) {
			godot_llvm_component(out, addr(dst), i * step, addr(args[i]), true);
		}
		return true;
	}

	void scalar_construct(const Address &dst, Variant::Type type, const Vector<Address> &args) {
		if (construct_parts(dst, type, args)) {
			return;
		}
		const int lanes = type == Variant::VECTOR2 ? 2 : type == Variant::VECTOR3 ? 3 : (type == Variant::VECTOR4 || type == Variant::COLOR) ? 4 : 0;
		if (lanes && tag(dst.type) == uint32_t(type) && (args.is_empty() || args.size() == lanes || (type == Variant::COLOR && args.size() == 3))) {
			godot_llvm_zero(out, addr(dst));
			for (int i = 0; i < args.size(); ++i) {
				godot_llvm_component(out, addr(dst), i, addr(args[i]), true);
			}
		} else if (type == Variant::COLOR && args.size() == 2 && tag(args[0].type) == Variant::COLOR && tag(dst.type) == Variant::COLOR) {
			godot_llvm_assign(out, addr(dst), addr(args[0]));
			godot_llvm_component(out, addr(dst), 3, addr(args[1]), true);
		} else if (args.size() == 1 && tag(dst.type) == uint32_t(type) &&
				(!aggregate_type(type) || tag(args[0].type) == uint32_t(type))) {
			godot_llvm_assign(out, addr(dst), addr(args[0]));
		} else {
			godot_llvm_reject(out, "Variant constructor");
		}
	}

	bool direct(const Address &dst, const Address &base, const StringName &name, const Vector<Address> &args, bool super = false) {
		const uint32_t result = tag(dst.type);
		if ((unit.targets && unit.targets->is_empty()) || pattern_only || name == SNAME("_ready") || !direct_type(result)) {
			return false;
		}
		const bool self = base.mode == Address::SELF || base.mode == Address::CLASS;
		const bool constant = base.mode == Address::CONSTANT && classes.has(base.address);
		const bool is_static = constant || base.mode == Address::CLASS;
		GDScript *script = self ? owner : constant ? classes[base.address] : Object::cast_to<GDScript>(base.type.script_type);
		if (!script) {
			return false;
		}
		const String receiver = script->get_fully_qualified_name();
		const String key = unit.names.classes.resolve(receiver, name, super);
		if (key.is_empty()) {
			return false;
		}
		// In an open project a new subclass can appear after export. An
		// explicit object can also be null or freed, even in strict mode.
		// A frame can run callbacks that detach or replace its script.
		// Only a proven receiver-independent caller can elide the self check.
		const bool fixed_self = self && unit.names.classes.strict && !unit.names.classes.overridden.has(key) &&
				(!unit.targets || unit.targets->has(binding.qualified));
		const bool fixed = is_static || super || fixed_self;
		// A cycle of methods declared on the same script can guard self
		// once at every public entry. Never assume that for another object.
		const bool guarded_recursion = !fixed && self && key == receiver + "::" + String(name);
		if (!unit.targets && !fixed && !guarded_recursion) {
			return false;
		}
		String abi = String(is_static ? "S" : "I") + itos(result);
		for (const Address &arg : args) {
			const uint32_t type = tag(arg.type);
			if (!direct_type(type)) {
				return false;
			}
			abi += "," + itos(type);
		}
		String symbol;
		int step = -1;
		if (unit.targets) {
			const Binding *fn = unit.targets->getptr(key);
			if (!fn || fn->abi != abi) {
				return false;
			}
			if (caller && caller->tail_index >= 0 && fn->tail_index >= 0 &&
					caller->tail_group[0] == fn->tail_group[0] && (fixed || guarded_recursion)) {
				step = fn->tail_index;
			} else if (fn->tail_guard) {
				// Only the checked adapter may enter this loop.
				return false;
			}
			symbol = fn->symbol;
		} else {
			// For exact static integer self calls the probe can try LLVM's
			// accumulator transformation. All other calls use declarations.
			const bool reduction = is_static && result == Variant::INT && key == binding.qualified &&
					abi == binding.abi && binding.direct_types && !binding.guarded && !binding.checked;
			binding.dependencies.push_back({ key + "/" + abi, guarded_recursion, false, reduction });
			if (dst.mode == Address::TEMPORARY) {
				pending_call = id(dst);
			}
			symbol = reduction ? binding.symbol : "probe_" + itos(unit.probe_calls++);
		}
		LocalVector<AotAddress> inputs;
		for (const Address &arg : args) {
			inputs.push_back(addr(arg));
		}
		if (step >= 0) {
			pending_call = id(dst);
			godot_llvm_tail_call(out, step, inputs.ptr(), inputs.size());
			// A subclass can still override the call from a base method.
			if (binding.tail_guard) {
				if (super) {
					emit("super", { id(dst), intern(name) }, &args);
				} else {
					emit("call", { id(dst), id(base), intern(name) }, &args);
				}
			}
			return true;
		}
		const uint32_t expected = (!unit.targets || fixed) ? UINT32_MAX : self ? 0 : intern(receiver) + 1;
		godot_llvm_direct(out, addr(dst), symbol.utf8().get_data(), super ? UINT32_MAX : id(base), intern(name), expected, inputs.ptr(), inputs.size());
		return true;
	}

	void super_call(const Address &dst, const StringName &name, const Vector<Address> &args) {
		if (!direct(dst, Address(Address::SELF), name, args, true)) {
			godot_llvm_reject(out, "dynamic super call");
			emit("super", { id(dst), intern(name) }, &args);
		}
	}

	void script_call(const Address &dst, const Address &base, const StringName &name, const Vector<Address> &args) {
		if (recursive_types && name == method && args.size() == 1 &&
				(base.mode == Address::CLASS || base.mode == Address::SELF) && name != SNAME("_ready") && name != SNAME("free")) {
			// Keep both mask words clear of the slot mode bits.
			emit(base.mode == Address::CLASS ? "recursive" : "recursive_self",
					{ id(dst), id(args[0]), intern(name), uint32_t(recursive_types & 0xffffff), uint32_t(recursive_types >> 24) });
			return;
		}
		if (binding.resumable && !pattern_only && !binding.qualified.is_empty() &&
				(base.mode == Address::CLASS || base.mode == Address::SELF) && name != SNAME("_ready") && name != SNAME("free")) {
			const String target = owner->get_fully_qualified_name() + "::" + String(name);
			if (!unit.targets) {
				binding.frame_calls.push_back({ target });
			} else if (const int *group = unit.names.frame_groups.getptr(binding.qualified)) {
				const int *other = unit.names.frame_groups.getptr(target);
				if (other && *other == *group) {
					binding.recursive_frame = true;
					godot_llvm_reject(out, "recursive frame");
					emit("recurse", { id(dst), id(base), intern(name), uint32_t(explicit_void) }, &args);
					return;
				}
			}
		}
		if (direct(dst, base, name, args)) {
			return;
		}
		if (base.mode == Address::SELF) {
			dispatch(dst, name, args);
		} else {
			godot_llvm_reject(out, "dynamic script call");
		}
		if (GDScriptCompiler::aot_strip_debug && !pattern_only) {
			const bool self = base.mode == Address::SELF || base.mode == Address::CLASS;
			const bool constant = base.mode == Address::CONSTANT && classes.has(base.address);
			GDScript *script = self ? owner : constant ? classes[base.address] : Object::cast_to<GDScript>(base.type.script_type);
			if (script) {
				const String key = unit.names.classes.resolve(script->get_fully_qualified_name(), name, false);
				if (!key.is_empty()) {
					emit("infer_call", { id(dst), id(base), intern(name), unit.names.inference_id(key), uint32_t(constant || base.mode == Address::CLASS) }, &args);
					return;
				}
			}
		}
		emit("call", { id(dst), id(base), intern(name) }, &args);
	}

	void dispatch(const Address &dst, const StringName &name, const Vector<Address> &args) {
		if (!args.is_empty() || binding.abi.begins_with("S")) {
			godot_llvm_reject(out, "unsupported method arguments or receiver");
			return;
		}
		binding.receiver = true;
		godot_llvm_call_self(out, addr(dst), String(name).utf8().get_data());
	}

	void finish(GDScriptFunction *fn) {
		binding.signature = fn->aot_signature();
		emit("layout", { uint32_t(fn->aot_temp_base()), uint32_t(fn->get_max_stack_size()) });
		if (!binding.qualified.is_empty() && binding.qualified == unit.names.vm_only) {
			godot_llvm_vm_only(out, "GODOT_LLVM_VM_ONLY");
		}
		const int status = godot_llvm_finish_function(out);
		if (unit.metadata && (status > 0 || unit.full_bytecode)) {
			unit.metadata->capture(fn, links, vm.aot_global_offsets);
			if (status > 0) {
				unit.metadata->bind(fn, -1, lambda_id);
			}
		}
		binding.key = GodotLLVM::key(owner, method, line, lambda_id);
		const String message = String::utf8(godot_llvm_message(out));
		if (status == 0) {
			binding.function = fn;
			binding.lambda_id = lambda_id;
			binding.frame = godot_llvm_uses_frame(out);
			if (unit.targets && unit.names.report_types) {
				String kind = binding.frame ? "frame " + String::utf8(godot_llvm_frame_reason(out)) :
						binding.fields.is_empty() ? String("typed") : "typed fields=" + itos(binding.fields.size());
				print_line("godot-llvm type " + binding.key + " " + kind);
			}
			binding.symbol = message;
			unit.bindings.push_back(binding);
		} else if (status > 0 && unit.targets) {
			const int at = godot_llvm_error_line(out);
			unit.fallback = vformat("%s at line %d (%s)", binding.key, at ? at : line, message);
			print_line("godot-llvm VM " + unit.fallback);
		}
	}

public:
	Generator(ScriptExport &script, int nested) : unit(script), out(script.out), lambda_id(nested) {
		if (unit.metadata) {
			vm.aot_debug = !GDScriptCompiler::aot_strip_debug;
			vm.aot_links = &links;
		}
	}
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
	// At startup scene singletons have no instance until their turn in the
	// autoload list. Match that view during analysis without replacing any
	// global slot or instantiating a scene. Script autoloads have known types.
	GDScriptLanguage *language = GDScriptLanguage::get_singleton();
	Vector<StringName> masked;
	HashMap<StringName, Variant> previous;
	bool loading = false;
	for (const auto &item : ProjectSettings::get_singleton()->get_autoload_list()) {
		const auto &info = item.value;
		loading |= info.path == path;
		if (!info.is_singleton || !language->has_any_global_constant(info.name)) {
			continue;
		}
		Variant singleton = language->get_any_global_constant(info.name);
		Node *root = Object::cast_to<Node>(singleton);
		if (!root || info.path.has_extension("gd")) {
			continue;
		}
		loading |= root->get_script() == Variant(script);
		if (loading) {
			if (language->get_named_globals_map().has(info.name)) {
				previous.insert(info.name, singleton);
			}
			masked.push_back(info.name);
			language->add_named_global_constant(info.name, Variant());
		}
	}
	current = this;
	GDScriptCompiler::aot_generator = observe;
	GDScriptCompiler::aot_strip_debug = !debug;
	const Error result = script->reload(true);
	GDScriptCompiler::aot_generator = nullptr;
	GDScriptCompiler::aot_strip_debug = false;
	current = nullptr;
	for (const StringName &name : masked) {
		if (const Variant *value = previous.getptr(name)) {
			language->add_named_global_constant(name, *value);
		} else {
			language->remove_named_global_constant(name);
		}
	}
	return result;
}
