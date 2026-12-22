#!/usr/bin/env python3
"""Export the sample game with only the release downloads and start it.

The first form installs a TPZ into an empty profile, exports for every platform
and starts the game of this host. The project keeps its AOT settings, and the
user's own templates and editor settings are not touched. The second form starts
the Linux or Android games that another host exported.
"""
import argparse
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import time
import zipfile

from build import ROOT

MARKER = "GODOT_LLVM_PASS 343 11 4"
PACKAGE = "org.godotllvm.smoke"
WINDOWS = """
[preset.6]
name="Windows"
platform="Windows Desktop"
runnable=false
export_filter="all_resources"
include_filter=""
exclude_filter=""
script_export_mode=1

[preset.6.options]
binary_format/architecture="x86_64"
debug/export_console_wrapper=2
"""
# Preset, exported file, template and the library with the compiled scripts.
GAMES = (
    ("macOS", "game.zip", "macos.zip", "libgodot_llvm.template_{}.arm64.dylib"),
    ("Linux", "game.x86_64", "linux_{}.x86_64", "libgodot_llvm.template_{}.x86_64.so"),
    ("Windows", "game.exe", "windows_{}_x86_64.exe", "godot_llvm.template_{}.x86_64.dll"),
    ("Android", "game.apk", "android_{}.apk", "lib/x86_64/libgodot_llvm.template_{}.x86_64.so"),
    # Browsers get GDScript on the VM from the shared templates.
    ("Web", "index.html", "web_nothreads_{}.zip", None),
    ("Web Threads", "index.html", "web_{}.zip", None),
)


