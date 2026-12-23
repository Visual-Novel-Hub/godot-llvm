# Web

> The [installed templates](#use-the-installed-templates) export a Web game without Emscripten and run GDScript on the VM.
> The other sections of this page compile GDScript to WebAssembly.

The GDScript compiler uses LLVM to emit WebAssembly objects. Emscripten links them into a Web template.
The editor then exports HTML, JavaScript, WebAssembly and game data.

## Export with WebGPU

The godot-llvm Web template enables WebGPU by default. It runs Godot's RenderingDevice
on the game canvas. Forward+ and Mobile keep their renderer. A Compatibility project
uses Mobile on WebGPU. An explicit Mobile Web override takes precedence over Forward+.

The current Mobile pipelines need at least nine storage buffers per shader stage.
Forward+ needs at least five storage textures per shader stage. If these limits are
too low or the browser cannot acquire a WebGPU device before startup, the default
template starts Compatibility on WebGL 2. A lost device or a shader failure after startup
does not trigger this switch.

For a WebGL 2 game, use a Compatibility preset and a template with `webgpu=no opengl3=yes`.
A source-built MLIR editor with OpenGL support can [bake Compatibility shaders](gpu.md#bake-compatibility-shaders)
as GLSL ES 300. The WebGPU path uses WGSL.

Use a game with an existing Web preset. The export script imports it, emits GDScript
objects, links the template and runs the final export. It reads the threading and
extension flags from the preset. It passes the matching template to the editor in
`GODOT_LLVM_WEB_TEMPLATE` for one process. The script preserves the project files and custom template paths.
Test custom shaders against the limits of the selected driver.

### Use the installed templates

With the [release templates](install.md#export-a-game-with-the-downloads-only) installed, export the Web preset from the editor.
You need no Emscripten. The game uses WebGPU, switches to WebGL 2 if WebGPU is unavailable and runs GDScript on the VM.

| Project renderer | WebGPU renderer | Shaders in an export from the editor window |
|---|---|---|
| Forward+ | Forward+ | WGSL is baked into the pack |
| Mobile | Mobile | WGSL is baked into the pack |
| Compatibility | Mobile | The browser converts them at startup |

A headless export also leaves the conversion to the browser. The game works in both cases, but baked shaders reduce the work at startup.
To bake WGSL for a Compatibility project, export with the Mobile renderer in a graphics session. The project does not change.

```sh
"$editor" --path "$project" --rendering-method mobile --export-release Web "$out/index.html"
```

Serve the game over HTTPS or localhost. Continue below to compile GDScript to WebAssembly.

### Use a release editor

For native GDScript, link a Web template. The exporter cannot load a [script library](architecture.md#game-libraries) on Web,
so Emscripten links the compiled scripts into the engine. Each game needs its own template and a new link after script changes.

You need the godot-llvm sources. A release editor does not include them.
Clone the [same tag](install.md#optional-link-a-template-for-your-game) as the editor and run the commands from that checkout.
You do not need to build LLVM or the editor.
Install Emscripten 4.0.10 or later. This example uses a shell on macOS.
On Windows, run Python from the Emscripten environment. Use the console executable as the editor.

```sh
source /path/to/emsdk/emsdk_env.sh
python3 scripts/export_web.py "$editor" "$project" target/web-game --runtime
python3 -m http.server 8000 --bind 127.0.0.1 --directory target/web-game
```

Open `http://127.0.0.1:8000/` for a single-threaded game.
For threads, use a server with [isolation headers](#3-export-and-serve).
The browser converts shaders at startup and when it needs new variants.
See [GPU support](gpu.md#renderer-features) before you change renderers.

### Remove the GDScript VM

By default the linked template keeps the VM for functions without a native body.
To remove it, turn on [strict mode](settings.md#strict-mode) in `project.godot` and run `export_web.py` again.
The script links a strict template because it reads the mode from the exported manifest.

The [installed templates](#use-the-installed-templates) run GDScript on the VM, so a strict Web export with them stops with
`Strict mode requires native scripts`. Link a template or turn off strict mode.

### Enable WebAssembly SIMD for scripts

`+simd128` lets LLVM use 128-bit vector instructions in compiled GDScript. It can help vector math and loops over packed arrays.
It is off by default and does not affect scripts on the VM. Godot's `wasm_simd` option controls the engine code and is on by default.

> Use an editor built with LLVM 23.1.8 or later. With `+simd128`, LLVM 23.1.7 can put the parts of a wide comparison mask
> [in the wrong order](https://github.com/llvm/llvm-project/pull/226824). The 0.15.0 release editors contain LLVM 23.1.7.

Set the variable for the whole script. It applies to the export and the template.

```sh
GODOT_LLVM_FEATURES=+simd128 python3 scripts/export_web.py "$editor" "$project" target/web-game --runtime
```

If you set `godot_llvm/wasm32/features` in the preset instead, also pass `--scons godot_llvm_features=+simd128` as the last option.
Otherwise the template build stops with `CPU/features differ from the template configuration`.

### Bake shaders in the editor

The [release editors](install.md) include the WGSL baker. For a source build, use `webgpu=yes` and an active
RenderingDevice backend. This builds `wgsl_convert_cli` next to the editor
using Bash and a C++20 compiler. To use the shader compiler, install
[MLIR and its other dependencies](shaders.md#build-an-mlir-editor).
This example targets Apple Silicon.

```sh
python3 scripts/build.py platform=macos arch=arm64 \
  target=editor vulkan=no metal=yes webgpu=yes
engine=$(python3 scripts/build.py --prepare | tail -1)
editor="$engine/bin/godot.macos.editor.arm64"
source /path/to/emsdk/emsdk_env.sh
python3 scripts/export_web.py "$editor" tests/webgpu target/web-demo
python3 -m http.server 8000 --bind 127.0.0.1 --directory target/web-demo
```

Open `http://127.0.0.1:8000/`. The demo draws a red cube and a green overlay.
Replace `tests/webgpu` with the game directory and use `--preset "Web Threads"`
for a differently named preset. Use `--generated` if you changed the generated
directory. Use a secure context (HTTPS or localhost). Threaded games also need the
[isolation headers below](#3-export-and-serve).

### Choose the WebGPU renderer for one export

Pass `--webgpu-method mobile` to try Mobile on a Forward+ project. Pass
`--webgpu-method forward_plus` to try Forward+ on a Compatibility or Mobile
project. Place the option before `--scons`. Omitting it keeps the selection
described above. Rebuild the editor with the current patches before using this option.

```sh
python3 scripts/export_web.py "$editor" path/to/game target/web-mobile --webgpu-method mobile
```

The option selects the renderer for both shader baking and browser startup.
With `--runtime`, only browser startup needs the selection. The project settings,
canvas resolution and WebGL 2 fallback stay unchanged. Mobile can reduce GPU work
with a smaller color buffer and fewer render passes. Check the result in scenes
that rely on Forward+ effects such as SSAO or volumetric fog. Mobile omits these effects.

### Shader conversion

The baker targets SPIR-V 1.3 and Vulkan 1.1. The optional [shader compiler](shaders.md) uses MLIR. It
optimizes the linked shader before emission. Both the native baker and the Web template
adapt descriptors, builtins and synchronization for WebGPU, then use Tint to write WGSL.

The PCK includes the baked shader cache and its compiler key. Test custom shaders on
the target adapter. Tint can reject native features such as 16-bit integers and image
atomics. Pair shared-memory fences with a uniform workgroup barrier when required.

For machines without a graphics session, use `--runtime`. This also works with
an editor built without the baker. Headless export and presets with
`shader_baker/enabled=false` leave conversion to the browser. The Web template uses
glslang and Tint for uncached stages. MLIR runs only on the host.

To test both paths in Chrome with Node 22 or later, run
`node scripts/verify_webgpu.mjs target/web-demo`. The test serves the sample, checks baked shaders and reads the final pixels.
It repeats the test with WebGPU hidden, a rejected device request and reduced device limits.
Set `CHROME` to the browser executable if needed. Pass the expected WebGPU
renderer after the directory (default `mobile`). Append `--runtime` for a
headless export. To check a renderer override on the same fixture, run

```sh
python3 scripts/export_web.py "$editor" tests/webgpu target/web-forward --webgpu-method forward_plus --runtime
node scripts/verify_webgpu.mjs target/web-forward forward_plus --runtime
```

### Frame pacing and large viewports

The WebGPU driver starts with a limit of five presented frames awaiting GPU
completion. Every quarter second it uses the recent completion rate to budget roughly 32 ms of work.
The queue has 5 to 24 slots.
This lets fast scenes keep rendering when the browser delivers notifications
in batches.

When the queue fills, the Web main loop yields to the browser
before starting another frame. Resource uploads do not consume frame slots.
The budget is not a guarantee of display latency.

For a single-threaded sample, add `--pacing` to the test command.
The test delays completion notifications. It checks that drawing stops within the queue limit and resumes when notifications arrive.

WebGPU automatically adjusts post-processing for viewports with at least
six million internal 3D pixels, including native 3840 × 2160. It uses linear
glow upscaling. For the default half-size Medium SSAO with two blur passes,
it uses Low SSAO with one blur pass. This can soften contact shadows and
change the appearance of glow.

The profile keeps the 3D resolution and the
set of enabled effects. The driver checks each viewport when it configures the buffers.
A small mirror or a smaller 3D scene on a 4K canvas keeps its original settings.

To keep the project's original filtering and SSAO settings at all resolutions,
set `rendering/driver/webgpu/automatic_quality` to `false` before exporting.
Frame pacing remains active. WebGL 2 uses the Compatibility renderer and
does not apply these WebGPU settings.

## Manual export

### 1. Choose a threading mode

Use the [desktop editor and shell variables](project.md).
Check that LLVM includes `WebAssembly`. Activate [Emscripten](https://emscripten.org/docs/getting_started/downloads.html) in the shell that builds the template.

WebGPU requires the Emscripten `emdawnwebgpu` port. The first build can download it.
The project used Emscripten 6.0.13 for its Web tests. Use `webgpu=no` on the manual
template build to keep a WebGL-only export.

```sh
source /path/to/emsdk/emsdk_env.sh
emcc --version
```

| Test preset | `variant/thread_support` | SCons | Export subfolder | Template suffix |
|---|---|---|---|---|
| `Web` | Off | `threads=no` | `nothreads` | `.nothreads.zip` |
| `Web Threads` | On | `threads=yes` | `threads` | `.zip` |

### 2. Build the template

Choose one command group.

```sh
# Single-threaded
preset=Web
mode=nothreads
threads=no
suffix=.nothreads
```

```sh
# Threaded
preset="Web Threads"
mode=threads
threads=yes
suffix=""
```

Use the same values through the final export.

```sh
web="$out/web/$mode"
mkdir -p "$web"
"$editor" --headless --path "$project" --export-pack "$preset" "$out/$mode.pck"
python3 scripts/build.py platform=web arch=wasm32 target=template_release \
  threads="$threads" godot_llvm_generated="$gen/web/wasm32/$mode/release"
template="$engine/bin/godot.web.template_release.wasm32$suffix.zip"
echo "$template"
```

The manifest uses `wasm32-unknown-emscripten`. The exporter adds `-atomics` for a single thread or `+atomics,+bulk-memory` for multiple threads.
Set only your additional features in `godot_llvm_features`.

### 3. Export and serve

Keep the scripts and compiler settings unchanged. For precompiled shaders,
run the final export with a graphics session and the WebGPU-enabled editor.

```sh
GODOT_LLVM_WEB_TEMPLATE="$template" "$editor" --path "$project" --export-release "$preset" "$web/index.html"
```

For a single thread, serve the entire output directory over HTTP.

```sh
python3 -m http.server 8000 --bind 127.0.0.1 --directory "$web"
```

Open `http://127.0.0.1:8000/`. Check the browser console for `GODOT_LLVM_PASS 343 11 4` in the sample.
Keep the Web display driver active. The `--headless` option applies to the host editor.

For threads, use a server that provides cross-origin isolation on localhost or HTTPS.
Configure these response headers.

```text
Cross-Origin-Opener-Policy: same-origin
Cross-Origin-Embedder-Policy: require-corp
```

Check that `window.crossOriginIsolated` returns `true` in the browser console.
Check that the server delivers the `.wasm` file with the `application/wasm` MIME type.
The simple Python server above omits the isolation headers.

For debug exports, change the [profile settings](settings.md#profiles) and use the `template_debug` ZIP for the same threading mode.

## Source revisions

The build checks a source overlay in `vendor/godot-webgpu-aea82c7.tar.gz`.
It contains the new driver files, the native converter sources and vendored
dependencies from the [Godot WebGPU port](https://github.com/Ayia-Anna/godot/compare/1c4f1d9768e72354a9f2608d2cf708d095692914...aea82c7524a4e33c66395586802075954a837e38).

The build also checks `vendor/tint-5dab2ad.tar.gz`, a source subset of
[Dawn](https://dawn.googlesource.com/dawn/+/5dab2ad9bf63d48328f73f8c11b4d740ee57199e).
`scripts/vendor_tint.py` packages the SPIR-V reader and WGSL writer from a configured
Dawn Ninja build. The archive includes the upstream license and authors.

Patch 0033 connects Tint to the host converter and browser runtime.
Patches 0017–0019 integrate the renderer, baker and Web platform into Godot 4.8.
Patches 0020–0024 cover audio shutdown, skeleton buffers, frame pacing, large viewports and renderer selection. See `thirdparty/README.md` and the adjacent
license files in the prepared engine for the dependency versions and terms.
