# Android

Build one native library per Android ABI. Gradle combines the libraries into a template.
The desktop editor uses the template to package the game.

The automated tests check ARM64 and x86-64 object files. Run the final APK on your device to check game behavior.
The export plugin has no iOS target.

## Graphics drivers

Use Vulkan for Mobile or Forward+. Use OpenGL ES 3 for Compatibility.
Check `rendering/renderer/rendering_method.mobile` before export.
Keep `vulkan=yes` for RenderingDevice and `opengl3=yes` for Compatibility.
The desktop editor can use a different [graphics driver](gpu.md#platforms-and-drivers).

To bake Vulkan shaders with the [experimental compiler](development.md#compile-shader-stages-with-llvm),
enable `shader_baker/enabled` in the Android preset and export with a graphical editor.
Use a template built with the same patches. The exporter includes `vulkan.compiler`
in the shader cache so the template can reproduce the editor's group hashes.
The baker also processes standalone shader resources used by scripts. If a
script creates a material at runtime, include a saved material with the same
shader options in the export. For particle materials, match the emission shape,
enabled effects and assigned curve or ramp types.

To check the cache, add `--verbose` to a test export's extra command-line
arguments. Capture the game's logcat output on its first launch, then run
`python3 scripts/verify_shader_cache.py game.apk startup.log`. The check compares
the packaged Vulkan groups with the hashes reported by the running renderer.
It reports requests for versions absent from the APK separately.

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
