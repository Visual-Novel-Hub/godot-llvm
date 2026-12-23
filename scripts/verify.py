#!/usr/bin/env python3
"""Build a minimal headless editor and verify the exported game against Godot's VM."""
import argparse
import csv
import os
import platform
import re
import shutil
import struct
import subprocess
import sys
import tempfile
from collections import deque
from pathlib import Path
from unittest.mock import patch

from build import ENGINE, OUT, ROOT, build, prepare, preset_options

PROJECT = ROOT / "tests/project"
DEST = OUT / "smoke"
MAC = sys.platform == "darwin"
SYSTEM, ARCH, PRESET = ("macos", "arm64", "macOS") if MAC else ("linuxbsd", "x86_64", "Linux")
FLAGS = [
    f"-j{os.getenv('JOBS', min(14, os.cpu_count() or 2))}", f"platform={SYSTEM}", f"arch={ARCH}",
    "optimize=none", "debug_symbols=no", "modules_enabled_by_default=no",
    "vulkan=no", "opengl3=yes",
] + [f"module_{name}_enabled=yes" for name in "gdscript svg freetype text_server_fb regex jpg mbedtls zip".split()]
if MAC:
    FLAGS.append("metal=no")
if CACHE := os.getenv("SCONS_CACHE"):
    FLAGS.append(f"cache_path={CACHE}")


def require(ok, message):
    if not ok:
        raise RuntimeError(message)


def execute(name, command, *, expected_error=None, expected_failure=None, stdin=None, **env):
    log = DEST / f"{name}.log"
    with log.open("w") as stream:
        result = subprocess.run(command, env={**os.environ, "HOME": str(DEST / "home"), **env}, stdout=stream, stderr=subprocess.STDOUT, input=stdin, timeout=15 if stdin else 120)
    output = log.read_text()
    if expected_failure:
        require(result.returncode > 0 and expected_failure in output and "GODOT_LLVM_PASS" not in output
                and "handle_crash:" not in output, f"{log}\n{output[-1500:]}")
        return output
    errors = [line for line in output.splitlines() if "SCRIPT ERROR:" in line]
    expected = [f"SCRIPT ERROR: {expected_error}"] if expected_error else []
    require(result.returncode == 0 and errors == expected and "handle_crash:" not in output, f"{log}\n{output[-1500:]}")
    return output


def binary(kind):
    return ENGINE / f"bin/godot.{SYSTEM}.{kind}.{ARCH}"


def check_swiss():
    test = DEST / "swiss"
    execute("build-swiss", ["c++", "-std=c++17", "-O2", ROOT / "tests/swiss.cpp", "-o", test])
    execute("swiss", [test])


def export(name, preset, debug=False):
    mode = "--export-pack-debug" if debug else "--export-pack"
    log = execute("export-" + name, [binary("editor"), "--headless", "--path", PROJECT, mode, preset, DEST / f"{name}.pck"])
    require("Compiler bug:" not in log, log)
    return log


def check_samples(vm, *runs):
    for prefix in ("CONVERSION_EDGES ", "VARIANT_TEXT ", "MATH_SAMPLES ", "SHAPE_SAMPLES ", "ARRAY_SAMPLES ", "INFERENCE_SAMPLES "):
        samples = [line for line in vm.splitlines() if line.startswith(prefix)]
        require(len(samples) == 1, prefix + vm[:1000])
        for run in runs:
            require(samples[0] in run.splitlines(), prefix + run[:1000])


def tree_hash(size, *, breadth_first):
    # Push right before left. FIFO visits the right subtree first, LIFO the left.
    pending = deque([1])
    take = pending.popleft if breadth_first else pending.pop
    tree = 0
    while pending:
        node = take()
        tree = (tree * 31 + node) & 0x7fffffff
        if node * 2 + 1 <= size:
            pending.append(node * 2 + 1)
        if node * 2 <= size:
            pending.append(node * 2)
    return tree


def check_dfs(game, vm, size):
    tree = tree_hash(size, breadth_first=False)
    chain = 0
    for node in range(1, size + 1):
        chain = (chain * 31 + node) & 0x7fffffff

    name = f"{game.name}-dfs-{size}" + ("-vm" if vm else "")
    log = execute(name, [game, "--headless", "--quit-after", "10", "--", "test-dfs", str(size)],
                  GODOT_LLVM_DISABLE=str(int(vm)), GODOT_LLVM_TRACE="0")
    expected = ["DFS_GRAPH [0, 1, 3, 4, 5, 2]", f"DFS_TREE {size} {tree} {tree}", f"DFS_CHAIN {size} {chain}"]
    require([line for line in log.splitlines() if line.startswith("DFS_")] == expected, log[-1200:])


def check_bfs(game, vm, size, trace=False):
    tree = tree_hash(size, breadth_first=True)
    name = f"{game.name}-bfs-{size}" + ("-vm" if vm else "")
    log = execute(name, [game, "--headless", "--quit-after", "10", "--", "test-bfs", str(size)],
                  GODOT_LLVM_DISABLE=str(int(vm)), GODOT_LLVM_TRACE=str(int(trace)))
    expected = ["BFS_GRAPH [0, 2, 1, 4, 5, 3]", f"BFS_TREE {size} {tree} {tree}"]
    require([line for line in log.splitlines() if line.startswith("BFS_")] == expected, log[-1200:])
    if trace:
        for method, count in (("bfs_graph", 7), ("bfs_levels", size.bit_length() + 1)):
            require(log.splitlines().count(f"godot-llvm returned {method}") == count, log[-1200:])


