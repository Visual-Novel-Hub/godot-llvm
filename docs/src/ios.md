# iOS

> The [release templates](install.md#export-a-game-with-the-downloads-only) need only Xcode and run GDScript on the VM.
> Follow this page for native GDScript.

Build an Xcode project on macOS with Xcode and the iOS SDK installed.
Use a [source-built editor](build-from-source.md) from the same checkout as the templates.
Follow [Prepare your project](project.md) to set `editor`, `project` and `out`.
The sample project includes an `iOS` preset.

## Choose a target

| Target | LLVM target | Graphics drivers |
|---|---|---|
| iPhone and iPad | `arm64-apple-ios15.0` | Metal for Mobile and Forward+, OpenGL ES 3 for Compatibility |
| Simulator on Apple Silicon | `arm64-apple-ios15.0-simulator` | OpenGL ES 3 for Compatibility |

Both targets use ARM64. Each requires its own Mach-O objects and Godot library.
The helper packages both libraries in one XCFramework. Set `godot_llvm/ios_simulator=false`
in the preset to build only for devices. Intel simulators are unsupported.

For your own project, create an iOS export preset. Set a bundle identifier and a minimum
iOS version of 15.0 or later. Set an application icon and enable ETC2/ASTC import in
**Project Settings → Rendering → Textures → VRAM Compression**.

For the simulator, set `rendering/renderer/rendering_method.mobile` to `gl_compatibility`.
This setting also applies to devices that use the same pack. To test Mobile or
Forward+ on a physical device, export a separate pack with that renderer selected.
The [Compatibility shader baker](gpu.md#bake-compatibility-shaders) emits GLSL ES 300
for both targets when enabled in the editor.

## Export the Xcode project

Use the default `generic` CPU for distribution. The exporter rejects `native` because
a Mac and an iPhone can support different ARM64 instructions.

```sh
unset GODOT_LLVM_FEATURES
python3 scripts/export_ios.py "$editor" "$project" "$out/ios" \
  --preset iOS --name Game --scons -j8
```

Choose a dedicated output directory outside the game. Regenerating the project can
overwrite changes you made in Xcode. Use `--debug` for a debug template. If you changed
the generated directory, pass `--generated "$gen"`. Put both options before `--scons`.

The helper imports assets, exports the scripts, builds the selected templates and
exports `Game.xcodeproj` and `Game.pck` together. It supplies the temporary template
through `GODOT_LLVM_IOS_TEMPLATE` for the final export only. The project can be
generated without an Apple Team ID. No signed IPA is produced.

The [manifests](settings.md#export-files) are under
`$gen/ios/arm64/{device,simulator}/{release,debug}`. SCons rejects objects for the
wrong platform. If the scripts or compilation settings change between exports,
rerun the helper to regenerate the libraries and pack together.

## Check the build

Build the release project without signing to check the device link.

```sh
xcodebuild -project "$out/ios/Game.xcodeproj" -scheme Game \
  -configuration Release -destination 'generic/platform=iOS' \
  -derivedDataPath "$out/ios/DerivedData" ARCHS=arm64 \
  CODE_SIGNING_ALLOWED=NO CODE_SIGNING_REQUIRED=NO build
```

Use `-destination 'generic/platform=iOS Simulator'` to check the simulator link.
Use `-configuration Debug` after a debug export.

With one ARM64 simulator booted, install and launch the simulator build.
These commands use the sample project's bundle identifier and the release configuration.

```sh
app="$out/ios/DerivedData/Build/Products/Release-iphonesimulator/Game.app"
xcrun simctl install booted "$app"
bundle=org.godotllvm.smoke
data=$(xcrun simctl get_app_container booted "$bundle" data)
log="$data/Documents/test-$$.log"
xcrun simctl launch --terminate-running-process booted "$bundle" \
  --audio-driver Dummy --verbose --log-file "$log"
tail -F "$log"
```

Look for `Compatibility` and `GODOT_LLVM_PASS 343 11 4` in the sample log.
Press Control-C to stop following the log. The `Dummy` audio driver silences this launch.
For your own game, use its bundle identifier and check the first playable scene.

To run on a device, open the project in Xcode, select your signing team and device,
then choose **Product → Run** with the matching configuration. For simulator testing,
install the corresponding runtime in Xcode and select an ARM64 simulator.
Check the startup log for the active renderer. If it reports `Apple Software Renderer`,
the CPU draws the scene. Use that run to check startup, navigation and script behavior.
Measure frame times and check Metal effects on a physical device.
