use super::*;
use crate::{
    function::{BOOL, FLOAT, INT, PARAMETER, VECTOR2, VECTOR3},
    native::Exit,
    profile,
};
use inkwell::{
    OptimizationLevel,
    context::Context,
    passes::PassBuilderOptions,
    targets::{CodeModel, InitializationConfig, RelocMode, Target, TargetTriple},
};

const X: u32 = 0x50000003;
const Y: u32 = 0x40000004;
const TMP: u32 = 0x60000000;
const ONE: u32 = 0x30000000;
const HALF: u32 = ONE + 1;
const FIELD: u32 = 0x20000001;

fn program(key: u32) -> Program {
    let mut p = Program::new(format!("godot_llvm_fn_{key}"));
    p.key = key;
    p.owner = 10;
    p.constant(0, INT, 1);
    p.constant(1, FLOAT, 0.5f64.to_bits());
    p
}

fn resolved() -> Project {
    let mut project = Project::default();
    project.resolve(&profile::Profile::default());
    project
}

impl Program {
    fn op(&mut self, helper: &str, args: &[u32]) -> usize {
        let i = self.events.len();
        self.events
            .push(Event::Emit(helper.into(), args.to_vec(), None));
        i
    }
    fn flow(&mut self, name: &str) {
        self.events.push(Event::Control(name.into(), 0));
    }
    fn call(&mut self, key: u32, slot: u32) {
        self.events.push(Event::Emit(
            "infer_call".into(),
            vec![TMP, 1 << 28, 12, key, 1],
            Some(vec![slot]),
        ));
    }
    fn mul(&mut self, slot: u32) -> usize {
        self.op("math_binary", &[TMP, 8, slot, slot, 0, 0, 0])
    }
    fn ir(&self, project: &Project) -> String {
        self.lowered(project, profile::Profile::default(), false)
    }
    // With optimize, link the frame operations and run the O2 pipeline.
    fn lowered(&self, project: &Project, feedback: profile::Profile, optimize: bool) -> String {
        static INIT: std::sync::Once = std::sync::Once::new();
        INIT.call_once(|| Target::initialize_all(&InitializationConfig::default()));
        let triple = TargetTriple::create("aarch64-linux-android24");
        let machine = Target::from_triple(&triple)
            .unwrap()
            .create_target_machine(
                &triple,
                "generic",
                "",
                OptimizationLevel::Default,
                RelocMode::PIC,
                CodeModel::Default,
            )
            .unwrap();
        let ctx = Context::create();
        let module = ctx.create_module("test");
        if optimize {
            module.set_triple(&triple);
            module.set_data_layout(&machine.get_target_data().get_data_layout());
        }
        let mut f = Native::new(&ctx, module, self.symbol.clone()).unwrap();
        f.inline = true;
        f.profile = feedback.into();
        for (&slot, &(tag, bits)) in &self.constants {
            f.constant(slot & 0x0fff_ffff, tag, bits);
        }
        self.lower(&mut f, project).unwrap();
        f.finish().unwrap();
        f.module.verify().unwrap();
        if optimize {
            crate::frame::link(&f.module).unwrap();
            f.module
                .run_passes("default<O2>", &machine, PassBuilderOptions::create())
                .unwrap();
            f.module.verify().unwrap();
        }
        f.module.print_to_string().to_string()
    }
    fn tails_with(&self, feedback: &profile::Profile) -> HashMap<usize, join::Tail> {
        let project = resolved();
        let a = self.analyze(&project, &[]);
        self.tails(&project, &a, feedback)
    }
}

// Joins whose predecessors were all routed into tail copies.
fn unreachable_joins(ir: &str) -> usize {
    ir.lines()
        .filter(|l| l.starts_with("join") && l.contains("No predecessors"))
        .count()
}

impl Analysis {
    fn tag(&self, at: usize, slot: u32) -> u32 {
        self.hints
            .get(&at)
            .and_then(|h| h.get(&slot))
            .map_or(0, |h| h.tag)
    }
}

#[test]
fn copies_keep_ssa_and_allow_a_new_type_in_the_same_slot() {
    let mut p = program(1);
    p.op("assign", &[Y, ONE, 0]);
    p.op("line", &[10]);
    let first = p.mul(Y);
    p.op("assign", &[Y, TMP, 0]);
    p.op("assign", &[Y, HALF, 0]);
    let last = p.mul(Y);
    let a = p.analyze(&Project::default(), &[]);
    assert_eq!((a.tag(first, Y), a.tag(last, Y)), (INT, FLOAT));
    let ir = p.ir(&resolved());
    assert!(ir.contains("local.slot") && ir.contains("godot_llvm_rt_assign"));
    assert!(ir.contains("godot_llvm_rt_binary"));
}

#[test]
fn is_typeof_and_match_refine_only_the_tested_value() {
    let mut p = program(2);
    p.op("test", &[TMP, X, VECTOR3, 0, 0]);
    p.op("truth", &[TMP]);
    p.flow("if");
    let vector = p.mul(X);
    p.flow("return");
    p.flow("endif");
    p.constant(2, INT, INT as u64);
    p.op("typeof", &[TMP, X]);
    p.op("math_binary", &[TMP + 1, 0, TMP, ONE + 2, BOOL, INT, INT]);
    p.op("truth", &[TMP + 1]);
    p.flow("if");
    let number = p.mul(X);
    p.flow("endif");
    p.op("typeof", &[TMP, X]);
    p.events.push(Event::Switch(
        TMP,
        vec![AotCase {
            key: FLOAT as i64,
            arm: 0,
        }],
        2,
        1,
    ));
    p.flow("case");
    let float = p.mul(X);
    p.flow("case");
    let other = p.mul(X);
    p.flow("endmatch");
    p.op("test", &[TMP, X, INT, 0, 0]);
    p.op("assign", &[X, HALF, 0]);
    p.op("truth", &[TMP]);
    p.flow("if");
    let replaced = p.mul(X);
    p.flow("endif");
    let a = p.analyze(&Project::default(), &[]);
    assert_eq!(a.tag(vector, X), VECTOR3);
    assert_eq!(a.tag(number, X), INT);
    assert_eq!(a.tag(float, X), FLOAT);
    assert_eq!(a.tag(other, X), 0);
    assert_eq!(a.tag(replaced, X), FLOAT);
}

