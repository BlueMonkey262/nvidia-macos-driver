//! Texture reads through a sampler picked at run time from an `array<sampler, N>` argument.
//!
//! ```llvm
//! %slot = getelementptr inbounds [8 x %"struct.metal::sampler"], ptr %samplers, i64 0, i64 %index
//! %bits = load i64, ptr %slot
//! %s = inttoptr i64 %bits to ptr addrspace(2)
//! %texel = call { <4 x half>, i8 } @air.sample_texture_2d.v4f16(ptr addrspace(1) %tex, ptr addrspace(2) %s, ...)
//! ```
//!
//! Every element of the argument is a descriptor of its own (see passes/resources/sampler_array.rs), so only an element
//! with a constant index can be named, and the function was refused: RealityKit's standard material keeps the filter of
//! each of its textures as an index in a buffer. The read becomes a switch over the index with one copy of the call per
//! element, each naming its element with a constant. The index comes from a buffer, so a draw takes one path.
//!
//! A large function keeps its blocks instead: past CROSS_ARM_EDGE_MAX_BLOCKS the control-flow planner only finds the merges
//! of simple shapes, and the switches alone took RealityKit's material there. It reads through every element and selects
//! the result; the reads have no side effects and touch the same texels.
//!
//! The chain from the call back to the argument is followed through casts and through the one-field struct
//! `metal::sampler`. A call whose sampler cannot be followed is left alone and refused later, as before.

use std::borrow::Cow;
use std::collections::HashMap;

use super::inline_sampler::is_sampling_call;

const MAX_ELEMENTS: u32 = 16;
const CHAIN_LIMIT: usize = 32;
/// Blocks a function may have with its switches; the planner's own additions need the room up to its limit of 300.
const SWITCH_BLOCK_BUDGET: usize = 200;

struct Picked<'a> {
    param: &'a str,
    count: u32,
    index_ty: &'a str,
    index: &'a str,
    through_integer: bool,
}

pub(crate) fn lower_sampler_array_index(ll: &str) -> Cow<'_, str> {
    if !ll.contains(" x ptr addrspace(2)])") || !ll.contains("air.sampler") {
        return Cow::Borrowed(ll);
    }
    let mut out = String::with_capacity(ll.len() + 4096);
    let mut changed = false;
    let mut serial = 0usize;
    let mut rest = ll;
    while let Some(at) = find_line_start(rest, "define ") {
        out.push_str(&rest[..at]);
        let body = &rest[at..];
        let end = body.find("\n}").map_or(body.len(), |end| end + 2);
        match rewrite_function(&body[..end], &mut serial) {
            Some(text) => {
                out.push_str(&text);
                changed = true;
            }
            None => out.push_str(&body[..end]),
        }
        rest = &body[end..];
    }
    out.push_str(rest);
    if changed { Cow::Owned(out) } else { Cow::Borrowed(ll) }
}

fn find_line_start(text: &str, prefix: &str) -> Option<usize> {
    if text.starts_with(prefix) {
        return Some(0);
    }
    text.match_indices(prefix)
        .map(|(at, _)| at)
        .find(|&at| text.as_bytes()[at - 1] == b'\n')
}

/// The comma-separated pieces of `text`, not looking inside brackets, braces, angles, parentheses or quotes.
fn split_top(text: &str) -> Vec<&str> {
    let (mut depth, mut quoted, mut start) = (0i32, false, 0);
    let mut parts = Vec::new();
    for (at, c) in text.char_indices() {
        match c {
            '"' => quoted = !quoted,
            _ if quoted => {}
            '(' | '[' | '{' | '<' => depth += 1,
            ')' | ']' | '}' | '>' => depth -= 1,
            ',' if depth == 0 => {
                parts.push(text[start..at].trim());
                start = at + 1;
            }
            _ => {}
        }
    }
    parts.push(text[start..].trim());
    parts
}

/// Byte range of the argument list of the first `(` at or after `from`, without its parentheses.
fn argument_range(text: &str, from: usize) -> Option<(usize, usize)> {
    let open = from + text[from..].find('(')?;
    let (mut depth, mut quoted) = (0, false);
    for (at, c) in text[open..].char_indices() {
        match c {
            '"' => quoted = !quoted,
            _ if quoted => {}
            '(' => depth += 1,
            ')' => {
                depth -= 1;
                if depth == 0 {
                    return Some((open + 1, open + at));
                }
            }
            _ => {}
        }
    }
    None
}

