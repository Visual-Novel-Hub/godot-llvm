use super::*;
use crate::inference::{Kernel, Step};

impl<'c> Native<'c> {
    // Internal linkage keeps speculative ABIs local even without project LTO.
    // The caller can embed the same small kernel and let LLVM inline it.
    fn kernel(&self, k: &Kernel) -> Result<FunctionValue<'c>> {
        let c = self.ctx;
        let params = k
            .args
            .iter()
            .map(|&t| function::ty(c, t, false).map(Into::into))
            .collect::<Result<Vec<_>>>()?;
        let ft = function::ty(c, k.result, false)?.fn_type(&params, false);
        let fun = crate::llvm::function(&self.module, &k.name, ft)?;
        if fun.count_basic_blocks() != 0 {
            return Ok(fun);
        }
        fun.set_linkage(Linkage::Internal);
        let b = c.create_builder();
        b.position_at_end(c.append_basic_block(fun, "entry"));
        let math = math::Math::new(c, &b, &self.module);
        let mut values = fun.get_params();
        for step in &k.steps {
            let v = match *step {
                Step::Constant(INT, bits) => c.i64_type().const_int(bits, false).into(),
                Step::Constant(_, bits) => crate::llvm::double(c, bits).into(),
                Step::Binary(tag, op, x, y) => math.binary(tag, op, values[x], values[y], None)?,
            };
            values.push(v);
        }
        b.build_return(Some(&values[k.output]))?;
        Ok(fun)
    }

    pub(crate) fn specialize(&mut self, params: &[Address], kernels: &[Kernel]) -> Result<()> {
        let Some(first) = kernels.first() else {
            return Ok(());
        };
        let miss = self.block("signature.miss");
        // A shared tag test dominates every version. A miss bypasses all
        // versions that require this input and reaches the ordinary frame.
        let mut common = HashMap::new();
        if kernels.len() > 1 {
            for (&i, &tag) in first.params.iter().zip(&first.args) {
                if kernels[1..].iter().all(|k| {
                    k.params
                        .iter()
                        .zip(&k.args)
                        .any(|(&j, &t)| (i, tag) == (j, t))
                }) {
                    common.insert(i, self.read(id(params[i]), tag, miss)?);
                }
            }
        }
        for (n, k) in kernels.iter().enumerate() {
            let fun = self.kernel(k)?;
            let slow = if n + 1 == kernels.len() {
                miss
            } else {
                self.block("signature.next")
            };
            let mut args = vec![];
            for (&i, &tag) in k.params.iter().zip(&k.args) {
                let value = match common.get(&i) {
                    Some(&value) => value,
                    None => self.read(id(params[i]), tag, slow)?,
                };
                args.push(value.into());
            }
            // The helper validates the result contract before initializing it.
            // From that point there are no checks, callbacks or deoptimizations.
            let ptr = self
                .frame_query(
                    "godot_llvm_rt_result_payload",
                    &[k.result],
                    self.ctx.ptr_type(Default::default()).into(),
                )?
                .into_pointer_value();
            let fast = self.block("signature.hit");
            self.b.build_conditional_branch(
                self.b.build_is_not_null(ptr, "accepted")?,
                fast,
                slow,
            )?;
            self.at(fast);
            let value = self
                .b
                .build_call(fun, &args, "inferred")?
                .try_as_basic_value()
                .unwrap_basic();
            self.b
                .build_store(ptr, value)?
                .set_alignment(4)
                .map_err(fatal)?;
            self.b.build_return(Some(&self.int(0)))?;
            self.at(slow);
            self.versions += 1;
        }
        Ok(())
    }

    // Dispatch before the first event. A later operand miss replays only
    // its local expression, never the loop or an earlier side effect.
    pub(crate) fn version_frame(
        &mut self,
        guards: &[(u32, u32)],
        emit: impl FnOnce(&mut Self) -> Result<()>,
    ) -> Result<()> {
        let other = self.block("frame.alternative");
        for &(slot, tag) in guards {
            self.payload(slot, tag, other, false)?;
        }
        let declarations = self.declarations.clone();
        let ordinals = (self.branches, self.expressions);
        emit(self)?;
        self.flush(Sink::Slot)?;
        if !self.scopes.is_empty() || self.entries.len() != 1 {
            return Err(fatal("unbalanced specialized frame"));
        }
        self.b.build_return(Some(&self.int(0)))?;
        self.at(other);
        self.declarations = declarations;
        (self.branches, self.expressions) = ordinals;
        self.status = None;
        self.locals.clear();
        self.stored = None;
        self.invariants = None;
        self.recursive = None;
        Ok(())
    }

    pub(crate) fn specialized_call(
        &mut self,
        dst: u32,
        base: u32,
        method: u32,
        args: &[u32],
        k: &Kernel,
    ) -> Result<()> {
        if dst >> 28 != function::TEMPORARY {
            return self.emit("call", &[dst, base, method], Some(args));
        }
        self.kernel(k)?;
        self.recursive = None;
        self.invariants = None;
        self.enqueue(
            Expression {
                dst,
                tag: k.result,
                dynamic: true,
                inputs: args.iter().copied().zip(k.args.iter().copied()).collect(),
                op: Operation::Direct {
                    symbol: k.name.clone(),
                    base,
                    method,
                    script: u32::MAX,
                },
            },
            0,
        )
    }
}
