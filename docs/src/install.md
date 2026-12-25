# Install from a release

Download the editor and the export templates. They contain everything the compilers need.

**You do not need to install** Rust, LLVM, MLIR, Clang, LLD, SPIRV-Tools, Tint, Python, Emscripten, the Android NDK or Visual Studio.
You also do not need this repository or a template built for your game.

> This applies to release 0.15.0 and later. Earlier releases have no templates, and their editors contain only the GDScript compiler.

## Export a game with the downloads only

1. Install the editor for [macOS](#apple-silicon-on-macos-26-or-later) or [Windows](#windows-x86-64).
2. Download `godot-llvm-export-templates.tpz` from the same release.
3. In the editor, open **Editor → Manage Export Templates**, choose the button for a TPZ file and select the download.
4. Open **Project → Export**, add a preset, leave **Custom Template** empty and click **Export Project**.

After you change a script, repeat only step 4.

| Export | GDScript | Ship with the game | Also install |
|---|---|---|---|
| Windows x64 and ARM64 | Native | `godot_llvm.*.dll` next to the executable | Nothing |
| Linux | Native | `libgodot_llvm.*.so` next to the executable | Nothing |
| macOS | Native | Nothing, the library is inside the app | Nothing |
| Android | Native | Nothing, the library is inside the APK or AAB | JDK 17 and the Android SDK. The editor can download both. |
| Web | Godot's VM | Nothing | Nothing |
| iOS, visionOS | Godot's VM | Nothing | Xcode |
| Windows x86-32 | Godot's VM | Nothing | Nothing |

The standard Godot editor needs the same Android SDK and Xcode. If the Android SDK or JDK is missing, the **Export** window offers to set them up with **Setup Android Build**.
You can also set existing paths under **Editor Settings → Export → Android**. An APK export does not use the NDK.
Keep the exported files together. The game stops at startup if its library is missing.
Shaders are compiled in the editor, so this table does not affect them. Web games use [WebGPU](web.md#use-the-installed-templates) with a WebGL 2 fallback.

For native GDScript on Web and iOS, [link a template for your game](#optional-link-a-template-for-your-game).

> The templates use the folder `4.8.stable`, like the official ones. Installing them replaces the official
> Godot 4.8 templates for every editor of this user. To go back, download the official templates again.

### Install the templates and export from a terminal

A TPZ is a ZIP archive with a `templates` folder. Copy its files into the folder of the editor's version.
Use the `editor` variable from the installation steps below.

```sh
# macOS
folder="$HOME/Library/Application Support/Godot/export_templates/4.8.stable"
mkdir -p "$folder"
unzip -jo godot-llvm-export-templates.tpz 'templates/*' -d "$folder"
"$editor" --headless --path "$project" --import
"$editor" --headless --path "$project" --export-release macOS "$PWD/game.zip"
```

```powershell
# Windows
$folder = "$env:APPDATA\Godot\export_templates\4.8.stable"
New-Item -ItemType Directory -Force $folder | Out-Null
Copy-Item godot-llvm-export-templates.tpz templates.zip
Expand-Archive templates.zip -DestinationPath templates
Copy-Item templates\templates\* $folder -Force
& $editor --headless --path $project --import
& $editor --headless --path $project --export-release "Windows Desktop" "$PWD\game.exe"
```

The last argument but one is the name of your preset.

## Choose an editor

Choose an editor for the computer that runs Godot. You can export for other platforms from the same editor.
For Linux, custom modules or a different engine configuration, [build from source](build-from-source.md).

Open [GitHub Releases](https://github.com/Visual-Novel-Hub/godot-llvm/releases) and choose a tag.
These examples use [v0.15.1-480](https://github.com/Visual-Novel-Hub/godot-llvm/releases/tag/v0.15.1-480),
which pairs godot-llvm 0.15.1 with Godot 4.8.0. Under **Assets**, download the editor ZIP for your host.
The **Source code** archives contain the sources for building Godot.

**Upgrading from 0.6.0?** The [manifest](settings.md#export-files) still uses ABI 17.
Export the pack again with the new editor. Relink each template from the matching tag.
For Android Vulkan exports, rebuild the [shader cache](android.md#graphics-drivers) with the matching editor and template.
For upgrades from 0.4.0, this also adds [recursive calls that resume after a child returns](runtime.md#recursion-with-work-after-the-call).
If you are coming from ABI 16, follow the [project migration steps](project.md#upgrading-from-abi-16) first.

The ZIP contains all compilers and tools.

| Component | macOS ZIP | Windows ZIP |
|---|---|---|
| [GDScript compiler](gdscript.md) with LLVM | Yes | Yes |
| [WGSL baker](web.md#shader-conversion) with Tint for WebGPU | Yes | Yes |
| [Shader compiler](shaders.md) with MLIR and SPIRV-Tools | Yes | Yes |
| LLD linker for the compiled scripts | Yes | Yes |

The [GPU guide](gpu.md) lists the optional components that require a source build.

## Apple Silicon on macOS 26 or later

1. Download [`godot-llvm-macos-arm64.zip`](https://github.com/Visual-Novel-Hub/godot-llvm/releases/download/v0.15.1-480/godot-llvm-macos-arm64.zip) and extract it in Finder.
2. Rename `Godot.app` to `Godot LLVM.app` and move it to `/Applications` so you can keep your existing editor.
3. Open the app. It has an ad hoc signature and no Apple notarization. If macOS blocks it, review
   [Apple's instructions](https://support.apple.com/en-us/102445) and verify the source before opening it.

Run the executable from Terminal. This build uses Metal and OpenGL. It can bake Vulkan shaders for Android.

```sh
editor="/Applications/Godot LLVM.app/Contents/MacOS/Godot"
"$editor" --headless --version
```

## Windows x86-64

Download [`godot-llvm-windows-x86_64.zip`](https://github.com/Visual-Novel-Hub/godot-llvm/releases/download/v0.15.1-480/godot-llvm-windows-x86_64.zip) and extract the entire archive.
Extract all files into one folder. The editor starts the other programs from there. They need no Visual C++ Redistributable. This build supports Vulkan and OpenGL.
For example, run these commands in PowerShell with the ZIP in Downloads.

```powershell
$dir = "$HOME\Apps\godot-llvm-v0.15.1-480"
Expand-Archive "$HOME\Downloads\godot-llvm-windows-x86_64.zip" -DestinationPath $dir
$editor = "$dir\godot.windows.editor.x86_64.console.exe"
& $editor --headless --version
```

Launch `godot.windows.editor.x86_64.exe` for the graphical editor.

## Optional: link a template for your game

Most games do not need this section. The installed templates already run GDScript as native code on Windows, Linux, macOS and Android.
Link a template to get native GDScript on Web or iOS, to make calls between scripts and the engine cheaper,
or to ship an executable without the extra library. This path needs a compiler and the target's SDK.

For this release, expect `4.8.stable.custom_build`. Keep the release tag with the editor path.
The version string identifies the engine but does not include the godot-llvm version.

The editor writes a game pack and native objects. To make a playable build, link those objects into a
custom export template from **the same tag**. Clone the matching sources outside the game.

```sh
git clone --branch v0.15.1-480 --depth 1 https://github.com/Visual-Novel-Hub/godot-llvm.git godot-llvm-v0.15.1-480
cd godot-llvm-v0.15.1-480
```

Install Python 3.14 with `venv` and `pip`, `patch` and the target's build tools.
Continue with [project paths](project.md#2-set-the-paths) or the [Windows steps](desktop.md#windows).
Use [the source build instructions](build-from-source.md) for compiler development or the full [test suite](first-game.md).
