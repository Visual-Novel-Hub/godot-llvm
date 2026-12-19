//! Resolve structured generator events to basic-block edges. Only block
//! entries retain environments. A straight-line function needs one map.
use super::{Analysis, Event, Program, Project, Types, transfer::State};
use std::collections::HashMap;

#[derive(Clone, Copy)]
enum Filter {
    Always,
    Truth(bool),
    Case(u32, Types),
}

impl Filter {
    fn apply(self, state: &mut State) -> bool {
        match self {
            Self::Always => true,
            Self::Truth(yes) => state.branch(yes),
            Self::Case(src, mask) => state.case(src, mask),
        }
    }
}

enum Scope {
    Branch(usize),
    Loop {
        head: usize,
        exits: Vec<usize>,
        first: Option<usize>,
    },
    Match {
        start: usize,
        arms: Vec<usize>,
    },
}

type Edges = Vec<Option<Vec<(usize, Filter)>>>;

impl Program {
    fn edges(&self) -> Option<Edges> {
        use Filter::*;
        let mut edges = vec![None; self.events.len()];
        let mut scopes = vec![];
        for (i, event) in self.events.iter().enumerate() {
            if let Event::Switch(..) = event {
                scopes.push(Scope::Match {
                    start: i,
                    arms: vec![],
                });
            }
            let Event::Control(name, _) = event else {
                continue;
            };
            match name.as_str() {
                "return" => edges[i] = Some(vec![]),
                "if" | "unless" | "and" | "or" => {
                    let yes = matches!(name.as_str(), "if" | "and");
                    edges[i] = Some(vec![(i + 1, Truth(yes))]);
                    scopes.push(Scope::Branch(i));
                }
                "else" | "endif" | "logic_end" => {
                    let Scope::Branch(start) = scopes.pop()? else {
                        return None;
                    };
                    let out = edges[start].get_or_insert_default();
                    let filter = match out.first() {
                        Some((_, Truth(yes))) => Truth(!yes),
                        _ => Always,
                    };
                    out.push((if name == "logic_end" { i } else { i + 1 }, filter));
                    if name == "else" {
                        scopes.push(Scope::Branch(i));
                    }
                }
                "loop" | "for" => scopes.push(Scope::Loop {
                    head: i + 1,
                    exits: vec![],
                    first: (name == "for").then_some(i),
                }),
                "body" | "for_next" => {
                    let Scope::Loop { exits, first, .. } = scopes.last_mut()? else {
                        return None;
                    };
                    if let Some(init) = first.take() {
                        edges[init] = Some(vec![(i + 1, Always)]);
                        exits.push(init);
                    }
                    edges[i] = Some(vec![(
                        i + 1,
                        if name == "body" { Truth(true) } else { Always },
                    )]);
                    exits.push(i);
                }
                "break" | "continue" => {
                    let Scope::Loop { head, exits, .. } = scopes
                        .iter_mut()
                        .rev()
                        .find(|s| matches!(s, Scope::Loop { .. }))?
                    else {
                        return None;
                    };
                    if name == "break" {
                        exits.push(i);
                    } else {
                        edges[i] = Some(vec![(*head, Always)]);
                    }
                }
                "endloop" => {
                    let Scope::Loop { head, exits, .. } = scopes.pop()? else {
                        return None;
                    };
                    edges[i] = Some(vec![(head, Always)]);
                    for branch in exits {
                        let out = edges[branch].get_or_insert_default();
                        let filter = if matches!(out.first(), Some((_, Truth(true)))) {
                            Truth(false)
                        } else {
                            Always
                        };
                        out.push((i + 1, filter));
                    }
                }
                "case" => {
                    let Scope::Match { arms, .. } = scopes.last_mut()? else {
                        return None;
                    };
                    arms.push(i);
                }
                "endmatch" => {
                    let Scope::Match { start, arms } = scopes.pop()? else {
                        return None;
                    };
                    let Event::Switch(src, cases, count, fallback) = &self.events[start] else {
                        return None;
                    };
                    if arms.len() != *count as usize {
                        return None;
                    }
                    let mut masks = vec![Types::default(); arms.len() + 1];
                    let mut rest = Types::ANY;
                    for case in cases {
                        if (0..64).contains(&case.key) {
                            let bit = Types::one(case.key as u32);
                            let mask = masks.get_mut(case.arm as usize)?;
                            *mask = mask.join(bit);
                            rest.0 &= !bit.0;
                        }
                    }
                    *masks.get_mut(*fallback as usize)? = rest;
                    let mut out = vec![];
                    for (n, arm) in arms.into_iter().enumerate() {
                        // Enter after the label. Sequential fallthrough from
                        // the preceding arm goes straight to the common exit.
                        out.push((arm + 1, Case(*src, masks[n])));
                        edges[arm] = Some(vec![(i + 1, Always)]);
                    }
                    if count == fallback {
                        out.push((i + 1, Case(*src, rest)));
                    }
                    edges[start] = Some(out);
                }
                _ => {}
            }
        }
        scopes.is_empty().then_some(edges)
    }

