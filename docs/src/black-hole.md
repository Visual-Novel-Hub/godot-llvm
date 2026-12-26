# Fly around a black hole

Fly a ship on a real orbit around a spinning black hole. Run the same game in two builds and compare them in your browser.

<link rel="stylesheet" href="play/play.css">
<div class="orbit-player">
<div class="bar">
<button type="button" data-build="webgpu" aria-pressed="false">Play on WebGPU</button>
<button type="button" data-build="webgl" aria-pressed="false">Play on WebGL 2</button>
<label>Quality <select name="quality"><option>low</option><option selected>medium</option><option>high</option><option>ultra</option><option>extreme</option></select></label>
<label>Bodies <select name="bodies"><option value="1500">1,500</option><option value="5000">5,000</option><option value="10000" selected>10,000</option></select></label>
<button type="button" data-compare>Compare both</button>
</div>
<div class="screen"><img src="play/poster.jpg" alt="A ring ship in front of a black hole with a bright, bent accretion disk"></div>
<p role="status">Choose a build. Each one downloads about 10 to 13 MB with compression.</p>
<table hidden>
<thead><tr><th>Build</th><th>Driver</th><th>FPS</th><th>Median frame, ms</th><th>GDScript, ms</th><th>3D size</th></tr></thead>
<tbody></tbody>
</table>
</div>
<script src="play/play.js" defer></script>

| Build | Engine | Graphics | GDScript |
|---|---|---|---|
| WebGPU | godot-llvm 0.15.2 | WebGPU, Mobile renderer | Compiled to WebAssembly |
| WebGL 2 | Official Godot 4.8 | WebGL 2, Compatibility renderer | Godot's virtual machine (VM) |

Drag to look around and scroll to zoom. The large number in the corner shows the current FPS.

| Key | Action |
|---|---|
| W, S | Speed up or slow down along the orbit |
| E, Q | Push up or down |
| T | Change the quality |
| B | Switch between the softened Doppler effect of the film and the physical one |
| H | Hide everything except the FPS counter |
| R | Return to the first orbit |

Rocks bounce off the ship and push it. If the ship hits the planet, it returns to the first orbit.

Browsers limit the frame rate to the display. If both builds reach that limit, choose a higher quality.
Without WebGPU, the first build also starts on WebGL 2. The driver column shows what ran.

## What the game calculates

**On the GPU**, the [shader](https://github.com/Visual-Novel-Hub/godot-llvm/blob/master/benchmarks/black_hole/project/hole.gdshader) follows a ray of light for every pixel.
It solves the equations of motion in the Kerr metric with the fourth-order Runge–Kutta method (RK4), in up to 150 steps at high quality.
The bent disk, the thin photon ring and the stretched stars all come from this calculation.
The disk color includes the Doppler effect and gravitational redshift.
**Extreme** quality gives the gas a volume. Each step of a ray takes six samples of 3D noise with emission and absorption.
It also moves 300,000 grains of dust in a [particle shader](https://github.com/Visual-Novel-Hub/godot-llvm/blob/master/benchmarks/black_hole/project/dust.gdshader). WebGPU runs it as a compute shader and WebGL 2 uses transform feedback.

**On the CPU**, [GDScript](https://github.com/Visual-Novel-Hub/godot-llvm/blob/master/benchmarks/black_hole/project/geodesics.gd) moves the ship, a planet and every rock on its own free-fall path in the same metric.
The game also tests the rocks near the ship for a collision with its ring or core and keeps the total momentum. Rocks do not collide with each other.
**Compare both** and the recorded runs turn collisions off, so every run draws the same frames.
The clock in the corner compares time on the ship with time far from the hole.

## Results on an Apple M5 Pro

**Bodies** is the number of rocks, as in the selector above the game. GDScript moves every one of them in each frame.
**Quality** sets the work of the graphics card.
Each value is the median of three runs. Every run draws the same 300 frames without a display limit.
The godot-llvm builds include the shader changes of release 0.15.2.

### Frames per second

| Bodies | Quality | Platform | Official Godot 4.8 | godot-llvm |
|---:|---|---|---:|---:|
| 10,000 | low | macOS, 1147 × 720 | 56.3 | **206.0** |
| 10,000 | low | Chrome, 1280 × 720 | 27.5 | **156.7** |
| 1,500 | high | macOS, 2295 × 1440 | 56.6 | 56.4 |
| 1,500 | high | Chrome, 1920 × 1080 | 86.8 | 84.7 |
| 1,500 | extreme | macOS, 1721 × 1080 | 32.2 | 32.0 |
| 1,500 | extreme | Chrome, 1920 × 1080 | 27.1 | 25.5 |

On macOS both engines use Metal. In Chrome, official Godot uses WebGL 2 and godot-llvm uses WebGPU.

- **With 10,000 bodies at low quality, GDScript limits official Godot.** Compiled GDScript removes that limit, so godot-llvm is 3.7 times as fast on macOS and 5.7 times as fast in Chrome.
- **With 1,500 bodies at high or extreme quality, the graphics card limits both engines.** They run the same shaders, so the frame rates are close. In Chrome, WebGL 2 was 3% faster at high quality and 6% faster at extreme quality. Its slowest frames were shorter.
- **WebGPU alone did not raise the frame rate.** With 10,000 bodies and GDScript on the VM, the WebGPU build reached 27.3 FPS, about the same as WebGL 2.

### Time in GDScript for one frame

| Bodies | Platform | Official Godot 4.8 | godot-llvm |
|---:|---|---:|---:|
| 10,000 | macOS | 17.4 ms | **4.6 ms** |
| 10,000 | Chrome | 35.4 ms | **5.7 ms** |
| 1,500 | macOS | 2.7 ms | **0.7 ms** |
| 1,500 | Chrome | 5.9 ms | **0.9 ms** |

For 60 FPS, a frame has 16.7 ms for everything.

## Results on Android

A Xiaomi 14T with a Mali-G615 GPU ran the game on Vulkan at low quality, without Android frame pacing. Each value is the median of three runs.

| Bodies | 3D size | Measurement | Official Godot 4.8 | godot-llvm |
|---:|---|---|---:|---:|
| 10,000 | 800 × 360 | Frames per second | 14.4 | **40.5** |
| 10,000 | 800 × 360 | Time in GDScript | 65.0 ms | **21.3 ms** |
| 1,500 | 1600 × 720 | Frames per second | 16.7 | 17.2 |
| 1,500 | 1600 × 720 | Time in GDScript | 11.7 ms | **6.9 ms** |

With 10,000 bodies, compiled GDScript raised the frame rate 2.8 times. With 1,500 bodies in a larger image, the GPU limits both engines.
There, release 0.15.1 reached only 15.3 FPS, because its shader took 10% more GPU time than in official Godot. Release 0.15.2 removes that loss.

The [samples and commands](https://github.com/Visual-Novel-Hub/godot-llvm/blob/master/benchmarks/black_hole/README.md) include the settings of each run.
To publish your own game this way, follow the [Web guide](web.md#use-a-release-editor).
