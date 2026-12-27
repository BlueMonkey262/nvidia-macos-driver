//! Local objects whose addresses Vulkan cannot carry, kept in one block of private words.
//!
//! A pointer to a local object may only be used where SPIR-V can see which object it points into. Blender's Cycles does
//! more with them: `closure_alloc` returns the address of an element of `sd->closure[]` or null, callers compare it with
//! null, merge it with others and keep addresses inside other closures; and a smaller stack buffer of bytes is used as a
//! `ShaderData`. Such a module was refused ("pointer phi ... has differing structural sources", an access chain that
//! "selects member 6 of a struct with 1 members").
//!
//! Here an address in the shader's own memory becomes what it is on the hardware: a byte offset. Every object that is
//! used that way gets a fixed place in `@m2v.stack`, an array of 32-bit words private to the thread; its pointers become
//! `i32` values (0 is null), and its loads and stores read and write words of the array. Which objects those are is
//! decided for the whole module at once, by following every address through casts, merges, calls and memory. All the
//! others stay as they are, so that small locals can still live in registers.
//!
//! None when nothing in the module needs it, or when an address goes somewhere this cannot follow.

use super::inline::{block_label_id, last_local_token, matching_paren, parse_def_header, parse_items, render, Item};
use super::ir::LlType;
use super::lex::{split_top_level, strip_comment};
use super::parse::parse_type;
use crate::fxhash::HashMap;

const STACK: &str = "@m2v.stack";
/// The first object starts here: offset 0 is the null pointer.
const FIRST: u32 = 16;
/// NVIDIA's compilers stop at 512 KB per thread; this is far below what a driver has to provide for one shader.
const LIMIT: u32 = 256 * 1024;

thread_local! {
    /// The line being read, to name the one that stopped it (METAL2VULKAN_UNMODELED_WHY=1).
    static AT: std::cell::RefCell<String> = const { std::cell::RefCell::new(String::new()) };
}

fn reading(line: &str) {
    AT.with(|at| {
        let mut at = at.borrow_mut();
        at.clear();
        at.push_str(line);
    });
}

type Named = HashMap<String, LlType>;

fn resolve<'a>(mut ty: &'a LlType, named: &'a Named) -> Option<&'a LlType> {
    for _ in 0..32 {
        match ty {
            LlType::Named(name) => ty = named.get(name)?,
            other => return Some(other),
        }
    }
    None
}

fn round_up(value: u32, align: u32) -> Option<u32> {
    Some(value.checked_add(align - 1)? / align * align)
}

/// Size as an array element, and alignment.
fn layout(ty: &LlType, named: &Named) -> Option<(u32, u32)> {
    Some(match resolve(ty, named)? {
        LlType::Bool => (1, 1),
        LlType::Half | LlType::BFloat => (2, 2),
        LlType::Float => (4, 4),
        LlType::Int(bits) => {
            let bytes = bits.div_ceil(8).next_power_of_two();
            (bytes, bytes)
        }
        LlType::Ptr(_) => (8, 8),
        LlType::Vector(element, lanes) => {
            let bytes = (layout(element, named)?.0 * lanes).next_power_of_two();
            (bytes, bytes)
        }
        LlType::Array(element, count) => {
            let (size, align) = layout(element, named)?;
            (size.checked_mul(*count)?, align)
        }
        LlType::Struct(fields) => {
            let (mut at, mut most) = (0u32, 1);
            for field in fields {
                let (size, align) = layout(field, named)?;
                at = round_up(at, align)?.checked_add(size)?;
                most = most.max(align);
            }
            (round_up(at, most)?, most)
        }
        _ => return None,
    })
}

fn member(ty: &LlType, index: u32, named: &Named) -> Option<(u32, LlType)> {
    match resolve(ty, named)? {
        LlType::Struct(fields) => {
            let mut at = 0;
            for (n, field) in fields.iter().enumerate() {
                let (size, align) = layout(field, named)?;
                at = round_up(at, align)?;
                if n as u32 == index {
                    return Some((at, field.clone()));
                }
                at += size;
            }
            None
        }
        LlType::Array(element, _) | LlType::Vector(element, _) => {
            Some((layout(element, named)?.0.checked_mul(index)?, (**element).clone()))
        }
        _ => None,
    }
}

/// How much of `text` its leading type takes.
fn type_len(text: &str) -> usize {
    let bytes = text.as_bytes();
    let (mut depth, mut quoted) = (0i32, false);
    for (i, &b) in bytes.iter().enumerate() {
        match b {
            b'"' => quoted = !quoted,
            _ if quoted => {}
            b'<' | b'[' | b'{' | b'(' => depth += 1,
            b'>' | b']' | b'}' | b')' => depth -= 1,
            b' ' if depth == 0 && !text[i..].starts_with(" addrspace(") => return i,
            _ => {}
        }
    }
    text.len()
}

fn split_type(text: &str) -> (&str, &str) {
    let text = text.trim();
    let end = type_len(text);
    (&text[..end], text[end..].trim())
}

fn is_local_ptr(ty: &str) -> bool {
    ty == "ptr"
}

