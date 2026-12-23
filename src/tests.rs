use super::*;
use function::{BOOL, CONSTANT, INT, PARAMETER, TEMPORARY};
use std::fs;

#[test]
fn shared_optimization_levels() {
    assert_eq!(parse_opt_level(""), 3);
    for level in 0..=3 {
        assert_eq!(parse_opt_level(&level.to_string()), level);
        assert_eq!(parse_opt_level(&format!("O{level}")), level);
    }
    for invalid in ["4", "-1", "O", "fast"] {
        assert_eq!(parse_opt_level(invalid), -1);
    }
}

#[test]
fn lto_settings() {
    for value in ["", "0", "off"] {
        assert_eq!(Lto::parse(value), Lto::Off);
    }
    for value in ["1", "on", "full"] {
        assert_eq!(Lto::parse(value), Lto::Full);
    }
    assert_eq!(Lto::parse("thin"), Lto::Thin);
    assert_eq!(Lto::parse("other"), Lto::Invalid);
}

#[test]
fn thin_lto_inlines_across_objects_without_exporting_a_second_definition() {
    use inkwell::memory_buffer::MemoryBuffer;
    let session = session(c"x86_64-unknown-linux-gnu", 1);
    let e = unsafe { &*session.0 };
    let machine = e.machine.as_ref().unwrap();
    let mut project = lto::ThinProject::default();
    let caller = path("thin-caller");
    let callee = path("thin-callee");
    for (file, ir) in [
        (
            &caller,
            "declare i64 @leaf(i64)\ndefine i64 @caller() { %v = call i64 @leaf(i64 3)\nret i64 %v }",
        ),
        (
            &callee,
            "define i64 @leaf(i64 %v) { %r = add i64 %v, 4\nret i64 %r }",
        ),
    ] {
        let c = Context::create();
        let m = c
            .create_module_from_ir(MemoryBuffer::create_from_memory_range_copy(
                ir.as_bytes(),
                "test",
            ))
            .unwrap();
        m.set_triple(&machine.get_triple());
        m.set_data_layout(&machine.get_target_data().get_data_layout());
        optimize(machine, &m, true, 3, e.fast_math, "thinlto-pre-link").unwrap();
        project.add(&m, file.to_str().unwrap().into()).unwrap();
    }
    project.emit(machine, 3).unwrap();
    for (file, owns_leaf) in [(caller, false), (callee, true)] {
        let file = file.to_str().unwrap();
        let object = fs::read(file).unwrap();
        fs::remove_file(file).unwrap();
        assert_eq!(object.windows(4).any(|s| s == b"leaf"), owns_leaf);
        assert_eq!(object.windows(6).any(|s| s == b"caller"), !owns_leaf);
    }
}

struct Session(*mut Export);
impl Drop for Session {
    fn drop(&mut self) {
        godot_llvm_end_export(self.0)
    }
}

fn session(triple: &CStr, release: u32) -> Session {
    Session(godot_llvm_begin_export(
        triple.as_ptr(),
        c"generic".as_ptr(),
        c"".as_ptr(),
        1,
        release,
    ))
}

fn path(label: &str) -> CString {
    c_string(
        std::env::temp_dir()
            .join(format!("godot-llvm-{}-{label}.o", std::process::id()))
            .to_string_lossy(),
    )
}
const ARG: Address = Address {
    kind: PARAMETER,
    index: 3,
    ty: INT,
};
const TMP: Address = Address {
    kind: TEMPORARY,
    index: 0,
    ty: INT,
};
const ONE: Address = Address {
    kind: CONSTANT,
    index: 0,
    ty: INT,
};

#[test]
fn nested_rejection_keeps_outer_function_and_first_diagnostic() {
    for profile in 0..=1 {
        let session = session(c"aarch64-linux-android24", profile);
        let e = session.0;
        assert_eq!(godot_llvm_begin_script(e, c"nested.gd".as_ptr()), 0);
        assert_eq!(
            godot_llvm_begin_function(e, c"godot_llvm_fn_outer".as_ptr(), INT),
            0
        );
        godot_llvm_parameter(e, ARG);
        godot_llvm_declare(e, TMP);
        godot_llvm_constant(e, 0, INT, 1);
        godot_llvm_binary(e, TMP, 6, ARG, ONE);
        godot_llvm_begin_function(e, c"godot_llvm_fn_inner".as_ptr(), INT);
        godot_llvm_line(e, 17);
        godot_llvm_vm_only(e, c"unknown_event".as_ptr());
        godot_llvm_line(e, 19);
        godot_llvm_vm_only(e, c"unreachable".as_ptr());
        assert_eq!(godot_llvm_finish_function(e), 1);
        assert_eq!(godot_llvm_error_line(e), 17);
        assert_eq!(
            input(godot_llvm_message(e)).ok().as_deref(),
            Some("unknown_event")
        );
        godot_llvm_assign(e, ARG, TMP);
        godot_llvm_pop_temporary(e);
        let flag = Address { ty: BOOL, ..TMP };
        godot_llvm_declare(e, flag);
        godot_llvm_binary(e, flag, 2, ARG, ONE);
        godot_llvm_if_begin(e, flag);
        godot_llvm_return_value(e, ONE);
        godot_llvm_if_end(e);
        godot_llvm_return_value(e, ARG);
        assert_eq!(godot_llvm_finish_function(e), 0);
        let file = path("nested");
        assert_eq!(godot_llvm_finish_script(e, file.as_ptr()), 0);
        assert_eq!(
            input(godot_llvm_symbols(e)).ok().as_deref(),
            Some("godot_llvm_fn_outer")
        );
        let file = file.to_str().unwrap();
        assert_eq!(&fs::read(file).unwrap()[..4], b"\x7fELF");
        fs::remove_file(file).unwrap();
    }
}

#[test]
fn unsupported_script_publishes_neither_path_nor_object() {
    let session = session(c"x86_64-unknown-linux-gnu", 1);
    let e = session.0;
    godot_llvm_begin_script(e, c"vm".as_ptr());
    for reason in [c"unknown_event", c"other_unknown_event"] {
        godot_llvm_begin_function(e, c"godot_llvm_fn_unsupported".as_ptr(), INT);
        godot_llvm_parameter(e, ARG);
        godot_llvm_vm_only(e, reason.as_ptr());
        assert_eq!(godot_llvm_finish_function(e), 1);
    }
    let file = path("vm");
    assert_eq!(godot_llvm_finish_script(e, file.as_ptr()), 0);
    assert!(!Path::new(file.to_str().unwrap()).exists());
    for ptr in [godot_llvm_message(e), godot_llvm_symbols(e)] {
        assert_eq!(input(ptr).ok().as_deref(), Some(""));
    }
}

#[test]
fn emission_failure_is_sticky_and_does_not_publish() {
    let session = session(c"x86_64-pc-windows-msvc", 0);
    let e = session.0;
    godot_llvm_begin_script(e, c"test".as_ptr());
    godot_llvm_begin_function(e, c"godot_llvm_fn_identity".as_ptr(), INT);
    godot_llvm_parameter(e, ARG);
    godot_llvm_return_value(e, ARG);
    assert_eq!(godot_llvm_finish_function(e), 0);
    let missing = c_string(format!("{}/missing.obj", path("absent").to_str().unwrap()));
    assert_eq!(godot_llvm_finish_script(e, missing.as_ptr()), -1);
    assert_eq!(godot_llvm_begin_script(e, c"next".as_ptr()), -1);
    assert_eq!(input(godot_llvm_symbols(e)).ok().as_deref(), Some(""));
}

#[test]
fn invalid_target_and_aborted_exports_can_be_freed() {
    let invalid = session(c"unknown-unknown-unknown", 0);
    assert_eq!(godot_llvm_begin_script(invalid.0, c"test".as_ptr()), -1);
    let open = session(c"arm64-apple-macosx13.0", 0);
    godot_llvm_begin_script(open.0, c"test".as_ptr());
    godot_llvm_begin_function(open.0, c"godot_llvm_fn_abort".as_ptr(), INT);
    godot_llvm_while_condition(open.0);
}

#[test]
fn variant_body_keeps_continuations_across_loop_iterations() {
    for profile in 0..=1 {
        let session = session(c"x86_64-unknown-linux-gnu", profile);
        let e = session.0;
        godot_llvm_begin_script(e, c"async.gd".as_ptr());
        godot_llvm_begin_function(e, c"godot_llvm_fn_async".as_ptr(), 0);
        let emit = |name: &CStr, fixed: &[u32]| {
            assert_eq!(
                godot_llvm_emit(
                    e,
                    name.as_ptr(),
                    fixed.as_ptr(),
                    fixed.len() as u32,
                    std::ptr::null(),
                    -1
                ),
                0
            );
        };
        let control = |action: &CStr| {
            assert_eq!(godot_llvm_control(e, action.as_ptr(), 0x40000004), 0);
        };
        control(c"loop");
        emit(c"truth", &[0x50000003]);
        control(c"body");
        emit(c"await", &[0x40000004, 0x50000003]);
        control(c"await");
        control(c"endloop");
        assert_eq!(godot_llvm_finish_function(e), 0);
        assert_eq!(godot_llvm_uses_frame(e), 1);
        let file = path("coroutine");
        assert_eq!(godot_llvm_finish_script(e, file.as_ptr()), 0);
        let file = file.to_str().unwrap();
        let data = fs::read(file).unwrap();
        for symbol in ["godot_llvm_rt_await", "godot_llvm_rt_resume"] {
            assert!(data.windows(symbol.len()).any(|w| w == symbol.as_bytes()));
        }
        fs::remove_file(file).unwrap();
    }
}

#[test]
fn malformed_frame_never_publishes_a_function() {
    let session = session(c"x86_64-unknown-linux-gnu", 0);
    let e = session.0;
    godot_llvm_begin_script(e, c"invalid.gd".as_ptr());
    godot_llvm_begin_function(e, c"godot_llvm_fn_invalid".as_ptr(), 0);
    assert_eq!(godot_llvm_control(e, c"await".as_ptr(), 0), -1);
    assert_eq!(godot_llvm_finish_function(e), -1);
    assert_eq!(input(godot_llvm_symbols(e)).ok().as_deref(), Some(""));
}