def check_direct(game, vm=False, deep=True):
    mode = "-vm" if vm else ""
    log = execute(game.name + "-direct" + mode, [game, "--headless", "--quit-after", "10", "--", "test-direct"],
                  GODOT_LLVM_DISABLE=str(int(vm)), GODOT_LLVM_TRACE="0")
    require("DIRECT_CALLS true" in log, log[-1200:])
    depth = 1_000_000 if deep and not vm else 12
    log = execute(game.name + "-tail" + mode, [game, "--headless", "--quit-after", "10", "--", "test-tail", str(depth)],
                  GODOT_LLVM_DISABLE=str(int(vm)), GODOT_LLVM_TRACE="0")
    require(f"TAIL_CALLS {depth} true" in log, log[-1200:])
    check_dfs(game, vm, 12)
    check_bfs(game, vm, 12, trace=deep and not vm)
    if deep and not vm:
        check_dfs(game, vm, depth)
        check_bfs(game, vm, depth)


def check_dispatch(folder, strict):
    registry = (folder / "bindings.gen.cpp").read_text().splitlines()
    for method, typed in [("folded_chain", True), ("move_if", True), ("parent_offset", True),
                          ("resolved_self", strict), ("virtual_offset", False), ("countdown", True),
                          ("factorial", True), ("sum_to", True),
                          ("tail_sum", True), ("tail_even", True), ("tail_odd", True), ("tail_swap", True),
                          ("dfs_tail", True), ("bfs_tail", True)]:
        row = next(row for row in registry if f"::{method}:" in row)
        require(("&Adapter<" if typed else "&invoke_frame<") in row, row)
    for method in ("dfs_graph", "dfs_tree", "bfs_graph", "bfs_levels", "frame_swap", "unwind",
                   "fibonacci", "recursive_instance", "mixed_a", "mixed_b", "retain_local", "retain_array"):
        row = next(row for row in registry if f"fallback.gd::{method}:" in row)
        require("&invoke_recursive<" in row, row)
    for method in ("tail_instance", "first_step", "second_step"):
        row = next(row for row in registry if f"fallback.gd::{method}:" in row)
        require("&Adapter<" in row and "_wide" in row, row)


