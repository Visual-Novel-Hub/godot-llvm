#!/usr/bin/env python3
"""Build a project-specific ARM64 iOS template and export an unsigned Xcode project."""
import argparse
import hashlib
import os
from pathlib import Path
import plistlib
import re
import subprocess
import tempfile
import zipfile

import build


def package_template(path, profile, slices, camera):
    # The stock bundle generator scans every previous build in bin, including
    # other games and CPU architectures. Package only this invocation's slices.
    source = build.ENGINE / "misc/dist/apple_embedded_xcode"
    with zipfile.ZipFile(path, "w") as archive:
        for file in sorted(source.rglob("*")):
            relative = file.relative_to(source)
            if file.is_file() and not relative.parts[0].endswith(".xcframework"):
                archive.write(file, relative.as_posix())
        for library in (["libgodot", "libgodot_camera"] if camera else ["libgodot"]):
            framework = f"{library}.ios.{profile}.xcframework"
            info = plistlib.loads((source / framework / "Info.plist").read_bytes())
            entries = []
            for entry in info["AvailableLibraries"]:
                simulator = entry.get("SupportedPlatformVariant") == "simulator"
                if simulator and "simulator" not in slices:
                    continue
                suffix = ".simulator" if simulator else ""
                binary = build.ENGINE / "bin" / f"{library}.ios.template_{profile}.arm64{suffix}.a"
                entry["SupportedArchitectures"] = ["arm64"]
                entry["LibraryIdentifier"] = "ios-arm64-simulator" if simulator else "ios-arm64"
                archive.write(binary, f"{framework}/{entry['LibraryIdentifier']}/{entry['LibraryPath']}")
                entries.append(entry)
            info["AvailableLibraries"] = entries
            archive.writestr(f"{framework}/Info.plist", plistlib.dumps(info))


def inputs(directory):
    raw = (directory / "godot_llvm.objects").read_bytes()
    manifest = raw.decode().splitlines()
    if len(manifest) < 7 or any(not re.fullmatch(r"[a-f0-9]{24}\.o", name) for name in manifest[7:] if name):
        raise ValueError(f"Invalid godot-llvm manifest in {directory}")
    digest = hashlib.sha256(raw)
    for name in ["bindings.gen.cpp", *manifest[7:]]:
        if name:
            digest.update((directory / name).read_bytes())
    return manifest, digest.digest()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("editor", type=Path)
    parser.add_argument("project", type=Path)
    parser.add_argument("output", type=Path, help="directory for the Xcode project and game data")
    parser.add_argument("--preset", default="iOS")
    parser.add_argument("--name", default="Game", help="Xcode target name")
    parser.add_argument("--debug", action="store_true")
    parser.add_argument("--generated", type=Path, help="override the godot-llvm generated directory")
    parser.add_argument("--scons", nargs=argparse.REMAINDER, default=[], help="extra template build flags")
    args = parser.parse_args()
    project, output = args.project.resolve(), args.output.resolve()
    if not re.fullmatch(r"[A-Za-z0-9_-]+", args.name):
        parser.error("Use letters, digits, underscores or hyphens in the Xcode target name")
    if output.is_relative_to(project):
        parser.error("Choose an output directory outside the project")
    options = build.preset_options(project, args.preset, "iOS", "godot_llvm/ios_simulator", "modules/camera")
    profile = "debug" if args.debug else "release"
    camera = options.get("modules/camera", False)
    slices = ["device"]
    if options.get("godot_llvm/ios_simulator", True):
        slices.append("simulator")
    base = args.generated.resolve() if args.generated else project / ".godot/godot-llvm"
    editor = [args.editor.resolve(), "--headless", "--path", project]
    build.prepare()
    output.mkdir(parents=True, exist_ok=True)
    subprocess.run([*editor, "--import"], check=True)
    with tempfile.TemporaryDirectory(dir=build.OUT) as tmp:
        pack = "--export-pack-debug" if args.debug else "--export-pack"
        folders = [base / "ios/arm64" / variant / profile for variant in slices]
        # An editor without AOT enabled can still export a pack successfully.
        # Reject leftover manifests from an earlier export.
        manifests = [folder / "godot_llvm.objects" for folder in folders]
        previous = {path: path.stat().st_mtime_ns for path in manifests if path.exists()}
        subprocess.run([*editor, pack, args.preset, Path(tmp) / "game.pck"], check=True)
        for path in manifests:
            if not path.is_file() or path.stat().st_mtime_ns == previous.get(path):
                raise RuntimeError(f"No fresh {path}. Check the editor, AOT settings and --generated.")
        linked = {}
        for folder in folders:
            simulator = folder.parent.name == "simulator"
            manifest, linked[folder] = inputs(folder)
            build.build(*args.scons, "platform=ios", "arch=arm64", f"target=template_{profile}",
                        f"simulator={'yes' if simulator else 'no'}", "vulkan=no", "opengl3=yes",
                        f"metal={'no' if simulator else 'yes'}", "accesskit=no", "generate_bundle=no",
                        f"module_camera_enabled={'yes' if camera else 'no'}",
                        f"module_glslang_enabled={'no' if simulator else 'yes'}",
                        f"godot_llvm_cpu={manifest[4]}", f"godot_llvm_features={manifest[5]}",
                        f"godot_llvm_generated={folder}")
        template = Path(tmp) / "ios.zip"
        package_template(template, profile, slices, camera)
        env = dict(os.environ, GODOT_LLVM_IOS_TEMPLATE=str(template))
        subprocess.run([*editor, f"--export-{profile}", args.preset, output / f"{args.name}.ipa"],
                       env=env, check=True)
        for folder, expected in linked.items():
            if inputs(folder)[1] != expected:
                raise RuntimeError(f"AOT inputs changed during export in {folder}. Rebuild the project.")
    xcode = output / f"{args.name}.xcodeproj"
    if not (xcode / "project.pbxproj").is_file():
        raise RuntimeError("Missing Xcode project. Use a matching godot-llvm editor.")
    print(xcode)


if __name__ == "__main__":
    main()
