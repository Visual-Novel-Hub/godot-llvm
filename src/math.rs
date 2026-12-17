//! Shared operations on unpacked LLVM values in both calling conventions.
use crate::{
    Result, fatal,
    function::{BOOL, COLOR, FLOAT, INT, VECTOR2, VECTOR3, lanes, vector_binary},
    unsupported,
};
use inkwell::{
    FloatPredicate as FP, IntPredicate as IP,
    basic_block::BasicBlock,
    builder::Builder,
    context::Context,
    intrinsics::Intrinsic,
    module::Module,
    values::{BasicValueEnum as Value, FloatValue},
};

pub const TRANSFORM2D: u32 = 11;
const BASIS: u32 = 17;
const TRANSFORM3D: u32 = 18;

pub fn transform_width(tag: u32) -> Option<u32> {
    match tag {
        TRANSFORM2D => Some(6),
        BASIS => Some(9),
        TRANSFORM3D => Some(12),
        _ => None,
    }
}

pub fn result(method: bool, name: &str, tags: &[u32]) -> Option<u32> {
    if method {
        let &first = tags.first()?;
        lanes(first)?;
        return match (name, tags) {
            ("lerp", [a, b, FLOAT]) if a == b => Some(first),
            ("clamp", [a, b, c]) if a == b && b == c => Some(first),
            ("inverted" | "clamp", [COLOR])
            | ("clamp", [COLOR, COLOR])
            | ("lightened" | "darkened", [COLOR, FLOAT]) => Some(COLOR),
            ("get_luminance", [COLOR]) => Some(FLOAT),
            _ if first == COLOR => None,
            ("min" | "max", [a, b]) if a == b => Some(first),
            ("minf" | "maxf", [_, FLOAT]) | ("clampf", [_, FLOAT, FLOAT]) => Some(first),
            ("cross", [VECTOR2, VECTOR2]) => Some(FLOAT),
            ("cross", [VECTOR3, VECTOR3]) => Some(VECTOR3),
            ("abs" | "ceil" | "floor" | "round", [_]) => Some(first),
            ("normalized", [_]) => Some(first),
            ("direction_to", [a, b]) if a == b => Some(first),
            ("move_toward", [a, b, FLOAT]) if a == b && lanes(first)? <= 3 => Some(first),
            ("length" | "length_squared", [_]) => Some(FLOAT),
            ("dot" | "distance_to" | "distance_squared_to", [a, b]) if a == b => Some(FLOAT),
            _ => None,
        };
    }
    if tags.iter().any(|t| !matches!(*t, INT | FLOAT)) {
        return None;
    }
    let ints = tags.iter().all(|&t| t == INT);
    match (name, tags.len()) {
        ("floori" | "ceili" | "roundi", 1) => Some(INT),
        ("abs" | "sign" | "floor" | "ceil" | "round", 1) => Some(tags[0]),
        ("min" | "max", 2..) | ("clamp", 3) if tags.iter().all(|&t| t == tags[0]) => Some(tags[0]),
        ("absi" | "signi", 1) | ("mini" | "maxi", 2) | ("clampi", 3) if ints => Some(INT),
        ("is_nan" | "is_inf" | "is_finite", 1) => Some(BOOL),
        (
            "absf" | "signf" | "floorf" | "ceilf" | "roundf" | "deg_to_rad" | "rad_to_deg" | "sqrt"
            | "sin" | "cos" | "tan" | "sinh" | "cosh" | "tanh" | "asin" | "acos" | "atan" | "exp"
            | "log",
            1,
        )
        | ("minf" | "maxf" | "pow" | "fmod" | "atan2", 2)
        | ("clampf" | "lerpf" | "inverse_lerp" | "move_toward", 3) => Some(FLOAT),
        _ => None,
    }
}