#[test]
fn checked_predicate_eliminates_the_repeated_comparison() {
    // assert(n > 1); return n > 1
    let session = session(c"x86_64-unknown-linux-gnu", 0);
    let e = session.0;
    let flag = Address { ty: BOOL, ..TMP };
    godot_llvm_begin_script(e, c"checks.gd".as_ptr());
    godot_llvm_begin_function(e, c"godot_llvm_fn_positive".as_ptr(), BOOL);
    godot_llvm_parameter(e, ARG);
    godot_llvm_declare(e, flag);
    godot_llvm_constant(e, 0, INT, 1);
    godot_llvm_binary(e, flag, 4, ARG, ONE);
    assert_eq!(godot_llvm_assert(e, flag, 7 << 28, 12), 0);
    godot_llvm_binary(e, flag, 4, ARG, ONE);
    godot_llvm_return_value(e, flag);
    // Inspect the in-memory module on either side of the assertion passes.
    let ir = |before: bool| {
        // Session keeps the opaque export alive; no borrowed values escape.
        let export = unsafe { &*e };
        export.script.as_ref().unwrap().with_dependent(|_, script| {
            let module = if before {
                &script
                    .stack
                    .last()
                    .unwrap()
                    .function
                    .as_ref()
                    .unwrap()
                    .module
            } else {
                &script.module
            };
            module.print_to_string().to_string()
        })
    };
    let before = ir(true);
    assert_eq!(before.matches("icmp sgt").count(), 2, "{before}");
    assert!(before.contains("br i1") && before.contains("call void @llvm.assume("));
    assert_eq!(godot_llvm_finish_function(e), 0);
    assert_eq!(godot_llvm_uses_frame(e), 0);
    let after = ir(false);
    assert_eq!(after.matches("icmp ").count(), 1, "{after}");
    assert!(
        after.contains("call void @godot_llvm_scalar_assert_failed"),
        "{after}"
    );
}

#[test]
fn integer_matches_use_bounded_tables_only_for_dense_keys() {
    for (keys, dense) in [
        ([i64::MIN + 2, i64::MIN, i64::MIN + 1, i64::MIN + 3], true),
        ([i64::MAX - 3, i64::MAX - 2, i64::MAX - 1, i64::MAX], true),
        ([i64::MIN, -9, 0, i64::MAX], false),
    ] {
        let session = session(c"arm64-apple-macosx13.0", 1);
        let e = session.0;
        godot_llvm_begin_script(e, c"dispatch.gd".as_ptr());
        godot_llvm_begin_function(e, c"godot_llvm_fn_dispatch".as_ptr(), 0);
        let cases = keys.map(|key| AotCase {
            key,
            arm: keys.iter().position(|k| key == *k).unwrap() as u32,
        });
        assert_eq!(godot_llvm_switch(e, 0x40000003, cases.as_ptr(), 4, 5, 4), 0);
        for i in 0..5 {
            assert_eq!(godot_llvm_control(e, c"case".as_ptr(), i), 0);
            assert_eq!(
                godot_llvm_emit(e, c"line".as_ptr(), &i, 1, std::ptr::null(), -1),
                0
            );
        }
        assert_eq!(godot_llvm_control(e, c"endmatch".as_ptr(), 0), 0);
        assert_eq!(godot_llvm_finish_function(e), 0);
        let export = unsafe { &*e };
        let ir = export
            .script
            .as_ref()
            .unwrap()
            .with_dependent(|_, script| script.module.print_to_string().to_string());
        assert_eq!(ir.contains("indirectbr ptr"), dense, "{ir}");
        assert_eq!(ir.contains("switch i64"), !dense, "{ir}");
        if dense {
            assert!(
                ir.contains("icmp ult i64") && ir.contains("blockaddress("),
                "{ir}"
            );
        }
    }
}

fn optimized_ir(e: *mut Export) -> String {
    // Session owns the context and the target until the test finishes.
    let export = unsafe { &*e };
    export.script.as_ref().unwrap().with_dependent(|_, script| {
        let module = &script.module;
        module
            .run_passes(
                "default<O2>",
                export.machine.as_ref().unwrap(),
                PassBuilderOptions::create(),
            )
            .unwrap();
        module.verify().unwrap();
        module.print_to_string().to_string()
    })
}

#[test]
fn enum_projection_is_a_byte_identity_with_a_separate_wide_body() {
    let session = session(c"arm64-apple-macosx13.0", 1);
    let e = session.0;
    godot_llvm_begin_script(e, c"hue.gd".as_ptr());
    godot_llvm_begin_function(e, c"godot_llvm_fn_color".as_ptr(), function::U8);
    godot_llvm_parameter(
        e,
        Address {
            ty: function::U8,
            ..ARG
        },
    );
    godot_llvm_declare(e, TMP);
    godot_llvm_assign(e, TMP, ARG);
    godot_llvm_return_value(e, TMP);
    assert_eq!(godot_llvm_finish_function(e), 0);
    assert_eq!(godot_llvm_uses_frame(e), 0);
    let ir = optimized_ir(e);
    assert!(
        ir.contains("i8 @godot_llvm_fn_color(i8") && ir.contains("ret i8 %0"),
        "{ir}"
    );
    assert!(ir.contains("@godot_llvm_fn_color_wide("), "{ir}");
    assert!(!ir.contains("trunc i64") && !ir.contains("zext i8"), "{ir}");
}

#[test]
fn vector_arithmetic_stays_in_ssa_across_integer_iterations() {
    for (tag, width) in [
        (function::VECTOR2, 2),
        (function::VECTOR3, 3),
        (function::VECTOR4, 4),
        (function::COLOR, 4),
    ] {
        let session = session(c"arm64-apple-macosx13.0", 1);
        let e = session.0;
        godot_llvm_begin_script(e, c"lanes.gd".as_ptr());
        godot_llvm_begin_function(e, c"godot_llvm_fn_lanes".as_ptr(), tag);
        let x = Address { ty: tag, ..ARG };
        let count = Address { index: 4, ..ARG };
        let idx = Address {
            kind: function::LOCAL,
            index: 5,
            ty: INT,
        };
        let offset = Address { ty: tag, ..ONE };
        let scale = Address {
            ty: function::FLOAT,
            index: 1,
            ..ONE
        };
        let tmp = Address { ty: tag, ..TMP };
        godot_llvm_parameter(e, x);
        godot_llvm_parameter(e, count);
        godot_llvm_vector_constant(e, 0, tag, [1., 2., 3., 4.].as_ptr(), width);
        godot_llvm_constant(e, 1, function::FLOAT, 0.75f64.to_bits());
        godot_llvm_declare(e, idx);
        godot_llvm_for_list(e, count);
        godot_llvm_for_body(e, idx);
        godot_llvm_declare(e, tmp);
        godot_llvm_binary(e, tmp, 6, x, offset);
        godot_llvm_binary(e, x, 8, tmp, scale);
        godot_llvm_pop_temporary(e);
        godot_llvm_while_end(e);
        godot_llvm_return_value(e, x);
        assert_eq!(godot_llvm_finish_function(e), 0);
        assert_eq!(godot_llvm_uses_frame(e), 0);
        let ir = optimized_ir(e);
        for op in ["fadd", "fmul", "phi"] {
            assert!(ir.contains(&format!("{op} <{width} x float>")), "{ir}");
        }
        assert!(
            !ir.contains("godot_llvm_rt_") && !ir.contains("alloca "),
            "{ir}"
        );
    }
}

#[test]
fn packed_updates_forward_only_across_an_uninterrupted_access() {
    let owner = session(c"aarch64-linux-android24", 1);
    let machine = unsafe { &*owner.0 }.machine.as_ref().unwrap();
    let ctx = Context::create();
    let (base, index, temp) = (0x50000003, 0x40000005, 0x60000000);
    for (packed, tag) in [
        (29, INT),
        (30, INT),
        (32, function::FLOAT),
        (36, function::VECTOR3),
        (37, function::COLOR),
    ] {
        for interrupted in [false, true] {
            let mut f = native::Native::new(&ctx, module(&ctx, machine, "update"), "update".into())
                .unwrap();
            f.inline = true;
            let ids = [temp, base, index, packed, tag];
            f.emit("packed_get", &ids, None).unwrap();
            f.emit("packed_set", &ids, None).unwrap();
            f.emit("line", &[8], None).unwrap();
            if interrupted {
                f.emit("call", &[0x70000000, base, 0], Some(&[])).unwrap();
            }
            f.emit("packed_get", &ids, None).unwrap();
            f.finish().unwrap();
            frame::link(&f.module).unwrap();
            f.module
                .run_passes("default<O2>", machine, PassBuilderOptions::create())
                .unwrap();
            f.module.verify().unwrap();
            let ir = f.module.print_to_string().to_string();
            assert_eq!(
                ir.matches("call ptr @godot_llvm_rt_packed_at(").count(),
                if interrupted { 2 } else { 1 },
                "{ir}"
            );
            assert!(
                ir.contains("@godot_llvm_rt_set(") && ir.contains("@godot_llvm_rt_get("),
                "{ir}"
            );
        }
    }
}

