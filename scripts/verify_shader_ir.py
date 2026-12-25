#!/usr/bin/env python3
"""Compare GPU results and SPIR-V from glslang and MLIR on the same device."""
import argparse
import hashlib
import os
from pathlib import Path
import re
import shutil
import struct
import subprocess
import sys
import tempfile

from build import ENGINE, OUT, ROOT

GLSLANG = 8
MLIR = 22
LOWERING = {"ssa_values", "ssa_merge", "scf_values", "select_values", "select_fused", "select_inputs", "ssa_medium", "ssa_choice", "large_input", "scalar_block", "specialized",
            "indexed_shadow", "atomic_ms", "scoped_atomic", "wide_int"}
FILTERS = {
    "taps_valid", "taps_direct", "taps_nested",
    "taps_guard", "taps_backedge", "taps_seed", "taps_coordinate",
    "taps_level", "taps_implicit", "taps_effect", "taps_write",
}


def instructions(data, version):
    words = struct.unpack(f"<{len(data) // 4}I", data)
    if len(words) < 5 or words[:2] != (0x07230203, version) or words[2] >> 16 != MLIR:
        raise RuntimeError("Unexpected SPIR-V header")
    pos = 5
    while pos < len(words):
        size, op = divmod(words[pos], 65536)
        if not size or pos + size > len(words):
            raise RuntimeError("Invalid SPIR-V instruction")
        yield op, words[pos + 1:pos + size]
        pos += size


def check_lowering(label, module, code, optimize, inline):
    ops = [op for op, _ in code]
    decorations = [args[1] for op, args in code if op == 71]
    slots = [args for op, args in code if op == 59 and args[2] == 7]
    if label == "ssa_choice":
        return not optimize or (169 in ops and 245 not in ops and 250 not in ops)
    if label == "select_values":
        # Only the guarded division and the wide product keep a branch.
        # Conjunctions become OpLogicalAnd instead of a select.
        branches = ops.count(250)
        return branches == 2 and ops.count(245) == 2 and 169 in ops and 167 in ops if optimize else branches > 2
    if label in ("select_fused", "select_inputs"):
        # A product inside a sum is free unless it is precise. Fields of an
        # input block can be read on either path, but array elements cannot.
        return ops.count(250) == (1 if optimize else 2)
    if label == "large_input":
        return not (optimize and inline) or (not slots and ops.count(61) == 1 and 80 not in ops)
    if label == "ssa_values":
        precise = {args[0] for op, args in code if op == 71 and args[1] == 42}
        products = {args[1] for op, args in code if op == 133}
        sums = {args[1] for op, args in code if op == 129 and products.intersection(args[2:])}
        # A local swap and an indirect rvalue index need no address, even at O0.
        return (not slots and "spirv.Variable" not in module and "spirv.VectorExtractDynamic" in module
                and "loc(" in module and bool(sums) and products | sums <= precise)
    if label in ("ssa_merge", "scf_values"):
        return not slots and "spirv.Variable" not in module and ops.count(245) >= 3
    if label == "ssa_medium":
        return module.count("relaxed_precision") >= 2
    if label == "scalar_block":
        return any(op == 72 and args[1:] == (1, 35, 12) for op, args in code)
    if label == "specialized":
        specs = {args[2]: args[0] for op, args in code if op == 71 and args[1] == 1}
        return (any(op == 28 and args[2] == specs.get(2) for op, args in code)
                and any(op == 331 and args[1] == 38 and args[2] == specs.get(5) for op, args in code))
    if label == "indexed_shadow":
        return 90 in ops and decorations.count(5300) >= 3
    if label == "atomic_ms":
        constants = {args[1]: args[2] for op, args in code if op == 43}
        return 234 in ops and any(op == 60 and constants.get(args[4]) == 1 for op, args in code)
    if label == "scoped_atomic":
        constants = {args[1]: args[2] for op, args in code if op == 43}
        expected = {224: (2, 2, 0x108), 225: (2, 0x42), 227: (2, 0x102), 228: (2, 0x104), 234: (1, 0x48)}
        start = {224: 0, 225: 0, 227: 3, 228: 1, 234: 3}
        for op, args in code:
            if op in expected:
                offset = start[op]
                operands = args[offset:offset + len(expected[op])]
                if tuple(constants.get(x) for x in operands) != expected.pop(op):
                    return False
        return not expected
    if label == "wide_int":
        return 134 in ops and 135 in ops
    return False


