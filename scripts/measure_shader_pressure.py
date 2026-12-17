#!/usr/bin/env python3
"""Measure static SSA liveness in final shader dumps, before driver compilation."""
import argparse
from collections import Counter, defaultdict
from concurrent.futures import ThreadPoolExecutor
import csv
from dataclasses import dataclass, field
import hashlib
from pathlib import Path
import subprocess


@dataclass
class Block:
    successors: set = field(default_factory=set)
    definitions: set = field(default_factory=set)
    uses: set = field(default_factory=set)
    instructions: list = field(default_factory=list)
    incoming: set = field(default_factory=set)


def liveness(blocks, edges, widths):
    # Phi inputs are read on individual predecessor edges, never together at
    # the top of the join. Iterate to a fixed point to include loop backedges.
    def outgoing(label, block):
        values = set()
        for target in block.successors:
            values.update(blocks[target].incoming)
            values.update(edges.get((label, target), ()))
        return values

    changed = True
    while changed:
        changed = False
        for label, block in reversed(blocks.items()):
            new = block.uses | (outgoing(label, block) - block.definitions)
            if new != block.incoming:
                block.incoming = new
                changed = True

    peak = area = points = 0
    for label, block in blocks.items():
        live = outgoing(label, block)
        count = sum(widths[v] for v in live)
        # One point after parallel phi assignment and after each ordinary
        # instruction. Never serialize phi assignments into artificial peaks.
        for result, operands in reversed(block.instructions):
            peak = max(peak, count)
            area += count
            points += 1
            if result in live:
                live.remove(result)
                count -= widths[result]
            for operand in operands:
                if operand not in live:
                    live.add(operand)
                    count += widths[operand]
        peak = max(peak, count)
        area += count
        points += 1
    return peak, area, points


def analyze(assembly):
    # Scalar 32-bit equivalents. No packing, pointers, opaque resources,
    # constants, addressable memory or attempt to model driver allocation.
    types = Counter()
    constants = {}
    widths = {}
    blocks = {}
    edges = defaultdict(set)
    peak = area = points = phis = branches = selects = 0
    for line in assembly.splitlines():
        words = line.split()
        if not words or words[0] == ";":
            continue
        result = None
        if words[0].startswith("%"):
            result = words[0]
            words = words[2:]
        op, *args = words
        if op in ("OpTypeFloat", "OpTypeInt"):
            types[result] = (int(args[0]) + 31) // 32
        elif op == "OpTypeBool":
            types[result] = 1
        elif op in ("OpTypeVector", "OpTypeMatrix"):
            types[result] = types[args[0]] * int(args[1])
        elif op == "OpTypeStruct":
            types[result] = sum(types[t] for t in args)
        elif op == "OpTypeArray":
            types[result] = types[args[0]] * constants.get(args[1], 0)
        elif op in ("OpConstant", "OpSpecConstant") and args[1].isdigit():
            constants[result] = int(args[1])
        elif op == "OpFunctionParameter":
            widths[result] = types[args[0]]
        elif op == "OpLabel":
            label = result
            blocks[label] = block = Block()
        elif op == "OpFunctionEnd":
            for values in edges.values():
                values.intersection_update(widths.keys())
            high, total, n = liveness(blocks, edges, widths)
            peak = max(peak, high)
            area += total
            points += n
            blocks.clear()
            edges.clear()
            widths.clear()
        elif blocks and op not in ("OpLine", "OpNoLine", "OpSelectionMerge", "OpLoopMerge"):
            if result:
                widths[result] = types[args[0]]
                block.definitions.add(result)
                args = args[1:]
            if op == "OpPhi":
                phis += 1
                for value, pred in zip(args[::2], args[1::2]):
                    # A backedge definition may appear later in the file.
                    edges[pred, label].add(value)
                continue
            if op == "OpBranch":
                block.successors.add(args[0])
            elif op == "OpBranchConditional":
                branches += 1
                block.successors.update(args[1:3])
            elif op == "OpSwitch":
                block.successors.update(args[1::2])
            elif op == "OpSelect":
                selects += 1
            operands = [v for v in args if v in widths]
            block.uses.update(v for v in operands if v not in block.definitions)
            block.instructions.append((result, operands))
    return dict(peak=peak, live_word_steps=area, points=points, phi=phis, branches=branches, selects=selects)


def measure(path):
    source = path.with_suffix(".before.mlir")
    key = hashlib.sha256(source.read_bytes()).hexdigest() if source.exists() else ""
    text = subprocess.check_output(["spirv-dis", "--raw-id", "--no-header", path], text=True)
    return dict(stage=path.stem, source=key, bytes=path.stat().st_size, **analyze(text))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("dump", type=Path)
    parser.add_argument("--csv", type=Path)
    args = parser.parse_args()
    files = sorted(args.dump.glob("*.spv"))
    if not files:
        parser.error("No SPIR-V files in dump directory")
    with ThreadPoolExecutor(max_workers=8) as pool:
        rows = list(pool.map(measure, files))
    if args.csv:
        with args.csv.open("w", newline="") as stream:
            writer = csv.DictWriter(stream, fieldnames=rows[0].keys())
            writer.writeheader()
            writer.writerows(rows)
    totals = {k: sum(row[k] for row in rows) for k in rows[0] if k not in ("source", "stage")}
    avg = totals["live_word_steps"] / max(1, totals["points"])
    print(f"{len(rows)} stages, {totals['phi']} phi, {totals['branches']} conditional branches, "
          f"{totals['selects']} selects, {totals['bytes']} bytes")
    print(f"Static live words, mean {avg:.2f} per point, mean peak {totals['peak']/len(rows):.2f} per stage, "
          f"max {max(row['peak'] for row in rows)}, total {totals['live_word_steps']} word-steps")


if __name__ == "__main__":
    main()
