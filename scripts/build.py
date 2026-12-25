#!/usr/bin/env python3
"""Offline Godot source preparation and SCons entry point."""
import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tarfile
import tempfile
import venv

ROOT = Path(__file__).resolve().parents[1]
OUT = ROOT / "target"
GODOT = ROOT / "vendor/godot-4.8-stable.tar.gz"
WEBGPU = ROOT / "vendor/godot-webgpu-aea82c7.tar.gz"
WEBGPU_SHA256 = "96d3ab1b139db6ea112cc49edd328704525f1f4ba7eb41fa3fbb8339d7f4117b"
TINT = ROOT / "vendor/tint-5dab2ad.tar.gz"
TINT_SHA256 = "905c7339d2ee68410c4c353483c237f6ec22994240b7211990744bb625d89576"
SPIRV_CROSS = ROOT / "vendor/spirv-cross-1.4.370.0.tar.gz"
SPIRV_CROSS_SHA256 = "11eca3d56bd830bda3e020c87cabae7920aab68ee7a0365bed53e191f57b3777"
SCONS = ROOT / "vendor/scons-4.11.1-py3-none-any.whl"
PATCHES = sorted((ROOT / "patches").glob("*.patch"))
STAMP = hashlib.sha256(bytes.fromhex(WEBGPU_SHA256 + TINT_SHA256 + SPIRV_CROSS_SHA256) + b"".join(p.read_bytes() for p in PATCHES)).hexdigest()[:12]
ENGINE = OUT / f"godot-4.8-{STAMP}"
BIN = OUT / "venv" / ("Scripts" if os.name == "nt" else "bin")


def checked(path, expected):
    with path.open("rb") as stream:
        if hashlib.file_digest(stream, "sha256").hexdigest() != expected:
            raise RuntimeError(f"Unexpected checksum for {path}")


def prepare():
    OUT.mkdir(exist_ok=True)
    if not ENGINE.exists():
        checked(GODOT, "74132e9628bb6ca0875109f10db5ac919b7e458b35d532f09e26a3194146021d")
        checked(WEBGPU, WEBGPU_SHA256)
        checked(TINT, TINT_SHA256)
        checked(SPIRV_CROSS, SPIRV_CROSS_SHA256)
        with tempfile.TemporaryDirectory(dir=OUT) as stage:
            with tarfile.open(GODOT) as archive:
                archive.extractall(stage, filter="data")
            src = Path(stage) / "godot-4.8-stable"
            with tarfile.open(WEBGPU) as archive:
                archive.extractall(src, filter="data")
            with tarfile.open(TINT) as archive:
                archive.extractall(src, filter="data")
            # The bundled 1.4.335 can skip subgroup operations inside && and ||.
            shutil.rmtree(src / "thirdparty/spirv-cross")
            with tarfile.open(SPIRV_CROSS) as archive:
                archive.extractall(src, filter="data")
            for patch in PATCHES:
                subprocess.run(["patch", "-p1", "-i", patch], cwd=src, check=True)
            # Games without MLIR shaders keep converted Metal code under this key.
            version = SPIRV_CROSS.name.removeprefix("spirv-cross-").removesuffix(".tar.gz")
            if f"-cross{version}]" not in (src / "servers/rendering/renderer_rd/shader_rd.cpp").read_text():
                raise RuntimeError(f"Put SPIRV-Cross {version} in the key of ShaderRD::_group_hash()")
            src.rename(ENGINE)
    if not (BIN / ("scons.exe" if os.name == "nt" else "scons")).exists():
        checked(SCONS, "454cef364348053422696e3d2ecb4fa593c96a624f955842eaaea64f95c8d11d")
        venv.create(OUT / "venv", with_pip=True)
        subprocess.run([BIN / "python", "-m", "pip", "install", "--no-index", "--no-deps", SCONS], check=True)
    if sys.platform == "darwin" and Path("/opt/homebrew/opt/llvm@23").is_dir():
        os.environ.setdefault("LLVM_SYS_231_PREFIX", "/opt/homebrew/opt/llvm@23")


def preset_options(project, name, platform, *options):
    # Read only scalar keys used by the linker. Godot parses all resource lists,
    # packed arrays and other Variant values during the two exports.
    sections = {}
    section = {}
    for raw in (project / "export_presets.cfg").read_text(encoding="utf-8-sig").splitlines():
        line = raw.strip()
        if line.startswith("[preset.") and line.endswith("]"):
            section = sections.setdefault(line[1:-1], {})
        elif "=" in line:
            key, value = line.split("=", 1)
            if key in {"name", "platform", *options}:
                section[key] = json.loads(value)
    for key, fields in sections.items():
        if fields.get("platform") == platform and fields.get("name") == name:
            return sections.get(key + ".options", {})
    raise ValueError(f"No {platform} preset named {name!r} in {project}")


def build(*args):
    subprocess.run([BIN / "scons", f"custom_modules={ROOT / 'modules'}",
                    "module_godot_llvm_enabled=yes", *args], cwd=ENGINE, check=True)
    options = dict(a.split("=", 1) for a in args if "=" in a)
    if (options.get("target", "editor") == "editor"
            and options.get("webgpu", "").lower() in {"yes", "true", "1", "on"}
            and not {"-n", "--no-exec", "-c", "--clean", "-h", "--help"}.intersection(args)):
        # The editor runs the converter in a separate process next to its executable.
        # On Windows a bare name can start the WSL launcher in System32.
        subprocess.run([shutil.which("bash") or "bash", "drivers/webgpu/wgsl_cli/build.sh"], cwd=ENGINE, check=True)


if __name__ == "__main__":
    prepare()
    print(ENGINE, flush=True)
    if sys.argv[1:] != ["--prepare"]:
        build(*sys.argv[1:])
