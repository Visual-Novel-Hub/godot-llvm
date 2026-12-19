//! Duplicate the code after an `endif` or `endmatch` when its incoming
//! edges carry different operand types. Each copy keeps all its guards.
//! It only removes the merge, so LLVM can fold tags that are now constant.
//! The original code stays as the general copy for every other edge.
use super::{Analysis, Event, Program, Project, transfer::State};
use crate::{
    function::{self, FLOAT, INT},
    native::{Exit, binary_type},
    profile::{self, Profile},
};
use std::{cmp::Reverse, collections::HashMap};

// Specialized copies of one tail. The general copy is not counted.
const COPIES: usize = 3;
// Events in one copy, and events in all copies of one tail.
const EVENTS: usize = 64;
const BUDGET: usize = 192;

pub(super) struct Tail {
    pub end: usize,
    pub exit: Exit,
    // Source event of each routed edge, and the index of its copy.
    pub sources: HashMap<usize, usize>,
    pub copies: Vec<Analysis>,
}

struct Group {
    shape: Vec<(u32, u32)>,
    sources: Vec<usize>,
    states: Vec<State>,
    score: u64,
    benefit: u32,
}

fn numeric(tag: u32) -> bool {
    matches!(tag, INT | FLOAT) || function::lanes(tag).is_some()
}

// A vector operation saves more than a scalar one. Zero means that a
// copy with these operand types still calls the general Godot operator.
fn weight(op: u32, (x, y): (u32, u32)) -> u32 {
    if !numeric(x)
        || !numeric(y)
        || crate::math::transform_width(x).is_some()
        || binary_type(op, x, y).is_none()
    {
        0
    } else if matches!(x, INT | FLOAT) && matches!(y, INT | FLOAT) {
        1
    } else {
        2
    }
}

impl Program {
    fn binary(&self, i: usize) -> Option<[u32; 7]> {
        match &self.events[i] {
            Event::Emit(name, fixed, _) if name == "math_binary" => {
                fixed.as_slice().try_into().ok()
            }
            _ => None,
        }
    }

    // The training build numbers untyped binary operators in event order.
    fn ordinals(&self) -> HashMap<usize, u32> {
        let mut next = 0;
        let mut out = HashMap::new();
        for i in 0..self.events.len() {
            if let Some([.., left, right]) = self.binary(i)
                && (left == 0 || right == 0)
            {
                out.insert(i, next);
                next += 1;
            }
        }
        out
    }

    fn region(&self, start: usize) -> (usize, Exit) {
        for (i, event) in self.events.iter().enumerate().skip(start) {
            match event {
                Event::Control(name, _) if name == "return" => return (i + 1, Exit::Return),
                Event::Control(..) | Event::Switch(..) => return (i, Exit::Merge),
                _ => {}
            }
        }
        (self.events.len(), Exit::Finish)
    }

    // Operand types of each binary operator in the region for one edge.
    fn shape(&self, project: &Project, state: &State, start: usize, end: usize) -> Vec<(u32, u32)> {
        let mut state = state.clone();
        let mut out = vec![];
        for i in start..end {
            if let Some([_, _, l, r, _, left, right]) = self.binary(i) {
                let tag = |slot, t| {
                    if t != 0 {
                        t
                    } else {
                        state.read(self, project, slot).tag()
                    }
                };
                out.push((tag(l, left), tag(r, right)));
            }
            state.step(self, project, i, None);
        }
        out
    }

    pub(super) fn tails(
        &self,
        project: &Project,
        analysis: &Analysis,
        profile: &Profile,
    ) -> HashMap<usize, Tail> {
        let mut out = HashMap::new();
        if self.events.iter().any(|e| {
            matches!(e, Event::Emit(n, ..) | Event::Control(n, _)
                if matches!(n.as_str(), "await" | "recurse" | "frozen"))
        }) {
            return out;
        }
        let ordinals = self.ordinals();
        for (&start, arrivals) in &analysis.arrivals {
            if arrivals.len() < 2 || start >= self.events.len() {
                continue;
            }
            if let Some(tail) = self.tail(project, profile, &ordinals, start, arrivals) {
                out.insert(start, tail);
            }
        }
        out
    }

    fn tail(
        &self,
        project: &Project,
        profile: &Profile,
        ordinals: &HashMap<usize, u32>,
        start: usize,
        arrivals: &[(usize, State)],
    ) -> Option<Tail> {
        let (mut end, mut exit) = self.region(start);
        let binaries = (start..end)
            .filter(|&i| self.binary(i).is_some())
            .collect::<Vec<_>>();
        if binaries.is_empty() {
            return None;
        }
        let mut arrivals = arrivals.iter().collect::<Vec<_>>();
        arrivals.sort_unstable_by_key(|(source, _)| *source);
        let mut groups = Vec::<Group>::new();
        for (source, state) in arrivals {
            let shape = self.shape(project, state, start, end);
            match groups.iter_mut().find(|g| g.shape == shape) {
                Some(g) => {
                    g.sources.push(*source);
                    g.states.push(state.clone());
                }
                None => groups.push(Group {
                    shape,
                    sources: vec![*source],
                    states: vec![state.clone()],
                    score: 0,
                    benefit: 0,
                }),
            }
        }
        if groups.len() < 2 {
            return None;
        }
        // Only operators whose operand types differ between edges matter.
        let distinct = (0..binaries.len())
            .filter(|&k| groups.iter().any(|g| g.shape[k] != groups[0].shape[k]))
            .collect::<Vec<_>>();
        let last = binaries[*distinct.last()?];
        let mut observed = false;
        for &k in &distinct {
            let at = binaries[k];
            let op = self.binary(at).unwrap()[1];
            let counts = ordinals
                .get(&at)
                .map(|&n| profile.histogram(profile::site(&self.symbol, n, false)))
                .unwrap_or_default();
            observed |= !counts.is_empty();
            for g in &mut groups {
                g.benefit += weight(op, g.shape[k]);
                g.score += counts
                    .iter()
                    .filter(|(pair, _)| *pair == g.shape[k])
                    .map(|&(_, n)| u64::from(n))
                    .sum::<u64>();
            }
        }
        // A shape that the training run never observed stays general.
        groups.retain(|g| g.benefit != 0 && (!observed || g.score != 0));
        groups.sort_by_key(|g| (Reverse(g.score), Reverse(g.benefit), g.sources[0]));
        if exit == Exit::Merge || end - start > EVENTS {
            (end, exit) = (last + 1, Exit::Merge);
        }
        let length = end - start;
        if length > EVENTS {
            return None;
        }
        groups.truncate(COPIES.min(BUDGET / length));
        if groups.is_empty() {
            return None;
        }
        let mut sources = HashMap::new();
        let mut copies = vec![];
        for (copy, g) in groups.into_iter().enumerate() {
            let (first, rest) = g.states.split_first().unwrap();
            let mut state = first.clone();
            for other in rest {
                state.merge(other, false);
            }
            let mut analysis = Analysis::default();
            for i in start..end {
                state.step(self, project, i, Some(&mut analysis));
            }
            copies.push(analysis);
            sources.extend(g.sources.into_iter().map(|s| (s, copy)));
        }
        Some(Tail {
            end,
            exit,
            sources,
            copies,
        })
    }
}
