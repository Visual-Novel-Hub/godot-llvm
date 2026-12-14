"""Time constant and aliased reads through the same GDScript driver."""
import csv
import os
from pathlib import Path
import re
from statistics import median
import subprocess
import sys
import tempfile


def measure(binary):
    expected = sum(k * 3 + 5 if k < 128 else -1 for k in ((i * 73) & 255 for i in range(200000)))
    with tempfile.TemporaryDirectory() as home:
        for mode in ("aot", "vm"):
            env = dict(os.environ, HOME=home, GODOT_LLVM_TRACE="0", GODOT_LLVM_DISABLE=str(int(mode == "vm")))
            result = subprocess.run([binary, "--headless", "--quit-after", "10", "--", "bench-dictionary"],
                                    env=env, text=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=90)
            rows = re.findall(r"^DICT_BENCH (\d+) ([01]) (\d+) (-?\d+)$", result.stdout, re.M)
            if result.returncode or len(rows) != 20 or "SCRIPT ERROR" in result.stdout or "fingerprint mismatch" in result.stdout:
                raise RuntimeError(result.stdout[-1000:])
            for trial, frozen, elapsed, value in rows:
                if int(value) != expected:
                    raise RuntimeError((mode, trial, frozen, value, expected))
                yield mode, trial, "constant" if int(frozen) else "alias", elapsed, value


if __name__ == "__main__":
    path = Path(sys.argv[1])
    if len(sys.argv) > 2:
        rows = list(measure(Path(sys.argv[2]).resolve()))
        with path.open("w", newline="") as output:
            writer = csv.writer(output, lineterminator="\n")
            writer.writerow(("mode", "trial", "source", "us", "checksum"))
            writer.writerows(rows)
    with path.open() as stream:
        samples = list(csv.DictReader(stream))
    for mode in ("aot", "vm"):
        for source in ("alias", "constant"):
            times = [int(s["us"]) for s in samples if s["mode"] == mode and s["source"] == source]
            print(mode, source, median(times))
