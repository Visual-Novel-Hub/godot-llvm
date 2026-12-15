"""Generate the forwarding overrides from the pinned Godot C++ interface.

Every hook always runs the bytecode generator. Unknown operations reject the
current native function, including any new operations in an engine update.
"""
from pathlib import Path
import re
import sys

hooks = {
    "write_start": "begin(p_script, p_function_name, p_static, result_type)",
    "write_end": "finish(slot)",
    "set_initial_line": "line = p_line",
    "write_newline": "current_line = p_line; godot_llvm_line(out, p_line)",
    "add_parameter": "parameter(slot, p_type, p_is_optional)",
    "add_local": "declare(Address::LOCAL_VARIABLE, slot, p_type)",
    "add_temporary": "declare(Address::TEMPORARY, slot, p_type)",
    "pop_temporary": "godot_llvm_pop_temporary(out)",
    "add_local_constant": "literal(slot, p_constant)",
    "add_or_get_constant": "literal(slot, p_constant)",
    "clear_address": "godot_llvm_zero(out, addr(p_address))",
    "write_unary_operator": "godot_llvm_unary(out, addr(p_target), p_operator, addr(p_left_operand))",
    "write_binary_operator": "godot_llvm_binary(out, addr(p_target), p_operator, addr(p_left_operand), addr(p_right_operand))",
    "write_assign": "godot_llvm_assign(out, addr(p_target), addr(p_source))",
    "write_assign_true": "godot_llvm_boolean(out, addr(p_target), 1)",
    "write_assign_false": "godot_llvm_boolean(out, addr(p_target), 0)",
    "write_return": "godot_llvm_return_value(out, addr(p_return_value))",
    "write_assign_with_conversion": "godot_llvm_assign(out, addr(p_target), addr(p_source))",
    "write_cast": "godot_llvm_assign(out, addr(p_target), addr(p_source))",
    "write_get_static_variable": "static_access(p_target, p_class, p_index, false)",
    "write_set_static_variable": "static_access(p_value, p_class, p_index, true)",
    "write_get_named": "component(p_source, p_name, p_target, false)",
    "write_set_named": "component(p_target, p_name, p_source, true)",
    "write_construct": "scalar_construct(p_target, p_type, p_arguments)",
    "write_assert": "assertion(p_test, p_message)",
    "start_for": 'if (p_is_range) godot_llvm_reject(out, "range iterator")',
    "write_for_list_assignment": "godot_llvm_for_list(out, addr(p_list))",
    "write_for": "godot_llvm_for_body(out, addr(p_variable))",
    "write_endfor": "godot_llvm_while_end(out)",
    "write_call_utility": "math_call(p_target, p_function, p_arguments)",
    "write_call_builtin_type": "math_call(p_target, p_method, p_arguments, &p_base)",
    "write_if": "godot_llvm_if_begin(out, addr(p_condition))",
    "write_else": "godot_llvm_else_begin(out)",
    "write_endif": "godot_llvm_if_end(out)",
    "start_while_condition": "godot_llvm_while_condition(out)",
    "write_while": "godot_llvm_while_body(out, addr(p_condition))",
    "write_endwhile": "godot_llvm_while_end(out)",
    "write_break": "godot_llvm_loop_jump(out, 0)",
    "write_continue": "godot_llvm_loop_jump(out, 1)",
    "write_super_call": "super_call(p_target, p_function_name, p_arguments)",
    "write_call_self": "script_call(p_target, Address(Address::SELF), p_function_name, p_arguments)",
    "write_call": "script_call(p_target, p_base, p_function_name, p_arguments)",
}
for flag, op in enumerate(("and", "or")):
    hooks[f"write_{op}_left_operand"] = f"godot_llvm_logic_begin(out, addr(p_left_operand), {flag})"
    hooks[f"write_{op}_right_operand"] = "godot_llvm_logic_right(out, addr(p_right_operand))"
    hooks[f"write_end_{op}"] = "godot_llvm_logic_end(out, addr(p_target))"