def run(*command, env=None, timeout=600):
    result = subprocess.run(command, env=env, timeout=timeout, text=True, encoding="utf-8", errors="replace",
                            stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    if result.returncode:
        raise RuntimeError(f"{command[0]} failed with {result.returncode}\n{result.stdout[-4000:]}")
    return result.stdout


def install(tpz, home):
    with zipfile.ZipFile(tpz) as archive:
        version = archive.read("templates/version.txt").decode().strip()
        # EditorPaths uses these layouts on macOS, Linux and Windows.
        data = {"darwin": "Library/Application Support/Godot", "win32": "Godot"}.get(sys.platform, ".local/share/godot")
        folder = home / data / "export_templates" / version
        folder.mkdir(parents=True)
        for info in archive.infolist():
            target = folder / Path(info.filename).name
            target.write_bytes(archive.read(info))
            target.chmod(info.external_attr >> 16 & 0o777)
        return {Path(name).name for name in archive.namelist()}


def start(name, command, env=None):
    env = dict(os.environ if env is None else env, GODOT_LLVM_TRACE="1")
    log = run(str(command), "--headless", "--quit-after", "60", env=env, timeout=120)
    native = log.count("godot-llvm returned")
    if MARKER not in log or not native:
        raise RuntimeError(f"{name} game did not finish with native functions\n{log[-4000:]}")
    print(f"{name}: started, {native} native calls", flush=True)


def export_all(editor, tpz, work, games):
    home = work / "home"
    templates = install(tpz, home)
    env = {key: value for key, value in os.environ.items() if not key.startswith(("GODOT_LLVM_", "XDG_"))}
    env.update(HOME=str(home), APPDATA=str(home), LOCALAPPDATA=str(home / "Local"))
    project = work / "project"
    shutil.copytree(ROOT / "tests/project", project, ignore=shutil.ignore_patterns(".godot"))
    presets = project / "export_presets.cfg"
    text = presets.read_text(encoding="utf-8")
    for old, new in (
            ('binary_format/architecture="arm64"\n',
             f'binary_format/architecture="arm64"\napplication/bundle_identifier="{PACKAGE}"\ncodesign/codesign=1\n'),
            ('gradle_build/min_sdk="24"\n', f'package/unique_name="{PACKAGE}"\n')):
        if old not in text:
            raise RuntimeError(f"The sample presets lack {old.strip()}")
        text = text.replace(old, new, 1)
    presets.write_text(text + WINDOWS, encoding="utf-8")
    command = [str(editor), "--headless", "--path", str(project)]
    run(*command, "--import", env=env)
    for preset, file, template, library in GAMES:
        for profile in ("debug", "release"):
            if template.format(profile) not in templates:
                raise RuntimeError(f"The TPZ lacks {template.format(profile)}")
            if preset == "Android" and profile == "release":
                continue  # Needs a release key.
            output = games / f"{preset}-{profile}" / file
            output.parent.mkdir(parents=True)
            log = run(*command, f"--export-{profile}", preset, str(output), env=env)
            if not output.is_file() or "SCRIPT ERROR" in log:
                raise RuntimeError(f"{preset} {profile} export failed\n{log[-4000:]}")
            if library:
                name = library.format(profile)
                if file.endswith((".zip", ".apk")):
                    with zipfile.ZipFile(output) as archive:
                        found = any(entry.endswith(name) for entry in archive.namelist())
                else:
                    found = (output.parent / name).is_file()
                if not found:
                    raise RuntimeError(f"{preset} {profile} export lacks {name}\n{log[-4000:]}")
            title = f"{preset} {profile}"
            print(f"{title}: exported", flush=True)
            if preset == "macOS" and sys.platform == "darwin":
                app = work / f"{preset}-{profile}"
                run("ditto", "-x", "-k", str(output), str(app))
                start(title, next(app.glob("*.app/Contents/MacOS/*")), env)
            elif preset == "Linux" and sys.platform == "linux":
                start(title, output, env)
            elif preset == "Windows" and sys.platform == "win32":
                start(title, output.with_name("game.console.exe"), env)


def start_linux(games):
    for profile in ("debug", "release"):
        game = games / f"Linux-{profile}" / "game.x86_64"
        game.chmod(0o755)  # Artifacts drop Unix modes.
        start(f"Linux {profile}", game.resolve())


def start_android(games):
    tools = Path(os.environ["ANDROID_HOME"])
    adb = str(tools / "platform-tools/adb")
    output = tempfile.TemporaryFile("w+", encoding="utf-8", errors="replace")
    emulator = subprocess.Popen([tools / "emulator/emulator", "-avd", "game", "-no-window", "-no-audio", "-no-boot-anim",
                                 "-no-snapshot", "-gpu", "swiftshader_indirect"], stdout=output, stderr=subprocess.STDOUT)
    try:
        deadline = time.monotonic() + 600
        # adb fails until the device is online.
        while subprocess.run([adb, "shell", "getprop sys.boot_completed"], capture_output=True, text=True,
                             timeout=60).stdout.strip() != "1":
            if emulator.poll() is not None or time.monotonic() > deadline:
                output.seek(0)
                raise RuntimeError(f"The emulator did not boot, exit code {emulator.poll()}\n{output.read()[-4000:]}")
            time.sleep(3)
        run(adb, "install", str(games / "Android-debug/game.apk"))
        # The first boot still changes system resources. That recreates the activity, and Godot quits.
        run(adb, "shell", "am", "wait-for-broadcast-idle", timeout=600)
        run(adb, "logcat", "-c")
        run(adb, "shell", "am", "start", "-W", "-a", "android.intent.action.MAIN", "-c", "android.intent.category.LAUNCHER",
            "-n", f"{PACKAGE}/com.godot.game.GodotAppLauncher")
        deadline = time.monotonic() + 180
        while True:
            log = run(adb, "logcat", "-d")
            # The pack holds no script source. Only native functions can print this.
            if MARKER in log:
                print("Android debug: started")
                return
            if time.monotonic() > deadline:
                (games / "logcat.txt").write_text(log, encoding="utf-8")
                lines = [line for line in log.splitlines() if "godot" in line.lower() or "DEBUG" in line or "AndroidRuntime" in line]
                raise RuntimeError("The Android game did not finish\n" + "\n".join(lines[-80:]))
            time.sleep(3)
    finally:
        emulator.terminate()


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("editor", type=Path, nargs="?")
    parser.add_argument("tpz", type=Path, nargs="?")
    parser.add_argument("--games", type=Path, help="keep the exported games in this new directory")
    parser.add_argument("--start", nargs=2, metavar=("PLATFORM", "GAMES"), help="start exported linux or android games")
    args = parser.parse_args()
    if args.start:
        {"linux": start_linux, "android": start_android}[args.start[0]](Path(args.start[1]))
        return
    if not args.editor or not args.tpz:
        parser.error("give an editor and a TPZ")
    with tempfile.TemporaryDirectory() as tmp:
        work = Path(tmp).resolve()
        export_all(args.editor.resolve(), args.tpz.resolve(), work, args.games.resolve() if args.games else work / "games")


if __name__ == "__main__":
    main()
