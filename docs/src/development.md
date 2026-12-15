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
| `python3 benchmarks/vectors/measure.py benchmarks/vectors/abi12.csv` | Vector statistics from the recorded samples |

The [smoke test](https://github.com/Visual-Novel-Hub/godot-llvm/blob/master/scripts/verify.py) checks conversion boundaries, debug stops, error lines, short-circuit side effects and coroutine resumption.
It also checks that AOT packs contain no script files, verifies a single VM fallback across `await`, and confirms that strict mode rejects that fallback. It tests stale packs, incompatible mode switches and a standard Godot export with AOT disabled.
The release checks cover [typed field access](frames.md#typed-field-access) and verify that the [operator report](optimization.md#find-remaining-variant-operators) records the source line, operand types and execution count only when instrumentation is enabled.
The release game runs one million steps of self and mutual tail recursion. The same examples use a small input for debug and VM comparison. A subclass checks that a recursive call made inside a base implementation still reaches an override.
The depth-first search tests check the visit order on a cyclic graph. In release builds, ordinary and tail-recursive traversals of a million-node binary tree must match an iterative reference. The tail-recursive version also walks a chain a million nodes deep.
The [feedback test](https://github.com/Visual-Novel-Hub/godot-llvm/blob/master/scripts/verify_feedback.py) also checks ARM64 disassembly on macOS.

The **Rust** workflow runs formatting, tests and Clippy independently on every push and pull request.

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