pub struct Math<'a, 'c> {
    c: &'c Context,
    b: &'a Builder<'c>,
    module: &'a Module<'c>,
}
impl<'a, 'c> Math<'a, 'c> {
    pub fn new(c: &'c Context, b: &'a Builder<'c>, module: &'a Module<'c>) -> Self {
        Self { c, b, module }
    }
    fn float(&self, x: Value<'c>) -> Result<FloatValue<'c>> {
        match x {
            Value::IntValue(v) if v.get_type() == self.c.i64_type() => Ok(self
                .b
                .build_signed_int_to_float(v, self.c.f64_type(), "widen")?),
            Value::FloatValue(v) => Ok(v),
            _ => unsupported("expected scalar number"),
        }
    }

    pub fn truncate(&self, x: FloatValue<'c>) -> Result<Value<'c>> {
        let i64t = self.c.i64_type();
        let f64t = self.c.f64_type();
        let fun = self.b.get_insert_block().unwrap().get_parent().unwrap();
        let block = |name| self.c.append_basic_block(fun, name);
        // fptosi is poison for NaN, infinity and out-of-range values.
        // Keep those cases on the target engine's conversion path.
        let lo =
            self.b
                .build_float_compare(FP::OGE, x, f64t.const_float(i64::MIN as f64), "minimum")?;
        let hi = self.b.build_float_compare(
            FP::OLT,
            x,
            f64t.const_float(-(i64::MIN as f64)),
            "limit",
        )?;
        let (fast, slow, join) = (block("truncate"), block("engine"), block("converted"));
        self.b
            .build_conditional_branch(self.b.build_and(lo, hi, "in.range")?, fast, slow)?;
        self.b.position_at_end(fast);
        let normal = self.b.build_float_to_signed_int(x, i64t, "narrow")?;
        self.b.build_unconditional_branch(join)?;
        self.b.position_at_end(slow);
        let name = "godot_llvm_float_to_int";
        let fun = crate::llvm::function(self.module, name, i64t.fn_type(&[f64t.into()], false))?;
        let special = self
            .b
            .build_call(fun, &[x.into()], "special")?
            .try_as_basic_value()
            .unwrap_basic();
        self.b.build_unconditional_branch(join)?;
        self.b.position_at_end(join);
        let result = self.b.build_phi(i64t, "integer")?;
        result.add_incoming(&[(&normal, fast), (&special, slow)]);
        Ok(result.as_basic_value())
    }

    pub fn unary(&self, op: u32, tag: u32, v: Value<'c>) -> Result<Value<'c>> {
        Ok(match (op, tag) {
            (10, INT) => self.b.build_int_neg(v.into_int_value(), "neg")?.into(),
            (10, FLOAT) => self.b.build_float_neg(v.into_float_value(), "neg")?.into(),
            (10, COLOR) => {
                // Godot unary minus inverts all four channels, including alpha.
                let one = inkwell::types::VectorType::const_vector(
                    &[self.c.f32_type().const_float(1.); 4],
                );
                self.b
                    .build_float_sub(one, v.into_vector_value(), "negative_color")?
                    .into()
            }
            (10, t) if lanes(t).is_some() => {
                self.b.build_float_neg(v.into_vector_value(), "neg")?.into()
            }
            (11, INT | FLOAT) => v,
            (19, INT) | (23, BOOL) => self.b.build_not(v.into_int_value(), "not")?.into(),
            _ => return unsupported(format!("unary operator {op}")),
        })
    }

    pub fn binary(
        &self,
        tag: u32,
        op: u32,
        mut x: Value<'c>,
        mut y: Value<'c>,
        slow: Option<BasicBlock<'c>>,
    ) -> Result<Value<'c>> {
        if x.is_vector_value() || y.is_vector_value() {
            return vector_binary(self.c, self.b, tag, op, x, y);
        }
        if op == 13 {
            let power = self.utility("pow", &[x, y])?;
            return if x.is_int_value() && y.is_int_value() {
                self.truncate(power.into_float_value())
            } else {
                Ok(power)
            };
        }
        if x.get_type() != y.get_type() {
            let int = self.c.i64_type().into();
            let float = self.c.f64_type().into();
            if x.get_type() == int && y.get_type() == float {
                x = self.float(x)?.into();
            } else if x.get_type() == float && y.get_type() == int {
                y = self.float(y)?.into();
            } else {
                return unsupported("mixed operand types");
            }
        }
        let out: Value = match (x, y) {
            (Value::IntValue(x), Value::IntValue(y)) => {
                let boolean = x.get_type() == self.c.bool_type();
                match op {
                    0..=5 if !boolean || op <= 1 => {
                        let pred =
                            [IP::EQ, IP::NE, IP::SLT, IP::SLE, IP::SGT, IP::SGE][op as usize];
                        self.b.build_int_compare(pred, x, y, "cmp")?.into()
                    }
                    6 if !boolean => self.b.build_int_add(x, y, "add")?.into(),
                    7 if !boolean => self.b.build_int_sub(x, y, "sub")?.into(),
                    8 if !boolean => self.b.build_int_mul(x, y, "mul")?.into(),
                    16 if !boolean => self.b.build_and(x, y, "and")?.into(),
                    17 if !boolean => self.b.build_or(x, y, "or")?.into(),
                    18 if !boolean => self.b.build_xor(x, y, "xor")?.into(),
                    20 if boolean => self.b.build_and(x, y, "and")?.into(),
                    21 if boolean => self.b.build_or(x, y, "or")?.into(),
                    22 if boolean => self.b.build_xor(x, y, "xor")?.into(),
                    9 | 12 | 14 | 15 if !boolean => {
                        // Use constants directly, or guard dynamic operands
                        // when the frame provides an error path.
                        match (op, y.get_sign_extended_constant()) {
                            // Godot wraps MIN / -1. LLVM sdiv/srem would be poison.
                            (9, Some(-1)) => self.b.build_int_neg(x, "neg")?.into(),
                            (12, Some(-1)) => x.get_type().const_zero().into(),
                            (9, Some(n)) if n != 0 => {
                                self.b.build_int_signed_div(x, y, "div")?.into()
                            }
                            (12, Some(n)) if n != 0 => {
                                self.b.build_int_signed_rem(x, y, "rem")?.into()
                            }
                            (14, Some(0..=63)) => self.b.build_left_shift(x, y, "shl")?.into(),
                            (15, Some(0..=63)) => {
                                self.b.build_right_shift(x, y, true, "ashr")?.into()
                            }
                            _ => {
                                let Some(slow) = slow else {
                                    return unsupported("requires checked frame arithmetic");
                                };
                                // Branch before the instruction. A failed guard runs the
                                // original helper, including MIN / -1 and diagnostics.
                                let ok = if op == 9 || op == 12 {
                                    let nz = self.b.build_int_compare(
                                        IP::NE,
                                        y,
                                        y.get_type().const_zero(),
                                        "nonzero",
                                    )?;
                                    let safe = self.b.build_int_compare(
                                        IP::NE,
                                        y,
                                        y.get_type().const_all_ones(),
                                        "not.minus.one",
                                    )?;
                                    self.b.build_and(nz, safe, "divisor")?
                                } else {
                                    self.b.build_int_compare(
                                        IP::ULT,
                                        y,
                                        y.get_type().const_int(64, false),
                                        "shift.count",
                                    )?
                                };
                                let next = self
                                    .c
                                    .append_basic_block(slow.get_parent().unwrap(), "checked");
                                self.b.build_conditional_branch(ok, next, slow)?;
                                self.b.position_at_end(next);
                                match op {
                                    9 => self.b.build_int_signed_div(x, y, "div")?.into(),
                                    12 => self.b.build_int_signed_rem(x, y, "rem")?.into(),
                                    14 => self.b.build_left_shift(x, y, "shl")?.into(),
                                    _ => self.b.build_right_shift(x, y, true, "ashr")?.into(),
                                }
                            }
                        }
                    }
                    _ => return unsupported(format!("integer/boolean operator {op}")),
                }
            }
            (Value::FloatValue(x), Value::FloatValue(y)) => match op {
                0..=5 => {
                    let pred = [FP::OEQ, FP::UNE, FP::OLT, FP::OLE, FP::OGT, FP::OGE][op as usize];
                    self.b.build_float_compare(pred, x, y, "cmp")?.into()
                }
                6 => self.b.build_float_add(x, y, "add")?.into(),
                7 => self.b.build_float_sub(x, y, "sub")?.into(),
                8 => self.b.build_float_mul(x, y, "mul")?.into(),
                9 => self.b.build_float_div(x, y, "div")?.into(),
                _ => return unsupported(format!("float operator {op}")),
            },
            _ => return unsupported("non-scalar operation"),
        };
        Ok(out)
    }
    fn intrinsic(
        &self,
        name: &str,
        x: FloatValue<'c>,
        y: Option<FloatValue<'c>>,
    ) -> Result<FloatValue<'c>> {
        let fun = Intrinsic::find(name)
            .and_then(|i| i.get_declaration(self.module, &[x.get_type().into()]))
            .ok_or_else(|| fatal(format!("{name} unavailable")))?;
        let mut args = vec![x.into()];
        if let Some(y) = y {
            args.push(y.into());
        }
        Ok(self
            .b
            .build_call(fun, &args, "math")?
            .try_as_basic_value()
            .unwrap_basic()
            .into_float_value())
    }

    pub fn utility(&self, name: &str, args: &[Value<'c>]) -> Result<Value<'c>> {
        let b = self.b;
        // Generic utilities preserve the selected operand's type. min/max
        // keep the first argument on ties, unlike the typed pair functions.
        if matches!(name, "min" | "max" | "clamp") {
            let mut selected = args[0];
            for (i, &other) in args[1..].iter().enumerate() {
                let less = name == "max" || (name == "clamp" && i == 0);
                let cmp = self.binary(BOOL, if less { 2 } else { 4 }, selected, other, None)?;
                selected = b.build_select(cmp.into_int_value(), other, selected, "selected")?;
            }
            return Ok(selected);
        }
        let integer = args[0].is_int_value();
        let name = match name {
            "abs" if integer => "absi",
            "abs" => "absf",
            "sign" if integer => "signi",
            "sign" => "signf",
            "floor" | "round" | "ceil" if integer => return Ok(args[0]),
            "floor" => "floorf",
            "ceil" => "ceilf",
            "round" => "roundf",
            _ => name,
        };
        if matches!(name, "mini" | "maxi" | "clampi" | "absi" | "signi") {
            let t = self.c.i64_type();
            let x = args[0].into_int_value();
            let lt = |y| b.build_int_compare(IP::SLT, x, y, "lt");
            let gt = |y| b.build_int_compare(IP::SGT, x, y, "gt");
            let zero = t.const_zero();
            return Ok(match name {
                "absi" => b.build_select(lt(zero)?, b.build_int_neg(x, "neg")?, x, "abs")?,
                "signi" => b.build_select(
                    gt(zero)?,
                    t.const_int(1, false),
                    b.build_select(lt(zero)?, t.const_all_ones(), zero, "negative")?
                        .into_int_value(),
                    "sign",
                )?,
                _ => {
                    let y = args[1].into_int_value();
                    if name == "clampi" {
                        let z = args[2].into_int_value();
                        let upper = b.build_select(gt(z)?, z, x, "upper")?.into_int_value();
                        b.build_select(lt(y)?, y, upper, "clamp")?
                    } else {
                        b.build_select(
                            if name == "mini" { lt(y)? } else { gt(y)? },
                            x,
                            y,
                            "extreme",
                        )?
                    }
                }
            });
        }
        let t = self.c.f64_type();
        let k = |v| t.const_float(v);
        let x = self.float(args[0])?;
        let sign = |v| -> Result<FloatValue<'c>> {
            let positive = b.build_float_compare(FP::OGT, v, k(0.), "positive")?;
            let negative = b.build_float_compare(FP::OLT, v, k(0.), "negative")?;
            let lo = b
                .build_select(negative, k(-1.), k(0.), "lo")?
                .into_float_value();
            Ok(b.build_select(positive, k(1.), lo, "sign")?
                .into_float_value())
        };
        let clamp = |lo, hi| -> Result<FloatValue<'c>> {
            let upper = b
                .build_select(b.build_float_compare(FP::OGT, x, hi, "gt")?, hi, x, "upper")?
                .into_float_value();
            Ok(b.build_select(
                b.build_float_compare(FP::OLT, x, lo, "lt")?,
                lo,
                upper,
                "clamp",
            )?
            .into_float_value())
        };
        let unary = |op| self.intrinsic(op, x, None);
        Ok(match name {
            "absf" => unary("llvm.fabs")?.into(),
            "signf" => sign(x)?.into(),
            "floori" => self.truncate(unary("llvm.floor")?)?,
            "ceili" => self.truncate(unary("llvm.ceil")?)?,
            "roundi" => self.truncate(unary("llvm.round")?)?,
            "floorf" => unary("llvm.floor")?.into(),
            "ceilf" => unary("llvm.ceil")?.into(),
            "roundf" => unary("llvm.round")?.into(),
            "sqrt" | "sin" | "cos" | "tan" | "sinh" | "cosh" | "tanh" | "atan" | "log" | "exp" => {
                unary(&format!("llvm.{name}"))?.into()
            }
            "asin" | "acos" => self
                .intrinsic(&format!("llvm.{name}"), clamp(k(-1.), k(1.))?, None)?
                .into(),
            "deg_to_rad" | "rad_to_deg" => {
                let factor = if name == "deg_to_rad" {
                    std::f64::consts::PI / 180.
                } else {
                    180. / std::f64::consts::PI
                };
                b.build_float_mul(x, k(factor), "angle")?.into()
            }
            "is_nan" => b.build_float_compare(FP::UNO, x, x, "nan")?.into(),
            "is_inf" | "is_finite" => b
                .build_float_compare(
                    if name == "is_inf" { FP::OEQ } else { FP::OLT },
                    unary("llvm.fabs")?,
                    k(f64::INFINITY),
                    "class",
                )?
                .into(),
            _ => {
                let y = self.float(args[1])?;
                match name {
                    "minf" | "maxf" => b.build_select(
                        b.build_float_compare(
                            if name == "minf" { FP::OLT } else { FP::OGT },
                            x,
                            y,
                            "cmp",
                        )?,
                        x,
                        y,
                        "extreme",
                    )?,
                    "pow" | "atan2" => self.intrinsic(&format!("llvm.{name}"), x, Some(y))?.into(),
                    "fmod" => b.build_float_rem(x, y, "fmod")?.into(),
                    _ => {
                        let z = self.float(args[2])?;
                        let delta = b.build_float_sub(y, x, "delta")?;
                        match name {
                            "clampf" => clamp(y, z)?.into(),
                            "lerpf" => b
                                .build_float_add(
                                    x,
                                    b.build_float_mul(delta, z, "weighted")?,
                                    "lerp",
                                )?
                                .into(),
                            "inverse_lerp" => b
                                .build_float_div(
                                    b.build_float_sub(z, x, "offset")?,
                                    delta,
                                    "fraction",
                                )?
                                .into(),
                            "move_toward" => {
                                let close = b.build_float_compare(
                                    FP::OLE,
                                    self.intrinsic("llvm.fabs", delta, None)?,
                                    z,
                                    "close",
                                )?;
                                let moved = b.build_float_add(
                                    x,
                                    b.build_float_mul(sign(delta)?, z, "step")?,
                                    "moved",
                                )?;
                                b.build_select(close, y, moved, "move")?
                            }
                            _ => return unsupported("utility"),
                        }
                    }
                }
            }
        })
    }

    pub fn transform(&self, matrix: Value<'c>, point: Value<'c>) -> Result<Value<'c>> {
        let m = matrix.into_vector_value();
        let p = point.into_vector_value();
        let n = p.get_type().get_size();
        let b = self.b;
        let mask = |indices: Vec<u32>| {
            let indices = indices
                .into_iter()
                .map(|i| self.c.i32_type().const_int(i.into(), false))
                .collect::<Vec<_>>();
            inkwell::types::VectorType::const_vector(&indices)
        };
        let column = |j| -> Result<_> {
            let indices = (0..n)
                .map(|i| if n == 2 { j * n + i } else { i * n + j })
                .collect();
            let col = b.build_shuffle_vector(m, m, mask(indices), "column")?;
            let factor = b.build_shuffle_vector(p, p, mask(vec![j; n as usize]), "factor")?;
            Ok(b.build_float_mul(col, factor, "scaled")?)
        };
        let mut sum = column(0)?;
        for j in 1..n {
            sum = b.build_float_add(sum, column(j)?, "transform")?;
        }
        if m.get_type().get_size() > n * n {
            let origin =
                b.build_shuffle_vector(m, m, mask((n * n..n * n + n).collect()), "origin")?;
            sum = b.build_float_add(sum, origin, "translated")?;
        }
        Ok(sum.into())
    }

