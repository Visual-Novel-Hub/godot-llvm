# Prepare your project

An **export preset** selects the target and its options. An **export template** contains Godot and your compiled functions.
The **pack** contains the game data and the script fingerprint. Keep the template and pack together.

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
| WebAssembly | `Web`, `Web Threads` | [Build the browser package](web.md) |

The export plugin enables AOT by default. It writes one directory per target architecture.
The first export uses `--export-pack`. It produces the object files before you build the template.

> After a script change, export the pack again. Relink the template for each target.
> If you upgrade the compiler, also rebuild the editor and collect a new training profile.
