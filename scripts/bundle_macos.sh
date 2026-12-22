#!/usr/bin/env bash
# Make a self-contained Godot.app from an editor built with generate_bundle=yes.
# Usage: scripts/bundle_macos.sh <engine directory> <new output directory>
set -euo pipefail
engine=$1 dist=$2
llvm=${LLVM_SYS_231_PREFIX:-$(brew --prefix llvm@23)}
lld=$(brew --prefix lld@23)
spirv=$(brew --prefix spirv-tools)
app=$dist/Godot.app/Contents
mkdir "$dist"
cp -R "$engine/bin/godot_macos_editor.app" "$dist/Godot.app"
# The editor looks for the shader tools and the linker next to its executable.
tools=(wgsl_convert_cli godot-llvm-shader.macos.editor.arm64 spirv-opt spirv-val lld)
cp "$engine/bin/wgsl_convert_cli" "$engine/bin/godot-llvm-shader.macos.editor.arm64" \
  "$spirv/bin/spirv-opt" "$spirv/bin/spirv-val" "$lld/bin/lld" "$app/MacOS/"
chmod u+w "$app"/MacOS/*
worker=$app/MacOS/godot-llvm-shader.macos.editor.arm64
# dylibbundler rewrites all rpaths of a file to the same path, which dyld rejects.
install_name_tool -delete_rpath @executable_path "$app/MacOS/Godot" 2>/dev/null || true
for path in @executable_path @executable_path/../Frameworks; do
  install_name_tool -delete_rpath "$path" "$worker" 2>/dev/null || true
done
arguments=(-x "$app/MacOS/Godot")
for tool in "${tools[@]}"; do arguments+=(-x "$app/MacOS/$tool"); done
dylibbundler -b -cd "${arguments[@]}" -s "$spirv/lib" -s "$lld/lib" -s "$llvm/lib" \
  -d "$app/Frameworks" -p @executable_path/../Frameworks/ </dev/null
install_name_tool -add_rpath @executable_path "$app/MacOS/Godot"
cp "$llvm/LICENSE.TXT" "$app/Resources/LLVM-LICENSE.txt"
cp "$spirv/LICENSE" "$app/Resources/SPIRV-Tools-LICENSE.txt"
cp "$(brew --prefix z3)/LICENSE.txt" "$app/Resources/Z3-LICENSE.txt"
cp "$(brew --prefix zstd)/LICENSE" "$app/Resources/Zstd-LICENSE.txt"
plutil -replace LSMinimumSystemVersionByArchitecture.arm64 -string 26.0 "$app/Info.plist"
for file in "$app"/Frameworks/*.dylib "${tools[@]/#/$app/MacOS/}"; do codesign --force --sign - "$file"; done
codesign --force --sign - --entitlements "$engine/misc/dist/macos/editor.entitlements" "$dist/Godot.app"
codesign --verify --deep --strict "$dist/Godot.app"
if otool -L "$app"/MacOS/* "$app"/Frameworks/* | grep -F "$(brew --prefix)"; then
  echo 'The app still needs Homebrew libraries' >&2
  exit 1
fi
# The editor silently starts two tools per shader when this worker does not reply with its version.
if [[ $("$worker" </dev/null | xxd -p) != 01000000 ]]; then
  echo 'The shader worker does not start' >&2
  exit 1
fi
