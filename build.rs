// Build the freestanding frame operations with the same LLVM as inkwell.
// No target SDK, C++ runtime, or compiler is required on the player's device.
use std::{env, path::PathBuf, process::Command};

fn main() {
    println!("cargo:rerun-if-changed=src/frame.cpp");
    println!("cargo:rerun-if-changed=modules/godot_llvm/swiss.h");
    println!("cargo:rerun-if-env-changed=LLVM_SYS_231_PREFIX");
    println!("cargo:rerun-if-env-changed=GODOT_LLVM_CLANG");
    let clang = env::var_os("GODOT_LLVM_CLANG")
        .map(PathBuf::from)
        .unwrap_or_else(|| {
            let config = env::var_os("LLVM_SYS_231_PREFIX")
                .map(|dir| PathBuf::from(dir).join("bin/llvm-config"))
                .unwrap_or_else(|| "llvm-config".into());
            let bin = Command::new(config)
                .arg("--bindir")
                .output()
                .expect("LLVM 23 llvm-config");
            PathBuf::from(String::from_utf8(bin.stdout).unwrap().trim()).join("clang++")
        });
    let version = Command::new(&clang)
        .arg("--version")
        .output()
        .expect("cannot query Clang version");
    assert!(
        version.status.success()
            && String::from_utf8_lossy(&version.stdout).contains("clang version 23."),
        "frame bitcode requires Clang 23, check GODOT_LLVM_CLANG or LLVM_SYS_231_PREFIX"
    );
    let out = PathBuf::from(env::var_os("OUT_DIR").unwrap());
    for (name, triple) in [
        ("apple_arm", "arm64-apple-macosx13.0"),
        ("apple_x86", "x86_64-apple-macosx11.0"),
        ("ios_arm", "arm64-apple-ios15.0"),
        ("ios_sim_arm", "arm64-apple-ios15.0-simulator"),
        ("android_arm", "aarch64-linux-android24"),
        ("android_x86", "x86_64-linux-android24"),
        ("linux_arm", "aarch64-unknown-linux-gnu"),
        ("linux_x86", "x86_64-unknown-linux-gnu"),
        ("windows_arm", "aarch64-pc-windows-msvc"),
        ("windows_x86", "x86_64-pc-windows-msvc"),
        ("web", "wasm32-unknown-emscripten"),
    ] {
        let status = Command::new(&clang)
            .args([
                "-target",
                triple,
                "-std=c++17",
                "-ffreestanding",
                "-nostdinc",
                "-fno-exceptions",
                "-fno-rtti",
                "-fno-strict-aliasing",
                "-fno-stack-protector",
                "-O1",
                "-emit-llvm",
                "-c",
                "src/frame.cpp",
                "-o",
            ])
            .arg(out.join(format!("{name}.bc")))
            .status()
            .expect("install Clang 23 alongside LLVM or set GODOT_LLVM_CLANG");
        assert!(
            status.success(),
            "cannot build frame operations for {triple}"
        );
    }
}
