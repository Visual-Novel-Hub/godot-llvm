#!/usr/bin/env python3
"""Build a project-specific Web template and export with the existing Web preset."""
import argparse
import json
import os
from pathlib import Path
import subprocess
import tempfile
import zipfile

import build


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("editor", type=Path)
    parser.add_argument("project", type=Path)
    parser.add_argument("output", type=Path, help="directory for index.html, Wasm and PCK")
    parser.add_argument("--preset", default="Web")
    parser.add_argument("--generated", type=Path, help="override the godot-llvm generated directory")
    parser.add_argument("--runtime", action="store_true", help="export headless and convert shaders at runtime")
    parser.add_argument("--webgpu-method", choices=("mobile", "forward_plus"),
                        help="override the WebGPU renderer for this export only (default: project settings)")
    parser.add_argument("--scons", nargs=argparse.REMAINDER, default=[], help="extra template build flags")
    args = parser.parse_args()
    project, output = args.project.resolve(), args.output.resolve()
    options = build.preset_options(project, args.preset, "Web", "variant/thread_support", "variant/extensions_support")
    threads = options.get("variant/thread_support", False)
    extensions = options.get("variant/extensions_support", False)
    mode = "threads" if threads else "nothreads"
    generated = args.generated.resolve() if args.generated else project / ".godot/godot-llvm"
    objects = generated / "web/wasm32" / mode / "release"
    editor = [args.editor.resolve(), "--path", project]
    headless = [*editor, "--headless"]
    build.prepare()
    output.mkdir(parents=True, exist_ok=True)
    subprocess.run([*headless, "--import"], check=True)
    with tempfile.TemporaryDirectory(dir=build.OUT) as tmp:
        subprocess.run([*headless, "--export-pack", args.preset, Path(tmp) / "game.pck"], check=True)

    build.build(*args.scons, "platform=web", "arch=wasm32", "target=template_release",
                f"threads={'yes' if threads else 'no'}", f"dlink_enabled={'yes' if extensions else 'no'}",
                f"godot_llvm_generated={objects}")
    suffix = ("" if threads else ".nothreads") + (".dlink" if extensions else "")
    template = build.ENGINE / "bin" / f"godot.web.template_release.wasm32{suffix}.zip"
    with zipfile.ZipFile(template) as archive:
        manifest = json.loads(archive.read("godot.manifest.json"))
    if not manifest["webgpu"] or manifest["threads"] != threads or manifest["dlink"] != extensions:
        raise RuntimeError(f"Incompatible WebGPU template {template}")
    env = dict(os.environ, GODOT_LLVM_WEB_TEMPLATE=str(template),
               GODOT_LLVM_WEB_METHOD=args.webgpu_method or "")
    export_editor = headless if args.runtime else editor
    if args.webgpu_method and not args.runtime:
        # Bake the variants used by the selected renderer on the browser side.
        export_editor = [*editor, "--rendering-method", args.webgpu_method]
    html = output / "index.html"
    subprocess.run([*export_editor, "--export-release", args.preset, html],
                   env=env, check=True)
    print(html)


if __name__ == "__main__":
    main()
