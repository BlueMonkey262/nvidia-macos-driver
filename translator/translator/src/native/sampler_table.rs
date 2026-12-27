//! A program-scope array of samplers.
//!
//! `constexpr constant sampler table[N] = {...}` becomes a module constant holding one struct per element, each naming
//! the element's `@__air_sampler_state.K` global, and the shader loads a sampler pointer out of it:
//!
//! ```llvm
//! @table = internal addrspace(2) constant [2 x %"struct.metal::sampler"] [ { ptr addrspace(2) @__air_sampler_state.1 }, ... ]
//! %g = getelementptr inbounds [2 x %"struct.metal::sampler"], ptr addrspace(2) @table, i64 0, i64 %i, i32 0
//! %s = load ptr addrspace(2), ptr addrspace(2) %g
//! ```
//!
//! The emitter has no initializer for an array of such structs and refused the module ("unsupported global initializer"),
//! which is how an application that builds its render shaders at start-up (Goodnotes) failed to open any document. Every
//! element is already a static sampler, so the load is replaced by the element's global: a constant index names it
//! directly, and a computed index becomes a chain of selects over the element globals. The table is then unused and removed.
//! `constant metal::array<sampler, N> table` (Blender's Cycles) is the same with one more struct around the array.
//! A module that uses the table any other way keeps it, and keeps the refusal.

use crate::fxhash::HashMap;
use std::borrow::Cow;

const SAMPLER_TYPE: &str = "%\"struct.metal::sampler\"";

struct Table {
    name: String,
    /// the table's type as its addresses name it: `[N x sampler]`, or a `metal::array` struct around that
    ty: String,
    /// inside a `metal::array` struct, whose one member an address steps through
    wrapped: bool,
    elements: Vec<String>,
}

pub(crate) fn lower_global_sampler_tables(san_ll: &str) -> Cow<'_, str> {
    if !san_ll.contains(SAMPLER_TYPE) || !san_ll.contains("x %\"struct.metal::sampler\"]") {
        return Cow::Borrowed(san_ll);
    }
    let tables: Vec<Table> = san_ll.lines().filter_map(parse_table).collect();
    if tables.is_empty() {
        return Cow::Borrowed(san_ll);
    }
    let mut text = san_ll.to_string();
    let mut changed = false;
    for table in &tables {
        if let Some(lowered) = lower_one_table(&text, table) {
            text = lowered;
            changed = true;
        }
    }
    if changed {
        Cow::Owned(text)
    } else {
        Cow::Borrowed(san_ll)
    }
}

/// `@name = ... constant [N x %"struct.metal::sampler"] [ %"struct.metal::sampler" { ptr addrspace(2) @g }, ...`
fn parse_table(line: &str) -> Option<Table> {
    let name = line.strip_prefix('@')?.split_once(" = ")?.0;
    let (head, body) = line.split_once(" constant ")?;
    if !head.contains("addrspace(2)") {
        return None;
    }
    let (wrapper, body) = match body.strip_prefix("%\"struct.metal::array") {
        Some(rest) => {
            let (suffix, rest) = rest.split_once("\" { ")?;
            if !suffix.is_empty() && !suffix.strip_prefix('.')?.chars().all(|c| c.is_ascii_digit()) {
                return None;
            }
            (Some(format!("%\"struct.metal::array{suffix}\"")), rest)
        }
        None => (None, body),
    };
    let body = body.strip_prefix('[')?;
    let (count, rest) = body.split_once(" x ")?;
    let count: usize = count.parse().ok()?;
    let rest = rest.strip_prefix(SAMPLER_TYPE)?.strip_prefix("] [")?;
    let mut elements = Vec::new();
    let mut tail = rest;
    while let Some(at) = tail.find("ptr addrspace(2) @") {
        let after = &tail[at + "ptr addrspace(2) ".len()..];
        let end = after.find([' ', '}', ',']).unwrap_or(after.len());
        elements.push(after[..end].to_string());
        tail = &after[end..];
    }
    let wrapped = wrapper.is_some();
    let ty = wrapper.unwrap_or_else(|| format!("[{count} x {SAMPLER_TYPE}]"));
    (count > 0 && elements.len() == count).then(|| Table { name: name.to_string(), ty, wrapped, elements })
}