fn last_token(text: &str) -> &str {
    text.rsplit([' ', '\t']).next().unwrap_or("")
}

/// Sampler-array parameters of a `define` line, and the label its unnamed first block has.
fn sampler_array_params(header: &str) -> Option<(HashMap<&str, u32>, String)> {
    let name = header.find('@')?;
    // a quoted name may hold parentheses
    let from = match header[name + 1..].strip_prefix('"') {
        Some(quoted) => name + 2 + quoted.find('"')? + 1,
        None => name,
    };
    let (start, end) = argument_range(header, from)?;
    let mut arrays = HashMap::new();
    let mut unnamed = 0usize;
    for param in split_top(&header[start..end]) {
        let id = last_token(param);
        if id.strip_prefix('%').is_some_and(|n| n.parse::<usize>().is_ok()) {
            unnamed += 1;
        }
        let Some(at) = param.find("byval([") else { continue };
        let Some((count, element)) = param[at + 7..].split_once(" x ") else { continue };
        if let (Ok(count), true, true) = (count.parse::<u32>(), element.starts_with("ptr addrspace(2)])"), id.starts_with('%')) {
            if (2..=MAX_ELEMENTS).contains(&count) {
                arrays.insert(id, count);
            }
        }
    }
    (!arrays.is_empty()).then(|| (arrays, unnamed.to_string()))
}

/// `%x` of the operand of `op T %x to U`.
fn cast_source<'a>(rhs: &'a str, op: &str) -> Option<&'a str> {
    let (source, _) = rhs.strip_prefix(op)?.split_once(" to ")?;
    Some(last_token(source))
}

fn without_metadata(rhs: &str) -> &str {
    rhs.split(", !").next().unwrap_or(rhs).trim()
}

fn follow<'a>(
    defs: &HashMap<&'a str, &'a str>,
    arrays: &HashMap<&'a str, u32>,
    value: &'a str,
) -> Option<Picked<'a>> {
    let mut value = value;
    let mut through_integer = false;
    for _ in 0..CHAIN_LIMIT {
        let rhs = without_metadata(defs.get(value)?);
        if let Some(source) = cast_source(rhs, "inttoptr ").or_else(|| cast_source(rhs, "ptrtoint ")) {
            through_integer = true;
            value = source;
        } else if let Some(source) = cast_source(rhs, "bitcast ") {
            value = source;
        } else if let Some(aggregate) = rhs.strip_prefix("extractvalue ") {
            let [aggregate, "0"] = split_top(aggregate)[..] else { return None };
            let made = without_metadata(defs.get(last_token(aggregate))?).strip_prefix("insertvalue ")?;
            let [_, field, "0"] = split_top(made)[..] else { return None };
            value = last_token(field);
        } else if let Some(load) = rhs.strip_prefix("load ") {
            let parts = split_top(load);
            let mut address = last_token(parts.get(1)?);
            let mut index: Option<(&str, &str)> = None;
            for _ in 0..CHAIN_LIMIT {
                if let Some(&count) = arrays.get(address) {
                    let (index_ty, index) = index?;
                    return Some(Picked { param: address, count, index_ty, index, through_integer });
                }
                let rhs = without_metadata(defs.get(address)?);
                if let Some(source) = cast_source(rhs, "bitcast ") {
                    address = source;
                    continue;
                }
                let gep = rhs.strip_prefix("getelementptr ")?;
                let gep = gep.strip_prefix("inbounds ").unwrap_or(gep);
                let parts = split_top(gep);
                // the array itself, one step in, and the one field of `metal::sampler`: no other shape is followed
                let field = parts.len() == 5 && last_token(parts[4]) == "0";
                if index.is_some()
                    || !(parts.len() == 4 || field)
                    || !parts[0].starts_with('[')
                    || last_token(parts[2]) != "0"
                {
                    return None;
                }
                index = Some(parts[3].rsplit_once(' ')?);
                address = last_token(parts[1]);
                let length = parts[0][1..].split_once(" x ")?.0.parse::<u32>().ok()?;
                let base = without_metadata(defs.get(address).copied().unwrap_or(""));
                let base = cast_source(base, "bitcast ").unwrap_or(address);
                if arrays.get(base).is_some_and(|&count| count != length) {
                    return None;
                }
            }
            return None;
        } else {
            return None;
        }
    }
    None
}

