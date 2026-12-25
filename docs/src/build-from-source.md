# Build from source

Build the editor yourself for Linux, compiler development, custom modules or a different renderer.
For a packaged desktop editor, [install from a release](install.md).

See [GPU support](gpu.md) for target drivers and editor options.
Use `webgpu=yes` on a desktop editor for the [WGSL baker](web.md#bake-shaders-in-the-editor).

The editor contains two compilers.

- The [GDScript compiler](gdscript.md) uses LLVM. Every build includes it.
- The experimental [shader compiler](shaders.md) uses MLIR. Editors with RenderingDevice include it by default.

Set `GODOT_LLVM_SHADER_IR=off` before building to omit the shader compiler and its dependencies.

## 1. Get the sources

Start with a checkout outside your game. The build keeps its patched copy of Godot under `target/`.

```sh
git clone https://github.com/Visual-Novel-Hub/godot-llvm.git
cd godot-llvm
```

Run the commands in this guide from the repository root. The shell examples use Bash or Zsh unless a section specifies PowerShell.

## 2. Install the host tools

For Windows, go directly to [Windows x86-64 with MSVC](#windows-x86-64-with-msvc).
For macOS and Linux, install the tools in the table.

| Tool | What the build needs |
|---|---|
| Rust and Cargo | A stable toolchain with Rust 2024 support |
| Python | Python 3.14 or later with `venv`, `pip` and `compression.zstd`. Python 3.12 and 3.13 require `zstandard` in the build environment. |
| `patch` | A command that accepts `-p1` |
| LLVM | For the GDScript compiler, 23.1.x with `llvm-config`, headers, the shared library and backends for your targets |
| MLIR and SPIRV-Tools | For the shader compiler, install the LLVM 23.1 MLIR headers and shared library, `spirv-opt` and `spirv-val`. On Windows, run `python scripts/build_mlir.py` with CMake and Ninja instead. Keep Godot’s bundled glslang enabled. |
| LLD | Optional `lld` next to `llvm-config` or in `PATH`. The exporter links [game libraries](architecture.md#game-libraries) with it. |
| Clang | `clang++` version 23 for the frame operations |
| Godot build tools | [macOS with Xcode](https://docs.godotengine.org/en/stable/engine_details/development/compiling/compiling_for_macos.html) or [Linux with development libraries](https://docs.godotengine.org/en/stable/engine_details/development/compiling/compiling_for_linuxbsd.html) |

On Apple Silicon with Homebrew and [rustup](https://rustup.rs/), use these commands.

```sh
brew install python llvm@23 lld@23 spirv-tools
rustup toolchain install stable
export LLVM_SYS_231_PREFIX="$(brew --prefix llvm@23)"
```

The tested Homebrew library for LLVM 23.1.7 requires macOS 26 or later.
On older systems, use a compatible build of LLVM.

On Linux, use the directory that contains `bin/llvm-config`. For example, use the following command for a versioned installation.

```sh
export LLVM_SYS_231_PREFIX=/usr/lib/llvm-23
```

If the compiler lives elsewhere, set `GODOT_LLVM_CLANG` to the absolute path of Clang 23's `clang++`.
SCons selects the C++ compiler for Godot separately.

## 3. Check the installation

```sh
python3 --version
rustc --version
cargo --version
config="$LLVM_SYS_231_PREFIX/bin/llvm-config"
"$config" --version --targets-built
"$config" --link-shared --libs
"${GODOT_LLVM_CLANG:-$("$config" --bindir)/clang++}" --version
python3 scripts/build.py --prepare
cargo test --locked --offline
```

Check the LLVM version and target list. For example, Web export requires `WebAssembly`.
The preparation step checks both the Godot and WebGPU source archives, applies the engine patches and installs SCons in `target/venv`.
Its last line gives the absolute engine directory. The Rust tests check code generation without building the editor.

If you use Python 3.12 or 3.13, install `zstandard` after preparation with `target/venv/bin/python -m pip install zstandard`
on macOS and Linux or `target\venv\Scripts\python.exe -m pip install zstandard` on Windows.

## 4. Build the editor

Choose the command for your build machine. Keep the same shell for the [project setup](project.md).
For Apple Silicon with Metal and OpenGL, use the following commands. For Vulkan, install MoltenVK and omit `vulkan=no`.

```sh
set -o pipefail
engine=$(python3 scripts/build.py --prepare | tail -1)
python3 scripts/build.py platform=macos arch=arm64 target=editor vulkan=no
editor="$engine/bin/godot.macos.editor.arm64"
"$editor" --headless --version
```

On Linux x86-64, use these commands.

```sh
set -o pipefail
engine=$(python3 scripts/build.py --prepare | tail -1)
python3 scripts/build.py platform=linuxbsd arch=x86_64 target=editor
editor="$engine/bin/godot.linuxbsd.editor.x86_64"
"$editor" --headless --version
```

### Windows x86-64 with MSVC

On Windows, use the [MSVC build tools](https://docs.godotengine.org/en/stable/engine_details/development/compiling/compiling_for_windows.html),
Rust stable for MSVC, Git Bash with `patch` and Python 3.14. Download the
[LLVM 23.1.7 x64 development archive](https://github.com/llvm/llvm-project/releases/download/llvmorg-23.1.7/clang%2Bllvm-23.1.7-x86_64-pc-windows-msvc.tar.xz).
Extract it into a directory without spaces. Set `LLVM_SYS_231_PREFIX` to the directory containing `bin/llvm-config.exe` and `lib/LLVMCore.lib`.
The build links these static libraries into the editor, so it needs no LLVM DLL.
The following Git Bash example uses only the LLVM C library. It builds the GDScript compiler and omits the shader compiler.

```sh
set -o pipefail
export LLVM_SYS_231_PREFIX=C:/tools/llvm-23
export CARGO_TARGET_X86_64_PC_WINDOWS_MSVC_RUSTFLAGS="-C target-feature=+crt-static"
engine=$(python scripts/build.py --prepare | tail -1 | tr -d '\r')
engine=$(cygpath -u "$engine")
GODOT_LLVM_SHADER_IR=off python scripts/build.py platform=windows arch=x86_64 target=editor d3d12=no
editor="$engine/bin/godot.windows.editor.x86_64.console.exe"
"$editor" --headless --version
```

## Next steps

- To check the toolchain with a small game, [run the first game](first-game.md).
- For a game with its own assets and modules, [prepare the project](project.md).

## Licenses and dependencies

You can use godot-llvm under either the [MIT License](https://github.com/Visual-Novel-Hub/godot-llvm/blob/master/LICENSE-MIT) or the [Apache License 2.0](https://github.com/Visual-Novel-Hub/godot-llvm/blob/master/LICENSE-APACHE), at your option.
Third-party components retain their own licenses.

The repository includes Godot 4.8-stable, the [WebGPU driver and shader converter](web.md#source-revisions), SCons 4.11.1 and the Cargo sources.
The build replaces the SPIRV-Cross sources in Godot with `vendor/spirv-cross-1.4.370.0.tar.gz`, packed by `scripts/vendor_spirv_cross.py`.
The [vendor directory](https://github.com/Visual-Novel-Hub/godot-llvm/tree/master/vendor) includes upstream license files or archives with licenses.
The compiler uses Inkwell 0.11.0 with `llvm23-1-prefer-dynamic` and `llvm-sys` 231.0.5.
The separate hashbrown experiment has no role in the standard build. Install platform SDKs separately.
