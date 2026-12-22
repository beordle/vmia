use std::fs;
use std::path::Path;
use vmia_glsl2wgsl::compile_program;

fn main() {
    let dir = std::env::args().nth(1).unwrap_or_else(|| "/tmp/orca-gui-rootfs/usr/share/OrcaSlicer/shaders/140".into());
    let mut pairs: Vec<(String, String, String)> = Vec::new();
    let mut entries: Vec<_> = fs::read_dir(&dir).expect("read_dir").filter_map(|e| e.ok()).collect();
    entries.sort_by_key(|e| e.file_name());
    for e in &entries {
        let p = e.path();
        if p.extension().and_then(|s| s.to_str()) == Some("vs") {
            let stem = p.file_stem().unwrap().to_string_lossy().to_string();
            let fs_path = Path::new(&dir).join(format!("{}.fs", stem));
            if fs_path.exists() {
                pairs.push((stem, p.to_string_lossy().into(), fs_path.to_string_lossy().into()));
            }
        }
    }
    let mut ok_count = 0;
    let mut fail_count = 0;
    for (name, vs_p, fs_p) in &pairs {
        let vs = fs::read_to_string(vs_p).unwrap();
        let fs = fs::read_to_string(fs_p).unwrap();
        let res = compile_program(&vs, &fs);
        if res.ok {
            ok_count += 1;
            println!(
                "PASS {:32} vs_ubo={:4}B fs_ubo={:4}B uniforms={:2} attribs={:2} tex={}",
                name,
                res.vs_ubo_size,
                res.fs_ubo_size,
                res.uniforms.len(),
                res.attribs.len(),
                res.textures.len()
            );
        } else {
            fail_count += 1;
            println!("FAIL {:32} {}", name, res.error.unwrap_or_default());
        }
    }
    println!("\nSUMMARY: {}/{} shader programs compiled to validated WGSL!", ok_count, ok_count + fail_count);
    if fail_count > 0 {
        std::process::exit(1);
    }
}
