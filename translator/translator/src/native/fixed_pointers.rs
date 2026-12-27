//! A pointer that is the same whichever way control came.
//!
//! Metal's C++ keeps the buffers of a kernel in an object (`this->launch_params_metal`) and reads them back wherever it
//! needs one. LLVM merges those reads with a phi, and a phi of buffer pointers needs one address space that every arm is
//! known to have. When the object is written once, in the entry function, all of the reads give the same pointer: the
//! merge can read it again instead. A merge of places inside what it points to becomes a merge of their indices.

use super::inline::{parse_items, render, Item};
use super::lex::strip_comment;
use crate::fxhash::{HashMap, HashSet};

/// The arms' values of `phi ptr addrspace(N) [ %a, %x ], …`, when every one is a local.
fn arms(phi: &str) -> Option<Vec<&str>> {
    phi.split('[')
        .skip(1)
        .map(|arm| arm.split(',').next().map(str::trim).filter(|value| value.starts_with('%')))
        .collect()
}

pub(crate) fn read_fixed_pointers_again(san_ll: &str) -> Option<String> {
    let mut items = parse_items(san_ll)?;
    let mut changed = false;
    let is_entry = |header: &str| !header.contains("define internal");
    // Fixed means: written in the entry function before it calls anything, and never again.
    let is_write = |line: &str| {
        let line = line.trim_start();
        line.starts_with("store ptr addrspace(") || (line.contains("call void @llvm.mem") && !line.contains("@llvm.memset"))
    };
    let fixed_once_written = items.iter().all(|item| {
        let Item::Func(f) = item else { return true };
        let after_first_call = if is_entry(&f.header) {
            f.body
                .iter()
                .position(|line| line.contains("call ") && !line.contains("@llvm.") && !line.contains("@air."))
                .unwrap_or(f.body.len())
        } else {
            0
        };
        !f.body[after_first_call..].iter().any(|line| {
            is_write(line)
                && (line.trim_start().starts_with("store ")
                    || line
                        .split("%")
                        .nth(1)
                        .and_then(|name| name.split([',', ')', ' ']).next())
                        .is_some_and(|name| f.header.contains(&format!("%{name},")) || f.header.contains(&format!("%{name})"))))
        })
    });
    if !fixed_once_written {
        return None;
    }
    for item in &mut items {
        let Item::Func(f) = item else { continue };
        if is_entry(&f.header) {
            continue;
        }
        let mut fields: HashMap<&str, &str> = HashMap::default();
        let mut fixed: HashMap<&str, (&str, &str)> = HashMap::default();
        let mut phis: Vec<(&str, &str, Vec<&str>)> = Vec::new();
        for line in &f.body {
            let Some((name, rest)) = strip_comment(line).trim().split_once(" = ") else { continue };
            if let Some(field) = rest.strip_prefix("getelementptr inbounds ") {
                let mut parts = field.split(", ");
                let base = parts.nth(1).and_then(|base| base.strip_prefix("ptr "));
                let parameter = base.is_some_and(|base| {
                    f.header.contains(&format!("{base},")) || f.header.contains(&format!("{base})"))
                });
                if parameter && parts.all(|index| !index.contains('%')) {
                    fields.insert(name, rest);
                }
            } else if let Some(load) = rest.strip_prefix("load ptr addrspace(") {
                let (space, from) = load.split_at(load.find(')')?);
                let from = from.strip_prefix("), ptr ").and_then(|from| from.split(',').next());
                if let Some(field) = from.and_then(|from| fields.get(from)) {
                    fixed.insert(name, (space, field));
                }
            } else if let Some(phi) = rest.strip_prefix("phi ptr addrspace(") {
                if let Some(arms) = arms(phi) {
                    phis.push((name, &phi[..phi.find(')')?], arms));
                }
            }
        }
        // assume that every phi stands for what its first known arm does, then drop those that turn out not to
        let mut stands: HashMap<&str, (&str, &str)> = HashMap::default();
        loop {
            let before = stands.len();
            for (name, space, arms) in &phis {
                let known = arms.iter().find_map(|arm| fixed.get(arm).or_else(|| stands.get(arm)).copied());
                if let Some(known) = known.filter(|known| known.0 == *space && !stands.contains_key(name)) {
                    stands.insert(name, known);
                }
            }
            if stands.len() == before {
                break;
            }
        }
        loop {
            let wrong = phis
                .iter()
                .filter(|(name, _, arms)| {
                    stands.get(name).is_some_and(|known| {
                        arms.iter().any(|arm| fixed.get(arm).or_else(|| stands.get(arm)) != Some(known))
                    })
                })
                .map(|(name, ..)| *name)
                .collect::<HashSet<_>>();
            if wrong.is_empty() {
                break;
            }
            stands.retain(|name, _| !wrong.contains(name));
        }
        let pointer = |name: &str| fixed.get(name).or_else(|| stands.get(name)).copied();
        // `gep T, ptr addrspace(N) %fixed, indices`
        let mut places: HashMap<&str, (&str, (&str, &str), Vec<&str>)> = HashMap::default();
        for line in &f.body {
            let Some((name, rest)) = strip_comment(line).trim().split_once(" = ") else { continue };
            if !rest.starts_with("getelementptr inbounds ") {
                continue;
            }
            let mut parts = rest.split(", ");
            let (Some(source), Some(base)) = (parts.next(), parts.next()) else { continue };
            let base = base.strip_prefix("ptr addrspace(").and_then(|base| base.split_once(") "));
            if let Some(root) = base.and_then(|(_, base)| pointer(base)) {
                places.insert(name, (source, root, parts.collect()));
            }
        }
        let mut merged: HashMap<&str, Vec<String>> = HashMap::default();
        for (name, space, arms) in &phis {
            if stands.contains_key(name) {
                continue;
            }
            let Some(at) = arms.iter().map(|arm| places.get(arm)).collect::<Option<Vec<_>>>() else { continue };
            let Some(((source, root, indices), others)) = at.split_first().map(|(first, others)| (*first, others)) else {
                continue;
            };
            if root.0 != *space || others.iter().any(|o| o.0 != *source || o.1 != *root || o.2.len() != indices.len()) {
                continue;
            }
            let own = name.trim_start_matches('%').trim_matches('"');
            // the labels of the arms, as the phi has them
            let Some(line) = f.body.iter().find(|line| line.trim_start().starts_with(&format!("{name} = phi "))) else {
                continue;
            };
            let labels = strip_comment(line)
                .split('[')
                .skip(1)
                .filter_map(|arm| Some(arm.split_once(',')?.1.split(']').next()?.trim()))
                .collect::<Vec<_>>();
            if labels.len() != at.len() {
                continue;
            }
            let (mut lines, mut picked, mut possible) = (Vec::new(), Vec::new(), true);
            for (n, index) in indices.iter().enumerate() {
                if at.iter().all(|place| place.2[n] == *index) {
                    picked.push(index.to_string());
                    continue;
                }
                let split = at.iter().filter_map(|place| place.2[n].split_once(' ')).collect::<Vec<_>>();
                let ty = split[0].0;
                // a member of a structure is always a constant: with a value among them they index an array
                possible &= split.iter().any(|(_, value)| value.starts_with('%'))
                    && split.len() == at.len()
                    && split.iter().all(|(other, _)| *other == ty);
                let arms = split
                    .iter()
                    .zip(&labels)
                    .map(|((_, value), label)| format!("[ {value}, {label} ]"))
                    .collect::<Vec<_>>();
                lines.push(format!("  %m2v.at{n}.{own} = phi {ty} {}", arms.join(", ")));
                picked.push(format!("{ty} %m2v.at{n}.{own}"));
            }
            if possible {
                // the last line belongs behind the phis
                lines.push(format!("  {name} = {source}, ptr addrspace({space}) %m2v.fixed.{own}.p, {}", picked.join(", ")));
                merged.insert(name, lines);
            }
        }
        if stands.is_empty() && merged.is_empty() {
            continue;
        }
        changed = true;
        let mut body = Vec::with_capacity(f.body.len());
        let mut behind: Vec<(String, (&str, &str), Option<String>)> = Vec::new();
        for line in &f.body {
            let text = strip_comment(line).trim();
            let name = text.split_once(" = ").map(|(name, rest)| (name, rest.starts_with("phi ")));
            match name {
                Some((name, true)) if stands.contains_key(name) => {
                    behind.push((name.to_string(), stands[name], None));
                    continue;
                }
                Some((name, true)) if merged.contains_key(name) => {
                    let lines = &merged[name];
                    body.extend(lines[..lines.len() - 1].iter().cloned());
                    let first = phis.iter().find(|phi| phi.0 == name).and_then(|phi| places.get(phi.2[0]));
                    let own = name.trim_start_matches('%').trim_matches('"');
                    behind.push((format!("%m2v.fixed.{own}.p"), first?.1, Some(lines[lines.len() - 1].clone())));
                    continue;
                }
                Some((_, true)) => {}
                _ if text.is_empty() || text.ends_with(':') => {}
                _ => {
                    for (name, (space, field), place) in behind.drain(..) {
                        let at = format!("%m2v.fixed.{}", name.trim_start_matches('%').trim_matches('"'));
                        body.push(format!("  {at} = {field}"));
                        body.push(format!("  {name} = load ptr addrspace({space}), ptr {at}, align 8"));
                        body.extend(place);
                    }
                }
            }
            body.push(line.clone());
        }
        f.body = body;
    }
    changed.then(|| render(&items, san_ll.ends_with('\n')))
}