#[test]
fn loop_fixed_point_handles_continue_break_and_zero_iterations() {
    for (value, expected) in [(ONE, INT), (HALF, 0)] {
        let mut p = program(3);
        p.op("assign", &[Y, ONE, 0]);
        p.flow("loop");
        p.op("truth", &[X]);
        p.flow("body");
        let body = p.mul(Y);
        p.op("truth", &[X]);
        p.flow("if");
        p.flow("break");
        p.flow("endif");
        p.op("assign", &[Y, value, 0]);
        p.flow("continue");
        p.op("assign", &[Y, HALF, 0]); // unreachable
        p.flow("endloop");
        let exit = p.mul(Y);
        let a = p.analyze(&Project::default(), &[]);
        assert_eq!((a.tag(body, Y), a.tag(exit, Y)), (expected, expected));
    }
}

#[test]
fn range_backedge_carries_integer_accumulator() {
    let mut p = program(4);
    p.op("assign", &[Y, ONE, 0]);
    p.op("range", &[Y + 2, Y + 1, 0, 1]);
    p.flow("for");
    p.op("range", &[Y + 2, Y + 1, 0, 0]);
    p.flow("for_next");
    let body = p.op("math_binary", &[TMP, 6, Y, Y + 1, 0, 0, 0]);
    p.op("assign", &[Y, TMP, 0]);
    p.flow("endloop");
    let exit = p.mul(Y);
    let a = p.analyze(&Project::default(), &[]);
    assert_eq!(
        (a.tag(body, Y), a.tag(body, Y + 1), a.tag(exit, Y)),
        (INT, INT, INT)
    );
    assert!(p.ir(&resolved()).contains("add i64"));
}

fn square() -> Program {
    let mut p = program(1);
    p.params.push(Address {
        kind: PARAMETER,
        index: 3,
        ty: 0,
    });
    p.inline_dynamic = true;
    p.events.push(Event::Declare(
        X,
        TypeInfo {
            kind: 0,
            builtin: 0,
            native_name: 0,
            script: 0,
            element: 0,
            value: 0,
        },
        0,
        0,
    ));
    p.mul(X);
    p.op("result", &[TMP, 0]);
    p.flow("return");
    p
}

#[test]
fn signatures_propagate_across_scripts_with_bounded_guarded_versions() {
    let mut project = Project::default();
    let mut caller = program(3);
    caller.call(2, ONE);
    caller.call(1, HALF);
    caller.constant(2, VECTOR3, 0);
    caller.call(1, ONE + 2);
    let mut wrapper = program(2);
    wrapper.params.push(Address {
        kind: PARAMETER,
        index: 3,
        ty: 0,
    });
    wrapper.call(1, X);
    wrapper.op("result", &[TMP, 0]);
    project.collect(caller);
    project.collect(wrapper);
    project.collect(square());
    project.resolve(&profile::Profile::default());
    assert_eq!(project.result(1, &[FLOAT]).tag(), FLOAT);
    let ir = square().ir(&project);
    assert_eq!(ir.matches("define internal").count(), 2);
    assert!(ir.contains("signature.miss") && ir.contains("godot_llvm_rt_binary"));
    let mut direct = program(5);
    direct.call(1, HALF);
    let ir = direct.ir(&project);
    assert!(
        ir.contains("call double @godot_llvm_fn_1_inferred_3") && ir.contains("godot_llvm_rt_call")
    );
}

#[test]
fn mutable_contents_are_hints_and_alias_writes_kill_them() {
    for dict in [0, 1] {
        let mut p = program(1);
        p.events.push(Event::Emit(
            "container".into(),
            vec![Y, dict, 0, 0, 0, 0, 0, 0],
            Some(vec![ONE, ONE]),
        ));
        p.op("assign", &[Y + 1, Y, 0]);
        p.op("get", &[TMP, Y, ONE]);
        let before = p.mul(TMP);
        p.op("set", &[Y + 1, ONE, HALF]);
        p.op("get", &[TMP, Y, ONE]);
        let after = p.mul(TMP);
        let a = p.analyze(&Project::default(), &[]);
        assert_eq!((a.tag(before, TMP), a.tag(after, TMP)), (INT, 0));
    }
}

#[test]
fn field_hints_are_scoped_to_the_owner_and_await_kills_locals() {
    let mut init = program(1);
    init.op("assign", &[FIELD, ONE, 0]);
    let mut project = Project::default();
    project.collect(init);
    project.resolve(&profile::Profile::default());
    let mut reader = program(2);
    let at = reader.mul(FIELD);
    reader.op("assign", &[Y, TMP, 0]);
    reader.op("await", &[TMP, X]);
    let resume = reader.mul(Y);
    let a = reader.analyze(&project, &[]);
    assert_eq!(a.tag(at, FIELD), INT);
    assert_eq!(a.tag(resume, Y), 0);
    reader.owner = 11;
    assert_eq!(reader.analyze(&project, &[]).tag(at, FIELD), 0);
}

