//! Synchronous exporter API. See modules/godot_llvm/editor/backend.h for the
//! lifetime, ownership and status contract of the opaque handle.
mod dictionary;
mod frame;
mod function;
mod inference;
mod llvm;
mod lto;
mod math;
mod native;
mod profile;

use function::{Address, Function};
use inference::Event;
use inkwell::{
    OptimizationLevel,
    builder::BuilderError,
    context::Context,
    memory_buffer::MemoryBuffer,
    module::Module,
    passes::PassBuilderOptions,
    support::LLVMString,
    targets::{
        CodeModel, FileType, InitializationConfig, RelocMode, Target, TargetMachine, TargetTriple,
    },
    values::BasicValue,
};
use lto::{Lto, Project};
use std::{
    ffi::{CStr, CString, c_char},
    panic::{AssertUnwindSafe, catch_unwind},
    path::Path,
    sync::{LazyLock, Once},
};

#[derive(Debug)]
enum Error {
    Unsupported(String),
    Fatal(String),
}
type Result<T> = std::result::Result<T, Error>;
fn unsupported<T>(reason: impl Into<String>) -> Result<T> {
    Err(Error::Unsupported(reason.into()))
}
fn fatal(reason: impl ToString) -> Error {
    Error::Fatal(reason.to_string())
}
impl From<BuilderError> for Error {
    fn from(e: BuilderError) -> Self {
        fatal(e)
    }
}
impl From<LLVMString> for Error {
    fn from(e: LLVMString) -> Self {
        fatal(e)
    }
}

fn module<'c>(ctx: &'c Context, machine: &TargetMachine, name: &str) -> Module<'c> {
    let m = ctx.create_module(name);
    m.set_triple(&machine.get_triple());
    m.set_data_layout(&machine.get_target_data().get_data_layout());
    m
}

struct Frame<'c> {
    function: std::result::Result<Function<'c>, String>,
    native: Option<native::Native<'c>>,
    program: inference::Program,
    line: u32,
}
impl<'c> Frame<'c> {
    fn record(&mut self, event: Event) -> Result<()> {
        if let Some(native) = &mut self.native {
            self.program.record(native, event)?;
        }
        Ok(())
    }

    fn apply(&mut self, emit: impl FnOnce(&mut Function<'c>) -> Result<()>) -> Result<()> {
        if let Ok(f) = &mut self.function {
            match emit(f) {
                Err(Error::Unsupported(reason)) => self.function = Err(reason),
                result => return result,
            }
        }
        Ok(())
    }
}

// IDs refer to the current script's type table. Names use the editor's
// project-wide pool, with zero reserved for an absent name or element.
#[derive(Clone, Copy, Debug, Eq, Hash, PartialEq)]
#[repr(C)]
struct TypeInfo {
    kind: u32,
    builtin: u32,
    native_name: u32,
    script: u32,
    element: u32,
    value: u32,
}

struct Script<'c> {
    types: Vec<TypeInfo>,
    type_ids: std::collections::HashMap<TypeInfo, u32>,
    module: Module<'c>,
    stack: Vec<Frame<'c>>,
    symbols: Vec<String>,
}

// Context is pinned and outlives every module, builder and value it owns.
self_cell::self_cell! {
    struct OwnedScript {
        owner: Context,
        #[not_covariant]
        dependent: Script,
    }
}

struct Export {
    machine: Option<TargetMachine>,
    release: bool,
    opt_level: i32,
    fast_math: math::FastMath,
    profile: std::rc::Rc<profile::Profile>,
    inference: inference::Project,
    lto: Project,
    script: Option<OwnedScript>,
    message: CString,
    line: u32,
    symbols: CString,
    failed: bool,
    uses_frame: bool,
    reason: CString,
}

impl Export {
    fn script<T>(
        &mut self,
        cb: impl for<'c> FnOnce(&'c Context, &mut Script<'c>) -> Result<T>,
    ) -> Result<T> {
        self.script
            .as_mut()
            .ok_or_else(|| fatal("no active script"))?
            .with_dependent_mut(cb)
    }

