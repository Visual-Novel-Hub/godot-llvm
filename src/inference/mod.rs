//! Owned frame events. Inference selects guarded code, never changes a
//! GDScript declaration, conversion, or the ABI of an exported method.
mod calls;
mod flow;
mod join;
mod transfer;
mod types;

use crate::{
    AotCase, Result, TypeInfo,
    function::{self, Address, CONSTANT},
    native::Native,
};
pub(crate) use calls::{Kernel, Project, Step};
use std::collections::HashMap;
use types::{Fact, Summary, Types};

#[derive(Clone, Copy)]
pub(crate) struct Hint {
    pub tag: u32,
    pub exact: bool,
    possible: Types,
    pub nonnegative: bool,
}

pub(crate) enum Event {
    Declare(u32, TypeInfo, u32, u32),
    Emit(String, Vec<u32>, Option<Vec<u32>>),
    Control(String, u32),
    Switch(u32, Vec<AotCase>, u32, u32),
    Math(Address, bool, String, u32, Vec<Address>),
    Direct(Address, String, u32, u32, u32, Vec<Address>),
    // Wrapper symbol, receiver, then class, method and kind for "bound".
    // The flag marks a wrapper that takes its operands from slots.
    Engine(Address, String, u32, [u32; 3], Vec<Address>, bool),
}

fn id(a: Address) -> u32 {
    a.kind << 28 | a.index
}

#[derive(Clone, Copy)]
struct Member {
    slot: u32,
    getter: u32,
    setter: bool,
    declared: Fact,
}

#[derive(Default)]
pub(crate) struct Program {
    symbol: String,
    key: u32,
    owner: u32,
    method: u32,
    parent: u32,
    members: Vec<(u32, Member)>,
    classes: HashMap<u32, u32>,
    constructor: Option<u32>,
    inline_dynamic: bool,
    pub params: Vec<Address>,
    pub events: Vec<Event>,
    constants: HashMap<u32, (u32, u64)>,
}

impl Program {
    pub fn new(symbol: String) -> Self {
        Self {
            symbol,
            ..Self::default()
        }
    }

    fn declared_result(&self) -> Fact {
        self.events
            .iter()
            .find_map(|e| match e {
                Event::Declare(u32::MAX, info, element, element_script) => {
                    Some(Fact::default().declared(
                        if info.kind == 1 { info.builtin } else { 0 },
                        info.script,
                        *element,
                        *element_script,
                    ))
                }
                _ => None,
            })
            .unwrap_or_default()
    }

    pub fn constant(&mut self, index: u32, tag: u32, bits: u64) {
        self.constants.insert(CONSTANT << 28 | index, (tag, bits));
    }

    pub fn record(&mut self, native: &mut Native<'_>, event: Event) -> Result<()> {
        if let Event::Emit(name, fixed, _) = &event {
            match (name.as_str(), fixed.as_slice()) {
                ("infer_function", &[key, owner, inline_dynamic, method, parent]) => {
                    self.key = key;
                    self.owner = owner;
                    self.method = method;
                    self.parent = parent;
                    self.inline_dynamic = inline_dynamic != 0;
                    return Ok(());
                }
                (
                    "infer_member",
                    &[
                        name,
                        slot,
                        getter,
                        setter,
                        tag,
                        script,
                        element,
                        element_script,
                    ],
                ) => {
                    self.members.push((
                        name,
                        Member {
                            slot,
                            getter,
                            setter: setter != 0,
                            declared: Fact::default().declared(
                                tag,
                                script,
                                element,
                                element_script,
                            ),
                        },
                    ));
                    return Ok(());
                }
                ("infer_class", &[slot, script, constructor]) => {
                    self.constructor = Some(constructor);
                    self.classes.insert(slot, script);
                    return Ok(());
                }
                _ => {}
            }
        }
        if native.inline {
            self.events.push(event);
        } else {
            return event.replay(native);
        }
        Ok(())
    }