#[test]
fn frame_hoists_one_length_per_array_only_in_safe_loops() {
    let owner = session(c"aarch64-linux-android24", 1);
    let machine = unsafe { &*owner.0 }.machine.as_ref().unwrap();
    let ctx = Context::create();
    let packed = Address { ty: 32, ..ARG };
    let array = Address {
        kind: function::LOCAL,
        index: 6,
        ty: 28,
    };
    for effect in ["none", "alias", "resize", "rebind", "suspend", "early"] {
        let mut f =
            native::Native::new(&ctx, module(&ctx, machine, effect), effect.into()).unwrap();
        f.inline = true;
        f.control("loop", 0).unwrap();
        f.emit("truth", &[0x50000004], None).unwrap();
        f.control("body", 0).unwrap();
        if effect == "early" {
            f.emit("call", &[0x70000000, 0x50000005, 2], Some(&[]))
                .unwrap();
        }
        for base in [packed, array, packed] {
            f.math(TMP, true, "size", 0, &[base]).unwrap();
        }
        match effect {
            "alias" => f
                .emit("call", &[0x70000000, 0x50000005, 2], Some(&[]))
                .unwrap(),
            "resize" => f.math(TMP, true, "resize", 1, &[packed, ONE]).unwrap(),
            "rebind" => f
                .emit("assign", &[0x40000006, 0x50000005, 0], None)
                .unwrap(),
            "suspend" => {
                f.emit("await", &[0x60000000, 0x50000005], None).unwrap();
                f.control("await", 0x60000000).unwrap();
            }
            _ => f
                .emit(
                    "packed_set",
                    &[0x60000001, 0x50000003, 0x50000004, 32, function::FLOAT],
                    None,
                )
                .unwrap(),
        }
        f.control("endloop", 0).unwrap();
        f.finish().unwrap();
        let ir = f.module.print_to_string().to_string();
        let expected = if effect == "none" { 2 } else { 0 };
        assert_eq!(
            ir.matches("call i64 @godot_llvm_inline_length").count(),
            expected,
            "{effect}"
        );
        if expected != 0 {
            assert!(
                ir.rfind("call i64 @godot_llvm_inline_length").unwrap()
                    < ir.find("check:").unwrap()
            );
        }
        frame::link(&f.module).unwrap();
        f.module
            .run_passes("default<O2>", machine, PassBuilderOptions::create())
            .unwrap();
        f.module.verify().unwrap();
        let ir = f.module.print_to_string().to_string();
        for name in ["packed_data", "array_data"] {
            assert_eq!(
                ir.contains(&format!("call ptr @godot_llvm_{name}")),
                expected != 0,
                "{effect}"
            );
        }
        assert!(ir.contains("call i32 @godot_llvm_rt_call"), "{effect}");
    }
}

#[test]
fn frame_iterators_inline_checked_steps_with_a_runtime_fallback() {
    let owner = session(c"aarch64-linux-android24", 1);
    let machine = unsafe { &*owner.0 }.machine.as_ref().unwrap();
    let ctx = Context::create();
    for (event, helper, first, inline) in [
        ("iterate_int", "iterate", 0, true),
        ("range", "range", 0, true),
        ("iterate", "iterate", 0, false),
        ("iterate_int", "iterate", 1, false),
        ("range", "range", 1, false),
    ] {
        let mut f =
            native::Native::new(&ctx, module(&ctx, machine, helper), helper.into()).unwrap();
        f.inline = true;
        f.emit(event, &[0x40000005, 0x40000004, INT, first], None)
            .unwrap();
        f.finish().unwrap();
        frame::link(&f.module).unwrap();
        f.module
            .run_passes("default<O2>", machine, PassBuilderOptions::create())
            .unwrap();
        f.module.verify().unwrap();
        let ir = f.module.print_to_string().to_string();
        assert!(!ir.contains("@godot_llvm_inline_"), "{ir}");
        assert!(
            ir.contains(&format!("call i32 @godot_llvm_rt_{helper}")),
            "{ir}"
        );
        assert_eq!(ir.contains("store i64"), inline, "{ir}");
        if inline && helper == "range" {
            assert!(ir.contains("llvm.sadd.with.overflow.i64"), "{ir}");
        }
    }
}

#[test]
fn frame_vectors_guard_all_operands_before_a_single_store() {
    use function::{FLOAT, VECTOR3 as V};
    let session = session(c"arm64-apple-macosx13.0", 1);
    let e = session.0;
    godot_llvm_begin_script(e, c"mixed.gd".as_ptr());
    godot_llvm_begin_function(e, c"godot_llvm_fn_mixed".as_ptr(), 0);
    for args in [
        [0x60000000, 6, 0x50000003, 0x50000004, V, V, V],
        [0x60000001, 8, 0x60000000, 0x50000005, V, V, FLOAT],
        [0x60000002, 7, 0x60000001, 0x50000004, V, V, V],
    ] {
        assert_eq!(
            godot_llvm_emit(
                e,
                c"math_binary".as_ptr(),
                args.as_ptr(),
                7,
                std::ptr::null(),
                -1
            ),
            0
        );
    }
    assert_eq!(godot_llvm_finish_function(e), 0);
    let ir = optimized_ir(e);
    assert_eq!(ir.matches("store <3 x float>").count(), 1, "{ir}");
    for op in ["fadd", "fmul", "fsub"] {
        assert!(ir.contains(&format!("{op} <3 x float>")), "{ir}");
    }
    // A type mismatch must retain the generic code for all three operations.
    assert_eq!(
        ir.matches("call i32 @godot_llvm_rt_binary").count(),
        3,
        "{ir}"
    );
}

#[test]
fn guarded_vector_motion_uses_ssa_and_keeps_dynamic_calls() {
    use function::{FLOAT, VECTOR2, VECTOR3, VECTOR4};
    assert_eq!(
        math::result(true, "move_toward", &[VECTOR4, VECTOR4, FLOAT]),
        None
    );
    for (tag, width) in [(VECTOR2, 2), (VECTOR3, 3)] {
        let ctx = Context::create();
        let mut f =
            native::Native::new(&ctx, ctx.create_module("motion"), "motion".into()).unwrap();
        let start = Address { ty: tag, ..ARG };
        let point = Address {
            ty: 0,
            index: 4,
            ..ARG
        };
        let step = Address {
            ty: FLOAT,
            index: 5,
            ..ARG
        };
        let dir = Address { ty: tag, ..TMP };
        let end = Address { index: 1, ..dir };
        f.math(dir, true, "direction_to", 1, &[start, point])
            .unwrap();
        f.math(end, true, "move_toward", 2, &[dir, point, step])
            .unwrap();
        f.finish().unwrap();
        f.module.verify().unwrap();
        let ir = f.module.print_to_string().to_string();
        assert!(ir.contains(&format!("fdiv <{width} x float>")), "{ir}");
        assert!(
            ir.contains("fcmp ole float") && ir.contains("fcmp olt float"),
            "{ir}"
        );
        assert_eq!(
            ir.matches("call i32 @godot_llvm_rt_call").count(),
            2,
            "{ir}"
        );
        assert_eq!(
            ir.matches("call ptr @godot_llvm_rt_output").count(),
            1,
            "{ir}"
        );
    }
}

#[test]
fn frame_updates_checked_fields_with_one_store_and_ordered_fallback() {
    use function::{FLOAT, VECTOR2};
    let ctx = Context::create();
    for inline in [true, false] {
        let mut f =
            native::Native::new(&ctx, ctx.create_module("fields"), "fields".into()).unwrap();
        f.inline = inline;
        let (obj, dt) = (0x50000000, 0x50000001);
        let [pos, vel, step] = [0x60000000, 0x60000001, 0x60000002];
        f.emit("field_get", &[pos, obj, 7, 9, VECTOR2], None)
            .unwrap();
        f.emit("field_get", &[vel, obj, 8, 9, VECTOR2], None)
            .unwrap();
        f.emit(
            "math_binary",
            &[step, 8, vel, dt, VECTOR2, VECTOR2, FLOAT],
            None,
        )
        .unwrap();
        f.emit(
            "math_binary",
            &[vel, 6, pos, step, VECTOR2, VECTOR2, VECTOR2],
            None,
        )
        .unwrap();
        f.emit("field_set", &[vel, obj, 7, 9, VECTOR2], None)
            .unwrap();
        f.finish().unwrap();
        let ir = f.module.print_to_string().to_string();
        if inline {
            assert_eq!(
                ir.matches("call ptr @godot_llvm_rt_field_payload").count(),
                2
            );
            assert!(
                ir.contains("fmul <2 x float>") && ir.contains("fadd <2 x float>"),
                "{ir}"
            );
            assert_eq!(ir.matches("store ").count(), 1, "{ir}");
            assert!(ir.contains("store <2 x float>"), "{ir}");
        } else {
            assert!(!ir.contains("godot_llvm_rt_field_payload"));
            assert_eq!(ir.matches("call i32 @godot_llvm_rt_get_named").count(), 2);
            assert_eq!(ir.matches("call i32 @godot_llvm_rt_set_named").count(), 1);
            continue;
        }
        let calls: Vec<_> = ir
            .lines()
            .filter_map(|line| line.split_once("call i32 @godot_llvm_rt_"))
            .map(|(_, call)| call.split_once('(').unwrap().0)
            .collect();
        assert_eq!(
            calls,
            ["get_named", "get_named", "binary", "binary", "set_named"]
        );
    }
}

#[test]
fn frame_joins_independent_container_reads_before_comparison() {
    use function::FLOAT;
    let ctx = Context::create();
    let mut f = native::Native::new(&ctx, ctx.create_module("reads"), "reads".into()).unwrap();
    f.inline = true;
    let [a, b, test] = [0x60000000, 0x60000001, 0x60000002];
    f.emit("packed_get", &[a, 0x50000000, 0x50000001, 32, FLOAT], None)
        .unwrap();
    f.emit(
        "dict_get",
        &[b, 0x50000002, 0x50000003, INT << 8 | FLOAT],
        None,
    )
    .unwrap();
    f.emit("math_binary", &[test, 5, a, b, BOOL, FLOAT, FLOAT], None)
        .unwrap();
    f.emit("truth", &[test], None).unwrap();
    f.finish().unwrap();
    let ir = f.module.print_to_string().to_string();
    assert!(
        ir.contains("fcmp oge") && ir.contains("godot_llvm_rt_dict_payload"),
        "{ir}"
    );
    assert!(!ir.contains("store "), "{ir}");
}