def check(profile):
    with patch.dict(os.environ, GODOT_LLVM_REPORT_TYPES="1"):
        log = export(profile, PRESET, profile == "debug")
    if profile == "release":
        for method in ("inferred_square", "inferred_motion", "inferred_partial"):
            require(any(f"::{method}:" in line and "specializations=2" in line for line in log.splitlines()), method)
        require(any("::inferred_card_value:" in line and "object_fields=3 " in line and "method_results=1 " in line
                    for line in log.splitlines()), "inferred_card_value")
        require(any("::inferred_loop:" in line and "frame_versions=2" in line for line in log.splitlines()), "inferred_loop")
        require(any("::inferred_containers:" in line and "collection_reads=" in line and "collection_reads=0" not in line
                    for line in log.splitlines()), "inferred_containers")
        require(any("::inferred_pairs:" in line and "split_blocks=1" in line for line in log.splitlines()), "inferred_pairs")
    require("godot-llvm VM " not in log, log)
    folder = PROJECT / ".godot/godot-llvm" / SYSTEM / ARCH / profile
    require(not pack_scripts(DEST / f"{profile}.pck"), "full bytecode pack contains scripts")
    require("godot-llvm/17-full" in (folder / "godot_llvm.objects").read_text(), log)
    require(not list(folder.glob("*.ll")), "unexpected textual IR")
    files = (folder / "godot_llvm.objects").read_text().splitlines()[7:]
    require(len(files) == 7, "missing or extra script object")
    objects = [(folder / name).read_bytes() for name in files]
    require(not any(b"godot_llvm_rt_profile_binary" in data for data in objects), "unexpected binary instrumentation")
    require(any(b"godot_llvm_rt_match_int" in data for data in objects), "missing integer match")
    require(any(b"godot_llvm_rt_var_to_str" in data for data in objects), "missing var_to_str lowering")
    for symbol in (b"godot_llvm_rt_assert_failed", b"godot_llvm_scalar_assert_failed", b"godot_llvm_rt_breakpoint"):
        require(any(symbol in data for data in objects) == (profile == "debug"), str(symbol))
    registry = (folder / "bindings.gen.cpp").read_text().splitlines()
    require(any("::constant_math:" in row and "&Adapter<" in row for row in registry), "missing scalar arithmetic")
    require(any("::arithmetic:" in row and "&invoke_frame<" in row for row in registry), "missing frame arithmetic")
    for method, result, parameter in [
        ("hue_number", "uint8_t", "uint8_t"), ("hue_box", "uint8_t", "uint8_t"),
        ("hue_unbox", "uint8_t", "uint8_t"), ("hue_next", "int64_t", "uint8_t"),
        ("offset_number", "int8_t", "int8_t"), ("wide_number", "uint16_t", "uint16_t"),
        ("signed_pair", "int16_t", "int16_t"), ("unsigned_code", "uint32_t", "uint32_t"),
        ("signed_number", "GodotLLVM::Signed32", "GodotLLVM::Signed32"),
        ("huge_number", "int64_t", "int64_t"), ("variant_kind", "uint8_t", "GodotLLVM::VariantTag"),
    ]:
        row = next(row for row in registry if f"::{method}:" in row)
        require("&Adapter<" in row, row)
        symbol = row.split("&Adapter<", 1)[1].split(",", 1)[0]
        require(f'extern "C" {result} {symbol}({parameter});' in registry, row)
        require(("_wide" in row) == (method != "huge_number"), row)
    for symbol in (b"godot_llvm_rt_payload", b"godot_llvm_rt_output"):
        require(any(symbol in data for data in objects), f"missing frame math {symbol!r}")
    for symbol in (b"godot_llvm_rt_is_null", b"godot_llvm_rt_result_payload", b"godot_llvm_rt_field_payload",
                   b"godot_llvm_rt_array_payload", b"godot_llvm_rt_dict_payload"):
        require(any(symbol in data for data in objects) == (profile == "release"), f"{profile}: {symbol!r}")
    for method in ("frame_math", "frame_integer", "frame_transforms", "frame_extrema", "copy_slots"):
        require(any(f"::{method}:" in row and "&invoke_frame<" in row for row in registry), method)
    for method in ("shape_sum", "shape_array", "build_transform", "apply_transform"):
        require(any(f"::{method}:" in row and "&Adapter<" in row for row in registry), method)
    for method in ("shift_point", "shift_snapshot", "update_children", "update_parent", "read_total", "accumulate_shared", "branch_chain"):
        row = next(row for row in registry if f"::{method}:" in row)
        require(("&FieldAdapter<" in row and "_wide" in row) == (profile == "release"), row)
    for method in ("vector_chain", "vector_loop", "vector_parts"):
        require(any(f"::{method}:" in row and "&Adapter<VectorReturn<" in row for row in registry), method)
    for cls in ("Parent", "Child"):
        for method in ("@implicit_new", "@implicit_ready"):
            key = f"res://initializers.gd::{cls}::{method}:0"
            require(any(key in row and "&invoke_frame<" in row for row in registry), key)
    require(any("res://initializers.gd::Child::@static_initializer:" in row and "&invoke_frame<" in row
                for row in registry), "missing Child static initializer")
    require(any(b"godot_llvm_rt_pair" in data for data in objects), "missing Variant tag dispatch")
    require(any(b"godot_llvm_packed_data" in data for data in objects), "missing packed loop")
    if profile == "release":
        for helper in (b"godot_llvm_rt_autoload_property", b"godot_llvm_rt_autoload",
                       b"godot_llvm_rt_packed_at", b"godot_llvm_rt_shader_parameter", b"godot_llvm_rt_theme_font",
                       b"godot_llvm_rt_recursive", b"godot_llvm_rt_recursive_self", b"godot_llvm_rt_array_index"):
            require(any(helper + b"\0" in data for data in objects), f"missing {helper!r}")
        check_dispatch(folder, False)
        require(any("::linked_math:" in row and "&Adapter<" in row for row in registry), "missing cross-script call")
        require(any(b"godot_llvm_rt_exact_script" in data for data in objects), "missing script guard")
    for method in ("color_kernel", "tint_color", "typed_sum", "typed_energy", "packed_sum", "packed_energy", "packed_float", "packed_numbers", "packed_vectors",
                   "scalar_limits", "scalar_mix", "scalar_angles", "scalar_rounding", "scalar_power",
                   "scalar_class", "scalar_reduce", "scalar_direction", "scalar_integer_power",
                   "positive", "explicit_numbers", "implicit_numbers", "truncate_number"):
        require(any(f"::{method}:" in row and "&Adapter<" in row for row in registry), method)
    build(*FLAGS, f"target=template_{profile}", f"godot_llvm_generated={folder}")
    game = DEST / profile
    shutil.copy2(binary("template_" + profile), game)
    libraries = subprocess.check_output(["otool" if MAC else "ldd", *(["-L"] if MAC else []), game], text=True)
    require("libllvm" not in libraries.lower() and "libgodot_llvm" not in libraries.lower(), libraries)
    command = [game, "--headless", "--quit-after", "10"]
    vm = execute(profile + "-vm", command, GODOT_LLVM_DISABLE="1", GODOT_LLVM_TRACE="1")
    native = execute(profile, command, GODOT_LLVM_DISABLE="0", GODOT_LLVM_TRACE="1")
    check_direct(game, deep=profile == "release")
    check_direct(game, vm=True)
    marker = "GODOT_LLVM_PASS 343 11 4"
    untraced = execute(profile + "-fast", command, GODOT_LLVM_DISABLE="0", GODOT_LLVM_TRACE="0")
    require(marker in untraced and "fingerprint mismatch" not in untraced, untraced[-1000:])
    require(marker in native and marker in vm and "godot-llvm returned" not in vm, native[-1000:] + vm)
    check_samples(vm, native, untraced)
    calls = [line.removeprefix("godot-llvm returned ") for line in native.splitlines() if line.startswith("godot-llvm returned ")]
    require(calls.count("mul_add") == 344 and calls.count("probe") == 1 and calls.count("guarded") == 3, native[-1000:])
    require(calls.count("transform_tree") == 8 and calls.count("transform_leaf") == 2 and calls.count("unwrap") == 6, native[-1000:])
    expected = {
        "check_dispatch_calls", "record_delivery", "dispatch_aZ",
        "check_known_targets", "joined", "ping", "triple", "call_triple", "references", "virtual_offset",
        "inferred_card_value", "inferred_cards", "score", "@adjusted_score_getter",
        "inferred_square", "inferred_motion", "inferred_samples", "inferred_pairs", "inferred_partial", "inferred_loop", "inferred_containers",
        "shape_sum", "shape_array", "build_transform", "apply_transform", "shift_point", "shift_snapshot", "accumulate_shared", "update_children", "update_parent",
        "indexed_fields", "null_checks", "frame_loop",
        "transform_tree", "transform_leaf", "unwrap", "weak_reference_samples", "packed_updates", "_get", "array_samples", "array_odd", "array_sum", "array_less",
        "slot_name", "_set", "@inferred_getter", "@adjusted_getter", "@adjusted_setter",
        "math_samples", "shape_samples", "color_kernel", "tint_color",
        "frozen_read", "frozen_contains", "frozen_index", "vector_score", "check_dictionaries",
        "ordered_dict_sum", "typed_vector_energy", "scaled_point_at", "packed_length_squared_at",
        "literal_contains", "check_specializations", "check_motion", "follow_point",
        "typed_sum", "typed_energy", "resized_array", "frame_accumulator",
        "packed_sum", "packed_float", "packed_energy", "guarded_leaf", "offset_leaf",
        "variant_chain", "copy_slots", "local_chain", "branch_chain", "check_optimized", "packed_numbers", "packed_vectors",
        "scalar_limits", "scalar_mix", "scalar_angles", "scalar_rounding", "scalar_power", "scalar_class",
        "scalar_reduce", "scalar_direction", "scalar_integer_power", "frame_extrema", "frame_transforms", "frame_math", "frame_integer", "check_math",
        "vector_mixed", "vector_parts", "signed_pair", "unsigned_code",
        "hue_number", "hue_box", "hue_unbox", "hue_next", "offset_number", "wide_number",
        "signed_number", "huge_number", "variant_kind", "vector_chain", "vector_loop", "check_compact",
        "mul_add", "loops", "fp", "logic", "guarded", "probe", "_ready", "@active_getter",
        "echo_ref", "via_lambda", "<anonymous lambda>", "change", "read_total", "arithmetic", "constant_math",
        "vectors", "fast_paths", "dispatch_key", "collections", "classify", "closures", "objects", "suspended", "features", "script_types", "describe", "increment",
        "digits", "positive", "check_effects", "debug_stop", "explicit_numbers", "implicit_numbers",
        "convert_variant", "conversions", "check_all", "truncate_number",
        "@implicit_new", "@implicit_ready", "@static_initializer", "_init", "_static_init", "record_step", "run_initializers",
    }
    if profile == "debug":
        expected.update(("bump", "scale_leaf", "local_leaf", "linked_math"))
    require("godot-llvm unbound" not in native and calls.count("truncate_number") == 7, native[:1200])
    require(set(calls) == expected, f"unexpected native coverage: {set(calls) ^ expected}")
    require(calls.count("record_delivery") == 4, "signal or deferred call lost or replayed")
    require(calls.count("@adjusted_score_getter") == calls.count("score") == 6, "replayed property or method")
    # Both Parent and Child initialize each instance and its @onready fields.
    # HookedCard also initializes one instance. Child and features.gd each have one class-level initializer.
    initializer_counts = {
        # Two runs each create an InferredCard and a BonusCard with a base initializer.
        # Changing a live receiver from Other to OverrideLeaf and back runs 1 + 2 + 1.
        # check_known_targets creates Referenced, Shadowing (2), OverrideLeaf (2), Other, Labelled and Intercepted.
        "@implicit_new": 17 + 2 * 3 + 4 + 8, "@implicit_ready": 4, "@static_initializer": 2,
        "_static_init": 1, "_init": 2, "_ready": 3, "record_step": 10, "run_initializers": 1,
    }
    for method, count in initializer_counts.items():
        require(calls.count(method) == count, f"{method}: expected {count}, got {calls.count(method)}")
    require(calls.count("<anonymous lambda>") == 5 and calls.count("change") == 3
            and calls.count("classify") == 3 and calls.count("suspended") == 1 and calls.count("describe") == 2, native[-1500:])
    error = execute(profile + "-error", command + ["--", "test-division-error"],
                    expected_error="Division by zero error", GODOT_LLVM_DISABLE="0", GODOT_LLVM_TRACE="1")
    require("GODOT_LLVM_ERROR_PATH 1 0" in error and "godot-llvm returned _ready" in error
            and "godot-llvm returned checked_divide" not in error, error)
    # Only the AOT path guards a member address after the script detaches itself.
    detached = execute(profile + "-detached", command + ["--", "test-detached-member"],
                       expected_error="Invalid native frame address.", GODOT_LLVM_DISABLE="0", GODOT_LLVM_TRACE="1")
    require("DETACHED_RESULT true" in detached and "godot-llvm returned _ready" in detached, detached)
    for case, reason in [
        ("missing", "Out of bounds get index '77' (on base: 'Dictionary[int, int]')"),
        ("readonly", "Invalid assignment on read-only value (on base: 'Dictionary[int, int]')."),
        ("invalid", "Invalid assignment of property or key '5' with value of type 'String' on a base object of type 'Dictionary[int, int]'."),
    ]:
        for mode in ("native", "vm"):
            log = execute(f"{profile}-dict-{case}-{mode}", command + ["--", "test-dictionary", case],
                          expected_error=reason if profile == "debug" else None, GODOT_LLVM_DISABLE=str(int(mode == "vm")))
            result = 0 if case == "missing" or profile == "debug" else 11
            require(f"DICT_ERROR {result}" in log, log[-1200:])
    check_statements(profile, command)
    print(f"{profile} passed, {len(calls)} native returns, initializers, conversions and debug statements verified", flush=True)