/// `llvm.memset` and `llvm.memcpy` of a whole local object through a pointer to its first member name the object itself:
/// the address is the same, and the size then fits what the pointer points to.
pub(crate) fn name_whole_objects(san_ll: &str) -> Option<String> {
    let mut items = parse_items(san_ll)?;
    let mut changed = false;
    for item in &mut items {
        let Item::Func(f) = item else { continue };
        let mut objects: HashSet<String> = HashSet::default();
        let mut first: HashMap<String, String> = HashMap::default();
        for line in &mut f.body {
            let text = strip_comment(line).trim();
            if let Some((name, rest)) = text.split_once(" = ") {
                if rest.starts_with("alloca ") {
                    objects.insert(name.to_string());
                } else if let Some(place) = rest.strip_prefix("getelementptr inbounds ") {
                    let mut parts = place.split(", ").skip_while(|part| !part.starts_with("ptr "));
                    let base = parts.next().and_then(|base| base.strip_prefix("ptr "));
                    if let Some(base) = base.filter(|base| objects.contains(*base) && parts.all(|i| i.ends_with(" 0"))) {
                        first.insert(name.to_string(), base.to_string());
                    }
                }
            } else if text.contains("call void @llvm.memset.") || text.contains("call void @llvm.memcpy.") {
                let named = text
                    .split(',')
                    .map(|argument| {
                        let end = argument.trim_end_matches(')');
                        match end.rsplit_once(' ').and_then(|(before, name)| Some((before, first.get(name)?))) {
                            Some((before, object)) => format!("{before} {object}{}", &argument[end.len()..]),
                            None => argument.to_string(),
                        }
                    })
                    .collect::<Vec<_>>()
                    .join(",");
                if named != text {
                    *line = format!("  {named}");
                    changed = true;
                }
            }
        }
    }
    changed.then(|| render(&items, san_ll.ends_with('\n')))
}

