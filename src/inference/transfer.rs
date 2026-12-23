use super::{
    Analysis, Event, Fact, Program, Project, Summary, Types, id,
    types::{Interval, Origin},
};
use crate::{
    function::{BOOL, CONSTANT, FLOAT, INT, PARAMETER},
    math,
    native::binary_type,
};
use std::collections::HashMap;

#[derive(Clone, Copy, Hash, Eq, PartialEq)]
enum Key {
    Integer(i64),
    Literal(u32),
}

impl Key {
    fn from(slot: u32, v: Fact) -> Option<Self> {
        match (v.tag(), v.range) {
            (INT, Some(Interval(lo, hi))) if lo == hi => Some(Self::Integer(lo)),
            (4 | 21, _) if slot >> 28 == CONSTANT => Some(Self::Literal(slot)),
            _ => None,
        }
    }
}

#[derive(Clone, Default)]
pub(super) struct State {
    slots: HashMap<u32, Fact>,
    members: HashMap<(usize, Key), u32>,
    pub truth: Option<Origin>,
}

impl State {
    pub fn new(p: &Program, project: &Project, signature: &[u32]) -> Self {
        let mut state = Self::default();
        for (i, &a) in p.params.iter().enumerate() {
            let tag = if a.ty < 64 { a.ty } else { 0 };
            state.write(
                id(a),
                if tag != 0 {
                    Fact::exact(tag)
                } else if let Some(&t) = signature.get(i).filter(|&&t| t != 0) {
                    Fact::predicted(t)
                } else {
                    project.argument(p.key, i)
                },
            );
        }
        state
    }

    pub fn merge(&mut self, other: &Self, backedge: bool) -> bool {
        let before = self.members.len();
        self.members.retain(|k, t| other.members.get(k) == Some(t));
        let mut changed = before != self.members.len();
        self.slots.retain(|slot, value| {
            let mut joined = value.join(other.slots.get(slot).copied().unwrap_or_default());
            if backedge && joined.range != value.range {
                joined.range = None;
            }
            changed |= *value != joined;
            *value = joined;
            joined != Fact::default()
        });
        changed
    }

    fn refine(&mut self, slot: u32, mask: Types) -> bool {
        let value = self.slots.entry(slot).or_default();
        value.possible.0 &= mask.0;
        value.possible.0 != 0
    }

    pub fn branch(&mut self, yes: bool) -> bool {
        if let Some(Origin::Compare(src, op, bound)) = self.truth {
            let v = self.slots.entry(src).or_default();
            // The interval is only a prediction. A contradiction never
            // suppresses a branch or bypasses an index check.
            v.range = v
                .range
                .unwrap_or(Interval(i64::MIN, i64::MAX))
                .narrow(if yes { op } else { 7 - op }, bound);
        }
        if let Some(Origin::Test(src, mask, positive)) = self.truth {
            self.refine(
                src,
                if yes == positive {
                    mask
                } else if mask == Types(!1) {
                    // A freed Object and nil both compare equal to null.
                    Types::one(0).join(Types::one(24))
                } else {
                    Types(!mask.0)
                },
            )
        } else {
            true
        }
    }

    pub fn case(&mut self, slot: u32, mask: Types) -> bool {
        if let Some(Origin::TypeOf(src)) = self.slots.get(&slot).and_then(|v| v.origin) {
            self.refine(src, mask)
        } else {
            true
        }
    }

    // A predicate refers to the tested value, not to the storage slot
    // Godot may recycle for a later temporary or local.
    fn write(&mut self, dst: u32, mut fact: Fact) {
        let invalid = |origin| matches!(origin,Some(Origin::TypeOf(x)|Origin::Test(x,..)|Origin::Compare(x,..)) if x==dst);
        for value in self.slots.values_mut() {
            if invalid(value.origin) {
                value.origin = None
            }
        }
        if invalid(fact.origin) {
            fact.origin = None
        }
        if fact == Fact::default() {
            self.slots.remove(&dst);
        } else {
            self.slots.insert(dst, fact);
        }
    }

