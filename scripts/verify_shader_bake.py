#!/usr/bin/env python3
"""Exercise cold, repeated and repaired Android Vulkan bakes and host drawing."""
import argparse
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile
import zipfile

from build import OUT, ROOT


def export(editor, driver, game, label, **options):
    log = game.parent / f"{label}.log"
    archive = game.parent / f"{label}.zip"
    print(f"Testing Vulkan export with {driver}. Log at {log}", flush=True)
    with log.open("wb") as stream:
        subprocess.run([editor, "--editor", "--path", game, "--verbose", "--minimized", "--single-window",
                        "--quit-after", "5000", "--audio-driver", "Dummy", "--rendering-method", "forward_plus",
                        "--rendering-driver", driver], stdout=stream, stderr=subprocess.STDOUT, check=True,
                       env=dict(os.environ, GODOT_LLVM_BAKE_TEST=str(archive),
                                GODOT_LLVM_BAKE_REPEAT=str(int(label != "editor")), **options), timeout=600)
    text = log.read_text(errors="replace")
    if "ERROR:" in text or "BAKE_TEST export end 0" not in text:
        raise RuntimeError(f"Bake failed, see {log}")
    trace = text.split("BAKE_TEST export start", 1)[1].split("BAKE_TEST export end", 1)[0]
    if re.search(r"godot-llvm shader .* (fallback|rejected)", trace):
        raise RuntimeError(f"MLIR failed to compile a stage during the bake, see {log}")
    return text, read_shaders(archive)


def read_shaders(archive):
    root = ".godot/shader_cache/"
    with zipfile.ZipFile(archive) as project:
        shaders = {name[len(root):]: project.read(name) for name in project.namelist()
                   if name.startswith(root) and name.endswith(".vulkan.cache")}
    return shaders


def verify_linked(editor, driver, game, expected):
    # Compile the game script from the CLI. The editor plugin must not be
    # reloaded by AOT while its own export callback is on the stack.
    settings = game / "project.godot"
    settings.write_text(settings.read_text().replace("export/enabled=false", "export/enabled=true"))
    (game / "export_presets.cfg").write_text('''[preset.0]
name="Android"
platform="Android"
export_filter="all_resources"
include_filter=""
exclude_filter="addons/draw/*"

[preset.0.options]
shader_baker/enabled=true
architectures/arm64-v8a=true
architectures/armeabi-v7a=false
gradle_build/use_gradle_build=false
''')
    # A previous non-AOT bake could hide a missing group.
    shutil.rmtree(game / ".godot/exported")
    log = game.parent / "linked.log"
    archive = game.parent / "linked.zip"
    with log.open("wb") as stream:
        subprocess.run([editor, "--path", game, "--verbose", "--audio-driver", "Dummy",
                        "--rendering-method", "forward_plus", "--rendering-driver", driver,
                        "--export-pack", "Android", archive], stdout=stream, stderr=subprocess.STDOUT,
                       check=True, timeout=600)
    text = log.read_text(errors="replace")
    if "ERROR:" in text or re.search(r"godot-llvm shader .* (fallback|rejected)", text):
        raise RuntimeError(f"AOT bake failed, see {log}")
    if read_shaders(archive) != expected or not list((game / ".godot/godot-llvm/android").rglob("godot_llvm.objects")):
        raise RuntimeError(f"Expected identical shaders and AOT objects, see {log}")
    print("Scripted particle and canvas materials survived script edits and AOT export.")


def verify_moltenvk(editor, driver, work, platform):
    # The editor may run on Metal, or on another system. The target platform
    # alone decides whether MoltenVK will translate the baked SPIR-V.
    game = work / f"moltenvk-{platform}"
    shutil.copytree(ROOT / "tests/shader_bake", game, ignore=shutil.ignore_patterns(".godot"))
    with (game / "project.godot").open("a") as settings:
        settings.write(f'rendering_device/driver.{platform.lower()}="vulkan"\n')
    options = {"macOS": 'binary_format/architecture="arm64"', "iOS": 'application/app_store_team_id="TEST"'}[platform]
    (game / "export_presets.cfg").write_text(f'''[preset.0]
name="Apple"
platform="{platform}"
export_filter="all_resources"
include_filter=""
exclude_filter="addons/draw/*"

[preset.0.options]
shader_baker/enabled=true
application/bundle_identifier="org.example.bake"
{options}
''')
    log = work / f"moltenvk-{platform}.log"
    archive = work / f"moltenvk-{platform}.zip"
    env = dict(os.environ, GODOT_LLVM_SHADER_IR="on", GODOT_LLVM_SHADER_TRACE="1", GODOT_LLVM_OPT_LEVEL="2")
    with log.open("wb") as stream:
        subprocess.run([editor, "--path", game, "--verbose", "--audio-driver", "Dummy",
                        "--rendering-method", "forward_plus", "--rendering-driver", driver,
                        "--export-pack", "Apple", archive], stdout=stream, stderr=subprocess.STDOUT,
                       check=True, env=env, timeout=600)
    text = log.read_text(errors="replace")
    baked = read_shaders(archive)
    folds = [int(count) for count in re.findall(r" select=(\d+) moltenvk=1 ", text)]
    if "ERROR:" in text or not baked or len(folds) < len(baked) or any(folds):
        raise RuntimeError(f"Expected {platform} shaders with their branches, see {log}")
    print(f"Kept the branches in {len(folds)} {platform} stages for MoltenVK.")