/// `call` with its result type and the operand list cut around the sampler name.
struct SampleCall<'a> {
    result: &'a str,
    ty: &'a str,
    before: &'a str,
    sampler: &'a str,
    after: &'a str,
}

fn parse_sample_call(line: &str) -> Option<SampleCall<'_>> {
    let (result, call) = line.trim_start().split_once(" = ")?;
    let callee = call.find("@air.")?;
    let words = &call[..callee];
    let from = words.find("call ")? + 5;
    // fast-math flags stand between `call` and the type
    let mut ty = words[from..].trim();
    while let Some((flag, more)) = ty.split_once(' ') {
        if flag.is_empty() || !flag.bytes().all(|b| b.is_ascii_lowercase()) {
            break;
        }
        ty = more.trim_start();
    }
    let (start, end) = argument_range(call, callee)?;
    let operand = split_top(&call[start..end]).into_iter().find(|arg| arg.starts_with("ptr addrspace(2) "))?;
    let sampler = last_token(operand);
    if !sampler.starts_with('%') {
        return None;
    }
    let at = sampler.as_ptr() as usize - call.as_ptr() as usize;
    Some(SampleCall { result, ty, before: &call[..at], sampler, after: &call[at + sampler.len()..] })
}

fn rewrite_function(text: &str, serial: &mut usize) -> Option<String> {
    let header_end = text.find('\n')?;
    let (arrays, entry_label) = sampler_array_params(&text[..header_end])?;
    let mut defs: HashMap<&str, &str> = HashMap::new();
    for line in text[header_end..].lines() {
        if let Some((name, rhs)) = line.trim_start().split_once(" = ") {
            if name.starts_with('%') {
                defs.insert(name, rhs);
            }
        }
    }

    let blocks = 1 + text.lines().filter(|line| block_label(line).is_some()).count();
    let added: usize = text
        .lines()
        .filter(|line| is_sampling_call(line))
        .filter_map(|line| follow(&defs, &arrays, parse_sample_call(line)?.sampler))
        .filter(|picked| picked.index.starts_with('%'))
        .map(|picked| picked.count as usize + 1)
        .sum();
    let use_switch = blocks + added <= SWITCH_BLOCK_BUDGET;

    let mut out = String::with_capacity(text.len() + 4096);
    let mut label = entry_label;
    let mut renamed: HashMap<String, String> = HashMap::new();
    for line in text.split_inclusive('\n') {
        if let Some(name) = block_label(line) {
            label = name.to_owned();
        }
        let picked = is_sampling_call(line)
            .then(|| parse_sample_call(line))
            .flatten()
            .and_then(|call| Some((follow(&defs, &arrays, call.sampler)?, call)));
        let Some((picked, call)) = picked else {
            out.push_str(line);
            continue;
        };
        let n = *serial;
        let element = |out: &mut String, k: u32| {
            let (param, count) = (picked.param, picked.count);
            out.push_str(&format!(
                "  %nv.samp{n}.p{k} = getelementptr inbounds [{count} x ptr addrspace(2)], ptr {param}, i32 0, i32 {k}\n  \
                 %nv.samp{n}.s{k} = load ptr addrspace(2), ptr %nv.samp{n}.p{k}, align 8\n"
            ));
        };
        if let Ok(k) = picked.index.parse::<u32>() {
            // a constant element is lowered as it stands, unless it was loaded as an integer
            if !picked.through_integer || k >= picked.count {
                out.push_str(line);
                continue;
            }
            *serial += 1;
            element(&mut out, k);
            out.push_str(&format!("  {} = {}%nv.samp{n}.s{k}{}", call.result, call.before, call.after));
            continue;
        }
        if !picked.index.starts_with('%') {
            out.push_str(line);
            continue;
        }
        *serial += 1;
        let last = picked.count - 1;
        if !use_switch {
            select_every_element(&mut out, n, &picked, &call, element);
            continue;
        }
        out.push_str(&format!("  switch {} {}, label %nv.samp{n}.c{last} [\n", picked.index_ty, picked.index));
        for k in 0..last {
            out.push_str(&format!("    {} {k}, label %nv.samp{n}.c{k}\n", picked.index_ty));
        }
        out.push_str("  ]\n\n");
        for k in 0..=last {
            out.push_str(&format!("nv.samp{n}.c{k}:\n"));
            element(&mut out, k);
            sample_element(&mut out, n, k, &call);
            out.push_str(&format!("  br label %nv.samp{n}.join\n\n"));
        }
        out.push_str(&format!("nv.samp{n}.join:\n"));
        let phi = |suffix: &str| {
            (0..=last).map(|k| format!("[ %nv.samp{n}.r{k}{suffix}, %nv.samp{n}.c{k} ]")).collect::<Vec<_>>().join(", ")
        };
        let fields = struct_fields(call.ty);
        if fields.is_empty() {
            out.push_str(&format!("  {} = phi {} {}\n", call.result, call.ty, phi("")));
        } else {
            for (f, ty) in fields.iter().enumerate() {
                out.push_str(&format!("  %nv.samp{n}.v{f} = phi {ty} {}\n", phi(&format!(".{f}"))));
            }
            rebuild_struct(&mut out, n, &call, &fields);
        }
        // whatever the block branched to now comes from the join
        renamed.insert(label.clone(), format!("nv.samp{n}.join"));
    }
    if out == text {
        return None;
    }
    let out = drop_dead_chain(&out, &arrays, &defs);
    if renamed.is_empty() {
        return Some(out);
    }
    Some(
        out.split_inclusive('\n')
            .map(|line| if line.contains(" = phi ") && !line.trim_start().starts_with("%nv.samp") {
                rename_incoming(line, &renamed)
            } else {
                line.to_owned()
            })
            .collect(),
    )
}

