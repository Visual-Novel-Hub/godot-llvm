//! Tail edges use parallel argument assignment. Self recursion needs only
//! a loop header. Mutual recursion shares one loop and one argument record,
//! including on targets without native tail-call instructions.
use super::*;
use crate::{fatal, llvm};
use inkwell::{types::StructType, values::PhiValue};

pub(super) enum Tail<'c> {
    Plan(Vec<String>, usize),
    Loop(BasicBlock<'c>, Vec<PhiValue<'c>>),
    Step {
        layout: StructType<'c>,
        state: PointerValue<'c>,
        count: usize,
    },
}

impl<'c> Function<'c> {
    pub fn tail_group(&mut self, names: Vec<String>, entry: usize, guarded: bool) -> Result<()> {
        if self.function.is_some() || self.tail.is_some() || names.get(entry) != Some(&self.symbol)
        {
            return Err(fatal("invalid tail group"));
        }
        self.guarded |= guarded;
        self.tail = Some(Tail::Plan(names, entry));
        Ok(())
    }

    pub(super) fn start_tail(&mut self, params: &[Address]) -> Result<()> {
        let Some(Tail::Plan(names, entry)) = self.tail.take() else {
            return Ok(());
        };
        let initial = self.arguments(params)?;
        if names.len() == 1 {
            let from = self.current();
            let header = self.block("tail.loop");
            self.jump(header)?;
            self.b.position_at_end(header);
            let mut phis = Vec::new();
            for value in initial {
                let phi = self.b.build_phi(value.get_type(), "tail.arg")?;
                phi.add_incoming(&[(&value, from)]);
                phis.push(phi);
            }
            for (&addr, phi) in params.iter().zip(&phis) {
                self.store(addr, phi.as_basic_value())?;
            }
            self.tail = Some(Tail::Loop(header, phis));
            return Ok(());
        }

        // Each public entry keeps its normal ABI. Only the dispatcher and
        // its private steps use this record. Field zero holds the result.
        let result = ty(self.c, self.result, width(self.result).is_none())?;
        let mut fields = vec![result];
        fields.extend(initial.iter().map(|v| v.get_type()));
        let layout = self.c.struct_type(&fields, false);
        let state = self.b.build_alloca(layout, "tail.state")?;
        self.save_args(layout, state, &initial)?;
        let ptr = self.c.ptr_type(Default::default());
        let i = self.c.i32_type();
        let step_ty = i.fn_type(&[ptr.into()], false);
        let dispatch = llvm::function(
            &self.module,
            &format!("{}_loop", names[0]),
            self.c.void_type().fn_type(&[ptr.into(), i.into()], false),
        )?;
        self.b.build_call(
            dispatch,
            &[state.into(), i.const_int(entry as u64, false).into()],
            "",
        )?;
        let output = self.b.build_load(result, state, "tail.result")?;
        self.emit_return(output)?;
        if entry == 0 {
            self.dispatch_tail(dispatch, &names)?;
        }

        // The script body executes one step. Inlining steps into the loop
        // lets SROA promote the record when the definitions are linked.
        let step = llvm::function(&self.module, &format!("{}_step", self.symbol), step_ty)?;
        let kind = Attribute::get_named_enum_kind_id("alwaysinline");
        step.add_attribute(
            AttributeLoc::Function,
            self.c.create_enum_attribute(kind, 0),
        );
        self.function = Some(step);
        self.b.position_at_end(self.block("entry"));
        let state = step.get_first_param().unwrap().into_pointer_value();
        self.slots.clear();
        for (index, &addr) in params.iter().enumerate() {
            let arg = self
                .b
                .build_struct_gep(layout, state, index as u32 + 1, "arg")?;
            self.allocate(addr, self.b.build_load(fields[index + 1], arg, "value")?)?;
        }
        self.tail = Some(Tail::Step {
            layout,
            state,
            count: names.len(),
        });
        Ok(())
    }

    fn dispatch_tail(&self, dispatch: FunctionValue<'c>, names: &[String]) -> Result<()> {
        let i = self.c.i32_type();
        let state = dispatch.get_first_param().unwrap();
        let step_ty = i.fn_type(&[state.get_type().into()], false);
        let start = self.c.append_basic_block(dispatch, "entry");
        let header = self.c.append_basic_block(dispatch, "tail.loop");
        let done = self.c.append_basic_block(dispatch, "done");
        self.b.position_at_end(start);
        self.b.build_unconditional_branch(header)?;
        self.b.position_at_end(header);
        let next = self.b.build_phi(i, "step")?;
        next.add_incoming(&[(&dispatch.get_nth_param(1).unwrap(), start)]);
        let mut cases = Vec::new();
        for (index, name) in names.iter().enumerate() {
            let block = self.c.append_basic_block(dispatch, "case");
            cases.push((i.const_int(index as u64, false), block));
            self.b.position_at_end(block);
            let step = llvm::function(&self.module, &format!("{name}_step"), step_ty)?;
            let id = self
                .b
                .build_call(step, &[state.into()], "next")?
                .try_as_basic_value()
                .unwrap_basic();
            next.add_incoming(&[(&id, block)]);
            self.b.build_unconditional_branch(header)?;
        }
        self.b.position_at_end(header);
        self.b
            .build_switch(next.as_basic_value().into_int_value(), done, &cases)?;
        self.b.position_at_end(done);
        self.b.build_return(None)?;
        Ok(())
    }

    fn save_args(
        &self,
        layout: StructType<'c>,
        state: PointerValue<'c>,
        values: &[Value<'c>],
    ) -> Result<()> {
        if layout.count_fields() as usize != values.len() + 1 {
            return Err(fatal("tail argument count changed"));
        }
        for (index, &value) in values.iter().enumerate() {
            let field = index as u32 + 1;
            if layout.get_field_type_at_index(field) != Some(value.get_type()) {
                return Err(fatal("tail argument type changed"));
            }
            let ptr = self.b.build_struct_gep(layout, state, field, "arg")?;
            self.b.build_store(ptr, value)?;
        }
        Ok(())
    }

    pub fn tail_call(&self, step: usize, args: &[Address]) -> Result<()> {
        let values = self.arguments(args)?;
        match &self.tail {
            Some(Tail::Loop(header, phis)) if step == 0 && phis.len() == values.len() => {
                let from = self.current();
                for (phi, value) in phis.iter().zip(values) {
                    if phi.as_basic_value().get_type() != value.get_type() {
                        return Err(fatal("tail parameter type changed"));
                    }
                    phi.add_incoming(&[(&value, from)]);
                }
                self.jump(*header)?;
            }
            Some(Tail::Step {
                layout,
                state,
                count,
            }) if step < *count => {
                self.save_args(*layout, *state, &values)?;
                self.b
                    .build_return(Some(&self.c.i32_type().const_int(step as u64, false)))?;
            }
            _ => return Err(fatal("invalid tail edge")),
        }
        self.dead();
        Ok(())
    }
}