/// What follows `start`, whose last word is a pointer into the thread's own memory and not one into another space.
fn after_local<'a>(text: &'a str, start: &str) -> Option<&'a str> {
    text.strip_prefix(start).filter(|rest| !rest.starts_with("addrspace("))
}

/// `%name` of an operand that is one, without the attributes before it.
fn operand(chunk: &str) -> &str {
    chunk.trim().rsplit(' ').next().unwrap_or("")
}

struct Call<'a> {
    result: Option<&'a str>,
    /// between `=` and the return type: `tail call fast fastcc`
    prefix: &'a str,
    ret: &'a str,
    callee: &'a str,
    args: Vec<&'a str>,
}

fn parse_call(line: &str) -> Option<Call<'_>> {
    let (result, rest) = match line.split_once(" = ") {
        Some((name, rest)) if name.starts_with('%') => (Some(name), rest),
        _ => (None, line),
    };
    if !["call ", "tail call ", "musttail call ", "notail call "].iter().any(|k| rest.starts_with(k)) {
        return None;
    }
    let at = rest.find(" @")? + 1;
    let open = at + rest[at..].find('(')?;
    let close = matching_paren(rest, open)?;
    // the return type is the last type before the callee; attributes and flags stand before it
    let head = rest[..at].trim_end();
    let start = if head.ends_with('}') || head.ends_with(']') || head.ends_with('>') {
        let (from, to) = match head.as_bytes()[head.len() - 1] {
            b'}' => (b'{', b'}'),
            b']' => (b'[', b']'),
            _ => (b'<', b'>'),
        };
        let mut depth = 0;
        head.bytes().enumerate().rev().find_map(|(i, b)| {
            if b == to { depth += 1 } else if b == from { depth -= 1 }
            (depth == 0).then_some(i)
        })?
    } else if head.ends_with(')') {
        head.rfind("ptr addrspace(")?
    } else {
        head.rfind(' ')? + 1
    };
    let args = &rest[open + 1..close];
    Some(Call {
        result,
        prefix: head[..start].trim_end(),
        ret: &head[start..],
        callee: &rest[at..open],
        args: if args.trim().is_empty() { Vec::new() } else { split_top_level(args, ',').into_iter().map(str::trim).collect() },
    })
}

struct Function {
    name: String,
    header: String,
    params: Vec<(String, String)>, // (type and attributes, name)
    body: Vec<String>,
}

/// Which addresses belong together, over the whole module.
#[derive(Default)]
struct Groups {
    ids: HashMap<(usize, String), usize>,
    parent: Vec<usize>,
    /// the group of the addresses kept in this group's memory
    inside: Vec<Option<usize>>,
    needed: Vec<bool>,
}

impl Groups {
    fn id(&mut self, function: usize, name: &str) -> usize {
        if let Some(id) = self.ids.get(&(function, name.to_string())) {
            return self.find(*id);
        }
        let id = self.fresh();
        self.ids.insert((function, name.to_string()), id);
        id
    }

    fn fresh(&mut self) -> usize {
        self.parent.push(self.parent.len());
        self.inside.push(None);
        self.needed.push(false);
        self.parent.len() - 1
    }

    fn find(&self, mut id: usize) -> usize {
        while self.parent[id] != id {
            id = self.parent[id];
        }
        id
    }

    fn join(&mut self, a: usize, b: usize) {
        let mut todo = vec![(a, b)];
        while let Some((a, b)) = todo.pop() {
            let (a, b) = (self.find(a), self.find(b));
            if a == b {
                continue;
            }
            self.parent[b] = a;
            self.needed[a] |= self.needed[b];
            match (self.inside[a], self.inside[b]) {
                (Some(x), Some(y)) => todo.push((x, y)),
                (None, y) => self.inside[a] = y,
                _ => {}
            }
        }
    }

    fn need(&mut self, id: usize) {
        let id = self.find(id);
        self.needed[id] = true;
    }

    fn contents(&mut self, id: usize) -> usize {
        let id = self.find(id);
        if self.inside[id].is_none() {
            self.inside[id] = Some(self.fresh());
        }
        // an address kept in memory is a word of the stack, and so is the memory that keeps it
        self.needed[id] = true;
        let inside = self.find(self.inside[id].unwrap());
        self.needed[inside] = true;
        inside
    }

    fn holds(&self, function: usize, name: &str) -> bool {
        self.ids.get(&(function, name.to_string())).is_some_and(|id| self.needed[self.find(*id)])
    }
}

/// `phi ptr [ %a, %x ], [ null, %y ]` -> its values and labels.
fn phi_arms(rest: &str) -> Vec<(&str, &str)> {
    let mut arms = Vec::new();
    let mut rest = rest;
    while let Some(open) = rest.find('[') {
        let Some(close) = rest[open..].find(']') else { break };
        if let Some((value, label)) = rest[open + 1..open + close].split_once(',') {
            arms.push((value.trim(), label.trim()));
        }
        rest = &rest[open + close + 1..];
    }
    arms
}

fn is_lifetime(callee: &str) -> bool {
    callee.starts_with("@llvm.lifetime.")
}

