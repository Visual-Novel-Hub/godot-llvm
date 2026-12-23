mod tail;
use crate::{Error, Result, unsupported};
use inkwell::{
    FloatPredicate as FP, IntPredicate as IP,
    attributes::{Attribute, AttributeLoc},
    basic_block::BasicBlock,
    builder::Builder,
    context::Context,
    intrinsics::Intrinsic,
    module::Module,
    types::{BasicMetadataTypeEnum, BasicType, BasicTypeEnum},
    values::{BasicValueEnum as Value, FunctionValue, IntValue, PointerValue},
};
use std::collections::HashMap;

// Tags follow Godot 4.8 and are checked in generator.cpp. Never accept a foreign integer as a Rust enum.
pub const BOOL: u32 = 1;
pub const INT: u32 = 2;
pub const FLOAT: u32 = 3;
pub const VECTOR2: u32 = 5;
pub const VECTOR3: u32 = 9;
pub const VECTOR4: u32 = 12;
pub const COLOR: u32 = 20;

// Only the ABI is compact. GDScript integer arithmetic keeps all 64 bits.
// Signedness is part of the ABI even though both types have the same IR.
pub const U8: u32 = 0x108;
const U16: u32 = 0x110;
const U32: u32 = 0x120;
const I8: u32 = 0x208;
const I16: u32 = 0x210;
const I32: u32 = 0x220;
const VARIANT_TAG: u32 = 0x308;

fn compact(tag: u32) -> bool {
    matches!(tag, U8 | U16 | U32 | I8 | I16 | I32 | VARIANT_TAG)
}

fn signed(tag: u32) -> bool {
    matches!(tag, I8 | I16 | I32)
}

pub(crate) fn lanes(tag: u32) -> Option<u32> {
    match tag {
        VECTOR2 => Some(2),
        VECTOR3 => Some(3),
        VECTOR4 | COLOR => Some(4),
        _ => None,
    }
}

const RECT2: u32 = 7;
const PLANE: u32 = 14;
const QUATERNION: u32 = 15;
const AABB: u32 = 16;
const BASIS: u32 = 17;

// Storage width does not imply vector arithmetic. In particular Quaternion
// multiplication and Transform3D multiplication are not component-wise.
pub(crate) fn width(tag: u32) -> Option<u32> {
    match tag {
        RECT2 | PLANE | QUATERNION => Some(4),
        AABB => Some(6),
        _ => lanes(tag).or_else(|| crate::math::transform_width(tag)),
    }
}

fn typed_array(tag: u32) -> bool {
    tag & !255 == 0x400
        && matches!(
            tag & 255,
            BOOL | INT | FLOAT | VECTOR2 | VECTOR3 | VECTOR4 | COLOR | RECT2 | PLANE | QUATERNION
        )
}

#[derive(Clone, Copy)]
struct ArrayView<'c> {
    tag: u32,
    data: PointerValue<'c>,
    count: IntValue<'c>,
    stride: Option<IntValue<'c>>,
}

fn packed(tag: u32) -> bool {
    matches!(tag, 29..=33 | 35..=38)
}

const MEMBER: u32 = 2;
const FIELD: u32 = 8;
const RECEIVER: u32 = 0x500;
const VOID: u32 = 0x501;

#[derive(Clone, Copy, Debug)]
#[repr(C)]
pub(crate) struct Field {
    pub base: u32,
    pub index: u32,
    pub script: u32,
    pub ty: u32,
}

pub const CONSTANT: u32 = 3;
pub const LOCAL: u32 = 4;
pub const PARAMETER: u32 = 5;
pub const TEMPORARY: u32 = 6;

#[derive(Clone, Copy, Debug)]
#[repr(C)]
pub struct Address {
    pub kind: u32,
    pub index: u32,
    pub ty: u32,
}

pub(crate) fn default_color(c: &Context) -> inkwell::values::VectorValue<'_> {
    let zero = c.f32_type().const_zero();
    inkwell::types::VectorType::const_vector(&[zero, zero, zero, c.f32_type().const_float(1.)])
}

fn initial(c: &Context, tag: u32) -> Result<Value<'_>> {
    Ok(if matches!(tag, COLOR | QUATERNION) {
        default_color(c).into()
    } else if let Some(n) = crate::math::transform_width(tag) {
        let diag = if n == 6 { &[0, 3][..] } else { &[0, 4, 8][..] };
        let values = (0..n)
            .map(|i| {
                c.f32_type()
                    .const_float(if diag.contains(&i) { 1. } else { 0. })
            })
            .collect::<Vec<_>>();
        inkwell::types::VectorType::const_vector(&values).into()
    } else {
        ty(c, tag, false)?.const_zero()
    })
}

pub(crate) fn ty(c: &Context, tag: u32, abi: bool) -> Result<BasicTypeEnum<'_>> {
    Ok(match tag {
        _ if abi && (packed(tag) || typed_array(tag) || tag == RECEIVER) => {
            c.ptr_type(Default::default()).into()
        }
        BOOL if abi => c.i32_type().into(),
        BOOL => c.bool_type().into(),
        INT => c.i64_type().into(),
        FLOAT => c.f64_type().into(),
        _ if compact(tag) => {
            if !abi {
                c.i64_type().into()
            } else {
                match tag & 255 {
                    8 => c.i8_type().into(),
                    16 => c.i16_type().into(),
                    _ => c.i32_type().into(),
                }
            }
        }
        _ if width(tag).is_some() && abi => c.ptr_type(Default::default()).into(),
        _ if width(tag).is_some() => c.f32_type().vec_type(width(tag).unwrap()).into(),
        _ => return unsupported("dynamic or unsupported type"),
    })
}