def check_statements(profile, command):
    debug = profile == "debug"
    source = (PROJECT / "checks.gd").read_text().splitlines()

    def location(statement):
        line = next(i for i, text in enumerate(source, 1) if text.strip().startswith(statement))
        return f"res://checks.gd:{line}"

    for kind, reason, marker, site in [
        ("scalar", "positive input required", "SCALAR_RESULT false", "assert(n >"),
        ("frame", "counter 2", "FRAME_RESULT 0 2" if debug else "FRAME_RESULT 42 0", "assert(bump()"),
    ]:
        for mode in ("native", "vm"):
            output = execute(f"{profile}-{kind}-{mode}", command + ["--", "test-assert-" + kind],
                             expected_error="Assertion failed: " + reason if debug else None,
                             GODOT_LLVM_DISABLE="1" if mode == "vm" else "0", GODOT_LLVM_TRACE="1")
            require(marker in output and (not debug or location(site) in output), output)
            if mode == "native":
                require("godot-llvm returned _ready" in output and "godot-llvm unbound" not in output, output)
                require(output.count("godot-llvm returned bump") == (2 if debug and kind == "frame" else 0), output)
    for mode in ("native", "vm"):
        flags = {"GODOT_LLVM_DISABLE": "1" if mode == "vm" else "0", "GODOT_LLVM_TRACE": "1"}
        output = execute(f"{profile}-empty-{mode}", command + ["--", "test-assert-empty"],
                         expected_error="Assertion failed." if debug else None, **flags)
        require(("EMPTY_RESULT 0" if debug else "EMPTY_RESULT 2") in output, output)
        if debug:
            reason = "Trying to assign value of type 'String' to a variable of type 'int'."
            output = execute(f"{profile}-conversion-{mode}", command + ["--", "test-conversion-error"],
                             expected_error=reason, **flags)
            require("IMPLICIT_RESULT 0" in output and location("var number:") in output, output)
    if debug:
        output = execute("debug-breakpoint", command + ["--debug"], stdin=b"lv\nc\n",
                         GODOT_LLVM_DISABLE="0", GODOT_LLVM_TRACE="1")
        require("Breakpoint Statement" in output and location("breakpoint") in output and "result: 9" in output
                and "godot-llvm returned debug_stop" in output and "GODOT_LLVM_PASS" in output, output[-1500:])


