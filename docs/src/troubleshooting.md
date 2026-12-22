# Troubleshooting

## The game uses a different renderer

Read the startup log. Check the [driver and renderer](gpu.md) on the game device.
Check the platform override in `project.godot` and the template build flags.
On the [iOS simulator](ios.md#choose-a-target), set `rendering/renderer/rendering_method.mobile`
to `gl_compatibility`. Use a physical iPhone or iPad to test the Metal renderer.

For Web, check `--webgpu-method` and the browser console.
If the console reports WebGL 2, check HTTPS or localhost, adapter limits and the device request.
A shader failure after startup does not trigger [WebGL fallback](web.md#export-with-webgpu).

## Xcode reports a platform mismatch

The iOS device and Apple Silicon simulator libraries both contain ARM64 code.
Check line 4 of each [manifest](settings.md#export-files). The simulator triple ends
in `-simulator`. If you built only the device library, enable `godot_llvm/ios_simulator`
in the preset and [regenerate the Xcode project](ios.md#export-the-xcode-project).
Keep the pack and XCFramework from the same export.

## The editor cannot compile a shader

Check whether the editor includes the [shader compiler](shaders.md), which uses MLIR.
Use `GODOT_LLVM_SHADER_TRACE=1` for uncached stages.
In normal mode, repeat the run with `GODOT_LLVM_SHADER_IR=off` to isolate the shader compiler.
Keep strict mode if the project requires it. Record the stage, target version and first diagnostic.

For WebGPU, check the browser console for WGSL and resource errors.
Compare `globalThis.godotWebGPUShaderStats.baked` and `.translated` after the scene loads.
If the baker cannot start, check `wgsl_convert_cli` beside the editor.
Try [runtime conversion](web.md#use-a-release-editor) to isolate the baker.

## The game starts. Did it run native code?

Use the executable from the [desktop build](desktop.md). Choose a scene that calls the function you want to check.

```sh
GODOT_LLVM_TRACE_BINDINGS=1 GODOT_LLVM_TRACE=1 "$game" --headless --quit-after 60
```

For a [full-bytecode build](settings.md#full-bytecode), run the same scene on the VM for comparison.

```sh
GODOT_LLVM_DISABLE=1 "$game" --headless --quit-after 60
```

| Message | Meaning | Next check |
|---|---|---|
| `godot-llvm bound` | The loader found a native entry. | Trigger the function. |
| `godot-llvm returned` | The native function completed. | Compare the game result with the VM run. |
| `godot-llvm retained 0 VM bodies` | All selected functions have native implementations. | Check the manifest mode to see whether the template includes the interpreter. |
| `GODOT_LLVM_DISABLE=1 requires godot_llvm/export/full_bytecode` | The template lacks a full set of VM bodies. | Unset the variable or export and relink with [full bytecode](settings.md#full-bytecode). |
| `godot-llvm VM` | A function requires bytecode. | Check the reason in the export log. Strict mode rejects this function. |
| `fingerprint mismatch` | The linked template stops before loading classes. | Re-export the pack and relink from the same sources, mode and profile. |
| `referenced script missing from export` | A linked class references an excluded script. | Check the preset’s resource selection and exclude filters. |
| `godot-llvm: cannot load linked class` | The script or a dependency could not load. | Check the first missing path in the log, include the file in the preset and rebuild. |
| `runtime GDScript compilation is disabled` | The game tried to compile source at runtime. | Move the code to a script included in the export or turn off [strict mode](settings.md#strict-mode) and rebuild. |
| `GDScript runs on the VM because …` | The export log names the reason. The game works without native functions. | Install the [templates of the same release](install.md#export-a-game-with-the-downloads-only). For Web and iOS, [link a template](install.md#build-a-game-with-the-downloaded-editor). |
| `cannot load the compiled scripts from …` | The game starts without its library. | Copy the `godot_llvm` library next to the executable, or export again. |
| `this template needs godot-llvm/…` | The library and the template come from different releases. | Install the TPZ that matches the editor and export again. |
| `this pack requires a linked template` | A pack with native objects runs in a shared template. | Export the whole game instead of the pack, or link a template from the pack's objects. |
| No messages | The template may lack the module or generated inputs. | Check `godot_llvm_generated`. Remove `GODOT_LLVM_DISABLE` from the environment. |

A static call that LLVM inlines has no separate return event.
Tracing can change dispatch and timing. Disable it for [measurements](vectors.md).

## The build stops

| Symptom | Action |
|---|---|
| `LLVM 23.1 required` or Clang error | Check [host tools](build-from-source.md#3-check-the-installation). System Clang and the compiler for frame bitcode can differ. |
| `Save before export` | Save all scripts in the editor. Repeat the export. |
| No `godot-llvm … emitted` line | Check that the custom editor ran. Check the project setting and selected preset architectures. |
| `incomplete export` | Check the first export's exit status. Point SCons at the directory containing both the manifest and `bindings.gen.cpp`. |
| `missing or invalid object` | Restore the whole generated directory from one export or export again. |
| `incompatible runtime ABI` | Rebuild the editor from the same revision as the template. Repeat the export and link steps. |
| Platform, profile, CPU or feature mismatch | Compare lines 1–6 of the manifest with the SCons arguments. Check [profile settings](settings.md#profiles). |
| Android API mismatch | Match `gradle_build/min_sdk` to the number in `ndk_platform`. |
| Web thread mismatch | Use the [same thread mode](web.md) for both exports, the generated directory and the ZIP. |
| Profile mismatch | Collect a new [training profile](optimization.md). |

## Native and VM results differ

1. Export and link a [full-bytecode build](settings.md#full-bytecode). Repeat the same inputs with the same executable and pack, first normally and then with `GODOT_LLVM_DISABLE=1`. Fix the simulation seed and time step where possible.
2. Compare values before the first difference. For floating-point comparisons, check [rounding in release builds](math.md).
3. Reproduce the problem with a debug export. Run the debug template with `--debug`.
4. At a local `breakpoint`, enter `lv` to inspect variables. Enter `c` to continue.

To isolate one method, set `GODOT_LLVM_VM_ONLY` during export. For example, with the [desktop variables](desktop.md#macos-and-linux) and the sample project, run

```sh
GODOT_LLVM_VM_ONLY='res://features.gd::suspended' \
  "$editor" --headless --path "$project" --export-pack "$preset" "$game.pck"
```

Check the export log for `godot-llvm VM res://features.gd::suspended`. Relink the template and run normally. The selected method runs on the VM while eligible callers run natively. To undo the override, export again without the variable and relink.

For a reproducible report, include the smallest script, compiler revision, preset, manifest header, platform and both outputs.
Exclude signing credentials and private assets.