#[test]
fn feedback_selects_a_signature_without_call_sites_but_keeps_fallback() {
    let site = profile::site(&square().symbol, 0, false);
    let feedback =
        profile::Profile::parse("test", &format!("test\n{site} 514 12\n{site} 771 1\n")).unwrap();
    let mut project = Project::default();
    project.collect(square());
    project.resolve(&feedback);
    let ir = square().ir(&project);
    assert!(ir.contains("define internal i64") && ir.contains("signature.miss"));
    assert!(ir.contains("godot_llvm_rt_binary"));
    let mut effect = square();
    effect
        .events
        .insert(1, Event::Emit("call".into(), vec![Y, 0, 9], Some(vec![])));
    let ir = effect.ir(&project);
    assert!(!ir.contains("signature.hit"));
    assert_eq!(ir.matches("call i32 @godot_llvm_rt_call").count(), 1);
}

#[test]
fn nullable_merge_and_early_exit_keep_the_non_null_tag() {
    let mut p = program(1);
    p.op("truth", &[X]);
    p.flow("if");
    p.op("assign", &[Y, ONE, 0]);
    p.flow("else");
    p.op("reset", &[Y, 0]);
    p.flow("endif");
    p.op("math_binary", &[TMP, 0, Y, 7 << 28, BOOL, 0, 0]);
    p.op("truth", &[TMP]);
    p.flow("if");
    p.flow("return");
    p.flow("endif");
    let at = p.mul(Y);
    assert_eq!(p.analyze(&Project::default(), &[]).tag(at, Y), INT);
}

#[test]
fn pure_locals_fold_inside_a_parameterless_kernel() {
    let mut p = program(1);
    p.constant(0, INT, 10);
    p.constant(1, INT, 20);
    p.constant(2, INT, 5);
    p.op("assign", &[Y, ONE, 0]);
    p.op("assign", &[Y + 1, HALF, 0]);
    p.op("math_binary", &[TMP, 8, Y, Y + 1, 0, 0, 0]);
    p.op("assign", &[Y + 2, TMP, 0]);
    p.op("math_binary", &[TMP, 6, Y + 2, ONE + 2, 0, 0, INT]);
    p.op("result", &[TMP, 0]);
    p.flow("return");
    let ir = p.ir(&resolved());
    assert!(ir.contains("ret i64 205") && ir.contains("godot_llvm_rt_result_payload"));
}

#[test]
fn return_hint_flows_back_through_an_untyped_wrapper() {
    // The leaf is discovered before its callers. Only the outermost call
    // has a constant, so a single forward scan would miss the signature.
    let mut project = Project::default();
    let mut wrapper = program(2);
    wrapper.params.push(Address {
        kind: PARAMETER,
        index: 3,
        ty: 0,
    });
    wrapper.call(1, X);
    wrapper.op("result", &[TMP, 0]);
    let mut outer = program(3);
    outer.call(2, ONE);
    outer.op("result", &[TMP, 0]);
    project.collect(square());
    project.collect(wrapper);
    project.collect(outer);
    project.resolve(&profile::Profile::default());
    assert_eq!(project.result(1, &[INT]).tag(), INT);
    assert_eq!(project.result(2, &[INT]).tag(), INT);
    assert_eq!(project.result(3, &[]).tag(), INT);
    assert!(square().ir(&project).contains("define internal i64"));
}

#[test]
fn virtual_call_retains_dispatch_even_with_an_exact_argument_hint() {
    let mut project = Project::default();
    let mut caller = program(2);
    caller.call(1, ONE);
    project.collect(caller);
    project.collect(square());
    project.resolve(&profile::Profile::default());
    let mut dynamic = program(3);
    dynamic.events.push(Event::Emit(
        "infer_call".into(),
        vec![TMP, X, 12, 1, 0],
        Some(vec![ONE]),
    ));
    let ir = dynamic.ir(&project);
    assert!(ir.contains("godot_llvm_rt_call") && !ir.contains("define internal"));
}

#[test]
fn worklist_crosses_long_call_chains_and_terminates_on_cycles() {
    let mut project = Project::default();
    project.collect(square());
    for key in 2..=18 {
        let mut wrapper = program(key);
        wrapper.params = square().params;
        wrapper.call(key - 1, X);
        wrapper.op("result", &[TMP, 0]);
        project.collect(wrapper);
    }
    let mut root = program(19);
    root.call(18, ONE);
    root.op("result", &[TMP, 0]);
    project.collect(root);
    for (a, b) in [(20, 21), (21, 20)] {
        let mut recursive = program(a);
        recursive.call(b, ONE);
        recursive.params = square().params;
        recursive.op("result", &[TMP, 0]);
        project.collect(recursive);
    }
    project.resolve(&profile::Profile::default());
    assert_eq!(project.result(19, &[]).tag(), INT);
    assert_eq!(project.result(20, &[INT]).tag(), 0);
}

#[test]
fn split_correlated_pairs_without_cross_product() {
    let mut p = program(1);
    p.constant(2, VECTOR3, 0);
    p.op("truth", &[X]);
    p.flow("if");
    p.op("assign", &[Y, ONE + 2, 0]);
    p.op("assign", &[Y + 1, HALF, 0]);
    p.flow("else");
    p.op("assign", &[Y, ONE, 0]);
    p.op("assign", &[Y + 1, ONE, 0]);
    p.flow("endif");
    p.op("line", &[40]);
    let fixed = [TMP, 8, Y, Y + 1, 0, 0, 0];
    let i = p.op("math_binary", &fixed);
    p.op("math_binary", &[TMP + 1, 6, TMP, Y, 0, 0, 0]);
    let mut a = p.analyze(&resolved(), &[]);
    assert_eq!(a.pairs[&i].len(), 2);
    assert_eq!(a.split(i, &fixed), [(INT, INT), (VECTOR3, FLOAT)]);
    let ir = p.ir(&resolved());
    assert!(!ir.contains("godot_llvm_rt_pair"));
    assert!(
        ir.contains("mul i64")
            && ir.contains("fmul <3 x float>")
            && ir.contains("fadd <3 x float>")
    );
    // Each branch enters its own copy of the chain. The general copy at the
    // join keeps its operators but has no predecessor.
    assert_eq!(unreachable_joins(&ir), 1, "{ir}");
    assert_eq!(ir.matches("call i32 @godot_llvm_rt_binary").count(), 6);
    let tails = p.tails_with(&profile::Profile::default());
    let tail = &tails[&(i - 1)];
    assert_eq!((tail.copies.len(), tail.exit), (2, Exit::Finish));
    let optimized = p.lowered(&resolved(), profile::Profile::default(), true);
    assert!(optimized.contains("fmul <3 x float>"), "{optimized}");
}