def check_cpu_features():
    with tempfile.TemporaryDirectory(dir=DEST) as temp:
        project = Path(temp) / "project"
        shutil.copytree(PROJECT, project, ignore=shutil.ignore_patterns(".godot"))
        editor = [binary("editor"), "--headless", "--path", project, "--export-pack"]
        game = Path(temp) / "cpu"
        pack = game.with_suffix(".pck")
        generated = project / ".godot/godot-llvm"
        folder = generated / SYSTEM / ARCH / "release"
        manifest = folder / "godot_llvm.objects"
        presets = project / "export_presets.cfg"
        flags = "+crc,-aes" if MAC else "+sse4.2,-avx"
        preset_flags = "+aes" if MAC else "+avx"
        arch_option = f'binary_format/architecture="{ARCH}"'
        presets.write_text(presets.read_text().replace(arch_option, f'{arch_option}\ngodot_llvm/{ARCH}/features="{preset_flags}"'))
        for value, expected in [("", preset_flags), (flags, flags)]:
            execute("cpu-flags", [*editor, PRESET, pack], GODOT_LLVM_FEATURES=value)
            lines = manifest.read_text().splitlines()
            require(lines[4:6] == ["generic", expected], lines)
        with patch.dict(os.environ, GODOT_LLVM_FEATURES=flags):
            build(*FLAGS, "target=template_release", f"godot_llvm_generated={folder}")
        execute("cpu-invalid", [*editor, PRESET, pack], GODOT_LLVM_FEATURES="+avx,,+aes",
                expected_failure="GODOT_LLVM_FEATURES expects")
        execute("cpu-cross", [*editor, "Android", pack], GODOT_LLVM_FEATURES="native",
                expected_failure="requires the editor architecture")
        require(not (generated / "android").exists(), "partial native multi-architecture export")
        with patch.dict(os.environ, GODOT_LLVM_FEATURES="native"):
            execute("cpu-native", [*editor, PRESET, pack])
            lines = manifest.read_text().splitlines()
            require(lines[4].startswith("native:") and lines[4] != "native:", lines)
            build(*FLAGS, "target=template_release", f"godot_llvm_generated={folder}")
        shutil.copy2(binary("template_release"), game)
        output = execute("cpu-run", [game, "--headless", "--quit-after", "10"], GODOT_LLVM_TRACE="1")
        require("GODOT_LLVM_PASS 343 11 4" in output and "godot-llvm returned" in output, output[-1500:])
        print(f"CPU features and {lines[4]} verified")


def check_mismatch():
    # Keep method names and signatures identical while changing the digest.
    with tempfile.TemporaryDirectory(dir=DEST) as temp:
        project = Path(temp) / "changed"
        shutil.copytree(PROJECT, project, ignore=shutil.ignore_patterns(".godot"))
        with (project / "main.gd").open("a") as source:
            source.write("\n# Different revision\n")
        game = Path(temp) / "stale"
        shutil.copy2(DEST / "release", game)
        execute("export-changed", [binary("editor"), "--headless", "--path", project,
                                   "--export-pack", PRESET, game.with_suffix(".pck")])
        execute("mismatch", [game, "--headless", "--quit-after", "10"], expected_failure="fingerprint mismatch")
        print("Stale linked template rejected the pack")


def pack_scripts(pack):
    # Standalone, unencrypted Godot 4.8 PCK. UID and class caches legitimately
    # contain .gd paths, so inspect directory entries instead of searching bytes.
    scripts = []
    with pack.open("rb") as stream:
        magic, version, flags, offset = struct.unpack("<4sI12xI8xQ", stream.read(40))
        require(magic == b"GDPC" and version in (3, 4) and not flags & 1, pack)
        stream.seek(offset)
        count, = struct.unpack("<I", stream.read(4))
        for _ in range(count):
            length, = struct.unpack("<I", stream.read(4))
            path = stream.read(length).rstrip(b"\0").decode()
            stream.seek(36, os.SEEK_CUR)  # Offset, length, MD5, flags.
            if path.lower().endswith((".gd", ".gdc", ".gd.remap", ".gdc.remap")):
                scripts.append(path)
    return scripts


