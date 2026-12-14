"""Optional, offline LLVM compatibility probe. No Rust map is linked to Godot."""
import hashlib
import os
from pathlib import Path
import subprocess
import tarfile

ROOT = Path(__file__).resolve().parents[2]
OUT = ROOT / "target/hashbrown"
ARCHIVE = ROOT / "vendor/hashbrown-0.17.2.crate"
SOURCE = Path(__file__).with_name("hashbrown.rs").resolve()


def run(*args):
    subprocess.run(args, cwd=OUT, check=True)


def main():
    OUT.mkdir(exist_ok=True, parents=True)
    prefix = os.environ.get("LLVM_SYS_231_PREFIX")
    if not prefix and Path("/opt/homebrew/opt/llvm@23").is_dir():
        prefix = "/opt/homebrew/opt/llvm@23"
    config = Path(prefix) / "bin/llvm-config" if prefix else "llvm-config"
    tools = Path(subprocess.check_output([config, "--bindir"], text=True).strip())
    if not subprocess.check_output([config, "--version"], text=True).startswith("23."):
        raise RuntimeError("LLVM 23 required")
    if hashlib.sha256(ARCHIVE.read_bytes()).hexdigest() != "735eaa21a6a5ffb2e84362faaeb90c05ba8e19797ca30428478cb6ea3a4921bc":
        raise RuntimeError("unexpected hashbrown archive")
    with tarfile.open(ARCHIVE) as package:
        package.extractall(OUT, filter="data")
    rust = ["rustc", "--edition=2024", "-O"]
    run(*rust, "--crate-name", "hashbrown", "--crate-type=rlib", "hashbrown-0.17.2/src/lib.rs", "-o", "libhashbrown.rlib")
    args = [*rust, "--crate-name", "map_probe", "--extern", "hashbrown=libhashbrown.rlib", SOURCE]
    run(*args, "--test", "-o", "test-map")
    run(OUT / "test-map")
    run(*args, "-Cpanic=abort", "--crate-type=lib", "--emit=llvm-bc", "-o", "map.bc")
    run(tools / "opt", "-passes=default<O2>,verify", "map.bc", "-o", "map.opt.bc")
    run(tools / "llvm-dis", "map.opt.bc", "-o", "map.ll")
    run(tools / "llvm-nm", "-u", "map.opt.bc")
    # Keep only lookup and see what the target linker would need.
    run(tools / "opt", "-passes=internalize,globaldce,default<O2>,verify",
        "-internalize-public-api-list=hb_get", "map.opt.bc", "-o", "get.bc")
    run(tools / "llc", "-filetype=obj", "get.bc", "-o", "get.o")
    symbols = subprocess.check_output([tools / "llvm-nm", "-g", "get.o"], cwd=OUT, text=True)
    print(symbols, end="")
    if not any(row.split()[-2:] in (["T", "_hb_get"], ["T", "hb_get"]) for row in symbols.splitlines()):
        raise RuntimeError("no exported hb_get in get.o")
    if subprocess.check_output([tools / "llvm-nm", "-u", "get.o"], cwd=OUT).strip():
        raise RuntimeError("standalone lookup still has external dependencies")


if __name__ == "__main__":
    main()