    fn frame(&mut self, cb: impl FnOnce(&mut Frame<'_>) -> Result<()>) -> Result<()> {
        self.script(|_, s| {
            cb(s.stack
                .last_mut()
                .ok_or_else(|| fatal("no active function"))?)
        })
    }

    fn finish_function(&mut self) -> Result<()> {
        let machine = self.machine.as_ref().unwrap();
        let script = self
            .script
            .as_mut()
            .ok_or_else(|| fatal("no active script"))?;
        let (line, reason, result) = script.with_dependent_mut(|_, s| {
            let mut frame = s
                .stack
                .pop()
                .ok_or_else(|| fatal("unbalanced finish_function"))?;
            frame.apply(|f| f.finish())?;
            // During discovery exact static integer self calls use the real
            // symbol. Accept a reduction only if LLVM removes every call.
            frame.apply(|f| eliminate_recursion(machine, f))?;
            if let Some(native) = &mut frame.native {
                if !frame.function.as_ref().is_ok_and(|f| !f.guarded) {
                    let report = frame.program.lower(native, &self.inference)?;
                    if let Err(reason) = &mut frame.function {
                        reason.push_str(&report);
                    }
                }
                self.inference.collect(frame.program);
            }
            let (module, symbol, reason) = match (frame.function, frame.native) {
                (Ok(f), native) => {
                    // A failed field or enum check selects the original frame
                    // before the typed body executes any user code.
                    if f.guarded {
                        let mut wide = native.ok_or_else(|| fatal("missing guarded frame"))?;
                        wide.finish()?;
                        wide.module.get_function(&wide.symbol).unwrap().as_global_value().set_name(&format!("{}_wide", wide.symbol));
                        s.module.link_in_module(wide.module)?;
                    }
                    if f.module.get_function("llvm.assume").is_some() {
                        // Promote slots to SSA so the predicate can simplify
                        // subsequent uses even in a debug export.
                        const PASSES: &str = "function(mem2reg,instcombine,early-cse,correlated-propagation,instcombine,simplifycfg)";
                        f.module.run_passes(PASSES, machine, PassBuilderOptions::create())?;
                        f.module.verify()?;
                    }
                    (f.module, f.symbol, None)
                },
                (Err(reason), Some(mut f)) => {
                    f.finish()?;
                    (f.module, f.symbol, Some(reason))
                }
                (Err(reason), None) => {
                    return Ok((frame.line, None, Err(Error::Unsupported(reason))));
                }
            };
            if s.module.get_function(&symbol).is_some_and(|f| f.count_basic_blocks()!=0) {
                return Err(fatal("duplicate native symbol"));
            }
            s.module.link_in_module(module)?;
            s.symbols.push(symbol.clone());
            Ok((frame.line, reason, Ok(symbol)))
        })?;
        self.uses_frame = reason.is_some();
        self.reason = c_string(reason.unwrap_or_default());
        self.line = line;
        self.message = c_string(result?);
        Ok(())
    }

    fn finish_script(&mut self, path: &str) -> Result<()> {
        let script = self
            .script
            .take()
            .ok_or_else(|| fatal("no active script"))?;
        let machine = self.machine.as_ref().unwrap();
        script.with_dependent(|_, s| {
            if !s.stack.is_empty() {
                return Err(fatal("unfinished function"));
            }
            if s.symbols.is_empty() {
                self.message = CString::default();
                return Ok(());
            }
            let m = &s.module;
            m.verify()?;
            let path = Path::new(path);
            match &mut self.lto {
                Project::Full(modules) => modules.push(m.write_bitcode_to_memory()),
                Project::Thin(project) => {
                    optimize(
                        machine,
                        m,
                        true,
                        self.opt_level,
                        self.fast_math,
                        "thinlto-pre-link",
                    )?;
                    project.add(m, path.to_owned())?;
                }
                Project::Off => {
                    optimize(
                        machine,
                        m,
                        self.release,
                        self.opt_level,
                        self.fast_math,
                        "default",
                    )?;
                    emit_object(machine, m, path)?;
                }
            }
            self.message = c_string(path.to_string_lossy());
            self.symbols = c_string(s.symbols.join("\n"));
            Ok(())
        })
    }
}

fn eliminate_recursion(machine: &TargetMachine, f: &Function<'_>) -> Result<()> {
    let symbol = f
        .module
        .get_function(&f.symbol)
        .unwrap()
        .as_global_value()
        .as_pointer_value();
    if symbol.get_first_use().is_none() {
        return Ok(());
    }
    f.module.run_passes(
        "function(mem2reg,instcombine,simplifycfg,tailcallelim)",
        machine,
        PassBuilderOptions::create(),
    )?;
    f.module.verify()?;
    if symbol.get_first_use().is_some() {
        return unsupported("recursive call needs a continuation");
    }
    Ok(())
}

fn optimize(
    machine: &TargetMachine,
    m: &Module<'_>,
    release: bool,
    level: i32,
    fast_math: math::FastMath,
    pipeline: &str,
) -> Result<()> {
    if release {
        frame::link(m)?;
        math::apply_fast_math(m, fast_math)?;
    }
    m.run_passes(
        &format!("{pipeline}<O{level}>"),
        machine,
        PassBuilderOptions::create(),
    )?;
    Ok(())
}

fn emit_object(machine: &TargetMachine, m: &Module<'_>, path: &Path) -> Result<()> {
    m.verify()?;
    let tmp = path.with_extension(format!("{}.tmp", std::process::id()));
    if let Err(e) = machine
        .write_to_file(m, FileType::Object, &tmp)
        .map_err(Error::from)
        .and_then(|_| std::fs::rename(&tmp, path).map_err(fatal))
    {
        let _ = std::fs::remove_file(tmp);
        return Err(e);
    }
    Ok(())
}

#[unsafe(no_mangle)]
extern "C" fn godot_llvm_profile(ptr: *mut Export, digest: *const c_char, lto: Lto) -> i32 {
    invoke(ptr, |e| {
        e.lto = match if e.release { lto } else { Lto::Off } {
            Lto::Off => Project::Off,
            Lto::Full => Project::Full(Vec::new()),
            Lto::Thin => Project::Thin(Default::default()),
            Lto::Invalid => {
                return Err(fatal(
                    "GODOT_LLVM_LTO must be off, thin, full or on (0 and 1 are also accepted)",
                ));
            }
        };
        e.profile = std::rc::Rc::new(profile::Profile::load(&input(digest)?)?);
        e.inference.resolve(&e.profile);
        Ok(())
    })
}

#[unsafe(no_mangle)]
extern "C" fn godot_llvm_discard_script(ptr: *mut Export) -> i32 {
    invoke(ptr, |e| {
        e.script
            .take()
            .ok_or_else(|| fatal("missing discovery module"))?;
        Ok(())
    })
}

#[unsafe(no_mangle)]
extern "C" fn godot_llvm_emit_ir(ptr: *mut Export, ir: *const c_char, path: *const c_char) -> i32 {
    invoke(ptr, |e| {
        let machine = e.machine.as_ref().unwrap();
        let c = Context::create();
        let source = MemoryBuffer::create_from_memory_range_copy(input(ir)?.as_bytes(), "library");
        let m = c.create_module_from_ir(source)?;
        m.set_triple(&machine.get_triple());
        m.set_data_layout(&machine.get_target_data().get_data_layout());
        emit_object(machine, &m, Path::new(&input(path)?))
    })
}

#[unsafe(no_mangle)]
extern "C" fn godot_llvm_link_project(ptr: *mut Export, path: *const c_char) -> i32 {
    invoke(ptr, |e| {
        if e.script.is_some() {
            return Err(fatal("incomplete LTO project"));
        }
        let machine = e.machine.as_ref().unwrap();
        let modules = match std::mem::take(&mut e.lto) {
            Project::Thin(project) => return project.emit(machine, e.opt_level),
            Project::Full(modules) if !modules.is_empty() => modules,
            _ => return Err(fatal("empty LTO project")),
        };
        let c = Context::create();
        let m = module(&c, machine, "godot-llvm.project");
        for bitcode in modules {
            m.link_in_module(Module::parse_bitcode_from_buffer(&bitcode, &c)?)?;
        }
        m.verify()?;
        optimize(machine, &m, true, e.opt_level, e.fast_math, "default")?;
        emit_object(machine, &m, Path::new(&input(path)?))
    })
}

// The address slice is borrowed from the editor for one synchronous call.
unsafe fn call_args<'a>(args: *const Address, n: u32) -> Result<&'a [Address]> {
    if n == 0 {
        return Ok(&[]);
    }
    if args.is_null() {
        return Err(fatal("null direct arguments"));
    }
    Ok(unsafe { std::slice::from_raw_parts(args, n as usize) })
}

#[unsafe(no_mangle)]
extern "C" fn godot_llvm_tail_group(
    ptr: *mut Export,
    symbols: *const c_char,
    entry: u32,
    guarded: bool,
) -> i32 {
    invoke(ptr, |e| {
        e.frame(|fr| {
            fr.apply(|f| {
                let names = input(symbols)?.lines().map(String::from).collect();
                f.tail_group(names, entry as usize, guarded)
            })
        })
    })
}

#[unsafe(no_mangle)]
extern "C" fn godot_llvm_tail_call(
    ptr: *mut Export,
    step: u32,
    args: *const Address,
    n: u32,
) -> i32 {
    invoke(ptr, |e| {
        e.frame(|fr| {
            fr.apply(|f| {
                f.start()?;
                f.tail_call(step as usize, unsafe { call_args(args, n)? })
            })
        })
    })
}

#[unsafe(no_mangle)]
extern "C" fn godot_llvm_direct(
    ptr: *mut Export,
    dst: Address,
    symbol: *const c_char,
    base: u32,
    method: u32,
    script: u32,
    args: *const Address,
    n: u32,
) -> i32 {
    invoke(ptr, |e| {
        e.frame(|fr| {
            let name = input(symbol)?;
            let args = unsafe { call_args(args, n)? };
            if fr.native.is_some() {
                fr.record(Event::Direct(
                    dst,
                    name.clone(),
                    base,
                    method,
                    script,
                    args.to_vec(),
                ))?;
            }
            fr.apply(|f| {
                if script != u32::MAX {
                    return unsupported("guarded instance dispatch");
                }
                f.start()?;
                f.direct(dst, &name, args)
            })
        })
    })
}

#[unsafe(no_mangle)]
extern "C" fn godot_llvm_engine(
    ptr: *mut Export,
    dst: Address,
    symbol: *const c_char,
    base: u32,
    class: u32,
    method: u32,
    kind: u32,
    args: *const Address,
    n: u32,
    slots: bool,
) -> i32 {
    invoke(ptr, |e| {
        e.frame(|fr| {
            let name = input(symbol)?;
            let args = unsafe { call_args(args, n)? };
            if fr.native.is_some() {
                let bound = [class, method, kind];
                fr.record(Event::Engine(dst, name, base, bound, args.to_vec(), slots))?;
            }
            Ok(())
        })
    })
}

fn c_string(v: impl AsRef<str>) -> CString {
    CString::new(v.as_ref().replace('\0', "?")).unwrap()
}

// All input strings are borrowed for one synchronous call and copied before use.
fn input(ptr: *const c_char) -> Result<String> {
    if ptr.is_null() {
        return Err(fatal("null string"));
    }
    unsafe { CStr::from_ptr(ptr) }
        .to_str()
        .map(String::from)
        .map_err(fatal)
}

fn invoke(ptr: *mut Export, cb: impl FnOnce(&mut Export) -> Result<()>) -> i32 {
    let Some(e) = (unsafe { ptr.as_mut() }) else {
        return -1;
    };
    if e.failed {
        return -1;
    }
    let result = catch_unwind(AssertUnwindSafe(|| cb(e)))
        .unwrap_or_else(|_| Err(fatal("panic in godot_llvm")));
    match result {
        Ok(()) => 0,
        Err(Error::Unsupported(reason)) => {
            e.message = c_string(reason);
            1
        }
        Err(Error::Fatal(reason)) => {
            e.message = c_string(reason);
            e.failed = true;
            -1
        }
    }
}

#[unsafe(no_mangle)]
extern "C" fn godot_llvm_host_cpu() -> *const c_char {
    static CPU: LazyLock<LLVMString> = LazyLock::new(TargetMachine::get_host_cpu_name);
    CPU.as_ptr()
}

#[unsafe(no_mangle)]
extern "C" fn godot_llvm_host_features() -> *const c_char {
    static FEATURES: LazyLock<LLVMString> = LazyLock::new(TargetMachine::get_host_cpu_features);
    FEATURES.as_ptr()
}

#[unsafe(no_mangle)]
extern "C" fn godot_llvm_lto() -> Lto {
    Lto::parse(&std::env::var("GODOT_LLVM_LTO").unwrap_or_default())
}

fn parse_opt_level(value: &str) -> i32 {
    match value {
        "0" | "O0" => 0,
        "1" | "O1" => 1,
        "2" | "O2" => 2,
        "" | "3" | "O3" => 3,
        _ => -1,
    }
}

#[unsafe(no_mangle)]
extern "C" fn godot_llvm_fast_math() -> i32 {
    math::FastMath::configured().map_or(-1, |mode| mode as i32)
}

#[unsafe(no_mangle)]
extern "C" fn godot_llvm_opt_level() -> i32 {
    parse_opt_level(&std::env::var("GODOT_LLVM_OPT_LEVEL").unwrap_or_default())
}

#[unsafe(no_mangle)]
extern "C" fn godot_llvm_begin_export(
    triple: *const c_char,
    cpu: *const c_char,
    features: *const c_char,
    pic: u32,
    release: u32,
) -> *mut Export {
    let mut e = Box::new(Export {
        machine: None,
        release: release != 0,
        fast_math: math::FastMath::Strict,
        opt_level: if release != 0 {
            godot_llvm_opt_level()
        } else {
            0
        },
        inference: Default::default(),
        lto: Project::Off,
        profile: Default::default(),
        script: None,
        message: CString::default(),
        symbols: CString::default(),
        line: 0,
        failed: false,
        uses_frame: false,
        reason: CString::default(),
    });
    invoke(&mut *e, |e| {
        static INIT: Once = Once::new();
        INIT.call_once(|| Target::initialize_all(&InitializationConfig::default()));
        let triple = TargetTriple::create(&input(triple)?);
        let target = Target::from_triple(&triple)?;
        if e.release {
            e.fast_math = math::FastMath::configured()
                .ok_or_else(|| fatal("GODOT_LLVM_FAST_MATH must be strict, balanced or fast"))?;
        }
        let level = match e.opt_level {
            0 => OptimizationLevel::None,
            1 => OptimizationLevel::Less,
            2 => OptimizationLevel::Default,
            3 => OptimizationLevel::Aggressive,
            _ => return Err(fatal("GODOT_LLVM_OPT_LEVEL must be 0, 1, 2 or 3")),
        };
        let reloc = if pic != 0 {
            RelocMode::PIC
        } else {
            RelocMode::Static
        };
        e.machine = Some(
            target
                .create_target_machine(
                    &triple,
                    &input(cpu)?,
                    &input(features)?,
                    level,
                    reloc,
                    CodeModel::Default,
                )
                .ok_or_else(|| fatal("LLVM target machine creation failed"))?,
        );
        Ok(())
    });
    Box::into_raw(e)
}

#[unsafe(no_mangle)]
extern "C" fn godot_llvm_begin_script(ptr: *mut Export, name: *const c_char) -> i32 {
    invoke(ptr, |e| {
        if e.script.is_some() {
            return Err(fatal("script already open"));
        }
        let name = input(name)?;
        e.message = CString::default();
        e.symbols = CString::default();
        e.script = Some(OwnedScript::new(Context::create(), |c| Script {
            module: module(c, e.machine.as_ref().unwrap(), &name),
            types: vec![],
            type_ids: Default::default(),
            stack: vec![],
            symbols: vec![],
        }));
        Ok(())
    })
}

#[unsafe(no_mangle)]
extern "C" fn godot_llvm_begin_function(ptr: *mut Export, name: *const c_char, result: u32) -> i32 {
    invoke(ptr, |e| {
        let symbol = input(name)?;
        if !symbol.starts_with("godot_llvm_fn_")
            || !symbol
                .bytes()
                .all(|b| b.is_ascii_alphanumeric() || b == b'_')
        {
            return Err(fatal("invalid native symbol"));
        }
        let machine = e.machine.as_ref().unwrap();
        e.script
            .as_mut()
            .ok_or_else(|| fatal("no active script"))?
            .with_dependent_mut(|c, s| {
                // Keep owned frame events until backedges and all exits are known.
                // The exact typed candidate still consumes events as they arrive.
                let mut native =
                    native::Native::new(c, module(c, machine, &symbol), symbol.clone())?;
                native.inline = e.release && frame::bitcode(&native.module).is_some();
                native.profile = e.profile.clone();
                let program = inference::Program::new(symbol.clone());
                let f = match Function::new(c, module(c, machine, &symbol), symbol, result) {
                    Ok(f) => Ok(f),
                    Err(Error::Unsupported(r)) => Err(r),
                    Err(err) => return Err(err),
                };
                s.stack.push(Frame {
                    function: f,
                    native: Some(native),
                    program,
                    line: 0,
                });
                Ok(())
            })
    })
}

#[unsafe(no_mangle)]
extern "C" fn godot_llvm_type(ptr: *mut Export, info: TypeInfo) -> u32 {
    let mut id = 0;
    invoke(ptr, |e| {
        e.script(|_, s| {
            if info.kind > 4 || info.element.max(info.value) as usize > s.types.len() {
                return Err(fatal("invalid type descriptor"));
            }
            id = *s.type_ids.entry(info).or_insert_with(|| {
                s.types.push(info);
                s.types.len() as u32
            });
            Ok(())
        })
    });
    id
}

#[unsafe(no_mangle)]
extern "C" fn godot_llvm_declaration(ptr: *mut Export, slot: u32, id: u32) -> i32 {
    invoke(ptr, |e| {
        e.script(|_, s| {
            let info = *s
                .types
                .get(id.wrapping_sub(1) as usize)
                .ok_or_else(|| fatal("invalid type id"))?;
            let fr = s
                .stack
                .last_mut()
                .ok_or_else(|| fatal("missing declaration scope"))?;
            if fr.native.is_some() {
                let element = if info.builtin == 27 {
                    info.value
                } else {
                    info.element
                };
                let element = s.types.get(element.wrapping_sub(1) as usize);
                let tag = element.filter(|t| t.kind == 1).map_or(0, |t| t.builtin);
                let script = element.map_or(0, |t| t.script);
                fr.record(Event::Declare(slot, info, tag, script))?;
            }
            fr.apply(|f| {
                f.declarations.insert(slot, info);
                Ok(())
            })
        })
    })
}

#[unsafe(no_mangle)]
extern "C" fn godot_llvm_fields(ptr: *mut Export, fields: *const function::Field, n: u32) -> i32 {
    invoke(ptr, |e| {
        e.frame(|fr| {
            fr.apply(|f| {
                if fields.is_null() || !(1..=64).contains(&n) {
                    return Err(fatal("invalid field view"));
                }
                // The editor retains the discovery layout for this synchronous call.
                f.fields(unsafe { std::slice::from_raw_parts(fields, n as usize) })
            })
        })
    })
}

#[unsafe(no_mangle)]
extern "C" fn godot_llvm_parameter(ptr: *mut Export, a: Address) -> i32 {
    invoke(ptr, |e| {
        e.script(|_, s| {
            let fr = s
                .stack
                .last_mut()
                .ok_or_else(|| fatal("parameter outside function"))?;
            fr.program.params.push(a);
            fr.apply(|f| {
                if a.ty & !255 == 0x400
                    && let Some(decl) = f.declarations.get(&(a.kind << 28 | a.index))
                {
                    let element = s.types.get(decl.element.wrapping_sub(1) as usize);
                    if decl.kind != 1
                        || decl.builtin != 28
                        || !element.is_some_and(|t| t.kind == 1 && t.builtin == a.ty & 255)
                    {
                        return unsupported("inconsistent typed array declaration");
                    }
                }
                f.parameter(a)
            })
        })
    })
}
#[unsafe(no_mangle)]
extern "C" fn godot_llvm_line(ptr: *mut Export, line: u32) -> i32 {
    invoke(ptr, |e| {
        e.frame(|fr| {
            if fr.function.is_ok() || fr.native.is_some() {
                fr.line = line
            }
            Ok(())
        })
    })
}
#[unsafe(no_mangle)]
extern "C" fn godot_llvm_reject(ptr: *mut Export, reason: *const c_char) -> i32 {
    invoke(ptr, |e| {
        e.frame(|fr| fr.apply(|_| unsupported(input(reason)?)))
    })
}

#[unsafe(no_mangle)]
extern "C" fn godot_llvm_call_self(ptr: *mut Export, dst: Address, name: *const c_char) -> i32 {
    invoke(ptr, |e| {
        e.frame(|fr| {
            fr.apply(|f| {
                f.start()?;
                f.call_self(dst, &input(name)?)
            })
        })
    })
}

// A guarded specialization also retains its native frame as a fallback.
#[unsafe(no_mangle)]
extern "C" fn godot_llvm_frame_reason(ptr: *const Export) -> *const c_char {
    unsafe { ptr.as_ref() }.map_or(c"".as_ptr(), |e| e.reason.as_ptr())
}

#[unsafe(no_mangle)]
extern "C" fn godot_llvm_uses_frame(ptr: *const Export) -> u32 {
    unsafe { ptr.as_ref() }.is_some_and(|e| e.uses_frame).into()
}

#[unsafe(no_mangle)]
extern "C" fn godot_llvm_vm_only(ptr: *mut Export, reason: *const c_char) -> i32 {
    invoke(ptr, |e| {
        e.frame(|fr| {
            if fr.native.take().is_some() || fr.function.is_ok() {
                fr.function = Err(input(reason)?);
            }
            Ok(())
        })
    })
}

#[derive(Clone, Copy)]
#[repr(C)]
struct AotCase {
    key: i64,
    arm: u32,
}

#[unsafe(no_mangle)]
extern "C" fn godot_llvm_switch(
    ptr: *mut Export,
    src: u32,
    cases: *const AotCase,
    count: u32,
    arms: u32,
    fallback: u32,
) -> i32 {
    invoke(ptr, |e| {
        e.frame(|fr| {
            if fr.native.is_some() {
                if cases.is_null() || count == 0 || arms == 0 || arms > count.saturating_add(1) {
                    return Err(fatal("invalid match table"));
                }
                // The editor keeps this array alive for the synchronous call.
                let cases = unsafe { std::slice::from_raw_parts(cases, count as usize) };
                fr.record(Event::Switch(src, cases.to_vec(), arms, fallback))?;
            }
            Ok(())
        })
    })
}

#[unsafe(no_mangle)]
extern "C" fn godot_llvm_control(ptr: *mut Export, action: *const c_char, dst: u32) -> i32 {
    invoke(ptr, |e| {
        e.frame(|fr| {
            if fr.native.is_some() {
                fr.record(Event::Control(input(action)?, dst))?;
            }
            Ok(())
        })
    })
}

#[unsafe(no_mangle)]
extern "C" fn godot_llvm_emit(
    ptr: *mut Export,
    helper: *const c_char,
    fixed: *const u32,
    count: u32,
    args: *const u32,
    argc: i32,
) -> i32 {
    // The generator owns both arrays for the duration of this call. A
    // negative argc distinguishes non-variadic helpers from a zero-arg call.
    fn copy(ptr: *const u32, n: u32) -> Result<Vec<u32>> {
        if n == 0 {
            return Ok(vec![]);
        }
        if ptr.is_null() {
            return Err(fatal("null arguments"));
        }
        Ok(unsafe { std::slice::from_raw_parts(ptr, n as usize) }.to_vec())
    }
    invoke(ptr, |e| {
        e.frame(|fr| {
            if fr.native.is_some() {
                let args = (argc >= 0).then(|| copy(args, argc as u32)).transpose()?;
                fr.record(Event::Emit(input(helper)?, copy(fixed, count)?, args))?;
            }
            Ok(())
        })
    })
}

macro_rules! event {
    ($name:ident($($arg:ident:$t:ty),*) => $f:ident.$method:ident($($val:expr),*)) => {
        #[unsafe(no_mangle)]
        extern "C" fn $name(ptr:*mut Export,$($arg:$t),*)->i32{
            invoke(ptr,|e|e.frame(|fr|fr.apply(|$f|{ $f.start()?; $f.$method($($val),*) })))
        }
    };
}
#[unsafe(no_mangle)]
extern "C" fn godot_llvm_vector_constant(
    ptr: *mut Export,
    index: u32,
    tag: u32,
    data: *const f32,
    count: u32,
) -> i32 {
    invoke(ptr, |e| {
        e.script(|c, s| {
            if data.is_null() || function::width(tag) != Some(count) {
                return Err(fatal("invalid aggregate literal"));
            }
            let fr = s
                .stack
                .last_mut()
                .ok_or_else(|| fatal("constant outside function"))?;
            // Copy the editor's single-precision components during the callback.
            let values = unsafe { std::slice::from_raw_parts(data, count as usize) };
            let elements = values
                .iter()
                .map(|x| llvm::single(c, x.to_bits()))
                .collect::<Vec<_>>();
            let value = inkwell::types::VectorType::const_vector(&elements).into();
            if let Some(native) = &mut fr.native {
                fr.program.constant(index, tag, 0);
                native.literal(index, tag, value);
            }
            fr.apply(|f| {
                f.start()?;
                f.vector_constant(index, tag, value);
                Ok(())
            })
        })
    })
}
event!(godot_llvm_component(vector:Address,lane:u32,scalar:Address,write:u32)=>f.component(vector,lane,scalar,write));
event!(godot_llvm_for_list(list:Address)=>f.for_list(list));
event!(godot_llvm_for_body(var:Address)=>f.for_body(var));
event!(godot_llvm_declare(a:Address)=>f.declare(a));
event!(godot_llvm_pop_temporary()=>f.pop());
#[unsafe(no_mangle)]
extern "C" fn godot_llvm_constant(ptr: *mut Export, index: u32, tag: u32, bits: u64) -> i32 {
    invoke(ptr, |e| {
        e.frame(|fr| {
            if let Some(native) = &mut fr.native {
                fr.program.constant(index, tag, bits);
                native.constant(index, tag, bits);
            }
            fr.apply(|f| {
                f.start()?;
                f.constant(index, tag, bits)
            })
        })
    })
}

#[unsafe(no_mangle)]
extern "C" fn godot_llvm_math(
    ptr: *mut Export,
    dst: Address,
    name: *const c_char,
    index: u32,
    method: u32,
    args: *const Address,
    count: u32,
) -> i32 {
    invoke(ptr, |e| {
        e.frame(|fr| {
            let name = input(name)?;
            let args = if count == 0 {
                &[][..]
            } else {
                if args.is_null() {
                    return Err(fatal("null math arguments"));
                }
                // The editor keeps the argument array alive for this call.
                unsafe { std::slice::from_raw_parts(args, count as usize) }
            };
            if fr.native.is_some() {
                fr.record(Event::Math(
                    dst,
                    method != 0,
                    name.clone(),
                    index,
                    args.to_vec(),
                ))?;
            }
            fr.apply(|f| {
                f.start()?;
                f.math(dst, method != 0, &name, args)
            })
        })
    })
}
event!(godot_llvm_assert(test:Address,message:u32,line:u32)=>f.assertion(test,message,line));
event!(godot_llvm_assign(dst:Address,src:Address)=>f.assign(dst,src));
event!(godot_llvm_zero(dst:Address)=>f.zero(dst));
event!(godot_llvm_boolean(dst:Address,v:u32)=>f.boolean(dst,v!=0));
event!(godot_llvm_unary(dst:Address,op:u32,a:Address)=>f.unary(dst,op,a));
event!(godot_llvm_binary(dst:Address,op:u32,a:Address,b:Address)=>f.binary(dst,op,a,b));
event!(godot_llvm_return_value(a:Address)=>f.return_value(a));
event!(godot_llvm_if_begin(a:Address)=>f.if_begin(a));
event!(godot_llvm_else_begin()=>f.else_begin());
event!(godot_llvm_if_end()=>f.if_end());
event!(godot_llvm_while_condition()=>f.while_condition());
event!(godot_llvm_while_body(a:Address)=>f.while_body(a));
event!(godot_llvm_while_end()=>f.while_end());
event!(godot_llvm_loop_jump(again:u32)=>f.loop_jump(again!=0));
event!(godot_llvm_logic_begin(a:Address,or:u32)=>f.logic_begin(a,or!=0));
event!(godot_llvm_logic_right(a:Address)=>f.logic_right(a));
event!(godot_llvm_logic_end(dst:Address)=>f.logic_end(dst));

#[unsafe(no_mangle)]
extern "C" fn godot_llvm_finish_function(ptr: *mut Export) -> i32 {
    invoke(ptr, Export::finish_function)
}
#[unsafe(no_mangle)]
extern "C" fn godot_llvm_finish_script(ptr: *mut Export, path: *const c_char) -> i32 {
    invoke(ptr, |e| e.finish_script(&input(path)?))
}
#[unsafe(no_mangle)]
extern "C" fn godot_llvm_message(ptr: *const Export) -> *const c_char {
    unsafe { ptr.as_ref() }.map_or(c"null export".as_ptr(), |e| e.message.as_ptr())
}
#[unsafe(no_mangle)]
extern "C" fn godot_llvm_error_line(ptr: *const Export) -> u32 {
    unsafe { ptr.as_ref() }.map_or(0, |e| e.line)
}
#[unsafe(no_mangle)]
extern "C" fn godot_llvm_symbols(ptr: *const Export) -> *const c_char {
    unsafe { ptr.as_ref() }.map_or(c"".as_ptr(), |e| e.symbols.as_ptr())
}
#[unsafe(no_mangle)]
extern "C" fn godot_llvm_end_export(ptr: *mut Export) {
    if !ptr.is_null() {
        let _ = catch_unwind(AssertUnwindSafe(|| drop(unsafe { Box::from_raw(ptr) })));
    }
}

#[cfg(test)]
mod tests;
