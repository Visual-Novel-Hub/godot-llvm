---
name: godot-llvm
description: Build the patched Godot 4.8 editor and compile GDScript ahead of time with godot-llvm. Use for installation, game exports, custom templates, AOT verification and build errors on macOS, Linux, Windows, Android or Web.
---

# Build a Godot game with godot-llvm

## Identify the game and build host

Find the godot-llvm checkout that contains `scripts/build.py`. This skill lives three directories below its root.
If the checkout is absent, clone `https://github.com/Visual-Novel-Hub/godot-llvm.git` outside the game.
Run the build commands from that checkout. Resolve the game directory separately.

Read `project.godot` and `export_presets.cfg` in the requested game.
Match the preset name, enabled architectures, profile and renderer to the requested artifact.
Use `tests/project` only for a smoke test or an explicit sample build.
Keep generated packages outside the game. Preserve existing presets and signing settings.
Keep signing credentials out of logs and version control.

## Build or reuse the desktop editor

Read [installation](../../../docs/src/install.md) for the host tools.
Check Python 3.12+, venv, patch, Rust 2024, LLVM 23.1 with its shared library, Clang 23 and the target backends.
Set `LLVM_SYS_231_PREFIX` to the LLVM installation root when necessary.
Use `GODOT_LLVM_CLANG` for a separate Clang 23 executable.

Choose the host platform and architecture. This example uses Apple Silicon.
Use `linuxbsd` and `x86_64` on Linux x86-64.

```sh
host=macos
host_arch=arm64
set -o pipefail
engine=$(python3 scripts/build.py --prepare | tail -1)
python3 scripts/build.py platform="$host" arch="$host_arch" target=editor
editor="$engine/bin/godot.$host.editor.$host_arch"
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

## Select the target

Read only the relevant recipe. Use the paths above throughout the recipe.

| Requested artifact | Recipe and constraints |
|---|---|
| macOS or Linux executable with PCK | [Desktop](../../../docs/src/desktop.md). Use `macos` or `linuxbsd`. Link each architecture separately. |
| Windows executable with PCK | [Windows](../../../docs/src/desktop.md#windows). Transfer the whole generated directory to the MSVC host with the matching checkout. |
| Android APK or AAB | [Android](../../../docs/src/android.md). Match `gradle_build/min_sdk` to `ndk_platform=android-<API>`. Use API 24 or later. Link every selected ABI before Gradle packaging. |
| Browser game | [Web](../../../docs/src/web.md). Use Emscripten for the template. Match `variant/thread_support`, `threads`, the directory and the custom ZIP. |
| iOS | The exporter has no iOS target. Report the limitation and continue other requested builds. |

## Keep the pack and template consistent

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

Run the desktop game with `GODOT_LLVM_TRACE=1`. Compare its output with `GODOT_LLVM_DISABLE=1` on the same pack.
Check for native returns and fingerprint warnings. Disable tracing for timings.
For Android, inspect the final package ABIs and signing status. Test on an available device.
For Web, serve the output over HTTP. Check the browser console and cross-origin isolation for threads.

Use [troubleshooting](../../../docs/src/troubleshooting.md) for failures.
Report the preset, profile, architectures, artifact paths and actual checks for each target.
Distinguish emitted objects, linked templates, packaged games and successful launches.
If a required SDK or signing configuration is missing, report the exact blocked step. Complete available checks for the other targets.
