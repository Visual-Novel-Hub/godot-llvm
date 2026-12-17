//! Optional AOT feedback. Counts guide branch placement and speculative
//! Variant tags. A profile is never evidence that a runtime guard can go away.
use crate::{Result, fatal};
use std::{cell::Cell, collections::HashMap};

#[derive(Default)]
pub struct Profile {
    pub generate: bool,
    pub binary: bool,
    next_binary: Cell<u32>,
    sites: HashMap<u32, HashMap<u32, u32>>,
}

impl Profile {
    pub fn load(digest: &str) -> Result<Self> {
        let generate = std::env::var("GODOT_LLVM_PROFILE_GENERATE").as_deref() == Ok("1");
        let binary = std::env::var("GODOT_LLVM_PROFILE_BINARY").as_deref() == Ok("1");
        let Some(path) = std::env::var_os("GODOT_LLVM_PROFILE_USE").filter(|s| !s.is_empty())
        else {
            return Ok(Self {
                generate,
                binary,
                ..Self::default()
            });
        };
        if generate {
            return Err(fatal("select either profile generation or use"));
        }
        let text = std::fs::read_to_string(path).map_err(fatal)?;
        let mut p = Self::parse(digest, &text)?;
        p.binary = binary;
        Ok(p)
    }

    // Shared by all modules in this export. Avoid hash collisions between
    // methods and distinguish repeated operators on one source line.
    pub fn binary_site(&self) -> Result<u32> {
        let id = self.next_binary.get();
        self.next_binary.set(
            id.checked_add(1)
                .ok_or_else(|| fatal("too many binary sites"))?,
        );
        Ok(id)
    }

    pub(crate) fn parse(digest: &str, text: &str) -> Result<Self> {
        let mut lines = text.lines();
        if lines.next() != Some(digest) {
            return Err(fatal("profile does not match project fingerprint"));
        }
        let mut profile = Self::default();
        for row in lines {
            let mut numbers = row.split_whitespace().map(str::parse::<u32>);
            let (Some(Ok(site)), Some(Ok(value)), Some(Ok(count)), None) = (
                numbers.next(),
                numbers.next(),
                numbers.next(),
                numbers.next(),
            ) else {
                return Err(fatal("invalid profile counter"));
            };
            let total = profile
                .sites
                .entry(site)
                .or_default()
                .entry(value)
                .or_default();
            *total = total.saturating_add(count);
        }
        Ok(profile)
    }

    pub fn weights(&self, site: u32) -> Option<(u32, u32)> {
        let counts = self.sites.get(&site)?;
        let weight = |n| counts.get(&n).copied().unwrap_or(0).saturating_add(1);
        Some((weight(1), weight(0)))
    }
    pub(crate) fn histogram(&self, site: u32) -> Vec<((u32, u32), u32)> {
        let mut pairs = self
            .sites
            .get(&site)
            .into_iter()
            .flatten()
            .filter_map(|(&packed, &count)| {
                let pair = (packed >> 8, packed & 255);
                (count > 0 && (1..=38).contains(&pair.0) && (1..=38).contains(&pair.1))
                    .then_some((pair, count))
            })
            .collect::<Vec<_>>();
        pairs.sort_unstable_by_key(|&(pair, count)| (std::cmp::Reverse(count), pair));
        pairs
    }

    pub fn tags(&self, site: u32) -> Option<(u32, u32)> {
        let counts = self.histogram(site);
        let &(pair, hits) = counts.first()?;
        // A tie carries no information about which guard should run first.
        (!counts.get(1).is_some_and(|&(_, n)| n == hits)).then_some(pair)
    }
}

// Stable across processes and target CPUs. Branch and operand sites have
// disjoint namespaces, even if the script contains no numeric expressions.
pub fn site(symbol: &str, ordinal: u32, branch: bool) -> u32 {
    let hash = symbol
        .bytes()
        .chain(ordinal.to_le_bytes())
        .fold(2166136261u32, |h, x| {
            (h ^ u32::from(x)).wrapping_mul(16777619)
        });
    (hash & 0x7fff_ffff) | (u32::from(branch) << 31)
}

#[test]
fn feedback_is_bound_to_source_and_retains_cold_edges() {
    let p = Profile::parse("a", "a\n1 1 43\n2 515 17\n2 771 2\n").unwrap();
    assert_eq!(p.weights(1), Some((44, 1)));
    assert_eq!(p.tags(2), Some((2, 3)));
    assert!(Profile::parse("b", "a\n").is_err());
    assert!(Profile::parse("a", "a\n2 3\n").is_err());
}

#[test]
fn feedback_reorders_numeric_guards_and_weights_llvm_branches() {
    use crate::{function::INT, native::Native};
    use inkwell::context::Context;

    let ctx = Context::create();
    let mut f = Native::new(&ctx, ctx.create_module("pgo"), "pgo".into()).unwrap();
    let pair = site("pgo", 0, false);
    let branch = site("pgo", 0, true);
    let counts = format!("digest\n{pair} 514 7\n{branch} 1 32\n{branch} 0 3\n");
    f.profile = Profile::parse("digest", &counts).unwrap().into();
    // With no feedback the untyped operands would be predicted as doubles.
    f.emit(
        "math_binary",
        &[0x60000000, 6, 0x50000003, 0x50000004, INT, 0, 0],
        None,
    )
    .unwrap();
    f.emit("typed_assign", &[0x40000006, 0x60000000, INT], None)
        .unwrap();
    f.emit("truth", &[0x50000005], None).unwrap();
    f.control("if", 0).unwrap();
    f.control("endif", 0).unwrap();
    f.finish().unwrap();
    f.module.verify().unwrap();
    let ir = f.module.print_to_string().to_string();
    assert!(ir.contains("add i64"));
    assert!(ir.contains("branch_weights\", i32 33, i32 4"));
    assert!(ir.contains("@godot_llvm_rt_payload") && ir.contains("@godot_llvm_rt_binary"));
    assert!(!ir.contains("@godot_llvm_profile_branch"));
}