#[test]
fn small_union_survives_copy_and_a_single_operator() {
    let mut p = program(1);
    p.op("truth", &[X]);
    p.flow("if");
    p.op("assign", &[Y, HALF, 0]);
    p.flow("else");
    p.op("assign", &[Y, ONE, 0]);
    p.flow("endif");
    p.op("assign", &[Y + 1, Y, 0]);
    let i = p.mul(Y + 1);
    let mut a = p.analyze(&resolved(), &[]);
    a.pairs.clear(); // Exercise union splitting independently of the CFG versions.
    assert_eq!(
        a.split(i, &[TMP, 8, Y + 1, Y + 1, 0, 0, 0]),
        [(INT, INT), (FLOAT, FLOAT)]
    );
    let ir = p.ir(&resolved());
    assert!(
        ir.contains("mul i64") && ir.contains("fmul double") && ir.contains("godot_llvm_rt_binary")
    );
}

fn partial() -> Program {
    let mut p = program(1);
    p.inline_dynamic = true;
    for index in 3..=5 {
        p.params.push(Address {
            kind: PARAMETER,
            index,
            ty: 0,
        });
    }
    p.op("math_binary", &[TMP, 8, X, X + 2, 0, 0, 0]);
    p.op("math_binary", &[TMP + 1, 6, TMP, ONE, 0, 0, INT]);
    p.op("result", &[TMP + 1, 0]);
    p.flow("return");
    p
}

#[test]
fn partial_versions_share_guards_and_ignore_only_unused_inputs() {
    let mut caller = program(2);
    for slot in [ONE, HALF] {
        caller.events.push(Event::Emit(
            "infer_call".into(),
            vec![TMP, 1 << 28, 12, 1, 1],
            Some(vec![ONE, X, slot]),
        ));
    }
    let mut project = Project::default();
    project.collect(partial());
    project.collect(caller);
    project.resolve(&profile::Profile::default());
    let ir = partial().ir(&project);
    assert!(ir.contains("_inferred_2_0_2(i64") && ir.contains("_inferred_2_0_3(i64"));
    let entry = ir.split("signature.miss:").next().unwrap();
    assert_eq!(
        entry.matches("call ptr @godot_llvm_inline_payload").count(),
        1
    );
    assert!(!ir.contains("inline_payload(ptr %2, i32 4,"));
    let mut used = partial();
    used.events.insert(
        0,
        Event::Emit(
            "math_binary".into(),
            vec![TMP + 2, 6, X + 1, ONE, 0, 0, INT],
            None,
        ),
    );
    assert!(!used.ir(&project).contains("signature.hit"));
}

#[test]
fn pure_fixed_calls_keep_elements_but_virtual_and_unknown_calls_invalidate() {
    let mut caller = program(2);
    caller.call(1, ONE);
    let mut project = Project::default();
    project.collect(square());
    project.collect(caller);
    project.resolve(&profile::Profile::default());
    for (key, fixed, expected) in [(1, 1, INT), (1, 0, 0), (3, 1, 0)] {
        let mut p = program(4);
        p.events.push(Event::Emit(
            "container".into(),
            vec![Y, 0, 0, 0, 0, 0, 0, 0],
            Some(vec![ONE, ONE]),
        ));
        p.events.push(Event::Emit(
            "infer_call".into(),
            vec![TMP, 1 << 28, 12, key, fixed],
            Some(vec![ONE]),
        ));
        p.op("get", &[TMP, Y, ONE]);
        let at = p.mul(TMP);
        assert_eq!(p.analyze(&project, &[]).tag(at, TMP), expected);
    }
}

#[test]
fn index_ranges_widen_on_overflow_and_handle_descending_ranges() {
    use super::types::Interval;
    assert_eq!(
        Interval(i64::MAX, i64::MAX).arithmetic(6, Interval(1, 1)),
        None
    );
    assert_eq!(
        Interval::induction(
            Some(Interval(4, 4)),
            Some(Interval(-1, -1)),
            Some(Interval(-1, -1))
        ),
        Some(Interval(0, 4))
    );
    for (bits, tag) in [(2, 286), (-2i64 as u64, 30)] {
        let mut p = program(1);
        p.constant(2, INT, bits);
        p.op("assign", &[Y, ONE + 2, 0]);
        p.op("math_binary", &[TMP, 6, Y, ONE, INT, INT, INT]);
        p.op("packed_get", &[TMP + 1, X, TMP, 30, INT]);
        let ir = p.ir(&resolved());
        assert!(
            ir.lines()
                .any(|line| line.contains("call ptr @godot_llvm_rt_packed_at")
                    && line.contains(&format!("i32 {tag},")))
        );
        assert!(ir.contains("godot_llvm_rt_get"));
    }
}