#[test]
fn frame_joins_products_and_casts_without_variant_intermediates() {
    use function::FLOAT;
    let ctx = Context::create();
    let mut f = native::Native::new(&ctx, ctx.create_module("tree"), "tree".into()).unwrap();
    f.inline = true;
    // int(a*b + float(c)*d), with the last cast reusing a temporary.
    let [a, b, c, d] = [0x50000000, 0x50000001, 0x50000002, 0x50000003];
    let [x, y, z] = [0x60000000, 0x60000001, 0x60000002];
    f.emit("math_binary", &[x, 8, a, b, FLOAT, FLOAT, FLOAT], None)
        .unwrap();
    f.emit("numeric_cast", &[y, FLOAT, c, INT], None).unwrap();
    f.emit("math_binary", &[z, 8, y, d, FLOAT, FLOAT, FLOAT], None)
        .unwrap();
    f.emit("math_binary", &[y, 6, x, z, FLOAT, FLOAT, FLOAT], None)
        .unwrap();
    f.emit("numeric_cast", &[x, INT, y, FLOAT], None).unwrap();
    f.finish().unwrap();
    f.module.verify().unwrap();
    let ir = f.module.print_to_string().to_string();
    assert_eq!(ir.matches("fmul double").count(), 2, "{ir}");
    assert!(
        ir.contains("fadd double") && ir.contains("sitofp i64") && ir.contains("fptosi double"),
        "{ir}"
    );
    assert!(ir.contains("@godot_llvm_float_to_int"));
    assert_eq!(
        ir.matches("call ptr @godot_llvm_inline_payload").count(),
        5,
        "{ir}"
    );
    assert_eq!(ir.matches("call i32 @godot_llvm_rt_binary").count(), 3);
    assert_eq!(ir.matches("call i32 @godot_llvm_rt_construct").count(), 2);
}

#[test]
fn frame_flushes_independent_products_in_order_before_a_callback() {
    use function::FLOAT;
    let ctx = Context::create();
    let mut f = native::Native::new(&ctx, ctx.create_module("roots"), "roots".into()).unwrap();
    f.inline = true;
    let roots = [0x60000000, 0x60000001];
    for dst in roots {
        f.emit(
            "math_binary",
            &[dst, 8, 0x50000001, 0x50000002, FLOAT, FLOAT, FLOAT],
            None,
        )
        .unwrap();
    }
    f.emit("call", &[0x60000002, 0x50000000, 4], Some(&roots))
        .unwrap();
    f.finish().unwrap();
    f.module.verify().unwrap();
    let ir = f.module.print_to_string().to_string();
    let calls = ir
        .lines()
        .filter(|l| l.contains("call i32 @godot_llvm_rt_"))
        .collect::<Vec<_>>();
    for (call, dst) in calls.iter().zip(roots) {
        assert!(
            call.contains("rt_binary") && call.contains(&dst.to_string()),
            "{ir}"
        );
    }
    assert!(calls[2].contains("rt_call"), "{ir}");
}

#[test]
fn frame_scalar_chain_branches_without_materializing_the_result() {
    use function::FLOAT;
    let ctx = Context::create();
    let mut f = native::Native::new(&ctx, ctx.create_module("mixed"), "mixed".into()).unwrap();
    // clampf(x + dt * rate, 0, 100) >= 50, with x dynamically typed.
    f.constant(0, INT, 0);
    f.constant(1, INT, 100);
    f.constant(2, INT, 50);
    f.emit(
        "math_binary",
        &[0x60000000, 8, 0x50000004, 0x50000005, FLOAT, FLOAT, FLOAT],
        None,
    )
    .unwrap();
    f.emit(
        "math_binary",
        &[0x60000001, 6, 0x50000003, 0x60000000, 0, 0, FLOAT],
        None,
    )
    .unwrap();
    f.math(
        Address {
            index: 2,
            ty: FLOAT,
            ..TMP
        },
        false,
        "clampf",
        7,
        &[
            Address {
                index: 1,
                ty: 0,
                ..TMP
            },
            ONE,
            Address { index: 1, ..ONE },
        ],
    )
    .unwrap();
    f.emit(
        "math_binary",
        &[0x60000003, 5, 0x60000002, 0x30000002, BOOL, FLOAT, INT],
        None,
    )
    .unwrap();
    f.emit("truth", &[0x60000003], None).unwrap();
    f.control("if", 0).unwrap();
    f.emit("line", &[7], None).unwrap();
    f.control("endif", 0).unwrap();
    f.finish().unwrap();
    math::apply_fast_math(&f.module, math::FastMath::Balanced).unwrap();
    f.module.verify().unwrap();
    let ir = f.module.print_to_string().to_string();
    for op in [
        "fmul double",
        "fadd double",
        "fcmp oge",
        "select i1",
        "phi i32",
    ] {
        assert!(ir.contains(op), "{ir}");
    }
    assert!(
        !ir.contains("store ") && !ir.contains("@godot_llvm_rt_output"),
        "{ir}"
    );
    // Only the dynamic path calls the engine. A failed guard must replay
    // all three operators plus the utility, in the original order.
    assert_eq!(
        ir.matches("call i32 @godot_llvm_rt_binary").count(),
        3,
        "{ir}"
    );
    assert_eq!(
        ir.matches("call i32 @godot_llvm_rt_utility").count(),
        1,
        "{ir}"
    );
    assert_eq!(
        ir.matches("call i32 @godot_llvm_rt_truth").count(),
        1,
        "{ir}"
    );
}

#[test]
fn frame_checked_integer_math_guards_before_store() {
    let ctx = Context::create();
    let mut f = native::Native::new(&ctx, ctx.create_module("checked"), "checked".into()).unwrap();
    f.emit(
        "math_binary",
        &[0x60000000, 9, 0x50000003, 0x50000004, INT, INT, INT],
        None,
    )
    .unwrap();
    f.emit(
        "math_binary",
        &[0x60000001, 14, 0x60000000, 0x50000005, INT, INT, INT],
        None,
    )
    .unwrap();
    f.finish().unwrap();
    let ir = f.module.print_to_string().to_string();
    for op in [
        "icmp ne i64",
        "not.minus.one",
        "sdiv i64",
        "icmp ult i64",
        "shl i64",
    ] {
        assert!(ir.contains(op), "{ir}");
    }
    assert_eq!(ir.matches("store i64").count(), 1, "{ir}");
    assert_eq!(
        ir.matches("call i32 @godot_llvm_rt_binary").count(),
        2,
        "{ir}"
    );
}

#[test]
fn typed_distance_and_clamp_need_no_frame_or_dispatch() {
    use function::{FLOAT, VECTOR3};
    let session = session(c"arm64-apple-macosx13.0", 1);
    let e = session.0;
    godot_llvm_begin_script(e, c"distance.gd".as_ptr());
    godot_llvm_begin_function(e, c"godot_llvm_fn_distance".as_ptr(), FLOAT);
    let x = Address { ty: VECTOR3, ..ARG };
    let y = Address { index: 4, ..x };
    let result = Address { ty: FLOAT, ..TMP };
    let limited = Address { index: 1, ..result };
    godot_llvm_parameter(e, x);
    godot_llvm_parameter(e, y);
    godot_llvm_constant(e, 0, INT, 1);
    godot_llvm_constant(e, 1, INT, 100);
    godot_llvm_declare(e, result);
    godot_llvm_declare(e, limited);
    let points = [x, y];
    let bounds = [result, ONE, Address { index: 1, ..ONE }];
    assert_eq!(
        godot_llvm_math(e, result, c"distance_to".as_ptr(), 0, 1, points.as_ptr(), 2),
        0
    );
    assert_eq!(
        godot_llvm_math(e, limited, c"clampf".as_ptr(), 1, 0, bounds.as_ptr(), 3),
        0
    );
    godot_llvm_return_value(e, limited);
    assert_eq!(godot_llvm_finish_function(e), 0);
    assert_eq!(godot_llvm_uses_frame(e), 0);
    let ir = optimized_ir(e);
    for op in [
        "fsub <3 x float>",
        "fmul <3 x float>",
        "llvm.sqrt.f32",
        "fpext float",
    ] {
        assert!(ir.contains(op), "{ir}");
    }
    assert!(
        !ir.contains("godot_llvm_rt_") && !ir.contains("alloca "),
        "{ir}"
    );
}

#[test]
fn frame_locals_survive_lines_and_merge_with_validity_after_branches() {
    let ctx = Context::create();
    let mut f = native::Native::new(&ctx, ctx.create_module("locals"), "locals".into()).unwrap();
    const LOCAL: u32 = 0x40000006;
    const TMP: u32 = 0x60000000;
    const TWO: u32 = 0x30000000;
    f.constant(0, INT, 2);
    let assign = |f: &mut native::Native<'_>, lhs, op| {
        f.emit("math_binary", &[TMP, op, lhs, TWO, INT, INT, INT], None)
            .unwrap();
        f.emit("typed_assign", &[LOCAL, TMP, INT], None).unwrap();
    };
    assign(&mut f, 0x50000003, 8);
    f.emit("line", &[37], None).unwrap();
    assign(&mut f, LOCAL, 6);
    f.emit("truth", &[0x50000004], None).unwrap();
    f.control("if", 0).unwrap();
    assign(&mut f, LOCAL, 6);
    f.control("else", 0).unwrap();
    assign(&mut f, LOCAL, 7);
    f.control("endif", 0).unwrap();
    assign(&mut f, LOCAL, 8);
    f.finish().unwrap();
    f.module.verify().unwrap();
    let ir = f.module.print_to_string().to_string();
    assert!(ir.contains("local.join = phi i64") && ir.contains("valid.join = phi i1"));
    assert!(ir.contains("br i1 %valid.join"));
    // No repeated loads of the local via the frame, even after the join.
    assert!(
        !ir.lines()
            .any(|line| line.contains("call ptr @godot_llvm_rt_payload")
                && line.contains(&format!("i32 {LOCAL}, i32 {INT})")))
    );
    assert_eq!(ir.matches("call i32 @godot_llvm_rt_line").count(), 2);
}

