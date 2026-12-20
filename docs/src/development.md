# Tests and documentation

## Choose a check

Run the commands from the repository root with the [host tools](build-from-source.md#2-install-the-host-tools).

| Command | What it checks |
|---|---|
| `cargo fmt --all -- --check` | Rust formatting |
| `cargo test --locked --offline` | LLVM IR, frame behavior and object emission |
| `cargo clippy --locked --offline --all-targets -- -D warnings` | Rust diagnostics |
| `python3 scripts/verify_shader_ir.py "$editor" --driver metal --strict --subgroups --optimizations` | Metal rendering and compute readback with glslang and MLIR |
| `python3 scripts/verify.py` | Debug and release games on Apple Silicon or Linux x86-64, stale packs, Android ELF, iOS Mach-O and WebAssembly objects |
| `python3 scripts/verify_feedback.py` | Two PGO exports, LTO linking and execution on the same hosts |
| `python3 scripts/verify_pathfinding.py` | Recursive BFS and DFS in 2D and 3D scenes, AOT and VM routes, physics and timings |
| `python3 benchmarks/vectors/measure.py benchmarks/vectors/abi12.csv` | Vector statistics from the recorded samples |

The [smoke test](https://github.com/Visual-Novel-Hub/godot-llvm/blob/master/scripts/verify.py) checks conversion boundaries, debug stops, error lines, short-circuit side effects and coroutine resumption.
It also checks that AOT packs contain no script files, verifies a single VM fallback across `await`, and confirms that strict mode rejects that fallback. It tests stale packs, incompatible mode switches and a standard Godot export with AOT disabled.
The release checks cover [typed field access](frames.md#typed-field-access) and verify that the [operator report](optimization.md#find-remaining-variant-operators) records the source line, operand types and execution count only when instrumentation is enabled.
The release game runs one million steps of self and mutual tail recursion. The same examples use a small input for debug and VM comparison. A subclass checks that a recursive call made inside a base implementation still reaches an override.
The [recursion tests](runtime.md#recursion-with-work-after-the-call) also cover integer reductions, Fibonacci, a million argument swaps with shared containers, and 100,000 nested calls that write to an array on return.
The depth-first and breadth-first search tests check the visit order on a cyclic graph. In release builds, both traversals of a million-node binary tree must match iterative references.
Depth-first search also walks a chain a million nodes deep using tail recursion. Breadth-first search compares a queue with one recursive call per level against a typed traversal with one tail call per node.
The [feedback test](https://github.com/Visual-Novel-Hub/godot-llvm/blob/master/scripts/verify_feedback.py) also checks ARM64 disassembly on macOS.

The **Rust** workflow runs formatting, tests and Clippy independently on every push and pull request.

The [GPU shaders workflow](https://github.com/Visual-Novel-Hub/godot-llvm/actions/workflows/gpu.yml)
builds an MLIR-enabled editor on macOS for every push and pull request.
It requires a Metal device running Forward+. The test compares rendered pixels and compute results,
checks SPIR-V 1.6 and strict compilation, and exercises subgroups, O0 through O3, LTO and shader PGO.
The job prints the device name and saves the individual runs in the `metal-shader-logs` artifact.

## Compile shader stages with MLIR

Editors with RenderingDevice build and run the MLIR backend by default.
`GODOT_LLVM_SHADER_IR` accepts only `on` and `off`. Set it to `off` at build time to omit MLIR or at launch to compare with glslang in normal mode.
Use the bundled glslang module, MLIR headers and shared library from the same LLVM 23.1
installation as `llvm-config`, and SPIRV-Tools. The build looks for `spirv-opt` and
`spirv-val` on `PATH` and then in `target/spirv-tools/bin`. Keep both tools at their
build-time paths. When the corresponding libraries support the optimizer C API on
macOS, a persistent worker can run the same passes. Set `GODOT_LLVM_SHADER_WORKER=0`
to use the command-line tools.

On Apple Silicon, build with Metal and the optional WebGPU baker to check both targets.

```sh
python3 scripts/build.py platform=macos arch=arm64 \
  target=editor vulkan=no metal=yes webgpu=yes
engine=$(python3 scripts/build.py --prepare | tail -1)
editor="$engine/bin/godot.macos.editor.arm64"
python3 scripts/verify_shader_targets.py "$editor" --tint "$engine/bin/wgsl_convert_cli"
python3 scripts/verify_shader_ir.py "$editor" --driver metal --strict --subgroups --optimizations
```

The first test imports compute shaders headlessly. It checks the MLIR generator ID
and SPIR-V version for each target, follows a gather through an atomic image update,
and translates the workgroup, matrix and loop examples to WGSL with Tint.
The binding test uses `spirv-as` from SPIRV-Tools to check that an array ID can
share its numeric value with a GLSL instruction without changing the WGSL.
It then imports again for [older Vulkan targets](gpu.md#select-the-vulkan-target), Vulkan 1.1 with SPIR-V 1.3 and 1.4
and Vulkan 1.2 with SPIR-V 1.3 and 1.5. It checks the SPIR-V version, `OpKill` for `discard` and the
`WorkgroupSize` built-in for a specialized workgroup size.
The second test needs a graphics session.
It compares GPU readbacks with glslang and CPU results, checks matrix and resource layouts,
shared memory, barriers and atomics, and inspects the MLIR and SPIR-V for each stage.
Omit `--subgroups` on devices without the required operations.

The editor imports glslang's linked `TIntermediate` into an MLIR module per stage.
The `shader` dialect uses SSA operands for expressions and regions for control flow,
including short-circuit evaluation. Matrices carry column and row dimensions. Texture reads,
stores, workgroup memory and synchronization remain distinct during graph rewrites.
The importer keeps linked GLSL types, decorations and source locations with the stage.
MLIR verifies the graph before and after optimization. The backend uses SCF and
MemRef alongside SPIR-V operations while constructing shader functions. It lowers
these functions to a `spirv.module` with explicit bindings, block layouts, entry
points and execution modes.
It sets the Vulkan target environment and pins the module version to the
[destination](gpu.md#mlir-stages-and-limits). Inferring the minimum required version
with `spirv-update-vce` can produce a lower version than the requested target.

The editor verifies the SPIR-V dialect and serializes it directly in memory. It uses
`mlir::spirv::serialize` for standard modules. For missing LLVM 23.1 instructions
or operand combinations it uses a private extension of the same serializer in
`vendor/mlir-spirv-23.1.7`. The [LLVM 23.1.7 sources](https://github.com/llvm/llvm-project/tree/llvmorg-23.1.7/mlir/lib/Target/SPIRV/Serialization)
use Apache 2.0 with LLVM exceptions. The extension adds image and subgroup operations,
handles exits across structured regions and keeps block decorations on interface types.
Both paths allocate IDs during serialization. The editor checks the version,
runs any selected SPIRV-Tools passes and validates the result with `spirv-val`.

For example, `textureGather` consumes a loaded sampled image.
`imageAtomicAdd` passes the storage image pointer directly to `spirv.ImageTexelPointer`.
The atomic operation uses the resulting pointer in the `Image` storage class.
The Web importer can validate this SPIR-V even when WGSL lacks the image atomic
operation required to run it.

### Verify Compatibility shaders

With an MLIR editor built with `opengl3=yes`, run the following in a graphics session.

```sh
python3 scripts/verify_compatibility.py "$editor"
```

The test exports all five Compatibility material types headlessly for desktop,
Android, iOS and Web. It checks light blocks, particle uniforms, external textures
and both GLSL profiles. On desktop it records and replays dynamic variants,
then compares the canvas and 3D pixels with original and baked shaders.
It also removes a pair and forces compile and link failures to test fallback.
Run the game on a target device to check its OpenGL ES or WebGL driver.

## Shader optimization

Set `GODOT_LLVM_OPT_LEVEL` at editor launch. Higher levels include the preceding levels.

| Level | Work |
|---|---|
| O0 | Import, verify, promote local storage to SSA, emit and validate the stage. |
| O1 | Fold multiplication by a scalar one. |
| O2 | Share expressions and addresses, fold constant channels, hoist invariant arithmetic, tile small loops, simplify SPIR-V and remove dead code. |
| O3 (default) | Also inline shader helpers and remove dead functions. |

Fragment shaders can use `texture(sampler, uv, bias)`. The compiler preserves
the bias as a SPIR-V image operand. It places each `OpSampledImage` in the
same block as its use, including when a conditional computes the coordinates.

The MLIR backend passes eligible input parameters and local values directly in
static single assignment (SSA) form. A local swizzle assignment builds a new
vector. Writes to shared memory and storage buffers update only the selected
components.

The compiler emits `scf.if` for structured branches and `scf.while` for
pre-tested loops. At O2 and O3 it can use `scf.for` for a proven trip count.
Regions with early exits, switches and post-tested loops retain explicit SPIR-V
control flow. Pointers passed to functions remain addressable.

At every level, eligible mutable locals use `memref.alloca`. SROA splits small
arrays with constant indices. Then `mem2reg` turns loads and stores into SSA
values, including branch results and loop arguments. The compiler maps these
to SPIR-V block arguments and `OpPhi` without allocating temporary result slots.
At O2 and O3 the compiler can move arithmetic out of a loop when the operands
are invariant and it is safe to execute the operation even for zero iterations.
This pass leaves memory reads, derivatives, samples and synchronization in place.

At O2 and O3 the compiler drops unused loop arguments. Within a block it can
delay pure arithmetic when the result is wider than the inputs kept alive by
the delay. It can also advance a computation when it frees more components
than it produces, after the last other use of each input counted as freed.
It can recompute a cheap extraction, bitcast or negation at a distant second
use if its inputs are still live. If all nested uses of a narrowed vector
extract components already available in the outer block, the compiler reuses
those components. This can release the original vector before a loop.

A helper with one straight-line scalar or vector output can return it as an
SSA value. An `inout` argument supplies the initial value if the body reads it
before assignment. A small leaf helper may be inlined after checking its
instruction count, temporary widths and number of call sites. Late cleanup
stays within each block. Only fragment stages without partial stores to local
matrices use late access-chain conversion. A component update can keep two
full matrices live. In vertex and compute loops, extracting one component
can keep a full vector live alongside its narrower shuffle.
MLIR can reuse a read-only input, uniform or push constant load inside a
block. A scalar load may span four intervening operations and a `vec4` load
may span one. Constants and address calculations do not count. Calls and
nested regions end reuse. The final SPIRV-Tools passes leave this decision
to MLIR so wide values can be released before a distant second read.
After dead code removal, SPIRV-Tools compacts result IDs before validation.
This keeps ID deltas small for Godot's SMOL-V and Zstandard compression.
The trace records these changes as `promoted`, `small`, `scheduled` and `remat`.
See [math modes](math.md#math-modes) for optional `fused` and `half` rewrites.
SPIRV-Tools can split function-local aggregates with up to 64 members. For
example, inlining a function that reads one field of a large scene structure
allows the optimizer to eliminate copies of the other fields. It also converts
eligible joins to `OpSelect` when both inputs are already available.

Web stages with a loop `break` skip `--ssa-rewrite` and `--merge-blocks` because
Tint can lose the scope of values at loop exits. Direct SSA remains enabled.
When converting texture arguments, Tint visits callees first so that cloning
a helper preserves its updated calls. A SPIR-V selection can also end in
`OpUnreachable` after both branches return. The WGSL writer omits the
synthetic zero return when every arm of the final `if` returns a value.
Inspect the `.spirv.mlir` dump for source locations and the final `.spv` for
`OpPhi` and `OpSelect`.

At O2 the material graph comes from the generated shader. For example, two identical
samples in one pure expression can share a result. Selecting the constant alpha in
`vec4(texture(tex, uv).rgb, 1.0).a` can remove the sample. The compiler does not assume
that bound texture data stays constant. It keeps graph sharing within an unconditional
expression and excludes mutable storage reads, calls and synchronization. It keeps
render passes separate. Eligible counted loops start at zero and run a multiple of
four iterations up to 256. The backend fully unrolls four or eight iterations and
groups longer loops in fours. It preserves the order of invocations and barriers.

Both `GODOT_LLVM_LTO=thin` and `GODOT_LLVM_LTO=full` enable inlining within each stage at O1 or higher.
Each stage is a single module, so both modes use the same shader passes.
The SPIR-V optimizer preserves bindings and specialization constants.

For profile-guided inlining, run a representative scene to normal exit, then start the editor again.

```sh
profile="$PWD/target/game.prof"
GODOT_LLVM_PROFILE_GENERATE=1 GODOT_LLVM_PROFILE_OUT="$profile" \
  "$editor" --path "$project"
GODOT_LLVM_PROFILE_USE="$profile" GODOT_LLVM_OPT_LEVEL=3 GODOT_LLVM_LTO=full \
  "$editor" --path "$project"
```

Training bypasses the shader cache. The editor records pipeline binding counts in
`game.prof.shaders` under a SHA-256 key covering the shared math mode, target
and pre-optimization MLIR module. Regenerate profiles when moving from the previous compiler. A positive
count enables inlining at O1 or higher. Stages with zero bindings use at most O1
and skip optional SPIR-V passes. Unmatched stages use the configured settings.
These counts measure CPU pipeline bindings. Use GPU timestamps for execution time.

Set `GODOT_LLVM_SHADER_TRACE=1` to see the level, bindings, fold and sharing counts,
and the status of each uncached stage. A successful stage reports `direct vulkan1.3`
or `direct vulkan1.1`. The pass log identifies the standard serializer with
`backend=spirv` and the extended serializer with `backend=spirv-ext`.
Point `GODOT_LLVM_SHADER_DUMP` at an existing empty directory. Each number matches
a stage in the trace.

| Dump | Contents |
|---|---|
| `N.before.mlir` | Imported shader graph |
| `N.mlir` | Optimized graph, still using linked metadata from glslang |
| `N.scf.mlir` | Structured control flow and eligible local storage before SROA |
| `N.ssa.mlir` | Branch results and loop arguments after promotion and optional loop optimization |
| `N.spirv.mlir` | Verified SPIR-V dialect before serialization |
| `N.spv` | Validated binary after the selected passes |

With `spirv-dis` on your path, compare the final binaries of two cold runs.

```sh
python3 scripts/measure_shader_pressure.py "$before" --csv before.csv
python3 scripts/measure_shader_pressure.py "$after" --csv after.csv
```

Match stages by the SHA-256 of `N.before.mlir` in the `source` column, including
duplicate counts. Thread scheduling can change stage numbers. The script computes
live SSA values on each control-flow edge, including loop backedges. It counts
32-bit words at block entry after the parallel phi assignments and after each
ordinary instruction. `peak` is the maximum across the stage's functions.
`live_word_steps` sums those counts without weighting them by execution frequency.

The estimate counts every component of a live composite. It excludes pointers,
opaque resources, constants and addressable storage. Drivers can split aggregates,
pack values, schedule instructions and allocate registers differently. Use a
device profiler to check physical registers and spills, and measure frame times
on the target device.

Inspect the final module with `spirv-dis N.spv`. The header identifies the LLVM MLIR
SPIR-V serializer. For a desktop or mobile stage marked `backend=spirv`, you can
also check the module before optional SPIRV-Tools passes.

```sh
mlir-translate --no-implicit-module --serialize-spirv N.spirv.mlir -o raw.spv
spirv-val --target-env vulkan1.3 raw.spv
spirv-dis raw.spv
```

For Web, use `--target-env vulkan1.1`. Stock `mlir-translate` cannot serialize
the extra operations in `spirv-ext` dumps. Inspect the editor's `N.spv` for these stages.

## Run the pathfinding test

Open `benchmarks/pathfinding/project/project.godot` in Godot 4.8 or run `python3 scripts/verify_pathfinding.py` from the repository root to build and check both scenes. Launch `target/pathfinding/relay` beside `relay.pck`. The game starts in 2D. Press **Tab** to switch between 2D and 3D, **1** or **2** to start BFS or DFS, **Space** to pause or resume and **R** to restart. The solid line marks the selected route.

Both scenes use the same map with 62 obstacles. The 2D scene uses point queries against `StaticBody2D` colliders. The 3D scene uses raycasts against `StaticBody3D` colliders. Each free tile has a `Marker2D` or `Marker3D` with links to its neighbors. The searches carry typed references to those nodes through recursive calls. A character body follows each route and stops 0.84 tiles from the second robot.

The driver checks all 125 nodes, their ordered neighbor lists and both paths against an independent traversal of the map. It rejects wall collisions and checks unreachable and coincident goals. It runs the editor first, then uses the same full-bytecode release pack for AOT and the VM. The editor and template both use `optimize=speed`. An unoptimized editor VM can exhaust its native stack on this map.

Set `GODOT_LLVM_TRACE_RECURSION=1` to see the number of frame reuses, saved continuations and peak simultaneous continuations per recursive frame group. The driver checks these counts for all three scenarios in `target/pathfinding/2d-trace.log` and `3d-trace.log` separately from timing. On the main route both searches visit 119 nodes. BFS reuses its frame 118 times. DFS saves 118 continuations and holds at most 97 at once.

### Recorded samples

The [2D samples](https://github.com/Visual-Novel-Hub/godot-llvm/blob/master/benchmarks/pathfinding/abi17-2d-macos-arm64.csv) and [3D samples](https://github.com/Visual-Novel-Hub/godot-llvm/blob/master/benchmarks/pathfinding/abi17-3d-macos-arm64.csv) use the same executable and pack with both physics modules enabled. The earlier 3D runs below used a separate pack.

The [original samples](https://github.com/Visual-Novel-Hub/godot-llvm/blob/master/benchmarks/pathfinding/abi17-macos-arm64.csv) and [samples with node frame reuse](https://github.com/Visual-Novel-Hub/godot-llvm/blob/master/benchmarks/pathfinding/abi17-nodes-macos-arm64.csv) share the same pack hash and ABI `godot-llvm/17-full`. Both runs used Godot 4.8, LLVM 23.1.7, macOS 26.6.2 arm64 on Apple M5 Pro, `optimize=speed`, generic CPU and LTO without PGO.

Each of six paired blocks alternates which mode runs first. After five warmups each search runs nine batches of 40 routes. Divide `batch_us` by `batch`, take each block's median, then take the median across blocks. Compare AOT with the VM in the same run because system load can vary between runs. This measures search and path reconstruction, excluding graph construction, movement and rendering. New runs write `samples-2d.csv` and `samples-3d.csv` in `target/pathfinding/`.

The separate [three-way comparison](https://github.com/Visual-Novel-Hub/godot-llvm/blob/master/benchmarks/pathfinding/abi17-comparison-macos-arm64.csv) uses the same pack, ABI and timing procedure. It runs each of the six possible orders once. The `position` column records the launch order within a block, starting at zero. The `previous` executable saved a continuation on every BFS step. The `current` executable includes frame reuse and the object and collection optimizations. The `vm` run uses the current executable with `GODOT_LLVM_DISABLE=1`.

## Attach editors to a release

Use `v{godot-llvm-version}-{godot-version}` for release tags. Use the package version from `Cargo.toml` and
concatenate Godot's major, minor and patch numbers without dots. Include a zero for an omitted patch.
For example, godot-llvm 0.13.0 with Godot 4.8 stable (4.8.0) gives `v0.13.0-480`.
CI checks tags on push. The manual build checks the tag against the same commit before compiling.

1. Run `python3 scripts/release_tag.py` and create a GitHub release with the printed tag.
2. Open **Actions → Build Godot editors → Run workflow** on `master`.
3. Enter the release tag and run the workflow.

Both runners build the same tagged commit. Each editor exports the sample project's Linux pack and generates native objects.
After both checks pass, the workflow uploads these archives to the existing release. A rerun replaces files with the same names.

| Archive | Contents |
|---|---|
| `godot-llvm-windows-x86_64.zip` | Windows x64 editor, console wrapper and `LLVM-C.dll`. Keep the files together. Direct3D 12 is disabled. |
| `godot-llvm-macos-arm64.zip` | Apple Silicon editor for macOS 26 or later with LLVM inside `Godot.app`. The app uses an ad hoc signature and Metal. Vulkan is disabled. |

## Build the book

Use [mdBook](https://github.com/rust-lang/mdBook) and [mdbook-mermaid](https://github.com/badboy/mdbook-mermaid).
Run Cargo installation outside this repository so Cargo can use the registry.
The repository's Cargo configuration selects vendored dependencies for the compiler.

```sh
(cd "$HOME" && cargo install --locked mdbook --version 0.5.4)
(cd "$HOME" && cargo install --locked mdbook-mermaid --version 0.17.1)
mdbook-mermaid install docs
mdbook build docs
mdbook serve docs --open
```

Edit `docs/src/` and add chapters to `docs/src/SUMMARY.md`.
The Mermaid installer writes local JavaScript assets. Git ignores these assets and `docs/book/`.
The published book serves its diagrams from the same site.

The [documentation workflow](https://github.com/Visual-Novel-Hub/godot-llvm/blob/master/.github/workflows/pages.yml) builds changes to the book on pull requests.
A push to `master` that changes the book or workflow deploys the HTML to [GitHub Pages](https://visual-novel-hub.github.io/godot-llvm/).
You can also run **Actions → Documentation → Run workflow** on `master`.
