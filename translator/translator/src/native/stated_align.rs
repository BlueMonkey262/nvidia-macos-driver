//! What a shader says about the alignment of its memory, taken only as far as its own address arithmetic bears it out.
//!
//! Metal code casts `device float *` to `device float4 *` wherever that is convenient, and the compiler then writes
//! `align 16` on an access that is on a 4-byte address. Apple's and AMD's GPUs run it; an NVIDIA GPU stops the channel
//! on a misaligned wide access. Apple's own kernels do this (MPSMatrixDecompositionLU reads `float4` at one float past
//! the pivot), and the alignment guard cannot see it, because the buffer itself is bound on an aligned address.
use super::ir::{LlGep, LlType, LlValue, TypedValue};
use super::parse::{parse_gep, parse_load, parse_phi, parse_type, parse_typed_value, split_top_level};
use std::borrow::Cow;
use std::collections::{HashMap, HashSet};

const MOST: u64 = 16;

fn power(v: u64) -> u64 { if v == 0 { MOST } else { (1u64 << v.trailing_zeros().min(4)).min(MOST) } }

struct Body<'a> { defs: HashMap<&'a str, &'a str>, types: &'a HashMap<String, LlType>, left: std::cell::Cell<u32> }

impl Body<'_> {
    fn def(&self, name: &str) -> Option<&str> { self.defs.get(name.trim_start_matches('%')).copied() }
    /// Steps left for the access being looked at: a shader's address arithmetic can fan out without end.
    fn spent(&self) -> bool { let n = self.left.get(); self.left.set(n.saturating_sub(1)); n == 0 }
    fn resolve(&self, ty: &LlType) -> Result<LlType, String> {
        let mut ty = ty.clone();
        for _ in 0..32 {
            let LlType::Named(n) = &ty else { return Ok(ty) };
            ty = self.types.get(n.trim_start_matches('%')).ok_or_else(|| format!("unknown type {n}"))?.clone();
        }
        Err("type cycle".into())
    }
    fn stride(&self, ty: &LlType) -> Option<u64> {
        let (size, align) = crate::layout::raw_size_align(ty, &|t| self.resolve(t), None).ok()?;
        Some(size.next_multiple_of(align.max(1)))
    }
    fn constant(v: &LlValue) -> Option<u64> {
        match v {
            LlValue::Int(n) | LlValue::Hex(n) => Some(*n),
            LlValue::SignedInt(n) => Some(n.unsigned_abs()),
            LlValue::Zero => Some(0),
            _ => None,
        }
    }
    /// The power of two an integer is known to be a multiple of.
    fn multiple(&self, v: &LlValue, seen: &mut HashSet<String>) -> u64 {
        if let Some(c) = Self::constant(v) { return power(c); }
        let LlValue::Local(name) = v else { return 1 };
        let Some(def) = self.def(name) else { return 1 };
        if self.spent() { return 1; }
        if !seen.insert(name.clone()) { return if def.starts_with("phi ") { MOST } else { 1 }; }
        let r = self.multiple_of(def, seen);
        // only the way down to here: a value met again on another path is worked out again
        seen.remove(name);
        r
    }
    fn multiple_of(&self, def: &str, seen: &mut HashSet<String>) -> u64 {
        let op = def.split_whitespace().next().unwrap_or("");
        if op == "phi" {
            let Ok((_, from)) = parse_phi(&def[4..]) else { return 1 };
            return from.iter().map(|(v, _)| self.multiple(v, seen)).min().unwrap_or(1);
        }
        if matches!(op, "zext" | "sext" | "trunc") {
            let Some((from, _)) = def[op.len()..].rsplit_once(" to ") else { return 1 };
            return parse_typed_value(strip_flags(from)).map_or(1, |v| self.multiple(&v.value, seen));
        }
        if !matches!(op, "add" | "sub" | "or" | "mul" | "shl" | "and") { return 1; }
        let parts = split_top_level(strip_flags(&def[op.len()..]), ',');
        let [a, b, ..] = parts.as_slice() else { return 1 };
        let Ok(a) = parse_typed_value(a.trim()) else { return 1 };
        let Ok(b) = super::parse::parse_value(b.trim()) else { return 1 };
        match op {
            "shl" => Self::constant(&b).map_or(1, |s| (self.multiple(&a.value, seen) << s.min(4)).min(MOST)),
            "mul" => (self.multiple(&a.value, seen) * self.multiple(&b, seen)).min(MOST),
            "and" => self.multiple(&a.value, seen).max(self.multiple(&b, seen)),
            _ => self.multiple(&a.value, seen).min(self.multiple(&b, seen)),
        }
    }
    fn through(&self, gep: &LlGep, seen: &mut HashSet<String>) -> Option<u64> {
        let mut known = self.address(&gep.base.value, seen);
        let mut at = gep.source_ty.clone();
        for (n, index) in gep.indices.iter().enumerate() {
            let ty = self.resolve(&at).ok()?;
            let next = if n == 0 { None } else { match &ty {
                LlType::Struct(fields) => {
                    let which = Self::constant(&index.value)? as usize;
                    let mut offset = 0u64;
                    for f in &fields[..which.min(fields.len())] {
                        let (size, align) = crate::layout::raw_size_align(f, &|t| self.resolve(t), None).ok()?;
                        offset = offset.next_multiple_of(align.max(1)) + size;
                    }
                    let field = fields.get(which)?;
                    let (_, align) = crate::layout::raw_size_align(field, &|t| self.resolve(t), None).ok()?;
                    known = known.min(power(offset.next_multiple_of(align.max(1))));
                    at = field.clone();
                    continue;
                }
                LlType::Array(e, _) | LlType::Vector(e, _) => Some(e.as_ref().clone()),
                _ => return None,
            } };
            if let Some(e) = next { at = e; }
            let step = power(self.stride(&at)?);
            known = known.min((step * self.multiple(&index.value, &mut HashSet::new())).min(MOST));
        }
        Some(known)
    }
    /// The alignment an address is known to have, given that every buffer starts on a 16-byte address (the alignment
    /// guard checks that at each dispatch). An address made in a way not followed here is taken at the shader's word.
    fn address(&self, v: &LlValue, seen: &mut HashSet<String>) -> u64 {
        if let LlValue::Gep(g) = v { return self.through(g, seen).unwrap_or(MOST); }
        let LlValue::Local(name) = v else { return MOST };
        let Some(def) = self.def(name) else { return MOST };
        if self.spent() || !seen.insert(name.clone()) { return MOST; }
        let op = def.split_whitespace().next().unwrap_or("");
        let r = match op {
            "getelementptr" => parse_gep(&def[op.len()..]).ok().and_then(|g| self.through(&g, seen)).unwrap_or(MOST),
            "bitcast" | "addrspacecast" => def[op.len()..].rsplit_once(" to ")
                .and_then(|(from, _)| parse_typed_value(from.trim()).ok()).map_or(MOST, |v| self.address(&v.value, seen)),
            "phi" => parse_phi(&def[4..]).map_or(MOST, |(_, from)| from.iter().map(|(v, _)| self.address(v, seen)).min().unwrap_or(MOST)),
            "select" => split_top_level(strip_flags(&def[op.len()..]), ',').iter().skip(1).take(2)
                .map(|p| parse_typed_value(p.trim()).map_or(MOST, |v| self.address(&v.value, seen))).min().unwrap_or(MOST),
            _ => MOST,
        };
        seen.remove(name);
        r
    }
}

