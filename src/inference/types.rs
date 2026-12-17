//! Zero bits mean unreachable. Bit zero denotes an actual nil, unlike
//! the zero tag on a dynamic GDScript operand.
#[derive(Clone, Copy, Default, PartialEq, Eq, Debug)]
pub(super) struct Types(pub u64);

impl Types {
    pub const ANY: Self = Self(u64::MAX);

    pub fn one(tag: u32) -> Self {
        Self(1u64.checked_shl(tag).unwrap_or(u64::MAX))
    }

    pub fn tags(self) -> impl Iterator<Item = u32> {
        let mut mask = self.0;
        std::iter::from_fn(move || {
            if mask == 0 {
                return None;
            }
            let tag = mask.trailing_zeros();
            mask &= mask - 1;
            Some(tag)
        })
    }

    pub fn tag(self) -> u32 {
        if self.0.is_power_of_two() {
            self.0.trailing_zeros()
        } else {
            0
        }
    }

    pub fn join(self, other: Self) -> Self {
        Self(self.0 | other.0)
    }
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(super) enum Origin {
    TypeOf(u32),
    Test(u32, Types, bool),
    Compare(u32, u32, i64),
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(super) struct Fact {
    pub possible: Types,
    // Predictions (e.g. observed call signatures and mutable contents)
    // cannot make a control-flow edge unreachable.
    pub preferred: u32,
    pub script: u32,
    pub element: u32,
    pub element_script: u32,
    pub alias: Option<usize>,
    pub range: Option<Interval>,
    pub origin: Option<Origin>,
}

impl Default for Fact {
    fn default() -> Self {
        Self {
            possible: Types::ANY,
            preferred: 0,
            script: 0,
            element: 0,
            element_script: 0,
            alias: None,
            range: None,
            origin: None,
        }
    }
}

impl Fact {
    pub fn exact(tag: u32) -> Self {
        Self {
            possible: Types::one(tag),
            ..Self::default()
        }
    }

    pub fn predicted(preferred: u32) -> Self {
        Self {
            preferred,
            ..Self::default()
        }
    }

    pub fn tag(self) -> u32 {
        if self.possible.0 & Types::one(self.preferred).0 != 0 && self.preferred != 0 {
            self.preferred
        } else {
            self.possible.tag()
        }
    }

    pub fn join(self, other: Self) -> Self {
        Self {
            possible: self.possible.join(other.possible),
            preferred: if self.tag() == other.tag() {
                self.tag()
            } else {
                0
            },
            script: common(self.script, other.script),
            element_script: common(self.element_script, other.element_script),
            alias: self.alias.filter(|a| Some(*a) == other.alias),
            element: common(self.element, other.element),
            range: self
                .range
                .zip(other.range)
                .map(|(x, y)| Interval(x.0.min(y.0), x.1.max(y.1))),
            origin: self.origin.filter(|o| Some(*o) == other.origin),
        }
    }
}

// Inclusive i64 bounds. Overflow discards the prediction. Even a narrow
// interval never permits an unchecked memory access.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(super) struct Interval(pub i64, pub i64);

impl Interval {
    pub fn narrow(mut self, op: u32, bound: i64) -> Option<Self> {
        match op {
            2 => self.1 = self.1.min(bound.checked_sub(1)?),
            3 => self.1 = self.1.min(bound),
            4 => self.0 = self.0.max(bound.checked_add(1)?),
            5 => self.0 = self.0.max(bound),
            _ => return None,
        }
        (self.0 <= self.1).then_some(self)
    }

    pub fn arithmetic(self, op: u32, rhs: Self) -> Option<Self> {
        let f = match op {
            6 => i64::checked_add,
            7 => i64::checked_sub,
            8 => i64::checked_mul,
            _ => return None,
        };
        let mut bounds = Self(i64::MAX, i64::MIN);
        for x in [self.0, self.1] {
            for y in [rhs.0, rhs.1] {
                let v = f(x, y)?;
                bounds.0 = bounds.0.min(v);
                bounds.1 = bounds.1.max(v);
            }
        }
        Some(bounds)
    }

    pub fn induction(start: Option<Self>, end: Option<Self>, step: Option<Self>) -> Option<Self> {
        let start = start?;
        let step = step?;
        let bounds = if step.0 > 0 {
            Self(start.0, end.map_or(i64::MAX, |e| e.1.saturating_sub(1)))
        } else if step.1 < 0 {
            Self(end?.0.saturating_add(1), start.1)
        } else {
            return None;
        };
        (bounds.0 <= bounds.1).then_some(bounds)
    }
}

fn common(a: u32, b: u32) -> u32 {
    if a == b { a } else { 0 }
}

// Only transferable predictions cross frame boundaries. In particular,
// allocation identities, ranges, exact tags and predicates stay local.
#[derive(Clone, Copy, Default, PartialEq, Eq, Debug)]
pub(super) struct Summary {
    pub types: Types,
    pub script: u32,
    pub element: u32,
    pub element_script: u32,
}

impl Summary {
    pub fn from(v: Fact) -> Self {
        Self {
            types: if v.tag() != 0 {
                Types::one(v.tag())
            } else {
                v.possible
            },
            script: v.script,
            element: v.element,
            element_script: v.element_script,
        }
    }

    pub fn join(self, other: Self) -> Self {
        if self.types.0 == 0 {
            return other;
        }
        if other.types.0 == 0 {
            return self;
        }
        Self {
            types: self.types.join(other.types),
            script: common(self.script, other.script),
            element: common(self.element, other.element),
            element_script: common(self.element_script, other.element_script),
        }
    }

    pub fn prediction(self) -> Fact {
        Fact {
            script: self.script,
            element: self.element,
            element_script: self.element_script,
            ..Fact::predicted(self.types.tag())
        }
    }
}

impl Fact {
    pub fn object(script: u32) -> Self {
        Self {
            script,
            ..Self::predicted(24)
        }
    }

    pub fn declared(self, tag: u32, script: u32, element: u32, element_script: u32) -> Self {
        let mut v = self;
        if tag != 0 {
            v.preferred = tag;
        }
        if script != 0 {
            v.script = script;
            v.preferred = 24;
        }
        if element != 0 {
            v.element = element;
        }
        if element_script != 0 {
            v.element_script = element_script;
            v.element = 24;
        }
        v
    }
}
