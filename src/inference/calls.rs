//! Project-wide discovery. Calls supply candidates, never a closed-world
//! proof: methods can still be entered via signals or a Callable.
use super::{CallSite, Event, Fact, Hint, Member, Program, Summary, Types, id};
use crate::{
    Result,
    function::{self, FLOAT, INT, LOCAL, TEMPORARY},
    native::{Native, binary_type},
    profile,
};
use std::collections::{BTreeMap, BTreeSet, HashMap};

const CONTEXTS: usize = 8;
const VERSIONS: usize = 2;

#[derive(Default)]
pub(crate) struct Project {
    discovery: BTreeMap<u32, Program>,
    pub(super) resolved: bool,
    signatures: HashMap<u32, Vec<Vec<u32>>>,
    results: HashMap<u32, BTreeMap<Vec<u32>, Summary>>,
    fields: HashMap<(u32, u32), Summary>,
    members: HashMap<(u32, u32), Member>,
    methods: HashMap<(u32, u32), u32>,
    parents: HashMap<u32, u32>,
    named_results: HashMap<(u32, usize), Option<Fact>>,
    objects: HashMap<(u32, usize), Summary>,
    pure: HashMap<u32, BTreeSet<Vec<u32>>>,
    kernels: HashMap<u32, Vec<Kernel>>,
    pub(super) report: bool,
}

fn numeric(t: u32) -> bool {
    matches!(t, INT | FLOAT) || function::lanes(t).is_some()
}

impl Project {
    pub fn collect(&mut self, mut program: Program) {
        if self.resolved || program.key == 0 {
            return;
        }
        if program.method != 0 {
            let name = program.method - 1;
            self.methods.insert((program.owner, name), program.key);
            // Without a receiver class, a unique declared return type can
            // guide a guard. It cannot identify a callee or imply purity.
            self.named_results
                .entry((name, program.params.len()))
                .and_modify(|candidate| *candidate = None)
                .or_insert_with(|| Some(program.declared_result()));
        }
        if program.parent != 0 {
            self.parents.insert(program.owner, program.parent);
        }
        for (name, member) in program.members.drain(..) {
            self.members.insert((program.owner, name), member);
            if member.declared.tag() != 0 {
                self.fields
                    .insert((program.owner, member.slot), Summary::from(member.declared));
            }
        }
        if !program.events.is_empty() {
            // Frozen dictionary tables can dwarf the function. Their bytes
            // are needed only during lowering, never in the call graph.
            for event in &mut program.events {
                if let Event::Emit(name, _, args) = event
                    && name == "frozen"
                {
                    *args = None;
                }
            }
            self.discovery.insert(program.key, program);
        }
    }

    pub(super) fn named_result(&self, name: u32, arity: usize) -> Fact {
        self.named_results
            .get(&(name, arity))
            .copied()
            .flatten()
            .unwrap_or_default()
    }

    pub(super) fn method(&self, mut owner: u32, name: u32) -> Option<u32> {
        for _ in 0..=self.parents.len() {
            if owner == 0 {
                break;
            }
            if let Some(key) = self.methods.get(&(owner, name)) {
                return Some(*key);
            }
            owner = *self.parents.get(&owner)?;
        }
        None
    }

    pub(super) fn member(&self, owner: u32, name: u32) -> Option<Member> {
        self.members.get(&(owner, name)).copied()
    }

    pub(super) fn argument(&self, key: u32, index: usize) -> Fact {
        self.objects
            .get(&(key, index))
            .copied()
            .unwrap_or_default()
            .prediction()
    }

    pub(super) fn field(&self, owner: u32, slot: u32) -> Fact {
        self.fields
            .get(&(owner, slot))
            .copied()
            .unwrap_or_default()
            .prediction()
    }

    pub(super) fn result(&self, key: u32, args: &[u32]) -> Fact {
        let Some(results) = self.results.get(&key) else {
            return Fact::default();
        };
        results
            .get(args)
            .or_else(|| {
                if args.len() > 8 || args.iter().all(|&t| t == 0 || numeric(t)) {
                    return None;
                }
                let partial = args
                    .iter()
                    .map(|&t| if numeric(t) { t } else { 0 })
                    .collect::<Vec<_>>();
                results.get(&partial)
            })
            .or_else(|| results.get(&[][..]))
            .copied()
            .unwrap_or_default()
            .prediction()
    }

    fn suggest(&mut self, key: u32, signature: Vec<u32>) -> bool {
        if signature.is_empty() || signature.len() > 8 || !signature.iter().any(|&t| numeric(t)) {
            return false;
        }
        let list = self.signatures.entry(key).or_default();
        if list.len() >= CONTEXTS || list.contains(&signature) {
            return false;
        }
        list.push(signature);
        true
    }