/// A stack object declared as plain bytes and then used as something else.
fn is_bytes(ty: &LlType, named: &Named) -> bool {
    match resolve(ty, named) {
        Some(LlType::Struct(fields)) => fields.len() == 1 && is_bytes(&fields[0], named),
        Some(LlType::Array(element, _)) => matches!(**element, LlType::Int(8)),
        _ => false,
    }
}

fn collect(functions: &[Function], by_name: &HashMap<String, usize>, named: &Named) -> Option<Groups> {
    let mut groups = Groups::default();
    for (f, function) in functions.iter().enumerate() {
        let mut bytes: Vec<String> = Vec::new();
        for (ty, name) in &function.params {
            if is_local_ptr(split_type(ty).0) {
                groups.id(f, name);
            }
        }
        for line in &function.body {
            reading(line);
            let t = strip_comment(line).trim();
            if !t.contains("ptr") && !t.contains("alloca") {
                continue;
            }
            if let Some(call) = parse_call(t) {
                if is_lifetime(call.callee) {
                    continue;
                }
                let target = by_name.get(call.callee).copied();
                for (n, arg) in call.args.iter().enumerate() {
                    if !is_local_ptr(split_type(arg).0) || !operand(arg).starts_with('%') {
                        continue;
                    }
                    let id = groups.id(f, operand(arg));
                    match target {
                        Some(target) => {
                            let param = functions[target].params.get(n)?.1.clone();
                            let param = groups.id(target, &param);
                            groups.join(param, id);
                        }
                        None if call.callee.starts_with("@llvm.memcpy.p0.p0") && n == 1 => {
                            let to = groups.id(f, operand(call.args[0]));
                            groups.join(to, id);
                        }
                        None => {}
                    }
                }
                if let (true, Some(result), Some(target)) = (is_local_ptr(call.ret), call.result, target) {
                    let id = groups.id(f, result);
                    let returned = groups.id(target, "ret");
                    groups.join(returned, id);
                }
                continue;
            }
            if let Some(value) = after_local(t, "ret ptr ") {
                if value.starts_with('%') {
                    let (id, returned) = (groups.id(f, value), groups.id(f, "ret"));
                    groups.join(returned, id);
                }
                // which object a returned address belongs to depends on the path taken
                let returned = groups.id(f, "ret");
                groups.need(returned);
                continue;
            }
            if let Some(stored) = after_local(t, "store ptr ") {
                let parts = split_top_level(stored, ',');
                let to = operand(parts.get(1)?);
                if is_local_ptr(split_type(parts[1]).0) && to.starts_with('%') {
                    let to = groups.id(f, to);
                    let inside = groups.contents(to);
                    if parts[0].trim().starts_with('%') {
                        let value = groups.id(f, parts[0].trim());
                        groups.join(inside, value);
                    }
                }
                continue;
            }
            let Some((name, rest)) = t.split_once(" = ") else { continue };
            if let Some(object) = rest.strip_prefix("alloca ") {
                groups.id(f, name);
                if parse_type(split_type(&split_top_level(object, ',')[0]).0).is_ok_and(|ty| is_bytes(&ty, named)) {
                    bytes.push(name.to_string());
                }
            } else if let Some(gep) = rest.strip_prefix("getelementptr ") {
                let gep = gep.strip_prefix("inbounds ").unwrap_or(gep);
                let parts = split_top_level(gep, ',');
                if is_local_ptr(split_type(parts.get(1)?).0) && operand(parts[1]).starts_with('%') {
                    let (base, id) = (groups.id(f, operand(parts[1])), groups.id(f, name));
                    groups.join(base, id);
                    if bytes.iter().any(|b| b == operand(parts[1]))
                        && !parse_type(parts[0].trim()).is_ok_and(|ty| ty == LlType::Int(8) || is_bytes(&ty, named))
                    {
                        groups.need(base);
                    }
                }
            } else if let Some(cast) = after_local(rest, "bitcast ptr ") {
                let from = cast.split(' ').next()?;
                if from.starts_with('%') {
                    let (base, id) = (groups.id(f, from), groups.id(f, name));
                    groups.join(base, id);
                    // the cast names no type, so what the bytes are used as shows only at its uses
                    if bytes.iter().any(|b| b == from) && !only_lifetime_uses(&function.body, name) {
                        bytes.push(name.to_string());
                    }
                }
            } else if let Some(arms) = after_local(rest, "phi ptr ") {
                let id = groups.id(f, name);
                groups.need(id);
                for (value, _) in phi_arms(arms) {
                    if value.starts_with('%') {
                        let value = groups.id(f, value);
                        groups.join(id, value);
                    }
                }
            } else if rest.starts_with("select ") {
                let parts = split_top_level(rest, ',');
                if parts.len() >= 3 && is_local_ptr(split_type(parts[1]).0) {
                    let id = groups.id(f, name);
                    groups.need(id);
                    for part in &parts[1..3] {
                        if operand(part).starts_with('%') {
                            let value = groups.id(f, operand(part));
                            groups.join(id, value);
                        }
                    }
                }
            } else if let Some((from, _)) = rest.strip_prefix("load ptr, ").map(|r| r.split_once(',').unwrap_or((r, ""))) {
                if is_local_ptr(split_type(from).0) && operand(from).starts_with('%') {
                    let from = groups.id(f, operand(from));
                    let inside = groups.contents(from);
                    let id = groups.id(f, name);
                    groups.join(inside, id);
                }
            }
        }
        // bytes handed to a helper that takes them for its own type
        for line in &function.body {
            reading(line);
            let t = strip_comment(line).trim();
            let Some(call) = parse_call(t) else { continue };
            if !by_name.contains_key(call.callee) {
                continue;
            }
            for arg in &call.args {
                if bytes.iter().any(|b| b == operand(arg)) {
                    let id = groups.id(f, operand(arg));
                    groups.need(id);
                }
            }
        }
    }
    Some(groups)
}

