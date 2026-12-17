use crate::{Result, fatal};
use inkwell::{
    context::Context,
    memory_buffer::MemoryBuffer,
    module::{Linkage, Module},
    passes::PassBuilderOptions,
    targets::TargetMachine,
};
use std::{
    collections::{BTreeSet, HashMap},
    path::PathBuf,
};

#[repr(C)]
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Lto {
    Invalid = -1,
    Off,
    Full,
    Thin,
}

impl Lto {
    pub fn parse(value: &str) -> Self {
        match value {
            "" | "0" | "off" => Self::Off,
            "1" | "on" | "full" => Self::Full,
            "thin" => Self::Thin,
            _ => Self::Invalid,
        }
    }
}

#[derive(Default)]
pub enum Project {
    #[default]
    Off,
    Full(Vec<MemoryBuffer<'static>>),
    Thin(ThinProject),
}

#[derive(Default)]
pub struct ThinProject {
    owners: HashMap<Vec<u8>, usize>,
    units: Vec<(PathBuf, MemoryBuffer<'static>)>,
}

impl ThinProject {
    pub fn add(&mut self, m: &Module<'_>, path: PathBuf) -> Result<()> {
        m.verify()?;
        for f in m.get_functions() {
            if f.get_linkage() == Linkage::External && f.count_basic_blocks() != 0 {
                let name = f.get_name().to_bytes();
                if self
                    .owners
                    .insert(name.to_vec(), self.units.len())
                    .is_some()
                {
                    return Err(fatal("duplicate ThinLTO definition"));
                }
            }
        }
        self.units.push((path, m.write_bitcode_to_memory()));
        Ok(())
    }

    // The exported script ABI has unique external definitions. Import only
    // directly referenced scripts, in export order. LLVM can inline their
    // definitions, but only the owning object may publish them.
    fn import(&self, m: &Module<'_>) -> Result<()> {
        let imports: BTreeSet<_> = m
            .get_functions()
            .filter(|f| f.count_basic_blocks() == 0)
            .filter_map(|f| self.owners.get(f.get_name().to_bytes()).copied())
            .collect();
        for index in imports {
            let other = Module::parse_bitcode_from_buffer(&self.units[index].1, m.get_context())?;
            for f in other.get_functions() {
                if f.get_linkage() == Linkage::External && f.count_basic_blocks() != 0 {
                    f.set_linkage(Linkage::AvailableExternally);
                }
            }
            m.link_in_module(other)?;
        }
        Ok(())
    }

    pub fn emit(&self, machine: &TargetMachine, level: i32) -> Result<()> {
        if self.units.is_empty() {
            return Err(fatal("empty ThinLTO project"));
        }
        for (path, bitcode) in &self.units {
            let ctx = Context::create();
            let m = Module::parse_bitcode_from_buffer(bitcode, &ctx)?;
            self.import(&m)?;
            m.run_passes(
                &format!("globaldce,thinlto<O{level}>"),
                machine,
                PassBuilderOptions::create(),
            )?;
            crate::emit_object(machine, &m, path)?;
        }
        Ok(())
    }
}
