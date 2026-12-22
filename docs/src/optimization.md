# LTO and profiling

This chapter covers the GDScript compiler, which uses LLVM. The shader compiler uses MLIR and has its own [passes and profiles](shader-optimization.md).

Measure the default release build first. Link-time optimization (LTO) can help when a hot loop calls a function in another script.
Profile-guided optimization (PGO) can help when dynamic operations frequently receive the same types.
You can enable either option independently. Both default to off.

## Merge script modules

Use the [desktop paths](desktop.md). For LTO alone, run the following export and repeat the usual template build.

```sh
GODOT_LLVM_LTO=full "$editor" --headless --path "$project" \
  --export-pack "$preset" "$game.pck"
```

| `GODOT_LLVM_LTO` | Release export |
|---|---|
| `off` (default) or `0` | Optimize each script independently. |
| `thin` | Run LLVM’s ThinLTO passes with a script symbol index. Import definitions from directly referenced scripts for inlining. Keep one object per script with native code. |
| `full`, `on` or `1` | Merge script bitcode before optimization and emit one object per target with native code. |

Release exports default to O3. Set `GODOT_LLVM_OPT_LEVEL` to `0`, `1`, `2` or `3` to select the LLVM pass pipeline and machine optimization level.
Debug exports stay at O0 with LTO disabled.
Older files can remain in the output directory. SCons reads the current manifest.

With LTO, LLVM can inline [direct calls](runtime.md#calls) across script files and evaluate whole chains with constant inputs. For example, put the following functions in `res://numbers.gd`.

```gdscript
extends RefCounted

static func add(a: int, b: int) -> int:
    return a + b

static func add_four(a: int) -> int:
    return add(a, 4)
```

In a second script, LLVM can reduce the body of `answer` to `return 7`.

```gdscript
extends RefCounted
const Numbers = preload("res://numbers.gd")

static func answer() -> int:
    return Numbers.add_four(3)
```

Calls within a single file already share an LLVM module in release builds. LLVM decides which calls to inline. These optimizations do not change the rules for GDScript `const` declarations.

## Train a release build

The next example uses LTO and PGO on macOS or Linux.
For PGO alone, omit `GODOT_LLVM_LTO=full` from both exports.

1. Export an instrumented pack. Link a separate training executable.

```sh
profile="$out/$platform/training.prof"
train="$out/$platform/train"
GODOT_LLVM_LTO=full GODOT_LLVM_PROFILE_GENERATE=1 \
  "$editor" --headless --path "$project" --export-pack "$preset" "$train.pck"
python3 scripts/build.py platform="$platform" arch="$arch" target=template_release \
  godot_llvm_generated="$dir"
cp "$engine/bin/godot.$platform.template_release.$arch" "$train"
```

2. Play a representative scene. Exit normally so the game writes the counters.

```sh
GODOT_LLVM_PROFILE_OUT="$profile" "$train"
head "$profile"
```

The runtime records branch counts and operand type pairs in functions with a Godot frame.
When it collects data, it overwrites the profile on exit.
The [first line](https://github.com/Visual-Novel-Hub/godot-llvm/blob/master/src/profile.rs) contains the project fingerprint. Each remaining line contains `site value count`.

3. Export with the profile. Relink the final game.

```sh
GODOT_LLVM_LTO=full GODOT_LLVM_PROFILE_USE="$profile" \
  "$editor" --headless --path "$project" --export-pack "$preset" "$game.pck"
python3 scripts/build.py platform="$platform" arch="$arch" target=template_release \
  godot_llvm_generated="$dir"
cp "$engine/bin/godot.$platform.template_release.$arch" "$game"
```

The compiler passes branch weights to LLVM and checks frequent types first.
It retains the original type checks and fallback paths.
Measure only the final game. The training build locks its counters.

The exporter rejects stale profiles and simultaneous generation and use.
After a script or ABI change, repeat training.

## Find remaining Variant operators

Use the [desktop paths](desktop.md) to export and link a diagnostic release build. Build the editor and template from the same revision so the template includes the profiling entry point. Set the output path when running the game.

```sh
GODOT_LLVM_PROFILE_BINARY=1 "$editor" --headless --path "$project" \
  --export-pack "$preset" "$game.pck"
python3 scripts/build.py platform="$platform" arch="$arch" vulkan="$vulkan" target=template_release \
  godot_llvm_generated="$dir"
cp "$engine/bin/godot.$platform.template_release.$arch" "$game"
GODOT_LLVM_BINARY_OUT="$game.tsv" "$game"
```

Each row counts executions of the general frame binary operator for a particular site, operand type pair and fallback reason. The report includes the script path, qualified method, statement line, operator and actual left and right types. The site number distinguishes multiple operators on one line within an export. Site numbers can change after another export. Compiler-generated comparisons in a `match` can share a source line.

| Reason | Meaning |
|---|---|
| `unsupported_pair` | The compiler could not lower the operator with the predicted operand types. Actual types can differ. |
| `result_type`, `destination` | The predicted result conflicts with the requested type or destination. |
| `isolated_dynamic` | The target used a runtime call for an isolated operation. |
| `operand_guard`, `temporary_guard`, `output_guard`, `return_guard` | An operand or cached value was unavailable, or a temporary, output or return slot required the engine. |
| `field_guard`, `receiver_guard`, `lookup_guard`, `packed_guard` | A checked field, receiver, dictionary or packed array access required the engine. |
| `arithmetic_guard`, `null_guard`, `string_guard` | An arithmetic safety check or a specialized null or string operation declined the operands. |

If a guard fails, the frame replays the expression chain in source order. All binary operators replayed in that chain report the triggering guard. The runtime writes the file on normal shutdown when samples exist. Give concurrent processes separate output files. This report is independent of PGO training data. Export again without the diagnostic flag before measuring execution time.