/// Threadgroup memory declared as atomics but walked as plain numbers (`threadgroup atomic_int *a` cast to `int *`):
/// the cast is a pointer to the first member of a structure of one number, and a step from there leaves that member.
/// When the argument is used for nothing else, its own address serves as the array of numbers it is walked as, and the
/// argument's description says so too.
pub(crate) fn name_threadgroup_arrays(san_ll: &str) -> Option<String> {
    if !san_ll.contains("getelementptr") || !san_ll.contains("ptr addrspace(3)") {
        return None;
    }
    let one_number = |ty: &str| {
        san_ll.lines().any(|line| {
            line.strip_prefix(ty).is_some_and(|rest| matches!(rest, " = type { i32 }" | " = type { float }"))
        })
    };
    let mut items = parse_items(san_ll)?;
    let mut arguments = Vec::new();
    for item in &mut items {
        let Item::Func(f) = item else { continue };
        let found = f.body.iter().enumerate().find_map(|(at, line)| {
            let (name, rest) = strip_comment(line).trim().split_once(" = ")?;
            let rest = rest.strip_prefix("getelementptr ")?;
            let (ty, place) = rest.strip_prefix("inbounds ").unwrap_or(rest).split_once(", ptr addrspace(3) ")?;
            let (base, indices) = place.split_once(", ")?;
            let argument = f.header.contains(&format!(" {base},")) || f.header.contains(&format!(" {base})"));
            let uses: usize = f.body.iter().map(|line| uses_of(line, base)).sum();
            (argument && uses == 1 && indices == "i64 0, i32 0" && one_number(ty) && described(san_ll, base) == 1)
                .then(|| (at, name.to_string(), base.to_string()))
        });
        let Some((at, name, base)) = found else { continue };
        f.body.remove(at);
        for line in &mut f.body {
            if uses_of(line, &name) != 0 {
                *line = put_name(line, &name, &base);
            }
        }
        arguments.push(base);
    }
    for line in items.iter_mut().filter_map(|item| if let Item::Raw(lines) = item { Some(lines) } else { None }).flatten() {
        if arguments.iter().any(|argument| describes(line, argument)) {
            if let Some((before, (_, after))) =
                line.split_once("!\"air.struct_type_info\", ").and_then(|(before, rest)| Some((before, rest.split_once(", ")?)))
            {
                *line = format!("{before}{after}");
            }
        }
    }
    (!arguments.is_empty()).then(|| render(&items, san_ll.ends_with('\n')))
}