fn only_lifetime_uses(body: &[String], name: &str) -> bool {
    body.iter().all(|line| {
        !super::inline::mentions(line, name) || line.trim().starts_with(&format!("{name} = ")) || line.contains("@llvm.lifetime.")
    })
}

/// Writes one function's new lines.
struct Writer<'a> {
    named: &'a Named,
    words: String, // `[N x i32]`, filled in at the end
    lines: Vec<String>,
    next: usize,
}

impl Writer<'_> {
    fn value(&mut self, text: &str) -> String {
        let name = format!("%m2v.sk{}", self.next);
        self.next += 1;
        self.lines.push(format!("  {name} = {text}"));
        name
    }

    fn plus(&mut self, base: &str, add: u32) -> String {
        match (base.parse::<u32>(), add) {
            (_, 0) => base.to_string(),
            (Ok(base), _) => (base + add).to_string(),
            _ => self.value(&format!("add i32 {base}, {add}")),
        }
    }

    fn word(&mut self, offset: &str) -> String {
        let index = match offset.parse::<u32>() {
            Ok(offset) => (offset / 4).to_string(),
            Err(_) => self.value(&format!("lshr i32 {offset}, 2")),
        };
        let words = self.words.clone();
        self.value(&format!("getelementptr inbounds {words}, ptr {STACK}, i32 0, i32 {index}"))
    }

    fn read_word(&mut self, offset: &str) -> String {
        let at = self.word(offset);
        self.value(&format!("load i32, ptr {at}, align 4"))
    }

    fn write_word(&mut self, offset: &str, value: &str) {
        let at = self.word(offset);
        self.lines.push(format!("  store i32 {value}, ptr {at}, align 4"));
    }

    /// The bit position of a value narrower than a word inside its word.
    fn shift(&mut self, offset: &str) -> String {
        match offset.parse::<u32>() {
            Ok(offset) => (offset % 4 * 8).to_string(),
            Err(_) => {
                let bytes = self.value(&format!("and i32 {offset}, 3"));
                self.value(&format!("shl i32 {bytes}, 3"))
            }
        }
    }

    fn load(&mut self, ty: &LlType, offset: &str) -> Option<String> {
        let resolved = resolve(ty, self.named)?.clone();
        Some(match &resolved {
            LlType::Int(32) => self.read_word(offset),
            LlType::Ptr(0) => self.read_word(offset),
            LlType::Float => {
                let word = self.read_word(offset);
                self.value(&format!("bitcast i32 {word} to float"))
            }
            LlType::Bool | LlType::Int(8) | LlType::Int(16) | LlType::Half | LlType::BFloat => {
                let word = self.read_word(offset);
                let shift = self.shift(offset);
                let moved = self.value(&format!("lshr i32 {word}, {shift}"));
                match resolved {
                    LlType::Bool => self.value(&format!("trunc i32 {moved} to i1")),
                    LlType::Int(bits) => self.value(&format!("trunc i32 {moved} to i{bits}")),
                    _ => {
                        let bits = self.value(&format!("trunc i32 {moved} to i16"));
                        let ty = type_text(&resolved)?;
                        self.value(&format!("bitcast i16 {bits} to {ty}"))
                    }
                }
            }
            LlType::Int(64) | LlType::Ptr(_) => {
                let low = self.read_word(offset);
                let above = self.plus(offset, 4);
                let high = self.read_word(&above);
                let low = self.value(&format!("zext i32 {low} to i64"));
                let high = self.value(&format!("zext i32 {high} to i64"));
                let high = self.value(&format!("shl i64 {high}, 32"));
                let whole = self.value(&format!("or i64 {low}, {high}"));
                match resolved {
                    LlType::Ptr(space) => self.value(&format!("inttoptr i64 {whole} to ptr addrspace({space})")),
                    _ => whole,
                }
            }
            LlType::Vector(element, lanes) => {
                let (size, element_ty, text) = (layout(element, self.named)?.0, type_text(element)?, type_text(&resolved)?);
                let mut whole = "undef".to_string();
                for lane in 0..*lanes {
                    let at = self.plus(offset, lane * size);
                    let part = self.load(element, &at)?;
                    whole = self.value(&format!("insertelement {text} {whole}, {element_ty} {part}, i64 {lane}"));
                }
                whole
            }
            LlType::Array(..) | LlType::Struct(_) => {
                let text = type_text(ty)?;
                let mut whole = "undef".to_string();
                for n in 0..members(&resolved) {
                    let (add, member_ty) = member(&resolved, n, self.named)?;
                    let at = self.plus(offset, add);
                    let part = self.load(&member_ty, &at)?;
                    let member_text = type_text(&member_ty)?;
                    whole = self.value(&format!("insertvalue {text} {whole}, {member_text} {part}, {n}"));
                }
                whole
            }
            _ => return None,
        })
    }

    fn store(&mut self, ty: &LlType, value: &str, offset: &str) -> Option<()> {
        if value == "undef" || value == "poison" {
            return Some(());
        }
        let resolved = resolve(ty, self.named)?.clone();
        match &resolved {
            LlType::Int(32) => self.write_word(offset, value),
            LlType::Ptr(0) => {
                self.write_word(offset, if value == "null" { "0" } else { value });
                let above = self.plus(offset, 4);
                self.write_word(&above, "0");
            }
            LlType::Float => {
                let bits = self.value(&format!("bitcast float {value} to i32"));
                self.write_word(offset, &bits);
            }
            LlType::Bool | LlType::Int(8) | LlType::Int(16) | LlType::Half | LlType::BFloat => {
                let (wide, mask) = match resolved {
                    LlType::Bool => (self.value(&format!("zext i1 {value} to i32")), 0xffu32),
                    LlType::Int(8) => (self.value(&format!("zext i8 {value} to i32")), 0xff),
                    LlType::Int(_) => (self.value(&format!("zext i16 {value} to i32")), 0xffff),
                    _ => {
                        let ty = type_text(&resolved)?;
                        let bits = self.value(&format!("bitcast {ty} {value} to i16"));
                        (self.value(&format!("zext i16 {bits} to i32")), 0xffff)
                    }
                };
                let shift = self.shift(offset);
                let old = self.read_word(offset);
                let hole = self.value(&format!("shl i32 {mask}, {shift}"));
                let keep = self.value(&format!("xor i32 {hole}, -1"));
                let kept = self.value(&format!("and i32 {old}, {keep}"));
                let moved = self.value(&format!("shl i32 {wide}, {shift}"));
                let word = self.value(&format!("or i32 {kept}, {moved}"));
                self.write_word(offset, &word);
            }
            LlType::Int(64) | LlType::Ptr(_) => {
                let bits = match resolved {
                    LlType::Ptr(_) if value == "null" => "0".to_string(),
                    LlType::Ptr(space) => self.value(&format!("ptrtoint ptr addrspace({space}) {value} to i64")),
                    _ => value.to_string(),
                };
                let low = self.value(&format!("trunc i64 {bits} to i32"));
                let high = self.value(&format!("lshr i64 {bits}, 32"));
                let high = self.value(&format!("trunc i64 {high} to i32"));
                self.write_word(offset, &low);
                let above = self.plus(offset, 4);
                self.write_word(&above, &high);
            }
            LlType::Vector(element, lanes) => {
                let (size, text) = (layout(element, self.named)?.0, type_text(&resolved)?);
                for lane in 0..*lanes {
                    let part = if value == "zeroinitializer" {
                        zero(element)?.to_string()
                    } else {
                        self.value(&format!("extractelement {text} {value}, i64 {lane}"))
                    };
                    let at = self.plus(offset, lane * size);
                    self.store(element, &part, &at)?;
                }
            }
            LlType::Array(..) | LlType::Struct(_) => {
                let text = type_text(ty)?;
                for n in 0..members(&resolved) {
                    let (add, member_ty) = member(&resolved, n, self.named)?;
                    let part = if value == "zeroinitializer" {
                        zero(resolve(&member_ty, self.named)?)?.to_string()
                    } else {
                        self.value(&format!("extractvalue {text} {value}, {n}"))
                    };
                    let at = self.plus(offset, add);
                    self.store(&member_ty, &part, &at)?;
                }
            }
            _ => return None,
        }
        Some(())
    }

    /// `base` plus what a getelementptr's indices add.
    fn address(&mut self, source: &str, base: &str, indices: &[&str]) -> Option<String> {
        let mut ty = parse_type(source.trim()).ok()?;
        let mut fixed = 0u32;
        let mut sum = base.to_string();
        for (n, index) in indices.iter().enumerate() {
            let (index_ty, index) = split_type(index);
            let constant = index.parse::<i64>().ok();
            let stride = if n == 0 { layout(&ty, self.named)?.0 } else { 0 };
            if n > 0 {
                if let Some(constant) = constant.and_then(|c| u32::try_from(c).ok()) {
                    let (add, inner) = member(&ty, constant, self.named)?;
                    fixed = fixed.wrapping_add(add);
                    ty = inner;
                    continue;
                }
            }
            let stride = if n == 0 {
                stride
            } else {
                let (stride, inner) = member(&ty, 1, self.named).or_else(|| member(&ty, 0, self.named))?;
                if matches!(resolve(&ty, self.named)?, LlType::Struct(_)) {
                    return None;
                }
                ty = inner;
                stride
            };
            if let Some(constant) = constant {
                fixed = fixed.wrapping_add((constant as u32).wrapping_mul(stride));
                continue;
            }
            let index = match index_ty {
                "i32" => index.to_string(),
                "i64" => self.value(&format!("trunc i64 {index} to i32")),
                _ => self.value(&format!("sext {index_ty} {index} to i32")),
            };
            let scaled = if stride == 1 { index } else { self.value(&format!("mul i32 {index}, {stride}")) };
            sum = if sum == "0" { scaled } else { self.value(&format!("add i32 {sum}, {scaled}")) };
        }
        Some(if fixed == 0 {
            sum
        } else if let Ok(sum) = sum.parse::<u32>() {
            sum.wrapping_add(fixed).to_string()
        } else {
            self.value(&format!("add i32 {sum}, {}", fixed as i32))
        })
    }
}