    pub(super) fn preferred(&self, key: u32) -> &[u32] {
        self.signatures
            .get(&key)
            .and_then(|list| list.first())
            .map_or(&[], Vec::as_slice)
    }

    pub(super) fn alternative(&self, key: u32) -> Option<&[u32]> {
        self.signatures.get(&key)?.get(1).map(Vec::as_slice)
    }

    pub(super) fn pure(&self, key: u32, args: &[u32]) -> bool {
        self.pure.get(&key).is_some_and(|s| s.contains(args))
    }

    pub fn resolve(&mut self, profile: &profile::Profile) {
        self.resolved = true;
        self.report = std::env::var("GODOT_LLVM_REPORT_TYPES").as_deref() == Ok("1");
        let programs = std::mem::take(&mut self.discovery);
        type Context = (u32, Vec<u32>);
        let mut work = BTreeSet::new();
        let mut callers = HashMap::<u32, BTreeSet<Context>>::new();
        let mut readers = HashMap::<(u32, u32), BTreeSet<Context>>::new();
        let mut revisions = HashMap::<Context, usize>::new();
        let mut sites = HashMap::<Context, BTreeSet<(u32, usize, bool)>>::new();
        let mut profiles = HashMap::new();
        for (&key, p) in &programs {
            work.insert((key, vec![]));
            if p.params.iter().any(|a| a.ty == 0) {
                let feedback = p.feedback(profile);
                for (sig, _) in &feedback {
                    if self.suggest(key, sig.clone()) {
                        work.insert((key, sig.clone()));
                    }
                }
                profiles.insert(key, feedback);
            }
        }
        // Dependency edges include generic summaries: a precise context can
        // arrive later, after an earlier caller used the generic prediction.
        while let Some(context) = work.pop_first() {
            let (key, signature) = &context;
            let p = &programs[key];
            let a = p.analyze(self, signature);
            for CallSite {
                at,
                callee,
                mut args,
                objects,
                fixed,
            } in a.calls
            {
                let Some(target) = programs.get(&callee) else {
                    continue;
                };
                callers.entry(callee).or_default().insert(context.clone());
                for (index, value) in objects {
                    if index >= target.params.len() {
                        continue;
                    }
                    let prior = self.objects.entry((callee, index)).or_default();
                    let joined = prior.join(value);
                    if *prior != joined {
                        *prior = joined;
                        work.insert((callee, vec![]));
                        if let Some(signatures) = self.signatures.get(&callee) {
                            work.extend(signatures.iter().map(|s| (callee, s.clone())));
                        }
                    }
                }
                if target.params.len() != args.len() || !target.params.iter().any(|a| a.ty == 0) {
                    continue;
                }
                for t in &mut args {
                    if !numeric(*t) {
                        *t = 0;
                    }
                }
                if self.suggest(callee, args.clone()) {
                    work.insert((callee, args.clone()));
                }
                if self
                    .signatures
                    .get(&callee)
                    .is_some_and(|list| list.contains(&args))
                {
                    sites
                        .entry((callee, args))
                        .or_default()
                        .insert((*key, at, fixed));
                }
            }
            for field in a.field_reads {
                readers.entry(field).or_default().insert(context.clone());
            }
            for (id, types) in a.fields {
                let fact = self.fields.entry(id).or_default();
                let new = fact.join(types);
                if new != *fact {
                    *fact = new;
                    work.extend(readers.get(&id).into_iter().flatten().cloned());
                }
            }
            // Widen unstable predictions per context, without limiting the
            // length of an acyclic chain of wrappers.
            let count = revisions.entry(context.clone()).or_default();
            let result = if *count >= CONTEXTS {
                Summary {
                    types: Types::ANY,
                    ..Summary::default()
                }
            } else {
                let d = p.declared_result();
                if d.tag() == 0 {
                    a.returns
                } else {
                    Summary::from(a.returns.prediction().declared(
                        d.tag(),
                        d.script,
                        d.element,
                        d.element_script,
                    ))
                }
            };
            if self
                .results
                .entry(*key)
                .or_default()
                .insert(signature.clone(), result)
                != Some(result)
            {
                *count += 1;
                work.extend(callers.get(key).into_iter().flatten().cloned());
            }
        }
        for (key, p) in programs {
            let Some(sigs) = self.signatures.get_mut(&key) else {
                continue;
            };
            let feedback = &profiles[&key];
            let total = feedback.iter().map(|(_, n)| *n).sum::<u64>();
            let mut candidates = Vec::new();
            let mut hints = Vec::new();
            for sig in sigs.drain(..) {
                let observed = sites.get(&(key, sig.clone()));
                let calls = observed.map_or(0, BTreeSet::len) as u64;
                let hits = feedback
                    .iter()
                    .find(|(s, _)| s == &sig)
                    .map_or(0, |(_, n)| *n);
                let benefit = 1024 * hits / (total + 16) + 8 * calls.min(16);
                let Some(k) = p.kernel(&sig) else {
                    // Branches and callbacks keep the full frame. Known
                    // arguments can still guide individual guarded operations.
                    hints.push((std::cmp::Reverse(benefit), sig));
                    continue;
                };
                if p.inline_dynamic && k.args.len() == sig.len() {
                    self.pure.entry(key).or_default().insert(sig.clone());
                }
                // Discount tiny samples and reserve a bonus for call sites
                // that can bypass the frame. Charge for guards and body size.
                let direct = p.inline_dynamic
                    && k.args.len() == sig.len()
                    && matches!(k.result, INT | FLOAT)
                    && sig.iter().all(|&t| matches!(t, INT | FLOAT));
                let fixed = observed
                    .into_iter()
                    .flatten()
                    .filter(|(_, _, fixed)| *fixed)
                    .count() as u64;
                let benefit = benefit + if direct { 24 * fixed.min(16) } else { 0 };
                let cost = 1 + k.args.len() + k.steps.len();
                candidates.push((std::cmp::Reverse(benefit * 64 / cost as u64), sig, k));
            }
            if candidates.is_empty() {
                hints.sort_unstable();
                sigs.extend(hints.into_iter().take(VERSIONS).map(|(_, sig)| sig));
            }
            candidates.sort_by(|a, b| (&a.0, &a.1).cmp(&(&b.0, &b.1)));
            for (_, sig, k) in candidates.into_iter().take(VERSIONS) {
                sigs.push(sig);
                if p.inline_dynamic {
                    self.kernels.entry(key).or_default().push(k);
                }
            }
        }
    }