/// The projections and casts that led from the array to a rewritten call and that nothing reads any more: the emitter has no
/// form for a run-time step into the array, dead or not.
fn drop_dead_chain(text: &str, arrays: &HashMap<&str, u32>, defs: &HashMap<&str, &str>) -> String {
    let tokens = |line: &str| -> Vec<String> {
        line.split(|c: char| !(c.is_ascii_alphanumeric() || matches!(c, '%' | '.' | '_' | '-' | '$')))
            .filter(|token| token.starts_with('%'))
            .map(str::to_owned)
            .collect()
    };
    // everything computed from the array's address by these steps alone
    let steps = ["bitcast ", "getelementptr ", "load ", "inttoptr ", "ptrtoint ", "insertvalue ", "extractvalue "];
    let mut derived: std::collections::HashSet<&str> = arrays.keys().copied().collect();
    let mut grown = true;
    while grown {
        grown = false;
        for (name, rhs) in defs {
            if !derived.contains(name)
                && steps.iter().any(|step| rhs.starts_with(step))
                && tokens(rhs).iter().any(|token| derived.contains(token.as_str()))
            {
                derived.insert(name);
                grown = true;
            }
        }
    }
    let mut lines: Vec<&str> = text.split_inclusive('\n').collect();
    loop {
        let mut uses: HashMap<String, usize> = HashMap::new();
        for line in &lines {
            for token in tokens(line) {
                *uses.entry(token).or_default() += 1;
            }
        }
        let before = lines.len();
        lines.retain(|line| {
            let Some((name, _)) = line.trim_start().split_once(" = ") else { return true };
            !(derived.contains(name) && uses.get(name) == Some(&1))
        });
        if lines.len() == before {
            return lines.concat();
        }
    }
}

/// The call through element `k` and the fields of its result, as `%nv.samp{n}.r{k}` and `.r{k}.{field}`.
fn sample_element(out: &mut String, n: usize, k: u32, call: &SampleCall) {
    out.push_str(&format!("  %nv.samp{n}.r{k} = {}%nv.samp{n}.s{k}{}", call.before, call.after));
    if !out.ends_with('\n') {
        out.push('\n');
    }
    for f in 0..struct_fields(call.ty).len() {
        out.push_str(&format!("  %nv.samp{n}.r{k}.{f} = extractvalue {} %nv.samp{n}.r{k}, {f}\n", call.ty));
    }
}

/// The call's result out of its fields `%nv.samp{n}.v{field}`.
fn rebuild_struct(out: &mut String, n: usize, call: &SampleCall, fields: &[&str]) {
    for (f, ty) in fields.iter().enumerate() {
        let from = if f == 0 { "poison".to_owned() } else { format!("%nv.samp{n}.a{}", f - 1) };
        let to = if f + 1 == fields.len() { call.result.to_owned() } else { format!("%nv.samp{n}.a{f}") };
        out.push_str(&format!("  {to} = insertvalue {} {from}, {ty} %nv.samp{n}.v{f}, {f}\n", call.ty));
    }
}