fn is_ident_char(c: char) -> bool {
    c.is_ascii_alphanumeric() || matches!(c, '_' | '.' | '$' | '-')
}

/// `text` with every whole-token `from` replaced by `to`.
fn replace_token(text: &str, from: &str, to: &str) -> String {
    let mut out = String::with_capacity(text.len());
    let mut rest = text;
    while let Some(at) = rest.find(from) {
        let before_ok = !rest[..at].chars().next_back().is_some_and(is_ident_char);
        let after = &rest[at + from.len()..];
        let after_ok = !after.chars().next().is_some_and(is_ident_char);
        out.push_str(&rest[..at]);
        out.push_str(if before_ok && after_ok { to } else { from });
        rest = after;
    }
    out.push_str(rest);
    out
}

fn count_token(text: &str, token: &str) -> usize {
    let mut count = 0;
    let mut rest = text;
    while let Some(at) = rest.find(token) {
        let before_ok = !rest[..at].chars().next_back().is_some_and(is_ident_char);
        let after = &rest[at + token.len()..];
        count += usize::from(before_ok && !after.chars().next().is_some_and(is_ident_char));
        rest = after;
    }
    count
}

/// The `%name`s of a line.
fn locals(line: &str) -> impl Iterator<Item = &str> {
    line.match_indices('%').filter_map(|(at, _)| {
        let rest = &line[at + 1..];
        let end = rest.find(|c| !is_ident_char(c)).unwrap_or(rest.len());
        (end > 0).then(|| &line[at..at + 1 + end])
    })
}

fn lower_one_table(text: &str, table: &Table) -> Option<String> {
    let global = format!("@{}", table.name);
    let declaration = format!("{global} = ");
    let lines: Vec<&str> = text.lines().filter(|line| !line.trim_start().starts_with(&declaration)).collect();
    let mut out: Vec<String> = Vec::with_capacity(lines.len());
    let mut any = false;
    // a value's name means something only inside its own function
    let mut start = 0;
    while start < lines.len() {
        let end = if lines[start].starts_with("define ") {
            lines[start..].iter().position(|line| *line == "}").map_or(lines.len(), |n| start + n + 1)
        } else {
            lines[start..].iter().position(|line| line.starts_with("define ")).map_or(lines.len(), |n| start + n)
        };
        any |= lower_in_function(&lines[start..end], table, &global, &mut out)?;
        start = end;
    }
    let mut joined = out.join("\n");
    joined.push('\n');
    // any other use of the table leaves the module as it was
    (any && count_token(&joined, &global) == 0).then_some(joined)
}

