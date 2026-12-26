//! Links a shader that reads a visible function table with no functions at all: link_empty IN.ll STAGE OUT.ll
use metal2vulkan::passes::Stage;

fn main() {
    let a: Vec<String> = std::env::args().skip(1).collect();
    if a.len() != 3 {
        eprintln!("usage: link_empty IN.ll vertex|fragment|kernel OUT.ll");
        std::process::exit(2);
    }
    let stage = match a[1].as_str() {
        "vertex" => Stage::Vertex,
        "fragment" => Stage::Fragment,
        _ => Stage::Kernel,
    };
    let text = std::fs::read_to_string(&a[0]).expect("read input");
    match metal2vulkan::specialize_runtime_table_module(&text, stage, Vec::new(), &[]) {
        Ok(t) => std::fs::write(&a[2], t).expect("write output"),
        Err(e) => {
            eprintln!("REFUSED: {e}");
            std::process::exit(1);
        }
    }
}