    pub fn lower(&self, native: &mut Native<'_>, project: &Project) -> Result<String> {
        let optimize = native.inline && (project.resolved || self.key == 0);
        let mut analysis = if optimize {
            self.analyze(project, project.preferred(self.key))
        } else {
            Analysis::default()
        };
        if optimize && !native.profile.generate {
            self.specialize(native, project)?;
        }
        let mut versions = 0;
        // Only duplicate a bounded, non-resumable CFG if the alternative
        // changes an actual arithmetic instruction. Training and operator
        // profiling need a single copy of each original site.
        if optimize
            && native.versions == 0
            && !native.profile.generate
            && !native.profile.binary
            && let Some((guards, alt)) = self.frame_alternative(project, &analysis)
        {
            native.version_frame(&guards, |n| {
                self.replay_frame(n, project, &mut analysis, true)
                    .map(|_| ())
            })?;
            versions = 2;
            analysis = alt;
        }
        let forwarded = self.replay_frame(native, project, &mut analysis, optimize)?;
        if optimize
            && project.report
            && (forwarded != 0
                || analysis.inferred != 0
                || native.versions != 0
                || versions != 0
                || native.tails != 0
                || analysis.object_fields != 0
                || analysis.method_results != 0
                || analysis.named_results != 0
                || native.collection_reads != 0)
        {
            return Ok(format!(
                " inferred_operands={} numeric_copies={} specializations={} split_blocks={} split_tails={} frame_versions={versions} collection_reads={} object_fields={} method_results={} named_results={}",
                analysis.inferred,
                forwarded,
                native.versions,
                native.splits,
                native.tails,
                native.collection_reads,
                analysis.object_fields,
                analysis.method_results,
                analysis.named_results
            ));
        }
        Ok(String::new())
    }

    fn frame_alternative(
        &self,
        project: &Project,
        first: &Analysis,
    ) -> Option<(Vec<(u32, u32)>, Analysis)> {
        let other = project.alternative(self.key)?;
        if self.events.len() > 256 {
            return None;
        }
        let mut branch = false;
        for event in &self.events {
            match event {
                Event::Emit(n, ..) | Event::Control(n, _)
                    if matches!(n.as_str(), "await" | "recurse" | "frozen") =>
                {
                    return None;
                }
                Event::Switch(..) => branch = true,
                Event::Control(n, _) if matches!(n.as_str(), "if" | "unless" | "loop" | "for") => {
                    branch = true
                }
                _ => (),
            }
        }
        if !branch {
            return None;
        }
        let guards = self
            .params
            .iter()
            .zip(project.preferred(self.key))
            .zip(other)
            .filter_map(|((&a, &t), &alt)| (a.ty == 0 && t != 0 && t != alt).then_some((id(a), t)))
            .collect::<Vec<_>>();
        if guards.is_empty() {
            return None;
        }
        let alt = self.analyze(project, other);
        for (i, e) in self.events.iter().enumerate() {
            if matches!(e,Event::Emit(name,..) if name=="math_binary")
                && let (Some(a), Some(b)) = (first.hints.get(&i), alt.hints.get(&i))
                && a.iter().any(|(slot, v)| {
                    v.tag != 0 && b.get(slot).is_some_and(|w| w.tag != 0 && w.tag != v.tag)
                })
            {
                return Some((guards, alt));
            }
        }
        None
    }

    fn replay_frame(
        &self,
        native: &mut Native<'_>,
        project: &Project,
        analysis: &mut Analysis,
        optimize: bool,
    ) -> Result<usize> {
        // Training and operator profiling need one copy of each site.
        let mut tails = if optimize && !native.profile.generate && !native.profile.binary {
            self.tails(project, analysis, &native.profile)
        } else {
            HashMap::new()
        };
        // Each routed edge must know its copy before its source is emitted.
        native.clear_routes();
        let mut blocks = HashMap::new();
        for (&start, tail) in &tails {
            let copies = (0..tail.copies.len())
                .map(|_| native.tail_block())
                .collect::<Vec<_>>();
            for (&source, &copy) in &tail.sources {
                native.route(source, copies[copy]);
            }
            blocks.insert(start, copies);
        }
        let mut forwarded = 0;
        let mut merge = None;
        for i in 0..self.events.len() {
            if let Some((end, block)) = merge
                && end == i
            {
                native.rejoin(block)?;
                merge = None;
            }
            if let Some(tail) = tails.get_mut(&i) {
                let saved = native.checkpoint();
                let rejoin = (tail.exit == crate::native::Exit::Merge).then(|| native.tail_block());
                for (copy, &block) in tail.copies.iter_mut().zip(&blocks[&i]) {
                    native.enter_copy(block, &saved);
                    for j in i..tail.end {
                        self.replay_event(native, project, copy, j, optimize, &mut forwarded)?;
                    }
                    native.leave_copy(tail.exit, rejoin)?;
                }
                native.restore(saved);
                native.tails += 1;
                merge = rejoin.map(|block| (tail.end, block));
            }
            self.replay_event(native, project, analysis, i, optimize, &mut forwarded)?;
        }
        if let Some((_, block)) = merge {
            native.rejoin(block)?;
        }
        Ok(forwarded)
    }

