#!/usr/bin/env python3
"""Build the static MLIR libraries and SPIRV-Tools that the shader compiler needs.

Use this where no MLIR package exists, such as Windows. It compiles only the
parts we use, from the release that vendor/mlir-spirv extends. The module's
SCsub finds the results in target/mlir-<version> and target/spirv-tools.
Installed SPIRV-Tools take precedence. Homebrew and apt.llvm.org users need no extra step.
"""
import argparse
import hashlib
import os
import re
from pathlib import Path
import shutil
import subprocess
import sys
import tarfile
import tempfile
import urllib.request

from build import OUT

LLVM = "23.1.7"
SPIRV = "vulkan-sdk-1.4.370.0"
MLIR_DIR = OUT / f"mlir-{LLVM}"
TOOLS_DIR = OUT / "spirv-tools"
SOURCES = {
    "llvm": (f"https://github.com/llvm/llvm-project/releases/download/llvmorg-{LLVM}/llvm-project-{LLVM}.src.tar.xz",
             "dad1251bcc0b96000c6dc68097b571b7de9794cb77c30c0adbd35d297de6923c"),
    "tools": (f"https://github.com/KhronosGroup/SPIRV-Tools/archive/refs/tags/{SPIRV}.tar.gz",
              "0be17a836252c1337b9a9a77a77d3d9fcc7bf6f6c9b13b8c5106639b96a838a7"),
    "headers": (f"https://github.com/KhronosGroup/SPIRV-Headers/archive/refs/tags/{SPIRV}.tar.gz",
                "81774784df75dbb93a5eb0561e66e90f656bf412f5ddd232cce7360e13fe0263"),
}
# The editor runs the first two. The tests assemble their fixtures with spirv-as.
TOOLS = ("spirv-opt", "spirv-val", "spirv-as", "spirv-dis")
# The dialects and passes that modules/godot_llvm/shader includes.
LIBRARIES = ("MLIRSPIRVDialect", "MLIRSPIRVSerialization", "MLIRSCFDialect", "MLIRMemRefDialect", "MLIRArithDialect",
             "MLIRUBDialect", "MLIRPass", "MLIRTransforms")
# LLVM's Support library includes shared/math.h from libc.
LLVM_FOLDERS = {"llvm", "mlir", "cmake", "third-party", "libc"}


def use_msvc():
    # Ninja needs the environment of a developer prompt.
    if os.name != "nt" or shutil.which("cl"):
        return
    vswhere = Path(os.environ["ProgramFiles(x86)"]) / "Microsoft Visual Studio/Installer/vswhere.exe"
    install = subprocess.check_output([vswhere, "-latest", "-products", "*", "-requires",
                                       "Microsoft.VisualStudio.Component.VC.Tools.x86.x64", "-property", "installationPath"],
                                      text=True).strip()
    script = Path(install) / "VC/Auxiliary/Build/vcvars64.bat"
    for line in subprocess.check_output(f'"{script}" >nul && set', shell=True, text=True).splitlines():
        key, _, value = line.partition("=")
        os.environ[key] = value


def fetch(name, folder):
    url, expected = SOURCES[name]
    path = folder / url.rsplit("/", 1)[1]
    with urllib.request.urlopen(url) as response, path.open("wb") as stream:
        shutil.copyfileobj(response, stream)
    with path.open("rb") as stream:
        if hashlib.file_digest(stream, "sha256").hexdigest() != expected:
            raise RuntimeError(f"Unexpected checksum for {url}")
    source = folder / name
    source.mkdir()
    with tarfile.open(path) as archive:
        def select(member, target):
            parts = Path(member.name).parts
            if name == "llvm" and len(parts) > 1 and parts[1] not in LLVM_FOLDERS:
                return None
            if name == "llvm" and "test" in parts[2:3]:
                return None
            return tarfile.data_filter(member, target)
        archive.extractall(source, filter=select)
    path.unlink()
    return next(source.iterdir())


def private_c_api(source):
    """Rename the C functions of LLVM's Support library in the static copy.

    Except on Windows, the editor also links LLVM's shared library for the
    GDScript compiler. A call that reaches the wrong copy would set the wrong
    error handlers.
    """
    names = set()
    for header in ("Error.h", "ErrorHandling.h", "Support.h"):
        names.update(re.findall(r"\b(LLVM[A-Z][a-z]\w*)\(", (source / "llvm/include/llvm-c" / header).read_text(encoding="utf-8")))
    if "LLVMGetErrorMessage" not in names:
        raise RuntimeError("LLVM moved its C error functions")
    return " ".join(f"-D{name}=MLIR{name}" for name in sorted(names))


