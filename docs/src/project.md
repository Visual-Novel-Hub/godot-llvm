# Prepare your project

> **Using the [release templates](install.md#export-a-game-with-the-downloads-only)?** Skip this page. Export the game from the editor. You need no
> compiler, checkout or linked template. This page prepares a [linked template](install.md#optional-link-a-template-for-your-game).

An **export preset** selects the target, resources and build options. The **export template** contains Godot, native functions, class metadata and any required VM bytecode. The **pack** contains assets, scenes, resource identifiers and the script fingerprint. Ship the matching template and pack together.

## Upgrading from ABI 16

1. Use an editor and template sources from the same ABI 17 revision. [Build the editor from source](build-from-source.md) if your release predates ABI 17.
2. Save GDScripts embedded in scenes or resources as separate `.gd` files. Include all scripts used at runtime in the export preset, including scripts loaded by a computed path.
3. Choose an [execution mode](settings.md#execution-modes) before the first export. Leave both mode switches off for the default build. The sample project enables full bytecode for VM comparisons.
4. Export the pack again. Check line 7 of `godot_llvm.objects` for the [expected ABI](settings.md#export-files). Relink every target from the new export and collect a new training profile if you use [PGO](optimization.md).

If your game reads GDScript source as text, move that data into a separate resource. Linked scripts still resolve by their original paths, but reading those paths returns empty source.

## 1. Choose the host editor

[Install from a release](install.md) or [build from source](build-from-source.md). Keep the `editor` variable
from the chosen instructions. Run the following commands in the checkout that matches the editor.
For a Windows host using PowerShell, follow the [Windows steps](desktop.md#windows).

Keep the modules and renderers that your game uses. The build script passes extra options to SCons.
A custom module or precision change can require the same option on the template.

## 2. Set the paths

Use the same Bash or Zsh session for the platform chapters.
Use the absolute path of the folder that contains `project.godot`.

```sh
set -o pipefail
engine=$(python3 scripts/build.py --prepare | tail -1)
project="$PWD/tests/project"
out="$PWD/target/game"
gen="$project/.godot/godot-llvm"
mkdir -p "$out"
"$editor" --headless --path "$project" --import
```

Replace `tests/project` with your own game when ready. Keep output files outside your game directory.
If you changed `godot_llvm/export/generated_directory`, set `gen` to its absolute path.

## 3. Select a preset

Open **Project → Export** in the custom editor. Create a preset for your target or select an existing one.
Save all scripts. Check the preset name in `export_presets.cfg`.
Use its exact spelling in every export command.

| Target | Preset in the test game | Next step |
|---|---|---|
| macOS ARM64, Linux x86-64 | `macOS`, `Linux` | [Link a desktop executable](desktop.md) |
| Windows x86-64 | Create a Windows Desktop preset | [Build on Windows](desktop.md#windows) |
| Android | `Android` | [Build an APK](android.md) |
| iOS ARM64, device and simulator | `iOS` | [Build an Xcode project](ios.md) |
| WebAssembly | `Web`, `Web Threads` | [Build the browser package](web.md) |

The export plugin enables AOT by default. It writes one directory per target architecture.
On iOS, device and simulator builds use separate subdirectories even though both use ARM64.
The first export uses `--export-pack`. It produces the object files before you build the template.

> After changing scripts, the selected script set or the execution mode, export the pack again and relink each template.
> If you upgrade the compiler, also rebuild the editor and collect a new training profile.
