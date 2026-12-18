#!/usr/bin/env python3
"""Exercise the headless GLSL baker and the Compatibility renderer in a graphics session."""
import argparse
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile
import zipfile

ROOT = Path(__file__).resolve().parents[1]
CACHE = ".godot/godot-llvm/gles3/1"


def check(editor, work, angle=False):
    game = shutil.copytree(ROOT / "tests/compatibility", work / "game",
                           ignore=shutil.ignore_patterns(".godot", "*.uid"))
    desktop = {"darwin": "macOS", "win32": "Windows Desktop"}.get(sys.platform, "Linux")
    # ANGLE and WebGL 2 both use GLSL ES 300 without the half-float polyfill.
    runtime = "Web" if angle else desktop
    driver = "opengl3_angle" if angle else "opengl3"
    presets = [desktop, "Android", "iOS", "Web"]
    (game / "export_presets.cfg").write_text("".join(
        f'''[preset.{n}]
name="{name}"
platform="{name}"
export_filter="all_resources"
include_filter=""
exclude_filter=""
[preset.{n}.options]
godot_llvm/compatibility_shaders=true
''' for n, name in enumerate(presets)))

    def run(label, *args, enabled=True, capture=None, profile=None):
        env = dict(os.environ, GODOT_LLVM_SHADER_IR="on" if enabled else "off",
                   GODOT_LLVM_SHADER_TRACE="1")
        env.pop("GODOT_LLVM_GLES3_CAPTURE", None)
        env.pop("GODOT_LLVM_GLES3_PROFILE", None)
        if capture:
            env["GODOT_LLVM_GLES3_CAPTURE"] = str(capture)
        if profile:
            env["GODOT_LLVM_GLES3_PROFILE"] = str(profile)
        log = work / (label + ".log")
        with log.open("wb") as output:
            result = subprocess.run([editor, "--verbose", "--audio-driver", "Dummy", *args],
                                    cwd=work, env=env, stdout=output, stderr=subprocess.STDOUT, timeout=120)
        text = log.read_text(encoding="utf-8", errors="replace")
        if result.returncode or "SCRIPT ERROR:" in text or "ERROR:" in text:
            raise RuntimeError(f"Godot failed, see {log}")
        return text

    run("import", "--headless", "--path", game, "--import")
    for preset in presets:
        pack = work / (preset + ".zip")
        text = run(preset, "--headless", "--path", game, "--export-pack", preset, pack)
        keys = re.findall(r"GLES3 baked res://tint.gdshader ([0-9a-f]{64})", text)
        if not keys or "direct vulkan1.3" not in text:
            raise RuntimeError(f"Missing MLIR stages or canvas pairs for {preset}")
        with zipfile.ZipFile(pack) as z:
            assert len(z.read(CACHE + ".digest")) == 64
            pairs = [p for p in z.namelist() if p.startswith(CACHE + "/")]
            version = b"#version 330\n" if preset == desktop else b"#version 300 es\n"
            for path in pairs:
                vertex, fragment = z.read(path).split(b"\n// fragment\n")
                for stage in (vertex, fragment):
                    assert stage.startswith(version) and b"godotLoose" not in stage, path
            assert any(b"uniform MaterialUniforms" in z.read(CACHE + "/" + k) for k in keys)
            assert any(b"uniform vec2 pixel_size;" in z.read(k) for k in pairs)
            for material in ("surface", "sky", "particles", "blit", "external"):
                assert f"GLES3 baked res://{material}.gdshader " in text, material
            assert any(b"uniform bool clear;" in z.read(k) for k in pairs)
            assert any(b"uniform AreaLightData" in z.read(k) and b"uniform OmniLightData" in z.read(k)
                       and b"uniform SpotLightData" in z.read(k) for k in pairs)
            if preset != desktop:
                assert any(b"samplerExternalOES m_movie;" in z.read(k) for k in pairs)
            print(preset, len(pairs), "GLSL pairs")
        if preset == runtime:
            runtime_keys = keys

    def draw(label, path, enabled=True, capture=None):
        text = run(label, "--main-pack", path, "--rendering-method", "gl_compatibility",
                   "--rendering-driver", driver, "--quit-after", "10", enabled=enabled, capture=capture)
        match = re.search(r"Compatibility readback ([0-9a-f]{64})", text)
        if not match:
            raise RuntimeError(f"Readback failed, see {work / (label + '.log')}")
        return match[1], text

    pack = work / (runtime + ".zip")
    profile = work / "profile"
    profile.mkdir()
    reference, text = draw("stock", pack, enabled=False, capture=profile)
    assert "GLES3 loaded" not in text
    baked, text = draw("baked", pack)
    assert baked == reference and "driver rejected" not in text
    key = next(k for k in runtime_keys if "GLES3 loaded CanvasShaderGLES3 " + k in text)
    # Replay the engine's exact dynamic variants, including scene specializations.
    captured = {p.stem for p in profile.glob("*.glsl")}
    assert captured
    profiled = work / "profiled.zip"
    run("profile", "--headless", "--path", game, "--export-pack", runtime, profiled, profile=profile)
    pixels, text = draw("replay", profiled)
    loaded = set(re.findall(r"GLES3 loaded \w+ ([0-9a-f]{64})", text))
    assert "GLES3 loaded SceneShaderGLES3" in text
    assert captured <= loaded and pixels == reference, captured - loaded
    print(len(captured), "captured programs replayed")
    # Force both a stage compilation failure and a program link failure.
    for label in ("compile", "link", "missing"):
        broken = work / (label + ".zip")
        with zipfile.ZipFile(pack) as source, zipfile.ZipFile(broken, "w") as target:
            for path in source.namelist():
                data = source.read(path)
                if path == CACHE + "/" + key:
                    if label == "missing":
                        continue
                    version = b"#version 300 es\nprecision highp float;\n" if angle else b"#version 330\n"
                    fragment = b"invalid GLSL" if label == "compile" else (
                        version + b"in vec4 uv_interp; out vec4 col; void main(){col=uv_interp;}")
                    data = data.split(b"\n// fragment\n")[0] + b"\n// fragment\n" + fragment
                target.writestr(path, data)
        pixels, text = draw(label, broken)
        assert reference == pixels, label
        assert ("GLES3 driver rejected " + key in text) == (label != "missing"), label

    disabled = work / "disabled.zip"
    run("disabled", "--headless", "--path", game, "--export-pack", desktop, disabled, enabled=False)
    with zipfile.ZipFile(disabled) as z:
        assert not any(path.startswith(CACHE) for path in z.namelist())
    presets_file = game / "export_presets.cfg"
    presets_file.write_text(presets_file.read_text().replace("compatibility_shaders=true", "compatibility_shaders=false"))
    opt_out = work / "opt-out.zip"
    run("opt-out", "--headless", "--path", game, "--export-pack", desktop, opt_out)
    with zipfile.ZipFile(opt_out) as z:
        assert not any(path.startswith(CACHE) for path in z.namelist())
    print("Baked, original and fallback pixels match", reference)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("editor", type=Path)
    parser.add_argument("--angle", action="store_true", help="Draw the Web pack with ANGLE instead of desktop OpenGL")
    args = parser.parse_args()
    base = ROOT / "target"
    base.mkdir(exist_ok=True)
    check(args.editor.resolve(), Path(tempfile.mkdtemp(prefix="compatibility-", dir=base)), args.angle)
