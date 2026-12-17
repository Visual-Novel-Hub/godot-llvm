#!/usr/bin/env python3
"""Compare GPU results and SPIR-V from glslang and LLVM on the same device."""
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
LLVM = 43
MATCHED_FILTERS = {"taps_valid", "taps_direct", "taps_nested"}
FILTERS = MATCHED_FILTERS | {
    "taps_guard", "taps_backedge", "taps_seed", "taps_coordinate",
    "taps_level", "taps_implicit", "taps_effect", "taps_write",
}


def explicit_samples_by_block(binary):
    data = binary.read_bytes()
    words = struct.unpack(f"<{len(data) // 4}I", data)
    counts = []
    pos = 5
    while pos < len(words):
        size, op = divmod(words[pos], 65536)
        if not size or pos + size > len(words):
            raise RuntimeError(f"Invalid SPIR-V instruction in {binary}")
        if op == 248:  # OpLabel
            counts.append(0)
        elif op == 88:  # OpImageSampleExplicitLod
            counts[-1] += 1
        pos += size
    return [count for count in counts if count]


def check_trace(text, dump, log, strict, driver):
    triple, version = {
        "metal": ("spirv1.6-unknown-vulkan1.3", 0x10600),
        "d3d12": ("spirv1.5-unknown-vulkan1.2", 0x10500),
    }.get(driver, ("spirv1.5-unknown-vulkan1.2", 0x10300))
    target = f'target triple = "{triple}"'
    stages = re.findall(r"^godot-llvm shader (\d+) (\w+) (direct|fallback|rejected) *(.*)$", text, re.M)
    direct = 0
    fragments = 0
    structured = 0
    retries = 0
    switch_checked = False
    shared_exit_checked = False
    filters = set()
    plans = dict(re.findall(r"^godot-llvm passes (\d+) (.+)$", text, re.M))
    for index, kind, status, detail in stages:
        if status != "direct":
            continue
        direct += 1
        structured += detail == "structured"
        retries += detail == "retry"
        ir = (dump / f"{index}.before.ll").read_text()
        optimized = (dump / f"{index}.ll").read_text()
        if re.search(r"\b(?:br i1 |switch i\d+ |select i1 )(?:undef|poison)\b", optimized):
            raise RuntimeError(f"Undefined control-flow condition in stage {index}, see {dump}")
        binary = dump / f"{index}.spv"
        if target not in ir or target not in optimized or not binary.is_file():
            raise RuntimeError(f"Missing {triple} target or binary for stage {index}, see {dump}")
        with binary.open("rb") as stream:
            header = stream.read(20)
        if len(header) != 20 or int.from_bytes(header[10:12], "little") != LLVM:
            raise RuntimeError(f"Unexpected SPIR-V generator in {binary}")
        if int.from_bytes(header[4:8], "little") != version:
            raise RuntimeError(f"Wrong SPIR-V version for {triple} in {binary}")
        if version >= 0x10600 and "@shader.discard" in ir:
            raise RuntimeError(f"Unexpected discard helper in SPIR-V 1.6 stage {index}, see {dump}")
        case = re.search(r'@"(taps_\w+)\(', ir)
        if case:
            name = case[1]
            filters.add(name)
            plan = plans[index]
            expected = name in MATCHED_FILTERS and plan.startswith("O3 ") and " binds=0 " not in plan
            if ("cached samples" in plan) != expected:
                raise RuntimeError(f"Unexpected filter optimization for {name} in stage {index}, see {log}")
            if expected:
                filter_passes = plan.partition("[filter ")[2]
                if "loop-rotate" not in filter_passes or ("instcombine" in filter_passes) != (name != "taps_nested"):
                    raise RuntimeError(f"Unexpected InstCombine choice for {name} in stage {index}, see {log}")
                if explicit_samples_by_block(binary) != [2, 2]:
                    raise RuntimeError(f"Expected two independent reads per block in stage {index}, see {dump}")
        if kind == "pixel" and '@"shared_exit_curve(' in ir:
            if detail == "retry":
                raise RuntimeError(f"Nested selection required a second compilation in stage {index}, see {log}")
            shared_exit_checked = True
        if kind == "pixel" and all(f"m_{name}(" in ir for name in ("ramp", "tint", "wave")):
            fragments += 1
        if kind == "compute" and '@"change(' in ir and "switch i32" in ir:
            if detail != "structured":
                raise RuntimeError(f"Expected structured control flow on the first attempt for stage {index}, see {log}")
            switch_checked = True
    if filters != FILTERS:
        raise RuntimeError(f"Missing filter shaders {FILTERS - filters}, see {log}")
    if not switch_checked:
        raise RuntimeError(f"No multi-return compute switch reached the LLVM target, see {log}")
    if not shared_exit_checked:
        raise RuntimeError(f"Missing nested selection test, see {log}")
    if not fragments:
        raise RuntimeError(f"No math.gdshader fragment reached the LLVM target, see {log}")
    if strict:
        failures = [(kind, status, detail) for _, kind, status, detail in stages if status != "direct"]
        if failures != [("pixel", "rejected", "block layout Data")] or "Strict rejection godot-llvm strict:" not in text:
            raise RuntimeError(f"Expected only the deliberate strict rejection, got {failures}, see {log}")
    if re.search(r"fallback ((llc|spirv-val|spirv-opt) failed|descriptor set mismatch|SPIR-V )", text):
        raise RuntimeError(f"Shader backend, validator or descriptor failure, see {log}")
    print(f"LLVM compiled {direct}/{len(stages)} stages for {triple} including {fragments} math.gdshader fragments.")
    print(f"Structured pipeline succeeded on the first attempt for {structured} stages. LLVM retries succeeded for {retries}.")


