#!/usr/bin/env python3
"""Build the export templates that the Godot editor installs from a TPZ file.

`build` compiles the debug and release templates of one target into a directory.
`pack` turns the directories of every target into one TPZ. The templates contain
the engine patches but no game code. They load compiled scripts from a library
next to the game and run packs without one on the VM.
"""
import argparse
import hashlib
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tarfile
import urllib.request
import zipfile

import build

PROFILES = ("debug", "release")
WEB = {"threads": "", "nothreads": "_nothreads", "dlink": "_dlink", "dlink_nothreads": "_dlink_nothreads"}
TARGETS = {
    "linuxbsd": ("x86_64", "x86_32", "arm64", "arm32"),
    "windows": ("x86_64", "x86_32", "arm64"),
    "macos": ("arm64", "x86_64"),
    "android": ("arm64", "arm32", "x86_64", "x86_32"),
    "web": tuple(WEB),
    "ios": ("arm64",),
    "visionos": ("arm64",),
}
ANDROID_ABIS = ("arm64-v8a", "armeabi-v7a", "x86_64", "x86")
# Godot's own installers pin the versions of these prebuilt libraries.
SDKS = {
    "linuxbsd": ("accesskit",),
    "windows": ("accesskit", "angle", "d3d12_sdk_windows"),
    "macos": ("accesskit", "angle"),
    "android": ("accesskit", "swappy_android"),
    "ios": ("accesskit",),
}
MOLTENVK = "https://github.com/KhronosGroup/MoltenVK/releases/download/v1.4.2/MoltenVK-all.tar"
MOLTENVK_SHA256 = "562a15a29bc358446a56a4091c5f7e08f604184187c1d34f712148b61ef17276"

# The exporter reads this file to tell these templates from the official ones.
MARKER = "godot_llvm.txt"
# The other names come from ExportTemplateManager::_initialize_template_data().
EXPECTED = {
    *(f"linux_{p}.{a}" for p in PROFILES for a in TARGETS["linuxbsd"]),
    *(f"windows_{p}_{a}{c}.exe" for p in PROFILES for a in TARGETS["windows"] for c in ("", "_console")),
    *(f"web{v}_{p}.zip" for p in PROFILES for v in WEB.values()),
    "macos.zip", "ios.zip", "visionos.zip",
    "android_debug.apk", "android_release.apk", "android_source.zip",
    "icudt_godot.dat", "version.txt", MARKER,
}


def moltenvk():
    folder = build.OUT / "moltenvk-1.4.2"
    if not folder.exists():
        archive = build.OUT / "MoltenVK-all.tar"
        urllib.request.urlretrieve(MOLTENVK, archive)
        build.checked(archive, MOLTENVK_SHA256)
        stage = build.OUT / "moltenvk-stage"
        shutil.rmtree(stage, ignore_errors=True)
        with tarfile.open(archive) as source:
            source.extractall(stage, filter="data")
        stage.rename(folder)
        archive.unlink()
    return folder / "MoltenVK/MoltenVK/static/MoltenVK.xcframework"


def scons(platform, arch, profile, *options):
    build.build(f"-j{os.cpu_count()}", f"platform={platform}", f"arch={arch}", f"target=template_{profile}",
                "production=yes", "progress=no", *options)


def compile_target(platform, variant, out, extra):
    for sdk in SDKS.get(platform, ()):
        subprocess.run([sys.executable, f"misc/scripts/install_{sdk}.py"], cwd=build.ENGINE, check=True)
    products = build.ENGINE / "bin"
    options = list(extra)
    if platform in ("macos", "ios"):
        options.append(f"vulkan_sdk_path={moltenvk()}")

    if platform in ("ios", "visionos"):
        slices = [("x86_64", "simulator=yes"), ("arm64", "simulator=yes")] if platform == "ios" else []
        slices.append(("arm64", "simulator=no"))
        builds = [(profile, *item) for profile in PROFILES for item in slices]
        for profile, arch, simulator in builds:
            # The last build packages the libraries of all previous ones. It has
            # to be a device build, simulator builds leave out MoltenVK.
            last = (profile, arch, simulator) == builds[-1]
            scons(platform, arch, profile, simulator, f"generate_bundle={'yes' if last else 'no'}", *options)
        shutil.copy2(products / f"godot_{platform}.zip", out / f"{platform}.zip")
        return

    for profile in PROFILES:
        name = f"godot.{platform}.template_{profile}.{variant}"
        if platform == "web":
            threads, dlink = "nothreads" not in variant, "dlink" in variant
            scons(platform, "wasm32", profile, f"threads={'yes' if threads else 'no'}",
                  f"dlink_enabled={'yes' if dlink else 'no'}", *options)
            suffix = ("" if threads else ".nothreads") + (".dlink" if dlink else "")
            shutil.copy2(products / f"godot.web.template_{profile}.wasm32{suffix}.zip",
                         out / f"web{WEB[variant]}_{profile}.zip")
            continue
        scons(platform, variant, profile, *options)
        if platform == "linuxbsd":
            shutil.copy2(products / name, out / f"linux_{profile}.{variant}")
        elif platform == "windows":
            shutil.copy2(products / f"{name}.exe", out / f"windows_{profile}_{variant}.exe")
            shutil.copy2(products / f"{name}.console.exe", out / f"windows_{profile}_{variant}_console.exe")
        elif platform == "macos":
            shutil.copy2(products / name, out / f"godot_macos_{profile}.{variant}")
    if platform == "android":
        # Gradle combines the libraries of every ABI in the pack step.
        shutil.copytree(build.ENGINE / "platform/android/java/lib/libs", out / "android", dirs_exist_ok=True)


