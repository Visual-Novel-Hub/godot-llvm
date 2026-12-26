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
<thead><tr><th>Build</th><th>Driver</th><th>FPS</th><th>Median frame, ms</th><th>Scripts, ms</th><th>3D size</th></tr></thead>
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

**GPU** uses high quality and 1,500 rocks. **Extreme** adds the volumetric gas and the dust. **Scripts** uses low quality and 10,000 rocks.
The table shows the median of three runs. Every run draws the same 300 frames without a display limit.
The godot-llvm builds include shader changes made after release 0.15.1. Release 0.15.2 contains them.

| Load | Platform | Official Godot 4.8 | godot-llvm |
|---|---|---:|---:|
| GPU | macOS, Metal, 2295 × 1440 | 56.6 FPS | 56.4 FPS |
| GPU | Chrome, 1920 × 1080 | 86.8 FPS on WebGL 2 | 84.7 FPS on WebGPU |
| Extreme | macOS, Metal, 1721 × 1080 | 32.2 FPS | 32.0 FPS |
| Extreme | Chrome, 1920 × 1080 | 27.1 FPS on WebGL 2 | 25.5 FPS on WebGPU |
| Scripts | macOS, Metal, 1147 × 720 | 56.3 FPS, scripts 17.4 ms | **206.0 FPS**, scripts 4.6 ms |
| Scripts | Chrome, 1280 × 720 | 27.5 FPS on WebGL 2, scripts 35.4 ms | **156.7 FPS** on WebGPU, scripts 5.7 ms |

- **The GPU sets the pace in the first two loads.** Both engines run the same shaders, so the frame rates are close, even at extreme quality. In Chrome, WebGL 2 was 3% faster in the GPU load and 6% faster in the extreme load. Its slowest frames were shorter.
- **Scripts set the pace in the last load.** Compiled GDScript ran 3.8 times as fast as the VM on macOS and 6.2 times as fast in Chrome.
- **WebGPU alone did not raise the frame rate here.** With scripts on the VM, the WebGPU build reached 27.3 FPS in the script load, about the same as WebGL 2. The gain comes from the compiled scripts.

## Results on Android

A Xiaomi 14T with a Mali-G615 GPU ran the game on Vulkan at low quality, without Android frame pacing. **GPU** has 1,500 rocks and **Scripts** has 10,000. The table shows the median of three runs.

| Load | 3D size | Official Godot 4.8 | godot-llvm |
|---|---|---:|---:|
| GPU | 1600 × 720 | 16.7 FPS, GPU 57.5 ms | 17.2 FPS, GPU 56.7 ms |
| Scripts | 800 × 360 | 14.4 FPS, scripts 65.0 ms | **40.5 FPS**, scripts 21.3 ms |

Compiled scripts raised the frame rate 2.8 times in the script load. In the GPU load the engines are close. Release 0.15.1 reached 15.3 FPS there, because its shader took 10% more GPU time on this phone. The shader passes of release 0.15.2 remove that loss.

The [samples and commands](https://github.com/Visual-Novel-Hub/godot-llvm/blob/master/benchmarks/black_hole/README.md) include the settings of each run.
To publish your own game this way, follow the [Web guide](web.md#use-a-release-editor).