def verify_profile(editor, driver, game, shaders):
    profile = game.parent / "test.prof"
    training, trained = export(editor, driver, game, "training", GODOT_LLVM_PROFILE_GENERATE="1",
                               GODOT_LLVM_PROFILE_OUT=str(profile))
    with zipfile.ZipFile(game.parent / "editor.zip") as original, zipfile.ZipFile(game.parent / "training.zip") as test:
        key = ".godot/shader_cache/vulkan.compiler"
        if not original.read(key).startswith(b"[godot-llvm/mlir-"):
            raise RuntimeError("The Android archive is missing the MLIR compiler key")
        if trained != shaders or test.read(key) != original.read(key):
            raise RuntimeError("Training changed the baked groups or compiler key")
    trace = training.split("BAKE_TEST export start", 1)[1].split("BAKE_TEST export end", 1)[0]
    if "direct vulkan1.3" not in trace or "direct vulkan1.1" in trace or "moltenvk=1" in trace:
        raise RuntimeError("Expected Vulkan 1.3 for every Android shader stage")
    if "Shader baker: reused" in training or not Path(str(profile) + ".shaders").stat().st_size:
        raise RuntimeError("Training must bypass reuse and record a profile")
    text, used = export(editor, driver, game, "profile", GODOT_LLVM_PROFILE_USE=str(profile))
    trace = text.split("BAKE_TEST export start", 1)[1].split("BAKE_TEST export end", 1)[0]
    if len(used) != len(shaders) or "binds=0 " not in trace:
        raise RuntimeError("Expected MLIR compilation of unbound variants during profile use")
    text, warm = export(editor, driver, game, "profile-warm", GODOT_LLVM_PROFILE_USE=str(profile))
    if warm != used or f"reused {len(used)} Vulkan groups, compiled 0 variants." not in text:
        raise RuntimeError("Profiled export was not reusable")
    print("Training preserved the groups. Profile use needed no fallback.")