#[test]
fn profile_ties_favor_direct_calls_and_hot_vectors_can_win() {
    for (hits, preferred) in [(2, INT), (200, VECTOR3)] {
        let site = profile::site(&square().symbol, 0, false);
        let feedback = profile::Profile::parse(
            "test",
            &format!("test\n{site} 514 1\n{site} 514 1\n{site} 771 2\n{site} 2313 {hits}\n"),
        )
        .unwrap();
        let mut caller = program(2);
        caller.call(1, ONE);
        caller.call(1, HALF);
        let mut project = Project::default();
        project.collect(square());
        project.collect(caller);
        project.resolve(&feedback);
        assert_eq!(project.preferred(1), [preferred]);
        let ir = square().ir(&project);
        assert_eq!(ir.matches("define internal").count(), 2);
        if hits == 2 {
            assert!(ir.contains("_inferred_2") && ir.contains("_inferred_3"));
            assert_eq!(feedback.tags(site), None);
        }
    }
}

#[test]
fn integer_comparison_bounds_only_the_matching_edge() {
    let mut p = program(1);
    p.constant(2, INT, 0);
    p.params.push(Address {
        kind: PARAMETER,
        index: 3,
        ty: INT,
    });
    p.op("math_binary", &[TMP, 3, ONE + 2, X, BOOL, INT, INT]);
    p.op("truth", &[TMP]);
    p.flow("if");
    let positive = p.op("packed_get", &[TMP, Y, X, 30, INT]);
    p.flow("else");
    let negative = p.op("packed_get", &[TMP, Y, X, 30, INT]);
    p.flow("endif");
    let merged = p.op("packed_get", &[TMP, Y, X, 30, INT]);
    let a = p.analyze(&resolved(), &[]);
    assert!(a.hints[&positive][&X].nonnegative);
    assert!(!a.hints[&negative][&X].nonnegative);
    assert!(!a.hints[&merged][&X].nonnegative);
}

#[test]
fn partial_context_keeps_unknown_effects_in_the_frame() {
    let mut p = partial();
    p.events.insert(
        1,
        Event::Emit("call".into(), vec![TMP + 2, X + 1, 12], Some(vec![])),
    );
    let mut caller = program(2);
    caller.events.push(Event::Emit(
        "infer_call".into(),
        vec![TMP, 1 << 28, 12, 1, 1],
        Some(vec![ONE, X, ONE]),
    ));
    let mut project = Project::default();
    project.collect(p);
    project.collect(caller);
    project.resolve(&profile::Profile::default());
    assert_eq!(project.preferred(1), [INT, 0, INT]);
    assert!(!project.pure(1, &[INT, 0, INT]));
    let mut frame = partial();
    frame.events.insert(
        1,
        Event::Emit("call".into(), vec![TMP + 2, X + 1, 12], Some(vec![])),
    );
    let ir = frame.ir(&project);
    assert!(!ir.contains("signature.hit") && ir.contains("mul i64"));
    assert_eq!(ir.matches("call i32 @godot_llvm_rt_call").count(), 1);
}

#[test]
fn monomorphic_profile_combines_parameters_from_separate_operators() {
    let mut p = partial();
    p.events[1] = Event::Emit(
        "math_binary".into(),
        vec![TMP + 1, 6, TMP, X + 1, 0, 0, 0],
        None,
    );
    let s0 = profile::site(&p.symbol, 0, false);
    let s1 = profile::site(&p.symbol, 1, false);
    let feedback =
        profile::Profile::parse("test", &format!("test\n{s0} 514 17\n{s1} 515 17\n")).unwrap();
    let mut project = Project::default();
    project.collect(p);
    project.resolve(&feedback);
    assert_eq!(project.preferred(1), [INT, FLOAT, INT]);
}

impl Program {
    fn literal(&mut self, dst: u32, dict: bool, slots: &[u32]) {
        self.events.push(Event::Emit(
            "container".into(),
            vec![dst, dict.into(), 0, 0, 0, 0, 0, 0],
            Some(slots.to_vec()),
        ));
    }
}

#[test]
fn separate_allocations_and_disjoint_keys_survive_an_alias_write() {
    let mut p = program(1);
    p.constant(2, INT, (-7i64) as u64);
    p.constant(3, INT, 9000000);
    p.literal(Y, true, &[ONE + 2, ONE, ONE + 3, HALF]);
    p.literal(Y + 1, false, &[ONE, ONE]);
    p.op("assign", &[Y + 2, Y, 0]);
    p.op("set", &[Y + 2, ONE + 2, HALF]);
    let changed = p.op("get", &[TMP, Y, ONE + 2]);
    let other = p.op("get", &[TMP, Y, ONE + 3]);
    let fresh = p.op("get", &[TMP, Y + 1, ONE]);
    p.op("set", &[X, ONE, HALF]);
    let unknown = p.op("get", &[TMP, Y + 1, ONE]);
    let a = p.analyze(&resolved(), &[]);
    assert_eq!(a.lookups[&changed].shape & 255, 0);
    assert_eq!(a.lookups[&other].shape & 255, FLOAT);
    assert_eq!(a.lookups[&fresh].shape, 256 | INT);
    assert_eq!(a.lookups[&unknown].shape & 255, 0);
}

#[test]
fn array_and_dictionary_guards_replay_the_original_helper() {
    let mut p = program(2);
    p.literal(Y, false, &[ONE, ONE]);
    p.op("get", &[TMP, Y, ONE]);
    p.mul(TMP);
    p.literal(Y, true, &[ONE, HALF]);
    p.events.push(Event::Emit(
        "dict_method".into(),
        vec![TMP, Y, 2, 11, 0],
        Some(vec![ONE, ONE]),
    ));
    p.mul(TMP);
    let ir = p.ir(&resolved());
    for name in ["array_payload", "dict_payload", "get", "dict_method"] {
        assert!(ir.contains(&format!("godot_llvm_rt_{name}(")), "{ir}");
    }
}

