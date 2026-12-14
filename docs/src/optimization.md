# LTO and profiling

Measure the default release build first. Link-time optimization (LTO) can help when a hot loop calls a function in another script.
Profile-guided optimization (PGO) can help when dynamic operations frequently receive the same types.
You can enable either option independently. Both default to off.

## Merge script modules

Use the [desktop paths](desktop.md). For LTO alone, run the following export and repeat the usual template build.

```sh
GODOT_LLVM_LTO=1 "$editor" --headless --path "$project" \
  --export-pack "$preset" "$game.pck"
```

Rust merges the script bitcode in memory before O2. Each target with native code gets one object.
Older files can remain in the output directory. SCons reads the current manifest.

## Train a release build

The next example uses LTO and PGO on macOS or Linux.
For PGO alone, omit `GODOT_LLVM_LTO=1` from both exports.

1. Export an instrumented pack. Link a separate training executable.

```sh
profile="$out/$platform/training.prof"
train="$out/$platform/train"
GODOT_LLVM_LTO=1 GODOT_LLVM_PROFILE_GENERATE=1 \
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
GODOT_LLVM_LTO=1 GODOT_LLVM_PROFILE_USE="$profile" \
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
