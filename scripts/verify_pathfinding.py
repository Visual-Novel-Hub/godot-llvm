#!/usr/bin/env python3
"""Build the 2D and 3D courses, check both paths and time the same release pack in AOT and VM modes."""
import ast
import csv
import hashlib
import os
import re
import shutil
import statistics
import subprocess
from collections import deque

from build import OUT, ROOT, build, prepare
from verify import ARCH, FLAGS, PRESET, SYSTEM, binary, require

PROJECT = ROOT / "benchmarks/pathfinding/project"
WORK = OUT / "pathfinding"
GAME = WORK / "relay"
PACK = GAME.with_suffix(".pck")
ABI = "godot-llvm/17-full"
# The unoptimized editor VM can exhaust the native stack on the full traversal.
OPTIONS = [opt for opt in FLAGS if not opt.startswith("optimize=")]
OPTIONS += ["optimize=speed", "module_godot_physics_2d_enabled=yes", "module_godot_physics_3d_enabled=yes"]


def run(name, command, **env):
    path = WORK / (name + ".log")
    with path.open("w") as log:
        proc = subprocess.run(command, env={**os.environ, "HOME": str(WORK / "home"), **env},
                              stdout=log, stderr=subprocess.STDOUT, timeout=120)
    output = path.read_text()
    errors = ("ERROR:", "handle_crash:", "godot-llvm VM ", "godot-llvm unbound", "fingerprint mismatch",
              "Falling back to dummy PhysicsServer")
    require(proc.returncode == 0 and not any(err in output for err in errors), f"See {path}\n{output[-1200:]}")
    return output


def compile_game():
    prepare()
    build(*OPTIONS, "target=editor")
    editor = [binary("editor"), "--headless", "--path", PROJECT]
    run("import", [*editor, "--import"])
    log = run("export", [*editor, "--export-pack", PRESET, PACK], GODOT_LLVM_LTO="1",
              GODOT_LLVM_PROFILE_GENERATE="0", GODOT_LLVM_PROFILE_USE="", GODOT_LLVM_REPORT_TYPES="1")
    folder = PROJECT / ".godot/godot-llvm" / SYSTEM / ARCH / "release"
    manifest = (folder / "godot_llvm.objects").read_text().splitlines()
    require(manifest[6] == ABI and len(manifest) == 8 and "in 1 objects" in log, manifest)
    registry = (folder / "bindings.gen.cpp").read_text().splitlines()
    for script in ("search.gd", "search_2d.gd"):
        for method in ("bfs", "dfs"):
            row = next(line for line in registry if f"{script}::{method}:" in line)
            require("&invoke_recursive<" in row, row)
    build(*OPTIONS, "target=template_release", f"godot_llvm_generated={folder}")
    shutil.copy2(binary("template_release"), GAME)


def reference():
    # These two specializations keep the queue and neighbors statically typed.
    source_2d = (PROJECT / "search_2d.gd").read_text()
    require(source_2d.replace("cell_2d.gd", "cell.gd") == (PROJECT / "search.gd").read_text(),
            "Use identical search algorithms in both dimensions")
    # The scenes probe colliders. Check against the source map independently.
    source = (PROJECT / "course.gd").read_text()
    rows = re.findall(r'^\s*"([.#SG]+)",$', source, re.M)
    width = len(rows[0])
    board = "".join(rows)
    start, goal = board.index("S"), board.index("G")
    free = {i for i, tile in enumerate(board) if tile != "#"}

    def neighbors(i):
        return [j for j in (i - width, i + 1, i + width, i - 1)
                if j in free and abs(i % width - j % width) <= 1]

    expected = [f"GRAPH {len(free)} {len(board) - len(free)}"]
    sizes = {}
    frames = {}
    for method in ("BFS", "DFS"):
        frontier = deque([[start]])
        seen = set()
        peak = 0
        while frontier:
            path = frontier.popleft() if method == "BFS" else frontier.pop()
            node = path[-1]
            if node in seen:
                continue
            seen.add(node)
            peak = max(peak, len(path) - 1)
            if node == goal:
                route = path
                visited = len(seen)
                route_peak = peak
            links = neighbors(node)
            if method == "DFS":
                links.reverse()
            frontier.extend(path + [child] for child in links if child not in seen)
        require(goal in seen, "Unreachable goal")
        expected.extend([f"PATH {method} {route}", f"CONTACT {method} {len(route) - 1} 0.84"])
        sizes[method] = (len(route), visited)
        # Main route, disconnected target and coincident start/goal, in scene order.
        # An empty BFS queue takes one final call. DFS returns from its last leaf.
        if method == "BFS":
            frames[method] = [(visited - 1, 0, 0), (len(seen), 0, 0), (0, 0, 0)]
        else:
            frames[method] = [(0, visited - 1, route_peak), (0, len(seen) - 1, peak), (0, 0, 0)]
    return expected, sizes, frames, {node: neighbors(node) for node in free}