    pub fn vector(&self, name: &str, args: &[Value<'c>]) -> Result<Value<'c>> {
        let b = self.b;
        let x = args[0].into_vector_value();
        let vt = x.get_type();
        let splat = |value: FloatValue<'c>| -> Result<_> {
            let first = b.build_insert_element(
                vt.get_undef(),
                value,
                self.c.i32_type().const_zero(),
                "first",
            )?;
            Ok(b.build_shuffle_vector(
                first,
                first,
                self.c.i32_type().vec_type(vt.get_size()).const_zero(),
                "splat",
            )?)
        };
        let t = self.c.f32_type();
        let scalar = |i: usize| b.build_float_trunc(args[i].into_float_value(), t, "real");
        let index = |i| self.c.i32_type().const_int(i, false);
        match name {
            "lerp" => {
                let delta = b.build_float_sub(args[1].into_vector_value(), x, "delta")?;
                let step = b.build_float_mul(delta, splat(scalar(2)?)?, "step")?;
                return Ok(b.build_float_add(x, step, "lerp")?.into());
            }
            "inverted" | "lightened" | "darkened" => {
                let one = splat(t.const_float(1.))?;
                let rgb = match name {
                    "darkened" => {
                        let amount = b.build_float_sub(t.const_float(1.), scalar(1)?, "scale")?;
                        b.build_float_mul(x, splat(amount)?, "darkened")?
                    }
                    "lightened" => {
                        let room = b.build_float_sub(one, x, "room")?;
                        let step = b.build_float_mul(room, splat(scalar(1)?)?, "step")?;
                        b.build_float_add(x, step, "lightened")?
                    }
                    _ => b.build_float_sub(one, x, "inverted")?,
                };
                let alpha = b.build_extract_element(x, index(3), "alpha")?;
                return Ok(b.build_insert_element(rgb, alpha, index(3), "rgba")?.into());
            }
            "get_luminance" => {
                let weights = inkwell::types::VectorType::const_vector(
                    &[0.2126, 0.7152, 0.0722, 0.0].map(|w| t.const_float(w)),
                );
                let rgb = b.build_float_mul(x, weights, "weighted")?;
                let channel = |i| {
                    b.build_extract_element(rgb, index(i), "channel")
                        .map(|v| v.into_float_value())
                };
                let rg = b.build_float_add(channel(0)?, channel(1)?, "rg")?;
                let luma = b.build_float_add(rg, channel(2)?, "luma")?;
                return Ok(b.build_float_ext(luma, self.c.f64_type(), "scalar")?.into());
            }
            "clamp" | "clampf" | "min" | "max" | "minf" | "maxf" => {
                let operand = |i: usize, default: f64| -> Result<_> {
                    match args.get(i) {
                        None => splat(t.const_float(default)),
                        Some(Value::VectorValue(v)) => Ok(*v),
                        Some(_) => splat(scalar(i)?),
                    }
                };
                let lo = operand(1, 0.)?;
                if name.starts_with("clamp") {
                    let hi = operand(2, 1.)?;
                    let upper = b
                        .build_select(
                            b.build_float_compare(FP::OGT, x, hi, "above")?,
                            hi,
                            x,
                            "upper",
                        )?
                        .into_vector_value();
                    return Ok(b.build_select(
                        b.build_float_compare(FP::OLT, x, lo, "below")?,
                        lo,
                        upper,
                        "clamp",
                    )?);
                }
                let cmp = if name.starts_with("min") {
                    FP::OLT
                } else {
                    FP::OGT
                };
                return Ok(b.build_select(
                    b.build_float_compare(cmp, x, lo, "select_lane")?,
                    x,
                    lo,
                    "extrema",
                )?);
            }
            "abs" | "ceil" | "floor" | "round" => {
                let op = if name == "abs" { "fabs" } else { name };
                let fun = Intrinsic::find(&format!("llvm.{op}"))
                    .and_then(|i| i.get_declaration(self.module, &[vt.into()]))
                    .ok_or_else(|| fatal(format!("{name} unavailable")))?;
                return Ok(b
                    .build_call(fun, &[x.into()], "rounded")?
                    .try_as_basic_value()
                    .unwrap_basic());
            }
            "cross" => {
                let y = args[1].into_vector_value();
                if vt.get_size() == 2 {
                    let lane = |v, i| {
                        b.build_extract_element(v, index(i), "lane")
                            .map(|v| v.into_float_value())
                    };
                    let a = b.build_float_mul(lane(x, 0)?, lane(y, 1)?, "xy")?;
                    let c = b.build_float_mul(lane(x, 1)?, lane(y, 0)?, "yx")?;
                    let z = b.build_float_sub(a, c, "cross")?;
                    return Ok(b.build_float_ext(z, self.c.f64_type(), "scalar")?.into());
                }
                let shuffle = |v, order: [u64; 3]| {
                    b.build_shuffle_vector(
                        v,
                        v,
                        inkwell::types::VectorType::const_vector(&order.map(index)),
                        "rotate",
                    )
                };
                let a = b.build_float_mul(shuffle(x, [1, 2, 0])?, shuffle(y, [2, 0, 1])?, "lhs")?;
                let c = b.build_float_mul(shuffle(x, [2, 0, 1])?, shuffle(y, [1, 2, 0])?, "rhs")?;
                return Ok(b.build_float_sub(a, c, "cross")?.into());
            }
            _ => {}
        }
        let y = args.get(1).map(|v| v.into_vector_value()).unwrap_or(x);
        let delta = name.starts_with("distance") || matches!(name, "direction_to" | "move_toward");
        let v = if delta {
            b.build_float_sub(y, x, "offset")?
        } else {
            x
        };
        let products = b.build_float_mul(v, if name == "dot" { y } else { v }, "products")?;
        let lane = |i| {
            b.build_extract_element(products, self.c.i32_type().const_int(i, false), "component")
        };
        let mut sum = lane(0)?.into_float_value();
        for i in 1..x.get_type().get_size() {
            sum = b.build_float_add(sum, lane(i.into())?.into_float_value(), "sum")?;
        }
        if name == "move_toward" {
            let t = self.c.f32_type();
            let step = b.build_float_trunc(args[2].into_float_value(), t, "step")?;
            let length = self.intrinsic("llvm.sqrt", sum, None)?;
            // Same two stopping conditions as Vector2/3::move_toward, including
            // negative steps and offsets smaller than Godot's CMP_EPSILON.
            let reached = b.build_float_compare(FP::OLE, length, step, "reached")?;
            let tiny = b.build_float_compare(FP::OLT, length, t.const_float(1e-5), "tiny")?;
            let stop = b.build_or(reached, tiny, "stop")?;
            let safe = b
                .build_select(stop, t.const_float(1.), length, "safe")?
                .into_float_value();
            let unit = b.build_float_div(v, splat(safe)?, "unit")?;
            let offset = b.build_float_mul(unit, splat(step)?, "advance")?;
            let moved = b.build_float_add(x, offset, "moved")?;
            return Ok(b.build_select(stop, y, moved, "move_toward")?);
        }
        if matches!(name, "normalized" | "direction_to") {
            // Godot maps zero and non-finite inputs to the zero vector.
            let t = self.c.f32_type();
            let nonzero = b.build_float_compare(FP::OGT, sum, t.const_zero(), "positive")?;
            let finite =
                b.build_float_compare(FP::OLT, sum, t.const_float(f64::INFINITY), "finite")?;
            let ok = b.build_and(nonzero, finite, "normalizable")?;
            let length = self.intrinsic("llvm.sqrt", sum, None)?;
            let divisor = b
                .build_select(ok, length, t.const_float(1.), "safe")?
                .into_float_value();
            let scale = splat(divisor)?;
            return Ok(b.build_select(
                ok,
                b.build_float_div(v, scale, "unit")?,
                vt.const_zero(),
                "normalized",
            )?);
        }
        if matches!(name, "length" | "distance_to") {
            sum = self.intrinsic("llvm.sqrt", sum, None)?;
        }
        Ok(b.build_float_ext(sum, self.c.f64_type(), "scalar")?.into())
    }
}

#[derive(Clone, Copy, PartialEq, Debug)]
#[repr(i32)]
pub enum FastMath {
    Strict,
    Balanced,
    Fast,
}

impl FastMath {
    pub fn parse(value: &str) -> Option<Self> {
        match value {
            "strict" => Some(Self::Strict),
            "" | "balanced" => Some(Self::Balanced),
            "fast" => Some(Self::Fast),
            _ => None,
        }
    }