#[test]
fn loop_versions_dispatch_before_side_effects_and_keep_dynamic_fallback() {
    fn body() -> Program {
        let mut p = program(1);
        p.params = square().params;
        p.flow("loop");
        p.op("truth", &[X]);
        p.flow("body");
        p.mul(X);
        p.flow("break");
        p.flow("endloop");
        p
    }
    let mut caller = program(2);
    caller.call(1, ONE);
    caller.call(1, HALF);
    let mut project = Project::default();
    project.collect(body());
    project.collect(caller);
    project.resolve(&profile::Profile::default());
    let ir = body().ir(&project);
    assert!(
        ir.contains("frame.alternative") && ir.contains("mul i64") && ir.contains("fmul double")
    );
    assert_eq!(ir.matches("call i32 @godot_llvm_rt_binary(").count(), 2);
}

#[test]
fn paired_types_cross_loop_backedges_and_intervening_assignments() {
    let mut p = program(1);
    p.op("assign", &[Y, ONE, 0]);
    p.op("assign", &[Y + 1, HALF, 0]);
    p.flow("loop");
    p.op("truth", &[X]);
    p.flow("body");
    for i in 2..12 {
        p.op("assign", &[Y + i, ONE, 0]);
    }
    let at = p.op("math_binary", &[TMP, 8, Y, Y + 1, 0, 0, 0]);
    p.op("assign", &[Y, HALF, 0]);
    p.op("assign", &[Y + 1, ONE, 0]);
    p.flow("endloop");
    let a = p.analyze(&resolved(), &[]);
    assert_eq!(a.pairs[&at], [(INT, FLOAT), (FLOAT, INT)]);
}

fn card_script(key: u32, owner: u32, src: u32) -> Program {
    let mut p = program(key);
    p.owner = owner;
    p.members.push((
        42,
        Member {
            slot: FIELD,
            getter: 0,
            setter: false,
            declared: Fact::default(),
        },
    ));
    p.op("assign", &[FIELD, src, 0]);
    p
}

fn new_card(p: &mut Program, dst: u32, script: u32) {
    p.constructor = Some(17);
    let slot = ONE + script;
    p.classes.insert(slot, script);
    p.events.push(Event::Emit(
        "bound".into(),
        vec![dst, slot, 1, 17, 0],
        Some(vec![]),
    ));
}

#[test]
fn same_named_properties_are_scoped_by_script_even_after_a_wrapper() {
    let mut project = Project::default();
    let mut wrapper = program(1);
    wrapper.params.push(Address {
        kind: PARAMETER,
        index: 3,
        ty: 0,
    });
    wrapper.op("get_named", &[TMP, X, 42]);
    wrapper.op("result", &[TMP, 0]);
    project.collect(wrapper);
    let mut caller = program(2);
    new_card(&mut caller, Y, 11);
    caller.call(1, Y);
    caller.op("result", &[TMP, 0]);
    project.collect(caller);
    project.collect(card_script(3, 11, ONE));
    project.collect(card_script(4, 12, HALF));
    project.resolve(&profile::Profile::default());
    // The reader was analyzed before both the caller and the initializer.
    assert_eq!(project.result(2, &[]).tag(), INT);
    let mut p = program(5);
    new_card(&mut p, Y, 12);
    p.op("get_named", &[TMP, Y, 42]);
    let at = p.mul(TMP);
    let a = p.analyze(&project, &[]);
    assert_eq!(a.tag(at, TMP), FLOAT);
    assert!(!a.hints[&at][&TMP].exact);
}

#[test]
fn conflicting_object_arguments_do_not_select_an_arbitrary_class() {
    let mut project = Project::default();
    let mut reader = program(1);
    reader.params.push(Address {
        kind: PARAMETER,
        index: 3,
        ty: 0,
    });
    reader.op("get_named", &[TMP, X, 42]);
    reader.op("result", &[TMP, 0]);
    project.collect(reader);
    project.collect(card_script(2, 11, ONE));
    project.collect(card_script(3, 12, HALF));
    let mut caller = program(4);
    for owner in [11, 12] {
        new_card(&mut caller, Y, owner);
        caller.call(1, Y);
    }
    project.collect(caller);
    project.resolve(&profile::Profile::default());
    assert_eq!(project.argument(1, 0).script, 0);
    assert_eq!(project.result(1, &[]).tag(), 0);
}

#[test]
fn array_and_dictionary_results_keep_receivers_and_inherited_dispatch() {
    let mut project = Project::default();
    let mut base = program(1);
    base.owner = 11;
    base.method = 45;
    base.op("result", &[HALF, 0]);
    project.collect(base);
    let mut child = card_script(2, 12, ONE);
    child.parent = 11;
    project.collect(child);
    for dict in [false, true] {
        let mut maker = program(if dict { 4 } else { 3 });
        new_card(&mut maker, Y, 12);
        maker.literal(TMP, dict, if dict { &[ONE, Y] } else { &[Y] });
        maker.op("result", &[TMP, 0]);
        project.collect(maker);
    }
    project.resolve(&profile::Profile::default());
    for key in [3, 4] {
        let mut p = program(6);
        p.events.push(Event::Emit(
            "infer_call".into(),
            vec![TMP, 1 << 28, 9, key, 1],
            Some(vec![]),
        ));
        p.op("get", &[Y, TMP, ONE]);
        p.events
            .push(Event::Emit("call".into(), vec![TMP, Y, 44], Some(vec![])));
        let at = p.mul(TMP);
        let a = p.analyze(&project, &[]);
        assert_eq!(a.tag(at, TMP), FLOAT);
        assert!(!a.calls.last().unwrap().fixed);
        assert_eq!(a.calls.last().unwrap().callee, 1);
    }
}