def verify_scene(scene):
    expected, sizes, frames, graph = reference()
    expected.append(f"SCENE {scene.upper()}")
    args = ["--fixed-fps", "60", "--quit-after", "1700", "--", "--check", f"--{scene}"]
    command = [GAME, "--headless", *args]
    print(f"Checking {scene.upper()}")

    def check_route(name, output, trace):
        for line in [*expected, "RELAY_PASS"]:
            require(line in output.splitlines(), f"{name} missing {line}")
        if trace:
            links = re.findall(r"^LINKS (\d+) (\[.*\])$", output, re.M)
            actual = {int(i): ast.literal_eval(adjacent) for i, adjacent in links}
            require(len(links) == len(graph) and actual == graph, f"{name} physics graph differs from map")

    def check(name, vm=False, trace=False):
        output = run(f"{scene}-{name}", command + (["--trace"] if trace else []), GODOT_LLVM_DISABLE=str(int(vm)),
                     GODOT_LLVM_TRACE=str(int(trace)), GODOT_LLVM_TRACE_RECURSION=str(int(trace)),
                     GODOT_LLVM_TRACE_BINDINGS="0")
        check_route(name, output, trace)
        return output

    editor = [binary("editor"), "--headless", "--path", PROJECT, *args, "--trace"]
    check_route("editor", run(f"{scene}-editor", editor), True)
    trace = check("trace", trace=True)
    vm_trace = check("trace-vm", vm=True, trace=True)
    require("godot-llvm returned" not in vm_trace and "godot-llvm recursion" not in vm_trace,
            "The VM baseline used native methods")
    for method, (length, visited) in sizes.items():
        pattern = rf"godot-llvm recursion {method.lower()} reused=(\d+) saved=(\d+) peak=(\d+)"
        stats = [tuple(map(int, row)) for row in re.findall(pattern, trace)]
        require(stats == frames[method], f"{method} expected {frames[method]}, got {stats}")
        reused, saved, peak = stats[0]
        print(f"{method} {length - 1} steps, {visited} visited, reused={reused} saved={saved} peak={peak}")

    digest = hashlib.sha256(PACK.read_bytes()).hexdigest()
    rows = []
    medians = {}
    for block in range(6):
        order = ["aot_lto", "vm"]
        if block % 2:
            order.reverse()
        for mode in order:
            output = check(f"{mode}-{block}", vm=mode == "vm")
            for method, (length, _) in sizes.items():
                sample = re.search(rf"^SAMPLES {method} (\d+) (\d+) (\[.*\])$", output, re.M)
                require(sample, f"Missing timing for {method}")
                batch, checksum = map(int, sample.groups()[:2])
                times = ast.literal_eval(sample[3])
                require(len(times) == 9 and min(times) > 0 and checksum == length * batch * len(times), sample[0])
                medians.setdefault((mode, method), []).append(statistics.median(times) / batch)
                for trial, micros in enumerate(times):
                    rows.append([ABI, SYSTEM, ARCH, digest, block, mode, method, length - 1, trial, batch, micros])
    samples = WORK / f"samples-{scene}.csv"
    with samples.open("w", newline="") as stream:
        writer = csv.writer(stream, lineterminator="\n")
        writer.writerow(["abi", "system", "arch", "pack_sha256", "block", "mode", "search", "steps", "trial", "batch", "batch_us"])
        writer.writerows(rows)
    for (mode, method), values in medians.items():
        print(f"{mode} {method} median {statistics.median(values):.2f} us per route")
    print(f"PASS {GAME} and {samples}")


def main():
    (WORK / "home").mkdir(parents=True, exist_ok=True)
    compile_game()
    for scene in ("2d", "3d"):
        verify_scene(scene)


if __name__ == "__main__":
    main()
