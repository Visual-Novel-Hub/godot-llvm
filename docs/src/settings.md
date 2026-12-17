# Build settings

## Graphics options

| When | Setting | Effect |
|---|---|---|
| Editor build | `webgpu=yes` | Adds the [WebGPU shader baker](web.md#bake-shaders-in-the-editor). |
| Editor build | `GODOT_LLVM_SHADER_IR=1` | Adds the [MLIR shader backend](gpu.md#mlir-stages-and-limits). |
| Editor launch | `GODOT_LLVM_SHADER_IR=0` | Selects glslang in normal mode. Strict mode takes precedence. |
| Editor launch | `GODOT_LLVM_SHADER_TRACE=1`, `GODOT_LLVM_SHADER_DUMP` | Trace shader compilation and write [stage files](development.md#shader-optimization) to an existing directory. |
| Web template build | `webgpu=yes`, `opengl3=yes` | Include WebGPU and WebGL 2. Both default to on for Web. |
| Web export | `--webgpu-method mobile` or `--webgpu-method forward_plus` | Select a renderer for [one export](web.md#choose-the-webgpu-renderer-for-one-export). |
| Project | `rendering/driver/webgpu/automatic_quality=false` | Keep original [SSAO and glow settings](web.md#frame-pacing-and-large-viewports) on large viewports. |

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
| `godot_llvm/export/full_bytecode` | `false` | Keeps every VM body for comparisons with native execution. |
| `godot_llvm/export/strict` | `false` | Requires native functions and removes the GDScript interpreter from the template. |
| `godot_llvm/export/generated_directory` | `res://.godot/godot-llvm` | The exporter stores link inputs here. |
| `godot_llvm/<arch>/cpu` | `generic` | The preset selects an explicit LLVM CPU. Empty names and `native` cause errors. |
| `godot_llvm/<arch>/features` | Empty | The preset provides LLVM target features. |

Pass the absolute leaf directory as `godot_llvm_generated` when you build a template.
For a custom CPU or features, pass the same values as `godot_llvm_cpu` and `godot_llvm_features`.
Set engine C++ flags separately. Use the same precision for both builds.

## CPU features

Set `GODOT_LLVM_FEATURES` before [exporting the pack and linking the template](desktop.md).
Keep the same value for both steps and any final package export. It affects the AOT GDScript objects.
An unset or empty variable keeps the preset settings.

| Shell command | Effect |
|---|---|
| `export GODOT_LLVM_FEATURES=native` | LLVM uses the CPU model and features of the machine running the editor. This replaces both preset values. |
| `export GODOT_LLVM_FEATURES='+avx2,+fma,-avx512f'` | Replace the feature list for an x86-64 export and keep the preset CPU. |
| `export GODOT_LLVM_FEATURES='+crc,+aes'` | Replace the feature list for an ARM64 export and keep the preset CPU. |
| `unset GODOT_LLVM_FEATURES` | Return to the preset for subsequent builds. |

Use comma-separated LLVM flags without spaces. The list applies to every selected architecture.
Omit `godot_llvm_features` when linking with the variable set. Pass `godot_llvm_cpu` only for an explicit list with a custom preset CPU.
For Web, the exporter still appends the [thread settings](web.md).

Use `native` for a single architecture matching the editor. Line 5 of the manifest records `native:<cpu>`.
Line 6 lists any extra flags detected by LLVM and can be empty. Linking on another machine preserves the export CPU.
Only run the game on CPUs that support the selected instructions. For distribution across different CPUs, keep a compatible baseline.

## Execution modes

Every AOT template includes class declarations, fields, constants, signals and function metadata. The PCK keeps resource UIDs and global class names. It omits the selected `.gd` files, token buffers and script remaps. Script paths and literal strings can still be visible in the game.

| Build | VM in template | Linked bytecode |
|---|---|---|
| Default | Yes | Only functions without a native body |
| Strict | No | None |
| Full bytecode | Yes | Every function |

Leave both switches off for the default build. In `project.godot`, place the chosen switch under the existing `[godot_llvm]` section or create that section. Enabling both switches stops the export.

Keep AOT enabled, export the pack and relink each template. SCons reads the mode from line 7 of the manifest. Switching modes changes the fingerprint, so repeat both steps and collect a new training profile if you use PGO. All linked templates stop at startup if the pack fingerprint is missing or mismatched.

Save built-in GDScripts as external `.gd` files. Include all referenced scripts in the preset. The exporter rejects built-in scripts and precompiled `.gdc` inputs. For a standard Godot export, turn off both mode switches and set `godot_llvm/export/enabled` to `false`.

Godot resolves `load()`, `preload()`, autoloads and scene references by the original script path. Reading an exported script returns empty source. Linked classes cannot be recompiled. The default and full-bytecode templates still support creating new scripts at runtime.

## Strict mode

```ini
[godot_llvm]
export/strict=true
```

The exporter stops if any function needs the VM. Look for its name, line and reason in the export log. Both typed and frame-based native bodies are valid. The template disables runtime compilation with `GDScript.reload()`. The editor still uses the VM.

An editor built with `GODOT_LLVM_SHADER_IR=1` also applies this setting to [shader compilation](development.md#shader-optimization).
In strict mode a failed shader stage returns a compilation error and no SPIR-V. The setting takes precedence over
the diagnostic runtime override `GODOT_LLVM_SHADER_IR=0`. Editors built without the experimental backend
and export templates retain their usual shader compiler.

## Full bytecode

```ini
[godot_llvm]
export/full_bytecode=true
```

Run the resulting game normally for native execution. Set `GODOT_LLVM_DISABLE=1` to run the same game entirely on the VM. Only this build accepts that switch. Compare the results using the [troubleshooting guide](troubleshooting.md).

## Export files

For example, the Linux preset writes these files under `.godot/godot-llvm/linuxbsd/x86_64/release/`.

- `bindings.gen.cpp` contains the native entry table and a compressed archive of class metadata and any retained VM bodies.
- `godot_llvm.objects` identifies the current build. Lines 1–7 give the platform, architecture, target, LLVM triple, CPU, features and ABI (`godot-llvm/17`, `godot-llvm/17-strict` or `godot-llvm/17-full`).
- The remaining lines list object files. Windows uses `.obj`. Other targets use `.o`.

Line 6 can be empty. Preserve it when you inspect the manifest.
Use only the listed files. The directory can contain objects from earlier exports.

## Environment variables

| Stage | Variable | Purpose |
|---|---|---|
| Editor build | `LLVM_SYS_231_PREFIX` | Directory with `bin/llvm-config` and LLVM 23.1 |
| Editor build | `GODOT_LLVM_CLANG` | Absolute path to `clang++` 23 |
| Test build | `JOBS` | Limits parallel jobs in `verify.py` |
| Export and template build | `GODOT_LLVM_FEATURES` | Selects [CPU features](#cpu-features) or `native` |
| Release export and MLIR shaders | `GODOT_LLVM_OPT_LEVEL` | Selects `0` through `3` or `O0` through `O3`. Defaults to `O2`. Debug script exports stay at `O0`. |
| Release export and MLIR shaders | `GODOT_LLVM_LTO=1` | Merges script modules before optimization. Enables interprocedural passes within eligible shader stages. |
| Release export | `GODOT_LLVM_PROFILE_GENERATE=1` | Adds training counters |
| Training run | `GODOT_LLVM_PROFILE_OUT` | File for counters at normal exit |
| Release export | `GODOT_LLVM_PROFILE_USE` | File with matching training data |
| Release export | `GODOT_LLVM_PROFILE_BINARY=1` | Adds [binary operator diagnostics](optimization.md#find-remaining-variant-operators) |
| Game | `GODOT_LLVM_BINARY_OUT` | TSV file for binary operator counts at normal exit |
| Export | `GODOT_LLVM_REPORT_TYPES=1` | Shows [typed bodies and frames](frames.md#typed-field-access), the field count or reason for a frame, and [type inference counts](inference.md#read-the-export-report) |
| Export | `GODOT_LLVM_VM_ONLY` | Forces one qualified method such as `res://features.gd::suspended` through fallback for diagnostics. Strict mode rejects the fallback. |
| Game | `GODOT_LLVM_TRACE=1` | Prints native returns |
| Game | `GODOT_LLVM_TRACE_BINDINGS=1` | Prints bindings and adds qualified names to return traces |
| Game | `GODOT_LLVM_DISABLE=1` | Runs the same pack on the VM in a full-bytecode template |

See [LTO and profiling](optimization.md) for script training and [shader optimization](development.md#shader-optimization)
for the separate GPU profile that uses the same environment variables.