fn members(ty: &LlType) -> u32 {
    match ty {
        LlType::Struct(fields) => fields.len() as u32,
        LlType::Array(_, count) => *count,
        _ => 0,
    }
}

fn zero(ty: &LlType) -> Option<&'static str> {
    Some(match ty {
        LlType::Int(_) => "0",
        LlType::Bool => "false",
        LlType::Float | LlType::Half | LlType::BFloat => "0.000000e+00",
        LlType::Ptr(_) => "null",
        _ => "zeroinitializer",
    })
}

fn type_text(ty: &LlType) -> Option<String> {
    Some(match ty {
        LlType::Bool => "i1".into(),
        LlType::Float => "float".into(),
        LlType::Half => "half".into(),
        LlType::BFloat => "bfloat".into(),
        LlType::Int(bits) => format!("i{bits}"),
        LlType::Ptr(0) => "i32".into(),
        LlType::Ptr(space) => format!("ptr addrspace({space})"),
        LlType::Vector(element, lanes) => format!("<{lanes} x {}>", type_text(element)?),
        LlType::Array(element, count) => format!("[{count} x {}]", type_text(element)?),
        LlType::Named(name) => name.clone(),
        LlType::Struct(fields) => {
            format!("{{ {} }}", fields.iter().map(type_text).collect::<Option<Vec<_>>>()?.join(", "))
        }
        _ => return None,
    })
}