fn strip_flags(mut s: &str) -> &str {
    loop {
        s = s.trim_start();
        let Some(rest) = ["nuw ", "nsw ", "exact ", "nneg ", "disjoint ", "fast "].iter().find_map(|f| s.strip_prefix(f)) else { return s };
        s = rest;
    }
}

/// The access of a line, when it is a vector in device or constant memory that claims more than its lanes need:
/// (address, stated alignment, the lanes' own alignment).
fn claims(line: &str, body: &Body) -> Option<(TypedValue, u64, u64)> {
    let at = line.find(", align ")?;
    let stated: u64 = line[at + 8..].split(|c: char| !c.is_ascii_digit()).next()?.parse().ok()?;
    let text = line.trim();
    let (ty, ptr) = if let Some(rest) = text.strip_prefix("store ") {
        let parts = split_top_level(rest.strip_prefix("volatile ").unwrap_or(rest), ',');
        (parse_typed_value(parts.first()?.trim()).ok()?.ty, parse_typed_value(parts.get(1)?.trim()).ok()?)
    } else {
        let rest = text.split_once(" = ")?.1.strip_prefix("load ")?;
        let load = parse_load(rest.strip_prefix("volatile ").unwrap_or(rest)).ok()?;
        (load.result_ty, load.ptr)
    };
    if !matches!(ptr.ty, LlType::Ptr(1 | 2)) { return None; }
    let LlType::Vector(lane, _) = body.resolve(&ty).ok()? else { return None };
    let own = body.stride(&lane)?;
    (stated > own).then_some((ptr, stated, own))
}