passthrough = {"start_block", "end_block", "clear_temporaries", "add_or_get_name", "is_local_dirty",
               "set_signature", "start_parameters", "end_parameters"}


# The frame implementation receives the same events. Each helper name below
# is a direct runtime symbol, resolved by the template linker.
native = {
    "write_newline": 'emit("line", { uint32_t(p_line) })',
    "clear_address": "clear(p_address)",
    "write_assert": 'emit("truth", {id(p_test)}); flow("assert", id(p_message))',
    "write_breakpoint": 'emit("breakpoint", {})',
    "write_type_adjust": "",  # Variant writes already handle storage changes.
    "write_assign": "assign_value(p_target, p_source, false)",
    "write_assign_with_conversion": "assign_value(p_target, p_source, true)",
    "write_assign_true": 'emit("boolean", {id(p_target), 1})',
    "write_assign_false": 'emit("boolean", {id(p_target), 0})',
    "write_assign_null": 'emit("reset", {id(p_target), 0})',
    "write_unary_operator": 'emit("math_unary", {id(p_target), uint32_t(p_operator), id(p_left_operand), tag(p_target.type), tag(p_left_operand.type)})',
    "write_binary_operator": 'binary(p_target, p_operator, p_left_operand, p_right_operand)',
    "write_return": 'emit("result", {id(p_return_value), uint32_t(p_use_conversion)}); flow("return")',
    "write_if": 'condition(p_condition, "if")',
    "write_else": 'flow("else")',
    "write_endif": 'flow("endif")',
    "write_jump_if_shared": 'emit("shared", {id(p_value)}); flow("unless")',
    "write_end_jump_if_shared": 'flow("endif")',
    "write_start_ternary": "ternary.push_back(id(p_target))",
    "write_ternary_condition": 'condition(p_condition, "if")',
    "write_ternary_true_expr": 'emit("assign", {ternary[ternary.size()-1], id(p_expr), 0}); flow("else")',
    "write_ternary_false_expr": 'emit("assign", {ternary[ternary.size()-1], id(p_expr), 0})',
    "write_end_ternary": 'flow("endif"); ternary.resize(ternary.size()-1)',
    "start_while_condition": 'flow("loop")',
    "write_while": 'condition(p_condition, "body")',
    "write_endwhile": 'flow("endloop")',
    "write_break": 'flow("break")',
    "write_continue": 'flow("continue")',
    "start_for": "counters.push_back({ local(vm.aot_counter()), false })",
    "write_for_list_assignment": "for_list(p_list)",
    "write_for_range_assignment": "range(p_from, p_to, p_step)",
    "write_for": "iterate(p_variable, p_use_conversion, p_is_range)",
    "write_endfor": 'flow("endloop"); counters.resize(counters.size()-1)',
    "start_parameters": "defaults()",
    "write_assign_default_parameter": "default_value(dst, src, p_use_conversion)",
    "write_get": 'indexed(false, p_source, p_index, p_target)',
    "write_set": 'indexed(true, p_target, p_index, p_source)',
    "write_get_named": 'frame_get(p_target, p_source, p_name)',
    "write_set_named": 'frame_set(p_target, p_source, p_name)',
    "write_get_member": 'emit("get_member", {id(p_target), intern(p_name)})',
    "write_set_member": 'emit("set_member", {id(p_value), intern(p_name)})',
    "write_get_static_variable": 'emit("get_static", {id(p_target), static_base(p_class), uint32_t(p_index)})',
    "write_set_static_variable": 'emit("set_static", {id(p_value), static_base(p_class), uint32_t(p_index)})',
    "write_store_global": "global(p_dst, p_global_index)",
    "write_store_named_global": 'global(p_dst, p_global)',
    "write_construct": 'frame_construct(p_target, p_type, p_arguments)',
    "write_construct_array": "container(p_target, {}, {}, p_arguments, false)",
    "write_construct_typed_array": "container(p_target, p_element_type, {}, p_arguments, false)",
    "write_construct_dictionary": "container(p_target, {}, {}, p_arguments, true)",
    "write_construct_typed_dictionary": "container(p_target, p_key_type, p_value_type, p_arguments, true)",
    "write_call_gdscript_utility": 'emit("gd_utility", {id(p_target), intern(p_function)}, &p_arguments)',
    "write_call_builtin_type_static": 'emit("builtin_static", {id(p_target), uint32_t(p_type), intern(p_method)}, &p_arguments)',
    "write_call_native_static": 'emit("native_static", {id(p_target), intern(p_class), intern(p_method), 0}, &p_arguments)',
    "write_call_native_static_validated": 'emit("native_static", {id(p_target), intern(p_method->get_instance_class()), intern(p_method->get_name()), 1}, &p_arguments)',
    "write_lambda": 'emit("lambda", {id(p_target), uint32_t(vm.aot_lambda(p_function)), uint32_t(p_use_self)}, &p_captures)',
    "write_await": 'emit("await", {id(p_target), id(p_operand)}); flow("await", id(p_target))',
    "write_type_test": 'type_op("test", p_target, p_source, p_type)',
    "write_cast": 'type_op("cast", p_target, p_source, p_type)',
}
for suffix in ("_async",):
    native["write_call" + suffix] = 'emit("call", {id(p_target), id(p_base), intern(p_function_name)}, &p_arguments)'
    native["write_call_self" + suffix] = 'emit("call", {id(p_target), 0, intern(p_function_name)}, &p_arguments)'