/// Whether the metadata line describes the threadgroup argument `%name` as a structure.
fn describes(line: &str, argument: &str) -> bool {
    line.starts_with('!')
        && line.contains("!\"air.address_space\", i32 3, !\"air.struct_type_info\", ")
        && line.contains(&format!("!\"air.arg_name\", !\"{}\"", argument.trim_start_matches('%')))
}

fn described(san_ll: &str, argument: &str) -> usize {
    san_ll.lines().filter(|line| describes(line, argument)).count()
}

fn is_name_byte(byte: u8) -> bool {
    byte.is_ascii_alphanumeric() || matches!(byte, b'.' | b'_' | b'$' | b'-')
}

fn uses_of(line: &str, name: &str) -> usize {
    line.match_indices(name).filter(|(at, _)| !line.as_bytes().get(at + name.len()).is_some_and(|b| is_name_byte(*b))).count()
}

fn put_name(line: &str, name: &str, by: &str) -> String {
    let mut out = String::with_capacity(line.len());
    let mut from = 0;
    for (at, _) in line.match_indices(name) {
        if !line.as_bytes().get(at + name.len()).is_some_and(|b| is_name_byte(*b)) {
            out.push_str(&line[from..at]);
            out.push_str(by);
            from = at + name.len();
        }
    }
    out.push_str(&line[from..]);
    out
}

#[cfg(test)]
mod tests {
    use super::*;

    const MODULE: &str = r#"%class.C = type { ptr addrspace(2) }
define void @k(ptr addrspace(2) noundef %p) {
  %c = alloca %class.C, align 8
  store ptr addrspace(2) %p, ptr %c, align 8
  call fastcc void @f(ptr noundef %c)
  ret void
}
define internal fastcc void @f(ptr noundef %this) {
entry:
  %g = getelementptr inbounds %class.C, ptr %this, i64 0, i32 0
  %a = load ptr addrspace(2), ptr %g, align 8
  br label %loop
loop:
  %q = phi ptr addrspace(2) [ %a, %entry ], [ %b, %loop ]
  %n = phi i32 [ 0, %entry ], [ %m, %loop ]
  %b = load ptr addrspace(2), ptr %g, align 8
  %m = load i32, ptr addrspace(2) %q, align 4
  %z = icmp eq i32 %m, 0
  br i1 %z, label %loop, label %done
done:
  ret void
}
"#;

    #[test]
    fn a_merge_of_the_same_field_is_read_again() {
        let out = read_fixed_pointers_again(MODULE).expect("changed");
        assert!(!out.contains("phi ptr"), "{out}");
        let (phi, load) = (out.find("%n = phi").unwrap(), out.find("%q = load ptr addrspace(2), ptr %m2v.fixed.q").unwrap());
        assert!(phi < load && load < out.find("%m = load i32").unwrap(), "{out}");
    }

