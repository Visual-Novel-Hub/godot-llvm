# Shader optimization

The [shader compiler](shaders.md) optimizes each stage as MLIR before it writes SPIR-V.
Set `GODOT_LLVM_OPT_LEVEL` at editor launch. Higher levels include the preceding levels.
The same variable selects the LLVM level for [release scripts](optimization.md).

| Level | Work |
|---|---|
| O0 | Import, verify, promote local storage to SSA, emit and validate the stage. |
| O1 | Fold multiplication by a scalar one. |
| O2 | Share expressions and addresses, fold constant channels, hoist costly invariant arithmetic, tile small loops, simplify SPIR-V and remove dead code. |
| O3 (default) | Also inline shader helpers and remove dead functions. |

See [math modes](math.md#math-modes) for optional `fused` and `half` rewrites.

## Local values and control flow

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

Fragment shaders can use `texture(sampler, uv, bias)`. The compiler preserves
the bias as a SPIR-V image operand. It places each `OpSampledImage` in the
same block as its use, including when a conditional computes the coordinates.

## Material graph and loops

At O2 the material graph comes from the generated shader. For example, two identical
samples in one pure expression can share a result. Selecting the constant alpha in
`vec4(texture(tex, uv).rgb, 1.0).a` can remove the sample.

The compiler does not assume that bound texture data stays constant. It keeps graph
sharing within an unconditional expression and excludes mutable storage reads, calls
and synchronization. It keeps render passes separate.

Eligible counted loops start at zero and run a multiple of
four iterations up to 256. The backend fully unrolls four or eight iterations and
groups longer loops in fours. It preserves the order of invocations and barriers.

At O2 and O3 the compiler moves invariant matrix products and integer
multiplications out of a loop, together with the arithmetic that computes their
operands. The operation must be safe to execute even for zero iterations. Other
invariant arithmetic stays in the loop, because a hoisted value occupies a
register for the whole loop. On a Mali GPU that cost more than the saved work.
This pass leaves memory reads, derivatives, samples and synchronization in place.

## Small branches

At O2 and O3 the compiler can evaluate both arms of a small `if` or `?:` and
choose the results with `OpSelect`. It starts with the innermost branch, so a
short `else if` chain can become a sequence of selects. A short-circuit
`&&` or `||` with a cheap right-hand side becomes `OpLogicalAnd` or `OpLogicalOr`.

Both arms together may compute up to eight components. An addition of two
`vec3` values counts as three, and so does reading a `vec3` uniform. These are free.

- Constants, swizzles and bitcasts.
- The sign or absolute value of a floating point number.
- A product that is only added or subtracted, because the GPU can fuse both operations. A `precise` product counts in full.

An arm can read shader inputs, push constants and fields of uniform blocks.
The branch stays if an arm contains any other operation.

- Array elements in those blocks, storage buffers and images. The branch may protect the index.
- Texture samples, derivatives, subgroup operations and calls.
- Integer division, shifts and conversions from floating point, which can be undefined for the inputs of the other path.
- Matrix arithmetic and functions such as `sin` or `pow`.

Branches with early exits, `[[flatten]]` or `[[dont_flatten]]` skip this pass.
The trace records the number of converted branches as `select`.

Vulkan on macOS and iOS keeps these branches. MoltenVK 1.4.2 can otherwise skip a
texture sample or subgroup operation on some lanes. Shader exports for these
platforms follow the same rule. An imported `.glsl` file has separate macOS and iOS
variants, which also keep the branches when the game uses Metal.

## Register use

At O2 and O3 the compiler can shorten the time that wide values stay live.

- It drops unused loop arguments.
- Within a block it can delay pure arithmetic when the result is wider than the inputs that the delay keeps alive.
- It can advance a computation that frees more components than it produces. It does this after the last other use of each input counted as freed.
- It can recompute a cheap extraction, bitcast or negation at a distant second use if its inputs are still live.
- It can reuse components from the outer block. This applies if all nested uses of a narrowed vector extract components already available there. The reuse can release the original vector before a loop.

MLIR can reuse a read-only input, uniform or push constant load inside a
block. A scalar load may span four intervening operations and a `vec4` load
may span one. Constants and address calculations do not count. Calls and
nested regions end reuse. The final SPIRV-Tools passes leave this decision
to MLIR so the shader can release wide values before a distant second read.

The trace records these changes as `promoted`, `small`, `scheduled` and `remat`.

## Shader helpers

A helper with one straight-line scalar or vector output can return it as an
SSA value. An `inout` argument supplies the initial value if the body reads it
before assignment. The compiler may inline a small leaf helper after it checks the
instruction count, temporary widths and number of call sites.

Late cleanup stays within each block. Only fragment stages without partial stores to local
matrices use late access-chain conversion. A component update can keep two
full matrices live. In vertex and compute loops, extracting one component
can keep a full vector live alongside its narrower shuffle.

## SPIRV-Tools passes

SPIRV-Tools can split function-local aggregates with up to 64 members. For
example, inlining a function that reads one field of a large scene structure
allows the optimizer to eliminate copies of the other fields. It also converts
remaining joins to `OpSelect` when both inputs are already available.

After dead code removal, SPIRV-Tools compacts result IDs before validation.
This keeps ID deltas small for Godot's SMOL-V and Zstandard compression.
The SPIR-V optimizer preserves bindings and specialization constants.

Fragment stages with a loop `break` skip `--ssa-rewrite`. This pass adds a phi
for each value at each loop exit. SPIRV-Cross writes these phis as extra
variables in Metal code, which can slow a long loop. MLIR still promotes
locals to SSA before this step.

### Web stages

Web stages with a loop `break` skip `--ssa-rewrite` and `--merge-blocks` because
Tint can lose the scope of values at loop exits. Direct SSA remains enabled.

When Tint converts texture arguments, it visits callees first so that cloning
a helper preserves its updated calls. A SPIR-V selection can also end in
`OpUnreachable` after both branches return. The WGSL writer omits the
synthetic zero return when every arm of the final `if` returns a value.

## LTO and shader profiles

Both `GODOT_LLVM_LTO=thin` and `GODOT_LLVM_LTO=full` enable inlining within each stage at O1 or higher.
Each stage is a single module, so both modes use the same shader passes.

For profile-guided inlining, run a representative scene to normal exit. Then start the editor again.

```sh
profile="$PWD/target/game.prof"
GODOT_LLVM_PROFILE_GENERATE=1 GODOT_LLVM_PROFILE_OUT="$profile" \
  "$editor" --path "$project"
GODOT_LLVM_PROFILE_USE="$profile" GODOT_LLVM_OPT_LEVEL=3 GODOT_LLVM_LTO=full \
  "$editor" --path "$project"
```

Training bypasses the shader cache. The editor records pipeline binding counts in
`game.prof.shaders` under a SHA-256 key. The key covers the shared math mode, target
and pre-optimization MLIR module. Regenerate profiles when moving from the previous compiler.

| Stage in the profile | Effect |
|---|---|
| Positive count | Enables inlining at O1 or higher. |
| Zero bindings | Uses at most O1 and skips optional SPIR-V passes. |
| No match | Uses the configured settings. |

These counts measure CPU pipeline bindings. Use GPU timestamps for execution time.

## Trace a stage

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

Inspect the `.spirv.mlir` dump for source locations and the final `.spv` for
`OpPhi` and `OpSelect`.

## Compare live values

With `spirv-dis` on your path, compare the final binaries of two cold runs.

```sh
python3 scripts/measure_shader_pressure.py "$before" --csv before.csv
python3 scripts/measure_shader_pressure.py "$after" --csv after.csv
```

Match stages by the SHA-256 of `N.before.mlir` in the `source` column, including
duplicate counts. Thread scheduling can change stage numbers.

The script computes live SSA values on each control-flow edge, including loop backedges. It counts
32-bit words at block entry after the parallel phi assignments and after each
ordinary instruction. `peak` is the maximum across the stage's functions.
`live_word_steps` sums those counts without weighting them by execution frequency.

The estimate counts every component of a live composite. It excludes pointers,
opaque resources, constants and addressable storage. Drivers can split aggregates,
pack values, schedule instructions and allocate registers differently. Use a
device profiler to check physical registers and spills. Measure frame times
on the target device.

## Inspect the final module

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
