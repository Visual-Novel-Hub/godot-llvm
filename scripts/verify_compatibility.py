#!/usr/bin/env python3
"""Exercise the headless GLSL baker and the Compatibility renderer in a graphics session."""
import argparse
from compression import zstd
import hashlib
import os
from pathlib import Path
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import zipfile

ROOT = Path(__file__).resolve().parents[1]
CACHE = ".godot/godot-llvm/gles3/2.bin"


def unpack(data):
    """Read the layout documented at ShaderGLES3::BAKE_FILE."""
    magic, digest, blocks, count = struct.unpack_from("<4s32sII", data)
    assert magic == b"GLP2" and digest == hashlib.sha256(data[36:]).digest()
    sizes = [struct.unpack_from("<II", data, 44 + 8 * n) for n in range(blocks)]
    index = 44 + 8 * blocks
    offset = index + 52 * count
    text = []
    for packed, raw in sizes:
        text.append(zstd.decompress(data[offset:offset + packed]))
        assert len(text[-1]) == raw
        offset += packed
    assert offset == len(data)
    pairs = {}
    for n in range(count):
        key, block, vs, vs_size, fs, fs_size = struct.unpack_from("<32s5I", data, index + 52 * n)
        pairs[key.hex()] = text[block][vs:vs + vs_size], text[block][fs:fs + fs_size]
    assert len(pairs) == count
    return pairs


def repack(pairs):
    text = b"".join(vertex + fragment for vertex, fragment in pairs.values())
    block = zstd.compress(text)
    index = b""
    offset = 0
    for key, (vertex, fragment) in pairs.items():
        middle = offset + len(vertex)
        index += struct.pack("<32s5I", bytes.fromhex(key), 0, offset, len(vertex), middle, len(fragment))
        offset = middle + len(fragment)
    body = struct.pack("<IIII", 1, len(pairs), len(block), len(text)) + index + block
    return b"GLP2" + hashlib.sha256(body).digest() + body


def rewrite(source, target, change):
    with zipfile.ZipFile(source) as old, zipfile.ZipFile(target, "w") as new:
        for path in old.namelist():
            data = old.read(path)
            new.writestr(path, change(data) if path == CACHE else data)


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
            packed = z.read(CACHE)
            pairs = unpack(packed)
            stages = [stage for pair in pairs.values() for stage in pair]
            # Variants of one material must share a compressed block.
            assert len(packed) * 8 < sum(map(len, stages)), (len(packed), sum(map(len, stages)))
            version = b"#version 330\n" if preset == desktop else b"#version 300 es\n"
            for stage in stages:
                assert stage.startswith(version) and b"godotLoose" not in stage
            # The project has no 2D lights.
            assert "common variants without 2D lights" in text and len(keys) == 5, len(keys)
            assert not any(b"uniform LightData" in stage for stage in stages)
            assert any(b"uniform MaterialUniforms" in stage for k in keys for stage in pairs[k])
            assert any(b"uniform vec2 pixel_size;" in stage for stage in stages)
            for material in ("surface", "sky", "particles", "blit", "external"):
                assert f"GLES3 baked res://{material}.gdshader " in text, material
            assert any(b"uniform bool clear;" in stage for stage in stages)
            assert any(b"uniform AreaLightData" in stage and b"uniform OmniLightData" in stage
                       and b"uniform SpotLightData" in stage for stage in stages)
            if preset != desktop:
                assert any(b"samplerExternalOES m_movie;" in stage for stage in stages)
            print(preset, len(pairs), "GLSL pairs in", len(packed), "bytes")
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
    text = run("profile", "--headless", "--path", game, "--export-pack", runtime, profiled, profile=profile)
    assert "recorded variants" in text
    with zipfile.ZipFile(profiled) as z:
        recorded = unpack(z.read(CACHE))
    # Lit canvas programs are packed for both sizes of the light buffer.
    lit = {p.stem for p in profile.glob("*.glsl") if "#define MAX_LIGHTS " in p.read_text(encoding="utf-8")
           and p.read_text(encoding="utf-8").startswith("CanvasShaderGLES3")}
    assert captured <= set(recorded) and len(recorded) == len(captured) + len(lit)
    pixels, text = draw("replay", profiled)
    loaded = set(re.findall(r"GLES3 loaded \w+ ([0-9a-f]{64})", text))
    assert "GLES3 loaded SceneShaderGLES3" in text
    assert captured <= loaded and pixels == reference, captured - loaded
    print(len(captured), "captured programs replayed")
    # Force both a stage compilation failure and a program link failure.
    for label in ("compile", "link", "missing"):
        broken = work / (label + ".zip")

        def replace(data):
            pairs = unpack(data)
            vertex, _ = pairs.pop(key)
            if label != "missing":
                version = b"#version 300 es\nprecision highp float;\n" if angle else b"#version 330\n"
                pairs[key] = vertex, b"invalid GLSL" if label == "compile" else (
                    version + b"in vec4 uv_interp; out vec4 col; void main(){col=uv_interp;}")
            return repack(pairs)

        rewrite(pack, broken, replace)
        pixels, text = draw(label, broken)
        assert reference == pixels, label
        assert ("GLES3 driver rejected " + key in text) == (label != "missing"), label
    # Damage the file itself: a short file fails at startup, bad blocks on use.
    for label, change in (("truncated", lambda data: data[:-1]), ("header", lambda data: data[:20]),
                          ("damaged", lambda data: data[:44 + 8 * struct.unpack_from("<I", data, 36)[0]
                                                         + 52 * struct.unpack_from("<I", data, 40)[0]]
                           + bytes(len(data) - 44 - 8 * struct.unpack_from("<I", data, 36)[0]
                                   - 52 * struct.unpack_from("<I", data, 40)[0]))):
        broken = work / (label + ".zip")
        rewrite(pack, broken, change)
        pixels, text = draw(label, broken)
        assert pixels == reference and "using original GLSL" in text and "GLES3 loaded" not in text, label

    # A light in any exported script brings back the lit variants.
    lights = game / "lights.gd"
    lights.write_text("extends PointLight2D\n")
    text = run("lights", "--headless", "--path", game, "--export-pack", runtime, work / "lights.zip")
    assert "common variants, " in text and len(re.findall(r"GLES3 baked res://tint.gdshader ", text)) == 25
    lights.unlink()

    disabled = work / "disabled.zip"
    run("disabled", "--headless", "--path", game, "--export-pack", desktop, disabled, enabled=False)
    with zipfile.ZipFile(disabled) as z:
        assert not any(path == CACHE for path in z.namelist())
    presets_file = game / "export_presets.cfg"
    presets_file.write_text(presets_file.read_text().replace("compatibility_shaders=true", "compatibility_shaders=false"))
    opt_out = work / "opt-out.zip"
    run("opt-out", "--headless", "--path", game, "--export-pack", desktop, opt_out)
    with zipfile.ZipFile(opt_out) as z:
        assert not any(path == CACHE for path in z.namelist())
    print("Baked, original and fallback pixels match", reference)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("editor", type=Path)
    parser.add_argument("--angle", action="store_true", help="Draw the Web pack with ANGLE instead of desktop OpenGL")
    args = parser.parse_args()
    base = ROOT / "target"
    base.mkdir(exist_ok=True)
    check(args.editor.resolve(), Path(tempfile.mkdtemp(prefix="compatibility-", dir=base)), args.angle)