    #[test]
    fn a_merge_of_places_in_it_becomes_a_merge_of_indices() {
        let module = MODULE
            .replace("  br label %loop\n", "  %p0 = getelementptr inbounds [4 x i32], ptr addrspace(2) %a, i64 0, i64 0\n  br label %loop\n")
            .replace("  %n = phi", "  %w = phi ptr addrspace(2) [ %p0, %entry ], [ %p1, %loop ]\n  %n = phi")
            .replace("  %z = icmp", "  %e = zext i32 %m to i64\n  %p1 = getelementptr inbounds [4 x i32], ptr addrspace(2) %b, i64 0, i64 %e\n  %v = load i32, ptr addrspace(2) %w, align 4\n  %z = icmp");
        let out = read_fixed_pointers_again(&module).expect("changed");
        assert!(!out.contains("phi ptr"), "{out}");
        assert!(out.contains("%m2v.at1.w = phi i64 [ 0, %entry ], [ %e, %loop ]"), "{out}");
        assert!(out.contains("%w = getelementptr inbounds [4 x i32], ptr addrspace(2) %m2v.fixed.w.p, i64 0, i64 %m2v.at1.w"), "{out}");
    }

    #[test]
    fn a_field_written_again_or_another_pointer_stays() {
        let again = MODULE.replace("  %z = icmp", "  store ptr addrspace(2) %q, ptr %g, align 8\n  %z = icmp");
        assert!(read_fixed_pointers_again(&again).is_none());
        let other = MODULE.replace("[ %b, %loop ]\n  %n", "[ %o, %loop ]\n  %n");
        assert!(read_fixed_pointers_again(&other).is_none());
        let late = MODULE.replace("@f(ptr noundef %c)\n  ret", "@f(ptr noundef %c)\n  store ptr addrspace(2) %p, ptr %c, align 8\n  ret");
        assert!(read_fixed_pointers_again(&late).is_none());
    }

    #[test]
    fn a_fill_through_the_first_member_names_the_object() {
        let fill = |to: &str| format!("  call void @llvm.memset.p0.i64(ptr noundef align 16 {to}, i8 0, i64 32, i1 false)");
        let module = |to: &str| {
            format!(
                "define void @k() {{\n  %o = alloca %struct.R, align 16\n  %m = getelementptr inbounds %struct.R, ptr %o, i64 0, i32 0\n  %n = getelementptr inbounds %struct.R, ptr %o, i64 0, i32 1\n{}\n  ret void\n}}\n",
                fill(to)
            )
        };
        assert_eq!(name_whole_objects(&module("%m")).as_deref(), Some(module("%o").as_str()));
        assert!(name_whole_objects(&module("%n")).is_none());
    }

    #[test]
    fn threadgroup_atomics_walked_as_numbers_are_named_themselves() {
        let module = |ty: &str, more: &str| {
            format!(
                "%struct.A = type {{ {ty} }}\ndefine void @k(ptr addrspace(3) noundef %a, i32 %i) {{\n  \
                 %5 = getelementptr %struct.A, ptr addrspace(3) %a, i64 0, i32 0\n  \
                 %50 = getelementptr i32, ptr addrspace(3) %5, i32 %i\n{more}  \
                 store i32 1, ptr addrspace(3) %50, align 4\n  ret void\n}}\n\
                 !5 = !{{i32 3, !\"air.buffer\", !\"air.address_space\", i32 3, !\"air.struct_type_info\", !6, \
                 !\"air.arg_type_size\", i32 4, !\"air.arg_name\", !\"a\"}}\n"
            )
        };
        let out = name_threadgroup_arrays(&module("i32", "")).expect("changed");
        assert!(out.contains("%50 = getelementptr i32, ptr addrspace(3) %a, i32 %i"));
        assert!(out.contains("ptr addrspace(3) %50, align 4") && !out.contains("%5 "));
        assert!(out.contains("i32 3, !\"air.arg_type_size\", i32 4"));
        assert!(name_threadgroup_arrays(&module("i32, i32", "")).is_none());
        assert!(name_threadgroup_arrays(&module("i32", "  store i32 2, ptr addrspace(3) %a, align 4\n")).is_none());
    }
}