pub(crate) fn believe_what_holds(san_ll: &str) -> Cow<'_, str> {
    if !san_ll.contains(", align 16") && !san_ll.contains(", align 8") { return Cow::Borrowed(san_ll); }
    let lines: Vec<&str> = san_ll.split('\n').collect();
    let types: HashMap<String, LlType> = lines.iter().filter(|l| l.starts_with('%'))
        .filter_map(|l| { let (n, t) = l.split_once(" = type ")?;
            let LlType::Named(n) = parse_type(n.trim()).ok()? else { return None }; Some((n.trim_start_matches('%').to_string(), parse_type(t.trim()).ok()?)) }).collect();
    let mut changed: HashMap<usize, String> = HashMap::new();
    let mut at = 0;
    while at < lines.len() {
        if !lines[at].starts_with("define ") { at += 1; continue; }
        let end = (at..lines.len()).find(|&i| lines[i].starts_with('}')).unwrap_or(lines.len());
        let part = &lines[at..end];
        let wide = |l: &&str| l.contains("addrspace(") && (l.contains(", align 16") || l.contains(", align 8")) && (l.contains("load ") || l.contains("store "));
        if part.iter().any(wide) {
            let defs = part.iter().filter_map(|l| { let (n, d) = l.trim().split_once(" = ")?; Some((n.strip_prefix('%')?, d)) }).collect();
            let body = Body { defs, types: &types, left: Default::default() };
            for (i, l) in part.iter().enumerate().filter(|(_, l)| wide(l)) {
                let Some((ptr, stated, own)) = claims(l, &body) else { continue };
                body.left.set(4096);
                let holds = body.address(&ptr.value, &mut HashSet::new()).max(own);
                if holds < stated { changed.insert(at + i, l.replacen(&format!(", align {stated}"), &format!(", align {holds}"), 1)); }
            }
        }
        at = end + 1;
    }
    if changed.is_empty() { return Cow::Borrowed(san_ll); }
    Cow::Owned(lines.iter().enumerate().map(|(i, l)| changed.get(&i).map_or(*l, String::as_str)).collect::<Vec<_>>().join("\n"))
}

#[cfg(test)]
mod tests {
    use super::*;
    const HEAD: &str = "%struct.P = type { i32, <4 x float>, [3 x float] }\ndefine void @k(ptr addrspace(1) %A, ptr addrspace(1) %S, i32 %i, i32 %row) {\nentry:\n  %l = zext i32 %i to i64\n  %r = zext i32 %row to i64\n";
    fn check(body: &str) -> String {
        let text = format!("{HEAD}{body}  ret void\n}}\n");
        believe_what_holds(&text).lines().find(|l| l.contains(", align")).unwrap().rsplit_once("align ").unwrap().1.to_string()
    }
    #[test]
    fn a_float4_array_keeps_its_alignment() {
        assert_eq!(check("  %p = getelementptr inbounds <4 x float>, ptr addrspace(1) %A, i64 %l\n  %v = load <4 x float>, ptr addrspace(1) %p, align 16\n"), "16");
        assert_eq!(check("  %p = getelementptr inbounds %struct.P, ptr addrspace(1) %S, i64 %l, i32 1\n  %v = load <4 x float>, ptr addrspace(1) %p, align 16\n"), "16");
        // four floats at a time
        assert_eq!(check("  %j = shl i64 %l, 2\n  %p = getelementptr inbounds float, ptr addrspace(1) %A, i64 %j\n  store <4 x float> zeroinitializer, ptr addrspace(1) %p, align 16\n"), "16");
    }
    #[test]
    fn a_cast_of_a_float_pointer_does_not() {
        assert_eq!(check("  %p = getelementptr inbounds float, ptr addrspace(1) %A, i64 %l\n  %v = load <4 x float>, ptr addrspace(1) %p, align 16\n"), "4");
        assert_eq!(check("  %p = getelementptr inbounds float, ptr addrspace(1) %A, i64 2\n  %v = load <4 x float>, ptr addrspace(1) %p, align 16\n"), "8");
        assert_eq!(check("  %p = getelementptr inbounds i8, ptr addrspace(1) %A, i64 %r\n  %b = bitcast ptr addrspace(1) %p to ptr addrspace(1)\n  store <4 x float> zeroinitializer, ptr addrspace(1) %b, align 16\n"), "4");
        assert_eq!(check("  %p = getelementptr inbounds i16, ptr addrspace(1) %A, i64 %l\n  %v = load <4 x i16>, ptr addrspace(1) %p, align 8\n"), "2");
    }
    #[test]
    fn a_loop_over_a_pointer_is_as_aligned_as_its_step() {
        let walk = |step: &str| check(&format!("  br label %loop\nloop:\n  %p = phi ptr addrspace(1) [ %A, %entry ], [ %n, %loop ]\n  %v = load <4 x float>, ptr addrspace(1) %p, align 16\n  %n = getelementptr inbounds float, ptr addrspace(1) %p, i64 {step}\n  br label %loop\n"));
        assert_eq!(walk("4"), "16");
        assert_eq!(walk("1"), "4");
    }
}
