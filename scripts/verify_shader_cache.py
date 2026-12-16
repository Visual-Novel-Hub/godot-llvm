#!/usr/bin/env python3
"""Check baked Vulkan shader groups against a verbose Android startup log."""
import argparse
from pathlib import Path
import re
import zipfile


def verify(apk, log):
    root = "assets/.godot/shader_cache/"
    with zipfile.ZipFile(apk) as archive:
        paths = {name[len(root):-len(".vulkan.cache")] for name in archive.namelist()
                 if name.startswith(root) and name.endswith(".vulkan.cache")}
        if not paths:
            raise RuntimeError("No Vulkan shader cache in APK")
        key = archive.read(root + "vulkan.compiler").decode()
        if not key.startswith("[godot-llvm/"):
            raise RuntimeError(f"Unexpected shader compiler key {key!r}")

    text = log.read_text(errors="replace")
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
    misses = set(re.findall(r"Shader cache miss for ([^/\s]+/[0-9a-f]{64}/[0-9a-f]{40})", text))
    if misses & paths:
        raise RuntimeError(f"Packaged shader versions missed at runtime: {sorted(misses & paths)}")
    print(f"{key} matched {len(baked)} baked groups for initialized shaders.")
    print(f"{len(paths)} cached versions in APK. {len(misses)} distinct misses outside the APK.")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("apk", type=Path)
    parser.add_argument("log", type=Path, help="adb logcat for one cold launch with --verbose")
    args = parser.parse_args()
    verify(args.apk, args.log)
