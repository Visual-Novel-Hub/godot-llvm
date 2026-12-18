# Run the first game

Use [the test game](https://github.com/Visual-Novel-Hub/godot-llvm/tree/master/tests/project) to answer two questions.
Can the editor compile GDScript? Does the exported game produce the same results on the Godot virtual machine (VM)?

## Build and run

[Install the source build tools](build-from-source.md) on Apple Silicon or Linux x86-64.
This test compiles its own editor even if you have a release installed.
Run the test from the repository root.

```sh
python3 scripts/verify.py
```

The first run compiles Godot. Set `JOBS=4` before the command to limit the number of parallel build jobs.
The script builds a minimal editor and templates for each execution mode. It runs each template with its matching game data pack (PCK).
It also checks Android, iOS and Web object files. These checks require no mobile device, mobile SDK or Emscripten.

## Read the result

Look for `debug passed` and `release passed`. The last line should say `Web threads release objects verified`.
The script saves logs, packs and executables in `target/smoke/`.

```sh
GODOT_LLVM_TRACE=1 ./target/smoke/release --headless --quit-after 10 > target/smoke/example.log
grep -m1 'godot-llvm returned mul_add' target/smoke/example.log
grep GODOT_LLVM_PASS target/smoke/example.log
GODOT_LLVM_DISABLE=1 ./target/smoke/release --headless --quit-after 10
```

Both runs should print `GODOT_LLVM_PASS 343 11 4`.
Only the traced native run should print `godot-llvm returned mul_add`.

## Follow one function

```gdscript
func mul_add(a: int, b: int, c: int) -> int:
    return a * b + c
```

The game checks 343 combinations of integer inputs and one call that requires a conversion.
The native trace contains 344 returns from `mul_add`.
The test project enables [full bytecode](settings.md#full-bytecode) so the VM run uses the same executable and pack. The environment variable changes which code runs.

The test also pairs an old template with a changed script. A fingerprint error in `mismatch.log` confirms that the template rejected the changed pack.
A fingerprint error in the normal run indicates a [build problem](troubleshooting.md).

The test configuration disables many engine modules. [Build a full editor](project.md) before you import your own game.
