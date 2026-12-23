---
name: godot-llvm
description: Install godot-llvm, a GDScript compiler (LLVM) and shader compiler (MLIR) for Godot 4.8, from a GitHub release or from source. Use for GDScript AOT and MLIR shaders. Also use for environment variables, fast math, LTO, PGO, GPU drivers, WebGPU, WebGL 2 and strict mode. Covers export errors on macOS, Linux, Windows, Android, iOS or Web.
---

# Build a Godot game with godot-llvm

godot-llvm contains two compilers. Both run in the editor.

- The GDScript compiler uses LLVM. It compiles scripts for the CPU. Release and source-built editors include it.
- The shader compiler uses MLIR. It compiles shader stages to SPIR-V for the GPU. Release editors since 0.15.0 and source-built editors with RenderingDevice include it.

## Identify the game and build host

Choose an editor for the host OS and architecture, independently of the export target.
Reuse a compatible editor if available. For an editor-only install, check the executable and report its path and version.
Game exports and template builds need the project and preset details below.

Read `project.godot` and `export_presets.cfg` in the requested game.
Match the preset name, enabled architectures, profile and renderer to the requested artifact.
Use `tests/project` only for a smoke test or an explicit sample build.
Keep generated packages outside the game. Preserve existing presets and signing settings.
Keep signing credentials out of logs and version control.

## Install from a release