    pub fn configured() -> Option<Self> {
        static MODE: std::sync::OnceLock<Option<FastMath>> = std::sync::OnceLock::new();
        *MODE
            .get_or_init(|| Self::parse(&std::env::var("GODOT_LLVM_FAST_MATH").unwrap_or_default()))
    }
}

// Balanced keeps separate rounding for GDScript doubles. Even one ULP
// before fposmod can change an animation by an entire period. Never promise
// finite inputs: frame guards and is_nan/is_inf must keep working in fast mode.
pub fn apply_fast_math(module: &Module<'_>, mode: FastMath) -> Result<()> {
    use inkwell::values::{CallSiteValue, FastMathFlags as Flags, InstructionOpcode as Op};
    if mode == FastMath::Strict {
        return Ok(());
    }
    for fun in module.get_functions() {
        for bb in fun.get_basic_blocks() {
            for ins in bb.get_instructions() {
                let flags = match ins.get_opcode() {
                    Op::FAdd | Op::FSub | Op::FMul if mode == FastMath::Fast => {
                        Flags::AllowContract | Flags::AllowReassoc
                    }
                    Op::FDiv if mode == FastMath::Fast => Flags::AllowReciprocal,
                    Op::FAdd | Op::FSub | Op::FMul
                        if ins.get_type() != module.get_context().f64_type().into() =>
                    {
                        Flags::AllowContract
                    }
                    Op::Call if mode == FastMath::Fast => {
                        let Some(f) = CallSiteValue::try_from(ins)
                            .ok()
                            .and_then(|c| c.get_called_fn_value())
                        else {
                            continue;
                        };
                        let name = f.get_name().to_bytes();
                        if !matches!(
                            name,
                            b"llvm.sin.f64"
                                | b"llvm.cos.f64"
                                | b"llvm.tan.f64"
                                | b"llvm.sinh.f64"
                                | b"llvm.cosh.f64"
                                | b"llvm.tanh.f64"
                                | b"llvm.asin.f64"
                                | b"llvm.acos.f64"
                                | b"llvm.atan.f64"
                                | b"llvm.atan2.f64"
                                | b"llvm.exp.f64"
                                | b"llvm.log.f64"
                                | b"llvm.pow.f64"
                                | b"llvm.sqrt.f64"
                                | b"llvm.sqrt.f32"
                        ) {
                            continue;
                        }
                        Flags::ApproxFunc
                    }
                    _ => continue,
                };
                ins.set_fast_math_flags(flags)
                    .map_err(|_| fatal("cannot set math flags"))?;
            }
        }
    }
    Ok(())
}
