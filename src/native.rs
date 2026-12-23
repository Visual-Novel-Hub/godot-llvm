//! LLVM lowering for functions that use a Godot Variant stack. The only
//! persistent data crossing suspension points is in that stack. The entry
//! switch selects a continuation, including on repeated awaits in loops.
mod specialize;
use crate::{
    AotCase, Result, fatal,
    function::{self, Address, BOOL, FLOAT, INT},
    math, profile,
};
use inkwell::{
    IntPredicate,
    basic_block::BasicBlock,
    builder::Builder,
    context::Context,
    module::{Linkage, Module},
    types::{BasicMetadataTypeEnum, BasicType, BasicTypeEnum},
    values::{
        BasicMetadataValueEnum, BasicValue, BasicValueEnum, FunctionValue, InstructionValue,
        IntValue, PointerValue,
    },
};

use std::{
    cell::{Cell, RefCell},
    collections::{BTreeMap, HashMap},
};

enum ReadFallback {
    Get,
    ArrayIndex(u32),
    Dictionary(u32),
    Method(u32, u32, Vec<u32>, u32),
}

struct Lookup {
    base: u32,
    key: u32,
    shape: u32,
    array: bool,
    fallback: ReadFallback,
}

// Only the value, never the borrowed buffer pointer, survives a store.
// The block identity restricts forwarding to an immediately following read.
struct StoredElement<'c> {
    block: BasicBlock<'c>,
    base: u32,
    index: u32,
    packed: u32,
    value: BasicValueEnum<'c>,
    valid: IntValue<'c>,
}

// Collect only the innermost loop. A nested loop abandons its parent's
// candidates, so its effects never have to be summarized for the parent.
struct LoopInvariants<'c> {
    preheader: BasicBlock<'c>,
    sizes: BTreeMap<(u32, u32), Vec<InstructionValue<'c>>>,
    guards: RefCell<BTreeMap<(u32, u32), Vec<InstructionValue<'c>>>>,
}

// Prove invariance over the entire loop, including operations before the
// first size() and after the last. Reject calls and mutations even on other
// receivers: arrays may alias. Numeric element writes preserve packed length.
fn preserves_invariants(helper: &str, fixed: &[u32]) -> bool {
    let scalar = |tag| matches!(tag, BOOL | INT | FLOAT);
    match (helper, fixed) {
        ("line" | "truth", _) => true,
        ("iterate_int" | "range", &[_, dst, 0 | INT, 0]) => dst >> 28 == function::LOCAL,
        ("math_binary", &[dst, _, _, _, out, a, b]) => {
            dst >> 28 == function::TEMPORARY && scalar(out) && scalar(a) && scalar(b)
        }
        ("math_unary", &[dst, _, _, out, a]) | ("numeric_cast", &[dst, out, _, a]) => {
            dst >> 28 == function::TEMPORARY && scalar(out) && scalar(a)
        }
        ("typed_assign", &[dst, _, tag]) => dst >> 28 == function::LOCAL && scalar(tag),
        ("packed_get" | "packed_set", &[value, _, _, _, tag]) => {
            (helper == "packed_set" || value >> 28 == function::TEMPORARY) && scalar(tag)
        }
        _ => false,
    }
}

// The runtime helper that repeats an engine call from its slots. The largest
// kinds stand for property accesses and hold the property instead of a class.
fn engine_fallback(
    dst: u32,
    base: u32,
    [name, method, kind]: [u32; 3],
    args: &[u32],
) -> (&'static str, Vec<u32>, bool) {
    match kind {
        0xffff_fff0 => ("get_named", vec![dst, base, name], false),
        0xffff_fff1 => ("set_named", vec![base, args[0], name], false),
        0xffff_fff2 => ("get_member", vec![dst, name], false),
        0xffff_fff3 => ("set_member", vec![args[0], name], false),
        0xffff_fff4 | 0xffff_fff5 => {
            let validated = kind & 1;
            ("native_static", vec![dst, name, method, validated], true)
        }
        _ => ("bound", vec![dst, base, name, method, kind], true),
    }
}

#[derive(Clone, Copy, PartialEq, Eq)]
enum Sink {
    Slot,
    Branch,
    Return,
}

// Keep in sync with binary_reasons in variant.cpp.
#[repr(u32)]
enum Miss {
    Unsupported,
    ResultType,
    Destination,
    Isolated,
    Temporary,
    Operand,
    Field,
    Packed,
    Lookup,
    Arithmetic,
    Null,
    Receiver,
    Output,
    Return,
    String,
}

enum Operation {
    StringTest {
        lhs: u32,
        rhs: u32,
        op: u32,
    },
    NullTest {
        lhs: u32,
        rhs: u32,
        object: u32,
        op: u32,
    },
    FieldRead {
        base: u32,
        name: u32,
        script: u32,
    },
    FieldWrite {
        name: u32,
        script: u32,
    },
    PackedRead {
        nonnegative: bool,
        base: u32,
        packed: u32,
    },
    PackedWrite {
        nonnegative: bool,
        packed: u32,
    },
    Contains {
        array: Vec<u32>,
        items: Vec<u32>,
    },
    Lookup(Lookup),
    Assign,
    Component {
        index: u32,
        lane: u32,
    },
    Construct,
    NumericCast,
    Direct {
        symbol: String,
        base: u32,
        method: u32,
        script: u32,
    },
    // A typed C++ wrapper around one engine method. It always ends its
    // chain, because replaying the chain would repeat the effects.
    Engine {
        symbol: String,
        base: u32,
        bound: [u32; 3],
    },
    Binary(u32, Vec<(u32, u32)>),
    Unary(u32),
    Builtin {
        method: bool,
        name: String,
        index: u32,
    },
}

struct Expression {
    dst: u32,
    tag: u32,
    dynamic: bool,
    op: Operation,
    inputs: Vec<(u32, u32)>,
}

impl Expression {
    fn pure_temp(&self) -> bool {
        self.dst >> 28 == function::TEMPORARY
            && !self.dynamic
            && matches!(
                self.op,
                Operation::Binary(..)
                    | Operation::Unary(_)
                    | Operation::Component { .. }
                    | Operation::Construct
                    | Operation::NumericCast
                    | Operation::Builtin { .. }
            )
    }

    // Independent reads can feed one expression, but cannot be treated as
    // arithmetic while a writable packed buffer is borrowed. Hidden inputs
    // must not refer to a temporary waiting to be materialized.
    fn sibling_temp(&self) -> bool {
        let stable = |id: u32| {
            matches!(
                id >> 28,
                function::CONSTANT | function::LOCAL | function::PARAMETER
            )
        };
        match &self.op {
            Operation::FieldRead { base, .. } => stable(*base),
            Operation::PackedRead { base, .. } => stable(*base) && stable(self.inputs[0].0),
            Operation::Lookup(q) => {
                // Scalar, String or StringName key, checked by dict_payload.
                matches!(q.fallback, ReadFallback::Dictionary(_))
                    && stable(q.base)
                    && stable(q.key)
                    && matches!((q.shape >> 8) & 255, BOOL | INT | FLOAT | 4 | 21)
            }
            _ => self.pure_temp(),
        }
    }

    fn consumes(&self, prev: &Expression) -> bool {
        self.inputs.contains(&(prev.dst, prev.tag))
    }
}

fn id(a: Address) -> u32 {
    a.kind << 28 | a.index
}

pub(crate) fn binary_type(op: u32, left: u32, right: u32) -> Option<u32> {
    if matches!(op, 0 | 1 | 20..=22) && left == BOOL && right == BOOL {
        return Some(BOOL);
    }
    if op == 8
        && math::transform_width(left).is_some()
        && right
            == if left == math::TRANSFORM2D {
                function::VECTOR2
            } else {
                function::VECTOR3
            }
    {
        return Some(right);
    }
    let number = |t| matches!(t, INT | FLOAT);
    if number(left) && number(right) {
        let both = left == INT && right == INT;
        return match op {
            0..=5 => Some(BOOL),
            6..=9 | 13 => Some(if both { INT } else { FLOAT }),
            12 | 14..=18 if both => Some(INT),
            _ => None,
        };
    }
    if function::lanes(left).is_some()
        && (left == right && matches!(op, 6..=9) || number(right) && matches!(op, 8 | 9))
    {
        Some(left)
    } else if op == 8 && number(left) && function::lanes(right).is_some() {
        Some(right)
    } else {
        None
    }
}

// Typed locals are mirrored in the frame for diagnostics and resumption.
// An SSA value is usable only on paths where its assignment was specialized.
type Locals<'c> = std::collections::BTreeMap<(u32, u32), (BasicValueEnum<'c>, IntValue<'c>)>;

enum Scope<'c> {
    // False target before else, join, locals and block of the other
    // incoming edge, and the event that emits that edge.
    Branch(
        Option<BasicBlock<'c>>,
        BasicBlock<'c>,
        Locals<'c>,
        BasicBlock<'c>,
        usize,
    ),
    Loop(BasicBlock<'c>, BasicBlock<'c>),
    For(BasicBlock<'c>, BasicBlock<'c>, BasicBlock<'c>),
    Logic(bool, BasicBlock<'c>),
    Match(Vec<BasicBlock<'c>>, BasicBlock<'c>),
}

// How a copy of the code after a join ends.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) enum Exit {
    // The copy ends with the original return.
    Return,
    // The copy reaches the end of the function.
    Finish,
    // The copy rejoins the general copy before the next event.
    Merge,
}

pub(crate) struct Checkpoint<'c> {
    block: BasicBlock<'c>,
    locals: Locals<'c>,
    ordinals: (u32, u32),
}