/// Appends the function to `out` with the table's loads replaced; None when an address or a loaded sampler is used in a
/// way that has no replacement, Some(false) when the function does not read the table.
fn lower_in_function(lines: &[&str], table: &Table, global: &str, out: &mut Vec<String>) -> Option<bool> {
    if !lines.iter().any(|line| line.contains(global)) {
        out.extend(lines.iter().map(|line| line.to_string()));
        return Some(false);
    }
    // address of an element's pointer field -> index operand
    let mut addresses: HashMap<String, String> = HashMap::default();
    for line in lines {
        if let Some((result, index)) = parse_element_address(line.trim(), global, table) {
            addresses.insert(result, index);
        }
    }
    let load = |line: &str| {
        let (result, rest) = line.trim().split_once(" = load ptr addrspace(2), ptr addrspace(2) ")?;
        let index = addresses.get(rest.split([',', ' ']).next()?)?;
        Some((result.to_string(), index.clone()))
    };
    let mut constant: HashMap<String, &String> = HashMap::default();
    let mut dynamic: HashMap<String, String> = HashMap::default();
    for line in lines {
        let Some((result, index)) = load(line) else { continue };
        if let Ok(index) = index.parse::<usize>() {
            constant.insert(result, table.elements.get(index)?);
        } else {
            dynamic.insert(result, index);
        }
    }
    for line in lines {
        if load(line).is_some() || parse_element_address(line.trim(), global, table).is_some() {
            continue;
        }
        if locals(line).any(|name| addresses.contains_key(name)) {
            return None;
        }
        let mut line = line.to_string();
        loop {
            let found = locals(&line).find_map(|name| constant.get_key_value(name));
            let Some((from, to)) = found else { break };
            line = replace_token(&line, from, to);
        }
        let Some((result, index)) = locals(&line).find_map(|name| dynamic.get_key_value(name)) else {
            out.push(line);
            continue;
        };
        // a sampler picked at run time has no one state for a call to carry, so each sampling call that reads it is
        // made once per element and its result picked by the index; a sample has no side effect
        let t = line.trim();
        let call = t.split_once(" = ").filter(|(_, c)| {
            let c = c.strip_prefix("tail ").unwrap_or(c);
            c.starts_with("call ") && (c.contains(" @air.sample_") || c.contains(" @air.gather_"))
        });
        let (value, call) = call.filter(|_| count_token(t, result) == 1 && table.elements.len() > 1)?;
        let ty = call.strip_prefix("tail ").unwrap_or(call).strip_prefix("call ")?.split_once(" @air.")?.0;
        let indent = &line[..line.len() - line.trim_start().len()];
        let base = value.trim_start_matches('%');
        for (k, element) in table.elements.iter().enumerate() {
            out.push(format!("{indent}%{base}.t{k} = {}", replace_token(call, result, element)));
        }
        let mut current = format!("%{base}.t{}", table.elements.len() - 1);
        for k in (0..table.elements.len() - 1).rev() {
            let cond = format!("%{base}.c{k}");
            let pick = if k == 0 { value.to_string() } else { format!("%{base}.m{k}") };
            out.push(format!("{indent}{cond} = icmp eq i64 {index}, {k}"));
            out.push(format!("{indent}{pick} = select i1 {cond}, {ty} %{base}.t{k}, {ty} {current}"));
            current = pick;
        }
    }
    Some(true)
}

/// `%r = getelementptr [inbounds] [N x sampler], ptr addrspace(2) @table, i64 0, i64 IDX, i32 0`, or the flat spelling.
fn parse_element_address(line: &str, global: &str, table: &Table) -> Option<(String, String)> {
    let (result, rest) = line.split_once(" = getelementptr ")?;
    let rest = rest.strip_prefix("inbounds ").unwrap_or(rest);
    let pieces: Vec<&str> = rest.split(", ").map(str::trim).collect();
    let base_ty = if pieces.first() == Some(&table.ty.as_str()) {
        true
    } else if pieces.first() == Some(&SAMPLER_TYPE) {
        false
    } else {
        return None;
    };
    if pieces.get(1) != Some(&format!("ptr addrspace(2) {global}").as_str()) {
        return None;
    }
    let mut indices = pieces.get(2..)?;
    if base_ty && table.wrapped {
        // the step through the struct's one member
        let [zero, "i32 0", rest @ ..] = indices else { return None };
        if *zero != "i64 0" && *zero != "i32 0" {
            return None;
        }
        indices = rest;
    }
    let (index, field) = match (base_ty, indices) {
        (true, [index, field]) if table.wrapped => (index, field),
        (true, [zero, index, field]) if !table.wrapped && (*zero == "i64 0" || *zero == "i32 0") => (index, field),
        (false, [index, field]) => (index, field),
        _ => return None,
    };
    if *field != "i32 0" {
        return None;
    }
    // the compares written for a computed index are 64-bit
    let index = index.strip_prefix("i64 ")?;
    if !index.chars().all(|c| c.is_ascii_digit()) && !index.starts_with('%') {
        return None;
    }
    Some((result.trim().to_string(), index.to_string()))
}