#[test]
fn unique_method_name_only_predicts_the_declared_result() {
    fn method(key: u32) -> Program {
        let mut p = program(key);
        p.owner = key;
        p.method = 52;
        p.events.push(Event::Declare(
            u32::MAX,
            TypeInfo {
                kind: 1,
                builtin: 28,
                script: 0,
                native_name: 0,
                element: 1,
                value: 0,
            },
            FLOAT,
            0,
        ));
        p
    }
    let mut p = program(3);
    p.events
        .push(Event::Emit("call".into(), vec![TMP, X, 51], Some(vec![])));
    p.op("get", &[Y, TMP, ONE]);
    let at = p.mul(Y);
    // A built-in value can have a method with the same spelling.
    p.events
        .push(Event::Emit("call".into(), vec![TMP, ONE, 51], Some(vec![])));
    p.op("get", &[Y, TMP, ONE]);
    let builtin = p.mul(Y);
    for count in [1, 2] {
        let mut project = Project::default();
        for key in 1..=count {
            project.collect(method(key));
        }
        project.resolve(&profile::Profile::default());
        let a = p.analyze(&project, &[]);
        assert!(a.calls.is_empty());
        assert_eq!(a.tag(at, Y), if count == 1 { FLOAT } else { 0 });
        assert_eq!(a.tag(builtin, Y), 0);
        assert_eq!(a.named_results, usize::from(count == 1));
    }
}

#[test]
fn external_writes_use_the_receiver_class_and_respect_accessors() {
    for setter in [false, true] {
        let mut project = Project::default();
        let mut owner = card_script(1, 11, ONE);
        owner.members[0].1.setter = setter;
        project.collect(owner);
        let mut writer = program(2);
        new_card(&mut writer, Y, 11);
        writer.op("assign", &[TMP, Y, 0]);
        writer.op("set_named", &[TMP, HALF, 42]);
        project.collect(writer);
        project.resolve(&profile::Profile::default());
        // A setter receives the float, but may store something else.
        // A plain field gets conflicting int and float predictions.
        assert_eq!(project.field(11, FIELD).tag(), if setter { INT } else { 0 });
    }
}

#[test]
fn getter_summary_wins_over_the_backing_field_and_preserves_effects() {
    let mut project = Project::default();
    let mut owner = card_script(1, 11, ONE);
    owner.members[0].1.getter = 77;
    project.collect(owner);
    let mut getter = program(2);
    getter.owner = 11;
    getter.method = 77;
    getter.op("result", &[HALF, 0]);
    project.collect(getter);
    project.resolve(&profile::Profile::default());
    let mut reader = program(3);
    new_card(&mut reader, Y, 11);
    reader.literal(X, false, &[ONE, ONE]);
    reader.op("get_named", &[TMP, Y, 42]);
    let first = reader.mul(TMP);
    reader.op("get", &[TMP, X, ONE]);
    let after = reader.mul(TMP);
    let a = reader.analyze(&project, &[]);
    assert_eq!(a.tag(first, TMP), FLOAT);
    assert_eq!(a.tag(after, TMP), 0);
    assert_eq!(a.calls.len(), 1);
    assert_eq!(a.calls[0].callee, 2);
}

// An integer match on X selects one of four assignments to Y, then Y * 1.
fn four_shapes() -> (Program, [usize; 5]) {
    let mut p = program(5);
    p.constant(2, VECTOR2, 0);
    p.constant(3, VECTOR3, 0);
    let switch = p.events.len();
    let cases = (0..4)
        .map(|arm| AotCase {
            key: 100 + i64::from(arm),
            arm,
        })
        .collect();
    p.events.push(Event::Switch(X, cases, 4, 4));
    let mut ends = [switch; 5];
    for (arm, value) in [ONE, HALF, ONE + 2, ONE + 3].into_iter().enumerate() {
        ends[arm] = p.events.len();
        p.events.push(Event::Control("case".into(), arm as u32));
        p.op("assign", &[Y, value, 0]);
    }
    ends[4] = p.events.len();
    p.flow("endmatch");
    p.op("math_binary", &[TMP + 1, 8, Y, ONE, 0, 0, INT]);
    p.op("result", &[TMP + 1, 0]);
    p.flow("return");
    // Arm n ends at the label of arm n + 1. The last arm ends at endmatch.
    (p, [ends[0], ends[1], ends[2], ends[3], ends[4]])
}

#[test]
fn tail_copies_prefer_vectors_without_a_profile() {
    let (p, ends) = four_shapes();
    let tails = p.tails_with(&profile::Profile::default());
    let tail = &tails[&(ends[4] + 1)];
    assert_eq!(tail.exit, Exit::Return);
    // Vector2 and Vector3 save more than scalars. Int precedes float in
    // source order. Float and the unknown default edge stay general.
    let expected = HashMap::from([(ends[3], 0), (ends[4], 1), (ends[1], 2)]);
    assert_eq!(tail.sources, expected);
    let ir = p.ir(&resolved());
    let copies = ir
        .lines()
        .filter(|l| l.starts_with("tail") && l.contains("preds = %"));
    assert_eq!(copies.count(), 3, "{ir}");
    p.lowered(&resolved(), profile::Profile::default(), true);
}

#[test]
fn tail_copies_follow_observed_operand_types() {
    let (p, ends) = four_shapes();
    let site = profile::site(&p.symbol, 0, false);
    let text = format!(
        "digest\n{site} {} 90\n{site} {} 10\n",
        FLOAT << 8 | INT,
        VECTOR3 << 8 | INT
    );
    let feedback = profile::Profile::parse("digest", &text).unwrap();
    let tails = p.tails_with(&feedback);
    // Shapes that the training run never observed get no copy.
    let expected = HashMap::from([(ends[2], 0), (ends[4], 1)]);
    assert_eq!(tails[&(ends[4] + 1)].sources, expected);
    let ir = p.lowered(&resolved(), feedback, false);
    assert!(ir.contains("fmul double"), "{ir}");
}

