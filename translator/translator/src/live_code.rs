//! Leaves out the code that a shader's function constants switch off, before anything else looks at it.
//!
//! Apple's machine-learning kernels are one body for every case: the constants pick a few hundred lines out of a hundred
//! thousand. The branches they decide were removed only from the finished SPIR-V, so the control flow of everything was
//! structured first: 20 seconds for a small convolution, minutes for a matrix multiplication, and a refusal when some
//! switched-off case could not be translated.
//!
//! Only branches are decided here. The arithmetic stays where it is and folds later as it did.
use crate::fxhash::{HashMap, HashSet};
use crate::meta::StaticIntValue;
use std::borrow::Cow;

#[derive(Clone, Copy, PartialEq, Debug)]
enum Known { Not, No, Value(u64) }     // not reached yet, not a constant, this constant

fn mask(bits: u32) -> u64 { if bits >= 64 { u64::MAX } else { (1 << bits) - 1 } }
fn signed(v: u64, bits: u32) -> i64 { if bits >= 64 { v as i64 } else { ((v << (64 - bits)) as i64) >> (64 - bits) } }
fn bits_of(ty: &str) -> Option<u32> { ty.trim().strip_prefix('i')?.parse().ok().filter(|b| (1..=64).contains(b)) }

struct Block<'a> { name: String, first: usize, last: usize, end: End<'a>, phis: usize }
enum End<'a> { Go(&'a str), If(&'a str, &'a str, &'a str), Switch(&'a str, u32, &'a str, Vec<(u64, &'a str)>), Other }

fn label(text: &str) -> Option<&str> { let t = text.trim(); let t = t.strip_prefix("label ")?.trim(); t.strip_prefix('%').map(|n| n.split([',', ' ', ']']).next().unwrap_or(n)) }
fn literal(text: &str, bits: u32) -> Option<u64> {
    let t = text.trim();
    match t { "true" => Some(1), "false" => Some(0), "zeroinitializer" => Some(0),
        _ => t.parse::<i128>().ok().map(|v| v as u64 & mask(bits)) }
}
fn bare(line: &str) -> &str { crate::native::strip_comment_of(line).trim() }

fn end_of<'a>(lines: &[&'a str], first: usize, last: usize) -> Option<End<'a>> {
    // a switch goes over several lines; everything else is on one
    let mut at = last;
    if bare(lines[last]).starts_with(']') { while at > first && !bare(lines[at]).starts_with("switch ") { at -= 1; } }
    let t = bare(lines[at]);
    if let Some(rest) = t.strip_prefix("br ") {
        if let Some(l) = label(rest) { return Some(End::Go(l)); }
        let mut p = rest.strip_prefix("i1 ")?.splitn(3, ',');
        return Some(End::If(p.next()?.trim(), label(p.next()?)?, label(p.next()?)?));
    }
    if let Some(rest) = t.strip_prefix("switch ") {
        let (head, more) = rest.split_once('[')?;
        let (value, default) = head.split_once(',')?;
        let (ty, v) = value.trim().split_once(' ')?;
        let bits = bits_of(ty)?;
        let mut cases = Vec::new();
        let mut take = |text: &'a str| -> Option<()> {
            let mut rest = text.trim().trim_end_matches(']').trim();
            while !rest.is_empty() {
                let (value, after) = rest.split_once(',')?;
                let l = label(after)?;
                cases.push((literal(value.trim().split_once(' ')?.1, bits)?, l));
                let used = after.find(l)? + l.len();
                rest = after[used..].trim();
            }
            Some(())
        };
        if !more.trim_start().starts_with('!') { take(more.split("], !").next().unwrap_or(more))?; }
        for l in &lines[at + 1..=last] { let b = bare(l); if b.starts_with(']') { break; } take(b)?; }
        return Some(End::Switch(v.trim(), bits, label(default)?, cases));
    }
    Some(End::Other)
}

struct Function<'a> { lines: &'a [&'a str], blocks: Vec<Block<'a>>, at: HashMap<String, usize> }

