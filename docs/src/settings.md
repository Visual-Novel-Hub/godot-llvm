# Build settings

The settings control two compilers. The [GDScript compiler](gdscript.md) uses LLVM. The [shader compiler](shaders.md) uses MLIR.

## Graphics options

| When | Setting | Effect |
|---|---|---|
| Editor build | `webgpu=yes` | Adds the [WebGPU shader baker](web.md#bake-shaders-in-the-editor). |
| Editor build | `GODOT_LLVM_SHADER_IR` | Defaults to `on` for editors with RenderingDevice. Use `off` to omit the [shader compiler](shaders.md) and MLIR. |
| Editor launch | `GODOT_LLVM_SHADER_IR` | `on` (default) uses MLIR when built in. `off` selects glslang in normal mode. Strict mode takes precedence for RenderingDevice. |
| Export preset | `godot_llvm/compatibility_shaders` | Bake [Compatibility GLSL](gpu.md#bake-compatibility-shaders) for matching targets. Enabled by default when the editor includes MLIR and OpenGL. |
| Game launch | `GODOT_LLVM_GLES3_CAPTURE` | Write [Compatibility variants](gpu.md#capture-dynamic-variants) to an existing absolute directory outside the project. |
| Editor export | `GODOT_LLVM_GLES3_PROFILE` | Bake only the shader pairs [recorded](gpu.md#capture-dynamic-variants) in an absolute capture directory. |
| Editor and game launch | `GODOT_LLVM_VULKAN_VERSION`, `GODOT_LLVM_SPIRV_VERSION` | Replace the [Vulkan target](gpu.md#select-the-vulkan-target) settings for one process. |
| Editor launch | `GODOT_LLVM_SHADER_TRACE=1`, `GODOT_LLVM_SHADER_DUMP` | Trace shader compilation and write [stage files](shader-optimization.md#trace-a-stage) to an existing directory. |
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
| LLVM passes | O3 | O0 with local simplifications |

## Project and preset

| Setting | Default | Effect |
|---|---|---|
| `godot_llvm/export/enabled` | `true` | The project runs the [AOT exporter](#templates). |
| `godot_llvm/export/full_bytecode` | `false` | Keeps every VM body for comparisons with native execution. |
| `godot_llvm/export/strict` | `false` | Requires native functions. A [linked template](#strict-mode) also omits the GDScript interpreter. |
| `godot_llvm/export/generated_directory` | `res://.godot/godot-llvm` | The exporter stores link inputs here. |
| `godot_llvm/shader/vulkan_version` | `1.3` | The Vulkan driver compiles shaders for Vulkan `1.1`, `1.2` or `1.3` and requires that version on the device. See [Select the Vulkan target](gpu.md#select-the-vulkan-target). |
| `godot_llvm/shader/spirv_version` | `auto` | Selects SPIR-V `1.3` to `1.6` within the Vulkan version. `auto` uses 1.3, 1.5 or 1.6. |
| `godot_llvm/ios_simulator` | `true` | The [iOS preset](ios.md) builds a separate ARM64 simulator library alongside the device library. |
| `godot_llvm/<arch>/cpu` | `generic` | The preset selects an explicit LLVM CPU. Empty names and `native` cause errors. |
| `godot_llvm/<arch>/features` | Empty | The preset provides LLVM target features. |

Pass the absolute leaf directory as `godot_llvm_generated` when you build a template.
For a custom CPU or features, pass the same values as `godot_llvm_cpu` and `godot_llvm_features`.
Set engine C++ flags separately. Use the same precision for both builds.

## Templates

The exporter chooses where the compiled scripts go by the template.

| Export | Scripts |
|---|---|
| PCK or ZIP, `--export-pack` | Native objects. [Link them](desktop.md) into a template. |
| Game with `custom_template/release` or `custom_template/debug` set in the preset | Native. The custom template must come from the same export. |
| Game with the Web or iOS helper script | Native. The helper links the template. |
| Android with Gradle and `gradle_build/android_source_template` set | Native. |
| Game with the [release templates](install.md#export-a-game-with-the-downloads-only) for Windows, Linux, macOS or Android | Native, in a [library](architecture.md#game-libraries) that ships with the game. |
| Any other template, or one-click deploy with the script debugger | Ordinary GDScript on the VM. Full bytecode has no effect. Strict mode stops the export. |

The export log names the reason when it chooses the VM. The exporter recognizes the release templates by `godot_llvm.txt` in their folder.
Install the TPZ of the same release as the editor. For an Android Gradle build, install the Android build template again after an update.

## CPU features

Set `GODOT_LLVM_FEATURES` before [exporting the pack and linking the template](desktop.md).
Keep the same value for both steps and any final package export. It affects the AOT GDScript objects.
An unset or empty variable keeps the preset settings.

| Shell command | Effect |
|---|---|
| `export GODOT_LLVM_FEATURES=native` | LLVM uses the CPU model and features of the machine running the editor. This replaces both preset values. |
| `export GODOT_LLVM_FEATURES='+avx2,+fma,-avx512f'` | Replace the feature list for an x86-64 export and keep the preset CPU. |
| `export GODOT_LLVM_FEATURES='+crc,+aes'` | Replace the feature list for an ARM64 export and keep the preset CPU. |
| `export GODOT_LLVM_FEATURES='+simd128'` | Add SIMD to a Web export. Check the [required LLVM version](web.md#enable-webassembly-simd-for-scripts) first. |
| `unset GODOT_LLVM_FEATURES` | Return to the preset for subsequent builds. |

Use comma-separated LLVM flags without spaces. The list applies to every selected architecture.
Omit `godot_llvm_features` when linking with the variable set. Pass `godot_llvm_cpu` only for an explicit list with a custom preset CPU.
The [iOS exporter](ios.md) rejects `native`.
For Web, the exporter still appends the [thread settings](web.md).

Use `native` for a single architecture matching the editor. Line 5 of the manifest records `native:<cpu>`.
Line 6 lists any extra flags detected by LLVM and can be empty. Linking on another machine preserves the export CPU.
Only run the game on CPUs that support the selected instructions. For distribution across different CPUs, keep a compatible baseline.

## Execution modes

Every AOT template includes class declarations, fields, constants, signals and function metadata. The PCK keeps resource UIDs and global class names. It omits the selected `.gd` files, token buffers and script remaps. Script paths and literal strings can still be visible in the game.

| Build | VM in template | Linked bytecode |
|---|---|---|
| Default | Yes | Only functions without a native body |
| Strict | No in a linked template. The [release templates](#strict-mode) keep it. | None |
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

The exporter stops if any function needs the VM. Look for its name, line and reason in the export log. Both typed and frame-based native bodies are valid. The editor still uses the VM.

The effect on the template depends on how you export:

| Template | Strict export |
|---|---|
| Linked for the game | The template has no interpreter and disables runtime compilation with `GDScript.reload()`. |
| Release templates for Windows x64 and ARM64, Linux, macOS or Android | Every script function is native. The shared template still contains the interpreter. |
| Release templates for Web, iOS, visionOS or Windows x86-32 | The export stops with `Strict mode requires native scripts`. For [Web](web.md#remove-the-gdscript-vm) and [iOS](ios.md), link a template. |

An editor built with `GODOT_LLVM_SHADER_IR=on` also applies this setting to [shader compilation](shaders.md).
In strict mode a failed RenderingDevice shader stage returns a compilation error and no SPIR-V. The setting takes precedence over
the diagnostic runtime override `GODOT_LLVM_SHADER_IR=off`. Editors built without the experimental backend
retain their usual shader compiler. [Compatibility](gpu.md#bake-compatibility-shaders) can use original GLSL for any missing or rejected pair.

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

Set these variables in the process that uses them. For example, set the following values before exporting the pack. Keep them set while you
[link the matching template](desktop.md) and export the final package.

```sh
export GODOT_LLVM_OPT_LEVEL=3
export GODOT_LLVM_LTO=thin
export GODOT_LLVM_FAST_MATH=balanced
"$editor" --headless --path "$project" --export-pack "$preset" "$game.pck"
```

In PowerShell, use `$env:GODOT_LLVM_LTO = "thin"`. To restore a default, use
`unset GODOT_LLVM_LTO` in Bash or Zsh, or `Remove-Item Env:GODOT_LLVM_LTO` in PowerShell.
Restart the editor after changing its environment. Re-export and relink after changing script optimization settings.

### Compiler and export

| Variable | Default | When and how to use it |
|---|---|---|
| `GODOT_LLVM_SHADER_IR` | `on` | At editor build time, include the [shader compiler](shaders.md) for RenderingDevice. At launch, use the included compiler. Only `on` and `off` are valid. |
| `GODOT_LLVM_OPT_LEVEL` | `3` | For release scripts, select the LLVM pipeline and machine optimization level. For shaders, select the [MLIR passes](shader-optimization.md). Accepts `0` through `3` or `O0` through `O3`. |
| `GODOT_LLVM_LTO` | `off` | `thin` imports definitions from directly referenced scripts and keeps separate objects. `full` merges the project into one object. `on` means `full`. The aliases `0` and `1` still mean `off` and `full`. Both enabled modes permit inlining within a shader stage from O1. |
| `GODOT_LLVM_FAST_MATH` | `balanced` | Choose `strict`, `balanced` or `fast` for release scripts and MLIR shaders. Check [rounding and precision](math.md#math-modes) before using `fast`. |
| `GODOT_LLVM_FEATURES` | Preset | Set [CPU features](#cpu-features) or `native` for the export, template build and final packaging. |
| `GODOT_LLVM_ENGINE_CALLS` | `off` | Experimental. `on` lets release scripts call [engine methods and properties](runtime.md#calls) through C++ wrappers. Only a linked template can use them. Use the same value for every export with one template. |

Debug script exports stay at O0 with LTO and optional fast-math flags disabled. Shader settings still apply.
The `strict` math mode and the [strict export setting](#strict-mode) control different behavior.

**Upgrading from 0.9**

Replace `GODOT_LLVM_SHADER_IR=1` with `on` and `GODOT_LLVM_SHADER_IR=0` with `off`.
An unset variable now enables MLIR. Set `GODOT_LLVM_OPT_LEVEL=2` to keep the previous optimization level.
The numeric switches in the diagnostic and profiling tables below still use `1` to enable them.

### Editor build and shader tools

A default RenderingDevice editor build needs bundled glslang, MLIR and SPIRV-Tools.
Set `GODOT_LLVM_SHADER_IR=off` **when building** to omit these MLIR dependencies.
Launching that editor with `on` cannot add the missing compiler. OpenGL-only builds omit it too.

In an MLIR editor, set `off` **at launch** to compare with glslang. Strict export mode takes precedence for RenderingDevice. For Compatibility, `off` skips baking at export or bypasses baked GLSL at game launch.

| Variable | Purpose |
|---|---|
| `LLVM_SYS_231_PREFIX` | Set the LLVM 23.1 root containing `bin/llvm-config` if it is outside the search path. |
| `GODOT_LLVM_CLANG` | Give the absolute path to a separate `clang++` 23 for the frame bitcode. |
| `JOBS` | Limit parallel build jobs in `scripts/verify.py`. |
| `GODOT_LLVM_SHADER_TRACE=1` | Log passes, inlining, the target and the result for each uncached shader stage. |
| `GODOT_LLVM_SHADER_DUMP` | Write [shader intermediates](shader-optimization.md#trace-a-stage) to an existing directory. |
| `GODOT_LLVM_SHADER_WORKER=0` | On macOS, bypass the optional persistent optimizer worker and run the SPIRV-Tools executables directly. |
| `GODOT_LLVM_IOS_TEMPLATE` | The [iOS helper](ios.md) sets this to the linked ZIP for a project-only Xcode export. |
| `GODOT_LLVM_WEB_TEMPLATE` | Supply the linked ZIP for the [final Web export](web.md#manual-export). `scripts/export_web.py` sets this automatically. |
| `GODOT_LLVM_WEB_METHOD` | Select `mobile` or `forward_plus` for that WebGPU export when `GODOT_LLVM_WEB_TEMPLATE` is set. Prefer [`--webgpu-method`](web.md#choose-the-webgpu-renderer-for-one-export) to match the baker. |

### Profiling

Leave generation and use unset for an unprofiled build. Select only one at a time.
[Script training](optimization.md#train-a-release-build) and [shader training](shader-optimization.md#lto-and-shader-profiles)
use separate files. Give both the same base path, such as `$PWD/game.prof`.
The shader compiler appends `.shaders` automatically. Regenerate profiles after changing math mode or compiler version.

| Variable | When and how to use it |
|---|---|
| `GODOT_LLVM_PROFILE_GENERATE=1` | Instrument a release export for script training or launch an MLIR editor to count shader pipeline bindings. |
| `GODOT_LLVM_PROFILE_OUT` | Set the output path on the training game or MLIR editor. Exit normally. Without a path, the game skips writing counters and the editor uses `user://godot-llvm.prof.shaders`. |
| `GODOT_LLVM_PROFILE_USE` | Set the matching profile path for a fresh release export or MLIR editor launch. |
| `GODOT_LLVM_PROFILE_BINARY=1` | Add [binary operator diagnostics](optimization.md#find-remaining-variant-operators) during release export. |
| `GODOT_LLVM_BINARY_OUT` | Set the TSV output path on the instrumented game and exit normally. |

### Diagnostics

| Stage | Variable | Purpose |
|---|---|---|
| Export | `GODOT_LLVM_REPORT_TYPES=1` | Show [typed bodies and frames](frames.md#typed-field-access), field counts, reasons for a frame and [inference counts](inference.md#read-the-export-report). |
| Export | `GODOT_LLVM_VM_ONLY` | Force one qualified method such as `res://features.gd::suspended` through fallback. Strict mode rejects the fallback. |
| Game | `GODOT_LLVM_TRACE=1` | Print native returns. |
| Game | `GODOT_LLVM_TRACE_BINDINGS=1` | Print bindings and add qualified names to return traces. |
| Game | `GODOT_LLVM_TRACE_RECURSION=1` | Report frame reuses, saved continuations and peak simultaneous continuations per recursive group. |
| Game | `GODOT_LLVM_DISABLE=1` | Run the same pack on the VM. Requires a [full-bytecode build](#full-bytecode). |