#[test]
fn elif_chain_routes_inner_edges_to_the_outer_tail() {
    let mut p = program(6);
    p.constant(2, VECTOR3, 0);
    p.op("truth", &[X]);
    p.flow("if");
    p.op("assign", &[Y, ONE, 0]);
    let outer = p.events.len();
    p.flow("else");
    p.op("truth", &[X]);
    p.flow("if");
    p.op("assign", &[Y, HALF, 0]);
    let inner = p.events.len();
    p.flow("else");
    p.op("assign", &[Y, ONE + 2, 0]);
    let last = p.events.len();
    p.flow("endif");
    p.flow("endif");
    let at = p.op("math_binary", &[TMP, 8, Y, Y + 1, 0, 0, INT]);
    p.op("result", &[TMP, 0]);
    p.flow("return");
    let tails = p.tails_with(&profile::Profile::default());
    let tail = &tails[&at];
    // The inner join is empty. Its own edges enter the outer copies.
    assert_eq!(tail.copies.len(), 3);
    let mut sources = tail.sources.keys().copied().collect::<Vec<_>>();
    sources.sort_unstable();
    assert_eq!(sources, [outer, inner, last]);
    let ir = p.ir(&resolved());
    // Only the dead inner join can still enter the general copy.
    assert_eq!(unreachable_joins(&ir), 1, "{ir}");
    assert!(
        ir.lines()
            .any(|l| l.starts_with("join:") && l.ends_with("preds = %join13"))
    );
    p.lowered(&resolved(), profile::Profile::default(), true);
}

#[test]
fn tail_inside_a_loop_rejoins_before_the_backedge() {
    let mut p = program(7);
    p.op("assign", &[Y + 1, ONE, 0]);
    p.flow("loop");
    p.op("truth", &[X]);
    p.flow("body");
    p.op("truth", &[X]);
    p.flow("if");
    p.op("assign", &[Y, ONE, 0]);
    p.flow("else");
    p.op("assign", &[Y, HALF, 0]);
    p.flow("endif");
    let at = p.op("math_binary", &[TMP, 6, Y, Y, 0, 0, 0]);
    p.op("assign", &[Y + 1, TMP, 0]);
    p.flow("endloop");
    let tails = p.tails_with(&profile::Profile::default());
    let tail = &tails[&at];
    assert_eq!((tail.end, tail.exit), (at + 1, Exit::Merge));
    let ir = p.ir(&resolved());
    assert!(ir.contains("add i64") && ir.contains("fadd double"), "{ir}");
    p.lowered(&resolved(), profile::Profile::default(), true);
}

#[test]
fn tail_copies_keep_profile_numbering_of_later_sites() {
    let mut p = program(8);
    p.op("truth", &[X]);
    p.flow("if");
    p.op("assign", &[Y, ONE, 0]);
    p.flow("else");
    p.op("assign", &[Y, HALF, 0]);
    p.flow("endif");
    let first = p.op("math_binary", &[TMP, 8, Y, ONE, 0, 0, INT]);
    p.op("truth", &[X]);
    p.flow("if");
    p.op("math_binary", &[TMP + 1, 6, X, X, 0, 0, 0]);
    p.flow("endif");
    // The second untyped operator is site 1 in the training build.
    let site = profile::site(&p.symbol, 1, false);
    let text = format!("digest\n{site} {} 5\n", INT << 8 | INT);
    let feedback = profile::Profile::parse("digest", &text).unwrap();
    assert_eq!(p.tails_with(&feedback)[&first].copies.len(), 2);
    let ir = p.lowered(&resolved(), feedback, false);
    // Without a profile the dynamic operands would be predicted as floats.
    assert_eq!(ir.matches("add i64").count(), 1, "{ir}");
}

#[test]
fn no_tail_without_different_numeric_operands() {
    let build = |left: u32, right: u32, suspend: bool| {
        let mut p = program(9);
        if suspend {
            p.flow("await");
        }
        p.op("truth", &[X]);
        p.flow("if");
        p.op("assign", &[Y, left, 0]);
        p.flow("else");
        p.op("assign", &[Y, right, 0]);
        p.flow("endif");
        p.mul(Y);
        p.tails_with(&profile::Profile::default()).len()
    };
    assert_eq!(build(ONE, HALF, false), 1);
    assert_eq!(build(ONE, ONE, false), 0);
    assert_eq!(build(ONE, HALF, true), 0);
}

#[test]
fn match_default_edge_enters_its_own_tail() {
    let mut p = program(10);
    p.constant(2, VECTOR3, 0);
    p.op("assign", &[Y, ONE + 2, 0]);
    let switch = p.events.len();
    p.events
        .push(Event::Switch(X, vec![AotCase { key: 1, arm: 0 }], 1, 1));
    p.events.push(Event::Control("case".into(), 0));
    p.op("assign", &[Y, HALF, 0]);
    let last = p.events.len();
    p.flow("endmatch");
    let at = p.op("math_binary", &[TMP, 8, Y, ONE, 0, 0, INT]);
    p.op("result", &[TMP, 0]);
    p.flow("return");
    // A key miss keeps the Vector3 from before the match.
    let tails = p.tails_with(&profile::Profile::default());
    let mut sources = tails[&at].sources.keys().copied().collect::<Vec<_>>();
    sources.sort_unstable();
    assert_eq!(sources, [switch, last]);
    let ir = p.ir(&resolved());
    assert!(
        ir.lines()
            .any(|l| l.starts_with("match.end") && l.contains("No predecessors")),
        "{ir}"
    );
    p.lowered(&resolved(), profile::Profile::default(), true);
}
