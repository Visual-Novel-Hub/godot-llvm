//! Small target-specific runtime modules. Never link host addresses or
//! import an incompatible data layout when exporting to a different CPU.
use crate::Result;
use inkwell::{
    memory_buffer::MemoryBuffer,
    module::{Linkage, Module},
};

pub fn bitcode(m: &Module<'_>) -> Option<&'static [u8]> {
    let triple = m.get_triple();
    let t = triple.as_str().to_str().ok()?;
    if t == "wasm32-unknown-emscripten" {
        return Some(include_bytes!(concat!(env!("OUT_DIR"), "/web.bc")));
    }
    let arm = t.starts_with("arm64-") || t.starts_with("aarch64-");
    if !arm && !t.starts_with("x86_64-") {
        return None;
    }
    macro_rules! select {
        ($platform:literal) => {
            if arm {
                include_bytes!(concat!(env!("OUT_DIR"), "/", $platform, "_arm.bc")).as_slice()
            } else {
                include_bytes!(concat!(env!("OUT_DIR"), "/", $platform, "_x86.bc")).as_slice()
            }
        };
    }
    Some(if arm && t.contains("-apple-ios") {
        if t.ends_with("-simulator") {
            include_bytes!(concat!(env!("OUT_DIR"), "/ios_sim_arm.bc")).as_slice()
        } else {
            include_bytes!(concat!(env!("OUT_DIR"), "/ios_arm.bc")).as_slice()
        }
    } else if t.contains("apple") {
        select!("apple")
    } else if t.contains("android") {
        select!("android")
    } else if t.contains("windows") {
        select!("windows")
    } else if t.contains("linux") {
        select!("linux")
    } else {
        return None;
    })
}

pub fn link(m: &Module<'_>) -> Result<()> {
    let Some(bytes) = bitcode(m) else {
        return Ok(());
    };
    let buf = MemoryBuffer::create_from_memory_range_copy(bytes, "frame");
    let runtime = Module::parse_bitcode_from_buffer(&buf, m.get_context())?;
    // Inkwell cannot wrap bN as a BasicTypeEnum. Keep it confined to
    // a pointer-only helper, parsed in the same context as the frame.
    let payload =
        m.get_context()
            .create_module_from_ir(MemoryBuffer::create_from_memory_range_copy(
                include_bytes!("payload.ll"),
                "payload",
            ))?;
    payload.set_triple(&runtime.get_triple());
    payload.set_data_layout(&runtime.get_data_layout());
    runtime.link_in_module(payload)?;
    runtime.set_triple(&m.get_triple());
    runtime.set_data_layout(&m.get_data_layout());
    // These functions contain only portable integer/vector IR. Clang adds
    // CPU defaults (e.g. apple-m1) that prevent LLVM 23 from inlining into
    // a generic export. Let the project's TargetMachine select features.
    for f in runtime.get_functions() {
        for key in ["target-cpu", "target-features", "tune-cpu"] {
            f.remove_string_attribute(inkwell::attributes::AttributeLoc::Function, key);
        }
    }
    m.link_in_module(runtime)?;
    for name in [
        "payload", "assign", "reset", "truth", "publish", "lookup", "copy", "iterate", "range",
        "length", "size",
    ] {
        if let Some(f) = m.get_function(&format!("godot_llvm_inline_{name}")) {
            f.set_linkage(Linkage::Internal);
        }
    }
    Ok(())
}
