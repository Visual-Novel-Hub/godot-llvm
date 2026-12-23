"""Build two templates, with and without engine wrappers, and interleave them with the VM."""
import argparse
import csv
from itertools import permutations
import os
from pathlib import Path
import random
import shutil
from statistics import median
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[2]
PROJECT = Path(__file__).resolve().parent / "project"
sys.path.insert(0, str(ROOT / "scripts"))
METRICS = ("read_vector", "read_integer", "read_flag", "write_vector", "turn", "shift", "steer", "read_property",
           "write_property", "name_argument", "object_argument", "object_result",
           "name_property", "object_property", "text_property", "static_method", "untyped", "untyped_script", "engine_callback", "control")
CALLS = 200_000


def build_templates(folder):
    import verify
    from build import build, prepare

    prepare()
    folder.mkdir(parents=True, exist_ok=True)
    build(*verify.FLAGS, "target=editor")
    editor = [verify.binary("editor"), "--headless", "--path", PROJECT]
    subprocess.run([*editor, "--import"], check=True)
    generated = PROJECT / ".godot/godot-llvm" / verify.SYSTEM / verify.ARCH / "release"
    flags = [f for f in verify.FLAGS if not f.startswith("optimize=")]
    for mode, setting in (("old", "off"), ("new", "on")):
        game = folder / mode
        subprocess.run([*editor, "--export-pack", verify.PRESET, game.with_suffix(".pck")],
                       env={**os.environ, "GODOT_LLVM_ENGINE_CALLS": setting}, check=True)
        shutil.copy2(generated / "bindings.gen.cpp", folder / f"{mode}.gen.cpp")
        build(*flags, "optimize=speed", "extra_suffix=bench", "disable_path_overrides=no", "target=template_release", f"godot_llvm_generated={generated}")
        binary = verify.binary("template_release")
        shutil.copy2(binary.with_name(binary.name + ".bench"), game)


def collect(folder, csv_path):
    result = None
    with tempfile.TemporaryDirectory() as home, csv_path.open("w", newline="") as stream:
        writer = csv.writer(stream, lineterminator="\n")
        writer.writerow(["block", "mode", "trial", *(m + "_us" for m in METRICS)])
        for block, order in enumerate(permutations(("old", "new", "vm"))):
            for mode in order:
                env = dict(os.environ, HOME=home, GODOT_LLVM_TRACE="0", GODOT_LLVM_DISABLE=str(int(mode == "vm")))
                run = subprocess.run([folder / ("old" if mode == "old" else "new"), "--headless"],
                                     env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                                     text=True, timeout=120, check=True)
                lines = [s for s in run.stdout.splitlines() if s.startswith("CALLS ")]
                if len(lines) != 7 or "ERROR:" in run.stdout or "fingerprint mismatch" in run.stdout:
                    raise RuntimeError(run.stdout[-1200:])
                for trial, line in enumerate(lines):
                    _, *times, value = line.split(maxsplit=len(METRICS) + 1)
                    result = result or value
                    if value != result:
                        raise RuntimeError(f"Different {mode} result {value} vs {result}")
                    writer.writerow([block, mode, trial, *times])


def summarize(csv_path):
    rng = random.Random(731)
    with csv_path.open() as stream:
        rows = list(csv.DictReader(stream))
    print("| Workload | VM | MethodBind | Wrapper | MethodBind / wrapper, 95% CI | VM / wrapper, 95% CI |")
    print("|---|---:|---:|---:|---:|---:|")
    for metric in METRICS:
        samples = {
            mode: [median(int(row[metric + "_us"]) for row in rows
                          if row["mode"] == mode and int(row["block"]) == block)
                   for block in range(6)]
            for mode in ("old", "new", "vm")
        }
        cells = [f"{median(samples[mode]) * 1000 / CALLS:.1f} ns" for mode in ("vm", "old", "new")]
        for mode in ("old", "vm"):
            ratios = [a / b for a, b in zip(samples[mode], samples["new"], strict=True)]
            boots = sorted(median(rng.choices(ratios, k=len(ratios))) for _ in range(10000))
            cells.append(f"{median(ratios):.2f}× [{boots[250]:.2f} … {boots[9749]:.2f}]")
        print("|", " | ".join([f"`{metric}`", *cells]), "|")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("csv", type=Path)
    parser.add_argument("--build", type=Path, metavar="FOLDER", help="Build the templates into FOLDER, then measure")
    parser.add_argument("--binaries", type=Path, metavar="FOLDER", help="Measure the templates from an earlier --build")
    args = parser.parse_args()
    if args.build:
        build_templates(args.build.resolve())
    if folder := args.build or args.binaries:
        collect(folder.resolve(), args.csv)
    summarize(args.csv)