def check_strict():
    def returns(log):
        return [line for line in log.splitlines() if line.startswith("godot-llvm returned ")]

    with tempfile.TemporaryDirectory(dir=DEST) as temp:
        project = Path(temp) / "project"
        shutil.copytree(PROJECT, project, ignore=shutil.ignore_patterns(".godot"))
        settings = project / "project.godot"
        regular = settings.read_text().replace("export/full_bytecode=true", "export/full_bytecode=false")
        settings.write_text(regular)
        editor = [binary("editor"), "--headless", "--path", project]
        flags = ["--headless", "--quit-after", "10"]
        # Exercise the normal, partial and strict paths on identical sources.
        folder = project / ".godot/godot-llvm" / SYSTEM / ARCH / "release"
        for name, method in [("regular", ""), ("mixed", "res://features.gd::suspended")]:
            game = DEST / name
            log = execute("export-" + name, [*editor, "--export-pack", PRESET, game.with_suffix(".pck")],
                          GODOT_LLVM_VM_ONLY=method, GODOT_LLVM_PROFILE_BINARY="1" if method else "0")
            retained = "retained 1 VM body" if method else "retained 0 VM bodies"
            require(retained in log, log[-1200:])
            require(not pack_scripts(game.with_suffix(".pck")), name)
            require((folder / "godot_llvm.objects").read_text().splitlines()[6] == "godot-llvm/17", log)
            build(*FLAGS, "target=template_release", f"godot_llvm_generated={folder}")
            shutil.copy2(binary("template_release"), game)
            counters = Path(temp) / f"{name}.tsv"
            output = execute(name, [game, *flags], GODOT_LLVM_TRACE="1", GODOT_LLVM_BINARY_OUT=str(counters))
            if method:
                with counters.open() as stream:
                    rows = list(csv.DictReader(stream, delimiter="\t"))
                line = next(i for i, text in enumerate((project / "initializers.gd").read_text().splitlines(), 1)
                            if "var before :=" in text)
                require(all(int(r["count"]) > 0 and r["reason"] for r in rows), "invalid binary counts")
                require(any(r["path"] == "res://initializers.gd" and r["method"].endswith("::run_initializers")
                            and int(r["line"]) == line and r["operator"] == "==" and r["left"] == r["right"] == "Array"
                            and int(r["count"]) == 2 for r in rows), "missing array comparison in binary profile")
            else:
                require(not counters.exists(), "uninstrumented runtime wrote a binary profile")
            expected = returns((DEST / "release.log").read_text())
            if method:
                expected.remove("godot-llvm returned suspended")
            require("GODOT_LLVM_PASS 343 11 4" in output and returns(output) == expected, output[-1500:])
            execute(name + "-disabled", [game, *flags], GODOT_LLVM_DISABLE="1", expected_failure="requires godot_llvm/export/full_bytecode")
            print(f"{name} passed", flush=True)

        settings.write_text(regular + "export/strict=true\n")
        execute("strict-fallback", [*editor, "--export-pack", PRESET, Path(temp) / "fallback.pck"],
                GODOT_LLVM_VM_ONLY="res://features.gd::suspended", expected_failure="no native body for")
        for profile in ("debug", "release"):
            game = DEST / f"strict-{profile}"
            mode = "--export-pack-debug" if profile == "debug" else "--export-pack"
            log = execute("export-" + game.name, [*editor, mode, PRESET, game.with_suffix(".pck")])
            require("godot-llvm VM " not in log, log)
            require("retained 0 VM bodies" in log, log[-1200:])
            scripts = pack_scripts(game.with_suffix(".pck"))
            require(not scripts, scripts)
            folder = project / ".godot/godot-llvm" / SYSTEM / ARCH / profile
            manifest = (folder / "godot_llvm.objects").read_text().splitlines()
            require(manifest[6] == "godot-llvm/17-strict", manifest)
            if profile == "release":
                check_dispatch(folder, True)
            fields = any(b"godot_llvm_rt_field_payload" in (folder / obj).read_bytes() for obj in manifest[7:])
            require(fields == (profile == "release"), f"unexpected checked field access in {profile}")
            build(*FLAGS, f"target=template_{profile}", f"godot_llvm_generated={folder}")
            shutil.copy2(binary("template_" + profile), game)
            saved = (DEST / ("regular" if profile == "release" else profile)).stat().st_size - game.stat().st_size
            require(saved > 0, f"{profile}: strict template did not shrink ({saved} bytes saved)")
            command = [game, *flags]
            check_direct(game, deep=profile == "release")
            output = execute(game.name, command, GODOT_LLVM_TRACE="1")
            require("GODOT_LLVM_PASS 343 11 4" in output and "godot-llvm unbound" not in output, output[-1500:])
            require(returns(output) == returns((DEST / f"{profile}.log").read_text()), "strict native trace differs")
            check_samples((DEST / f"{profile}-vm.log").read_text(), output)
            require("invalid UID" not in output, output[:1200])
            metadata = execute(game.name + "-metadata", [*command, "--", "test-metadata"])
            require("NATIVE_METADATA_PASS" in metadata, metadata)
            execute(game.name + "-disabled", command, GODOT_LLVM_DISABLE="1",
                    expected_failure="requires godot_llvm/export/full_bytecode")
            dynamic = [*flags, "--", "test-unbound"]
            output = execute(profile + "-dynamic", [DEST / profile, *dynamic])
            require("UNBOUND_RESULT 17" in output, output)
            output = execute(game.name + "-dynamic", [game, *dynamic])
            require("godot-llvm strict: runtime GDScript compilation is disabled" in output, output)
            require("UNBOUND_REJECTED" in output and "UNBOUND_RESULT" not in output, output)
            print(f"{game.name} passed, {saved} bytes saved", flush=True)

        # Same sources and profile, opposite strict settings.
        wrong = Path(temp) / "wrong"
        for exe, pack in [("strict-release", "regular"), ("regular", "strict-release"), ("release", "regular")]:
            shutil.copy2(DEST / exe, wrong)
            shutil.copy2(DEST / f"{pack}.pck", wrong.with_suffix(".pck"))
            execute(exe + "-wrong-pack", [wrong, *flags], expected_failure="fingerprint mismatch")

        presets = project / "export_presets.cfg"
        original = presets.read_text()
        presets.write_text(original.replace('exclude_filter=""', 'exclude_filter="fallback.gd"'))
        execute("strict-missing", [*editor, "--export-pack", PRESET, Path(temp) / "missing.pck"],
                expected_failure="referenced script missing from export: res://fallback.gd")
        presets.write_text(original)

        embedded = project / "embedded.tscn"
        embedded.write_text(
            '[gd_scene load_steps=2 format=3]\n\n'
            '[sub_resource type="GDScript" id="GDScript_test"]\n'
            'script/source = "extends Node"\n\n'
            '[node name="Test" type="Node"]\nscript = SubResource("GDScript_test")\n'
        )
        execute("strict-embedded", [*editor, "--export-pack", PRESET, Path(temp) / "embedded.pck"],
                expected_failure="save the built-in script as an external .gd file")
        embedded.unlink()

        settings.write_text(regular.replace("export/full_bytecode=false", "export/full_bytecode=true") + "export/strict=true\n")
        execute("conflicting-modes", [*editor, "--export-pack", PRESET, Path(temp) / "conflict.pck"],
                expected_failure="Strict mode excludes full_bytecode")
        settings.write_text(regular + "export/strict=true\nexport/enabled=false\n")
        disabled = Path(temp) / "disabled.pck"
        execute("strict-no-export", [*editor, "--export-pack", PRESET, disabled],
                expected_failure="require godot_llvm/export/enabled")
        settings.write_text(regular + "export/enabled=false\n")
        execute("stock-export", [*editor, "--export-pack", PRESET, disabled])
        require(pack_scripts(disabled), "standard Godot export lost its scripts")


