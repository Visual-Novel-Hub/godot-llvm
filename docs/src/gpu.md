# GPU support

Choose a renderer for the scene. Choose a graphics driver for the target device.
The optional shader compiler optimizes shaders in the editor.

- A **renderer** selects the lighting model, render passes and effects.
- A **driver** sends work to the GPU through a graphics API.
- A **shader compiler** translates programs that run on the GPU.

godot-llvm contains a compiler for each processor. The [GDScript compiler](gdscript.md) uses LLVM and produces CPU instructions or WebAssembly.
The [shader compiler](shaders.md) uses MLIR and produces SPIR-V for the GPU.

GDScript AOT does not move GDScript loops to the GPU. Use a compute shader for parallel GPU work. Check [compute support](#compute-and-custom-shaders) before you choose a target.

The shader compiler supports Forward+, Mobile and [Compatibility](#bake-compatibility-shaders).
With Compatibility, the editor optimizes shaders during export and the device compiles
the resulting GLSL. [Capture dynamic variants](#capture-dynamic-variants) to include
the programs used in your scenes.

## Platforms and drivers

The table lists the drivers available when building a game from this checkout.
Check the [release editors](install.md) separately for host support.
The editor and game can use different drivers. Include the required driver and renderer in each game template.

| Target | Forward+ and Mobile | Compatibility | Build and test |
|---|---|---|---|
| macOS, Apple Silicon | Metal | OpenGL | The macOS ZIP includes Metal. For Vulkan, build with MoltenVK. See [Desktop](desktop.md#macos-and-linux). |
| macOS, Intel | Vulkan via MoltenVK | OpenGL | Build from source. Metal requires arm64 in this tree. Use an Intel preset and template. |
| Linux | Vulkan | OpenGL | Build the editor and [Linux template](desktop.md#macos-and-linux) from source. Check the Vulkan driver on the target. |
| Windows | Vulkan, optional Direct3D 12 | OpenGL | The Windows ZIP uses `d3d12=no`. For Direct3D 12, build with its dependencies and `d3d12=yes`. See [Windows](desktop.md#windows). |
| Android | Vulkan | OpenGL ES 3 | Build a library for each [Android ABI](android.md). Test the APK on the target GPU. |
| iPhone and iPad, ARM64 | Metal | OpenGL ES 3 | [Export an Xcode project](ios.md) on macOS. Sign and run it on a device to check Metal. |
| iOS Simulator on Apple Silicon | Unsupported | OpenGL ES 3 | Use the [simulator library](ios.md#choose-a-target) and select Compatibility for mobile. |
| Web | WebGPU | WebGL 2 | Build a [Web template](web.md) with Emscripten. Check the browser log after startup. |

Browser games use the Web row on every platform.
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
| Desktop, Android and iOS | Select the driver in the target template. | With Compatibility, the driver compiles and links each vertex and fragment shader pair. |
| [Compatibility baking](#bake-compatibility-shaders) | An MLIR editor with OpenGL and a Compatibility export preset. | The pack carries optimized GLSL for the recorded variants, or for built-in effects and materials. |
| [MLIR shader compiler](shaders.md) (experimental) | Enabled by default in source builds with RenderingDevice. | MLIR compiles eligible vertex, fragment and compute stages to SPIR-V. |
| WebGPU at startup | Use `scripts/export_web.py` with `--runtime`. | The Web template converts uncached stages to WGSL in the browser. |
| WebGPU at export | Build the editor with `webgpu=yes`. Run the final export in a graphics session. | The baker stores WGSL in the pack. The browser can still compile missing variants. |
| WebGL 2 only | Build the [manual template](web.md#manual-export) with `webgpu=no` and `opengl3=yes`. | The browser uses Compatibility. |

SPIR-V is an intermediate shader format. WGSL is the shading language that the browser accepts for WebGPU.
The converter adapts SPIR-V resources and operations before Tint emits WGSL.
The browser creates the final GPU pipelines. Neither Web path runs MLIR in the browser.

### MLIR stages and limits

The release ZIPs include LLVM for GDScript. They omit MLIR and the WebGPU baker. [Build from source](shaders.md#build-an-mlir-editor) to get them.
The editor selects the target from the export destination even when the editor uses a different graphics API.

| Destination | SPIR-V | Validation environment | Next step |
|---|---|---|---|
| Vulkan RenderingDevice | 1.6 by default, [configurable](#select-the-vulkan-target) from 1.3 | Vulkan 1.3 by default, or 1.1 or 1.2 | Native Vulkan driver |
| Metal and Direct3D 12 RenderingDevice | 1.6 | Vulkan 1.3 | Native driver backend |
| WebGPU | 1.3 | Vulkan 1.1 | WebGPU resource adaptation and Tint conversion to WGSL |
| Compatibility baker | 1.6 or 1.3 for fragment sources containing `discard` | Vulkan 1.3 or 1.1 | SPIRV-Cross emits GLSL 330 for desktop or GLSL ES 300 for Android, iOS and WebGL 2 |

The editor reads the linked GLSL tree from glslang. It optimizes the shader graph,
builds the MLIR SPIR-V dialect and serializes the module directly. The WebGPU
resource pass uses the SPIRV-Tools operand grammar to remap binding IDs while
preserving literals such as GLSL instruction numbers.

Imported `.glsl` resources carry separate PC, mobile and Web variants. Reimport
the project and rebuild its export templates when changing compiler versions.
Check that native Vulkan devices support the [selected target](#select-the-vulkan-target).
Using the Mobile renderer in a browser still selects the Web target.

For RenderingDevice, normal mode can fall back to glslang if MLIR compilation fails. In an MLIR editor,
[strict mode](settings.md#strict-mode) reports an error instead. It takes precedence
over `GODOT_LLVM_SHADER_IR=off`, which selects glslang for comparison in normal mode.
Read [Shader compiler](shaders.md) for the build and the stages from GLSL to SPIR-V.
Read [Shader optimization](shader-optimization.md) for levels, profiles and dumps.

### Select the Vulkan target

The Vulkan driver uses Vulkan 1.3 and SPIR-V 1.6 by default. For older devices, select an earlier
Vulkan version in the project settings. The SPIR-V version defaults to `auto`, the highest version for that Vulkan version.

```ini
[godot_llvm]
shader/vulkan_version="1.1"
shader/spirv_version="auto"
```

| Vulkan | SPIR-V | SPIRV-Tools environment |
|---|---|---|
| `1.3` | `auto` (1.6), `1.3`, `1.4`, `1.5` or `1.6` | `vulkan1.3` |
| `1.2` | `auto` (1.5), `1.3`, `1.4` or `1.5` | `vulkan1.2` |
| `1.1` | `auto` (1.3) or `1.4` | `vulkan1.1` or `vulkan1.1spv1.4` |

`GODOT_LLVM_VULKAN_VERSION` and `GODOT_LLVM_SPIRV_VERSION` replace the project settings for one process.
The settings apply to the Vulkan driver, its shader cache, Vulkan exports and imported `.glsl` resources.
Metal, Direct3D 12 and WebGPU keep their own targets.

The editor bakes Vulkan exports with the value it reads and the exported game reads the same project setting.
Feature tags such as `.android` do not apply. Set an environment variable for both the export and the game, or the game
recompiles the shaders with glslang. Restart the editor after changing a value. The shader cache and imported `.glsl`
resources follow the new target.

At startup the driver requires the selected Vulkan version. SPIR-V 1.4 on a Vulkan 1.1 device also needs `VK_KHR_spirv_1_4`.
An invalid value or combination stops the Vulkan driver with an error.

On Android the check happens before the renderer is chosen. The game compares the device's
`android.hardware.vulkan.version` with `shader/vulkan_version`. A device with an earlier version
uses Compatibility when `rendering/rendering_device/fallback_to_opengl3` is enabled, which is the default.
With the fallback disabled, the export requires that Vulkan version in the manifest,
so Google Play does not offer the game to those devices. The manifest uses the project setting,
not the environment variable. A device that reports the version but fails to create
the device, for example because `VK_KHR_spirv_1_4` is missing, still stops with an error.

Below SPIR-V 1.6, MLIR lowers `discard` to `OpKill` and specialized workgroup sizes to the `WorkgroupSize` built-in,
as glslang does. Stages with integer dot products, `demote` or `terminateInvocation` fall back to glslang in normal
mode and fail in strict mode. Below SPIR-V 1.5, the module declares `SPV_EXT_descriptor_indexing` and `SPV_KHR_8bit_storage`
when it uses them.

On a Vulkan 1.3 device the driver enables `maintenance4`, `shaderDemoteToHelperInvocation`, `shaderIntegerDotProduct`,
`shaderTerminateInvocation` and `shaderZeroInitializeWorkgroupMemory`. Shaders that use integer dot products,
`terminateInvocation` or a null initializer (`= {}`) on `shared` memory need such a device, even with an earlier target.

With SPIR-V 1.6 the driver can choose the subgroup size for each dispatch. In a compute shader, read `gl_SubgroupSize`
instead of assuming the default subgroup size of the device.

### Bake Compatibility shaders

Build the [MLIR editor](shaders.md#build-an-mlir-editor) with `opengl3=yes` and a RenderingDevice driver such as Metal or Vulkan.
Build the target template with OpenGL support from the same checkout. The template needs no MLIR libraries.
Keep the target renderer set to `gl_compatibility`. The exporter respects the preset's platform overrides.
It can run headlessly, including when GDScript AOT is disabled.

The preset option `godot_llvm/compatibility_shaders` defaults to enabled in this editor.
The exporter builds common variants for the five Compatibility shader types
`canvas_item`, `spatial`, `sky`, `particles` and `texture_blit` from standalone
`.gdshader` files selected for export. It also builds programs for these built-in effects.

- Canvas lighting, occlusion and signed distance fields.
- Depth and shadow passes.
- Instancing, skinning and particle transforms.
- Camera feeds, copies and cubemap filtering.
- Glow and post-processing.

The compiler runs the MLIR shader passes and uses SPIRV-Cross to restore the
OpenGL interface. It keeps buffer bindings separate even when the light blocks
have identical layouts. The template sets up transform feedback for particles
and skinning before linking. The device driver still compiles and links the GLSL.

The pack stores all sources in `res://.godot/godot-llvm/gles3/2.bin`. Variants of one
material share compressed Zstandard blocks. The game reads the index at startup and
decompresses one block for each program that it loads.

The exporter bakes lit canvas variants only if an exported scene, resource or script
mentions a `Light2D` class. They need far more space than the unlit variants. If the game
creates its lights in another way, such as from a GDExtension, [record a session](#capture-dynamic-variants).

#### Capture dynamic variants

The combinations of lights, shadows, materials and render passes depend on what
the game draws. To bake only the variants that the game uses, record a representative
run with the patched editor or template. The recording includes generated materials,
embedded shaders and additional specializations.
Use a fresh directory outside the project. It will contain the original GLSL sources.

```sh
profile="$(mktemp -d)"
GODOT_LLVM_GLES3_CAPTURE="$profile" "$editor" --path "$project" \
  --rendering-method gl_compatibility --rendering-driver opengl3
GODOT_LLVM_GLES3_PROFILE="$profile" GODOT_LLVM_SHADER_TRACE=1 \
  "$editor" --headless --path "$project" --export-pack "$preset" "$out/game.pck"
```

Play through the relevant scenes and quit before exporting. The export then bakes the
recorded variants and leaves out the common ones. A variant that you did not record uses
Godot's original GLSL. Multiple sessions can use the same directory. Start a new directory
after you change shaders, because the export also bakes outdated recordings. Capture bypasses Godot's driver program cache. The exporter
checks each pair's source hash and adapts the GLSL header to the target. It bakes lit
canvas shaders for both sizes of Godot's light buffer. For a final
package, set `GODOT_LLVM_GLES3_PROFILE` on the packaging export too.

The runtime requires an exact match for both stages, including defines and profile.
A desktop capture can miss different mobile settings, hardware multiview and
platform-specific materials. Repeat capture on the target where possible.
External textures and native multiview depend on the target's GL extensions.
Variants missing from the pack, unsupported operations and driver failures use Godot's original GLSL, even with strict GDScript export.
Compatibility retains its usual rendering features and has no compute stage.

Use `GODOT_LLVM_SHADER_TRACE=1` during export to see the baked keys and skipped stages.
Run the game with `--verbose` to see which keys loaded or failed on the driver.
An existing driver program cache can satisfy a request before the GLSL lookup.
Set `GODOT_LLVM_SHADER_IR=off` when exporting to omit this cache or when running
to bypass the packed GLSL. Use the same scene and device when comparing both paths.
Disable capture and tracing before measuring frame times.

## Check the game

Use the [Metal test](development.md#test-the-shader-compiler) for the MLIR path.
Use the [Web test](web.md#shader-conversion) for browser rendering and startup fallback.
These tests cover different paths. Neither test establishes support on every platform.

Compare frame times with the same camera, internal 3D resolution, effects and frame limit.
Record the driver, device, renderer and build revision. Separate shader compilation from steady rendering.
A comparison between Mobile and Forward+ includes changes in lighting and effects.
Shader profile counts measure pipeline use on the CPU. Use GPU timestamps to measure GPU work.
