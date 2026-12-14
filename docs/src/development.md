# Tests and documentation

## Choose a check

Run the commands from the repository root with the [host tools](install.md).

| Command | What it checks |
|---|---|
| `cargo test --locked --offline` | LLVM IR, frame behavior and object emission |
| `cargo clippy --locked --offline --all-targets -- -D warnings` | Rust diagnostics |
| `python3 scripts/verify.py` | Debug and release games on Apple Silicon or Linux x86-64, stale packs, Android ELF and WebAssembly objects |
| `python3 scripts/verify_feedback.py` | Two PGO exports, LTO linking and execution on the same hosts |
| `python3 benchmarks/vectors/measure.py benchmarks/vectors/abi12.csv` | Vector statistics from the recorded samples |

The [smoke test](https://github.com/Visual-Novel-Hub/godot-llvm/blob/master/scripts/verify.py) checks conversion boundaries, debug stops, error lines, short-circuit side effects and coroutine resumption.
The [feedback test](https://github.com/Visual-Novel-Hub/godot-llvm/blob/master/scripts/verify_feedback.py) also checks ARM64 disassembly on macOS.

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
