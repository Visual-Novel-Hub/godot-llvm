# godot-llvm

**A GDScript compiler and a shader compiler for Godot 4.8.** Keep your scripts in GDScript. Keep your Godot shaders. Compile them in a custom editor.

| Compiler | Technology | What it does | Availability |
|---|---|---|---|
| [GDScript compiler](docs/src/gdscript.md) | **LLVM** | Compiles scripts ahead of time (AOT) to CPU instructions or WebAssembly | Release and source-built editors |
| [Shader compiler](docs/src/shaders.md) (experimental) | **MLIR** | Optimizes vertex, fragment and compute stages and writes SPIR-V for the GPU | Release and source-built editors |

You can use one compiler without the other. Players need neither compiler.

[Demo](https://visual-novel-hub.github.io/godot-llvm/black-hole.html) · [Read the guide](https://visual-novel-hub.github.io/godot-llvm/) · [Install from a release](docs/src/install.md) · [Build from source](docs/src/build-from-source.md) · [Build your game](docs/src/project.md) · [Architecture](docs/src/architecture.md) · [Agent skill](.agents/skills/godot-llvm/SKILL.md)

## Platforms and graphics drivers

Choose a renderer for your scene. The [GPU guide](docs/src/gpu.md) compares lighting, effects, compute shaders and device limits.
The GDScript compiler produces code for the CPU. The shader compiler produces code for the GPU.

| Target | Forward+ and Mobile | Compatibility |
|---|---|---|
| Mac with Apple Silicon | Metal, optional Vulkan via MoltenVK | OpenGL |
| Intel Mac | Vulkan via MoltenVK | OpenGL |
| Linux | Vulkan | OpenGL |
| Windows | Vulkan, optional Direct3D 12 | OpenGL |
| Android | Vulkan | OpenGL ES 3 |
| [iPhone and iPad](docs/src/ios.md), ARM64 | Metal | OpenGL ES 3 |
| iOS Simulator on Apple Silicon | Unsupported | OpenGL ES 3 |
| Web | WebGPU | WebGL 2 |

The [release editors](docs/src/install.md) use Metal on Apple Silicon and Vulkan on Windows for Forward+ and Mobile.
Both support WebGPU export.
Both include the GDScript compiler (LLVM), the shader compiler (MLIR), the WGSL baker (Tint) and the LLD linker.

### Bake Vulkan shaders for Android

Keep `.godot/exported` between exports to reuse unchanged Vulkan shader groups.
For Forward+, the baker includes both FSR 1 precision groups so the device can select one at startup.
The editor can bake these shaders on a Mac running Metal. Follow the [Android guide](docs/src/android.md#graphics-drivers) to package the cache and check it against the device log.

The shader compiler targets SPIR-V 1.6 and Vulkan 1.3 for desktop and mobile by default. Vulkan exports can [select](docs/src/gpu.md#select-the-vulkan-target) Vulkan 1.1 or 1.2 and SPIR-V 1.3 to 1.5 for older devices. WebGPU uses SPIR-V 1.3 and Vulkan 1.1 with Tint for WGSL conversion.

### Export a WebGPU game

With the [release templates](docs/src/web.md#use-the-installed-templates), export the Web preset from the editor. The game uses WebGPU with a WebGL 2 fallback.
You need no Emscripten, and GDScript runs on the VM.
To compile GDScript to WebAssembly, use a [matching checkout and editor](docs/src/install.md#optional-link-a-template-for-your-game).
Activate Emscripten. Use an existing Web preset.

```sh
python3 scripts/export_web.py "$editor" "$project" target/web-game --runtime
```

The [Web exporter](docs/src/web.md) keeps Forward+ or Mobile for WebGPU. It selects Mobile for Compatibility projects.
Add `--webgpu-method mobile` to try Mobile without changing the game.
Mobile can reduce GPU work but omits SSAO and volumetric fog.

The default template can start WebGL 2 if WebGPU initialization fails.
Serve the game over HTTPS or localhost. Threaded games need [isolation headers](docs/src/web.md#3-export-and-serve).

## What changes in a vector loop?

```gdscript
func three(x: Vector3, n: int) -> Vector3:
    var y := Vector3(0.5, -0.5, 1.25)
    for i in n:
        x = (x + y) * 0.99999 - y * 0.5
    return x
```

Each iteration needs the previous result. On Apple Silicon, LLVM keeps the vector in a register.
A vector add and a fused multiply-add update all three coordinates.

| 180,000 iterations | Godot VM | AOT | AOT + LTO | Speedup with LTO over VM |
|---|---:|---:|---:|---:|
| `Vector2` | 1,575.5 µs | 214.5 µs | 216.0 µs | **7.25×** |
| `Vector3` | 1,815.0 µs | 214.0 µs | 220.5 µs | **8.28×** |
| `Vector4` | 1,869.5 µs | 214.0 µs | 214.5 µs | **8.68×** |

Apple M5 Pro · macOS ARM64 · Godot 4.8-stable · LLVM 23.1.7 · ABI 12 · release build.
Times are medians. Speedups use paired runs. Link-time optimization (LTO) had no clear effect on this single script.
[See the loop, instructions and confidence intervals](docs/src/vectors.md) or [recalculate from the CSV](benchmarks/vectors/abi12.csv).

**Profile your game first.** A simulation that spends most of its time in GDScript math has room to improve.
Rendering, physics and engine calls still cost time. In the [Metal demo](benchmarks/drednout/README.md#rendering-with-metal), both builds ran at about 120 FPS at 720p.

## How it works

1. Download the Godot editor and the export templates from a release.
2. Export your game. The GDScript compiler uses LLVM to compile eligible functions. The editor links them into a library that ships with the game.
3. If you use the shader compiler, bake the shaders into the pack during the same export. MLIR optimizes eligible stages.

The library includes class metadata. The exporter omits GDScript files from the pack.
You can also [link the compiled functions into a template](docs/src/install.md#optional-link-a-template-for-your-game) for one game. Web and iOS need this for native GDScript.
By default, only functions that need the virtual machine (VM) retain bytecode.

Choose [strict mode](docs/src/settings.md#strict-mode) to remove the interpreter or [full bytecode](docs/src/settings.md#full-bytecode) to compare native and VM execution.
For an existing build, follow the [ABI 17 upgrade steps](docs/src/project.md#upgrading-from-abi-16).
Players need no LLVM, MLIR or Rust. After script changes, export again.

## Install from a release

1. Download the editor ZIP for macOS or Windows from [Releases](https://github.com/Visual-Novel-Hub/godot-llvm/releases).
2. Download `godot-llvm-export-templates.tpz` from the same release and install it in the editor.
3. [Export your game](docs/src/install.md#export-a-game-with-the-downloads-only).

**There is nothing else to install.** LLVM, MLIR, Tint and the linker are inside the editor. You need no Rust, Python, compiler or copy of this repository.
As in the standard Godot editor, Android also needs the JDK and Android SDK, and iOS needs Xcode.
This applies to release 0.15.0 and later.

The export contains native GDScript on Windows, macOS, Linux and Android. Web and iOS use the VM unless you [link a template](docs/src/install.md#optional-link-a-template-for-your-game) for your game.

## Build from source

[Install the build tools and compile the editor](docs/src/build-from-source.md).
To test the compiler on Apple Silicon or Linux x86-64, run the following commands with the build tools installed.

```sh
git clone https://github.com/Visual-Novel-Hub/godot-llvm.git
cd godot-llvm
python3 scripts/verify.py
```

This builds a minimal editor and runs the [sample game](tests/project/main.gd) in debug and release modes.
Check for `debug passed` and `release passed`. [Read the traces](docs/src/first-game.md) to see which functions ran natively.

## Link a template for your game

The release templates need none of these steps. For native GDScript on Web and iOS, or for a source build,
[prepare your project](docs/src/project.md), then choose the target.

| Target | Guide |
|---|---|
| macOS, Linux, Windows | [Link an executable with its matching pack](docs/src/desktop.md) |
| Android | [Build native libraries and package an APK or AAB](docs/src/android.md) |
| iOS 15+ | [Export an Xcode project for devices and Apple Silicon simulators](docs/src/ios.md) |
| Web | [Export single-threaded or threaded WebAssembly](docs/src/web.md) |

For iOS, use a matching source-built editor on macOS with Xcode. The export helper builds separate ARM64 libraries for devices and simulators. Sign device builds in Xcode.

See [GDScript support](docs/src/gdscript.md), the [shader compiler](docs/src/shaders.md), [build settings](docs/src/settings.md) and [troubleshooting](docs/src/troubleshooting.md).

For coding agents, start with [AGENTS.md](AGENTS.md). For documentation changes, [build the mdBook locally](docs/src/development.md#build-the-book).

## License

You can use godot-llvm under either the [MIT License](LICENSE-MIT) or the [Apache License 2.0](LICENSE-APACHE), at your option.
Godot and other third-party components retain their own licenses.
