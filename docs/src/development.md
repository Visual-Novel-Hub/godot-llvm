# Tests and documentation

## Choose a check

Run the commands from the repository root with the [host tools](build-from-source.md#2-install-the-host-tools).

| Command | What it checks |
|---|---|
| `cargo fmt --all -- --check` | Rust formatting |
| `cargo test --locked --offline` | LLVM IR, frame behavior and object emission |
| `cargo clippy --locked --offline --all-targets -- -D warnings` | Rust diagnostics |
| `python3 scripts/verify_shader_ir.py "$editor" --driver metal --strict --subgroups --optimizations` | Metal rendering and compute readback with glslang and LLVM |
| `python3 scripts/verify.py` | Debug and release games on Apple Silicon or Linux x86-64, stale packs, Android ELF and WebAssembly objects |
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
builds an LLVM-enabled editor on macOS for every push and pull request.
It requires a Metal device running Forward+. The test compares rendered pixels and compute results,
checks SPIR-V 1.6 and strict rejection, and exercises subgroups, O0 through O3, LTO and shader PGO.
The job prints the device name and saves the individual runs in the `metal-shader-logs` artifact.

## Compile shader stages with LLVM

Set `GODOT_LLVM_SHADER_IR=1` when building an editor to enable the experimental shader compiler.
The default build and export templates use the existing shader path.
The experiment needs bundled glslang, LLVM 23.1 with the SPIRV target and `llc`, and SPIRV-Tools' `spirv-opt` and `spirv-val`.
The build looks for SPIRV-Tools on `PATH` and then in `target/spirv-tools/bin`.
Keep the executables at their build-time paths. They are also the recovery path for an
unavailable shader worker.

Run this example on Apple Silicon with Metal and a GPU.

```sh
GODOT_LLVM_SHADER_IR=1 python3 scripts/build.py platform=macos arch=arm64 target=editor vulkan=no metal=yes
engine=$(python3 scripts/build.py --prepare | tail -1)
editor="$engine/bin/godot.macos.editor.arm64"
python3 scripts/verify_shader_ir.py "$editor"
```

After linking GLSL, glslang hands its `TIntermediate` tree to the LLVM frontend.
Each supported vertex, fragment or compute stage becomes a whole LLVM module.
For SPIR-V 1.6, as requested by Godot's Metal renderer, the target triple is
`spirv1.6-unknown-vulkan1.3`. Both versions matter. With LLVM 23.1.7 the unversioned
`spirv-unknown-vulkan1.3` still emits SPIR-V 1.4. The compiler checks the version in the
binary header after `llc` and again after `spirv-opt` when optimization runs.
Vulkan 1.3 is the SPIR-V tool environment. The rendering driver still runs on Metal.

The renderer selects the maximum SPIR-V version. When baking Vulkan shaders, the
editor uses the export destination's request even if it runs on Metal.

| Renderer request | LLVM 23.1.7 target | Final validation environment |
|---|---|---|
| 1.6 (Metal) | `spirv1.6-unknown-vulkan1.3` | `vulkan1.3` |
| 1.5 (D3D12) | `spirv1.5-unknown-vulkan1.2` | `vulkan1.2` |
| 1.4 | `spirv-unknown-vulkan1.2` | `vulkan1.2` |
| 1.3 (Vulkan) | `spirv1.5-unknown-vulkan1.2` | `vulkan1.1` |

Godot 4.8's Vulkan shader container requests SPIR-V 1.3 for ordinary raster and compute
stages. LLVM 23 uses SPIR-V 1.5 as an intermediate to support subpass inputs.
After optimization the compiler restricts entry point interfaces to inputs and outputs,
expands scalar conditions for vector selects and preserves signed storage image types.
For a logical copy of a fixed array it extracts elements using the source type and
reconstructs the destination array. This also handles nested arrays whose block
and local types differ at several levels due to `ArrayStride`. It validates the result with
`spirv-val --target-env vulkan1.1`. The device can run a newer Vulkan version.
Requests below 1.3 use glslang or return a diagnostic in strict mode.
Godot skips re-spirv for LLVM modules because its second optimization can drop
definitions still referenced by the shader. Vulkan handles specialization constants.

The frontend runs scalar replacement of aggregates (SROA) without enabling fast math.
For simple layouts it can use InstCombine, SimplifyCFG and EarlyCSE. For nested buffer layouts
it preserves the typed access chains that Vulkan needs, including field zero at offset zero.
The frontend uses returns, loop continuations and shared exits to decide when to run StructurizeCFG.
Stages with texture gathers skip SimplifyCFG. A function with a single switch and no other
conditional branches can keep its `OpSwitch`. Before running StructurizeCFG on a function
that mixes a switch with other branches, the compiler lowers the switch to binary branches.
This avoids undefined branch conditions in LLVM 23. The compiler checks the conditions again
before sending the module to `llc`.

At O2 and O3, the compiler can keep helpers separate in loops with descriptor access
and in shaders that perform texture gathers.
If all callers pass the same descriptor, the compiler binds it inside the helper and removes
the unused parameter. This avoids duplicating a complete texture filter at every call site.
Varying descriptors still require inlining. A helper called once with a structure by value
can be inlined so that unused fields disappear before instruction selection.
The compiler keeps separate merge targets for early `continue` statements and preserves the
loop increment. When both arms of a selection return a value, a local phi node can join them.
The compiler can select between short, pure expressions without speculating writes, texture
samples or dynamic array accesses.
For a short-circuit expression with a pure right operand, it can emit `OpLogicalAnd` or
`OpLogicalOr`. LLVM `freeze` keeps a skipped operand from propagating poison into the result.
An expression with a side effect, such as an increment, still runs only on its original path.

At O3 a separate LLVM IR pass handles fragment filters that search along multiple directions.
For example, FXAA can stop on one side of an edge while continuing on the other.
On the stopped side, the shader keeps both the last coordinate and the filtered texel.
If the initial sample and every loop update use the same expression, reading the unchanged
coordinate at the same explicit LOD gives the cached value. The pass checks both incoming
edges of the loop, including the condition that preserves each coordinate.
It can then issue two independent reads in one block and drop the branches around the reads.
This trades extra reads on stopped lanes for less divergent control flow.

The pass requires at least two matching reads in one structured loop. It excludes implicit
LOD, storage images, storage buffers, volatile access and side effects in either arm.
The compiler can inline small scalar math helpers and rotate the filter loop.
It preserves typed access paths when the filter loads a nested push constant.
Look for `cached samples` in the pass trace. This optimization works with LTO disabled.

The editor emits bitcode for the [LLVM SPIR-V target](https://llvm.org/docs/SPIRVUsage.html)
and keeps textual IR for diagnostic dumps. Code generation runs in a separate process at
the equivalent of `llc -O0 -filetype=obj`. A fatal error in this target can terminate that
process while the editor continues running.

On macOS, the editor build also produces `bin/godot-llvm-shader.macos.editor.<arch>`.
The editor starts up to eight of these processes on demand and sends them bitcode over
local sockets. Requests use the next available process and a fresh LLVM context.
An installation with the C optimizer
API and both SPIRV-Tools dynamic libraries alongside the tools can also run the optimizer
and validator in these processes. The build checks their install names with `otool`.
If they are missing or still contain package placeholders, only LLVM runs in the workers.
If a worker exits, the editor runs the corresponding command-line tool on the original
input. Set `GODOT_LLVM_SHADER_WORKER=0` to use only the
command-line tools, or `GODOT_LLVM_SHADER_WORKER=llc` to reuse processes for LLVM alone.
Other hosts use the command-line tools.

With `GODOT_LLVM_SHADER_TRACE=1`, each successful startup prints `godot-llvm worker ready`.
On macOS, `verify_shader_ir.py --optimizations` checks worker startup and compares O2
SPIR-V binaries and GPU results with the command-line tools. Setting
`GODOT_LLVM_SHADER_WORKER=0` skips this comparison.

Within one editor process, shader workers can reuse successful results from `llc`, `spirv-opt` and
`spirv-val`. The cache key includes the tool path, arguments, target version and exact input bytes.
Validation applies to the final binary for the requested Vulkan environment. A changed binary or
target needs its own validation. The cache holds up to 4,096 entries with at most 32 KiB of output
per entry. Restart the editor after replacing a tool in place.

The generated binary can need additional processing before Vulkan validation.

- For GLSL builtins that the LLVM 23 Vulkan target labels with the OpenCL instruction set,
  the frontend corrects the import for the operations requested by that stage.
  It also keeps the integer exponent returned by `frexp` signed for Metal.
- For operations missing from the Vulkan target interface, LLVM optimizes typed calls.
  The frontend resolves the remaining imports to core SPIR-V operations. For matrix instructions
  it converts arrays of columns to `OpTypeMatrix` at the operation boundary. Function signatures
  and buffer storage retain their original layout.
- For a combined sampler such as `sampler2D`, the frontend supplies two LLVM handles at the same set and binding.
  Only these bindings go through `spirv-opt --convert-to-sampled-image`. The editor removes the redundant sampler
  declarations and keeps unused resources that Godot needs for reflection. A combined binding
  with no remaining reads is declared directly as `spirv.SampledImage` with the image type parameters.
  Separate bindings stay separate.
- Constant indices reconstructed from byte offsets can introduce a requirement for 64-bit integers.
  The optimizer uses 32-bit constants for access-chain indices that fit. Other uses stay intact.
  After dead code elimination the editor drops unused integer capabilities, including ones from
  descriptor names stored as byte strings.
- The editor fixes signed texture offsets for Metal, selects the sample operand for multisample fetches,
  and removes the extra block wrapper around storage buffers with a header and a runtime array.
- LLVM 23 leaves `__spirv_ImageTexelPointer` as an import. For supported image atomics the editor resolves
  that call to `OpImageTexelPointer` and sets image memory semantics on the atomic instructions.
  Compare-exchange uses a typed call with memory side effects. This avoids an LLVM 23 pointer
  legalization failure with `cmpxchg` and preserves the previous value on both outcomes.
- The two scalar LLVM LOD intrinsics each compute a vector. When both use the same descriptors
  and coordinates in one basic block, the optimizer can reuse a single `OpImageQueryLod`.
- On Metal, subgroup results must stay in the block where the participating lanes executed the
  instruction. The frontend adds `OpCopyObject` after optimization to prevent SPIRV-Cross from
  moving a shuffle into a divergent conditional expression.

At O2 and O3 the editor also runs selected SPIRV-Tools passes to simplify branches, remove
redundant instructions, hoist loop invariants and eliminate dead vector components. The optimizer preserves bindings
and specialization constants. The editor compares descriptor sets, bindings, combined sampler types and array lengths with the linked stage.
The optimizer uses the intermediate target environment. For SPIR-V 1.6 the editor
runs `spirv-val --target-env vulkan1.3` on the final binary before handing it to Godot.

After the LLVM passes, the editor checks vertex and fragment functions for exits shared by
several branches. If at least three branches enter a block and at least two are conditional,
the editor can run StructurizeCFG on that function before calling `llc`. This handles nested
selections that SimplifyCFG merged. Look for `shared exit` in the pass trace.

If validation or the binding check fails, the frontend retries once from the original tree. It drops optional
interprocedural passes or retries with the more conservative control-flow pipeline for loops.
Other stages can retry with a different control-flow strategy. A failure in `llc` can
also trigger this retry for a structured module or a module with interprocedural passes.

The frontend derives LLVM types from glslang declarations. Constants, local variables, function arguments
and buffer values share the same logical structure type within a module. A separate mapping records
physical field indices for each declaration, packing convention and matrix order. It uses glslang's
alignment and stride calculations for both reads and writes. A shader can copy a nested structure
from a `std140` uniform array to a `std430` storage array and update an individual field by index.
Supported blocks include push constants, fixed storage blocks and storage buffers
with a trailing runtime array. Explicit 8-bit integers, 16-bit integers and half floats
keep their byte widths, including a scalar after a three-component vector. The frontend
distinguishes narrow storage from arithmetic. A padded array element or matrix column
must fit in four physical lanes. Eight-bit storage needs SPIR-V 1.5 or later here.

The frontend also handles branches, loops, switches, specialization constants, matrix operations,
shared workgroup memory, barriers and selected subgroup reductions. It maps separate textures and samplers,
fixed descriptor arrays and storage images with explicit formats to LLVM resource types.
Supported operations include sampling with gradients or explicit LOD, depth comparisons, gathers,
multisample fetches, image loads and stores, and queries for dimensions, mip levels, LOD and sample
counts. Fragment shaders can read input attachments with `subpassLoad`, including
an explicit sample for multisampling. The compiler also supports local 8-bit and 16-bit
integers and explicit FP16 vectors and matrices. It keeps ordinary floats at full precision.
Integer atomics cover add, min, max,
AND, OR, XOR, exchange and compare-exchange on 32-bit shared and storage buffer values, and on
single-sample `r32ui` 2D and 3D images without array layers. A directly bound image can share a
descriptor across atomic and ordinary accesses. The compiler preserves `coherent` on storage
images and treats reads and writes as memory operations. It also supports `volatile` on atomic images.
On devices without the required storage image atomics, FSR 2 can use a `coherent`
storage buffer for depth reconstruction. The compiler supports direct loads, stores
and integer atomics on a single runtime array of 32-bit integers in such a buffer.

Floating-point vector `dot` lowers to `OpDot` through `llvm.spv.fdot`. On SPIR-V 1.6
the explicit GLSL integer dot builtins produce `OpSDot`, `OpUDot`, `OpSUDot` or their
saturating accumulate variants. They accept 8-, 16- and 32-bit vector elements and
packed 4×8 inputs with 32-bit results. Hardware acceleration depends on the device.
Other native operations include
`cross`, `reflect`, `refract`, `faceforward`, vector `distance`, `mix`, `step`, `smoothstep`,
`fract`, `inversesqrt`, `min`, `max`, `clamp`, `mod`, `modf`, `frexp` and `ldexp`.
At O2 and O3 the frontend can assemble vectors with `OpCompositeConstruct` and update a swizzle
with `OpVectorShuffle`, including a write that reorders components of the same vector.
Matrix products, outer products and transpose use core instructions. Determinant and inverse
use GLSL.std.450. The frontend also handles normalized packing, bit-field extraction and insertion,
fine and coarse derivatives, subgroup votes, ballots, shuffles, quad operations and reductions.
A broadcast of the result of a subgroup reduction can use that result directly.

For SPIR-V 1.6 the frontend emits `llvm.spv.discard` directly at the source branch.
LLVM lowers it to `OpDemoteToHelperInvocation` and the lane continues as a helper.
Explicit `demote` follows the same path. Reads of the helper flag are volatile
so the shader can observe a change after demotion. `terminateInvocation` emits
`OpTerminateInvocation` and ends the block.
The older path isolates the terminating `OpKill` in a separate function so that LLVM
can simplify the caller without removing the discard path.

## Shader optimization

The [strict project setting](settings.md#strict-mode) also controls the experimental shader backend.
By default, unsupported stages, debug SPIR-V requests and compilation or validation failures use glslang's
SPIR-V generator. Examples include arrays of combined descriptors and row-major matrices in blocks.
With `godot_llvm/export/strict=true` the same cases produce an empty bytecode
array and a stage-specific compile error. glslang still parses and links the GLSL source.
In normal mode, set `GODOT_LLVM_SHADER_IR=0` to use glslang for the whole run.
The renderer separates cached shaders by backend, strictness, optimization level, LTO and profile digest.

Set `GODOT_LLVM_OPT_LEVEL` at editor launch. O0 keeps required lowering and control-flow cleanup.
O1 adds dead code elimination. O2 enables InstCombine and EarlyCSE for compatible layouts.
At O2 and O3, eligible fragment shaders that use sine and cosine can fully unroll loops of up to
eight iterations. This lets LLVM evaluate the angles of a fixed sampling pattern at compile time.
The `loop-unroll` trace indicates that LLVM considered the loop. Check the optimized IR or SPIR-V
to see which operations remain. O3 also allows optional helper inlining. The SPIR-V target still
runs at `llc -O0` because machine optimization
can invalidate structured control flow. Required passes for resource access and early returns run at all levels.

Each linked shader stage already occupies a single LLVM module. At O1 or higher, `GODOT_LLVM_LTO=1` runs
interprocedural constant propagation and inlining within eligible stages. The compiler keeps stages separate.
The LTO inliner skips loops, shared merges, multiple exits and specialization constants.

For profile-guided inlining, run a representative scene to normal exit, then start the editor again.

```sh
profile="$PWD/target/game.prof"
GODOT_LLVM_PROFILE_GENERATE=1 GODOT_LLVM_PROFILE_OUT="$profile" \
  "$editor" --path "$project"
GODOT_LLVM_PROFILE_USE="$profile" GODOT_LLVM_OPT_LEVEL=3 GODOT_LLVM_LTO=1 \
  "$editor" --path "$project"
```

Training bypasses the renderer shader cache. The editor records nonredundant render and compute pipeline
bindings in `game.prof.shaders`, separate from the GDScript counters in `game.prof`. Both variables take the
base path. The default training output is `user://godot-llvm.prof.shaders`. Each row associates a SHA-256
hash of the input LLVM IR with a binding count. Matching stages use the count to set the inlining threshold.
Stages with zero bindings skip optional interprocedural passes. New or changed stages keep the configured defaults.
Bind counts measure pipeline use on the CPU.
They do not measure GPU execution time or individual branches inside shaders.

Set `GODOT_LLVM_SHADER_TRACE=1` to log each stage and fallback reason.
The pass trace shows the level, LTO setting, binding count (`-1` for no match) and LLVM pipeline.
`direct structured` means the first attempt succeeded with the structured control-flow pipeline.
The pipeline can restrict StructurizeCFG to functions with multiple exits.
A `direct retry` stage succeeded on the second LLVM attempt. Only `fallback` uses glslang's SPIR-V generator.
Point `GODOT_LLVM_SHADER_DUMP` at a fresh existing directory to inspect `N.before.ll`, `N.ll` and accepted `N.spv` files.
The number matches the trace for that run. Cached shaders bypass compilation.

The verification script disables shader caching in its test project, runs both paths on the same GPU
and compares a triangle and a Godot canvas material pixel for pixel. It checks the target triple,
SPIR-V version, generator IDs and discarded columns of the triangle. On Metal it also verifies
demotion, termination, integer dot saturation, attachment indices and the byte layout of
narrow storage. It checks `OpDot` and counts arithmetic instructions
in the test fragment. It also checks for `OpSwitch` in the compute shader.
It compares 4096 GPU results against a CPU implementation and exercises a deliberate glslang fallback.
A compute shader checks native opcode selection and reads numeric results back from the GPU.
Another shader reads nested structures, uses `DirectionalLightData` from the prepared Godot source tree,
and checks SPIR-V array strides and GPU results for both packing conventions. It copies a structure with
a 128-byte uniform stride into a storage array with a 96-byte stride and verifies the fields after readback.
One check reads two different layers through a shared gather function. At O2 and O3 without a
usage profile, the two calls should share a single `OpImageGather` instruction.
A branch test checks native logical instructions and counts increments on conditional paths.
A fragment test compares an edge search with a CPU reference and checks direct and nested
push constants. It also checks that changing the retained coordinate, the initial value,
the LOD mode or the ability to write images prevents the transformation.
Further compute shaders test texture descriptor arrays, combined samplers, matrix inversion,
workgroup synchronization and storage image reads and writes. The tests also check 16-bit integer
and floating-point arithmetic, nested branches with multiple `continue` statements, atomic updates
of buffers and both outcomes of compare-exchange. Both compilers must emit `OpImageTexelPointer`
and the expected atomics for a 3D storage image. The test dispatches that shader and checks
eight values when the device supports atomic operations on `R32_UINT`. Otherwise it reports
`Atomic image SPIR-V only`. The buffer atomics and ordinary storage image readbacks remain mandatory.
Pass `--strict` to test an isolated strict project. The row-major block must return a diagnostic with no bytecode,
and every supported stage must use LLVM. Pass `--optimizations` to exercise all four levels,
training, profile use with LTO and a separate O3 run without LTO or a profile.
On a GPU with subgroup basic, vote, ballot, shuffle, relative shuffle, arithmetic and quad support,
add `--subgroups` to validate these instructions and read back 64 results. For example, to check
strict mode at O3 without LTO or a training profile, run

```sh
GODOT_LLVM_OPT_LEVEL=3 GODOT_LLVM_LTO=0 GODOT_LLVM_PROFILE_GENERATE=0 GODOT_LLVM_PROFILE_USE= \
  python3 scripts/verify_shader_ir.py "$editor" --strict --subgroups
```

The total stage count includes engine variants and can differ between devices and builds.
The GPU driver chooses the machine instructions for `OpSwitch`. This check measures neither GPU time nor native jump tables.
Inspect `target/shader-ir-0.log`, `target/shader-ir-1.log` and the dump directory the script prints.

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
For example, godot-llvm 0.8.0 with Godot 4.8 stable (4.8.0) gives `v0.8.0-480`.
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
