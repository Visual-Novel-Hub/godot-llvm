# GPU support

Choose a renderer for the scene. Choose a graphics driver for the target device.
Choose a shader compiler for the editor only if you need custom shader compilation.

- A **renderer** selects the lighting model, render passes and effects.
- A **driver** sends work to the GPU through a graphics API.
- A **shader compiler** translates programs that run on the GPU.

GDScript AOT produces CPU instructions or WebAssembly. It does not move GDScript loops to the GPU.
Use a compute shader for parallel GPU work. Check [compute support](#compute-and-custom-shaders) before you choose a target.

## Platforms and drivers

The table describes the [release editors](install.md) and the target templates you can build from this tag.
The editor and game can use different drivers. Include the required driver and renderer in each game template.

| Target | Forward+ and Mobile | Compatibility | Build and test |
|---|---|---|---|
| macOS, Apple Silicon | Metal | OpenGL | The macOS ZIP includes Metal. For Vulkan, build with MoltenVK. See [Desktop](desktop.md#macos-and-linux). |
| macOS, Intel | Vulkan via MoltenVK | OpenGL | Build from source. Metal requires arm64 in this tree. Use an Intel preset and template. |
| Linux | Vulkan | OpenGL | Build the editor and [Linux template](desktop.md#macos-and-linux) from source. Check the Vulkan driver on the target. |
| Windows | Vulkan, optional Direct3D 12 | OpenGL | The Windows ZIP uses `d3d12=no`. For Direct3D 12, build with its dependencies and `d3d12=yes`. See [Windows](desktop.md#windows). |
| Android | Vulkan | OpenGL ES 3 | Build a library for each [Android ABI](android.md). Test the APK on the target GPU. |
| Web | WebGPU | WebGL 2 | Build a [Web template](web.md) with Emscripten. Check the browser log after startup. |
| iOS | No export target | No export target | The godot-llvm exporter cannot produce an iOS game. |

The browser uses the Web row even on Android or macOS.
The desktop option `webgpu=yes` adds a shader baker to the editor. It does not select WebGPU for a desktop game.
Check the startup log for the active graphics API, renderer and device.
A successful object build alone does not establish GPU support.

## Renderer features

These are Godot renderer capabilities. The driver, device limits and shader variants can restrict them further.
See the [Godot renderer tables](https://docs.godotengine.org/en/stable/tutorials/rendering/renderers.html) for the complete engine comparison.

| Feature | Compatibility | Mobile | Forward+ |
|---|---|---|---|
| Lighting | Forward, extra passes for shadows | Forward, lights per mesh | Forward, lights per region of the camera view |
| Omni and spot lights | 8 of each per mesh by default | 8 of each per mesh | 512 per cluster by default |
| Default color buffer | RGBA8 | RGB10A2 | RGBA16F |
| Shadows, lightmaps, glow, tone mapping and ordinary fog | Yes | Yes | Yes |
| Volumetric fog and screen-space reflections | No | No | Yes |
| Screen-space ambient occlusion (SSAO) | Yes in Godot 4.8 | No | Yes |
| Indirect light from SSIL, VoxelGI or SDFGI | No | No | Yes |
| 3D multisample antialiasing (MSAA) | Yes | Yes | Yes |
| FXAA and SMAA | No | Yes | Yes |
| Temporal antialiasing and FSR2 | No | No | Yes |
| Screen and depth textures | Yes | Yes | Yes |
| Normal and roughness buffer | No | No | Yes |
| Compute shaders and compositor effects | No | Yes | Yes |

Choose Mobile when the scene fits its light limits and effects.
A smaller color buffer can reduce memory traffic. Mobile can also combine several draws in one render pass.
HDR 2D can change the Mobile color format to RGBA16F.
Choose Forward+ when the scene needs volumetric fog, many overlapping lights or the normal and roughness buffer.
Check the result in dark areas and near bright lights after a renderer change.

## Compute and custom shaders

Forward+ and Mobile use Godot's `RenderingDevice` interface.
Read the [Godot compute guide](https://docs.godotengine.org/en/stable/tutorials/shaders/compute_shaders.html) before you create buffers or dispatch work.

1. Check `RenderingServer.get_current_rendering_driver_name()` and `RenderingServer.get_current_rendering_method()`.
2. Check `RenderingServer.get_rendering_device()` before you use the device.
3. Check buffer limits, workgroup sizes and texture usage on the actual device.
4. Check the output against known values. A successful pipeline creation does not establish the result.
5. Provide another path if the game requires compute and the browser starts WebGL 2.

For example, check `texture_is_format_supported_for_usage()` before an atomic write to an R32_UINT storage image.
Check subgroup operations and narrow arithmetic separately. A compiler can emit an instruction that a device cannot run.
On WebGPU, avoid assumptions about input attachments, arrays of texture bindings or views that reinterpret unrelated formats.
Test custom shaders on every required browser and adapter.

## Shader paths

| Path | Selection | Result |
|---|---|---|
| Standard desktop or Android | Use the normal editor and target template. | Godot uses its graphics backend. Compatibility uses the OpenGL shader path. |
| Experimental LLVM | Build the editor with `GODOT_LLVM_SHADER_IR=1`. | LLVM compiles eligible vertex, fragment and compute stages to SPIR-V. |
| WebGPU at startup | Use `scripts/export_web.py` with `--runtime`. | The Web template converts uncached stages to WGSL in the browser. |
| WebGPU at export | Build the editor with `webgpu=yes`. Run the final export in a graphics session. | The baker stores WGSL in the pack. The browser can still compile missing variants. |
| WebGL 2 only | Build the [manual template](web.md#manual-export) with `webgpu=no` and `opengl3=yes`. | The browser uses Compatibility. |

SPIR-V is an intermediate shader format. WGSL is the shading language that the browser accepts for WebGPU.
The converter adapts SPIR-V resources and operations before Ludicon SPIRV-Cross emits WGSL.
The browser creates the final GPU pipelines. Neither Web path runs LLVM in the browser.

### LLVM stages and limits

The release ZIPs include LLVM for GDScript. They omit the experimental shader compiler and the WebGPU baker.
These two source options work independently. For example, build with `webgpu=yes` alone to bake WGSL with glslang.

The experimental editor uses bundled glslang to parse and link GLSL.
LLVM processes each eligible stage. The editor checks the SPIR-V version, checks the binary with `spirv-val` and compares resource bindings.
The target depends on the stage request.

| Request | Behavior in this revision |
|---|---|
| Metal | The LLVM target emits SPIR-V 1.6. The Metal test compares pixels and compute results. |
| Direct3D 12 | The LLVM target supports the 1.5 request. Test the actual driver before distribution. |
| Native Vulkan | The compiler lowers ordinary raster and compute stages to SPIR-V 1.3 and validates them for Vulkan 1.1. |
| WebGPU baker | The baker requests 1.6. The LLVM path rejects integer or float types with widths other than 32 bits. |
| OpenGL, OpenGL ES and WebGL 2 | Compatibility bypasses the LLVM SPIR-V path. |

Normal mode lets glslang generate SPIR-V for unsupported stages.
In an editor with the experiment, [strict mode](settings.md#strict-mode) can turn a fallback into an export error.
It takes precedence over `GODOT_LLVM_SHADER_IR=0`.
Use the [compiler reference](development.md#compile-shader-stages-with-llvm) for prerequisites, supported operations and target triples.
See [shader optimization](development.md#shader-optimization) for O0 through O3, LTO, profile data, traces and dumps.

## Check the game

Use the [Metal test](development.md#compile-shader-stages-with-llvm) for the LLVM path.
Use the [Web test](web.md#shader-conversion) for browser rendering and startup fallback.
These tests cover different paths. Neither test establishes support on every platform.

Compare frame times with the same camera, internal 3D resolution, effects and frame limit.
Record the driver, device, renderer and build revision. Separate shader compilation from steady rendering.
A comparison between Mobile and Forward+ includes changes in lighting and effects.
Shader profile counts measure pipeline use on the CPU. Use GPU timestamps to measure GPU work.