fn split<'a>(lines: &'a [&'a str]) -> Option<Function<'a>> {
    // lines[0] is the define line, the last one is "}"
    let is_label = |l: &str| -> Option<String> {
        if l.starts_with([' ', '\t', '}']) { return None; }
        let t = bare(l).strip_suffix(':')?;
        (!t.is_empty() && !t.contains([' ', '(', '='])).then(|| t.trim_matches('"').to_string())
    };
    let mut starts: Vec<(String, usize)> = Vec::new();
    let body = lines.len() - 1;
    for (n, l) in lines.iter().enumerate().take(body).skip(1) {
        if let Some(name) = is_label(l) {
            if name.contains('"') || l.starts_with('"') { return None; }
            starts.push((name, n));
        } else if starts.is_empty() && !bare(l).is_empty() {
            // the first block has the number after the unnamed parameters
            let head = lines[0].split_once('(')?.1;
            let mut k = 0; while head.contains(&format!("%{k},")) || head.contains(&format!("%{k})")) { k += 1; }
            starts.push((k.to_string(), n - 1));
        }
    }
    let mut blocks = Vec::new();
    for (n, (name, at)) in starts.iter().enumerate() {
        let to = starts.get(n + 1).map_or(body, |s| s.1);
        let filled: Vec<usize> = (at + 1..to).filter(|&k| !bare(lines[k]).is_empty()).collect();
        let (first, last) = (*filled.first()?, *filled.last()?);
        let phis = filled.iter().take_while(|&&k| bare(lines[k]).split_once(" = ").is_some_and(|(_, d)| d.starts_with("phi "))).last().map_or(first, |k| k + 1);
        blocks.push(Block { name: name.clone(), first, last, end: end_of(lines, first, last)?, phis });
    }
    let at = blocks.iter().enumerate().map(|(n, b)| (b.name.clone(), n)).collect();
    Some(Function { lines, blocks, at })
}

fn phi_parts(def: &str) -> Option<(&str, Vec<(&str, &str)>)> {
    let rest = def.strip_prefix("phi ")?; let open = rest.find(" [ ")?;
    let (ty, list) = rest.split_at(open);
    let list = list.split(" ]").filter_map(|p| { let p = p.trim().trim_start_matches(',').trim().strip_prefix('[')?.trim();
        let (v, from) = p.rsplit_once(',')?; Some((v.trim(), from.trim().strip_prefix('%')?)) }).collect();
    Some((ty.trim(), list))
}

struct Run<'a> { f: &'a Function<'a>, globals: &'a HashMap<String, u64>, known: HashMap<&'a str, Known>, edges: HashSet<(usize, usize)>, live: Vec<bool> }

impl<'a> Run<'a> {
    fn value(&self, text: &str, bits: u32) -> Known {
        let t = text.trim();
        // a name no instruction makes is a parameter: anything
        if t.starts_with('%') { return self.known.get(t).copied().unwrap_or(Known::No); }
        literal(t, bits).map_or(Known::No, Known::Value)
    }
    fn result(&self, block: usize, def: &str) -> Known {
        use Known::*;
        let Some((op, rest)) = def.split_once(' ') else { return No };
        match op {
            "phi" => {
                let Some((ty, from)) = phi_parts(def) else { return No };
                let Some(bits) = bits_of(ty) else { return No };
                let mut all = Not;
                for (v, p) in from {
                    let Some(&p) = self.f.at.get(p) else { return No };
                    if !self.edges.contains(&(p, block)) { continue; }
                    match (all, self.value(v, bits)) { (_, Not) => {} (Not, v) => all = v, (a, v) if a == v => {} _ => return No }
                }
                all
            }
            "load" => {
                let mut p = rest.split(',');
                let (Some(ty), Some(ptr)) = (p.next(), p.next()) else { return No };
                let (Some(bits), Some(at)) = (bits_of(ty), ptr.find('@')) else { return No };
                if !ptr.trim_start().starts_with("ptr") || ptr.contains('(') && !ptr.contains("addrspace(") { return No; }
                self.globals.get(ptr[at..].trim()).map_or(No, |v| Value(v & mask(bits)))
            }
            "zext" | "sext" | "trunc" => {
                let Some((from, to)) = strip(rest).split_once(" to ") else { return No };
                let Some((ty, v)) = from.trim().split_once(' ') else { return No };
                let (Some(a), Some(b)) = (bits_of(ty), bits_of(to)) else { return No };
                match self.value(v, a) { Value(v) => Value(if op == "sext" { signed(v, a) as u64 & mask(b) } else { v & mask(b) }), k => k }
            }
            "freeze" => { let Some((ty, v)) = rest.split_once(' ') else { return No }; bits_of(ty).map_or(No, |b| self.value(v, b)) }
            "select" => {
                let mut p = strip(rest).splitn(3, ',');
                let (Some(c), Some(x), Some(y)) = (p.next(), p.next(), p.next()) else { return No };
                let Some(c) = c.trim().strip_prefix("i1 ") else { return No };
                let of = |t: &str| t.trim().split_once(' ').and_then(|(ty, v)| bits_of(ty).map(|b| self.value(v, b))).unwrap_or(No);
                match self.value(c, 1) { Not => Not, Value(1) => of(x), Value(_) => of(y), No => match (of(x), of(y)) { (Not, _) | (_, Not) => Not, (a, b) if a == b => a, _ => No } }
            }
            "icmp" => {
                let rest = rest.strip_prefix("samesign ").unwrap_or(rest);
                let Some((how, rest)) = rest.split_once(' ') else { return No };
                let Some((ty, args)) = rest.split_once(' ') else { return No };
                let (Some(b), Some((x, y))) = (bits_of(ty), args.split_once(',')) else { return No };
                let (x, y) = match (self.value(x, b), self.value(y, b)) { (Value(x), Value(y)) => (x, y), (No, _) | (_, No) => return No, _ => return Not };
                let (p, q) = (signed(x, b), signed(y, b));
                Value(match how { "eq" => x == y, "ne" => x != y, "ult" => x < y, "ule" => x <= y, "ugt" => x > y, "uge" => x >= y,
                    "slt" => p < q, "sle" => p <= q, "sgt" => p > q, "sge" => p >= q, _ => return No } as u64)
            }
            "add" | "sub" | "mul" | "and" | "or" | "xor" | "shl" | "lshr" | "ashr" | "udiv" | "urem" => {
                let Some((ty, args)) = strip(rest).split_once(' ') else { return No };
                let (Some(b), Some((x, y))) = (bits_of(ty), args.split_once(',')) else { return No };
                let (x, y) = (self.value(x, b), self.value(y, b));
                // zero and all ones decide alone
                match (op, x, y) { ("and", Value(0), _) | ("and", _, Value(0)) => return Value(0),
                    ("or", Value(v), _) | ("or", _, Value(v)) if v == mask(b) => return Value(v), _ => {} }
                let (x, y) = match (x, y) { (Value(x), Value(y)) => (x, y), (Not, _) | (_, Not) => return Not, _ => return No };
                let v = match op { "add" => x.wrapping_add(y), "sub" => x.wrapping_sub(y), "mul" => x.wrapping_mul(y), "and" => x & y, "or" => x | y, "xor" => x ^ y,
                    "shl" if y < b as u64 => x << y, "lshr" if y < b as u64 => x >> y, "ashr" if y < b as u64 => (signed(x, b) >> y) as u64,
                    "udiv" if y != 0 => x / y, "urem" if y != 0 => x % y, _ => return No };
                Value(v & mask(b))
            }
            _ => No,
        }
    }
    fn follow(&mut self) {
        self.live = vec![false; self.f.blocks.len()]; self.live[0] = true;
        for b in &self.f.blocks { for k in b.first..=b.last {
            if let Some((name, _)) = bare(self.f.lines[k]).split_once(" = ") { if name.starts_with('%') { self.known.insert(name, Known::Not); } }
        } }
        loop {
            let mut changed = false;
            for n in 0..self.f.blocks.len() {
                if !self.live[n] { continue; }
                let b = &self.f.blocks[n];
                for k in b.first..=b.last {
                    let Some((name, def)) = bare(self.f.lines[k]).split_once(" = ") else { continue };
                    if !name.starts_with('%') || self.known.get(name) == Some(&Known::No) { continue; }
                    let before = self.known.get(name).copied().unwrap_or(Known::Not);
                    let mut now = self.result(n, def);
                    // a value only ever goes from unknown to one constant to none
                    if let (Known::Value(a), Known::Value(b)) = (before, now) { if a != b { now = Known::No; } }
                    if now != before && now != Known::Not { self.known.insert(name, now); changed = true; }
                }
                let mut to: Vec<&str> = Vec::new();
                match &b.end {
                    End::Go(l) => to.push(l),
                    End::If(c, x, y) => match self.value(c, 1) { Known::Value(1) => to.push(x), Known::Value(_) => to.push(y), Known::No => to.extend([*x, *y]), Known::Not => {} },
                    End::Switch(v, bits, other, cases) => match self.value(v, *bits) {
                        Known::Value(v) => to.push(cases.iter().find(|c| c.0 == v).map_or(*other, |c| c.1)),
                        Known::No => { to.push(other); to.extend(cases.iter().map(|c| c.1)); }
                        Known::Not => {} },
                    End::Other => {}
                }
                for l in to { if let Some(&t) = self.f.at.get(l) { changed |= self.edges.insert((n, t)); if !self.live[t] { self.live[t] = true; changed = true; } } }
            }
            if !changed { return; }
        }
    }
}

fn strip(mut s: &str) -> &str {
    loop {
        s = s.trim_start();
        let Some(rest) = ["nuw ", "nsw ", "exact ", "nneg ", "disjoint ", "fast "].iter().find_map(|f| s.strip_prefix(f)) else { return s };
        s = rest;
    }
}

/// The function without its dead blocks; None when every block stays and no branch is decided.
fn without_dead(lines: &[&str], globals: &HashMap<String, u64>) -> Option<Vec<String>> {
    let f = split(lines)?;
    // a branch to a block that was not found would be cut off silently
    let there = |l: &&str| f.at.contains_key(*l);
    if !f.blocks.iter().all(|b| match &b.end { End::Go(l) => there(l), End::If(_, x, y) => there(x) && there(y),
        End::Switch(_, _, o, c) => there(o) && c.iter().all(|c| there(&c.1)), End::Other => true }) { return None; }
    let mut r = Run { f: &f, globals, known: HashMap::default(), edges: HashSet::default(), live: Vec::new() };
    r.follow();
    // a live branch on something that never got a value: not understood, so nothing is removed
    if f.blocks.iter().enumerate().any(|(n, b)| r.live[n] && match &b.end {
        End::If(c, ..) => r.value(c, 1) == Known::Not, End::Switch(v, bits, ..) => r.value(v, *bits) == Known::Not, _ => false }) { return None; }
    let decided = |n: usize| -> Option<&str> { match &f.blocks[n].end {
        End::If(c, x, y) => match r.value(c, 1) { Known::Value(v) => Some(if v == 1 { x } else { y }), _ => None },
        End::Switch(v, bits, other, cases) => match r.value(v, *bits) { Known::Value(v) => Some(cases.iter().find(|c| c.0 == v).map_or(*other, |c| c.1)), _ => None },
        _ => None } };
    if r.live.iter().all(|l| *l) && (0..f.blocks.len()).all(|n| decided(n).is_none()) { return None; }
    let mut out = vec![lines[0].to_string()];
    for (n, b) in f.blocks.iter().enumerate() {
        if !r.live[n] { continue; }
        if n > 0 || bare(lines[b.first - 1]).ends_with(':') { if n > 0 { out.push(String::new()); } out.push(format!("{}:", b.name)); }
        let goes = decided(n);
        let mut last = b.last;
        if goes.is_some() && bare(lines[last]).starts_with(']') { while !bare(lines[last]).starts_with("switch ") { last -= 1; } }
        for k in b.first..=b.last {
            let l = lines[k];
            if k < b.phis {
                let (name, def) = bare(l).split_once(" = ")?; let (ty, from) = phi_parts(def)?;
                let mut once = HashSet::default();
                let kept: Vec<String> = from.iter().filter(|(_, p)| f.at.get(*p).is_some_and(|&p| r.edges.contains(&(p, n)) && (decided(p).is_none() || once.insert(p))))
                    .map(|(v, p)| format!("[ {v}, %{p} ]")).collect();
                if kept.is_empty() { return None; }
                out.push(format!("  {name} = phi {ty} {}", kept.join(", ")));
            } else if let (Some(to), true) = (goes, k >= last) {
                if k == last { out.push(format!("  br label %{to}")); }
            } else { out.push(l.to_string()); }
        }
    }
    out.push(lines[lines.len() - 1].to_string());
    Some(out)
}

pub(crate) fn only_live<'a>(ll: &'a str) -> Cow<'a, str> {
    let mut globals: HashMap<String, u64> = crate::meta::static_init_foldable_global_values(ll).into_iter()
        .filter_map(|(n, v)| match v { StaticIntValue::Scalar(v) => Some((n, u64::from(v))), _ => None }).collect();
    // the constants themselves, where they were given a value
    globals.extend(ll.lines().filter(|l| l.starts_with('@') && l.contains("air.fc_initializer")).filter_map(|l| {
        let (name, rest) = l.split_once(" = ")?;
        let (ty, value) = rest.split_once(" constant ")?.1.split(',').next()?.trim().split_once(' ')?;
        Some((name.to_string(), literal(value, bits_of(ty)?)?))
    }));
    if globals.is_empty() { return Cow::Borrowed(ll); }
    let lines: Vec<&str> = ll.split('\n').collect();
    let mut out: Vec<Cow<str>> = Vec::with_capacity(lines.len());
    let (mut at, mut changed) = (0, false);
    while at < lines.len() {
        if !lines[at].starts_with("define ") { out.push(Cow::Borrowed(lines[at])); at += 1; continue; }
        let Some(end) = (at..lines.len()).find(|&k| lines[k] == "}") else { return Cow::Borrowed(ll) };
        let body = &lines[at..=end];
        match (!lines[at].contains("air.static_init")).then(|| without_dead(body, &globals)).flatten() {
            Some(new) => { changed = true; out.extend(new.into_iter().map(Cow::Owned)); }
            None => out.extend(body.iter().map(|l| Cow::Borrowed(*l))),
        }
        at = end + 1;
    }
    if !changed { return Cow::Borrowed(ll); }
    Cow::Owned(without_unused(&out).join("\n"))
}