Follow [release installation](../../../docs/src/install.md). Check the requested tag or the latest stable
[GitHub release](https://github.com/Visual-Novel-Hub/godot-llvm/releases) for a matching asset.
For example, `v0.15.0-480` pairs godot-llvm 0.15.0 with Godot 4.8.0.
Extract into a separate directory and preserve any existing Godot installation.

- Apple Silicon on macOS 26+ uses `godot-llvm-macos-arm64.zip`. Keep the app bundle intact. Set `editor` to its `Contents/MacOS/Godot`.
- Windows x86-64 uses `godot-llvm-windows-x86_64.zip`. Keep all extracted files together. Use the `.console.exe` wrapper for commands.

Run the selected executable with `--headless --version`. Record the release tag separately because the version output identifies only Godot.
Release editors since 0.15.0 contain LLVM, MLIR, SPIRV-Tools, Tint and LLD.

### Export with the release downloads

This is the default path for every game. It needs the editor ZIP and `godot-llvm-export-templates.tpz` from the same release, 0.15.0 or later.

**Do not install or ask for anything else.** Do not install Rust, LLVM, MLIR, Clang, LLD, SPIRV-Tools, Tint, Python, Emscripten, the NDK or Visual Studio.
Do not clone this repository, run `scripts/build.py` or link a template. Only these targets need a separate SDK, as in the standard Godot editor:

- Android needs JDK 17 and the Android SDK. Use existing paths from the editor settings, `JAVA_HOME` or `ANDROID_HOME`.
- iOS and visionOS need Xcode and signing.

1. Install the templates as shown in [the terminal steps](../../../docs/src/install.md#install-the-templates-and-export-from-a-terminal). They share the folder `4.8.stable` with the official ones. Ask before you replace files in an existing folder.
2. Leave `custom_template/debug` and `custom_template/release` empty in the preset. Do not change them without permission if the user set them.
3. Import the project, then use `--export-release` or `--export-debug` with the exact preset name.
4. Read the `godot-llvm` lines of the export log. Windows x64 and ARM64, Linux, macOS and Android get native GDScript in a `godot_llvm` library. Web, iOS, visionOS and Windows x86-32 run GDScript on the VM.
5. Check that the library exists next to the Windows or Linux executable, in `Contents/Frameworks` on macOS or in `lib/<abi>` of the APK. Ship it with the game.
6. Start the game and [check the result](#check-the-game-and-report-results). Report whether scripts run natively or on the VM.

After script changes, export again. No other step is necessary.

If the log says `GDScript runs on the VM because …`, fix the named reason. Do not switch to a source build for it.
Use the sections about linked templates only when the user asks for native GDScript on Web or iOS, the cheapest calls or an executable without the extra library.
Use a source build only for a Linux host, an Intel Mac, custom modules, other renderers or work on the compilers.

## Build from source

Skip this section if a release editor runs on the host.

Follow [source installation](../../../docs/src/build-from-source.md) for the host commands.
Use the checkout containing `scripts/build.py`, three directories above this skill, or clone
`https://github.com/Visual-Novel-Hub/godot-llvm.git` outside the game.

Check Python 3.14 with Zstandard, venv, patch, Rust 2024, LLVM 23.1, Clang 23 and the target backends.
For Python 3.12 or 3.13 install `zstandard` in the build venv. On Windows follow the MSVC section. It needs the static libraries from the `clang+llvm` archive.
Set `LLVM_SYS_231_PREFIX` to the LLVM installation root when necessary.
Use `GODOT_LLVM_CLANG` for a separate Clang 23 executable.

### Clean up old engine builds

After a successful local editor or template build, clean up obsolete Godot versions in this checkout's `target/`.
Use the exact engine directory printed by `python3 scripts/build.py --prepare` for this build.
Changing patches can produce a new directory even when the Godot version stays the same.

1. Keep the current engine directory and every build still needed for a running editor, another build, a requested comparison or a deliverable. Check paths before cleanup, including the selected editor and linked templates.
2. Inspect only direct child directories of `target/` whose entire name matches `godot-[0-9]+\.[0-9]+(-[0-9]+)?-[0-9a-f]{12}`. Check that each contains Godot's `SConstruct` and `version.py`. Skip links, junctions, mounts, separate checkouts and trees with local edits or files of uncertain origin.
3. Remove each obsolete generated tree by its exact path. Preserve the rest of `target/`, including Cargo outputs, the venv, SPIRV-Tools, profiles, logs and game exports. Never use a wildcard deletion or `cargo clean` for this task.
4. Check that the current build still exists. Report removed directories and any old trees retained for a specific reason.

## Configure the environment

Check the [environment variable reference](../../../docs/src/settings.md#environment-variables) for defaults, overrides and diagnostics.
Inspect only relevant variables. Set editor options before launch and restart after changes.
Use the same settings for pack export and final packaging. Re-export and relink after changing script options.

| Variable | Default | Selection |
|---|---|---|
| `GODOT_LLVM_SHADER_IR` | `on` | Use only `on` or `off` at editor build and launch. Replace legacy `1` and `0`. A build with `off` cannot enable MLIR at launch. |
| `GODOT_LLVM_OPT_LEVEL` | `3` | Use `0`–`3` or `O0`–`O3` for release scripts and MLIR shaders. |
| `GODOT_LLVM_LTO` | `off` | `thin` imports definitions across scripts and keeps separate objects. `full` emits one project object. `on` and `1` mean `full`, `0` means `off`. Both modes enable inlining within eligible shader stages. |
| `GODOT_LLVM_FAST_MATH` | `balanced` | Choose [floating-point behavior](#choose-a-fast-math-mode) independently of the optimization level and strict export. |
| `GODOT_LLVM_FEATURES` | Preset | Keep [CPU flags or `native`](../../../docs/src/settings.md#cpu-features) identical for export and template build. Use `native` only for matching hardware. |

Debug scripts use O0 without LTO or optional fast-math flags. Check [LTO](../../../docs/src/optimization.md#merge-script-modules) against the manifest, ignoring stale files.

For PGO, use `GODOT_LLVM_PROFILE_GENERATE=1` for training, `GODOT_LLVM_PROFILE_OUT` for the run and `GODOT_LLVM_PROFILE_USE` for the final export.
Do not combine generation and use. The MLIR profile adds `.shaders` to the base path. Regenerate profiles after changing math mode or compiler version.

Use `GODOT_LLVM_REPORT_TYPES=1` for export diagnostics. Disable tracing before measuring performance.

### Choose a fast math mode

Set `GODOT_LLVM_FAST_MATH` before launching the editor. It reads the value once for release GDScript and MLIR shaders.
Use the same mode for every export of a game. The [math guide](../../../docs/src/math.md#math-modes) describes the precision guarantees.

| Mode | When to use it | Effect |
|---|---|---|
| `balanced` | Start here for normal builds. | Allows multiply-add contraction for float32 vector math, keeps separate rounding for GDScript doubles and respects shader precision controls. |
| `strict` | Diagnose rounding differences or preserve separate operations. | Omits optional script fast-math flags and marks eligible shader operations with `NoContraction`. Explicit `fma` calls remain fused. |
| `fast` | Test a performance-sensitive workload that tolerates rounding changes. | Allows reassociation, contraction including doubles, reciprocal division and selected approximations. At O2 and O3, eligible shader math can fuse or use FP16 in Vulkan stages that already require it. |

```sh
GODOT_LLVM_FAST_MATH=fast "$editor" --headless --path "$project" --export-pack "$preset" "$game.pck"
```

In PowerShell, set `$env:GODOT_LLVM_FAST_MATH = "fast"` before launching the editor.
After a change, restart the editor, re-export, relink and regenerate training profiles. The mode changes the release fingerprint and shader cache key.

Compare against `balanced` on the target device. Check branch decisions, animation wrapping near `fposmod` boundaries, rendered pixels and frame times.
Report the selected mode and any observed differences. Keep `godot_llvm/export/strict` unchanged when comparing math modes.

## Select the graphics path

Read the [GPU guide](../../../docs/src/gpu.md) before you change a renderer or driver.
Identify the host, export target and game device separately.
Read `rendering/renderer/rendering_method` and its `.mobile` and `.web` overrides.
Keep the project settings unless the user requests a change.

| Target | Forward+ or Mobile | Compatibility |
|---|---|---|
| Apple Silicon | Metal, optional Vulkan via MoltenVK | OpenGL |
| Intel Mac | Vulkan via MoltenVK | OpenGL |
| Linux | Vulkan | OpenGL |
| Windows | Vulkan, optional Direct3D 12 in source builds | OpenGL |
| Android | Vulkan | OpenGL ES 3 |
| iOS ARM64 | Metal on devices | OpenGL ES 3 on devices and Apple Silicon simulators |
| Browser on any host | WebGPU | WebGL 2 |

Check the required [renderer features](../../../docs/src/gpu.md#renderer-features).
Keep Forward+ for volumetric fog, SSAO with compute, screen-space reflections or a normal and roughness buffer.
Check light counts per mesh before you select Mobile.
Check device limits, texture formats and output values for compute shaders.
Compatibility lacks RenderingDevice compute. Report any missing effect or compute path after a fallback.

### Compile GPU shaders

Treat GDScript AOT, MLIR shader compilation and WGSL baking as separate options.
Release editors since 0.15.0 include all of them.

1. Use a release editor, 0.15.0 or later. It needs no other tools. For a source build without MLIR, [build an MLIR editor](../../../docs/src/shaders.md#build-an-mlir-editor).
2. For a source build only, check bundled glslang, LLVM 23.1 with MLIR headers and shared library, `spirv-opt` and `spirv-val`.
3. Keep the default `GODOT_LLVM_SHADER_IR=on` for the editor build and launch. Only `on` and `off` are valid.
4. Set `GODOT_LLVM_SHADER_TRACE=1` to inspect uncached stages. Set `GODOT_LLVM_SHADER_DUMP` to an existing directory for intermediates. Use `GODOT_LLVM_SHADER_WORKER=0` for a macOS CLI comparison.
5. Check the [target version](../../../docs/src/gpu.md#mlir-stages-and-limits) and any fallback or rejection.

For [Compatibility](../../../docs/src/gpu.md#bake-compatibility-shaders), use an MLIR editor with OpenGL and a RenderingDevice driver. The exporter packages GLSL pairs. Use `GODOT_LLVM_GLES3_PROFILE` to include recorded variants.

Desktop and mobile RenderingDevice stages use SPIR-V 1.6 with Vulkan 1.3. WebGPU uses SPIR-V 1.3 with Vulkan 1.1 and Tint.
For older Vulkan devices, set `godot_llvm/shader/vulkan_version` (`1.1`, `1.2` or `1.3`) and `godot_llvm/shader/spirv_version` (`auto` or `1.3` to `1.6`) in the project, or `GODOT_LLVM_VULKAN_VERSION` and `GODOT_LLVM_SPIRV_VERSION` for both the export and the game. The driver stops on an unsupported device or combination.

Normal mode permits glslang fallback. Strict mode rejects unsupported stages.
Use `GODOT_LLVM_SHADER_IR=off` for a glslang comparison in normal mode only.
Keep strict mode when the user requires it.
On Metal, run the [GPU tests](../../../docs/src/development.md#test-the-shader-compiler) with a graphics session.
Report shader profile counts separately from GPU timings.

## Prepare the game and a linked template

Skip this section and the target recipes below for an [export with the release downloads](#export-with-the-release-downloads).

Run template builds from the same revision as the editor. For a release, use a checkout of the exact tag
as shown in [release installation](../../../docs/src/install.md#optional-link-a-template-for-your-game).
Preserve unrelated work in existing checkouts. Templates require Python, `patch` and the target SDK.
Keep the `editor` path from the selected installation. Use [Windows](../../../docs/src/desktop.md#windows) for PowerShell.

```sh
set -o pipefail
engine=$(python3 scripts/build.py --prepare | tail -1)
project="/absolute/path/to/game"
out="$PWD/target/game"
gen="$project/.godot/godot-llvm"
mkdir -p "$out"
"$editor" --headless --path "$project" --import
```

Check the game for a custom `godot_llvm/export/generated_directory`. Adjust `gen` if necessary.
Check that `godot_llvm/export/enabled` permits AOT. The default is true.

Use a full editor with the game's modules. The smoke test disables many modules.
A stock editor cannot emit the link inputs.

## Strict mode (ABI 17)

The default mode keeps VM bytecode for functions without a native body. Use [strict mode](../../../docs/src/settings.md#strict-mode) when the game must run without the GDScript interpreter.
The editor still uses the VM. A strict linked template cannot compile GDScript at runtime.

Strict mode does not always need a linked template:

- With the release templates, Windows x64 and ARM64, Linux, macOS and Android accept a strict export. Every script function is native, but the shared template still contains the interpreter.
- To remove the interpreter itself, link a template for the game.
- Web, iOS, visionOS and Windows x86-32 stop with `Strict mode requires native scripts` when they use the release templates. For Web and iOS, link a template. Do not turn off strict mode without permission.

For a strict export, merge these settings into `project.godot` before exporting. Reuse the existing section and replace any conflicting values. The sample project enables full bytecode by default.

```ini
[godot_llvm]
export/enabled=true
export/full_bytecode=false
export/strict=true
```

If export reports `no native body for`, check the named function and the `godot-llvm VM` diagnostic. Check for a forced fallback via `GODOT_LLVM_VM_ONLY`. Resolve the fallback before retrying a strict export.

Check line 7 of each generated `godot_llvm.objects` for `godot-llvm/17-strict`. SCons reads the mode from this line. Even a default build can report `retained 0 VM bodies`.
After a mode change, export the pack again, relink every template and retrain any PGO profile. The mode changes the pack fingerprint.

## Select the target

Read only the relevant recipe. Use the paths above throughout the recipe.

| Requested artifact | Recipe and constraints |
|---|---|
| macOS or Linux executable with PCK | [Desktop](../../../docs/src/desktop.md). Use `macos` or `linuxbsd`. Link each architecture separately. |
| Windows executable with PCK | [Windows](../../../docs/src/desktop.md#windows). Transfer the whole generated directory to the MSVC host with the matching checkout. |
| Android APK or AAB | [Android](../../../docs/src/android.md). Match `gradle_build/min_sdk` to `ndk_platform=android-<API>`. Use API 24 or later. Link every selected ABI before Gradle packaging. |
| Browser game | [Web](../../../docs/src/web.md). Use Emscripten for the template. Match `variant/thread_support`, `threads`, the directory and the custom ZIP. |
| iOS Xcode project | [iOS](../../../docs/src/ios.md). Use a matching source editor and `scripts/export_ios.py` on macOS. Build separate ARM64 device and simulator libraries. Use Compatibility on the simulator. Sign for device deployment in Xcode. |

## Export a WebGPU game

With the release templates, export the Web preset from the editor. That needs no Emscripten. The game uses WebGPU with a WebGL 2 fallback and runs GDScript on the VM.
Export in a graphics session, without `--headless`, to bake WGSL. For a Compatibility project, add `--rendering-method mobile`. Otherwise the browser converts the shaders at startup.
Use the steps below for native GDScript in the browser.

Native GDScript on Web needs the godot-llvm sources. The exporter cannot load a script library there, so Emscripten links the scripts into the template.
Run `scripts/export_web.py` from a checkout of the [same tag](../../../docs/src/install.md#optional-link-a-template-for-your-game) as the editor. Do not build LLVM or the editor for this.
[Strict mode](#strict-mode-abi-17) also works on this path. The script reads the mode from the manifest and links a template without the VM.

Use [Web instructions](../../../docs/src/web.md) for SDK requirements, presets and serving.
Use the command below for a release editor and an existing Web preset.
Activate Emscripten first. Use the exact preset name.

```sh
python3 scripts/export_web.py "$editor" "$project" "$out/web" --preset Web --runtime
```

The script imports the game, exports objects, links the template and exports the game.
Skip the manual link steps for this path.
Leave `+simd128` off unless the user asks for it. It needs an editor built with LLVM 23.1.8 or later, and the 0.15.0 release editors contain 23.1.7. Follow the [SIMD steps](../../../docs/src/web.md#enable-webassembly-simd-for-scripts).
For precompiled WGSL, use release 0.15.0 or later or build the desktop editor with `webgpu=yes`.
Keep `wgsl_convert_cli` beside the editor. Omit `--runtime` for the final export in a graphics session.

The default WebGPU path maps Compatibility to Mobile.
Use `--webgpu-method mobile` or `--webgpu-method forward_plus` for a single export override.
Place the option before `--scons`. Use the manual template with `webgpu=no` for WebGL 2 only.

1. Serve the game on localhost or HTTPS. Check isolation headers for threads.
2. Check the actual driver and renderer in the browser log.
3. Check `globalThis.godotWebGPUShaderStats` for baked and translated stages on WebGPU.
4. Check the rendered scene and the browser console.
5. For the sample only, run the [browser test](../../../docs/src/web.md#shader-conversion) with the expected renderer.

The default template can launch WebGL 2 if the device request fails or limits are insufficient.
A later shader error or device loss does not trigger this switch.
Report the actual driver. Never count a WebGL 2 launch as a WebGPU test.

## Keep the pack and a linked template consistent

1. Export with the exact preset name. Use `--export-pack` for release or `--export-pack-debug` for debug.
2. Check the exit status and the `godot-llvm … emitted` line for each architecture.
3. Find `godot_llvm.objects` and `bindings.gen.cpp` under `$gen/<platform>/<arch>/<profile>`. For Web, insert `threads/` or `nothreads/` before the profile.
4. Check the [manifest header](../../../docs/src/settings.md#export-files) and listed objects. Ignore stale files outside the manifest.
5. Pass the absolute directory as `godot_llvm_generated` to `scripts/build.py`. Use `template_release` or `template_debug`. Match precision, CPU and features.
6. Copy the executable beside the same-name PCK for desktop. For Web or Android, select the newly built template before the final export.
7. For packaged builds, use `--export-release` or `--export-debug` with the same preset. Keep scripts and target options unchanged between exports.

After script changes, repeat the export and link steps. After an ABI change, rebuild the editor first.
If the user requests PGO, follow [training and final export](../../../docs/src/optimization.md).

## Check the game and report results

Run the desktop game with `GODOT_LLVM_TRACE=1`. For [ABI 17](../../../docs/src/settings.md#execution-modes), only a full-bytecode build supports comparison with `GODOT_LLVM_DISABLE=1` on the same pack. Check the manifest for `godot-llvm/17-full` before using that switch.
Check for native returns and fingerprint errors. Disable tracing for timings.

For Android, inspect the final package ABIs and signing status. Test on an available device.
For Web, serve the output over HTTP. Check the browser console and cross-origin isolation for threads.

Use [troubleshooting](../../../docs/src/troubleshooting.md) for failures.
Report the preset, profile, architectures, artifact paths and actual checks for each target.
Distinguish emitted objects, linked templates, packaged games and successful launches.
If a required SDK or signing configuration is missing, report the exact blocked step. Complete available checks for the other targets.
