"""Pack the SPIRV-Cross sources that Godot compiles for Metal.

Run with a checkout of https://github.com/KhronosGroup/SPIRV-Cross at the tag
vulkan-sdk-1.4.370.0. The selection matches thirdparty/README.md in Godot,
plus spirv.hpp: the shared SPIR-V headers in the engine are older.
"""
import gzip
from pathlib import Path
import subprocess
import sys
import tarfile

COMMIT = "9386697ee5848b5244ebd39009568822a9d915bb"
SKIP = ("main.cpp", "spirv_cross_c.", "spirv_hlsl.", "spirv_cpp.")


def pack(source):
    if subprocess.check_output(["git", "-C", source, "rev-parse", "HEAD"], text=True).strip() != COMMIT:
        raise ValueError(f"Check out SPIRV-Cross {COMMIT}")
    files = [p for p in source.iterdir() if p.suffix in {".cpp", ".hpp", ".h"} and not p.name.startswith(SKIP) and p.name != "spirv.h"]
    files += [p for p in (source / "include").rglob("*") if p.is_file()]
    files += [p for p in (source / "LICENSES").iterdir() if p.name != "CC-BY-4.0.txt"]
    files.append(source / "LICENSE")
    output = Path(__file__).resolve().parents[1] / "vendor/spirv-cross-1.4.370.0.tar.gz"
    with output.open("wb") as stream, gzip.GzipFile(filename="", fileobj=stream, mode="wb", mtime=0) as zipped:
        with tarfile.open(fileobj=zipped, mode="w") as archive:
            for path in sorted(files):
                info = tarfile.TarInfo("thirdparty/spirv-cross/" + path.relative_to(source).as_posix())
                info.size = path.stat().st_size
                with path.open("rb") as f:
                    archive.addfile(info, f)


if __name__ == "__main__":
    pack(Path(sys.argv[1]).resolve())