pub struct Native<'c> {
    pub(crate) declarations: HashMap<u32, crate::TypeInfo>,
    pub profile: std::rc::Rc<profile::Profile>,
    miss: Option<PointerValue<'c>>,
    pub inline: bool,
    pub inferred: HashMap<u32, crate::inference::Hint>,
    pub versions: usize,
    pub pairs: Vec<(u32, u32)>,
    pub splits: usize,
    pub tails: usize,
    pub collection_reads: usize,
    // Index of the event being replayed. An edge from that event into a
    // join can enter a copy of the join's tail instead.
    pub event: usize,
    targets: HashMap<usize, BasicBlock<'c>>,
    arrivals: HashMap<BasicBlock<'c>, Vec<Locals<'c>>>,
    required: [Cell<u32>; 2],
    limits: Option<[u32; 2]>,
    branches: u32,
    expressions: u32,
    ctx: &'c Context,
    pub module: Module<'c>,
    pub symbol: String,
    fun: FunctionValue<'c>,
    b: Builder<'c>,
    error: BasicBlock<'c>,
    scopes: Vec<Scope<'c>>,
    entries: Vec<(IntValue<'c>, BasicBlock<'c>)>,
    status: Option<IntValue<'c>>,
    locals: Locals<'c>,
    stored: Option<StoredElement<'c>>,
    invariants: Option<LoopInvariants<'c>>,
    // SROA promotes these private cells even across loop backedges.
    // Allocate from the entry block, including uses before a loop's first
    // assignment. Resume enters with all private tags invalid.
    private: RefCell<BTreeMap<u32, PointerValue<'c>>>,
    suspension: Vec<inkwell::values::InstructionValue<'c>>,
    // Replaces the symbol of the next helper call, which keeps its operands.
    wrapper: Option<String>,
    // The following event can prove this call returns directly. The
    // continuation remains available if runtime lifetime checks fail.
    recursive: Option<(u32, bool, InstructionValue<'c>)>,
    // Forward single-consumer temporaries and typed local assignments.
    // A callback or suspension always terminates the current expression.
    chain: Vec<Expression>,
    siblings: Vec<Vec<Expression>>,
    // Source locations are restored in order on the diagnostic path.
    lines: Vec<(usize, u32)>,
    nil_constant: Option<u32>,
    constants: HashMap<u32, (u32, BasicValueEnum<'c>)>,
    frozen: HashMap<u32, (u32, PointerValue<'c>)>,
    // Only the next operator may consume an anonymous array literal.
    literal_array: Option<(Vec<u32>, Vec<u32>)>,
}

impl<'c> Native<'c> {
    pub fn new(ctx: &'c Context, module: Module<'c>, symbol: String) -> Result<Self> {
        let i = ctx.i32_type();
        let ptr = ctx.ptr_type(Default::default());
        let ft = i.fn_type(
            &[ptr.into(), i.into(), ptr.into(), ptr.into(), ptr.into()],
            false,
        );
        let fun = module.add_function(&symbol, ft, None);
        ctx.append_basic_block(fun, "entry");
        let error = ctx.append_basic_block(fun, "error");
        let first = ctx.append_basic_block(fun, "start");
        let b = ctx.create_builder();
        b.position_at_end(error);
        b.build_return(Some(&i.const_all_ones()))?;
        b.position_at_end(first);
        Ok(Self {
            declarations: HashMap::new(),
            profile: Default::default(),
            miss: None,
            inline: false,
            inferred: HashMap::new(),
            versions: 0,
            pairs: vec![],
            splits: 0,
            tails: 0,
            collection_reads: 0,
            event: 0,
            targets: HashMap::new(),
            arrivals: HashMap::new(),
            required: Default::default(),
            limits: None,
            branches: 0,
            expressions: 0,
            ctx,
            module,
            symbol,
            fun,
            b,
            error,
            scopes: vec![],
            entries: vec![(i.const_zero(), first)],
            status: None,
            locals: Locals::new(),
            stored: None,
            invariants: None,
            private: Default::default(),
            suspension: Vec::new(),
            wrapper: None,
            recursive: None,
            chain: Vec::new(),
            siblings: Vec::new(),
            lines: Vec::new(),
            nil_constant: None,
            constants: HashMap::new(),
            frozen: HashMap::new(),
            literal_array: None,
        })
    }

    fn int(&self, v: u32) -> IntValue<'c> {
        self.ctx.i32_type().const_int(v.into(), false)
    }
    fn block(&self, name: &str) -> BasicBlock<'c> {
        self.ctx.append_basic_block(self.fun, name)
    }
    fn at(&self, bb: BasicBlock<'c>) {
        self.b.position_at_end(bb)
    }
    fn jump(&self, to: BasicBlock<'c>) -> Result<()> {
        self.b.build_unconditional_branch(to)?;
        Ok(())
    }
    fn test(&mut self, yes: BasicBlock<'c>, no: BasicBlock<'c>) -> Result<()> {
        let value = self
            .status
            .take()
            .ok_or_else(|| fatal("missing branch predicate"))?;
        let flag = self
            .b
            .build_int_compare(IntPredicate::NE, value, self.int(0), "test")?;
        let site = profile::site(&self.symbol, self.branches, true);
        self.branches += 1;
        if self.profile.generate {
            let i = self.ctx.i32_type();
            let name = "godot_llvm_profile_branch";
            let fun = crate::llvm::function(
                &self.module,
                name,
                self.ctx.void_type().fn_type(&[i.into(), i.into()], false),
            )?;
            self.b
                .build_call(fun, &[self.int(site).into(), value.into()], "")?;
        }
        let branch = self.b.build_conditional_branch(flag, yes, no)?;
        if let Some((yes, no)) = self.profile.weights(site) {
            let weights = self.ctx.metadata_node(&[
                self.ctx.metadata_string("branch_weights").into(),
                self.int(yes).into(),
                self.int(no).into(),
            ]);
            branch
                .set_metadata(weights, self.ctx.get_kind_id("prof"))
                .map_err(|_| fatal("invalid branch weights"))?;
        }
        Ok(())
    }

    pub fn constant(&mut self, index: u32, tag: u32, bits: u64) {
        let v = match tag {
            0 => {
                self.nil_constant = Some(function::CONSTANT << 28 | index);
                return;
            }
            INT => self.ctx.i64_type().const_int(bits, false).into(),
            FLOAT => crate::llvm::double(self.ctx, bits).into(),
            BOOL => self
                .ctx
                .bool_type()
                .const_int(u64::from(bits != 0), false)
                .into(),
            _ => return,
        };
        self.literal(index, tag, v);
    }

    pub fn literal(&mut self, index: u32, tag: u32, value: BasicValueEnum<'c>) {
        self.constants
            .insert(function::CONSTANT << 28 | index, (tag, value));
    }

    fn known_tag(&self, slot: u32, tag: u32) -> u32 {
        if tag != 0 {
            return tag;
        }
        if let Some(last) = self.chain.last()
            && last.dst == slot
        {
            return last.tag;
        }
        // A missing operand tag can still have a hard declaration. Reused
        // temporary and local slots are overwritten by the next declaration.
        if let Some(info) = self.declarations.get(&slot)
            && info.kind == 1
            && info.builtin != 0
        {
            return info.builtin;
        }
        self.constants
            .get(&slot)
            .map_or_else(|| self.inferred.get(&slot).map_or(0, |h| h.tag), |v| v.0)
    }

    fn hint(&self, slot: u32, tag: u32) -> u32 {
        // Untyped inputs such as delta are speculative. payload() always
        // checks the actual tag before reading an unpacked value.
        match self.known_tag(slot, tag) {
            0 => FLOAT,
            t => t,
        }
    }

    // A vector sum or typed assignment can constrain dict[key] * scale.
    // Only retype a contiguous dynamic product rooted at a frame value.
    // The usual payload guards and ordered fallback cover wrong predictions.
    fn vector_product(&mut self, mut slot: u32, vector: u32) -> bool {
        let mut start = self.chain.len();
        while start > 0 {
            let e = &self.chain[start - 1];
            if e.dst != slot {
                break;
            }
            if !e.dynamic
                || e.dst >> 28 != function::TEMPORARY
                || e.tag != FLOAT
                || !matches!(e.op, Operation::Binary(8, ..))
                || e.inputs[0].1 != FLOAT
                || !matches!(e.inputs[1].1, INT | FLOAT)
                || e.inputs[0].0 == e.inputs[1].0
            {
                return false;
            }
            slot = e.inputs[0].0;
            start -= 1;
        }
        if start != 0
            || self.chain.is_empty()
            || !self.siblings.is_empty()
            || self.constants.contains_key(&slot)
            || self
                .declarations
                .get(&slot)
                .is_some_and(|t| t.kind == 1 && t.builtin != 0)
        {
            return false;
        }
        for e in &mut self.chain {
            e.tag = vector;
            e.inputs[0].1 = vector;
        }
        true
    }

    pub fn direct(
        &mut self,
        dst: Address,
        name: &str,
        base: u32,
        method: u32,
        script: u32,
        args: &[Address],
    ) -> Result<()> {
        self.invariants = None;
        self.recursive = None;
        if name == self.symbol {
            // A probe may ask LLVM to fold a typed self call. The frame
            // candidate has a different ABI and must retain normal dispatch.
            let ids = args.iter().map(|&a| id(a)).collect::<Vec<_>>();
            return self.emit("call", &[id(dst), base, method], Some(&ids));
        }
        self.enqueue(
            Expression {
                dst: id(dst),
                tag: dst.ty,
                dynamic: false,
                inputs: args.iter().map(|&a| (id(a), a.ty)).collect(),
                op: Operation::Direct {
                    symbol: name.to_owned(),
                    base,
                    method,
                    script,
                },
            },
            dst.ty,
        )
    }

    pub fn engine(
        &mut self,
        dst: Address,
        symbol: &str,
        base: u32,
        bound: [u32; 3],
        args: &[Address],
        slots: bool,
    ) -> Result<()> {
        if slots || !self.inline {
            let ids = args.iter().map(|&a| id(a)).collect::<Vec<_>>();
            let (helper, fixed, call) = engine_fallback(id(dst), base, bound, &ids);
            let operands = call.then_some(ids.as_slice());
            if !slots {
                return self.emit(helper, &fixed, operands);
            }
            self.invariants = None;
            self.recursive = None;
            if let Some((array, items)) = self.literal_array.take() {
                self.call("container", &array, Some(&items))?;
            }
            self.flush(Sink::Slot)?;
            self.wrapper = Some(symbol.to_owned());
            return self.call(helper, &fixed, operands);
        }
        self.invariants = None;
        self.recursive = None;
        // The method can call back into scripts, which report the current
        // line. Commit pending assignments and their locations first.
        if self
            .siblings
            .iter()
            .flatten()
            .chain(&self.chain)
            .any(|e| matches!(e.op, Operation::Assign))
        {
            self.flush(Sink::Slot)?;
        }
        self.enqueue(
            Expression {
                dst: id(dst),
                tag: dst.ty,
                dynamic: false,
                inputs: args.iter().map(|&a| (id(a), a.ty)).collect(),
                op: Operation::Engine {
                    symbol: symbol.to_owned(),
                    base,
                    bound,
                },
            },
            dst.ty,
        )
    }

    pub fn math(
        &mut self,
        dst: Address,
        method: bool,
        name: &str,
        index: u32,
        args: &[Address],
    ) -> Result<()> {
        self.recursive = None;
        if self.invariants.is_some()
            && method
            && name == "size"
            && dst.kind == function::TEMPORARY
            && let [base] = args
            && matches!(base.kind, function::PARAMETER | function::LOCAL)
            && matches!(base.ty, 28..=33 | 35..=38)
        {
            self.flush(Sink::Slot)?;
            self.call("size", &[id(dst), id(*base), index], None)?;
            let site = self.status.unwrap().as_instruction_value().unwrap();
            self.invariants
                .as_mut()
                .unwrap()
                .sizes
                .entry((id(*base), base.ty))
                .or_default()
                .push(site);
            return Ok(());
        }
        let mut inputs = args
            .iter()
            .map(|&a| (id(a), self.hint(id(a), a.ty)))
            .collect::<Vec<_>>();
        // A dynamic target point normally has the same width as its receiver.
        // read() guards the actual Variant before we use any vector lanes.
        if method
            && args.len() >= 2
            && args[1].ty == 0
            && function::lanes(inputs[0].1).is_some()
            && matches!(
                name,
                "direction_to" | "dot" | "distance_to" | "distance_squared_to" | "move_toward"
            )
        {
            inputs[1].1 = inputs[0].1;
        }
        let tags = inputs.iter().map(|a| a.1).collect::<Vec<_>>();
        let tag = math::result(method, name, &tags);
        if method
            || tag.is_none()
            || dst.kind != function::TEMPORARY
            || args.iter().any(|a| !matches!(a.ty, INT | FLOAT))
        {
            self.invariants = None;
        }
        self.enqueue(
            Expression {
                dst: id(dst),
                dynamic: dst.ty == 0,
                tag: tag.unwrap_or(0),
                inputs,
                op: Operation::Builtin {
                    method,
                    name: name.to_owned(),
                    index,
                },
            },
            dst.ty,
        )
    }

    pub fn emit(&mut self, helper: &str, fixed: &[u32], operands: Option<&[u32]>) -> Result<()> {
        if let Some((dst, void, call)) = self.recursive.take() {
            match (helper, fixed) {
                ("result", &[src, 0]) if src == dst && dst >> 28 == function::TEMPORARY => {
                    self.mark_tail(call)?;
                }
                ("layout", _) if void => self.mark_tail(call)?,
                ("reset", &[tmp, 0]) if void && tmp >> 28 == function::TEMPORARY => {
                    self.recursive = Some((dst, void, call));
                }
                _ => {}
            }
        }
        if self.invariants.is_some() && !preserves_invariants(helper, fixed) {
            self.invariants = None;
        }
        if let Some((array, items)) = self.literal_array.take() {
            if let ("math_binary", &[dst, 24, lhs, rhs, expected, left, right]) = (helper, fixed)
                && rhs == array[0]
                && lhs != rhs
                && dst != rhs
            {
                // Preserve the expression numbering used by the training pass.
                if left == 0 || right == 0 {
                    self.expressions += 1;
                }
                self.call("reset", &[rhs, 0], None)?;
                return self.enqueue(
                    Expression {
                        dst,
                        tag: BOOL,
                        dynamic: expected == 0,
                        inputs: vec![(lhs, INT)],
                        op: Operation::Contains { array, items },
                    },
                    expected,
                );
            }
            self.call("container", &array, Some(&items))?;
        }
        match (helper, fixed) {
            ("recurse", &[dst, base, method, void]) => {
                self.flush(Sink::Slot)?;
                let pc = self.entries.len() as u32;
                self.call("recurse", &[dst, base, method, pc], operands)?;
                let status = self.status.take().unwrap();
                let call = status.as_instruction_value().unwrap();
                self.recursive = Some((dst, void != 0, call));
                if self.inline {
                    self.suspension.push(call);
                }
                let pause = self.block("recurse");
                let next = self.block("continue");
                let enter =
                    self.b
                        .build_int_compare(IntPredicate::NE, status, self.int(0), "enter")?;
                self.b.build_conditional_branch(enter, pause, next)?;
                self.at(pause);
                self.b.build_return(Some(&self.int((-2i32) as u32)))?;
                self.entries.push((self.int(pc), next));
                self.at(next);
                Ok(())
            }
            ("container", &[dst, 0, 0, 0, 0, 0, _, _])
                if self.inline
                    && !self.profile.generate
                    && dst >> 28 == function::TEMPORARY
                    && let Some(items) = operands
                    && (1..=16).contains(&items.len())
                    && items
                        .iter()
                        .all(|id| matches!(self.constants.get(id), Some((INT, _)))) =>
            {
                self.flush(Sink::Slot)?;
                self.literal_array = Some((fixed.to_vec(), items.to_vec()));
                Ok(())
            }
            ("frozen", &[slot]) => {
                let base = function::CONSTANT << 28 | slot;
                if self.inline && !self.frozen.contains_key(&base) {
                    let (cap, bytes) = crate::dictionary::build(
                        operands.ok_or_else(|| fatal("missing dictionary entries"))?,
                    )?;
                    let data = self.ctx.const_string(&bytes, false);
                    let global = self
                        .module
                        .add_global(data.get_type(), None, "swiss.groups");
                    global.set_constant(true);
                    global.set_linkage(Linkage::Private);
                    global.set_alignment(16);
                    global.set_initializer(&data);
                    self.frozen.insert(base, (cap, global.as_pointer_value()));
                }
                Ok(())
            }
            ("field_get" | "field_set", &[value, base, name, script, tag]) => {
                let write = helper == "field_set";
                // Only stable receivers can be implicit inputs to sibling trees.
                if !self.inline
                    || !matches!(
                        base >> 28,
                        function::LOCAL | function::PARAMETER | function::TEMPORARY
                    )
                    || (!matches!(tag, BOOL | INT | FLOAT) && function::lanes(tag).is_none())
                    || (!write && value >> 28 != function::TEMPORARY)
                {
                    self.flush(Sink::Slot)?;
                    return if write {
                        self.call("set_named", &[base, value, name], None)
                    } else {
                        self.call("get_named", &[value, base, name], None)
                    };
                }
                let (dst, op, inputs) = if write {
                    (
                        base,
                        Operation::FieldWrite { name, script },
                        vec![(value, tag)],
                    )
                } else {
                    (value, Operation::FieldRead { base, name, script }, vec![])
                };
                self.enqueue(
                    Expression {
                        dst,
                        tag,
                        dynamic: false,
                        op,
                        inputs,
                    },
                    tag,
                )
            }
            ("packed_get" | "packed_set", &[value, base, index, packed, tag]) => {
                let element = match packed {
                    29..=31 => INT,
                    32 | 33 => FLOAT,
                    35 => function::VECTOR2,
                    36 => function::VECTOR3,
                    37 => function::COLOR,
                    38 => function::VECTOR4,
                    _ => return Err(fatal("invalid packed element")),
                };
                let write = helper == "packed_set";
                let nonnegative = self.inferred.get(&index).is_some_and(|h| h.nonnegative);
                if !self.inline || tag != element || (!write && value >> 28 != function::TEMPORARY)
                {
                    self.flush(Sink::Slot)?;
                    return if write {
                        self.call("set", &[base, index, value], None)
                    } else {
                        self.call("get", &[value, base, index], None)
                    };
                }
                let (dst, op, inputs) = if write {
                    (
                        base,
                        Operation::PackedWrite {
                            packed,
                            nonnegative,
                        },
                        vec![(value, tag), (index, INT)],
                    )
                } else {
                    (
                        value,
                        Operation::PackedRead {
                            base,
                            packed,
                            nonnegative,
                        },
                        vec![(index, INT)],
                    )
                };
                self.enqueue(
                    Expression {
                        dst,
                        tag,
                        dynamic: false,
                        op,
                        inputs,
                    },
                    tag,
                )
            }
            ("dict_get", &[dst, base, key, shape])
                if self.inline
                    && dst >> 28 == function::TEMPORARY
                    && (self.frozen.contains_key(&base)
                        || matches!(shape & 255, INT | FLOAT | 5 | 9 | 12)) =>
            {
                let tag = if self.frozen.contains_key(&base) {
                    INT
                } else {
                    shape & 255
                };
                self.enqueue(
                    Expression {
                        dst,
                        dynamic: true,
                        tag,
                        op: Operation::Lookup(Lookup {
                            base,
                            key,
                            shape,
                            array: false,
                            fallback: ReadFallback::Dictionary(shape),
                        }),
                        inputs: vec![],
                    },
                    tag,
                )
            }
            ("dict_method", &[dst, base, op @ (1 | 2), name, shape])
                if self.frozen.contains_key(&base) && dst >> 28 == function::TEMPORARY =>
            {
                self.flush(Sink::Slot)?;
                let ids = operands.ok_or_else(|| fatal("missing dictionary key"))?;
                let key = *ids.first().ok_or_else(|| fatal("missing dictionary key"))?;
                let tag = if op == 1 { BOOL } else { INT };
                self.enqueue(
                    Expression {
                        dst,
                        dynamic: op == 2,
                        tag,
                        op: Operation::Lookup(Lookup {
                            base,
                            key,
                            shape,
                            array: false,
                            fallback: ReadFallback::Method(op, name, ids.to_vec(), shape),
                        }),
                        inputs: vec![],
                    },
                    tag,
                )
            }
            ("layout", &[temps, size]) => {
                self.limits = Some([
                    temps,
                    size.checked_sub(temps)
                        .ok_or_else(|| fatal("invalid temporary base"))?,
                ]);
                Ok(())
            }
            ("line", &[line])
                if self
                    .chain
                    .last()
                    .is_some_and(|e| matches!(e.op, Operation::Assign)) =>
            {
                self.lines.push((self.chain.len(), line));
                Ok(())
            }
            ("assign", &[_, src, tag]) if self.inline && function::lanes(tag).is_some() => {
                // Preserve the converting assignment even on a failed prediction.
                self.vector_product(src, tag);
                self.flush(Sink::Slot)?;
                self.call(helper, fixed, operands)
            }
            // An inferred copy uses the same guarded SSA path but is not
            // evidence for hoisting a loop invariant across a dynamic store.
            ("typed_assign" | "inferred_assign", &[dst, src, tag]) => {
                if (matches!(tag, INT | FLOAT) || function::lanes(tag).is_some())
                    && ((self.inline
                        && dst >> 28 == function::LOCAL
                        && matches!(
                            src >> 28,
                            function::PARAMETER | function::CONSTANT | function::LOCAL
                        ))
                        || self
                            .chain
                            .last()
                            .is_some_and(|e| e.dst == src && e.tag == tag))
                {
                    return self.enqueue(
                        Expression {
                            dst,
                            tag,
                            dynamic: false,
                            op: Operation::Assign,
                            inputs: vec![(src, tag)],
                        },
                        tag,
                    );
                }
                self.flush(Sink::Slot)?;
                self.call("assign", &[dst, src, 0], None)
            }
            ("component", &[dst, src, index, tag, lane])
                if function::lanes(tag).is_some_and(|n| lane < n) =>
            {
                self.enqueue(
                    Expression {
                        dst,
                        tag: FLOAT,
                        dynamic: false,
                        op: Operation::Component { index, lane },
                        inputs: vec![(src, tag)],
                    },
                    FLOAT,
                )
            }
            ("component", &[dst, src, index, _, _]) => {
                self.flush(Sink::Slot)?;
                self.call("get_named", &[dst, src, index], None)
            }
            ("numeric_cast", &[dst, tag, src, input]) => {
                // Generic builtins such as floor(pos) return Variant. Only use
                // their inferred type when the guarded producer is still live.
                let input = match self.chain.last() {
                    Some(prev) if input == 0 && prev.dst == src => prev.tag,
                    _ => input,
                };
                if self.inline && matches!((tag, input), (INT, FLOAT) | (FLOAT, INT)) {
                    self.enqueue(
                        Expression {
                            dst,
                            tag,
                            dynamic: false,
                            op: Operation::NumericCast,
                            inputs: vec![(src, input)],
                        },
                        tag,
                    )
                } else {
                    self.flush(Sink::Slot)?;
                    self.call("construct", &[dst, tag], Some(&[src]))
                }
            }
            ("vector_init", &[dst, tag, tags]) => {
                let ids = operands.ok_or_else(|| fatal("missing constructor args"))?;
                if ids.len() > 4 {
                    return Err(fatal("invalid vector arguments"));
                }
                let inputs = ids
                    .iter()
                    .enumerate()
                    .map(|(i, &slot)| (slot, self.hint(slot, (tags >> (8 * i)) & 255)))
                    .collect::<Vec<_>>();
                if (ids.is_empty()
                    || function::lanes(tag) == Some(ids.len() as u32)
                    || (tag == function::COLOR && ids.len() == 3))
                    && inputs.iter().all(|&(_, t)| matches!(t, INT | FLOAT))
                {
                    self.enqueue(
                        Expression {
                            dst,
                            tag,
                            dynamic: false,
                            op: Operation::Construct,
                            inputs,
                        },
                        tag,
                    )
                } else {
                    self.flush(Sink::Slot)?;
                    self.call("construct", &[dst, tag], operands)
                }
            }
            ("math_binary", &[dst, op, lhs, rhs, expected, left, right]) => {
                let mut hints = (self.known_tag(lhs, left), self.known_tag(rhs, right));
                if left == 0 || right == 0 {
                    let site = profile::site(&self.symbol, self.expressions, false);
                    self.expressions += 1;
                    if self.profile.generate {
                        self.flush(Sink::Slot)?;
                        self.call("profile_tags", &[site, lhs, rhs], None)?;
                    }
                    if let Some((a, b)) = self.profile.tags(site) {
                        if left == 0 && !self.inferred.get(&lhs).is_some_and(|h| h.exact) {
                            hints.0 = a;
                        }
                        if right == 0 && !self.inferred.get(&rhs).is_some_and(|h| h.exact) {
                            hints.1 = b;
                        }
                    }
                }
                // A zero type tag alone can also mean Object or Variant.
                // Only an actual nil literal permits this specialization.
                let nil = |slot: u32| slot >> 28 == 7 || Some(slot) == self.nil_constant;
                if self.inline && op <= 1 && (nil(lhs) || nil(rhs)) {
                    let object = if nil(lhs) { rhs } else { lhs };
                    self.flush(Sink::Slot)?;
                    return self.enqueue(
                        Expression {
                            dst,
                            tag: BOOL,
                            dynamic: expected == 0,
                            op: Operation::NullTest {
                                lhs,
                                rhs,
                                object,
                                op,
                            },
                            inputs: vec![],
                        },
                        expected,
                    );
                }
                if !self.pairs.is_empty() && !self.pairs.contains(&hints) {
                    hints = self.pairs[0];
                }
                let (mut l, mut r) = hints;
                if self.inline
                    && (matches!(op, 0 | 1 | 6 | 24) && matches!((l, r), (4, 0 | 4) | (0, 4))
                        || op == 24 && matches!(l, 0 | 4) && matches!(r, 27 | 28 | 34))
                {
                    self.flush(Sink::Slot)?;
                    if op == 6 {
                        self.call("string_concat", &[dst, lhs, rhs], None)?;
                        let done = self.block("concat.end");
                        let slow = self.block("concat.dynamic");
                        let ok = self.b.build_int_compare(
                            IntPredicate::NE,
                            self.status.take().unwrap(),
                            self.int(0),
                            "strings",
                        )?;
                        self.b.build_conditional_branch(ok, done, slow)?;
                        self.at(slow);
                        self.mark_miss(Miss::String)?;
                        self.call("binary", &[dst, op, lhs, rhs], None)?;
                        self.jump(done)?;
                        self.at(done);
                        self.status = None;
                        return Ok(());
                    }
                    return self.enqueue(
                        Expression {
                            dst,
                            tag: BOOL,
                            dynamic: expected == 0,
                            op: Operation::StringTest { lhs, rhs, op },
                            inputs: vec![],
                        },
                        expected,
                    );
                }
                if self.inline && matches!(op, 6 | 7) {
                    if left == 0
                        && l == FLOAT
                        && function::lanes(r).is_some()
                        && self.vector_product(lhs, r)
                    {
                        l = r;
                    } else if right == 0
                        && r == FLOAT
                        && function::lanes(l).is_some()
                        && self.vector_product(rhs, l)
                    {
                        r = l;
                    }
                }
                // Match lowering compares typeof results held in untyped
                // temporaries. Bitwise and boolean operators also constrain
                // their operands. These predictions still require tag guards.
                let predict = |other| match op {
                    0 | 1 if other == 0 => INT,
                    0..=7 if other == INT => INT,
                    0 | 1 if other == BOOL => BOOL,
                    12 | 14..=18 => INT,
                    20..=22 => BOOL,
                    6..=8 if function::lanes(other).is_some() => other,
                    _ => FLOAT,
                };
                if l == 0 {
                    l = predict(r);
                }
                if r == 0 {
                    r = predict(l);
                }
                let tag = binary_type(op, l, r).unwrap_or(0);
                let pairs = std::mem::take(&mut self.pairs);
                self.enqueue(
                    Expression {
                        dst,
                        dynamic: expected == 0,
                        tag,
                        op: Operation::Binary(op, pairs),
                        inputs: vec![(lhs, l), (rhs, r)],
                    },
                    expected,
                )
            }
            ("math_unary", &[dst, op, source, expected, input]) => {
                let t = self.hint(source, input);
                let tag = match (op, t) {
                    // Feed a comparison or a checked bool directly to the
                    // branch. Keep the Variant operator for dynamic input.
                    (23, BOOL) if self.inline && input == BOOL => BOOL,
                    (10 | 11, INT | FLOAT) | (19, INT) => t,
                    (10, _) if function::lanes(t).is_some() => t,
                    _ => 0,
                };
                self.enqueue(
                    Expression {
                        dst,
                        dynamic: expected == 0,
                        tag,
                        op: Operation::Unary(op),
                        inputs: vec![(source, t)],
                    },
                    expected,
                )
            }
            ("result", &[src, 0])
                if self.inline
                    && src >> 28 == function::TEMPORARY
                    && self.chain.last().is_some_and(|e| {
                        e.dst == src
                            && !e.dynamic
                            && self
                                .declarations
                                .get(&u32::MAX)
                                .is_some_and(|ty| ty.kind == 1 && ty.builtin == e.tag)
                    }) =>
            {
                self.flush(Sink::Return)
            }
            ("truth", &[src])
                if self.chain.last().is_some_and(|e| {
                    e.dst == src && e.tag == BOOL && src >> 28 == function::TEMPORARY
                }) =>
            {
                self.flush(Sink::Branch)
            }
            _ => {
                self.flush(Sink::Slot)?;
                self.call(helper, fixed, operands)
            }
        }
    }

    fn enqueue(&mut self, e: Expression, expected: u32) -> Result<()> {
        // Dynamic locals can change representation mid-expression.
        // Commit the previous version before reusing its slot under a
        // different tag, including reads predicted by a profile.
        if self.chain.iter().any(|old| {
            matches!(old.op, Operation::Assign)
                && ((e.dst == old.dst && e.tag != old.tag)
                    || e.inputs
                        .iter()
                        .any(|&(slot, tag)| slot == old.dst && tag != old.tag))
        }) {
            self.flush(Sink::Slot)?;
        }
        let engine = matches!(e.op, Operation::Engine { .. });
        let eligible = engine
            || e.tag != 0
                && (expected == 0 || expected == e.tag)
                && matches!(e.dst >> 28, 2 | 4..=6);
        if self.literal_array.is_some() || !eligible {
            self.flush(Sink::Slot)?;
            if !eligible {
                self.mark_miss(if e.tag == 0 {
                    Miss::Unsupported
                } else if expected != 0 && expected != e.tag {
                    Miss::ResultType
                } else {
                    Miss::Destination
                })?;
                return self.fallback(&e);
            }
        } else if let Some(prev) = self.chain.last() {
            // In a*b + c*d the first product stays live while we build the second.
            // Only join adjacent trees, keeping the fallback in source order.
            if !e.consumes(prev) {
                if self.inline
                    && e.sibling_temp()
                    && self.siblings.len() < 4
                    && self.chain.len() < 24
                    && self.chain.iter().all(Expression::sibling_temp)
                {
                    self.siblings.push(std::mem::take(&mut self.chain));
                } else {
                    self.flush(Sink::Slot)?;
                }
            } else {
                while let Some(left) = self.siblings.last()
                    && e.consumes(left.last().unwrap())
                    && self.chain.len() + left.len() < 24
                {
                    let mut joined = self.siblings.pop().unwrap();
                    joined.append(&mut self.chain);
                    self.chain = joined;
                }
            }
        }
        // Unmatched roots must be written before slot reuse or a side effect.
        if !self.siblings.is_empty()
            && (!e.sibling_temp()
                || self.siblings.iter().any(|left| {
                    let slot = left.last().unwrap().dst;
                    e.dst == slot || e.inputs.iter().any(|arg| arg.0 == slot)
                }))
        {
            self.flush(Sink::Slot)?;
        }
        let local = matches!(e.op, Operation::Assign)
            && e.dst >> 28 == function::LOCAL
            && self.chain.len() < 24;
        let commit = engine
            || matches!(e.op, Operation::FieldWrite { .. })
            || e.dst >> 28 != function::TEMPORARY && !local;
        self.chain.push(e);
        if commit {
            self.flush(Sink::Slot)?;
        }
        Ok(())
    }

    // The failed guard can belong to a different operation in the same
    // chain. Keep its reason through ordered replay. SROA promotes this
    // per-invocation slot to SSA, including at the shared slow block.
    fn mark_miss(&mut self, reason: Miss) -> Result<()> {
        if self.profile.binary {
            let slot = if let Some(slot) = self.miss {
                slot
            } else {
                let init = self.ctx.create_builder();
                init.position_at_end(self.fun.get_first_basic_block().unwrap());
                let slot = init.build_alloca(self.ctx.i32_type(), "binary.reason")?;
                self.miss = Some(slot);
                slot
            };
            self.b.build_store(slot, self.int(reason as u32))?;
        }
        Ok(())
    }

    fn fallback(&mut self, e: &Expression) -> Result<()> {
        let ids = e.inputs.iter().map(|i| i.0).collect::<Vec<_>>();
        match &e.op {
            Operation::NullTest { lhs, rhs, op, .. } | Operation::StringTest { lhs, rhs, op } => {
                self.call("binary", &[e.dst, *op, *lhs, *rhs], None)
            }
            Operation::FieldRead { base, name, .. } => {
                self.call("get_named", &[e.dst, *base, *name], None)
            }
            Operation::FieldWrite { name, .. } => {
                self.call("set_named", &[e.dst, ids[0], *name], None)
            }
            Operation::PackedRead { base, .. } => self.call("get", &[e.dst, *base, ids[0]], None),
            Operation::PackedWrite { .. } => self.call("set", &[e.dst, ids[1], ids[0]], None),
            Operation::Contains { array, items } => {
                self.call("container", array, Some(items))?;
                self.call("binary", &[e.dst, 24, ids[0], array[0]], None)
            }
            Operation::Lookup(q) => match &q.fallback {
                ReadFallback::Get => self.call("get", &[e.dst, q.base, q.key], None),
                ReadFallback::ArrayIndex(i) => {
                    self.call("array_index", &[e.dst, q.base, *i, q.key], None)
                }
                ReadFallback::Dictionary(shape) => {
                    self.call("dict_get", &[e.dst, q.base, q.key, *shape], None)
                }
                ReadFallback::Method(op, name, ids, shape) => self.call(
                    "dict_method",
                    &[e.dst, q.base, *op, *name, *shape],
                    Some(ids),
                ),
            },
            Operation::Assign => self.call("assign", &[e.dst, ids[0], 0], None),
            Operation::Component { index, .. } => {
                self.call("get_named", &[e.dst, ids[0], *index], None)
            }
            Operation::Construct | Operation::NumericCast => {
                self.call("construct", &[e.dst, e.tag], Some(&ids))
            }
            Operation::Direct {
                base: u32::MAX,
                method,
                ..
            } => self.call("super", &[e.dst, *method], Some(&ids)),
            Operation::Direct { base, method, .. } => {
                self.call("call", &[e.dst, *base, *method], Some(&ids))
            }
            Operation::Engine { base, bound, .. } => {
                let (helper, fixed, call) = engine_fallback(e.dst, *base, *bound, &ids);
                self.call(helper, &fixed, call.then_some(&ids))
            }
            Operation::Binary(op, ..) => self.call("binary", &[e.dst, *op, ids[0], ids[1]], None),
            Operation::Unary(op) => self.call("unary", &[e.dst, *op, ids[0]], None),
            Operation::Builtin {
                method: true,
                index,
                ..
            } => self.call("call", &[e.dst, ids[0], *index], Some(&ids[1..])),
            Operation::Builtin {
                method: false,
                index,
                ..
            } => self.call("utility", &[e.dst, *index], Some(&ids)),
        }
    }

    fn base(&self, address: u32) -> Option<PointerValue<'c>> {
        if !self.inline {
            return None;
        }
        let param = match address >> 28 {
            function::PARAMETER | function::LOCAL => 2,
            function::TEMPORARY => 3,
            _ => return None,
        };
        let required = &self.required[(param - 2) as usize];
        required.set(required.get().max((address & 0x0fff_ffff) + 1));
        Some(self.fun.get_nth_param(param).unwrap().into_pointer_value())
    }

    fn private_slot(&self, id: u32) -> Result<Option<PointerValue<'c>>> {
        if !self.inline || id >> 28 != function::LOCAL {
            return Ok(None);
        }
        let mut slots = self.private.borrow_mut();
        if let Some(&v) = slots.get(&id) {
            return Ok(Some(v));
        }
        let entry = self.fun.get_first_basic_block().unwrap();
        let init = self.ctx.create_builder();
        init.position_at_end(entry);
        let ptr = init.build_alloca(self.ctx.i64_type().array_type(3), "local.slot")?;
        init.build_store(ptr, self.ctx.i64_type().array_type(3).const_zero())?;
        slots.insert(id, ptr);
        Ok(Some(ptr))
    }

    fn publish(&self, id: u32) -> Result<()> {
        let Some(local) = self.private_slot(id)? else {
            return Ok(());
        };
        let ptr = self.ctx.ptr_type(Default::default());
        let name = "godot_llvm_inline_publish";
        let fun = crate::llvm::function(
            &self.module,
            name,
            self.ctx
                .void_type()
                .fn_type(&[ptr.into(), self.ctx.i32_type().into(), ptr.into()], false),
        )?;
        let base = self.base(id).unwrap();
        self.b.build_call(
            fun,
            &[base.into(), self.int(id & 0x0fff_ffff).into(), local.into()],
            "",
        )?;
        Ok(())
    }

    fn payload(
        &self,
        id: u32,
        tag: u32,
        slow: BasicBlock<'c>,
        output: bool,
    ) -> Result<PointerValue<'c>> {
        let p = self.ctx.ptr_type(Default::default());
        let i = self.ctx.i32_type();
        let inline = self
            .base(id)
            .filter(|_| matches!(tag & 255, 0..=3 | 5 | 9 | 12 | function::COLOR));
        let (name, args): (_, Vec<BasicMetadataValueEnum>) = if let Some(base) = inline {
            (
                "godot_llvm_inline_payload",
                vec![
                    base.into(),
                    self.int(id & 0x0fff_ffff).into(),
                    self.int(tag).into(),
                    self.int(output.into()).into(),
                    self.private_slot(id)?
                        .unwrap_or_else(|| p.const_null())
                        .into(),
                ],
            )
        } else {
            (
                if output {
                    "godot_llvm_rt_output"
                } else {
                    "godot_llvm_rt_payload"
                },
                vec![
                    self.fun.get_first_param().unwrap().into(),
                    self.int(id).into(),
                    self.int(tag).into(),
                ],
            )
        };
        let mut params = vec![p.into(), i.into(), i.into()];
        if inline.is_some() {
            params.push(i.into());
            params.push(p.into());
        }
        let reader = crate::llvm::function(&self.module, name, p.fn_type(&params, false))?;
        let ptr = self
            .b
            .build_call(reader, &args, "payload")?
            .try_as_basic_value()
            .unwrap_basic()
            .into_pointer_value();
        if !output
            && id >> 28 == function::PARAMETER
            && matches!(tag, BOOL | INT | FLOAT)
            && let Some(invariants) = &self.invariants
        {
            invariants
                .guards
                .borrow_mut()
                .entry((id, tag))
                .or_default()
                .push(ptr.as_instruction_value().unwrap());
        }
        let ok = self.b.build_is_not_null(ptr, "typed")?;
        let next = self.block("typed");
        self.b.build_conditional_branch(ok, next, slow)?;
        self.at(next);
        Ok(ptr)
    }

    fn read(&self, id: u32, tag: u32, slow: BasicBlock<'c>) -> Result<BasicValueEnum<'c>> {
        if let Some(&(t, value)) = self.constants.get(&id)
            && t == tag
        {
            return Ok(value);
        }
        if let Some(&(value, valid)) = self.locals.get(&(id, tag)) {
            let cached = self.block("cached");
            self.b.build_conditional_branch(valid, cached, slow)?;
            self.at(cached);
            return Ok(value);
        }
        let ptr = self.payload(id, tag, slow, false)?;
        self.load_numeric(ptr, tag)
    }

    pub(crate) fn collection_read(
        &mut self,
        name: &str,
        fixed: &[u32],
        args: Option<&[u32]>,
        access: crate::inference::Access,
    ) -> Result<bool> {
        let (dst, base, key, fallback) = match (name, fixed) {
            ("get", &[dst, base, key]) => (dst, base, key, ReadFallback::Get),
            ("array_index", &[dst, base, index, key]) => {
                (dst, base, key, ReadFallback::ArrayIndex(index))
            }
            ("dict_get", &[dst, base, key, shape]) => {
                (dst, base, key, ReadFallback::Dictionary(shape))
            }
            ("dict_method", &[dst, base, 2, method, shape])
                if args.is_some_and(|a| !a.is_empty()) =>
            {
                let args = args.unwrap();
                (
                    dst,
                    base,
                    args[0],
                    ReadFallback::Method(2, method, args.to_vec(), shape),
                )
            }
            _ => return Ok(false),
        };
        if self.frozen.contains_key(&base) {
            return Ok(false);
        }
        let tag = access.shape & 255;
        if dst >> 28 != function::TEMPORARY || !matches!(tag, INT | FLOAT | 5 | 9 | 12) {
            if access.array && access.shape & 256 != 0 && name == "get" {
                self.emit("array_index", &[dst, base, u32::MAX, key], None)?;
                return Ok(true);
            }
            return Ok(false);
        }
        // Materialize the receiver and key first. On a type or bounds miss
        // replay the exact source helper, including get(key, default).
        self.flush(Sink::Slot)?;
        self.invariants = None;
        self.recursive = None;
        self.collection_reads += 1;
        self.enqueue(
            Expression {
                dst,
                dynamic: true,
                tag,
                op: Operation::Lookup(Lookup {
                    base,
                    key,
                    shape: access.shape,
                    array: access.array,
                    fallback,
                }),
                inputs: vec![],
            },
            tag,
        )?;
        Ok(true)
    }

    fn lookup(&self, query: &Lookup, tag: u32, slow: BasicBlock<'c>) -> Result<BasicValueEnum<'c>> {
        let p = self.ctx.ptr_type(Default::default());
        let i = self.ctx.i32_type();
        let data = if let Some(&(capacity, table)) = self.frozen.get(&query.base) {
            let key = self.read(query.key, INT, slow)?;
            let name = "godot_llvm_inline_lookup";
            let callee = crate::llvm::function(
                &self.module,
                name,
                p.fn_type(&[p.into(), i.into(), self.ctx.i64_type().into()], false),
            )?;
            let hit = self
                .b
                .build_call(
                    callee,
                    &[table.into(), self.int(capacity).into(), key.into()],
                    "bucket",
                )?
                .try_as_basic_value()
                .unwrap_basic()
                .into_pointer_value();
            if let ReadFallback::Method(op, _, args, _) = &query.fallback {
                if *op == 1 {
                    return Ok(self.b.build_is_not_null(hit, "present")?.into());
                }
                if let Some(&fallback) = args.get(1) {
                    let default = self.read(fallback, INT, slow)?;
                    let present = self.b.build_is_not_null(hit, "present")?;
                    let safe = self
                        .b
                        .build_select(present, hit, table, "nonnull")?
                        .into_pointer_value();
                    let found = self.load_numeric(safe, INT)?;
                    return Ok(self.b.build_select(present, found, default, "value")?);
                }
            }
            hit
        } else {
            // The helper performs exactly one lookup. No call or write can
            // intervene before the resulting payload has been loaded.
            self.publish(query.key)?;
            self.publish(query.base)?;
            let name = if query.array {
                "godot_llvm_rt_array_payload"
            } else {
                "godot_llvm_rt_dict_payload"
            };
            let callee = crate::llvm::function(
                &self.module,
                name,
                p.fn_type(&[p.into(), i.into(), i.into(), i.into()], false),
            )?;
            self.b
                .build_call(
                    callee,
                    &[
                        self.fun.get_first_param().unwrap().into(),
                        self.int(query.base).into(),
                        self.int(query.key).into(),
                        self.int(query.shape).into(),
                    ],
                    "item",
                )?
                .try_as_basic_value()
                .unwrap_basic()
                .into_pointer_value()
        };
        let ok = self.b.build_is_not_null(data, "present")?;
        let next = self.block("found");
        self.b.build_conditional_branch(ok, next, slow)?;
        self.at(next);
        self.load_numeric(data, tag)
    }

    // Borrow one numeric payload for an immediate load or final store only.
    fn frame_query(
        &self,
        name: &str,
        args: &[u32],
        ty: BasicTypeEnum<'c>,
    ) -> Result<BasicValueEnum<'c>> {
        let p = self.ctx.ptr_type(Default::default());
        let mut types = vec![p.into()];
        types.resize(args.len() + 1, self.ctx.i32_type().into());
        let fun = crate::llvm::function(&self.module, name, ty.fn_type(&types, false))?;
        let mut values = vec![self.fun.get_first_param().unwrap().into()];
        values.extend(
            args.iter()
                .map(|&v| BasicMetadataValueEnum::from(self.int(v))),
        );
        Ok(self
            .b
            .build_call(fun, &values, "query")?
            .try_as_basic_value()
            .unwrap_basic())
    }

    fn field_payload(
        &self,
        base: u32,
        name: u32,
        script: u32,
        tag: u32,
        slow: BasicBlock<'c>,
    ) -> Result<PointerValue<'c>> {
        self.publish(base)?;
        let p = self.ctx.ptr_type(Default::default());
        let i = self.ctx.i32_type();
        let callee = crate::llvm::function(
            &self.module,
            "godot_llvm_rt_field_payload",
            p.fn_type(&[p.into(), i.into(), i.into(), i.into(), i.into()], false),
        )?;
        let ptr = self
            .b
            .build_call(
                callee,
                &[
                    self.fun.get_first_param().unwrap().into(),
                    self.int(base).into(),
                    self.int(name).into(),
                    self.int(script).into(),
                    self.int(tag).into(),
                ],
                "member",
            )?
            .try_as_basic_value()
            .unwrap_basic()
            .into_pointer_value();
        let valid = self.b.build_is_not_null(ptr, "field.valid")?;
        let next = self.block("field");
        self.b.build_conditional_branch(valid, next, slow)?;
        self.at(next);
        Ok(ptr)
    }

    // The wrapper returns zero before running anything if the receiver is
    // not a live instance of the class. Results travel through memory so
    // the ABI never depends on how a target returns aggregates.
    fn engine_call(
        &self,
        symbol: &str,
        base: u32,
        tag: u32,
        args: &[BasicValueEnum<'c>],
        slow: BasicBlock<'c>,
    ) -> Result<BasicValueEnum<'c>> {
        self.publish(base)?;
        let i = self.ctx.i32_type();
        let p = self.ctx.ptr_type(Default::default());
        let slot = |ty: BasicTypeEnum<'c>| {
            let entry = self.fun.get_first_basic_block().unwrap();
            function::entry_slot(&self.ctx.create_builder(), entry, ty)
        };
        let out = if tag == 0 {
            p.const_null()
        } else {
            slot(self.ctx.i64_type().array_type(2).into())?
        };
        let mut operands: Vec<BasicValueEnum<'c>> = vec![
            self.fun.get_first_param().unwrap(),
            self.int(base).into(),
            out.into(),
        ];
        for &arg in args {
            operands.push(match arg {
                BasicValueEnum::VectorValue(v) => {
                    let ptr = slot(v.get_type().into())?;
                    self.b.build_store(ptr, v)?;
                    ptr.into()
                }
                BasicValueEnum::IntValue(v) if v.get_type() == self.ctx.bool_type() => {
                    self.b.build_int_z_extend(v, i, "engine.bool")?.into()
                }
                _ => arg,
            });
        }
        let types = operands
            .iter()
            .map(|v| v.get_type().into())
            .collect::<Vec<_>>();
        let callee = crate::llvm::function(&self.module, symbol, i.fn_type(&types, false))?;
        let operands = operands.into_iter().map(Into::into).collect::<Vec<_>>();
        let status = self
            .b
            .build_call(callee, &operands, "engine")?
            .try_as_basic_value()
            .unwrap_basic()
            .into_int_value();
        let ok = self
            .b
            .build_int_compare(IntPredicate::NE, status, self.int(0), "receiver")?;
        let next = self.block("engine.done");
        self.b.build_conditional_branch(ok, next, slow)?;
        self.at(next);
        if tag == 0 {
            return Ok(status.into());
        }
        self.load_numeric(out, tag)
    }

    fn packed_at(
        &self,
        base: u32,
        packed: u32,
        index: IntValue<'c>,
        write: bool,
        slow: BasicBlock<'c>,
    ) -> Result<PointerValue<'c>> {
        let p = self.ctx.ptr_type(Default::default());
        let i = self.ctx.i32_type();
        let ty = p.fn_type(
            &[
                p.into(),
                i.into(),
                i.into(),
                self.ctx.i64_type().into(),
                i.into(),
            ],
            false,
        );
        let callee = crate::llvm::function(&self.module, "godot_llvm_rt_packed_at", ty)?;
        let ptr = self
            .b
            .build_call(
                callee,
                &[
                    self.fun.get_first_param().unwrap().into(),
                    self.int(base).into(),
                    self.int(packed).into(),
                    index.into(),
                    self.int(write.into()).into(),
                ],
                "packed.at",
            )?
            .try_as_basic_value()
            .unwrap_basic()
            .into_pointer_value();
        let checked = self.block("packed.valid");
        self.b.build_conditional_branch(
            self.b.build_is_not_null(ptr, "in.bounds")?,
            checked,
            slow,
        )?;
        self.at(checked);
        Ok(ptr)
    }

    fn packed_value(
        &self,
        ptr: PointerValue<'c>,
        packed: u32,
        tag: u32,
        value: Option<BasicValueEnum<'c>>,
    ) -> Result<BasicValueEnum<'c>> {
        let b = &self.b;
        let c = self.ctx;
        let narrow: Option<BasicTypeEnum> = match packed {
            29 => Some(c.i8_type().into()),
            30 => Some(c.i32_type().into()),
            32 => Some(c.f32_type().into()),
            _ => None,
        };
        let raw = if let Some(v) = value {
            let item = match narrow {
                Some(BasicTypeEnum::IntType(t)) => b
                    .build_int_truncate(v.into_int_value(), t, "narrow")?
                    .into(),
                Some(BasicTypeEnum::FloatType(t)) => b
                    .build_float_trunc(v.into_float_value(), t, "narrow")?
                    .into(),
                _ => v,
            };
            b.build_store(ptr, item)?
                .set_alignment(if packed == 29 { 1 } else { 4 })
                .map_err(fatal)?;
            item
        } else if let Some(t) = narrow {
            b.build_load(t, ptr, "packed.item")?
        } else {
            return self.load_numeric(ptr, tag);
        };
        // Forward the value *after* narrowing, just like a fresh indexed read.
        Ok(match packed {
            29 => b
                .build_int_z_extend(raw.into_int_value(), c.i64_type(), "byte")?
                .into(),
            30 => b
                .build_int_s_extend(raw.into_int_value(), c.i64_type(), "signed")?
                .into(),
            32 => b
                .build_float_ext(raw.into_float_value(), c.f64_type(), "widen")?
                .into(),
            _ => raw,
        })
    }

    fn load_numeric(&self, ptr: PointerValue<'c>, tag: u32) -> Result<BasicValueEnum<'c>> {
        if tag == BOOL {
            let byte = self.ctx.i8_type();
            let value = self.b.build_load(byte, ptr, "bool.byte")?.into_int_value();
            return Ok(self
                .b
                .build_int_compare(IntPredicate::NE, value, byte.const_zero(), "bool")?
                .into());
        }
        let ty: BasicTypeEnum = match tag {
            INT => self.ctx.i64_type().into(),
            FLOAT => self.ctx.f64_type().into(),
            _ => self
                .ctx
                .f32_type()
                .vec_type(function::width(tag).ok_or_else(|| fatal("invalid math tag"))?)
                .into(),
        };
        let value = self.b.build_load(ty, ptr, "operand")?;
        if let BasicValueEnum::VectorValue(v) = value {
            v.as_instruction()
                .unwrap()
                .set_alignment(4)
                .map_err(fatal)?;
        }
        Ok(value)
    }

    // Bound code growth to short dynamic arithmetic chains. The primary
    // (possibly profile-selected) pair has already been tried. Dispatch
    // remaining common pairs by the actual tags, then use ordinary Godot
    // evaluation on a miss. No copy of the dynamic tail per specialization.
    fn alternatives(&mut self, chain: &[Expression], done: BasicBlock<'c>) -> Result<()> {
        use function::{VECTOR2, VECTOR3, VECTOR4};
        let first = &chain[0];
        let Operation::Binary(_, ref pairs) = first.op else {
            return Ok(());
        };
        let split = pairs.len() >= 2;
        // The only possible pair is the primary one.
        if pairs.len() == 1 {
            return Ok(());
        }
        if chain.len() > 4
            || (!split && chain.len() < 2)
            || !chain.iter().all(|e| {
                e.dynamic
                    && e.dst >> 28 == function::TEMPORARY
                    && matches!(e.op, Operation::Binary(6..=9, ..))
            })
        {
            return Ok(());
        }
        let fallback = self.block("generic");
        for e in &chain[..chain.len() - 1] {
            self.payload(e.dst, 0, fallback, false)?;
        }
        // With one alternative its payload guards already select the
        // right representation, so no separate runtime tag query is needed.
        let key = if pairs.len() == 2 && pairs.contains(&(first.inputs[0].1, first.inputs[1].1)) {
            None
        } else {
            self.call("pair", &[first.inputs[0].0, first.inputs[1].0], None)?;
            self.status.take()
        };
        let dispatch = self.b.get_insert_block().unwrap();
        let mut cases = Vec::new();
        let default_pairs = [
            (INT, INT),
            (FLOAT, INT),
            (INT, FLOAT),
            (FLOAT, FLOAT),
            (VECTOR2, VECTOR2),
            (VECTOR3, VECTOR3),
            (VECTOR4, VECTOR4),
        ];
        for &(x, y) in if split {
            pairs.as_slice()
        } else {
            &default_pairs
        } {
            if (x, y) == (first.inputs[0].1, first.inputs[1].1) {
                continue;
            }
            if first.inputs[0].0 == first.inputs[1].0 && x != y {
                continue;
            }
            let mut tags = HashMap::from([(first.inputs[0].0, x), (first.inputs[1].0, y)]);
            let mut types = Vec::new();
            for e in chain {
                let Operation::Binary(op, ..) = e.op else {
                    unreachable!()
                };
                let mut tag = |j: usize| {
                    let (slot, default) = e.inputs[j];
                    *tags.entry(slot).or_insert(default)
                };
                let inputs = [tag(0), tag(1)];
                if !inputs
                    .iter()
                    .all(|&t| matches!(t, INT | FLOAT | VECTOR2 | VECTOR3 | VECTOR4))
                {
                    break;
                }
                let Some(t) = binary_type(op, inputs[0], inputs[1]) else {
                    break;
                };
                tags.insert(e.dst, t);
                types.push(t);
            }
            if types.len() != chain.len() {
                continue;
            }
            let block = self.block("pair");
            cases.push((self.int((x << 8) | y), block));
            self.at(block);
            let mut values = HashMap::new();
            for (i, e) in chain.iter().enumerate() {
                let Operation::Binary(op, ..) = e.op else {
                    unreachable!()
                };
                let mut operand = |j: usize| -> Result<BasicValueEnum<'c>> {
                    let (id, tag) = e.inputs[j];
                    if let Some(&v) = values.get(&id) {
                        return Ok(v);
                    }
                    let value = self.read(id, if i == 0 { [x, y][j] } else { tag }, fallback)?;
                    values.insert(id, value);
                    Ok(value)
                };
                let math = math::Math::new(self.ctx, &self.b, &self.module);
                let result = math.binary(types[i], op, operand(0)?, operand(1)?, Some(fallback))?;
                values.insert(e.dst, result);
            }
            let dst = chain.last().unwrap().dst;
            let value = values[&dst];
            let out = self.payload(dst, *types.last().unwrap(), fallback, true)?;
            self.b
                .build_store(out, value)?
                .set_alignment(4)
                .map_err(fatal)?;
            self.jump(done)?;
        }
        if split && !cases.is_empty() {
            self.splits += 1;
        }
        self.at(dispatch);
        if let Some(key) = key {
            self.b.build_switch(key, fallback, &cases)?;
        } else {
            self.jump(cases.first().map_or(fallback, |&(_, block)| block))?;
        }
        self.at(fallback);
        Ok(())
    }

    fn flush(&mut self, sink: Sink) -> Result<()> {
        for left in std::mem::take(&mut self.siblings) {
            self.lower_chain(left, Vec::new(), Sink::Slot)?;
        }
        if let Some((array, items)) = self.literal_array.take() {
            self.call("container", &array, Some(&items))?;
        }
        let chain = std::mem::take(&mut self.chain);
        let lines = std::mem::take(&mut self.lines);
        self.lower_chain(chain, lines, sink)
    }

    fn lower_chain(
        &mut self,
        chain: Vec<Expression>,
        lines: Vec<(usize, u32)>,
        sink: Sink,
    ) -> Result<()> {
        let branch = sink == Sink::Branch;
        let Some(last) = chain.last() else {
            return Ok(());
        };
        // An isolated binary expression can consume a dynamic dictionary
        // value through the same guarded loads as a longer chain.
        if chain.len() == 1
            && sink == Sink::Slot
            && (!self.inline || last.dynamic && !matches!(last.op, Operation::Binary(..)))
            && matches!(last.op, Operation::NumericCast | Operation::Unary(_) | Operation::Binary(0..=8 | 16..=18, ..))
            && math::transform_width(last.inputs[0].1).is_none()
        {
            self.mark_miss(Miss::Isolated)?;
            return self.fallback(last);
        }
        let stored = self
            .stored
            .take()
            .filter(|v| Some(v.block) == self.b.get_insert_block());
        let slow = self.block("dynamic");
        let done = self.block("math.end");

        let mut values = HashMap::new();
        let mut writes = Vec::new();
        // A read-modify-write with a stable index needs one bounds check and
        // one writable view. Never borrow across a callback or another access.
        let mut writable = None;
        let mut field_output = None;
        for (i, e) in chain.iter().enumerate() {
            self.mark_miss(Miss::Temporary)?;
            if matches!(e.op, Operation::Assign) && i + 1 < chain.len() {
                // Deferred writes may only target scalar or vector locals.
                // Preflight them before modifying any externally visible slot.
                self.payload(e.dst, e.tag | 0x100, slow, false)?;
                if !writes.contains(&(e.dst, e.tag)) {
                    writes.push((e.dst, e.tag));
                }
            }
            if matches!(e.op, Operation::FieldRead { .. }) && (i + 1 < chain.len() || branch) {
                self.payload(e.dst, e.tag | 0x100, slow, false)?;
            }
            if e.dynamic && (i + 1 < chain.len() || branch) {
                self.payload(e.dst, 0, slow, false)?;
            }
            if let Operation::Direct { base, script, .. } = &e.op
                && *script != u32::MAX
            {
                self.mark_miss(Miss::Receiver)?;
                self.call("exact_script", &[*base, *script], None)?;
                let checked = self.block("receiver");
                self.test(checked, slow)?;
                self.at(checked);
            }
            if i == 0
                && let Operation::PackedRead { base, packed, .. } = e.op
                && let Some(prev) = &stored
                && (base, e.inputs[0].0, packed) == (prev.base, prev.index, prev.packed)
            {
                self.mark_miss(Miss::Packed)?;
                let valid = self.block("packed.forward");
                self.b.build_conditional_branch(prev.valid, valid, slow)?;
                self.at(valid);
                values.insert((e.dst, e.tag), prev.value);
                continue;
            }
            let mut args = Vec::new();
            for &(slot, tag) in &e.inputs {
                let key = (slot, tag);
                let v = if let Some(&v) = values.get(&key) {
                    v
                } else {
                    self.mark_miss(Miss::Operand)?;
                    let v = self.read(slot, tag, slow)?;
                    values.insert(key, v);
                    v
                };
                args.push(v);
            }
            self.mark_miss(match e.op {
                Operation::NullTest { .. } => Miss::Null,
                Operation::StringTest { .. } => Miss::String,
                Operation::FieldRead { .. } => Miss::Field,
                Operation::PackedRead { .. } | Operation::PackedWrite { .. } => Miss::Packed,
                Operation::Lookup(_) => Miss::Lookup,
                _ => Miss::Arithmetic,
            })?;
            let math = math::Math::new(self.ctx, &self.b, &self.module);
            let out = match &e.op {
                Operation::StringTest { lhs, rhs, op } => {
                    self.publish(*lhs)?;
                    self.publish(*rhs)?;
                    let result = self
                        .frame_query(
                            "godot_llvm_rt_string_test",
                            &[*op, *lhs, *rhs],
                            self.ctx.i32_type().into(),
                        )?
                        .into_int_value();
                    let ok = self.b.build_int_compare(
                        IntPredicate::SGE,
                        result,
                        self.int(0),
                        "strings",
                    )?;
                    let next = self.block("string.test");
                    self.b.build_conditional_branch(ok, next, slow)?;
                    self.at(next);
                    self.b
                        .build_int_compare(IntPredicate::NE, result, self.int(0), "matched")?
                        .into()
                }
                Operation::NullTest { object, op, .. } => {
                    self.publish(*object)?;
                    let status = self
                        .frame_query(
                            "godot_llvm_rt_is_null",
                            &[*object],
                            self.ctx.i32_type().into(),
                        )?
                        .into_int_value();
                    let ok = self.b.build_int_compare(
                        IntPredicate::SGE,
                        status,
                        self.int(0),
                        "object.or.nil",
                    )?;
                    let next = self.block("null.test");
                    self.b.build_conditional_branch(ok, next, slow)?;
                    self.at(next);
                    self.b
                        .build_int_compare(IntPredicate::NE, status, self.int(*op), "is.null")?
                        .into()
                }
                Operation::FieldRead { base, name, script } => {
                    let ptr = self.field_payload(*base, *name, *script, e.tag, slow)?;
                    // Reuse a checked field for read-modify-write only
                    // across pure, callback-free arithmetic and plain reads.
                    if let Operation::FieldWrite { name: n, script: s } = last.op
                        && (last.dst, n, s, last.tag) == (*base, *name, *script, e.tag)
                        && chain[i + 1..chain.len() - 1].iter().all(|op| {
                            op.pure_temp() || matches!(op.op, Operation::FieldRead { .. })
                        })
                    {
                        field_output = Some(ptr);
                    }
                    self.load_numeric(ptr, e.tag)?
                }
                Operation::PackedRead {
                    base,
                    packed,
                    nonnegative,
                } => {
                    let key = e.inputs[0].0;
                    let update = matches!(last.op, Operation::PackedWrite { packed: t,.. } if t == *packed)
                        && last.dst == *base
                        && last.inputs[1].0 == key
                        && matches!(
                            key >> 28,
                            function::LOCAL | function::PARAMETER | function::CONSTANT
                        )
                        && chain[i + 1..chain.len() - 1].iter().all(|op| {
                            op.dst != key
                                && op.dst != *base
                                && (op.pure_temp()
                                    || matches!(op.op, Operation::Assign)
                                        && op.dst >> 28 == function::LOCAL)
                        });
                    let ptr = self.packed_at(
                        *base,
                        *packed | (u32::from(*nonnegative) << 8),
                        args[0].into_int_value(),
                        update,
                        slow,
                    )?;
                    if update {
                        writable = Some(ptr);
                    }
                    self.packed_value(ptr, *packed, e.tag, None)?
                }
                Operation::PackedWrite {
                    packed,
                    nonnegative,
                } => {
                    // A write always ends its chain. No deoptimization after the store.
                    debug_assert_eq!(i + 1, chain.len());
                    let ptr = match writable {
                        Some(ptr) => ptr,
                        None => self.packed_at(
                            e.dst,
                            *packed | (u32::from(*nonnegative) << 8),
                            args[1].into_int_value(),
                            true,
                            slow,
                        )?,
                    };
                    self.packed_value(ptr, *packed, e.tag, Some(args[0]))?
                }
                Operation::Contains { items, .. } => {
                    let mut found = self.ctx.bool_type().const_zero();
                    for item in items {
                        let hit = self.b.build_int_compare(
                            IntPredicate::EQ,
                            args[0].into_int_value(),
                            self.constants[item].1.into_int_value(),
                            "contains",
                        )?;
                        found = self.b.build_or(found, hit, "any")?;
                    }
                    found.into()
                }
                Operation::Lookup(query) => self.lookup(query, e.tag, slow)?,
                Operation::Assign | Operation::FieldWrite { .. } => args[0],
                Operation::Component { lane, .. } => {
                    let value = self
                        .b
                        .build_extract_element(
                            args[0].into_vector_value(),
                            self.int(*lane),
                            "component",
                        )?
                        .into_float_value();
                    self.b
                        .build_float_ext(value, self.ctx.f64_type(), "scalar")?
                        .into()
                }
                Operation::NumericCast if e.tag == INT => {
                    math.truncate(args[0].into_float_value())?
                }
                Operation::NumericCast => self
                    .b
                    .build_signed_int_to_float(
                        args[0].into_int_value(),
                        self.ctx.f64_type(),
                        "widen",
                    )?
                    .into(),
                Operation::Construct => {
                    let n = function::lanes(e.tag).unwrap();
                    let mut v = if e.tag == function::COLOR {
                        function::default_color(self.ctx)
                    } else {
                        self.ctx.f32_type().vec_type(n).const_zero()
                    };
                    for (i, &arg) in args.iter().enumerate() {
                        let x = function::real(self.ctx, &self.b, arg)?;
                        v = self
                            .b
                            .build_insert_element(v, x, self.int(i as u32), "coordinate")?;
                    }
                    v.into()
                }
                Operation::Direct { symbol, .. } => {
                    function::call_direct(self.ctx, &self.module, &self.b, symbol, e.tag, &args)?
                }
                Operation::Engine { symbol, base, .. } => {
                    debug_assert_eq!(i + 1, chain.len());
                    if e.tag != 0 {
                        self.payload(e.dst, e.tag | 0x100, slow, false)?;
                    }
                    self.engine_call(symbol, *base, e.tag, &args, slow)?
                }

                Operation::Binary(8, ..) if math::transform_width(e.inputs[0].1).is_some() => {
                    math.transform(args[0], args[1])?
                }
                Operation::Binary(op, ..) => {
                    math.binary(e.tag, *op, args[0], args[1], Some(slow))?
                }
                Operation::Unary(op) => math.unary(*op, e.tag, args[0])?,
                Operation::Builtin {
                    method: true, name, ..
                } => math.vector(name, &args)?,
                Operation::Builtin {
                    method: false,
                    name,
                    ..
                } => math.utility(name, &args)?,
            };
            values.insert((e.dst, e.tag), out);
        }

        // No callback can invalidate the preflighted locals between
        // checking the last destination and committing those locals.
        let mut value = values[&(last.dst, last.tag)];
        let engine = matches!(last.op, Operation::Engine { .. });
        let predicate =
            if matches!(last.op, Operation::PackedWrite { .. }) || engine && last.tag == 0 {
                None
            } else if branch {
                Some(self.b.build_int_z_extend(
                    value.into_int_value(),
                    self.ctx.i32_type(),
                    "predicate",
                )?)
            } else {
                let out = if sink == Sink::Return {
                    // Skipping the source slot must never postpone a destructor.
                    self.mark_miss(Miss::Temporary)?;
                    self.payload(last.dst, last.tag | 0x100, slow, false)?;
                    self.mark_miss(Miss::Return)?;
                    let ptr = self
                        .frame_query(
                            "godot_llvm_rt_result_payload",
                            &[last.tag],
                            self.ctx.ptr_type(Default::default()).into(),
                        )?
                        .into_pointer_value();
                    let valid = self.b.build_is_not_null(ptr, "result.valid")?;
                    let next = self.block("return.value");
                    self.b.build_conditional_branch(valid, next, slow)?;
                    self.at(next);
                    ptr
                } else if let Operation::FieldWrite { name, script } = last.op {
                    self.mark_miss(Miss::Field)?;
                    match field_output {
                        Some(ptr) => ptr,
                        None => self.field_payload(last.dst, name, script, last.tag, slow)?,
                    }
                } else {
                    self.mark_miss(Miss::Output)?;
                    // The output of an engine call was checked before the call.
                    let miss = if engine { self.error } else { slow };
                    self.payload(last.dst, last.tag, miss, true)?
                };
                if last.tag == BOOL {
                    value = self
                        .b
                        .build_int_z_extend(value.into_int_value(), self.ctx.i8_type(), "bool")?
                        .into();
                }
                self.b
                    .build_store(out, value)?
                    .set_alignment(if last.tag == BOOL { 1 } else { 4 })
                    .map_err(fatal)?;
                None
            };
        for key in writes {
            if key != (last.dst, last.tag) {
                let out = self.payload(key.0, key.1, self.error, true)?;
                self.b
                    .build_store(out, values[&key])?
                    .set_alignment(4)
                    .map_err(fatal)?;
            }
        }
        if let Some(&(_, line)) = lines.last() {
            self.call("line", &[line], None)?;
        }
        let fast_block = self.b.get_insert_block().unwrap();
        self.jump(done)?;
        self.at(slow);
        let mut before = std::mem::take(&mut self.locals);
        if sink == Sink::Slot {
            self.alternatives(&chain, done)?;
        }
        let mut locations = lines.into_iter().peekable();
        for (i, e) in chain.iter().enumerate() {
            while let Some((_, line)) = locations.next_if(|&(at, _)| at == i) {
                self.call("line", &[line], None)?;
            }
            self.fallback(e)?;
        }
        for (_, line) in locations {
            self.call("line", &[line], None)?;
        }
        if branch {
            self.call("truth", &[last.dst], None)?;
        } else if sink == Sink::Return {
            self.call("result", &[last.dst, 0], None)?;
        }
        let slow_block = self.b.get_insert_block().unwrap();
        self.jump(done)?;
        self.at(done);
        if let Operation::PackedWrite { packed, .. } = last.op {
            let cached = self.b.build_phi(value.get_type(), "stored")?;
            cached.add_incoming(&[
                (&value, fast_block),
                (&value.get_type().const_zero(), slow_block),
            ]);
            let valid = self.b.build_phi(self.ctx.bool_type(), "stored.valid")?;
            valid.add_incoming(&[
                (&self.ctx.bool_type().const_int(1, false), fast_block),
                (&self.ctx.bool_type().const_zero(), slow_block),
            ]);
            self.stored = Some(StoredElement {
                block: done,
                base: last.dst,
                index: last.inputs[1].0,
                packed,
                value: cached.as_basic_value(),
                valid: valid.as_basic_value().into_int_value(),
            });
        }
        for e in &chain {
            if e.dst >> 28 != function::LOCAL {
                continue;
            }
            before.retain(|&(slot, _), _| slot != e.dst);
            if !matches!(e.op, Operation::Assign) {
                continue;
            }
            let key = (e.dst, e.tag);
            let value = values[&key];
            let cached = self.b.build_phi(value.get_type(), "local")?;
            cached.add_incoming(&[
                (&value, fast_block),
                (&value.get_type().const_zero(), slow_block),
            ]);
            let valid = self.b.build_phi(self.ctx.bool_type(), "available")?;
            valid.add_incoming(&[
                (&self.ctx.bool_type().const_int(1, false), fast_block),
                (&self.ctx.bool_type().const_zero(), slow_block),
            ]);
            before.insert(
                key,
                (
                    cached.as_basic_value(),
                    valid.as_basic_value().into_int_value(),
                ),
            );
        }
        self.locals = before;
        self.status = if let Some(flag) = predicate {
            let phi = self.b.build_phi(self.ctx.i32_type(), "condition")?;
            phi.add_incoming(&[(&flag, fast_block), (&self.status.unwrap(), slow_block)]);
            Some(phi.as_basic_value().into_int_value())
        } else {
            None
        };
        Ok(())
    }

    // Each operation becomes a direct call with its own C prototype. Variadic
    // Godot calls use a private constant array of operand addresses.
    fn call(&mut self, helper: &str, fixed: &[u32], operands: Option<&[u32]>) -> Result<()> {
        let integer_loop = matches!(helper, "iterate_int" | "range");
        let helper = if helper == "iterate_int" {
            "iterate"
        } else {
            helper
        };
        if !matches!(helper, "line" | "truth" | "profile_tags" | "exact_script") {
            self.locals.clear();
        }
        if self.inline && helper != "line" {
            // Calls read or replace exactly the slots in the ABI operands.
            // Iterator and range counters also use adjacent hidden locals.
            let skip = usize::from(helper == "profile_tags");
            for &id in fixed[skip..].iter().chain(operands.unwrap_or_default()) {
                self.publish(id)?;
            }
            if matches!(helper, "iterate" | "range") {
                self.publish(fixed[0] + 1)?;
                if helper == "range" {
                    self.publish(fixed[0] + 2)?;
                    self.publish(fixed[0] + 3)?;
                }
            }
        }
        let mut args: Vec<BasicMetadataValueEnum> =
            vec![self.fun.get_first_param().unwrap().into()];
        let mut inline = false;
        match (helper, fixed) {
            ("size", &[dst, _, _]) => {
                // Until endloop proves invariance, -1 folds to the original call.
                args.push(self.base(dst).unwrap().into());
                args.push(self.ctx.i64_type().const_all_ones().into());
                inline = true;
            }
            ("line", &[line]) if self.inline => {
                let ptr = self.fun.get_nth_param(4).unwrap().into_pointer_value();
                self.b.build_store(ptr, self.int(line))?;
                return Ok(());
            }
            ("assign", &[dst, src, _]) => {
                if let (Some(a), Some(b)) = (self.base(dst), self.base(src)) {
                    args.extend([BasicMetadataValueEnum::from(a), b.into()]);
                    inline = true;
                }
            }
            ("iterate" | "range", &[counter, dst, 0 | INT, 0])
                if integer_loop
                    && counter >> 28 == function::LOCAL
                    && dst >> 28 == function::LOCAL =>
            {
                let end = counter + if helper == "range" { 3 } else { 1 };
                if let (Some(stack), Some(_)) = (self.base(end), self.base(dst)) {
                    args.push(stack.into());
                    inline = true;
                }
            }
            ("reset", &[dst, _]) | ("truth", &[dst]) => {
                if let Some(a) = self.base(dst) {
                    args.push(a.into());
                    inline = true;
                }
            }
            _ => {}
        }
        args.extend(
            fixed
                .iter()
                .map(|&v| BasicMetadataValueEnum::from(self.int(v))),
        );
        let helper = if self.profile.binary && helper == "binary" {
            let slot = self
                .miss
                .ok_or_else(|| fatal("missing binary fallback reason"))?;
            args.push(self.int(self.profile.binary_site()?).into());
            args.push(
                self.b
                    .build_load(self.ctx.i32_type(), slot, "reason")?
                    .into_int_value()
                    .into(),
            );
            "profile_binary"
        } else {
            helper
        };
        if let Some(ids) = operands {
            let ptr = if ids.is_empty() {
                self.ctx.ptr_type(Default::default()).const_null()
            } else {
                let values = ids.iter().map(|&v| self.int(v)).collect::<Vec<_>>();
                let array = self.ctx.i32_type().const_array(&values);
                let global = self.module.add_global(array.get_type(), None, "args");
                global.set_linkage(Linkage::Private);
                global.set_constant(true);
                global.set_initializer(&array);
                global.as_pointer_value()
            };
            args.push(ptr.into());
            args.push(self.int(ids.len() as u32).into());
        }
        let types: Vec<BasicMetadataTypeEnum> = args
            .iter()
            .map(|arg| match arg {
                BasicMetadataValueEnum::PointerValue(p) => p.get_type().into(),
                BasicMetadataValueEnum::IntValue(i) => i.get_type().into(),
                _ => unreachable!(),
            })
            .collect();
        let symbol = if let Some(symbol) = self.wrapper.take() {
            symbol
        } else if inline {
            format!("godot_llvm_inline_{helper}")
        } else {
            format!("godot_llvm_rt_{helper}")
        };
        let ty = self.ctx.i32_type().fn_type(&types, false);
        let callee = crate::llvm::function(&self.module, &symbol, ty)?;
        let status = self
            .b
            .build_call(callee, &args, "status")?
            .try_as_basic_value()
            .unwrap_basic()
            .into_int_value();
        if helper == "await" && self.inline {
            self.suspension.push(status.as_instruction_value().unwrap());
        }
        // The source location setter is infallible. Keep the write for
        // diagnostics without branching to the error exit at every line.
        if helper == "line" {
            return Ok(());
        }
        let ok = self
            .b
            .build_int_compare(IntPredicate::SGE, status, self.int(0), "ok")?;
        let next = self.block("next");
        self.b.build_conditional_branch(ok, next, self.error)?;
        self.at(next);
        self.status = Some(status);
        Ok(())
    }

    // A compact consecutive range can directly index a constant table of
    // block addresses. Leave small and sparse switches to target lowering.
    pub fn integer_match(
        &mut self,
        src: u32,
        cases: &[AotCase],
        arms: u32,
        fallback: u32,
    ) -> Result<()> {
        self.recursive = None;
        self.flush(Sink::Slot)?;
        self.locals.clear();
        let exit = self.block("match.end");
        let blocks: Vec<_> = (0..arms).map(|_| self.block("case")).collect();
        let arm = |i: u32| {
            blocks
                .get(i as usize)
                .copied()
                .ok_or_else(|| fatal("invalid case index"))
        };
        let default = if fallback == arms {
            let target = self.targets.get(&self.event).copied();
            if let Some(target) = target {
                self.arrivals.entry(target).or_default().push(Locals::new());
            }
            target.unwrap_or(exit)
        } else {
            arm(fallback)?
        };
        let ty = self.ctx.i64_type();
        let mut keys = std::collections::HashSet::new();
        let mut labels = Vec::with_capacity(cases.len());
        for case in cases {
            if case.arm == fallback {
                return Err(fatal("case targets the default arm"));
            }
            if !keys.insert(case.key) {
                return Err(fatal("duplicate match key"));
            }
            labels.push((ty.const_int(case.key as u64, false), arm(case.arm)?));
        }
        // Non-integers go to the default, including floats equal to a key.
        // Choose an unused value without reserving any part of the i64 domain.
        let mut miss = i64::MIN;
        while keys.contains(&miss) {
            miss += 1;
        }
        let ptr = self.ctx.ptr_type(Default::default());
        let signature = ty.fn_type(&[ptr.into(), self.ctx.i32_type().into(), ty.into()], false);
        self.publish(src)?;
        let name = "godot_llvm_rt_match_int";
        let reader = crate::llvm::function(&self.module, name, signature)?;
        let args = [
            self.fun.get_first_param().unwrap().into(),
            self.int(src).into(),
            ty.const_int(miss as u64, false).into(),
        ];
        let value = self
            .b
            .build_call(reader, &args, "key")?
            .try_as_basic_value()
            .unwrap_basic()
            .into_int_value();
        let minimum = *keys.iter().min().ok_or_else(|| fatal("empty match"))?;
        let maximum = *keys.iter().max().unwrap();
        if cases.len() >= 4 && maximum.abs_diff(minimum) == cases.len() as u64 - 1 {
            let mut sorted = cases.iter().collect::<Vec<_>>();
            sorted.sort_unstable_by_key(|case| case.key);
            let mut addresses = Vec::with_capacity(cases.len());
            for case in sorted {
                // All targets are non-entry blocks in this function. Their
                // addresses are consumed only by the indirect branch below.
                let address = unsafe { arm(case.arm)?.get_address() };
                addresses.push(address.ok_or_else(|| fatal("invalid case address"))?);
            }
            let table = ptr.const_array(&addresses);
            let global = self
                .module
                .add_global(table.get_type(), None, "match.table");
            global.set_linkage(Linkage::Private);
            global.set_constant(true);
            global.set_initializer(&table);

            // Wrapping subtraction followed by one unsigned test also rejects
            // values below minimum, even for ranges touching i64::MIN/MAX.
            let index =
                self.b
                    .build_int_sub(value, ty.const_int(minimum as u64, false), "index")?;
            let valid = self.b.build_int_compare(
                IntPredicate::ULT,
                index,
                ty.const_int(cases.len() as u64, false),
                "in.range",
            )?;
            let dispatch = self.block("dispatch");
            self.b.build_conditional_branch(valid, dispatch, default)?;
            self.at(dispatch);
            // The unsigned guard dominates this load and the table is constant.
            let entry = unsafe {
                self.b.build_in_bounds_gep(
                    table.get_type(),
                    global.as_pointer_value(),
                    &[self.int(0), index],
                    "entry",
                )?
            };
            let address = self
                .b
                .build_load(ptr, entry, "target")?
                .into_pointer_value();
            let targets = blocks
                .iter()
                .enumerate()
                .filter_map(|(i, &bb)| (i != fallback as usize).then_some(bb))
                .collect::<Vec<_>>();
            self.b.build_indirect_branch(address, &targets)?;
        } else {
            self.b.build_switch(value, default, &labels)?;
        }
        self.scopes.push(Scope::Match(blocks, exit));
        Ok(())
    }

    fn hoist_invariants(&mut self) -> Result<()> {
        let Some(invariants) = self.invariants.take() else {
            return Ok(());
        };
        let init = self.ctx.create_builder();
        init.position_before(&invariants.preheader.get_terminator().unwrap());
        // Parameter slots are disjoint from locals and cannot be rebound in
        // this loop. Move only the non-throwing tag probe. A mismatched tag
        // still selects the original fallback at the point of use.
        for sites in invariants.guards.into_inner().into_values() {
            let (first, rest) = sites.split_first().unwrap();
            first.remove_from_basic_block();
            init.insert_instruction(first, Some("loop.parameter"));
            for site in rest {
                site.replace_all_uses_with(first);
                site.erase_from_basic_block();
            }
        }
        if invariants.sizes.is_empty() {
            return Ok(());
        }
        let ptr = self.ctx.ptr_type(Default::default());
        let i = self.ctx.i32_type();
        let ty = self
            .ctx
            .i64_type()
            .fn_type(&[ptr.into(), i.into(), i.into()], false);
        let length = crate::llvm::function(&self.module, "godot_llvm_inline_length", ty)?;
        for ((base, tag), sites) in invariants.sizes {
            let args = [
                self.base(base).unwrap().into(),
                self.int(base).into(),
                self.int(tag).into(),
            ];
            let count = init
                .build_call(length, &args, "loop.length")?
                .try_as_basic_value()
                .unwrap_basic();
            for site in sites {
                if !site.set_operand(2, count) {
                    return Err(fatal("missing array size operand"));
                }
            }
        }
        Ok(())
    }

    fn mark_tail(&self, call: InstructionValue<'c>) -> Result<()> {
        // Bit 31 is a hint. Keep the low bits for the checked fallback.
        let pc = self.entries.len() as u32 - 1;
        if !call.set_operand(4, self.int(pc | (1 << 31))) {
            return Err(fatal("missing recursion continuation"));
        }
        Ok(())
    }

    // Jump from the current block into a join, or into the tail copy that
    // was selected for this edge. Returns whether the edge was routed.
    fn leave(&mut self, source: usize, join: BasicBlock<'c>, locals: Locals<'c>) -> Result<bool> {
        let target = self.targets.get(&source).copied();
        if let Some(target) = target {
            self.arrivals.entry(target).or_default().push(locals);
        }
        self.jump(target.unwrap_or(join))?;
        Ok(target.is_some())
    }

    pub(crate) fn clear_routes(&mut self) {
        self.targets.clear();
        self.arrivals.clear();
    }

    pub(crate) fn tail_block(&self) -> BasicBlock<'c> {
        self.block("tail")
    }

    pub(crate) fn route(&mut self, source: usize, block: BasicBlock<'c>) {
        self.targets.insert(source, block);
    }

    pub(crate) fn checkpoint(&self) -> Checkpoint<'c> {
        Checkpoint {
            block: self.b.get_insert_block().unwrap(),
            locals: self.locals.clone(),
            ordinals: (self.branches, self.expressions),
        }
    }

    // A copy starts with the typed locals of its only incoming edge. The
    // profile numbering restarts so each copy reports the original sites.
    pub(crate) fn enter_copy(&mut self, block: BasicBlock<'c>, saved: &Checkpoint<'c>) {
        let mut incoming = self.arrivals.remove(&block).unwrap_or_default();
        self.locals = match incoming.len() {
            1 => incoming.pop().unwrap(),
            _ => Locals::new(),
        };
        self.at(block);
        (self.branches, self.expressions) = saved.ordinals;
        self.stored = None;
        self.recursive = None;
    }

    pub(crate) fn leave_copy(&mut self, exit: Exit, rejoin: Option<BasicBlock<'c>>) -> Result<()> {
        match exit {
            // The return already terminated this copy. Only an empty block
            // without predecessors remains.
            Exit::Return => {
                self.b.build_unreachable()?;
            }
            Exit::Finish => {
                self.flush(Sink::Slot)?;
                self.b.build_return(Some(&self.int(0)))?;
            }
            Exit::Merge => {
                self.flush(Sink::Slot)?;
                self.jump(rejoin.ok_or_else(|| fatal("missing tail join"))?)?;
            }
        }
        Ok(())
    }

    pub(crate) fn restore(&mut self, saved: Checkpoint<'c>) {
        self.at(saved.block);
        self.locals = saved.locals;
        (self.branches, self.expressions) = saved.ordinals;
        self.stored = None;
        self.recursive = None;
    }

    // Typed locals of a copy do not dominate the common block.
    pub(crate) fn rejoin(&mut self, block: BasicBlock<'c>) -> Result<()> {
        self.recursive = None;
        self.flush(Sink::Slot)?;
        self.jump(block)?;
        self.at(block);
        self.locals.clear();
        self.stored = None;
        Ok(())
    }

    pub fn control(&mut self, action: &str, dst: u32) -> Result<()> {
        self.recursive = None;
        self.flush(Sink::Slot)?;
        if self.inline && matches!(action, "for" | "loop") {
            self.invariants = Some(LoopInvariants {
                preheader: self.b.get_insert_block().unwrap(),
                sizes: BTreeMap::new(),
                guards: RefCell::default(),
            });
        }
        if !matches!(action, "if" | "unless" | "else" | "endif") {
            self.locals.clear();
        }
        let bad = || fatal(format!("invalid control flow at {action}"));
        match action {
            "case" => {
                let Some(Scope::Match(blocks, exit)) = self.scopes.last() else {
                    return Err(bad());
                };
                let (exit, next) = (*exit, *blocks.get(dst as usize).ok_or_else(bad)?);
                if dst != 0 {
                    self.leave(self.event, exit, Locals::new())?;
                }
                self.at(next);
            }
            "endmatch" => {
                let Some(Scope::Match(_, exit)) = self.scopes.pop() else {
                    return Err(bad());
                };
                self.leave(self.event, exit, Locals::new())?;
                self.at(exit);
            }
            "if" | "unless" => {
                let (yes, no) = (self.block("then"), self.block("else"));
                if action == "if" {
                    self.test(yes, no)?
                } else {
                    self.test(no, yes)?
                }
                self.scopes.push(Scope::Branch(
                    Some(no),
                    self.block("join"),
                    self.locals.clone(),
                    no,
                    self.event,
                ));
                self.at(yes);
            }
            "else" => {
                let Some(Scope::Branch(Some(no), end, entry, ..)) = self.scopes.pop() else {
                    return Err(bad());
                };
                let from = self.b.get_insert_block().unwrap();
                self.leave(self.event, end, self.locals.clone())?;
                self.at(no);
                let then = std::mem::replace(&mut self.locals, entry);
                self.scopes
                    .push(Scope::Branch(None, end, then, from, self.event));
            }
            "endif" => {
                let Some(Scope::Branch(no, end, other, from, source)) = self.scopes.pop() else {
                    return Err(bad());
                };
                let here = self.b.get_insert_block().unwrap();
                let locals = std::mem::take(&mut self.locals);
                let mut routed = self.leave(self.event, end, locals.clone())?;
                if let Some(no) = no {
                    self.at(no);
                    routed |= self.leave(source, end, other.clone())?;
                } else {
                    routed |= self.targets.contains_key(&source);
                }
                self.at(end);
                // A routed edge enters a tail copy. The join keeps only the
                // general copy, so values from both branches cannot meet here.
                if routed {
                    return Ok(());
                }
                for (key, (v, ok)) in locals {
                    if let Some(&(alt, available)) = other.get(&key) {
                        let merged = self.b.build_phi(v.get_type(), "local.join")?;
                        merged.add_incoming(&[(&v, here), (&alt, from)]);
                        let valid = self.b.build_phi(self.ctx.bool_type(), "valid.join")?;
                        valid.add_incoming(&[(&ok, here), (&available, from)]);
                        self.locals.insert(
                            key,
                            (
                                merged.as_basic_value(),
                                valid.as_basic_value().into_int_value(),
                            ),
                        );
                    }
                }
            }
            "for" => {
                let (check, body, exit) = (
                    self.block("advance"),
                    self.block("body"),
                    self.block("exit"),
                );
                self.test(body, exit)?;
                self.scopes.push(Scope::For(check, body, exit));
                self.at(check);
            }
            "for_next" => {
                let Some(Scope::For(check, body, exit)) = self.scopes.pop() else {
                    return Err(bad());
                };
                self.test(body, exit)?;
                self.scopes.push(Scope::Loop(check, exit));
                self.at(body);
            }
            "loop" => {
                let check = self.block("check");
                self.jump(check)?;
                self.scopes.push(Scope::Loop(check, self.block("exit")));
                self.at(check);
            }
            "body" => {
                let Some(&Scope::Loop(_, exit)) = self.scopes.last() else {
                    return Err(bad());
                };
                let body = self.block("body");
                self.test(body, exit)?;
                self.at(body);
            }
            "endloop" => {
                let Some(Scope::Loop(check, exit)) = self.scopes.pop() else {
                    return Err(bad());
                };
                self.hoist_invariants()?;
                self.jump(check)?;
                self.at(exit);
            }
            "break" | "continue" => {
                let Some(Scope::Loop(check, exit)) = self
                    .scopes
                    .iter()
                    .rev()
                    .find(|s| matches!(s, Scope::Loop(..)))
                else {
                    return Err(bad());
                };
                self.jump(if action == "break" { *exit } else { *check })?;
                self.at(self.block("dead"));
            }
            "and" | "or" => {
                let or = action == "or";
                let (rhs, short) = (self.block("rhs"), self.block("short"));
                if or {
                    self.test(short, rhs)?
                } else {
                    self.test(rhs, short)?
                }
                self.scopes.push(Scope::Logic(or, short));
                self.at(rhs);
            }
            "logic_end" => {
                let Some(Scope::Logic(or, short)) = self.scopes.pop() else {
                    return Err(bad());
                };
                let end = self.block("join");
                self.jump(end)?;
                self.at(short);
                self.emit("boolean", &[dst, or.into()], None)?;
                self.jump(end)?;
                self.at(end);
            }
            "assert" => {
                let (pass, fail) = (self.block("assert.pass"), self.block("assert.fail"));
                self.test(pass, fail)?;
                self.at(fail);
                self.emit("assert_failed", &[dst], None)?;
                self.jump(self.error)?;
                self.at(pass);
            }
            "return" => {
                self.b.build_return(Some(&self.int(0)))?;
                self.at(self.block("dead"));
            }
            "await" => {
                let (pause, next, resume) = (
                    self.block("suspend"),
                    self.block("ready"),
                    self.block("resume"),
                );
                self.test(pause, next)?;
                self.at(pause);
                let id = self.int(self.entries.len() as u32);
                self.b.build_return(Some(&id))?;
                self.entries.push((id, resume));
                self.at(resume);
                self.emit("resume", &[dst], None)?;
                self.jump(next)?;
                self.at(next);
            }
            _ => return Err(bad()),
        }
        Ok(())
    }
    pub fn finish(&mut self) -> Result<()> {
        self.flush(Sink::Slot)?;
        if !self.scopes.is_empty() {
            return Err(fatal("unclosed native control flow"));
        }
        self.b.build_return(Some(&self.int(0)))?;
        // A loop may assign a local after its first await in source order.
        // Insert these barriers only when all local addresses are known.
        let slots: Vec<_> = self.private.borrow().keys().copied().collect();
        for &suspend in &self.suspension {
            self.b.position_before(&suspend);
            for &id in &slots {
                self.publish(id)?;
            }
        }
        self.at(self.fun.get_first_basic_block().unwrap());
        let pc = self.fun.get_nth_param(1).unwrap().into_int_value();
        self.b.build_switch(pc, self.error, &self.entries)?;
        if let Some(limits) = self.limits {
            for (required, available) in self.required.iter().zip(limits) {
                if required.get() > available {
                    return Err(fatal(format!(
                        "{} needs {} frame slots but has {available}",
                        self.symbol,
                        required.get()
                    )));
                }
            }
        }
        self.module.verify()?;
        Ok(())
    }
}