#[test]
fn release_frame_inlines_cpp_and_promotes_loop_locals() {
    let owner = session(c"arm64-apple-macosx13.0", 1);
    // Session keeps the machine alive for the lifetime of the test.
    let machine = unsafe { &*owner.0 }.machine.as_ref().unwrap();
    let ctx = Context::create();
    let mut f =
        native::Native::new(&ctx, module(&ctx, machine, "shadow"), "shadow".into()).unwrap();
    f.inline = true;
    const LOCAL: u32 = 0x40000005;
    f.constant(0, INT, 1);
    f.emit("typed_assign", &[LOCAL, 0x50000003, INT], None)
        .unwrap();
    f.control("loop", 0).unwrap();
    f.emit("truth", &[0x50000004], None).unwrap();
    f.control("body", 0).unwrap();
    f.emit("line", &[7], None).unwrap();
    f.emit(
        "math_binary",
        &[0x60000000, 6, LOCAL, 0x30000000, INT, INT, INT],
        None,
    )
    .unwrap();
    f.emit("typed_assign", &[LOCAL, 0x60000000, INT], None)
        .unwrap();
    f.control("endloop", 0).unwrap();
    f.emit("result", &[LOCAL, 0], None).unwrap();
    f.finish().unwrap();
    frame::link(&f.module).unwrap();
    f.module
        .run_passes("default<O2>", machine, PassBuilderOptions::create())
        .unwrap();
    f.module.verify().unwrap();
    let ir = f.module.print_to_string().to_string();
    assert!(ir.contains("phi i64") && ir.contains("add i64"), "{ir}");
    assert!(!ir.contains("@godot_llvm_inline_"));
    assert!(!ir.contains("@godot_llvm_rt_line"));
    assert!(ir.contains("getelementptr"));
    assert!(!ir.contains("alloca "));
}

#[test]
fn variant_copy_uses_byte_ssa_and_retains_managed_fallback() {
    for triple in [
        c"arm64-apple-macosx13.0",
        c"x86_64-apple-macosx11.0",
        c"arm64-apple-ios15.0",
        c"arm64-apple-ios15.0-simulator",
        c"aarch64-linux-android24",
        c"x86_64-linux-android24",
        c"aarch64-unknown-linux-gnu",
        c"x86_64-unknown-linux-gnu",
        c"aarch64-pc-windows-msvc",
        c"x86_64-pc-windows-msvc",
        c"wasm32-unknown-emscripten",
    ] {
        let owner = session(triple, 1);
        let machine = unsafe { &*owner.0 }.machine.as_ref().unwrap();
        let ctx = Context::create();
        let mut f =
            native::Native::new(&ctx, module(&ctx, machine, "copy"), "copy".into()).unwrap();
        f.inline = true;
        f.emit("assign", &[0x60000000, 0x50000003, 0], None)
            .unwrap();
        f.finish().unwrap();
        frame::link(&f.module).unwrap();
        f.module.verify().unwrap();
        f.module
            .run_passes("default<O2>", machine, PassBuilderOptions::create())
            .unwrap();
        f.module.verify().unwrap();
        let ir = f.module.print_to_string().to_string();
        assert!(
            ir.contains("load b128") && ir.contains("store b128"),
            "{triple:?}"
        );
        assert!(ir.contains("call i32 @godot_llvm_rt_assign"));
        assert!(!ir.contains("@godot_llvm_inline_"));
        machine
            .write_to_memory_buffer(&f.module, FileType::Object)
            .unwrap();
    }
}

#[test]
fn declarations_must_agree_on_abi() {
    let ctx = Context::create();
    let m = ctx.create_module("declarations");
    let ty = ctx.i32_type().fn_type(&[], false);
    let first = llvm::function(&m, "runtime", ty).unwrap();
    assert_eq!(llvm::function(&m, "runtime", ty).unwrap(), first);
    assert!(matches!(
        llvm::function(&m, "runtime", ctx.void_type().fn_type(&[], false)),
        Err(Error::Fatal(_))
    ));
    assert_eq!(m.get_functions().count(), 1);
}

#[test]
fn scalar_literals_preserve_ieee_bits() {
    use inkwell::{
        llvm_sys::core::LLVMConstBitCast,
        types::AsTypeRef,
        values::{AsValueRef, IntValue},
    };
    let ctx = Context::create();
    for bits in [
        0,
        1,
        1 << 63,
        0x7ff0000000000000,
        0x7ff0000000000012,
        0xfff8000000000034,
    ] {
        let v = llvm::double(&ctx, bits);
        // Reinterpret the double in LLVM, including the signaling NaN.
        let raw = unsafe {
            IntValue::new(LLVMConstBitCast(
                v.as_value_ref(),
                ctx.i64_type().as_type_ref(),
            ))
        };
        assert_eq!(raw.get_zero_extended_constant(), Some(bits));
    }
}

#[test]
fn literal_membership_guards_the_needle_and_preserves_non_consumed_arrays() {
    let owner = session(c"arm64-apple-macosx13.0", 1);
    // Session keeps the machine alive for the lifetime of the test.
    let machine = unsafe { &*owner.0 }.machine.as_ref().unwrap();
    let ctx = Context::create();
    for adjacent in [true, false] {
        let mut f =
            native::Native::new(&ctx, module(&ctx, machine, "in"), "contains_test".into()).unwrap();
        f.inline = true;
        const ARRAY: u32 = 0x60000000;
        const PRED: u32 = 0x60000001;
        f.constant(0, INT, 3);
        f.constant(1, INT, 7);
        f.emit(
            "container",
            &[ARRAY, 0, 0, 0, 0, 0, 0, 0],
            Some(&[0x30000000, 0x30000001]),
        )
        .unwrap();
        if !adjacent {
            f.emit("line", &[8], None).unwrap();
        }
        f.emit(
            "math_binary",
            &[PRED, 24, 0x50000003, ARRAY, BOOL, 0, 28],
            None,
        )
        .unwrap();
        f.emit("truth", &[PRED], None).unwrap();
        f.control("if", 0).unwrap();
        f.control("endif", 0).unwrap();
        f.finish().unwrap();
        let ir = f.module.print_to_string().to_string();
        assert_eq!(ir.contains("contains = icmp eq i64"), adjacent, "{ir}");
        assert_eq!(ir.matches("call i32 @godot_llvm_rt_container").count(), 1);
        assert_eq!(ir.matches("call i32 @godot_llvm_rt_binary").count(), 1);
    }
}

#[test]
fn frame_boolean_negation_feeds_branch_without_a_variant() {
    let ctx = Context::create();
    for comparison in [false, true] {
        let mut f =
            native::Native::new(&ctx, ctx.create_module("negate"), "negate".into()).unwrap();
        f.inline = true;
        let src = if comparison {
            f.emit(
                "math_binary",
                &[0x60000000, 2, 0x50000003, 0x50000004, BOOL, INT, INT],
                None,
            )
            .unwrap();
            0x60000000
        } else {
            0x50000003
        };
        f.emit("math_unary", &[0x60000001, 23, src, BOOL, BOOL], None)
            .unwrap();
        f.emit("truth", &[0x60000001], None).unwrap();
        f.control("if", 0).unwrap();
        f.control("endif", 0).unwrap();
        f.finish().unwrap();
        f.module.verify().unwrap();
        let ir = f.module.print_to_string().to_string();
        assert!(ir.contains("xor i1") && ir.contains("phi i32"), "{ir}");
        assert!(
            !ir.contains("store ") && !ir.contains("@godot_llvm_rt_output"),
            "{ir}"
        );
        assert_eq!(ir.matches("call i32 @godot_llvm_rt_unary").count(), 1);
    }
}

#[test]
fn guarded_fields_share_a_typed_view_without_variant_arithmetic() {
    use function::Field;
    for triple in [c"arm64-apple-macosx13.0", c"wasm32-unknown-emscripten"] {
        let session = session(triple, 1);
        let e = session.0;
        godot_llvm_begin_script(e, c"fields.gd".as_ptr());
        godot_llvm_begin_function(e, c"godot_llvm_fn_step".as_ptr(), INT);
        let fields = [
            Field {
                base: 2 << 28,
                index: 7,
                script: 0,
                ty: INT,
            },
            Field {
                base: 1 << 28,
                index: 0,
                script: 0,
                ty: INT,
            },
            Field {
                base: 0x50000003,
                index: 9,
                script: 4,
                ty: INT,
            },
        ];
        assert_eq!(godot_llvm_fields(e, fields.as_ptr(), 3), 0);
        let class = TypeInfo {
            kind: 4,
            builtin: 24,
            native_name: 1,
            script: 5,
            element: 0,
            value: 0,
        };
        let id = godot_llvm_type(e, class);
        assert_ne!(id, 0);
        assert_eq!(id, godot_llvm_type(e, class));
        assert_ne!(id, godot_llvm_type(e, TypeInfo { script: 6, ..class }));
        godot_llvm_declaration(e, 0x50000003, id);
        godot_llvm_parameter(e, Address { ty: 0, ..ARG });
        godot_llvm_declare(e, TMP);
        let member = Address {
            kind: 2,
            index: 7,
            ty: INT,
        };
        let shared = Address {
            kind: 8,
            index: 1,
            ty: INT,
        };
        let other = Address {
            kind: 8,
            index: 2,
            ty: INT,
        };
        godot_llvm_binary(e, TMP, 6, member, shared);
        godot_llvm_assign(e, other, TMP);
        godot_llvm_return_value(e, other);
        assert_eq!(godot_llvm_finish_function(e), 0);
        assert_eq!(godot_llvm_uses_frame(e), 0);
        let ir = optimized_ir(e);
        assert!(ir.contains("@godot_llvm_fn_step_wide("), "{ir}");
        let body = ir
            .split_once("@godot_llvm_fn_step(")
            .unwrap()
            .1
            .split_once("\n}")
            .unwrap()
            .0;
        assert!(
            body.contains("add i64") && body.contains("store i64"),
            "{body}"
        );
        assert!(
            !body.contains("call ") && !body.contains("alloca "),
            "{body}"
        );
    }
}

