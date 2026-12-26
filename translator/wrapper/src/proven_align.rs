//! Tells the compiler how far a draw's own address arithmetic aligns its reads and writes.
//!
//! Metal states four bytes for a `float`, also when it is the first member of a 32-byte struct. The compiler joins
//! neighbouring reads into one wide read only when it knows that the address allows it, so eight members became eight
//! reads. Every buffer is taken to start at a multiple of 16; the alignment guard checks that at each draw and uses
//! the SAFE pipeline otherwise. Kernels do not need this: nearly all their buffers keep a descriptor, which the
//! compiler knows to be aligned.
use crate::align_guard::{id, lit, scalar_align};
use crate::buffer_addresses::TABLE_BINDING;
use rspirv::{dr::{Instruction, Module, Operand}, spirv::*};
use std::collections::HashMap;

const MOST: u32 = 16;
fn power(v: u32) -> u32 { if v == 0 { MOST } else { 1 << v.trailing_zeros().min(4) } }

struct Known<'a> {
    defs: &'a HashMap<u32, Instruction>, local: HashMap<u32, Instruction>, strides: HashMap<u32, u32>,
    offsets: HashMap<(u32, u32), u32>, bindings: HashMap<u32, u32>, table: u32,
}

impl Known<'_> {
    fn def(&self, n: u32) -> Option<&Instruction> { self.local.get(&n).or_else(|| self.defs.get(&n)) }
    fn constant(&self, n: u32) -> Option<u32> {
        let d = self.defs.get(&n)?;
        match (d.class.opcode, d.operands.first()?) {
            (Op::Constant, Operand::LiteralBit32(v)) => Some(*v),
            (Op::Constant, Operand::LiteralBit64(v)) => Some(*v as u32),   // only its lowest bits matter
            _ => None,
        }
    }
    /// The power of two that an integer is a multiple of; wrapping around does not change it.
    fn multiple(&self, n: u32, depth: u32) -> u32 {
        if let Some(c) = self.constant(n) { return power(c); }
        let Some(d) = self.local.get(&n).filter(|_| depth < 24) else { return 1 };
        let of = |k: usize| d.operands.get(k).and_then(id).map_or(1, |v| self.multiple(v, depth + 1));
        match d.class.opcode {
            Op::IMul => (of(0) * of(1)).min(MOST),
            Op::ShiftLeftLogical => d.operands.get(1).and_then(id).and_then(|s| self.constant(s)).map_or(1, |s| (of(0) << s.min(4)).min(MOST)),
            Op::BitwiseAnd => of(0).max(of(1)),
            Op::IAdd | Op::ISub | Op::BitwiseOr => of(0).min(of(1)),
            Op::UConvert | Op::SConvert | Op::CopyObject => of(0),
            _ => 1,
        }
    }
    fn pointee(&self, ptr_type: u32) -> Option<u32> { id(self.defs.get(&ptr_type)?.operands.get(1)?) }
    /// The buffer that an address is in and the alignment it has there. None for an address that does not come from one.
    fn address(&self, p: u32, depth: u32) -> Option<(u32, u32)> {
        if depth > 64 { return None; }
        let d = self.def(p)?;
        let ops: Vec<u32> = d.operands.iter().filter_map(id).collect();
        match d.class.opcode {
            Op::Variable => self.bindings.get(&p).map(|b| (*b, MOST)),
            Op::CopyObject | Op::Bitcast => self.address(*ops.first()?, depth + 1),
            Op::AccessChain | Op::InBoundsAccessChain | Op::PtrAccessChain | Op::InBoundsPtrAccessChain => {
                let (binding, mut known) = self.address(*ops.first()?, depth + 1)?;
                let base_type = self.def(ops[0])?.result_type?;
                let mut ty = self.pointee(base_type)?;
                let mut rest = &ops[1..];
                if matches!(d.class.opcode, Op::PtrAccessChain | Op::InBoundsPtrAccessChain) {
                    let (first, more) = rest.split_first()?;
                    if self.constant(*first) != Some(0) { known = known.min(self.times(*self.strides.get(&base_type)?, *first)); }
                    rest = more;
                }
                for &i in rest {
                    let t = self.defs.get(&ty)?;
                    match t.class.opcode {
                        Op::TypeStruct => {
                            let k = self.constant(i)?;
                            known = known.min(power(*self.offsets.get(&(ty, k))?));
                            ty = id(t.operands.get(k as usize)?)?;
                        }
                        Op::TypeArray | Op::TypeRuntimeArray => { known = known.min(self.times(*self.strides.get(&ty)?, i)); ty = id(t.operands.first()?)?; }
                        Op::TypeVector => { ty = id(t.operands.first()?)?; known = known.min(self.times(scalar_align(ty, self.defs, 0)?, i)); }
                        _ => return None,
                    }
                }
                Some((binding, known))
            }
            Op::ConvertUToPtr => {
                let x = self.local.get(ops.first()?)?;
                let xo: Vec<u32> = x.operands.iter().filter_map(id).collect();
                match x.class.opcode {
                    Op::Bitcast | Op::Load => {
                        let x = if x.class.opcode == Op::Load { x } else { self.local.get(xo.first()?).filter(|l| l.class.opcode == Op::Load)? };
                        let ac = self.local.get(&x.operands.first().and_then(id)?)?;
                        let ao: Vec<u32> = ac.operands.iter().filter_map(id).collect();
                        match (ac.class.opcode, ao.as_slice()) {
                            (Op::AccessChain | Op::InBoundsAccessChain, [t, z, b]) if *t == self.table && self.constant(*z) == Some(0) =>
                                self.constant(*b).filter(|b| *b < 32).map(|b| (b, MOST)),
                            _ => None,
                        }
                    }
                    Op::ConvertPtrToU => self.address(*xo.first()?, depth + 1),
                    Op::IAdd => {
                        let at = xo.iter().position(|v| self.local.get(v).is_some_and(|d| d.class.opcode == Op::ConvertPtrToU))?;
                        let (binding, known) = self.address(self.local.get(&xo[at])?.operands.iter().find_map(id)?, depth + 1)?;
                        Some((binding, known.min(self.multiple(*xo.get(1 - at)?, 0))))
                    }
                    _ => None,
                }
            }
            _ => None,
        }
    }
    fn times(&self, step: u32, index: u32) -> u32 { (power(step) * self.multiple(index, 0)).min(MOST) }
}