    pub(super) fn direct(
        &self,
        key: u32,
        args: &[u32],
        hints: &HashMap<u32, Hint>,
    ) -> Option<&Kernel> {
        self.kernels.get(&key)?.iter().find(|k| {
            matches!(k.result, INT | FLOAT)
                && k.arity == args.len()
                && k.args.len() == args.len()
                && k.args.iter().zip(args).all(|(tag, slot)| {
                    matches!(*tag, INT | FLOAT) && hints.get(slot).is_some_and(|h| h.tag == *tag)
                })
        })
    }
}

// A kernel is a closed sequence of pure operations on unboxed inputs.
// Indices name SSA values, so reusing a GDScript slot never overwrites an
// earlier input. No side effects or throwing arithmetic can precede fallback.
pub(crate) struct Kernel {
    pub name: String,
    pub arity: usize,
    pub params: Vec<usize>,
    pub args: Vec<u32>,
    pub steps: Vec<Step>,
    pub output: usize,
    pub result: u32,
}

pub(crate) enum Step {
    Constant(u32, u64),
    Binary(u32, u32, usize, usize),
}

impl Program {
    fn feedback(&self, profile: &profile::Profile) -> Vec<(Vec<u32>, u64)> {
        if self.params.len() > 8 {
            return vec![];
        }
        let template = self
            .params
            .iter()
            .map(|a| if numeric(a.ty) { a.ty } else { 0 })
            .collect::<Vec<_>>();
        let mut histogram = BTreeMap::<Vec<u32>, u64>::new();
        let mut ordinal = 0;
        for event in &self.events {
            if let Event::Emit(name, fixed, _) = event
                && name == "math_binary"
                && let &[_, _, l, r, _, left, right] = fixed.as_slice()
                && (left == 0 || right == 0)
            {
                let site = profile::site(&self.symbol, ordinal, false);
                ordinal += 1;
                for ((x, y), hits) in profile.histogram(site) {
                    let mut sig = template.clone();
                    let mut found = false;
                    for (slot, tag) in [(l, x), (r, y)] {
                        if let Some(i) = self.params.iter().position(|&a| id(a) == slot) {
                            if !numeric(tag) || (sig[i] != 0 && sig[i] != tag) {
                                found = false;
                                break;
                            }
                            found = true;
                            sig[i] = tag;
                        }
                    }
                    if found {
                        *histogram.entry(sig).or_default() += u64::from(hits);
                    }
                }
            }
        }
        // Fill missing inputs only when all their observations agree. For
        // example, a*b+c has separate sites for (a,b) and (temporary,c).
        // Never manufacture combinations of two polymorphic sites.
        let mut observed = vec![Types::default(); self.params.len()];
        for sig in histogram.keys() {
            for (known, &tag) in observed.iter_mut().zip(sig) {
                if tag != 0 {
                    *known = known.join(Types::one(tag));
                }
            }
        }
        let mut merged = BTreeMap::<Vec<u32>, u64>::new();
        for (mut sig, hits) in histogram {
            for (tag, known) in sig.iter_mut().zip(&observed) {
                if *tag == 0 {
                    *tag = known.tag();
                }
            }
            *merged.entry(sig).or_default() += hits;
        }
        let mut candidates = merged.into_iter().collect::<Vec<_>>();
        candidates.sort_by_key(|(_, hits)| std::cmp::Reverse(*hits));
        candidates.truncate(CONTEXTS / 2);
        candidates
    }