#[test]
fn typed_array_rejects_an_inconsistent_element_descriptor() {
    let owner = session(c"arm64-apple-macosx13.0", 1);
    let e = owner.0;
    godot_llvm_begin_script(e, c"array.gd".as_ptr());
    godot_llvm_begin_function(e, c"godot_llvm_fn_array".as_ptr(), INT);
    let scalar = TypeInfo {
        kind: 1,
        builtin: INT,
        native_name: 0,
        script: 0,
        element: 0,
        value: 0,
    };
    let element = godot_llvm_type(e, scalar);
    let array = godot_llvm_type(
        e,
        TypeInfo {
            builtin: 28,
            element,
            ..scalar
        },
    );
    godot_llvm_declaration(e, 0x50000003, array);
    godot_llvm_parameter(
        e,
        Address {
            ty: 0x400 | function::FLOAT,
            ..ARG
        },
    );
    assert_eq!(godot_llvm_finish_function(e), 0);
    assert_eq!(godot_llvm_uses_frame(e), 1);
    assert_eq!(
        input(godot_llvm_frame_reason(e)).unwrap(),
        "inconsistent typed array declaration"
    );
}

#[test]
fn frame_hoists_parameter_guards_only_in_invariant_loops() {
    let ctx = Context::create();
    let param = 0x50000003;
    let tmp = 0x60000000;
    for effect in ["none", "assign", "call", "await"] {
        let mut f = native::Native::new(&ctx, ctx.create_module(effect), effect.into()).unwrap();
        f.inline = true;
        f.constant(0, INT, 3);
        f.control("loop", 0).unwrap();
        f.emit("truth", &[0x50000004], None).unwrap();
        f.control("body", 0).unwrap();
        for op in [6, 8] {
            f.emit(
                "math_binary",
                &[tmp, op, param, 0x30000000, INT, INT, INT],
                None,
            )
            .unwrap();
            f.emit("typed_assign", &[0x40000005, tmp, INT], None)
                .unwrap();
        }
        match effect {
            "assign" => f.emit("assign", &[param, 0x30000000, INT], None).unwrap(),
            "call" => f
                .emit("call", &[0x70000000, 0x50000005, 2], Some(&[]))
                .unwrap(),
            "await" => {
                f.emit("await", &[tmp, 0x50000005], None).unwrap();
                f.control("await", tmp).unwrap();
            }
            _ => {}
        }
        f.control("endloop", 0).unwrap();
        f.finish().unwrap();
        let ir = f.module.print_to_string().to_string();
        let (preheader, body) = ir.split_once("check:").unwrap();
        let probes = |code: &str| {
            code.lines()
                .filter(|l| {
                    l.contains("call ptr @godot_llvm_inline_payload")
                        && l.contains("i32 3, i32 2, i32 0,")
                })
                .count()
        };
        assert_eq!(
            (probes(preheader), probes(body)),
            if effect == "none" { (1, 0) } else { (0, 2) },
            "{ir}"
        );
    }
}

#[test]
fn frame_known_math_can_store_the_final_return_without_a_temporary() {
    let ctx = Context::create();
    for conversion in [0, 1] {
        let mut f =
            native::Native::new(&ctx, ctx.create_module("product"), "product".into()).unwrap();
        f.inline = true;
        f.declarations.insert(
            u32::MAX,
            TypeInfo {
                kind: 1,
                builtin: INT,
                native_name: 0,
                script: 0,
                element: 0,
                value: 0,
            },
        );
        f.emit(
            "math_binary",
            &[0x60000000, 8, 0x50000003, 0x50000004, INT, INT, INT],
            None,
        )
        .unwrap();
        f.emit("result", &[0x60000000, conversion], None).unwrap();
        f.control("return", 0).unwrap();
        f.finish().unwrap();
        let ir = f.module.print_to_string().to_string();
        assert!(ir.contains("mul i64"), "{ir}");
        assert_eq!(
            ir.contains("call ptr @godot_llvm_rt_result_payload"),
            conversion == 0
        );
        assert_eq!(ir.matches("store i64 ").count(), 1);
        assert!(
            ir.contains("call i32 @godot_llvm_rt_result(")
                && ir.contains("call i32 @godot_llvm_rt_binary(")
        );
    }
}

#[test]
fn frame_null_comparison_requires_a_literal_and_keeps_generic_fallback() {
    let ctx = Context::create();
    for (lhs, rhs, op, literal) in [
        (0x50000003, 0x30000000, 0, true),
        (0x70000000, 0x50000003, 1, true),
        (0x50000003, 0x50000004, 0, false),
    ] {
        let mut f = native::Native::new(&ctx, ctx.create_module("null"), "null".into()).unwrap();
        f.inline = true;
        f.constant(0, 0, 0);
        f.emit("math_binary", &[0x60000000, op, lhs, rhs, BOOL, 0, 0], None)
            .unwrap();
        f.emit("truth", &[0x60000000], None).unwrap();
        f.control("if", 0).unwrap();
        f.control("endif", 0).unwrap();
        f.finish().unwrap();
        let ir = f.module.print_to_string().to_string();
        assert_eq!(ir.contains("call i32 @godot_llvm_rt_is_null"), literal);
        assert!(ir.contains("call i32 @godot_llvm_rt_binary"));
        assert!(!ir.contains("store "), "{ir}");
    }
}

#[test]
fn frame_indexed_object_keeps_the_receiver_alive_until_the_field_store() {
    let ctx = Context::create();
    let mut f = native::Native::new(&ctx, ctx.create_module("array"), "array".into()).unwrap();
    f.inline = true;
    let (obj, value) = (0x60000000, 0x60000001);
    f.emit("get", &[obj, 0x50000003, 0x50000004], None).unwrap();
    f.emit("field_get", &[value, obj, 7, 9, INT], None).unwrap();
    f.emit(
        "math_binary",
        &[value, 6, value, 0x50000005, INT, INT, INT],
        None,
    )
    .unwrap();
    f.emit("field_set", &[value, obj, 7, 9, INT], None).unwrap();
    f.emit("reset", &[obj, 0], None).unwrap();
    f.finish().unwrap();
    let ir = f.module.print_to_string().to_string();
    assert_eq!(
        ir.matches("call ptr @godot_llvm_rt_field_payload").count(),
        1
    );
    assert_eq!(ir.matches("store i64 ").count(), 1);
    assert!(ir.contains("add i64") && ir.contains("call i32 @godot_llvm_rt_set_named"));
    assert!(
        ir.find("call i32 @godot_llvm_rt_get(").unwrap()
            < ir.find("call ptr @godot_llvm_rt_field_payload").unwrap()
    );
}

#[test]
fn binary_profile_numbers_sites_across_functions_and_tracks_failed_guards() {
    let ctx = Context::create();
    let mut profile = profile::Profile::default();
    profile.binary = true;
    let profile = std::rc::Rc::new(profile);
    for index in 0..2 {
        let mut f =
            native::Native::new(&ctx, ctx.create_module("report"), "report".into()).unwrap();
        f.profile = profile.clone();
        f.inline = true;
        // A dynamic dictionary value multiplied by a known float.
        f.emit(
            "math_binary",
            &[0x60000000, 8, 0x50000003, 0x50000004, 0, 0, function::FLOAT],
            None,
        )
        .unwrap();
        f.emit("line", &[8], None).unwrap();
        f.emit(
            "math_binary",
            &[0x60000000, 24, 0x50000003, 0x50000004, BOOL, 4, 28],
            None,
        )
        .unwrap();
        f.finish().unwrap();
        let ir = f.module.print_to_string().to_string();
        assert!(
            ir.contains("fmul double") && !ir.contains("call i32 @godot_llvm_rt_binary("),
            "{ir}"
        );
        let mut calls = ir
            .lines()
            .filter(|l| l.contains("call i32 @godot_llvm_rt_profile_binary("));
        for site in [index * 2, index * 2 + 1] {
            assert!(
                calls
                    .next()
                    .unwrap()
                    .contains(&format!(", i32 {site}, i32 %reason")),
                "{ir}"
            );
        }
        assert!(calls.next().is_none());
    }
}

#[test]
fn vector_sum_constrains_dynamic_products() {
    use function::{FLOAT, VECTOR2};
    let ctx = Context::create();
    let mut f = native::Native::new(&ctx, ctx.create_module("scale"), "scale".into()).unwrap();
    f.inline = true;
    let [a, b, c] = [0x60000000, 0x60000001, 0x60000002];
    for args in [
        [a, 8, 0x50000003, 0x50000004, 0, 0, FLOAT],
        [b, 8, a, 0x50000005, 0, 0, FLOAT],
        [c, 6, 0x50000006, b, 0, VECTOR2, 0],
    ] {
        f.emit("math_binary", &args, None).unwrap();
    }
    f.finish().unwrap();
    let ir = f.module.print_to_string().to_string();
    let primary = ir.split("call i32 @godot_llvm_rt_pair(").next().unwrap();
    assert_eq!(primary.matches("fmul <2 x float>").count(), 2, "{ir}");
    assert!(primary.contains("fadd <2 x float>"), "{ir}");
    assert_eq!(ir.matches("call i32 @godot_llvm_rt_binary(").count(), 3);
}

#[test]
fn vector_assignment_keeps_conversion_after_guarded_product() {
    let ctx = Context::create();
    let mut f = native::Native::new(&ctx, ctx.create_module("drift"), "drift".into()).unwrap();
    f.inline = true;
    f.emit(
        "math_binary",
        &[0x60000000, 8, 0x50000003, 0x50000004, 0, 0, function::FLOAT],
        None,
    )
    .unwrap();
    f.emit("assign", &[0x40000005, 0x60000000, function::VECTOR2], None)
        .unwrap();
    f.finish().unwrap();
    let ir = f.module.print_to_string().to_string();
    assert!(ir.contains("fmul <2 x float>"), "{ir}");
    assert!(ir.contains("call i32 @godot_llvm_rt_binary("));
    assert_eq!(ir.matches("call i32 @godot_llvm_inline_assign(").count(), 1);
}

