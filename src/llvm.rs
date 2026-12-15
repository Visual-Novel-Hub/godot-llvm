//! LLVM C API operations not exposed as typed methods in Inkwell.
use crate::{Result, fatal};
use inkwell::{
    context::Context,
    llvm_sys::core::{LLVMConstFPFromBits, LLVMGetOrInsertFunction},
    module::Module,
    types::{AsTypeRef, FunctionType},
    values::{FloatValue, FunctionValue},
};

pub fn function<'c>(
    module: &Module<'c>,
    name: &str,
    ty: FunctionType<'c>,
) -> Result<FunctionValue<'c>> {
    // All declarations come from the exporter. LLVM uses a length-delimited
    // name and returns the existing function even if its signature differs.
    let fun = unsafe {
        FunctionValue::new(LLVMGetOrInsertFunction(
            module.as_mut_ptr(),
            name.as_ptr().cast(),
            name.len(),
            ty.as_type_ref(),
        ))
    }
    .ok_or_else(|| fatal(format!("invalid function {name}")))?;
    if fun.get_type() != ty {
        return Err(fatal(format!("inconsistent ABI for {name}")));
    }
    Ok(fun)
}

pub fn single(ctx: &Context, bits: u32) -> FloatValue<'_> {
    let word = u64::from(bits);
    unsafe { FloatValue::new(LLVMConstFPFromBits(ctx.f32_type().as_type_ref(), &word)) }
}

pub fn double(ctx: &Context, bits: u64) -> FloatValue<'_> {
    // One word for double. Keep signed zero and NaN payloads intact without
    // passing the literal through a host floating-point argument register.
    unsafe { FloatValue::new(LLVMConstFPFromBits(ctx.f64_type().as_type_ref(), &bits)) }
}
