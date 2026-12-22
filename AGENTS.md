# godot-llvm

godot-llvm contains two compilers for Godot 4.8. The GDScript compiler uses LLVM. The [shader compiler](docs/src/shaders.md) uses MLIR.

Use the [godot-llvm skill](.agents/skills/godot-llvm/SKILL.md) to install the compiler, export a game or diagnose a build for desktop, Android, iOS or Web.

For documentation changes, edit [the book sources](docs/src/SUMMARY.md).
Run `mdbook-mermaid install docs` before the first local build. Run `mdbook build docs` to check the book.
Keep benchmark claims tied to the [recorded samples](benchmarks/vectors/README.md) and their ABI.