    pub(super) fn analyze(&self, project: &Project, signature: &[u32]) -> Analysis {
        let n = self.events.len();
        if n == 0 {
            return Analysis::default();
        }
        let Some(edges) = self.edges() else {
            return Analysis::default();
        };
        let mut leaders = vec![false; n + 1];
        for &(to, _) in edges.iter().flatten().flatten() {
            leaders[to] = true;
        }
        // A bounded set of entry states per basic block keeps correlated
        // tags through nested branches and loop backedges. The last state
        // absorbs further shapes. Intervals still widen on every backedge.
        const LIMIT: usize = 3;
        // A run of closing events ends in one join. Its inner joins are
        // empty, so each edge into the run keeps its own state. The later
        // copy selection does not depend on LIMIT or on the worklist order.
        let mut joins = HashMap::new();
        let mut i = 0;
        while i < n {
            let first = i;
            while i < n && self.closes(i) {
                i += 1;
            }
            for k in first..i {
                joins.insert(k + 1, i);
            }
            i += usize::from(first == i);
        }
        let mut arrivals = HashMap::<usize, Vec<(usize, State)>>::new();
        let mut entries = vec![Vec::<State>::new(); n];
        entries[0].push(State::new(self, project, signature));
        let mut work = vec![(0, 0)];
        let mut queued = vec![[false; LIMIT]; n];
        let mut budget = n.saturating_mul(48);
        while let Some((start, version)) = work.pop() {
            queued[start][version] = false;
            let mut state = entries[start][version].clone();
            for i in start..n {
                if budget == 0 {
                    return Analysis::default();
                }
                budget -= 1;
                state.step(self, project, i, None);
                if edges[i].is_none() && !leaders[i + 1] && i + 1 < n {
                    continue;
                }
                let next = [(i + 1, Filter::Always)];
                for &(to, filter) in edges[i].as_deref().unwrap_or(&next) {
                    if to == n {
                        continue;
                    }
                    let mut incoming = state.clone();
                    if !filter.apply(&mut incoming) {
                        continue;
                    }
                    incoming.truth = None;
                    // An empty inner join only forwards its own inputs.
                    if let Some(&join) = joins.get(&to)
                        && !(i > 0 && self.closes(i) && self.closes(i - 1))
                    {
                        let list = arrivals.entry(join).or_default();
                        match list.iter_mut().find(|(source, _)| *source == i) {
                            Some((_, known)) => {
                                known.merge(&incoming, false);
                            }
                            None => list.push((i, incoming.clone())),
                        }
                    }
                    let group = &mut entries[to];
                    let index = group
                        .iter()
                        .position(|v| v.same_tags(&incoming))
                        .unwrap_or(group.len().min(LIMIT - 1));
                    let changed = if index == group.len() {
                        group.push(incoming);
                        true
                    } else {
                        group[index].merge(&incoming, to <= i)
                    };
                    if changed && !queued[to][index] {
                        queued[to][index] = true;
                        work.push((to, index));
                    }
                }
                break;
            }
        }
        let mut result = Analysis {
            arrivals,
            ..Analysis::default()
        };
        for (start, mut group) in entries.into_iter().enumerate() {
            let Some(mut joined) = group.pop() else {
                continue;
            };
            if !group.is_empty() {
                group.push(joined.clone());
                for version in &group {
                    joined.merge(version, false);
                }
            }
            for i in start..n {
                if !group.is_empty() {
                    if let Event::Emit(name, fixed, _) = &self.events[i]
                        && name == "math_binary"
                        && let &[_, 6..=9, l, r, 0, left, right] = fixed.as_slice()
                    {
                        let mut pairs = Vec::new();
                        for st in &group {
                            let tag = |slot, t| {
                                if t != 0 {
                                    t
                                } else {
                                    st.read(self, project, slot).tag()
                                }
                            };
                            let pair = (tag(l, left), tag(r, right));
                            if !pairs.contains(&pair) {
                                pairs.push(pair);
                            }
                        }
                        if pairs.len() > 1 && pairs.iter().all(|&(a, b)| a != 0 && b != 0) {
                            result.pairs.insert(i, pairs);
                        }
                    }
                    for state in &mut group {
                        state.step(self, project, i, None);
                    }
                }
                joined.step(self, project, i, Some(&mut result));
                if edges[i].is_some() || leaders[i + 1] {
                    break;
                }
            }
        }
        result
    }
}

impl Program {
    pub(super) fn closes(&self, i: usize) -> bool {
        matches!(&self.events[i], Event::Control(name, _) if name == "endif" || name == "endmatch")
    }
}

impl Analysis {
    pub(super) fn split(&mut self, i: usize, fixed: &[u32]) -> Vec<(u32, u32)> {
        let &[_, op @ 6..=9, l, r, 0, left, right] = fixed else {
            return vec![];
        };
        let valid = |(x, y)| {
            (l != r || x == y)
                && (left == 0 || left == x)
                && (right == 0 || right == y)
                && crate::math::transform_width(x).is_none()
                && crate::native::binary_type(op, x, y).is_some()
        };
        if let Some(mut pairs) = self.pairs.remove(&i)
            && (2..=3).contains(&pairs.len())
            && pairs.iter().copied().all(valid)
        {
            pairs.sort_unstable();
            return pairs;
        }
        let Some(hints) = self.hints.get(&i) else {
            return vec![];
        };
        let mask = |slot, tag| {
            if tag != 0 {
                Types::one(tag)
            } else {
                hints.get(&slot).map_or(Types::ANY, |h| h.possible)
            }
        };
        let (a, b) = (mask(l, left), mask(r, right));
        // Two proven tags leave one pair. The caller then needs no
        // dispatch over other common pairs before the general operator.
        if a.0.count_ones() == 1 && b.0.count_ones() == 1 {
            let pair = (a.tag(), b.tag());
            return if valid(pair) { vec![pair] } else { vec![] };
        }
        if a.0.count_ones() > 3 || b.0.count_ones() > 3 || (a.0 | b.0).count_ones() < 2 {
            return vec![];
        }
        let mut pairs = vec![];
        for x in a.tags() {
            for y in b.tags() {
                if valid((x, y)) {
                    pairs.push((x, y));
                    if pairs.len() > 3 {
                        return vec![];
                    }
                }
            }
        }
        pairs
    }
}