fn offset_of(value: &str) -> &str {
    if value == "null" || value == "undef" || value == "poison" { "0" } else { value }
}

pub(crate) fn keep_objects_in_stack_memory(san_ll: &str) -> Option<String> {
    reading("");
    let kept = keep(san_ll);
    if kept.is_none() && std::env::var_os("METAL2VULKAN_UNMODELED_WHY").is_some() {
        AT.with(|at| eprintln!("stack memory: stopped at `{}`", at.borrow()));
    }
    kept
}

fn keep(san_ll: &str) -> Option<String> {
    let items = parse_items(san_ll)?;
    let named: Named = san_ll
        .lines()
        .filter_map(|line| {
            let (name, definition) = line.split_once(" = type ")?;
            // packed layouts are not modelled
            (!definition.starts_with("<{")).then_some(())?;
            Some((name.to_string(), parse_type(definition).ok()?))
        })
        .collect();
    let mut functions = Vec::new();
    for item in &items {
        let Item::Func(f) = item else { continue };
        let sig = parse_def_header(&f.header)?;
        let open = f.header.find(&format!("{}(", sig.name))? + sig.name.len();
        let inside = &f.header[open + 1..matching_paren(&f.header, open)?];
        let params = if inside.trim().is_empty() { Vec::new() } else {
            split_top_level(inside, ',').into_iter().map(|p| {
                let name = last_local_token(p).unwrap_or("").to_string();
                (p.trim().to_string(), name)
            }).collect()
        };
        functions.push(Function { name: sig.name, header: f.header.clone(), params, body: f.body.clone() });
    }
    let by_name: HashMap<String, usize> = functions.iter().enumerate().map(|(n, f)| (f.name.clone(), n)).collect();
    let groups = collect(&functions, &by_name, &named)?;
    if !groups.needed.iter().any(|n| *n) {
        return None;
    }

    // where each function's objects go: behind those of everything that can be calling it
    let mut own: Vec<HashMap<String, u32>> = Vec::new();
    let mut sizes = Vec::new();
    let mut callees: Vec<Vec<usize>> = Vec::new();
    for (f, function) in functions.iter().enumerate() {
        let (mut at, mut places, mut called) = (0u32, HashMap::default(), Vec::new());
        for line in &function.body {
            reading(line);
            let t = strip_comment(line).trim();
            if let Some(call) = parse_call(t) {
                called.extend(by_name.get(call.callee));
            }
            let Some((name, object)) = t.split_once(" = alloca ") else { continue };
            if !groups.holds(f, name) {
                continue;
            }
            let parts = split_top_level(object, ',');
            let (size, align) = layout(&parse_type(parts[0].trim()).ok()?, &named)?;
            let count = match parts.get(1).map(|p| split_type(p)) {
                Some((ty, count)) if ty.starts_with('i') => count.parse::<u32>().ok()?,
                _ => 1,
            };
            at = round_up(at, align.max(4))?;
            places.insert(name.to_string(), at);
            at = at.checked_add(size.checked_mul(count)?)?;
        }
        own.push(places);
        sizes.push(round_up(at, 16)?);
        callees.push(called);
    }
    let mut start = vec![FIRST; functions.len()];
    let mut end = FIRST;
    for round in 0..=functions.len() {
        let mut moved = false;
        for f in 0..functions.len() {
            let behind = start[f].checked_add(sizes[f])?;
            end = end.max(behind);
            if end > LIMIT {
                return None;
            }
            for &callee in &callees[f] {
                if start[callee] < behind {
                    start[callee] = behind;
                    moved = true;
                }
            }
        }
        if !moved {
            break;
        }
        if round == functions.len() {
            return None; // calls that go round in a ring
        }
    }
    let words = format!("[{} x i32]", end / 4);

    let mut bodies = Vec::new();
    for (f, function) in functions.iter().enumerate() {
        bodies.push(rewrite(f, function, &functions, &by_name, &groups, &own[f], start[f], &words, &named)?);
    }
    let mut out_items = Vec::with_capacity(items.len() + 1);
    let mut bodies = bodies.into_iter();
    let mut declared = false;
    for item in items {
        match item {
            Item::Func(mut f) => {
                if !declared {
                    out_items.push(Item::Raw(vec![format!("{STACK} = internal global {words} undef, align 16"), String::new()]));
                    declared = true;
                }
                (f.header, f.body) = bodies.next()?;
                out_items.push(Item::Func(f));
            }
            raw => out_items.push(raw),
        }
    }
    Some(render(&out_items, san_ll.ends_with('\n')))
}

