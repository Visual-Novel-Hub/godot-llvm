#!/usr/bin/env python3
"""Exercise whole-project optimization and both feedback passes on a real template."""
import os
from pathlib import Path
import re
import shutil
import subprocess

from verify import ARCH, DEST, FLAGS, PRESET, PROJECT, SYSTEM, binary, build, check_direct, check_samples, execute, prepare, require


def check_arm64(folder, obj):
    prefix = os.environ.get("LLVM_SYS_231_PREFIX")
    tool = Path(prefix) / "bin/llvm-objdump" if prefix else "llvm-objdump"
    asm = subprocess.check_output([tool, "-dr", "--no-show-raw-insn", obj], text=True)
    registry = (folder / "bindings.gen.cpp").read_text()

    def body(method):
        symbol = re.search(rf"::{method}:\d+.*?&Adapter<(godot_llvm_fn_\w+),", registry)
        require(symbol, f"missing typed adapter for {method}")
        return asm.split(f"<_{symbol[1]}>:", 1)[1].split("\n\n", 1)[0]

    def frame_body(method):
        symbol = re.search(rf"::{method}:\d+.*?&invoke_frame<(godot_llvm_fn_\w+)>", registry)
        require(symbol, f"missing frame adapter for {method}")
        return asm.split(f"<_{symbol[1]}>:", 1)[1].split("\n\n", 1)[0]

    for method in ("frozen_read", "frozen_contains", "frozen_index"):
        require("cmeq.16b" in frame_body(method), method)
    # Equal counts for int, float and Vector2. The two scalar callers can
    # directly use specialized bodies. Callable still has the dynamic path.
    square = frame_body("inferred_square")
    require(re.search(r"\bmul\s+x", square) and re.search(r"\bfmul\s+d", square), square)
    require("_godot_llvm_rt_binary" in square, square)
    pairs = frame_body("inferred_pairs")
    require("_godot_llvm_rt_pair" not in pairs and "_godot_llvm_rt_binary" in pairs, pairs)
    require("_godot_llvm_rt_dict_payload" in asm, "missing typed dictionary read")
    for method in ("tail_sum", "tail_instance", "dfs_tail", "bfs_tail", "sum_to", "countdown", "factorial"):
        loop = body(method)
        require("godot_llvm_rt_" not in loop and not re.search(r"\b(bl|blr)\s", loop), loop)
    folded = body("folded_chain")
    require(re.search(r"\bmov\s+w0, #(?:0x)?7\b", folded) and not re.search(r"\b(bl|blr|b)\s", folded), folded)
    linked = body("linked_math")
    # Both leaf calls inline. GDScript doubles keep separate rounding, and
    # LLVM can lower multiplication by 2.0 to an addition.
    require("fadd" in linked and not re.search(r"\b(bl|blr|b|fmadd)\s", linked), linked)
    for method in ("typed_sum", "typed_energy"):
        typed = body(method)
        require("_godot_llvm_array_data" in typed and "_godot_llvm_rt_iterate" not in typed, typed)
    packed = body("packed_energy")
    require(packed.count("_godot_llvm_packed_data") == 1 and "_godot_llvm_rt_" not in packed, packed)


def main():
    prepare()
    (DEST / "home").mkdir(parents=True, exist_ok=True)
    build(*FLAGS, "target=editor")
    folder = PROJECT / ".godot/godot-llvm" / SYSTEM / ARCH / "release"
    profile = DEST / "training.prof"
    profile.unlink(missing_ok=True)
    for training, mode in [(True, "train"), (False, "optimized")]:
        game = DEST / mode
        log = execute("export-" + mode, [binary("editor"), "--headless", "--path", PROJECT,
                                        "--export-pack", PRESET, game.with_suffix(".pck")],
                      GODOT_LLVM_LTO="on" if training else "full", GODOT_LLVM_PROFILE_GENERATE=str(int(training)),
                      GODOT_LLVM_PROFILE_USE="" if training else str(profile))
        require("godot-llvm VM " not in log and "in 1 objects" in log, log[-1200:])
        files = (folder / "godot_llvm.objects").read_text().splitlines()[7:]
        require(len(files) == 1, files)
        data = (folder / files[0]).read_bytes()
        for symbol in (b"godot_llvm_profile_branch", b"godot_llvm_rt_profile_tags"):
            require((symbol in data) == training, str(symbol))
        require(b"godot_llvm_rt_line" not in data and b"godot_llvm_inline_" not in data, "unmerged frame operations")
        if not training and (SYSTEM, ARCH) == ("macos", "arm64"):
            check_arm64(folder, folder / files[0])
        build(*FLAGS, "target=template_release", f"godot_llvm_generated={folder}")
        shutil.copy2(binary("template_release"), game)
        log = execute(mode, [game, "--headless", "--quit-after", "10"], GODOT_LLVM_DISABLE="0",
                      GODOT_LLVM_TRACE="0", GODOT_LLVM_PROFILE_OUT=str(profile) if training else "")
        require("GODOT_LLVM_PASS 343 11 4" in log and "fingerprint mismatch" not in log, log[-1200:])
        vm = execute(mode + "-vm", [game, "--headless", "--quit-after", "10"], GODOT_LLVM_DISABLE="1", GODOT_LLVM_TRACE="0")
        check_samples(vm, log)
        if not training:
            check_direct(game)
        rows = profile.read_text().splitlines()
        require(files[0].startswith(rows[0][:24]) and len(rows[0]) == 64, "profile fingerprint mismatch")
        sites = {int(row.split()[0]) >> 31 for row in rows[1:]}
        require(sites == {0, 1}, "missing Variant or branch counters")
        print(f"{mode} passed with one LTO object and {len(rows) - 1} profile counters", flush=True)


if __name__ == "__main__":
    main()
