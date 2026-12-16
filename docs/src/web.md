# Web

The desktop editor emits WebAssembly objects. Emscripten links them into a Web template.
The editor then exports HTML, JavaScript, WebAssembly and game data.

[Godot 4.8 Web](https://docs.godotengine.org/en/4.8/tutorials/export/exporting_for_web.html#webgl-version)
uses the Compatibility renderer and WebGL 2.0. The browser compiles GLSL ES source.
The experimental editor SPIR-V compiler does not run in the Web template.
The GDScript compiler can still emit WebAssembly in strict mode for either threading mode.

## 1. Choose a threading mode

Use the [desktop editor and shell variables](project.md).
Check that LLVM includes `WebAssembly`. Activate [Emscripten](https://emscripten.org/docs/getting_started/downloads.html) in the shell that builds the template.
The project used Emscripten 6.0.13 for its Web tests.

```sh
source /path/to/emsdk/emsdk_env.sh
emcc --version
```

| Test preset | `variant/thread_support` | SCons | Export subfolder | Template suffix |
|---|---|---|---|---|
| `Web` | Off | `threads=no` | `nothreads` | `.nothreads.zip` |
| `Web Threads` | On | `threads=yes` | `threads` | `.zip` |

## 2. Build the template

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

## 3. Export and serve

Set `custom_template/release` in the selected preset to the absolute ZIP path from the previous command.
Save the preset. Keep the scripts and compiler settings unchanged.

```sh
"$editor" --headless --path "$project" --export-release "$preset" "$web/index.html"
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