    fn replay_event(
        &self,
        native: &mut Native<'_>,
        project: &Project,
        analysis: &mut Analysis,
        i: usize,
        optimize: bool,
        forwarded: &mut usize,
    ) -> Result<()> {
        let event = &self.events[i];
        native.event = i;
        if optimize
            && !native.profile.generate
            && let Event::Emit(name, fixed, _) = event
            && name == "math_binary"
        {
            native.pairs = analysis.split(i, fixed);
        } else {
            native.pairs.clear();
        }
        native.inferred = analysis.hints.remove(&i).unwrap_or_default();
        let Event::Emit(name, fixed, args) = event else {
            return event.replay(native);
        };
        if let Some(&access) = analysis.lookups.get(&i)
            && native.collection_read(name, fixed, args.as_deref(), access)?
        {
            return Ok(());
        }
        match (name.as_str(), fixed.as_slice()) {
            ("infer_call", &[dst, base, method, key, fixed]) => {
                let args = args.as_deref().unwrap_or_default();
                if optimize
                    && fixed != 0
                    && !native.profile.generate
                    && let Some(kernel) = project.direct(key, args, &native.inferred)
                {
                    native.specialized_call(dst, base, method, args, kernel)
                } else {
                    native.emit("call", &[dst, base, method], Some(args))
                }
            }
            ("assign", &[dst, src, 0])
                if optimize
                    && dst >> 28 == function::LOCAL
                    && let Some(&Hint { tag, .. }) = native.inferred.get(&src)
                    && (matches!(tag, function::INT | function::FLOAT)
                        || function::lanes(tag).is_some()) =>
            {
                // Only the fast path treats this as a numeric copy. The
                // slow path must use the original unconverted assign.
                *forwarded += 1;
                native.emit("inferred_assign", &[dst, src, tag], None)
            }
            _ => event.replay(native),
        }
    }
}

struct CallSite {
    at: usize,
    callee: u32,
    args: Vec<u32>,
    objects: Vec<(usize, Summary)>,
    fixed: bool,
}

#[derive(Default)]
struct Analysis {
    hints: HashMap<usize, HashMap<u32, Hint>>,
    pairs: HashMap<usize, Vec<(u32, u32)>>,
    lookups: HashMap<usize, Access>,
    calls: Vec<CallSite>,
    field_reads: std::collections::BTreeSet<(u32, u32)>,
    fields: HashMap<(u32, u32), Summary>,
    returns: Summary,
    object_fields: usize,
    method_results: usize,
    named_results: usize,
    inferred: usize,
    // States per incoming edge of a join, keyed by the first event after it.
    arrivals: HashMap<usize, Vec<(usize, transfer::State)>>,
}

#[derive(Clone, Copy)]
pub(crate) struct Access {
    pub array: bool,
    pub shape: u32,
}

impl Analysis {
    fn lookup(&mut self, at: usize, kind: u32, key: Fact, element: u32) {
        let tag = key.tag();
        if kind == 28 && tag == function::INT {
            let nonnegative = key.range.is_some_and(|r| r.0 >= 0);
            self.lookups.insert(
                at,
                Access {
                    array: true,
                    shape: element | (u32::from(nonnegative) << 8),
                },
            );
        } else if kind == 27 && matches!(tag, 1 | 2 | 4 | 21) {
            self.lookups.insert(
                at,
                Access {
                    array: false,
                    shape: element | (tag << 8),
                },
            );
        }
    }
}

#[cfg(test)]
mod tests;

impl Event {
    fn replay(&self, native: &mut Native<'_>) -> Result<()> {
        match self {
            Event::Declare(slot, info, ..) => {
                native.declarations.insert(*slot, *info);
            }
            Event::Control(name, dst) => native.control(name, *dst)?,
            Event::Switch(src, cases, arms, fallback) => {
                native.integer_match(*src, cases, *arms, *fallback)?
            }
            Event::Math(dst, method, name, index, args) => {
                native.math(*dst, *method, name, *index, args)?
            }
            Event::Direct(dst, name, base, method, script, args) => {
                native.direct(*dst, name, *base, *method, *script, args)?
            }
            Event::Engine(dst, name, base, bound, args, slots) => {
                native.engine(*dst, name, *base, *bound, args, *slots)?
            }
            Event::Emit(name, fixed, args) if name == "infer_call" && fixed.len() == 5 => {
                native.emit("call", &fixed[..3], args.as_deref())?
            }
            Event::Emit(name, fixed, args) => native.emit(name, fixed, args.as_deref())?,
        }
        Ok(())
    }
}