def check_trace(text, dump, log):
    stages = re.findall(r"^godot-llvm shader (\d+) (\w+) (\w+) (.*)$", text, re.M)
    plans = dict(re.findall(r"^godot-llvm passes (\d+) (.+)$", text, re.M))
    required = {"shader.matrix_mul", "shader.matrix_vector_mul", "shader.sample_texture",
                "shader.switch", "shader.shared", "shader.barrier", "shader.loop"}
    fixtures = {"material", "compute", "fragment", "channel", "biased_sample"}
    pending = LOWERING.copy()
    if not stages:
        raise RuntimeError(f"No MLIR stages in {log}")
    if "godot-llvm worker failed" in text:
        raise RuntimeError(f"SPIRV-Tools worker failed, see {log}")
    for index, kind, status, target in stages:
        if status != "direct" or target != "vulkan1.3":
            raise RuntimeError(f"Unexpected {kind} stage {index} {status} {target}, see {log}")
        ir = (dump / f"{index}.before.mlir").read_text()
        optimized = (dump / f"{index}.mlir").read_text()
        if not all('shader.environment = "vulkan1.3"' in body and 'shader.version = 67072' in body for body in (ir, optimized)):
            raise RuntimeError(f"Missing native target on stage {index}")
        plan = plans[index]
        optimize = plan.startswith(("O2 ", "O3 ")) and " binds=0 " not in plan
        backend = plan.split("backend=")[-1]
        if backend not in ("spirv", "spirv-ext"):
            raise RuntimeError(f"Unknown serializer in {plan}")
        code = list(instructions((dump / f"{index}.spv").read_bytes(), 0x10600))
        ops = [op for op, _ in code]
        module = (dump / f"{index}.spirv.mlir").read_text()
        if any(name in module for name in ("memref.", "scf.", "ub.poison", "arith.constant")):
            raise RuntimeError(f"Incomplete SPIR-V conversion in stage {index}")
        if optimize and 'name = "ssa_merge"' in ir:
            local = (dump / f"{index}.scf.mlir").read_text()
            ssa = (dump / f"{index}.ssa.mlir").read_text()
            if (ssa.count("spirv.AccessChain") >= local.count("spirv.AccessChain")
                    or ssa.count('spirv.Load "StorageBuffer"') != local.count('spirv.Load "StorageBuffer"')):
                raise RuntimeError(f"Expected shared addresses and independent storage reads in stage {index}")
        if 'name = "scf_values"' in ir:
            local = (dump / f"{index}.scf.mlir").read_text()
            ssa = (dump / f"{index}.ssa.mlir").read_text()
            # O2 evaluates both arms of the small branches in the loop.
            if ("memref<2xi32>" not in local or "memref.alloca" not in local or "scf.if" not in local or "memref." in ssa
                    or not all(op in ssa for op in ("scf.while", "scf.yield", "spirv.VectorInsertDynamic"))
                    or ("scf.if" in ssa) == optimize or ("spirv.Select" in ssa) != optimize):
                raise RuntimeError(f"Incorrect SROA or mem2reg in stage {index}")
            # Only the accumulator crosses iterations. The source counter is
            # overwritten by the SCF induction variable before every use.
            if optimize and (not re.search(r"scf\.for .*iter_args\([^,()]+\) -> \(i32\)", ssa)
                             or not 0 <= ssa.find("spirv.IMul") < ssa.find("scf.for")):
                raise RuntimeError(f"Expected one loop accumulator and a hoisted product in stage {index}")
        if "spirv.module Logical GLSL450 requires #spirv.vce<v1.6," not in module or "api=Vulkan" not in module:
            raise RuntimeError(f"Invalid SPIR-V dialect target for stage {index}")
        if "shader.vulkan_memory_model" in ir and (14, (0, 3)) not in code:
            raise RuntimeError(f"Lost Vulkan memory model in stage {index}, see {dump}")
        for label in LOWERING:
            if f'name = "{label}"' in ir:
                if not check_lowering(label, module, code, optimize, "inline=1" in plan):
                    raise RuntimeError(f"Incorrect lowering of {label} in stage {index}, see {dump}")
                pending.discard(label)
        for instruction, op in ((60, "ImageTexelPointer"), (96, "ImageGather")):
            if instruction in ops and "spirv." + op not in module:
                raise RuntimeError(f"Missing spirv.{op} in stage {index}")
        required.difference_update(op for op in list(required) if f'"{op}"' in ir)
        if 'name = "bias_tex"' in ir:
            fixtures.discard("biased_sample")
            # OpExtInst GLSL.std.450 Ceil supplies the Bias operand, including at O0.
            rounded = {args[1] for op, args in code if op == 12 and args[3] == 9}
            if not any(op == 87 and len(args) == 6 and args[4] == 1 and args[5] in rounded for op, args in code):
                raise RuntimeError(f"Missing rounded texture bias in stage {index}, see {dump}")
        if 'name = "graph_tex"' in ir:
            fixtures.discard("material")
            expected = 1 if optimize else 2
            if ir.count('"shader.sample_texture"') != 2 or optimized.count('"shader.sample_texture"') != expected or ops.count(87) != expected:
                raise RuntimeError(f"Incorrect texture sharing in stage {index}, see {dump}")
        if 'name = "alpha_tex"' in ir:
            fixtures.discard("channel")
            expected = 0 if optimize else 1
            if ir.count('"shader.sample_texture"') != 1 or optimized.count('"shader.sample_texture"') != expected or ops.count(87) != expected:
                raise RuntimeError(f"Incorrect constant channel folding in stage {index}, see {dump}")
        if 'name = "tiled_values"' in ir:
            fixtures.discard("compute")
            if ('tile_size = 4' in optimized) != optimize or 224 not in ops or 225 not in ops:
                raise RuntimeError(f"Wrong tile or missing barrier in stage {index}, see {dump}")
        if kind == "pixel" and all(f'm_{name}(' in ir for name in ("ramp", "tint", "wave")):
            fixtures.discard("fragment")
    fixtures.update(pending)
    if required or fixtures:
        raise RuntimeError(f"Missing MLIR coverage {required} {fixtures}, see {dump}")
    print(f"MLIR directly serialized and validated {len(stages)} stages for Vulkan 1.3.")