def run(editor, driver, enabled, dump, strict=False, *, options=None):
    log = dump / "run.log" if options else OUT / f"shader-ir-{'strict' if strict else enabled}.log"
    project = ROOT / "tests/shader_ir"
    if strict:
        project = shutil.copytree(project, dump / "project", ignore=shutil.ignore_patterns(".godot"))
        with (project / "project.godot").open("a") as settings:
            settings.write("\n[godot_llvm]\nexport/strict=true\n")
    cmd = [editor, "--path", project, "--script", "test.gd", "--minimized",
           "--audio-driver", "Dummy", "--rendering-driver", driver, "--quit-after", "60"]
    env = dict(os.environ, GODOT_LLVM_SHADER_IR=str(enabled), GODOT_LLVM_SHADER_TRACE="1",
               GODOT_LLVM_SHADER_DUMP=str(dump), GODOT_LLVM_TEST_ENGINE=str(ENGINE))
    if options:
        env.update(options)
    print(f"Running {log.relative_to(OUT)} with {'LLVM' if enabled else 'glslang'}, strict={strict}", flush=True)
    with log.open("w") as stream:
        # A cold editor launches llc and SPIRV-Tools for hundreds of stages on the CI runner.
        result = subprocess.run(cmd, env=env, stdout=stream, stderr=subprocess.STDOUT, timeout=600)
    text = log.read_text()
    gpu = re.search(r"^GPU driver=(\S+) renderer=(\S+) device=(.+)$", text, re.M)
    if not gpu or gpu[1] != driver or gpu[2] != "forward_plus":
        raise RuntimeError(f"Expected Forward+ on {driver}, see {log}")
    print(gpu[0])
    hashes = dict(re.findall(r"^(Triangle|Rendered pixels|Filter pixels) ([a-f0-9]{64})$", text, re.M))
    if result.returncode or "ERROR:" in text or len(hashes) != 3 or "Compute values 4096" not in text:
        raise RuntimeError(f"Shader test failed, see {log}")
    stages = {}
    pattern = r"^(\w+) generator=(\d+) arithmetic=(\d+) switches=(\d+)$"
    for name, generator, ops, switches in re.findall(pattern, text, re.M):
        stages[name] = (int(generator), int(ops), int(switches))
    features = ("integer_dots", "invocations", "subpass", "subpass_ms", "storage_only", "narrow_storage") if driver == "metal" else ()
    if driver == "vulkan":
        features = ("subpass", "subpass_ms", "signed_images")
    for label in (
        "vertex", "fragment", "compute", "native_ops", "structures", "textures", "sampling", "combined",
        "queries", "branches", "int16", "atomics", "volatile_atomics", "image_atomics", "mixed_images",
        "coherent_depth", "local_arrays", "nested_arrays", "shared_exits", "circular_filter", "fallback", *features, *FILTERS,
    ):
        if strict and label == "fallback":
            continue
        expected = LLVM if enabled and label != "fallback" else GLSLANG
        if label not in stages or stages[label][0] != expected:
            raise RuntimeError(f"Expected generator {expected} for {label}. Check GODOT_LLVM_SHADER_IR=1 and {log}")
    if driver == "metal" and any(marker not in text for marker in (
        "Integer dot values 144", "Invocation pixels 8192", "Narrow storage bytes 256",
    )):
        raise RuntimeError(f"Missing SPIR-V 1.6 results, see {log}")
    if env.get("GODOT_LLVM_TEST_SUBGROUPS") == "1":
        if stages.get("subgroups", (None,))[0] != (LLVM if enabled else GLSLANG) or "Subgroup values 64" not in text:
            raise RuntimeError(f"Missing native subgroup results, see {log}")
    if "Texture values " not in text or "pixels 00ff00ff0000ffff" not in text:
        raise RuntimeError(f"Missing texture or storage image result, see {log}")
    if "Branch values 32" not in text or "16-bit values 16" not in text:
        raise RuntimeError(f"Missing control flow or 16-bit results, see {log}")
    if not env.get("GODOT_LLVM_PROFILE_USE") and env.get("GODOT_LLVM_OPT_LEVEL", "") in {"", "2", "3", "O2", "O3"}:
        if not re.search(r"^LOD queries 1$", text, re.M):
            raise RuntimeError(f"Expected a single two-component OpImageQueryLod, see {log}")
        if not re.search(r"^Gather instructions 1$", text, re.M):
            raise RuntimeError(f"Expected one OpImageGather in a shared filter, see {log}")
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
        check_trace(text, dump, log, strict, driver)
    elif "godot-llvm shader " in text:
        raise RuntimeError(f"Disabled backend ran, see {log}")
    # Compare device and capability coverage across all compiler configurations.
    return {**hashes, "GPU": gpu[0], "Atomic image": image[0]}, stages["fragment"][1]