def every_engine_method(registry):
    """Name every method of the table, so one that cannot compile or link fails here and not in a game."""
    lines = (ROOT / "modules/godot_llvm/editor/engine_methods.gen.inc").read_text(encoding="utf-8").splitlines()
    # One file with all methods needs 2.7 GB in Clang and exhausted the memory of the CI runner in GCC.
    parts = 32
    for part in range(parts):
        registry.with_name(f"bindings_{part}.gen.cpp").write_text(engine_method_table(lines[part::parts], part), encoding="utf-8")
    with registry.open("a") as stream:
        # The linker skips objects that nothing refers to, and ignores missing symbols in unused code.
        for part in range(parts):
            stream.write(f"extern const void *const every_method_{part};\n")
        stream.write("__attribute__((used)) extern const void *const *const every_methods[] = { %s };\n" % ", ".join(f"&every_method_{part}" for part in range(parts)))


def engine_method_table(lines, part):
    source, symbols = ['#include "godot_llvm/runtime.h"'], []
    for line in lines:
        cls, qualified, guard, headers, *names = re.findall(r'"([^"]*)"', line)
        source += [f"#if {guard}", *(f'#include "{header}"' for header in headers.split()), "#endif"]
        for item in "".join(names).split():
            script, _, cpp = item.partition("=")
            symbol = f"every_{cls}_{script}"
            symbols.append(f"{{ {symbol}_ref::named, &{symbol}_ref::bound, &{symbol}_ref::native_static, &{symbol}_ref::get_named, &{symbol}_ref::set_named }},")
            source += [f"#if {guard}",
                       f"template <class C> static auto {symbol}_find(int) -> GodotLLVM::EngineCall<&C::{cpp or script}>;",
                       f"template <class C> static GodotLLVM::NoEngineCall {symbol}_find(...);",
                       f"using {symbol}_ref = decltype({symbol}_find<{qualified}>(0));",
                       f"#else\nusing {symbol}_ref = GodotLLVM::NoEngineCall;\n#endif"]
    return "\n".join([*source, "using None = GodotLLVM::NoEngineCall;",
                      "struct Every { bool named; decltype(&None::bound) bound; decltype(&None::native_static) statics; decltype(&None::get_named) get; decltype(&None::set_named) set; };",
                      "static constexpr Every every_method[] = {", *symbols, "};",
                      # Private and overloaded methods keep their MethodBind.
                      "static constexpr int named() { int n = 0; for (const Every &m : every_method) { n += m.named; } return n; }",
                      "static_assert(named() * 100 >= int(std::size(every_method)) * 93);",
                      f"extern const void *const every_method_{part};\nconst void *const every_method_{part} = every_method;", ""])


def check_engine_calls():
    """The wrappers must be invisible next to the MethodBind path and the VM."""
    with tempfile.TemporaryDirectory(dir=DEST) as temp:
        project = Path(temp) / "project"
        shutil.copytree(ROOT / "tests/engine_calls", project, ignore=shutil.ignore_patterns(".godot"))
        editor = [binary("editor"), "--headless", "--path", project]
        execute("import-engine", [*editor, "--import"])
        execute("engine-invalid", [*editor, "--export-pack", PRESET, Path(temp) / "invalid.pck"], GODOT_LLVM_ENGINE_CALLS="yes",
                expected_failure="GODOT_LLVM_ENGINE_CALLS must be on or off")
        folder = project / ".godot/godot-llvm" / SYSTEM / ARCH / "release"
        registry = folder / "bindings.gen.cpp"
        for mode in ("off", "on"):
            game = DEST / f"engine-{mode}"
            execute("export-" + game.name, [*editor, "--export-pack", PRESET, game.with_suffix(".pck")], GODOT_LLVM_ENGINE_CALLS=mode)
            require(("godot_llvm_engine_" in registry.read_text()) == (mode == "on"), registry)
            if mode == "on":
                every_engine_method(registry)
            build(*FLAGS, "target=template_release", f"godot_llvm_generated={folder}")
            shutil.copy2(binary("template_release"), game)

        def run(case, mode, vm=False):
            name = f"engine-{mode}-{case or 'pass'}" + ("-vm" if vm else "")
            log = DEST / f"{name}.log"
            with log.open("w") as stream:
                result = subprocess.run([DEST / f"engine-{mode}", "--headless", "--quit-after", "10", "--", case], stdout=stream,
                                        stderr=subprocess.STDOUT, timeout=60,
                                        env={**os.environ, "HOME": str(DEST / "home"), "GODOT_LLVM_DISABLE": str(int(vm))})
            require(result.returncode == 0, log)
            return [line for line in log.read_text().splitlines() if line.startswith("EDGE") or "ERROR:" in line]

        expected = run("", "off")
        require(expected[-1].startswith("EDGE owner") and not any("ERROR:" in line for line in expected), expected)
        for other in (run("", "on"), run("", "on", vm=True)):
            require(other == expected, "\n".join(["engine calls differ", *expected, "", *other]))
        for case in ("null", "late", "field", "write", "read", "slots", "text", "name", "missing"):
            old, new = run(case, "off"), run(case, "on")
            require(old == new and any("SCRIPT ERROR:" in line for line in new) and "EDGE unreachable" not in new,
                    "\n".join([case, *old, "", *new]))
        print("Engine calls match MethodBind and the VM")


