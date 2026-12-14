# Vector arithmetic in LLVM SSA

The [benchmark](project/lanes.gd) runs 180,000 dependent iterations of `x = (x + y) * 0.99999 - y * 0.5` separately for Vector2, Vector3 and Vector4. Timing includes the function call and excludes process startup and output. The script's SHA-256 digest is `db0805f6686c0d927e0591d84fac2f149a222e4270e98e5fa8ebf563189212a9`.

## ABI 12 on Apple M5 Pro

The [December 14, 2026 run](abi12.csv) used [revision a3da0e4](https://github.com/Visual-Novel-Hub/godot-llvm/commit/a3da0e4c78d5c6efe5ade9b28d5976b0accf9e53), macOS 26.6.2 ARM64, Godot 4.8-stable and LLVM 23.1.7. Both builds used `template_release optimize=speed`, CPU `generic` and no PGO. The three modes used the same script. In the CSV, `old` means AOT, `new` means AOT with LTO and `vm` uses that second executable with AOT disabled.

| Type | AOT | AOT with LTO | VM | Paired speedup with LTO over VM, 95% CI |
|---|---:|---:|---:|---:|
| Vector2 | 214.5 µs | 216 µs | 1,575.5 µs | 7.25× [6.95 … 7.37] |
| Vector3 | 214 µs | 220.5 µs | 1,815 µs | 8.28× [7.90 … 8.62] |
| Vector4 | 214 µs | 214.5 µs | 1,869.5 µs | 8.68× [8.28 … 8.85] |

All modes printed the same vector values. Each mode ran seven timed trials after warm-up in each of six blocks. The intervals for AOT versus AOT with LTO all include 1. See the [worked example and ARM64 loop](../../docs/src/vectors.md). Recalculate with `python3 benchmarks/vectors/measure.py benchmarks/vectors/abi12.csv`.

## ABI 10 with LLVM 23.1.7 on Apple M5 Pro

The [December 14, 2026 measurements](patched.csv) used macOS 26.6.2 ARM64, Godot 4.8, ABI 10 and `template_release optimize=speed`. For this single-script project, `old` denotes AOT without LTO, `new` denotes AOT with LTO and `vm` runs the second template with AOT disabled. There was no PGO training. Each of six blocks uses the median of seven runs per mode after warm-up. All modes printed identical vector values.

| Type | AOT | AOT with LTO | VM | Paired speedup with LTO over VM, 95% CI |
|---|---:|---:|---:|---:|
| Vector2 | 215 µs | 215 µs | 1,568.5 µs | 7.31× [7.21 … 7.36] |
| Vector3 | 214.5 µs | 214 µs | 1,801.5 µs | 8.36× [8.25 … 8.52] |
| Vector4 | 214 µs | 214 µs | 1,998.5 µs | 9.34× [8.62 … 9.85] |

Disassembly shows `fadd.2s` and `fmla.2s` for Vector2, and `fadd.4s` and `fmla.4s` for Vector3 and Vector4. The loops contain no runtime calls. Vector3 loads and stores touch only three components. LTO yielded no measurable speedup. Run `python3 benchmarks/vectors/measure.py benchmarks/vectors/patched.csv` to reproduce the calculations.

## LLVM 21 on Apple M5 Pro

| Type | AOT ABI 6 | AOT SSA | Godot VM | Speedup over ABI 6 | Speedup over VM |
|---|---:|---:|---:|---:|---:|
| Vector2 | 4,024 µs | 311 µs | 1,605 µs | 12.95× [12.58 … 13.23] | 5.12× [5.07 … 5.24] |
| Vector3 | 4,106.5 µs | 311 µs | 1,860 µs | 13.23× [12.82 … 13.38] | 5.94× [5.87 … 6.05] |
| Vector4 | 4,087 µs | 312 µs | 1,830 µs | 13.06× [12.86 … 13.42] | 5.86× [5.68 … 6.08] |

The [original measurements](results.csv) used macOS ARM64, single-precision Godot 4.8, LLVM 21.1.8 at O2 and an `optimize=speed` template. The ABI 6 build already included C++ fast paths and specialized integer iteration. VM mode used the newer template with AOT disabled. All modes produced the same results to Godot's display precision.

The six blocks cover all permutations of the three modes. Each time is the median of six block medians, with seven runs per block after warm-up. Speedups are medians of six paired ratios. Brackets give 95% confidence intervals from 10,000 bootstrap samples of the blocks with seed 731. The small number of runs limits precision.

The new code reads arguments once. Each loop iteration uses three SIMD operations, a counter decrement and a conditional branch. LLVM folded the constant multiplication and turned subtraction of a constant into addition of its negation. On ARM64, Vector2 uses `fadd.2s` and `fmul.2s`, while Vector3 and Vector4 use `fadd.4s` and `fmul.4s`. Vector3 loads and stores access 12 bytes. In an earlier [C++ experiment](ablation.csv), packing into four lanes for every operation added overhead. Here LLVM keeps the value in a register across iterations.

The compiler specializes both the arithmetic and the loop. The speedups apply to the entire benchmark. Real applications also pay for engine work, object access and dynamic calls.

## Reproducing the results

Run the following commands in zsh from the repository root on macOS ARM64. They build two templates with matching PCK files for the [vector project](project), first without LTO and then with LTO. To compare compiler revisions, build each template and pack with the corresponding revision. See the [build requirements](../../docs/src/install.md).

```sh
project="$PWD/benchmarks/vectors/project"
flags=(-j14 platform=macos arch=arm64 debug_symbols=no modules_enabled_by_default=no vulkan=no opengl3=yes metal=no)
for m in gdscript svg freetype text_server_fb regex jpg mbedtls zip gltf meshoptimizer jolt_physics godot_physics_3d ogg vorbis webp etcpak astcenc noise bcdec cvtt; do
  flags+=("module_${m}_enabled=yes")
done
python3 scripts/build.py "${flags[@]}" optimize=none target=editor
engine=$(python3 scripts/build.py --prepare | tail -1)
editor="$engine/bin/godot.macos.editor.arm64"
mkdir -p target/bench
"$editor" --headless --path "$project" --import
gen="$project/.godot/godot-llvm/macos/arm64/release"
for mode in old new; do
  lto=0
  if [[ "$mode" == new ]]; then lto=1; fi
  GODOT_LLVM_LTO="$lto" "$editor" --headless --path "$project" --export-pack macOS "$PWD/target/bench/$mode.pck"
  python3 scripts/build.py "${flags[@]}" optimize=speed target=template_release disable_path_overrides=no godot_llvm_generated="$gen"
  cp "$engine/bin/godot.macos.template_release.arm64" "target/bench/$mode"
done
python3 benchmarks/vectors/measure.py target/bench/lanes.csv --binaries target/bench/old target/bench/new
python3 benchmarks/vectors/measure.py benchmarks/vectors/results.csv
```

The [IR tests](../../src/tests.rs) check for vector `phi`, `fadd` and `fmul` instructions, the absence of runtime calls in pure loops and a single result store on the fast path in a Godot frame.
