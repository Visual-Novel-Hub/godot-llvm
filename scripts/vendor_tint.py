"""Pack the offline Tint reader/writer subset from a configured Dawn Ninja build.

Use Dawn 5dab2ad9bf63d48328f73f8c11b4d740ee57199e with TINT_BUILD_SPV_READER
and TINT_BUILD_WGSL_WRITER enabled. Run with the source and build directories.
"""
import gzip
from pathlib import Path
import subprocess
import sys
import tarfile


def pack(source, build):
    source = source.resolve()
    commands = subprocess.check_output(
        ["ninja", "-C", build, "-t", "commands", "tint_lang_spirv_reader", "tint_lang_wgsl_writer"], text=True
    )
    files = {"LICENSE", "AUTHORS"}
    for path in (source / "src/tint", source / "src/utils"):
        files.update(p.relative_to(source).as_posix() for p in path.rglob("*.h"))
    for line in commands.splitlines():
        path = line.split()[-1]
        if path.startswith(str(source / "src") + "/") and path.endswith(".cc"):
            relative = Path(path).relative_to(source).as_posix()
            # No text parser, executable discovery or platform terminal in the embedded converter.
            if "/system/" not in relative and "/styled_text_printer_" not in relative and not relative.endswith("/parse_num.cc"):
                files.add(relative)
    files.update(["src/tint/utils/system/env_other.cc", "src/tint/utils/system/terminal_other.cc",
                  "src/tint/utils/text/styled_text_printer_other.cc"])
    if "src/tint/lang/spirv/reader/reader.cc" not in files or "src/tint/lang/wgsl/writer/writer.cc" not in files:
        raise ValueError("Missing Tint source files in Ninja commands")
    output = Path(__file__).resolve().parents[1] / "vendor/tint-5dab2ad.tar.gz"
    with output.open("wb") as stream, gzip.GzipFile(filename="", fileobj=stream, mode="wb", mtime=0) as zipped:
        with tarfile.open(fileobj=zipped, mode="w") as archive:
            for name in sorted(files):
                data = source / name
                info = tarfile.TarInfo("thirdparty/tint/" + name)
                info.size = data.stat().st_size
                with data.open("rb") as f:
                    archive.addfile(info, f)


if __name__ == "__main__":
    pack(*map(Path, sys.argv[1:]))
