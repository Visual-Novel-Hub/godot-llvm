# Flight around a Kerr black hole

The [project](project) combines a heavy fragment shader with heavy GDScript.
The [shader](project/hole.gdshader) integrates a light ray for each pixel with RK4 in Kerr–Schild coordinates.
The [script](project/geodesics.gd) integrates the ship, a planet and the rocks in the same metric with double precision.
You can [play it in the guide](https://visual-novel-hub.github.io/godot-llvm/black-hole.html).

## Results on Apple M5 Pro

The [December 26, 2026 samples](results.csv) used macOS 26.6.2 ARM64, Google Chrome 159.0.8154.113, ABI 17 and release templates without LTO or PGO.
`stock` and `webgl` are official Godot 4.8 builds. `llvm_0.15.1` uses the godot-llvm 0.15.1 release editor.
`llvm` and both WebGPU builds use an editor built after two changes to the [shader passes](../../docs/src/shader-optimization.md): loops with a `break` skip `--ssa-rewrite`, and cheap arithmetic stays inside loops. All of them use the 0.15.1 templates.
The materials belong to the scene, so the export compiles their shaders with MLIR.
`webgpu_vm` uses its installed Web template, so GDScript runs on the VM. `webgpu` links the compiled scripts with `scripts/export_web.py` and Emscripten 6.0.13.

Each run draws the same 300 frames of a fixed flight after 90 warm-up frames, without a display limit. Each value is the median of three runs. The order of the builds alternates.

| Bodies, quality | Build | 3D size | FPS | p99 frame | Scripts | GPU |
|---|---|---|---:|---:|---:|---:|
| 1,500, high | macOS `stock` | 2295 × 1440 | 56.58 | 19.18 ms | 2.66 ms | 17.97 ms |
| 1,500, high | macOS `llvm_0.15.1` | 2295 × 1440 | 54.12 | 20.20 ms | 0.69 ms | 18.73 ms |
| 1,500, high | macOS `llvm` | 2295 × 1440 | 56.41 | 19.25 ms | 0.68 ms | 17.97 ms |
| 1,500, high | Chrome `webgl` | 1920 × 1080 | 86.79 | 22.20 ms | 5.90 ms |  |
| 1,500, high | Chrome `webgpu_vm` | 1920 × 1080 | 84.80 | 40.30 ms | 5.60 ms |  |
| 1,500, high | Chrome `webgpu` | 1920 × 1080 | 84.66 | 36.70 ms | 0.90 ms |  |
| 1,500, extreme | macOS `stock` | 1721 × 1080 | 32.17 | 37.38 ms | 2.66 ms | 30.36 ms |
| 1,500, extreme | macOS `llvm_0.15.1` | 1721 × 1080 | 31.45 | 37.84 ms | 0.67 ms | 31.20 ms |
| 1,500, extreme | macOS `llvm` | 1721 × 1080 | 32.03 | 36.83 ms | 0.68 ms | 30.51 ms |
| 1,500, extreme | Chrome `webgl` | 1920 × 1080 | 27.10 | 67.30 ms | 5.90 ms |  |
| 1,500, extreme | Chrome `webgpu_vm` | 1920 × 1080 | 25.57 | 114.60 ms | 5.70 ms |  |
| 1,500, extreme | Chrome `webgpu` | 1920 × 1080 | 25.54 | 93.40 ms | 0.90 ms |  |
| 10,000, low | macOS `stock` | 1147 × 720 | 56.34 | 18.26 ms | 17.45 ms | 6.10 ms |
| 10,000, low | macOS `llvm` | 1147 × 720 | 206.04 | 6.25 ms | 4.62 ms | 2.95 ms |
| 10,000, low | Chrome `webgl` | 1280 × 720 | 27.52 | 37.80 ms | 35.40 ms |  |
| 10,000, low | Chrome `webgpu_vm` | 1280 × 720 | 27.34 | 38.60 ms | 35.70 ms |  |
| 10,000, low | Chrome `webgpu` | 1280 × 720 | 156.69 | 7.80 ms | 5.70 ms |  |

Bodies is the number of rocks that GDScript moves. Extreme quality adds volumetric gas and 300,000 dust grains on the GPU.

- With 1,500 bodies at high and extreme quality, the graphics card limits every build. Release 0.15.1 needs 4% and 3% more GPU time than `stock` on macOS. The changed passes bring `llvm` within 1% of `stock`.
- The WebGPU builds submit frames in bursts when the GPU is the limit. This raises p99 and makes the median frame time misleading. Compare the FPS, which covers the whole run.
- With 10,000 bodies, the difference comes from compiled GDScript. WebGPU with scripts on the VM is about as fast as WebGL 2.
- The three `llvm` runs on macOS with 10,000 bodies reached 206.7, 150.6, 206.0 FPS.
- On macOS, the GPU time drops with the frame time because the GPU clock depends on the load. Browsers report no GPU time.

## Results on Android

The Android rows of the [same file](results.csv) come from a Xiaomi 14T (2406APNFAG) with a Mali-G615 MC6, Android 16 and the Vulkan Mobile renderer. Each value is the median of three runs. `glslang` is the `llvm` build exported with `GODOT_LLVM_SHADER_IR=off`.

| Bodies, quality | Build | 3D size | FPS | p99 frame | Scripts | GPU |
|---|---|---|---:|---:|---:|---:|
| 1,500, low | `stock` | 1600 × 720 | 16.73 | 64.17 ms | 11.69 ms | 57.49 ms |
| 1,500, low | `glslang` | 1600 × 720 | 16.71 | 64.14 ms | 6.99 ms | 57.62 ms |
| 1,500, low | `llvm_0.15.1` | 1600 × 720 | 15.31 | 69.81 ms | 6.90 ms | 63.06 ms |
| 1,500, low | `llvm` | 1600 × 720 | 17.17 | 62.47 ms | 6.89 ms | 56.65 ms |
| 10,000, low | `stock` | 800 × 360 | 14.39 | 77.36 ms | 65.05 ms | 23.43 ms |
| 10,000, low | `llvm` | 800 × 360 | 40.47 | 29.88 ms | 21.28 ms | 22.58 ms |

- With 1,500 bodies, release 0.15.1 needs 10% more GPU time than `stock`. The changed passes bring `llvm` 1.5% below `stock`.
- With 10,000 bodies, compiled GDScript takes 3.1 times less time than the VM.
- The benchmark preset turns off Android frame pacing. Godot turns it on by default, and it holds frames to the display refresh even without V-Sync. With pacing, `llvm` stayed at 30.1 FPS with 10,000 bodies.

## Reproduce

Export the project with each editor. Use the `macOS`, `Web` and `Android Benchmark` presets. See the [Web guide](../../docs/src/web.md#use-a-release-editor) for the linked template.

```sh
godot --headless --path benchmarks/black_hole/project --script check_physics.gd
python3 benchmarks/black_hole/measure.py out.csv macos stock=stock/orbit.app llvm=llvm/orbit.app -- --quality=high --height=1440
python3 benchmarks/black_hole/measure.py out.csv macos stock=stock/orbit.app llvm=llvm/orbit.app -- --quality=low --height=720 --bodies=10000
python3 benchmarks/black_hole/measure.py out.csv macos stock=stock/orbit.app llvm=llvm/orbit.app -- --quality=extreme --height=1080
node benchmarks/black_hole/measure_web.mjs webgl=stock/web webgpu=llvm/web --rounds=3 --size=1920x1080 "--query=quality=high&height=1080" > web.jsonl
python3 benchmarks/black_hole/measure.py out.csv web < web.jsonl
ADB=/path/to/adb python3 benchmarks/black_hole/measure.py out.csv android stock=stock/bench.apk llvm=llvm/bench.apk --pause 20
```

The first command checks the integrator against a closed orbit, the conserved Hamiltonian and the known innermost stable orbit. It also checks that collisions of rocks with the ship keep the momentum.
The benchmark turns collisions off, so its frames match the samples recorded before the game had them.
The Android preset fixes its settings to low quality at 720p with 1,500 bodies. For 10,000 bodies, change its extra arguments to `-- --bench --height=360 --quality=low --bodies=10000`.

## Update the playable builds

The guide serves `docs/src/play/webgl` and `docs/src/play/webgpu`. After a change to the project, export both again and replace the files.
The linked WebAssembly file contains source paths of the build machine. Replace them before publishing.
