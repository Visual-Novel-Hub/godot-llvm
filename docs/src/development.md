# Tests and documentation

## Choose a check

Run the commands from the repository root with the [host tools](build-from-source.md#2-install-the-host-tools).

| Command | What it checks |
|---|---|
| `cargo fmt --all -- --check` | Rust formatting |
| `cargo test --locked --offline` | LLVM IR, frame behavior and object emission |
| `cargo clippy --locked --offline --all-targets -- -D warnings` | Rust diagnostics |
| `python3 scripts/verify.py` | Debug and release games on Apple Silicon or Linux x86-64, stale packs, Android ELF and WebAssembly objects |
| `python3 scripts/verify_feedback.py` | Two PGO exports, LTO linking and execution on the same hosts |
| `python3 scripts/verify_pathfinding.py` | Recursive BFS and DFS in 2D and 3D scenes, AOT and VM routes, physics and timings |
| `python3 benchmarks/vectors/measure.py benchmarks/vectors/abi12.csv` | Vector statistics from the recorded samples |

The [smoke test](https://github.com/Visual-Novel-Hub/godot-llvm/blob/master/scripts/verify.py) checks conversion boundaries, debug stops, error lines, short-circuit side effects and coroutine resumption.
It also checks that AOT packs contain no script files, verifies a single VM fallback across `await`, and confirms that strict mode rejects that fallback. It tests stale packs, incompatible mode switches and a standard Godot export with AOT disabled.
The release checks cover [typed field access](frames.md#typed-field-access) and verify that the [operator report](optimization.md#find-remaining-variant-operators) records the source line, operand types and execution count only when instrumentation is enabled.
The release game runs one million steps of self and mutual tail recursion. The same examples use a small input for debug and VM comparison. A subclass checks that a recursive call made inside a base implementation still reaches an override.
The [recursion tests](runtime.md#recursion-with-work-after-the-call) also cover integer reductions, Fibonacci, a million argument swaps with shared containers, and 100,000 nested calls that write to an array on return.
The depth-first and breadth-first search tests check the visit order on a cyclic graph. In release builds, both traversals of a million-node binary tree must match iterative references.
Depth-first search also walks a chain a million nodes deep using tail recursion. Breadth-first search compares a queue with one recursive call per level against a typed traversal with one tail call per node.
The [feedback test](https://github.com/Visual-Novel-Hub/godot-llvm/blob/master/scripts/verify_feedback.py) also checks ARM64 disassembly on macOS.

The **Rust** workflow runs formatting, tests and Clippy independently on every push and pull request.

## Run the pathfinding test

Open `benchmarks/pathfinding/project/project.godot` in Godot 4.8 or run `python3 scripts/verify_pathfinding.py` from the repository root to build and check both scenes. Launch `target/pathfinding/relay` beside `relay.pck`. The game starts in 2D. Press **Tab** to switch between 2D and 3D, **1** or **2** to start BFS or DFS, **Space** to pause or resume and **R** to restart. The solid line marks the selected route.

Both scenes use the same map with 62 obstacles. The 2D scene uses point queries against `StaticBody2D` colliders. The 3D scene uses raycasts against `StaticBody3D` colliders. Each free tile has a `Marker2D` or `Marker3D` with links to its neighbors. The searches carry typed references to those nodes through recursive calls. A character body follows each route and stops 0.84 tiles from the second robot.

The driver checks all 125 nodes, their ordered neighbor lists and both paths against an independent traversal of the map. It rejects wall collisions and checks unreachable and coincident goals. It runs the editor first, then uses the same full-bytecode release pack for AOT and the VM. The editor and template both use `optimize=speed`. An unoptimized editor VM can exhaust its native stack on this map.

Set `GODOT_LLVM_TRACE_RECURSION=1` to see the number of frame reuses, saved continuations and peak simultaneous continuations per recursive frame group. The driver checks these counts for all three scenarios in `target/pathfinding/2d-trace.log` and `3d-trace.log` separately from timing. On the main route both searches visit 119 nodes. BFS reuses its frame 118 times. DFS saves 118 continuations and holds at most 97 at once.

### Recorded samples

The [2D samples](https://github.com/Visual-Novel-Hub/godot-llvm/blob/master/benchmarks/pathfinding/abi17-2d-macos-arm64.csv) and [3D samples](https://github.com/Visual-Novel-Hub/godot-llvm/blob/master/benchmarks/pathfinding/abi17-3d-macos-arm64.csv) use the same executable and pack with both physics modules enabled. The earlier 3D runs below used a separate pack.

The [original samples](https://github.com/Visual-Novel-Hub/godot-llvm/blob/master/benchmarks/pathfinding/abi17-macos-arm64.csv) and [samples with node frame reuse](https://github.com/Visual-Novel-Hub/godot-llvm/blob/master/benchmarks/pathfinding/abi17-nodes-macos-arm64.csv) share the same pack hash and ABI `godot-llvm/17-full`. Both runs used Godot 4.8, LLVM 23.1.7, macOS 26.6.2 arm64 on Apple M5 Pro, `optimize=speed`, generic CPU and LTO without PGO.

Each of six paired blocks alternates which mode runs first. After five warmups each search runs nine batches of 40 routes. Divide `batch_us` by `batch`, take each block's median, then take the median across blocks. Compare AOT with the VM in the same run because system load can vary between runs. This measures search and path reconstruction, excluding graph construction, movement and rendering. New runs write `samples-2d.csv` and `samples-3d.csv` in `target/pathfinding/`.

The separate [three-way comparison](https://github.com/Visual-Novel-Hub/godot-llvm/blob/master/benchmarks/pathfinding/abi17-comparison-macos-arm64.csv) uses the same pack, ABI and timing procedure. It runs each of the six possible orders once. The `position` column records the launch order within a block, starting at zero. The `previous` executable saved a continuation on every BFS step. The `current` executable includes frame reuse and the object and collection optimizations. The `vm` run uses the current executable with `GODOT_LLVM_DISABLE=1`.

## Attach editors to a release

Use `v{godot-llvm-version}-{godot-version}` for release tags. Use the package version from `Cargo.toml` and
concatenate Godot's major, minor and patch numbers without dots. Include a zero for an omitted patch.
For example, godot-llvm 0.4.0 with Godot 4.8 stable (4.8.0) gives `v0.4.0-480`.
CI checks tags on push. The manual build checks the tag against the same commit before compiling.

1. Run `python3 scripts/release_tag.py` and create a GitHub release with the printed tag.
2. Open **Actions → Build Godot editors → Run workflow** on `master`.
3. Enter the release tag and run the workflow.

Both runners build the same tagged commit. Each editor exports the sample project's Linux pack and generates native objects.
After both checks pass, the workflow uploads these archives to the existing release. A rerun replaces files with the same names.

| Archive | Contents |
|---|---|
| `godot-llvm-windows-x86_64.zip` | Windows x64 editor, console wrapper and `LLVM-C.dll`. Keep the files together. Direct3D 12 is disabled. |
| `godot-llvm-macos-arm64.zip` | Apple Silicon editor for macOS 26 or later with LLVM inside `Godot.app`. The app uses an ad hoc signature and Metal. Vulkan is disabled. |

## Build the book

Use [mdBook](https://github.com/rust-lang/mdBook) and [mdbook-mermaid](https://github.com/badboy/mdbook-mermaid).
Run Cargo installation outside this repository so Cargo can use the registry.
The repository's Cargo configuration selects vendored dependencies for the compiler.

```sh
(cd "$HOME" && cargo install --locked mdbook --version 0.5.4)
(cd "$HOME" && cargo install --locked mdbook-mermaid --version 0.17.1)
mdbook-mermaid install docs
mdbook build docs
mdbook serve docs --open
```

Edit `docs/src/` and add chapters to `docs/src/SUMMARY.md`.
The Mermaid installer writes local JavaScript assets. Git ignores these assets and `docs/book/`.
The published book serves its diagrams from the same site.

The [documentation workflow](https://github.com/Visual-Novel-Hub/godot-llvm/blob/master/.github/workflows/pages.yml) builds changes to the book on pull requests.
A push to `master` that changes the book or workflow deploys the HTML to [GitHub Pages](https://visual-novel-hub.github.io/godot-llvm/).
You can also run **Actions → Documentation → Run workflow** on `master`.