def run(editor, driver, enabled, dump, strict=False, *, options=None):
    log = dump / "run.log" if options else OUT / f"shader-ir-{'strict' if strict else enabled}.log"
    project = ROOT / "tests/shader_ir"
    if strict:
        project = shutil.copytree(project, dump / "project", ignore=shutil.ignore_patterns(".godot"))
        with (project / "project.godot").open("a") as settings:
            settings.write("\n[godot_llvm]\nexport/strict=true\n")
    cmd = [editor, "--path", project, "--script", "test.gd", "--minimized",
           "--audio-driver", "Dummy", "--rendering-driver", driver, "--quit-after", "60"]
    env = dict(os.environ, GODOT_LLVM_SHADER_IR="on" if enabled else "off", GODOT_LLVM_SHADER_TRACE="1",
               GODOT_LLVM_SHADER_DUMP=str(dump), GODOT_LLVM_TEST_ENGINE=str(ENGINE))
    if enabled and not strict and not options:
        # Exercise the default editor launch separately from explicit on/off.
        env.pop("GODOT_LLVM_SHADER_IR")
    if options:
        env.update(options)
    print(f"Running {log.relative_to(OUT)} with {'MLIR' if enabled else 'glslang'}, strict={strict}", flush=True)
    with log.open("w") as stream:
        # A cold editor launches SPIRV-Tools for hundreds of stages on the CI runner.
        result = subprocess.run(cmd, env=env, stdout=stream, stderr=subprocess.STDOUT, timeout=600)
    text = log.read_text()
    gpu = re.search(r"^GPU driver=(\S+) renderer=(\S+) device=(.+)$", text, re.M)
    if not gpu or gpu[1] != driver or gpu[2] != "forward_plus":
        raise RuntimeError(f"Expected Forward+ on {driver}, see {log}")
    print(gpu[0])
    hashes = dict(re.findall(r"^(Triangle|Rendered pixels|Filter pixels) ([a-f0-9]{64})$", text, re.M))
    if (result.returncode or "ERROR:" in text or len(hashes) != 3
            or not all(marker in text for marker in ("Compute values 4096", "SSA lanes 64", "SCF lanes 64", "Select lanes 64"))):
        raise RuntimeError(f"Shader test failed, see {log}")
    stages = {}
    pattern = r"^(\w+) generator=(\d+) arithmetic=(\d+) switches=(\d+)$"
    for name, generator, ops, switches in re.findall(pattern, text, re.M):
        stages[name] = (int(generator), int(ops), int(switches))
    features = ("integer_dots", "invocations", "subpass", "subpass_ms", "storage_only", "narrow_storage") if driver == "metal" else ()
    if driver == "vulkan":
        features = ("integer_dots", "invocations", "subpass", "subpass_ms", "signed_images")
    for label in (
        "runtime_ssa", "bool_layout", *LOWERING,
        "vertex", "fragment", "compute", "native_ops", "structures", "textures", "sampling", "combined",
        "queries", "biased_sample", "branches", "int16", "atomics", "volatile_atomics", "image_atomics", "mixed_images",
        "coherent_depth", "local_arrays", "nested_arrays", "shared_exits", "circular_filter", "row_major", "material_graph", "constant_channel", "tiled_compute", "null_init", "loop_controls", *features, *FILTERS,
    ):
        expected = MLIR if enabled else GLSLANG
        if label not in stages or stages[label][0] != expected:
            raise RuntimeError(f"Expected generator {expected} for {label}. Check GODOT_LLVM_SHADER_IR=on and {log}")
    markers = ["Null initializer values 8", "Loop control values 8"]
    if driver in ("metal", "vulkan"):
        markers += ["Integer dot values 144", "Invocation pixels 8192"]
    if driver == "metal":
        markers.append("Narrow storage bytes 256")
    if any(marker not in text for marker in markers):
        raise RuntimeError(f"Missing SPIR-V 1.6 results, see {log}")
    if env.get("GODOT_LLVM_TEST_SUBGROUPS") == "1":
        if stages.get("subgroups", (None,))[0] != (MLIR if enabled else GLSLANG) or "Subgroup values 64" not in text:
            raise RuntimeError(f"Missing native subgroup results, see {log}")
    if "Texture values " not in text or "pixels 00ff00ff0000ffff" not in text:
        raise RuntimeError(f"Missing texture or storage image result, see {log}")
    if "Branch values 32" not in text or "16-bit values 16" not in text:
        raise RuntimeError(f"Missing control flow or 16-bit results, see {log}")
    if not env.get("GODOT_LLVM_PROFILE_USE") and env.get("GODOT_LLVM_OPT_LEVEL", "") in {"", "2", "3", "O2", "O3"}:
        if not re.search(r"^LOD queries 1$", text, re.M):
            raise RuntimeError(f"Expected a single two-component OpImageQueryLod, see {log}")
        if not re.search(r"^Gather instructions [12]$", text, re.M):
            raise RuntimeError(f"Unexpected gather count after optional inlining, see {log}")
        if enabled and "Logical pair true" not in text:
            raise RuntimeError(f"Expected OpLogicalOr and OpLogicalAnd for pure comparisons, see {log}")
        if enabled and "Circular filter loop false" not in text:
            raise RuntimeError(f"Expected a fully unrolled circular filter, see {log}")
    if "Atomic buffer values [-4, 3, -256, 42, 12, 9, 42, 32]" not in text:
        raise RuntimeError(f"Missing shared and storage buffer atomics, see {log}")
    image = re.findall(r"^Atomic image (.+)$", text, re.M)
    if len(image) != 1 or image[0] not in (
        "values [16, 15, 0, 3, 1, 0, 15, 42]",
        "SPIR-V only (R32_UINT storage atomics unsupported)",
    ):
        raise RuntimeError(f"Missing or invalid atomic image results, see {log}")
    if "Native operation values 280" not in text:
        raise RuntimeError(f"Missing native operation results, see {log}")
    if "Uniform values " not in text:
        raise RuntimeError(f"Missing structure buffer readback, see {log}")
    if not stages["compute"][2]:
        raise RuntimeError(f"Missing OpSwitch in the compute shader, see {log}")
    if enabled:
        check_trace(text, dump, log)
    elif "godot-llvm shader " in text:
        raise RuntimeError(f"Disabled backend ran, see {log}")
    # Compare device and capability coverage across all compiler configurations.
    return {**hashes, "GPU": gpu[0], "Atomic image": image[0]}, stages["fragment"][1]