def check_ios(profile):
    export(f"ios-{profile}", "iOS", profile == "debug")
    root = PROJECT / ".godot/godot-llvm/ios/arm64"
    for variant, platform_id, suffix in (("device", 2, ""), ("simulator", 7, "-simulator")):
        folder = root / variant / profile
        manifest = (folder / "godot_llvm.objects").read_text().splitlines()
        require(manifest[:7] == ["ios", "arm64", f"template_{profile}", f"arm64-apple-ios15.0{suffix}",
                                 "generic", "", "godot-llvm/17-full"], manifest)
        require(len(manifest) > 7, manifest)
        for name in manifest[7:]:
            data = (folder / name).read_bytes()
            # Both targets use the same Mach-O CPU type. LC_BUILD_VERSION
            # distinguishes an iPhone object from an Apple Silicon simulator.
            require(struct.unpack_from("<II", data) == (0xfeedfacf, 0x0100000c), name)
            offset = 32
            versions = []
            for _ in range(struct.unpack_from("<I", data, 16)[0]):
                command, size = struct.unpack_from("<II", data, offset)
                if command == 0x32:
                    versions.append(struct.unpack_from("<II", data, offset + 8))
                offset += size
            require(versions == [(platform_id, 15 << 16)], (name, versions))
    print(f"iOS {profile} device and simulator Mach-O objects verified")


def check_ios_options():
    with tempfile.TemporaryDirectory(dir=DEST) as temp:
        project = Path(temp) / "project"
        shutil.copytree(PROJECT, project, ignore=shutil.ignore_patterns(".godot"))
        preset = project / "export_presets.cfg"
        option = "godot_llvm/ios_simulator"
        preset.write_text(preset.read_text().replace(f"{option}=true", f"{option}=false"))
        require(preset_options(project, "iOS", "iOS", option) == {option: False}, "Wrong iOS template selection")
        command = [binary("editor"), "--headless", "--path", project, "--export-pack", "iOS", Path(temp) / "game.pck"]
        execute("ios-native", command, GODOT_LLVM_FEATURES="native", expected_failure="Use a portable CPU for iOS")
        execute("ios-device-only", command)
        root = project / ".godot/godot-llvm/ios/arm64"
        require((root / "device/release/godot_llvm.objects").is_file() and not (root / "simulator").exists(),
                "Device-only export should generate only the iOS device library inputs")
    print("iOS device-only export and CPU validation verified")


def check_web(threads, profile):
    mode = "threads" if threads else "nothreads"
    preset = "Web Threads" if threads else "Web"
    log = export(f"web-{mode}-{profile}", preset, profile == "debug")
    require("godot-llvm VM " not in log, log)
    folder = PROJECT / ".godot/godot-llvm/web/wasm32" / mode / profile
    manifest = (folder / "godot_llvm.objects").read_text().splitlines()
    features = "+atomics,+bulk-memory" if threads else "-atomics"
    require(manifest[:6] == ["web", "wasm32", f"template_{profile}", "wasm32-unknown-emscripten",
                             "generic", features], manifest)
    require(len(manifest[7:]) == 7, manifest)
    for name in manifest[7:]:
        data = (folder / name).read_bytes()
        require(data.startswith(b"\0asm\x01\0\0\0") and b"linking" in data, name)
        # Wasm target_features entries encode a prefix and a length-prefixed name.
        require((b"+\x07atomics" in data) == threads, name)
        require(not threads or b"+\x0bbulk-memory" in data, name)
    print(f"Web {mode} {profile} objects verified")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--engine-calls", action="store_true", help="Check only the C++ wrappers around engine methods")
    options = parser.parse_args()
    require((MAC and platform.machine() == "arm64") or (sys.platform == "linux" and platform.machine() == "x86_64"),
            "The example presets target Apple Silicon or Linux x86_64")
    prepare()
    (DEST / "home").mkdir(parents=True, exist_ok=True)
    if options.engine_calls:
        build(*FLAGS, "target=editor")
        check_engine_calls()
        return
    check_swiss()
    subprocess.run(["cargo", "test", "--offline", "--locked"], cwd=ROOT, check=True)
    build(*FLAGS, "target=editor")
    for profile in ("debug", "release"):
        check(profile)
    check_cpu_features()
    check_mismatch()
    check_strict()
    check_engine_calls()
    export("cross", "Android")
    for abi, machine in [("arm64", 183), ("x86_64", 62)]:
        folder = PROJECT / ".godot/godot-llvm/android" / abi / "release"
        manifest = (folder / "godot_llvm.objects").read_text().splitlines()
        require(manifest[3].endswith("android24"), manifest)
        data = (folder / manifest[7]).read_bytes()
        require(data[:4] == b"\x7fELF" and int.from_bytes(data[18:20], "little") == machine, abi)
    print("Android API 24 ELF objects verified for arm64-v8a and x86_64")
    for profile in ("debug", "release"):
        check_ios(profile)
    check_ios_options()
    for threads in (False, True):
        for profile in ("debug", "release"):
            check_web(threads, profile)


if __name__ == "__main__":
    main()