    pub(super) fn specialize(&self, native: &mut Native<'_>, project: &Project) -> Result<()> {
        let kernels = if self.params.is_empty() {
            self.kernel(&[]).into_iter().collect::<Vec<_>>()
        } else {
            project
                .signatures
                .get(&self.key)
                .into_iter()
                .flatten()
                .filter_map(|sig| self.kernel(sig))
                .collect()
        };
        native.specialize(&self.params, &kernels)
    }

    fn kernel(&self, signature: &[u32]) -> Option<Kernel> {
        if self.events.len() > 128
            || signature.len() != self.params.len()
            || (!self.params.is_empty() && !self.params.iter().any(|a| a.ty == 0))
        {
            return None;
        }
        let mut values = HashMap::new();
        for (i, (&a, &tag)) in self.params.iter().zip(signature).enumerate() {
            if tag == 0 {
                continue;
            }
            if !numeric(tag) || (a.ty != 0 && a.ty != tag) {
                return None;
            }
            values.insert(id(a), (i, tag));
        }
        let mut steps = vec![];
        let mut result = None;
        let mut arithmetic = false;
        for event in &self.events {
            match event {
                Event::Declare(slot, ..) => {
                    if matches!(slot >> 28, LOCAL | TEMPORARY) {
                        values.remove(slot);
                    }
                }
                Event::Control(name, _) if name == "return" => {}
                Event::Emit(name, fixed, _) => match (name.as_str(), fixed.as_slice()) {
                    ("line" | "layout", _) => {}
                    ("reset", &[dst, _]) if matches!(dst >> 28, LOCAL | TEMPORARY) => {
                        values.remove(&dst);
                    }
                    ("result", &[src, 0]) if result.is_none() => {
                        result = Some(*values.get(&src)?);
                    }
                    ("assign" | "typed_assign", &[dst, src, tag]) if dst >> 28 == LOCAL => {
                        let v = operand(self, &mut values, &mut steps, src)?;
                        if tag != 0 && tag != v.1 {
                            return None;
                        }
                        values.insert(dst, v);
                    }
                    ("math_binary", &[dst, op @ 6..=8, l, r, expected, left, right])
                        if matches!(dst >> 28, LOCAL | TEMPORARY) =>
                    {
                        let (a, x) = operand(self, &mut values, &mut steps, l)?;
                        let (b, y) = operand(self, &mut values, &mut steps, r)?;
                        let tag = binary_type(op, x, y)?;
                        if (expected != 0 && expected != tag)
                            || (left != 0 && left != x)
                            || (right != 0 && right != y)
                        {
                            return None;
                        }
                        values.insert(dst, (signature.len() + steps.len(), tag));
                        steps.push(Step::Binary(tag, op, a, b));
                        arithmetic = true;
                    }
                    _ => return None,
                },
                _ => return None,
            }
            if steps.len() > 24 {
                return None;
            }
        }
        let (output, result) = result?;
        let suffix = signature
            .iter()
            .map(|t| format!("_{t}"))
            .collect::<String>();
        // Preserve the public arity while excluding unused dynamic or
        // managed parameters from the internal numeric ABI. operand() above
        // rejects any use of an omitted input.
        let params = (0..signature.len())
            .filter(|&i| signature[i] != 0)
            .collect::<Vec<_>>();
        let remap = |i: usize| {
            if i < signature.len() {
                params.iter().position(|&p| p == i).unwrap()
            } else {
                params.len() + (i - signature.len())
            }
        };
        for step in &mut steps {
            if let Step::Binary(_, _, x, y) = step {
                *x = remap(*x);
                *y = remap(*y);
            }
        }
        let output = remap(output);
        arithmetic.then(|| Kernel {
            name: format!("{}_inferred{suffix}", self.symbol),
            arity: signature.len(),
            args: params.iter().map(|&i| signature[i]).collect(),
            params,
            steps,
            output,
            result,
        })
    }
}

fn operand(
    p: &Program,
    values: &mut HashMap<u32, (usize, u32)>,
    steps: &mut Vec<Step>,
    slot: u32,
) -> Option<(usize, u32)> {
    if let Some(&v) = values.get(&slot) {
        return Some(v);
    }
    let &(tag @ (INT | FLOAT), bits) = p.constants.get(&slot)? else {
        return None;
    };
    let v = (p.params.len() + steps.len(), tag);
    steps.push(Step::Constant(tag, bits));
    values.insert(slot, v);
    Some(v)
}