    fn member(&self, base: Fact, key: Option<Key>) -> u32 {
        base.alias
            .zip(key)
            .and_then(|id| self.members.get(&id).copied())
            .unwrap_or(base.element)
    }

    // Only fresh literals have distinct identities. Unknown receivers,
    // callbacks and property setters may alias any escaped reference.
    fn mutate(&mut self, base: Fact, key: Option<Key>) {
        let Some(site) = base.alias else {
            self.effects();
            return;
        };
        self.members
            .retain(|&(owner, k), _| owner != site || key.is_some_and(|changed| k != changed));
        for v in self.slots.values_mut() {
            if v.alias.is_none() || v.alias == Some(site) {
                v.element = 0;
                v.element_script = 0;
            }
        }
    }

    fn literal(&mut self, site: usize, members: Vec<(Key, u32)>) {
        // A loop may allocate at the same site while an earlier iteration's
        // value is still alive. Do not equate the old and new instances.
        for value in self.slots.values_mut() {
            if value.alias == Some(site) {
                value.alias = None;
            }
        }
        self.members.retain(|&(owner, _), _| owner != site);
        for (key, tag) in members {
            if self.members.len() >= 64 {
                break;
            }
            self.members.insert((site, key), tag);
        }
    }

    fn effects(&mut self) {
        self.members.clear();
        // Aliases can mutate any shared array or dictionary. Calls can
        // replace fields, but cannot rebind the caller's scalar locals.
        self.slots.retain(|&slot, v| {
            v.element = 0;
            v.element_script = 0;
            if matches!(v.origin,
                Some(Origin::TypeOf(x) | Origin::Test(x, ..) | Origin::Compare(x, ..))
                if x >> 28 == 2)
            {
                v.origin = None;
            }
            slot >> 28 != 2 && *v != Fact::default()
        });
    }

    pub fn same_tags(&self, other: &Self) -> bool {
        let covers = |a: &Self, b: &Self| {
            a.slots
                .iter()
                .all(|(slot, v)| v.tag() == b.slots.get(slot).copied().unwrap_or_default().tag())
        };
        covers(self, other) && covers(other, self)
    }

    pub fn read(&self, p: &Program, project: &Project, slot: u32) -> Fact {
        if slot == 0 && p.owner != 0 {
            return Fact::object(p.owner);
        }
        if slot >> 28 == 7 {
            return Fact::exact(0);
        }
        if slot >> 28 == CONSTANT
            && let Some(&(tag, bits)) = p.constants.get(&slot)
        {
            return Fact {
                range: (tag == INT).then_some(Interval(bits as i64, bits as i64)),
                ..Fact::exact(tag)
            };
        }
        self.slots.get(&slot).copied().unwrap_or_else(|| {
            if slot >> 28 == 2 {
                project.field(p.owner, slot)
            } else {
                Fact::default()
            }
        })
    }

