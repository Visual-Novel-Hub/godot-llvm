# Dictionary lookups

In the [benchmark](../../tests/project/features.gd), `BENCH_MAP` contains 128 `int → int` pairs. Each timed run makes 200,000 calls to `get` with an integer default. The key is `(i * 73) & 255`, so about half the lookups miss. Both paths must return a sum of 19,449,442. Timing includes key calculation, lookup, conversion to `int` and summation. It excludes printing and application startup.

Accessing the constant directly lets the exporter build an auxiliary index. A local alias accesses the same dictionary through Godot's regular hash table. The two paths alternate order each round. After two warm-up rounds, the benchmark takes the median of ten runs in one process for AOT and another for the VM. This microbenchmark may give different results for other dictionary sizes and key distributions.

## Median times on macOS ARM64

| ABI 10 series | AOT via alias | AOT constant | VM via alias | VM constant |
|---|---:|---:|---:|---:|
| [LLVM 21](results.csv) | 6,755.5 µs | 3,339.5 µs | 8,440 µs | 8,335.5 µs |
| [LLVM 23.1.7](llvm23.csv) | 6,684.5 µs | 3,382 µs | 8,308.5 µs | 8,346.5 µs |
| [LLVM 23.1.7, LTO without PGO](patched.csv) | 6,475 µs | 3,329.5 µs | 8,205 µs | 8,219.5 µs |

In the December 14, 2026 series on an Apple M5 Pro, AOT was 1.27× faster than the VM for aliased lookups and 2.47× faster for constant lookups using the SwissTable index. These ratios compare medians of ten runs within one process per mode. All 40 checksums passed. To reproduce this setup, export once with `GODOT_LLVM_LTO=1` without training and run `measure.py` on the matching `optimize=speed` template. To recalculate from saved data, run `python3 benchmarks/dictionaries/measure.py benchmarks/dictionaries/patched.csv`.

In the earlier [LLVM 23 series with PGO](llvm23.csv), AOT constant lookups were 1.98× faster than AOT lookups via an alias and 2.47× faster than VM constant lookups. These ratios compare medians within the same series. All three builds use the auxiliary index. The measurements do not isolate the effect of upgrading LLVM.

## Implementation

- The [index](../../src/dictionary.rs) groups seven-bit tags in sets of 16. The [bitcode lookup](../../src/frame.cpp) processes the tags in one vector operation, then checks the full 64-bit keys. Tag 128 marks an empty slot. Construction and lookup probe groups in the same order. The maximum load factor is 7/8. Each slot takes 17 bytes including its key and value.
- On a miss, `get` with an integer default returns that value directly. Ordinary indexing delegates error handling to Godot. `has` only checks whether the key exists. In the `CODES` test, 20 keys map to the same group and share a tag. The test also covers the adjacent group, negative values, zero, misses, reference semantics, an independent copy and iteration order.
- Mutable `Dictionary` instances retain Godot's storage, key comparison rules and access through aliases. Reads of numbers and vectors from a typed dictionary can pass the result to SSA immediately after the lookup. A possible mutation requires another lookup.

## Reproducing the results

Run `python3 scripts/verify_feedback.py` to produce `target/smoke/optimized.pck` with LTO and PGO. To compare with the published PGO timings, relink the exported project with `optimize=speed`. Run the following commands from the repository root in zsh on macOS ARM64. For the LTO-only series, repeat the export without profiling before linking, as shown in the [optimization guide](../../README.md#whole-project-optimization-and-profiling), and use that export's PCK.

```sh
flags=(-j14 platform=macos arch=arm64 debug_symbols=no modules_enabled_by_default=no vulkan=no opengl3=yes metal=no)
for m in gdscript svg freetype text_server_fb regex jpg mbedtls zip gltf meshoptimizer jolt_physics godot_physics_3d ogg vorbis webp etcpak astcenc noise bcdec cvtt; do
  flags+=("module_${m}_enabled=yes")
done
engine=$(python3 scripts/build.py --prepare | tail -1)
gen="$PWD/tests/project/.godot/godot-llvm/macos/arm64/release"
python3 scripts/build.py "${flags[@]}" optimize=speed target=template_release disable_path_overrides=no godot_llvm_generated="$gen"
cp "$engine/bin/godot.macos.template_release.arm64" target/smoke/dictionaries
cp target/smoke/optimized.pck target/smoke/dictionaries.pck
python3 benchmarks/dictionaries/measure.py target/smoke/dictionaries.csv target/smoke/dictionaries
```

Omit the binary path to have the [measurement script](measure.py) recalculate medians from an existing CSV file.

## Testing hashbrown with LLVM 23

```sh
python3 benchmarks/dictionaries/bitcode.py
```

This separate experiment requires a Rust toolchain built with LLVM 23, the LLVM 23 tools `opt`, `llc`, `llvm-dis` and `llvm-nm`, and Python 3.12+. The script verifies the SHA-256 digest of the local `hashbrown 0.17.2` archive, builds [wrappers](hashbrown.rs) around `HashTable<(i64, i64)>` with default Cargo features disabled, tests updates and lookups, optimizes the bitcode and lists symbols. All outputs go in `target/hashbrown/`.

On macOS ARM64 with rustc 1.100.1 (LLVM 23.1.5) and LLVM 23.1.7, removing insertion code leaves `get.o` exporting `hb_get` with no external dependencies. The module with insertion code references the Rust allocator and error handlers. These functions expect a table created by the same Rust code. Never pass a Godot Dictionary pointer to them. Integrating a mutable table into the compiler would require escape analysis, preservation of iteration order and data conversion at the engine boundary. The game benchmarks exclude this experimental library.