def check_math_modes(editor, driver, root):
    for index, mode in enumerate(("strict", "balanced", "fast")):
        project = shutil.copytree(ROOT / "tests/shader_ir", root / f"math-{mode}",
                                  ignore=shutil.ignore_patterns(".godot"))
        with (project / "project.godot").open("a") as settings:
            settings.write("\n[godot_llvm]\nexport/strict=true\n")
        env = dict(os.environ, GODOT_LLVM_SHADER_IR="on", GODOT_LLVM_SHADER_TRACE="1",
                   GODOT_LLVM_OPT_LEVEL="2", GODOT_LLVM_LTO="0", GODOT_LLVM_PROFILE_GENERATE="0",
                   GODOT_LLVM_PROFILE_USE="", GODOT_LLVM_FAST_MATH=mode, GODOT_LLVM_SHADER_DUMP="")
        log = project / "run.log"
        with log.open("wb") as stream:
            subprocess.run([editor, "--path", project, "--script", "math_modes.gd", "--minimized",
                            "--audio-driver", "Dummy", "--rendering-driver", driver, "--quit-after", "60"],
                           env=env, stdout=stream, stderr=subprocess.STDOUT, check=True, timeout=600)
        text = log.read_text()
        if ("ERROR:" in text or " rejected " in text or " fallback " in text
                or not re.search(rf"math={index} small=3 promoted=2 ", text)):
            raise RuntimeError(f"Failed math mode or call promotion check, see {log}")
        code = list(instructions((project / "math_modes.spv").read_bytes(), 0x10600))
        precise = {a[0] for op, a in code if op == 71 and a[1] == 42}
        arithmetic = {a[1] for op, a in code if op in (129, 133)}
        fused = [a for op, a in code if op == 12 and a[3] == 50]
        if (len(precise & arithmetic) < 2 or (arithmetic <= precise) != (mode == "strict")
                or len(fused) != int(mode == "fast") or any(op == 17 and a[0] == 9 for op, a in code)):
            raise RuntimeError(f"Unexpected contraction or Float16 requirement, see {log}")
        half = list(instructions((project / "math_half.spv").read_bytes(), 0x10600))
        types = {a[0] for op, a in half if op == 22 and a[1] == 16}
        half_ops = [op for op, a in half if op in (129, 133) and a[0] in types]
        if len(half_ops) != (3 if mode == "fast" else 1):
            raise RuntimeError(f"Unexpected half arithmetic {half_ops}, see {log}")
        data = (project / "matrix_lifetime.spv").read_bytes()
        matrix = list(instructions(data, 0x10600))
        types = {a[0] for op, a in matrix if op == 24}  # OpTypeMatrix
        locals_ = {a[1] for op, a in matrix if op == 59 and a[2] == 7}
        loads = [i for i, (op, a) in enumerate(matrix)
                 if op == 61 and a[0] in types and a[2] not in locals_]
        branch = next((i for i, (op, _) in enumerate(matrix) if op == 250), -1)
        if len(loads) != 2 or not loads[0] < branch < loads[1]:
            raise RuntimeError(f"Matrix load shared across a branch, see {log}")
        if any(op == 82 and a[0] in types for op, a in matrix):
            raise RuntimeError(f"Partial update copied an entire matrix, see {log}")
        # This fixture has no forward declarations. After ID compaction the
        # header bound is exactly one plus the number of result-producing ops.
        no_result = {5, 6, 14, 15, 16, 17, 56, 62, 71, 72, 247, 249, 250, 253}
        if struct.unpack_from("<I", data, 12)[0] != 1 + sum(op not in no_result for op, _ in matrix):
            raise RuntimeError(f"SPIR-V IDs are not compact, see {log}")
        lanes = list(instructions((project / "live_lanes.spv").read_bytes(), 0x10600))
        extracts = {a[1] for op, a in lanes if op == 81}
        vectors = [a[2:4] for op, a in lanes if op == 80]
        if len(extracts) != 2 or len(vectors) != 2 or any(set(pair) != extracts for pair in vectors):
            raise RuntimeError(f"Expected both branches to reuse extracted lanes, see {log}")
        uniform = list(instructions((project / "uniform_lifetime.spv").read_bytes(), 0x10600))
        floats = {a[0] for op, a in uniform if op == 22}
        wide = {a[0] for op, a in uniform if op == 23 and a[1] in floats and a[2] == 4}
        scalar_loads = [a for op, a in uniform if op == 61 and a[0] in floats]
        vector_loads = [i for i, (op, a) in enumerate(uniform) if op == 61 and a[0] in wide]
        if (len(scalar_loads) != 1 or len(vector_loads) != 2
                or not any(op == 62 for op, _ in uniform[vector_loads[0]:vector_loads[1]])):
            raise RuntimeError(f"Expected adjacent scalar reuse and separate vec4 loads, see {log}")
        image = list(instructions((project / "image_lifetime.spv").read_bytes(), 0x10600))
        reads = {a[1] for op, a in image if op == 98}  # OpImageRead
        if (len(reads) != 1 or not any(op == 79 and a[2] in reads and a[4:] == (0, 1) for op, a in image)
                or any(op == 81 and a[2] in reads for op, a in image)):
            raise RuntimeError(f"Expected the RG shuffle to release the wide image result, see {log}")
    print("Math modes preserved precise arithmetic and matched GPU results. FP16 remained feature-gated.")