fn select_every_element(
    out: &mut String,
    n: usize,
    picked: &Picked,
    call: &SampleCall,
    element: impl Fn(&mut String, u32),
) {
    let last = picked.count - 1;
    let fields = struct_fields(call.ty);
    // each result is folded into the choice at once, so that no more than two are alive
    for k in (0..=last).rev() {
        element(out, k);
        sample_element(out, n, k, call);
        if k == last {
            continue;
        }
        out.push_str(&format!("  %nv.samp{n}.c{k} = icmp eq {} {}, {k}\n", picked.index_ty, picked.index));
        let mut choose = |suffix: &str, ty: &str, result: &str| {
            let before = if k + 1 == last { format!("r{last}{suffix}") } else { format!("t{}{suffix}", k + 1) };
            let to = if k == 0 { result.to_owned() } else { format!("%nv.samp{n}.t{k}{suffix}") };
            out.push_str(&format!(
                "  {to} = select i1 %nv.samp{n}.c{k}, {ty} %nv.samp{n}.r{k}{suffix}, {ty} %nv.samp{n}.{before}\n"
            ));
        };
        if fields.is_empty() {
            choose("", call.ty, call.result);
        }
        for (f, ty) in fields.iter().enumerate() {
            choose(&format!(".{f}"), ty, &format!("%nv.samp{n}.v{f}"));
        }
    }
    if !fields.is_empty() {
        rebuild_struct(out, n, call, &fields);
    }
}

fn block_label(line: &str) -> Option<&str> {
    if line.starts_with([' ', '\t', '}', ';']) {
        return None;
    }
    let (name, _) = line.split_once(':')?;
    let name = name.trim_matches('"');
    (!name.is_empty() && !name.contains([' ', '('])).then_some(name)
}

fn struct_fields(ty: &str) -> Vec<&str> {
    match ty.strip_prefix('{').and_then(|inner| inner.strip_suffix('}')) {
        Some(inner) => split_top(inner.trim()),
        None => Vec::new(),
    }
}

/// The incoming labels of a phi: each is the last thing before a ` ]`.
fn rename_incoming(line: &str, renamed: &HashMap<String, String>) -> String {
    let mut out = String::with_capacity(line.len() + 32);
    let mut rest = line;
    while let Some(end) = rest.find(" ]") {
        let piece = &rest[..end];
        let at = piece.rfind(", %").map(|at| at + 3);
        match at.and_then(|at| renamed.get(piece[at..].trim_matches('"')).map(|to| (at, to))) {
            Some((at, to)) => {
                out.push_str(&piece[..at]);
                out.push_str(to);
            }
            None => out.push_str(piece),
        }
        out.push_str(" ]");
        rest = &rest[end + 2..];
    }
    out.push_str(rest);
    out
}

#[cfg(test)]
mod tests {
    use super::*;

    const SHADER: &str = r#"%"struct.metal::sampler" = type { ptr addrspace(2) }

define <4 x float> @frag(<2 x float> %0, ptr addrspace(1) %1, ptr readonly byval([3 x ptr addrspace(2)]) captures(none) %2, ptr addrspace(2) %3) {
  %5 = load i8, ptr addrspace(2) %3, align 1
  %6 = zext i8 %5 to i64
  %7 = bitcast ptr %2 to ptr
  %8 = getelementptr inbounds [3 x %"struct.metal::sampler"], ptr %7, i64 0, i64 %6
  %9 = bitcast ptr %8 to ptr
  %10 = load i64, ptr %9, align 8, !tbaa !9
  %11 = inttoptr i64 %10 to ptr addrspace(2)
  %12 = insertvalue %"struct.metal::sampler" poison, ptr addrspace(2) %11, 0
  %13 = extractvalue %"struct.metal::sampler" %12, 0
  %14 = tail call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) %1, ptr addrspace(2) readonly captures(none) %13, <2 x float> %0, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.0, float 0.0, i32 0) #1
  %15 = extractvalue { <4 x float>, i8 } %14, 0
  %16 = icmp eq i8 %5, 7
  br i1 %16, label %17, label %18

17:
  br label %18

18:
  %19 = phi <4 x float> [ %15, %4 ], [ zeroinitializer, %17 ]
  ret <4 x float> %19
}

declare { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1), ptr addrspace(2), <2 x float>, i1, <2 x i32>, i1, float, float, i32)

