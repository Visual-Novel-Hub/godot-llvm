# Troubleshooting

## The game starts. Did it run native code?

Use the executable from the [desktop build](desktop.md). Choose a scene that calls the function you want to check.

```sh
GODOT_LLVM_TRACE_BINDINGS=1 GODOT_LLVM_TRACE=1 "$game" --headless --quit-after 60
GODOT_LLVM_DISABLE=1 "$game" --headless --quit-after 60
```

| Message | Meaning | Next check |
|---|---|---|
| `godot-llvm bound` | The loader found a native entry. | Trigger the function. |
| `godot-llvm returned` | The native function completed. | Compare the game result with the VM run. |
| `godot-llvm unbound` | The key or signature has no match. | Check the export log for `godot-llvm VM` and the registry for the method. |
| `fingerprint mismatch` | The game selected bytecode. | Re-export the pack and relink from the same sources and profile. |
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

1. Repeat the same inputs with the same executable and pack. Fix the simulation seed and time step where possible.
2. Compare values before the first difference. For floating-point comparisons, check [rounding in release builds](math.md).
3. Reproduce the problem with a debug export. Run the debug template with `--debug`.
4. At a local `breakpoint`, enter `lv` to inspect variables. Enter `c` to continue.

For a reproducible report, include the smallest script, compiler revision, preset, manifest header, platform and both outputs.
Exclude signing credentials and private assets.