def verify(editor, driver, profile=False):
    OUT.mkdir(exist_ok=True)
    work = Path(tempfile.mkdtemp(prefix="shader-bake-", dir=OUT))
    # Regenerating editor help instantiates temporary sky and mesh materials.
    # Do that in a headless, empty project so the cold and warm bakes see the
    # same set of live renderer versions, even on a fresh editor installation.
    blank = work / "blank"
    blank.mkdir()
    (blank / "project.godot").write_text("config_version=5\n")
    with (work / "initialize.log").open("wb") as stream:
        subprocess.run([editor, "--headless", "--path", blank, "--import", "--verbose"],
                       stdout=stream, stderr=subprocess.STDOUT, check=True, timeout=300)
    game = work / "game"
    log = work / "editor.log"
    shutil.copytree(ROOT / "tests/shader_bake", game, ignore=shutil.ignore_patterns(".godot"))
    script = game / "runtime_materials.gd"
    script.write_text('''extends Node
const SOURCE := "shader_type canvas_item; void fragment() { COLOR.r = UV.y * 0.375; }"
func build():
    var shader := Shader.new()
    if visible_at_start():
        shader.code = SOURCE
    var particles := ParticleProcessMaterial.new()
    particles.emission_shape = ParticleProcessMaterial.EMISSION_SHAPE_BOX
    particles.turbulence_enabled = true
    particles.alpha_curve = CurveTexture.new()
    return [shader, particles]

func visible_at_start():
    return true
''')
    text, shaders = export(editor, driver, game, "editor")
    end = text.find("BAKE_TEST export end 0")
    baked = re.search(r"Shader baker: baking '(CanvasShaderRD/[0-9a-f]{64}/([0-9a-f]{40})[.]vulkan.cache)'"
                      r" from res://visible.gdshader", text)
    if not baked or baked.start() >= end or "BAKE_TEST correct after export 384/384" not in text[end:]:
        raise RuntimeError(f"Bake or retained shader readback failed, see {log}")
    start = text.index("BAKE_TEST export start")
    if "Shader cache miss for SceneForwardClusteredShaderRD/" in text[start:end]:
        raise RuntimeError(f"Vulkan feature selection compiled extra Forward+ groups for the host, see {log}")
    request = re.search(rf"Shader cache miss for CanvasShaderRD/[0-9a-f]{{64}}/{baked[2]}\b", text)
    if not request or request.start() < end:
        raise RuntimeError(f"Expected first host compilation after export, see {log}")
    if not shaders.get(baked[1]):
        raise RuntimeError("The Android canvas shader is empty")
    for kind in ("CanvasShaderRD", "ParticlesShaderRD"):
        match = re.search(rf"Shader baker: baking '({kind}/[^']+)' from res://runtime_materials.gd", text)
        if not match or not shaders.get(match[1]):
            raise RuntimeError(f"Missing {kind} from the exported script, see {log}")
    fsr = [path for path in shaders if path.startswith("FsrUpscaleShaderRD/")]
    if len({path.split("/")[-2] for path in fsr}) != 2:
        raise RuntimeError(f"Expected two FSR 1 precision groups, got {fsr}")
    print("Vulkan bake contains both FSR 1 groups. Retained material matched 384/384 pixels.")

    cold = re.search(r"reused 0 Vulkan groups, compiled ([1-9]\d*) variants\.", text[start:end])
    if not cold:
        raise RuntimeError(f"Expected a cold Vulkan bake, see {log}")

    def check_repeat(label, expected, variants, reference=shaders):
        output, repeated = export(editor, driver, game, label)
        if repeated != reference or f"reused {expected} Vulkan groups, compiled {variants} variants." not in output:
            raise RuntimeError(f"Unexpected cache reuse or changed bytes, see {work / (label + '.log')}")

    check_repeat("warm", len(shaders), 0)
    # Keep the original size so a length-only check would accept this broken group.
    cache, = (game / ".godot/exported").glob("*/shader_baker/Android/vulkan")
    damaged = cache / fsr[0]
    data = bytearray(damaged.read_bytes())
    data[-1] ^= 1
    damaged.write_bytes(data)
    check_repeat("repair", len(shaders) - 1, 1)
    if damaged.read_bytes() != shaders[fsr[0]]:
        raise RuntimeError("The damaged group was not repaired on disk")
    print(f"Reused {len(shaders)} groups. Repaired one corrupt FSR 1 group.")

    # A broken index invalidates ownership information for every group.
    # A full resource walk must restore the exact output, including materials.
    index = cache / "groups.sha256"
    data = index.read_bytes()
    index.write_bytes((b"1" if data.startswith(b"0") else b"0") + data[1:])
    check_repeat("bad-index", 0, int(cold[1]))
    check_repeat("recovered", len(shaders), 0)
    print("Rebuilt the damaged index and reused the recovered groups.")
    if profile:
        verify_profile(editor, driver, game, shaders)

    # This shader is also referenced by an unchanged material and scene.
    # Their cached resource customizations must not retain an obsolete group.
    source = game / "visible.gdshader"
    include = game / "axis.gdshaderinc"
    include.write_text("float axis(vec2 uv) { return uv.y; }\n")
    source.write_text(source.read_text().replace("void fragment()", '#include "axis.gdshaderinc"\nvoid fragment()')
                      .replace("UV.x < edge", "axis(UV) < edge"))
    old, previous = baked[1], shaders
    for label in ("edited", "include-edit"):
        if label == "include-edit":
            include.write_text("float axis(vec2 uv) { return uv.x; }\n")
        output, edited = export(editor, driver, game, label)
        new = edited.keys() - previous.keys()
        if (previous.keys() - edited.keys() != {old} or len(new) != 1 or edited[next(iter(new))] == previous[old]
                or f"reused {len(shaders) - 1} Vulkan groups," not in output):
            raise RuntimeError(f"Expected a single group replacement, see {work / (label + '.log')}")
        if any(edited[name] != data for name, data in previous.items() if name != old):
            raise RuntimeError("Editing one shader changed an unrelated group")
        old, previous = next(iter(new)), edited
    check_repeat("edited-warm", len(previous), 0, previous)
    print("Replaced one shared shader after editing its source and then its include.")
    script.write_text(script.read_text().replace("0.375", "0.625"))
    _, changed = export(editor, driver, game, "script-edit")
    removed = previous.keys() - changed.keys()
    if len(removed) != 1 or not next(iter(removed)).startswith("CanvasShaderRD/") or len(changed) != len(previous):
        raise RuntimeError("Expected the script edit to replace just the inline canvas shader")
    check_repeat("script-warm", len(changed), 0, changed)
    verify_linked(editor, driver, game, changed)
    for platform in ("macOS", "iOS"):
        verify_moltenvk(editor, driver, work, platform)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("editor", type=Path)
    parser.add_argument("--driver", choices=["metal", "vulkan"], default="metal" if sys.platform == "darwin" else "vulkan")
    parser.add_argument("--profile", action="store_true", help="Check MLIR profile training, use and reuse")
    args = parser.parse_args()
    if args.profile:
        os.environ.update(GODOT_LLVM_SHADER_IR="on", GODOT_LLVM_SHADER_TRACE="1",
                          GODOT_LLVM_PROFILE_GENERATE="0", GODOT_LLVM_PROFILE_USE="")
    verify(args.editor.resolve(), args.driver, args.profile)