#[test]
fn string_tests_and_boolean_match_operators_feed_branches() {
    let ctx = Context::create();
    for (op, left, right, needle) in [
        (0, 4, 0, "@godot_llvm_rt_string_test"),
        (24, 4, 4, "@godot_llvm_rt_string_test"),
        (0, 0, INT, "icmp eq i64"),
        (20, BOOL, BOOL, "and i1"),
        (21, BOOL, BOOL, "or i1"),
    ] {
        let mut f =
            native::Native::new(&ctx, ctx.create_module("compare"), "compare".into()).unwrap();
        f.inline = true;
        f.emit(
            "math_binary",
            &[0x60000000, op, 0x50000003, 0x50000004, BOOL, left, right],
            None,
        )
        .unwrap();
        f.emit("truth", &[0x60000000], None).unwrap();
        f.control("if", 0).unwrap();
        f.control("endif", 0).unwrap();
        f.finish().unwrap();
        let ir = f.module.print_to_string().to_string();
        assert!(ir.contains(needle) && !ir.contains("store "), "{ir}");
        assert!(ir.contains("call i32 @godot_llvm_rt_binary") && !ir.contains("profile_binary"));
    }
}

#[test]
fn direct_calls_match_boolean_and_aggregate_abi() {
    // All aggregates travel by pointer, including the hidden return slot.
    // Test the fallback path too, since its receiver must stay bound to super.
    let ctx = Context::create();
    for tag in [5, 7, 9, 11, 12, 14, 15, 16, 17, 18, 20] {
        let mut f =
            native::Native::new(&ctx, ctx.create_module("caller"), "caller".into()).unwrap();
        let args = [
            Address { ty: tag, ..ARG },
            Address {
                ty: BOOL,
                index: 4,
                ..ARG
            },
        ];
        let dst = Address { ty: tag, ..TMP };
        f.direct(dst, "select_value", u32::MAX, 1, u32::MAX, &args)
            .unwrap();
        f.finish().unwrap();
        f.module.verify().unwrap();
        let ir = f.module.print_to_string().to_string();
        assert!(
            ir.contains("declare void @select_value(ptr, ptr, i32)"),
            "{ir}"
        );
        assert!(ir.contains("call i32 @godot_llvm_rt_super("), "{ir}");
        assert!(
            !ir.contains("godot_llvm_rt_exact_script") && !ir.contains("godot_llvm_rt_call("),
            "{ir}"
        );
    }
}

#[test]
fn engine_calls_check_everything_before_the_only_call() {
    use function::{FLOAT, VECTOR3};
    let ctx = Context::create();
    let mut f = native::Native::new(&ctx, ctx.create_module("engine"), "engine".into()).unwrap();
    f.inline = true;
    let node = 0x50000003;
    let step = Address { ty: FLOAT, ..TMP };
    // node.rotate_y(speed * delta)
    f.emit(
        "math_binary",
        &[0x60000000, 8, 0x50000004, 0x50000005, FLOAT, FLOAT, FLOAT],
        None,
    )
    .unwrap();
    let nil = Address {
        kind: 7,
        index: 0,
        ty: 0,
    };
    f.engine(nil, "rotate_y", node, [1, 2, 3], &[step], false)
        .unwrap();
    // var position = node.get_position()
    let position = Address {
        ty: VECTOR3,
        index: 1,
        ..TMP
    };
    f.engine(position, "get_position", node, [1, 4, 1], &[], false)
        .unwrap();
    f.finish().unwrap();
    f.module.verify().unwrap();
    let ir = f.module.print_to_string().to_string();
    assert!(
        ir.contains("declare i32 @rotate_y(ptr, i32, ptr, double)")
            && ir.contains("declare i32 @get_position(ptr, i32, ptr)"),
        "{ir}"
    );
    assert_eq!(ir.matches("call i32 @rotate_y(").count(), 1, "{ir}");
    assert_eq!(ir.matches("call i32 @get_position(").count(), 1, "{ir}");
    assert_eq!(ir.matches("call i32 @godot_llvm_rt_bound(").count(), 2);
    // The argument stays in a register. Its slot is written only on a miss.
    let (_, call) = ir.split_once("fmul double").unwrap();
    let (before, _) = call.split_once("call i32 @rotate_y(").unwrap();
    assert!(!before.contains("store double"), "{ir}");
    // After the call only an impossible error exit remains, never a replay.
    let (_, after) = ir.split_once("call i32 @get_position(").unwrap();
    let (_, done) = after.split_once("engine.done").unwrap();
    let (_, done) = done.split_once("engine.done").unwrap();
    let branch = done.lines().find(|l| l.contains("br i1")).unwrap();
    assert!(branch.contains("label %error"), "{branch}\n{ir}");
}

#[test]
fn engine_properties_fall_back_to_the_named_access() {
    let ctx = Context::create();
    let mut f = native::Native::new(&ctx, ctx.create_module("engine"), "engine".into()).unwrap();
    let node = 0x50000003;
    let turn = Address {
        ty: function::FLOAT,
        ..TMP
    };
    let nil = Address {
        kind: 7,
        index: 0,
        ty: 0,
    };
    for inline in [true, false] {
        f.inline = inline;
        let kind = |k: u32| [42, 0, 0xffff_fff0 + k];
        f.engine(turn, "read", node, kind(0), &[], false).unwrap();
        f.engine(nil, "write", node, kind(1), &[turn], false)
            .unwrap();
        f.engine(turn, "member_read", 0, kind(2), &[], false)
            .unwrap();
        f.engine(nil, "member_write", 0, kind(3), &[turn], false)
            .unwrap();
    }
    f.finish().unwrap();
    f.module.verify().unwrap();
    let ir = f.module.print_to_string().to_string();
    for helper in ["get_named", "set_named", "get_member", "set_member"] {
        let call = format!("call i32 @godot_llvm_rt_{helper}(");
        assert_eq!(ir.matches(&call).count(), 2, "{helper}\n{ir}");
    }
    for wrapper in ["read", "write", "member_read", "member_write"] {
        let call = format!("call i32 @{wrapper}(");
        assert_eq!(ir.matches(&call).count(), 1, "{wrapper}\n{ir}");
    }
    assert!(!ir.contains("godot_llvm_rt_bound"), "{ir}");
}

#[test]
fn engine_slot_wrappers_replace_the_runtime_helper() {
    let ctx = Context::create();
    let mut f = native::Native::new(&ctx, ctx.create_module("engine"), "engine".into()).unwrap();
    let node = 0x50000003;
    let nil = Address {
        kind: 7,
        index: 0,
        ty: 0,
    };
    let text = Address { index: 1, ..TMP };
    let x = (ARG.kind << 28) | ARG.index;
    for inline in [true, false] {
        f.inline = inline;
        // A numeric expression is still pending when the wrapper is called.
        f.emit("math_binary", &[x, 6, x, x, INT, INT, INT], None)
            .unwrap();
        let property = |k: u32| [42, 0, 0xffff_fff0 + k];
        f.engine(text, "bound", node, [1, 2, 1], &[ARG], true)
            .unwrap();
        f.engine(text, "read", node, property(0), &[], true)
            .unwrap();
        f.engine(nil, "write", node, property(1), &[text], true)
            .unwrap();
        f.engine(text, "statics", 0, [1, 2, 0xffff_fff5], &[], true)
            .unwrap();
    }
    f.finish().unwrap();
    f.module.verify().unwrap();
    let ir = f.module.print_to_string().to_string();
    for wrapper in [
        "bound(ptr, i32, i32, i32, i32, i32, ptr, i32)",
        "statics(ptr, i32, i32, i32, i32, ptr, i32)",
        "read(ptr, i32, i32, i32)",
        "write(ptr, i32, i32, i32)",
    ] {
        assert!(ir.contains(&format!("declare i32 @{wrapper}")), "{ir}");
        let call = format!("call i32 @{}(", wrapper.split('(').next().unwrap());
        assert_eq!(ir.matches(&call).count(), 2, "{ir}");
    }
    for helper in ["bound", "native_static", "get_named", "set_named"] {
        assert!(!ir.contains(&format!("godot_llvm_rt_{helper}")), "{ir}");
    }
}

#[test]
fn direct_boolean_result_folds_into_a_branch() {
    let session = session(c"x86_64-unknown-linux-gnu", 1);
    let e = session.0;
    let flag = Address { ty: BOOL, ..TMP };
    let pred = c"godot_llvm_fn_positive";
    godot_llvm_begin_script(e, c"direct.gd".as_ptr());
    godot_llvm_begin_function(e, pred.as_ptr(), BOOL);
    godot_llvm_parameter(e, ARG);
    godot_llvm_declare(e, flag);
    godot_llvm_constant(e, 0, INT, 0);
    godot_llvm_binary(e, flag, 4, ARG, ONE);
    godot_llvm_return_value(e, flag);
    assert_eq!(godot_llvm_finish_function(e), 0);
    godot_llvm_begin_function(e, c"godot_llvm_fn_answer".as_ptr(), INT);
    godot_llvm_declare(e, flag);
    godot_llvm_constant(e, 0, INT, 7);
    godot_llvm_direct(e, flag, pred.as_ptr(), 0, 0, u32::MAX, &ONE, 1);
    godot_llvm_if_begin(e, flag);
    godot_llvm_return_value(e, ONE);
    godot_llvm_if_end(e);
    assert_eq!(godot_llvm_finish_function(e), 0);
    assert_eq!(godot_llvm_uses_frame(e), 0);
    let ir = optimized_ir(e);
    assert!(
        ir.contains("ret i64 7") && !ir.contains("call i32 @godot_llvm_fn_positive"),
        "{ir}"
    );
}

#[test]
fn reductions_must_eliminate_every_recursive_call() {
    let session = session(c"x86_64-unknown-linux-gnu", 1);
    let machine = unsafe { &*session.0 }.machine.as_ref().unwrap();
    let ctx = Context::create();
    for op in [6, 8, 16, 17, 18, 7] {
        let mut f =
            Function::new(&ctx, module(&ctx, machine, "reduce"), "reduce".into(), INT).unwrap();
        f.parameter(ARG).unwrap();
        f.start().unwrap();
        f.constant(0, INT, 1).unwrap();
        let cond = Address {
            ty: BOOL,
            index: 1,
            ..TMP
        };
        let result = Address { index: 2, ..TMP };
        for slot in [cond, TMP, result] {
            f.declare(slot).unwrap();
        }
        f.binary(cond, 3, ARG, ONE).unwrap();
        f.if_begin(cond).unwrap();
        f.return_value(ONE).unwrap();
        f.if_end().unwrap();
        f.binary(TMP, 7, ARG, ONE).unwrap();
        f.direct(result, "reduce", &[TMP]).unwrap();
        f.binary(TMP, op, ARG, result).unwrap();
        f.return_value(TMP).unwrap();
        f.finish().unwrap();
        let folded = eliminate_recursion(machine, &f);
        let ir = f.module.print_to_string().to_string();
        if op == 7 {
            assert!(matches!(folded, Err(Error::Unsupported(_))), "{ir}");
        } else {
            folded.unwrap();
            assert!(
                ir.contains("phi i64") && !ir.contains("call i64 @reduce"),
                "{ir}"
            );
        }
    }
}

