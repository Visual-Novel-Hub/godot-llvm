# Install from a release

## Export a game with the downloads only

You need two files from a release and no compiler, SDK or Rust toolchain.
Releases after 0.14.3 include the second file.

1. Install the editor for [macOS](#apple-silicon-on-macos-26-or-later) or [Windows](#windows-x86-64).
2. Download `godot-llvm-export-templates.tpz` from the same release.
3. In the editor, open **Editor → Manage Export Templates**, choose the button for a TPZ file and select the download.
4. Open **Project → Export**, add a preset and click **Export Project**.

The file contains the templates for Windows, Linux, macOS, Android, iOS, visionOS and Web.
Android needs the Java and Android SDK paths and iOS needs Xcode, as in any Godot editor.

The editor compiles GDScript with LLVM and places the result in a library next to the game:

| Export | GDScript | Extra file |
|---|---|---|
| macOS | Native | `libgodot_llvm.*.dylib` inside the app |
| Windows x64 and ARM64 | Native | `godot_llvm.*.dll` next to the executable |
| Linux | Native | `libgodot_llvm.*.so` next to the executable |
| Android | Native | Inside the APK or AAB |
| Web, iOS, visionOS, Windows x86-32 | Godot's VM | None |

Ship the library together with the game. For native GDScript on Web and iOS, [link a template for your game](#build-a-game-with-the-downloaded-editor).

> The templates use the folder `4.8.stable`, like the official ones. Installing them replaces the official
> Godot 4.8 templates for every editor of this user. To go back, download the official templates again.

## Choose an editor

Choose an editor for the computer that runs Godot. You can export for other platforms from the same editor.
For Linux, custom modules or a different engine configuration, [build from source](build-from-source.md).

Open [GitHub Releases](https://github.com/Visual-Novel-Hub/godot-llvm/releases) and choose a tag.
These examples use [v0.14.3-480](https://github.com/Visual-Novel-Hub/godot-llvm/releases/tag/v0.14.3-480),
which pairs godot-llvm 0.14.3 with Godot 4.8.0. Under **Assets**, download the editor ZIP for your host.
The **Source code** archives contain the sources for building Godot.

**Upgrading from 0.6.0?** The [manifest](settings.md#export-files) still uses ABI 17.
Export the pack again with the new editor. Relink each template from the matching tag.
For Android Vulkan exports, rebuild the [shader cache](android.md#graphics-drivers) with the matching editor and template.
For upgrades from 0.4.0, this also adds [recursive calls that resume after a child returns](runtime.md#recursion-with-work-after-the-call).
If you are coming from ABI 16, follow the [project migration steps](project.md#upgrading-from-abi-16) first.

The editor includes the [GDScript compiler](gdscript.md) and its LLVM library. You can open projects and export packs without installing Rust, Python or a separate LLVM toolchain.

| Component | macOS ZIP | Windows ZIP |
|---|---|---|
| [GDScript compiler](gdscript.md) with LLVM | Yes | Yes |
| [WGSL baker](web.md#shader-conversion) with Tint for WebGPU | Yes | Yes |
| [Shader compiler](shaders.md) with MLIR and SPIRV-Tools | Yes | Yes |
| LLD linker for the compiled scripts | Yes | Yes |

Release 0.14.3 and earlier contain only the GDScript compiler.
The [GPU guide](gpu.md) lists the optional components that require a source build.

## Apple Silicon on macOS 26 or later

1. Download [`godot-llvm-macos-arm64.zip`](https://github.com/Visual-Novel-Hub/godot-llvm/releases/download/v0.14.3-480/godot-llvm-macos-arm64.zip) and extract it in Finder.
2. Rename `Godot.app` to `Godot LLVM.app` and move it to `/Applications` so you can keep your existing editor.
3. Open the app. It has an ad hoc signature and no Apple notarization. If macOS blocks it, review
   [Apple's instructions](https://support.apple.com/en-us/102445) and verify the source before opening it.

Run the executable from Terminal. This build uses Metal and OpenGL. It can bake Vulkan shaders for Android.

```sh
editor="/Applications/Godot LLVM.app/Contents/MacOS/Godot"
"$editor" --headless --version
```

## Windows x86-64

Download [`godot-llvm-windows-x86_64.zip`](https://github.com/Visual-Novel-Hub/godot-llvm/releases/download/v0.14.3-480/godot-llvm-windows-x86_64.zip) and extract the entire archive.
Extract all files into one folder. The editor starts the other programs from there. This build supports Vulkan and OpenGL.
For example, run these commands in PowerShell with the ZIP in Downloads.

```powershell
$dir = "$HOME\Apps\godot-llvm-v0.14.3-480"
Expand-Archive "$HOME\Downloads\godot-llvm-windows-x86_64.zip" -DestinationPath $dir
$editor = "$dir\godot.windows.editor.x86_64.console.exe"
& $editor --headless --version
```

Launch `godot.windows.editor.x86_64.exe` for the graphical editor.

## Build a game with the downloaded editor

Follow this section to put the compiled scripts into the game's executable. The installed templates need none of these steps.
A linked template makes calls between scripts and the engine cheaper and is the only native option for Web and iOS.

For this release, expect `4.8.stable.custom_build`. Keep the release tag with the editor path.
The version string identifies the engine but does not include the godot-llvm version.

The editor writes a game pack and native objects. To make a playable build, link those objects into a
custom export template from **the same tag**. Clone the matching sources outside the game.

```sh
git clone --branch v0.14.3-480 --depth 1 https://github.com/Visual-Novel-Hub/godot-llvm.git godot-llvm-v0.14.3-480
cd godot-llvm-v0.14.3-480
```

Install Python 3.14 with `venv` and `pip`, `patch` and the target's build tools.
Continue with [project paths](project.md#2-set-the-paths) or the [Windows steps](desktop.md#windows).
Use [the source build instructions](build-from-source.md) for compiler development or the full [test suite](first-game.md).
