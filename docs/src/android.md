# Android

> **Using the [release templates](install.md#export-a-game-with-the-downloads-only)?** Export the APK from the editor. It runs GDScript as
> native code. You need the JDK and the Android SDK, but no NDK or compiler. Skip the numbered steps on this page. They link a template for one game.

Build one native library per Android ABI. Gradle combines the libraries into a template.
The desktop editor uses the template to package the game.

The automated tests check ARM64 and x86-64 object files. Run the final APK on your device to check game behavior.

## Graphics drivers

Use Vulkan for Mobile or Forward+. Use OpenGL ES 3 for Compatibility.
Check `rendering/renderer/rendering_method.mobile` before export.
Keep `vulkan=yes` for RenderingDevice and `opengl3=yes` for Compatibility.
The desktop editor can use a different [graphics driver](gpu.md#platforms-and-drivers).

For Compatibility, an MLIR editor with OpenGL support can [bake GLSL ES 300](gpu.md#bake-compatibility-shaders).
Set the mobile renderer to `gl_compatibility` and keep `godot_llvm/compatibility_shaders`
enabled in the preset. The driver compiles the shaders on the device.

### Bake Vulkan shaders

The experimental [shader compiler](shaders.md) uses MLIR to bake Vulkan shaders.

1. Build the editor with `vulkan=yes`.
2. Enable `shader_baker/enabled` in the Android preset.
3. Export in a graphics session.

On Apple Silicon, `metal=yes vulkan=yes use_volk=yes` allows a Metal editor to bake Vulkan shaders.

Native Vulkan devices need Vulkan 1.3 by default. For Vulkan 1.1 or 1.2 devices, [select an earlier target](gpu.md#select-the-vulkan-target)
in the project settings before baking. Devices below the selected version switch to Compatibility at startup while
`rendering/rendering_device/fallback_to_opengl3` stays enabled. They compile Godot's GLSL at runtime and lose compute effects.

Use a template built with the same patches. The exporter includes `vulkan.compiler`
in the shader cache so the template can reproduce the editor's group hashes.

For Forward+, the baker uses the preset's sky reflection settings for the scene,
volumetric fog and SDFGI shaders. FSR 1 has separate groups for devices with
and without half-float support. A Vulkan export includes both groups and the
template selects one at startup. Rebuild the editor and template together when
upgrading from a build that used one FSR 1 group.

When baking for Vulkan, the editor can read a new material's source without
compiling the same material for the host. Selecting extra shader groups for the
target leaves the editor's renderer settings unchanged. The first local draw or validity
check still compiles its host variants. Canvas materials created by the baker
upload the latest parameters on their first local draw.

To test this with a full editor,
run `python3 scripts/verify_shader_bake.py /path/to/editor --driver metal`
or select `--driver vulkan`. The test first initializes editor help in an
empty headless project so its temporary materials do not affect the results.
It then exports a small Android ZIP, checks both
FSR 1 groups and renders the retained material before and after parameter changes.

The test then repeats the export, damages one cached group and checks the repair.
A corrupt index must trigger a full bake and restore the original output.
Editing a shader shared by a scene and a material or its include should
replace just one group in this test.
The next export should reuse every group, including the edited shader.

Add `--profile` with an MLIR editor to test training and reuse on the next export.
This also tests compilation of unused variants with the resulting profile.

Keep the project's `.godot/exported` directory between exports to reuse baked
Vulkan shaders.

The editor checks the resource list, compiler settings, built-in
includes, target versions and the SHA-256 digest of each group. When it sees a
shader again, it also checks which variants are enabled. The index records
which files use each group.

After a shader edit or cache corruption the editor
revisits those files and reuses the groups that still match. Changing a
`.gdshaderinc` file triggers another resource scan. Groups whose expanded
source remains the same can still be reused. A missing or damaged index
forces a full bake.

Run the export with `--verbose` and look for `Shader baker: reused` to see the
number of groups reused and variants compiled. Profile training and shader
dumps bypass this reuse. Training still exports the compiler key and both
FSR 1 groups.

The Vulkan baker processes standalone shaders and scans exported GDScript
files without executing them. It recognizes direct assignments to `shader.code`
from a string literal or a class constant that starts with `shader_type`.
For a local `ParticleProcessMaterial.new()`, it checks assignments in the same
block for the emission shape, turbulence, color ramps and common curves.
It uses placeholder textures to select the program. The game supplies the
actual curves, ramps and uniform values when it runs.

For shaders assembled from multiple strings, other particle options or
settings that depend on runtime conditions, include a saved material for
each required variant. Check the device log after exercising those effects.

The Vulkan driver passes MLIR stages directly to Vulkan. Re-SPIRV can fail
while inlining these modules, even when they pass SPIR-V validation.
The driver still specializes the pipeline and can optimize glslang stages
in the same program. Rebuild Android templates as well as the editor.

To check the cache, add `--verbose` to a test export's extra command-line
arguments. Capture the game's logcat output on its first start, then run
`python3 scripts/verify_shader_cache.py game.apk startup.log`. The check compares
the packaged Vulkan groups with the hashes reported by the running renderer.
It reports requests for versions absent from the APK separately.

Pass `--require-complete` to fail on any miss or Vulkan pipeline creation
error in the recorded workload.
Use `--glslang` when checking a reference export made with `GODOT_LLVM_SHADER_IR=off`.
Start with fresh app data on a test device so the user cache cannot hide a missing version.

Check the driver and renderer in the device log after installation.
Test compute results and storage formats on the device.
Use [Web instructions](web.md) for a game in an Android browser.

## 1. Prepare the SDK and preset

Use the [desktop editor and shell variables](project.md).
Set `JAVA_HOME` to JDK 17. Set `ANDROID_HOME` to your Android SDK.
Configure the Java and Android SDK paths in the editor under **Editor Settings → Export → Android**.

The bundled Godot version specifies these packages in `platform/android/java/app/config.gradle`.
With Android command-line tools on your path, install them with `sdkmanager`.

```sh
sdkmanager "platform-tools" "platforms;android-36" "build-tools;36.1.0" "ndk;29.0.14206865"
```

For the sample preset, select `arm64-v8a` and `x86_64`. Set `gradle_build/min_sdk` to `24`.
For an APK with a custom template, leave `gradle_build/use_gradle_build` off.
The Gradle command below builds the template separately.

| Preset ABI | SCons `arch` and export folder | Common use |
|---|---|---|
| `arm64-v8a` | `arm64` | 64-bit ARM phone |
| `x86_64` | `x86_64` | x86-64 emulator |
| `armeabi-v7a` | `arm32` | 32-bit ARM |
| `x86` | `x86_32` | 32-bit x86 |

## 2. Export once and link each ABI

```sh
mkdir -p "$out/android"
"$editor" --headless --path "$project" --export-pack Android "$out/android/game.pck"
(
  set -e
  for arch in arm64 x86_64; do
    python3 scripts/build.py platform=android arch="$arch" target=template_release \
      ndk_platform=android-24 godot_llvm_generated="$gen/android/$arch/release"
  done
)
```

Adjust the loop for your selected ABIs. The API suffix must equal the preset minimum, at least 24.
Check the build output for each ABI before you run Gradle.
SCons puts `libgodot_android.so` in `$engine/platform/android/java/lib/libs/release/<ABI>/`.
Use a clean engine directory if it contains libraries from another game.

## 3. Package an APK

```sh
(cd "$engine/platform/android/java" && ./gradlew generateGodotTemplates)
unzip -l "$engine/bin/android_release.apk" | grep libgodot_android.so
```

Check that the template contains the expected ABIs. Set `custom_template/release` in the Android preset to the absolute path of this APK.
Use the game's release signing configuration. Keep credentials outside version control.
Save the preset without changing the scripts or target options.

```sh
"$editor" --headless --path "$project" --export-release Android "$out/android/game.apk"
unzip -l "$out/android/game.apk" | grep libgodot_android.so
"$ANDROID_HOME/build-tools/36.1.0/apksigner" verify "$out/android/game.apk"
```

Install the final `game.apk` on a test device. Start the game and check `adb logcat` for script errors or a fingerprint error.
The APK in `$engine/bin` is only the template.

## Gradle projects and app bundles

For an AAB, enable Gradle export in Godot. Select AAB as the export format.
Use `$engine/bin/android_source.zip` as `gradle_build/android_source_template`.
Install the custom Android build template in the game. Check that the release AAR contains the new native libraries.
Preserve existing Android project changes when you update the template.

Export to `"$out/android/game.aab"` with the same preset and release signing settings.
Check the ABIs inside the bundle. A custom APK path applies only to the non-Gradle export.