enum Flow<'c> {
    If {
        otherwise: Option<BasicBlock<'c>>,
        merge: BasicBlock<'c>,
    },
    Loop {
        check: BasicBlock<'c>,
        exit: BasicBlock<'c>,
        body: bool,
    },
    Logic {
        from: BasicBlock<'c>,
        merge: BasicBlock<'c>,
        left: IntValue<'c>,
        right: Option<IntValue<'c>>,
    },
}

#[derive(Clone, Copy)]
enum Slot<'c> {
    Literal(Value<'c>),
    Variable(PointerValue<'c>),
    Borrowed(PointerValue<'c>),
}

pub struct Function<'c> {
    pub module: Module<'c>,
    pub symbol: String,
    c: &'c Context,
    b: Builder<'c>,
    alloc: Builder<'c>,
    result: u32,
    params: Vec<Address>,
    tail: Option<tail::Tail<'c>>,
    pub guarded: bool,
    fields: Vec<Field>,
    pub(crate) declarations: HashMap<u32, crate::TypeInfo>,
    for_limit: Option<IntValue<'c>>,
    array_loop: Option<ArrayView<'c>>,
    arrays: HashMap<u32, ArrayView<'c>>,
    function: Option<FunctionValue<'c>>,
    slots: HashMap<(u32, u32), (u32, Slot<'c>)>,
    temps: Vec<u32>,
    flow: Vec<Flow<'c>>,
}

impl<'c> Function<'c> {
    pub fn new(c: &'c Context, module: Module<'c>, symbol: String, result: u32) -> Result<Self> {
        if packed(result) || typed_array(result) {
            return unsupported("packed return");
        }
        if result != VOID && ty(c, result, true).is_err() {
            return unsupported(format!("dynamic or unsupported result (tag {result})"));
        }
        Ok(Self {
            c,
            module,
            symbol,
            result,
            b: c.create_builder(),
            alloc: c.create_builder(),
            params: vec![],
            tail: None,
            guarded: false,
            fields: vec![],
            declarations: HashMap::new(),
            for_limit: None,
            array_loop: None,
            arrays: HashMap::new(),
            function: None,
            slots: HashMap::new(),
            temps: vec![],
            flow: vec![],
        })
    }

    pub(crate) fn fields(&mut self, fields: &[Field]) -> Result<()> {
        if self.function.is_some() || !self.fields.is_empty() {
            return unsupported("late field view");
        }
        for field in fields {
            if !matches!(field.base >> 28, 1 | MEMBER | CONSTANT | PARAMETER)
                || !(matches!(field.ty, BOOL | INT | FLOAT) || width(field.ty).is_some())
            {
                return unsupported("unsupported field");
            }
        }
        self.fields.extend_from_slice(fields);
        self.guarded = true;
        Ok(())
    }

    pub fn parameter(&mut self, mut a: Address) -> Result<()> {
        if self.function.is_some() || a.kind != PARAMETER {
            return unsupported("invalid parameter declaration");
        }
        let slot = PARAMETER << 28 | a.index;
        if let Some(info) = self.declarations.get(&slot)
            && info.kind == 4
            && info.script != 0
            && self.fields.iter().any(|field| field.base == slot)
        {
            if self
                .fields
                .iter()
                .any(|field| field.base == slot && field.script + 1 != info.script)
            {
                return unsupported("inconsistent receiver class");
            }
            // Only checked named accesses may consume the object. No slot is
            // created, so reassigning or escaping it rejects this candidate.
            a.ty = RECEIVER;
        }
        if ty(self.c, a.ty, true).is_err() {
            return unsupported(format!(
                "dynamic or unsupported parameter {} (tag {})",
                self.params.len() + 1,
                a.ty
            ));
        }
        self.guarded |= compact(a.ty);
        self.params.push(a);
        Ok(())
    }

    // Godot reports parameter declarations after write_start. Materialize the
    // LLVM prototype once, at the first event that can emit instructions.
    pub fn start(&mut self) -> Result<()> {
        if self.function.is_some() {
            return Ok(());
        }
        let mut params: Vec<BasicMetadataTypeEnum> = self
            .params
            .iter()
            .map(|p| ty(self.c, p.ty, true).map(Into::into))
            .collect::<Result<_>>()?;
        let indirect = width(self.result).is_some();
        let ptr = self.c.ptr_type(Default::default());
        if !self.fields.is_empty() {
            params.insert(0, ptr.into());
        }
        if indirect {
            params.insert(0, ptr.into());
        }
        let ft = if indirect || self.result == VOID {
            self.c.void_type().fn_type(&params, false)
        } else {
            ty(self.c, self.result, true)?.fn_type(&params, false)
        };
        let f = self.module.add_function(&self.symbol, ft, None);
        self.function = Some(f);
        self.b
            .position_at_end(self.c.append_basic_block(f, "entry"));
        let extend = |tag: u32, at| {
            if compact(tag) && (tag & 255) < 32 {
                let name = if signed(tag) { "signext" } else { "zeroext" };
                let kind = Attribute::get_named_enum_kind_id(name);
                f.add_attribute(at, self.c.create_enum_attribute(kind, 0));
            }
        };
        extend(self.result, AttributeLoc::Return);
        let mut offset = usize::from(indirect);
        if !self.fields.is_empty() {
            // A view of borrowed payloads, not the physical Godot class.
            // Two parameters can alias. Preserve ordinary load/store order.
            let view = self
                .c
                .struct_type(&vec![ptr.into(); self.fields.len()], false);
            let state = f.get_nth_param(offset as u32).unwrap().into_pointer_value();
            offset += 1;
            for (i, field) in self.fields.iter().enumerate() {
                let address = self
                    .b
                    .build_struct_gep(view, state, i as u32, "field.addr")?;
                let data = self
                    .b
                    .build_load(ptr, address, "field")?
                    .into_pointer_value();
                let key = if field.base >> 28 == MEMBER {
                    (MEMBER, field.index)
                } else {
                    (FIELD, i as u32)
                };
                self.slots.insert(key, (field.ty, Slot::Borrowed(data)));
            }
        }
        let params = std::mem::take(&mut self.params);
        for (i, (mut addr, mut value)) in params
            .iter()
            .copied()
            .zip(f.get_param_iter().skip(offset))
            .enumerate()
        {
            if addr.ty == RECEIVER {
                continue;
            }
            if packed(addr.ty) || typed_array(addr.ty) {
                let ptr = self.c.ptr_type(Default::default());
                let size = self.b.build_alloca(self.c.i64_type(), "size")?;
                let mut args = vec![value.into(), size.into()];
                let mut stride = None;
                let name = if typed_array(addr.ty) {
                    let step = self.b.build_alloca(self.c.i64_type(), "stride")?;
                    stride = Some(step);
                    args.push(step.into());
                    "godot_llvm_array_data"
                } else {
                    "godot_llvm_packed_data"
                };
                let fun = crate::llvm::function(
                    &self.module,
                    name,
                    ptr.fn_type(&vec![ptr.into(); args.len()], false),
                )?;
                let data = self
                    .b
                    .build_call(fun, &args, "data")?
                    .try_as_basic_value()
                    .unwrap_basic()
                    .into_pointer_value();
                let count = self
                    .b
                    .build_load(self.c.i64_type(), size, "count")?
                    .into_int_value();
                let stride = stride
                    .map(|ptr| {
                        self.b
                            .build_load(self.c.i64_type(), ptr, "step")
                            .map(|v| v.into_int_value())
                    })
                    .transpose()?;
                self.arrays.insert(
                    addr.index,
                    ArrayView {
                        tag: addr.ty,
                        data,
                        count,
                        stride,
                    },
                );
                continue;
            }
            if compact(addr.ty) {
                extend(addr.ty, AttributeLoc::Param((i + offset) as u32));
                let x = value.into_int_value();
                value = if signed(addr.ty) {
                    self.b.build_int_s_extend(x, self.c.i64_type(), "signed")?
                } else {
                    self.b
                        .build_int_z_extend(x, self.c.i64_type(), "unsigned")?
                }
                .into();
                addr.ty = INT;
            } else if width(addr.ty).is_some() {
                value = self.b.build_load(
                    ty(self.c, addr.ty, false)?,
                    value.into_pointer_value(),
                    "vector",
                )?;
                // Godot aligns Vector3 to real_t, not to an LLVM SIMD register.
                value
                    .into_vector_value()
                    .as_instruction()
                    .unwrap()
                    .set_alignment(4)
                    .map_err(crate::fatal)?;
            }
            if addr.ty == BOOL {
                value = self
                    .b
                    .build_int_compare(
                        IP::NE,
                        value.into_int_value(),
                        self.c.i32_type().const_zero(),
                        "bool",
                    )?
                    .into();
            }
            self.allocate(addr, value)?;
        }
        self.start_tail(&params)
    }

    fn allocate(&mut self, a: Address, initial: Value<'c>) -> Result<()> {
        let entry = self.function.unwrap().get_first_basic_block().unwrap();
        let ptr = entry_slot(&self.alloc, entry, ty(self.c, a.ty, false)?)?;
        self.slots
            .insert((a.kind, a.index), (a.ty, Slot::Variable(ptr)));
        self.b.build_store(ptr, initial)?;
        Ok(())
    }

    pub fn declare(&mut self, a: Address) -> Result<()> {
        if a.kind == TEMPORARY {
            self.temps.push(a.index)
        } else if a.kind != LOCAL {
            return unsupported("invalid variable declaration");
        }
        let value = initial(self.c, a.ty).map_err(|error| match error {
            Error::Unsupported(_) => {
                let kind = if a.kind == LOCAL {
                    "local"
                } else {
                    "temporary"
                };
                Error::Unsupported(format!(
                    "dynamic or unsupported {kind} {} (tag {})",
                    a.index, a.ty
                ))
            }
            error => error,
        })?;
        self.allocate(a, value)
    }

    pub fn pop(&mut self) -> Result<()> {
        // Godot returns a slot to its pool before the final set_named in
        // a compound assignment. Its value lives until the next declaration.
        self.temps
            .pop()
            .ok_or(Error::Unsupported("temporary stack underflow".into()))?;
        Ok(())
    }

    pub fn constant(&mut self, index: u32, tag: u32, bits: u64) -> Result<()> {
        let v = match tag {
            INT => self.c.i64_type().const_int(bits, false).into(),
            FLOAT => crate::llvm::double(self.c, bits).into(),
            BOOL => self
                .c
                .bool_type()
                .const_int(u64::from(bits != 0), false)
                .into(),
            // The frame retains other literals (including assertion messages).
            // A scalar read of one still rejects this specialization in slot().
            _ => return Ok(()),
        };
        self.slots
            .insert((CONSTANT, index), (tag, Slot::Literal(v)));
        Ok(())
    }

    pub fn vector_constant(&mut self, index: u32, tag: u32, value: Value<'c>) {
        self.slots
            .insert((CONSTANT, index), (tag, Slot::Literal(value)));
    }

    fn slot(&self, a: Address) -> Result<Slot<'c>> {
        match self.slots.get(&(a.kind, a.index)) {
            Some(&(tag, slot)) if tag == a.ty || (a.kind == CONSTANT && a.ty == 0) => Ok(slot),
            _ if a.kind == MEMBER => unsupported("unresolved script member"),
            _ => unsupported(format!("unknown address or type mismatch {a:?}")),
        }
    }

    fn load(&self, a: Address) -> Result<Value<'c>> {
        Ok(match self.slot(a)? {
            Slot::Literal(v) => v,
            Slot::Borrowed(ptr) if a.ty == BOOL => {
                let byte = self.c.i8_type();
                let raw = self.b.build_load(byte, ptr, "field.byte")?.into_int_value();
                self.b
                    .build_int_compare(IP::NE, raw, byte.const_zero(), "field.bool")?
                    .into()
            }
            Slot::Borrowed(ptr) => {
                let value = self
                    .b
                    .build_load(ty(self.c, a.ty, false)?, ptr, "field.value")?;
                if let Value::VectorValue(v) = value {
                    v.as_instruction()
                        .unwrap()
                        .set_alignment(4)
                        .map_err(crate::fatal)?;
                }
                value
            }
            Slot::Variable(ptr) => self.b.build_load(ty(self.c, a.ty, false)?, ptr, "v")?,
        })
    }

    fn condition(&self, a: Address) -> Result<IntValue<'c>> {
        let v = self.load(a)?;
        if v.get_type() != self.c.bool_type().into() {
            return unsupported("non-boolean condition");
        }
        Ok(v.into_int_value())
    }

    fn store(&self, a: Address, v: Value<'c>) -> Result<()> {
        let slot = self.slot(a)?;
        let (Slot::Variable(ptr) | Slot::Borrowed(ptr)) = slot else {
            return unsupported("assignment to constant");
        };
        if v.get_type() != ty(self.c, a.ty, false)? {
            return unsupported("implicit conversion");
        }
        let v = if matches!(slot, Slot::Borrowed(_)) && a.ty == BOOL {
            self.b
                .build_int_z_extend(v.into_int_value(), self.c.i8_type(), "field.byte")?
                .into()
        } else {
            v
        };
        let store = self.b.build_store(ptr, v)?;
        if matches!(slot, Slot::Borrowed(_)) && width(a.ty).is_some() {
            store.set_alignment(4).map_err(crate::fatal)?;
        }
        Ok(())
    }

    fn convert(&self, value: Value<'c>, to: u32) -> Result<Value<'c>> {
        if value.get_type() == ty(self.c, to, false)? {
            return Ok(value);
        }
        let i64t = self.c.i64_type();
        let f64t = self.c.f64_type();
        Ok(match (value, to) {
            (Value::IntValue(x), BOOL) => self
                .b
                .build_int_compare(IP::NE, x, i64t.const_zero(), "truth")?
                .into(),
            (Value::FloatValue(x), BOOL) => self
                .b
                .build_float_compare(FP::UNE, x, f64t.const_zero(), "truth")?
                .into(),
            (Value::IntValue(x), INT) => self.b.build_int_z_extend(x, i64t, "boolean")?.into(),
            (Value::IntValue(x), FLOAT) if x.get_type() == self.c.bool_type() => self
                .b
                .build_unsigned_int_to_float(x, f64t, "boolean")?
                .into(),
            (Value::IntValue(x), FLOAT) => {
                self.b.build_signed_int_to_float(x, f64t, "widen")?.into()
            }
            (Value::FloatValue(x), INT) => {
                crate::math::Math::new(self.c, &self.b, &self.module).truncate(x)?
            }
            _ => return unsupported("Variant conversion"),
        })
    }

    pub fn assign(&self, dst: Address, src: Address) -> Result<()> {
        self.store(dst, self.convert(self.load(src)?, dst.ty)?)
    }

    pub fn assertion(&self, test: Address, message: u32, line: u32) -> Result<()> {
        let condition = self.convert(self.load(test)?, BOOL)?.into_int_value();
        let (pass, fail) = (self.block("assert.pass"), self.block("assert.fail"));
        self.b.build_conditional_branch(condition, pass, fail)?;
        self.b.position_at_end(fail);
        let i = self.c.i32_type();
        let name = "godot_llvm_scalar_assert_failed";
        let report = crate::llvm::function(
            &self.module,
            name,
            self.c.void_type().fn_type(&[i.into(), i.into()], false),
        )?;
        self.b.build_call(
            report,
            &[
                i.const_int(message.into(), false).into(),
                i.const_int(line.into(), false).into(),
            ],
            "",
        )?;
        self.return_default()?;

        // This SSA predicate was evaluated exactly once. Only the successful
        // edge dominates the assumption. Release exports omit the entire AST node.
        self.b.position_at_end(pass);
        let assume = Intrinsic::find("llvm.assume")
            .and_then(|i| i.get_declaration(&self.module, &[]))
            .ok_or_else(|| crate::fatal("llvm.assume unavailable"))?;
        self.b.build_call(assume, &[condition.into()], "")?;
        Ok(())
    }
    pub fn zero(&self, dst: Address) -> Result<()> {
        self.store(dst, initial(self.c, dst.ty)?)
    }
    pub fn boolean(&self, dst: Address, v: bool) -> Result<()> {
        self.store(dst, self.c.bool_type().const_int(v.into(), false).into())
    }

    pub fn component(&self, vector: Address, lane: u32, scalar: Address, write: u32) -> Result<()> {
        let v = self.load(vector)?;
        let Value::VectorValue(v) = v else {
            return unsupported("non-vector property");
        };
        if lane >= v.get_type().get_size() {
            return unsupported("invalid vector component");
        }
        if let Some(count) = width(scalar.ty) {
            let stride = if vector.ty == BASIS { 3 } else { 1 };
            if lane + (count - 1) * stride >= v.get_type().get_size() {
                return unsupported("invalid aggregate field");
            }
            let index = |i: u32| self.c.i32_type().const_int(i.into(), false);
            if write != 0 {
                let input = self.load(scalar)?.into_vector_value();
                let mut out = v;
                for i in 0..count {
                    let x = self.b.build_extract_element(input, index(i), "lane")?;
                    out =
                        self.b
                            .build_insert_element(out, x, index(lane + i * stride), "update")?;
                }
                return self.store(vector, out.into());
            }
            let indices = (0..count)
                .map(|i| index(lane + i * stride))
                .collect::<Vec<_>>();
            let mask = inkwell::types::VectorType::const_vector(&indices);
            let result = self.b.build_shuffle_vector(v, v, mask, "part")?;
            return self.store(scalar, result.into());
        }
        let i = self.c.i32_type().const_int(lane.into(), false);
        if write != 0 {
            let value = real(self.c, &self.b, self.load(scalar)?)?;
            let result = self.b.build_insert_element(v, value, i, "update")?;
            self.store(vector, result.into())
        } else {
            let element = self
                .b
                .build_extract_element(v, i, "lane")?
                .into_float_value();
            let result = self
                .b
                .build_float_ext(element, self.c.f64_type(), "component")?;
            self.store(scalar, result.into())
        }
    }

    pub fn unary(&self, dst: Address, op: u32, a: Address) -> Result<()> {
        let math = crate::math::Math::new(self.c, &self.b, &self.module);
        self.store(dst, math.unary(op, a.ty, self.load(a)?)?)
    }

    pub fn binary(&self, dst: Address, op: u32, a: Address, b: Address) -> Result<()> {
        let math = crate::math::Math::new(self.c, &self.b, &self.module);
        let out = if op == 8
            && crate::math::transform_width(a.ty).is_some()
            && b.ty
                == if a.ty == crate::math::TRANSFORM2D {
                    VECTOR2
                } else {
                    VECTOR3
                } {
            math.transform(self.load(a)?, self.load(b)?)?
        } else {
            if [a.ty, b.ty]
                .iter()
                .any(|&t| width(t).is_some() && lanes(t).is_none())
            {
                return unsupported("aggregate operator");
            }
            math.binary(dst.ty, op, self.load(a)?, self.load(b)?, None)?
        };
        self.store(dst, out)
    }

    fn arguments(&self, args: &[Address]) -> Result<Vec<Value<'c>>> {
        args.iter().map(|&a| self.load(a)).collect()
    }

    pub fn direct(&self, dst: Address, name: &str, args: &[Address]) -> Result<()> {
        let values = self.arguments(args)?;
        self.store(
            dst,
            call_direct(self.c, &self.module, &self.b, name, dst.ty, &values)?,
        )
    }

    pub fn math(&self, dst: Address, method: bool, name: &str, args: &[Address]) -> Result<()> {
        let math = crate::math::Math::new(self.c, &self.b, &self.module);
        if method
            && matches!(name, "size" | "is_empty")
            && let [base] = args
            && base.kind == PARAMETER
            && let Some(view) = self.arrays.get(&base.index)
        {
            if name == "is_empty" {
                let empty = self.b.build_int_compare(
                    IP::EQ,
                    view.count,
                    self.c.i64_type().const_zero(),
                    "empty",
                )?;
                return self.store(dst, empty.into());
            }
            return self.store(dst, view.count.into());
        }
        let values = args
            .iter()
            .map(|&a| self.load(a))
            .collect::<Result<Vec<_>>>()?;
        let tags = args.iter().map(|a| a.ty).collect::<Vec<_>>();
        if crate::math::result(method, name, &tags).is_none() {
            return unsupported("dynamic math call");
        }
        self.store(
            dst,
            if method {
                math.vector(name, &values)?
            } else {
                math.utility(name, &values)?
            },
        )
    }

    // A zero-argument bool method (including a property getter) uses the
    // normal GDScript dispatcher. The bridge returns -1 on a failed call.
    pub fn call_self(&self, dst: Address, name: &str) -> Result<()> {
        if !self.arrays.is_empty() || !self.fields.is_empty() {
            return unsupported("callback with borrowed storage");
        }
        if dst.ty != BOOL {
            return unsupported("self call requires a bool result");
        }
        let i32t = self.c.i32_type();
        let ptr = self.c.ptr_type(Default::default());
        let bridge = crate::llvm::function(
            &self.module,
            "godot_llvm_dispatch_bool",
            i32t.fn_type(&[ptr.into()], false),
        )?;
        let name = self
            .b
            .build_global_string_ptr(name, "method")?
            .as_pointer_value();
        let result = self
            .b
            .build_call(bridge, &[name.into()], "call")?
            .try_as_basic_value()
            .unwrap_basic()
            .into_int_value();
        let ok = self
            .b
            .build_int_compare(IP::SGE, result, i32t.const_zero(), "ok")?;
        let (success, error) = (self.block("success"), self.block("error"));
        self.b.build_conditional_branch(ok, success, error)?;
        self.b.position_at_end(error);
        self.return_default()?;
        self.b.position_at_end(success);
        let value = self
            .b
            .build_int_compare(IP::NE, result, i32t.const_zero(), "bool")?;
        self.store(dst, value.into())
    }

    fn block(&self, name: &str) -> BasicBlock<'c> {
        self.c.append_basic_block(self.function.unwrap(), name)
    }
    fn current(&self) -> BasicBlock<'c> {
        self.b.get_insert_block().unwrap()
    }
    fn jump(&self, to: BasicBlock<'c>) -> Result<()> {
        if self.current().get_terminator().is_none() {
            self.b.build_unconditional_branch(to)?;
        }
        Ok(())
    }

    // Continue emitting unreachable source in a fresh block after a terminator.
    // This also permits well-formed structural events closing an outer scope.
    fn dead(&self) {
        self.b.position_at_end(self.block("dead"))
    }

    pub fn return_value(&self, a: Address) -> Result<()> {
        if self.result == VOID {
            self.b.build_return(None)?;
            self.dead();
            return Ok(());
        }
        let mut v = self.convert(self.load(a)?, self.result)?;
        if self.result == BOOL {
            v = self
                .b
                .build_int_z_extend(v.into_int_value(), self.c.i32_type(), "result")?
                .into();
        }
        if compact(self.result) {
            v = self
                .b
                .build_int_truncate(
                    v.into_int_value(),
                    ty(self.c, self.result, true)?.into_int_type(),
                    "discriminant",
                )?
                .into();
        }
        self.emit_return(v)?;
        self.dead();
        Ok(())
    }

    fn emit_return(&self, v: Value<'c>) -> Result<()> {
        if let Some(tail::Tail::Step { state, .. }) = &self.tail {
            self.b.build_store(*state, v)?;
            self.b
                .build_return(Some(&self.c.i32_type().const_all_ones()))?;
        } else if width(self.result).is_some() {
            let out = self
                .function
                .unwrap()
                .get_first_param()
                .unwrap()
                .into_pointer_value();
            self.b
                .build_store(out, v)?
                .set_alignment(4)
                .map_err(crate::fatal)?;
            self.b.build_return(None)?;
        } else {
            self.b.build_return(Some(&v))?;
        }
        Ok(())
    }

    fn return_default(&self) -> Result<()> {
        if self.result == VOID {
            self.b.build_return(None)?;
            return Ok(());
        }
        if width(self.result).is_some() {
            return self.emit_return(initial(self.c, self.result)?);
        }
        self.emit_return(ty(self.c, self.result, true)?.const_zero())
    }

    pub fn for_list(&mut self, list: Address) -> Result<()> {
        if list.kind == PARAMETER
            && let Some(&view) = self.arrays.get(&list.index)
        {
            self.for_limit = Some(view.count);
            self.array_loop = Some(view);
            return Ok(());
        }
        let limit = self.load(list)?;
        if limit.get_type() != self.c.i64_type().into() {
            return unsupported("non-integer iteration");
        }
        self.for_limit = Some(limit.into_int_value());
        Ok(())
    }

    pub fn for_body(&mut self, var: Address) -> Result<()> {
        let Some(limit) = self.for_limit.take() else {
            return unsupported("missing integer limit");
        };
        let (pre, check, body, exit) = (
            self.current(),
            self.block("next"),
            self.block("for"),
            self.block("exit"),
        );
        self.jump(check)?;
        self.b.position_at_end(check);
        let ty = self.c.i64_type();
        let counter = self.b.build_phi(ty, "counter")?;
        let i = counter.as_basic_value().into_int_value();
        let next = self.b.build_int_add(i, ty.const_int(1, false), "next")?;
        // Use a dedicated back edge so continue, break and reassignment of
        // the loop variable never change the hidden iteration counter.
        let advance = self.block("advance");
        counter.add_incoming(&[(&ty.const_zero(), pre), (&next, advance)]);
        let more = self.b.build_int_compare(IP::SLT, i, limit, "more")?;
        self.b.build_conditional_branch(more, body, exit)?;
        self.b.position_at_end(advance);
        self.jump(check)?;
        self.b.position_at_end(body);
        let value = if let Some(view) = self.array_loop.take() {
            self.array_element(view, i)?
        } else {
            i.into()
        };
        self.store(var, value)?;
        self.flow.push(Flow::Loop {
            check: advance,
            exit,
            body: true,
        });
        Ok(())
    }

    fn array_element(&self, view: ArrayView<'c>, i: IntValue<'c>) -> Result<Value<'c>> {
        let ArrayView {
            tag,
            data: ptr,
            stride: step,
            ..
        } = view;
        let ty = self.c.i64_type();
        let c = self.c;
        let (elem, stride): (BasicTypeEnum, u64) = match tag {
            t if typed_array(t) => (self::ty(c, t & 255, false)?, 0),
            29 => (c.i8_type().into(), 1),
            30 => (c.i32_type().into(), 4),
            31 => (c.i64_type().into(), 8),
            32 => (c.f32_type().into(), 4),
            33 => (c.f64_type().into(), 8),
            35 => (c.f32_type().vec_type(2).into(), 8),
            36 => (c.f32_type().vec_type(3).into(), 12),
            37 | 38 => (c.f32_type().vec_type(4).into(), 16),
            _ => return unsupported("packed type"),
        };
        // The unsigned byte offset is bounded by the backing allocation.
        // Vector3 occupies 12 bytes, unlike LLVM's padded vector stride.
        let offset = self.b.build_int_mul(
            i,
            step.unwrap_or_else(|| ty.const_int(stride, false)),
            "offset",
        )?;
        let at = unsafe { self.b.build_gep(c.i8_type(), ptr, &[offset], "element")? };
        let v = self.b.build_load(elem, at, "item")?;
        use inkwell::values::BasicValue;
        v.as_instruction_value()
            .unwrap()
            .set_alignment(if step.is_some() {
                4
            } else {
                stride.min(4) as u32
            })
            .map_err(crate::fatal)?;
        Ok(match tag {
            29 => self
                .b
                .build_int_z_extend(v.into_int_value(), ty, "byte")?
                .into(),
            30 => self
                .b
                .build_int_s_extend(v.into_int_value(), ty, "signed")?
                .into(),
            32 => self
                .b
                .build_float_ext(v.into_float_value(), c.f64_type(), "float")?
                .into(),
            _ => v,
        })
    }
    pub fn if_begin(&mut self, a: Address) -> Result<()> {
        let (yes, no, merge) = (self.block("then"), self.block("else"), self.block("merge"));
        self.b
            .build_conditional_branch(self.condition(a)?, yes, no)?;
        self.flow.push(Flow::If {
            otherwise: Some(no),
            merge,
        });
        self.b.position_at_end(yes);
        Ok(())
    }
    pub fn else_begin(&mut self) -> Result<()> {
        let Some(Flow::If {
            otherwise: Some(no),
            merge,
        }) = self.flow.pop()
        else {
            return unsupported("unexpected else");
        };
        self.jump(merge)?;
        self.b.position_at_end(no);
        self.flow.push(Flow::If {
            otherwise: None,
            merge,
        });
        Ok(())
    }
    pub fn if_end(&mut self) -> Result<()> {
        let Some(Flow::If { otherwise, merge }) = self.flow.pop() else {
            return unsupported("unexpected endif");
        };
        self.jump(merge)?;
        if let Some(no) = otherwise {
            self.b.position_at_end(no);
            self.jump(merge)?
        }
        self.b.position_at_end(merge);
        Ok(())
    }
    pub fn while_condition(&mut self) -> Result<()> {
        let check = self.block("check");
        self.jump(check)?;
        self.b.position_at_end(check);
        self.flow.push(Flow::Loop {
            check,
            exit: self.block("exit"),
            body: false,
        });
        Ok(())
    }
    pub fn while_body(&mut self, a: Address) -> Result<()> {
        let Some(Flow::Loop {
            check,
            exit,
            body: false,
        }) = self.flow.pop()
        else {
            return unsupported("unexpected while");
        };
        let body = self.block("body");
        self.b
            .build_conditional_branch(self.condition(a)?, body, exit)?;
        self.b.position_at_end(body);
        self.flow.push(Flow::Loop {
            check,
            exit,
            body: true,
        });
        Ok(())
    }
    pub fn while_end(&mut self) -> Result<()> {
        let Some(Flow::Loop {
            check,
            exit,
            body: true,
        }) = self.flow.pop()
        else {
            return unsupported("unexpected endwhile");
        };
        self.jump(check)?;
        self.b.position_at_end(exit);
        Ok(())
    }
    pub fn loop_jump(&self, again: bool) -> Result<()> {
        for frame in self.flow.iter().rev() {
            if let Flow::Loop {
                check,
                exit,
                body: true,
            } = frame
            {
                self.jump(if again { *check } else { *exit })?;
                self.dead();
                return Ok(());
            }
        }
        unsupported("break/continue outside loop")
    }
    pub fn logic_begin(&mut self, a: Address, or: bool) -> Result<()> {
        let left = self.condition(a)?;
        let (rhs, merge) = (self.block("rhs"), self.block("logic"));
        self.flow.push(Flow::Logic {
            from: self.current(),
            merge,
            left,
            right: None,
        });
        let (yes, no) = if or { (merge, rhs) } else { (rhs, merge) };
        self.b.build_conditional_branch(left, yes, no)?;
        self.b.position_at_end(rhs);
        Ok(())
    }
    pub fn logic_right(&mut self, a: Address) -> Result<()> {
        let v = self.condition(a)?;
        let Some(Flow::Logic { right, .. }) = self.flow.last_mut() else {
            return unsupported("missing left operand");
        };
        *right = Some(v);
        Ok(())
    }
    pub fn logic_end(&mut self, dst: Address) -> Result<()> {
        let Some(Flow::Logic {
            from,
            merge,
            left,
            right: Some(right),
        }) = self.flow.pop()
        else {
            return unsupported("missing right operand");
        };
        let rhs = self.current();
        self.jump(merge)?;
        self.b.position_at_end(merge);
        let phi = self.b.build_phi(self.c.bool_type(), "logic")?;
        phi.add_incoming(&[(&left, from), (&right, rhs)]);
        self.store(dst, phi.as_basic_value())
    }

    pub fn finish(&mut self) -> Result<()> {
        if !self.flow.is_empty() || self.function.is_none() {
            return unsupported("incomplete function");
        }
        // Godot supplies the declared type's default on fallthrough.
        if self.current().get_terminator().is_none() {
            self.return_default()?;
        }
        self.module.verify()?;
        Ok(())
    }
}

