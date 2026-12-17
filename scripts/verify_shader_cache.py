#!/usr/bin/env python3
"""Check baked Vulkan shader groups against a verbose Android startup log."""
import argparse
from pathlib import Path
import re
import zipfile


def verify(apk, log, *, require_complete=False, glslang=False):
    root = "assets/.godot/shader_cache/"
    with zipfile.ZipFile(apk) as archive:
        paths = {name[len(root):-len(".vulkan.cache")] for name in archive.namelist()
                 if name.startswith(root) and name.endswith(".vulkan.cache")}
        if not paths:
            raise RuntimeError("No Vulkan shader cache in APK")
        marker = root + "vulkan.compiler"
        key = archive.read(marker).decode() if marker in archive.namelist() else ""
        if (glslang and key) or (not glslang and not key.startswith("[godot-llvm/mlir-")):
            raise RuntimeError(f"Unexpected shader compiler key {key!r}")

    text = log.read_text(errors="replace")
    # A cache hit can still fail when Vulkan consumes the compiled module.
    if require_complete:
        failure = re.search(r"Couldn't create Vulkan (?:(?:compute|graphics|raytracing) )?pipeline[^\r\n]*", text)
        if failure:
            raise RuntimeError(failure[0])
    groups = {(name, digest) for name, digest in re.findall(
        r"Shader '([^']+)' \(group \d+\) SHA256: ([0-9a-f]{64})", text)}
    if not groups:
        raise RuntimeError("No group hashes in log. Launch the exported game with --verbose")
    # A phone may never select the XR or alternate precision groups. Compare
    # the packaged hashes for each initialized shader, not just group zero.
    initialized = {name for name, _ in groups}
    baked = {(name, digest) for name, digest, _ in (path.split("/") for path in paths)
             if name in initialized}
    if not baked:
        raise RuntimeError("Log and APK have no shader names in common")
    if baked - groups:
        raise RuntimeError(f"Group hash mismatch for {sorted(baked - groups)}")
    lines = re.findall(r"Shader cache miss for ([^/\s]+/[0-9a-f]{64}/[0-9a-f]{40})(?=\s|$)", text)
    if require_complete and len(lines) != text.count("Shader cache miss for "):
        raise RuntimeError("Incomplete shader cache miss in the log")
    misses = set(lines)
    if misses & paths:
        raise RuntimeError(f"Packaged shader versions missed at runtime: {sorted(misses & paths)}")
    if require_complete and misses:
        raise RuntimeError(f"Unbaked shader versions requested at runtime: {sorted(misses)}")
    print(f"{key or 'glslang'} matched {len(baked)} baked groups for initialized shaders.")
    print(f"{len(paths)} cached versions in APK. {len(misses)} distinct misses outside the APK.")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("apk", type=Path)
    parser.add_argument("log", type=Path, help="adb logcat for one cold launch with --verbose")
    parser.add_argument("--require-complete", action="store_true",
                        help="Fail on logged shader cache misses or Vulkan pipeline creation errors")
    parser.add_argument("--glslang", action="store_true", help="Check a glslang reference APK without an MLIR key")
    args = parser.parse_args()
    verify(args.apk, args.log, require_complete=args.require_complete, glslang=args.glslang)