fn symbols<'a>(line: &'a str) -> impl Iterator<Item = &'a str> {
    line.match_indices('@').filter_map(move |(at, _)| {
        let rest = &line[at + 1..];
        if let Some(quoted) = rest.strip_prefix('"') { return quoted.split('"').next(); }
        let end = rest.find(|c: char| !(c.is_ascii_alphanumeric() || matches!(c, '_' | '.' | '$' | '-'))).unwrap_or(rest.len());
        (end > 0).then(|| &rest[..end])
    })
}

/// Internal functions that nothing left refers to. `llvm.used` and its kind only kept them for the linker.
fn without_unused<'a>(lines: &'a [Cow<'a, str>]) -> Vec<&'a str> {
    // a module of linked functions can hold one name several times: they stay or go together
    let mut bodies: HashMap<&str, Vec<(usize, usize)>> = HashMap::default();
    let mut todo: Vec<&str> = Vec::new();
    let mut at = 0;
    while at < lines.len() {
        let l = &*lines[at];
        if l.starts_with("define ") {
            let end = (at..lines.len()).find(|&k| lines[k] == "}").unwrap_or(lines.len() - 1);
            let name = symbols(l).next().unwrap_or("");
            if name.is_empty() { return lines.iter().map(|l| &**l).collect(); }
            bodies.entry(name).or_default().push((at, end));
            if !l.starts_with("define internal ") || l.contains("air.static_init") { todo.push(name); }
            at = end;
        } else if !l.starts_with("@llvm.") && !l.starts_with("declare ") { todo.extend(symbols(l).skip(usize::from(l.starts_with('@')))); }
        at += 1;
    }
    let mut used: HashSet<&str> = HashSet::default();
    while let Some(name) = todo.pop() {
        let Some(all) = bodies.get(name) else { continue };
        if !used.insert(name) { continue; }
        for &(from, to) in all { for l in &lines[from..=to] { todo.extend(symbols(l)); } }
    }
    let mut gone = vec![false; lines.len()];
    for (name, all) in &bodies { if !used.contains(name) { for &(from, to) in all { gone[from..=to].fill(true); } } }
    lines.iter().zip(gone).filter(|(l, gone)| !gone && !(l.starts_with("@llvm.used") || l.starts_with("@llvm.compiler.used"))).map(|(l, _)| &**l).collect()
}

#[cfg(test)]
mod tests {
    use super::*;
    fn run(body: &str) -> String {
        let text = format!("@c = internal addrspace(2) externally_initialized constant i32 5, section \"air.fc_initializer\", align 4\n@g = internal addrspace(2) global i32 0, align 4\ndefine internal void @init() section \"air.static_init\" {{\n  %1 = load i32, ptr addrspace(2) @c, align 4\n  %2 = and i32 %1, 3\n  store i32 %2, ptr addrspace(2) @g, align 4\n  ret void\n}}\n{body}\n");
        only_live(&text).split_once("@k(").unwrap().1.to_string()
    }
    #[test] fn a_decided_branch_leaves_one_arm() {
        let r = run("define void @k(i32 %0, ptr %1) {\n  %3 = load i32, ptr addrspace(2) @g, align 4\n  %4 = icmp eq i32 %3, 1\n  br i1 %4, label %5, label %7\n\n5:                                                ; preds = %2\n  %6 = add i32 %0, 1\n  br label %8\n\n7:                                                ; preds = %2\n  call void @dead()\n  br label %8\n\n8:                                                ; preds = %7, %5\n  %9 = phi i32 [ %6, %5 ], [ 0, %7 ]\n  store i32 %9, ptr %1\n  ret void\n}");
        assert!(r.contains("br label %5") && !r.contains("@dead") && !r.contains("\n7:") && r.contains("%9 = phi i32 [ %6, %5 ]\n"), "{r}");
    }
    #[test] fn a_switch_and_what_a_merge_makes_of_it() {
        let r = run("define void @k(ptr %0) {\nentry:\n  %s = load i32, ptr addrspace(2) @c, align 4\n  switch i32 %s, label %other [\n    i32 4, label %four\n    i32 5, label %five\n    i32 6, label %five\n  ]\n\nfour:\n  br label %end\n\nfive:\n  %w = phi i32 [ 7, %entry ], [ 7, %entry ]\n  br label %end\n\nother:\n  br label %end\n\nend:\n  %v = phi i32 [ 1, %four ], [ %w, %five ], [ 3, %other ]\n  %q = icmp sgt i32 %v, -2\n  br i1 %q, label %yes, label %no\n\nyes:\n  ret void\n\nno:\n  call void @dead()\n  ret void\n}");
        assert!(r.contains("br label %five") && r.contains("%w = phi i32 [ 7, %entry ]\n") && r.contains("br label %yes") && !r.contains("@dead") && !r.contains("four:") && !r.contains("switch"), "{r}");
    }
    #[test] fn a_function_only_dead_code_called_is_gone() {
        let r = run("define void @k(ptr %0) {\n  %2 = load i32, ptr addrspace(2) @g, align 4\n  %3 = icmp ugt i32 %2, 3\n  br i1 %3, label %4, label %5\n\n4:\n  call void @\"a b\"()\n  br label %5\n\n5:\n  call void @kept()\n  ret void\n}\n\ndefine internal void @\"a b\"() {\n  call void @deeper()\n  ret void\n}\n\ndefine internal void @deeper() {\n  ret void\n}\n\ndefine internal void @kept() {\n  ret void\n}");
        assert!(!r.contains("a b") && !r.contains("deeper") && r.contains("define internal void @kept"), "{r}");
    }
    #[test] fn a_branch_on_a_parameter_keeps_both_arms() {
        let r = run("define void @k(i32 %0, i1 %1) {\n  %3 = load i32, ptr addrspace(2) @g, align 4\n  %4 = icmp eq i32 %3, 1\n  br i1 %4, label %5, label %9\n\n5:\n  %6 = icmp eq i32 %0, 4\n  br i1 %6, label %7, label %8\n\n7:\n  call void @one()\n  br i1 %1, label %8, label %10\n\n8:\n  call void @two()\n  ret void\n\n9:\n  call void @dead()\n  ret void\n\n10:\n  call void @three()\n  ret void\n}");
        assert!(["@one", "@two", "@three", "br i1 %6, label %7, label %8", "br i1 %1, label %8, label %10"].iter().all(|t| r.contains(t)) && !r.contains("@dead"), "{r}");
    }
    #[test] fn a_loop_whose_count_is_not_known_stays() {
        let body = "define void @k(i32 %0) {\n  br label %2\n\n2:\n  %3 = phi i32 [ 0, %1 ], [ %4, %2 ]\n  %4 = add i32 %3, 1\n  %5 = icmp ult i32 %4, %0\n  br i1 %5, label %2, label %6\n\n6:\n  ret void\n}";
        assert!(run(body).contains("br i1 %5, label %2, label %6"));
        // counted: the first test is decided only for the first round
        assert!(run(&body.replace("%4, %0", "%4, 3")).contains("br i1 %5, label %2, label %6"));
    }
}