pub(crate) fn entry_slot<'c>(
    alloc: &Builder<'c>,
    entry: BasicBlock<'c>,
    ty: BasicTypeEnum<'c>,
) -> Result<PointerValue<'c>> {
    if let Some(first) = entry.get_first_instruction() {
        alloc.position_before(&first);
    } else {
        alloc.position_at_end(entry);
    }
    Ok(alloc.build_alloca(ty, "slot")?)
}

pub(crate) fn call_direct<'c>(
    c: &'c Context,
    module: &Module<'c>,
    b: &Builder<'c>,
    name: &str,
    result: u32,
    args: &[Value<'c>],
) -> Result<Value<'c>> {
    // Match Function::start and emit_return. Keep aggregate copies in the
    // entry block even for calls in loops. Inlining lets SROA remove them.
    let slot = |ty: BasicTypeEnum<'c>| -> Result<PointerValue<'c>> {
        let caller = b.get_insert_block().unwrap().get_parent().unwrap();
        entry_slot(
            &c.create_builder(),
            caller.get_first_basic_block().unwrap(),
            ty,
        )
    };
    let mut operands = Vec::with_capacity(args.len() + 1);
    let output = if width(result).is_some() {
        let ptr = slot(ty(c, result, false)?)?;
        operands.push(Value::from(ptr));
        Some(ptr)
    } else {
        None
    };
    for &arg in args {
        operands.push(match arg {
            Value::VectorValue(v) => {
                let ptr = slot(v.get_type().into())?;
                b.build_store(ptr, v)?;
                ptr.into()
            }
            Value::IntValue(v) if v.get_type() == c.bool_type() => {
                b.build_int_z_extend(v, c.i32_type(), "direct.bool")?.into()
            }
            _ => arg,
        });
    }
    let params = operands
        .iter()
        .map(|a| a.get_type().into())
        .collect::<Vec<_>>();
    let ft = if output.is_some() {
        c.void_type().fn_type(&params, false)
    } else {
        ty(c, result, true)?.fn_type(&params, false)
    };
    let fun = crate::llvm::function(module, name, ft)?;
    let args = operands.into_iter().map(Into::into).collect::<Vec<_>>();
    let call = b.build_call(fun, &args, "direct")?;
    if let Some(ptr) = output {
        return Ok(b.build_load(ty(c, result, false)?, ptr, "direct.result")?);
    }
    let value = call.try_as_basic_value().unwrap_basic();
    if result == BOOL {
        return Ok(b
            .build_int_compare(
                IP::NE,
                value.into_int_value(),
                c.i32_type().const_zero(),
                "direct.test",
            )?
            .into());
    }
    Ok(value)
}

