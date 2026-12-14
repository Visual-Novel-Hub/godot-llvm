# Build settings

## Profiles

Keep the export command, generated directory and SCons target consistent.

| Setting | Release | Debug |
|---|---|---|
| First export | `--export-pack` | `--export-pack-debug` |
| Last directory | `release` | `debug` |
| SCons `target` | `template_release` | `template_debug` |
| Custom template | `custom_template/release` | `custom_template/debug` |
| Final package | `--export-release` | `--export-debug` |
| LLVM passes | O2 | O0 with local simplifications |

## Project and preset

| Setting | Default | Effect |
|---|---|---|
| `godot_llvm/export/enabled` | `true` | The project runs the AOT exporter. |
| `godot_llvm/export/generated_directory` | `res://.godot/godot-llvm` | The exporter stores link inputs here. |
| `godot_llvm/<arch>/cpu` | `generic` | The preset selects an explicit LLVM CPU. Empty names and `native` cause errors. |
| `godot_llvm/<arch>/features` | Empty | The preset provides LLVM target features. |

Pass the absolute leaf directory as `godot_llvm_generated` when you build a template.
For a custom CPU or features, pass the same values as `godot_llvm_cpu` and `godot_llvm_features`.
Set engine C++ flags separately. Use the same precision for both builds.

## Export files

For example, the Linux preset writes these files under `.godot/godot-llvm/linuxbsd/x86_64/release/`.

- `bindings.gen.cpp` declares native symbols and maps script functions to their adapters.
- `godot_llvm.objects` identifies the current build. Lines 1–7 give the platform, architecture, target, LLVM triple, CPU, features and ABI.
- The remaining lines list object files. Windows uses `.obj`. Other targets use `.o`.

Line 6 can be empty. Preserve it when you inspect the manifest.
Use only the listed files. The directory can contain objects from earlier exports.

## Environment variables

| Stage | Variable | Purpose |
|---|---|---|
| Editor build | `LLVM_SYS_231_PREFIX` | Directory with `bin/llvm-config` and LLVM 23.1 |
| Editor build | `GODOT_LLVM_CLANG` | Absolute path to `clang++` 23 |
| Test build | `JOBS` | Limits parallel jobs in `verify.py` |
| Release export | `GODOT_LLVM_LTO=1` | Merges script modules before optimization |
| Release export | `GODOT_LLVM_PROFILE_GENERATE=1` | Adds training counters |
| Training run | `GODOT_LLVM_PROFILE_OUT` | File for counters at normal exit |
| Release export | `GODOT_LLVM_PROFILE_USE` | File with matching training data |
| Game | `GODOT_LLVM_TRACE=1` | Prints native returns and unbound methods |
| Game | `GODOT_LLVM_TRACE_BINDINGS=1` | Prints bindings and adds qualified names to return traces |
| Game | `GODOT_LLVM_DISABLE=1` | Runs the same pack on the VM |

See [LTO and profiling](optimization.md) for a complete training run.
