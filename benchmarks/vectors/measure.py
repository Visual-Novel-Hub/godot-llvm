"""Interleave the previous template, the SSA template and its VM."""
import argparse
import csv
from itertools import permutations
import os
from pathlib import Path
import random
from statistics import median
import subprocess
import tempfile


def collect(old, new, csv_path):
    result = None
    with tempfile.TemporaryDirectory() as home, csv_path.open("w", newline="") as stream:
        writer = csv.writer(stream, lineterminator="\n")
        writer.writerow(["block", "mode", "trial", "two_us", "three_us", "four_us"])
        for block, order in enumerate(permutations(("old", "new", "vm"))):
            for mode in order:
                env = dict(os.environ, HOME=home, GODOT_LLVM_TRACE="0",
                           GODOT_LLVM_DISABLE=str(int(mode == "vm")))
                run = subprocess.run([old if mode == "old" else new, "--headless", "--script", "res://lanes.gd"],
                                     env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                                     text=True, timeout=30, check=True)
                lines = [s for s in run.stdout.splitlines() if s.startswith("LANES ")]
                if len(lines) != 7 or "ERROR:" in run.stdout or "fingerprint mismatch" in run.stdout:
                    raise RuntimeError(run.stdout[-1200:])
                for trial, line in enumerate(lines):
                    _, two, three, four, value = line.split(maxsplit=4)
                    if result is None:
                        result = value
                    if value != result:
                        raise RuntimeError(f"Different {mode} result {value} vs {result}")
                    writer.writerow([block, mode, trial, two, three, four])


def summarize(csv_path):
    rng = random.Random(731)
    with csv_path.open() as stream:
        rows = list(csv.DictReader(stream))
    for metric in ("two_us", "three_us", "four_us"):
        samples = {
            mode: [median(int(row[metric]) for row in rows
                          if row["mode"] == mode and int(row["block"]) == block)
                   for block in range(6)]
            for mode in ("old", "new", "vm")
        }
        print(metric, {key: median(group) for key, group in samples.items()})
        for mode in ("old", "vm"):
            ratios = [a / b for a, b in zip(samples[mode], samples["new"], strict=True)]
            boots = sorted(median(rng.choices(ratios, k=len(ratios))) for _ in range(10000))
            print(mode, "vs SSA", round(median(ratios), 2), "95% CI", round(boots[250], 2), round(boots[9749], 2))


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("csv", type=Path)
    parser.add_argument("--binaries", type=Path, nargs=2, metavar=("OLD", "NEW"))
    args = parser.parse_args()
    if args.binaries:
        collect(*args.binaries, args.csv)
    summarize(args.csv)