pub(crate) fn real<'c>(
    c: &'c Context,
    b: &Builder<'c>,
    value: Value<'c>,
) -> Result<inkwell::values::FloatValue<'c>> {
    Ok(match value {
        Value::IntValue(i) if i.get_type() == c.i64_type() => {
            b.build_signed_int_to_float(i, c.f32_type(), "real")?
        }
        Value::FloatValue(f) => b.build_float_trunc(f, c.f32_type(), "real")?,
        _ => return unsupported("non-numeric vector component"),
    })
}

pub(crate) fn vector_binary<'c>(
    c: &'c Context,
    b: &Builder<'c>,
    tag: u32,
    op: u32,
    x: Value<'c>,
    y: Value<'c>,
) -> Result<Value<'c>> {
    let Some(n) = lanes(tag) else {
        return unsupported("vector result type");
    };
    let vt = c.f32_type().vec_type(n);
    let operand = |v: Value<'c>, scale: bool| -> Result<_> {
        if v.get_type() == vt.into() {
            return Ok(v.into_vector_value());
        }
        if !scale {
            return unsupported("incompatible vector operands");
        }
        let scalar = real(c, b, v)?;
        let first =
            b.build_insert_element(vt.get_undef(), scalar, c.i32_type().const_zero(), "first")?;
        Ok(b.build_shuffle_vector(
            first,
            vt.get_undef(),
            c.i32_type().vec_type(n).const_zero(),
            "splat",
        )?)
    };
    let a = operand(x, op == 8)?;
    let rhs = operand(y, op == 8 || op == 9)?;
    let value = match op {
        6 => b.build_float_add(a, rhs, "add")?,
        7 => b.build_float_sub(a, rhs, "sub")?,
        8 => b.build_float_mul(a, rhs, "mul")?,
        9 => b.build_float_div(a, rhs, "div")?,
        _ => return unsupported("vector operator"),
    };
    Ok(value.into())
}
