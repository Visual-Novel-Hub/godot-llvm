# Desktop

Start with the [host editor and shell variables](project.md). The commands below produce a runnable executable and a separate pack.
Use a host with a toolchain for the target. An LLVM backend alone can emit objects, but the platform linker still needs its SDK.

## macOS and Linux

Select one row. The preset name and architecture must match the game.

| Machine | `preset` | `platform` | `arch` |
|---|---|---|---|
| Apple Silicon | `macOS` | `macos` | `arm64` |
| Intel Mac | A macOS preset for Intel | `macos` | `x86_64` |
| Linux x86-64 | `Linux` | `linuxbsd` | `x86_64` |

```sh
# Apple Silicon
preset=macOS
platform=macos
arch=arm64
```

```sh
# Linux x86-64
preset=Linux
platform=linuxbsd
arch=x86_64
```

Export the pack. Check the first seven lines of the manifest against the [build settings](settings.md).

```sh
dir="$gen/$platform/$arch/release"
mkdir -p "$out/$platform"
game="$out/$platform/game"
"$editor" --headless --path "$project" --export-pack "$preset" "$game.pck"
head -n 7 "$dir/godot_llvm.objects"
```

Link the template. Copy the executable beside `game.pck` before another build replaces it.

```sh
python3 scripts/build.py platform="$platform" arch="$arch" target=template_release \
  godot_llvm_generated="$dir"
cp "$engine/bin/godot.$platform.template_release.$arch" "$game"
GODOT_LLVM_TRACE=1 "$game" --headless --quit-after 10
GODOT_LLVM_DISABLE=1 "$game" --headless --quit-after 10
```

Run `"$game"` without the test flags for an interactive session.
For macOS, this produces a command-line executable. A distributable `.app` also requires a bundle and the appropriate signing steps.
For a universal preset, build each architecture with its own manifest before you combine the binaries.

## Windows

Create a Windows Desktop preset named `Windows` with architecture `x86_64`.
Export on the desktop host that has the custom editor.

```sh
"$editor" --headless --path "$project" --export-pack Windows "$out/game.pck"
ls "$gen/windows/x86_64/release"
```

Copy `game.pck` and the entire `release` directory to the Windows build host.
Use the same godot-llvm revision there. Install Python, `patch` and the [Windows build tools](https://docs.godotengine.org/en/stable/engine_details/development/compiling/compiling_for_windows.html).
Open a Developer PowerShell with MSVC and the Windows SDK.
This example assumes you copied the files to `C:\build\game`.

```powershell
$engine = python scripts/build.py --prepare | Select-Object -Last 1
$out = 'C:\build\game'
python scripts/build.py platform=windows arch=x86_64 target=template_release "godot_llvm_generated=$out\release"
Copy-Item "$engine\bin\godot.windows.template_release.x86_64.exe" "$out\game.exe"
& "$out\game.exe" --headless --quit-after 10
```

Keep the executable, matching PCK and any runtime libraries that your game uses together.
The exporter targets the MSVC ABI. The sample project has no Windows preset.
The automated smoke test does not run the Windows executable.

For a debug build on any desktop, change all three [profile settings](settings.md#profiles) together.