#[test]
fn frame_recursion_publishes_slots_and_only_marks_immediate_returns() {
    let ctx = Context::create();
    for kind in ["tail", "convert", "effect", "void", "other"] {
        let mut f = native::Native::new(&ctx, ctx.create_module(kind), kind.into()).unwrap();
        f.inline = true;
        let dst = if kind == "void" {
            0x70000000
        } else {
            0x60000000
        };
        f.emit(
            "recurse",
            &[dst, 0x10000000, 1, u32::from(kind == "void")],
            Some(&[0x50000003]),
        )
        .unwrap();
        if kind == "void" {
            f.emit("layout", &[4, 5], None).unwrap();
        } else {
            if kind == "effect" {
                f.emit("call", &[0x70000000, 0, 42], Some(&[])).unwrap();
            }
            f.emit(
                "result",
                &[
                    dst + u32::from(kind == "other"),
                    u32::from(kind == "convert"),
                ],
                None,
            )
            .unwrap();
            f.control("return", 0).unwrap();
        }
        // A private local discovered later can already be live on a backedge.
        f.emit("truth", &[0x40000003], None).unwrap();
        f.finish().unwrap();
        let ir = f.module.print_to_string().to_string();
        let call = ir.find("call i32 @godot_llvm_rt_recurse").unwrap();
        assert!(
            ir[..call].contains("call void @godot_llvm_inline_publish"),
            "{ir}"
        );
        assert!(
            ir.contains("ret i32 -2") && ir.contains("switch i32"),
            "{ir}"
        );
        assert_eq!(
            ir.contains("i32 -2147483647"),
            matches!(kind, "tail" | "void"),
            "{ir}"
        );
    }
}

#[test]
fn self_tail_edges_use_parallel_phi_inputs() {
    // A parameter swap must read both original values before any assignment.
    let ctx = Context::create();
    let mut f = Function::new(&ctx, ctx.create_module("swap"), "swap".into(), INT).unwrap();
    f.tail_group(vec!["swap".into()], 0, false).unwrap();
    let second = Address { index: 4, ..ARG };
    let flag = Address {
        ty: BOOL,
        index: 5,
        ..ARG
    };
    for arg in [ARG, second, flag] {
        f.parameter(arg).unwrap();
    }
    f.start().unwrap();
    f.constant(0, BOOL, 0).unwrap();
    f.if_begin(flag).unwrap();
    f.tail_call(0, &[second, ARG, Address { ty: BOOL, ..ONE }])
        .unwrap();
    f.if_end().unwrap();
    f.return_value(ARG).unwrap();
    f.finish().unwrap();
    let ir = f.module.print_to_string().to_string();
    assert_eq!(ir.matches("phi i64").count(), 2, "{ir}");
    assert!(ir.contains("phi i1") && !ir.contains("call "), "{ir}");
    let session = session(c"x86_64-unknown-linux-gnu", 1);
    let machine = unsafe { &*session.0 }.machine.as_ref().unwrap();
    f.module
        .run_passes("default<O2>", machine, PassBuilderOptions::create())
        .unwrap();
    f.module.verify().unwrap();
    let ir = f.module.print_to_string().to_string();
    assert!(
        !ir.contains("alloca ") && !ir.contains("call i64 @swap"),
        "{ir}"
    );
}

#[test]
fn mutual_tail_steps_share_one_dispatch_loop() {
    let ctx = Context::create();
    let names = vec![String::from("first"), String::from("second")];
    let linked = ctx.create_module("tails");
    for index in 0..2 {
        let mut f =
            Function::new(&ctx, ctx.create_module("part"), names[index].clone(), BOOL).unwrap();
        f.tail_group(names.clone(), index, false).unwrap();
        f.parameter(ARG).unwrap();
        f.start().unwrap();
        let cond = Address { ty: BOOL, ..TMP };
        let next = Address { index: 1, ..TMP };
        f.declare(cond).unwrap();
        f.declare(next).unwrap();
        f.constant(0, INT, 1).unwrap();
        f.binary(cond, 2, ARG, ONE).unwrap();
        f.if_begin(cond).unwrap();
        f.boolean(cond, index == 0).unwrap();
        f.return_value(cond).unwrap();
        f.if_end().unwrap();
        f.binary(next, 7, ARG, ONE).unwrap();
        f.tail_call(1 - index, &[next]).unwrap();
        f.finish().unwrap();
        linked.link_in_module(f.module).unwrap();
    }
    linked.verify().unwrap();
    let ir = linked.print_to_string().to_string();
    assert_eq!(ir.matches("switch i32").count(), 1, "{ir}");
    assert_eq!(ir.matches("call void @first_loop").count(), 2, "{ir}");
    assert!(
        ir.contains("call i32 @first_step") && ir.contains("call i32 @second_step"),
        "{ir}"
    );
    assert!(
        !ir.contains("call i32 @first(") && !ir.contains("call i32 @second("),
        "{ir}"
    );
}

#[test]
fn shared_math_mode_and_llvm_intrinsics() {
    use math::FastMath::{self, Balanced, Fast, Strict};
    assert_eq!(FastMath::parse(""), Some(Balanced));
    assert_eq!(FastMath::parse("balanced"), Some(Balanced));
    assert_eq!(FastMath::parse("strict"), Some(Strict));
    assert_eq!(FastMath::parse("fast"), Some(Fast));
    assert_eq!(FastMath::parse("1"), None);
    for mode in [Strict, Balanced, Fast] {
        let c = Context::create();
        let m = c.create_module("math");
        let b = c.create_builder();
        let double = c.f64_type();
        let f = m.add_function("test", double.fn_type(&[double.into()], false), None);
        b.position_at_end(c.append_basic_block(f, "entry"));
        let x = f.get_first_param().unwrap().into_float_value();
        let math = math::Math::new(&c, &b, &m);
        let mut y = x;
        for op in ["sinh", "cosh", "tanh"] {
            assert_eq!(
                math::result(false, op, &[function::FLOAT]),
                Some(function::FLOAT)
            );
            y = math.utility(op, &[y.into()]).unwrap().into_float_value();
        }
        let sum = b.build_float_add(x, y, "sum").unwrap();
        let ratio = b.build_float_div(sum, x, "ratio").unwrap();
        let small = b.build_float_trunc(x, c.f32_type(), "single").unwrap();
        b.build_float_mul(small, small, "product").unwrap();
        b.build_return(Some(&ratio)).unwrap();
        math::apply_fast_math(&m, mode).unwrap();
        m.verify().unwrap();
        let ir = m.print_to_string().to_string();
        for op in ["sinh", "cosh", "tanh"] {
            assert!(ir.contains(&format!("@llvm.{op}.f64")), "{ir}");
        }
        assert_eq!(
            ir.contains("call afn double @llvm.tanh"),
            mode == Fast,
            "{ir}"
        );
        assert_eq!(ir.contains("fdiv arcp"), mode == Fast, "{ir}");
        assert_eq!(
            ir.contains("fadd reassoc contract double"),
            mode == Fast,
            "{ir}"
        );
        assert_eq!(ir.contains("contract float"), mode != Strict, "{ir}");
        assert!(!ir.contains("nnan") && !ir.contains("ninf"), "{ir}");
    }
}

#[test]
fn hyperbolic_intrinsics_emit_native_objects() {
    for triple in [
        c"aarch64-linux-android24",
        c"x86_64-pc-windows-msvc",
        c"arm64-apple-macosx13.0",
        c"x86_64-unknown-linux-gnu",
        c"wasm32-unknown-emscripten",
    ] {
        let owner = session(triple, 1);
        let machine = unsafe { &*owner.0 }.machine.as_ref().unwrap();
        let c = Context::create();
        let m = module(&c, machine, "hyperbolic");
        let b = c.create_builder();
        let double = c.f64_type();
        let math = math::Math::new(&c, &b, &m);
        for name in ["sinh", "cosh", "tanh"] {
            let f = m.add_function(
                &format!("test_{name}"),
                double.fn_type(&[double.into()], false),
                None,
            );
            b.position_at_end(c.append_basic_block(f, "entry"));
            let y = math.utility(name, &[f.get_first_param().unwrap()]).unwrap();
            b.build_return(Some(&y)).unwrap();
        }
        math::apply_fast_math(&m, math::FastMath::Fast).unwrap();
        m.verify().unwrap();
        m.run_passes("default<O2>", machine, PassBuilderOptions::create())
            .unwrap();
        machine
            .write_to_memory_buffer(&m, FileType::Object)
            .unwrap();
    }
}

#[test]
fn textual_ir_with_module_assembly_becomes_an_object() {
    // The exporter emits the tables of a game library this way.
    for triple in [
        c"arm64-apple-macosx13.0",
        c"aarch64-linux-android24",
        c"x86_64-pc-windows-msvc",
        c"armv7a-linux-androideabi24",
    ] {
        let session = session(triple, 1);
        let file = path("library");
        let ir = c"module asm \".globl stub\"\nmodule asm \"stub:\"\n@table = constant [1 x ptr] [ptr @body]\ndefine internal void @body() { ret void }";
        let output = file.to_str().unwrap();
        assert_eq!(godot_llvm_emit_ir(session.0, ir.as_ptr(), file.as_ptr()), 0);
        assert!(!fs::read(output).unwrap().is_empty());
        fs::remove_file(output).unwrap();
        assert_eq!(
            godot_llvm_emit_ir(session.0, c"@broken = ".as_ptr(), file.as_ptr()),
            -1
        );
    }
}