def check_optimizations(editor, driver, root, reference):
    profile = root / "training.prof"
    for level in range(4):
        dump = root / f"O{level}"
        dump.mkdir()
        options = dict(GODOT_LLVM_OPT_LEVEL=str(level), GODOT_LLVM_LTO=("off", "thin", "off", "full")[level],
                       GODOT_LLVM_PROFILE_GENERATE=str(int(level == 2)), GODOT_LLVM_PROFILE_OUT=str(profile),
                       GODOT_LLVM_PROFILE_USE=str(profile) if level == 3 else "")
        results, _ = run(editor, driver, 1, dump, True, options=options)
        if results != reference:
            raise RuntimeError(f"O{level} changed GPU results, see {dump}")
        trace = (dump / "run.log").read_text()
        lto = int(options["GODOT_LLVM_LTO"] != "off")
        if not re.search(rf"^godot-llvm passes \d+ O{level} lto={lto} ", trace, re.M):
            raise RuntimeError(f"Missing O{level} lto={lto} trace, see {dump}")
        if level == 2:
            rows = Path(f"{profile}.shaders").read_text().splitlines()
            if rows[0] != "godot-llvm/shader-binds/1" or not any(int(row.split()[1]) for row in rows[1:]):
                raise RuntimeError(f"No pipeline bindings recorded, see {dump}")
            if sys.platform == "darwin" and any(editor.parent.glob("godot-llvm-shader.*")) and os.environ.get("GODOT_LLVM_SHADER_WORKER") != "0":
                if "godot-llvm worker ready" not in trace:
                    raise RuntimeError(f"Cannot compare worker and CLI output without a worker startup, see {dump}")
                # Stage numbers depend on thread scheduling. Compare the multiset
                # of binaries, including scopes that pixel readback cannot check.
                cli = root / "O2-cli"
                cli.mkdir()
                cli_options = dict(options, GODOT_LLVM_SHADER_WORKER="0", GODOT_LLVM_PROFILE_GENERATE="0")
                cli_results, _ = run(editor, driver, 1, cli, True, options=cli_options)

                def binaries(directory):
                    return sorted(hashlib.sha256(path.read_bytes()).digest() for path in directory.glob("*.spv"))

                if cli_results != results or binaries(cli) != binaries(dump):
                    raise RuntimeError(f"Worker and command-line shader results differ, see {dump} and {cli}")
                print("O2 SPIR-V and GPU results match the command-line tools.")
        if level == 3 and not re.search(r"O3 lto=1 binds=[1-9]\d* .*inline=1", trace):
            raise RuntimeError(f"No shader consumed the training profile with LTO, see {dump}")
        if level == 3 and re.search(r"binds=0 .*inline=1", trace):
            raise RuntimeError(f"Unused stage received optional inlining, see {dump}")
    dump = root / "O3-no-lto"
    dump.mkdir()
    options = dict(GODOT_LLVM_OPT_LEVEL="3", GODOT_LLVM_LTO="0", GODOT_LLVM_PROFILE_GENERATE="0", GODOT_LLVM_PROFILE_USE="")
    results, _ = run(editor, driver, 1, dump, True, options=options)
    if results != reference:
        raise RuntimeError(f"O3 without LTO changed GPU results, see {dump}")
    if not re.search(r"^godot-llvm passes \d+ O3 lto=0 binds=-1 .*share=[1-9]", (dump / "run.log").read_text(), re.M):
        raise RuntimeError(f"No graph optimization without LTO or a profile, see {dump}")
    print("O0 through O3 match reference pixels. Material graph sharing, LTO and shader PGO passed.")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("editor", type=Path)
    parser.add_argument("--driver", default="metal" if sys.platform == "darwin" else "vulkan")
    parser.add_argument("--strict", action="store_true", help="Also test project strict mode with no glslang fallback")
    parser.add_argument("--optimizations", action="store_true", help="Check all four levels, LTO and shader PGO")
    parser.add_argument("--subgroups", action="store_true", help="Exercise subgroup vote, ballot, shuffle, quad and arithmetic on supported GPUs")
    args = parser.parse_args()
    if args.subgroups:
        os.environ["GODOT_LLVM_TEST_SUBGROUPS"] = "1"
    OUT.mkdir(exist_ok=True)
    dump = Path(tempfile.mkdtemp(prefix="shader-ir-", dir=OUT)).resolve()
    print(f"Shader dumps in {dump}")
    reference, before = run(args.editor.resolve(), args.driver, 0, dump)
    optimized, after = run(args.editor.resolve(), args.driver, 1, dump)
    if args.strict:
        strict_dump = dump / "strict"
        strict_dump.mkdir()
        if run(args.editor.resolve(), args.driver, 1, strict_dump, True) != (optimized, after):
            raise RuntimeError("Strict mode changed supported shaders")
    if reference != optimized:
        raise RuntimeError(f"GPU results differ. Reference {reference}, MLIR {optimized}")
    if os.environ.get("GODOT_LLVM_OPT_LEVEL") not in {"0", "O0", "1", "O1"} and after >= before:
        raise RuntimeError(f"Expected fewer fragment arithmetic instructions, got {before} -> {after}")
    if args.optimizations:
        check_optimizations(args.editor.resolve(), args.driver, dump, reference)
        check_math_modes(args.editor.resolve(), args.driver, dump)
    print(f"Identical triangle and viewport pixels. Fragment arithmetic {before} -> {after}.")
    print("Both switch shaders contain OpSwitch and match 4096 CPU results.")
    print("Both paths match CPU results for DirectionalLightData and std140 to std430 structure copies.")
    print("Both paths match expected combined samplers, texture arrays, storage images and buffer atomics.")
    print("Atomic image", reference["Atomic image"])