#[allow(clippy::too_many_arguments)]
fn rewrite(
    f: usize,
    function: &Function,
    functions: &[Function],
    by_name: &HashMap<String, usize>,
    groups: &Groups,
    places: &HashMap<String, u32>,
    start: u32,
    words: &str,
    named: &Named,
) -> Option<(String, Vec<String>)> {
    let holds = |name: &str| groups.holds(f, name);
    let mut header = function.header.clone();
    for (text, name) in &function.params {
        if is_local_ptr(split_type(text).0) && holds(name) {
            if text.contains("byval(") {
                return None;
            }
            header = header.replacen(text.as_str(), &format!("i32 {name}"), 1);
        }
    }
    if groups.holds(f, "ret") {
        let at = header.find(&format!(" {}(", function.name))?;
        let ty = header[..at].rfind("ptr")?;
        header = format!("{}i32{}", &header[..ty], &header[at..]);
        for word in ["nonnull ", "noundef ", "noalias "] {
            let at = header.find(&function.name)?;
            header = header[..at].replace(word, "") + &header[at..];
        }
    }
    let mut w = Writer { named, words: words.to_string(), lines: Vec::new(), next: 0 };
    for line in &function.body {
        reading(line);
        let t = strip_comment(line).trim();
        if block_label_id(line).is_some() || !t.contains("ptr") && !t.contains("alloca") {
            w.lines.push(line.clone());
            continue;
        }
        if let Some(call) = parse_call(t) {
            let held: Vec<bool> = call.args.iter()
                .map(|arg| is_local_ptr(split_type(arg).0) && holds(operand(arg))).collect();
            if is_lifetime(call.callee) {
                if !held.iter().any(|h| *h) {
                    w.lines.push(line.clone());
                }
                continue;
            }
            if let Some(target) = by_name.get(call.callee) {
                let mut args = Vec::new();
                for (arg, (_, param)) in call.args.iter().zip(&functions[*target].params) {
                    args.push(if is_local_ptr(split_type(arg).0) && groups.holds(*target, param) {
                        format!("i32 {}", offset_of(operand(arg)))
                    } else {
                        arg.to_string()
                    });
                }
                let ret = if is_local_ptr(call.ret) && groups.holds(*target, "ret") { "i32" } else { call.ret };
                let mut prefix = call.prefix.to_string();
                if ret != call.ret {
                    prefix = prefix.replace(" nonnull", "").replace(" noundef", "").replace(" noalias", "");
                }
                let result = call.result.map(|r| format!("{r} = ")).unwrap_or_default();
                w.lines.push(format!("  {result}{prefix} {ret} {}({})", call.callee, args.join(", ")));
                continue;
            }
            if !held.iter().any(|h| *h) {
                w.lines.push(line.clone());
                continue;
            }
            if call.callee.starts_with("@llvm.memcpy.") || call.callee.starts_with("@llvm.memmove.") {
                let bytes = operand(call.args.get(2)?).parse::<u32>().ok()?;
                if bytes % 4 != 0 || bytes > 4096 {
                    return None;
                }
                let (to, from) = (operand(call.args[0]).to_string(), operand(call.args[1]).to_string());
                let from_space = split_type(call.args[1]).0.to_string();
                let to_space = split_type(call.args[0]).0.to_string();
                let word = LlType::Int(32);
                let mut read = Vec::new();
                for at in (0..bytes).step_by(4) {
                    read.push(if held[1] {
                        let at = w.plus(&from, at);
                        w.load(&word, &at)?
                    } else {
                        let at = w.value(&format!("getelementptr inbounds i8, {from_space} {from}, i64 {at}"));
                        w.value(&format!("load i32, {from_space} {at}, align 4"))
                    });
                }
                for (n, value) in read.iter().enumerate() {
                    let at = n as u32 * 4;
                    if held[0] {
                        let at = w.plus(&to, at);
                        w.store(&word, value, &at)?;
                    } else {
                        let at = w.value(&format!("getelementptr inbounds i8, {to_space} {to}, i64 {at}"));
                        w.lines.push(format!("  store i32 {value}, {to_space} {at}, align 4"));
                    }
                }
                continue;
            }
            if call.callee.starts_with("@llvm.memset.") {
                let bytes = operand(call.args.get(2)?).parse::<u32>().ok()?;
                let byte = operand(call.args[1]).parse::<i32>().ok()? as u32 & 0xff;
                if bytes % 4 != 0 || bytes > 4096 {
                    return None;
                }
                for at in (0..bytes).step_by(4) {
                    let at = w.plus(operand(call.args[0]), at);
                    w.write_word(&at, &((byte * 0x0101_0101) as i32).to_string());
                }
                continue;
            }
            return None;
        }
        if let Some(value) = after_local(t, "ret ptr ") {
            w.lines.push(format!("  ret i32 {}", offset_of(value)));
            continue;
        }
        if let Some(stored) = t.strip_prefix("store ") {
            let stored = stored.strip_prefix("volatile ").unwrap_or(stored);
            let parts = split_top_level(stored, ',');
            let to = parts.get(1)?;
            if is_local_ptr(split_type(to).0) && holds(operand(to)) {
                let (ty, value) = split_type(parts[0]);
                let to = operand(to).to_string();
                w.store(&parse_type(ty).ok()?, value, &to)?;
            } else {
                let (ty, value) = split_type(parts[0]);
                if is_local_ptr(ty) && holds(value) {
                    return None;
                }
                w.lines.push(line.clone());
            }
            continue;
        }
        let Some((name, rest)) = t.split_once(" = ") else {
            w.lines.push(line.clone());
            continue;
        };
        if let Some(rest) = rest.strip_prefix("load ") {
            let rest = rest.strip_prefix("volatile ").unwrap_or(rest);
            let parts = split_top_level(rest, ',');
            let from = parts.get(1)?;
            if is_local_ptr(split_type(from).0) && holds(operand(from)) {
                let ty = parse_type(parts[0].trim()).ok()?;
                w.load(&ty, operand(from))?;
                // the last line made the value: give it the name the module knows
                let last = w.lines.pop()?;
                w.lines.push(format!("  {name} = {}", last.split_once(" = ")?.1));
                continue;
            }
        } else if let Some(arms) = after_local(rest, "phi ptr ") {
            if holds(name) {
                let arms: Vec<String> = phi_arms(arms).into_iter()
                    .map(|(value, label)| format!("[ {}, {label} ]", offset_of(value))).collect();
                w.lines.push(format!("  {name} = phi i32 {}", arms.join(", ")));
                continue;
            }
        } else if let Some(compare) = rest.strip_prefix("icmp ") {
            let parts = split_top_level(compare, ',');
            let words: Vec<&str> = parts[0].split_whitespace().collect();
            if let [kind, "ptr", left] = words[..] {
                let right = parts.get(1)?.trim();
                if holds(left) || holds(right) {
                    w.lines.push(format!("  {name} = icmp {kind} i32 {}, {}", offset_of(left), offset_of(right)));
                    continue;
                }
            }
        } else if holds(name) {
            if rest.starts_with("alloca ") {
                w.lines.push(format!("  {name} = add i32 {}, 0", start + places.get(name)?));
                continue;
            }
            if let Some(gep) = rest.strip_prefix("getelementptr ") {
                let gep = gep.strip_prefix("inbounds ").unwrap_or(gep);
                let parts = split_top_level(gep, ',');
                let indices: Vec<&str> = parts[2..].iter().map(|p| p.trim()).take_while(|p| !p.starts_with('!')).collect();
                let at = w.address(parts[0], offset_of(operand(parts[1])), &indices)?;
                w.lines.push(format!("  {name} = add i32 {at}, 0"));
                continue;
            }
            if let Some(cast) = after_local(rest, "bitcast ptr ") {
                w.lines.push(format!("  {name} = add i32 {}, 0", offset_of(cast.split(' ').next()?)));
                continue;
            }
            if rest.starts_with("select ") {
                let parts = split_top_level(rest, ',');
                w.lines.push(format!("  {name} = {}, i32 {}, i32 {}", parts[0], offset_of(operand(parts[1])), offset_of(operand(parts[2]))));
                continue;
            }
            return None;
        }
        if let Some(cast) = after_local(rest, "ptrtoint ptr ") {
            let (from, to) = cast.split_once(" to ")?;
            if holds(from) {
                w.lines.push(format!("  {name} = zext i32 {from} to {}", to.split([' ', ',']).next()?));
                continue;
            }
        }
        // an address of the stack in any other instruction is one this does not know
        if t.split('%').skip(1).any(|tail| {
            let end = tail.find(|c: char| !(c.is_ascii_alphanumeric() || matches!(c, '.' | '_' | '-' | '$'))).unwrap_or(tail.len());
            holds(&format!("%{}", &tail[..end]))
        }) {
            return None;
        }
        w.lines.push(line.clone());
    }
    Some((header, w.lines))
}
