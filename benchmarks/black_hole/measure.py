#!/usr/bin/env python3
"""Measure exported macOS apps or Android APKs and append one CSV row per run.

macos:   measure.py out.csv macos stock=stock/orbit.app llvm=llvm/orbit.app -- --quality=ultra --height=2160
android: measure.py out.csv android stock=stock/bench.apk llvm=llvm/bench.apk
Web builds use measure_web.mjs. Pass its output with: measure.py out.csv web < lines.json
"""
import argparse
import csv
import json
import os
from pathlib import Path
import shutil
import statistics as st
import subprocess
import sys
import time

FIELDS = ("target", "round", "build", "driver", "method", "gpu", "quality", "width", "height", "bodies", "dust", "frames",
          "fps", "median_ms", "p95_ms", "p99_ms", "script_ms", "gpu_ms")
MARK = "BLACK_HOLE_RESULT "
PACKAGE = "org.godotllvm.blackhole.bench"


def parse(text):
    lines = [line.split(MARK, 1)[1] for line in text.splitlines() if MARK in line]
    return json.loads(lines[-1]) if lines else None


def macos(app, flags):
    binary = next((Path(app) / "Contents/MacOS").iterdir())
    run = subprocess.run([binary, "--fullscreen", "--disable-vsync", "--", "--bench=quit", *flags],
                         capture_output=True, text=True, timeout=120)
    result = parse(run.stdout)
    if run.returncode or not result:
        raise RuntimeError(run.stdout[-2000:] + run.stderr[-2000:])
    return result


def android(adb, apk):
    def call(*args):
        return subprocess.run([adb, *args], check=True, capture_output=True, text=True).stdout
    call("install", "-r", str(apk))
    call("logcat", "-c")
    call("shell", "monkey", "-p", PACKAGE, "-c", "android.intent.category.LAUNCHER", "1")
    try:
        for _ in range(180):
            time.sleep(1)
            if result := parse(call("logcat", "-d", "-s", "godot:*")):
                return result
        raise RuntimeError(call("logcat", "-d", "-s", "godot:*")[-3000:])
    finally:
        call("shell", "am", "force-stop", PACKAGE)


def main():
    own, _, flags = " ".join(sys.argv[1:]).partition(" -- ")
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("csv", type=Path)
    parser.add_argument("target", choices=("macos", "android", "web"))
    parser.add_argument("builds", nargs="*", help="name=path")
    parser.add_argument("--rounds", type=int, default=3)
    parser.add_argument("--pause", type=float, default=0, help="seconds between runs so that a phone can cool down")
    args = parser.parse_args(own.split())
    builds = dict(item.split("=", 1) for item in args.builds)
    rows = []
    if args.target == "web":
        rows = [json.loads(line) for line in sys.stdin if line.startswith("{")]
    adb = os.environ.get("ADB") or shutil.which("adb")
    for index in range(args.rounds if args.target != "web" else 0):
        # Alternate the order so that heat and background load affect both builds.
        for name in list(builds)[::-1 if index % 2 else 1]:
            result = macos(builds[name], flags.split()) if args.target == "macos" else android(adb, builds[name])
            rows.append({"round": index, "build": name, **result})
            time.sleep(args.pause)
    new = not args.csv.exists()
    with args.csv.open("a", newline="") as stream:
        writer = csv.DictWriter(stream, FIELDS)
        if new:
            writer.writeheader()
        writer.writerows({"target": args.target, **row} for row in rows)
    for name in dict.fromkeys(row["build"] for row in rows):
        mine = [row for row in rows if row["build"] == name]
        print(f"{args.target} {name}: " + ", ".join(
            f"{key} {st.median(row[key] for row in mine):.2f}" for key in ("fps", "median_ms", "p99_ms", "script_ms", "gpu_ms")))


if __name__ == "__main__":
    main()