for validated, suffix in enumerate(("", "_validated")):
    native["write_call_method_bind" + suffix] = 'frame_bound(p_target, p_base, p_method, p_arguments, %d)' % validated
for op in ("and", "or"):
    native[f"write_{op}_left_operand"] = f'condition(p_left_operand, "{op}")'
    native[f"write_{op}_right_operand"] = "rhs = id(p_right_operand)"
    native[f"write_end_{op}"] = 'emit("to_bool", {id(p_target), rhs}); flow("logic_end", id(p_target))'


def generate(header):
    for line in header.splitlines():
        match = re.match(r"\s*virtual (.+?[ *])(\w+)\((.*)\)( const)? = 0;", line)
        if not match:
            continue
        result, name, params, const = match.groups()
        args = ", ".join(re.search(r"\w+$", p)[0] for p in params.split(", ") if p)
        if name == "set_signature":
            yield "#ifdef DEBUG_ENABLED"
        yield f"{result}{name}({params}){const or ''} override {{"
        # Argument temporaries are popped between a call and its return.
        if name == "write_return":
            yield "    finish_call(p_use_conversion ? UINT32_MAX : id(p_return_value));"
        elif not const and name != "pop_temporary":
            yield "    finish_call();"
        # Only the immediate get + pop sequence consumes an autoload
        # without retaining the receiver for a later write or method call.
        if not const and name != "write_get_named":
            yield "    flush_autoload(true);" if name == "pop_temporary" else "    flush_autoload();"
        if name == "clear_temporaries":
            yield "    clear_pending();"
        if name == "write_start":
            yield "    const GDScriptDataType result_type = implicit_result ? GDScriptDataType() : p_return_type;"
            args = args.replace("p_return_type", "result_type")
        if name == "write_return":
            # A template's implicit Variant result has no typed conversion.
            yield "    p_use_conversion = p_use_conversion && !implicit_result;"
        returns = result.strip() != "void"
        yield f"    {'auto slot = ' if returns else ''}vm.{name}({args});"
        if name not in passthrough:
            reject = "godot_llvm_reject" if name in native else "godot_llvm_vm_only"
            event = hooks.get(name, f'{reject}(out, "{name}")')
            yield f"    {event};"
        if native.get(name):
            yield f"    {native[name]};"
        if returns:
            yield "    return slot;"
        yield "}"
        if name == "set_signature":
            yield "#endif"


dest = Path(__file__).with_name("events.gen.inc")
content = "\n".join(generate(Path(sys.argv[1]).read_text(encoding="utf-8"))) + "\n"
if not dest.exists() or dest.read_text(encoding="utf-8") != content:
    dest.write_text(content, encoding="utf-8")