/// Raises `Aligned` on reads and writes of set 0's buffers; returns how many.
pub fn raise(m: &mut Module) -> u32 {
    if m.entry_points.iter().any(|e| e.operands.first() == Some(&Operand::ExecutionModel(ExecutionModel::GLCompute))) { return 0; }
    let defs: HashMap<u32, Instruction> = m.types_global_values.iter().filter_map(|i| Some((i.result_id?, i.clone()))).collect();
    let (mut strides, mut offsets, mut bindings, mut sets) = (HashMap::new(), HashMap::new(), HashMap::new(), HashMap::new());
    for a in &m.annotations {
        match a.operands.as_slice() {
            [Operand::IdRef(n), Operand::Decoration(Decoration::ArrayStride), Operand::LiteralBit32(v)] => { strides.insert(*n, *v); }
            [Operand::IdRef(n), Operand::LiteralBit32(k), Operand::Decoration(Decoration::Offset), Operand::LiteralBit32(v)] => { offsets.insert((*n, *k), *v); }
            [Operand::IdRef(n), Operand::Decoration(Decoration::Binding), Operand::LiteralBit32(v)] => { bindings.insert(*n, *v); }
            [Operand::IdRef(n), Operand::Decoration(Decoration::DescriptorSet), Operand::LiteralBit32(v)] => { sets.insert(*n, *v); }
            _ => {}
        }
    }
    let table = bindings.iter().find(|(_, b)| **b == TABLE_BINDING).map_or(u32::MAX, |(n, _)| *n);
    bindings.retain(|n, b| *b < 32 && sets.get(n) == Some(&0)
        && defs.get(n).is_some_and(|d| d.operands.first() == Some(&Operand::StorageClass(StorageClass::StorageBuffer))));
    let mut known = Known { defs: &defs, local: HashMap::new(), strides, offsets, bindings, table };
    let mut raised = 0;
    for f in &mut m.functions {
        known.local = f.blocks.iter().flat_map(|b| b.instructions.iter()).chain(f.parameters.iter()).filter_map(|i| Some((i.result_id?, i.clone()))).collect();
        for b in &mut f.blocks {
            // (instruction, buffer, alignment)
            let found: Vec<(usize, u32, u32)> = b.instructions.iter().enumerate().filter_map(|(n, i)| {
                let at = match i.class.opcode { Op::Load => 1, Op::Store => 2, _ => return None };
                let ptr = id(i.operands.first()?)?;
                let t = defs.get(&known.def(ptr)?.result_type?)?;
                if !matches!(t.operands.first()?, Operand::StorageClass(StorageClass::StorageBuffer | StorageClass::PhysicalStorageBuffer)) { return None; }
                let own = scalar_align(id(t.operands.get(1)?)?, &defs, 0)?;
                let stated = match (i.operands.get(at), i.operands.get(at + 1)) {
                    (None, _) => own,
                    (Some(Operand::MemoryAccess(f)), Some(a)) if f.contains(MemoryAccess::ALIGNED) => lit(a)?,
                    _ => return None,
                };
                let (binding, align) = known.address(ptr, 0)?;
                (align >= 8 && align > stated).then_some((n, binding, align))
            }).collect();
            // one read alone has nothing to be joined with, and would only ask for a guarded buffer
            let mut near: HashMap<u32, u32> = HashMap::new();
            for i in &b.instructions {
                if matches!(i.class.opcode, Op::Load | Op::Store) {
                    if let Some((binding, _)) = i.operands.first().and_then(id).and_then(|p| known.address(p, 0)) { *near.entry(binding).or_default() += 1; }
                }
            }
            for (n, binding, align) in found {
                if near.get(&binding).is_none_or(|c| *c < 2) { continue; }
                let i = &mut b.instructions[n];
                let at = if i.class.opcode == Op::Load { 1 } else { 2 };
                if i.operands.len() > at { i.operands[at + 1] = Operand::LiteralBit32(align); }
                else { i.operands.extend([Operand::MemoryAccess(MemoryAccess::ALIGNED), Operand::LiteralBit32(align)]); }
                raised += 1;
            }
        }
    }
    raised
}