    pub fn step(
        &mut self,
        p: &Program,
        project: &Project,
        i: usize,
        mut out: Option<&mut Analysis>,
    ) {
        let read = |slot| self.read(p, project, slot);
        // A field can supply a receiver or a container even when no
        // arithmetic hint is requested for that operand.
        if let Some(a) = out.as_deref_mut() {
            let record = |slot: u32| {
                if slot >> 28 == 2 {
                    a.field_reads.insert((p.owner, slot));
                }
            };
            match &p.events[i] {
                Event::Emit(_, fixed, args) => fixed
                    .iter()
                    .chain(args.iter().flatten())
                    .copied()
                    .for_each(record),
                Event::Math(_, _, _, _, args) => args.iter().copied().map(id).for_each(record),
                Event::Engine(_, _, base, _, args, _) => {
                    let args = args.iter().copied().map(id);
                    std::iter::once(*base).chain(args).for_each(record);
                }
                _ => {}
            }
        }
        let mut hint = |slot: u32, explicit: u32| {
            let fact = read(slot);
            let tag = fact.tag();
            if (tag != 0 || matches!(fact.possible.0.count_ones(), 2..=3))
                && let Some(a) = out.as_deref_mut()
            {
                a.hints.entry(i).or_default().insert(
                    slot,
                    super::Hint {
                        tag,
                        exact: tag != 0 && fact.possible.tag() == tag,
                        possible: fact.possible,
                        nonnegative: fact.range.is_some_and(|r| r.0 >= 0),
                    },
                );
                a.inferred += usize::from(explicit == 0);
            }
            if explicit != 0 { explicit } else { tag }
        };
        let mut effect = false;
        let (dst, fact) = match &p.events[i] {
            Event::Declare(dst, info, element, element_script) => {
                if *dst == u32::MAX || *dst >> 28 == 2 {
                    return;
                }
                let v = if info.kind == 1 && info.builtin != 0 {
                    Fact::exact(info.builtin)
                } else if *dst >> 28 == PARAMETER {
                    read(*dst)
                } else {
                    Fact::default()
                };
                (*dst, v.declared(0, info.script, *element, *element_script))
            }
            Event::Math(dst, method, name, _, args) => {
                let tags = args.iter().map(|&a| hint(id(a), a.ty)).collect::<Vec<_>>();
                let ty = math::result(*method, name, &tags).unwrap_or(dst.ty);
                effect = ty == 0;
                (id(*dst), Fact::predicted(ty))
            }
            Event::Direct(dst, ..) => {
                effect = true;
                (id(*dst), Fact::predicted(dst.ty))
            }
            Event::Engine(dst, ..) => {
                effect = true;
                let fact = if dst.ty == 0 {
                    Fact::default()
                } else {
                    Fact::predicted(dst.ty)
                };
                (id(*dst), fact)
            }
            Event::Control(name, dst) if name == "logic_end" => (*dst, Fact::exact(BOOL)),
            Event::Control(..) | Event::Switch(..) => return,
            Event::Emit(name, fixed, args) => match (name.as_str(), fixed.as_slice()) {
                ("line" | "layout" | "frozen" | "missing" | "shared", _) => return,
                ("truth", &[src]) => {
                    self.truth = read(src).origin;
                    return;
                }
                ("result", &[src, _]) => {
                    let value = read(src);
                    if let Some(a) = out {
                        a.returns = a.returns.join(Summary::from(value));
                    }
                    return;
                }
                ("assign" | "typed_assign", &[dst, src, tag]) => {
                    hint(src, tag);
                    (
                        dst,
                        if tag == 0 || (tag == INT && read(src).possible.tag() == INT) {
                            read(src)
                        } else {
                            Fact::exact(tag)
                        },
                    )
                }
                ("reset" | "construct" | "numeric_cast" | "vector_init", &[dst, tag, ..]) => {
                    (dst, Fact::exact(tag))
                }
                ("assign_object" | "cast", &[dst, src, 24, script, ..]) => {
                    let owner = p.classes.get(&script).copied().unwrap_or(read(src).script);
                    (dst, Fact::object(owner))
                }
                ("cast", &[dst, _, tag, ..]) => (dst, Fact::predicted(tag)),
                ("bound", &[dst, base, _, method, _]) | ("call", &[dst, base, method])
                    if p.constructor == Some(method) && p.classes.contains_key(&base) =>
                {
                    effect = true;
                    (dst, Fact::object(p.classes[&base]))
                }
                ("boolean" | "to_bool", &[dst, ..]) => (dst, Fact::exact(BOOL)),
                ("typeof", &[dst, src]) => (
                    dst,
                    Fact {
                        origin: Some(Origin::TypeOf(src)),
                        ..Fact::exact(INT)
                    },
                ),
                ("test", &[dst, src, tag, ..]) if tag != 24 => (
                    dst,
                    Fact {
                        origin: Some(Origin::Test(src, Types::one(tag), true)),
                        ..Fact::exact(BOOL)
                    },
                ),
                ("math_binary", &[dst, op, l, r, expected, left, right]) => {
                    let x = hint(l, left);
                    let y = hint(r, right);
                    let mut v = if expected != 0 {
                        Fact::exact(expected)
                    } else if op <= 5 || matches!(op, 20..=22 | 24) {
                        Fact::exact(BOOL)
                    } else if let Some(tag) = binary_type(op, x, y) {
                        if read(l).possible.tag() == x && read(r).possible.tag() == y {
                            Fact::exact(tag)
                        } else {
                            Fact::predicted(tag)
                        }
                    } else {
                        Fact::default()
                    };
                    if v.tag() == INT
                        && let (Some(a), Some(b)) = (read(l).range, read(r).range)
                    {
                        v.range = a.arithmetic(op, b);
                    }
                    if (2..=5).contains(&op) && (x, y) == (INT, INT) {
                        if let Some(&(INT, n)) = p.constants.get(&r) {
                            v.origin = Some(Origin::Compare(l, op, n as i64));
                        } else if let Some(&(INT, n)) = p.constants.get(&l) {
                            // Swap < with > and <= with >=.
                            v.origin = Some(Origin::Compare(r, op ^ 6, n as i64));
                        }
                    }
                    if op <= 1 {
                        for (a, b) in [(l, r), (r, l)] {
                            if let Some(Origin::TypeOf(src)) = read(a).origin
                                && let Some(&(INT, tag)) = p.constants.get(&b)
                                && tag < 64
                            {
                                v.origin = Some(Origin::Test(src, Types::one(tag as u32), op == 0));
                            } else if b >> 28 == 7 || matches!(p.constants.get(&b), Some((0, _))) {
                                // A freed object also compares equal to null.
                                // Only the non-null edge excludes nil.
                                v.origin = Some(Origin::Test(a, Types(!1), op == 1));
                            }
                        }
                    }
                    (dst, v)
                }
                ("math_unary", &[dst, op, src, expected, input]) => {
                    let tag = hint(src, input);
                    let mut v = Fact::predicted(if expected != 0 { expected } else { tag });
                    if op == 23 {
                        v = Fact::exact(BOOL);
                        if let Some(Origin::Test(x, mask, yes)) = read(src).origin {
                            v.origin = Some(Origin::Test(x, mask, !yes));
                        }
                    }
                    (dst, v)
                }
                ("range" | "iterate_int" | "iterate", &[counter, dst, tag, _]) => {
                    let list = read(counter + 1);
                    let inferred = if tag != 0 {
                        tag
                    } else if name != "iterate" || list.tag() == INT {
                        INT
                    } else if list.tag() == 27 {
                        // A dictionary iterates keys, indexing reads values.
                        0
                    } else {
                        list.element
                    };
                    let mut v = Fact::predicted(inferred);
                    if list.tag() == 28 && inferred == 24 {
                        v.script = list.element_script;
                    }
                    if inferred == INT {
                        v.range = match name.as_str() {
                            "range" => Interval::induction(
                                list.range,
                                read(counter + 2).range,
                                read(counter + 3).range,
                            ),
                            "iterate_int" => Some(Interval(0, i64::MAX)),
                            _ => None,
                        };
                    }
                    (dst, v)
                }
                ("container", &[dst, dict, key, value, ..]) => {
                    let items = args.as_deref().unwrap_or_default();
                    let declared = if dict == 0 { key } else { value };
                    let mut elements = Types::default();
                    let mut scripts = None;
                    for &slot in items.iter().skip(dict as usize).step_by(1 + dict as usize) {
                        let value = read(slot);
                        scripts = Some(match scripts {
                            Some(s) if s != value.script => 0,
                            _ => value.script,
                        });
                        let t = value.tag();
                        elements = elements.join(if t == 0 { Types::ANY } else { Types::one(t) });
                    }
                    let element = if declared != 0 {
                        declared
                    } else {
                        elements.tag()
                    };
                    let mut members = vec![];
                    if items.len() <= 32 * (1 + dict as usize) {
                        for (index, pair) in items.chunks_exact(1 + dict as usize).enumerate() {
                            let key = if dict == 0 {
                                Key::Integer(index as i64)
                            } else if let Some(k) = Key::from(pair[0], read(pair[0])) {
                                k
                            } else {
                                members.clear();
                                break;
                            };
                            members.push((key, read(pair[dict as usize]).tag()));
                        }
                    }
                    self.literal(i, members);
                    (
                        dst,
                        Fact {
                            element,
                            element_script: fixed
                                .get(4 + dict as usize)
                                .and_then(|k| p.classes.get(k))
                                .copied()
                                .or(scripts)
                                .unwrap_or(0),
                            alias: Some(i),
                            ..Fact::exact(if dict == 0 { 28 } else { 27 })
                        },
                    )
                }
                ("get_named", &[dst, base, name]) => {
                    // The runtime still performs the original property lookup:
                    // a getter may call arbitrary code or return another type.
                    effect = true;
                    let owner = read(base).script;
                    let Some(member) = project.member(owner, name) else {
                        self.effects();
                        self.write(dst, Fact::default());
                        return;
                    };
                    let value = if member.getter != 0 {
                        if let Some(key) = project.method(owner, member.getter - 1) {
                            if let Some(a) = out.as_deref_mut() {
                                a.calls.push(super::CallSite {
                                    at: i,
                                    callee: key,
                                    args: vec![],
                                    objects: vec![],
                                    fixed: false,
                                });
                            }
                            project.result(key, &[])
                        } else {
                            Fact::default()
                        }
                    } else {
                        if let Some(a) = out.as_deref_mut() {
                            a.field_reads.insert((owner, member.slot));
                        }
                        project.field(owner, member.slot)
                    };
                    let d = member.declared;
                    let value = value.declared(d.tag(), d.script, d.element, d.element_script);
                    if let Some(a) = out.as_deref_mut() {
                        a.object_fields += usize::from(value.tag() != 0);
                    }
                    (dst, value)
                }
                ("get" | "array_index" | "dict_get" | "packed_get", &[dst, base, ..]) => {
                    let container = read(base);
                    let index = match (name.as_str(), fixed.as_slice()) {
                        ("array_index", &[_, _, _, key]) => Some(key),
                        ("get" | "packed_get" | "dict_get", &[_, _, key, ..]) => Some(key),
                        _ => None,
                    };
                    let member = index.and_then(|k| Key::from(k, read(k)));
                    if let Some(index) = index {
                        hint(index, INT);
                    }
                    let element = match (name.as_str(), fixed.as_slice()) {
                        ("dict_get", &[_, _, _, shape]) if shape & 255 != 0 => shape & 255,
                        ("packed_get", &[_, _, _, _, t]) if t != 0 => t,
                        _ => match container.tag() {
                            29..=31 => INT,
                            32 | 33 => FLOAT,
                            35 => 5,
                            36 => 9,
                            37 => 20,
                            38 => 12,
                            _ => self.member(container, member),
                        },
                    };
                    if let Some(index) = index
                        && let Some(a) = out.as_deref_mut()
                    {
                        let kind = match name.as_str() {
                            "dict_get" => 27,
                            "array_index" => 28,
                            _ => container.tag(),
                        };
                        a.lookup(i, kind, read(index), element);
                    }
                    if name == "get" && !matches!(container.tag(), 27..=38) {
                        effect = true;
                    }
                    let mut v = Fact::predicted(element);
                    if element == 24 {
                        v.script = container.element_script;
                    }
                    (dst, v)
                }
                ("check_container", &[dst, _, assign, kind, key, value, ..]) => {
                    if assign == 0 {
                        (dst, Fact::exact(BOOL))
                    } else {
                        (
                            dst,
                            Fact {
                                element: if kind == 27 { value } else { key },
                                element_script: fixed
                                    .get(if kind == 27 { 7 } else { 6 })
                                    .and_then(|k| p.classes.get(k))
                                    .copied()
                                    .unwrap_or(read(fixed[1]).element_script),
                                ..Fact::exact(kind)
                            },
                        )
                    }
                }
                ("component", &[dst, ..]) => (dst, Fact::exact(FLOAT)),
                ("field_get", &[dst, _, _, _, tag]) => (dst, Fact::predicted(tag)),
                ("dict_method", &[dst, base, op, _, shape]) => {
                    let tag = match op {
                        1 | 4 => BOOL,
                        3 => INT,
                        _ if shape & 255 != 0 => shape & 255,
                        _ => self.member(
                            read(base),
                            args.iter()
                                .flatten()
                                .next()
                                .and_then(|&k| Key::from(k, read(k))),
                        ),
                    };
                    if op == 2
                        && let Some(&key) = args.iter().flatten().next()
                        && let Some(a) = out.as_deref_mut()
                    {
                        a.lookup(i, 27, read(key), tag);
                    }
                    let mut v = Fact::predicted(tag);
                    if tag == 24 {
                        v.script = read(base).element_script;
                    }
                    (dst, v)
                }
                ("infer_call" | "call", &[dst, base, name, ..]) => {
                    let receiver = read(base);
                    let (key, fixed) = match fixed.as_slice() {
                        &[_, _, _, key, fixed] => (key, fixed),
                        _ => (project.method(receiver.script, name).unwrap_or(0), 0),
                    };
                    let tags = args
                        .iter()
                        .flatten()
                        .map(|&slot| hint(slot, 0))
                        .collect::<Vec<_>>();
                    let result =
                        if key == 0 && receiver.script == 0 && matches!(receiver.tag(), 0 | 24) {
                            let v = project.named_result(name, tags.len());
                            if let Some(a) = out.as_deref_mut() {
                                a.named_results += usize::from(v.tag() != 0);
                            }
                            v
                        } else {
                            project.result(key, &tags)
                        };
                    effect = fixed == 0
                        || !project.pure(key, &tags)
                        || !args.iter().flatten().all(|&s| read(s).possible.tag() != 0);
                    if let Some(a) = out.as_deref_mut()
                        && key != 0
                    {
                        let objects = args
                            .iter()
                            .flatten()
                            .enumerate()
                            .filter_map(|(index, &slot)| {
                                let v = read(slot);
                                (v.script != 0 || v.element_script != 0 || v.element != 0)
                                    .then(|| (index, Summary::from(v)))
                            })
                            .collect();
                        a.method_results += usize::from(fixed == 0 && result.tag() != 0);
                        a.calls.push(super::CallSite {
                            objects,
                            at: i,
                            callee: key,
                            args: tags,
                            fixed: fixed != 0,
                        })
                    }
                    (dst, result)
                }
                ("set_named", &[base, src, name]) => {
                    let owner = read(base).script;
                    if let Some(a) = out
                        && let Some(m) = project.member(owner, name)
                        && !m.setter
                    {
                        a.observe_field(owner, m.slot, read(src));
                    }
                    self.effects();
                    return;
                }
                (
                    "set" | "set_member" | "set_static" | "dict_set" | "field_set" | "packed_set",
                    _,
                ) => {
                    if let ("set", &[base, key, _]) | ("dict_set", &[_, base, key, _]) =
                        (name.as_str(), fixed.as_slice())
                    {
                        let container = read(base);
                        let mut k = Key::from(key, read(key));
                        if container.tag() == 28 && matches!(k,Some(Key::Integer(n)) if n<0) {
                            k = None;
                        }
                        self.mutate(container, k);
                        return;
                    }
                    if name == "packed_set"
                        && let Some(&index) = fixed.get(2)
                    {
                        hint(index, INT);
                    }
                    self.effects();
                    return;
                }
                ("await" | "recurse", _) => {
                    self.slots.clear();
                    self.members.clear();
                    self.truth = None;
                    return;
                }
                (_, &[dst, ..]) => {
                    effect = true;
                    (dst, Fact::default())
                }
                _ => {
                    self.effects();
                    return;
                }
            },
        };
        if effect {
            self.effects();
        }
        if dst >> 28 == 2
            && let Some(a) = out
        {
            a.observe_field(p.owner, dst, fact);
        }
        self.write(dst, fact);
    }
}

impl Analysis {
    fn observe_field(&mut self, owner: u32, slot: u32, fact: Fact) {
        if fact.tag() != 0 {
            let entry = self.fields.entry((owner, slot)).or_default();
            *entry = entry.join(Summary::from(fact));
        }
    }
}