def check_optimizations(editor, driver, root, reference):
    profile = root / "training.prof"
    for level in range(4):
        dump = root / f"O{level}"
        dump.mkdir()
        options = dict(GODOT_LLVM_OPT_LEVEL=str(level), GODOT_LLVM_LTO=str(int(level == 3)),
                       GODOT_LLVM_PROFILE_GENERATE=str(int(level == 2)), GODOT_LLVM_PROFILE_OUT=str(profile),
                       GODOT_LLVM_PROFILE_USE=str(profile) if level == 3 else "")
        results, _ = run(editor, driver, 1, dump, True, options=options)
        if results != reference:
            raise RuntimeError(f"O{level} changed GPU results, see {dump}")
        trace = (dump / "run.log").read_text()
        if not re.search(rf"^godot-llvm passes \d+ O{level} ", trace, re.M):
            raise RuntimeError(f"Missing O{level} trace, see {dump}")
        if level == 2:
            rows = Path(f"{profile}.shaders").read_text().splitlines()
            if rows[0] != "godot-llvm/shader-binds/1" or not any(int(row.split()[1]) for row in rows[1:]):
                raise RuntimeError(f"No pipeline bindings recorded, see {dump}")
            if sys.platform == "darwin" and os.environ.get("GODOT_LLVM_SHADER_WORKER") != "0":
                if "godot-llvm worker ready" not in trace or "godot-llvm worker failed" in trace:
                    raise RuntimeError(f"Cannot compare worker and CLI output after a worker failure or no startup, see {dump}")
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
        if level == 3 and not re.search(r"O3 lto=1 binds=[1-9]\d* .*ipsccp,cgscc\(inline\)", trace):
            raise RuntimeError(f"No shader consumed the training profile with LTO, see {dump}")
        if level == 3 and re.search(r"binds=0 .*cgscc\(inline\)", trace):
            raise RuntimeError(f"Unused stage received optional inlining, see {dump}")
    dump = root / "O3-no-lto"
    dump.mkdir()
    options = dict(GODOT_LLVM_OPT_LEVEL="3", GODOT_LLVM_LTO="0", GODOT_LLVM_PROFILE_GENERATE="0", GODOT_LLVM_PROFILE_USE="")
    results, _ = run(editor, driver, 1, dump, True, options=options)
    if results != reference:
        raise RuntimeError(f"O3 without LTO changed GPU results, see {dump}")
    if not re.search(r"^godot-llvm passes \d+ O3 lto=0 binds=-1 .*cached samples", (dump / "run.log").read_text(), re.M):
        raise RuntimeError(f"No filter optimization without LTO or a profile, see {dump}")
    print("O0 through O3 match reference pixels. Cached filter taps, LTO and shader PGO passed.")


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
        raise RuntimeError(f"GPU results differ. Reference {reference}, LLVM {optimized}")
    if os.environ.get("GODOT_LLVM_OPT_LEVEL") not in {"0", "O0", "1", "O1"} and after >= before:
        raise RuntimeError(f"Expected fewer fragment arithmetic instructions, got {before} -> {after}")
    if args.optimizations:
        check_optimizations(args.editor.resolve(), args.driver, dump, reference)
    print(f"Identical triangle and viewport pixels. Fragment arithmetic {before} -> {after}.")
    print("Both switch shaders contain OpSwitch and match 4096 CPU results.")
    print("Both paths match CPU results for DirectionalLightData and std140 to std430 structure copies.")
    print("Both paths match expected combined samplers, texture arrays, storage images and buffer atomics.")
    print("Atomic image", reference["Atomic image"])