def add(archive, name, data, executable=False, compress=True):
    # Artifact downloads drop Unix modes, so set them here.
    info = zipfile.ZipInfo(name, (1980, 1, 1, 0, 0, 0))
    info.create_system = 3
    info.external_attr = (0o100755 if executable else 0o100644) << 16
    info.compress_type = zipfile.ZIP_DEFLATED if compress else zipfile.ZIP_STORED
    archive.writestr(info, data)


def pack_macos(stage, path):
    source = build.ENGINE / "misc/dist"
    with zipfile.ZipFile(path, "w") as archive:
        for file in sorted((source / "macos_template.app").rglob("*")):
            if file.is_file():
                add(archive, file.relative_to(source).as_posix(), file.read_bytes())
        for profile in PROFILES:
            for arch in TARGETS["macos"]:
                name = f"godot_macos_{profile}.{arch}"
                add(archive, f"macos_template.app/Contents/MacOS/{name}", (stage / name).read_bytes(), True)


def pack_android(stage, out):
    libs = build.ENGINE / "platform/android/java/lib/libs"
    shutil.rmtree(libs, ignore_errors=True)
    shutil.copytree(stage / "android", libs)
    for profile in PROFILES:
        for abi in ANDROID_ABIS:
            if not (libs / profile / abi / "libgodot_android.so").is_file():
                raise RuntimeError(f"No {profile} Android library for {abi}")
    # Gradle looks for scons while it configures the project. This task does not run it.
    subprocess.run(["bash", "gradlew", "--no-daemon", "generateGodotTemplates"],
                   cwd=build.ENGINE / "platform/android/java", check=True,
                   env=dict(os.environ, PATH=f"{build.BIN}{os.pathsep}{os.environ['PATH']}"))
    for name in ("android_debug.apk", "android_release.apk", "android_source.zip"):
        shutil.copy2(build.ENGINE / "bin" / name, out / name)
    # The Gradle project in a game folder can outlive the installed templates.
    with zipfile.ZipFile(out / "android_source.zip", "a") as archive:
        add(archive, MARKER, library_abi().encode())
    for profile in PROFILES:
        with zipfile.ZipFile(out / f"android_{profile}.apk") as apk:
            missing = {f"lib/{abi}/libgodot_android.so" for abi in ANDROID_ABIS} - set(apk.namelist())
        if missing:
            raise RuntimeError(f"android_{profile}.apk lacks {sorted(missing)}")


def library_abi():
    header = (build.ROOT / "modules/godot_llvm/library.h").read_text(encoding="utf-8")
    return re.search(r'#define GODOT_LLVM_LIBRARY_ABI "([^"]+)"', header)[1] + "\n"


def version():
    values = {}
    exec((build.ENGINE / "version.py").read_text(encoding="utf-8"), values)
    number = [values["major"], values["minor"]] + ([values["patch"]] if values["patch"] else [])
    return ".".join(map(str, number)) + f".{values['status']}{values['module_config']}"


def pack(stage, tpz):
    pack_macos(stage, stage / "macos.zip")
    pack_android(stage, stage)
    shutil.copy2(build.ENGINE / "thirdparty/icu4c/icudt_godot.dat", stage)
    (stage / "version.txt").write_text(version() + "\n", encoding="utf-8", newline="\n")
    (stage / MARKER).write_text(library_abi(), encoding="utf-8", newline="\n")
    missing = sorted(name for name in EXPECTED if not (stage / name).is_file())
    if missing:
        raise RuntimeError(f"Missing templates: {', '.join(missing)}")
    with zipfile.ZipFile(tpz, "w") as archive:
        for name in sorted(EXPECTED):
            add(archive, f"templates/{name}", (stage / name).read_bytes(), name.startswith("linux_"),
                not name.endswith((".zip", ".apk")))
    with tpz.open("rb") as stream:
        print(f"{hashlib.file_digest(stream, 'sha256').hexdigest()}  {tpz} ({tpz.stat().st_size >> 20} MiB)")


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    commands = parser.add_subparsers(dest="command", required=True)
    one = commands.add_parser("build", help="compile the templates of one target")
    one.add_argument("platform", choices=TARGETS)
    one.add_argument("variant", help="architecture, or the Web build: " + ", ".join(WEB))
    one.add_argument("output", type=Path)
    one.add_argument("--scons", nargs=argparse.REMAINDER, default=[], help="extra build flags")
    everything = commands.add_parser("pack", help="package the compiled templates of all targets")
    everything.add_argument("stage", type=Path, help="directory with the output of every build")
    everything.add_argument("tpz", type=Path)
    args = parser.parse_args()
    if args.command == "build" and args.variant not in TARGETS[args.platform]:
        parser.error(f"{args.platform} supports {', '.join(TARGETS[args.platform])}")
    build.prepare()
    if args.command == "pack":
        pack(args.stage.resolve(), args.tpz.resolve())
        return
    output = args.output.resolve()
    output.mkdir(parents=True, exist_ok=True)
    compile_target(args.platform, args.variant, output, args.scons)


if __name__ == "__main__":
    main()