pub fn raise_bytes(bytes: Vec<u8>) -> Result<Vec<u8>, String> {
    use rspirv::binary::Assemble;
    let mut m = rspirv::dr::load_bytes(&bytes).map_err(|e| e.to_string())?;
    if raise(&mut m) == 0 { return Ok(bytes); }
    Ok(m.assemble().iter().flat_map(|w| w.to_le_bytes()).collect())
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::align_guard::guard;
    use crate::buffer_addresses::lower_with;
    use spirv_tools::{assembler::Assembler, val::Validator};
    // struct { float a, b, c, d; } s[], read at an index that comes from memory: s[i[0]].a .b .c, and i[0]
    const DRAW: &str = r#"
OpCapability Shader
OpMemoryModel Logical GLSL450
OpEntryPoint Vertex %main "main" %s %i %o
OpDecorate %ra ArrayStride 16
OpDecorate %ru ArrayStride 4
OpDecorate %bs Block
OpDecorate %bu Block
OpMemberDecorate %m 0 Offset 0
OpMemberDecorate %m 1 Offset 4
OpMemberDecorate %m 2 Offset 8
OpMemberDecorate %m 3 Offset 12
OpMemberDecorate %bs 0 Offset 0
OpMemberDecorate %bu 0 Offset 0
OpDecorate %s DescriptorSet 0
OpDecorate %s Binding 0
OpDecorate %i DescriptorSet 0
OpDecorate %i Binding 1
OpDecorate %o DescriptorSet 0
OpDecorate %o Binding 2
%void = OpTypeVoid
%uint = OpTypeInt 32 0
%zero = OpConstant %uint 0
%one = OpConstant %uint 1
%two = OpConstant %uint 2
%m = OpTypeStruct %uint %uint %uint %uint
%ra = OpTypeRuntimeArray %m
%ru = OpTypeRuntimeArray %uint
%bs = OpTypeStruct %ra
%bu = OpTypeStruct %ru
%ps = OpTypePointer StorageBuffer %bs
%pu = OpTypePointer StorageBuffer %bu
%p1 = OpTypePointer StorageBuffer %uint
%s = OpVariable %ps StorageBuffer
%i = OpVariable %pu StorageBuffer
%o = OpVariable %pu StorageBuffer
%fn = OpTypeFunction %void
%main = OpFunction %void None %fn
%label = OpLabel
%pi = OpAccessChain %p1 %i %zero %zero
%n = OpLoad %uint %pi
%pa = OpAccessChain %p1 %s %zero %n %zero
%a = OpLoad %uint %pa Aligned 4
%pb = OpAccessChain %p1 %s %zero %n %one
%b = OpLoad %uint %pb Aligned 4
%pc = OpAccessChain %p1 %s %zero %n %two
%c = OpLoad %uint %pc Aligned 4
%x = OpIAdd %uint %a %b
%y = OpIAdd %uint %x %c
%po = OpAccessChain %p1 %o %zero %n
OpStore %po %y Aligned 4
OpReturn
OpFunctionEnd
"#;
    fn aligns(b: &[u8]) -> Vec<u32> {
        let w: Vec<u32> = b.chunks_exact(4).map(|w| u32::from_le_bytes(w.try_into().unwrap())).collect();
        spirv_tools::val::create(Some(spirv_tools::TargetEnv::Vulkan_1_2)).validate(&w, None).unwrap();
        rspirv::dr::load_bytes(b).unwrap().all_inst_iter().filter(|i| matches!(i.class.opcode, Op::Load | Op::Store))
            .filter_map(|i| i.operands.iter().position(|o| matches!(o, Operand::MemoryAccess(_))).and_then(|k| lit(&i.operands[k + 1]))).collect()
    }
    #[test] fn members_of_a_struct_are_as_aligned_as_their_place() {
        let input = spirv_tools::assembler::create(Some(spirv_tools::TargetEnv::Vulkan_1_2)).assemble(DRAW, Default::default()).unwrap().as_bytes().to_vec();
        // the structs through their descriptor; the index is alone in its buffer and stays as it was
        assert_eq!(aligns(&raise_bytes(lower_with(&input, false).unwrap()).unwrap()), [4, 16, 4, 8, 4]);
        // through addresses: the guard then knows that buffer 0, and only it, has to start at 16
        let every = raise_bytes(lower_with(&input, true).unwrap()).unwrap();
        assert_eq!(aligns(&every), [4, 16, 4, 8, 4]);
        let (_, r) = guard(&every, false).unwrap();
        assert_eq!((r.mask, r.req, r.untraceable), (1, 16, false));
        assert_eq!(aligns(&guard(&every, true).unwrap().0), [4, 4, 4, 4, 4]);
    }
    #[test] fn a_kernel_is_left_alone() {
        let text = DRAW.replace("Vertex %main \"main\" %s %i %o", "GLCompute %main \"main\" %s %i %o\nOpExecutionMode %main LocalSize 1 1 1");
        let input = spirv_tools::assembler::create(Some(spirv_tools::TargetEnv::Vulkan_1_2)).assemble(&text, Default::default()).unwrap().as_bytes().to_vec();
        assert_eq!(raise_bytes(input.clone()).unwrap(), input);
    }
}
