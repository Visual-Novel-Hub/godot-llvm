# Install the compiler

Build the editor once on a desktop computer. Use that editor to export scripts for each target.
The build keeps the patched copy of Godot under `target/`. Your installed editor stays intact.

## 1. Get the sources

```sh
git clone https://github.com/Visual-Novel-Hub/godot-llvm.git
cd godot-llvm
```

Run the commands in this guide from the repository root. The shell examples use Bash or Zsh unless a section specifies PowerShell.

## 2. Install the host tools

| Tool | What the build needs |
|---|---|
| Rust and Cargo | A stable toolchain with Rust 2024 support |
| Python | Python 3.14 or later with `venv`, `pip` and `compression.zstd`. Python 3.12 and 3.13 require `zstandard` in the build environment. |
| `patch` | A command that accepts `-p1` |
| LLVM | 23.1.x with `llvm-config`, headers, the shared library and backends for your targets |
| Clang | `clang++` version 23 for the frame operations |
| Godot build tools | [macOS with Xcode](https://docs.godotengine.org/en/stable/engine_details/development/compiling/compiling_for_macos.html) or [Linux with development libraries](https://docs.godotengine.org/en/stable/engine_details/development/compiling/compiling_for_linuxbsd.html) |

On Apple Silicon with Homebrew and [rustup](https://rustup.rs/), use these commands.

```sh
brew install python llvm@23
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
The preparation step checks the Godot archive, applies ten patches and installs SCons in `target/venv`.
Its last line gives the absolute engine directory. The Rust tests check code generation without building the editor.

If you use Python 3.12 or 3.13, install `zstandard` after preparation with `target/venv/bin/python -m pip install zstandard`
on macOS and Linux or `target\venv\Scripts\python.exe -m pip install zstandard` on Windows.

## 4. Choose the next build

- To check the toolchain with a small game, [run the first game](first-game.md).
- For a game with its own assets and modules, [build the full editor](project.md).

The repository includes Godot 4.8-stable, SCons 4.11.1 and the Cargo sources.
The [vendor directory](https://github.com/Visual-Novel-Hub/godot-llvm/tree/master/vendor) includes upstream license files or archives with licenses.
The compiler uses Inkwell 0.11.0 with `llvm23-1-prefer-dynamic` and `llvm-sys` 231.0.5.
The separate hashbrown experiment has no role in the standard build. Install platform SDKs separately.