def cmake(source, build, jobs, target, *options, flags=""):
    # Match Godot's static C++ runtime on Windows.
    subprocess.run(["cmake", "-G", "Ninja", "-S", source, "-B", build, "-DCMAKE_BUILD_TYPE=Release",
                    "-DCMAKE_POLICY_DEFAULT_CMP0091=NEW", "-DCMAKE_MSVC_RUNTIME_LIBRARY=MultiThreaded", *options], check=True,
                   # CMake adds these to its default flags.
                   env=dict(os.environ, CXXFLAGS=f"{os.environ.get('CXXFLAGS', '')} {flags}".strip()))
    subprocess.run(["cmake", "--build", build, "--parallel", str(jobs), "--target", *target], check=True)


def build_mlir(work, jobs):
    source, build = fetch("llvm", work), work / "mlir-build"
    cmake(source / "llvm", build, jobs, LIBRARIES,
          "-DLLVM_ENABLE_PROJECTS=mlir", "-DLLVM_TARGETS_TO_BUILD=", "-DLLVM_ENABLE_RTTI=ON", "-DLLVM_INCLUDE_TESTS=OFF",
          "-DLLVM_INCLUDE_BENCHMARKS=OFF", "-DLLVM_INCLUDE_EXAMPLES=OFF", "-DLLVM_ENABLE_ZLIB=OFF",
          "-DLLVM_ENABLE_ZSTD=OFF", "-DLLVM_ENABLE_LIBXML2=OFF", flags=private_c_api(source))
    stage = work / "install"
    for folder in (source / "llvm/include", source / "mlir/include", build / "include", build / "tools/mlir/include"):
        shutil.copytree(folder, stage / "include", dirs_exist_ok=True,
                        ignore=shutil.ignore_patterns("*.td", "*.txt", "*.cmake", "CMakeFiles", "*.d"))
    (stage / "lib").mkdir()
    for library in sorted((build / "lib").iterdir()):
        # On Windows the editor links the LLVM release's own static libraries.
        # MSVC also writes import libraries for some build tools here.
        prefixes = ("MLIR",) if os.name == "nt" else ("LLVM", "MLIR")
        if library.suffix in (".a", ".lib") and library.name.removeprefix("lib").startswith(prefixes):
            shutil.copy2(library, stage / "lib")
    shutil.copy2(source / "llvm/LICENSE.TXT", stage)
    # Publish last, so an interrupted build never looks complete.
    shutil.move(stage, MLIR_DIR)


def build_tools(work, jobs):
    source, headers = fetch("tools", work), fetch("headers", work)
    build = work / "tools-build"
    cmake(source, build, jobs, list(TOOLS), f"-DSPIRV-Headers_SOURCE_DIR={headers.as_posix()}",
          "-DSPIRV_SKIP_TESTS=ON", "-DSPIRV_WERROR=OFF", "-DBUILD_SHARED_LIBS=OFF")
    stage = work / "tools-install"
    (stage / "bin").mkdir(parents=True)
    suffix = ".exe" if os.name == "nt" else ""
    for name in TOOLS:
        shutil.copy2(build / "tools" / (name + suffix), stage / "bin")
    shutil.copy2(source / "LICENSE", stage)
    shutil.copytree(stage, TOOLS_DIR, dirs_exist_ok=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("-j", "--jobs", type=int, default=os.cpu_count())
    args = parser.parse_args()
    OUT.mkdir(exist_ok=True)
    use_msvc()
    suffix = ".exe" if os.name == "nt" else ""
    # Short paths. MSVC fails on long generated names below a deep checkout.
    with tempfile.TemporaryDirectory(dir=os.environ.get("RUNNER_TEMP")) as tmp:
        if not MLIR_DIR.exists():
            build_mlir(Path(tmp), args.jobs)
        if not shutil.which("spirv-val") and not (TOOLS_DIR / "bin" / f"spirv-val{suffix}").exists():
            build_tools(Path(tmp), args.jobs)
    print(MLIR_DIR)
    if TOOLS_DIR.exists():
        print(TOOLS_DIR)


if __name__ == "__main__":
    sys.exit(main())
