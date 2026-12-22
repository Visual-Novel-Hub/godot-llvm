# Why godot-llvm?

godot-llvm is a GDScript compiler and a shader compiler for Godot 4.8.

| Compiler | Input | Technology | Output | Availability |
|---|---|---|---|---|
| [GDScript compiler](gdscript.md) | GDScript | LLVM | CPU instructions or WebAssembly | Release and source-built editors |
| [Shader compiler](shaders.md) (experimental) | Godot shaders and GLSL | MLIR | SPIR-V. Converters write GLSL or WGSL from it when the target needs them. | Release and source-built editors |

Both compilers run in the custom Godot editor. You can use one without the other. Players need neither compiler.

If your game spends much of each frame on GDScript math, you can compile that math ahead of time (AOT).
Keep the same scripts. The editor compiles them during export.

## One loop, three vector types

```gdscript
func three(x: Vector3, n: int) -> Vector3:
    var y := Vector3(0.5, -0.5, 1.25)
    for i in n:
        x = (x + y) * 0.99999 - y * 0.5
    return x
```

The [vector benchmark](vectors.md) runs this calculation 180,000 times per type.
It compares Godot's virtual machine (VM) with AOT and link-time optimization (LTO).
On an Apple M5 Pro, the compiled loop kept the coordinates in registers across iterations.

| Type | VM (µs) | AOT + LTO (µs) | Speedup |
|---|---:|---:|---:|
| `Vector2` | 1,575.5 | 216.0 | **7.25×** |
| `Vector3` | 1,815.0 | 220.5 | **8.28×** |
| `Vector4` | 1,869.5 | 214.5 | **8.68×** |

For `Vector3`, the difference between median times was about **1.59 ms**.
The effect on frame time depends on how much work your scripts do. In a separate [rendering test](https://github.com/Visual-Novel-Hub/godot-llvm/blob/master/benchmarks/drednout/README.md#rendering-with-metal), both modes reached about 120 FPS at 720p.

## What changes in your build?

Use the patched Godot 4.8-stable editor and its export templates. Export the game as usual.
The editor compiles the scripts and places them in a library that ships with the game. You need no compiler or SDK for this.
After you change a script, export again. Players install nothing.

You can also [link the scripts into a template](install.md#optional-link-a-template-for-your-game) for one game. Web and iOS need this for native GDScript.

Godot loads the compiled classes and handles objects, signals and resources. The pack omits GDScript files.
By default the VM runs functions without a native binding.
Use [full bytecode](settings.md#full-bytecode) to compare the same executable and pack with AOT on and off, or build a [strict template](settings.md#strict-mode) without the interpreter.

## Compile shaders with MLIR

The [shader compiler](shaders.md) optimizes vertex, fragment and compute stages for Forward+ and Mobile.
It produces SPIR-V for Vulkan, Metal, Direct3D 12 and WebGPU.

The shader compiler also supports **Compatibility**. The editor can [bake 2D and 3D shaders](gpu.md#bake-compatibility-shaders)
for OpenGL, OpenGL ES 3 and WebGL 2, even when GDScript AOT is off.
[Record a playthrough](gpu.md#capture-dynamic-variants) to include runtime materials and lighting variants.
The game uses Godot's original GLSL when a baked program is missing or fails to link.

## Choose a path

- **Make a game.** [Install from a release](install.md) on Apple Silicon or Windows x86-64. There is nothing else to install.
- **Test a source build.** [Install the build tools](build-from-source.md) and [run the sample](first-game.md).
- **Link a template for one game.** [Prepare your project](project.md), then select [desktop](desktop.md), [Android](android.md), [iOS](ios.md) or [Web](web.md).
- **Check the numbers.** [Read the vector benchmark](vectors.md) and [compare native and VM execution](troubleshooting.md).
- **Compile shaders.** The release editor includes the shader compiler. [Choose a shader path](gpu.md#shader-paths).
- **Work on the compilers.** Follow the [architecture diagrams](architecture.md) from export to runtime.