!air.fragment = !{!0}
!0 = !{ptr @frag, !1, !2}
!1 = !{!10}
!10 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"float4"}
!2 = !{!3, !4, !5, !6}
!3 = !{i32 0, !"air.fragment_input", !"user(uv)", !"air.center", !"air.perspective", !"air.arg_type_name", !"float2", !"air.arg_name", !"uv"}
!4 = !{i32 1, !"air.texture", !"air.location_index", i32 0, i32 1, !"air.sample", !"air.arg_type_name", !"texture2d<float, sample>", !"air.arg_name", !"t"}
!5 = !{i32 2, !"air.sampler", !"air.location_index", i32 0, i32 3, !"air.arg_type_name", !"array<sampler, 3>", !"air.arg_name", !"s"}
!6 = !{i32 3, !"air.buffer", !"air.buffer_size", i32 1, !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_size", i32 1, !"air.arg_type_align_size", i32 1, !"air.arg_type_name", !"uchar", !"air.arg_name", !"i"}
!9 = !{}
"#;

    #[test]
    fn a_run_time_index_becomes_a_switch_over_the_elements() {
        let once = lower_sampler_array_index(SHADER).into_owned();
        assert!(!once.contains("inttoptr") && !once.contains("i64 0, i64 %6"), "{once}");
        assert!(once.contains("switch i64 %6, label %nv.samp0.c2 ["), "{once}");
        assert_eq!(once.matches("call { <4 x float>, i8 } @air.sample_texture_2d").count(), 3, "{once}");
        assert!(once.contains("[ %15, %nv.samp0.join ], [ zeroinitializer, %17 ]"), "{once}");
        assert!(matches!(lower_sampler_array_index(&once), Cow::Borrowed(_)), "{once}");
        crate::translate_native_no_retry_constructed_with_options(
            SHADER, crate::passes::Stage::Fragment, crate::passes::TransformOptions::default(),
        )
        .expect("translates");
    }

    #[test]
    fn the_sampler_field_may_be_a_step_of_its_own() {
        let direct = SHADER
            .replace("i64 0, i64 %6", "i64 0, i64 %6, i32 0")
            .replace("load i64, ptr %9", "load ptr addrspace(2), ptr %8")
            .replace("%11 = inttoptr i64 %10 to ptr addrspace(2)", "%11 = bitcast ptr addrspace(2) %10 to ptr addrspace(2)");
        let lowered = lower_sampler_array_index(&direct).into_owned();
        assert!(lowered.contains("switch i64 %6"), "{lowered}");
        crate::translate_native_no_retry_constructed_with_options(
            &direct, crate::passes::Stage::Fragment, crate::passes::TransformOptions::default(),
        )
        .expect("translates");
    }

    #[test]
    fn a_large_function_selects_instead() {
        let blocks: String = (0..SWITCH_BLOCK_BUDGET).map(|i| format!("  br label %b{i}\n\nb{i}:\n")).collect();
        let large = SHADER.replace("[ %15, %4 ]", "[ %15, %b199 ]").replace("  %16 = icmp", &format!("{blocks}  %16 = icmp"));
        let lowered = lower_sampler_array_index(&large).into_owned();
        assert!(!lowered.contains("switch"), "{lowered}");
        assert_eq!(lowered.matches("call { <4 x float>, i8 } @air.sample_texture_2d").count(), 3, "{lowered}");
        assert!(lowered.contains("select i1 %nv.samp0.c0, <4 x float> %nv.samp0.r0.0, <4 x float> %nv.samp0.t1.0"), "{lowered}");
        crate::translate_native_no_retry_constructed_with_options(
            &large, crate::passes::Stage::Fragment, crate::passes::TransformOptions::default(),
        )
        .expect("translates");
    }

    #[test]
    fn a_constant_index_and_an_unknown_origin() {
        let fixed = SHADER.replace("i64 0, i64 %6", "i64 0, i64 1");
        let lowered = lower_sampler_array_index(&fixed).into_owned();
        assert!(!lowered.contains("switch"), "{lowered}");
        assert!(lowered.contains("i32 0, i32 1\n"), "{lowered}");
        let outside = SHADER.replace("i64 0, i64 %6", "i64 0, i64 3");
        assert!(matches!(lower_sampler_array_index(&outside), Cow::Borrowed(_)));
        let other = SHADER.replace("bitcast ptr %2 to ptr", "bitcast ptr %99 to ptr");
        assert!(matches!(lower_sampler_array_index(&other), Cow::Borrowed(_)));
    }
}
