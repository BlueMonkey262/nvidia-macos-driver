// fc_replay IN.ll STAGE OUT.ll [index=hexbytes]...: fixes a module's function constants as nvmtl_translate_fc does, writes
// the text that is then translated, and prints how long each step takes. The values are in the .txt that the plugin's
// NVMTL_FC_DUMP_ALL writes beside the module.
use metal2vulkan::{linked_functions::*, passes::{Stage, TransformOptions}};
use std::time::Instant;
fn main() {
    let a: Vec<String> = std::env::args().collect();
    let ll = std::fs::read_to_string(&a[1]).expect("read");
    let st = match a[2].as_str() { "vertex" => Stage::Vertex, "kernel" => Stage::Kernel, _ => Stage::Fragment };
    let values: Vec<(u32, Vec<u8>)> = a[4..].iter().map(|s| { let (i, v) = s.split_once('=').expect("index=hex");
        (i.parse().unwrap(), (0..v.len() / 2).map(|k| u8::from_str_radix(&v[2 * k..2 * k + 2], 16).unwrap()).collect()) }).collect();
    let t = Instant::now();
    let s = metal2vulkan::specialize_air_function_constants(&ll, &values).expect("constants");
    println!("constants {:?}: {} -> {} bytes", t.elapsed(), ll.len(), s.len()); let t = Instant::now();
    let s = specialize_visible_function_references(s.as_ref(), &LinkedFunctionLinkage::default()).expect("visible functions");
    println!("visible functions {:?}: {} bytes", t.elapsed(), s.as_str().len()); let t = Instant::now();
    std::fs::write(&a[3], s.as_str()).expect("write");
    let r = metal2vulkan::translate_native_no_retry_constructed_with_options(s.as_str(), st, TransformOptions::default());
    if let Ok(v) = &r { std::fs::write(format!("{}.spv", a[3]), v).expect("write"); }
    println!("translation {:?}: {}", t.elapsed(), match &r { Ok(v) => format!("OK {} bytes", v.len()), Err(e) => e.clone() });
    if r.is_err() {
        let t = Instant::now(); let kept = metal2vulkan::keep_objects_in_stack_memory(s.as_str());
        println!("stack memory {:?}: {:?} bytes", t.elapsed(), kept.as_ref().map(String::len));
        if let Some(kept) = kept {
            std::fs::write(format!("{}.stack", a[3]), &kept).expect("write"); let t = Instant::now();
            let r = metal2vulkan::translate_native_no_retry_constructed_with_options(&kept, st, TransformOptions::default());
            println!("stack translation {:?}: {}", t.elapsed(), match &r { Ok(v) => format!("OK {} bytes", v.len()), Err(e) => e.clone() });
            if let Ok(v) = r { std::fs::write(format!("{}.spv", a[3]), v).expect("write"); return; }
        }
        let t = Instant::now(); let inlined = metal2vulkan::inline_and_forward_object_fields(s.as_str());
        println!("inlining {:?}: {:?} bytes", t.elapsed(), inlined.as_ref().map(String::len)); let t = Instant::now();
        let r = metal2vulkan::translate_native_no_retry_constructed_with_options(inlined.as_deref().unwrap_or(s.as_str()), st, TransformOptions::default());
        println!("second translation {:?}: {}", t.elapsed(), match &r { Ok(v) => format!("OK {} bytes", v.len()), Err(e) => e.clone() });
    }
}
