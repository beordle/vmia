use naga::back::wgsl;
use naga::front::glsl::{Frontend, Options};
use naga::valid::{Capabilities, ValidationFlags, Validator};
use naga::{AddressSpace, Handle, Module, ScalarKind, ShaderStage, Type, TypeInner, VectorSize};
use serde::Serialize;
use std::collections::HashMap;
use std::slice;

#[derive(Serialize, Clone, Debug)]
pub struct UniformField {
    pub name: String,
    pub offset: u32,
    pub size: u32,
    pub kind: String,
    pub stage_mask: u32, // 1 = vs, 2 = fs, 3 = both
}

#[derive(Serialize, Clone, Debug)]
pub struct AttribInfo {
    pub name: String,
    pub location: u32,
}

#[derive(Serialize, Clone, Debug)]
pub struct TextureInfo {
    pub name: String,
    pub group: u32,
    pub tex_binding: u32,
    pub sampler_binding: i32,
    pub stage_mask: u32,
    pub sample_type: String,
}

#[derive(Serialize, Clone, Debug)]
pub struct UboBlockInfo {
    pub name: String,
    pub group: u32,
    pub binding: u32,
    pub stage_mask: u32,
}

#[derive(Serialize, Debug)]
pub struct CompileResult {
    pub ok: bool,
    #[serde(skip_serializing_if = "Option::is_none")]
    pub error: Option<String>,
    #[serde(skip_serializing_if = "Option::is_none")]
    pub vs_wgsl: Option<String>,
    #[serde(skip_serializing_if = "Option::is_none")]
    pub fs_wgsl: Option<String>,
    pub vs_ubo_size: u32,
    pub fs_ubo_size: u32,
    pub uniforms: Vec<UniformField>,
    pub attribs: Vec<AttribInfo>,
    pub textures: Vec<TextureInfo>,
    pub ubo_blocks: Vec<UboBlockInfo>,
}

struct NormalizedShader {
    glsl450: String,
    attribs: Vec<AttribInfo>,
    out_locs: HashMap<String, u32>,
    tex_bindings: Vec<(String, u32, i32, String)>, // (name, tex_binding, sampler_binding, sample_type)
    ubo_blocks: Vec<(String, u32)>,                // (block_name, binding)
    has_ubo: bool,
}

fn strip_comments(src: &str) -> String {
    let bytes = src.as_bytes();
    let mut out = String::with_capacity(src.len());
    let mut i = 0;
    while i < bytes.len() {
        if i + 1 < bytes.len() && bytes[i] == b'/' && bytes[i + 1] == b'/' {
            i += 2;
            while i < bytes.len() && bytes[i] != b'\n' {
                i += 1;
            }
        } else if i + 1 < bytes.len() && bytes[i] == b'/' && bytes[i + 1] == b'*' {
            i += 2;
            while i + 1 < bytes.len() && !(bytes[i] == b'*' && bytes[i + 1] == b'/') {
                if bytes[i] == b'\n' {
                    out.push('\n');
                }
                i += 1;
            }
            i = (i + 2).min(bytes.len());
            out.push(' ');
        } else {
            out.push(bytes[i] as char);
            i += 1;
        }
    }
    out
}

fn is_sampler_type(ty: &str) -> bool {
    matches!(
        ty,
        "sampler2D"
            | "isampler2D"
            | "usampler2D"
            | "samplerBuffer"
            | "isamplerBuffer"
            | "usamplerBuffer"
            | "sampler2DShadow"
            | "samplerCube"
            | "sampler3D"
            | "sampler2DArray"
            | "sampler1D"
            | "sampler2DMS"
    )
}

fn is_buffer_sampler(ty: &str) -> bool {
    matches!(ty, "samplerBuffer" | "isamplerBuffer" | "usamplerBuffer")
}

fn sample_type_for_sampler(ty: &str) -> &'static str {
    match ty {
        "isampler2D" | "isamplerBuffer" => "sint",
        "usampler2D" | "usamplerBuffer" => "uint",
        "samplerBuffer" => "unfilterable-float",
        _ => "float",
    }
}

fn texture_type_for_sampler(ty: &str) -> &'static str {
    match ty {
        "isampler2D" | "isamplerBuffer" => "itexture2D",
        "usampler2D" | "usamplerBuffer" => "utexture2D",
        "samplerCube" => "textureCube",
        "sampler3D" => "texture3D",
        "sampler2DArray" => "texture2DArray",
        "sampler2DShadow" => "texture2D",
        _ => "texture2D",
    }
}

fn rewrite_tbo_calls(src: &str, name: &str) -> String {
    // 1) textureSize(name) -> (textureSize(_vmia_t_name, 0).x * textureSize(_vmia_t_name, 0).y)
    let mut s = src.replace(
        &format!("textureSize({})", name),
        &format!("(textureSize(_vmia_t_{}, 0).x * textureSize(_vmia_t_{}, 0).y)", name, name),
    );
    s = s.replace(
        &format!("textureSize( {})", name),
        &format!("(textureSize(_vmia_t_{}, 0).x * textureSize(_vmia_t_{}, 0).y)", name, name),
    );
    // 2) texelFetch(name, <expr>) -> texelFetch(_vmia_t_name, ivec2((int(<expr>)) & 4095, (int(<expr>)) >> 12), 0)
    let needle = format!("texelFetch({},", name);
    let mut out = String::with_capacity(s.len() + 64);
    let mut rest = s.as_str();
    while let Some(pos) = rest.find(&needle) {
        out.push_str(&rest[..pos]);
        let after = &rest[pos + needle.len()..];
        let bytes = after.as_bytes();
        let mut depth: i32 = 1;
        let mut end = 0;
        while end < bytes.len() && depth > 0 {
            if bytes[end] == b'(' {
                depth += 1;
            } else if bytes[end] == b')' {
                depth -= 1;
                if depth == 0 {
                    break;
                }
            }
            end += 1;
        }
        let expr = after[..end].trim();
        out.push_str(&format!(
            "texelFetch(_vmia_t_{}, ivec2((int({})) & 4095, (int({})) >> 12), 0)",
            name, expr, expr
        ));
        rest = if end < after.len() { &after[end + 1..] } else { "" };
    }
    out.push_str(rest);
    out
}

fn sampler_kind_for_sampler(ty: &str) -> &'static str {
    if ty == "sampler2DShadow" {
        "samplerShadow"
    } else {
        "sampler"
    }
}

fn replace_ident_word(src: &str, ident: &str, replacement: &str) -> String {
    let bytes = src.as_bytes();
    let id = ident.as_bytes();
    let mut out = String::with_capacity(src.len() + 32);
    let mut i = 0;
    while i < bytes.len() {
        if i + id.len() <= bytes.len() && &bytes[i..i + id.len()] == id {
            let prev_ok = i == 0 || !(bytes[i - 1].is_ascii_alphanumeric() || bytes[i - 1] == b'_' || bytes[i - 1] == b'.');
            let next_ok = i + id.len() == bytes.len()
                || !(bytes[i + id.len()].is_ascii_alphanumeric() || bytes[i + id.len()] == b'_');
            if prev_ok && next_ok {
                out.push_str(replacement);
                i += id.len();
                continue;
            }
        }
        out.push(bytes[i] as char);
        i += 1;
    }
    out
}

/// Normalize OpenGL GLSL (110/140/150/300es/330/450) into valid Vulkan GLSL 450 for naga::front::glsl.
fn normalize_opengl_glsl(
    raw: &str,
    stage: ShaderStage,
    ubo_binding: u32,
    next_tex_binding: &mut u32,
    vs_out_locs: &HashMap<String, u32>,
) -> NormalizedShader {
    let clean = strip_comments(raw);
    let is_vs = stage == ShaderStage::Vertex;

    let mut is_v110 = false;
    let mut lines_out: Vec<String> = Vec::new();
    let mut ubo_members: Vec<String> = Vec::new();
    let mut bool_uniforms: Vec<String> = Vec::new();
    let mut struct_bool_fields: Vec<String> = Vec::new();
    let mut sampler_decls: Vec<(String, String, u32, i32)> = Vec::new(); // (orig_ty, name, tex_b, samp_b)
    let mut ubo_blocks: Vec<(String, u32)> = Vec::new();
    let mut attribs: Vec<AttribInfo> = Vec::new();
    let mut out_locs: HashMap<String, u32> = HashMap::new();
    let mut next_in_loc: u32 = 0;
    let mut next_out_loc: u32 = 0;

    // Collect top-level statements by tracking brace depth.
    // Keep preprocessor directives (#...) line-by-line.
    let mut depth: i32 = 0;
    let mut cur_stmt = String::new();
    let mut top_items: Vec<(bool, String)> = Vec::new(); // (is_preproc, text)

    for line in clean.lines() {
        let trimmed = line.trim();
        if trimmed.starts_with('#') {
            if !cur_stmt.trim().is_empty() {
                top_items.push((false, std::mem::take(&mut cur_stmt)));
            }
            if trimmed.starts_with("#version") {
                if trimmed.contains("110") || trimmed.contains("120") {
                    is_v110 = true;
                }
                continue; // we emit #version 450 at the top
            }
            if trimmed.starts_with("#extension") {
                continue;
            }
            top_items.push((true, line.to_string()));
            continue;
        }
        for ch in line.chars() {
            cur_stmt.push(ch);
            match ch {
                '{' => depth += 1,
                '}' => {
                    depth -= 1;
                    if depth <= 0 {
                        depth = 0;
                        // Wait for ';' if struct, or flush if function body
                        let t = cur_stmt.trim_start();
                        let is_block_decl = t.starts_with("struct")
                            || t.starts_with("layout")
                            || t.starts_with("uniform")
                            || t.starts_with("in ")
                            || t.starts_with("out ")
                            || t.starts_with("buffer ");
                        if !is_block_decl {
                            top_items.push((false, std::mem::take(&mut cur_stmt)));
                        }
                    }
                }
                ';' if depth == 0 => {
                    top_items.push((false, std::mem::take(&mut cur_stmt)));
                }
                _ => {}
            }
        }
        cur_stmt.push('\n');
    }
    if !cur_stmt.trim().is_empty() {
        top_items.push((false, cur_stmt));
    }

    // Track where to insert the UBO (right before the first function, at preprocessor depth 0).
    let mut ubo_insert_idx: Option<usize> = None;
    let mut seen_func = false;
    let mut preproc_depth: usize = 0;
    let mut tbo_names: Vec<String> = Vec::new();

    for (is_preproc, item) in top_items {
        if is_preproc {
            let t = item.trim();
            if t.starts_with("#if") {
                preproc_depth += 1;
            } else if t.starts_with("#endif") {
                preproc_depth = preproc_depth.saturating_sub(1);
            }
            lines_out.push(item);
            continue;
        }
        let mut s = item.trim().to_string();
        if s.is_empty() {
            continue;
        }

        // Struct definitions: replace `bool field;` with `uint _vmia_b_field;` for WGSL uniform host-shareability.
        if s.starts_with("struct ") {
            let mut rewritten = String::new();
            for line in s.lines() {
                let lt = line.trim();
                if let Some(rest) = lt.strip_prefix("bool ") {
                    let fname = rest.trim_end_matches(';').trim();
                    if !fname.is_empty() && !fname.contains(' ') {
                        struct_bool_fields.push(fname.to_string());
                        rewritten.push_str(&format!("    uint _vmia_b_{};\n", fname));
                        continue;
                    }
                }
                rewritten.push_str(line);
                rewritten.push('\n');
            }
            lines_out.push(rewritten.trim_end().to_string());
            if !seen_func && preproc_depth == 0 {
                ubo_insert_idx = Some(lines_out.len());
            }
            continue;
        }

        // Top-level const declarations before first function (e.g. `const int SAMPLE_COUNT = 16;`)
        if s.starts_with("const ") {
            lines_out.push(s);
            if !seen_func && preproc_depth == 0 {
                ubo_insert_idx = Some(lines_out.len());
            }
            continue;
        }

        // Skip function definitions / prototypes (contain '(' at top level before '=' or ';')
        let before_eq = s.split('=').next().unwrap_or(&s);
        let is_func = before_eq.contains('(') && !before_eq.trim_start().starts_with("layout");
        if is_func {
            if !seen_func && preproc_depth == 0 {
                seen_func = true;
                if ubo_insert_idx.is_none() {
                    ubo_insert_idx = Some(lines_out.len());
                }
            }
            lines_out.push(s);
            continue;
        }

        // Normalize legacy 110 qualifiers
        if is_v110 {
            if let Some(rest) = s.strip_prefix("attribute ") {
                s = format!("in {}", rest);
            } else if let Some(rest) = s.strip_prefix("varying ") {
                s = format!("{} {}", if is_vs { "out" } else { "in" }, rest);
            }
        }

        // Strip noperspective
        s = s.replace("noperspective ", "");

        // Strip precision statements (not needed in GLSL 450)
        if s.starts_with("precision ") {
            continue;
        }

        // Anonymous uniform struct: `uniform struct { ... } name;` -> named struct + UBO member
        if s.starts_with("uniform struct") && s.contains('{') {
            if let (Some(lb), Some(rb)) = (s.find('{'), s.rfind('}')) {
                let body = &s[lb..=rb];
                let tail = s[rb + 1..].trim().trim_end_matches(';').trim();
                if !tail.is_empty() {
                    let sname = format!("_vmia_us_{}", lines_out.len());
                    lines_out.push(format!("struct {} {};", sname, body));
                    ubo_members.push(format!("    {} {};", sname, tail));
                    continue;
                }
            }
        }

        // Interface blocks: `in BlockName { ... } [inst];` / `out BlockName { ... } [inst];`
        if (s.starts_with("in ") || s.starts_with("out ")) && s.contains('{') {
            if let (Some(lb), Some(rb)) = (s.find('{'), s.rfind('}')) {
                if s[lb + 1..rb].trim().is_empty() {
                    continue; // Empty interface block (no members); naga rejects empty `{}`
                }
            }
            let loc = if s.starts_with("out ") && is_vs {
                let l = next_out_loc;
                next_out_loc += 8;
                l
            } else {
                0
            };
            lines_out.push(format!("layout(location = {}) {}", loc, s));
            continue;
        }

        // Zero-length array declarations (e.g. `vec4 ps_in[0];`) are illegal in Vulkan GLSL 450 / naga.
        if s.ends_with("[0];") {
            s = format!("{}[1];", &s[..s.len() - 4]);
        }

        // Named GLSL uniform interface block: `[layout(...)] uniform BlockName { ... } [inst];`
        if (s.starts_with("layout") || s.starts_with("uniform ")) && s.contains("uniform ") && s.contains('{') {
            if let Some(brace_idx) = s.find('{') {
                let header = &s[..brace_idx];
                let body = &s[brace_idx..];
                if let Some(u_pos) = header.find("uniform ") {
                    let block_name = header[u_pos + 8..].trim();
                    if !block_name.is_empty()
                        && block_name != "struct"
                        && block_name.bytes().all(|b| b.is_ascii_alphanumeric() || b == b'_')
                    {
                        let b = *next_tex_binding;
                        *next_tex_binding += 1;
                        ubo_blocks.push((block_name.to_string(), b));
                        lines_out.push(format!("layout(set = 0, binding = {}, std140) uniform {} {}", b, block_name, body));
                        continue;
                    }
                }
            }
        }

        // Already has layout(location = ...) or layout(binding = ...)
        if s.starts_with("layout") {
            lines_out.push(s);
            continue;
        }

        // Parse simple top-level declaration: [qualifiers...] <type> <decl_list>;
        let no_semi = s.trim_end_matches(';').trim();
        let tokens: Vec<&str> = no_semi.split_whitespace().collect();
        if tokens.len() >= 3 {
            let mut idx = 0;
            let mut storage = "";
            let mut interp_quals: Vec<&str> = Vec::new();
            while idx < tokens.len() {
                match tokens[idx] {
                    "uniform" | "in" | "out" => {
                        storage = tokens[idx];
                        idx += 1;
                    }
                    "flat" | "smooth" | "centroid" | "sample" | "invariant" => {
                        interp_quals.push(tokens[idx]);
                        idx += 1;
                    }
                    "highp" | "mediump" | "lowp" => {
                        idx += 1;
                    }
                    _ => break,
                }
            }
            if !storage.is_empty() && idx + 1 < tokens.len() && !s.contains('{') {
                let ty = tokens[idx];
                let rest = tokens[idx + 1..].join(" ");
                // Strip any default initializer `= ...` for uniform/in/out
                let decls_str = rest.split('=').next().unwrap_or(&rest).trim();

                if storage == "uniform" {
                    for part in decls_str.split(',') {
                        let p = part.trim();
                        if p.is_empty() {
                            continue;
                        }
                        let name = p.split('[').next().unwrap_or(p).trim();
                        if is_sampler_type(ty) {
                            let is_tbo = is_buffer_sampler(ty);
                            let tb = *next_tex_binding;
                            let sb = if is_tbo || ty == "isampler2D" || ty == "usampler2D" {
                                *next_tex_binding += 1;
                                -1i32
                            } else {
                                *next_tex_binding += 2;
                                (tb + 1) as i32
                            };
                            if is_tbo {
                                tbo_names.push(name.to_string());
                            }
                            sampler_decls.push((ty.to_string(), name.to_string(), tb, sb));
                        } else if ty == "bool" {
                            bool_uniforms.push(name.to_string());
                            let arr = if let Some(bi) = p.find('[') { &p[bi..] } else { "" };
                            ubo_members.push(format!("    uint _vmia_b_{}{};", name, arr));
                        } else {
                            ubo_members.push(format!("    {} {};", ty, p));
                        }
                    }
                    continue;
                } else if storage == "in" || storage == "out" {
                    let qstr = if interp_quals.is_empty() {
                        String::new()
                    } else {
                        format!("{} ", interp_quals.join(" "))
                    };
                    for part in decls_str.split(',') {
                        let p = part.trim();
                        if p.is_empty() {
                            continue;
                        }
                        let name = p.split('[').next().unwrap_or(p).trim();
                        let loc = if is_vs && storage == "in" {
                            let l = next_in_loc;
                            next_in_loc += 1;
                            attribs.push(AttribInfo {
                                name: name.to_string(),
                                location: l,
                            });
                            l
                        } else if is_vs && storage == "out" {
                            let l = next_out_loc;
                            next_out_loc += 1;
                            out_locs.insert(name.to_string(), l);
                            l
                        } else if !is_vs && storage == "in" {
                            if let Some(&l) = vs_out_locs.get(name) {
                                l
                            } else {
                                // Geometry-shader intermediate input not emitted by VS (e.g. dashed_thick_lines):
                                // bind as a safe constant so WebGPU pipeline validation succeeds cleanly.
                                let init = if ty.starts_with('i') || ty.starts_with('u') {
                                    format!("{}(0)", ty)
                                } else {
                                    format!("{}(1.0)", ty)
                                };
                                lines_out.push(format!("const {} {} = {};", ty, p, init));
                                continue;
                            }
                        } else {
                            let l = next_out_loc;
                            next_out_loc += 1;
                            l
                        };
                        lines_out.push(format!("layout(location = {}) {}{} {} {};", loc, qstr, storage, ty, p));
                    }
                    continue;
                }
            }
        }

        lines_out.push(s);
    }

    // Build UBO + sampler declarations block
    let mut injected: Vec<String> = Vec::new();
    let has_ubo = !ubo_members.is_empty();
    if has_ubo {
        injected.push(format!(
            "layout(set = 0, binding = {}, std140) uniform _VmiaUBO {{\n{}\n}};",
            ubo_binding,
            ubo_members.join("\n")
        ));
    }
    let mut tex_bindings = Vec::new();
    for (orig_ty, name, tb, sb) in &sampler_decls {
        let tex_ty = texture_type_for_sampler(orig_ty);
        let sample_type = sample_type_for_sampler(orig_ty).to_string();
        injected.push(format!("layout(set = 0, binding = {}) uniform {} _vmia_t_{};", tb, tex_ty, name));
        if *sb >= 0 {
            let samp_ty = sampler_kind_for_sampler(orig_ty);
            injected.push(format!("layout(set = 0, binding = {}) uniform {} _vmia_s_{};", sb, samp_ty, name));
        }
        tex_bindings.push((name.clone(), *tb, *sb, sample_type));
    }
    if is_v110 && !is_vs {
        injected.push("layout(location = 0) out vec4 _vmia_frag_color;".to_string());
    }

    let ins = ubo_insert_idx.unwrap_or(0).min(lines_out.len());
    for (i, decl) in injected.into_iter().enumerate() {
        lines_out.insert(ins + i, decl);
    }

    let mut joined = format!("#version 450\n{}\n", lines_out.join("\n"));

    // Replace bool uniform references with (_vmia_b_<name> != 0u)
    for bname in &bool_uniforms {
        // Only replace after the UBO declaration
        if let Some(pos) = joined.find("};") {
            let (head, tail) = joined.split_at(pos + 2);
            let new_tail = replace_ident_word(tail, bname, &format!("(_vmia_b_{} != 0u)", bname));
            joined = format!("{}{}", head, new_tail);
        }
    }

    // Lower TBO calls (samplerBuffer / usamplerBuffer / isamplerBuffer -> 4096-wide 2D texture)
    for tname in &tbo_names {
        joined = rewrite_tbo_calls(&joined, tname);
    }

    // Replace sampler2D usages across the whole shader (including earlier #define macros):
    // - texelFetch(name, ...) -> texelFetch(_vmia_t_name, ...)
    // - textureSize(name, ...) -> textureSize(_vmia_t_name, ...)
    // - other whole-word `name` -> `orig_ty(_vmia_t_name, _vmia_s_name)`
    //   (note: `_vmia_t_name` and `_vmia_s_name` do not match whole-word `name`!)
    for (orig_ty, name, _, sb) in &sampler_decls {
        joined = joined.replace(&format!("texelFetch({},", name), &format!("texelFetch(_vmia_t_{},", name));
        joined = joined.replace(&format!("texelFetch( {},", name), &format!("texelFetch(_vmia_t_{},", name));
        joined = joined.replace(&format!("textureSize({},", name), &format!("textureSize(_vmia_t_{},", name));
        joined = joined.replace(&format!("textureSize( {},", name), &format!("textureSize(_vmia_t_{},", name));
        if *sb >= 0 {
            let combined = format!("{}(_vmia_t_{}, _vmia_s_{})", orig_ty, name, name);
            joined = replace_ident_word(&joined, name, &combined);
        } else {
            joined = replace_ident_word(&joined, name, &format!("_vmia_t_{}", name));
        }
    }

    // Inline local `const int NAME = NUM;` inside array-length brackets `[NAME]` for naga glsl-in.
    {
        let mut const_ints: Vec<(String, String)> = Vec::new();
        for line in joined.lines() {
            let t = line.trim();
            if let Some(rest) = t.strip_prefix("const int ") {
                if let Some((lhs, rhs)) = rest.split_once('=') {
                    let k = lhs.trim();
                    let v = rhs.trim().trim_end_matches(';').trim();
                    if !k.is_empty() && !v.is_empty() && v.bytes().all(|b| b.is_ascii_digit()) {
                        const_ints.push((k.to_string(), v.to_string()));
                    }
                }
            }
        }
        for (k, v) in const_ints {
            joined = joined.replace(&format!("[{}]", k), &format!("[{}]", v));
        }
    }

    // Replace struct bool member accesses `.field` -> `(._vmia_b_field != 0u)`
    for bf in &struct_bool_fields {
        let dot = format!(".{}", bf);
        let bytes = joined.as_bytes();
        let needle = dot.as_bytes();
        let mut out = String::with_capacity(joined.len() + 32);
        let mut i = 0;
        while i < bytes.len() {
            if i + needle.len() <= bytes.len() && &bytes[i..i + needle.len()] == needle {
                let next_ok = i + needle.len() == bytes.len()
                    || !(bytes[i + needle.len()].is_ascii_alphanumeric() || bytes[i + needle.len()] == b'_');
                if next_ok {
                    // Wrap `expr.field` -> `(expr._vmia_b_field != 0u)` by replacing `.field` with `._vmia_b_field != 0u`
                    out.push_str(&format!("._vmia_b_{} != 0u", bf));
                    i += needle.len();
                    continue;
                }
            }
            out.push(bytes[i] as char);
            i += 1;
        }
        joined = out;
    }

    // OpenGL -> Vulkan builtin names (int in OpenGL GLSL, uint in Vulkan/naga)
    joined = replace_ident_word(&joined, "gl_VertexID", "int(gl_VertexIndex)");
    joined = replace_ident_word(&joined, "gl_InstanceID", "int(gl_InstanceIndex)");

    if is_v110 {
        joined = joined.replace("texture2D(", "texture(");
        if !is_vs {
            joined = replace_ident_word(&joined, "gl_FragColor", "_vmia_frag_color");
        }
    }

    NormalizedShader {
        glsl450: joined,
        attribs,
        out_locs,
        tex_bindings,
        ubo_blocks,
        has_ubo,
    }
}

fn type_kind_str(ty: &Type) -> String {
    match ty.inner {
        TypeInner::Scalar(s) => match s.kind {
            ScalarKind::Float => "f32".into(),
            ScalarKind::Sint => "i32".into(),
            ScalarKind::Uint => "u32".into(),
            ScalarKind::Bool => "bool".into(),
            _ => "other".into(),
        },
        TypeInner::Vector { size, scalar } => {
            let n = match size {
                VectorSize::Bi => 2,
                VectorSize::Tri => 3,
                VectorSize::Quad => 4,
            };
            let p = match scalar.kind {
                ScalarKind::Float => "f",
                ScalarKind::Sint => "i",
                ScalarKind::Uint => "u",
                _ => "x",
            };
            format!("vec{}{}", n, p)
        }
        TypeInner::Matrix { columns, rows, .. } => {
            let c = match columns {
                VectorSize::Bi => 2,
                VectorSize::Tri => 3,
                VectorSize::Quad => 4,
            };
            let r = match rows {
                VectorSize::Bi => 2,
                VectorSize::Tri => 3,
                VectorSize::Quad => 4,
            };
            format!("mat{}x{}f", c, r)
        }
        _ => "other".into(),
    }
}

fn collect_ubo_fields(
    module: &Module,
    ty_handle: Handle<Type>,
    prefix: &str,
    base_offset: u32,
    stage_mask: u32,
    out: &mut Vec<UniformField>,
) {
    let ty = &module.types[ty_handle];
    match &ty.inner {
        TypeInner::Struct { members, .. } => {
            for m in members {
                let raw_name = m.name.as_deref().unwrap_or("");
                let clean_name = raw_name.strip_prefix("_vmia_b_").unwrap_or(raw_name);
                let full = if prefix.is_empty() {
                    clean_name.to_string()
                } else {
                    format!("{}.{}", prefix, clean_name)
                };
                collect_ubo_fields(module, m.ty, &full, base_offset + m.offset, stage_mask, out);
            }
        }
        TypeInner::Array { base, size: naga::ArraySize::Constant(n), stride } => {
            for i in 0..n.get() {
                let full = format!("{}[{}]", prefix, i);
                collect_ubo_fields(module, *base, &full, base_offset + i * stride, stage_mask, out);
            }
        }
        _ => {
            let size = ty.inner.size(module.to_ctx());
            out.push(UniformField {
                name: prefix.to_string(),
                offset: base_offset,
                size,
                kind: type_kind_str(ty),
                stage_mask,
            });
        }
    }
}

fn rewrite_wgsl_texture_sample_level(wgsl: &str) -> String {
    // Rewrite `textureSample(a, b, c)` -> `textureSampleLevel(a, b, c, 0.0)`
    // and `textureSampleBias(a, b, c, d)` -> `textureSampleLevel(a, b, c, 0.0)`
    fn rewrite_call(src: &str, name: &str, drop_last_arg: bool) -> String {
        let needle = format!("{}(", name);
        let bytes = src.as_bytes();
        let mut out = String::with_capacity(src.len() + 64);
        let mut i = 0;
        while i < bytes.len() {
            if src[i..].starts_with(&needle)
                && (i == 0 || !(bytes[i - 1].is_ascii_alphanumeric() || bytes[i - 1] == b'_'))
            {
                let start_args = i + needle.len();
                let mut depth = 1i32;
                let mut j = start_args;
                let mut last_comma = None;
                while j < bytes.len() && depth > 0 {
                    match bytes[j] {
                        b'(' => depth += 1,
                        b')' => depth -= 1,
                        b',' if depth == 1 => last_comma = Some(j),
                        _ => {}
                    }
                    if depth > 0 {
                        j += 1;
                    }
                }
                if depth == 0 {
                    let args_end = if drop_last_arg { last_comma.unwrap_or(j) } else { j };
                    out.push_str("textureSampleLevel(");
                    out.push_str(&src[start_args..args_end]);
                    out.push_str(", 0.0)");
                    i = j + 1;
                    continue;
                }
            }
            out.push(bytes[i] as char);
            i += 1;
        }
        out
    }
    let s1 = rewrite_call(wgsl, "textureSample", false);
    rewrite_call(&s1, "textureSampleBias", true)
}

fn compile_stage(
    glsl450: &str,
    stage: ShaderStage,
    stage_mask: u32,
) -> Result<(String, u32, Vec<UniformField>), String> {
    let mut frontend = Frontend::default();
    let opts = Options::from(stage);
    let module = frontend
        .parse(&opts, glsl450)
        .map_err(|e| format!("GLSL parse error: {:?}", e))?;

    let mut validator = Validator::new(ValidationFlags::all(), Capabilities::empty());
    let info = validator
        .validate(&module)
        .map_err(|e| format!("Naga validation error: {}", e.emit_to_string(glsl450)))?;

    // Extract UBO reflection directly from validated Naga IR
    let mut ubo_size: u32 = 0;
    let mut fields: Vec<UniformField> = Vec::new();
    for (_, gv) in module.global_variables.iter() {
        if gv.space == AddressSpace::Uniform {
            let ty = &module.types[gv.ty];
            if let TypeInner::Struct { span, .. } = ty.inner {
                ubo_size = (span + 15) & !15;
                collect_ubo_fields(&module, gv.ty, "", 0, stage_mask, &mut fields);
            }
        }
    }

    let mut wgsl_out = String::new();
    let mut writer = wgsl::Writer::new(&mut wgsl_out, wgsl::WriterFlags::empty());
    writer
        .write(&module, &info)
        .map_err(|e| format!("WGSL write error: {:?}", e))?;

    // WebGPU/Tint forbids implicit-derivative textureSample/textureSampleBias inside non-uniform
    // control flow (`if (...)`). Rewrite to explicit-LOD textureSampleLevel(..., 0.0) so all
    // OpenGL fragment shaders validate cleanly in Dawn/Tint.
    let mut wgsl_out = rewrite_wgsl_texture_sample_level(&wgsl_out);
    if stage == ShaderStage::Vertex {
        // Remap OpenGL NDC depth [-w, w] to WebGPU NDC depth [0, w].
        wgsl_out = wgsl_out.replace(
            "    main_1();\n",
            "    main_1();\n    gl_Position.z = gl_Position.z * 0.5 + gl_Position.w * 0.5;\n",
        );
    }

    Ok((wgsl_out, ubo_size, fields))
}

pub fn compile_program(vs_src: &str, fs_src: &str) -> CompileResult {
    let mut next_tex_binding: u32 = 2; // 0 = VS UBO, 1 = FS UBO, 2+ = textures/samplers
    let empty_map = HashMap::new();
    let vs_norm = normalize_opengl_glsl(vs_src, ShaderStage::Vertex, 0, &mut next_tex_binding, &empty_map);
    let fs_norm = normalize_opengl_glsl(fs_src, ShaderStage::Fragment, 1, &mut next_tex_binding, &vs_norm.out_locs);

    let (vs_wgsl, vs_ubo_size, vs_uniforms) = match compile_stage(&vs_norm.glsl450, ShaderStage::Vertex, 1) {
        Ok(v) => v,
        Err(e) => {
            return CompileResult {
                ok: false,
                error: Some(format!("VS: {}", e)),
                vs_wgsl: None,
                fs_wgsl: None,
                vs_ubo_size: 0,
                fs_ubo_size: 0,
                uniforms: vec![],
                attribs: vec![],
                textures: vec![],
                ubo_blocks: vec![],
            };
        }
    };

    let (fs_wgsl, fs_ubo_size, fs_uniforms) = match compile_stage(&fs_norm.glsl450, ShaderStage::Fragment, 2) {
        Ok(v) => v,
        Err(e) => {
            return CompileResult {
                ok: false,
                error: Some(format!("FS: {}", e)),
                vs_wgsl: Some(vs_wgsl),
                fs_wgsl: None,
                vs_ubo_size,
                fs_ubo_size: 0,
                uniforms: vec![],
                attribs: vec![],
                textures: vec![],
                ubo_blocks: vec![],
            };
        }
    };

    let mut uniforms = vs_uniforms;
    uniforms.extend(fs_uniforms);

    let mut textures = Vec::new();
    for (name, tb, sb, sample_type) in vs_norm.tex_bindings {
        textures.push(TextureInfo { name, group: 0, tex_binding: tb, sampler_binding: sb, stage_mask: 1, sample_type });
    }
    for (name, tb, sb, sample_type) in fs_norm.tex_bindings {
        textures.push(TextureInfo { name, group: 0, tex_binding: tb, sampler_binding: sb, stage_mask: 2, sample_type });
    }

    let mut ubo_blocks = Vec::new();
    for (name, binding) in vs_norm.ubo_blocks {
        ubo_blocks.push(UboBlockInfo { name, group: 0, binding, stage_mask: 1 });
    }
    for (name, binding) in fs_norm.ubo_blocks {
        ubo_blocks.push(UboBlockInfo { name, group: 0, binding, stage_mask: 2 });
    }

    let _ = (vs_norm.has_ubo, fs_norm.has_ubo);

    CompileResult {
        ok: true,
        error: None,
        vs_wgsl: Some(vs_wgsl),
        fs_wgsl: Some(fs_wgsl),
        vs_ubo_size,
        fs_ubo_size,
        uniforms,
        attribs: vs_norm.attribs,
        textures,
        ubo_blocks,
    }
}

// ---- Minimal C-ABI Wasm exports (zero wasm-bindgen needed) ----

static mut LAST_RESULT: Vec<u8> = Vec::new();

#[no_mangle]
pub extern "C" fn glsl2wgsl_alloc(len: usize) -> *mut u8 {
    let mut buf = Vec::with_capacity(len);
    let ptr = buf.as_mut_ptr();
    std::mem::forget(buf);
    ptr
}

#[no_mangle]
pub extern "C" fn glsl2wgsl_free(ptr: *mut u8, len: usize) {
    if !ptr.is_null() {
        unsafe { drop(Vec::from_raw_parts(ptr, 0, len)); }
    }
}

#[no_mangle]
pub extern "C" fn glsl2wgsl_compile(
    vs_ptr: *const u8,
    vs_len: usize,
    fs_ptr: *const u8,
    fs_len: usize,
) -> usize {
    let vs = unsafe { std::str::from_utf8_unchecked(slice::from_raw_parts(vs_ptr, vs_len)) };
    let fs = unsafe { std::str::from_utf8_unchecked(slice::from_raw_parts(fs_ptr, fs_len)) };
    let res = compile_program(vs, fs);
    let json = serde_json::to_vec(&res).unwrap_or_else(|_| b"{\"ok\":false,\"error\":\"json\"}".to_vec());
    let len = json.len();
    unsafe {
        LAST_RESULT = json;
    }
    len
}

#[derive(Serialize, Debug)]
pub struct SpvEntryPoint {
    pub name: String,
    pub stage: String,
}

#[derive(Serialize, Debug)]
pub struct SpvBindingInfo {
    pub group: u32,
    pub binding: u32,
    pub kind: String,
    pub name: String,
}

#[derive(Serialize, Debug)]
pub struct SpvCompileResult {
    pub ok: bool,
    #[serde(skip_serializing_if = "Option::is_none")]
    pub error: Option<String>,
    #[serde(skip_serializing_if = "Option::is_none")]
    pub wgsl: Option<String>,
    pub entry_points: Vec<SpvEntryPoint>,
    pub bindings: Vec<SpvBindingInfo>,
}

/// Split Vulkan combined image-sampler variables (`OpVariable` of `OpTypeSampledImage`) into
/// separate `OpTypeImage` (`@binding(B)`) and `OpTypeSampler` (`@binding(B+1)`) variables plus
/// `OpSampledImage` at load sites so `naga::front::spv` can translate them into WebGPU WGSL.
fn split_combined_image_samplers(spv_bytes: &[u8]) -> Option<Vec<u8>> {
    if spv_bytes.len() < 20 || (spv_bytes.len() & 3) != 0 {
        return None;
    }
    let words: Vec<u32> = spv_bytes
        .chunks_exact(4)
        .map(|c| u32::from_le_bytes([c[0], c[1], c[2], c[3]]))
        .collect();
    if words[0] != 0x0723_0203 {
        return None;
    }

    let mut si_to_img: HashMap<u32, u32> = HashMap::new();
    let mut arr_to_elem: HashMap<u32, (u32, u32)> = HashMap::new();
    let mut ptr_to_pointee: HashMap<u32, (u32, u32)> = HashMap::new();
    let mut var_set: HashMap<u32, u32> = HashMap::new();
    let mut var_binding: HashMap<u32, u32> = HashMap::new();
    // var_id -> (ptr_ty, si_ty, img_ty)
    let mut combined_vars: HashMap<u32, (u32, u32, u32)> = HashMap::new();
    // var_id -> (ptr_ty, arr_ty, si_ty, img_ty, len_id)
    let mut combined_arr_vars: HashMap<u32, (u32, u32, u32, u32, u32)> = HashMap::new();

    let mut pc = 5usize;
    while pc < words.len() {
        let w = words[pc];
        let op = w & 0xffff;
        let len = (w >> 16) as usize;
        if len == 0 || pc + len > words.len() {
            return None;
        }
        match op {
            27 if len >= 3 => {
                // OpTypeSampledImage [res, img_ty]
                si_to_img.insert(words[pc + 1], words[pc + 2]);
            }
            28 if len >= 4 => {
                // OpTypeArray [res, elem_ty, len_id]
                arr_to_elem.insert(words[pc + 1], (words[pc + 2], words[pc + 3]));
            }
            32 if len >= 4 => {
                // OpTypePointer [res, storage_class, pointee]
                ptr_to_pointee.insert(words[pc + 1], (words[pc + 2], words[pc + 3]));
            }
            71 if len >= 4 => {
                // OpDecorate [target, decoration, value]
                if words[pc + 2] == 34 {
                    var_set.insert(words[pc + 1], words[pc + 3]);
                } else if words[pc + 2] == 33 {
                    var_binding.insert(words[pc + 1], words[pc + 3]);
                }
            }
            59 if len >= 4 => {
                // OpVariable [ptr_ty, var_id, storage_class]
                let ptr_ty = words[pc + 1];
                let var_id = words[pc + 2];
                let sc = words[pc + 3];
                if sc == 0 {
                    if let Some(&(0, pt)) = ptr_to_pointee.get(&ptr_ty) {
                        if let Some(&img_ty) = si_to_img.get(&pt) {
                            combined_vars.insert(var_id, (ptr_ty, pt, img_ty));
                        } else if let Some(&(elem_ty, len_id)) = arr_to_elem.get(&pt) {
                            if let Some(&img_ty) = si_to_img.get(&elem_ty) {
                                combined_arr_vars.insert(var_id, (ptr_ty, pt, elem_ty, img_ty, len_id));
                            }
                        }
                    }
                }
            }
            _ => {}
        }
        pc += len;
    }

    if combined_vars.is_empty() && combined_arr_vars.is_empty() {
        return None;
    }

    let mut next_id = words[3];
    let mut alloc = || {
        let id = next_id;
        next_id += 1;
        id
    };
    let samp_ty = alloc();
    let ptr_samp_ty = alloc();
    // var_id -> (ptr_img_ty, samp_var_id)
    let mut var_remap: HashMap<u32, (u32, u32)> = HashMap::new();
    for (&var_id, _) in &combined_vars {
        var_remap.insert(var_id, (alloc(), alloc()));
    }
    // var_id -> (img_arr_ty, ptr_img_arr_ty, ptr_img_elem_ty, samp_arr_ty, ptr_samp_arr_ty, samp_var_id)
    let mut arr_remap: HashMap<u32, (u32, u32, u32, u32, u32, u32)> = HashMap::new();
    for (&var_id, _) in &combined_arr_vars {
        arr_remap.insert(var_id, (alloc(), alloc(), alloc(), alloc(), alloc(), alloc()));
    }
    // ac_id -> (samp_ac_id, si_ty, img_ty)
    let mut ac_to_samp: HashMap<u32, (u32, u32, u32)> = HashMap::new();

    let mut out: Vec<u32> = Vec::with_capacity(words.len() + 128);
    out.extend_from_slice(&words[..5]);
    let mut emitted_samp_ty = false;

    let mut pc = 5usize;
    while pc < words.len() {
        let w = words[pc];
        let op = w & 0xffff;
        let len = (w >> 16) as usize;
        let inst = &words[pc..pc + len];

        if op == 71 && len >= 4 && inst[2] == 33 && (var_remap.contains_key(&inst[1]) || arr_remap.contains_key(&inst[1])) {
            // Keep original OpDecorate [var_id, Binding, B], and emit Set/Binding+512 for samp_var_id
            out.extend_from_slice(inst);
            let samp_var = if let Some(&(_, sv)) = var_remap.get(&inst[1]) {
                sv
            } else {
                arr_remap[&inst[1]].5
            };
            let set = var_set.get(&inst[1]).copied().unwrap_or(0);
            let bind = inst[3];
            out.extend_from_slice(&[(4 << 16) | 71, samp_var, 34, set]);
            out.extend_from_slice(&[(4 << 16) | 71, samp_var, 33, bind + 512]);
        } else if op == 27 && len >= 3 {
            out.extend_from_slice(inst);
            if !emitted_samp_ty {
                emitted_samp_ty = true;
                out.extend_from_slice(&[(2 << 16) | 26, samp_ty]); // OpTypeSampler
                out.extend_from_slice(&[(4 << 16) | 32, ptr_samp_ty, 0, samp_ty]); // OpTypePointer UniformConstant sampler
            }
        } else if op == 59 && len >= 4 && var_remap.contains_key(&inst[2]) {
            let var_id = inst[2];
            let (_, _, img_ty) = combined_vars[&var_id];
            let (ptr_img_ty, samp_var) = var_remap[&var_id];
            out.extend_from_slice(&[(4 << 16) | 32, ptr_img_ty, 0, img_ty]);
            out.extend_from_slice(&[(4 << 16) | 59, ptr_img_ty, var_id, 0]);
            out.extend_from_slice(&[(4 << 16) | 59, ptr_samp_ty, samp_var, 0]);
        } else if op == 59 && len >= 4 && arr_remap.contains_key(&inst[2]) {
            let var_id = inst[2];
            let (_, _, _, img_ty, len_id) = combined_arr_vars[&var_id];
            let (img_arr_ty, ptr_img_arr_ty, ptr_img_elem_ty, samp_arr_ty, ptr_samp_arr_ty, samp_var) = arr_remap[&var_id];
            out.extend_from_slice(&[(4 << 16) | 28, img_arr_ty, img_ty, len_id]);
            out.extend_from_slice(&[(4 << 16) | 32, ptr_img_arr_ty, 0, img_arr_ty]);
            out.extend_from_slice(&[(4 << 16) | 32, ptr_img_elem_ty, 0, img_ty]);
            out.extend_from_slice(&[(4 << 16) | 28, samp_arr_ty, samp_ty, len_id]);
            out.extend_from_slice(&[(4 << 16) | 32, ptr_samp_arr_ty, 0, samp_arr_ty]);
            out.extend_from_slice(&[(4 << 16) | 59, ptr_img_arr_ty, var_id, 0]);
            out.extend_from_slice(&[(4 << 16) | 59, ptr_samp_arr_ty, samp_var, 0]);
        } else if op == 65 && len >= 5 && combined_arr_vars.contains_key(&inst[3]) {
            // OpAccessChain [ptr_si_ty, ac_id, var_id, idx...]
            let ac_id = inst[2];
            let var_id = inst[3];
            let (_, _, si_ty, img_ty, _) = combined_arr_vars[&var_id];
            let (_, _, ptr_img_elem_ty, _, _, samp_var) = arr_remap[&var_id];
            let samp_ac_id = alloc();
            out.push(inst[0]);
            out.push(ptr_img_elem_ty);
            out.push(ac_id);
            out.push(var_id);
            out.extend_from_slice(&inst[4..]);
            out.push(inst[0]);
            out.push(ptr_samp_ty);
            out.push(samp_ac_id);
            out.push(samp_var);
            out.extend_from_slice(&inst[4..]);
            ac_to_samp.insert(ac_id, (samp_ac_id, si_ty, img_ty));
        } else if op == 61 && len >= 4 && combined_vars.contains_key(&inst[3]) {
            // OpLoad [si_ty, res_id, var_id] -> OpLoad img + OpLoad samp + OpSampledImage
            let si_ty = inst[1];
            let res_id = inst[2];
            let var_id = inst[3];
            let (_, _, img_ty) = combined_vars[&var_id];
            let (_, samp_var) = var_remap[&var_id];
            let tmp_img = alloc();
            let tmp_samp = alloc();
            out.extend_from_slice(&[(4 << 16) | 61, img_ty, tmp_img, var_id]);
            out.extend_from_slice(&[(4 << 16) | 61, samp_ty, tmp_samp, samp_var]);
            out.extend_from_slice(&[(5 << 16) | 86, si_ty, res_id, tmp_img, tmp_samp]); // OpSampledImage
        } else if op == 61 && len >= 4 && ac_to_samp.contains_key(&inst[3]) {
            // OpLoad [si_ty, res_id, ac_id] -> OpLoad img + OpLoad samp + OpSampledImage
            let res_id = inst[2];
            let ac_id = inst[3];
            let (samp_ac_id, si_ty, img_ty) = ac_to_samp[&ac_id];
            let tmp_img = alloc();
            let tmp_samp = alloc();
            out.extend_from_slice(&[(4 << 16) | 61, img_ty, tmp_img, ac_id]);
            out.extend_from_slice(&[(4 << 16) | 61, samp_ty, tmp_samp, samp_ac_id]);
            out.extend_from_slice(&[(5 << 16) | 86, si_ty, res_id, tmp_img, tmp_samp]); // OpSampledImage
        } else {
            out.extend_from_slice(inst);
        }
        pc += len;
    }

    out[3] = next_id;
    let mut bytes = Vec::with_capacity(out.len() * 4);
    for w in out {
        bytes.extend_from_slice(&w.to_le_bytes());
    }
    Some(bytes)
}

/// Lower Vulkan `UNIFORM_TEXEL_BUFFER` (`OpTypeImage` with `Dim=Buffer(5)`, i.e. GLSL
/// `samplerBuffer` / `isamplerBuffer` / `usamplerBuffer`) into a read-only storage buffer
/// (`BufferBlock` struct containing a `RuntimeArray` of `vec4<T>`, stride 16) and rewrite
/// `OpImageFetch` / `OpImageQuerySize` into `OpAccessChain` + `OpLoad` / `OpArrayLength`.
fn lower_texel_buffers(spv_bytes: &[u8]) -> Option<Vec<u8>> {
    if spv_bytes.len() < 20 || (spv_bytes.len() & 3) != 0 {
        return None;
    }
    let words: Vec<u32> = spv_bytes
        .chunks_exact(4)
        .map(|c| u32::from_le_bytes([c[0], c[1], c[2], c[3]]))
        .collect();
    if words[0] != 0x0723_0203 {
        return None;
    }

    let mut buf_img_types: HashMap<u32, (u32, bool, u32)> = HashMap::new(); // img_ty -> (sampled_ty, is_storage, comps)
    let mut dead_arr_types: std::collections::HashSet<u32> = std::collections::HashSet::new();
    let mut ptr_to_pointee: HashMap<u32, (u32, u32)> = HashMap::new();
    let mut tbo_vars: HashMap<u32, (u32, u32, u32, bool, u32)> = HashMap::new(); // var_id -> (ptr_ty, img_ty, sampled_ty, is_storage, comps)
    let mut existing_u32_ty: Option<u32> = None;
    let mut val_types: HashMap<u32, u32> = HashMap::new();

    let mut pc = 5usize;
    while pc < words.len() {
        let w = words[pc];
        let op = w & 0xffff;
        let len = (w >> 16) as usize;
        if len == 0 || pc + len > words.len() {
            return None;
        }
        if len >= 3 && !matches!(op, 1..=39 | 55..=58 | 62 | 71..=74 | 99 | 245..=253) {
            val_types.insert(words[pc + 2], words[pc + 1]);
        }
        match op {
            21 if len >= 4 && words[pc + 2] == 32 && words[pc + 3] == 0 => {
                // OpTypeInt res 32 0 (u32)
                if existing_u32_ty.is_none() {
                    existing_u32_ty = Some(words[pc + 1]);
                }
            }
            25 if len >= 9 && words[pc + 3] == 5 => {
                // OpTypeImage [res, sampled_ty, Dim=Buffer(5), ..., Sampled(words[pc+7]), Format(words[pc+8])]
                let is_storage = words[pc + 7] == 2;
                let fmt = words[pc + 8];
                let comps = if is_storage && matches!(fmt, 3 | 24 | 33) {
                    1u32 // R32f(3), R32i(24), R32ui(33)
                } else if is_storage && matches!(fmt, 6 | 25 | 34) {
                    2u32 // Rg32f(6), Rg32i(25), Rg32ui(34)
                } else {
                    4u32
                };
                buf_img_types.insert(words[pc + 1], (words[pc + 2], is_storage, comps));
            }
            28 if len >= 4 && buf_img_types.contains_key(&words[pc + 2]) => {
                dead_arr_types.insert(words[pc + 1]);
            }
            32 if len >= 4 => {
                ptr_to_pointee.insert(words[pc + 1], (words[pc + 2], words[pc + 3]));
            }
            59 if len >= 4 => {
                let ptr_ty = words[pc + 1];
                let var_id = words[pc + 2];
                let sc = words[pc + 3];
                if sc == 0 {
                    if let Some(&(0, img_ty)) = ptr_to_pointee.get(&ptr_ty) {
                        if let Some(&(sampled_ty, is_storage, comps)) = buf_img_types.get(&img_ty) {
                            tbo_vars.insert(var_id, (ptr_ty, img_ty, sampled_ty, is_storage, comps));
                        }
                    }
                }
            }
            _ => {}
        }
        pc += len;
    }

    if tbo_vars.is_empty() {
        return None;
    }

    let mut next_id = words[3];
    let mut alloc = || {
        let id = next_id;
        next_id += 1;
        id
    };

    let (u32_ty, need_u32_ty) = match existing_u32_ty {
        Some(id) => (id, false),
        None => (alloc(), true),
    };
    let const_0 = alloc();

    // Per TBO variable: (elem_ty, rta_ty, struct_ty, struct_ptr_ty, elem_ptr_ty, sampled_ty, is_storage, comps, zero_id)
    let mut tbo_plan: HashMap<u32, (u32, u32, u32, u32, u32, u32, bool, u32, u32)> = HashMap::new();
    let mut sorted_vars: Vec<u32> = tbo_vars.keys().copied().collect();
    sorted_vars.sort_unstable();
    for var_id in sorted_vars {
        let &(_, _, sampled_ty, is_storage, comps) = &tbo_vars[&var_id];
        let elem_ty = if comps == 1 { sampled_ty } else { alloc() };
        let rta_ty = alloc();
        let struct_ty = alloc();
        let struct_ptr_ty = alloc();
        let elem_ptr_ty = alloc();
        let zero_id = if comps < 4 { alloc() } else { 0 };
        tbo_plan.insert(var_id, (elem_ty, rta_ty, struct_ty, struct_ptr_ty, elem_ptr_ty, sampled_ty, is_storage, comps, zero_id));
    }

    let mut out: Vec<u32> = Vec::with_capacity(words.len() + 64 * tbo_plan.len());
    out.extend_from_slice(&words[0..5]);
    let mut emitted_decs = false;
    let mut emitted_const0 = false;
    let mut loaded_tbo: HashMap<u32, u32> = HashMap::new(); // load_res_id -> var_id

    let mut pc = 5usize;
    while pc < words.len() {
        let w = words[pc];
        let op = w & 0xffff;
        let len = (w >> 16) as usize;
        let inst = &words[pc..pc + len];

        // Drop SampledBuffer(41) / ImageBuffer(42) capabilities, and dead Dim=Buffer OpTypeImage/OpTypePointer
        if op == 17 && len >= 2 && (inst[1] == 41 || inst[1] == 42) {
            pc += len;
            continue;
        }
        if (op == 25 && len >= 2 && buf_img_types.contains_key(&inst[1]))
            || (op == 28 && len >= 2 && dead_arr_types.contains(&inst[1]))
            || (op == 32 && len >= 4 && (buf_img_types.contains_key(&inst[3]) || dead_arr_types.contains(&inst[3])))
        {
            pc += len;
            continue;
        }

        // Emit decorations before types/constants/globals section (op 19..59)
        if !emitted_decs && ((19..=59).contains(&op) || op == 54) {
            emitted_decs = true;
            let mut ks: Vec<u32> = tbo_plan.keys().copied().collect();
            ks.sort_unstable();
            for var_id in ks {
                let &(_, rta_ty, struct_ty, _, _, _, is_storage, comps, _) = &tbo_plan[&var_id];
                out.extend_from_slice(&[(4 << 16) | 71, rta_ty, 6, comps * 4]); // OpDecorate ArrayStride 4/8/16
                out.extend_from_slice(&[(3 << 16) | 71, struct_ty, 3]);         // OpDecorate BufferBlock
                out.extend_from_slice(&[(5 << 16) | 72, struct_ty, 0, 35, 0]);  // OpMemberDecorate 0 Offset 0
                if !is_storage {
                    out.extend_from_slice(&[(4 << 16) | 72, struct_ty, 0, 24]); // OpMemberDecorate 0 NonWritable
                }
            }
        }

        // Emit u32_ty (if needed) and const_0 right before the first OpFunction, where any
        // existing OpTypeInt 32 0 in the module is guaranteed to have already been emitted.
        if !emitted_const0 && op == 54 {
            emitted_const0 = true;
            if need_u32_ty {
                out.extend_from_slice(&[(4 << 16) | 21, u32_ty, 32, 0]);
            }
            out.extend_from_slice(&[(4 << 16) | 43, u32_ty, const_0, 0]); // OpConstant u32 0
        }

        // Emit each TBO's storage buffer types right before that TBO's own OpVariable,
        // where `sampled_ty` (from OpTypeImage) is guaranteed already defined.
        if op == 59 && len >= 4 && tbo_plan.contains_key(&inst[2]) {
            let var_id = inst[2];
            let &(elem_ty, rta_ty, struct_ty, struct_ptr_ty, elem_ptr_ty, sampled_ty, _, comps, zero_id) = &tbo_plan[&var_id];
            if comps > 1 {
                out.extend_from_slice(&[(4 << 16) | 23, elem_ty, sampled_ty, comps]); // OpTypeVector
            }
            if zero_id != 0 {
                out.extend_from_slice(&[(3 << 16) | 46, sampled_ty, zero_id]);        // OpConstantNull sampled_ty
            }
            out.extend_from_slice(&[(3 << 16) | 29, rta_ty, elem_ty]);                // OpTypeRuntimeArray
            out.extend_from_slice(&[(3 << 16) | 30, struct_ty, rta_ty]);              // OpTypeStruct
            out.extend_from_slice(&[(4 << 16) | 32, struct_ptr_ty, 2, struct_ty]);    // OpTypePointer Uniform
            out.extend_from_slice(&[(4 << 16) | 32, elem_ptr_ty, 2, elem_ty]);        // OpTypePointer Uniform
            out.extend_from_slice(&[(4 << 16) | 59, struct_ptr_ty, var_id, 2]);       // Uniform (BufferBlock -> storage)
        } else if op == 61 && len >= 4 && tbo_plan.contains_key(&inst[3]) {
            // OpLoad of TBO variable -> record alias and omit
            loaded_tbo.insert(inst[2], inst[3]);
        } else if (op == 95 || op == 98) && len >= 5 && loaded_tbo.contains_key(&inst[3]) {
            // OpImageFetch(95) / OpImageRead(98) [res_ty, res_id, img_val, coord, ...] -> OpAccessChain + OpLoad
            let res_ty = inst[1];
            let res_id = inst[2];
            let var_id = loaded_tbo[&inst[3]];
            let coord = inst[4];
            let &(elem_ty, _, _, _, elem_ptr_ty, sampled_ty, _, comps, zero_id) = &tbo_plan[&var_id];
            let ptr_id = alloc();
            out.extend_from_slice(&[(6 << 16) | 65, elem_ptr_ty, ptr_id, var_id, const_0, coord]); // OpAccessChain
            if comps == 4 || res_ty == elem_ty {
                out.extend_from_slice(&[(4 << 16) | 61, res_ty, res_id, ptr_id]); // OpLoad
            } else if comps == 1 {
                let raw_v = alloc();
                out.extend_from_slice(&[(4 << 16) | 61, elem_ty, raw_v, ptr_id]); // OpLoad scalar
                out.extend_from_slice(&[(7 << 16) | 80, res_ty, res_id, raw_v, zero_id, zero_id, zero_id]); // OpCompositeConstruct vec4
            } else {
                let raw_v = alloc();
                let c0 = alloc();
                let c1 = alloc();
                out.extend_from_slice(&[(4 << 16) | 61, elem_ty, raw_v, ptr_id]); // OpLoad vec2
                out.extend_from_slice(&[(5 << 16) | 81, sampled_ty, c0, raw_v, 0]);
                out.extend_from_slice(&[(5 << 16) | 81, sampled_ty, c1, raw_v, 1]);
                out.extend_from_slice(&[(7 << 16) | 80, res_ty, res_id, c0, c1, zero_id, zero_id]); // OpCompositeConstruct vec4
            }
        } else if op == 99 && len >= 4 && loaded_tbo.contains_key(&inst[1]) {
            // OpImageWrite(99) [img_val, coord, texel, ...] -> OpAccessChain + OpStore
            let var_id = loaded_tbo[&inst[1]];
            let coord = inst[2];
            let texel = inst[3];
            let &(elem_ty, _, _, _, elem_ptr_ty, sampled_ty, _, comps, _) = &tbo_plan[&var_id];
            let ptr_id = alloc();
            out.extend_from_slice(&[(6 << 16) | 65, elem_ptr_ty, ptr_id, var_id, const_0, coord]); // OpAccessChain
            if comps == 4 || val_types.get(&texel) == Some(&elem_ty) {
                out.extend_from_slice(&[(3 << 16) | 62, ptr_id, texel]); // OpStore
            } else if comps == 1 {
                let x = alloc();
                out.extend_from_slice(&[(5 << 16) | 81, sampled_ty, x, texel, 0]); // OpCompositeExtract 0
                out.extend_from_slice(&[(3 << 16) | 62, ptr_id, x]); // OpStore
            } else {
                let c0 = alloc();
                let c1 = alloc();
                let v2 = alloc();
                out.extend_from_slice(&[(5 << 16) | 81, sampled_ty, c0, texel, 0]);
                out.extend_from_slice(&[(5 << 16) | 81, sampled_ty, c1, texel, 1]);
                out.extend_from_slice(&[(5 << 16) | 80, elem_ty, v2, c0, c1]); // OpCompositeConstruct vec2
                out.extend_from_slice(&[(3 << 16) | 62, ptr_id, v2]); // OpStore
            }
        } else if op == 104 && len >= 4 && loaded_tbo.contains_key(&inst[3]) {
            // OpImageQuerySize [res_ty, res_id, img_val] -> OpArrayLength (u32) + OpBitcast to res_ty if needed
            let res_ty = inst[1];
            let res_id = inst[2];
            let var_id = loaded_tbo[&inst[3]];
            if res_ty == u32_ty {
                out.extend_from_slice(&[(5 << 16) | 68, u32_ty, res_id, var_id, 0]); // OpArrayLength
            } else {
                let raw_len = alloc();
                out.extend_from_slice(&[(5 << 16) | 68, u32_ty, raw_len, var_id, 0]); // OpArrayLength -> u32
                out.extend_from_slice(&[(4 << 16) | 124, res_ty, res_id, raw_len]);   // OpBitcast -> i32
            }
        } else {
            out.extend_from_slice(inst);
        }
        pc += len;
    }

    out[3] = next_id;
    let mut bytes = Vec::with_capacity(out.len() * 4);
    for w in out {
        bytes.extend_from_slice(&w.to_le_bytes());
    }
    Some(bytes)
}

/// Lower SPIR-V `OpImageQueryLod` (opcode 105, unsupported by Naga/WGSL) to a zero `vec2<f32>`
/// via `OpConstantNull` + `OpCopyObject`. Mesa Zink emits `OpImageQueryLod` for seamless cubemap
/// sampling (`texture(samplerCube, dir)`).
fn lower_image_query_lod(spv_bytes: &[u8]) -> Option<Vec<u8>> {
    if spv_bytes.len() < 20 || (spv_bytes.len() & 3) != 0 {
        return None;
    }
    let words: Vec<u32> = spv_bytes
        .chunks_exact(4)
        .map(|c| u32::from_le_bytes([c[0], c[1], c[2], c[3]]))
        .collect();
    if words[0] != 0x07230203 {
        return None;
    }
    let mut query_types: Vec<u32> = Vec::new();
    let mut pc = 5usize;
    while pc < words.len() {
        let wc = (words[pc] >> 16) as usize;
        let op = words[pc] & 0xffff;
        if wc == 0 || pc + wc > words.len() {
            return None;
        }
        if op == 105 && wc >= 5 {
            let res_ty = words[pc + 1];
            if !query_types.contains(&res_ty) {
                query_types.push(res_ty);
            }
        }
        pc += wc;
    }
    if query_types.is_empty() {
        return None;
    }
    let mut next_id = words[3];
    let mut null_ids: HashMap<u32, u32> = HashMap::new();
    for ty in &query_types {
        null_ids.insert(*ty, next_id);
        next_id += 1;
    }
    let mut out: Vec<u32> = Vec::with_capacity(words.len() + query_types.len() * 3);
    out.extend_from_slice(&words[0..5]);
    out[3] = next_id;
    let mut inserted_nulls = false;
    pc = 5;
    while pc < words.len() {
        let wc = (words[pc] >> 16) as usize;
        let op = words[pc] & 0xffff;
        if op == 54 && !inserted_nulls {
            // Insert OpConstantNull declarations right before the first OpFunction.
            for ty in &query_types {
                let nid = null_ids[ty];
                out.push((3u32 << 16) | 46u32); // OpConstantNull
                out.push(*ty);
                out.push(nid);
            }
            inserted_nulls = true;
        }
        if op == 105 && wc >= 5 {
            let res_ty = words[pc + 1];
            let res_id = words[pc + 2];
            let nid = null_ids[&res_ty];
            out.push((4u32 << 16) | 83u32); // OpCopyObject
            out.push(res_ty);
            out.push(res_id);
            out.push(nid);
        } else {
            out.extend_from_slice(&words[pc..pc + wc]);
        }
        pc += wc;
    }
    let mut bytes = Vec::with_capacity(out.len() * 4);
    for w in out {
        bytes.extend_from_slice(&w.to_le_bytes());
    }
    Some(bytes)
}

/// Extract non-zero SPIR-V `OpDecorate %var Component <c>` (decoration 31) on Vertex Shader
/// `Input` variables (storage class 1) keyed by their `Location` (decoration 30). Naga ignores
/// `Component` on VS inputs, causing scalar/subvector attributes at Component > 0 to read `.x`.
fn extract_vs_input_components(spv_bytes: &[u8]) -> HashMap<u32, Vec<u32>> {
    let mut out: HashMap<u32, Vec<u32>> = HashMap::new();
    if spv_bytes.len() < 20 || (spv_bytes.len() & 3) != 0 {
        return out;
    }
    let words: Vec<u32> = spv_bytes
        .chunks_exact(4)
        .map(|c| u32::from_le_bytes([c[0], c[1], c[2], c[3]]))
        .collect();
    if words[0] != 0x07230203 {
        return out;
    }
    let mut is_vertex = false;
    let mut locs: HashMap<u32, u32> = HashMap::new();
    let mut comps: HashMap<u32, u32> = HashMap::new();
    let mut input_vars: Vec<u32> = Vec::new();
    let mut pc = 5usize;
    while pc < words.len() {
        let wc = (words[pc] >> 16) as usize;
        let op = words[pc] & 0xffff;
        if wc == 0 || pc + wc > words.len() {
            break;
        }
        if op == 15 && wc >= 3 && words[pc + 1] == 0 {
            is_vertex = true; // OpEntryPoint Vertex
        } else if op == 71 && wc >= 4 {
            let id = words[pc + 1];
            let dec = words[pc + 2];
            if dec == 30 {
                locs.insert(id, words[pc + 3]);
            } else if dec == 31 && words[pc + 3] <= 3 {
                comps.insert(id, words[pc + 3]);
            }
        } else if op == 59 && wc >= 4 && words[pc + 3] == 1 {
            input_vars.push(words[pc + 2]); // OpVariable ... Input
        }
        pc += wc;
    }
    if !is_vertex {
        return out;
    }
    for id in input_vars {
        if let Some(&loc) = locs.get(&id) {
            let comp = comps.get(&id).copied().unwrap_or(0);
            out.entry(loc).or_default().push(comp);
        }
    }
    out.retain(|_, v| v.len() > 1 || v.iter().any(|&c| c > 0));
    out
}

fn apply_vs_input_components(wgsl: &str, remaps: &HashMap<u32, (u32, u32)>) -> String {
    if remaps.is_empty() {
        return wgsl.to_string();
    }
    let Some(v_idx) = wgsl.find("@vertex") else { return wgsl.to_string(); };
    let Some(fn_rel) = wgsl[v_idx..].find("fn ") else { return wgsl.to_string(); };
    let fn_start = v_idx + fn_rel;
    let Some(op_rel) = wgsl[fn_start..].find('(') else { return wgsl.to_string(); };
    let open_idx = fn_start + op_rel;
    let bytes = wgsl.as_bytes();
    let mut depth = 0i32;
    let mut close_idx = None;
    for i in open_idx..bytes.len() {
        if bytes[i] == b'(' { depth += 1; }
        else if bytes[i] == b')' {
            depth -= 1;
            if depth == 0 { close_idx = Some(i); break; }
        }
    }
    let Some(close_idx) = close_idx else { return wgsl.to_string(); };
    let Some(br_rel) = wgsl[close_idx + 1..].find('{') else { return wgsl.to_string(); };
    let brace_idx = close_idx + 1 + br_rel;
    let params_str = &wgsl[open_idx + 1..close_idx];
    let parts = split_wgsl_args(params_str);
    let mut new_params: Vec<String> = Vec::with_capacity(parts.len());
    let mut injected: Vec<String> = Vec::new();
    let mut emitted_orig_locs: Vec<u32> = Vec::new();
    let mut changed = false;
    for raw in parts {
        let p = raw.trim();
        if let Some(li) = p.find("@location(") {
            let after_l = &p[li + 10..];
            if let Some(rp) = after_l.find(')') {
                if let Ok(emitted_loc) = after_l[..rp].trim().parse::<u32>() {
                    if let Some(&(orig_loc, comp)) = remaps.get(&emitted_loc) {
                        let rest = after_l[rp + 1..].trim();
                        if let Some(ci) = rest.find(':') {
                            let pname = rest[..ci].trim();
                            let ptype = rest[ci + 1..].trim();
                            let nc: u32 = if ptype.starts_with("vec3<") { 3 } else if ptype.starts_with("vec2<") { 2 } else if ptype.starts_with("vec4<") { 4 } else { 1 };
                            let scalar = if ptype.contains("u32") { "u32" } else if ptype.contains("i32") { "i32" } else { "f32" };
                            if comp + nc <= 4 {
                                let swz = &"xyzw"[comp as usize..(comp + nc) as usize];
                                let merged_name = format!("_vmia_vc_loc{}", orig_loc);
                                if !emitted_orig_locs.contains(&orig_loc) {
                                    emitted_orig_locs.push(orig_loc);
                                    new_params.push(format!("@location({}) {}: vec4<{}>", orig_loc, merged_name, scalar));
                                }
                                injected.push(format!("    let {}: {} = {}.{};", pname, ptype, merged_name, swz));
                                changed = true;
                                continue;
                            }
                        }
                    }
                }
            }
        }
        new_params.push(p.to_string());
    }
    if !changed {
        return wgsl.to_string();
    }
    format!(
        "{}({}){}\n{}\n{}",
        &wgsl[..open_idx],
        new_params.join(", "),
        &wgsl[close_idx + 1..=brace_idx],
        injected.join("\n"),
        &wgsl[brace_idx + 1..]
    )
}

/// Lower SPIR-V `OpImageGather` (opcode 96, unsupported by Naga's SPV frontend) to
/// `OpImageSampleImplicitLod` (opcode 87) so Naga parses it cleanly, returning the gathered
/// component index (0..3) so the post-write WGSL pass upgrades `textureSample` -> `textureGather`.
fn lower_image_gather(spv_bytes: &[u8]) -> Option<(Vec<u8>, Vec<u32>)> {
    if spv_bytes.len() < 20 || (spv_bytes.len() & 3) != 0 {
        return None;
    }
    let words: Vec<u32> = spv_bytes
        .chunks_exact(4)
        .map(|c| u32::from_le_bytes([c[0], c[1], c[2], c[3]]))
        .collect();
    if words[0] != 0x07230203 {
        return None;
    }
    let mut int_consts: HashMap<u32, u32> = HashMap::new();
    let mut f32_ty: u32 = 0;
    let mut gather_comps: Vec<u32> = Vec::new();
    let mut found_dref_gather = false;
    let mut pc = 5usize;
    while pc < words.len() {
        let wc = (words[pc] >> 16) as usize;
        let op = words[pc] & 0xffff;
        if wc == 0 || pc + wc > words.len() {
            return None;
        }
        if op == 22 && wc >= 3 && words[pc + 2] == 32 && f32_ty == 0 {
            f32_ty = words[pc + 1];
        } else if op == 43 && wc >= 4 {
            // OpConstant %ty %id val
            int_consts.insert(words[pc + 2], words[pc + 3]);
        } else if op == 96 && wc >= 6 {
            gather_comps.push(*int_consts.get(&words[pc + 5]).unwrap_or(&0) & 3);
        } else if op == 97 && wc >= 6 {
            found_dref_gather = true;
        }
        pc += wc;
    }
    if gather_comps.is_empty() && !found_dref_gather {
        return None;
    }
    let mut next_id = words[3];
    let mut out: Vec<u32> = Vec::with_capacity(words.len() + 32);
    out.extend_from_slice(&words[0..5]);
    pc = 5;
    while pc < words.len() {
        let wc = (words[pc] >> 16) as usize;
        let op = words[pc] & 0xffff;
        if op == 96 && wc >= 6 {
            // OpImageGather: [res_ty, res_id, sampled_img, coord, comp, ...operands]
            // -> OpImageSampleImplicitLod (87): [res_ty, res_id, sampled_img, coord, ...operands]
            let new_wc = (wc - 1) as u32;
            out.push((new_wc << 16) | 87u32);
            out.push(words[pc + 1]);
            out.push(words[pc + 2]);
            out.push(words[pc + 3]);
            out.push(words[pc + 4]);
            if wc > 6 {
                out.extend_from_slice(&words[pc + 6..pc + wc]);
            }
        } else if op == 97 && wc >= 6 && f32_ty != 0 {
            // OpImageDrefGather: [res_ty(vec4), res_id, sampled_img, coord, dref, ...operands]
            // -> OpImageSampleDrefImplicitLod (89): [f32_ty, tmp, sampled_img, coord, dref, ...operands]
            //  + OpCompositeConstruct (80): [res_ty, res_id, tmp, tmp, tmp, tmp]
            let tmp_id = next_id;
            next_id += 1;
            out.push(((wc as u32) << 16) | 89u32);
            out.push(f32_ty);
            out.push(tmp_id);
            out.extend_from_slice(&words[pc + 3..pc + wc]);
            out.extend_from_slice(&[(7 << 16) | 80u32, words[pc + 1], words[pc + 2], tmp_id, tmp_id, tmp_id, tmp_id]);
        } else {
            out.extend_from_slice(&words[pc..pc + wc]);
        }
        pc += wc;
    }
    out[3] = next_id;
    let mut bytes = Vec::with_capacity(out.len() * 4);
    for w in out {
        bytes.extend_from_slice(&w.to_le_bytes());
    }
    Some((bytes, gather_comps))
}

/// Lower SPIR-V `OpImageFetch` (opcode 95) with `ConstOffset` (0x08) or `Offset` (0x10)
/// image operands (which Naga's SPV-in `parse_image_load` silently ignores) by adding the
/// offset to the integer coordinate via `OpIAdd` (opcode 128) and stripping the operand.
fn lower_image_fetch_offset(spv_bytes: &[u8]) -> Option<Vec<u8>> {
    if spv_bytes.len() < 20 || (spv_bytes.len() & 3) != 0 {
        return None;
    }
    let words: Vec<u32> = spv_bytes
        .chunks_exact(4)
        .map(|c| u32::from_le_bytes([c[0], c[1], c[2], c[3]]))
        .collect();
    if words[0] != 0x07230203 {
        return None;
    }
    // Track result_id -> type_id for coordinate expressions.
    let mut id_ty: HashMap<u32, u32> = HashMap::new();
    let mut has_fetch_offset = false;
    let mut pc = 5usize;
    while pc < words.len() {
        let op = words[pc] & 0xffff;
        let len = (words[pc] >> 16) as usize;
        if len == 0 || pc + len > words.len() { return None; }
        if op == 95 && len >= 7 && (words[pc + 5] & 0x18) != 0 {
            has_fetch_offset = true;
        }
        // Record result_id -> type_id for instructions with [res_ty, res_id, ...]
        if len >= 3 && matches!(op, 43 | 44 | 46 | 61 | 80 | 81 | 82 | 124 | 128 | 130 | 245) {
            id_ty.insert(words[pc + 2], words[pc + 1]);
        }
        pc += len;
    }
    if !has_fetch_offset {
        return None;
    }
    let mut next_id = words[3];
    let mut out: Vec<u32> = Vec::with_capacity(words.len() + 16);
    out.extend_from_slice(&words[..5]);
    pc = 5;
    while pc < words.len() {
        let op = words[pc] & 0xffff;
        let len = (words[pc] >> 16) as usize;
        let inst = &words[pc..pc + len];
        if op == 95 && len >= 7 && (inst[5] & 0x18) != 0 {
            let mask = inst[5];
            let coord = inst[4];
            // Parse image operands in bit order: Bias(1), Lod(2), Grad(4, 2 words), ConstOffset(8), Offset(16), ...
            let mut op_idx = 6usize;
            let mut off_id = 0u32;
            let mut new_ops: Vec<u32> = Vec::new();
            let mut new_mask = 0u32;
            let mut bit = 1u32;
            while bit <= mask && op_idx < len {
                if (mask & bit) != 0 {
                    let nwords = if bit == 0x04 { 2 } else { 1 };
                    if op_idx + nwords > len { break; }
                    if bit == 0x08 || bit == 0x10 {
                        off_id = inst[op_idx];
                    } else {
                        new_mask |= bit;
                        for k in 0..nwords { new_ops.push(inst[op_idx + k]); }
                    }
                    op_idx += nwords;
                }
                bit <<= 1;
            }
            if off_id != 0 {
                if let Some(&cty) = id_ty.get(&coord).or_else(|| id_ty.get(&off_id)) {
                    let sum_id = next_id;
                    next_id += 1;
                    // OpIAdd [res_ty, res_id, coord, off_id]
                    out.extend_from_slice(&[(5 << 16) | 128, cty, sum_id, coord, off_id]);
                    let mut new_inst = vec![0u32, inst[1], inst[2], inst[3], sum_id];
                    if new_mask != 0 {
                        new_inst.push(new_mask);
                        new_inst.extend_from_slice(&new_ops);
                    }
                    new_inst[0] = ((new_inst.len() as u32) << 16) | 95;
                    out.extend_from_slice(&new_inst);
                    pc += len;
                    continue;
                }
            }
        }
        out.extend_from_slice(inst);
        pc += len;
    }
    out[3] = next_id;
    let mut bytes = Vec::with_capacity(out.len() * 4);
    for w in out {
        bytes.extend_from_slice(&w.to_le_bytes());
    }
    Some(bytes)
}

/// Work around Naga 24 SPV-in panic in `extract_image_coordinates` where an arrayed 2D storage
/// image (`image2DArray`) indexed with `ivec3` / `uvec3` expects `vec2<i32>` / `vec2<u32>` to
/// already exist in `module.types` (otherwise `.expect(...)` aborts WASM with `unreachable`).
fn ensure_array_image_coord_types(spv_bytes: &[u8]) -> Option<Vec<u8>> {
    if spv_bytes.len() < 20 || (spv_bytes.len() & 3) != 0 {
        return None;
    }
    let words: Vec<u32> = spv_bytes
        .chunks_exact(4)
        .map(|c| u32::from_le_bytes([c[0], c[1], c[2], c[3]]))
        .collect();
    if words[0] != 0x07230203 {
        return None;
    }
    let mut has_2d_array = false;
    let mut i32_id = 0u32;
    let mut u32_id = 0u32;
    let mut has_ivec2 = false;
    let mut has_uvec2 = false;
    let mut last_type_end = 5usize;
    let mut pc = 5usize;
    while pc < words.len() {
        let op = words[pc] & 0xffff;
        let len = (words[pc] >> 16) as usize;
        if len == 0 || pc + len > words.len() { return None; }
        match op {
            21 if len >= 4 && words[pc + 2] == 32 => {
                if words[pc + 3] == 1 { i32_id = words[pc + 1]; }
                else if words[pc + 3] == 0 { u32_id = words[pc + 1]; }
                last_type_end = pc + len;
            }
            23 if len >= 4 && words[pc + 3] == 2 => {
                if words[pc + 2] == i32_id && i32_id != 0 { has_ivec2 = true; }
                if words[pc + 2] == u32_id && u32_id != 0 { has_uvec2 = true; }
                last_type_end = pc + len;
            }
            25 if len >= 8 => {
                // OpTypeImage [res, sampled_ty, dim, depth, arrayed, ms, sampled, fmt]
                if words[pc + 3] == 1 && words[pc + 5] == 1 { has_2d_array = true; }
                last_type_end = pc + len;
            }
            19..=39 => { last_type_end = pc + len; }
            _ => {}
        }
        pc += len;
    }
    if !has_2d_array {
        return None;
    }
    let need_i = i32_id != 0 && !has_ivec2;
    let need_u = u32_id != 0 && !has_uvec2;
    if !need_i && !need_u {
        return None;
    }
    let mut next_id = words[3];
    let mut out: Vec<u32> = Vec::with_capacity(words.len() + 8);
    out.extend_from_slice(&words[..last_type_end]);
    if need_i {
        let id = next_id; next_id += 1;
        out.extend_from_slice(&[(4 << 16) | 23, id, i32_id, 2]); // OpTypeVector %i32 2
    }
    if need_u {
        let id = next_id; next_id += 1;
        out.extend_from_slice(&[(4 << 16) | 23, id, u32_id, 2]); // OpTypeVector %u32 2
    }
    out.extend_from_slice(&words[last_type_end..]);
    out[3] = next_id;
    let mut bytes = Vec::with_capacity(out.len() * 4);
    for w in out {
        bytes.extend_from_slice(&w.to_le_bytes());
    }
    Some(bytes)
}

/// Collect per-op signedness queues for `OpAtomicSMin`(236)/`OpAtomicUMin`(237) and
/// `OpAtomicSMax`(238)/`OpAtomicUMax`(239) in the SPIR-V stream so Naga IR lowering can
/// distinguish signed vs unsigned `AtomicFunction::Min`/`Max` on `atomic<u32>` SSBOs.
fn collect_atomic_minmax_signedness(spv_bytes: &[u8]) -> (Vec<bool>, Vec<bool>) {
    let mut min_signed = Vec::new();
    let mut max_signed = Vec::new();
    if spv_bytes.len() < 20 || (spv_bytes.len() & 3) != 0 {
        return (min_signed, max_signed);
    }
    let words: Vec<u32> = spv_bytes
        .chunks_exact(4)
        .map(|c| u32::from_le_bytes([c[0], c[1], c[2], c[3]]))
        .collect();
    if words[0] != 0x0723_0203 {
        return (min_signed, max_signed);
    }
    let mut pc = 5usize;
    while pc < words.len() {
        let wc = (words[pc] >> 16) as usize;
        let op = words[pc] & 0xffff;
        if wc == 0 || pc + wc > words.len() {
            break;
        }
        match op {
            236 => min_signed.push(true),  // OpAtomicSMin
            237 => min_signed.push(false), // OpAtomicUMin
            238 => max_signed.push(true),  // OpAtomicSMax
            239 => max_signed.push(false), // OpAtomicUMax
            _ => {}
        }
        pc += wc;
    }
    (min_signed, max_signed)
}

/// Lower SPIR-V Cube storage images (`OpTypeImage` with `Dim=Cube(3), Sampled=2`) to
/// `2DArray` (`Dim=2D(1), Arrayed=1`) before Naga parsing, because WebGPU WGSL has no
/// `texture_storage_cube`. Returns the patched SPIR-V plus the `(set, binding)` pairs
/// of converted image variables so `imageSize(imageCube)` keeps returning `vec2` instead
/// of being expanded to `vec3` by the 2D-array size pass.
fn lower_cube_storage_to_2d_array(spv_bytes: &[u8]) -> (Option<Vec<u8>>, Vec<(u32, u32, bool)>) {
    let mut converted_bindings = Vec::new();
    if spv_bytes.len() < 20 || (spv_bytes.len() & 3) != 0 {
        return (None, converted_bindings);
    }
    let mut words: Vec<u32> = spv_bytes
        .chunks_exact(4)
        .map(|c| u32::from_le_bytes([c[0], c[1], c[2], c[3]]))
        .collect();
    if words[0] != 0x0723_0203 {
        return (None, converted_bindings);
    }
    let mut cube_img_tys: HashMap<u32, bool> = HashMap::new(); // img_ty -> was_arrayed
    let mut ptr_to_img: HashMap<u32, u32> = HashMap::new();
    let mut var_to_ty: HashMap<u32, u32> = HashMap::new();
    let mut var_set: HashMap<u32, u32> = HashMap::new();
    let mut var_bind: HashMap<u32, u32> = HashMap::new();
    let mut pc = 5usize;
    while pc < words.len() {
        let wc = (words[pc] >> 16) as usize;
        let op = words[pc] & 0xffff;
        if wc == 0 || pc + wc > words.len() {
            return (None, converted_bindings);
        }
        // OpTypeImage(25): [hdr, id, sampled_ty, dim, depth, arrayed, ms, sampled, fmt]
        if op == 25 && wc >= 9 && words[pc + 3] == 3 && words[pc + 7] == 2 {
            let was_arrayed = words[pc + 5] != 0;
            words[pc + 3] = 1; // Dim = 2D
            words[pc + 5] = 1; // Arrayed = 1
            cube_img_tys.insert(words[pc + 1], was_arrayed);
        } else if op == 32 && wc >= 4 {
            // OpTypePointer: [hdr, id, storage_class, pointee]
            ptr_to_img.insert(words[pc + 1], words[pc + 3]);
        } else if op == 59 && wc >= 4 {
            // OpVariable: [hdr, ty_id, id, storage_class]
            var_to_ty.insert(words[pc + 2], words[pc + 1]);
        } else if op == 71 && wc >= 4 {
            // OpDecorate: [hdr, target, dec, val]
            if words[pc + 2] == 34 {
                var_set.insert(words[pc + 1], words[pc + 3]);
            } else if words[pc + 2] == 33 {
                var_bind.insert(words[pc + 1], words[pc + 3]);
            }
        }
        pc += wc;
    }
    if cube_img_tys.is_empty() {
        return (None, converted_bindings);
    }
    for (vid, pty) in var_to_ty {
        if let Some(&img_ty) = ptr_to_img.get(&pty) {
            if let Some(&was_arrayed) = cube_img_tys.get(&img_ty) {
                let s = var_set.get(&vid).copied().unwrap_or(0);
                let b = var_bind.get(&vid).copied().unwrap_or(0);
                converted_bindings.push((s, b, was_arrayed));
            }
        }
    }
    let mut bytes = Vec::with_capacity(words.len() * 4);
    for w in words {
        bytes.extend_from_slice(&w.to_le_bytes());
    }
    (Some(bytes), converted_bindings)
}

/// Strip SPIR-V instructions unsupported by Naga 24:
/// - `OpExtension "SPV_EXT_shader_viewport_index_layer"` and `OpCapability ShaderViewportIndexLayerEXT (5254)`
/// - Standalone `OpMemoryBarrier` (225) (in GLSL `memoryBarrierShared(); barrier();`, `OpControlBarrier`
///   already emits WGSL `workgroupBarrier()`).
fn sanitize_spv_extensions_and_barriers(spv_bytes: &[u8]) -> Option<Vec<u8>> {
    if spv_bytes.len() < 20 || (spv_bytes.len() & 3) != 0 {
        return None;
    }
    let words: Vec<u32> = spv_bytes
        .chunks_exact(4)
        .map(|c| u32::from_le_bytes([c[0], c[1], c[2], c[3]]))
        .collect();
    if words[0] != 0x0723_0203 {
        return None;
    }
    let mut has_isnan_inf = false;
    let mut existing_u32_ty: Option<u32> = None;
    let mut existing_bool_ty: Option<u32> = None;
    let mut f32_tys: Vec<u32> = Vec::new();
    let mut i32_tys: Vec<u32> = Vec::new();
    let mut u32_tys: Vec<u32> = Vec::new();
    let mut const_vals: HashMap<u32, u32> = HashMap::new();
    let mut vec_lens: HashMap<u32, usize> = HashMap::new();
    let mut need_uvec_mask = [false; 5];
    let mut pos_inf_ids: Vec<u32> = Vec::new();
    let mut sample_pos_vars: Vec<u32> = Vec::new();
    let mut helper_inv_vars: Vec<u32> = Vec::new();
    let mut pc0 = 5usize;
    while pc0 < words.len() {
        let wc = (words[pc0] >> 16) as usize;
        let op = words[pc0] & 0xffff;
        if wc == 0 || pc0 + wc > words.len() {
            return None;
        }
        if op == 156 || op == 157 {
            has_isnan_inf = true;
            if wc >= 4 {
                if let Some(&n) = vec_lens.get(&words[pc0 + 1]) {
                    if (2..=4).contains(&n) {
                        need_uvec_mask[n] = true;
                    }
                }
            }
        } else if op == 20 && wc >= 2 {
            existing_bool_ty = Some(words[pc0 + 1]);
        } else if op == 21 && wc >= 4 && words[pc0 + 2] == 32 && words[pc0 + 3] == 0 {
            existing_u32_ty = Some(words[pc0 + 1]);
            u32_tys.push(words[pc0 + 1]);
        } else if op == 21 && wc >= 4 && words[pc0 + 2] == 32 && words[pc0 + 3] == 1 {
            i32_tys.push(words[pc0 + 1]);
        } else if op == 22 && wc >= 3 && words[pc0 + 2] == 32 {
            f32_tys.push(words[pc0 + 1]);
        } else if op == 23 && wc >= 4 {
            vec_lens.insert(words[pc0 + 1], words[pc0 + 3] as usize);
        } else if op == 41 || op == 48 {
            if wc >= 3 { const_vals.insert(words[pc0 + 2], 1); }
        } else if op == 42 || op == 49 {
            if wc >= 3 { const_vals.insert(words[pc0 + 2], 0); }
        } else if op == 43 || op == 50 {
            if wc >= 4 {
                const_vals.insert(words[pc0 + 2], words[pc0 + 3]);
                if op == 43 && f32_tys.contains(&words[pc0 + 1]) && words[pc0 + 3] == 0x7F80_0000 {
                    pos_inf_ids.push(words[pc0 + 2]);
                    has_isnan_inf = true;
                }
            }
        } else if op == 71 && wc >= 4 && words[pc0 + 2] == 11 && words[pc0 + 3] == 19 {
            // OpDecorate %var BuiltIn SamplePosition(19)
            sample_pos_vars.push(words[pc0 + 1]);
        } else if op == 71 && wc >= 4 && words[pc0 + 2] == 11 && words[pc0 + 3] == 23 {
            // OpDecorate %var BuiltIn HelperInvocation(23)
            helper_inv_vars.push(words[pc0 + 1]);
        }
        pc0 += wc;
    }

    let mut next_id = words[3];
    let mut u32_ty = existing_u32_ty.unwrap_or(0);
    let mut need_u32_ty = false;
    let mut bool_ty_hi = existing_bool_ty.unwrap_or(0);
    let mut need_bool_ty_hi = false;
    let mut c_exp_mask = 0u32;
    let mut c_frac_mask = 0u32;
    let mut c_abs_mask = 0u32;
    let mut c_zero = 0u32;
    let mut uvec_tys = [0u32; 5];
    let mut v_exp_mask = [0u32; 5];
    let mut v_frac_mask = [0u32; 5];
    let mut v_abs_mask = [0u32; 5];
    let mut v_zero = [0u32; 5];
    let mut c_half_f32 = 0u32;
    let mut c_false_hi = 0u32;
    if has_isnan_inf {
        if u32_ty == 0 {
            u32_ty = next_id;
            next_id += 1;
            need_u32_ty = true;
        }
        c_exp_mask = next_id; next_id += 1;
        c_frac_mask = next_id; next_id += 1;
        c_abs_mask = next_id; next_id += 1;
        c_zero = next_id; next_id += 1;
        for n in 2..=4 {
            if need_uvec_mask[n] {
                uvec_tys[n] = next_id; next_id += 1;
                v_exp_mask[n] = next_id; next_id += 1;
                v_frac_mask[n] = next_id; next_id += 1;
                v_abs_mask[n] = next_id; next_id += 1;
                v_zero[n] = next_id; next_id += 1;
            }
        }
    }
    if !sample_pos_vars.is_empty() && !f32_tys.is_empty() {
        c_half_f32 = next_id; next_id += 1;
    }
    if !helper_inv_vars.is_empty() {
        if bool_ty_hi == 0 {
            bool_ty_hi = next_id;
            next_id += 1;
            need_bool_ty_hi = true;
        }
        c_false_hi = next_id; next_id += 1;
    }

    let mut out: Vec<u32> = Vec::with_capacity(words.len() + 64);
    out.extend_from_slice(&words[..5]);
    let mut changed = false;
    let mut emitted_isnan_consts = false;
    let mut emitted_spos_const = false;
    let mut emitted_hi_const = false;
    let mut spos_acs: Vec<u32> = Vec::new();
    let mut glsl_ext_id: u32 = 0;
    let mut pc = 5usize;
    while pc < words.len() {
        let wc = (words[pc] >> 16) as usize;
        let op = words[pc] & 0xffff;
        if wc == 0 || pc + wc > words.len() {
            return None;
        }
        if c_half_f32 != 0 && !emitted_spos_const && op == 54 {
            out.extend_from_slice(&[(4 << 16) | 43, f32_tys[0], c_half_f32, 0x3F00_0000]); // 0.5f
            emitted_spos_const = true;
            changed = true;
        }
        if c_false_hi != 0 && !emitted_hi_const && op == 54 {
            if need_bool_ty_hi {
                out.extend_from_slice(&[(2 << 16) | 20, bool_ty_hi]);
            }
            out.extend_from_slice(&[(3 << 16) | 42, bool_ty_hi, c_false_hi]); // OpConstantFalse
            emitted_hi_const = true;
            changed = true;
        }
        if !sample_pos_vars.is_empty() || !helper_inv_vars.is_empty() {
            if op == 15 && wc >= 4 {
                // OpEntryPoint: strip lowered BuiltIn vars from interface list
                let mut name_end = pc + 3;
                while name_end < pc + wc {
                    let w = words[name_end];
                    name_end += 1;
                    if (w & 0xff) == 0 || ((w >> 8) & 0xff) == 0 || ((w >> 16) & 0xff) == 0 || ((w >> 24) & 0xff) == 0 {
                        break;
                    }
                }
                let mut new_ep: Vec<u32> = words[pc..name_end].to_vec();
                for &iface in &words[name_end..pc + wc] {
                    if !sample_pos_vars.contains(&iface) && !helper_inv_vars.contains(&iface) {
                        new_ep.push(iface);
                    } else {
                        changed = true;
                    }
                }
                new_ep[0] = ((new_ep.len() as u32) << 16) | 15u32;
                out.extend_from_slice(&new_ep);
                pc += wc;
                continue;
            } else if op == 71 && wc >= 3 && (sample_pos_vars.contains(&words[pc + 1]) || helper_inv_vars.contains(&words[pc + 1])) {
                changed = true; pc += wc; continue;
            } else if op == 59 && wc >= 4 && (sample_pos_vars.contains(&words[pc + 2]) || helper_inv_vars.contains(&words[pc + 2])) {
                changed = true; pc += wc; continue;
            } else if op == 65 && wc >= 5 && sample_pos_vars.contains(&words[pc + 3]) {
                spos_acs.push(words[pc + 2]);
                changed = true; pc += wc; continue;
            } else if op == 61 && wc >= 4 && sample_pos_vars.contains(&words[pc + 3]) && c_half_f32 != 0 {
                // OpLoad %vec2 %res %spos -> OpCompositeConstruct %vec2 %res 0.5 0.5
                out.extend_from_slice(&[(5 << 16) | 80u32, words[pc + 1], words[pc + 2], c_half_f32, c_half_f32]);
                changed = true; pc += wc; continue;
            } else if op == 61 && wc >= 4 && spos_acs.contains(&words[pc + 3]) && c_half_f32 != 0 {
                // OpLoad %f32 %res %ac -> OpCopyObject %f32 %res 0.5
                out.extend_from_slice(&[(4 << 16) | 83u32, words[pc + 1], words[pc + 2], c_half_f32]);
                changed = true; pc += wc; continue;
            } else if op == 61 && wc >= 4 && helper_inv_vars.contains(&words[pc + 3]) && c_false_hi != 0 {
                // OpLoad %bool %res %helper_inv -> OpCopyObject %bool %res %c_false
                out.extend_from_slice(&[(4 << 16) | 83u32, words[pc + 1], words[pc + 2], c_false_hi]);
                changed = true; pc += wc; continue;
            }
        }
        if has_isnan_inf && !emitted_isnan_consts && op == 54 {
            // Emit u32 type + IEEE-754 masks right before the first OpFunction(54)
            if need_u32_ty {
                out.extend_from_slice(&[(4 << 16) | 21, u32_ty, 32, 0]);
            }
            out.extend_from_slice(&[(4 << 16) | 43, u32_ty, c_exp_mask, 0x7F80_0000]);
            out.extend_from_slice(&[(4 << 16) | 43, u32_ty, c_frac_mask, 0x007F_FFFF]);
            out.extend_from_slice(&[(4 << 16) | 43, u32_ty, c_abs_mask, 0x7FFF_FFFF]);
            out.extend_from_slice(&[(4 << 16) | 43, u32_ty, c_zero, 0]);
            for n in 2..=4 {
                if need_uvec_mask[n] {
                    out.extend_from_slice(&[(4 << 16) | 23, uvec_tys[n], u32_ty, n as u32]); // OpTypeVector
                    for &(cid, sc) in &[(v_exp_mask[n], c_exp_mask), (v_frac_mask[n], c_frac_mask), (v_abs_mask[n], c_abs_mask), (v_zero[n], c_zero)] {
                        out.push((((3 + n) as u32) << 16) | 44u32); // OpConstantComposite
                        out.push(uvec_tys[n]);
                        out.push(cid);
                        for _ in 0..n { out.push(sc); }
                    }
                }
            }
            emitted_isnan_consts = true;
        }
        let mut drop_inst = false;
        if op == 11 && wc >= 3 {
            // OpExtInstImport: [hdr, id, "GLSL.std.450\0"...]
            let mut sbytes = Vec::with_capacity((wc - 2) * 4);
            for &w in &words[pc + 2..pc + wc] {
                sbytes.extend_from_slice(&w.to_le_bytes());
            }
            if let Some(nul) = sbytes.iter().position(|&b| b == 0) {
                sbytes.truncate(nul);
            }
            if sbytes.as_slice() == b"GLSL.std.450" {
                glsl_ext_id = words[pc + 1];
            }
        } else if op == 10 && wc >= 2 {
            // OpExtension: null-terminated UTF-8 string in words[pc+1..pc+wc]
            let mut sbytes = Vec::with_capacity((wc - 1) * 4);
            for &w in &words[pc + 1..pc + wc] {
                sbytes.extend_from_slice(&w.to_le_bytes());
            }
            if let Some(nul) = sbytes.iter().position(|&b| b == 0) {
                sbytes.truncate(nul);
            }
            if sbytes.as_slice() == b"SPV_EXT_shader_viewport_index_layer" {
                drop_inst = true;
            }
        } else if op == 17 && wc >= 2 && matches!(words[pc + 1], 5254 | 53 | 55 | 56) {
            // OpCapability ShaderViewportIndexLayerEXT(5254), TransformFeedback(53),
            // StorageImageReadWithoutFormat(55), StorageImageWriteWithoutFormat(56)
            drop_inst = true;
        } else if op == 16 && wc >= 3 && words[pc + 2] == 11 {
            // OpExecutionMode %ep Xfb(11)
            drop_inst = true;
        } else if op == 71 && wc >= 3 && matches!(words[pc + 2], 1 | 36 | 37) {
            // OpDecorate %var SpecId(1) / XfbBuffer(36) / XfbStride(37)
            drop_inst = true;
        } else if op == 52 && wc >= 5 {
            // OpSpecConstantOp(52): [hdr, res_ty, res_id, sub_op, arg0, arg1?]
            // Evaluate constant specialization expression so Naga 24 can parse it as OpConstant*.
            let res_ty = words[pc + 1];
            let res_id = words[pc + 2];
            let sub_op = words[pc + 3];
            let a = const_vals.get(&words[pc + 4]).copied().unwrap_or(0);
            let b = if wc >= 6 { const_vals.get(&words[pc + 5]).copied().unwrap_or(0) } else { 0 };
            let (is_bool, val) = match sub_op {
                168 => (true, if a == 0 { 1u32 } else { 0u32 }), // OpLogicalNot
                170 => (true, if a == b { 1 } else { 0 }),       // OpIEqual
                171 => (true, if a != b { 1 } else { 0 }),       // OpINotEqual
                172 => (true, if a > b { 1 } else { 0 }),        // OpUGreaterThan
                173 => (true, if (a as i32) > (b as i32) { 1 } else { 0 }), // OpSGreaterThan
                174 => (true, if a >= b { 1 } else { 0 }),       // OpUGreaterThanEqual
                175 => (true, if (a as i32) >= (b as i32) { 1 } else { 0 }), // OpSGreaterThanEqual
                176 => (true, if a < b { 1 } else { 0 }),        // OpULessThan
                177 => (true, if (a as i32) < (b as i32) { 1 } else { 0 }), // OpSLessThan
                178 => (true, if a <= b { 1 } else { 0 }),       // OpULessThanEqual
                179 => (true, if (a as i32) <= (b as i32) { 1 } else { 0 }), // OpSLessThanEqual
                128 => (false, a.wrapping_add(b)),               // OpIAdd
                130 => (false, a.wrapping_sub(b)),               // OpISub
                132 => (false, a.wrapping_mul(b)),               // OpIMul
                134 => (false, if b != 0 { a / b } else { 0 }),  // OpUDiv
                135 => (false, if b != 0 { ((a as i32).wrapping_div(b as i32)) as u32 } else { 0 }), // OpSDiv
                194 => (false, a.wrapping_shr(b)),               // OpShiftRightLogical
                196 => (false, a.wrapping_shl(b)),               // OpShiftLeftLogical
                197 => (false, a | b),                           // OpBitwiseOr
                198 => (false, a ^ b),                           // OpBitwiseXor
                199 => (false, a & b),                           // OpBitwiseAnd
                _ => (false, a),
            };
            const_vals.insert(res_id, val);
            if is_bool {
                let bop = if val != 0 { 41u32 } else { 42u32 };
                out.extend_from_slice(&[(3 << 16) | bop, res_ty, res_id]);
            } else {
                out.extend_from_slice(&[(4 << 16) | 43u32, res_ty, res_id, val]);
            }
            changed = true;
            pc += wc;
            continue;
        } else if matches!(op, 48 | 49 | 50 | 51) && wc >= 3 {
            // Lower SPIR-V Specialization Constants to regular OpConstant* because Naga 24's
            // WGSL writer rejects pipeline overrides (`Pipeline constants are not yet supported`).
            // 48 OpSpecConstantTrue -> 41 OpConstantTrue
            // 49 OpSpecConstantFalse -> 42 OpConstantFalse
            // 50 OpSpecConstant -> 43 OpConstant
            // 51 OpSpecConstantComposite -> 44 OpConstantComposite
            let new_op = match op {
                48 => 41u32,
                49 => 42u32,
                50 => 43u32,
                _ => 44u32,
            };
            let mut patched: Vec<u32> = words[pc..pc + wc].to_vec();
            patched[0] = ((wc as u32) << 16) | new_op;
            out.extend_from_slice(&patched);
            changed = true;
            pc += wc;
            continue;
        } else if op == 72 && wc >= 4 && matches!(words[pc + 3], 36 | 37) {
            // OpMemberDecorate %struct member XfbBuffer(36) / XfbStride(37)
            drop_inst = true;
        } else if op == 25 && wc >= 9 && words[pc + 7] == 2 && words[pc + 8] == 0 {
            // OpTypeImage with Sampled=2 (storage image) and ImageFormat=Unknown(0) (e.g. GLSL 4.30
            // `writeonly uniform image2D tex;`). Naga parses Unknown format as ImageClass::Sampled
            // and rejects OpImageWrite with InvalidImageStore; assign concrete format by sampled type.
            let mut patched: Vec<u32> = words[pc..pc + wc].to_vec();
            patched[8] = if i32_tys.contains(&words[pc + 2]) {
                21u32 // Rgba32i
            } else if u32_tys.contains(&words[pc + 2]) {
                14u32 // Rgba32ui
            } else {
                4u32 // Rgba8
            };
            out.extend_from_slice(&patched);
            changed = true;
            pc += wc;
            continue;
        } else if op == 225 {
            // OpMemoryBarrier
            drop_inst = true;
        } else if op == 12 && wc >= 6 && glsl_ext_id != 0 && words[pc + 3] == glsl_ext_id
            && matches!(words[pc + 4], 76 | 77 | 78)
        {
            // GLSL.std.450 InterpolateAtCentroid(76)/Sample(77)/Offset(78) -> OpLoad(61) of interpolant
            out.extend_from_slice(&[(4 << 16) | 61, words[pc + 1], words[pc + 2], words[pc + 5]]);
            changed = true;
            pc += wc;
            continue;
        } else if op == 157 && wc >= 4 {
            // OpIsInf(157): [hdr, bool_ty, res, x] -> (bitcast<u32/uvecN>(x) & 0x7FFFFFFF) == 0x7F800000
            let bool_ty = words[pc + 1];
            let res_id = words[pc + 2];
            let x_id = words[pc + 3];
            let vn = vec_lens.get(&bool_ty).copied().unwrap_or(1);
            let (uty, em, am) = if (2..=4).contains(&vn) && uvec_tys[vn] != 0 {
                (uvec_tys[vn], v_exp_mask[vn], v_abs_mask[vn])
            } else {
                (u32_ty, c_exp_mask, c_abs_mask)
            };
            let bits_id = next_id; next_id += 1;
            let abs_id = next_id; next_id += 1;
            out.extend_from_slice(&[(4 << 16) | 124, uty, bits_id, x_id]); // OpBitcast
            out.extend_from_slice(&[(5 << 16) | 199, uty, abs_id, bits_id, am]); // OpBitwiseAnd
            out.extend_from_slice(&[(5 << 16) | 170, bool_ty, res_id, abs_id, em]); // OpIEqual
            changed = true;
            pc += wc;
            continue;
        } else if matches!(op, 180 | 182 | 183 | 184) && wc >= 5 && !pos_inf_ids.is_empty()
            && (pos_inf_ids.contains(&words[pc + 4]) || (op != 184 && pos_inf_ids.contains(&words[pc + 3])))
        {
            // Compare f32 against +INFINITY constant (which WGSL cannot represent as a literal):
            // x == +INF -> bitcast<u32>(x) == 0x7F800000
            // x != +INF -> bitcast<u32>(x) != 0x7F800000
            // x <  +INF -> bitcast<u32>(x) <  0x7F800000 (for non-negative abs(x), e.g. frexp)
            let bool_ty = words[pc + 1];
            let res_id = words[pc + 2];
            let x_id = if pos_inf_ids.contains(&words[pc + 4]) { words[pc + 3] } else { words[pc + 4] };
            let bits_id = next_id; next_id += 1;
            let cmp_op = match op {
                180 => 170u32, // OpIEqual
                182 | 183 => 171u32, // OpINotEqual
                _ => 176u32, // OpULessThan
            };
            out.extend_from_slice(&[(4 << 16) | 124, u32_ty, bits_id, x_id]); // OpBitcast
            out.extend_from_slice(&[(5 << 16) | cmp_op, bool_ty, res_id, bits_id, c_exp_mask]);
            changed = true;
            pc += wc;
            continue;
        } else if op == 156 && wc >= 4 {
            // OpIsNan(156): [hdr, bool_ty, res, x] -> ((bits & 0x7F800000) == 0x7F800000) && ((bits & 0x007FFFFF) != 0)
            let bool_ty = words[pc + 1];
            let res_id = words[pc + 2];
            let x_id = words[pc + 3];
            let vn = vec_lens.get(&bool_ty).copied().unwrap_or(1);
            let (uty, em, fm, zm) = if (2..=4).contains(&vn) && uvec_tys[vn] != 0 {
                (uvec_tys[vn], v_exp_mask[vn], v_frac_mask[vn], v_zero[vn])
            } else {
                (u32_ty, c_exp_mask, c_frac_mask, c_zero)
            };
            let bits_id = next_id; next_id += 1;
            let exp_id = next_id; next_id += 1;
            let is_exp = next_id; next_id += 1;
            let frac_id = next_id; next_id += 1;
            let is_frac = next_id; next_id += 1;
            out.extend_from_slice(&[(4 << 16) | 124, uty, bits_id, x_id]); // OpBitcast
            out.extend_from_slice(&[(5 << 16) | 199, uty, exp_id, bits_id, em]); // OpBitwiseAnd
            out.extend_from_slice(&[(5 << 16) | 170, bool_ty, is_exp, exp_id, em]); // OpIEqual
            out.extend_from_slice(&[(5 << 16) | 199, uty, frac_id, bits_id, fm]); // OpBitwiseAnd
            out.extend_from_slice(&[(5 << 16) | 171, bool_ty, is_frac, frac_id, zm]); // OpINotEqual
            out.extend_from_slice(&[(5 << 16) | 167, bool_ty, res_id, is_exp, is_frac]); // OpLogicalAnd
            changed = true;
            pc += wc;
            continue;
        }
        if drop_inst {
            changed = true;
        } else {
            out.extend_from_slice(&words[pc..pc + wc]);
        }
        pc += wc;
    }
    if !changed {
        return None;
    }
    out[3] = next_id;
    let mut bytes = Vec::with_capacity(out.len() * 4);
    for w in out {
        bytes.extend_from_slice(&w.to_le_bytes());
    }
    Some(bytes)
}

/// Lower SPIR-V storage image arrays (`OpTypeArray` of `OpTypeImage` with `Sampled == 2`)
/// into N scalar `OpVariable`s with flattened Vulkan bindings (`vk_flat_binding`) before Naga
/// parses SPIR-V, because Naga's SPIR-V parser rejects `OpImageWrite` through an `OpAccessChain`
/// on an image array (`InvalidImage`). Handles both constant and dynamic indices (via `OpSwitch`).
fn lower_storage_image_arrays_spirv(spv_bytes: &[u8]) -> Option<Vec<u8>> {
    if spv_bytes.len() < 20 || (spv_bytes.len() & 3) != 0 {
        return None;
    }
    let words: Vec<u32> = spv_bytes
        .chunks_exact(4)
        .map(|c| u32::from_le_bytes([c[0], c[1], c[2], c[3]]))
        .collect();
    if words[0] != 0x0723_0203 {
        return None;
    }
    let mut img_tys: Vec<u32> = Vec::new();
    let mut int_tys: Vec<u32> = Vec::new();
    let mut const_u32: HashMap<u32, u32> = HashMap::new();
    let mut arr_of_img: HashMap<u32, (u32, u32)> = HashMap::new(); // arr_ty -> (img_ty, N)
    let mut ptr_to_arr: HashMap<u32, u32> = HashMap::new(); // ptr_ty -> arr_ty
    let mut existing_img_ptr: HashMap<u32, u32> = HashMap::new(); // img_ty -> ptr_ty (UniformConstant)
    let mut var_set: HashMap<u32, u32> = HashMap::new();
    let mut var_bind: HashMap<u32, u32> = HashMap::new();
    let mut var_extra_decs: HashMap<u32, Vec<Vec<u32>>> = HashMap::new();
    let mut raw_vars: Vec<(u32, u32)> = Vec::new(); // (var_id, arr_ty)
    let mut pc0 = 5usize;
    while pc0 < words.len() {
        let wc = (words[pc0] >> 16) as usize;
        let op = words[pc0] & 0xffff;
        if wc == 0 || pc0 + wc > words.len() {
            return None;
        }
        if op == 21 && wc >= 4 && words[pc0 + 2] == 32 {
            int_tys.push(words[pc0 + 1]);
        } else if op == 25 && wc >= 9 && (words[pc0 + 7] == 2 || words[pc0 + 3] == 5) {
            img_tys.push(words[pc0 + 1]);
        } else if op == 43 && wc >= 4 && int_tys.contains(&words[pc0 + 1]) {
            const_u32.insert(words[pc0 + 2], words[pc0 + 3]);
        } else if op == 28 && wc >= 4 && img_tys.contains(&words[pc0 + 2]) {
            if let Some(&n) = const_u32.get(&words[pc0 + 3]) {
                if (1..=16).contains(&n) {
                    arr_of_img.insert(words[pc0 + 1], (words[pc0 + 2], n));
                }
            }
        } else if op == 32 && wc >= 4 && words[pc0 + 2] == 0 {
            if arr_of_img.contains_key(&words[pc0 + 3]) {
                ptr_to_arr.insert(words[pc0 + 1], words[pc0 + 3]);
            } else if img_tys.contains(&words[pc0 + 3]) {
                existing_img_ptr.insert(words[pc0 + 3], words[pc0 + 1]);
            }
        } else if op == 59 && wc >= 4 && words[pc0 + 3] == 0 {
            if let Some(&arr_ty) = ptr_to_arr.get(&words[pc0 + 1]) {
                raw_vars.push((words[pc0 + 2], arr_ty));
            }
        } else if op == 71 && wc >= 3 {
            let tgt = words[pc0 + 1];
            let dec = words[pc0 + 2];
            if dec == 34 && wc >= 4 {
                var_set.insert(tgt, words[pc0 + 3]);
            } else if dec == 33 && wc >= 4 {
                var_bind.insert(tgt, words[pc0 + 3]);
            } else if matches!(dec, 23 | 24 | 25) {
                var_extra_decs.entry(tgt).or_default().push(words[pc0 + 2..pc0 + wc].to_vec());
            }
        }
        pc0 += wc;
    }
    if raw_vars.is_empty() {
        return None;
    }
    let mut next_id = words[3];
    // var_id -> (img_ty, N, set, bind, img_ptr_ty, need_ptr_ty, scalar_var_ids)
    let mut img_arr_vars: HashMap<u32, (u32, u32, u32, u32, u32, bool, Vec<u32>)> = HashMap::new();
    for (vid, arr_ty) in raw_vars {
        let (img_ty, n) = arr_of_img[&arr_ty];
        let set = var_set.get(&vid).copied().unwrap_or(0);
        let bind = var_bind.get(&vid).copied().unwrap_or(0);
        let (ptr_ty, need_ptr) = if let Some(&ep) = existing_img_ptr.get(&img_ty) {
            (ep, false)
        } else {
            let pid = next_id; next_id += 1;
            existing_img_ptr.insert(img_ty, pid);
            (pid, true)
        };
        let mut svs = Vec::with_capacity(n as usize);
        for _ in 0..n {
            svs.push(next_id);
            next_id += 1;
        }
        img_arr_vars.insert(vid, (img_ty, n, set, bind, ptr_ty, need_ptr, svs));
    }
    let vk_flat_binding = |b: u32, elem: u32| -> u32 {
        if elem == 0 { b } else if b < 16 { 32 + b * 24 + elem } else { b + elem }
    };
    let mut out: Vec<u32> = Vec::with_capacity(words.len() + 128);
    out.extend_from_slice(&words[..5]);
    let mut emitted_decs = false;
    let mut emitted_vars = false;
    let mut ac_map: HashMap<u32, (u32, u32)> = HashMap::new(); // ac_id -> (arr_var_id, idx_id)
    let mut dyn_load: HashMap<u32, (u32, u32)> = HashMap::new(); // loaded_img_id -> (arr_var_id, idx_id)
    let mut pc = 5usize;
    while pc < words.len() {
        let wc = (words[pc] >> 16) as usize;
        let op = words[pc] & 0xffff;
        if wc == 0 || pc + wc > words.len() {
            return None;
        }
        if !emitted_decs && ((19..=59).contains(&op) || op == 54) {
            emitted_decs = true;
            for (&vid, &(_, _, set, bind, _, _, ref svs)) in &img_arr_vars {
                let extras = var_extra_decs.get(&vid);
                for (k, &sv) in svs.iter().enumerate() {
                    let fb = vk_flat_binding(bind, k as u32);
                    out.extend_from_slice(&[(4 << 16) | 71, sv, 34, set]);
                    out.extend_from_slice(&[(4 << 16) | 71, sv, 33, fb]);
                    if let Some(ex) = extras {
                        for d in ex {
                            out.push((((2 + d.len()) as u32) << 16) | 71);
                            out.push(sv);
                            out.extend_from_slice(d);
                        }
                    }
                }
            }
        }
        if !emitted_vars && op == 54 {
            emitted_vars = true;
            for (_, &(img_ty, _, _, _, ptr_ty, need_ptr, ref svs)) in &img_arr_vars {
                if need_ptr {
                    out.extend_from_slice(&[(4 << 16) | 32, ptr_ty, 0, img_ty]);
                }
                for &sv in svs {
                    out.extend_from_slice(&[(4 << 16) | 59, ptr_ty, sv, 0]);
                }
            }
        }
        if op == 15 && wc >= 4 {
            // OpEntryPoint: replace dropped array var IDs with their scalar var IDs (SPIR-V 1.4+ lists UniformConstant)
            let mut name_end = pc + 3;
            while name_end < pc + wc {
                let w = words[name_end];
                name_end += 1;
                if (w & 0xff) == 0 || ((w >> 8) & 0xff) == 0 || ((w >> 16) & 0xff) == 0 || ((w >> 24) & 0xff) == 0 {
                    break;
                }
            }
            let mut new_ep: Vec<u32> = words[pc..name_end].to_vec();
            for &iface in &words[name_end..pc + wc] {
                if let Some(&(_, _, _, _, _, _, ref svs)) = img_arr_vars.get(&iface) {
                    new_ep.extend_from_slice(svs);
                } else {
                    new_ep.push(iface);
                }
            }
            new_ep[0] = ((new_ep.len() as u32) << 16) | 15u32;
            out.extend_from_slice(&new_ep);
            pc += wc;
            continue;
        }
        if op == 71 && wc >= 3 && img_arr_vars.contains_key(&words[pc + 1]) {
            pc += wc;
            continue;
        }
        if op == 59 && wc >= 4 && img_arr_vars.contains_key(&words[pc + 2]) {
            pc += wc;
            continue;
        }
        if (op == 65 || op == 66) && wc >= 5 && img_arr_vars.contains_key(&words[pc + 3]) {
            ac_map.insert(words[pc + 2], (words[pc + 3], words[pc + 4]));
            pc += wc;
            continue;
        }
        if op == 61 && wc >= 4 {
            if let Some(&(arr_vid, idx_id)) = ac_map.get(&words[pc + 3]) {
                let &(_, n, _, _, _, _, ref svs) = &img_arr_vars[&arr_vid];
                if let Some(&k) = const_u32.get(&idx_id) {
                    let sv = svs[(k as usize).min((n as usize).saturating_sub(1))];
                    out.extend_from_slice(&[(4 << 16) | 61, words[pc + 1], words[pc + 2], sv]);
                } else {
                    dyn_load.insert(words[pc + 2], (arr_vid, idx_id));
                }
                pc += wc;
                continue;
            }
        }
        if op == 99 && wc >= 4 {
            if let Some(&(arr_vid, idx_id)) = dyn_load.get(&words[pc + 1]) {
                let &(img_ty, _, _, _, _, _, ref svs) = &img_arr_vars[&arr_vid];
                let merge_lbl = next_id; next_id += 1;
                let mut case_lbls = Vec::with_capacity(svs.len());
                for _ in 0..svs.len() {
                    case_lbls.push(next_id);
                    next_id += 1;
                }
                out.extend_from_slice(&[(3 << 16) | 247, merge_lbl, 0]); // OpSelectionMerge
                out.push((((3 + svs.len() * 2) as u32) << 16) | 251); // OpSwitch
                out.push(idx_id);
                out.push(merge_lbl);
                for (k, &cl) in case_lbls.iter().enumerate() {
                    out.push(k as u32);
                    out.push(cl);
                }
                for (k, &sv) in svs.iter().enumerate() {
                    let tmp_img = next_id; next_id += 1;
                    out.extend_from_slice(&[(2 << 16) | 248, case_lbls[k]]); // OpLabel
                    out.extend_from_slice(&[(4 << 16) | 61, img_ty, tmp_img, sv]); // OpLoad
                    out.push(words[pc]); // OpImageWrite header
                    out.push(tmp_img);
                    out.extend_from_slice(&words[pc + 2..pc + wc]);
                    out.extend_from_slice(&[(2 << 16) | 249, merge_lbl]); // OpBranch
                }
                out.extend_from_slice(&[(2 << 16) | 248, merge_lbl]); // OpLabel merge
                pc += wc;
                continue;
            }
        }
        out.extend_from_slice(&words[pc..pc + wc]);
        pc += wc;
    }
    out[3] = next_id;
    let mut bytes = Vec::with_capacity(out.len() * 4);
    for w in out {
        bytes.extend_from_slice(&w.to_le_bytes());
    }
    Some(bytes)
}

fn lower_quantize_to_f16_spirv(bytes: &[u8]) -> Option<Vec<u8>> {
    if bytes.len() < 20 || bytes.len() % 4 != 0 { return None; }
    let nw = bytes.len() / 4;
    let words: Vec<u32> = (0..nw)
        .map(|i| u32::from_le_bytes([bytes[i*4], bytes[i*4+1], bytes[i*4+2], bytes[i*4+3]]))
        .collect();
    let mut qf16_tys: Vec<u32> = Vec::new();
    let mut i = 5usize;
    let mut first_fn_word = nw;
    let mut name_insert_word = 5usize;
    while i < nw {
        let w = words[i];
        let wc = (w >> 16) as usize;
        let op = w & 0xFFFF;
        if wc == 0 || i + wc > nw { break; }
        if matches!(op, 1..=7 | 10 | 11 | 14..=17) {
            name_insert_word = i + wc;
        }
        if op == 54 && first_fn_word == nw {
            first_fn_word = i;
        }
        if op == 116 && wc == 4 { // OpQuantizeToF16 %res_ty %res_id %val_id
            let ty_id = words[i + 1];
            if !qf16_tys.contains(&ty_id) {
                qf16_tys.push(ty_id);
            }
        }
        i += wc;
    }
    if qf16_tys.is_empty() || first_fn_word == nw { return None; }

    let mut next_id = words[3].max(1);
    let mut alloc_id = || -> u32 { let id = next_id; next_id += 1; id };
    let mut helpers: Vec<(u32, u32, u32, u32, u32)> = Vec::new();
    for &ty_id in &qf16_tys {
        helpers.push((ty_id, alloc_id(), alloc_id(), alloc_id(), alloc_id()));
    }

    let mut out_words: Vec<u32> = Vec::with_capacity(nw + helpers.len() * 24);
    out_words.extend_from_slice(&words[..5]);
    out_words[3] = next_id;

    let mut j = 5usize;
    let mut names_emitted = false;
    let mut fn_tys_emitted = false;
    while j < nw {
        if !names_emitted && j >= name_insert_word {
            names_emitted = true;
            for (hi, &(_, _, fn_id, _, _)) in helpers.iter().enumerate() {
                let tag = (b'a' + (hi as u8 % 26)) as char;
                let nm = format!("vmiaQf16{}\0", tag);
                let mut nb = nm.into_bytes();
                while nb.len() % 4 != 0 { nb.push(0); }
                let str_words = nb.len() / 4;
                out_words.push(((2 + str_words) as u32) << 16 | 5u32);
                out_words.push(fn_id);
                for chunk in nb.chunks_exact(4) {
                    out_words.push(u32::from_le_bytes([chunk[0], chunk[1], chunk[2], chunk[3]]));
                }
            }
        }
        if !fn_tys_emitted && j >= first_fn_word {
            fn_tys_emitted = true;
            for &(ty_id, fn_ty_id, _, _, _) in &helpers {
                out_words.push((4u32 << 16) | 33u32); // OpTypeFunction
                out_words.push(fn_ty_id);
                out_words.push(ty_id);
                out_words.push(ty_id);
            }
        }
        let w = words[j];
        let wc = (w >> 16) as usize;
        let op = w & 0xFFFF;
        if wc == 0 || j + wc > nw {
            out_words.extend_from_slice(&words[j..]);
            break;
        }
        if op == 116 && wc == 4 {
            let ty_id = words[j + 1];
            let res_id = words[j + 2];
            let val_id = words[j + 3];
            let fn_id = helpers.iter().find(|&&(t, _, _, _, _)| t == ty_id).unwrap().2;
            out_words.push((5u32 << 16) | 57u32); // OpFunctionCall
            out_words.push(ty_id);
            out_words.push(res_id);
            out_words.push(fn_id);
            out_words.push(val_id);
            j += wc;
            continue;
        }
        out_words.extend_from_slice(&words[j..j + wc]);
        j += wc;
    }
    for &(ty_id, fn_ty_id, fn_id, param_id, lbl_id) in &helpers {
        out_words.push((5u32 << 16) | 54u32); // OpFunction
        out_words.push(ty_id);
        out_words.push(fn_id);
        out_words.push(0);
        out_words.push(fn_ty_id);
        out_words.push((3u32 << 16) | 55u32); // OpFunctionParameter
        out_words.push(ty_id);
        out_words.push(param_id);
        out_words.push((2u32 << 16) | 248u32); // OpLabel
        out_words.push(lbl_id);
        out_words.push((2u32 << 16) | 254u32); // OpReturnValue
        out_words.push(param_id);
        out_words.push((1u32 << 16) | 56u32); // OpFunctionEnd
    }
    let mut out_bytes = Vec::with_capacity(out_words.len() * 4);
    for w in out_words {
        out_bytes.extend_from_slice(&w.to_le_bytes());
    }
    Some(out_bytes)
}

fn lower_iaddcarry_isubborrow_spirv(bytes: &[u8]) -> Option<Vec<u8>> {
    if bytes.len() < 20 || bytes.len() % 4 != 0 { return None; }
    let nw = bytes.len() / 4;
    let words: Vec<u32> = (0..nw)
        .map(|i| u32::from_le_bytes([bytes[i*4], bytes[i*4+1], bytes[i*4+2], bytes[i*4+3]]))
        .collect();
    let mut struct_elem_ty: std::collections::HashMap<u32, u32> = std::collections::HashMap::new();
    let mut vec_info: std::collections::HashMap<u32, (u32, u32)> = std::collections::HashMap::new();
    let mut bool_scalar_ty: Option<u32> = None;
    let mut first_fn_word = nw;
    let mut needed_uint_tys: Vec<u32> = Vec::new();
    let mut i = 5usize;
    while i < nw {
        let w = words[i];
        let wc = (w >> 16) as usize;
        let op = w & 0xFFFF;
        if wc == 0 || i + wc > nw { break; }
        match op {
            20 if wc == 2 => { bool_scalar_ty = Some(words[i + 1]); } // OpTypeBool
            23 if wc == 4 => { vec_info.insert(words[i + 1], (words[i + 2], words[i + 3])); } // OpTypeVector
            30 if wc >= 4 => { struct_elem_ty.insert(words[i + 1], words[i + 2]); } // OpTypeStruct
            54 if first_fn_word == nw => { first_fn_word = i; }
            149 | 150 if wc == 5 => { // OpIAddCarry / OpISubBorrow
                if let Some(&ut) = struct_elem_ty.get(&words[i + 1]) {
                    if !needed_uint_tys.contains(&ut) { needed_uint_tys.push(ut); }
                }
            }
            _ => {}
        }
        i += wc;
    }
    if needed_uint_tys.is_empty() || first_fn_word == nw { return None; }

    let mut next_id = words[3].max(1);
    let mut alloc_id = || -> u32 { let id = next_id; next_id += 1; id };
    let mut decl_words: Vec<u32> = Vec::new();

    let bool_ty_id = match bool_scalar_ty {
        Some(id) => id,
        None => {
            let id = alloc_id();
            decl_words.push((2u32 << 16) | 20u32); // OpTypeBool
            decl_words.push(id);
            id
        }
    };
    // Map scalar u32 type -> constant 1 ID (avoid duplicate OpConstant).
    let mut u32_one_map: std::collections::HashMap<u32, u32> = std::collections::HashMap::new();
    // Map uint_ty -> (cmp_bool_ty, zero_const_id, one_const_id)
    let mut ty_helpers: std::collections::HashMap<u32, (u32, u32, u32)> = std::collections::HashMap::new();
    for &ut in &needed_uint_tys {
        let zero_id = alloc_id();
        decl_words.push((3u32 << 16) | 46u32); // OpConstantNull %ut %zero_id
        decl_words.push(ut);
        decl_words.push(zero_id);

        if let Some(&(elem_ty, count)) = vec_info.get(&ut) {
            let bvec_id = alloc_id();
            decl_words.push((4u32 << 16) | 23u32); // OpTypeVector %bvec_id %bool_ty_id count
            decl_words.push(bvec_id);
            decl_words.push(bool_ty_id);
            decl_words.push(count);

            let scalar_one = *u32_one_map.entry(elem_ty).or_insert_with(|| {
                let id = alloc_id();
                decl_words.push((4u32 << 16) | 43u32); // OpConstant %elem_ty %id 1
                decl_words.push(elem_ty);
                decl_words.push(id);
                decl_words.push(1u32);
                id
            });
            let one_id = alloc_id();
            decl_words.push(((3 + count) << 16) | 44u32); // OpConstantComposite %ut %one_id ...
            decl_words.push(ut);
            decl_words.push(one_id);
            for _ in 0..count { decl_words.push(scalar_one); }
            ty_helpers.insert(ut, (bvec_id, zero_id, one_id));
        } else {
            let one_id = *u32_one_map.entry(ut).or_insert_with(|| {
                let id = alloc_id();
                decl_words.push((4u32 << 16) | 43u32); // OpConstant %ut %id 1
                decl_words.push(ut);
                decl_words.push(id);
                decl_words.push(1u32);
                id
            });
            ty_helpers.insert(ut, (bool_ty_id, zero_id, one_id));
        }
    }

    let mut out_words: Vec<u32> = Vec::with_capacity(nw + decl_words.len() + 64);
    out_words.extend_from_slice(&words[..5]);
    let mut j = 5usize;
    let mut decls_emitted = false;
    while j < nw {
        if !decls_emitted && j >= first_fn_word {
            decls_emitted = true;
            out_words.extend_from_slice(&decl_words);
        }
        let w = words[j];
        let wc = (w >> 16) as usize;
        let op = w & 0xFFFF;
        if wc == 0 || j + wc > nw {
            out_words.extend_from_slice(&words[j..]);
            break;
        }
        if (op == 149 || op == 150) && wc == 5 {
            let st_ty = words[j + 1];
            let res_id = words[j + 2];
            let a_id = words[j + 3];
            let b_id = words[j + 4];
            if let Some(&ut) = struct_elem_ty.get(&st_ty) {
                if let Some(&(cmp_ty, zero_id, one_id)) = ty_helpers.get(&ut) {
                    let arith_id = alloc_id();
                    let cmp_id = alloc_id();
                    let carry_id = alloc_id();
                    if op == 149 { // OpIAddCarry
                        // arith = a + b; cmp = (arith < a); carry = select(cmp, 1, 0)
                        out_words.push((5u32 << 16) | 128u32); // OpIAdd
                        out_words.push(ut); out_words.push(arith_id); out_words.push(a_id); out_words.push(b_id);
                        out_words.push((5u32 << 16) | 176u32); // OpULessThan
                        out_words.push(cmp_ty); out_words.push(cmp_id); out_words.push(arith_id); out_words.push(a_id);
                    } else { // OpISubBorrow
                        // arith = a - b; cmp = (a < b); borrow = select(cmp, 1, 0)
                        out_words.push((5u32 << 16) | 130u32); // OpISub
                        out_words.push(ut); out_words.push(arith_id); out_words.push(a_id); out_words.push(b_id);
                        out_words.push((5u32 << 16) | 176u32); // OpULessThan
                        out_words.push(cmp_ty); out_words.push(cmp_id); out_words.push(a_id); out_words.push(b_id);
                    }
                    out_words.push((6u32 << 16) | 169u32); // OpSelect %ut %carry_id %cmp_id %one_id %zero_id
                    out_words.push(ut); out_words.push(carry_id); out_words.push(cmp_id); out_words.push(one_id); out_words.push(zero_id);
                    out_words.push((5u32 << 16) | 80u32); // OpCompositeConstruct %st_ty %res_id %arith_id %carry_id
                    out_words.push(st_ty); out_words.push(res_id); out_words.push(arith_id); out_words.push(carry_id);
                    j += wc;
                    continue;
                }
            }
        }
        out_words.extend_from_slice(&words[j..j + wc]);
        j += wc;
    }
    out_words[3] = next_id;
    let mut out_bytes = Vec::with_capacity(out_words.len() * 4);
    for w in out_words {
        out_bytes.extend_from_slice(&w.to_le_bytes());
    }
    Some(out_bytes)
}

fn lower_mul_extended_spirv(bytes: &[u8]) -> Option<Vec<u8>> {
    if bytes.len() < 20 || bytes.len() % 4 != 0 { return None; }
    let nw = bytes.len() / 4;
    let words: Vec<u32> = (0..nw)
        .map(|i| u32::from_le_bytes([bytes[i*4], bytes[i*4+1], bytes[i*4+2], bytes[i*4+3]]))
        .collect();
    let mut struct_elem_ty: std::collections::HashMap<u32, u32> = std::collections::HashMap::new();
    let mut vec_info: std::collections::HashMap<u32, (u32, u32)> = std::collections::HashMap::new();
    let mut int_info: std::collections::HashMap<u32, (u32, u32)> = std::collections::HashMap::new(); // ty -> (width, signed)
    let mut u32_scalar_ty: Option<u32> = None;
    let mut i32_scalar_ty: Option<u32> = None;
    let mut first_fn_word = nw;
    let mut needed_tys: Vec<(u32, bool)> = Vec::new(); // (elem_ty, is_signed)
    let mut i = 5usize;
    while i < nw {
        let w = words[i];
        let wc = (w >> 16) as usize;
        let op = w & 0xFFFF;
        if wc == 0 || i + wc > nw { break; }
        match op {
            21 if wc == 4 => {
                int_info.insert(words[i + 1], (words[i + 2], words[i + 3]));
                if words[i + 2] == 32 && words[i + 3] == 0 { u32_scalar_ty = Some(words[i + 1]); }
                if words[i + 2] == 32 && words[i + 3] == 1 { i32_scalar_ty = Some(words[i + 1]); }
            }
            23 if wc == 4 => { vec_info.insert(words[i + 1], (words[i + 2], words[i + 3])); }
            30 if wc >= 4 => { struct_elem_ty.insert(words[i + 1], words[i + 2]); }
            54 if first_fn_word == nw => { first_fn_word = i; }
            151 | 152 if wc == 5 => { // OpUMulExtended / OpSMulExtended
                if let Some(&et) = struct_elem_ty.get(&words[i + 1]) {
                    let key = (et, op == 152);
                    if !needed_tys.contains(&key) { needed_tys.push(key); }
                }
            }
            _ => {}
        }
        i += wc;
    }
    if needed_tys.is_empty() || first_fn_word == nw { return None; }

    let mut next_id = words[3].max(1);
    let mut alloc_id = || -> u32 { let id = next_id; next_id += 1; id };
    let mut decl_words: Vec<u32> = Vec::new();

    let u32_ty = match u32_scalar_ty {
        Some(id) => id,
        None => {
            let id = alloc_id();
            decl_words.push((4u32 << 16) | 21u32); // OpTypeInt %id 32 0
            decl_words.push(id); decl_words.push(32); decl_words.push(0);
            id
        }
    };
    let i32_ty = match i32_scalar_ty {
        Some(id) => id,
        None => {
            let id = alloc_id();
            decl_words.push((4u32 << 16) | 21u32); // OpTypeInt %id 32 1
            decl_words.push(id); decl_words.push(32); decl_words.push(1);
            id
        }
    };
    // Emit scalar u32 constants 0xFFFF and 16, and scalar i32 constant 31.
    let c_u32_ffff = alloc_id();
    decl_words.push((4u32 << 16) | 43u32); decl_words.push(u32_ty); decl_words.push(c_u32_ffff); decl_words.push(0xFFFFu32);
    let c_u32_16 = alloc_id();
    decl_words.push((4u32 << 16) | 43u32); decl_words.push(u32_ty); decl_words.push(c_u32_16); decl_words.push(16u32);
    let c_i32_31 = alloc_id();
    decl_words.push((4u32 << 16) | 43u32); decl_words.push(i32_ty); decl_words.push(c_i32_31); decl_words.push(31u32);

    // Per (orig_ty, is_signed): (u_ty, mask_ffff_id, shift_16_id, shift_31_id)
    let mut uvec_cache: std::collections::HashMap<u32, u32> = std::collections::HashMap::new();
    for (&vty, &(ety, cnt)) in &vec_info {
        if let Some(&(32, 0)) = int_info.get(&ety) {
            uvec_cache.insert(cnt, vty);
        }
    }
    let mut helpers: std::collections::HashMap<(u32, bool), (u32, u32, u32, u32)> = std::collections::HashMap::new();
    for &(et, is_signed) in &needed_tys {
        if let Some(&(_, cnt)) = vec_info.get(&et) {
            let ut = if !is_signed {
                et
            } else {
                *uvec_cache.entry(cnt).or_insert_with(|| {
                    let id = alloc_id();
                    decl_words.push((4u32 << 16) | 23u32); // OpTypeVector %id %u32_ty cnt
                    decl_words.push(id); decl_words.push(u32_ty); decl_words.push(cnt);
                    id
                })
            };
            let mask_id = alloc_id();
            decl_words.push(((3 + cnt) << 16) | 44u32); decl_words.push(ut); decl_words.push(mask_id);
            for _ in 0..cnt { decl_words.push(c_u32_ffff); }
            let sh16_id = alloc_id();
            decl_words.push(((3 + cnt) << 16) | 44u32); decl_words.push(ut); decl_words.push(sh16_id);
            for _ in 0..cnt { decl_words.push(c_u32_16); }
            let sh31_id = if is_signed {
                let id = alloc_id();
                decl_words.push(((3 + cnt) << 16) | 44u32); decl_words.push(et); decl_words.push(id);
                for _ in 0..cnt { decl_words.push(c_i32_31); }
                id
            } else { 0 };
            helpers.insert((et, is_signed), (ut, mask_id, sh16_id, sh31_id));
        } else {
            let ut = if !is_signed { et } else { u32_ty };
            helpers.insert((et, is_signed), (ut, c_u32_ffff, c_u32_16, c_i32_31));
        }
    }

    let mut out_words: Vec<u32> = Vec::with_capacity(nw + decl_words.len() + 128);
    out_words.extend_from_slice(&words[..5]);
    let mut j = 5usize;
    let mut decls_emitted = false;
    while j < nw {
        if !decls_emitted && j >= first_fn_word {
            decls_emitted = true;
            out_words.extend_from_slice(&decl_words);
        }
        let w = words[j];
        let wc = (w >> 16) as usize;
        let op = w & 0xFFFF;
        if wc == 0 || j + wc > nw {
            out_words.extend_from_slice(&words[j..]);
            break;
        }
        if (op == 151 || op == 152) && wc == 5 {
            let is_signed = op == 152;
            let st_ty = words[j + 1];
            let res_id = words[j + 2];
            let a_id = words[j + 3];
            let b_id = words[j + 4];
            if let Some(&et) = struct_elem_ty.get(&st_ty) {
                if let Some(&(ut, mask_id, sh16_id, sh31_id)) = helpers.get(&(et, is_signed)) {
                    let (ua, ub) = if is_signed {
                        let ua_id = alloc_id();
                        let ub_id = alloc_id();
                        out_words.push((4u32 << 16) | 124u32); // OpBitcast %ut %ua_id %a_id
                        out_words.push(ut); out_words.push(ua_id); out_words.push(a_id);
                        out_words.push((4u32 << 16) | 124u32); // OpBitcast %ut %ub_id %b_id
                        out_words.push(ut); out_words.push(ub_id); out_words.push(b_id);
                        (ua_id, ub_id)
                    } else {
                        (a_id, b_id)
                    };
                    let alo = alloc_id(); let ahi = alloc_id();
                    let blo = alloc_id(); let bhi = alloc_id();
                    let p0 = alloc_id(); let p1 = alloc_id(); let p2 = alloc_id(); let p3 = alloc_id();
                    let p0h = alloc_id(); let p1l = alloc_id(); let p1h = alloc_id();
                    let p2l = alloc_id(); let p2h = alloc_id();
                    let m1 = alloc_id(); let m2 = alloc_id(); let mh = alloc_id();
                    let h1 = alloc_id(); let h2 = alloc_id(); let uhi = alloc_id();
                    let ulo = alloc_id();
                    // ulo = ua * ub
                    out_words.push((5u32 << 16) | 132u32); out_words.push(ut); out_words.push(ulo); out_words.push(ua); out_words.push(ub);
                    // alo = ua & 0xFFFF, ahi = ua >> 16, blo = ub & 0xFFFF, bhi = ub >> 16
                    out_words.push((5u32 << 16) | 199u32); out_words.push(ut); out_words.push(alo); out_words.push(ua); out_words.push(mask_id);
                    out_words.push((5u32 << 16) | 194u32); out_words.push(ut); out_words.push(ahi); out_words.push(ua); out_words.push(sh16_id);
                    out_words.push((5u32 << 16) | 199u32); out_words.push(ut); out_words.push(blo); out_words.push(ub); out_words.push(mask_id);
                    out_words.push((5u32 << 16) | 194u32); out_words.push(ut); out_words.push(bhi); out_words.push(ub); out_words.push(sh16_id);
                    // p0..p3
                    out_words.push((5u32 << 16) | 132u32); out_words.push(ut); out_words.push(p0); out_words.push(alo); out_words.push(blo);
                    out_words.push((5u32 << 16) | 132u32); out_words.push(ut); out_words.push(p1); out_words.push(alo); out_words.push(bhi);
                    out_words.push((5u32 << 16) | 132u32); out_words.push(ut); out_words.push(p2); out_words.push(ahi); out_words.push(blo);
                    out_words.push((5u32 << 16) | 132u32); out_words.push(ut); out_words.push(p3); out_words.push(ahi); out_words.push(bhi);
                    // mid = (p0 >> 16) + (p1 & 0xFFFF) + (p2 & 0xFFFF)
                    out_words.push((5u32 << 16) | 194u32); out_words.push(ut); out_words.push(p0h); out_words.push(p0); out_words.push(sh16_id);
                    out_words.push((5u32 << 16) | 199u32); out_words.push(ut); out_words.push(p1l); out_words.push(p1); out_words.push(mask_id);
                    out_words.push((5u32 << 16) | 199u32); out_words.push(ut); out_words.push(p2l); out_words.push(p2); out_words.push(mask_id);
                    out_words.push((5u32 << 16) | 128u32); out_words.push(ut); out_words.push(m1); out_words.push(p0h); out_words.push(p1l);
                    out_words.push((5u32 << 16) | 128u32); out_words.push(ut); out_words.push(m2); out_words.push(m1); out_words.push(p2l);
                    out_words.push((5u32 << 16) | 194u32); out_words.push(ut); out_words.push(mh); out_words.push(m2); out_words.push(sh16_id);
                    // uhi = p3 + (p1 >> 16) + (p2 >> 16) + (mid >> 16)
                    out_words.push((5u32 << 16) | 194u32); out_words.push(ut); out_words.push(p1h); out_words.push(p1); out_words.push(sh16_id);
                    out_words.push((5u32 << 16) | 194u32); out_words.push(ut); out_words.push(p2h); out_words.push(p2); out_words.push(sh16_id);
                    out_words.push((5u32 << 16) | 128u32); out_words.push(ut); out_words.push(h1); out_words.push(p3); out_words.push(p1h);
                    out_words.push((5u32 << 16) | 128u32); out_words.push(ut); out_words.push(h2); out_words.push(h1); out_words.push(p2h);
                    out_words.push((5u32 << 16) | 128u32); out_words.push(ut); out_words.push(uhi); out_words.push(h2); out_words.push(mh);
                    let (final_lo, final_hi) = if is_signed {
                        let slo = alloc_id(); let shi0 = alloc_id();
                        let sa = alloc_id(); let sb = alloc_id();
                        let adj1 = alloc_id(); let adj2 = alloc_id();
                        let shi1 = alloc_id(); let shi = alloc_id();
                        out_words.push((4u32 << 16) | 124u32); out_words.push(et); out_words.push(slo); out_words.push(ulo);
                        out_words.push((4u32 << 16) | 124u32); out_words.push(et); out_words.push(shi0); out_words.push(uhi);
                        // sa = a >>_arith 31, sb = b >>_arith 31
                        out_words.push((5u32 << 16) | 195u32); out_words.push(et); out_words.push(sa); out_words.push(a_id); out_words.push(sh31_id);
                        out_words.push((5u32 << 16) | 195u32); out_words.push(et); out_words.push(sb); out_words.push(b_id); out_words.push(sh31_id);
                        // shi = shi0 - (sa & b) - (sb & a)
                        out_words.push((5u32 << 16) | 199u32); out_words.push(et); out_words.push(adj1); out_words.push(sa); out_words.push(b_id);
                        out_words.push((5u32 << 16) | 199u32); out_words.push(et); out_words.push(adj2); out_words.push(sb); out_words.push(a_id);
                        out_words.push((5u32 << 16) | 130u32); out_words.push(et); out_words.push(shi1); out_words.push(shi0); out_words.push(adj1);
                        out_words.push((5u32 << 16) | 130u32); out_words.push(et); out_words.push(shi); out_words.push(shi1); out_words.push(adj2);
                        (slo, shi)
                    } else {
                        (ulo, uhi)
                    };
                    out_words.push((5u32 << 16) | 80u32); // OpCompositeConstruct %st_ty %res_id %final_lo %final_hi
                    out_words.push(st_ty); out_words.push(res_id); out_words.push(final_lo); out_words.push(final_hi);
                    j += wc;
                    continue;
                }
            }
        }
        out_words.extend_from_slice(&words[j..j + wc]);
        j += wc;
    }
    out_words[3] = next_id;
    let mut out_bytes = Vec::with_capacity(out_words.len() * 4);
    for w in out_words {
        out_bytes.extend_from_slice(&w.to_le_bytes());
    }
    Some(out_bytes)
}

fn lower_bitfield_sextract_spirv(bytes: &[u8]) -> Option<Vec<u8>> {
    if bytes.len() < 20 || bytes.len() % 4 != 0 { return None; }
    let nw = bytes.len() / 4;
    let words: Vec<u32> = (0..nw)
        .map(|i| u32::from_le_bytes([bytes[i*4], bytes[i*4+1], bytes[i*4+2], bytes[i*4+3]]))
        .collect();
    let mut vec_info: std::collections::HashMap<u32, (u32, u32)> = std::collections::HashMap::new();
    let mut id_ty: std::collections::HashMap<u32, u32> = std::collections::HashMap::new();
    let mut bool_scalar_ty: Option<u32> = None;
    let mut first_fn_word = nw;
    let mut needed_res_tys: Vec<u32> = Vec::new();
    let mut needed_cnt_tys: Vec<u32> = Vec::new();
    let mut i = 5usize;
    while i < nw {
        let w = words[i];
        let wc = (w >> 16) as usize;
        let op = w & 0xFFFF;
        if wc == 0 || i + wc > nw { break; }
        match op {
            20 if wc == 2 => { bool_scalar_ty = Some(words[i + 1]); }
            23 if wc == 4 => { vec_info.insert(words[i + 1], (words[i + 2], words[i + 3])); }
            54 if first_fn_word == nw => { first_fn_word = i; }
            _ => {}
        }
        // Track result type for instructions with [hdr, res_ty, res_id, ...]
        if wc >= 3 && matches!(op, 41..=46 | 55 | 57 | 61 | 65 | 79..=84 | 109..=180 | 194..=205) {
            id_ty.insert(words[i + 2], words[i + 1]);
        }
        if op == 202 && wc == 6 { // OpBitFieldSExtract %ty %res %base %offset %count
            let ty = words[i + 1];
            let cnt = words[i + 5];
            if !needed_res_tys.contains(&ty) { needed_res_tys.push(ty); }
            if let Some(&cty) = id_ty.get(&cnt) {
                if !needed_cnt_tys.contains(&cty) { needed_cnt_tys.push(cty); }
            }
        }
        i += wc;
    }
    if needed_res_tys.is_empty() || first_fn_word == nw { return None; }

    let mut next_id = words[3].max(1);
    let mut alloc_id = || -> u32 { let id = next_id; next_id += 1; id };
    let mut decl_words: Vec<u32> = Vec::new();

    let bool_ty_id = match bool_scalar_ty {
        Some(id) => id,
        None => {
            let id = alloc_id();
            decl_words.push((2u32 << 16) | 20u32); // OpTypeBool
            decl_words.push(id);
            id
        }
    };
    let mut bvec_tys: std::collections::HashMap<u32, u32> = std::collections::HashMap::new();
    let mut zero_consts: std::collections::HashMap<u32, u32> = std::collections::HashMap::new();
    for &ty in &needed_res_tys {
        zero_consts.entry(ty).or_insert_with(|| {
            let id = alloc_id();
            decl_words.push((3u32 << 16) | 46u32); // OpConstantNull %ty %id
            decl_words.push(ty); decl_words.push(id);
            id
        });
        if let Some(&(_, cnt)) = vec_info.get(&ty) {
            bvec_tys.entry(cnt).or_insert_with(|| {
                let id = alloc_id();
                decl_words.push((4u32 << 16) | 23u32); // OpTypeVector %id %bool_ty_id cnt
                decl_words.push(id); decl_words.push(bool_ty_id); decl_words.push(cnt);
                id
            });
        }
    }
    for &cty in &needed_cnt_tys {
        zero_consts.entry(cty).or_insert_with(|| {
            let id = alloc_id();
            decl_words.push((3u32 << 16) | 46u32); // OpConstantNull %cty %id
            decl_words.push(cty); decl_words.push(id);
            id
        });
    }

    let mut out_words: Vec<u32> = Vec::with_capacity(nw + decl_words.len() + 64);
    out_words.extend_from_slice(&words[..5]);
    let mut j = 5usize;
    let mut decls_emitted = false;
    while j < nw {
        if !decls_emitted && j >= first_fn_word {
            decls_emitted = true;
            out_words.extend_from_slice(&decl_words);
        }
        let w = words[j];
        let wc = (w >> 16) as usize;
        let op = w & 0xFFFF;
        if wc == 0 || j + wc > nw {
            out_words.extend_from_slice(&words[j..]);
            break;
        }
        if op == 202 && wc == 6 {
            let ty = words[j + 1];
            let res = words[j + 2];
            let base = words[j + 3];
            let offset = words[j + 4];
            let count = words[j + 5];
            if let Some(&cty) = id_ty.get(&count) {
                if let (Some(&ty_zero), Some(&cnt_zero)) = (zero_consts.get(&ty), zero_consts.get(&cty)) {
                    let ext_id = alloc_id();
                    let eq_id = alloc_id();
                    out_words.push((6u32 << 16) | 202u32); // OpBitFieldSExtract %ty %ext_id %base %offset %count
                    out_words.push(ty); out_words.push(ext_id); out_words.push(base); out_words.push(offset); out_words.push(count);
                    out_words.push((5u32 << 16) | 170u32); // OpIEqual %bool_ty_id %eq_id %count %cnt_zero
                    out_words.push(bool_ty_id); out_words.push(eq_id); out_words.push(count); out_words.push(cnt_zero);
                    let cond_id = if let Some(&(_, cnt)) = vec_info.get(&ty) {
                        let bv_ty = bvec_tys[&cnt];
                        let cid = alloc_id();
                        out_words.push(((3 + cnt) << 16) | 80u32); // OpCompositeConstruct %bv_ty %cid %eq_id...
                        out_words.push(bv_ty); out_words.push(cid);
                        for _ in 0..cnt { out_words.push(eq_id); }
                        cid
                    } else {
                        eq_id
                    };
                    out_words.push((6u32 << 16) | 169u32); // OpSelect %ty %res %cond_id %ty_zero %ext_id
                    out_words.push(ty); out_words.push(res); out_words.push(cond_id); out_words.push(ty_zero); out_words.push(ext_id);
                    j += wc;
                    continue;
                }
            }
        }
        out_words.extend_from_slice(&words[j..j + wc]);
        j += wc;
    }
    out_words[3] = next_id;
    let mut out_bytes = Vec::with_capacity(out_words.len() * 4);
    for w in out_words {
        out_bytes.extend_from_slice(&w.to_le_bytes());
    }
    Some(out_bytes)
}

fn lower_outer_product_spirv(bytes: &[u8]) -> Option<Vec<u8>> {
    if bytes.len() < 20 || bytes.len() % 4 != 0 { return None; }
    let nw = bytes.len() / 4;
    let words: Vec<u32> = (0..nw)
        .map(|i| u32::from_le_bytes([bytes[i*4], bytes[i*4+1], bytes[i*4+2], bytes[i*4+3]]))
        .collect();
    let mut vec_elem: std::collections::HashMap<u32, u32> = std::collections::HashMap::new(); // vec_ty -> scalar_ty
    let mut mat_info: std::collections::HashMap<u32, (u32, u32)> = std::collections::HashMap::new(); // mat_ty -> (col_ty, cols)
    let mut has_outer = false;
    let mut i = 5usize;
    while i < nw {
        let w = words[i];
        let wc = (w >> 16) as usize;
        let op = w & 0xFFFF;
        if wc == 0 || i + wc > nw { break; }
        match op {
            23 if wc == 4 => { vec_elem.insert(words[i + 1], words[i + 2]); } // OpTypeVector
            24 if wc == 4 => { mat_info.insert(words[i + 1], (words[i + 2], words[i + 3])); } // OpTypeMatrix
            147 if wc == 5 => { has_outer = true; } // OpOuterProduct
            _ => {}
        }
        i += wc;
    }
    if !has_outer { return None; }

    let mut next_id = words[3].max(1);
    let mut alloc_id = || -> u32 { let id = next_id; next_id += 1; id };
    let mut out_words: Vec<u32> = Vec::with_capacity(nw + 64);
    out_words.extend_from_slice(&words[..5]);
    let mut j = 5usize;
    while j < nw {
        let w = words[j];
        let wc = (w >> 16) as usize;
        let op = w & 0xFFFF;
        if wc == 0 || j + wc > nw {
            out_words.extend_from_slice(&words[j..]);
            break;
        }
        if op == 147 && wc == 5 {
            let mat_ty = words[j + 1];
            let res_id = words[j + 2];
            let col_vec = words[j + 3];
            let row_vec = words[j + 4];
            if let Some(&(col_ty, ncols)) = mat_info.get(&mat_ty) {
                if let Some(&scalar_ty) = vec_elem.get(&col_ty) {
                    let mut col_ids: Vec<u32> = Vec::with_capacity(ncols as usize);
                    for c in 0..ncols {
                        let rk = alloc_id();
                        let ck = alloc_id();
                        // OpCompositeExtract %scalar_ty %rk %row_vec c
                        out_words.push((5u32 << 16) | 81u32);
                        out_words.push(scalar_ty); out_words.push(rk); out_words.push(row_vec); out_words.push(c);
                        // OpVectorTimesScalar %col_ty %ck %col_vec %rk
                        out_words.push((5u32 << 16) | 142u32);
                        out_words.push(col_ty); out_words.push(ck); out_words.push(col_vec); out_words.push(rk);
                        col_ids.push(ck);
                    }
                    // OpCompositeConstruct %mat_ty %res_id col_ids...
                    out_words.push(((3 + ncols) << 16) | 80u32);
                    out_words.push(mat_ty); out_words.push(res_id);
                    for cid in col_ids { out_words.push(cid); }
                    j += wc;
                    continue;
                }
            }
        }
        out_words.extend_from_slice(&words[j..j + wc]);
        j += wc;
    }
    out_words[3] = next_id;
    let mut out_bytes = Vec::with_capacity(out_words.len() * 4);
    for w in out_words {
        out_bytes.extend_from_slice(&w.to_le_bytes());
    }
    Some(out_bytes)
}

fn lower_smod_spirv(bytes: &[u8]) -> Option<Vec<u8>> {
    if bytes.len() < 20 || bytes.len() % 4 != 0 { return None; }
    let nw = bytes.len() / 4;
    let words: Vec<u32> = (0..nw)
        .map(|i| u32::from_le_bytes([bytes[i*4], bytes[i*4+1], bytes[i*4+2], bytes[i*4+3]]))
        .collect();
    let mut vec_info: std::collections::HashMap<u32, (u32, u32)> = std::collections::HashMap::new();
    let mut bool_scalar_ty: Option<u32> = None;
    let mut first_fn_word = nw;
    let mut needed_tys: Vec<u32> = Vec::new();
    let mut i = 5usize;
    while i < nw {
        let w = words[i];
        let wc = (w >> 16) as usize;
        let op = w & 0xFFFF;
        if wc == 0 || i + wc > nw { break; }
        match op {
            20 if wc == 2 => { bool_scalar_ty = Some(words[i + 1]); }
            23 if wc == 4 => { vec_info.insert(words[i + 1], (words[i + 2], words[i + 3])); }
            54 if first_fn_word == nw => { first_fn_word = i; }
            139 if wc == 5 => { // OpSMod %ty %res %a %b
                let ty = words[i + 1];
                if !needed_tys.contains(&ty) { needed_tys.push(ty); }
            }
            _ => {}
        }
        i += wc;
    }
    if needed_tys.is_empty() || first_fn_word == nw { return None; }

    let mut next_id = words[3].max(1);
    let mut alloc_id = || -> u32 { let id = next_id; next_id += 1; id };
    let mut decl_words: Vec<u32> = Vec::new();

    let bool_ty_id = match bool_scalar_ty {
        Some(id) => id,
        None => {
            let id = alloc_id();
            decl_words.push((2u32 << 16) | 20u32); // OpTypeBool
            decl_words.push(id);
            id
        }
    };
    let mut bvec_tys: std::collections::HashMap<u32, u32> = std::collections::HashMap::new();
    let mut ty_helpers: std::collections::HashMap<u32, (u32, u32)> = std::collections::HashMap::new(); // ty -> (bty, zero_id)
    for &ty in &needed_tys {
        let zero_id = alloc_id();
        decl_words.push((3u32 << 16) | 46u32); // OpConstantNull %ty %zero_id
        decl_words.push(ty); decl_words.push(zero_id);
        let bty = if let Some(&(_, cnt)) = vec_info.get(&ty) {
            *bvec_tys.entry(cnt).or_insert_with(|| {
                let id = alloc_id();
                decl_words.push((4u32 << 16) | 23u32); // OpTypeVector %id %bool_ty_id cnt
                decl_words.push(id); decl_words.push(bool_ty_id); decl_words.push(cnt);
                id
            })
        } else {
            bool_ty_id
        };
        ty_helpers.insert(ty, (bty, zero_id));
    }

    let mut out_words: Vec<u32> = Vec::with_capacity(nw + decl_words.len() + 64);
    out_words.extend_from_slice(&words[..5]);
    let mut j = 5usize;
    let mut decls_emitted = false;
    while j < nw {
        if !decls_emitted && j >= first_fn_word {
            decls_emitted = true;
            out_words.extend_from_slice(&decl_words);
        }
        let w = words[j];
        let wc = (w >> 16) as usize;
        let op = w & 0xFFFF;
        if wc == 0 || j + wc > nw {
            out_words.extend_from_slice(&words[j..]);
            break;
        }
        if op == 139 && wc == 5 {
            let ty = words[j + 1];
            let res = words[j + 2];
            let a = words[j + 3];
            let b = words[j + 4];
            if let Some(&(bty, zero_id)) = ty_helpers.get(&ty) {
                let rem = alloc_id();
                let sum = alloc_id();
                let is_zero = alloc_id();
                let x = alloc_id();
                let same_sign = alloc_id();
                let keep = alloc_id();
                out_words.push((5u32 << 16) | 138u32); out_words.push(ty); out_words.push(rem); out_words.push(a); out_words.push(b); // OpSRem
                out_words.push((5u32 << 16) | 128u32); out_words.push(ty); out_words.push(sum); out_words.push(rem); out_words.push(b); // OpIAdd
                out_words.push((5u32 << 16) | 170u32); out_words.push(bty); out_words.push(is_zero); out_words.push(rem); out_words.push(zero_id); // OpIEqual
                out_words.push((5u32 << 16) | 198u32); out_words.push(ty); out_words.push(x); out_words.push(rem); out_words.push(b); // OpBitwiseXor
                out_words.push((5u32 << 16) | 175u32); out_words.push(bty); out_words.push(same_sign); out_words.push(x); out_words.push(zero_id); // OpSGreaterThanEqual
                out_words.push((5u32 << 16) | 166u32); out_words.push(bty); out_words.push(keep); out_words.push(is_zero); out_words.push(same_sign); // OpLogicalOr
                out_words.push((6u32 << 16) | 169u32); out_words.push(ty); out_words.push(res); out_words.push(keep); out_words.push(rem); out_words.push(sum); // OpSelect
                j += wc;
                continue;
            }
        }
        out_words.extend_from_slice(&words[j..j + wc]);
        j += wc;
    }
    out_words[3] = next_id;
    let mut out_bytes = Vec::with_capacity(out_words.len() * 4);
    for w in out_words {
        out_bytes.extend_from_slice(&w.to_le_bytes());
    }
    Some(out_bytes)
}

fn fold_spec_constant_op_spirv(bytes: &[u8]) -> Option<Vec<u8>> {
    if bytes.len() < 20 || bytes.len() % 4 != 0 { return None; }
    let nw = bytes.len() / 4;
    let words: Vec<u32> = (0..nw)
        .map(|i| u32::from_le_bytes([bytes[i*4], bytes[i*4+1], bytes[i*4+2], bytes[i*4+3]]))
        .collect();
    let mut has_spec_op = false;
    {
        let mut k = 5usize;
        while k < nw {
            let w = words[k];
            let wc = (w >> 16) as usize;
            let op = w & 0xFFFF;
            if wc == 0 || k + wc > nw { break; }
            if op == 52 { has_spec_op = true; break; }
            k += wc;
        }
    }
    if !has_spec_op { return None; }

    #[derive(Clone)]
    enum CVal {
        Bool(bool),
        U32(u32),
        VBool(Vec<bool>),
        VU32(Vec<u32>),
        Comp(Vec<CVal>),
    }
    #[derive(Clone)]
    enum CType {
        Bool,
        Int32,
        Vec(u32, usize),
        Arr(u32, usize),
        Struct(Vec<u32>),
    }
    let mut bool_ty: Option<u32> = None;
    let mut int32_tys: std::collections::HashSet<u32> = std::collections::HashSet::new();
    let mut vec_tys: std::collections::HashMap<u32, (u32, usize)> = std::collections::HashMap::new();
    let mut c_tys: std::collections::HashMap<u32, CType> = std::collections::HashMap::new();
    let mut vals: std::collections::HashMap<u32, CVal> = std::collections::HashMap::new();
    let mut next_id = words[3].max(1);
    let mut out_words: Vec<u32> = Vec::with_capacity(nw + 64);
    out_words.extend_from_slice(&words[..5]);
    let mut any_folded = false;

    fn zero_cval(ty: u32, c_tys: &std::collections::HashMap<u32, CType>) -> Option<CVal> {
        match c_tys.get(&ty)? {
            CType::Bool => Some(CVal::Bool(false)),
            CType::Int32 => Some(CVal::U32(0)),
            CType::Vec(et, n) => match c_tys.get(et)? {
                CType::Bool => Some(CVal::VBool(vec![false; *n])),
                CType::Int32 => Some(CVal::VU32(vec![0; *n])),
                _ => None,
            },
            CType::Arr(et, n) => {
                let z = zero_cval(*et, c_tys)?;
                Some(CVal::Comp(vec![z; *n]))
            }
            CType::Struct(ms) => {
                let mut v = Vec::with_capacity(ms.len());
                for &m in ms { v.push(zero_cval(m, c_tys)?); }
                Some(CVal::Comp(v))
            }
        }
    }
    fn extract_cval(cv: &CVal, idxs: &[u32]) -> Option<CVal> {
        if idxs.is_empty() { return Some(cv.clone()); }
        let idx = idxs[0] as usize;
        match cv {
            CVal::VBool(v) if idxs.len() == 1 => v.get(idx).copied().map(CVal::Bool),
            CVal::VU32(v) if idxs.len() == 1 => v.get(idx).copied().map(CVal::U32),
            CVal::Comp(v) => extract_cval(v.get(idx)?, &idxs[1..]),
            _ => None,
        }
    }
    fn insert_cval(comp: &CVal, obj: &CVal, idxs: &[u32]) -> Option<CVal> {
        if idxs.is_empty() { return Some(obj.clone()); }
        let idx = idxs[0] as usize;
        match comp {
            CVal::VBool(v) if idxs.len() == 1 && idx < v.len() => {
                if let CVal::Bool(b) = obj {
                    let mut nv = v.clone(); nv[idx] = *b; Some(CVal::VBool(nv))
                } else { None }
            }
            CVal::VU32(v) if idxs.len() == 1 && idx < v.len() => {
                if let CVal::U32(u) = obj {
                    let mut nv = v.clone(); nv[idx] = *u; Some(CVal::VU32(nv))
                } else { None }
            }
            CVal::Comp(v) if idx < v.len() => {
                let mut nv = v.clone();
                nv[idx] = insert_cval(&v[idx], obj, &idxs[1..])?;
                Some(CVal::Comp(nv))
            }
            _ => None,
        }
    }
    fn emit_cval(
        out_words: &mut Vec<u32>,
        next_id: &mut u32,
        ty: u32,
        res: u32,
        cv: &CVal,
        c_tys: &std::collections::HashMap<u32, CType>,
    ) -> bool {
        match cv {
            CVal::Bool(true) => {
                out_words.push((3u32 << 16) | 41u32);
                out_words.push(ty); out_words.push(res);
                true
            }
            CVal::Bool(false) => {
                out_words.push((3u32 << 16) | 42u32);
                out_words.push(ty); out_words.push(res);
                true
            }
            CVal::U32(v) => {
                out_words.push((4u32 << 16) | 43u32);
                out_words.push(ty); out_words.push(res); out_words.push(*v);
                true
            }
            CVal::VBool(vb) => {
                if let Some(&CType::Vec(et, _)) = c_tys.get(&ty) {
                    let mut cids = Vec::with_capacity(vb.len());
                    for &b in vb {
                        let cid = *next_id; *next_id += 1;
                        out_words.push((3u32 << 16) | if b { 41u32 } else { 42u32 });
                        out_words.push(et); out_words.push(cid);
                        cids.push(cid);
                    }
                    out_words.push((((3 + cids.len()) as u32) << 16) | 44u32);
                    out_words.push(ty); out_words.push(res);
                    out_words.extend_from_slice(&cids);
                    true
                } else { false }
            }
            CVal::VU32(vu) => {
                if let Some(&CType::Vec(et, _)) = c_tys.get(&ty) {
                    let mut cids = Vec::with_capacity(vu.len());
                    for &v in vu {
                        let cid = *next_id; *next_id += 1;
                        out_words.push((4u32 << 16) | 43u32);
                        out_words.push(et); out_words.push(cid); out_words.push(v);
                        cids.push(cid);
                    }
                    out_words.push((((3 + cids.len()) as u32) << 16) | 44u32);
                    out_words.push(ty); out_words.push(res);
                    out_words.extend_from_slice(&cids);
                    true
                } else { false }
            }
            CVal::Comp(elems) => {
                let child_tys: Vec<u32> = match c_tys.get(&ty) {
                    Some(CType::Arr(et, n)) if *n == elems.len() => vec![*et; *n],
                    Some(CType::Struct(ms)) if ms.len() == elems.len() => ms.clone(),
                    _ => return false,
                };
                let mut cids = Vec::with_capacity(elems.len());
                for (elem, ety) in elems.iter().zip(child_tys.iter()) {
                    let cid = *next_id; *next_id += 1;
                    if !emit_cval(out_words, next_id, *ety, cid, elem, c_tys) { return false; }
                    cids.push(cid);
                }
                out_words.push((((3 + cids.len()) as u32) << 16) | 44u32);
                out_words.push(ty); out_words.push(res);
                out_words.extend_from_slice(&cids);
                true
            }
        }
    }

    let eval_u32_un = |sub: u32, a: u32| -> Option<u32> {
        match sub {
            126 => Some(0u32.wrapping_sub(a)), // OpSNegate
            200 => Some(!a),                   // OpNot
            113 | 114 => Some(a),              // OpUConvert / OpSConvert (32->32)
            _ => None,
        }
    };
    let eval_u32_bin = |sub: u32, a: u32, b: u32| -> Option<u32> {
        match sub {
            128 => Some(a.wrapping_add(b)),
            130 => Some(a.wrapping_sub(b)),
            132 => Some(a.wrapping_mul(b)),
            134 => if b != 0 { Some(a / b) } else { Some(0) },
            135 => {
                let (sa, sb) = (a as i32, b as i32);
                if sb != 0 { Some(sa.wrapping_div(sb) as u32) } else { Some(0) }
            }
            137 => if b != 0 { Some(a % b) } else { Some(0) },
            138 => {
                let (sa, sb) = (a as i32, b as i32);
                if sb != 0 { Some(sa.wrapping_rem(sb) as u32) } else { Some(0) }
            }
            139 => {
                let (sa, sb) = (a as i32, b as i32);
                if sb != 0 {
                    let r = sa.wrapping_rem(sb);
                    let m = if r != 0 && (r ^ sb) < 0 { r.wrapping_add(sb) } else { r };
                    Some(m as u32)
                } else { Some(0) }
            }
            194 => Some(a.wrapping_shr(b & 31)),
            195 => Some(((a as i32).wrapping_shr(b & 31)) as u32),
            196 => Some(a.wrapping_shl(b & 31)),
            197 => Some(a | b),
            198 => Some(a ^ b),
            199 => Some(a & b),
            _ => None,
        }
    };
    let eval_u32_cmp = |sub: u32, a: u32, b: u32| -> Option<bool> {
        match sub {
            170 => Some(a == b),
            171 => Some(a != b),
            172 => Some(a > b),
            173 => Some((a as i32) > (b as i32)),
            174 => Some(a >= b),
            175 => Some((a as i32) >= (b as i32)),
            176 => Some(a < b),
            177 => Some((a as i32) < (b as i32)),
            178 => Some(a <= b),
            179 => Some((a as i32) <= (b as i32)),
            _ => None,
        }
    };
    let eval_bool_bin = |sub: u32, a: bool, b: bool| -> Option<bool> {
        match sub {
            164 => Some(a == b),
            165 => Some(a != b),
            166 => Some(a || b),
            167 => Some(a && b),
            _ => None,
        }
    };

    let mut i = 5usize;
    while i < nw {
        let w = words[i];
        let wc = (w >> 16) as usize;
        let op = w & 0xFFFF;
        if wc == 0 || i + wc > nw {
            out_words.extend_from_slice(&words[i..]);
            break;
        }
        match op {
            20 if wc == 2 => { bool_ty = Some(words[i + 1]); c_tys.insert(words[i + 1], CType::Bool); }
            21 if wc == 4 && words[i + 2] == 32 => { int32_tys.insert(words[i + 1]); c_tys.insert(words[i + 1], CType::Int32); }
            23 if wc == 4 => {
                vec_tys.insert(words[i + 1], (words[i + 2], words[i + 3] as usize));
                c_tys.insert(words[i + 1], CType::Vec(words[i + 2], words[i + 3] as usize));
            }
            24 if wc == 4 => { // OpTypeMatrix %id %col_ty %cols
                c_tys.insert(words[i + 1], CType::Arr(words[i + 2], words[i + 3] as usize));
            }
            28 if wc == 4 => { // OpTypeArray %id %elem_ty %len_const
                if let Some(CVal::U32(n)) = vals.get(&words[i + 3]) {
                    c_tys.insert(words[i + 1], CType::Arr(words[i + 2], *n as usize));
                }
            }
            30 if wc >= 2 => { // OpTypeStruct %id %m0 %m1 ...
                c_tys.insert(words[i + 1], CType::Struct(words[i + 2..i + wc].to_vec()));
            }
            41 | 48 if wc == 3 => { vals.insert(words[i + 2], CVal::Bool(true)); }
            42 | 49 if wc == 3 => { vals.insert(words[i + 2], CVal::Bool(false)); }
            43 | 50 if wc == 4 && int32_tys.contains(&words[i + 1]) => {
                vals.insert(words[i + 2], CVal::U32(words[i + 3]));
            }
            46 | 1 if wc == 3 => { // OpConstantNull(46) / OpUndef(1)
                let ty = words[i + 1];
                let id = words[i + 2];
                if let Some(z) = zero_cval(ty, &c_tys) { vals.insert(id, z); }
            }
            44 | 51 if wc >= 4 => {
                let ty = words[i + 1];
                let id = words[i + 2];
                if let Some(&(et, n)) = vec_tys.get(&ty) {
                    if wc == 3 + n {
                        if Some(et) == bool_ty {
                            let mut v = Vec::with_capacity(n);
                            for k in 0..n {
                                if let Some(CVal::Bool(b)) = vals.get(&words[i + 3 + k]) { v.push(*b); }
                            }
                            if v.len() == n { vals.insert(id, CVal::VBool(v)); }
                        } else if int32_tys.contains(&et) {
                            let mut v = Vec::with_capacity(n);
                            for k in 0..n {
                                if let Some(CVal::U32(u)) = vals.get(&words[i + 3 + k]) { v.push(*u); }
                            }
                            if v.len() == n { vals.insert(id, CVal::VU32(v)); }
                        }
                    }
                } else {
                    let n = wc - 3;
                    let mut v = Vec::with_capacity(n);
                    for k in 0..n {
                        if let Some(cv) = vals.get(&words[i + 3 + k]) { v.push(cv.clone()); }
                    }
                    if v.len() == n { vals.insert(id, CVal::Comp(v)); }
                }
            }
            52 if wc >= 5 => { // OpSpecConstantOp %ty %res <sub_op> %a [%b [%c ...]]
                let ty = words[i + 1];
                let res = words[i + 2];
                let sub = words[i + 3];
                let ops = &words[i + 4..i + wc];
                let folded: Option<CVal> = if sub == 79 && ops.len() >= 3 {
                    // OpVectorShuffle %v1 %v2 c0 c1 ...
                    match (vals.get(&ops[0]), vals.get(&ops[1])) {
                        (Some(CVal::VU32(v1)), Some(CVal::VU32(v2))) => {
                            let n1 = v1.len();
                            let out: Vec<u32> = ops[2..].iter().map(|&idx| {
                                let k = idx as usize;
                                if k < n1 { v1[k] } else if k < n1 + v2.len() { v2[k - n1] } else { 0 }
                            }).collect();
                            Some(CVal::VU32(out))
                        }
                        (Some(CVal::VBool(v1)), Some(CVal::VBool(v2))) => {
                            let n1 = v1.len();
                            let out: Vec<bool> = ops[2..].iter().map(|&idx| {
                                let k = idx as usize;
                                if k < n1 { v1[k] } else if k < n1 + v2.len() { v2[k - n1] } else { false }
                            }).collect();
                            Some(CVal::VBool(out))
                        }
                        _ => None,
                    }
                } else if sub == 81 && ops.len() >= 2 {
                    // OpCompositeExtract %comp idx0 [idx1 ...]
                    vals.get(&ops[0]).and_then(|c| extract_cval(c, &ops[1..]))
                } else if sub == 82 && ops.len() >= 3 {
                    // OpCompositeInsert %obj %comp idx0 [idx1 ...]
                    match (vals.get(&ops[0]), vals.get(&ops[1])) {
                        (Some(obj), Some(comp)) => insert_cval(comp, obj, &ops[2..]),
                        _ => None,
                    }
                } else {
                    match ops.len() {
                        1 => match vals.get(&ops[0]) {
                            Some(CVal::Bool(b)) if sub == 168 => Some(CVal::Bool(!b)),
                            Some(CVal::VBool(vb)) if sub == 168 => Some(CVal::VBool(vb.iter().map(|&b| !b).collect())),
                            Some(CVal::U32(a)) => eval_u32_un(sub, *a).map(CVal::U32),
                            Some(CVal::VU32(va)) => va.iter().map(|&a| eval_u32_un(sub, a)).collect::<Option<Vec<_>>>().map(CVal::VU32),
                            _ => None,
                        },
                        2 => match (vals.get(&ops[0]), vals.get(&ops[1])) {
                            (Some(CVal::Bool(a)), Some(CVal::Bool(b))) => eval_bool_bin(sub, *a, *b).map(CVal::Bool),
                            (Some(CVal::VBool(va)), Some(CVal::VBool(vb))) if va.len() == vb.len() => {
                                va.iter().zip(vb.iter()).map(|(&a, &b)| eval_bool_bin(sub, a, b)).collect::<Option<Vec<_>>>().map(CVal::VBool)
                            }
                            (Some(CVal::U32(a)), Some(CVal::U32(b))) => {
                                eval_u32_bin(sub, *a, *b).map(CVal::U32).or_else(|| eval_u32_cmp(sub, *a, *b).map(CVal::Bool))
                            }
                            (Some(CVal::VU32(va)), Some(CVal::VU32(vb))) if va.len() == vb.len() => {
                                va.iter().zip(vb.iter()).map(|(&a, &b)| eval_u32_bin(sub, a, b)).collect::<Option<Vec<_>>>().map(CVal::VU32)
                                    .or_else(|| va.iter().zip(vb.iter()).map(|(&a, &b)| eval_u32_cmp(sub, a, b)).collect::<Option<Vec<_>>>().map(CVal::VBool))
                            }
                            _ => None,
                        },
                        3 if sub == 169 => match (vals.get(&ops[0]), vals.get(&ops[1]), vals.get(&ops[2])) {
                            (Some(CVal::Bool(c)), Some(CVal::Bool(t)), Some(CVal::Bool(f))) => Some(CVal::Bool(if *c { *t } else { *f })),
                            (Some(CVal::Bool(c)), Some(CVal::U32(t)), Some(CVal::U32(f))) => Some(CVal::U32(if *c { *t } else { *f })),
                            (Some(CVal::Bool(c)), Some(CVal::VU32(t)), Some(CVal::VU32(f))) => Some(CVal::VU32(if *c { t.clone() } else { f.clone() })),
                            (Some(CVal::VBool(vc)), Some(CVal::VU32(vt)), Some(CVal::VU32(vf))) if vc.len() == vt.len() && vc.len() == vf.len() => {
                                Some(CVal::VU32(vc.iter().enumerate().map(|(k, &c)| if c { vt[k] } else { vf[k] }).collect()))
                            }
                            (Some(CVal::VBool(vc)), Some(CVal::VBool(vt)), Some(CVal::VBool(vf))) if vc.len() == vt.len() && vc.len() == vf.len() => {
                                Some(CVal::VBool(vc.iter().enumerate().map(|(k, &c)| if c { vt[k] } else { vf[k] }).collect()))
                            }
                            _ => None,
                        },
                        _ => None,
                    }
                };
                if let Some(cv) = folded {
                    let saved_len = out_words.len();
                    if emit_cval(&mut out_words, &mut next_id, ty, res, &cv, &c_tys) {
                        any_folded = true;
                        vals.insert(res, cv);
                        i += wc;
                        continue;
                    } else {
                        out_words.truncate(saved_len);
                    }
                }
            }
            _ => {}
        }
        out_words.extend_from_slice(&words[i..i + wc]);
        i += wc;
    }
    if !any_folded { return None; }
    out_words[3] = next_id;
    let mut out_bytes = Vec::with_capacity(out_words.len() * 4);
    for w in out_words {
        out_bytes.extend_from_slice(&w.to_le_bytes());
    }
    Some(out_bytes)
}

fn strip_unreachable_blocks_spirv(bytes: &[u8]) -> Option<Vec<u8>> {
    if bytes.len() < 20 || bytes.len() % 4 != 0 { return None; }
    let nw = bytes.len() / 4;
    let words: Vec<u32> = (0..nw)
        .map(|i| u32::from_le_bytes([bytes[i*4], bytes[i*4+1], bytes[i*4+2], bytes[i*4+3]]))
        .collect();
    // Scan each function's basic blocks and drop any block unreachable from the function entry block.
    let mut dead_ranges: Vec<(usize, usize)> = Vec::new();
    let mut dead_labels: std::collections::HashSet<u32> = std::collections::HashSet::new();
    let mut i = 5usize;
    while i < nw {
        let w = words[i];
        let wc = (w >> 16) as usize;
        let op = w & 0xFFFF;
        if wc == 0 || i + wc > nw { break; }
        if op == 54 { // OpFunction
            let mut blocks: Vec<(u32, usize, usize, Vec<u32>)> = Vec::new(); // (label, start, end, targets)
            let mut k = i + wc;
            let mut cur_label: Option<(u32, usize, Vec<u32>)> = None;
            while k < nw {
                let kw = words[k];
                let kwc = (kw >> 16) as usize;
                let kop = kw & 0xFFFF;
                if kwc == 0 || k + kwc > nw { break; }
                if kop == 56 { // OpFunctionEnd
                    if let Some((lbl, st, tgs)) = cur_label.take() {
                        blocks.push((lbl, st, k, tgs));
                    }
                    k += kwc;
                    break;
                }
                if kop == 248 && kwc == 2 { // OpLabel
                    if let Some((lbl, st, tgs)) = cur_label.take() {
                        blocks.push((lbl, st, k, tgs));
                    }
                    cur_label = Some((words[k + 1], k, Vec::new()));
                } else if let Some((_, _, ref mut tgs)) = cur_label {
                    match kop {
                        246 if kwc >= 3 => { tgs.push(words[k + 1]); tgs.push(words[k + 2]); } // OpLoopMerge
                        247 if kwc >= 2 => { tgs.push(words[k + 1]); } // OpSelectionMerge
                        249 if kwc == 2 => { tgs.push(words[k + 1]); } // OpBranch
                        250 if kwc >= 4 => { tgs.push(words[k + 2]); tgs.push(words[k + 3]); } // OpBranchConditional
                        251 if kwc >= 3 => { // OpSwitch %sel %default lit0 lbl0 ...
                            tgs.push(words[k + 2]);
                            let mut s = 4usize;
                            while s < kwc {
                                tgs.push(words[k + s]);
                                s += 2;
                            }
                        }
                        _ => {}
                    }
                }
                k += kwc;
            }
            if blocks.len() > 1 {
                let mut adj: std::collections::HashMap<u32, &[u32]> = std::collections::HashMap::new();
                for (lbl, _, _, tgs) in &blocks {
                    adj.insert(*lbl, tgs.as_slice());
                }
                let mut reachable: std::collections::HashSet<u32> = std::collections::HashSet::new();
                let mut stack = vec![blocks[0].0];
                reachable.insert(blocks[0].0);
                while let Some(u) = stack.pop() {
                    if let Some(&tgs) = adj.get(&u) {
                        for &v in tgs {
                            if reachable.insert(v) {
                                stack.push(v);
                            }
                        }
                    }
                }
                for (lbl, st, en, _) in &blocks {
                    if !reachable.contains(lbl) {
                        dead_ranges.push((*st, *en));
                        dead_labels.insert(*lbl);
                    }
                }
            }
            i = k;
            continue;
        }
        i += wc;
    }
    if dead_ranges.is_empty() { return None; }
    dead_ranges.sort_by_key(|r| r.0);

    let mut out_words: Vec<u32> = Vec::with_capacity(nw);
    out_words.extend_from_slice(&words[..5]);
    let mut dr_idx = 0usize;
    let mut j = 5usize;
    while j < nw {
        if dr_idx < dead_ranges.len() && j >= dead_ranges[dr_idx].0 {
            j = dead_ranges[dr_idx].1;
            dr_idx += 1;
            continue;
        }
        let w = words[j];
        let wc = (w >> 16) as usize;
        let op = w & 0xFFFF;
        if wc == 0 || j + wc > nw {
            out_words.extend_from_slice(&words[j..]);
            break;
        }
        if op == 245 && wc >= 5 { // OpPhi %ty %res (val, lbl)...
            let mut kept: Vec<u32> = Vec::with_capacity(wc);
            let mut p = 3usize;
            let mut dropped_any = false;
            while p + 1 < wc {
                let val = words[j + p];
                let lbl = words[j + p + 1];
                if dead_labels.contains(&lbl) {
                    dropped_any = true;
                } else {
                    kept.push(val);
                    kept.push(lbl);
                }
                p += 2;
            }
            if dropped_any && !kept.is_empty() {
                let new_wc = (3 + kept.len()) as u32;
                out_words.push((new_wc << 16) | 245u32);
                out_words.push(words[j + 1]);
                out_words.push(words[j + 2]);
                out_words.extend_from_slice(&kept);
                j += wc;
                continue;
            }
        }
        out_words.extend_from_slice(&words[j..j + wc]);
        j += wc;
    }
    let mut out_bytes = Vec::with_capacity(out_words.len() * 4);
    for w in out_words {
        out_bytes.extend_from_slice(&w.to_le_bytes());
    }
    Some(out_bytes)
}

fn lower_unsigned_snegate_spirv(bytes: &[u8]) -> Option<Vec<u8>> {
    if bytes.len() < 20 || bytes.len() % 4 != 0 { return None; }
    let nw = bytes.len() / 4;
    let words: Vec<u32> = (0..nw)
        .map(|i| u32::from_le_bytes([bytes[i*4], bytes[i*4+1], bytes[i*4+2], bytes[i*4+3]]))
        .collect();
    let mut unsigned_tys: std::collections::HashSet<u32> = std::collections::HashSet::new();
    let mut first_fn_word = nw;
    let mut needed_tys: Vec<u32> = Vec::new();
    let mut i = 5usize;
    while i < nw {
        let w = words[i];
        let wc = (w >> 16) as usize;
        let op = w & 0xFFFF;
        if wc == 0 || i + wc > nw { break; }
        match op {
            21 if wc == 4 && words[i + 3] == 0 => { unsigned_tys.insert(words[i + 1]); } // OpTypeInt unsigned
            23 if wc == 4 && unsigned_tys.contains(&words[i + 2]) => { unsigned_tys.insert(words[i + 1]); } // OpTypeVector of unsigned
            54 if first_fn_word == nw => { first_fn_word = i; }
            126 if wc == 4 && unsigned_tys.contains(&words[i + 1]) => { // OpSNegate on unsigned type
                let ty = words[i + 1];
                if !needed_tys.contains(&ty) { needed_tys.push(ty); }
            }
            _ => {}
        }
        i += wc;
    }
    if needed_tys.is_empty() || first_fn_word == nw { return None; }

    let mut next_id = words[3].max(1);
    let mut alloc_id = || -> u32 { let id = next_id; next_id += 1; id };
    let mut decl_words: Vec<u32> = Vec::new();
    let mut zero_consts: std::collections::HashMap<u32, u32> = std::collections::HashMap::new();
    for &ty in &needed_tys {
        let zid = alloc_id();
        decl_words.push((3u32 << 16) | 46u32); // OpConstantNull %ty %zid
        decl_words.push(ty); decl_words.push(zid);
        zero_consts.insert(ty, zid);
    }

    let mut out_words: Vec<u32> = Vec::with_capacity(nw + decl_words.len() + 32);
    out_words.extend_from_slice(&words[..5]);
    let mut j = 5usize;
    let mut decls_emitted = false;
    while j < nw {
        if !decls_emitted && j >= first_fn_word {
            decls_emitted = true;
            out_words.extend_from_slice(&decl_words);
        }
        let w = words[j];
        let wc = (w >> 16) as usize;
        let op = w & 0xFFFF;
        if wc == 0 || j + wc > nw {
            out_words.extend_from_slice(&words[j..]);
            break;
        }
        if op == 126 && wc == 4 {
            let ty = words[j + 1];
            if let Some(&zid) = zero_consts.get(&ty) {
                let res = words[j + 2];
                let x = words[j + 3];
                // OpISub %ty %res %zid %x  (0u - x)
                out_words.push((5u32 << 16) | 130u32);
                out_words.push(ty); out_words.push(res); out_words.push(zid); out_words.push(x);
                j += wc;
                continue;
            }
        }
        out_words.extend_from_slice(&words[j..j + wc]);
        j += wc;
    }
    out_words[3] = next_id;
    let mut out_bytes = Vec::with_capacity(out_words.len() * 4);
    for w in out_words {
        out_bytes.extend_from_slice(&w.to_le_bytes());
    }
    Some(out_bytes)
}

/// Lower Vulkan `SubpassData` input attachments (`OpTypeImage Dim=6`, `OpImageRead`) into
/// standard `2D` sampled/multisampled textures (`Dim=1`, `Sampled=1`) with `OpImageFetch`
/// offset by `ivec2(gl_FragCoord.xy)`. Naga's SPIR-V frontend rejects `UnsupportedImageDim(6)`.
fn lower_subpass_data_spirv(spv_bytes: &[u8]) -> Option<Vec<u8>> {
    if spv_bytes.len() < 20 || spv_bytes.len() % 4 != 0 {
        return None;
    }
    let words: Vec<u32> = spv_bytes
        .chunks_exact(4)
        .map(|c| u32::from_le_bytes([c[0], c[1], c[2], c[3]]))
        .collect();
    if words[0] != 0x07230203 {
        return None;
    }
    let mut subpass_img_tys: HashMap<u32, bool> = HashMap::new(); // img_ty_id -> is_ms
    let mut f32_ty: Option<u32> = None;
    let mut i32_ty: Option<u32> = None;
    let mut vec2f_ty: Option<u32> = None;
    let mut vec4f_ty: Option<u32> = None;
    let mut vec2i_ty: Option<u32> = None;
    let mut builtin_fragcoord_var: Option<u32> = None;
    let mut val_type: HashMap<u32, u32> = HashMap::new(); // result_id -> type_id
    let mut next_id = words[3];
    let mut i = 5usize;
    while i < words.len() {
        let wc = (words[i] >> 16) as usize;
        let op = words[i] & 0xffff;
        if wc == 0 || i + wc > words.len() {
            return None;
        }
        match op {
            21 if wc >= 4 && words[i + 2] == 32 && words[i + 3] == 1 => {
                if i32_ty.is_none() { i32_ty = Some(words[i + 1]); }
            }
            22 if wc >= 3 && words[i + 2] == 32 => {
                if f32_ty.is_none() { f32_ty = Some(words[i + 1]); }
            }
            23 if wc >= 4 => {
                if Some(words[i + 2]) == f32_ty && words[i + 3] == 2 && vec2f_ty.is_none() {
                    vec2f_ty = Some(words[i + 1]);
                }
                if Some(words[i + 2]) == f32_ty && words[i + 3] == 4 && vec4f_ty.is_none() {
                    vec4f_ty = Some(words[i + 1]);
                }
                if Some(words[i + 2]) == i32_ty && words[i + 3] == 2 && vec2i_ty.is_none() {
                    vec2i_ty = Some(words[i + 1]);
                }
            }
            25 if wc >= 9 && words[i + 3] == 6 => {
                // OpTypeImage: Dim == 6 (SubpassData)
                let is_ms = words[i + 6] != 0;
                subpass_img_tys.insert(words[i + 1], is_ms);
            }
            71 if wc >= 4 && words[i + 2] == 11 && words[i + 3] == 15 => {
                // OpDecorate %var BuiltIn FragCoord
                builtin_fragcoord_var = Some(words[i + 1]);
            }
            61 if wc >= 4 => {
                // OpLoad %res_ty %res_id %ptr
                val_type.insert(words[i + 2], words[i + 1]);
            }
            _ => {}
        }
        i += wc;
    }
    if subpass_img_tys.is_empty() {
        return None;
    }
    let mut extra_types: Vec<u32> = Vec::new();
    let mut extra_decs: Vec<u32> = Vec::new();
    let f32_id = match f32_ty {
        Some(id) => id,
        None => {
            let id = next_id; next_id += 1;
            extra_types.extend_from_slice(&[(3 << 16) | 22, id, 32]);
            id
        }
    };
    let i32_id = match i32_ty {
        Some(id) => id,
        None => {
            let id = next_id; next_id += 1;
            extra_types.extend_from_slice(&[(4 << 16) | 21, id, 32, 1]);
            id
        }
    };
    let vec2f_id = match vec2f_ty {
        Some(id) => id,
        None => {
            let id = next_id; next_id += 1;
            extra_types.extend_from_slice(&[(4 << 16) | 23, id, f32_id, 2]);
            id
        }
    };
    let vec4f_id = match vec4f_ty {
        Some(id) => id,
        None => {
            let id = next_id; next_id += 1;
            extra_types.extend_from_slice(&[(4 << 16) | 23, id, f32_id, 4]);
            id
        }
    };
    let vec2i_id = match vec2i_ty {
        Some(id) => id,
        None => {
            let id = next_id; next_id += 1;
            extra_types.extend_from_slice(&[(4 << 16) | 23, id, i32_id, 2]);
            id
        }
    };
    let zero_i32_id = next_id; next_id += 1;
    extra_types.extend_from_slice(&[(4 << 16) | 43, i32_id, zero_i32_id, 0]);
    let mut add_fc_to_ep = false;
    let fc_var_id = match builtin_fragcoord_var {
        Some(id) => id,
        None => {
            let ptr_id = next_id; next_id += 1;
            let var_id = next_id; next_id += 1;
            extra_types.extend_from_slice(&[(4 << 16) | 32, ptr_id, 1, vec4f_id]); // OpTypePointer Input vec4f
            extra_types.extend_from_slice(&[(4 << 16) | 59, ptr_id, var_id, 1]);   // OpVariable Input
            extra_decs.extend_from_slice(&[(4 << 16) | 71, var_id, 11, 15]);       // OpDecorate BuiltIn FragCoord
            add_fc_to_ep = true;
            var_id
        }
    };
    let mut out_words: Vec<u32> = Vec::with_capacity(words.len() + 64);
    out_words.extend_from_slice(&words[..5]);
    let mut inserted_decs = false;
    let mut inserted_types = false;
    let mut j = 5usize;
    while j < words.len() {
        let wc = (words[j] >> 16) as usize;
        let op = words[j] & 0xffff;
        if op == 17 && wc >= 2 && words[j + 1] == 40 {
            // Strip OpCapability InputAttachment
            j += wc;
            continue;
        }
        if op == 71 && wc >= 3 && words[j + 2] == 43 {
            // Strip OpDecorate InputAttachmentIndex
            j += wc;
            continue;
        }
        if !inserted_decs && matches!(op, 19..=39 | 41..=54 | 59) {
            out_words.extend_from_slice(&extra_decs);
            inserted_decs = true;
        }
        if !inserted_types && op == 54 {
            // Insert synthesized types/constants/FragCoord var right before first OpFunction
            out_words.extend_from_slice(&extra_types);
            inserted_types = true;
        }
        if op == 15 && add_fc_to_ep && wc >= 4 && words[j + 1] == 4 {
            // Append synthesized FragCoord var to Fragment OpEntryPoint interface
            let mut ep = words[j..j + wc].to_vec();
            ep.push(fc_var_id);
            ep[0] = ((ep.len() as u32) << 16) | 15;
            out_words.extend_from_slice(&ep);
            j += wc;
            continue;
        }
        if op == 25 && wc >= 9 && words[j + 3] == 6 {
            let mut inst = words[j..j + wc].to_vec();
            inst[3] = 1; // Dim::SubpassData(6) -> Dim::2D(1)
            inst[7] = 1; // Sampled=2 -> Sampled=1 (texture_2d / texture_multisampled_2d)
            out_words.extend_from_slice(&inst);
            j += wc;
            continue;
        }
        if op == 98 && wc >= 5 {
            // OpImageRead %res_ty %res_id %img %coord [operands...]
            let img_id = words[j + 3];
            if let Some(&img_ty) = val_type.get(&img_id) {
                if let Some(&is_ms) = subpass_img_tys.get(&img_ty) {
                    let res_ty = words[j + 1];
                    let res_id = words[j + 2];
                    let coord_id = words[j + 4];
                    let extra_ops = &words[j + 5..j + wc];
                    let fc_val = next_id; next_id += 1;
                    let fc_xy = next_id; next_id += 1;
                    let fc_ixy = next_id; next_id += 1;
                    let abs_c = next_id; next_id += 1;
                    out_words.extend_from_slice(&[(4 << 16) | 61, vec4f_id, fc_val, fc_var_id]);
                    out_words.extend_from_slice(&[(7 << 16) | 79, vec2f_id, fc_xy, fc_val, fc_val, 0, 1]);
                    out_words.extend_from_slice(&[(4 << 16) | 110, vec2i_id, fc_ixy, fc_xy]);
                    out_words.extend_from_slice(&[(5 << 16) | 128, vec2i_id, abs_c, fc_ixy, coord_id]);
                    if extra_ops.is_empty() && !is_ms {
                        out_words.extend_from_slice(&[(7 << 16) | 95, res_ty, res_id, img_id, abs_c, 2, zero_i32_id]);
                    } else {
                        let new_wc = (5 + extra_ops.len()) as u32;
                        out_words.extend_from_slice(&[(new_wc << 16) | 95, res_ty, res_id, img_id, abs_c]);
                        out_words.extend_from_slice(extra_ops);
                    }
                    j += wc;
                    continue;
                }
            }
        }
        out_words.extend_from_slice(&words[j..j + wc]);
        j += wc;
    }
    out_words[3] = next_id;
    let mut out_bytes = Vec::with_capacity(out_words.len() * 4);
    for w in out_words {
        out_bytes.extend_from_slice(&w.to_le_bytes());
    }
    Some(out_bytes)
}

/// In SPIR-V `GLSL.std.450`, `FindUMsb` (75) and `FindSMsb` (74) accept either signed or unsigned
/// 32-bit integer operands/results, whereas WGSL `firstLeadingBit()` determines signedness purely
/// from the argument type. Wrap signed `FindUMsb` in `bitcast<u32>` / `bitcast<i32>` (and unsigned
/// `FindSMsb` in `bitcast<i32>` / `bitcast<u32>`) so Naga emits the exact right WGSL signedness.
fn lower_find_msb_sign_spirv(spv_bytes: &[u8]) -> Option<Vec<u8>> {
    if spv_bytes.len() < 20 || spv_bytes.len() % 4 != 0 {
        return None;
    }
    let words: Vec<u32> = spv_bytes
        .chunks_exact(4)
        .map(|c| u32::from_le_bytes([c[0], c[1], c[2], c[3]]))
        .collect();
    if words[0] != 0x07230203 {
        return None;
    }
    let mut i32_ty: Option<u32> = None;
    let mut u32_ty: Option<u32> = None;
    let mut int_tys: HashMap<u32, (u32, bool)> = HashMap::new(); // ty_id -> (width_comps: 1|2|3|4, is_signed)
    let mut vec_by_shape: HashMap<(u32, bool), u32> = HashMap::new();
    let mut glsl_sets: std::collections::HashSet<u32> = std::collections::HashSet::new();
    let mut needs_fix = false;
    let mut next_id = words[3];
    let mut i = 5usize;
    while i < words.len() {
        let wc = (words[i] >> 16) as usize;
        let op = words[i] & 0xffff;
        if wc == 0 || i + wc > words.len() {
            return None;
        }
        match op {
            11 if wc >= 3 => {
                // OpExtInstImport %id "GLSL.std.450"
                let mut name = Vec::new();
                for &w in &words[i + 2..i + wc] {
                    for b in w.to_le_bytes() {
                        if b == 0 { break; }
                        name.push(b);
                    }
                }
                if name == b"GLSL.std.450" {
                    glsl_sets.insert(words[i + 1]);
                }
            }
            21 if wc >= 4 && words[i + 2] == 32 => {
                let signed = words[i + 3] != 0;
                if signed { if i32_ty.is_none() { i32_ty = Some(words[i + 1]); } }
                else { if u32_ty.is_none() { u32_ty = Some(words[i + 1]); } }
                int_tys.insert(words[i + 1], (1, signed));
                vec_by_shape.entry((1, signed)).or_insert(words[i + 1]);
            }
            23 if wc >= 4 => {
                if let Some(&(1, signed)) = int_tys.get(&words[i + 2]) {
                    let comps = words[i + 3];
                    int_tys.insert(words[i + 1], (comps, signed));
                    vec_by_shape.entry((comps, signed)).or_insert(words[i + 1]);
                }
            }
            12 if wc >= 6 && glsl_sets.contains(&words[i + 3]) => {
                let ext_op = words[i + 4];
                if let Some(&(_, is_signed)) = int_tys.get(&words[i + 1]) {
                    if (ext_op == 75 && is_signed) || (ext_op == 74 && !is_signed) {
                        needs_fix = true;
                    }
                }
            }
            _ => {}
        }
        i += wc;
    }
    if !needs_fix {
        return None;
    }
    let mut extra_types: Vec<u32> = Vec::new();
    let get_scalar = |signed: bool, i32_t: &mut Option<u32>, u32_t: &mut Option<u32>, extra: &mut Vec<u32>, nid: &mut u32| -> u32 {
        let slot = if signed { i32_t } else { u32_t };
        if let Some(id) = *slot {
            id
        } else {
            let id = *nid; *nid += 1;
            extra.extend_from_slice(&[(4 << 16) | 21, id, 32, if signed { 1 } else { 0 }]);
            *slot = Some(id);
            id
        }
    };
    let mut get_shape = |comps: u32, signed: bool| -> u32 {
        if let Some(&id) = vec_by_shape.get(&(comps, signed)) {
            return id;
        }
        let sc = get_scalar(signed, &mut i32_ty, &mut u32_ty, &mut extra_types, &mut next_id);
        vec_by_shape.entry((1, signed)).or_insert(sc);
        if comps == 1 {
            return sc;
        }
        let vid = next_id; next_id += 1;
        extra_types.extend_from_slice(&[(4 << 16) | 23, vid, sc, comps]);
        vec_by_shape.insert((comps, signed), vid);
        vid
    };
    // Pre-allocate needed opposite-signed types
    let mut j = 5usize;
    while j < words.len() {
        let wc = (words[j] >> 16) as usize;
        let op = words[j] & 0xffff;
        if op == 12 && wc >= 6 && glsl_sets.contains(&words[j + 3]) {
            let ext_op = words[j + 4];
            if let Some(&(comps, is_signed)) = int_tys.get(&words[j + 1]) {
                if (ext_op == 75 && is_signed) || (ext_op == 74 && !is_signed) {
                    let _ = get_shape(comps, !is_signed);
                }
            }
        }
        j += wc;
    }
    let mut out_words: Vec<u32> = Vec::with_capacity(words.len() + 32);
    out_words.extend_from_slice(&words[..5]);
    let mut inserted_types = false;
    let mut k = 5usize;
    while k < words.len() {
        let wc = (words[k] >> 16) as usize;
        let op = words[k] & 0xffff;
        if !inserted_types && op == 54 {
            out_words.extend_from_slice(&extra_types);
            inserted_types = true;
        }
        if op == 12 && wc >= 6 && glsl_sets.contains(&words[k + 3]) {
            let ext_op = words[k + 4];
            if let Some(&(comps, is_signed)) = int_tys.get(&words[k + 1]) {
                if (ext_op == 75 && is_signed) || (ext_op == 74 && !is_signed) {
                    let res_ty = words[k + 1];
                    let res_id = words[k + 2];
                    let set_id = words[k + 3];
                    let arg_id = words[k + 5];
                    let opp_ty = vec_by_shape[&(comps, !is_signed)];
                    let cast_in = next_id; next_id += 1;
                    let tmp_res = next_id; next_id += 1;
                    // OpBitcast (124) %opp_ty %cast_in %arg_id
                    out_words.extend_from_slice(&[(4 << 16) | 124, opp_ty, cast_in, arg_id]);
                    // OpExtInst (12) %opp_ty %tmp_res %set_id ext_op %cast_in
                    out_words.extend_from_slice(&[(6 << 16) | 12, opp_ty, tmp_res, set_id, ext_op, cast_in]);
                    // OpBitcast (124) %res_ty %res_id %tmp_res
                    out_words.extend_from_slice(&[(4 << 16) | 124, res_ty, res_id, tmp_res]);
                    k += wc;
                    continue;
                }
            }
        }
        out_words.extend_from_slice(&words[k..k + wc]);
        k += wc;
    }
    out_words[3] = next_id;
    let mut out_bytes = Vec::with_capacity(out_words.len() * 4);
    for w in out_words {
        out_bytes.extend_from_slice(&w.to_le_bytes());
    }
    Some(out_bytes)
}

/// Lower std140 `ColMajor matCx2` (`rows == 2`, `cols` in `2..=4`, `MatrixStride = 16`) and
/// `RowMajor mat2xR` (`cols == 2`, `rows` in `2..=4`, `MatrixStride = 16`) struct members into
/// `array<vec4<f32>, N>` (`ArrayStride = 16`) in SPIR-V so Naga v24 does not reject them with
/// `UnsupportedMatrixStride` or `IndexOutOfBounds`.
fn lower_std140_matcx2_spirv(spv_bytes: &[u8]) -> Option<Vec<u8>> {
    use std::collections::HashSet;
    if spv_bytes.len() < 20 || spv_bytes.len() % 4 != 0 {
        return None;
    }
    let words: Vec<u32> = spv_bytes
        .chunks_exact(4)
        .map(|c| u32::from_le_bytes([c[0], c[1], c[2], c[3]]))
        .collect();
    if words[0] != 0x07230203 {
        return None;
    }
    let mut f32_tys: HashSet<u32> = HashSet::new();
    let mut f32_ty: Option<u32> = None;
    let mut vecf_rows: HashMap<u32, u32> = HashMap::new(); // vec_ty -> rows (2..=4)
    let mut mat_info: HashMap<u32, (u32, u32, u32)> = HashMap::new(); // mat_ty -> (col_vec_ty, cols, rows)
    let mut struct_members: HashMap<u32, Vec<u32>> = HashMap::new();
    let mut arr_elem: HashMap<u32, u32> = HashMap::new();
    let mut arr_def: HashMap<u32, (u32, u32, Option<u32>)> = HashMap::new(); // arr_ty -> (op, elem_ty, opt_len_id)
    let mut arr_stride: HashMap<u32, u32> = HashMap::new(); // arr_ty -> ArrayStride
    let mut ptr_info: HashMap<u32, (u32, u32)> = HashMap::new(); // ptr_ty -> (sc, pointee_ty)
    let mut var_ty: HashMap<u32, u32> = HashMap::new(); // var_id -> ptr_ty
    let mut const_u32: HashMap<u32, u32> = HashMap::new();
    let mut mat_stride: HashMap<(u32, u32), u32> = HashMap::new();
    let mut row_major: HashSet<(u32, u32)> = HashSet::new();
    let mut next_id = words[3];
    let mut i = 5usize;
    while i < words.len() {
        let wc = (words[i] >> 16) as usize;
        let op = words[i] & 0xffff;
        if wc == 0 || i + wc > words.len() { return None; }
        match op {
            22 if wc >= 3 && words[i + 2] == 32 => {
                f32_tys.insert(words[i + 1]);
                if f32_ty.is_none() { f32_ty = Some(words[i + 1]); }
            }
            23 if wc >= 4 => {
                if f32_tys.contains(&words[i + 2]) && (2..=4).contains(&words[i + 3]) {
                    vecf_rows.insert(words[i + 1], words[i + 3]);
                }
            }
            24 if wc >= 4 => {
                if let Some(&rows) = vecf_rows.get(&words[i + 2]) {
                    if (2..=4).contains(&words[i + 3]) {
                        mat_info.insert(words[i + 1], (words[i + 2], words[i + 3], rows));
                    }
                }
            }
            28 if wc >= 4 => {
                arr_elem.insert(words[i + 1], words[i + 2]);
                arr_def.insert(words[i + 1], (28, words[i + 2], Some(words[i + 3])));
            }
            29 if wc >= 3 => {
                arr_elem.insert(words[i + 1], words[i + 2]);
                arr_def.insert(words[i + 1], (29, words[i + 2], None));
            }
            30 if wc >= 2 => { struct_members.insert(words[i + 1], words[i + 2..i + wc].to_vec()); }
            32 if wc >= 4 => { ptr_info.insert(words[i + 1], (words[i + 2], words[i + 3])); }
            43 if wc >= 4 => { const_u32.insert(words[i + 2], words[i + 3]); }
            59 if wc >= 4 => { var_ty.insert(words[i + 2], words[i + 1]); }
            71 if wc >= 4 && words[i + 2] == 6 => {
                arr_stride.insert(words[i + 1], words[i + 3]);
            }
            72 if wc >= 4 => {
                let st = words[i + 1];
                let mi = words[i + 2];
                let dec = words[i + 3];
                if dec == 7 && wc >= 5 && (words[i + 4] == 16 || words[i + 4] == 8) { mat_stride.insert((st, mi), words[i + 4]); }
                else if dec == 4 { row_major.insert((st, mi)); }
            }
            _ => {}
        }
        i += wc;
    }
    // Collect (struct_ty, member_idx) -> (mat_ty, col_vec_ty, cols, rows, is_row_major, row_width, outer_arr_chain)
    // where outer_arr_chain is outermost-to-innermost Vec<(op, opt_len_val, opt_stride)>
    let mut patched: HashMap<(u32, u32), (u32, u32, u32, u32, bool, u32, Vec<(u32, Option<u32>, Option<u32>)>)> = HashMap::new();
    for (&(st, mi), &stride) in &mat_stride {
        let is_rm = row_major.contains(&(st, mi));
        if let Some(mems) = struct_members.get(&st) {
            if let Some(&mty) = mems.get(mi as usize) {
                let mut cur = mty;
                let mut chain: Vec<(u32, Option<u32>, Option<u32>)> = Vec::new();
                let mut ok = true;
                while let Some(&(aop, ety, opt_lid)) = arr_def.get(&cur) {
                    let opt_lval = match opt_lid {
                        Some(lid) => match const_u32.get(&lid) {
                            Some(&v) => Some(v),
                            None => { ok = false; break; }
                        },
                        None => None,
                    };
                    chain.push((aop, opt_lval, arr_stride.get(&cur).copied()));
                    cur = ety;
                }
                if ok {
                    if let Some(&(col_vec_ty, cols, rows)) = mat_info.get(&cur) {
                        if stride == 16 && ((!is_rm && rows == 2) || is_rm) {
                            patched.insert((st, mi), (cur, col_vec_ty, cols, rows, is_rm, 4, chain));
                        } else if stride == 8 && is_rm && cols == 2 {
                            patched.insert((st, mi), (cur, col_vec_ty, cols, rows, true, 2, chain));
                        }
                    }
                }
            }
        }
    }
    if patched.is_empty() { return None; }
    let f32_id = f32_ty?;
    let mut extra_decs: Vec<u32> = Vec::new();
    let mut extra_types: Vec<u32> = Vec::new();
    // Always synthesize fresh u32/vec2f/vec4f/constants inside extra_types (depending only on f32_id,
    // which precedes OpTypeStruct) so inserting extra_types before OpTypeStruct never forward-refs.
    let u32_id = next_id; next_id += 1;
    extra_types.extend_from_slice(&[(4 << 16) | 21, u32_id, 32, 0]);
    let vec2f_id = next_id; next_id += 1;
    extra_types.extend_from_slice(&[(4 << 16) | 23, vec2f_id, f32_id, 2]);
    let vec4f_id = next_id; next_id += 1;
    extra_types.extend_from_slice(&[(4 << 16) | 23, vec4f_id, f32_id, 4]);
    let f32_zero_id = next_id; next_id += 1;
    extra_types.extend_from_slice(&[(4 << 16) | 43, f32_id, f32_zero_id, 0]);
    let mut u32_const_ids: HashMap<u32, u32> = HashMap::new();
    for v in 0..4u32 {
        let cid = next_id; next_id += 1;
        extra_types.extend_from_slice(&[(4 << 16) | 43, u32_id, cid, v]);
        u32_const_ids.insert(v, cid);
    }
    let mut arr_vec_tys: HashMap<(u32, u32), u32> = HashMap::new(); // (row_width, arr_len) -> array<vec{2|4}f, arr_len>
    let mut member_new_ty: HashMap<(u32, u32), u32> = HashMap::new();
    for (&(st, mi), &(_, _, cols, rows, is_rm, row_width, ref chain)) in &patched {
        let arr_len = if is_rm { rows } else { cols };
        let inner_ty = *arr_vec_tys.entry((row_width, arr_len)).or_insert_with(|| {
            let c_id = *u32_const_ids.entry(arr_len).or_insert_with(|| {
                let id = next_id; next_id += 1;
                extra_types.extend_from_slice(&[(4 << 16) | 43, u32_id, id, arr_len]);
                id
            });
            let a_id = next_id; next_id += 1;
            let rv_ty = if row_width == 2 { vec2f_id } else { vec4f_id };
            extra_types.extend_from_slice(&[(4 << 16) | 28, a_id, rv_ty, c_id]);
            extra_decs.extend_from_slice(&[(4 << 16) | 71, a_id, 6, row_width * 4]); // OpDecorate ArrayStride 8 or 16
            a_id
        });
        let mut wrapped = inner_ty;
        for &(aop, opt_lval, opt_stride) in chain.iter().rev() {
            let new_a = next_id; next_id += 1;
            if aop == 28 {
                let lval = opt_lval.unwrap_or(1);
                let c_id = *u32_const_ids.entry(lval).or_insert_with(|| {
                    let id = next_id; next_id += 1;
                    extra_types.extend_from_slice(&[(4 << 16) | 43, u32_id, id, lval]);
                    id
                });
                extra_types.extend_from_slice(&[(4 << 16) | 28, new_a, wrapped, c_id]);
            } else {
                extra_types.extend_from_slice(&[(3 << 16) | 29, new_a, wrapped]);
            }
            if let Some(stride) = opt_stride {
                extra_decs.extend_from_slice(&[(4 << 16) | 71, new_a, 6, stride]);
            }
            wrapped = new_a;
        }
        member_new_ty.insert((st, mi), wrapped);
    }
    let mut ptr_arr_tys: HashMap<(u32, u32, u32), u32> = HashMap::new();
    let mut ptr_vec4_tys: HashMap<u32, u32> = HashMap::new();
    let mut ptr_f32_tys: HashMap<u32, u32> = HashMap::new();
    let mut ac_mat_ptrs: HashMap<u32, (u32, u32, u32, u32, u32)> = HashMap::new(); // ColMajor whole mat: (npt, mat_ty, arr_ty, v2_ty, cols)
    let mut ac_col_ptrs: HashMap<u32, (u32, u32)> = HashMap::new(); // ColMajor col: (npt, v2_ty)
    let mut ac_rm_mat_ptrs: HashMap<u32, (u32, u32, u32, u32, u32, u32, u32)> = HashMap::new(); // RowMajor whole mat: (npt, mat_ty, arr_ty, col_vec_ty, cols, rows, row_width)
    let mut ac_rm_col_ptrs: HashMap<u32, (u32, u32, u32, u32, u32, usize, u32, u32)> = HashMap::new(); // RowMajor col: (npt, arr_ty, col_vec_ty, rows, c_idx_id, trunc_len, pf32, row_vec_ty)
    let mut ac_rm_elem_swap: HashMap<u32, usize> = HashMap::new(); // RowMajor scalar elem: index offset in words[j+4..] to swap (c, r) -> (r, c)
    let mut val_ptr_ty: HashMap<u32, u32> = var_ty.clone();
    let mut k = 5usize;
    while k < words.len() {
        let wc = (words[k] >> 16) as usize;
        let op = words[k] & 0xffff;
        if (op == 65 || op == 66) && wc >= 5 {
            let res_ptr_ty = words[k + 1];
            let res_id = words[k + 2];
            let base_id = words[k + 3];
            let idxs = &words[k + 4..k + wc];
            val_ptr_ty.insert(res_id, res_ptr_ty);
            if let Some(&bptr) = val_ptr_ty.get(&base_id) {
                if let Some(&(sc, mut cur_ty)) = ptr_info.get(&bptr) {
                    for (step, &idx_id) in idxs.iter().enumerate() {
                        if let Some(mems) = struct_members.get(&cur_ty) {
                            if let Some(&mi) = const_u32.get(&idx_id) {
                                if let Some(&(mat_ty, col_vec_ty, cols, rows, is_rm, row_width, ref chain)) = patched.get(&(cur_ty, mi)) {
                                    let depth = chain.len();
                                    let after_member = idxs.len() - 1 - step;
                                    if after_member >= depth {
                                        let mat_step = step + depth;
                                        let rem = after_member - depth;
                                        if !is_rm {
                                            if rem == 0 {
                                                let arr_ty = arr_vec_tys[&(4, cols)];
                                                let npt = *ptr_arr_tys.entry((sc, 4, cols)).or_insert_with(|| {
                                                    let id = next_id; next_id += 1;
                                                    extra_types.extend_from_slice(&[(4 << 16) | 32, id, sc, arr_ty]);
                                                    id
                                                });
                                                ac_mat_ptrs.insert(res_id, (npt, mat_ty, arr_ty, col_vec_ty, cols));
                                            } else if rem == 1 {
                                                let npt = *ptr_vec4_tys.entry(sc).or_insert_with(|| {
                                                    let id = next_id; next_id += 1;
                                                    extra_types.extend_from_slice(&[(4 << 16) | 32, id, sc, vec4f_id]);
                                                    id
                                                });
                                                ac_col_ptrs.insert(res_id, (npt, col_vec_ty));
                                            }
                                        } else {
                                            let arr_ty = arr_vec_tys[&(row_width, rows)];
                                            let rv_ty = if row_width == 2 { vec2f_id } else { vec4f_id };
                                            if rem == 0 {
                                                let npt = *ptr_arr_tys.entry((sc, row_width, rows)).or_insert_with(|| {
                                                    let id = next_id; next_id += 1;
                                                    extra_types.extend_from_slice(&[(4 << 16) | 32, id, sc, arr_ty]);
                                                    id
                                                });
                                                ac_rm_mat_ptrs.insert(res_id, (npt, mat_ty, arr_ty, col_vec_ty, cols, rows, row_width));
                                            } else if rem == 1 {
                                                let npt = *ptr_arr_tys.entry((sc, row_width, rows)).or_insert_with(|| {
                                                    let id = next_id; next_id += 1;
                                                    extra_types.extend_from_slice(&[(4 << 16) | 32, id, sc, arr_ty]);
                                                    id
                                                });
                                                let pf32 = *ptr_f32_tys.entry(sc).or_insert_with(|| {
                                                    let id = next_id; next_id += 1;
                                                    extra_types.extend_from_slice(&[(4 << 16) | 32, id, sc, f32_id]);
                                                    id
                                                });
                                                ac_rm_col_ptrs.insert(res_id, (npt, arr_ty, col_vec_ty, rows, idxs[mat_step + 1], 4 + mat_step + 1, pf32, rv_ty));
                                            } else if rem == 2 {
                                                ac_rm_elem_swap.insert(res_id, mat_step + 1);
                                            }
                                        }
                                    }
                                    break;
                                }
                                if let Some(&mty) = mems.get(mi as usize) { cur_ty = mty; continue; }
                            }
                            break;
                        } else if let Some(&ety) = arr_elem.get(&cur_ty) {
                            cur_ty = ety;
                        } else {
                            break;
                        }
                    }
                }
            }
        }
        k += wc;
    }
    let mut out_words: Vec<u32> = Vec::with_capacity(words.len() + 256);
    out_words.extend_from_slice(&words[..5]);
    let mut inserted_decs = false;
    let mut inserted_types = false;
    let mut j = 5usize;
    while j < words.len() {
        let wc = (words[j] >> 16) as usize;
        let op = words[j] & 0xffff;
        if op == 72 && wc >= 4 {
            let st = words[j + 1];
            let mi = words[j + 2];
            let dec = words[j + 3];
            if patched.contains_key(&(st, mi)) && (dec == 4 || dec == 5 || dec == 7) {
                // Strip RowMajor (4), ColMajor (5), and MatrixStride (7) on lowered matrix member
                j += wc;
                continue;
            }
        }
        if !inserted_decs && matches!(op, 19..=39 | 41..=54 | 59) {
            out_words.extend_from_slice(&extra_decs);
            inserted_decs = true;
        }
        if !inserted_types && op == 30 && patched.keys().any(|&(st, _)| st == words[j + 1]) {
            out_words.extend_from_slice(&extra_types);
            inserted_types = true;
        }
        if !inserted_types && op == 54 {
            out_words.extend_from_slice(&extra_types);
            inserted_types = true;
        }
        if op == 30 && wc >= 2 {
            let st = words[j + 1];
            if patched.keys().any(|&(s, _)| s == st) {
                let mut inst = words[j..j + wc].to_vec();
                for mi in 0..(wc - 2) {
                    if let Some(&new_mty) = member_new_ty.get(&(st, mi as u32)) {
                        inst[2 + mi] = new_mty;
                    }
                }
                out_words.extend_from_slice(&inst);
                j += wc;
                continue;
            }
        }
        if (op == 65 || op == 66) && wc >= 5 {
            let res_id = words[j + 2];
            if let Some(&(npt, ..)) = ac_mat_ptrs.get(&res_id) {
                let mut inst = words[j..j + wc].to_vec();
                inst[1] = npt;
                out_words.extend_from_slice(&inst);
                j += wc;
                continue;
            }
            if let Some(&(npt, _)) = ac_col_ptrs.get(&res_id) {
                let mut inst = words[j..j + wc].to_vec();
                inst[1] = npt;
                out_words.extend_from_slice(&inst);
                j += wc;
                continue;
            }
            if let Some(&(npt, ..)) = ac_rm_mat_ptrs.get(&res_id) {
                let mut inst = words[j..j + wc].to_vec();
                inst[1] = npt;
                out_words.extend_from_slice(&inst);
                j += wc;
                continue;
            }
            if let Some(&(npt, _, _, _, _, trunc_len, _, _)) = ac_rm_col_ptrs.get(&res_id) {
                let mut inst = words[j..j + trunc_len].to_vec();
                inst[0] = ((trunc_len as u32) << 16) | op;
                inst[1] = npt;
                out_words.extend_from_slice(&inst);
                j += wc;
                continue;
            }
            if let Some(&swap_off) = ac_rm_elem_swap.get(&res_id) {
                let mut inst = words[j..j + wc].to_vec();
                inst.swap(4 + swap_off, 4 + swap_off + 1);
                out_words.extend_from_slice(&inst);
                j += wc;
                continue;
            }
        }
        if op == 61 && wc >= 4 {
            let res_id = words[j + 2];
            let ptr_id = words[j + 3];
            if let Some(&(_, mat_ty, arr_ty, v2_ty, cols)) = ac_mat_ptrs.get(&ptr_id) {
                let tmp_arr = next_id; next_id += 1;
                out_words.extend_from_slice(&[(4 << 16) | 61, arr_ty, tmp_arr, ptr_id]);
                let mut col_ids = Vec::with_capacity(cols as usize);
                for c in 0..cols {
                    let v4_id = next_id; next_id += 1;
                    let v2_id = next_id; next_id += 1;
                    out_words.extend_from_slice(&[(5 << 16) | 81, vec4f_id, v4_id, tmp_arr, c]);
                    out_words.extend_from_slice(&[(7 << 16) | 79, v2_ty, v2_id, v4_id, v4_id, 0, 1]);
                    col_ids.push(v2_id);
                }
                let mut cc = vec![(((3 + cols) << 16) | 80), mat_ty, res_id];
                cc.extend_from_slice(&col_ids);
                out_words.extend_from_slice(&cc);
                j += wc;
                continue;
            }
            if let Some(&(_, v2_ty)) = ac_col_ptrs.get(&ptr_id) {
                let tmp_v4 = next_id; next_id += 1;
                out_words.extend_from_slice(&[(4 << 16) | 61, vec4f_id, tmp_v4, ptr_id]);
                out_words.extend_from_slice(&[(7 << 16) | 79, v2_ty, res_id, tmp_v4, tmp_v4, 0, 1]);
                j += wc;
                continue;
            }
            if let Some(&(_, mat_ty, arr_ty, col_vec_ty, cols, rows, _)) = ac_rm_mat_ptrs.get(&ptr_id) {
                let tmp_arr = next_id; next_id += 1;
                out_words.extend_from_slice(&[(4 << 16) | 61, arr_ty, tmp_arr, ptr_id]);
                let mut col_ids = Vec::with_capacity(cols as usize);
                for c in 0..cols {
                    let mut elem_ids = Vec::with_capacity(rows as usize);
                    for r in 0..rows {
                        let e_id = next_id; next_id += 1;
                        out_words.extend_from_slice(&[(6 << 16) | 81, f32_id, e_id, tmp_arr, r, c]);
                        elem_ids.push(e_id);
                    }
                    let col_id = next_id; next_id += 1;
                    let mut cv = vec![(((3 + rows) << 16) | 80), col_vec_ty, col_id];
                    cv.extend_from_slice(&elem_ids);
                    out_words.extend_from_slice(&cv);
                    col_ids.push(col_id);
                }
                let mut cc = vec![(((3 + cols) << 16) | 80), mat_ty, res_id];
                cc.extend_from_slice(&col_ids);
                out_words.extend_from_slice(&cc);
                j += wc;
                continue;
            }
            if let Some(&(_, arr_ty, col_vec_ty, rows, c_idx_id, _, _, rv_ty)) = ac_rm_col_ptrs.get(&ptr_id) {
                let tmp_arr = next_id; next_id += 1;
                out_words.extend_from_slice(&[(4 << 16) | 61, arr_ty, tmp_arr, ptr_id]);
                let mut elem_ids = Vec::with_capacity(rows as usize);
                if let Some(&c_lit) = const_u32.get(&c_idx_id) {
                    if c_lit < 4 {
                        for r in 0..rows {
                            let e_id = next_id; next_id += 1;
                            out_words.extend_from_slice(&[(6 << 16) | 81, f32_id, e_id, tmp_arr, r, c_lit]);
                            elem_ids.push(e_id);
                        }
                    }
                }
                if elem_ids.is_empty() {
                    for r in 0..rows {
                        let rv_id = next_id; next_id += 1;
                        let e_id = next_id; next_id += 1;
                        out_words.extend_from_slice(&[(5 << 16) | 81, rv_ty, rv_id, tmp_arr, r]);
                        out_words.extend_from_slice(&[(5 << 16) | 77, f32_id, e_id, rv_id, c_idx_id]); // OpVectorExtractDynamic
                        elem_ids.push(e_id);
                    }
                }
                let mut cv = vec![(((3 + rows) << 16) | 80), col_vec_ty, res_id];
                cv.extend_from_slice(&elem_ids);
                out_words.extend_from_slice(&cv);
                j += wc;
                continue;
            }
        }
        if op == 62 && wc >= 3 {
            let ptr_id = words[j + 1];
            let obj_id = words[j + 2];
            if let Some(&(_, _, arr_ty, _, cols)) = ac_mat_ptrs.get(&ptr_id) {
                let mut v4_ids = Vec::with_capacity(cols as usize);
                for c in 0..cols {
                    let e0 = next_id; next_id += 1;
                    let e1 = next_id; next_id += 1;
                    let v4 = next_id; next_id += 1;
                    out_words.extend_from_slice(&[(6 << 16) | 81, f32_id, e0, obj_id, c, 0]);
                    out_words.extend_from_slice(&[(6 << 16) | 81, f32_id, e1, obj_id, c, 1]);
                    out_words.extend_from_slice(&[(7 << 16) | 80, vec4f_id, v4, e0, e1, f32_zero_id, f32_zero_id]);
                    v4_ids.push(v4);
                }
                let arr_val = next_id; next_id += 1;
                let mut ca = vec![(((3 + cols) << 16) | 80), arr_ty, arr_val];
                ca.extend_from_slice(&v4_ids);
                out_words.extend_from_slice(&ca);
                out_words.extend_from_slice(&[(3 << 16) | 62, ptr_id, arr_val]);
                j += wc;
                continue;
            }
            if ac_col_ptrs.contains_key(&ptr_id) {
                let e0 = next_id; next_id += 1;
                let e1 = next_id; next_id += 1;
                let v4 = next_id; next_id += 1;
                out_words.extend_from_slice(&[(5 << 16) | 81, f32_id, e0, obj_id, 0]);
                out_words.extend_from_slice(&[(5 << 16) | 81, f32_id, e1, obj_id, 1]);
                out_words.extend_from_slice(&[(7 << 16) | 80, vec4f_id, v4, e0, e1, f32_zero_id, f32_zero_id]);
                out_words.extend_from_slice(&[(3 << 16) | 62, ptr_id, v4]);
                j += wc;
                continue;
            }
            if let Some(&(_, _, arr_ty, _, cols, rows, row_width)) = ac_rm_mat_ptrs.get(&ptr_id) {
                let mut row_ids = Vec::with_capacity(rows as usize);
                for r in 0..rows {
                    let mut comps = [f32_zero_id; 4];
                    for c in 0..cols {
                        let e_id = next_id; next_id += 1;
                        out_words.extend_from_slice(&[(6 << 16) | 81, f32_id, e_id, obj_id, c, r]);
                        comps[c as usize] = e_id;
                    }
                    let rv = next_id; next_id += 1;
                    if row_width == 2 {
                        out_words.extend_from_slice(&[(5 << 16) | 80, vec2f_id, rv, comps[0], comps[1]]);
                    } else {
                        out_words.extend_from_slice(&[(7 << 16) | 80, vec4f_id, rv, comps[0], comps[1], comps[2], comps[3]]);
                    }
                    row_ids.push(rv);
                }
                let arr_val = next_id; next_id += 1;
                let mut ca = vec![(((3 + rows) << 16) | 80), arr_ty, arr_val];
                ca.extend_from_slice(&row_ids);
                out_words.extend_from_slice(&ca);
                out_words.extend_from_slice(&[(3 << 16) | 62, ptr_id, arr_val]);
                j += wc;
                continue;
            }
            if let Some(&(_, _, _, rows, c_idx_id, _, pf32, _)) = ac_rm_col_ptrs.get(&ptr_id) {
                for r in 0..rows {
                    let r_cid = u32_const_ids[&r];
                    let e_ptr = next_id; next_id += 1;
                    let e_val = next_id; next_id += 1;
                    out_words.extend_from_slice(&[(6 << 16) | 65, pf32, e_ptr, ptr_id, r_cid, c_idx_id]);
                    out_words.extend_from_slice(&[(5 << 16) | 81, f32_id, e_val, obj_id, r]);
                    out_words.extend_from_slice(&[(3 << 16) | 62, e_ptr, e_val]);
                }
                j += wc;
                continue;
            }
        }
        out_words.extend_from_slice(&words[j..j + wc]);
        j += wc;
    }
    out_words[3] = next_id;
    let mut out_bytes = Vec::with_capacity(out_words.len() * 4);
    for w in out_words {
        out_bytes.extend_from_slice(&w.to_le_bytes());
    }
    Some(out_bytes)
}

pub fn compile_spirv(spv_bytes: &[u8]) -> SpvCompileResult {
    let vs_input_comps = extract_vs_input_components(spv_bytes);
    let step_spec = fold_spec_constant_op_spirv(spv_bytes);
    let after_spec = step_spec.as_deref().unwrap_or(spv_bytes);
    let step_mat2 = lower_std140_matcx2_spirv(after_spec);
    let after_mat2 = step_mat2.as_deref().unwrap_or(after_spec);
/// Lower `OpVariable ... Output <initializer>` into an uninitialized `Output` variable plus
/// `OpStore %var %init` at the start of each entry point's first block (after any `Function`
/// `OpVariable`s). Naga 24 ignores `init` on `Output` variables, causing shaders that rely on
/// SPIR-V Output variable initializers (e.g. `gl_FragDepth` initialized without an explicit
/// `OpStore`) to leave the output unwritten.
fn lower_output_var_initializers_spirv(spv_bytes: &[u8]) -> Option<Vec<u8>> {
    if spv_bytes.len() < 20 || spv_bytes.len() % 4 != 0 {
        return None;
    }
    let nw = spv_bytes.len() / 4;
    let mut words = Vec::with_capacity(nw);
    for i in 0..nw {
        words.push(u32::from_le_bytes([
            spv_bytes[i * 4],
            spv_bytes[i * 4 + 1],
            spv_bytes[i * 4 + 2],
            spv_bytes[i * 4 + 3],
        ]));
    }
    if words[0] != 0x07230203 {
        return None;
    }
    let mut entry_funcs: Vec<u32> = Vec::new();
    let mut out_inits: Vec<(u32, u32)> = Vec::new();
    let mut in_func = false;
    let mut pc = 5usize;
    while pc < nw {
        let hdr = words[pc];
        let wc = (hdr >> 16) as usize;
        let op = hdr & 0xFFFF;
        if wc == 0 || pc + wc > nw {
            break;
        }
        if op == 15 && wc >= 4 {
            // OpEntryPoint ExecModel %func "name" ...
            let f = words[pc + 2];
            if !entry_funcs.contains(&f) {
                entry_funcs.push(f);
            }
        } else if op == 54 {
            in_func = true;
        } else if op == 56 {
            in_func = false;
        } else if !in_func && op == 59 && wc == 5 && words[pc + 3] == 3 {
            // OpVariable %ptr_ty %var_id Output %init_id
            out_inits.push((words[pc + 2], words[pc + 4]));
        }
        pc += wc;
    }
    if out_inits.is_empty() || entry_funcs.is_empty() {
        return None;
    }
    let mut out = Vec::with_capacity(nw + out_inits.len() * 3 * entry_funcs.len());
    out.extend_from_slice(&words[..5]);
    let mut in_func = false;
    let mut want_first_label = false;
    let mut pending_stores = false;
    pc = 5;
    while pc < nw {
        let hdr = words[pc];
        let wc = (hdr >> 16) as usize;
        let op = hdr & 0xFFFF;
        if wc == 0 || pc + wc > nw {
            out.extend_from_slice(&words[pc..]);
            break;
        }
        if pending_stores && op != 59 && op != 8 && op != 317 && op != 0 {
            for &(var_id, init_id) in &out_inits {
                out.push((3u32 << 16) | 62); // OpStore
                out.push(var_id);
                out.push(init_id);
            }
            pending_stores = false;
        }
        if !in_func && op == 59 && wc == 5 && words[pc + 3] == 3 {
            out.push((4u32 << 16) | 59);
            out.push(words[pc + 1]);
            out.push(words[pc + 2]);
            out.push(3);
            pc += wc;
            continue;
        }
        if op == 54 && wc >= 5 {
            in_func = true;
            want_first_label = entry_funcs.contains(&words[pc + 2]);
            pending_stores = false;
        } else if op == 56 {
            in_func = false;
            want_first_label = false;
            pending_stores = false;
        }
        out.extend_from_slice(&words[pc..pc + wc]);
        if op == 248 && want_first_label {
            want_first_label = false;
            pending_stores = true;
        }
        pc += wc;
    }
    let mut bytes = Vec::with_capacity(out.len() * 4);
    for w in out {
        bytes.extend_from_slice(&w.to_le_bytes());
    }
    Some(bytes)
}

    let step_out_init = lower_output_var_initializers_spirv(after_mat2);
    let after_out_init = step_out_init.as_deref().unwrap_or(after_mat2);
    let step_sub = lower_subpass_data_spirv(after_out_init);
    let after_sub = step_sub.as_deref().unwrap_or(after_out_init);
    let step_msb = lower_find_msb_sign_spirv(after_sub);
    let after_msb = step_msb.as_deref().unwrap_or(after_sub);
    let step0 = sanitize_spv_extensions_and_barriers(after_msb);
    let after0 = step0.as_deref().unwrap_or(after_msb);
    let step1 = split_combined_image_samplers(after0);
    let after1 = step1.as_deref().unwrap_or(after0);
    let step1b = lower_storage_image_arrays_spirv(after1);
    let after1b = step1b.as_deref().unwrap_or(after1);
    let step2 = lower_texel_buffers(after1b);
    let after2 = step2.as_deref().unwrap_or(after1b);
    let step3 = lower_image_query_lod(after2);
    let after3 = step3.as_deref().unwrap_or(after2);
    let step4 = lower_image_gather(after3);
    let gather_comps: Vec<u32> = step4.as_ref().map(|(_, c)| c.clone()).unwrap_or_default();
    let after4 = step4.as_ref().map(|(b, _)| b.as_slice()).unwrap_or(after3);
    let step5 = lower_image_fetch_offset(after4);
    let after5 = step5.as_deref().unwrap_or(after4);
    let (step6, cube_storage_bindings) = lower_cube_storage_to_2d_array(after5);
    let after6 = step6.as_deref().unwrap_or(after5);
    let step7 = ensure_array_image_coord_types(after6);
    let after7 = step7.as_deref().unwrap_or(after6);
    let after8 = after7;
    // Strip SPIR-V OpNop (opcode 0), OpLine (8), and OpNoLine (317), which Naga 24.0.0 rejects
    // (UnsupportedInstruction(Function, Nop) / UnsupportedInstruction(Type, Line)),
    // and simplify OpBranchConditional %cond %L %L (true_label == false_label) -> OpBranch %L
    // (dropping any immediately preceding OpSelectionMerge) so Naga's structurizer handles it cleanly.
    let step9: Option<Vec<u8>> = if after8.len() >= 20 && after8.len() % 4 == 0 {
        let mut needs_rewrite = false;
        let mut i = 5usize;
        let nw = after8.len() / 4;
        let read_w = |idx: usize| -> u32 {
            u32::from_le_bytes([after8[idx*4], after8[idx*4+1], after8[idx*4+2], after8[idx*4+3]])
        };
        let is_bad_debug_name = |idx: usize, wc: usize, op: u32| -> bool {
            let str_word = match op {
                5 if wc >= 3 => idx + 2, // OpName %target "name"
                6 if wc >= 4 => idx + 3, // OpMemberName %type member "name"
                _ => return false,
            };
            let end_word = idx + wc;
            let raw = &after8[str_word * 4..end_word * 4];
            let Some(nul) = raw.iter().position(|&b| b == 0) else { return true; };
            if nul + 4 <= raw.len() { return true; }
            raw[..nul].iter().any(|&b| b < 0x20 || b >= 0x7f)
        };
        while i < nw {
            let w = read_w(i);
            let wc = (w >> 16) as usize;
            let op = w & 0xFFFF;
            if wc == 0 || i + wc > nw { break; }
            if op == 0 || op == 2 || op == 8 || op == 317 || is_bad_debug_name(i, wc, op) || (op == 250 && wc >= 4 && read_w(i + 2) == read_w(i + 3)) {
                needs_rewrite = true;
                break;
            }
            i += wc;
        }
        if needs_rewrite {
            let mut out = Vec::with_capacity(after8.len());
            out.extend_from_slice(&after8[..20]);
            let mut j = 5usize;
            while j < nw {
                let w = read_w(j);
                let wc = (w >> 16) as usize;
                let op = w & 0xFFFF;
                if wc == 0 || j + wc > nw {
                    out.extend_from_slice(&after8[j*4..]);
                    break;
                }
                if op == 0 || op == 2 || op == 8 || op == 317 || is_bad_debug_name(j, wc, op) {
                    j += wc;
                    continue;
                }
                // Check if OpSelectionMerge (247) is immediately followed by OpBranchConditional (250) with same labels.
                if op == 247 && j + wc < nw {
                    let nw0 = read_w(j + wc);
                    let nwc = (nw0 >> 16) as usize;
                    let nop = nw0 & 0xFFFF;
                    if nop == 250 && nwc >= 4 && j + wc + nwc <= nw && read_w(j + wc + 2) == read_w(j + wc + 3) {
                        // Drop the OpSelectionMerge; the next iteration will emit OpBranch %L.
                        j += wc;
                        continue;
                    }
                }
                if op == 250 && wc >= 4 && read_w(j + 2) == read_w(j + 3) {
                    let target = read_w(j + 2);
                    let br_hdr: u32 = (2u32 << 16) | 249u32; // OpBranch, word count 2
                    out.extend_from_slice(&br_hdr.to_le_bytes());
                    out.extend_from_slice(&target.to_le_bytes());
                    j += wc;
                    continue;
                }
                out.extend_from_slice(&after8[j*4..(j+wc)*4]);
                j += wc;
            }
            Some(out)
        } else {
            None
        }
    } else {
        None
    };
    let after9 = step9.as_deref().unwrap_or(after8);
    let step10 = lower_quantize_to_f16_spirv(after9);
    let has_qf16 = step10.is_some();
    let after10 = step10.as_deref().unwrap_or(after9);
    let step11 = lower_iaddcarry_isubborrow_spirv(after10);
    let after11 = step11.as_deref().unwrap_or(after10);
    let step12 = lower_mul_extended_spirv(after11);
    let after12 = step12.as_deref().unwrap_or(after11);
    let step13 = lower_bitfield_sextract_spirv(after12);
    let after13 = step13.as_deref().unwrap_or(after12);
    let step14 = lower_outer_product_spirv(after13);
    let after14 = step14.as_deref().unwrap_or(after13);
    let step15 = lower_smod_spirv(after14);
    let after15 = step15.as_deref().unwrap_or(after14);
    let step16 = lower_unsigned_snegate_spirv(after15);
    let after16 = step16.as_deref().unwrap_or(after15);
    let step17 = strip_unreachable_blocks_spirv(after16);
    let parse_bytes = step17.as_deref().unwrap_or(after16);
    let (mut min_signed_q, mut max_signed_q) = collect_atomic_minmax_signedness(parse_bytes);
    let opts = naga::front::spv::Options {
        adjust_coordinate_space: false,
        strict_capabilities: false,
        block_ctx_dump_prefix: None,
    };
    let mut module = match naga::front::spv::parse_u8_slice(parse_bytes, &opts) {
        Ok(m) => m,
        Err(e) => {
            return SpvCompileResult {
                ok: false,
                error: Some(format!("SPIR-V parse error: {:?}", e)),
                wgsl: None,
                entry_points: vec![],
                bindings: vec![],
            };
        }
    };
    // Naga 24's spv-in only inspects OpDecorate BufferBlock on direct struct pointees, not
    // OpTypeArray(Struct) descriptor arrays (e.g. GLSL `buffer Block { ... } block[3];` in SPIR-V 1.0),
    // assigning AddressSpace::Uniform instead of AddressSpace::Storage { LOAD | STORE }.
    // Promote any Uniform global whose SPIR-V binding is a BufferBlock struct (or array thereof)
    // before descriptor-array flattening so all flattened globals inherit Storage LOAD|STORE.
    if after_spec.len() >= 20 && after_spec.len() % 4 == 0 {
        use std::collections::{HashMap, HashSet};
        let nw = after_spec.len() / 4;
        let rw = |idx: usize| -> u32 {
            u32::from_le_bytes([after_spec[idx*4], after_spec[idx*4+1], after_spec[idx*4+2], after_spec[idx*4+3]])
        };
        if rw(0) == 0x0723_0203 {
            let mut bb_structs: HashSet<u32> = HashSet::new();
            let mut var_set: HashMap<u32, u32> = HashMap::new();
            let mut var_bind: HashMap<u32, u32> = HashMap::new();
            let mut arr_elem: HashMap<u32, u32> = HashMap::new();
            let mut ptr_to: HashMap<u32, (u32, u32)> = HashMap::new();
            let mut uniform_vars: Vec<(u32, u32)> = Vec::new();
            let mut pc = 5usize;
            while pc < nw {
                let w = rw(pc);
                let wc = (w >> 16) as usize;
                let op = w & 0xffff;
                if wc == 0 || pc + wc > nw { break; }
                match op {
                    71 if wc >= 3 && rw(pc + 2) == 3 => { bb_structs.insert(rw(pc + 1)); } // BufferBlock
                    71 if wc >= 4 && rw(pc + 2) == 34 => { var_set.insert(rw(pc + 1), rw(pc + 3)); }
                    71 if wc >= 4 && rw(pc + 2) == 33 => { var_bind.insert(rw(pc + 1), rw(pc + 3)); }
                    28 | 29 if wc >= 3 => { arr_elem.insert(rw(pc + 1), rw(pc + 2)); }
                    32 if wc >= 4 => { ptr_to.insert(rw(pc + 1), (rw(pc + 2), rw(pc + 3))); }
                    59 if wc >= 4 && rw(pc + 3) == 2 => { uniform_vars.push((rw(pc + 2), rw(pc + 1))); }
                    _ => {}
                }
                pc += wc;
            }
            if !bb_structs.is_empty() {
                let mut bb_bindings: HashSet<(u32, u32)> = HashSet::new();
                for (vid, pty) in uniform_vars {
                    if let Some(&(_, mut cur)) = ptr_to.get(&pty) {
                        while let Some(&ety) = arr_elem.get(&cur) { cur = ety; }
                        if bb_structs.contains(&cur) {
                            let s = var_set.get(&vid).copied().unwrap_or(0);
                            if let Some(&b) = var_bind.get(&vid) {
                                bb_bindings.insert((s, b));
                            }
                        }
                    }
                }
                if !bb_bindings.is_empty() {
                    for (_, gv) in module.global_variables.iter_mut() {
                        if gv.space == AddressSpace::Uniform {
                            if let Some(ref rb) = gv.binding {
                                if bb_bindings.contains(&(rb.group, rb.binding)) {
                                    gv.space = AddressSpace::Storage {
                                        access: naga::StorageAccess::LOAD | naga::StorageAccess::STORE,
                                    };
                                }
                            }
                        }
                    }
                }
            }
        }
    }
    // Mesa Zink emits binding arrays (array<UboStruct, N>, array<SsboStruct, N>, binding_array<texture, N>)
    // for Vulkan descriptor arrays. WebGPU/WGSL forbids arrays of uniform/storage structs containing
    // runtime-sized arrays (and binding_array of handles), so flatten each N-element descriptor array
    // at (group=G, binding=B) into N scalar globals at bindings B, B+1, ..., B+N-1.
    let mut array_gvs: Vec<(naga::Handle<naga::GlobalVariable>, naga::Handle<naga::Type>, u32)> = Vec::new();
    for (gv_h, gv) in module.global_variables.iter() {
        if matches!(gv.space, AddressSpace::Uniform | AddressSpace::Storage { .. } | AddressSpace::Handle) {
            let arr_info = match module.types[gv.ty].inner {
                TypeInner::BindingArray { base, size } => Some((base, size)),
                TypeInner::Array { base, size, .. } => Some((base, size)),
                _ => None,
            };
            if let Some((base_ty, size)) = arr_info {
                let count = match size {
                    naga::ArraySize::Constant(n) => n.get().min(24),
                    naga::ArraySize::Dynamic | naga::ArraySize::Pending(_) => {
                        let mut max_idx = 0u32;
                        let scan_fn = |f: &naga::Function, max_i: &mut u32| {
                            for (_, expr) in f.expressions.iter() {
                                if let naga::Expression::AccessIndex { base, index } = *expr {
                                    if let naga::Expression::GlobalVariable(g) = f.expressions[base] {
                                        if g == gv_h && index < 24 && index > *max_i {
                                            *max_i = index;
                                        }
                                    }
                                }
                            }
                        };
                        for (_, f) in module.functions.iter() {
                            scan_fn(f, &mut max_idx);
                        }
                        for ep in module.entry_points.iter() {
                            scan_fn(&ep.function, &mut max_idx);
                        }
                        (max_idx + 1).min(24)
                    }
                };
                array_gvs.push((gv_h, base_ty, count.max(1)));
            }
        }
    }
    if !array_gvs.is_empty() {
        let mut dead_arr_types: Vec<naga::Handle<naga::Type>> = Vec::new();
        let mut split_map: Vec<(naga::Handle<naga::GlobalVariable>, Vec<naga::Handle<naga::GlobalVariable>>)> = Vec::new();
        for (gv_h, base_ty, count) in array_gvs {
            let (orig_ty, orig_name, orig_space, orig_binding) = {
                let gv = &mut module.global_variables[gv_h];
                let old_ty = gv.ty;
                gv.ty = base_ty;
                (old_ty, gv.name.clone(), gv.space, gv.binding.clone())
            };
            if !dead_arr_types.contains(&orig_ty) {
                dead_arr_types.push(orig_ty);
            }
            let mut elems = vec![gv_h];
            for k in 1..count {
                let new_binding = orig_binding.as_ref().map(|rb| {
                    let is_split_samp = rb.binding >= 512;
                    let base = if is_split_samp { rb.binding - 512 } else { rb.binding };
                    let slot = if base < 16 { 32 + base * 24 + k } else { base + k };
                    naga::ResourceBinding {
                        group: rb.group,
                        binding: if is_split_samp { slot + 512 } else { slot },
                    }
                });
                let new_name = orig_name.as_ref().map(|n| format!("{}_{}", n, k));
                let new_gv = naga::GlobalVariable {
                    name: new_name,
                    space: orig_space,
                    binding: new_binding,
                    ty: base_ty,
                    init: None,
                };
                let new_h = module.global_variables.append(new_gv, naga::Span::UNDEFINED);
                elems.push(new_h);
            }
            split_map.push((gv_h, elems));
        }
        // Naga validates every type in module.types even if unreferenced; neutralize the
        // now-unused array-of-runtime-sized-struct / binding_array types (including any
        // orphaned TypeInner::Array left behind when spv-in also created a BindingArray).
        for (th, ty) in module.types.iter() {
            if let TypeInner::Array { base, .. } = ty.inner {
                let base_is_dynamic = match module.types[base].inner {
                    TypeInner::Array { size: naga::ArraySize::Dynamic, .. } => true,
                    TypeInner::Struct { ref members, .. } => members.last().map_or(false, |m| {
                        matches!(module.types[m.ty].inner, TypeInner::Array { size: naga::ArraySize::Dynamic, .. })
                    }),
                    _ => false,
                };
                if base_is_dynamic && !dead_arr_types.contains(&th) {
                    dead_arr_types.push(th);
                }
            }
        }
        for arr_ty in dead_arr_types {
            let still_used = module.global_variables.iter().any(|(_, g)| g.ty == arr_ty);
            if !still_used {
                module.types.replace(
                    arr_ty,
                    naga::Type {
                        name: Some(format!("_vmia_dead_arr_{}", arr_ty.index())),
                        inner: TypeInner::Scalar(naga::Scalar::U32),
                    },
                );
            }
        }

        fn strip_emits_from_block(block: &mut naga::Block, replaced: &[naga::Handle<naga::Expression>]) {
            let old = std::mem::take(block);
            for (stmt, span) in old.span_into_iter() {
                match stmt {
                    naga::Statement::Emit(range) => {
                        let mut cur_start: Option<naga::Handle<naga::Expression>> = None;
                        let mut cur_end: Option<naga::Handle<naga::Expression>> = None;
                        for h in range {
                            if replaced.contains(&h) {
                                if let (Some(s), Some(e)) = (cur_start.take(), cur_end.take()) {
                                    block.push(naga::Statement::Emit(naga::Range::new_from_bounds(s, e)), span);
                                }
                            } else {
                                if cur_start.is_none() {
                                    cur_start = Some(h);
                                }
                                cur_end = Some(h);
                            }
                        }
                        if let (Some(s), Some(e)) = (cur_start, cur_end) {
                            block.push(naga::Statement::Emit(naga::Range::new_from_bounds(s, e)), span);
                        }
                    }
                    naga::Statement::Block(mut b) => {
                        strip_emits_from_block(&mut b, replaced);
                        block.push(naga::Statement::Block(b), span);
                    }
                    naga::Statement::If { condition, mut accept, mut reject } => {
                        strip_emits_from_block(&mut accept, replaced);
                        strip_emits_from_block(&mut reject, replaced);
                        block.push(naga::Statement::If { condition, accept, reject }, span);
                    }
                    naga::Statement::Switch { selector, mut cases } => {
                        for c in &mut cases {
                            strip_emits_from_block(&mut c.body, replaced);
                        }
                        block.push(naga::Statement::Switch { selector, cases }, span);
                    }
                    naga::Statement::Loop { mut body, mut continuing, break_if } => {
                        strip_emits_from_block(&mut body, replaced);
                        strip_emits_from_block(&mut continuing, replaced);
                        block.push(naga::Statement::Loop { body, continuing, break_if }, span);
                    }
                    other => block.push(other, span),
                }
            }
        }

        let rewrite_fn = |func: &mut naga::Function,
                          constants: &naga::Arena<naga::Constant>,
                          global_exprs: &naga::Arena<naga::Expression>| {
            // Identify constant vs dynamic accesses into flattened descriptor arrays.
            let mut const_repls: Vec<(naga::Handle<naga::Expression>, naga::Handle<naga::GlobalVariable>)> = Vec::new();
            let mut dyn_accesses: Vec<(naga::Handle<naga::Expression>, Vec<naga::Handle<naga::GlobalVariable>>, naga::Handle<naga::Expression>)> = Vec::new();
            for (eh, expr) in func.expressions.iter() {
                match *expr {
                    naga::Expression::AccessIndex { base, index } => {
                        if let naga::Expression::GlobalVariable(gvh) = func.expressions[base] {
                            if let Some((_, elems)) = split_map.iter().find(|(g, _)| *g == gvh) {
                                const_repls.push((eh, elems[(index as usize).min(elems.len() - 1)]));
                            }
                        }
                    }
                    naga::Expression::Access { base, index } => {
                        if let naga::Expression::GlobalVariable(gvh) = func.expressions[base] {
                            if let Some((_, elems)) = split_map.iter().find(|(g, _)| *g == gvh) {
                                let const_k = match func.expressions[index] {
                                    naga::Expression::Literal(naga::Literal::U32(v)) => Some(v as usize),
                                    naga::Expression::Literal(naga::Literal::I32(v)) if v >= 0 => Some(v as usize),
                                    naga::Expression::Constant(ch) => match global_exprs[constants[ch].init] {
                                        naga::Expression::Literal(naga::Literal::U32(v)) => Some(v as usize),
                                        naga::Expression::Literal(naga::Literal::I32(v)) if v >= 0 => Some(v as usize),
                                        _ => None,
                                    },
                                    _ => None,
                                };
                                if let Some(k) = const_k {
                                    const_repls.push((eh, elems[k.min(elems.len() - 1)]));
                                } else {
                                    dyn_accesses.push((eh, elems.clone(), index));
                                }
                            }
                        }
                    }
                    _ => {}
                }
            }
            // Lower dynamic descriptor-array Loads and ImageSamples/ImageLoads via a chained
            // Select over all N flattened bindings so dynamic indexing (arr[n][m], ssbo[idx],
            // sampler[idx]) evaluates the true runtime element instead of clamping to index 0.
            if !dyn_accesses.is_empty() {
                // Find root dyn_access index for any pointer/handle chain (Access/AccessIndex/Load).
                fn find_dyn_dep(
                    h: naga::Handle<naga::Expression>,
                    exprs: &naga::Arena<naga::Expression>,
                    dyn_accesses: &[(naga::Handle<naga::Expression>, Vec<naga::Handle<naga::GlobalVariable>>, naga::Handle<naga::Expression>)],
                ) -> Option<usize> {
                    if let Some(pos) = dyn_accesses.iter().position(|(dh, _, _)| *dh == h) {
                        return Some(pos);
                    }
                    match exprs[h] {
                        naga::Expression::Access { base, .. }
                        | naga::Expression::AccessIndex { base, .. } => find_dyn_dep(base, exprs, dyn_accesses),
                        _ => None,
                    }
                }
                fn clone_chain(
                    h: naga::Handle<naga::Expression>,
                    k: usize,
                    exprs: &mut naga::Arena<naga::Expression>,
                    dyn_accesses: &[(naga::Handle<naga::Expression>, Vec<naga::Handle<naga::GlobalVariable>>, naga::Handle<naga::Expression>)],
                    emitted: &mut Vec<naga::Handle<naga::Expression>>,
                ) -> naga::Handle<naga::Expression> {
                    if let Some((_, elems, _)) = dyn_accesses.iter().find(|(dh, _, _)| *dh == h) {
                        let gv = elems[k.min(elems.len() - 1)];
                        return exprs.append(naga::Expression::GlobalVariable(gv), naga::Span::UNDEFINED);
                    }
                    let cloned = match exprs[h].clone() {
                        naga::Expression::Access { base, index } => {
                            let nb = clone_chain(base, k, exprs, dyn_accesses, emitted);
                            naga::Expression::Access { base: nb, index }
                        }
                        naga::Expression::AccessIndex { base, index } => {
                            let nb = clone_chain(base, k, exprs, dyn_accesses, emitted);
                            naga::Expression::AccessIndex { base: nb, index }
                        }
                        naga::Expression::Load { pointer } => {
                            let np = clone_chain(pointer, k, exprs, dyn_accesses, emitted);
                            naga::Expression::Load { pointer: np }
                        }
                        naga::Expression::ImageSample { image, sampler, gather, coordinate, array_index, offset, level, depth_ref } => {
                            let ni = clone_chain(image, k, exprs, dyn_accesses, emitted);
                            let ns = clone_chain(sampler, k, exprs, dyn_accesses, emitted);
                            naga::Expression::ImageSample { image: ni, sampler: ns, gather, coordinate, array_index, offset, level, depth_ref }
                        }
                        naga::Expression::ImageLoad { image, coordinate, array_index, sample, level } => {
                            let ni = clone_chain(image, k, exprs, dyn_accesses, emitted);
                            naga::Expression::ImageLoad { image: ni, coordinate, array_index, sample, level }
                        }
                        _ => return h,
                    };
                    let nh = exprs.append(cloned, naga::Span::UNDEFINED);
                    emitted.push(nh);
                    nh
                }
                let orig_expr_count = func.expressions.len();
                let mut val_repls: Vec<(naga::Handle<naga::Expression>, naga::Handle<naga::Expression>, Vec<naga::Handle<naga::Expression>>)> = Vec::new();
                let target_exprs: Vec<(naga::Handle<naga::Expression>, usize)> = func.expressions.iter().filter_map(|(eh, e)| {
                    if eh.index() >= orig_expr_count { return None; }
                    match *e {
                        naga::Expression::Load { pointer } => {
                            find_dyn_dep(pointer, &func.expressions, &dyn_accesses).map(|di| (eh, di))
                        }
                        naga::Expression::ImageSample { image, sampler, .. } => {
                            find_dyn_dep(image, &func.expressions, &dyn_accesses)
                                .or_else(|| find_dyn_dep(sampler, &func.expressions, &dyn_accesses))
                                .map(|di| (eh, di))
                        }
                        naga::Expression::ImageLoad { image, .. } => {
                            find_dyn_dep(image, &func.expressions, &dyn_accesses).map(|di| (eh, di))
                        }
                        _ => None,
                    }
                }).collect();
                for (eh, di) in target_exprs {
                    let count = dyn_accesses[di].1.len();
                    let idx_h = dyn_accesses[di].2;
                    if count <= 1 { continue; }
                    let mut emitted = Vec::new();
                    let idx_u32 = func.expressions.append(
                        naga::Expression::As { expr: idx_h, kind: naga::ScalarKind::Uint, convert: Some(4) },
                        naga::Span::UNDEFINED,
                    );
                    emitted.push(idx_u32);
                    let mut acc = clone_chain(eh, 0, &mut func.expressions, &dyn_accesses, &mut emitted);
                    for k in 1..count {
                        let vk = clone_chain(eh, k, &mut func.expressions, &dyn_accesses, &mut emitted);
                        let lit_k = func.expressions.append(
                            naga::Expression::Literal(naga::Literal::U32(k as u32)),
                            naga::Span::UNDEFINED,
                        );
                        let cond = func.expressions.append(
                            naga::Expression::Binary { op: naga::BinaryOperator::Equal, left: idx_u32, right: lit_k },
                            naga::Span::UNDEFINED,
                        );
                        let sel = func.expressions.append(
                            naga::Expression::Select { condition: cond, accept: vk, reject: acc },
                            naga::Span::UNDEFINED,
                        );
                        emitted.push(cond);
                        emitted.push(sel);
                        acc = sel;
                    }
                    val_repls.push((eh, acc, emitted));
                }
                if !val_repls.is_empty() {
                    let subst_map: Vec<(naga::Handle<naga::Expression>, naga::Handle<naga::Expression>)> =
                        val_repls.iter().map(|&(old_h, new_h, _)| (old_h, new_h)).collect();
                    let sub_h = |h: &mut naga::Handle<naga::Expression>| {
                        if let Some(&(_, nh)) = subst_map.iter().find(|&&(oh, _)| oh == *h) {
                            *h = nh;
                        }
                    };
                    // Substitute uses of replaced Load/ImageSample handles in expressions & statements.
                    let all_new_set: Vec<naga::Handle<naga::Expression>> = val_repls.iter().flat_map(|v| v.2.iter().copied()).collect();
                    for (eh, e) in func.expressions.iter_mut() {
                        if all_new_set.contains(&eh) || subst_map.iter().any(|&(oh, _)| oh == eh) { continue; }
                        match e {
                            naga::Expression::Compose { components, .. } => { for c in components.iter_mut() { sub_h(c); } }
                            naga::Expression::Access { base, index } => { sub_h(base); sub_h(index); }
                            naga::Expression::AccessIndex { base, .. } => { sub_h(base); }
                            naga::Expression::Splat { value, .. } => { sub_h(value); }
                            naga::Expression::Swizzle { vector, .. } => { sub_h(vector); }
                            naga::Expression::Load { pointer } => { sub_h(pointer); }
                            naga::Expression::Unary { expr, .. } => { sub_h(expr); }
                            naga::Expression::Binary { left, right, .. } => { sub_h(left); sub_h(right); }
                            naga::Expression::Select { condition, accept, reject } => { sub_h(condition); sub_h(accept); sub_h(reject); }
                            naga::Expression::Relational { argument, .. } => { sub_h(argument); }
                            naga::Expression::Math { arg, arg1, arg2, arg3, .. } => {
                                sub_h(arg);
                                if let Some(a) = arg1 { sub_h(a); }
                                if let Some(a) = arg2 { sub_h(a); }
                                if let Some(a) = arg3 { sub_h(a); }
                            }
                            naga::Expression::As { expr, .. } => { sub_h(expr); }
                            naga::Expression::ImageSample { image, sampler, coordinate, array_index, offset, level, depth_ref, .. } => {
                                sub_h(image); sub_h(sampler); sub_h(coordinate);
                                if let Some(a) = array_index { sub_h(a); }
                                if let Some(o) = offset { sub_h(o); }
                                if let Some(d) = depth_ref { sub_h(d); }
                                match level {
                                    naga::SampleLevel::Exact(x) | naga::SampleLevel::Bias(x) => sub_h(x),
                                    naga::SampleLevel::Gradient { x, y } => { sub_h(x); sub_h(y); }
                                    _ => {}
                                }
                            }
                            _ => {}
                        }
                    }
                    fn patch_block_emits_and_uses(
                        block: &mut naga::Block,
                        val_repls: &[(naga::Handle<naga::Expression>, naga::Handle<naga::Expression>, Vec<naga::Handle<naga::Expression>>)],
                    ) {
                        let sub = |h: &mut naga::Handle<naga::Expression>| {
                            if let Some(&(_, nh, _)) = val_repls.iter().find(|&&(oh, _, _)| oh == *h) {
                                *h = nh;
                            }
                        };
                        let old = std::mem::take(block);
                        for (mut stmt, span) in old.span_into_iter() {
                            match &mut stmt {
                                naga::Statement::Emit(range) => {
                                    let mut cur_s: Option<naga::Handle<naga::Expression>> = None;
                                    let mut cur_e: Option<naga::Handle<naga::Expression>> = None;
                                    for h in range.clone() {
                                        if let Some((_, _, emitted)) = val_repls.iter().find(|&&(oh, _, _)| oh == h) {
                                            if let (Some(s), Some(e)) = (cur_s.take(), cur_e.take()) {
                                                block.push(naga::Statement::Emit(naga::Range::new_from_bounds(s, e)), span);
                                            }
                                            for &nh in emitted {
                                                block.push(naga::Statement::Emit(naga::Range::new_from_bounds(nh, nh)), span);
                                            }
                                        } else {
                                            if cur_s.is_none() { cur_s = Some(h); }
                                            cur_e = Some(h);
                                        }
                                    }
                                    if let (Some(s), Some(e)) = (cur_s, cur_e) {
                                        block.push(naga::Statement::Emit(naga::Range::new_from_bounds(s, e)), span);
                                    }
                                    continue;
                                }
                                naga::Statement::Block(b) => patch_block_emits_and_uses(b, val_repls),
                                naga::Statement::If { condition, accept, reject } => {
                                    sub(condition);
                                    patch_block_emits_and_uses(accept, val_repls);
                                    patch_block_emits_and_uses(reject, val_repls);
                                }
                                naga::Statement::Switch { selector, cases } => {
                                    sub(selector);
                                    for c in cases.iter_mut() { patch_block_emits_and_uses(&mut c.body, val_repls); }
                                }
                                naga::Statement::Loop { body, continuing, break_if } => {
                                    patch_block_emits_and_uses(body, val_repls);
                                    patch_block_emits_and_uses(continuing, val_repls);
                                    if let Some(b) = break_if { sub(b); }
                                }
                                naga::Statement::Store { pointer, value } => { sub(pointer); sub(value); }
                                naga::Statement::Return { value: Some(v) } => { sub(v); }
                                naga::Statement::Call { arguments, .. } => { for a in arguments.iter_mut() { sub(a); } }
                                _ => {}
                            }
                            block.push(stmt, span);
                        }
                    }
                    patch_block_emits_and_uses(&mut func.body, &val_repls);
                }
                // Lower dynamic Statement::Store to flattened SSBO arrays (e.g. `data[idx].val = x`)
                // into a conditional branch chain over 0..count.
                {
                    fn lower_dyn_stores(
                        block: &mut naga::Block,
                        exprs: &mut naga::Arena<naga::Expression>,
                        dyn_accesses: &[(naga::Handle<naga::Expression>, Vec<naga::Handle<naga::GlobalVariable>>, naga::Handle<naga::Expression>)],
                    ) -> bool {
                        let mut changed = false;
                        let old = std::mem::take(block);
                        for (stmt, span) in old.span_into_iter() {
                            match stmt {
                                naga::Statement::Store { pointer, value } => {
                                    if let Some(di) = find_dyn_dep(pointer, exprs, dyn_accesses) {
                                        let count = dyn_accesses[di].1.len();
                                        let idx_h = dyn_accesses[di].2;
                                        if count > 1 {
                                            let idx_u32 = exprs.append(
                                                naga::Expression::As { expr: idx_h, kind: naga::ScalarKind::Uint, convert: Some(4) },
                                                span,
                                            );
                                            block.push(naga::Statement::Emit(naga::Range::new_from_bounds(idx_u32, idx_u32)), span);
                                            for k in 0..count {
                                                let mut em = Vec::new();
                                                let pk = clone_chain(pointer, k, exprs, dyn_accesses, &mut em);
                                                let lit_k = exprs.append(naga::Expression::Literal(naga::Literal::U32(k as u32)), span);
                                                let cond = exprs.append(
                                                    naga::Expression::Binary { op: naga::BinaryOperator::Equal, left: idx_u32, right: lit_k },
                                                    span,
                                                );
                                                block.push(naga::Statement::Emit(naga::Range::new_from_bounds(cond, cond)), span);
                                                let mut acc = naga::Block::new();
                                                for nh in em {
                                                    acc.push(naga::Statement::Emit(naga::Range::new_from_bounds(nh, nh)), span);
                                                }
                                                acc.push(naga::Statement::Store { pointer: pk, value }, span);
                                                block.push(naga::Statement::If { condition: cond, accept: acc, reject: naga::Block::new() }, span);
                                            }
                                            changed = true;
                                            continue;
                                        }
                                    }
                                    block.push(naga::Statement::Store { pointer, value }, span);
                                }
                                naga::Statement::Block(mut b) => {
                                    changed |= lower_dyn_stores(&mut b, exprs, dyn_accesses);
                                    block.push(naga::Statement::Block(b), span);
                                }
                                naga::Statement::If { condition, mut accept, mut reject } => {
                                    changed |= lower_dyn_stores(&mut accept, exprs, dyn_accesses);
                                    changed |= lower_dyn_stores(&mut reject, exprs, dyn_accesses);
                                    block.push(naga::Statement::If { condition, accept, reject }, span);
                                }
                                naga::Statement::Switch { selector, mut cases } => {
                                    for c in &mut cases { changed |= lower_dyn_stores(&mut c.body, exprs, dyn_accesses); }
                                    block.push(naga::Statement::Switch { selector, cases }, span);
                                }
                                naga::Statement::Loop { mut body, mut continuing, break_if } => {
                                    changed |= lower_dyn_stores(&mut body, exprs, dyn_accesses);
                                    changed |= lower_dyn_stores(&mut continuing, exprs, dyn_accesses);
                                    block.push(naga::Statement::Loop { body, continuing, break_if }, span);
                                }
                                other => block.push(other, span),
                            }
                        }
                        changed
                    }
                    let mut body = std::mem::take(&mut func.body);
                    let store_changed = lower_dyn_stores(&mut body, &mut func.expressions, &dyn_accesses);
                    func.body = body;
                    if !val_repls.is_empty() || store_changed {
                    // Topologically sort func.expressions so substituted Select chains never
                    // introduce ForwardDependency errors in Naga validation.
                    fn visit_expr_deps(
                        h: naga::Handle<naga::Expression>,
                        exprs: &naga::Arena<naga::Expression>,
                        vis: &mut [u8],
                        order: &mut Vec<naga::Handle<naga::Expression>>,
                    ) {
                        if vis[h.index()] != 0 { return; }
                        vis[h.index()] = 1;
                        match &exprs[h] {
                            naga::Expression::Compose { components, .. } => {
                                for &c in components { visit_expr_deps(c, exprs, vis, order); }
                            }
                            naga::Expression::Access { base, index } => {
                                visit_expr_deps(*base, exprs, vis, order);
                                visit_expr_deps(*index, exprs, vis, order);
                            }
                            naga::Expression::AccessIndex { base, .. }
                            | naga::Expression::Splat { value: base, .. }
                            | naga::Expression::Swizzle { vector: base, .. }
                            | naga::Expression::Load { pointer: base }
                            | naga::Expression::Unary { expr: base, .. }
                            | naga::Expression::Relational { argument: base, .. }
                            | naga::Expression::As { expr: base, .. }
                            | naga::Expression::Derivative { expr: base, .. }
                            | naga::Expression::ArrayLength(base) => {
                                visit_expr_deps(*base, exprs, vis, order);
                            }
                            naga::Expression::Binary { left, right, .. } => {
                                visit_expr_deps(*left, exprs, vis, order);
                                visit_expr_deps(*right, exprs, vis, order);
                            }
                            naga::Expression::Select { condition, accept, reject } => {
                                visit_expr_deps(*condition, exprs, vis, order);
                                visit_expr_deps(*accept, exprs, vis, order);
                                visit_expr_deps(*reject, exprs, vis, order);
                            }
                            naga::Expression::Math { arg, arg1, arg2, arg3, .. } => {
                                visit_expr_deps(*arg, exprs, vis, order);
                                if let Some(a) = arg1 { visit_expr_deps(*a, exprs, vis, order); }
                                if let Some(a) = arg2 { visit_expr_deps(*a, exprs, vis, order); }
                                if let Some(a) = arg3 { visit_expr_deps(*a, exprs, vis, order); }
                            }
                            naga::Expression::ImageSample { image, sampler, coordinate, array_index, offset, level, depth_ref, .. } => {
                                visit_expr_deps(*image, exprs, vis, order);
                                visit_expr_deps(*sampler, exprs, vis, order);
                                visit_expr_deps(*coordinate, exprs, vis, order);
                                if let Some(a) = array_index { visit_expr_deps(*a, exprs, vis, order); }
                                if let Some(o) = offset { visit_expr_deps(*o, exprs, vis, order); }
                                if let Some(d) = depth_ref { visit_expr_deps(*d, exprs, vis, order); }
                                match level {
                                    naga::SampleLevel::Exact(x) | naga::SampleLevel::Bias(x) => visit_expr_deps(*x, exprs, vis, order),
                                    naga::SampleLevel::Gradient { x, y } => {
                                        visit_expr_deps(*x, exprs, vis, order);
                                        visit_expr_deps(*y, exprs, vis, order);
                                    }
                                    _ => {}
                                }
                            }
                            naga::Expression::ImageLoad { image, coordinate, array_index, sample, level } => {
                                visit_expr_deps(*image, exprs, vis, order);
                                visit_expr_deps(*coordinate, exprs, vis, order);
                                if let Some(a) = array_index { visit_expr_deps(*a, exprs, vis, order); }
                                if let Some(s) = sample { visit_expr_deps(*s, exprs, vis, order); }
                                if let Some(l) = level { visit_expr_deps(*l, exprs, vis, order); }
                            }
                            naga::Expression::ImageQuery { image, query } => {
                                visit_expr_deps(*image, exprs, vis, order);
                                if let naga::ImageQuery::Size { level: Some(l) } = query {
                                    visit_expr_deps(*l, exprs, vis, order);
                                }
                            }
                            _ => {}
                        }
                        vis[h.index()] = 2;
                        order.push(h);
                    }
                    let n_expr = func.expressions.len();
                    let mut vis = vec![0u8; n_expr];
                    let mut order = Vec::with_capacity(n_expr);
                    for (eh, _) in func.expressions.iter() {
                        visit_expr_deps(eh, &func.expressions, &mut vis, &mut order);
                    }
                    let mut new_exprs = naga::Arena::new();
                    let mut old_to_new: Vec<Option<naga::Handle<naga::Expression>>> = vec![None; n_expr];
                    let remap_h = |h: &mut naga::Handle<naga::Expression>, m: &[Option<naga::Handle<naga::Expression>>]| {
                        if let Some(nh) = m[h.index()] { *h = nh; }
                    };
                    for &oh in &order {
                        let span = func.expressions.get_span(oh);
                        let mut e = func.expressions[oh].clone();
                        match &mut e {
                            naga::Expression::Compose { components, .. } => { for c in components.iter_mut() { remap_h(c, &old_to_new); } }
                            naga::Expression::Access { base, index } => { remap_h(base, &old_to_new); remap_h(index, &old_to_new); }
                            naga::Expression::AccessIndex { base, .. }
                            | naga::Expression::Splat { value: base, .. }
                            | naga::Expression::Swizzle { vector: base, .. }
                            | naga::Expression::Load { pointer: base }
                            | naga::Expression::Unary { expr: base, .. }
                            | naga::Expression::Relational { argument: base, .. }
                            | naga::Expression::As { expr: base, .. }
                            | naga::Expression::Derivative { expr: base, .. }
                            | naga::Expression::ArrayLength(base) => { remap_h(base, &old_to_new); }
                            naga::Expression::Binary { left, right, .. } => { remap_h(left, &old_to_new); remap_h(right, &old_to_new); }
                            naga::Expression::Select { condition, accept, reject } => {
                                remap_h(condition, &old_to_new); remap_h(accept, &old_to_new); remap_h(reject, &old_to_new);
                            }
                            naga::Expression::Math { arg, arg1, arg2, arg3, .. } => {
                                remap_h(arg, &old_to_new);
                                if let Some(a) = arg1 { remap_h(a, &old_to_new); }
                                if let Some(a) = arg2 { remap_h(a, &old_to_new); }
                                if let Some(a) = arg3 { remap_h(a, &old_to_new); }
                            }
                            naga::Expression::ImageSample { image, sampler, coordinate, array_index, offset, level, depth_ref, .. } => {
                                remap_h(image, &old_to_new); remap_h(sampler, &old_to_new); remap_h(coordinate, &old_to_new);
                                if let Some(a) = array_index { remap_h(a, &old_to_new); }
                                if let Some(o) = offset { remap_h(o, &old_to_new); }
                                if let Some(d) = depth_ref { remap_h(d, &old_to_new); }
                                match level {
                                    naga::SampleLevel::Exact(x) | naga::SampleLevel::Bias(x) => remap_h(x, &old_to_new),
                                    naga::SampleLevel::Gradient { x, y } => { remap_h(x, &old_to_new); remap_h(y, &old_to_new); }
                                    _ => {}
                                }
                            }
                            naga::Expression::ImageLoad { image, coordinate, array_index, sample, level } => {
                                remap_h(image, &old_to_new); remap_h(coordinate, &old_to_new);
                                if let Some(a) = array_index { remap_h(a, &old_to_new); }
                                if let Some(s) = sample { remap_h(s, &old_to_new); }
                                if let Some(l) = level { remap_h(l, &old_to_new); }
                            }
                            naga::Expression::ImageQuery { image, query } => {
                                remap_h(image, &old_to_new);
                                if let naga::ImageQuery::Size { level: Some(l) } = query { remap_h(l, &old_to_new); }
                            }
                            _ => {}
                        }
                        let nh = new_exprs.append(e, span);
                        old_to_new[oh.index()] = Some(nh);
                    }
                    func.expressions = new_exprs;
                    let mut new_named = naga::FastIndexMap::default();
                    for (oh, name) in std::mem::take(&mut func.named_expressions) {
                        if let Some(nh) = old_to_new[oh.index()] { new_named.insert(nh, name); }
                    }
                    func.named_expressions = new_named;
                    fn remap_body_topo(block: &mut naga::Block, m: &[Option<naga::Handle<naga::Expression>>]) {
                        let r = |h: &mut naga::Handle<naga::Expression>| {
                            if let Some(nh) = m[h.index()] { *h = nh; }
                        };
                        let old = std::mem::take(block);
                        for (mut stmt, span) in old.span_into_iter() {
                            match &mut stmt {
                                naga::Statement::Emit(range) => {
                                    for h in range.clone() {
                                        if let Some(nh) = m[h.index()] {
                                            block.push(naga::Statement::Emit(naga::Range::new_from_bounds(nh, nh)), span);
                                        }
                                    }
                                    continue;
                                }
                                naga::Statement::Block(b) => remap_body_topo(b, m),
                                naga::Statement::If { condition, accept, reject } => {
                                    r(condition); remap_body_topo(accept, m); remap_body_topo(reject, m);
                                }
                                naga::Statement::Switch { selector, cases } => {
                                    r(selector);
                                    for c in cases.iter_mut() { remap_body_topo(&mut c.body, m); }
                                }
                                naga::Statement::Loop { body, continuing, break_if } => {
                                    remap_body_topo(body, m); remap_body_topo(continuing, m);
                                    if let Some(b) = break_if { r(b); }
                                }
                                naga::Statement::Store { pointer, value } => { r(pointer); r(value); }
                                naga::Statement::ImageStore { image, coordinate, array_index, value } => {
                                    r(image); r(coordinate);
                                    if let Some(a) = array_index { r(a); }
                                    r(value);
                                }
                                naga::Statement::Atomic { pointer, value, fun, result } => {
                                    r(pointer); r(value);
                                    if let naga::AtomicFunction::Exchange { compare: Some(c) } = fun { r(c); }
                                    if let Some(res) = result { r(res); }
                                }
                                naga::Statement::Return { value: Some(v) } => { r(v); }
                                naga::Statement::Call { arguments, result, .. } => {
                                    for a in arguments.iter_mut() { r(a); }
                                    if let Some(res) = result { r(res); }
                                }
                                _ => {}
                            }
                            block.push(stmt, span);
                        }
                    }
                    remap_body_topo(&mut func.body, &old_to_new);
                    // Update const_repls & dyn_accesses handles through old_to_new
                    for pair in const_repls.iter_mut() {
                        if let Some(nh) = old_to_new[pair.0.index()] { pair.0 = nh; }
                    }
                    for item in dyn_accesses.iter_mut() {
                        if let Some(nh) = old_to_new[item.0.index()] { item.0 = nh; }
                    }
                    }
                }
                // Replace any remaining dynamic access handle with elems[0] so no dead Access on
                // the removed array global survives validation.
                for (dh, elems, _) in dyn_accesses {
                    const_repls.push((dh, elems[0]));
                }
            }
            if const_repls.is_empty() {
                return;
            }
            let replaced_handles: Vec<naga::Handle<naga::Expression>> = const_repls.iter().map(|&(eh, _)| eh).collect();
            for (eh, target_gv) in const_repls {
                func.expressions[eh] = naga::Expression::GlobalVariable(target_gv);
            }
            strip_emits_from_block(&mut func.body, &replaced_handles);
        };
        for (_, func) in module.functions.iter_mut() {
            rewrite_fn(func, &module.constants, &module.global_expressions);
        }
        for ep in module.entry_points.iter_mut() {
            rewrite_fn(&mut ep.function, &module.constants, &module.global_expressions);
        }
    }
    // Fix Naga 24 SPV-in bug where BuiltIn::SampleMask declared as `array<u32/i32, 1>` or `i32`
    // (Mesa Zink's `FRAG_RESULT_SAMPLE_MASK`) receives a scalar `Literal::U32(u32::MAX)` initializer,
    // failing validation with InitializerType. Clear mismatched initializers and lower SampleMask
    // output struct members (array or i32) to scalar `u32` (required by WGSL `@builtin(sample_mask)`).
    let u32_ty_sm = module.types.insert(
        naga::Type { name: None, inner: TypeInner::Scalar(naga::Scalar::U32) },
        naga::Span::UNDEFINED,
    );
    // Eliminate pointer-typed LocalVariables (synthesized by Naga SPV-in for loop OpPhi of
    // storage/uniform buffer pointers, e.g. when iterating over a std430 SSBO array).
    {
        fn strip_ptr_lv_stores(block: &mut naga::Block, ptr_lvs: &[Handle<naga::LocalVariable>], exprs: &naga::Arena<naga::Expression>) {
            let old = std::mem::take(block);
            for (stmt, span) in old.span_into_iter() {
                match stmt {
                    naga::Statement::Store { pointer, .. } => {
                        if let naga::Expression::LocalVariable(lv) = exprs[pointer] {
                            if ptr_lvs.contains(&lv) {
                                continue;
                            }
                        }
                        block.push(stmt, span);
                    }
                    naga::Statement::Block(mut b) => {
                        strip_ptr_lv_stores(&mut b, ptr_lvs, exprs);
                        block.push(naga::Statement::Block(b), span);
                    }
                    naga::Statement::If { condition, mut accept, mut reject } => {
                        strip_ptr_lv_stores(&mut accept, ptr_lvs, exprs);
                        strip_ptr_lv_stores(&mut reject, ptr_lvs, exprs);
                        block.push(naga::Statement::If { condition, accept, reject }, span);
                    }
                    naga::Statement::Loop { mut body, mut continuing, break_if } => {
                        strip_ptr_lv_stores(&mut body, ptr_lvs, exprs);
                        strip_ptr_lv_stores(&mut continuing, ptr_lvs, exprs);
                        block.push(naga::Statement::Loop { body, continuing, break_if }, span);
                    }
                    naga::Statement::Switch { selector, mut cases } => {
                        for c in cases.iter_mut() {
                            strip_ptr_lv_stores(&mut c.body, ptr_lvs, exprs);
                        }
                        block.push(naga::Statement::Switch { selector, cases }, span);
                    }
                    other => block.push(other, span),
                }
            }
        }
        fn collect_ptr_lv_vals(block: &naga::Block, ptr_lvs: &[Handle<naga::LocalVariable>], exprs: &naga::Arena<naga::Expression>, out: &mut HashMap<Handle<naga::LocalVariable>, Handle<naga::Expression>>) {
            for stmt in block.iter() {
                match stmt {
                    naga::Statement::Store { pointer, value } => {
                        if let naga::Expression::LocalVariable(lv) = exprs[*pointer] {
                            if ptr_lvs.contains(&lv) {
                                // Prefer a non-Load (e.g. GlobalVariable) source over self-Load
                                if !matches!(exprs[*value], naga::Expression::Load { .. }) || !out.contains_key(&lv) {
                                    out.insert(lv, *value);
                                }
                            }
                        }
                    }
                    naga::Statement::Block(b) => collect_ptr_lv_vals(b, ptr_lvs, exprs, out),
                    naga::Statement::If { accept, reject, .. } => {
                        collect_ptr_lv_vals(accept, ptr_lvs, exprs, out);
                        collect_ptr_lv_vals(reject, ptr_lvs, exprs, out);
                    }
                    naga::Statement::Loop { body, continuing, .. } => {
                        collect_ptr_lv_vals(body, ptr_lvs, exprs, out);
                        collect_ptr_lv_vals(continuing, ptr_lvs, exprs, out);
                    }
                    naga::Statement::Switch { cases, .. } => {
                        for c in cases.iter() {
                            collect_ptr_lv_vals(&c.body, ptr_lvs, exprs, out);
                        }
                    }
                    _ => {}
                }
            }
        }
        let fix_ptr_lvs = |func: &mut naga::Function, types: &naga::UniqueArena<naga::Type>, u32_h: Handle<naga::Type>| {
            let mut ptr_lvs: Vec<Handle<naga::LocalVariable>> = Vec::new();
            for (lvh, lv) in func.local_variables.iter() {
                if matches!(types[lv.ty].inner, TypeInner::Pointer { .. }) {
                    ptr_lvs.push(lvh);
                }
            }
            if ptr_lvs.is_empty() {
                return;
            }
            let mut lv_vals: HashMap<Handle<naga::LocalVariable>, Handle<naga::Expression>> = HashMap::new();
            collect_ptr_lv_vals(&func.body, &ptr_lvs, &func.expressions, &mut lv_vals);
            let mut load_repl: Vec<(Handle<naga::Expression>, naga::Expression)> = Vec::new();
            for (eh, expr) in func.expressions.iter() {
                if let naga::Expression::Load { pointer } = *expr {
                    if let naga::Expression::LocalVariable(lv) = func.expressions[pointer] {
                        if let Some(&src_h) = lv_vals.get(&lv) {
                            load_repl.push((eh, func.expressions[src_h].clone()));
                        }
                    }
                }
            }
            let mut replaced_e: Vec<Handle<naga::Expression>> = Vec::new();
            for (eh, new_e) in load_repl {
                if matches!(new_e, naga::Expression::GlobalVariable(_) | naga::Expression::FunctionArgument(_) | naga::Expression::LocalVariable(_)) {
                    replaced_e.push(eh);
                }
                func.expressions[eh] = new_e;
            }
            strip_ptr_lv_stores(&mut func.body, &ptr_lvs, &func.expressions);
            if !replaced_e.is_empty() {
                fn strip_emits_lv(block: &mut naga::Block, repl: &[Handle<naga::Expression>]) {
                    let old = std::mem::take(block);
                    for (stmt, span) in old.span_into_iter() {
                        match stmt {
                            naga::Statement::Emit(range) => {
                                let mut s: Option<Handle<naga::Expression>> = None;
                                let mut e: Option<Handle<naga::Expression>> = None;
                                for h in range {
                                    if repl.contains(&h) {
                                        if let (Some(a), Some(b)) = (s.take(), e.take()) {
                                            block.push(naga::Statement::Emit(naga::Range::new_from_bounds(a, b)), span);
                                        }
                                    } else {
                                        if s.is_none() { s = Some(h); }
                                        e = Some(h);
                                    }
                                }
                                if let (Some(a), Some(b)) = (s, e) {
                                    block.push(naga::Statement::Emit(naga::Range::new_from_bounds(a, b)), span);
                                }
                            }
                            naga::Statement::Block(mut b) => { strip_emits_lv(&mut b, repl); block.push(naga::Statement::Block(b), span); }
                            naga::Statement::If { condition, mut accept, mut reject } => {
                                strip_emits_lv(&mut accept, repl); strip_emits_lv(&mut reject, repl);
                                block.push(naga::Statement::If { condition, accept, reject }, span);
                            }
                            naga::Statement::Loop { mut body, mut continuing, break_if } => {
                                strip_emits_lv(&mut body, repl); strip_emits_lv(&mut continuing, repl);
                                block.push(naga::Statement::Loop { body, continuing, break_if }, span);
                            }
                            naga::Statement::Switch { selector, mut cases } => {
                                for c in cases.iter_mut() { strip_emits_lv(&mut c.body, repl); }
                                block.push(naga::Statement::Switch { selector, cases }, span);
                            }
                            other => block.push(other, span),
                        }
                    }
                }
                strip_emits_lv(&mut func.body, &replaced_e);
            }
            for lvh in ptr_lvs {
                func.local_variables[lvh].ty = u32_h;
                func.local_variables[lvh].init = None;
            }
        };
        for (_, func) in module.functions.iter_mut() {
            fix_ptr_lvs(func, &module.types, u32_ty_sm);
        }
        for ep in module.entry_points.iter_mut() {
            fix_ptr_lvs(&mut ep.function, &module.types, u32_ty_sm);
        }
    }
    // Lower BuiltIn::SampleMask entry-point INPUT arguments (gl_SampleMaskIn[0]: array<i32/u32, 1>)
    // to scalar `u32` (required by WGSL `@builtin(sample_mask)`), wrapping the scalar back into
    // `array<i32/u32, 1>` at any `Store` into the SPV-in backing private global.
    for ep in module.entry_points.iter_mut() {
        let mut sm_in_args: Vec<(u32, Handle<naga::Type>, bool, bool)> = Vec::new();
        for (ai, arg) in ep.function.arguments.iter_mut().enumerate() {
            if matches!(arg.binding, Some(naga::Binding::BuiltIn(naga::BuiltIn::SampleMask))) {
                let orig_ty = arg.ty;
                match module.types[orig_ty].inner {
                    TypeInner::Array { base, .. } => {
                        let is_sint = matches!(module.types[base].inner, TypeInner::Scalar(s) if s.kind == naga::ScalarKind::Sint);
                        arg.ty = u32_ty_sm;
                        sm_in_args.push((ai as u32, orig_ty, true, is_sint));
                    }
                    TypeInner::Scalar(s) if s.kind == naga::ScalarKind::Sint => {
                        arg.ty = u32_ty_sm;
                        sm_in_args.push((ai as u32, orig_ty, false, true));
                    }
                    _ => {}
                }
            }
        }
        if !sm_in_args.is_empty() {
            let mut new_body = naga::Block::new();
            for (stmt, span) in std::mem::take(&mut ep.function.body).span_into_iter() {
                if let naga::Statement::Store { pointer, value } = stmt {
                    if let naga::Expression::FunctionArgument(ai) = ep.function.expressions[value] {
                        if let Some(&(_, orig_ty, is_arr, is_sint)) = sm_in_args.iter().find(|&&(a, _, _, _)| a == ai) {
                            let cast_h = if is_sint {
                                ep.function.expressions.append(
                                    naga::Expression::As { expr: value, kind: naga::ScalarKind::Sint, convert: None },
                                    span,
                                )
                            } else {
                                value
                            };
                            let (emit_start, store_val) = if is_arr {
                                let comp_h = ep.function.expressions.append(
                                    naga::Expression::Compose { ty: orig_ty, components: vec![cast_h] },
                                    span,
                                );
                                (if is_sint { cast_h } else { comp_h }, comp_h)
                            } else {
                                (cast_h, cast_h)
                            };
                            new_body.push(
                                naga::Statement::Emit(naga::Range::new_from_bounds(emit_start, store_val)),
                                span,
                            );
                            new_body.push(naga::Statement::Store { pointer, value: store_val }, span);
                            continue;
                        }
                    }
                }
                new_body.push(stmt, span);
            }
            ep.function.body = new_body;
        }
    }
    for (_, gv) in module.global_variables.iter_mut() {
        if let Some(init_h) = gv.init {
            if matches!(module.global_expressions[init_h], naga::Expression::Literal(naga::Literal::U32(_)))
                && !matches!(module.types[gv.ty].inner, TypeInner::Scalar(s) if s.kind == naga::ScalarKind::Uint)
            {
                gv.init = None;
            }
        }
    }
    let mut sm_patches: Vec<(Handle<naga::Type>, usize, bool, bool)> = Vec::new();
    for (th, ty) in module.types.iter() {
        if let TypeInner::Struct { ref members, .. } = ty.inner {
            for (mi, m) in members.iter().enumerate() {
                if matches!(m.binding, Some(naga::Binding::BuiltIn(naga::BuiltIn::SampleMask))) {
                    match module.types[m.ty].inner {
                        TypeInner::Array { base, .. } => {
                            let is_sint = matches!(module.types[base].inner, TypeInner::Scalar(s) if s.kind == naga::ScalarKind::Sint);
                            sm_patches.push((th, mi, true, is_sint));
                        }
                        TypeInner::Scalar(s) if s.kind == naga::ScalarKind::Sint => {
                            sm_patches.push((th, mi, false, true));
                        }
                        _ => {}
                    }
                }
            }
        }
    }
    for (th, mi, is_arr, is_sint) in sm_patches {
        if let TypeInner::Struct { ref members, span } = module.types[th].inner {
            let mut new_members = members.clone();
            new_members[mi].ty = u32_ty_sm;
            module.types.replace(th, naga::Type {
                name: module.types[th].name.clone(),
                inner: TypeInner::Struct { members: new_members, span },
            });
            for ep in module.entry_points.iter_mut() {
                let mut to_fix: Vec<(Handle<naga::Expression>, Handle<naga::Expression>)> = Vec::new();
                for (eh, expr) in ep.function.expressions.iter() {
                    if let naga::Expression::Compose { ty: cty, ref components } = *expr {
                        if cty == th && mi < components.len() {
                            to_fix.push((eh, components[mi]));
                        }
                    }
                }
                for (eh, val_h) in to_fix {
                    let mut new_comps = match ep.function.expressions[eh] {
                        naga::Expression::Compose { ref components, .. } => components.clone(),
                        _ => continue,
                    };
                    let mut emit_start: Option<Handle<naga::Expression>> = None;
                    let elem_h = if is_arr {
                        ep.function.expressions[eh] = naga::Expression::AccessIndex { base: val_h, index: 0 };
                        if is_sint {
                            let cast_h = ep.function.expressions.append(
                                naga::Expression::As { expr: eh, kind: naga::ScalarKind::Uint, convert: None },
                                naga::Span::UNDEFINED,
                            );
                            emit_start = Some(cast_h);
                            cast_h
                        } else {
                            eh
                        }
                    } else {
                        ep.function.expressions[eh] = naga::Expression::As {
                            expr: val_h,
                            kind: naga::ScalarKind::Uint,
                            convert: None,
                        };
                        eh
                    };
                    new_comps[mi] = elem_h;
                    let new_eh = ep.function.expressions.append(
                        naga::Expression::Compose { ty: th, components: new_comps },
                        naga::Span::UNDEFINED,
                    );
                    let range_lo = emit_start.unwrap_or(new_eh);
                    let mut new_body = naga::Block::new();
                    for (stmt, span) in std::mem::take(&mut ep.function.body).span_into_iter() {
                        if let naga::Statement::Return { value: Some(rv) } = stmt {
                            if rv == eh {
                                new_body.push(
                                    naga::Statement::Emit(naga::Range::new_from_bounds(range_lo, new_eh)),
                                    span,
                                );
                                new_body.push(naga::Statement::Return { value: Some(new_eh) }, span);
                                continue;
                            }
                        }
                        new_body.push(stmt, span);
                    }
                    ep.function.body = new_body;
                }
            }
        }
    }
    // WebGPU var<uniform> requires array stride and nested-struct offsets/spans to be multiples of
    // 16 bytes, whereas Mesa Zink and VK_EXT_scalar_block_layout / std430 UBOs pack tighter strides
    // (including inside nested structs and multi-dimensional arrays). Recursively check the UBO type
    // tree and promote any non-16B-aligned UBO to var<storage, read> (WebGPUVk creates all VkBuffers
    // with GPUBufferUsage.STORAGE | UNIFORM).
    fn uniform_type_needs_storage(
        types: &naga::UniqueArena<naga::Type>,
        ty_h: Handle<naga::Type>,
        depth: usize,
    ) -> bool {
        if depth > 16 {
            return false;
        }
        match types[ty_h].inner {
            TypeInner::Array { base, stride, .. } => {
                (stride % 16 != 0) || uniform_type_needs_storage(types, base, depth + 1)
            }
            TypeInner::Struct { ref members, .. } => {
                for (mi, m) in members.iter().enumerate() {
                    if let TypeInner::Struct { span, .. } = types[m.ty].inner {
                        if m.offset % 16 != 0 || span % 16 != 0 {
                            return true;
                        }
                        if mi + 1 < members.len() {
                            let next_off = members[mi + 1].offset;
                            if next_off < m.offset + ((span + 15) & !15) {
                                return true;
                            }
                        }
                    }
                    if uniform_type_needs_storage(types, m.ty, depth + 1) {
                        return true;
                    }
                }
                false
            }
            _ => false,
        }
    }
    for (_, gv) in module.global_variables.iter_mut() {
        if gv.space == AddressSpace::Uniform {
            if uniform_type_needs_storage(&module.types, gv.ty, 0) {
                gv.space = AddressSpace::Storage { access: naga::StorageAccess::LOAD };
            }
        }
    }
    // WebGPU/WGSL forbids write-only / non-readable storage buffers (`NonReadable` on StorageBuffer).
    // Ensure every Storage global has `StorageAccess::LOAD`.
    for (_, gv) in module.global_variables.iter_mut() {
        if let AddressSpace::Storage { ref mut access } = gv.space {
            if !access.contains(naga::StorageAccess::LOAD) {
                *access |= naga::StorageAccess::LOAD;
            }
        }
    }
    // Record (struct_name, field_name, scalar_wgsl, dims) for std140 scalar/vec2 arrays (stride == 16 on 4/8-byte elem)
    // including N-level nested arrays so we can wrap them in `struct _vmia_s16_<T> { @size(16) v: <T>, }` in WGSL output.
    // Rename each matched struct member in Naga IR to a globally unique `vmia_s16f_<ty>_<mi>` so the post-WGSL
    // `.v` rewriter never collides with identically named members (e.g. Naga's default `member`) on other structs.
    let mut s16_fields: Vec<(String, String, &'static str, usize)> = Vec::new();
    let mut s16_struct_renames: Vec<(Handle<naga::Type>, Vec<(usize, String)>)> = Vec::new();
    for (th, ty) in module.types.iter() {
        if let TypeInner::Struct { ref members, .. } = ty.inner {
            let sname = ty.name.clone().unwrap_or_default();
            let mut renames: Vec<(usize, String)> = Vec::new();
            for (mi, m) in members.iter().enumerate() {
                let mut cur_ty = m.ty;
                let mut dims = 0usize;
                let mut inner_stride = 0u32;
                while let TypeInner::Array { base, stride, .. } = module.types[cur_ty].inner {
                    dims += 1;
                    inner_stride = stride;
                    cur_ty = base;
                }
                if dims >= 1 && inner_stride == 16 {
                    let elem_str = match module.types[cur_ty].inner {
                        TypeInner::Scalar(s) if s.width == 4 => match s.kind {
                            naga::ScalarKind::Uint => Some("u32"),
                            naga::ScalarKind::Sint => Some("i32"),
                            naga::ScalarKind::Float => Some("f32"),
                            _ => None,
                        },
                        TypeInner::Vector { size: naga::VectorSize::Bi, scalar: s } if s.width == 4 => match s.kind {
                            naga::ScalarKind::Uint => Some("vec2<u32>"),
                            naga::ScalarKind::Sint => Some("vec2<i32>"),
                            naga::ScalarKind::Float => Some("vec2<f32>"),
                            _ => None,
                        },
                        _ => None,
                    };
                    if let Some(sc_str) = elem_str {
                        let uname = format!("vmia_s16f_{}_{}", th.index(), mi);
                        renames.push((mi, uname.clone()));
                        s16_fields.push((sname.clone(), uname, sc_str, dims));
                    }
                }
            }
            if !renames.is_empty() {
                s16_struct_renames.push((th, renames));
            }
        }
    }
    for (th, renames) in s16_struct_renames {
        if let TypeInner::Struct { ref members, span } = module.types[th].inner {
            let mut new_members = members.clone();
            for (mi, uname) in renames {
                new_members[mi].name = Some(uname);
            }
            let new_ty = naga::Type {
                name: module.types[th].name.clone(),
                inner: TypeInner::Struct { members: new_members, span },
            };
            module.types.replace(th, new_ty);
        }
    }
    // Lower BuiltIn::ClipDistance / BuiltIn::CullDistance (array<f32, N>) on VS output structs
    // to @location(12/13) (ClipDistance) or @location(10/11) (CullDistance) so WGSL emits valid
    // inter-stage outputs and webgpu_vk.mjs can perform fragment discard.
    let mut has_clip_distance = false;
    let mut has_cull_distance = false;
    let f32_ty = module.types.insert(
        naga::Type { name: None, inner: TypeInner::Scalar(naga::Scalar::F32) },
        naga::Span::UNDEFINED,
    );
    let mut clip_struct_patches: Vec<(Handle<naga::Type>, usize, bool)> = Vec::new();
    for (th, ty) in module.types.iter() {
        if let TypeInner::Struct { ref members, .. } = ty.inner {
            for (mi, m) in members.iter().enumerate() {
                if matches!(m.binding, Some(naga::Binding::BuiltIn(naga::BuiltIn::ClipDistance))) {
                    clip_struct_patches.push((th, mi, false));
                } else if matches!(m.binding, Some(naga::Binding::BuiltIn(naga::BuiltIn::CullDistance))) {
                    clip_struct_patches.push((th, mi, true));
                }
            }
        }
    }
    if !clip_struct_patches.is_empty() {
        for &(th, mi, is_cull) in &clip_struct_patches {
            if is_cull { has_cull_distance = true; } else { has_clip_distance = true; }
            if let TypeInner::Struct { ref members, span } = module.types[th].inner {
                let mut new_members = members.clone();
                let total_len: u32 = match module.types[new_members[mi].ty].inner {
                    TypeInner::Array { size: naga::ArraySize::Constant(n), .. } => n.get().min(8),
                    TypeInner::Array { .. } => 1,
                    _ => 0,
                };
                let arr_len = total_len.min(4);
                let extra_len = total_len.saturating_sub(4);
                let find_ty_before = |m: &naga::Module, before: Handle<naga::Type>, inner: TypeInner| -> Option<Handle<naga::Type>> {
                    m.types.iter().find(|(h, t)| *h < before && t.inner == inner).map(|(h, _)| h)
                };
                let vec4_f32_before = find_ty_before(
                    &module,
                    th,
                    TypeInner::Vector { size: naga::VectorSize::Quad, scalar: naga::Scalar::F32 },
                );
                let make_clip_ty = |m: &mut naga::Module, len: u32| -> (Handle<naga::Type>, u32) {
                    let want = match len {
                        2 => Some((TypeInner::Vector { size: naga::VectorSize::Bi, scalar: naga::Scalar::F32 }, 2u32)),
                        3 => Some((TypeInner::Vector { size: naga::VectorSize::Tri, scalar: naga::Scalar::F32 }, 3u32)),
                        4 => Some((TypeInner::Vector { size: naga::VectorSize::Quad, scalar: naga::Scalar::F32 }, 4u32)),
                        _ => None,
                    };
                    if let Some((inner, n)) = want {
                        if let Some(h) = m.types.iter().find(|(h, t)| *h < th && t.inner == inner).map(|(h, _)| h) {
                            return (h, n);
                        }
                        // Avoid Type Arena ForwardDependency: reuse existing vec4<f32> (< th) and pad unused lanes with 1.0.
                        if let Some(v4) = vec4_f32_before {
                            return (v4, 4);
                        }
                        return (m.types.insert(naga::Type { name: None, inner }, naga::Span::UNDEFINED), n);
                    }
                    (f32_ty, 1)
                };
                let (clip_ty, clip_lanes) = make_clip_ty(&mut module, arr_len);
                let (clip2_ty, clip2_lanes) = if extra_len > 0 {
                    let (t2, l2) = make_clip_ty(&mut module, extra_len);
                    (Some(t2), l2)
                } else {
                    (None, 0)
                };
                let loc1 = if is_cull { 10 } else { 12 };
                let loc2 = if is_cull { 11 } else { 13 };
                new_members[mi].ty = clip_ty;
                new_members[mi].binding = Some(naga::Binding::Location {
                    location: loc1,
                    interpolation: Some(naga::Interpolation::Perspective),
                    sampling: None,
                    second_blend_source: false,
                });
                let extra_mi = if let Some(c2_ty) = clip2_ty {
                    new_members.push(naga::StructMember {
                        name: Some(if is_cull { "_vmia_cull2" } else { "_vmia_clip2" }.to_string()),
                        ty: c2_ty,
                        binding: Some(naga::Binding::Location {
                            location: loc2,
                            interpolation: Some(naga::Interpolation::Perspective),
                            sampling: None,
                            second_blend_source: false,
                        }),
                        offset: span,
                    });
                    Some(new_members.len() - 1)
                } else {
                    None
                };
                // Recompute non-overlapping 16-byte-aligned offsets for all members of this I/O
                // struct so replacing array<f32, N> with vec4<f32> never triggers MemberOverlap.
                let mut cur_off = 0u32;
                for m in &mut new_members {
                    m.offset = cur_off;
                    cur_off += 16;
                }
                let new_span = cur_off;
                let new_ty = naga::Type {
                    name: module.types[th].name.clone(),
                    inner: TypeInner::Struct { members: new_members, span: new_span },
                };
                module.types.replace(th, new_ty);
                // Keep any global_expressions Compose initializers for `th` valid after patching the
                // ClipDistance member type. Using ZeroValue(th) avoids Arena ForwardDependency errors
                // that would occur if an earlier Compose referenced a newly appended ZeroValue.
                for (_, ge) in module.global_expressions.iter_mut() {
                    if let naga::Expression::Compose { ty, .. } = ge {
                        if *ty == th {
                            *ge = naga::Expression::ZeroValue(th);
                        }
                    }
                }
                // When arr_len == 1, member `mi` changed from `array<f32, 1>` to scalar `f32`.
                // Any function indexing `perVertex.gl_ClipDistance[0]` now has an extra
                // `AccessIndex { base: e_mem, index: 0 }` on a scalar `f32` pointer; collapse it
                // directly to `e_mem`.
                if arr_len == 1 {
                    let gv_of_th: Vec<Handle<naga::GlobalVariable>> = module
                        .global_variables
                        .iter()
                        .filter_map(|(gh, gv)| if gv.ty == th { Some(gh) } else { None })
                        .collect();
                    fn replace_expr_in_block(block: &mut naga::Block, old_h: Handle<naga::Expression>, new_h: Handle<naga::Expression>) {
                        for stmt in block.iter_mut() {
                            match stmt {
                                naga::Statement::Store { pointer, value } => {
                                    if *pointer == old_h { *pointer = new_h; }
                                    if *value == old_h { *value = new_h; }
                                }
                                naga::Statement::Block(b) => replace_expr_in_block(b, old_h, new_h),
                                naga::Statement::If { condition, accept, reject } => {
                                    if *condition == old_h { *condition = new_h; }
                                    replace_expr_in_block(accept, old_h, new_h);
                                    replace_expr_in_block(reject, old_h, new_h);
                                }
                                naga::Statement::Switch { selector, cases } => {
                                    if *selector == old_h { *selector = new_h; }
                                    for c in cases.iter_mut() { replace_expr_in_block(&mut c.body, old_h, new_h); }
                                }
                                naga::Statement::Loop { body, continuing, break_if } => {
                                    replace_expr_in_block(body, old_h, new_h);
                                    replace_expr_in_block(continuing, old_h, new_h);
                                    if let Some(bi) = break_if { if *bi == old_h { *bi = new_h; } }
                                }
                                naga::Statement::Return { value: Some(v) } => {
                                    if *v == old_h { *v = new_h; }
                                }
                                _ => {}
                            }
                        }
                    }
                    let collapse_fn = |func: &mut naga::Function| {
                        let mut mem_exprs: Vec<Handle<naga::Expression>> = Vec::new();
                        for (eh, expr) in func.expressions.iter() {
                            if let naga::Expression::AccessIndex { base, index } = *expr {
                                if index == mi as u32 {
                                    let is_th = match func.expressions[base] {
                                        naga::Expression::GlobalVariable(gh) => gv_of_th.contains(&gh),
                                        naga::Expression::LocalVariable(lh) => func.local_variables[lh].ty == th,
                                        _ => false,
                                    };
                                    if is_th {
                                        mem_exprs.push(eh);
                                    }
                                }
                            }
                        }
                        if mem_exprs.is_empty() { return; }
                        let mut remaps: Vec<(Handle<naga::Expression>, Handle<naga::Expression>)> = Vec::new();
                        for (eh, expr) in func.expressions.iter() {
                            match *expr {
                                naga::Expression::AccessIndex { base, .. } | naga::Expression::Access { base, .. } => {
                                    if mem_exprs.contains(&base) {
                                        remaps.push((eh, base));
                                    }
                                }
                                _ => {}
                            }
                        }
                        for (old_h, new_h) in remaps {
                            for (_, expr) in func.expressions.iter_mut() {
                                match expr {
                                    naga::Expression::Load { pointer } => {
                                        if *pointer == old_h { *pointer = new_h; }
                                    }
                                    naga::Expression::Compose { components, .. } => {
                                        for c in components.iter_mut() { if *c == old_h { *c = new_h; } }
                                    }
                                    _ => {}
                                }
                            }
                            replace_expr_in_block(&mut func.body, old_h, new_h);
                            func.expressions[old_h] = naga::Expression::Literal(naga::Literal::F32(0.0));
                        }
                    };
                    for (_, func) in module.functions.iter_mut() {
                        collapse_fn(func);
                    }
                    for ep in module.entry_points.iter_mut() {
                        collapse_fn(&mut ep.function);
                    }
                }
                // Helper: resolve constant integer index from an expression handle (Literal or Constant).
                let resolve_const_idx = |m: &naga::Module, func: &naga::Function, idx_h: Handle<naga::Expression>| -> Option<u32> {
                    match func.expressions[idx_h] {
                        naga::Expression::Literal(naga::Literal::I32(v)) if v >= 0 => Some(v as u32),
                        naga::Expression::Literal(naga::Literal::U32(v)) => Some(v),
                        naga::Expression::Constant(ch) => match m.global_expressions[m.constants[ch].init] {
                            naga::Expression::Literal(naga::Literal::I32(v)) if v >= 0 => Some(v as u32),
                            naga::Expression::Literal(naga::Literal::U32(v)) => Some(v),
                            _ => None,
                        },
                        _ => None,
                    }
                };
                // When total_len > 4 (extra_mi = Some(mi2)), redirect AccessIndex/Access { base: e_mem,
                // index: 4..7 } on the lowered vec4<f32> member `mi` to member `mi2` at index-4
                // (or directly to `e_mem2` when clip2_lanes == 1).
                if let Some(mi2) = extra_mi {
                    let gv_of_th: Vec<Handle<naga::GlobalVariable>> = module
                        .global_variables
                        .iter()
                        .filter_map(|(gh, gv)| if gv.ty == th { Some(gh) } else { None })
                        .collect();
                    let split_hi_fn = |m: &naga::Module, func: &mut naga::Function| {
                        let mut mem_bases: Vec<(Handle<naga::Expression>, Handle<naga::Expression>)> = Vec::new();
                        for (eh, expr) in func.expressions.iter() {
                            if let naga::Expression::AccessIndex { base, index } = *expr {
                                if index == mi as u32 {
                                    let is_th = match func.expressions[base] {
                                        naga::Expression::GlobalVariable(gh) => gv_of_th.contains(&gh),
                                        naga::Expression::LocalVariable(lh) => func.local_variables[lh].ty == th,
                                        _ => false,
                                    };
                                    if is_th {
                                        mem_bases.push((eh, base));
                                    }
                                }
                            }
                        }
                        if mem_bases.is_empty() { return; }
                        let mut hi_ops: Vec<(Handle<naga::Expression>, Handle<naga::Expression>, Handle<naga::Expression>, u32)> = Vec::new();
                        let mut lo_used_mems: Vec<Handle<naga::Expression>> = Vec::new();
                        for (eh, expr) in func.expressions.iter() {
                            let (base, idx_opt) = match *expr {
                                naga::Expression::AccessIndex { base, index } => (base, Some(index)),
                                naga::Expression::Access { base, index } => (base, resolve_const_idx(m, func, index)),
                                _ => continue,
                            };
                            if let Some(&(m_eh, th_base)) = mem_bases.iter().find(|&&(m_eh, _)| m_eh == base) {
                                if let Some(idx) = idx_opt {
                                    if idx >= 4 {
                                        hi_ops.push((eh, m_eh, th_base, idx - 4));
                                    } else {
                                        lo_used_mems.push(m_eh);
                                    }
                                } else {
                                    lo_used_mems.push(m_eh);
                                }
                            }
                        }
                        if hi_ops.is_empty() { return; }
                        for (eh, m_eh, th_base, sub_idx) in hi_ops {
                            if clip2_lanes == 1 {
                                func.expressions[eh] = naga::Expression::AccessIndex {
                                    base: th_base,
                                    index: mi2 as u32,
                                };
                            } else if !lo_used_mems.contains(&m_eh) {
                                // `m_eh` is dedicated to this high-index OpAccessChain: patch in-place
                                // preserving topological handle order (th_base < m_eh < eh).
                                func.expressions[m_eh] = naga::Expression::AccessIndex {
                                    base: th_base,
                                    index: mi2 as u32,
                                };
                                func.expressions[eh] = naga::Expression::AccessIndex {
                                    base: m_eh,
                                    index: sub_idx,
                                };
                            } else {
                                let mem2 = func.expressions.append(
                                    naga::Expression::AccessIndex { base: th_base, index: mi2 as u32 },
                                    naga::Span::UNDEFINED,
                                );
                                func.expressions[eh] = naga::Expression::AccessIndex {
                                    base: mem2,
                                    index: sub_idx,
                                };
                            }
                        }
                    };
                    let mut funcs = std::mem::take(&mut module.functions);
                    for (_, func) in funcs.iter_mut() {
                        split_hi_fn(&module, func);
                    }
                    module.functions = funcs;
                    let mut eps = std::mem::take(&mut module.entry_points);
                    for ep in eps.iter_mut() {
                        split_hi_fn(&module, &mut ep.function);
                    }
                    module.entry_points = eps;
                }
                if arr_len >= 1 {
                    enum PatchedSource {
                        GvPtr(Handle<naga::Expression>, Handle<naga::Type>),
                        LoadedStruct(Handle<naga::Expression>, Handle<naga::Type>),
                    }
                    let extra_name = if is_cull { "_vmia_cull2" } else { "_vmia_clip2" };
                    let find_extra_member = |types: &naga::UniqueArena<naga::Type>, sty: Handle<naga::Type>| -> Option<u32> {
                        if let TypeInner::Struct { ref members, .. } = types[sty].inner {
                            members.iter().position(|mm| mm.name.as_deref() == Some(extra_name)).map(|i| i as u32)
                        } else {
                            None
                        }
                    };
                    for ep in module.entry_points.iter_mut() {
                        let mut to_fix: Vec<(Handle<naga::Expression>, Handle<naga::Expression>, Option<PatchedSource>)> = Vec::new();
                        for (eh, expr) in ep.function.expressions.iter() {
                            if let naga::Expression::Compose { ty: cty, ref components } = *expr {
                                if cty == th && mi < components.len() {
                                    let gv_patched_ty = |h: Handle<naga::Expression>| -> Option<Handle<naga::Type>> {
                                        if let naga::Expression::GlobalVariable(gh) = ep.function.expressions[h] {
                                            let gty = module.global_variables[gh].ty;
                                            if clip_struct_patches.iter().any(|&(pth, _, _)| pth == gty) {
                                                return Some(gty);
                                            }
                                        }
                                        None
                                    };
                                    let patched_src: Option<PatchedSource> = match ep.function.expressions[components[mi]] {
                                        naga::Expression::Load { pointer } => match ep.function.expressions[pointer] {
                                            naga::Expression::AccessIndex { base, .. } => gv_patched_ty(base).map(|gty| PatchedSource::GvPtr(base, gty)),
                                            _ => None,
                                        },
                                        naga::Expression::AccessIndex { base, .. } => {
                                            if let Some(gty) = gv_patched_ty(base) {
                                                Some(PatchedSource::GvPtr(base, gty))
                                            } else if let naga::Expression::Load { pointer } = ep.function.expressions[base] {
                                                gv_patched_ty(pointer).map(|gty| PatchedSource::LoadedStruct(base, gty))
                                            } else {
                                                None
                                            }
                                        }
                                        _ => None,
                                    };
                                    let already_done = patched_src.is_some() && extra_mi.is_none();
                                    if !already_done {
                                        to_fix.push((eh, components[mi], patched_src));
                                    }
                                }
                            }
                        }
                        for (eh, arr_h, patched_src) in to_fix {
                            let mut new_comps = match ep.function.expressions[eh] {
                                naga::Expression::Compose { ref components, .. } => components.clone(),
                                _ => continue,
                            };
                            let mut first_emit: Option<Handle<naga::Expression>> = None;
                            if let Some(src) = patched_src {
                                // `arr_h` already has the patched vec4/f32 member `mi`;
                                // clear the dead old Compose in-place (it now has N-1 components)
                                // and append the extra member from the GV's own struct type.
                                ep.function.expressions[eh] = naga::Expression::Literal(naga::Literal::F32(0.0));
                                if let Some(mi2) = extra_mi {
                                    let val2 = match src {
                                        PatchedSource::GvPtr(gv_base, gty) => {
                                            let gv_mi2 = find_extra_member(&module.types, gty).unwrap_or(mi2 as u32);
                                            let ptr2 = ep.function.expressions.append(
                                                naga::Expression::AccessIndex { base: gv_base, index: gv_mi2 },
                                                naga::Span::UNDEFINED,
                                            );
                                            ep.function.expressions.append(
                                                naga::Expression::Load { pointer: ptr2 },
                                                naga::Span::UNDEFINED,
                                            )
                                        }
                                        PatchedSource::LoadedStruct(load_h, gty) => {
                                            let gv_mi2 = find_extra_member(&module.types, gty).unwrap_or(mi2 as u32);
                                            ep.function.expressions.append(
                                                naga::Expression::AccessIndex { base: load_h, index: gv_mi2 },
                                                naga::Span::UNDEFINED,
                                            )
                                        }
                                    };
                                    first_emit = Some(val2);
                                    new_comps.push(val2);
                                }
                            } else {
                                // Overwrite the old Compose in-place with AccessIndex(arr_h, 0) so
                                // any existing Statement::Emit covering `eh` stays valid & topological.
                                ep.function.expressions[eh] = naga::Expression::AccessIndex {
                                    base: arr_h,
                                    index: 0,
                                };
                                let (fe, clip_val_eh) = if arr_len == 1 {
                                    (None, eh)
                                } else {
                                    let mut elems = vec![eh];
                                    let mut first_new: Option<Handle<naga::Expression>> = None;
                                    for k in 1..arr_len {
                                        let ek = ep.function.expressions.append(
                                            naga::Expression::AccessIndex { base: arr_h, index: k },
                                            naga::Span::UNDEFINED,
                                        );
                                        if first_new.is_none() { first_new = Some(ek); }
                                        elems.push(ek);
                                    }
                                    for _ in arr_len..clip_lanes {
                                        let pad = ep.function.expressions.append(
                                            naga::Expression::Literal(naga::Literal::F32(1.0)),
                                            naga::Span::UNDEFINED,
                                        );
                                        elems.push(pad);
                                    }
                                    let vec_eh = ep.function.expressions.append(
                                        naga::Expression::Compose { ty: clip_ty, components: elems },
                                        naga::Span::UNDEFINED,
                                    );
                                    (first_new.or(Some(vec_eh)), vec_eh)
                                };
                                first_emit = fe;
                                new_comps[mi] = clip_val_eh;
                                if let Some(c2_ty) = clip2_ty {
                                    let mut elems2 = Vec::with_capacity(clip2_lanes as usize);
                                    for k in 0..extra_len {
                                        let ek = ep.function.expressions.append(
                                            naga::Expression::AccessIndex { base: arr_h, index: 4 + k },
                                            naga::Span::UNDEFINED,
                                        );
                                        if first_emit.is_none() { first_emit = Some(ek); }
                                        elems2.push(ek);
                                    }
                                    for _ in extra_len..clip2_lanes {
                                        let pad = ep.function.expressions.append(
                                            naga::Expression::Literal(naga::Literal::F32(1.0)),
                                            naga::Span::UNDEFINED,
                                        );
                                        elems2.push(pad);
                                    }
                                    let clip2_val_eh = if clip2_lanes == 1 {
                                        elems2[0]
                                    } else {
                                        ep.function.expressions.append(
                                            naga::Expression::Compose { ty: c2_ty, components: elems2 },
                                            naga::Span::UNDEFINED,
                                        )
                                    };
                                    new_comps.push(clip2_val_eh);
                                }
                            }
                            let new_eh = ep.function.expressions.append(
                                naga::Expression::Compose { ty: th, components: new_comps },
                                naga::Span::UNDEFINED,
                            );
                            let emit_start = first_emit.unwrap_or(new_eh);
                            let mut new_body = naga::Block::new();
                            for (stmt, span) in std::mem::take(&mut ep.function.body).span_into_iter() {
                                if let naga::Statement::Return { value: Some(rv) } = stmt {
                                    if rv == eh {
                                        new_body.push(
                                            naga::Statement::Emit(naga::Range::new_from_bounds(emit_start, new_eh)),
                                            span,
                                        );
                                        new_body.push(naga::Statement::Return { value: Some(new_eh) }, span);
                                        continue;
                                    }
                                }
                                new_body.push(stmt, span);
                            }
                            ep.function.body = new_body;
                        }
                    }
                }
            }
        }
    }
    // Lower BuiltIn::ClipDistance / BuiltIn::CullDistance on Fragment entry-point input arguments
    // to @location(12/13) or @location(10/11) matching the lowered Vertex outputs.
    {
        let mut eps = std::mem::take(&mut module.entry_points);
        for ep in eps.iter_mut() {
            if ep.stage != naga::ShaderStage::Fragment { continue; }
            let arg_count = ep.function.arguments.len();
            for ai in 0..arg_count {
                let is_cull = match ep.function.arguments[ai].binding {
                    Some(naga::Binding::BuiltIn(naga::BuiltIn::ClipDistance)) => false,
                    Some(naga::Binding::BuiltIn(naga::BuiltIn::CullDistance)) => true,
                    _ => continue,
                };
                let orig_ty = ep.function.arguments[ai].ty;
                let total_len: u32 = match module.types[orig_ty].inner {
                    TypeInner::Array { size: naga::ArraySize::Constant(n), .. } => n.get().min(8),
                    TypeInner::Array { .. } => 1,
                    _ => 0,
                };
                if total_len == 0 { continue; }
                let arr_len = total_len.min(4);
                let extra_len = total_len.saturating_sub(4);
                let make_vty = |m: &mut naga::Module, len: u32| -> (Handle<naga::Type>, u32) {
                    if len <= 1 {
                        (f32_ty, 1)
                    } else {
                        let size = match len {
                            2 => naga::VectorSize::Bi,
                            3 => naga::VectorSize::Tri,
                            _ => naga::VectorSize::Quad,
                        };
                        let inner = TypeInner::Vector { size, scalar: naga::Scalar::F32 };
                        (m.types.insert(naga::Type { name: None, inner }, naga::Span::UNDEFINED), len)
                    }
                };
                let (clip_ty, _clip_lanes) = make_vty(&mut module, arr_len);
                let (clip2_ty, clip2_lanes) = if extra_len > 0 {
                    let (t2, l2) = make_vty(&mut module, extra_len);
                    (Some(t2), l2)
                } else {
                    (None, 0)
                };
                let loc1 = if is_cull { 10 } else { 12 };
                let loc2 = if is_cull { 11 } else { 13 };
                ep.function.arguments[ai].ty = clip_ty;
                ep.function.arguments[ai].binding = Some(naga::Binding::Location {
                    location: loc1,
                    interpolation: Some(naga::Interpolation::Perspective),
                    sampling: None,
                    second_blend_source: false,
                });
                let ai2_opt = if let Some(c2_ty) = clip2_ty {
                    let idx2 = ep.function.arguments.len();
                    ep.function.arguments.push(naga::FunctionArgument {
                        name: Some(if is_cull { "_vmia_cull2_in" } else { "_vmia_clip2_in" }.to_string()),
                        ty: c2_ty,
                        binding: Some(naga::Binding::Location {
                            location: loc2,
                            interpolation: Some(naga::Interpolation::Perspective),
                            sampling: None,
                            second_blend_source: false,
                        }),
                    });
                    Some(idx2 as u32)
                } else {
                    None
                };
                // Also patch any local or global variable that received a copy of this argument (e.g. `gv = arg`).
                let arg_ehs: Vec<Handle<naga::Expression>> = ep.function.expressions.iter()
                    .filter_map(|(eh, e)| matches!(*e, naga::Expression::FunctionArgument(i) if i == ai as u32).then_some(eh))
                    .collect();
                let mut copied_lvs: Vec<Handle<naga::LocalVariable>> = Vec::new();
                let mut copied_gvs: Vec<Handle<naga::GlobalVariable>> = Vec::new();
                for stmt in ep.function.body.iter() {
                    if let naga::Statement::Store { pointer, value } = *stmt {
                        if arg_ehs.contains(&value) {
                            match ep.function.expressions[pointer] {
                                naga::Expression::LocalVariable(lh) if ep.function.local_variables[lh].ty == orig_ty => {
                                    copied_lvs.push(lh);
                                }
                                naga::Expression::GlobalVariable(gh) if module.global_variables[gh].ty == orig_ty => {
                                    copied_gvs.push(gh);
                                }
                                _ => {}
                            }
                        }
                    }
                }
                let mut lv2_map: Vec<(Handle<naga::LocalVariable>, Handle<naga::LocalVariable>)> = Vec::new();
                let mut gv2_map: Vec<(Handle<naga::GlobalVariable>, Handle<naga::GlobalVariable>)> = Vec::new();
                for &lh in &copied_lvs {
                    ep.function.local_variables[lh].ty = clip_ty;
                    if let (Some(c2_ty), Some(ai2)) = (clip2_ty, ai2_opt) {
                        let lh2 = ep.function.local_variables.append(
                            naga::LocalVariable {
                                name: Some(if is_cull { "_vmia_cull2_lv" } else { "_vmia_clip2_lv" }.to_string()),
                                ty: c2_ty,
                                init: None,
                            },
                            naga::Span::UNDEFINED,
                        );
                        lv2_map.push((lh, lh2));
                        let ptr2 = ep.function.expressions.append(naga::Expression::LocalVariable(lh2), naga::Span::UNDEFINED);
                        let val2 = ep.function.expressions.append(naga::Expression::FunctionArgument(ai2), naga::Span::UNDEFINED);
                        let mut new_body = naga::Block::new();
                        new_body.push(naga::Statement::Store { pointer: ptr2, value: val2 }, naga::Span::UNDEFINED);
                        for (s, sp) in std::mem::take(&mut ep.function.body).span_into_iter() {
                            new_body.push(s, sp);
                        }
                        ep.function.body = new_body;
                    }
                }
                for &gh in &copied_gvs {
                    module.global_variables[gh].ty = clip_ty;
                    module.global_variables[gh].init = None;
                    if let (Some(c2_ty), Some(ai2)) = (clip2_ty, ai2_opt) {
                        let gh2 = module.global_variables.append(
                            naga::GlobalVariable {
                                name: Some(if is_cull { "_vmia_cull2_gv" } else { "_vmia_clip2_gv" }.to_string()),
                                space: naga::AddressSpace::Private,
                                binding: None,
                                ty: c2_ty,
                                init: None,
                            },
                            naga::Span::UNDEFINED,
                        );
                        gv2_map.push((gh, gh2));
                        let ptr2 = ep.function.expressions.append(naga::Expression::GlobalVariable(gh2), naga::Span::UNDEFINED);
                        let val2 = ep.function.expressions.append(naga::Expression::FunctionArgument(ai2), naga::Span::UNDEFINED);
                        let mut new_body = naga::Block::new();
                        new_body.push(naga::Statement::Store { pointer: ptr2, value: val2 }, naga::Span::UNDEFINED);
                        for (s, sp) in std::mem::take(&mut ep.function.body).span_into_iter() {
                            new_body.push(s, sp);
                        }
                        ep.function.body = new_body;
                    }
                }
                // Redirect AccessIndex/Access on `arg_ehs`, `copied_lvs`, or `copied_gvs` (indices >= 4 -> ai2/lh2/gh2, or arr_len == 1 -> collapse).
                let resolve_idx = |m: &naga::Module, func: &naga::Function, idx_h: Handle<naga::Expression>| -> Option<u32> {
                    match func.expressions[idx_h] {
                        naga::Expression::Literal(naga::Literal::I32(v)) if v >= 0 => Some(v as u32),
                        naga::Expression::Literal(naga::Literal::U32(v)) => Some(v),
                        naga::Expression::Constant(ch) => match m.global_expressions[m.constants[ch].init] {
                            naga::Expression::Literal(naga::Literal::I32(v)) if v >= 0 => Some(v as u32),
                            naga::Expression::Literal(naga::Literal::U32(v)) => Some(v),
                            _ => None,
                        },
                        _ => None,
                    }
                };
                let patch_frag_fn = |m: &naga::Module, func: &mut naga::Function, is_ep: bool| {
                    if arr_len == 1 {
                        let mut to_collapse: Vec<(Handle<naga::Expression>, Handle<naga::Expression>)> = Vec::new();
                        for (eh, expr) in func.expressions.iter() {
                            let base = match *expr {
                                naga::Expression::AccessIndex { base, index: 0 } => base,
                                naga::Expression::Access { base, index } if resolve_idx(m, func, index) == Some(0) => base,
                                _ => continue,
                            };
                            let is_src = (is_ep && arg_ehs.contains(&base))
                                || (is_ep && matches!(func.expressions[base], naga::Expression::LocalVariable(lh) if copied_lvs.contains(&lh)))
                                || matches!(func.expressions[base], naga::Expression::GlobalVariable(gh) if copied_gvs.contains(&gh));
                            if is_src { to_collapse.push((eh, base)); }
                        }
                        for (old_h, new_h) in to_collapse {
                            for (_, expr) in func.expressions.iter_mut() {
                                match expr {
                                    naga::Expression::Load { pointer } if *pointer == old_h => *pointer = new_h,
                                    naga::Expression::Binary { left, right, .. } => {
                                        if *left == old_h { *left = new_h; }
                                        if *right == old_h { *right = new_h; }
                                    }
                                    naga::Expression::Compose { components, .. } => {
                                        for c in components.iter_mut() { if *c == old_h { *c = new_h; } }
                                    }
                                    _ => {}
                                }
                            }
                            func.expressions[old_h] = naga::Expression::Literal(naga::Literal::F32(0.0));
                        }
                    }
                    if let Some(ai2) = ai2_opt {
                        enum HiTarget {
                            Arg(u32),
                            Lv(Handle<naga::LocalVariable>),
                            Gv(Handle<naga::GlobalVariable>),
                        }
                        let mut hi_ops: Vec<(Handle<naga::Expression>, HiTarget, u32)> = Vec::new();
                        for (eh, expr) in func.expressions.iter() {
                            let (base, idx_opt) = match *expr {
                                naga::Expression::AccessIndex { base, index } => (base, Some(index)),
                                naga::Expression::Access { base, index } => (base, resolve_idx(m, func, index)),
                                _ => continue,
                            };
                            let Some(idx) = idx_opt else { continue; };
                            if idx < 4 { continue; }
                            if is_ep && arg_ehs.contains(&base) {
                                hi_ops.push((eh, HiTarget::Arg(ai2), idx - 4));
                            } else if is_ep {
                                if let naga::Expression::LocalVariable(lh) = func.expressions[base] {
                                    if let Some(&(_, lh2)) = lv2_map.iter().find(|&&(a, _)| a == lh) {
                                        hi_ops.push((eh, HiTarget::Lv(lh2), idx - 4));
                                    }
                                } else if let naga::Expression::GlobalVariable(gh) = func.expressions[base] {
                                    if let Some(&(_, gh2)) = gv2_map.iter().find(|&&(a, _)| a == gh) {
                                        hi_ops.push((eh, HiTarget::Gv(gh2), idx - 4));
                                    }
                                }
                            } else if let naga::Expression::GlobalVariable(gh) = func.expressions[base] {
                                if let Some(&(_, gh2)) = gv2_map.iter().find(|&&(a, _)| a == gh) {
                                    hi_ops.push((eh, HiTarget::Gv(gh2), idx - 4));
                                }
                            }
                        }
                        let prepend_expr = |func: &mut naga::Function, new_expr: naga::Expression| -> Handle<naga::Expression> {
                            fn remap_h(map: &[Handle<naga::Expression>], h: Handle<naga::Expression>) -> Handle<naga::Expression> {
                                map[h.index()]
                            }
                            fn remap_opt(map: &[Handle<naga::Expression>], o: Option<Handle<naga::Expression>>) -> Option<Handle<naga::Expression>> {
                                o.map(|h| map[h.index()])
                            }
                            fn remap_range(map: &[Handle<naga::Expression>], r: naga::Range<naga::Expression>) -> naga::Range<naga::Expression> {
                                if let Some((first, last)) = r.first_and_last() {
                                    naga::Range::new_from_bounds(map[first.index()], map[last.index()])
                                } else {
                                    r
                                }
                            }
                            fn remap_block(map: &[Handle<naga::Expression>], block: &mut naga::Block) {
                                for stmt in block.iter_mut() {
                                    match stmt {
                                        naga::Statement::Emit(r) => *r = remap_range(map, r.clone()),
                                        naga::Statement::Block(b) => remap_block(map, b),
                                        naga::Statement::If { condition, accept, reject } => {
                                            *condition = remap_h(map, *condition);
                                            remap_block(map, accept);
                                            remap_block(map, reject);
                                        }
                                        naga::Statement::Switch { selector, cases } => {
                                            *selector = remap_h(map, *selector);
                                            for c in cases.iter_mut() { remap_block(map, &mut c.body); }
                                        }
                                        naga::Statement::Loop { body, continuing, break_if } => {
                                            remap_block(map, body);
                                            remap_block(map, continuing);
                                            *break_if = remap_opt(map, *break_if);
                                        }
                                        naga::Statement::Return { value } => *value = remap_opt(map, *value),
                                        naga::Statement::Store { pointer, value } => {
                                            *pointer = remap_h(map, *pointer);
                                            *value = remap_h(map, *value);
                                        }
                                        naga::Statement::ImageStore { image, coordinate, array_index, value } => {
                                            *image = remap_h(map, *image);
                                            *coordinate = remap_h(map, *coordinate);
                                            *array_index = remap_opt(map, *array_index);
                                            *value = remap_h(map, *value);
                                        }
                                        naga::Statement::Atomic { pointer, fun, value, result } => {
                                            *pointer = remap_h(map, *pointer);
                                            if let naga::AtomicFunction::Exchange { compare: Some(c) } = fun {
                                                *c = remap_h(map, *c);
                                            }
                                            *value = remap_h(map, *value);
                                            *result = remap_opt(map, *result);
                                        }
                                        naga::Statement::WorkGroupUniformLoad { pointer, result } => {
                                            *pointer = remap_h(map, *pointer);
                                            *result = remap_h(map, *result);
                                        }
                                        naga::Statement::Call { arguments, result, .. } => {
                                            for a in arguments.iter_mut() { *a = remap_h(map, *a); }
                                            *result = remap_opt(map, *result);
                                        }
                                        naga::Statement::SubgroupBallot { result, predicate } => {
                                            *result = remap_h(map, *result);
                                            *predicate = remap_opt(map, *predicate);
                                        }
                                        naga::Statement::SubgroupCollectiveOperation { argument, result, .. } => {
                                            *argument = remap_h(map, *argument);
                                            *result = remap_h(map, *result);
                                        }
                                        naga::Statement::SubgroupGather { mode, argument, result } => {
                                            match mode {
                                                naga::GatherMode::BroadcastFirst => {}
                                                naga::GatherMode::Broadcast(h)
                                                | naga::GatherMode::Shuffle(h)
                                                | naga::GatherMode::ShuffleDown(h)
                                                | naga::GatherMode::ShuffleUp(h)
                                                | naga::GatherMode::ShuffleXor(h) => *h = remap_h(map, *h),
                                            }
                                            *argument = remap_h(map, *argument);
                                            *result = remap_h(map, *result);
                                        }
                                        _ => {}
                                    }
                                }
                            }
                            let old_arena = std::mem::take(&mut func.expressions);
                            let mut new_arena = naga::Arena::new();
                            let b2 = new_arena.append(new_expr, naga::Span::UNDEFINED);
                            let mut map: Vec<Handle<naga::Expression>> = Vec::with_capacity(old_arena.len());
                            for (oh, expr) in old_arena.iter() {
                                let span = old_arena.get_span(oh);
                                let mut e = expr.clone();
                                match &mut e {
                                    naga::Expression::Compose { components, .. } => {
                                        for c in components.iter_mut() { *c = remap_h(&map, *c); }
                                    }
                                    naga::Expression::Access { base, index } => {
                                        *base = remap_h(&map, *base);
                                        *index = remap_h(&map, *index);
                                    }
                                    naga::Expression::AccessIndex { base, .. } => *base = remap_h(&map, *base),
                                    naga::Expression::Splat { value, .. } => *value = remap_h(&map, *value),
                                    naga::Expression::Swizzle { vector, .. } => *vector = remap_h(&map, *vector),
                                    naga::Expression::Load { pointer } => *pointer = remap_h(&map, *pointer),
                                    naga::Expression::ImageSample { image, sampler, coordinate, array_index, offset, level, depth_ref, .. } => {
                                        *image = remap_h(&map, *image);
                                        *sampler = remap_h(&map, *sampler);
                                        *coordinate = remap_h(&map, *coordinate);
                                        *array_index = remap_opt(&map, *array_index);
                                        *offset = remap_opt(&map, *offset);
                                        match level {
                                            naga::SampleLevel::Exact(h) | naga::SampleLevel::Bias(h) => *h = remap_h(&map, *h),
                                            naga::SampleLevel::Gradient { x, y } => { *x = remap_h(&map, *x); *y = remap_h(&map, *y); }
                                            _ => {}
                                        }
                                        *depth_ref = remap_opt(&map, *depth_ref);
                                    }
                                    naga::Expression::ImageLoad { image, coordinate, array_index, sample, level } => {
                                        *image = remap_h(&map, *image);
                                        *coordinate = remap_h(&map, *coordinate);
                                        *array_index = remap_opt(&map, *array_index);
                                        *sample = remap_opt(&map, *sample);
                                        *level = remap_opt(&map, *level);
                                    }
                                    naga::Expression::ImageQuery { image, query } => {
                                        *image = remap_h(&map, *image);
                                        if let naga::ImageQuery::Size { level: Some(l) } = query { *l = remap_h(&map, *l); }
                                    }
                                    naga::Expression::Unary { expr: x, .. } => *x = remap_h(&map, *x),
                                    naga::Expression::Binary { left, right, .. } => {
                                        *left = remap_h(&map, *left);
                                        *right = remap_h(&map, *right);
                                    }
                                    naga::Expression::Select { condition, accept, reject } => {
                                        *condition = remap_h(&map, *condition);
                                        *accept = remap_h(&map, *accept);
                                        *reject = remap_h(&map, *reject);
                                    }
                                    naga::Expression::Derivative { expr: x, .. } => *x = remap_h(&map, *x),
                                    naga::Expression::Relational { argument, .. } => *argument = remap_h(&map, *argument),
                                    naga::Expression::Math { arg, arg1, arg2, arg3, .. } => {
                                        *arg = remap_h(&map, *arg);
                                        *arg1 = remap_opt(&map, *arg1);
                                        *arg2 = remap_opt(&map, *arg2);
                                        *arg3 = remap_opt(&map, *arg3);
                                    }
                                    naga::Expression::As { expr: x, .. } => *x = remap_h(&map, *x),
                                    naga::Expression::ArrayLength(x) => *x = remap_h(&map, *x),
                                    _ => {}
                                }
                                let nh = new_arena.append(e, span);
                                map.push(nh);
                            }
                            func.expressions = new_arena;
                            remap_block(&map, &mut func.body);
                            let old_named = std::mem::take(&mut func.named_expressions);
                            for (oh, name) in old_named {
                                func.named_expressions.insert(map[oh.index()], name);
                            }
                            b2
                        };
                        if !hi_ops.is_empty() {
                            if clip2_lanes == 1 {
                                for (eh, target, _) in hi_ops {
                                    let base2_expr = match target {
                                        HiTarget::Arg(a) => naga::Expression::FunctionArgument(a),
                                        HiTarget::Lv(lh2) => naga::Expression::LocalVariable(lh2),
                                        HiTarget::Gv(gh2) => naga::Expression::GlobalVariable(gh2),
                                    };
                                    func.expressions[eh] = base2_expr;
                                }
                            } else {
                                // Prepend base2_expr at handle 0 so every AccessIndex { base: b2 } satisfies b2 < eh.
                                let first_target = &hi_ops[0].1;
                                let base2_expr = match *first_target {
                                    HiTarget::Arg(a) => naga::Expression::FunctionArgument(a),
                                    HiTarget::Lv(lh2) => naga::Expression::LocalVariable(lh2),
                                    HiTarget::Gv(gh2) => naga::Expression::GlobalVariable(gh2),
                                };
                                let b2 = prepend_expr(func, base2_expr);
                                // Every existing handle shifted by +1 after prepending 1 expression at index 0.
                                let all_handles: Vec<Handle<naga::Expression>> = func.expressions.iter().map(|(h, _)| h).collect();
                                for (old_eh, _, sub_idx) in hi_ops {
                                    let shifted_eh = all_handles[old_eh.index() + 1];
                                    func.expressions[shifted_eh] = naga::Expression::AccessIndex { base: b2, index: sub_idx };
                                }
                            }
                        }
                    }
                };
                patch_frag_fn(&module, &mut ep.function, true);
                let mut funcs = std::mem::take(&mut module.functions);
                for (_, func) in funcs.iter_mut() {
                    patch_frag_fn(&module, func, false);
                }
                module.functions = funcs;
            }
        }
        module.entry_points = eps;
    }
    // WebGPU WGSL has no @builtin(point_size); redirect any BuiltIn::PointSize output member to an unused @location(14).
    // Also normalize Interpolation::Linear (NoPerspective) to Perspective on inter-stage locations so
    // Mesa Zink's u_blitter / st_mesa fragment shaders (which decorate NoPerspective on FS only) match
    // WebGPU's strict VS-output == FS-input interpolation validation.
    let mut patched_types = Vec::new();
    for (th, ty) in module.types.iter() {
        if let TypeInner::Struct { ref members, span } = ty.inner {
            let mut has_dup_loc = false;
            let mut loc_check: Vec<u32> = Vec::new();
            for m in members {
                if let Some(naga::Binding::Location { location, .. }) = m.binding {
                    if loc_check.contains(&location) {
                        has_dup_loc = true;
                        break;
                    }
                    loc_check.push(location);
                }
            }
            let needs_patch = has_dup_loc || members.iter().any(|m| {
                matches!(
                    m.binding,
                    Some(naga::Binding::BuiltIn(naga::BuiltIn::PointSize | naga::BuiltIn::PointCoord))
                )
            });
            if needs_patch {
                let mut new_members = members.clone();
                let mut seen_locs: Vec<u32> = Vec::new();
                for m in &new_members {
                    if let Some(naga::Binding::Location { location, .. }) = m.binding {
                        if !seen_locs.contains(&location) {
                            seen_locs.push(location);
                        }
                    }
                }
                let mut used_locs: Vec<u32> = Vec::new();
                for m in &mut new_members {
                    if matches!(m.binding, Some(naga::Binding::BuiltIn(naga::BuiltIn::PointSize))) {
                        m.binding = Some(naga::Binding::Location {
                            location: 14,
                            interpolation: Some(naga::Interpolation::Flat),
                            sampling: None,
                            second_blend_source: false,
                        });
                    } else if matches!(m.binding, Some(naga::Binding::BuiltIn(naga::BuiltIn::PointCoord))) {
                        m.binding = Some(naga::Binding::Location {
                            location: 15,
                            interpolation: Some(naga::Interpolation::Perspective),
                            sampling: None,
                            second_blend_source: false,
                        });
                    } else if let Some(naga::Binding::Location { ref mut location, .. }) = m.binding {
                        if used_locs.contains(location) {
                            let mut next = 13u32;
                            while next > 0 && (seen_locs.contains(&next) || used_locs.contains(&next)) {
                                next -= 1;
                            }
                            *location = next;
                            seen_locs.push(next);
                        }
                        used_locs.push(*location);
                    }
                }
                patched_types.push((th, naga::Type { name: ty.name.clone(), inner: TypeInner::Struct { members: new_members, span } }));
            }
        }
    }
    for (th, new_ty) in patched_types {
        module.types.replace(th, new_ty);
    }
    let mut vs_loc_remaps: HashMap<u32, (u32, u32)> = HashMap::new();
    for ep in module.entry_points.iter_mut() {
        let mut seen_arg_locs: Vec<u32> = Vec::new();
        for arg in ep.function.arguments.iter() {
            if let Some(naga::Binding::Location { location, .. }) = arg.binding {
                if !seen_arg_locs.contains(&location) {
                    seen_arg_locs.push(location);
                }
            }
        }
        let mut used_arg_locs: Vec<u32> = Vec::new();
        let mut loc_occ_idx: HashMap<u32, usize> = HashMap::new();
        for arg in ep.function.arguments.iter_mut() {
            if matches!(arg.binding, Some(naga::Binding::BuiltIn(naga::BuiltIn::PointCoord))) {
                arg.binding = Some(naga::Binding::Location {
                    location: 15,
                    interpolation: Some(naga::Interpolation::Perspective),
                    sampling: None,
                    second_blend_source: false,
                });
            }
            if let Some(naga::Binding::Location { ref mut location, .. }) = arg.binding {
                let orig_loc = *location;
                if used_arg_locs.contains(location) {
                    let mut next = 13u32;
                    while next > 0 && (seen_arg_locs.contains(&next) || used_arg_locs.contains(&next)) {
                        next -= 1;
                    }
                    *location = next;
                    seen_arg_locs.push(next);
                }
                used_arg_locs.push(*location);
                if ep.stage == naga::ShaderStage::Vertex {
                    if let Some(comp_list) = vs_input_comps.get(&orig_loc) {
                        let occ = loc_occ_idx.entry(orig_loc).or_insert(0);
                        let comp = comp_list.get(*occ).copied().unwrap_or(0);
                        *occ += 1;
                        vs_loc_remaps.insert(*location, (orig_loc, comp));
                    }
                }
            }
        }
    }
    // WebGPU WGSL has no @builtin(base_instance) or @builtin(base_vertex); Mesa Zink emits
    // (InstanceIndex - BaseInstance) for GLSL gl_InstanceID and (VertexIndex - BaseVertex) for
    // gl_VertexID. Lower BaseInstance / BaseVertex entry-point arguments to sentinel literals
    // rewritten post-WGSL into `_vmia_draw_params.x` (firstInstance) / `.y` (baseVertex).
    let mut has_draw_params = false;
    for ep in module.entry_points.iter_mut() {
        let mut removed: Vec<(u32, naga::Literal)> = Vec::new();
        for (idx, arg) in ep.function.arguments.iter().enumerate() {
            if let Some(naga::Binding::BuiltIn(bi @ (naga::BuiltIn::BaseInstance | naga::BuiltIn::BaseVertex))) = arg.binding {
                let is_bi = matches!(bi, naga::BuiltIn::BaseInstance);
                let magic: u32 = if is_bi { 0x564D_4941 } else { 0x564D_4942 };
                let lit = match module.types[arg.ty].inner {
                    TypeInner::Scalar(s) if s.kind == naga::ScalarKind::Sint => naga::Literal::I32(magic as i32),
                    _ => naga::Literal::U32(magic),
                };
                removed.push((idx as u32, lit));
                has_draw_params = true;
            }
        }
        if !removed.is_empty() {
            for (_, expr) in ep.function.expressions.iter_mut() {
                if let naga::Expression::FunctionArgument(arg_idx) = *expr {
                    if let Some(&(_, lit)) = removed.iter().find(|&&(r, _)| r == arg_idx) {
                        *expr = naga::Expression::Literal(lit);
                    } else {
                        let shift = removed.iter().filter(|&&(r, _)| r < arg_idx).count() as u32;
                        if shift > 0 {
                            *expr = naga::Expression::FunctionArgument(arg_idx - shift);
                        }
                    }
                }
            }
            let mut cur = 0u32;
            ep.function.arguments.retain(|_| {
                let keep = !removed.iter().any(|&(r, _)| r == cur);
                cur += 1;
                keep
            });
        }
    }
    // WebGPU WGSL has no @builtin(num_subgroups) or @builtin(subgroup_id), and Naga v24 rejects
    // them on 2D/3D workgroups with InvalidMultiDimensionalSubgroupBuiltIn. Lower both to exact
    // arithmetic over @builtin(subgroup_size) and @builtin(local_invocation_index) via sentinels.
    let mut lowered_sg_wg_total: Option<u32> = None;
    let mut lowered_sg_need_id = false;
    {
        let u32_ty_sg = module.types.insert(
            naga::Type { name: None, inner: TypeInner::Scalar(naga::Scalar::U32) },
            naga::Span::UNDEFINED,
        );
        for ep in module.entry_points.iter_mut() {
            if ep.stage != naga::ShaderStage::Compute { continue; }
            let mut removed_sg: Vec<(u32, u32)> = Vec::new(); // (arg_idx, magic)
            let mut has_sg_size = false;
            let mut has_lii = false;
            for (idx, arg) in ep.function.arguments.iter().enumerate() {
                match arg.binding {
                    Some(naga::Binding::BuiltIn(naga::BuiltIn::NumSubgroups)) => {
                        removed_sg.push((idx as u32, 0x564D_5347u32));
                    }
                    Some(naga::Binding::BuiltIn(naga::BuiltIn::SubgroupId)) => {
                        removed_sg.push((idx as u32, 0x564D_5348u32));
                        lowered_sg_need_id = true;
                    }
                    Some(naga::Binding::BuiltIn(naga::BuiltIn::SubgroupSize)) => {
                        has_sg_size = true;
                    }
                    Some(naga::Binding::BuiltIn(naga::BuiltIn::LocalInvocationIndex)) => {
                        has_lii = true;
                    }
                    _ => {}
                }
            }
            if !removed_sg.is_empty() {
                let wg = ep.workgroup_size;
                lowered_sg_wg_total = Some(wg[0].max(1).saturating_mul(wg[1].max(1)).saturating_mul(wg[2].max(1)));
                for (_, expr) in ep.function.expressions.iter_mut() {
                    if let naga::Expression::FunctionArgument(arg_idx) = *expr {
                        if let Some(&(_, magic)) = removed_sg.iter().find(|&&(r, _)| r == arg_idx) {
                            *expr = naga::Expression::Literal(naga::Literal::U32(magic));
                        } else {
                            let shift = removed_sg.iter().filter(|&&(r, _)| r < arg_idx).count() as u32;
                            if shift > 0 {
                                *expr = naga::Expression::FunctionArgument(arg_idx - shift);
                            }
                        }
                    }
                }
                let mut cur = 0u32;
                ep.function.arguments.retain(|_| {
                    let keep = !removed_sg.iter().any(|&(r, _)| r == cur);
                    cur += 1;
                    keep
                });
                if !has_sg_size {
                    ep.function.arguments.push(naga::FunctionArgument {
                        name: Some("_vmia_sg_sz".to_string()),
                        ty: u32_ty_sg,
                        binding: Some(naga::Binding::BuiltIn(naga::BuiltIn::SubgroupSize)),
                    });
                }
                if lowered_sg_need_id && !has_lii {
                    ep.function.arguments.push(naga::FunctionArgument {
                        name: Some("_vmia_sg_lii".to_string()),
                        ty: u32_ty_sg,
                        binding: Some(naga::Binding::BuiltIn(naga::BuiltIn::LocalInvocationIndex)),
                    });
                }
            }
        }
    }
    // Naga v24's validator rejects @builtin(subgroup_size) / @builtin(subgroup_invocation_id) on
    // 2D/3D compute workgroups (InvalidMultiDimensionalSubgroupBuiltIn), even though WebGPU's
    // `enable subgroups;` allows them on any workgroup dimension. Temporarily flatten
    // workgroup_size to [x, 1, 1] during Naga validation + WGSL emission, then restore it.
    let mut restored_sg_wg: Option<[u32; 3]> = None;
    for ep in module.entry_points.iter_mut() {
        if ep.stage == naga::ShaderStage::Compute && (ep.workgroup_size[1] > 1 || ep.workgroup_size[2] > 1) {
            let has_sg_bi = ep.function.arguments.iter().any(|a| matches!(
                a.binding,
                Some(naga::Binding::BuiltIn(naga::BuiltIn::SubgroupSize | naga::BuiltIn::SubgroupInvocationId))
            ));
            if has_sg_bi {
                restored_sg_wg = Some(ep.workgroup_size);
                ep.workgroup_size = [ep.workgroup_size[0], 1, 1];
            }
        }
    }
    // WebGPU WGSL has no var<push_constant>; lower Vulkan PushConstant globals to a dedicated
    // buffer at @group(3) @binding(30), which vk_icd.c populates on vkCmdPushConstants.
    // Use Storage(LOAD) when the type contains arrays with stride not divisible by 16 (e.g.
    // Mesa Zink's gfx_pushconst u32 array with stride=4), which WGSL Uniform forbids.
    fn needs_storage_for_uniform(types: &naga::UniqueArena<naga::Type>, th: naga::Handle<naga::Type>) -> bool {
        match &types[th].inner {
            TypeInner::Array { base, stride, .. } => {
                (*stride % 16) != 0 || needs_storage_for_uniform(types, *base)
            }
            TypeInner::Struct { members, .. } => {
                members.iter().any(|m| needs_storage_for_uniform(types, m.ty))
            }
            _ => false,
        }
    }
    let mut push_space: Option<AddressSpace> = None;
    for (_, gv) in module.global_variables.iter_mut() {
        if gv.space == AddressSpace::PushConstant {
            let space = if needs_storage_for_uniform(&module.types, gv.ty) {
                AddressSpace::Storage { access: naga::StorageAccess::LOAD }
            } else {
                AddressSpace::Uniform
            };
            gv.space = space;
            gv.binding = Some(naga::ResourceBinding { group: 3, binding: 30 });
            push_space = Some(space);
        }
    }
    if let Some(target_space) = push_space {
        let mut ptr_patches = Vec::new();
        for (th, ty) in module.types.iter() {
            if let TypeInner::Pointer { base, space: AddressSpace::PushConstant } = ty.inner {
                ptr_patches.push((th, naga::Type {
                    name: ty.name.clone(),
                    inner: TypeInner::Pointer { base, space: target_space },
                }));
            }
        }
        for (th, mut new_ty) in ptr_patches {
            if module.types.get(&new_ty).is_some() {
                new_ty.name = Some(format!("_vmia_pc_ptr_{}", th.index()));
            }
            module.types.replace(th, new_ty);
        }
    }
    // WGSL's `&&` and `||` only accept scalar `bool`, whereas SPIR-V OpLogicalAnd / OpLogicalOr
    // also accept `vecN<bool>` (component-wise). Lower vector LogicalAnd/LogicalOr to And /
    // InclusiveOr (`&` / `|`), which WGSL supports on `vecN<bool>`.
    fn expr_is_vector(
        func: &naga::Function,
        types: &naga::UniqueArena<naga::Type>,
        globals: &naga::Arena<naga::GlobalVariable>,
        h: naga::Handle<naga::Expression>,
        depth: u32,
    ) -> bool {
        if depth > 16 {
            return false;
        }
        match &func.expressions[h] {
            naga::Expression::Splat { .. }
            | naga::Expression::Compose { .. }
            | naga::Expression::Swizzle { .. } => true,
            naga::Expression::Binary { left, right, .. } => {
                expr_is_vector(func, types, globals, *left, depth + 1)
                    || expr_is_vector(func, types, globals, *right, depth + 1)
            }
            naga::Expression::Unary { expr, .. } => {
                expr_is_vector(func, types, globals, *expr, depth + 1)
            }
            naga::Expression::Select { accept, reject, .. } => {
                expr_is_vector(func, types, globals, *accept, depth + 1)
                    || expr_is_vector(func, types, globals, *reject, depth + 1)
            }
            naga::Expression::As { expr, .. } => {
                expr_is_vector(func, types, globals, *expr, depth + 1)
            }
            naga::Expression::LocalVariable(lv) => {
                matches!(types[func.local_variables[*lv].ty].inner, TypeInner::Vector { .. })
            }
            naga::Expression::GlobalVariable(gv) => {
                matches!(types[globals[*gv].ty].inner, TypeInner::Vector { .. })
            }
            naga::Expression::FunctionArgument(idx) => {
                matches!(types[func.arguments[*idx as usize].ty].inner, TypeInner::Vector { .. })
            }
            naga::Expression::Load { pointer } => {
                expr_is_vector(func, types, globals, *pointer, depth + 1)
            }
            _ => false,
        }
    }
    fn lower_vec_logical_ops(
        func: &mut naga::Function,
        types: &naga::UniqueArena<naga::Type>,
        globals: &naga::Arena<naga::GlobalVariable>,
    ) {
        let mut patches = Vec::new();
        for (h, expr) in func.expressions.iter() {
            if let naga::Expression::Binary { op, left, right } = expr {
                if matches!(op, naga::BinaryOperator::LogicalAnd | naga::BinaryOperator::LogicalOr)
                    && (expr_is_vector(func, types, globals, *left, 0)
                        || expr_is_vector(func, types, globals, *right, 0))
                {
                    let new_op = if *op == naga::BinaryOperator::LogicalAnd {
                        naga::BinaryOperator::And
                    } else {
                        naga::BinaryOperator::InclusiveOr
                    };
                    patches.push((h, new_op));
                }
            }
        }
        for (h, new_op) in patches {
            if let naga::Expression::Binary { op, .. } = &mut func.expressions[h] {
                *op = new_op;
            }
        }
    }
    // Sanitize non-finite float literals (NaN/Inf) in global and function expressions:
    // SPIR-V allows OpConstant NaN (e.g. folded 0.0/0.0), which WGSL/Naga forbids.
    for (_, expr) in module.global_expressions.iter_mut() {
        match expr {
            naga::Expression::Literal(naga::Literal::F32(v)) if !v.is_finite() => *v = 0.0,
            naga::Expression::Literal(naga::Literal::F64(v)) if !v.is_finite() => *v = 0.0,
            _ => {}
        }
    }
    fn sanitize_non_finite_exprs(func: &mut naga::Function) {
        for (_, expr) in func.expressions.iter_mut() {
            match expr {
                naga::Expression::Literal(naga::Literal::F32(v)) if !v.is_finite() => *v = 0.0,
                naga::Expression::Literal(naga::Literal::F64(v)) if !v.is_finite() => *v = 0.0,
                _ => {}
            }
        }
    }
    // Topological lowering of:
    //  1) Expression::ImageSample on Uint/Sint sampled textures -> ImageLoad
    //  2) Expression::ImageQuery::Size on 2DArray textures -> vec3<u32>(Size, NumLayers)
    //     (fixes Naga 24's SPV-in TODO where OpImageQuerySizeLod on 2DArray returns vec2 instead of vec3)
    let vec3_u32_ty = module.types.insert(
        naga::Type {
            name: None,
            inner: TypeInner::Vector { size: naga::VectorSize::Tri, scalar: naga::Scalar::U32 },
        },
        naga::Span::UNDEFINED,
    );
    let vec2_u32_ty = module.types.insert(
        naga::Type {
            name: None,
            inner: TypeInner::Vector { size: naga::VectorSize::Bi, scalar: naga::Scalar::U32 },
        },
        naga::Span::UNDEFINED,
    );
    let vec2_f32_ty = module.types.insert(
        naga::Type {
            name: None,
            inner: TypeInner::Vector { size: naga::VectorSize::Bi, scalar: naga::Scalar::F32 },
        },
        naga::Span::UNDEFINED,
    );
    let vec2_i32_ty = module.types.insert(
        naga::Type {
            name: None,
            inner: TypeInner::Vector { size: naga::VectorSize::Bi, scalar: naga::Scalar::I32 },
        },
        naga::Span::UNDEFINED,
    );
    // Promote ImageDimension::D1 globals that are sampled with SampleLevel::Bias to ImageDimension::D2
    // BEFORE Naga validation, because Naga rejects InvalidSampleLevelBiasDimension(D1).
    let mut d1_bias_gvs: Vec<Handle<naga::GlobalVariable>> = Vec::new();
    {
        let mut scan_fn = |func: &naga::Function| {
            for (_, expr) in func.expressions.iter() {
                if let naga::Expression::ImageSample { image, level: naga::SampleLevel::Bias(_), .. } = expr {
                    if let naga::Expression::GlobalVariable(gv) = func.expressions[*image] {
                        if let TypeInner::Image { dim: naga::ImageDimension::D1, .. } = module.types[module.global_variables[gv].ty].inner {
                            if !d1_bias_gvs.contains(&gv) {
                                d1_bias_gvs.push(gv);
                            }
                        }
                    }
                }
            }
        };
        for (_, f) in module.functions.iter() { scan_fn(f); }
        for ep in module.entry_points.iter() { scan_fn(&ep.function); }
        for &gv in &d1_bias_gvs {
            if let TypeInner::Image { arrayed, class, .. } = module.types[module.global_variables[gv].ty].inner {
                let d2_ty = module.types.insert(
                    naga::Type {
                        name: None,
                        inner: TypeInner::Image { dim: naga::ImageDimension::D2, arrayed, class },
                    },
                    naga::Span::UNDEFINED,
                );
                module.global_variables[gv].ty = d2_ty;
            }
        }
    }
    // Lower sampled integer cube and cube-array textures (isamplerCube[Array] / usamplerCube[Array])
    // to texture_2d_array<i32/u32> because WGSL has no textureLoad(texture_cube[_array]<i32/u32>).
    // WebGPU binds the 6*N-layer cube image as a '2d-array' view automatically, and
    // lower_int_image_samples projects (x,y,z[,layer]) -> (uv, layer*6 + face).
    let mut int_cube_gvs: Vec<Handle<naga::GlobalVariable>> = Vec::new();
    let mut int_cube_arr_gvs: Vec<Handle<naga::GlobalVariable>> = Vec::new();
    {
        let mut cube_updates: Vec<(Handle<naga::GlobalVariable>, naga::ScalarKind, bool)> = Vec::new();
        for (gvh, gv) in module.global_variables.iter() {
            if let TypeInner::Image {
                dim: naga::ImageDimension::Cube,
                arrayed,
                class: naga::ImageClass::Sampled { kind: kind @ (naga::ScalarKind::Uint | naga::ScalarKind::Sint), multi: false },
            } = module.types[gv.ty].inner
            {
                cube_updates.push((gvh, kind, arrayed));
            }
        }
        for (gvh, kind, arrayed) in cube_updates {
            let arr_ty = module.types.insert(
                naga::Type {
                    name: None,
                    inner: TypeInner::Image {
                        dim: naga::ImageDimension::D2,
                        arrayed: true,
                        class: naga::ImageClass::Sampled { kind, multi: false },
                    },
                },
                naga::Span::UNDEFINED,
            );
            module.global_variables[gvh].ty = arr_ty;
            int_cube_gvs.push(gvh);
            if arrayed {
                int_cube_arr_gvs.push(gvh);
            }
        }
    }
    fn lower_int_image_samples(
        func: &mut naga::Function,
        types: &naga::UniqueArena<naga::Type>,
        constants: &naga::Arena<naga::Constant>,
        globals: &naga::Arena<naga::GlobalVariable>,
        vec3_u32_ty: Handle<naga::Type>,
        vec2_u32_ty: Handle<naga::Type>,
        vec2_f32_ty: Handle<naga::Type>,
        vec2_i32_ty: Handle<naga::Type>,
        cube_storage_bindings: &[(u32, u32, bool)],
        int_cube_gvs: &[Handle<naga::GlobalVariable>],
        int_cube_arr_gvs: &[Handle<naga::GlobalVariable>],
        d1_bias_gvs: &[Handle<naga::GlobalVariable>],
        is_fragment: bool,
    ) {
        let mut targets = Vec::new();
        let mut d1_sample_targets = Vec::new();
        let mut d1_size_targets = Vec::new();
        let mut arr_size_targets = Vec::new();
        let mut arr1d_size_targets = Vec::new();
        let mut int_cube_arr_size_targets = Vec::new();
        let mut arr_idx_targets = Vec::new();
        for (h, expr) in func.expressions.iter() {
            if let naga::Expression::ImageSample { image, array_index, .. } = expr {
                if let Some(arr_h) = array_index {
                    if matches!(
                        func.expressions[*arr_h],
                        naga::Expression::As { kind: naga::ScalarKind::Sint, convert: Some(4), .. }
                    ) && !arr_idx_targets.contains(arr_h)
                    {
                        arr_idx_targets.push(*arr_h);
                    }
                }
                if let naga::Expression::GlobalVariable(gv) = &func.expressions[*image] {
                    if let TypeInner::Image {
                        class: naga::ImageClass::Sampled {
                            kind: naga::ScalarKind::Uint | naga::ScalarKind::Sint,
                            multi: false,
                        },
                        ..
                    } = types[globals[*gv].ty].inner
                    {
                        targets.push(h);
                    } else if d1_bias_gvs.contains(gv) {
                        d1_sample_targets.push(h);
                    }
                }
            } else if let naga::Expression::ImageQuery { image, query: naga::ImageQuery::Size { .. } } = expr {
                if let naga::Expression::GlobalVariable(gv) = &func.expressions[*image] {
                    if d1_bias_gvs.contains(gv) {
                        d1_size_targets.push(h);
                    } else if int_cube_arr_gvs.contains(gv) {
                        int_cube_arr_size_targets.push(h);
                    } else {
                        let cube_st_arr = globals[*gv]
                            .binding
                            .as_ref()
                            .and_then(|rb| {
                                cube_storage_bindings
                                    .iter()
                                    .find(|&&(s, b, _)| s == rb.group && b == rb.binding)
                                    .map(|&(_, _, arr)| arr)
                            });
                        if cube_st_arr == Some(true) {
                            int_cube_arr_size_targets.push(h);
                        } else if cube_st_arr.is_none() && !int_cube_gvs.contains(gv) {
                            match types[globals[*gv].ty].inner {
                                TypeInner::Image { dim: naga::ImageDimension::D2 | naga::ImageDimension::Cube, arrayed: true, .. } => {
                                    arr_size_targets.push(h);
                                }
                                TypeInner::Image { dim: naga::ImageDimension::D1, arrayed: true, .. } => {
                                    arr1d_size_targets.push(h);
                                }
                                _ => {}
                            }
                        }
                    }
                }
            }
        }
        let mut bit_cmp_targets = false;
        for (_, expr) in func.expressions.iter() {
            if let naga::Expression::Binary { left, right, .. } = expr {
                let bm = |eh: naga::Handle<naga::Expression>| {
                    matches!(
                        func.expressions[eh],
                        naga::Expression::Math {
                            fun: naga::MathFunction::FirstTrailingBit
                                | naga::MathFunction::FirstLeadingBit
                                | naga::MathFunction::CountOneBits,
                            ..
                        }
                    )
                };
                let si = |eh: naga::Handle<naga::Expression>| match func.expressions[eh] {
                    naga::Expression::Literal(naga::Literal::I32(_))
                    | naga::Expression::As { kind: naga::ScalarKind::Sint, .. } => true,
                    naga::Expression::Constant(ch) => {
                        types[constants[ch].ty].inner == naga::TypeInner::Scalar(naga::Scalar::I32)
                    }
                    _ => false,
                };
                if (bm(*left) && si(*right)) || (bm(*right) && si(*left)) {
                    bit_cmp_targets = true;
                    break;
                }
            }
        }
        if targets.is_empty() && d1_sample_targets.is_empty() && d1_size_targets.is_empty() && arr_size_targets.is_empty() && arr1d_size_targets.is_empty() && int_cube_arr_size_targets.is_empty() && arr_idx_targets.is_empty() && !bit_cmp_targets {
            return;
        }
        let old_exprs = std::mem::take(&mut func.expressions);
        let mut new_exprs = naga::Arena::<naga::Expression>::new();
        let mut map: Vec<naga::Handle<naga::Expression>> = Vec::with_capacity(old_exprs.len());
        let mut extra_emits: Vec<(naga::Handle<naga::Expression>, naga::Range<naga::Expression>)> = Vec::new();
        let r = |m: &[naga::Handle<naga::Expression>], h: naga::Handle<naga::Expression>| -> naga::Handle<naga::Expression> {
            m[h.index()]
        };
        let ro = |m: &[naga::Handle<naga::Expression>], o: Option<naga::Handle<naga::Expression>>| {
            o.map(|h| m[h.index()])
        };
        for (old_h, old_e_ref) in old_exprs.iter() {
            let old_e = old_e_ref.clone();
            if arr_idx_targets.contains(&old_h) {
                if let naga::Expression::As { expr: f32_e, kind: naga::ScalarKind::Sint, convert: Some(4) } = old_e {
                    let m_f32 = r(&map, f32_e);
                    // Vulkan spec 16.3.1: array layer selection uses floor(a + 0.5) (nearest),
                    // whereas Naga's SPIR-V frontend emits truncating i32(a).
                    let half = new_exprs.append(naga::Expression::Literal(naga::Literal::F32(0.5)), naga::Span::UNDEFINED);
                    let plus_half = new_exprs.append(
                        naga::Expression::Binary { op: naga::BinaryOperator::Add, left: m_f32, right: half },
                        naga::Span::UNDEFINED,
                    );
                    let floored = new_exprs.append(
                        naga::Expression::Math {
                            fun: naga::MathFunction::Floor,
                            arg: plus_half,
                            arg1: None,
                            arg2: None,
                            arg3: None,
                        },
                        naga::Span::UNDEFINED,
                    );
                    let new_h = new_exprs.append(
                        naga::Expression::As { expr: floored, kind: naga::ScalarKind::Sint, convert: Some(4) },
                        naga::Span::UNDEFINED,
                    );
                    extra_emits.push((new_h, naga::Range::new_from_bounds(plus_half, floored)));
                    map.push(new_h);
                    continue;
                }
            }
            if int_cube_arr_size_targets.contains(&old_h) {
                if let naga::Expression::ImageQuery { image, query: naga::ImageQuery::Size { level } } = old_e {
                    let m_img = r(&map, image);
                    let m_lvl = ro(&map, level);
                    let six_u = new_exprs.append(naga::Expression::Literal(naga::Literal::U32(6)), naga::Span::UNDEFINED);
                    let sz_h = new_exprs.append(
                        naga::Expression::ImageQuery { image: m_img, query: naga::ImageQuery::Size { level: m_lvl } },
                        naga::Span::UNDEFINED,
                    );
                    let nl_h = new_exprs.append(
                        naga::Expression::ImageQuery { image: m_img, query: naga::ImageQuery::NumLayers },
                        naga::Span::UNDEFINED,
                    );
                    let cubes_h = new_exprs.append(
                        naga::Expression::Binary { op: naga::BinaryOperator::Divide, left: nl_h, right: six_u },
                        naga::Span::UNDEFINED,
                    );
                    let new_h = new_exprs.append(
                        naga::Expression::Compose { ty: vec3_u32_ty, components: vec![sz_h, cubes_h] },
                        naga::Span::UNDEFINED,
                    );
                    extra_emits.push((new_h, naga::Range::new_from_bounds(sz_h, cubes_h)));
                    map.push(new_h);
                    continue;
                }
            }
            if arr1d_size_targets.contains(&old_h) {
                if let naga::Expression::ImageQuery { image, query: naga::ImageQuery::Size { level } } = old_e {
                    let m_img = r(&map, image);
                    let m_lvl = ro(&map, level);
                    let sz_h = new_exprs.append(
                        naga::Expression::ImageQuery { image: m_img, query: naga::ImageQuery::Size { level: m_lvl } },
                        naga::Span::UNDEFINED,
                    );
                    let nl_h = new_exprs.append(
                        naga::Expression::ImageQuery { image: m_img, query: naga::ImageQuery::NumLayers },
                        naga::Span::UNDEFINED,
                    );
                    let new_h = new_exprs.append(
                        naga::Expression::Compose { ty: vec2_u32_ty, components: vec![sz_h, nl_h] },
                        naga::Span::UNDEFINED,
                    );
                    extra_emits.push((new_h, naga::Range::new_from_bounds(sz_h, nl_h)));
                    map.push(new_h);
                    continue;
                }
            }
            if arr_size_targets.contains(&old_h) {
                if let naga::Expression::ImageQuery { image, query: naga::ImageQuery::Size { level } } = old_e {
                    let m_img = r(&map, image);
                    let m_lvl = ro(&map, level);
                    let sz_h = new_exprs.append(
                        naga::Expression::ImageQuery { image: m_img, query: naga::ImageQuery::Size { level: m_lvl } },
                        naga::Span::UNDEFINED,
                    );
                    let nl_h = new_exprs.append(
                        naga::Expression::ImageQuery { image: m_img, query: naga::ImageQuery::NumLayers },
                        naga::Span::UNDEFINED,
                    );
                    let new_h = new_exprs.append(
                        naga::Expression::Compose { ty: vec3_u32_ty, components: vec![sz_h, nl_h] },
                        naga::Span::UNDEFINED,
                    );
                    extra_emits.push((new_h, naga::Range::new_from_bounds(sz_h, nl_h)));
                    map.push(new_h);
                    continue;
                }
            }
            if d1_size_targets.contains(&old_h) {
                if let naga::Expression::ImageQuery { image, query: naga::ImageQuery::Size { level } } = old_e {
                    let m_img = r(&map, image);
                    let m_lvl = ro(&map, level);
                    let sz_h = new_exprs.append(
                        naga::Expression::ImageQuery { image: m_img, query: naga::ImageQuery::Size { level: m_lvl } },
                        naga::Span::UNDEFINED,
                    );
                    let new_h = new_exprs.append(
                        naga::Expression::AccessIndex { base: sz_h, index: 0 },
                        naga::Span::UNDEFINED,
                    );
                    extra_emits.push((new_h, naga::Range::new_from_bounds(sz_h, sz_h)));
                    map.push(new_h);
                    continue;
                }
            }
            if d1_sample_targets.contains(&old_h) {
                if let naga::Expression::ImageSample { image, sampler, gather, coordinate, array_index, offset, level, depth_ref } = old_e {
                    let m_img = r(&map, image);
                    let m_samp = r(&map, sampler);
                    let m_coord = r(&map, coordinate);
                    let m_arr = ro(&map, array_index);
                    let m_dref = ro(&map, depth_ref);
                    let half_f = new_exprs.append(naga::Expression::Literal(naga::Literal::F32(0.5)), naga::Span::UNDEFINED);
                    let zero_f = new_exprs.append(naga::Expression::Literal(naga::Literal::F32(0.0)), naga::Span::UNDEFINED);
                    let zero_i = new_exprs.append(naga::Expression::Literal(naga::Literal::I32(0)), naga::Span::UNDEFINED);
                    let coord2 = new_exprs.append(
                        naga::Expression::Compose { ty: vec2_f32_ty, components: vec![m_coord, half_f] },
                        naga::Span::UNDEFINED,
                    );
                    let mut last_emit = coord2;
                    let m_off = offset.map(|o| {
                        let mo = r(&map, o);
                        let c = new_exprs.append(
                            naga::Expression::Compose { ty: vec2_i32_ty, components: vec![mo, zero_i] },
                            naga::Span::UNDEFINED,
                        );
                        last_emit = c;
                        c
                    });
                    let m_lvl = match level {
                        naga::SampleLevel::Auto => naga::SampleLevel::Auto,
                        naga::SampleLevel::Zero => naga::SampleLevel::Zero,
                        naga::SampleLevel::Exact(h) => naga::SampleLevel::Exact(r(&map, h)),
                        naga::SampleLevel::Bias(h) => naga::SampleLevel::Bias(r(&map, h)),
                        naga::SampleLevel::Gradient { x, y } => {
                            let mx = r(&map, x);
                            let my = r(&map, y);
                            let gx = new_exprs.append(naga::Expression::Compose { ty: vec2_f32_ty, components: vec![mx, zero_f] }, naga::Span::UNDEFINED);
                            let gy = new_exprs.append(naga::Expression::Compose { ty: vec2_f32_ty, components: vec![my, zero_f] }, naga::Span::UNDEFINED);
                            last_emit = gy;
                            naga::SampleLevel::Gradient { x: gx, y: gy }
                        }
                    };
                    let new_h = new_exprs.append(
                        naga::Expression::ImageSample {
                            image: m_img,
                            sampler: m_samp,
                            gather,
                            coordinate: coord2,
                            array_index: m_arr,
                            offset: m_off,
                            level: m_lvl,
                            depth_ref: m_dref,
                        },
                        naga::Span::UNDEFINED,
                    );
                    extra_emits.push((new_h, naga::Range::new_from_bounds(coord2, last_emit)));
                    map.push(new_h);
                    continue;
                }
            }
            if targets.contains(&old_h) {
                if let naga::Expression::ImageSample { image, coordinate, array_index, level, .. } = old_e {
                    let is_int_cube = matches!(
                        old_exprs[image],
                        naga::Expression::GlobalVariable(gv) if int_cube_gvs.contains(&gv)
                    );
                    let is_int_3d = matches!(
                        old_exprs[image],
                        naga::Expression::GlobalVariable(gv)
                            if matches!(types[globals[gv].ty].inner, TypeInner::Image { dim: naga::ImageDimension::D3, .. })
                    );
                    let m_img = r(&map, image);
                    let m_coord = r(&map, coordinate);
                    let m_arr = ro(&map, array_index);
                    // Allocate ALL Literal expressions first so extra_emits range never contains a Literal.
                    let zero_i = new_exprs.append(naga::Expression::Literal(naga::Literal::I32(0)), naga::Span::UNDEFINED);
                    let one_i = new_exprs.append(naga::Expression::Literal(naga::Literal::I32(1)), naga::Span::UNDEFINED);
                    let half_f = new_exprs.append(naga::Expression::Literal(naga::Literal::F32(0.5)), naga::Span::UNDEFINED);
                    let eps_f = new_exprs.append(naga::Expression::Literal(naga::Literal::F32(1e-6)), naga::Span::UNDEFINED);
                    let (zero_f, one_f, max_uv_f, i2, i3, i4, i5, i6) = if is_int_cube || is_int_3d {
                        (
                            new_exprs.append(naga::Expression::Literal(naga::Literal::F32(0.0)), naga::Span::UNDEFINED),
                            new_exprs.append(naga::Expression::Literal(naga::Literal::F32(1.0)), naga::Span::UNDEFINED),
                            new_exprs.append(naga::Expression::Literal(naga::Literal::F32(0.9999999)), naga::Span::UNDEFINED),
                            new_exprs.append(naga::Expression::Literal(naga::Literal::I32(2)), naga::Span::UNDEFINED),
                            new_exprs.append(naga::Expression::Literal(naga::Literal::I32(3)), naga::Span::UNDEFINED),
                            new_exprs.append(naga::Expression::Literal(naga::Literal::I32(4)), naga::Span::UNDEFINED),
                            new_exprs.append(naga::Expression::Literal(naga::Literal::I32(5)), naga::Span::UNDEFINED),
                            new_exprs.append(naga::Expression::Literal(naga::Literal::I32(6)), naga::Span::UNDEFINED),
                        )
                    } else {
                        (zero_i, zero_i, zero_i, zero_i, zero_i, zero_i, zero_i, zero_i)
                    };
                    let mut first_emit: Option<naga::Handle<naga::Expression>> = None;
                    let mut track = |h: naga::Handle<naga::Expression>| -> naga::Handle<naga::Expression> {
                        if first_emit.is_none() { first_emit = Some(h); }
                        h
                    };
                    // Project cube 3D direction (x, y, z) -> (uv: vec2<f32>, face: i32, ma: f32)
                    let (uv_or_coord, final_arr, cube_ma) = if is_int_cube {
                        let cx = track(new_exprs.append(naga::Expression::AccessIndex { base: m_coord, index: 0 }, naga::Span::UNDEFINED));
                        let cy = track(new_exprs.append(naga::Expression::AccessIndex { base: m_coord, index: 1 }, naga::Span::UNDEFINED));
                        let cz = track(new_exprs.append(naga::Expression::AccessIndex { base: m_coord, index: 2 }, naga::Span::UNDEFINED));
                        let ax = track(new_exprs.append(naga::Expression::Math { fun: naga::MathFunction::Abs, arg: cx, arg1: None, arg2: None, arg3: None }, naga::Span::UNDEFINED));
                        let ay = track(new_exprs.append(naga::Expression::Math { fun: naga::MathFunction::Abs, arg: cy, arg1: None, arg2: None, arg3: None }, naga::Span::UNDEFINED));
                        let az = track(new_exprs.append(naga::Expression::Math { fun: naga::MathFunction::Abs, arg: cz, arg1: None, arg2: None, arg3: None }, naga::Span::UNDEFINED));
                        let x_ge_y = track(new_exprs.append(naga::Expression::Binary { op: naga::BinaryOperator::GreaterEqual, left: ax, right: ay }, naga::Span::UNDEFINED));
                        let x_ge_z = track(new_exprs.append(naga::Expression::Binary { op: naga::BinaryOperator::GreaterEqual, left: ax, right: az }, naga::Span::UNDEFINED));
                        let is_x = track(new_exprs.append(naga::Expression::Binary { op: naga::BinaryOperator::LogicalAnd, left: x_ge_y, right: x_ge_z }, naga::Span::UNDEFINED));
                        let not_x = track(new_exprs.append(naga::Expression::Unary { op: naga::UnaryOperator::LogicalNot, expr: is_x }, naga::Span::UNDEFINED));
                        let y_ge_z = track(new_exprs.append(naga::Expression::Binary { op: naga::BinaryOperator::GreaterEqual, left: ay, right: az }, naga::Span::UNDEFINED));
                        let is_y = track(new_exprs.append(naga::Expression::Binary { op: naga::BinaryOperator::LogicalAnd, left: not_x, right: y_ge_z }, naga::Span::UNDEFINED));
                        let x_pos = track(new_exprs.append(naga::Expression::Binary { op: naga::BinaryOperator::GreaterEqual, left: cx, right: zero_f }, naga::Span::UNDEFINED));
                        let y_pos = track(new_exprs.append(naga::Expression::Binary { op: naga::BinaryOperator::GreaterEqual, left: cy, right: zero_f }, naga::Span::UNDEFINED));
                        let z_pos = track(new_exprs.append(naga::Expression::Binary { op: naga::BinaryOperator::GreaterEqual, left: cz, right: zero_f }, naga::Span::UNDEFINED));
                        let neg_x = track(new_exprs.append(naga::Expression::Unary { op: naga::UnaryOperator::Negate, expr: cx }, naga::Span::UNDEFINED));
                        let neg_y = track(new_exprs.append(naga::Expression::Unary { op: naga::UnaryOperator::Negate, expr: cy }, naga::Span::UNDEFINED));
                        let neg_z = track(new_exprs.append(naga::Expression::Unary { op: naga::UnaryOperator::Negate, expr: cz }, naga::Span::UNDEFINED));
                        let sc_x = track(new_exprs.append(naga::Expression::Select { condition: x_pos, accept: neg_z, reject: cz }, naga::Span::UNDEFINED));
                        let sc_z = track(new_exprs.append(naga::Expression::Select { condition: z_pos, accept: cx, reject: neg_x }, naga::Span::UNDEFINED));
                        let sc_yz = track(new_exprs.append(naga::Expression::Select { condition: is_y, accept: cx, reject: sc_z }, naga::Span::UNDEFINED));
                        let sc = track(new_exprs.append(naga::Expression::Select { condition: is_x, accept: sc_x, reject: sc_yz }, naga::Span::UNDEFINED));
                        let tc_y = track(new_exprs.append(naga::Expression::Select { condition: y_pos, accept: cz, reject: neg_z }, naga::Span::UNDEFINED));
                        let tc = track(new_exprs.append(naga::Expression::Select { condition: is_y, accept: tc_y, reject: neg_y }, naga::Span::UNDEFINED));
                        let ma_yz = track(new_exprs.append(naga::Expression::Select { condition: is_y, accept: ay, reject: az }, naga::Span::UNDEFINED));
                        let ma = track(new_exprs.append(naga::Expression::Select { condition: is_x, accept: ax, reject: ma_yz }, naga::Span::UNDEFINED));
                        let safe_ma = track(new_exprs.append(naga::Expression::Math { fun: naga::MathFunction::Max, arg: ma, arg1: Some(eps_f), arg2: None, arg3: None }, naga::Span::UNDEFINED));
                        let face_x = track(new_exprs.append(naga::Expression::Select { condition: x_pos, accept: zero_i, reject: one_i }, naga::Span::UNDEFINED));
                        let face_y = track(new_exprs.append(naga::Expression::Select { condition: y_pos, accept: i2, reject: i3 }, naga::Span::UNDEFINED));
                        let face_z = track(new_exprs.append(naga::Expression::Select { condition: z_pos, accept: i4, reject: i5 }, naga::Span::UNDEFINED));
                        let face_yz = track(new_exprs.append(naga::Expression::Select { condition: is_y, accept: face_y, reject: face_z }, naga::Span::UNDEFINED));
                        let face = track(new_exprs.append(naga::Expression::Select { condition: is_x, accept: face_x, reject: face_yz }, naga::Span::UNDEFINED));
                        let sc_div = track(new_exprs.append(naga::Expression::Binary { op: naga::BinaryOperator::Divide, left: sc, right: safe_ma }, naga::Span::UNDEFINED));
                        let tc_div = track(new_exprs.append(naga::Expression::Binary { op: naga::BinaryOperator::Divide, left: tc, right: safe_ma }, naga::Span::UNDEFINED));
                        let u_p1 = track(new_exprs.append(naga::Expression::Binary { op: naga::BinaryOperator::Add, left: sc_div, right: one_f }, naga::Span::UNDEFINED));
                        let v_p1 = track(new_exprs.append(naga::Expression::Binary { op: naga::BinaryOperator::Add, left: tc_div, right: one_f }, naga::Span::UNDEFINED));
                        let u_raw = track(new_exprs.append(naga::Expression::Binary { op: naga::BinaryOperator::Multiply, left: u_p1, right: half_f }, naga::Span::UNDEFINED));
                        let v_raw = track(new_exprs.append(naga::Expression::Binary { op: naga::BinaryOperator::Multiply, left: v_p1, right: half_f }, naga::Span::UNDEFINED));
                        let u_c = track(new_exprs.append(naga::Expression::Math { fun: naga::MathFunction::Clamp, arg: u_raw, arg1: Some(zero_f), arg2: Some(max_uv_f), arg3: None }, naga::Span::UNDEFINED));
                        let v_c = track(new_exprs.append(naga::Expression::Math { fun: naga::MathFunction::Clamp, arg: v_raw, arg1: Some(zero_f), arg2: Some(max_uv_f), arg3: None }, naga::Span::UNDEFINED));
                        let uv = track(new_exprs.append(naga::Expression::Compose { ty: vec2_f32_ty, components: vec![u_c, v_c] }, naga::Span::UNDEFINED));
                        let final_face = if let Some(arr_h) = m_arr {
                            let nl = track(new_exprs.append(naga::Expression::ImageQuery { image: m_img, query: naga::ImageQuery::NumLayers }, naga::Span::UNDEFINED));
                            let nl_i = track(new_exprs.append(naga::Expression::As { expr: nl, kind: naga::ScalarKind::Sint, convert: Some(4) }, naga::Span::UNDEFINED));
                            let ncubes = track(new_exprs.append(naga::Expression::Binary { op: naga::BinaryOperator::Divide, left: nl_i, right: i6 }, naga::Span::UNDEFINED));
                            let max_c = track(new_exprs.append(naga::Expression::Binary { op: naga::BinaryOperator::Subtract, left: ncubes, right: one_i }, naga::Span::UNDEFINED));
                            let arr_c = track(new_exprs.append(naga::Expression::Math { fun: naga::MathFunction::Clamp, arg: arr_h, arg1: Some(zero_i), arg2: Some(max_c), arg3: None }, naga::Span::UNDEFINED));
                            let base_l = track(new_exprs.append(naga::Expression::Binary { op: naga::BinaryOperator::Multiply, left: arr_c, right: i6 }, naga::Span::UNDEFINED));
                            track(new_exprs.append(naga::Expression::Binary { op: naga::BinaryOperator::Add, left: base_l, right: face }, naga::Span::UNDEFINED))
                        } else {
                            face
                        };
                        (uv, Some(final_face), Some(safe_ma))
                    } else if is_int_3d {
                        let z3 = track(new_exprs.append(naga::Expression::Splat { size: naga::VectorSize::Tri, value: zero_f }, naga::Span::UNDEFINED));
                        let m3 = track(new_exprs.append(naga::Expression::Splat { size: naga::VectorSize::Tri, value: max_uv_f }, naga::Span::UNDEFINED));
                        let clamped = track(new_exprs.append(
                            naga::Expression::Math { fun: naga::MathFunction::Clamp, arg: m_coord, arg1: Some(z3), arg2: Some(m3), arg3: None },
                            naga::Span::UNDEFINED,
                        ));
                        (clamped, None, None)
                    } else {
                        let wrapped = track(new_exprs.append(
                            naga::Expression::Math { fun: naga::MathFunction::Fract, arg: m_coord, arg1: None, arg2: None, arg3: None },
                            naga::Span::UNDEFINED,
                        ));
                        let clamped_arr = m_arr.map(|arr_h| {
                            let nl = track(new_exprs.append(naga::Expression::ImageQuery { image: m_img, query: naga::ImageQuery::NumLayers }, naga::Span::UNDEFINED));
                            let nl_i = track(new_exprs.append(naga::Expression::As { expr: nl, kind: naga::ScalarKind::Sint, convert: Some(4) }, naga::Span::UNDEFINED));
                            let max_l = track(new_exprs.append(naga::Expression::Binary { op: naga::BinaryOperator::Subtract, left: nl_i, right: one_i }, naga::Span::UNDEFINED));
                            track(new_exprs.append(naga::Expression::Math { fun: naga::MathFunction::Clamp, arg: arr_h, arg1: Some(zero_i), arg2: Some(max_l), arg3: None }, naga::Span::UNDEFINED))
                        });
                        (wrapped, clamped_arr, None)
                    };
                    // Compute mip level for Exact(lod) and Gradient { x, y }
                    let lvl_i = match level {
                        naga::SampleLevel::Exact(lod_h) => {
                            let m_lod = r(&map, lod_h);
                            let lod_p = track(new_exprs.append(naga::Expression::Binary { op: naga::BinaryOperator::Add, left: m_lod, right: half_f }, naga::Span::UNDEFINED));
                            let lod_fl = track(new_exprs.append(naga::Expression::Math { fun: naga::MathFunction::Floor, arg: lod_p, arg1: None, arg2: None, arg3: None }, naga::Span::UNDEFINED));
                            let lod_s = track(new_exprs.append(naga::Expression::As { expr: lod_fl, kind: naga::ScalarKind::Sint, convert: Some(4) }, naga::Span::UNDEFINED));
                            let nl = track(new_exprs.append(naga::Expression::ImageQuery { image: m_img, query: naga::ImageQuery::NumLevels }, naga::Span::UNDEFINED));
                            let nl_i = track(new_exprs.append(naga::Expression::As { expr: nl, kind: naga::ScalarKind::Sint, convert: Some(4) }, naga::Span::UNDEFINED));
                            let max_l = track(new_exprs.append(naga::Expression::Binary { op: naga::BinaryOperator::Subtract, left: nl_i, right: one_i }, naga::Span::UNDEFINED));
                            track(new_exprs.append(naga::Expression::Math { fun: naga::MathFunction::Clamp, arg: lod_s, arg1: Some(zero_i), arg2: Some(max_l), arg3: None }, naga::Span::UNDEFINED))
                        }
                        naga::SampleLevel::Gradient { x, y } => {
                            let m_dx = r(&map, x);
                            let m_dy = r(&map, y);
                            let sz0 = track(new_exprs.append(naga::Expression::ImageQuery { image: m_img, query: naga::ImageQuery::Size { level: Some(zero_i) } }, naga::Span::UNDEFINED));
                            let sz0_f = track(new_exprs.append(naga::Expression::As { expr: sz0, kind: naga::ScalarKind::Float, convert: Some(4) }, naga::Span::UNDEFINED));
                            let rho = if let Some(safe_ma) = cube_ma {
                                let sz0_x = track(new_exprs.append(naga::Expression::AccessIndex { base: sz0_f, index: 0 }, naga::Span::UNDEFINED));
                                let len_x = track(new_exprs.append(naga::Expression::Math { fun: naga::MathFunction::Length, arg: m_dx, arg1: None, arg2: None, arg3: None }, naga::Span::UNDEFINED));
                                let len_y = track(new_exprs.append(naga::Expression::Math { fun: naga::MathFunction::Length, arg: m_dy, arg1: None, arg2: None, arg3: None }, naga::Span::UNDEFINED));
                                let max_d = track(new_exprs.append(naga::Expression::Math { fun: naga::MathFunction::Max, arg: len_x, arg1: Some(len_y), arg2: None, arg3: None }, naga::Span::UNDEFINED));
                                let half_sz = track(new_exprs.append(naga::Expression::Binary { op: naga::BinaryOperator::Multiply, left: sz0_x, right: half_f }, naga::Span::UNDEFINED));
                                let scale = track(new_exprs.append(naga::Expression::Binary { op: naga::BinaryOperator::Divide, left: half_sz, right: safe_ma }, naga::Span::UNDEFINED));
                                track(new_exprs.append(naga::Expression::Binary { op: naga::BinaryOperator::Multiply, left: max_d, right: scale }, naga::Span::UNDEFINED))
                            } else {
                                let dx_s = track(new_exprs.append(naga::Expression::Binary { op: naga::BinaryOperator::Multiply, left: m_dx, right: sz0_f }, naga::Span::UNDEFINED));
                                let dy_s = track(new_exprs.append(naga::Expression::Binary { op: naga::BinaryOperator::Multiply, left: m_dy, right: sz0_f }, naga::Span::UNDEFINED));
                                let len_x = track(new_exprs.append(naga::Expression::Math { fun: naga::MathFunction::Length, arg: dx_s, arg1: None, arg2: None, arg3: None }, naga::Span::UNDEFINED));
                                let len_y = track(new_exprs.append(naga::Expression::Math { fun: naga::MathFunction::Length, arg: dy_s, arg1: None, arg2: None, arg3: None }, naga::Span::UNDEFINED));
                                track(new_exprs.append(naga::Expression::Math { fun: naga::MathFunction::Max, arg: len_x, arg1: Some(len_y), arg2: None, arg3: None }, naga::Span::UNDEFINED))
                            };
                            let rho_c = track(new_exprs.append(naga::Expression::Math { fun: naga::MathFunction::Max, arg: rho, arg1: Some(eps_f), arg2: None, arg3: None }, naga::Span::UNDEFINED));
                            let lod_f = track(new_exprs.append(naga::Expression::Math { fun: naga::MathFunction::Log2, arg: rho_c, arg1: None, arg2: None, arg3: None }, naga::Span::UNDEFINED));
                            let lod_p = track(new_exprs.append(naga::Expression::Binary { op: naga::BinaryOperator::Add, left: lod_f, right: half_f }, naga::Span::UNDEFINED));
                            let lod_fl = track(new_exprs.append(naga::Expression::Math { fun: naga::MathFunction::Floor, arg: lod_p, arg1: None, arg2: None, arg3: None }, naga::Span::UNDEFINED));
                            let lod_s = track(new_exprs.append(naga::Expression::As { expr: lod_fl, kind: naga::ScalarKind::Sint, convert: Some(4) }, naga::Span::UNDEFINED));
                            let nl = track(new_exprs.append(naga::Expression::ImageQuery { image: m_img, query: naga::ImageQuery::NumLevels }, naga::Span::UNDEFINED));
                            let nl_i = track(new_exprs.append(naga::Expression::As { expr: nl, kind: naga::ScalarKind::Sint, convert: Some(4) }, naga::Span::UNDEFINED));
                            let max_l = track(new_exprs.append(naga::Expression::Binary { op: naga::BinaryOperator::Subtract, left: nl_i, right: one_i }, naga::Span::UNDEFINED));
                            track(new_exprs.append(naga::Expression::Math { fun: naga::MathFunction::Clamp, arg: lod_s, arg1: Some(zero_i), arg2: Some(max_l), arg3: None }, naga::Span::UNDEFINED))
                        }
                        naga::SampleLevel::Auto | naga::SampleLevel::Bias(_) if is_fragment => {
                            let m_dx = track(new_exprs.append(naga::Expression::Derivative { axis: naga::DerivativeAxis::X, ctrl: naga::DerivativeControl::None, expr: m_coord }, naga::Span::UNDEFINED));
                            let m_dy = track(new_exprs.append(naga::Expression::Derivative { axis: naga::DerivativeAxis::Y, ctrl: naga::DerivativeControl::None, expr: m_coord }, naga::Span::UNDEFINED));
                            let sz0 = track(new_exprs.append(naga::Expression::ImageQuery { image: m_img, query: naga::ImageQuery::Size { level: Some(zero_i) } }, naga::Span::UNDEFINED));
                            let sz0_f = track(new_exprs.append(naga::Expression::As { expr: sz0, kind: naga::ScalarKind::Float, convert: Some(4) }, naga::Span::UNDEFINED));
                            let rho = if let Some(safe_ma) = cube_ma {
                                let sz0_x = track(new_exprs.append(naga::Expression::AccessIndex { base: sz0_f, index: 0 }, naga::Span::UNDEFINED));
                                let len_x = track(new_exprs.append(naga::Expression::Math { fun: naga::MathFunction::Length, arg: m_dx, arg1: None, arg2: None, arg3: None }, naga::Span::UNDEFINED));
                                let len_y = track(new_exprs.append(naga::Expression::Math { fun: naga::MathFunction::Length, arg: m_dy, arg1: None, arg2: None, arg3: None }, naga::Span::UNDEFINED));
                                let max_d = track(new_exprs.append(naga::Expression::Math { fun: naga::MathFunction::Max, arg: len_x, arg1: Some(len_y), arg2: None, arg3: None }, naga::Span::UNDEFINED));
                                let half_sz = track(new_exprs.append(naga::Expression::Binary { op: naga::BinaryOperator::Multiply, left: sz0_x, right: half_f }, naga::Span::UNDEFINED));
                                let scale = track(new_exprs.append(naga::Expression::Binary { op: naga::BinaryOperator::Divide, left: half_sz, right: safe_ma }, naga::Span::UNDEFINED));
                                track(new_exprs.append(naga::Expression::Binary { op: naga::BinaryOperator::Multiply, left: max_d, right: scale }, naga::Span::UNDEFINED))
                            } else {
                                let dx_s = track(new_exprs.append(naga::Expression::Binary { op: naga::BinaryOperator::Multiply, left: m_dx, right: sz0_f }, naga::Span::UNDEFINED));
                                let dy_s = track(new_exprs.append(naga::Expression::Binary { op: naga::BinaryOperator::Multiply, left: m_dy, right: sz0_f }, naga::Span::UNDEFINED));
                                let len_x = track(new_exprs.append(naga::Expression::Math { fun: naga::MathFunction::Length, arg: dx_s, arg1: None, arg2: None, arg3: None }, naga::Span::UNDEFINED));
                                let len_y = track(new_exprs.append(naga::Expression::Math { fun: naga::MathFunction::Length, arg: dy_s, arg1: None, arg2: None, arg3: None }, naga::Span::UNDEFINED));
                                track(new_exprs.append(naga::Expression::Math { fun: naga::MathFunction::Max, arg: len_x, arg1: Some(len_y), arg2: None, arg3: None }, naga::Span::UNDEFINED))
                            };
                            let rho_c = track(new_exprs.append(naga::Expression::Math { fun: naga::MathFunction::Max, arg: rho, arg1: Some(eps_f), arg2: None, arg3: None }, naga::Span::UNDEFINED));
                            let lod_raw = track(new_exprs.append(naga::Expression::Math { fun: naga::MathFunction::Log2, arg: rho_c, arg1: None, arg2: None, arg3: None }, naga::Span::UNDEFINED));
                            let lod_f = if let naga::SampleLevel::Bias(bias_h) = level {
                                let m_bias = r(&map, bias_h);
                                track(new_exprs.append(naga::Expression::Binary { op: naga::BinaryOperator::Add, left: lod_raw, right: m_bias }, naga::Span::UNDEFINED))
                            } else {
                                lod_raw
                            };
                            let lod_p = track(new_exprs.append(naga::Expression::Binary { op: naga::BinaryOperator::Add, left: lod_f, right: half_f }, naga::Span::UNDEFINED));
                            let lod_fl = track(new_exprs.append(naga::Expression::Math { fun: naga::MathFunction::Floor, arg: lod_p, arg1: None, arg2: None, arg3: None }, naga::Span::UNDEFINED));
                            let lod_s = track(new_exprs.append(naga::Expression::As { expr: lod_fl, kind: naga::ScalarKind::Sint, convert: Some(4) }, naga::Span::UNDEFINED));
                            let nl = track(new_exprs.append(naga::Expression::ImageQuery { image: m_img, query: naga::ImageQuery::NumLevels }, naga::Span::UNDEFINED));
                            let nl_i = track(new_exprs.append(naga::Expression::As { expr: nl, kind: naga::ScalarKind::Sint, convert: Some(4) }, naga::Span::UNDEFINED));
                            let max_l = track(new_exprs.append(naga::Expression::Binary { op: naga::BinaryOperator::Subtract, left: nl_i, right: one_i }, naga::Span::UNDEFINED));
                            track(new_exprs.append(naga::Expression::Math { fun: naga::MathFunction::Clamp, arg: lod_s, arg1: Some(zero_i), arg2: Some(max_l), arg3: None }, naga::Span::UNDEFINED))
                        }
                        _ => zero_i,
                    };
                    let qsize = track(new_exprs.append(
                        naga::Expression::ImageQuery { image: m_img, query: naga::ImageQuery::Size { level: Some(lvl_i) } },
                        naga::Span::UNDEFINED,
                    ));
                    let size_f = track(new_exprs.append(
                        naga::Expression::As { expr: qsize, kind: naga::ScalarKind::Float, convert: Some(4) },
                        naga::Span::UNDEFINED,
                    ));
                    let scaled = track(new_exprs.append(
                        naga::Expression::Binary { op: naga::BinaryOperator::Multiply, left: uv_or_coord, right: size_f },
                        naga::Span::UNDEFINED,
                    ));
                    let floored = track(new_exprs.append(
                        naga::Expression::Math { fun: naga::MathFunction::Floor, arg: scaled, arg1: None, arg2: None, arg3: None },
                        naga::Span::UNDEFINED,
                    ));
                    let icoord = track(new_exprs.append(
                        naga::Expression::As { expr: floored, kind: naga::ScalarKind::Sint, convert: Some(4) },
                        naga::Span::UNDEFINED,
                    ));
                    let new_h = new_exprs.append(
                        naga::Expression::ImageLoad {
                            image: m_img,
                            coordinate: icoord,
                            array_index: final_arr,
                            sample: None,
                            level: Some(lvl_i),
                        },
                        naga::Span::UNDEFINED,
                    );
                    extra_emits.push((new_h, naga::Range::new_from_bounds(first_emit.unwrap(), icoord)));
                    map.push(new_h);
                    continue;
                }
            }
            if let naga::Expression::Binary { op, left, right } = old_e {
                let is_bit_math = |eh: naga::Handle<naga::Expression>| -> bool {
                    matches!(
                        old_exprs[eh],
                        naga::Expression::Math {
                            fun: naga::MathFunction::FirstTrailingBit
                                | naga::MathFunction::FirstLeadingBit
                                | naga::MathFunction::CountOneBits,
                            ..
                        }
                    )
                };
                let is_sint_like = |eh: naga::Handle<naga::Expression>| -> bool {
                    match old_exprs[eh] {
                        naga::Expression::Literal(naga::Literal::I32(_)) => true,
                        naga::Expression::As { kind: naga::ScalarKind::Sint, .. } => true,
                        naga::Expression::Constant(ch) => {
                            types[constants[ch].ty].inner == naga::TypeInner::Scalar(naga::Scalar::I32)
                        }
                        _ => false,
                    }
                };
                if (is_bit_math(left) && is_sint_like(right)) || (is_bit_math(right) && is_sint_like(left)) {
                    let mut ml = r(&map, left);
                    let mut mr = r(&map, right);
                    let cast_h = if is_bit_math(left) && is_sint_like(right) {
                        let c = new_exprs.append(
                            naga::Expression::As { expr: ml, kind: naga::ScalarKind::Sint, convert: None },
                            naga::Span::UNDEFINED,
                        );
                        ml = c;
                        c
                    } else {
                        let c = new_exprs.append(
                            naga::Expression::As { expr: mr, kind: naga::ScalarKind::Sint, convert: None },
                            naga::Span::UNDEFINED,
                        );
                        mr = c;
                        c
                    };
                    let new_h = new_exprs.append(
                        naga::Expression::Binary { op, left: ml, right: mr },
                        naga::Span::UNDEFINED,
                    );
                    extra_emits.push((new_h, naga::Range::new_from_bounds(cast_h, cast_h)));
                    map.push(new_h);
                    continue;
                }
            }
            let mapped = match old_e {
                naga::Expression::Literal(l) => naga::Expression::Literal(l),
                naga::Expression::Constant(c) => naga::Expression::Constant(c),
                naga::Expression::Override(o) => naga::Expression::Override(o),
                naga::Expression::ZeroValue(t) => naga::Expression::ZeroValue(t),
                naga::Expression::Compose { ty, components } => naga::Expression::Compose {
                    ty,
                    components: components.into_iter().map(|c| r(&map, c)).collect(),
                },
                naga::Expression::Access { base, index } => naga::Expression::Access {
                    base: r(&map, base),
                    index: r(&map, index),
                },
                naga::Expression::AccessIndex { base, index } => naga::Expression::AccessIndex {
                    base: r(&map, base),
                    index,
                },
                naga::Expression::Splat { size, value } => naga::Expression::Splat {
                    size,
                    value: r(&map, value),
                },
                naga::Expression::Swizzle { size, vector, pattern } => naga::Expression::Swizzle {
                    size,
                    vector: r(&map, vector),
                    pattern,
                },
                naga::Expression::FunctionArgument(i) => naga::Expression::FunctionArgument(i),
                naga::Expression::GlobalVariable(g) => naga::Expression::GlobalVariable(g),
                naga::Expression::LocalVariable(l) => naga::Expression::LocalVariable(l),
                naga::Expression::Load { pointer } => naga::Expression::Load { pointer: r(&map, pointer) },
                naga::Expression::ImageSample {
                    image, sampler, gather, coordinate, array_index, offset, level, depth_ref,
                } => naga::Expression::ImageSample {
                    image: r(&map, image),
                    sampler: r(&map, sampler),
                    gather,
                    coordinate: r(&map, coordinate),
                    array_index: ro(&map, array_index),
                    offset,
                    level: match level {
                        naga::SampleLevel::Auto => naga::SampleLevel::Auto,
                        naga::SampleLevel::Zero => naga::SampleLevel::Zero,
                        naga::SampleLevel::Exact(e) => naga::SampleLevel::Exact(r(&map, e)),
                        naga::SampleLevel::Bias(e) => naga::SampleLevel::Bias(r(&map, e)),
                        naga::SampleLevel::Gradient { x, y } => naga::SampleLevel::Gradient {
                            x: r(&map, x),
                            y: r(&map, y),
                        },
                    },
                    depth_ref: ro(&map, depth_ref),
                },
                naga::Expression::ImageLoad { image, coordinate, array_index, sample, level } => {
                    naga::Expression::ImageLoad {
                        image: r(&map, image),
                        coordinate: r(&map, coordinate),
                        array_index: ro(&map, array_index),
                        sample: ro(&map, sample),
                        level: ro(&map, level),
                    }
                }
                naga::Expression::ImageQuery { image, query } => naga::Expression::ImageQuery {
                    image: r(&map, image),
                    query: match query {
                        naga::ImageQuery::Size { level } => naga::ImageQuery::Size { level: ro(&map, level) },
                        other => other,
                    },
                },
                naga::Expression::Unary { op, expr } => naga::Expression::Unary { op, expr: r(&map, expr) },
                naga::Expression::Binary { op, left, right } => naga::Expression::Binary {
                    op,
                    left: r(&map, left),
                    right: r(&map, right),
                },
                naga::Expression::Select { condition, accept, reject } => naga::Expression::Select {
                    condition: r(&map, condition),
                    accept: r(&map, accept),
                    reject: r(&map, reject),
                },
                naga::Expression::Derivative { axis, ctrl, expr } => naga::Expression::Derivative {
                    axis,
                    ctrl,
                    expr: r(&map, expr),
                },
                naga::Expression::Relational { fun, argument } => naga::Expression::Relational {
                    fun,
                    argument: r(&map, argument),
                },
                naga::Expression::Math { fun, arg, arg1, arg2, arg3 } => naga::Expression::Math {
                    fun,
                    arg: r(&map, arg),
                    arg1: ro(&map, arg1),
                    arg2: ro(&map, arg2),
                    arg3: ro(&map, arg3),
                },
                naga::Expression::As { expr, kind, convert } => naga::Expression::As {
                    expr: r(&map, expr),
                    kind,
                    convert,
                },
                naga::Expression::CallResult(f) => naga::Expression::CallResult(f),
                naga::Expression::AtomicResult { ty, comparison } => naga::Expression::AtomicResult { ty, comparison },
                naga::Expression::WorkGroupUniformLoadResult { ty } => naga::Expression::WorkGroupUniformLoadResult { ty },
                naga::Expression::ArrayLength(e) => naga::Expression::ArrayLength(r(&map, e)),
                naga::Expression::RayQueryProceedResult => naga::Expression::RayQueryProceedResult,
                naga::Expression::RayQueryGetIntersection { query, committed } => {
                    naga::Expression::RayQueryGetIntersection { query: r(&map, query), committed }
                }
                naga::Expression::SubgroupBallotResult => naga::Expression::SubgroupBallotResult,
                naga::Expression::SubgroupOperationResult { ty } => naga::Expression::SubgroupOperationResult { ty },
            };
            let new_h = new_exprs.append(mapped, naga::Span::UNDEFINED);
            map.push(new_h);
        }
        func.expressions = new_exprs;
        let old_named = std::mem::take(&mut func.named_expressions);
        for (h, name) in old_named {
            func.named_expressions.insert(map[h.index()], name);
        }
        fn remap_block(
            block: &mut naga::Block,
            map: &[naga::Handle<naga::Expression>],
            extra: &[(naga::Handle<naga::Expression>, naga::Range<naga::Expression>)],
        ) {
            let old = std::mem::take(block);
            for (stmt, span) in old.span_into_iter() {
                match stmt {
                    naga::Statement::Emit(range) => {
                        for old_h in range {
                            let nh = map[old_h.index()];
                            if let Some((_, er)) = extra.iter().find(|(t, _)| *t == nh) {
                                block.push(naga::Statement::Emit(er.clone()), span);
                            }
                            block.push(naga::Statement::Emit(naga::Range::new_from_bounds(nh, nh)), span);
                        }
                    }
                    naga::Statement::Block(mut b) => {
                        remap_block(&mut b, map, extra);
                        block.push(naga::Statement::Block(b), span);
                    }
                    naga::Statement::If { condition, mut accept, mut reject } => {
                        remap_block(&mut accept, map, extra);
                        remap_block(&mut reject, map, extra);
                        block.push(naga::Statement::If { condition: map[condition.index()], accept, reject }, span);
                    }
                    naga::Statement::Switch { selector, mut cases } => {
                        for c in &mut cases {
                            remap_block(&mut c.body, map, extra);
                        }
                        block.push(naga::Statement::Switch { selector: map[selector.index()], cases }, span);
                    }
                    naga::Statement::Loop { mut body, mut continuing, break_if } => {
                        remap_block(&mut body, map, extra);
                        remap_block(&mut continuing, map, extra);
                        block.push(naga::Statement::Loop {
                            body,
                            continuing,
                            break_if: break_if.map(|h| map[h.index()]),
                        }, span);
                    }
                    naga::Statement::Return { value } => {
                        block.push(naga::Statement::Return { value: value.map(|h| map[h.index()]) }, span);
                    }
                    naga::Statement::Store { pointer, value } => {
                        block.push(naga::Statement::Store {
                            pointer: map[pointer.index()],
                            value: map[value.index()],
                        }, span);
                    }
                    naga::Statement::ImageStore { image, coordinate, array_index, value } => {
                        block.push(naga::Statement::ImageStore {
                            image: map[image.index()],
                            coordinate: map[coordinate.index()],
                            array_index: array_index.map(|h| map[h.index()]),
                            value: map[value.index()],
                        }, span);
                    }
                    naga::Statement::Atomic { pointer, fun, value, result } => {
                        let mapped_fun = match fun {
                            naga::AtomicFunction::Exchange { compare } => naga::AtomicFunction::Exchange {
                                compare: compare.map(|h| map[h.index()]),
                            },
                            other => other,
                        };
                        block.push(naga::Statement::Atomic {
                            pointer: map[pointer.index()],
                            fun: mapped_fun,
                            value: map[value.index()],
                            result: result.map(|h| map[h.index()]),
                        }, span);
                    }
                    naga::Statement::ImageAtomic { image, coordinate, array_index, fun, value } => {
                        block.push(naga::Statement::ImageAtomic {
                            image: map[image.index()],
                            coordinate: map[coordinate.index()],
                            array_index: array_index.map(|h| map[h.index()]),
                            fun,
                            value: map[value.index()],
                        }, span);
                    }
                    naga::Statement::WorkGroupUniformLoad { pointer, result } => {
                        block.push(naga::Statement::WorkGroupUniformLoad {
                            pointer: map[pointer.index()],
                            result: map[result.index()],
                        }, span);
                    }
                    naga::Statement::Call { function, arguments, result } => {
                        block.push(naga::Statement::Call {
                            function,
                            arguments: arguments.into_iter().map(|h| map[h.index()]).collect(),
                            result: result.map(|h| map[h.index()]),
                        }, span);
                    }
                    other => block.push(other, span),
                }
            }
        }
        remap_block(&mut func.body, &map, &extra_emits);
    }
    let is_vertex_only = !module.entry_points.is_empty()
        && module.entry_points.iter().all(|ep| ep.stage == naga::ShaderStage::Vertex);
    fn block_always_returns(block: &naga::Block) -> bool {
        for stmt in block.iter() {
            match stmt {
                naga::Statement::Return { .. } | naga::Statement::Kill => return true,
                naga::Statement::Block(b) => {
                    if block_always_returns(b) { return true; }
                }
                naga::Statement::If { accept, reject, .. } => {
                    if block_always_returns(accept) && block_always_returns(reject) { return true; }
                }
                naga::Statement::Switch { cases, .. } => {
                    if !cases.is_empty() && cases.iter().all(|c| c.fall_through || block_always_returns(&c.body)) {
                        return true;
                    }
                }
                _ => {}
            }
        }
        false
    }
    let is_frag_mod = module.entry_points.iter().any(|ep| ep.stage == naga::ShaderStage::Fragment);
    for (_, func) in module.functions.iter_mut() {
        sanitize_non_finite_exprs(func);
        lower_vec_logical_ops(func, &module.types, &module.global_variables);
        lower_int_image_samples(func, &module.types, &module.constants, &module.global_variables, vec3_u32_ty, vec2_u32_ty, vec2_f32_ty, vec2_i32_ty, &cube_storage_bindings, &int_cube_gvs, &int_cube_arr_gvs, &d1_bias_gvs, is_frag_mod);
        if let Some(res) = &func.result {
            if !block_always_returns(&func.body) {
                let zv = func.expressions.append(naga::Expression::ZeroValue(res.ty), naga::Span::UNDEFINED);
                func.body.push(naga::Statement::Return { value: Some(zv) }, naga::Span::UNDEFINED);
            }
        }
    }
    for ep in module.entry_points.iter_mut() {
        sanitize_non_finite_exprs(&mut ep.function);
        lower_vec_logical_ops(&mut ep.function, &module.types, &module.global_variables);
        lower_int_image_samples(&mut ep.function, &module.types, &module.constants, &module.global_variables, vec3_u32_ty, vec2_u32_ty, vec2_f32_ty, vec2_i32_ty, &cube_storage_bindings, &int_cube_gvs, &int_cube_arr_gvs, &d1_bias_gvs, ep.stage == naga::ShaderStage::Fragment);
    }
    // Fix two Naga 24 SPIR-V frontend atomic issues before Emit deduplication:
    // 1. OpAtomicCompareExchange appends AccessIndex(atomic_result, 0) BEFORE calling
    //    emitter.start(), leaving the extracted old_value un-emitted (NotInScope).
    // 2. OpAtomicSMin/OpAtomicSMax on uint[] SSBOs (Mesa Zink) lower to AtomicFunction::Min/Max
    //    on atomic<u32>, which performs UNSIGNED comparison in WGSL. Expand those tagged
    //    signed min/max ops into an exact signed-bitcast CAS loop on atomic<u32>.
    {
        let u32_ty_opt = module
            .types
            .iter()
            .find(|(_, t)| t.inner == naga::TypeInner::Scalar(naga::Scalar::U32))
            .map(|(h, _)| h);
        let cas_u32_ty = module.generate_predeclared_type(
            naga::PredeclaredType::AtomicCompareExchangeWeakResult(naga::Scalar::U32),
        );
        fn fix_atomics_block(
            block: &mut naga::Block,
            exprs: &mut naga::Arena<naga::Expression>,
            locals: &mut naga::Arena<naga::LocalVariable>,
            min_signed_q: &mut Vec<bool>,
            max_signed_q: &mut Vec<bool>,
            u32_ty_opt: Option<naga::Handle<naga::Type>>,
            cas_u32_ty: naga::Handle<naga::Type>,
            types: &naga::UniqueArena<naga::Type>,
            substs: &mut Vec<(naga::Handle<naga::Expression>, naga::Handle<naga::Expression>)>,
        ) {
            let old = std::mem::take(block);
            for (stmt, span) in old.span_into_iter() {
                match stmt {
                    naga::Statement::Atomic { pointer, fun, value, result } => {
                        let op_is_signed = match fun {
                            naga::AtomicFunction::Min => {
                                if !min_signed_q.is_empty() { min_signed_q.remove(0) } else { false }
                            }
                            naga::AtomicFunction::Max => {
                                if !max_signed_q.is_empty() { max_signed_q.remove(0) } else { false }
                            }
                            _ => false,
                        };
                        let is_signed_u32_minmax = op_is_signed
                            && matches!(
                                fun,
                                naga::AtomicFunction::Min | naga::AtomicFunction::Max
                            )
                            && result.map_or(false, |rh| {
                                matches!(
                                    exprs[rh],
                                    naga::Expression::AtomicResult { ty, comparison: false }
                                    if types[ty].inner == naga::TypeInner::Scalar(naga::Scalar::U32)
                                )
                            });
                        if is_signed_u32_minmax {
                            if let (Some(res_h), Some(u32_ty)) = (result, u32_ty_opt) {
                                let math_fun = if matches!(fun, naga::AtomicFunction::Min) {
                                    naga::MathFunction::Min
                                } else {
                                    naga::MathFunction::Max
                                };
                                let lv = locals.append(
                                    naga::LocalVariable {
                                        name: Some("_vmia_satom".to_string()),
                                        ty: u32_ty,
                                        init: None,
                                    },
                                    span,
                                );
                                let p_lv = exprs.append(naga::Expression::LocalVariable(lv), span);
                                let init_load = exprs.append(naga::Expression::Load { pointer }, span);
                                block.push(
                                    naga::Statement::Emit(naga::Range::new_from_bounds(init_load, init_load)),
                                    span,
                                );
                                block.push(
                                    naga::Statement::Store { pointer: p_lv, value: init_load },
                                    span,
                                );
                                let mut loop_body = naga::Block::new();
                                let cur = exprs.append(naga::Expression::Load { pointer: p_lv }, span);
                                let cur_i = exprs.append(
                                    naga::Expression::As {
                                        expr: cur,
                                        kind: naga::ScalarKind::Sint,
                                        convert: None,
                                    },
                                    span,
                                );
                                let val_i = exprs.append(
                                    naga::Expression::As {
                                        expr: value,
                                        kind: naga::ScalarKind::Sint,
                                        convert: None,
                                    },
                                    span,
                                );
                                let best_i = exprs.append(
                                    naga::Expression::Math {
                                        fun: math_fun,
                                        arg: cur_i,
                                        arg1: Some(val_i),
                                        arg2: None,
                                        arg3: None,
                                    },
                                    span,
                                );
                                let best_u = exprs.append(
                                    naga::Expression::As {
                                        expr: best_i,
                                        kind: naga::ScalarKind::Uint,
                                        convert: None,
                                    },
                                    span,
                                );
                                let no_change = exprs.append(
                                    naga::Expression::Binary {
                                        op: naga::BinaryOperator::Equal,
                                        left: best_u,
                                        right: cur,
                                    },
                                    span,
                                );
                                loop_body.push(
                                    naga::Statement::Emit(naga::Range::new_from_bounds(cur, no_change)),
                                    span,
                                );
                                let mut early_brk = naga::Block::new();
                                early_brk.push(naga::Statement::Break, span);
                                loop_body.push(
                                    naga::Statement::If {
                                        condition: no_change,
                                        accept: early_brk,
                                        reject: naga::Block::new(),
                                    },
                                    span,
                                );
                                let cas_res = exprs.append(
                                    naga::Expression::AtomicResult {
                                        ty: cas_u32_ty,
                                        comparison: true,
                                    },
                                    span,
                                );
                                loop_body.push(
                                    naga::Statement::Atomic {
                                        pointer,
                                        fun: naga::AtomicFunction::Exchange { compare: Some(cur) },
                                        value: best_u,
                                        result: Some(cas_res),
                                    },
                                    span,
                                );
                                let cas_old = exprs.append(
                                    naga::Expression::AccessIndex { base: cas_res, index: 0 },
                                    span,
                                );
                                let cas_ok = exprs.append(
                                    naga::Expression::AccessIndex { base: cas_res, index: 1 },
                                    span,
                                );
                                loop_body.push(
                                    naga::Statement::Emit(naga::Range::new_from_bounds(cas_old, cas_ok)),
                                    span,
                                );
                                loop_body.push(
                                    naga::Statement::Store { pointer: p_lv, value: cas_old },
                                    span,
                                );
                                let mut brk = naga::Block::new();
                                brk.push(naga::Statement::Break, span);
                                loop_body.push(
                                    naga::Statement::If {
                                        condition: cas_ok,
                                        accept: brk,
                                        reject: naga::Block::new(),
                                    },
                                    span,
                                );
                                block.push(
                                    naga::Statement::Loop {
                                        body: loop_body,
                                        continuing: naga::Block::new(),
                                        break_if: None,
                                    },
                                    span,
                                );
                                // Append Load(p_lv) after p_lv to preserve topological expression order,
                                // neutralise the old AtomicResult slot, and substitute any uses of res_h.
                                let res_load = exprs.append(naga::Expression::Load { pointer: p_lv }, span);
                                block.push(
                                    naga::Statement::Emit(naga::Range::new_from_bounds(res_load, res_load)),
                                    span,
                                );
                                exprs[res_h] = naga::Expression::Literal(naga::Literal::U32(0));
                                substs.push((res_h, res_load));
                                continue;
                            }
                        }
                        block.push(naga::Statement::Atomic { pointer, fun, value, result }, span);
                        if let Some(res_h) = result {
                            if matches!(exprs[res_h], naga::Expression::AtomicResult { comparison: true, .. }) {
                                let accs: Vec<naga::Handle<naga::Expression>> = exprs
                                    .iter()
                                    .filter_map(|(eh, e)| match *e {
                                        naga::Expression::AccessIndex { base, .. } if base == res_h => Some(eh),
                                        _ => None,
                                    })
                                    .collect();
                                for acc_h in accs {
                                    block.push(
                                        naga::Statement::Emit(naga::Range::new_from_bounds(acc_h, acc_h)),
                                        span,
                                    );
                                }
                            }
                        }
                    }
                    naga::Statement::Block(mut b) => {
                        fix_atomics_block(&mut b, exprs, locals, min_signed_q, max_signed_q, u32_ty_opt, cas_u32_ty, types, substs);
                        block.push(naga::Statement::Block(b), span);
                    }
                    naga::Statement::If { condition, mut accept, mut reject } => {
                        fix_atomics_block(&mut accept, exprs, locals, min_signed_q, max_signed_q, u32_ty_opt, cas_u32_ty, types, substs);
                        fix_atomics_block(&mut reject, exprs, locals, min_signed_q, max_signed_q, u32_ty_opt, cas_u32_ty, types, substs);
                        block.push(naga::Statement::If { condition, accept, reject }, span);
                    }
                    naga::Statement::Switch { selector, mut cases } => {
                        for c in &mut cases {
                            fix_atomics_block(&mut c.body, exprs, locals, min_signed_q, max_signed_q, u32_ty_opt, cas_u32_ty, types, substs);
                        }
                        block.push(naga::Statement::Switch { selector, cases }, span);
                    }
                    naga::Statement::Loop { mut body, mut continuing, break_if } => {
                        fix_atomics_block(&mut body, exprs, locals, min_signed_q, max_signed_q, u32_ty_opt, cas_u32_ty, types, substs);
                        fix_atomics_block(&mut continuing, exprs, locals, min_signed_q, max_signed_q, u32_ty_opt, cas_u32_ty, types, substs);
                        block.push(naga::Statement::Loop { body, continuing, break_if }, span);
                    }
                    other => block.push(other, span),
                }
            }
        }
        let apply_substs = |func: &mut naga::Function, substs: &[(naga::Handle<naga::Expression>, naga::Handle<naga::Expression>)]| {
            if substs.is_empty() {
                return;
            }
            let sub = |h: &mut naga::Handle<naga::Expression>| {
                if let Some(&(_, to)) = substs.iter().find(|&&(from, _)| from == *h) {
                    *h = to;
                }
            };
            for (_, e) in func.expressions.iter_mut() {
                match e {
                    naga::Expression::Compose { components, .. } => {
                        for c in components.iter_mut() { sub(c); }
                    }
                    naga::Expression::Access { base, index } => { sub(base); sub(index); }
                    naga::Expression::AccessIndex { base, .. } => { sub(base); }
                    naga::Expression::Splat { value, .. } => { sub(value); }
                    naga::Expression::Swizzle { vector, .. } => { sub(vector); }
                    naga::Expression::Load { pointer } => { sub(pointer); }
                    naga::Expression::Unary { expr, .. } => { sub(expr); }
                    naga::Expression::Binary { left, right, .. } => { sub(left); sub(right); }
                    naga::Expression::Select { condition, accept, reject } => { sub(condition); sub(accept); sub(reject); }
                    naga::Expression::Relational { argument, .. } => { sub(argument); }
                    naga::Expression::Math { arg, arg1, arg2, arg3, .. } => {
                        sub(arg);
                        if let Some(a) = arg1 { sub(a); }
                        if let Some(a) = arg2 { sub(a); }
                        if let Some(a) = arg3 { sub(a); }
                    }
                    naga::Expression::As { expr, .. } => { sub(expr); }
                    _ => {}
                }
            }
            fn sub_block(block: &mut naga::Block, substs: &[(naga::Handle<naga::Expression>, naga::Handle<naga::Expression>)]) {
                let sub = |h: &mut naga::Handle<naga::Expression>| {
                    if let Some(&(_, to)) = substs.iter().find(|&&(from, _)| from == *h) {
                        *h = to;
                    }
                };
                for stmt in block.iter_mut() {
                    match stmt {
                        naga::Statement::Block(b) => sub_block(b, substs),
                        naga::Statement::If { condition, accept, reject } => {
                            sub(condition);
                            sub_block(accept, substs);
                            sub_block(reject, substs);
                        }
                        naga::Statement::Switch { selector, cases } => {
                            sub(selector);
                            for c in cases.iter_mut() { sub_block(&mut c.body, substs); }
                        }
                        naga::Statement::Loop { body, continuing, break_if } => {
                            sub_block(body, substs);
                            sub_block(continuing, substs);
                            if let Some(b) = break_if { sub(b); }
                        }
                        naga::Statement::Store { pointer, value } => { sub(pointer); sub(value); }
                        naga::Statement::Return { value: Some(v) } => { sub(v); }
                        naga::Statement::Atomic { pointer, value, fun, .. } => {
                            sub(pointer);
                            sub(value);
                            if let naga::AtomicFunction::Exchange { compare: Some(c) } = fun { sub(c); }
                        }
                        naga::Statement::Call { arguments, .. } => {
                            for a in arguments.iter_mut() { sub(a); }
                        }
                        _ => {}
                    }
                }
            }
            sub_block(&mut func.body, substs);
        };
        for (_, func) in module.functions.iter_mut() {
            let mut substs = Vec::new();
            fix_atomics_block(
                &mut func.body,
                &mut func.expressions,
                &mut func.local_variables,
                &mut min_signed_q,
                &mut max_signed_q,
                u32_ty_opt,
                cas_u32_ty,
                &module.types,
                &mut substs,
            );
            apply_substs(func, &substs);
        }
        for ep in module.entry_points.iter_mut() {
            let mut substs = Vec::new();
            fix_atomics_block(
                &mut ep.function.body,
                &mut ep.function.expressions,
                &mut ep.function.local_variables,
                &mut min_signed_q,
                &mut max_signed_q,
                u32_ty_opt,
                cas_u32_ty,
                &module.types,
                &mut substs,
            );
            apply_substs(&mut ep.function, &substs);
        }
    }
    // Deduplicate Statement::Emit ranges so Naga's validator never fails with
    // ExpressionAlreadyInScope when SPIR-V CFG merges or our IR passes leave an
    // expression handle already in scope or emitted twice along a control-flow path.
    fn dedup_emits_block(block: &mut naga::Block, seen: &mut Vec<naga::Handle<naga::Expression>>) {
        let old = std::mem::take(block);
        for (stmt, span) in old.span_into_iter() {
            match stmt {
                naga::Statement::Emit(range) => {
                    let mut cur_start: Option<naga::Handle<naga::Expression>> = None;
                    let mut cur_end: Option<naga::Handle<naga::Expression>> = None;
                    for h in range {
                        if seen.contains(&h) {
                            if let (Some(s), Some(e)) = (cur_start.take(), cur_end.take()) {
                                block.push(naga::Statement::Emit(naga::Range::new_from_bounds(s, e)), span);
                            }
                        } else {
                            seen.push(h);
                            if cur_start.is_none() {
                                cur_start = Some(h);
                            }
                            cur_end = Some(h);
                        }
                    }
                    if let (Some(s), Some(e)) = (cur_start, cur_end) {
                        block.push(naga::Statement::Emit(naga::Range::new_from_bounds(s, e)), span);
                    }
                }
                naga::Statement::Block(mut b) => {
                    dedup_emits_block(&mut b, seen);
                    block.push(naga::Statement::Block(b), span);
                }
                naga::Statement::If { condition, mut accept, mut reject } => {
                    let mut s_acc = seen.clone();
                    let mut s_rej = seen.clone();
                    dedup_emits_block(&mut accept, &mut s_acc);
                    dedup_emits_block(&mut reject, &mut s_rej);
                    block.push(naga::Statement::If { condition, accept, reject }, span);
                }
                naga::Statement::Switch { selector, mut cases } => {
                    for c in &mut cases {
                        let mut s_case = seen.clone();
                        dedup_emits_block(&mut c.body, &mut s_case);
                    }
                    block.push(naga::Statement::Switch { selector, cases }, span);
                }
                naga::Statement::Loop { mut body, mut continuing, break_if } => {
                    let mut s_loop = seen.clone();
                    dedup_emits_block(&mut body, &mut s_loop);
                    dedup_emits_block(&mut continuing, &mut s_loop);
                    block.push(naga::Statement::Loop { body, continuing, break_if }, span);
                }
                other => block.push(other, span),
            }
        }
    }
    let dedup_fn = |func: &mut naga::Function| {
        let mut seen: Vec<naga::Handle<naga::Expression>> = Vec::new();
        for (eh, expr) in func.expressions.iter() {
            if matches!(
                expr,
                naga::Expression::Literal(_)
                    | naga::Expression::Constant(_)
                    | naga::Expression::Override(_)
                    | naga::Expression::ZeroValue(_)
                    | naga::Expression::FunctionArgument(_)
                    | naga::Expression::GlobalVariable(_)
                    | naga::Expression::LocalVariable(_)
            ) {
                seen.push(eh);
            }
        }
        dedup_emits_block(&mut func.body, &mut seen);
    };
    for (_, func) in module.functions.iter_mut() {
        dedup_fn(func);
    }
    for ep in module.entry_points.iter_mut() {
        dedup_fn(&mut ep.function);
    }
    // Tighten `var<storage, read_write>` globals that are never written (no Store / Atomic
    // targeting them) to `var<storage, read>`. Mesa Zink often omits `NonWritable` on SSBOs
    // (including `readonly buffer` and slab-suballocated buffers shared with UBO/VBO/IBO),
    // which otherwise violates WebGPU's exclusive writable-usage rule within a render pass.
    {
        fn root_global(
            func: &naga::Function,
            mut eh: naga::Handle<naga::Expression>,
        ) -> Option<naga::Handle<naga::GlobalVariable>> {
            for _ in 0..32 {
                match func.expressions[eh] {
                    naga::Expression::GlobalVariable(gv) => return Some(gv),
                    naga::Expression::Access { base, .. }
                    | naga::Expression::AccessIndex { base, .. } => eh = base,
                    _ => return None,
                }
            }
            None
        }
        fn collect_written_gvs(
            func: &naga::Function,
            block: &naga::Block,
            written: &mut Vec<naga::Handle<naga::GlobalVariable>>,
        ) {
            for stmt in block.iter() {
                match stmt {
                    naga::Statement::Store { pointer, .. }
                    | naga::Statement::Atomic { pointer, .. } => {
                        if let Some(gv) = root_global(func, *pointer) {
                            if !written.contains(&gv) {
                                written.push(gv);
                            }
                        }
                    }
                    naga::Statement::Block(b) => collect_written_gvs(func, b, written),
                    naga::Statement::If { accept, reject, .. } => {
                        collect_written_gvs(func, accept, written);
                        collect_written_gvs(func, reject, written);
                    }
                    naga::Statement::Switch { cases, .. } => {
                        for c in cases {
                            collect_written_gvs(func, &c.body, written);
                        }
                    }
                    naga::Statement::Loop { body, continuing, .. } => {
                        collect_written_gvs(func, body, written);
                        collect_written_gvs(func, continuing, written);
                    }
                    _ => {}
                }
            }
        }
        let mut written_gvs: Vec<naga::Handle<naga::GlobalVariable>> = Vec::new();
        for (_, func) in module.functions.iter() {
            collect_written_gvs(func, &func.body, &mut written_gvs);
        }
        for ep in module.entry_points.iter() {
            collect_written_gvs(&ep.function, &ep.function.body, &mut written_gvs);
        }
        fn ty_has_atomic(types: &naga::UniqueArena<naga::Type>, th: naga::Handle<naga::Type>) -> bool {
            match types[th].inner {
                naga::TypeInner::Atomic(_) => true,
                naga::TypeInner::Array { base, .. } => ty_has_atomic(types, base),
                naga::TypeInner::Struct { ref members, .. } => {
                    members.iter().any(|m| ty_has_atomic(types, m.ty))
                }
                _ => false,
            }
        }
        for (gv_h, gv) in module.global_variables.iter_mut() {
            if let AddressSpace::Storage { ref mut access } = gv.space {
                if access.contains(naga::StorageAccess::STORE)
                    && !written_gvs.contains(&gv_h)
                    && !ty_has_atomic(&module.types, gv.ty)
                {
                    *access = naga::StorageAccess::LOAD;
                }
            }
        }
    }
    // Lower large fixed-size trailing arrays inside Storage buffer structs (> 64 KiB) to runtime-sized
    // arrays (AFTER descriptor-array flattening) so WebGPU's strict minBindingSize stays at `stride` bytes.
    {
        let mut large_ssbo_patches: Vec<(naga::Handle<naga::GlobalVariable>, naga::Handle<naga::Type>, naga::Handle<naga::Type>, u32)> = Vec::new();
        for (gv_h, gv) in module.global_variables.iter() {
            if !matches!(gv.space, AddressSpace::Storage { .. }) {
                continue;
            }
            if let TypeInner::Struct { ref members, .. } = module.types[gv.ty].inner {
                if let Some(last) = members.last() {
                    if let TypeInner::Array { base, size: naga::ArraySize::Constant(n), stride } = module.types[last.ty].inner {
                        if (n.get() as u64).saturating_mul(stride as u64) > 65536 {
                            large_ssbo_patches.push((gv_h, gv.ty, base, stride));
                        }
                    }
                }
            }
        }
        for (gv_h, st_ty_h, elem_ty, stride) in large_ssbo_patches {
            let dyn_arr_h = module.types.insert(
                naga::Type {
                    name: None,
                    inner: TypeInner::Array { base: elem_ty, size: naga::ArraySize::Dynamic, stride },
                },
                naga::Span::UNDEFINED,
            );
            if let TypeInner::Struct { ref members, .. } = module.types[st_ty_h].inner {
                let mut new_members = members.clone();
                let last_off = new_members.last().map(|m| m.offset).unwrap_or(0);
                if let Some(last) = new_members.last_mut() {
                    last.ty = dyn_arr_h;
                }
                let new_st_h = module.types.insert(
                    naga::Type {
                        name: module.types[st_ty_h].name.clone().map(|s| format!("{}_dyn", s)),
                        inner: TypeInner::Struct { members: new_members, span: last_off + stride },
                    },
                    naga::Span::UNDEFINED,
                );
                module.global_variables[gv_h].ty = new_st_h;
            }
        }
    }
    // SPIR-V integer ops (OpIAdd, OpPhi, FindILsb/FindUMsb, OpIAddCarry, OpUMulExtended) are
    // sign-agnostic, so Naga SPV-in can produce Statement::Store where pointer points to i32
    // while value has type u32 (or vice versa). Bitcast value to match pointer's scalar kind.
    {
        fn resolve_pointee_scalar(
            ty: &TypeInner,
            types: &naga::UniqueArena<naga::Type>,
        ) -> Option<(Option<naga::VectorSize>, naga::Scalar)> {
            match *ty {
                TypeInner::Pointer { base, .. } => match types[base].inner {
                    TypeInner::Scalar(s) => Some((None, s)),
                    TypeInner::Vector { size, scalar } => Some((Some(size), scalar)),
                    _ => None,
                },
                TypeInner::ValuePointer { size, scalar, .. } => Some((size, scalar)),
                _ => None,
            }
        }
        fn resolve_val_scalar(ty: &TypeInner) -> Option<(Option<naga::VectorSize>, naga::Scalar)> {
            match *ty {
                TypeInner::Scalar(s) => Some((None, s)),
                TypeInner::Vector { size, scalar } => Some((Some(size), scalar)),
                _ => None,
            }
        }
        fn fix_block_stores(
            block: &mut naga::Block,
            exprs: &mut naga::Arena<naga::Expression>,
            typifier: &naga::front::Typifier,
            types: &naga::UniqueArena<naga::Type>,
        ) {
            let old = std::mem::take(block);
            for (stmt, span) in old.span_into_iter() {
                match stmt {
                    naga::Statement::Store { pointer, value } => {
                        let ptr_ty = typifier.get(pointer, types);
                        let val_ty = typifier.get(value, types);
                        if let (Some((psz, ps)), Some((vsz, vs))) =
                            (resolve_pointee_scalar(ptr_ty, types), resolve_val_scalar(val_ty))
                        {
                            if psz == vsz
                                && ps.width == vs.width
                                && ps.kind != vs.kind
                                && matches!(ps.kind, naga::ScalarKind::Sint | naga::ScalarKind::Uint)
                                && matches!(vs.kind, naga::ScalarKind::Sint | naga::ScalarKind::Uint)
                            {
                                let cast_h = exprs.append(
                                    naga::Expression::As {
                                        expr: value,
                                        kind: ps.kind,
                                        convert: None,
                                    },
                                    span,
                                );
                                block.push(
                                    naga::Statement::Emit(naga::Range::new_from_bounds(cast_h, cast_h)),
                                    span,
                                );
                                block.push(
                                    naga::Statement::Store { pointer, value: cast_h },
                                    span,
                                );
                                continue;
                            }
                        }
                        block.push(naga::Statement::Store { pointer, value }, span);
                    }
                    naga::Statement::Block(mut b) => {
                        fix_block_stores(&mut b, exprs, typifier, types);
                        block.push(naga::Statement::Block(b), span);
                    }
                    naga::Statement::If { condition, mut accept, mut reject } => {
                        fix_block_stores(&mut accept, exprs, typifier, types);
                        fix_block_stores(&mut reject, exprs, typifier, types);
                        block.push(naga::Statement::If { condition, accept, reject }, span);
                    }
                    naga::Statement::Loop { mut body, mut continuing, break_if } => {
                        fix_block_stores(&mut body, exprs, typifier, types);
                        fix_block_stores(&mut continuing, exprs, typifier, types);
                        block.push(naga::Statement::Loop { body, continuing, break_if }, span);
                    }
                    naga::Statement::Switch { selector, mut cases } => {
                        for c in cases.iter_mut() {
                            fix_block_stores(&mut c.body, exprs, typifier, types);
                        }
                        block.push(naga::Statement::Switch { selector, cases }, span);
                    }
                    other => block.push(other, span),
                }
            }
        }
        let f_handles: Vec<_> = module.functions.iter().map(|(h, _)| h).collect();
        for fh in f_handles {
            let mut typifier = naga::front::Typifier::new();
            let ctx = naga::proc::ResolveContext::with_locals(
                &module,
                &module.functions[fh].local_variables,
                &module.functions[fh].arguments,
            );
            let mut ok = true;
            for (eh, _) in module.functions[fh].expressions.iter() {
                if typifier.grow(eh, &module.functions[fh].expressions, &ctx).is_err() {
                    ok = false;
                    break;
                }
            }
            if ok {
                let mut body = std::mem::take(&mut module.functions[fh].body);
                let mut exprs = std::mem::take(&mut module.functions[fh].expressions);
                fix_block_stores(&mut body, &mut exprs, &typifier, &module.types);
                module.functions[fh].body = body;
                module.functions[fh].expressions = exprs;
            }
        }
        let n_eps = module.entry_points.len();
        for ei in 0..n_eps {
            let mut typifier = naga::front::Typifier::new();
            let ctx = naga::proc::ResolveContext::with_locals(
                &module,
                &module.entry_points[ei].function.local_variables,
                &module.entry_points[ei].function.arguments,
            );
            let mut ok = true;
            for (eh, _) in module.entry_points[ei].function.expressions.iter() {
                if typifier.grow(eh, &module.entry_points[ei].function.expressions, &ctx).is_err() {
                    ok = false;
                    break;
                }
            }
            if ok {
                let mut body = std::mem::take(&mut module.entry_points[ei].function.body);
                let mut exprs = std::mem::take(&mut module.entry_points[ei].function.expressions);
                fix_block_stores(&mut body, &mut exprs, &typifier, &module.types);
                module.entry_points[ei].function.body = body;
                module.entry_points[ei].function.expressions = exprs;
            }
        }
    }
    // Split Vertex and Fragment entry-point Matrix input arguments (e.g. `layout(location = 0) in mat4`) into
    // `columns` consecutive `@location(L + col)` vector arguments + Compose, since WGSL/Naga
    // forbids matrix types directly in shader stage I/O.
    for ep in &mut module.entry_points {
        if !matches!(ep.stage, ShaderStage::Vertex | ShaderStage::Fragment) {
            continue;
        }
        let has_mat_arg = ep.function.arguments.iter().any(|a| {
            matches!(module.types[a.ty].inner, TypeInner::Matrix { .. })
                && matches!(a.binding, Some(naga::Binding::Location { .. }))
        });
        if !has_mat_arg {
            continue;
        }
        let old_args = std::mem::take(&mut ep.function.arguments);
        let mut new_args: Vec<naga::FunctionArgument> = Vec::new();
        // old_arg_idx -> (new_base_idx, ncols_if_matrix, orig_mat_ty)
        let mut arg_remap: Vec<(u32, u32, Handle<naga::Type>)> = Vec::with_capacity(old_args.len());
        for a in old_args {
            if let (
                TypeInner::Matrix { columns, rows, scalar },
                Some(naga::Binding::Location { location, interpolation, sampling, second_blend_source }),
            ) = (module.types[a.ty].inner.clone(), a.binding.clone())
            {
                let col_ty = module.types.insert(
                    naga::Type { name: None, inner: TypeInner::Vector { size: rows, scalar } },
                    naga::Span::UNDEFINED,
                );
                let base = new_args.len() as u32;
                let ncols = columns as u32;
                for c in 0..ncols {
                    new_args.push(naga::FunctionArgument {
                        name: a.name.as_ref().map(|n| format!("{}_col{}", n, c)),
                        ty: col_ty,
                        binding: Some(naga::Binding::Location {
                            location: location + c,
                            interpolation,
                            sampling,
                            second_blend_source,
                        }),
                    });
                }
                arg_remap.push((base, ncols, a.ty));
            } else {
                let base = new_args.len() as u32;
                let ty = a.ty;
                new_args.push(a);
                arg_remap.push((base, 0, ty));
            }
        }
        ep.function.arguments = new_args;
        // Replace each Expression::FunctionArgument(old_i) for split matrices with Compose of
        // the new column FunctionArguments, emitting the Compose at entry of ep.function.body.
        let mut to_emit: Vec<Handle<naga::Expression>> = Vec::new();
        let orig_handles: Vec<Handle<naga::Expression>> = ep.function.expressions.iter().map(|(h, _)| h).collect();
        for eh in orig_handles {
            if let naga::Expression::FunctionArgument(old_i) = ep.function.expressions[eh] {
                if let Some(&(base, ncols, mat_ty)) = arg_remap.get(old_i as usize) {
                    if ncols == 0 {
                        ep.function.expressions[eh] = naga::Expression::FunctionArgument(base);
                    } else {
                        let mut cols = Vec::with_capacity(ncols as usize);
                        for c in 0..ncols {
                            cols.push(ep.function.expressions.append(
                                naga::Expression::FunctionArgument(base + c),
                                naga::Span::UNDEFINED,
                            ));
                        }
                        let comp = ep.function.expressions.append(
                            naga::Expression::Compose { ty: mat_ty, components: cols },
                            naga::Span::UNDEFINED,
                        );
                        to_emit.push(comp);
                        // Rewrite uses of `eh` in expressions & statements to `comp`.
                        // Keep `eh` as a harmless FunctionArgument(base) so arena stays valid.
                        ep.function.expressions[eh] = naga::Expression::FunctionArgument(base);
                        fn repl_eh(h: &mut Handle<naga::Expression>, from: Handle<naga::Expression>, to: Handle<naga::Expression>) {
                            if *h == from { *h = to; }
                        }
                        fn repl_block(blk: &mut naga::Block, from: Handle<naga::Expression>, to: Handle<naga::Expression>) {
                            for st in blk.iter_mut() {
                                match st {
                                    naga::Statement::Store { pointer, value } => {
                                        repl_eh(pointer, from, to);
                                        repl_eh(value, from, to);
                                    }
                                    naga::Statement::If { condition, accept, reject } => {
                                        repl_eh(condition, from, to);
                                        repl_block(accept, from, to);
                                        repl_block(reject, from, to);
                                    }
                                    naga::Statement::Switch { selector, cases } => {
                                        repl_eh(selector, from, to);
                                        for c in cases.iter_mut() { repl_block(&mut c.body, from, to); }
                                    }
                                    naga::Statement::Loop { body, continuing, break_if } => {
                                        repl_block(body, from, to);
                                        repl_block(continuing, from, to);
                                        if let Some(b) = break_if { repl_eh(b, from, to); }
                                    }
                                    naga::Statement::Block(b) => repl_block(b, from, to),
                                    naga::Statement::Return { value: Some(v) } => repl_eh(v, from, to),
                                    naga::Statement::Call { arguments, .. } => {
                                        for a in arguments.iter_mut() { repl_eh(a, from, to); }
                                    }
                                    _ => {}
                                }
                            }
                        }
                        for (jh, jexpr) in ep.function.expressions.iter_mut() {
                            if jh == comp { continue; }
                            match jexpr {
                                naga::Expression::Access { base: b, index: i } => { repl_eh(b, eh, comp); repl_eh(i, eh, comp); }
                                naga::Expression::AccessIndex { base: b, .. } => repl_eh(b, eh, comp),
                                naga::Expression::Compose { components, .. } => { for c in components.iter_mut() { repl_eh(c, eh, comp); } }
                                naga::Expression::Unary { expr, .. } | naga::Expression::Splat { value: expr, .. } | naga::Expression::Swizzle { vector: expr, .. } | naga::Expression::As { expr, .. } => repl_eh(expr, eh, comp),
                                naga::Expression::Binary { left, right, .. } => { repl_eh(left, eh, comp); repl_eh(right, eh, comp); }
                                naga::Expression::Select { condition, accept, reject } => { repl_eh(condition, eh, comp); repl_eh(accept, eh, comp); repl_eh(reject, eh, comp); }
                                _ => {}
                            }
                        }
                        repl_block(&mut ep.function.body, eh, comp);
                    }
                }
            }
        }
        if !to_emit.is_empty() {
            let mut prefix = naga::Block::new();
            for ch in to_emit {
                prefix.push(naga::Statement::Emit(naga::Range::new_from_bounds(ch, ch)), naga::Span::UNDEFINED);
            }
            let old_body = std::mem::take(&mut ep.function.body);
            for (st, sp) in old_body.span_into_iter() {
                prefix.push(st, sp);
            }
            ep.function.body = prefix;
        }
    }
    // Split Vertex entry-point Matrix output struct members (e.g. `layout(location = 0) out mat4`) into
    // `columns` consecutive `@location(L + col)` vector members so inter-stage matrix varyings validate in WGSL.
    for ep in &mut module.entry_points {
        if ep.stage != ShaderStage::Vertex {
            continue;
        }
        let Some(res_ty) = ep.function.result.as_ref().map(|r| r.ty) else { continue; };
        let members_clone = match module.types[res_ty].inner {
            TypeInner::Struct { ref members, .. } => {
                if !members.iter().any(|m| {
                    matches!(module.types[m.ty].inner, TypeInner::Matrix { .. })
                        && matches!(m.binding, Some(naga::Binding::Location { .. }))
                }) {
                    continue;
                }
                members.clone()
            }
            _ => continue,
        };
        let mut new_members: Vec<naga::StructMember> = Vec::new();
        let mut mat_cols_per_member: Vec<u32> = Vec::with_capacity(members_clone.len());
        let mut cur_off = 0u32;
        for m in members_clone {
            if let (
                TypeInner::Matrix { columns, rows, scalar },
                Some(naga::Binding::Location { location, interpolation, sampling, second_blend_source }),
            ) = (module.types[m.ty].inner.clone(), m.binding.clone())
            {
                let col_ty = module.types.insert(
                    naga::Type { name: None, inner: TypeInner::Vector { size: rows, scalar } },
                    naga::Span::UNDEFINED,
                );
                let ncols = columns as u32;
                for c in 0..ncols {
                    new_members.push(naga::StructMember {
                        name: m.name.as_ref().map(|n| format!("{}_col{}", n, c)),
                        ty: col_ty,
                        binding: Some(naga::Binding::Location {
                            location: location + c,
                            interpolation,
                            sampling,
                            second_blend_source,
                        }),
                        offset: cur_off,
                    });
                    cur_off += 16;
                }
                mat_cols_per_member.push(ncols);
            } else {
                let mut m2 = m;
                m2.offset = cur_off;
                cur_off += 16;
                new_members.push(m2);
                mat_cols_per_member.push(0);
            }
        }
        let new_struct = naga::Type {
            name: module.types[res_ty].name.clone(),
            inner: TypeInner::Struct { members: new_members, span: cur_off },
        };
        module.types.replace(res_ty, new_struct);
        let to_fix: Vec<Handle<naga::Expression>> = ep.function.expressions.iter()
            .filter_map(|(eh, e)| matches!(*e, naga::Expression::Compose { ty, .. } if ty == res_ty).then_some(eh))
            .collect();
        for eh in to_fix {
            let old_comps = match ep.function.expressions[eh] {
                naga::Expression::Compose { ref components, .. } => components.clone(),
                _ => continue,
            };
            let first_mat_comp = old_comps.iter().enumerate()
                .find(|&(mi, _)| mat_cols_per_member.get(mi).copied().unwrap_or(0) > 0)
                .map(|(_, &h)| h);
            let Some(fmc) = first_mat_comp else { continue; };
            // Overwrite old Compose in-place with an emittable AccessIndex(fmc, 0) so any
            // existing Statement::Emit covering `eh` stays valid (Literal would trigger ExpressionAlreadyInScope).
            ep.function.expressions[eh] = naga::Expression::AccessIndex { base: fmc, index: 0 };
            let mut new_comps: Vec<Handle<naga::Expression>> = Vec::new();
            let mut first_emit: Option<Handle<naga::Expression>> = None;
            let mut used_in_place = false;
            for (mi, &comp_h) in old_comps.iter().enumerate() {
                let ncols = mat_cols_per_member.get(mi).copied().unwrap_or(0);
                if ncols == 0 {
                    new_comps.push(comp_h);
                } else {
                    for c in 0..ncols {
                        if !used_in_place && c == 0 && comp_h == fmc {
                            used_in_place = true;
                            new_comps.push(eh);
                        } else {
                            let col_h = ep.function.expressions.append(
                                naga::Expression::AccessIndex { base: comp_h, index: c },
                                naga::Span::UNDEFINED,
                            );
                            if first_emit.is_none() { first_emit = Some(col_h); }
                            new_comps.push(col_h);
                        }
                    }
                }
            }
            let new_eh = ep.function.expressions.append(
                naga::Expression::Compose { ty: res_ty, components: new_comps },
                naga::Span::UNDEFINED,
            );
            let emit_start = first_emit.unwrap_or(new_eh);
            let mut new_body = naga::Block::new();
            for (stmt, span) in std::mem::take(&mut ep.function.body).span_into_iter() {
                if let naga::Statement::Return { value: Some(rv) } = stmt {
                    if rv == eh {
                        new_body.push(
                            naga::Statement::Emit(naga::Range::new_from_bounds(emit_start, new_eh)),
                            span,
                        );
                        new_body.push(naga::Statement::Return { value: Some(new_eh) }, span);
                        continue;
                    }
                }
                new_body.push(stmt, span);
            }
            ep.function.body = new_body;
        }
    }
    // Normalize depth-comparison ImageSample levels: WGSL textureSampleCompare only allows
    // SampleLevel::Auto (fragment) or SampleLevel::Zero (any stage), rejecting Bias/Exact/Gradient
    // with InvalidDepthSampleLevel.
    {
        let is_frag_module = module.entry_points.iter().any(|e| e.stage == ShaderStage::Fragment);
        let norm_depth_sample = |func: &mut naga::Function, allow_auto: bool| {
            for (_, expr) in func.expressions.iter_mut() {
                if let naga::Expression::ImageSample { depth_ref: Some(_), ref mut level, .. } = *expr {
                    match *level {
                        naga::SampleLevel::Auto | naga::SampleLevel::Zero => {}
                        naga::SampleLevel::Exact(_) => {
                            *level = naga::SampleLevel::Zero;
                        }
                        naga::SampleLevel::Bias(_) | naga::SampleLevel::Gradient { .. } => {
                            *level = if allow_auto { naga::SampleLevel::Auto } else { naga::SampleLevel::Zero };
                        }
                    }
                }
            }
        };
        for (_, func) in module.functions.iter_mut() {
            norm_depth_sample(func, is_frag_module);
        }
        for ep in module.entry_points.iter_mut() {
            norm_depth_sample(&mut ep.function, ep.stage == ShaderStage::Fragment);
        }
    }
    // Naga's WGSL writer names unnamed SPIR-V helper functions `fn function(...)`, which shadows
    // WGSL's `function` address-space identifier in `ptr<function, T>` and triggers a Tint
    // cyclic-dependency parse error. Give unnamed / colliding helper functions safe names.
    for (fh, func) in module.functions.iter_mut() {
        let needs_rename = match func.name.as_deref() {
            None | Some("") => true,
            Some("function" | "private" | "workgroup" | "uniform" | "storage" | "read" | "write" | "read_write") => true,
            _ => false,
        };
        if needs_rename {
            func.name = Some(format!("_vmia_fn_{}", fh.index()));
        }
    }
    // Fix Naga 24.0.0 SPIR-V RowMajor matrix store bug: Naga transposes RowMajor struct
    // fields (e.g. mat3x4 -> mat4x3) and transposes on load, but omits Transpose on Store,
    // causing Validator InvalidStoreTypes. Wrap mismatched matrix stores in Transpose.
    {
        fn fix_row_major_stores_block(
            blk: &mut naga::Block,
            func_exprs: &mut naga::Arena<naga::Expression>,
            func_locals: &naga::Arena<naga::LocalVariable>,
            func_args: &[naga::FunctionArgument],
            types: &naga::UniqueArena<naga::Type>,
            globals: &naga::Arena<naga::GlobalVariable>,
            constants: &naga::Arena<naga::Constant>,
        ) {
            // Check stores in this block and recurse into sub-blocks.
            let old = std::mem::take(blk);
            for (mut stmt, sp) in old.span_into_iter() {
                match &mut stmt {
                    naga::Statement::Store { pointer, value } => {
                        // Resolve pointee and value matrix dimensions using a lightweight view.
                        let resolve = |eh: Handle<naga::Expression>| -> Option<TypeInner> {
                            fn rec(
                                eh: Handle<naga::Expression>,
                                exprs: &naga::Arena<naga::Expression>,
                                locals: &naga::Arena<naga::LocalVariable>,
                                args: &[naga::FunctionArgument],
                                types: &naga::UniqueArena<naga::Type>,
                                globals: &naga::Arena<naga::GlobalVariable>,
                                constants: &naga::Arena<naga::Constant>,
                                d: u32,
                            ) -> Option<TypeInner> {
                                if d > 16 { return None; }
                                match &exprs[eh] {
                                    naga::Expression::GlobalVariable(gh) => Some(types[globals[*gh].ty].inner.clone()),
                                    naga::Expression::LocalVariable(lh) => Some(types[locals[*lh].ty].inner.clone()),
                                    naga::Expression::FunctionArgument(i) => {
                                        let a = args.get(*i as usize)?;
                                        match &types[a.ty].inner {
                                            TypeInner::Pointer { base, .. } => Some(types[*base].inner.clone()),
                                            o => Some(o.clone()),
                                        }
                                    }
                                    naga::Expression::Constant(ch) => Some(types[constants[*ch].ty].inner.clone()),
                                    naga::Expression::ZeroValue(th) | naga::Expression::Compose { ty: th, .. } => Some(types[*th].inner.clone()),
                                    naga::Expression::Load { pointer } => rec(*pointer, exprs, locals, args, types, globals, constants, d + 1),
                                    naga::Expression::AccessIndex { base, index } => match rec(*base, exprs, locals, args, types, globals, constants, d + 1)? {
                                        TypeInner::Struct { members, .. } => members.get(*index as usize).map(|m| types[m.ty].inner.clone()),
                                        TypeInner::Array { base: eb, .. } => Some(types[eb].inner.clone()),
                                        TypeInner::Matrix { rows, scalar, .. } => Some(TypeInner::Vector { size: rows, scalar }),
                                        _ => None,
                                    },
                                    naga::Expression::Access { base, .. } => match rec(*base, exprs, locals, args, types, globals, constants, d + 1)? {
                                        TypeInner::Array { base: eb, .. } => Some(types[eb].inner.clone()),
                                        TypeInner::Matrix { rows, scalar, .. } => Some(TypeInner::Vector { size: rows, scalar }),
                                        _ => None,
                                    },
                                    naga::Expression::Math { fun: naga::MathFunction::Transpose, arg, .. } => {
                                        if let Some(TypeInner::Matrix { columns, rows, scalar }) = rec(*arg, exprs, locals, args, types, globals, constants, d + 1) {
                                            Some(TypeInner::Matrix { columns: rows, rows: columns, scalar })
                                        } else { None }
                                    }
                                    _ => None,
                                }
                            }
                            rec(eh, func_exprs, func_locals, func_args, types, globals, constants, 0)
                        };
                        if let (
                            Some(TypeInner::Matrix { columns: pc, rows: pr, scalar: ps }),
                            Some(TypeInner::Matrix { columns: vc, rows: vr, scalar: vs }),
                        ) = (resolve(*pointer), resolve(*value))
                        {
                            if ps == vs && pc == vr && pr == vc && pc != pr {
                                let tr = func_exprs.append(
                                    naga::Expression::Math {
                                        fun: naga::MathFunction::Transpose,
                                        arg: *value,
                                        arg1: None,
                                        arg2: None,
                                        arg3: None,
                                    },
                                    sp,
                                );
                                blk.push(naga::Statement::Emit(naga::Range::new_from_bounds(tr, tr)), sp);
                                *value = tr;
                            }
                        }
                    }
                    naga::Statement::Block(b) => fix_row_major_stores_block(b, func_exprs, func_locals, func_args, types, globals, constants),
                    naga::Statement::If { accept, reject, .. } => {
                        fix_row_major_stores_block(accept, func_exprs, func_locals, func_args, types, globals, constants);
                        fix_row_major_stores_block(reject, func_exprs, func_locals, func_args, types, globals, constants);
                    }
                    naga::Statement::Switch { cases, .. } => {
                        for c in cases.iter_mut() {
                            fix_row_major_stores_block(&mut c.body, func_exprs, func_locals, func_args, types, globals, constants);
                        }
                    }
                    naga::Statement::Loop { body, continuing, .. } => {
                        fix_row_major_stores_block(body, func_exprs, func_locals, func_args, types, globals, constants);
                        fix_row_major_stores_block(continuing, func_exprs, func_locals, func_args, types, globals, constants);
                    }
                    _ => {}
                }
                blk.push(stmt, sp);
            }
        }
        for (_, func) in module.functions.iter_mut() {
            fix_row_major_stores_block(&mut func.body, &mut func.expressions, &func.local_variables, &func.arguments, &module.types, &module.global_variables, &module.constants);
        }
        for ep in module.entry_points.iter_mut() {
            fix_row_major_stores_block(&mut ep.function.body, &mut ep.function.expressions, &ep.function.local_variables, &ep.function.arguments, &module.types, &module.global_variables, &module.constants);
        }
    }
    // #240: Ensure PredeclaredType::ModfResult / FrexpResult are registered in module.special_types
    // whenever any function uses MathFunction::Modf or MathFunction::Frexp (prevents Naga MissingSpecialType).
    {
        let mut need_modf = false;
        let mut need_frexp = false;
        for (_, f) in module.functions.iter() {
            for (_, e) in f.expressions.iter() {
                if let naga::Expression::Math { fun, .. } = *e {
                    if fun == naga::MathFunction::Modf { need_modf = true; }
                    if fun == naga::MathFunction::Frexp { need_frexp = true; }
                }
            }
        }
        for ep in &module.entry_points {
            for (_, e) in ep.function.expressions.iter() {
                if let naga::Expression::Math { fun, .. } = *e {
                    if fun == naga::MathFunction::Modf { need_modf = true; }
                    if fun == naga::MathFunction::Frexp { need_frexp = true; }
                }
            }
        }
        if need_modf || need_frexp {
            for sz in [None, Some(naga::VectorSize::Bi), Some(naga::VectorSize::Tri), Some(naga::VectorSize::Quad)] {
                if need_modf {
                    module.generate_predeclared_type(naga::PredeclaredType::ModfResult { size: sz, scalar: naga::Scalar::F32 });
                }
                if need_frexp {
                    module.generate_predeclared_type(naga::PredeclaredType::FrexpResult { size: sz, scalar: naga::Scalar::F32 });
                }
            }
        }
    }
    // #241: Lower scalar f32 Reflect / Refract / FaceForward to vec2<f32>(..., 0.0) + .x
    // because GLSL/SPIR-V allows scalar float operands while WGSL/Naga requires vectors.
    {
        fn lower_scalar_geom_fn(
            func: &mut naga::Function,
            vec2_f32_ty: Handle<naga::Type>,
            scalar_geom_handles: &[Handle<naga::Expression>],
        ) {
            fn rh(map: &[Handle<naga::Expression>], h: Handle<naga::Expression>) -> Handle<naga::Expression> { map[h.index()] }
            fn ro(map: &[Handle<naga::Expression>], o: Option<Handle<naga::Expression>>) -> Option<Handle<naga::Expression>> { o.map(|h| map[h.index()]) }
            fn rb(first_map: &[Handle<naga::Expression>], val_map: &[Handle<naga::Expression>], block: &mut naga::Block) {
                for stmt in block.iter_mut() {
                    match stmt {
                        naga::Statement::Emit(r) => {
                            if let Some((f, l)) = r.first_and_last() {
                                *r = naga::Range::new_from_bounds(first_map[f.index()], val_map[l.index()]);
                            }
                        }
                        naga::Statement::Block(b) => rb(first_map, val_map, b),
                        naga::Statement::If { condition, accept, reject } => {
                            *condition = rh(val_map, *condition);
                            rb(first_map, val_map, accept);
                            rb(first_map, val_map, reject);
                        }
                        naga::Statement::Switch { selector, cases } => {
                            *selector = rh(val_map, *selector);
                            for c in cases.iter_mut() { rb(first_map, val_map, &mut c.body); }
                        }
                        naga::Statement::Loop { body, continuing, break_if } => {
                            rb(first_map, val_map, body);
                            rb(first_map, val_map, continuing);
                            *break_if = ro(val_map, *break_if);
                        }
                        naga::Statement::Return { value } => *value = ro(val_map, *value),
                        naga::Statement::Store { pointer, value } => {
                            *pointer = rh(val_map, *pointer);
                            *value = rh(val_map, *value);
                        }
                        naga::Statement::ImageStore { image, coordinate, array_index, value } => {
                            *image = rh(val_map, *image);
                            *coordinate = rh(val_map, *coordinate);
                            *array_index = ro(val_map, *array_index);
                            *value = rh(val_map, *value);
                        }
                        naga::Statement::Atomic { pointer, fun, value, result } => {
                            *pointer = rh(val_map, *pointer);
                            if let naga::AtomicFunction::Exchange { compare: Some(c) } = fun { *c = rh(val_map, *c); }
                            *value = rh(val_map, *value);
                            *result = ro(val_map, *result);
                        }
                        naga::Statement::WorkGroupUniformLoad { pointer, result } => {
                            *pointer = rh(val_map, *pointer);
                            *result = rh(val_map, *result);
                        }
                        naga::Statement::Call { arguments, result, .. } => {
                            for a in arguments.iter_mut() { *a = rh(val_map, *a); }
                            *result = ro(val_map, *result);
                        }
                        _ => {}
                    }
                }
            }
            let old_arena = std::mem::take(&mut func.expressions);
            let mut new_arena = naga::Arena::new();
            let zero_h = new_arena.append(naga::Expression::Literal(naga::Literal::F32(0.0)), naga::Span::UNDEFINED);
            let mut first_map: Vec<Handle<naga::Expression>> = Vec::with_capacity(old_arena.len());
            let mut val_map: Vec<Handle<naga::Expression>> = Vec::with_capacity(old_arena.len());
            for (oh, expr) in old_arena.iter() {
                let span = old_arena.get_span(oh);
                if scalar_geom_handles.contains(&oh) {
                    if let naga::Expression::Math { fun, arg, arg1, arg2, .. } = *expr {
                        let v0 = new_arena.append(naga::Expression::Compose { ty: vec2_f32_ty, components: vec![rh(&val_map, arg), zero_h] }, span);
                        let v1 = arg1.map(|a1| new_arena.append(naga::Expression::Compose { ty: vec2_f32_ty, components: vec![rh(&val_map, a1), zero_h] }, span));
                        let m_arg2 = if fun == naga::MathFunction::FaceForward {
                            arg2.map(|a2| new_arena.append(naga::Expression::Compose { ty: vec2_f32_ty, components: vec![rh(&val_map, a2), zero_h] }, span))
                        } else {
                            ro(&val_map, arg2)
                        };
                        let m_res = new_arena.append(naga::Expression::Math { fun, arg: v0, arg1: v1, arg2: m_arg2, arg3: None }, span);
                        let sx = new_arena.append(naga::Expression::AccessIndex { base: m_res, index: 0 }, span);
                        first_map.push(v0);
                        val_map.push(sx);
                        continue;
                    }
                }
                let mut e = expr.clone();
                match &mut e {
                    naga::Expression::Compose { components, .. } => { for c in components.iter_mut() { *c = rh(&val_map, *c); } }
                    naga::Expression::Access { base, index } => { *base = rh(&val_map, *base); *index = rh(&val_map, *index); }
                    naga::Expression::AccessIndex { base, .. } => *base = rh(&val_map, *base),
                    naga::Expression::Splat { value, .. } => *value = rh(&val_map, *value),
                    naga::Expression::Swizzle { vector, .. } => *vector = rh(&val_map, *vector),
                    naga::Expression::Load { pointer } => *pointer = rh(&val_map, *pointer),
                    naga::Expression::ImageSample { image, sampler, coordinate, array_index, offset, level, depth_ref, .. } => {
                        *image = rh(&val_map, *image); *sampler = rh(&val_map, *sampler); *coordinate = rh(&val_map, *coordinate);
                        *array_index = ro(&val_map, *array_index); *offset = ro(&val_map, *offset);
                        match level {
                            naga::SampleLevel::Exact(h) | naga::SampleLevel::Bias(h) => *h = rh(&val_map, *h),
                            naga::SampleLevel::Gradient { x, y } => { *x = rh(&val_map, *x); *y = rh(&val_map, *y); }
                            _ => {}
                        }
                        *depth_ref = ro(&val_map, *depth_ref);
                    }
                    naga::Expression::ImageLoad { image, coordinate, array_index, sample, level } => {
                        *image = rh(&val_map, *image); *coordinate = rh(&val_map, *coordinate);
                        *array_index = ro(&val_map, *array_index); *sample = ro(&val_map, *sample); *level = ro(&val_map, *level);
                    }
                    naga::Expression::ImageQuery { image, query } => {
                        *image = rh(&val_map, *image);
                        if let naga::ImageQuery::Size { level: Some(l) } = query { *l = rh(&val_map, *l); }
                    }
                    naga::Expression::Unary { expr: x, .. } => *x = rh(&val_map, *x),
                    naga::Expression::Binary { left, right, .. } => { *left = rh(&val_map, *left); *right = rh(&val_map, *right); }
                    naga::Expression::Select { condition, accept, reject } => {
                        *condition = rh(&val_map, *condition); *accept = rh(&val_map, *accept); *reject = rh(&val_map, *reject);
                    }
                    naga::Expression::Derivative { expr: x, .. } => *x = rh(&val_map, *x),
                    naga::Expression::Relational { argument, .. } => *argument = rh(&val_map, *argument),
                    naga::Expression::Math { arg, arg1, arg2, arg3, .. } => {
                        *arg = rh(&val_map, *arg); *arg1 = ro(&val_map, *arg1); *arg2 = ro(&val_map, *arg2); *arg3 = ro(&val_map, *arg3);
                    }
                    naga::Expression::As { expr: x, .. } => *x = rh(&val_map, *x),
                    naga::Expression::ArrayLength(x) => *x = rh(&val_map, *x),
                    _ => {}
                }
                let nh = new_arena.append(e, span);
                first_map.push(nh);
                val_map.push(nh);
            }
            func.expressions = new_arena;
            rb(&first_map, &val_map, &mut func.body);
            let old_named = std::mem::take(&mut func.named_expressions);
            for (oh, name) in old_named {
                func.named_expressions.insert(val_map[oh.index()], name);
            }
        }
        let find_scalar_geom = |m: &naga::Module, func: &naga::Function| -> Vec<Handle<naga::Expression>> {
            let mut out = Vec::new();
            let has_geom = func.expressions.iter().any(|(_, e)| matches!(
                *e,
                naga::Expression::Math { fun: naga::MathFunction::Refract | naga::MathFunction::Reflect | naga::MathFunction::FaceForward | naga::MathFunction::Normalize, .. }
            ));
            if !has_geom { return out; }
            let mut typifier = naga::front::Typifier::new();
            let ctx = naga::proc::ResolveContext::with_locals(m, &func.local_variables, &func.arguments);
            for (eh, e) in func.expressions.iter() {
                if let naga::Expression::Math {
                    fun: naga::MathFunction::Refract | naga::MathFunction::Reflect | naga::MathFunction::FaceForward | naga::MathFunction::Normalize,
                    arg,
                    ..
                } = *e {
                    let is_scalar_f32 = typifier.get(arg, &m.types) == &TypeInner::Scalar(naga::Scalar::F32);
                    if is_scalar_f32 {
                        out.push(eh);
                    }
                }
                let _ = typifier.grow(eh, &func.expressions, &ctx);
            }
            out
        };
        let mut fn_targets: Vec<(Handle<naga::Function>, Vec<Handle<naga::Expression>>)> = Vec::new();
        for (fh, func) in module.functions.iter() {
            let v = find_scalar_geom(&module, func);
            if !v.is_empty() { fn_targets.push((fh, v)); }
        }
        let mut ep_targets: Vec<(usize, Vec<Handle<naga::Expression>>)> = Vec::new();
        for (ei, ep) in module.entry_points.iter().enumerate() {
            let v = find_scalar_geom(&module, &ep.function);
            if !v.is_empty() { ep_targets.push((ei, v)); }
        }
        if !fn_targets.is_empty() || !ep_targets.is_empty() {
            let vec2_f32_ty = module.types.insert(
                naga::Type { name: None, inner: TypeInner::Vector { size: naga::VectorSize::Bi, scalar: naga::Scalar::F32 } },
                naga::Span::UNDEFINED,
            );
            for (fh, v) in fn_targets {
                lower_scalar_geom_fn(&mut module.functions[fh], vec2_f32_ty, &v);
            }
            for (ei, v) in ep_targets {
                lower_scalar_geom_fn(&mut module.entry_points[ei].function, vec2_f32_ty, &v);
            }
        }
    }
    // Lower non-empty switch fall-through cases (which Naga 24's WGSL writer rejects with
    // `Unimplemented("fall-through switch case block")`) by cloning the subsequent non-empty
    // case body with freshly allocated expression handles (so Naga's WGSL writer emits fresh
    // `let _eN` bindings in each switch arm rather than referencing an out-of-scope sibling arm).
    fn collect_emits(block: &naga::Block, out: &mut Vec<naga::Handle<naga::Expression>>) {
        for stmt in block.iter() {
            match stmt {
                naga::Statement::Emit(range) => {
                    for h in range.clone() {
                        if !out.contains(&h) { out.push(h); }
                    }
                }
                naga::Statement::Block(b) => collect_emits(b, out),
                naga::Statement::If { accept, reject, .. } => {
                    collect_emits(accept, out);
                    collect_emits(reject, out);
                }
                naga::Statement::Loop { body, continuing, .. } => {
                    collect_emits(body, out);
                    collect_emits(continuing, out);
                }
                naga::Statement::Switch { cases, .. } => {
                    for c in cases { collect_emits(&c.body, out); }
                }
                _ => {}
            }
        }
    }
    fn remap_expr_handles(e: &mut naga::Expression, map: &std::collections::HashMap<naga::Handle<naga::Expression>, naga::Handle<naga::Expression>>) {
        let rm = |h: &mut naga::Handle<naga::Expression>| {
            if let Some(&nh) = map.get(h) { *h = nh; }
        };
        match e {
            naga::Expression::Compose { components, .. } => { for c in components.iter_mut() { rm(c); } }
            naga::Expression::Access { base, index } => { rm(base); rm(index); }
            naga::Expression::AccessIndex { base, .. }
            | naga::Expression::Splat { value: base, .. }
            | naga::Expression::Swizzle { vector: base, .. }
            | naga::Expression::Load { pointer: base }
            | naga::Expression::Unary { expr: base, .. }
            | naga::Expression::Relational { argument: base, .. }
            | naga::Expression::As { expr: base, .. }
            | naga::Expression::Derivative { expr: base, .. }
            | naga::Expression::ArrayLength(base) => rm(base),
            naga::Expression::Binary { left, right, .. } => { rm(left); rm(right); }
            naga::Expression::Select { condition, accept, reject } => { rm(condition); rm(accept); rm(reject); }
            naga::Expression::Math { arg, arg1, arg2, arg3, .. } => {
                rm(arg);
                if let Some(a) = arg1 { rm(a); }
                if let Some(a) = arg2 { rm(a); }
                if let Some(a) = arg3 { rm(a); }
            }
            naga::Expression::ImageSample { image, sampler, coordinate, array_index, offset, level, depth_ref, .. } => {
                rm(image); rm(sampler); rm(coordinate);
                if let Some(a) = array_index { rm(a); }
                if let Some(o) = offset { rm(o); }
                if let Some(d) = depth_ref { rm(d); }
                match level {
                    naga::SampleLevel::Exact(x) | naga::SampleLevel::Bias(x) => rm(x),
                    naga::SampleLevel::Gradient { x, y } => { rm(x); rm(y); }
                    _ => {}
                }
            }
            naga::Expression::ImageLoad { image, coordinate, array_index, sample, level } => {
                rm(image); rm(coordinate);
                if let Some(a) = array_index { rm(a); }
                if let Some(s) = sample { rm(s); }
                if let Some(l) = level { rm(l); }
            }
            naga::Expression::ImageQuery { image, query } => {
                rm(image);
                if let naga::ImageQuery::Size { level: Some(l) } = query { rm(l); }
            }
            _ => {}
        }
    }
    fn clone_block_remapped(
        src: &naga::Block,
        map: &std::collections::HashMap<naga::Handle<naga::Expression>, naga::Handle<naga::Expression>>,
    ) -> naga::Block {
        let rm = |h: naga::Handle<naga::Expression>| -> naga::Handle<naga::Expression> {
            map.get(&h).copied().unwrap_or(h)
        };
        let mut dst = naga::Block::new();
        for (stmt, span) in src.span_iter() {
            let sp = *span;
            match stmt {
                naga::Statement::Emit(range) => {
                    for h in range.clone() {
                        let nh = rm(h);
                        dst.push(naga::Statement::Emit(naga::Range::new_from_bounds(nh, nh)), sp);
                    }
                }
                naga::Statement::Block(b) => dst.push(naga::Statement::Block(clone_block_remapped(b, map)), sp),
                naga::Statement::If { condition, accept, reject } => dst.push(naga::Statement::If {
                    condition: rm(*condition),
                    accept: clone_block_remapped(accept, map),
                    reject: clone_block_remapped(reject, map),
                }, sp),
                naga::Statement::Switch { selector, cases } => dst.push(naga::Statement::Switch {
                    selector: rm(*selector),
                    cases: cases.iter().map(|c| naga::SwitchCase {
                        value: c.value,
                        body: clone_block_remapped(&c.body, map),
                        fall_through: c.fall_through,
                    }).collect(),
                }, sp),
                naga::Statement::Loop { body, continuing, break_if } => dst.push(naga::Statement::Loop {
                    body: clone_block_remapped(body, map),
                    continuing: clone_block_remapped(continuing, map),
                    break_if: break_if.map(rm),
                }, sp),
                naga::Statement::Store { pointer, value } => dst.push(naga::Statement::Store {
                    pointer: rm(*pointer),
                    value: rm(*value),
                }, sp),
                naga::Statement::Return { value } => dst.push(naga::Statement::Return { value: value.map(rm) }, sp),
                naga::Statement::Call { function, arguments, result } => dst.push(naga::Statement::Call {
                    function: *function,
                    arguments: arguments.iter().map(|&a| rm(a)).collect(),
                    result: result.map(rm),
                }, sp),
                naga::Statement::ImageStore { image, coordinate, array_index, value } => dst.push(naga::Statement::ImageStore {
                    image: rm(*image),
                    coordinate: rm(*coordinate),
                    array_index: array_index.map(rm),
                    value: rm(*value),
                }, sp),
                naga::Statement::Atomic { pointer, fun, value, result } => dst.push(naga::Statement::Atomic {
                    pointer: rm(*pointer),
                    fun: *fun,
                    value: rm(*value),
                    result: result.map(rm),
                }, sp),
                other => dst.push(other.clone(), sp),
            }
        }
        dst
    }
    fn lower_switch_fallthrough(block: &mut naga::Block, exprs: &mut naga::Arena<naga::Expression>) {
        let old = std::mem::take(block);
        for (mut stmt, span) in old.span_into_iter() {
            match &mut stmt {
                naga::Statement::Block(b) => lower_switch_fallthrough(b, exprs),
                naga::Statement::If { accept, reject, .. } => {
                    lower_switch_fallthrough(accept, exprs);
                    lower_switch_fallthrough(reject, exprs);
                }
                naga::Statement::Loop { body, continuing, .. } => {
                    lower_switch_fallthrough(body, exprs);
                    lower_switch_fallthrough(continuing, exprs);
                }
                naga::Statement::Switch { cases, .. } => {
                    for c in cases.iter_mut() {
                        lower_switch_fallthrough(&mut c.body, exprs);
                    }
                    let n = cases.len();
                    for i in (0..n).rev() {
                        if cases[i].fall_through && !cases[i].body.is_empty() {
                            let mut j = i + 1;
                            while j < n && cases[j].body.is_empty() && cases[j].fall_through {
                                j += 1;
                            }
                            if j < n && !cases[j].body.is_empty() {
                                let mut emitted: Vec<naga::Handle<naga::Expression>> = Vec::new();
                                collect_emits(&cases[j].body, &mut emitted);
                                emitted.sort_by_key(|h| h.index());
                                let mut map: std::collections::HashMap<naga::Handle<naga::Expression>, naga::Handle<naga::Expression>> = std::collections::HashMap::new();
                                for old_h in emitted {
                                    let sp = exprs.get_span(old_h);
                                    let mut ne = exprs[old_h].clone();
                                    remap_expr_handles(&mut ne, &map);
                                    let new_h = exprs.append(ne, sp);
                                    map.insert(old_h, new_h);
                                }
                                let cloned = clone_block_remapped(&cases[j].body, &map);
                                for (s, sp) in cloned.span_into_iter() {
                                    cases[i].body.push(s, sp);
                                }
                            }
                            cases[i].fall_through = false;
                        }
                    }
                }
                _ => {}
            }
            block.push(stmt, span);
        }
    }
    for (_, f) in module.functions.iter_mut() {
        let mut body = std::mem::take(&mut f.body);
        lower_switch_fallthrough(&mut body, &mut f.expressions);
        f.body = body;
    }
    for ep in module.entry_points.iter_mut() {
        let mut body = std::mem::take(&mut ep.function.body);
        lower_switch_fallthrough(&mut body, &mut ep.function.expressions);
        ep.function.body = body;
        // Vulkan allows vertex shaders (e.g. rasterizerDiscardEnable or SSBO-only VS) to have
        // no Position output; WebGPU/Naga requires every Vertex entry point to output @builtin(position).
        if ep.stage == ShaderStage::Vertex {
            let has_pos = match &ep.function.result {
                None => false,
                Some(res) => match &res.binding {
                    Some(naga::Binding::BuiltIn(naga::BuiltIn::Position { .. })) => true,
                    Some(_) => false,
                    None => match &module.types[res.ty].inner {
                        TypeInner::Struct { members, .. } => members.iter().any(|m| {
                            matches!(m.binding, Some(naga::Binding::BuiltIn(naga::BuiltIn::Position { .. })))
                        }),
                        _ => false,
                    },
                },
            };
            if !has_pos {
                let v4_ty = module.types.insert(
                    naga::Type {
                        name: None,
                        inner: TypeInner::Vector {
                            size: naga::VectorSize::Quad,
                            scalar: naga::Scalar::F32,
                        },
                    },
                    naga::Span::UNDEFINED,
                );
                let zpos = ep.function.expressions.append(
                    naga::Expression::ZeroValue(v4_ty),
                    naga::Span::UNDEFINED,
                );
                match ep.function.result.clone() {
                    None => {
                        ep.function.result = Some(naga::FunctionResult {
                            ty: v4_ty,
                            binding: Some(naga::Binding::BuiltIn(naga::BuiltIn::Position { invariant: false })),
                        });
                        fn patch_void_returns(block: &mut naga::Block, val: Handle<naga::Expression>) {
                            for stmt in block.iter_mut() {
                                match stmt {
                                    naga::Statement::Return { value } if value.is_none() => {
                                        *value = Some(val);
                                    }
                                    naga::Statement::Block(b) => patch_void_returns(b, val),
                                    naga::Statement::If { accept, reject, .. } => {
                                        patch_void_returns(accept, val);
                                        patch_void_returns(reject, val);
                                    }
                                    naga::Statement::Switch { cases, .. } => {
                                        for c in cases.iter_mut() {
                                            patch_void_returns(&mut c.body, val);
                                        }
                                    }
                                    naga::Statement::Loop { body, continuing, .. } => {
                                        patch_void_returns(body, val);
                                        patch_void_returns(continuing, val);
                                    }
                                    _ => {}
                                }
                            }
                        }
                        patch_void_returns(&mut ep.function.body, zpos);
                        if !matches!(ep.function.body.last(), Some(naga::Statement::Return { .. })) {
                            ep.function.body.push(
                                naga::Statement::Return { value: Some(zpos) },
                                naga::Span::UNDEFINED,
                            );
                        }
                    }
                    Some(res) => {
                        let old_struct = match &module.types[res.ty].inner {
                            TypeInner::Struct { members, span } => Some((members.clone(), *span)),
                            _ => None,
                        };
                        let (new_struct_ty, n_orig) = if let Some((mut members, span)) = old_struct {
                            let n = members.len();
                            let pos_off = (span + 15) & !15;
                            members.push(naga::StructMember {
                                name: Some("_vmia_pos".to_string()),
                                ty: v4_ty,
                                binding: Some(naga::Binding::BuiltIn(naga::BuiltIn::Position { invariant: false })),
                                offset: pos_off,
                            });
                            let sty = module.types.insert(
                                naga::Type {
                                    name: Some("_VmiaVsOutPos".to_string()),
                                    inner: TypeInner::Struct { members, span: pos_off + 16 },
                                },
                                naga::Span::UNDEFINED,
                            );
                            (sty, Some(n))
                        } else {
                            let out0_binding = if matches!(res.binding, Some(naga::Binding::BuiltIn(naga::BuiltIn::PointSize))) {
                                Some(naga::Binding::Location {
                                    location: 14,
                                    interpolation: Some(naga::Interpolation::Flat),
                                    sampling: None,
                                    second_blend_source: false,
                                })
                            } else {
                                res.binding.clone()
                            };
                            let members = vec![
                                naga::StructMember {
                                    name: Some("_vmia_out0".to_string()),
                                    ty: res.ty,
                                    binding: out0_binding,
                                    offset: 0,
                                },
                                naga::StructMember {
                                    name: Some("_vmia_pos".to_string()),
                                    ty: v4_ty,
                                    binding: Some(naga::Binding::BuiltIn(naga::BuiltIn::Position { invariant: false })),
                                    offset: 16,
                                },
                            ];
                            let sty = module.types.insert(
                                naga::Type {
                                    name: Some("_VmiaVsOutPos".to_string()),
                                    inner: TypeInner::Struct { members, span: 32 },
                                },
                                naga::Span::UNDEFINED,
                            );
                            (sty, None)
                        };
                        ep.function.result = Some(naga::FunctionResult {
                            ty: new_struct_ty,
                            binding: None,
                        });
                        fn patch_val_returns(
                            block: &mut naga::Block,
                            exprs: &mut naga::Arena<naga::Expression>,
                            new_struct_ty: Handle<naga::Type>,
                            n_orig: Option<usize>,
                            zpos: Handle<naga::Expression>,
                        ) {
                            let stmts = std::mem::take(block);
                            let mut out = naga::Block::new();
                            for (stmt, span) in stmts.span_into_iter() {
                                match stmt {
                                    naga::Statement::Return { value: Some(v) } => {
                                        let range_start = exprs.len();
                                        let mut comps = Vec::new();
                                        if let Some(n) = n_orig {
                                            if let naga::Expression::Compose { components, .. } = &exprs[v] {
                                                comps.extend(components.iter().copied());
                                            } else {
                                                for idx in 0..n {
                                                    let ai = exprs.append(
                                                        naga::Expression::AccessIndex { base: v, index: idx as u32 },
                                                        naga::Span::UNDEFINED,
                                                    );
                                                    comps.push(ai);
                                                }
                                            }
                                        } else {
                                            comps.push(v);
                                        }
                                        comps.push(zpos);
                                        let comp = exprs.append(
                                            naga::Expression::Compose { ty: new_struct_ty, components: comps },
                                            naga::Span::UNDEFINED,
                                        );
                                        let r = exprs.range_from(range_start);
                                        out.push(naga::Statement::Emit(r), naga::Span::UNDEFINED);
                                        out.push(naga::Statement::Return { value: Some(comp) }, span);
                                    }
                                    naga::Statement::Block(mut b) => {
                                        patch_val_returns(&mut b, exprs, new_struct_ty, n_orig, zpos);
                                        out.push(naga::Statement::Block(b), span);
                                    }
                                    naga::Statement::If { condition, mut accept, mut reject } => {
                                        patch_val_returns(&mut accept, exprs, new_struct_ty, n_orig, zpos);
                                        patch_val_returns(&mut reject, exprs, new_struct_ty, n_orig, zpos);
                                        out.push(naga::Statement::If { condition, accept, reject }, span);
                                    }
                                    naga::Statement::Switch { selector, mut cases } => {
                                        for c in cases.iter_mut() {
                                            patch_val_returns(&mut c.body, exprs, new_struct_ty, n_orig, zpos);
                                        }
                                        out.push(naga::Statement::Switch { selector, cases }, span);
                                    }
                                    naga::Statement::Loop { mut body, mut continuing, break_if } => {
                                        patch_val_returns(&mut body, exprs, new_struct_ty, n_orig, zpos);
                                        patch_val_returns(&mut continuing, exprs, new_struct_ty, n_orig, zpos);
                                        out.push(naga::Statement::Loop { body, continuing, break_if }, span);
                                    }
                                    other => out.push(other, span),
                                }
                            }
                            *block = out;
                        }
                        patch_val_returns(
                            &mut ep.function.body,
                            &mut ep.function.expressions,
                            new_struct_ty,
                            n_orig,
                            zpos,
                        );
                    }
                }
            }
        }
    }
    // WebGPU/WGSL forbids empty structs (`struct S {}`); populate any empty struct with a dummy u32
    // member and update matching empty Compose expressions so SPIR-V empty_struct tests compile cleanly.
    let empty_structs: Vec<Handle<naga::Type>> = module
        .types
        .iter()
        .filter_map(|(h, t)| match &t.inner {
            TypeInner::Struct { members, .. } if members.is_empty() => Some(h),
            _ => None,
        })
        .collect();
    if !empty_structs.is_empty() {
        let u32_ty = module.types.insert(
            naga::Type {
                name: None,
                inner: TypeInner::Scalar(naga::Scalar::U32),
            },
            naga::Span::UNDEFINED,
        );
        for &th in &empty_structs {
            let old = &module.types[th];
            let new_span = match old.inner {
                TypeInner::Struct { span, .. } => span.max(4),
                _ => 4,
            };
            let new_ty = naga::Type {
                name: old.name.clone(),
                inner: TypeInner::Struct {
                    members: vec![naga::StructMember {
                        name: Some("_vmia_empty".to_string()),
                        ty: u32_ty,
                        binding: None,
                        offset: 0,
                    }],
                    span: new_span,
                },
            };
            module.types.replace(th, new_ty);
        }
        // Fix outer struct spans if an empty struct member grew from 0 to 4 bytes at the end.
        let outer_fixes: Vec<(Handle<naga::Type>, naga::Type)> = module
            .types
            .iter()
            .filter_map(|(h, t)| {
                if let TypeInner::Struct { members, span } = &t.inner {
                    if let Some(last) = members.last() {
                        if empty_structs.contains(&last.ty) && *span < last.offset + 4 {
                            return Some((
                                h,
                                naga::Type {
                                    name: t.name.clone(),
                                    inner: TypeInner::Struct {
                                        members: members.clone(),
                                        span: last.offset + 4,
                                    },
                                },
                            ));
                        }
                    }
                }
                None
            })
            .collect();
        for (h, new_ty) in outer_fixes {
            module.types.replace(h, new_ty);
        }
        let patch_empty_compose = |exprs: &mut naga::Arena<naga::Expression>| {
            let needs: Vec<Handle<naga::Expression>> = exprs
                .iter()
                .filter_map(|(h, e)| match e {
                    naga::Expression::Compose { ty, components }
                        if components.is_empty() && empty_structs.contains(ty) =>
                    {
                        Some(h)
                    }
                    _ => None,
                })
                .collect();
            if !needs.is_empty() {
                let z = exprs.append(naga::Expression::ZeroValue(u32_ty), naga::Span::UNDEFINED);
                for h in needs {
                    if let naga::Expression::Compose { components, .. } = &mut exprs[h] {
                        components.push(z);
                    }
                }
            }
        };
        patch_empty_compose(&mut module.global_expressions);
        for (_, f) in module.functions.iter_mut() {
            patch_empty_compose(&mut f.expressions);
        }
        for ep in module.entry_points.iter_mut() {
            patch_empty_compose(&mut ep.function.expressions);
        }
    }
    let mut validator = Validator::new(ValidationFlags::all(), Capabilities::all());
    let info = match validator.validate(&module) {
        Ok(i) => i,
        Err(e) => {
            return SpvCompileResult {
                ok: false,
                error: Some(format!("SPIR-V validation error: {} ({:?})", e, e.as_inner())),
                wgsl: None,
                entry_points: vec![],
                bindings: vec![],
            };
        }
    };
    let mut wgsl_out = String::new();
    let mut writer = wgsl::Writer::new(&mut wgsl_out, wgsl::WriterFlags::empty());
    if let Err(e) = writer.write(&module, &info) {
        return SpvCompileResult {
            ok: false,
            error: Some(format!("WGSL write error: {:?}", e)),
            wgsl: None,
            entry_points: vec![],
            bindings: vec![],
        };
    }
    // Naga 24's WGSL writer ignores StructMember.offset and Struct.span, emitting no @size/@align
    // attributes. For every struct reachable from var<uniform> or var<storage>, emit `@size(N)` on
    // any member whose SPIR-V slot (next_offset - offset, or max(span, array_stride) - offset for
    // the last member) exceeds its WGSL natural size so std140/std430 nested structs and struct
    // arrays match SPIR-V byte offsets identically.
    {
        let mut buf_structs: std::collections::HashSet<Handle<naga::Type>> = std::collections::HashSet::new();
        let mut struct_arr_stride: HashMap<Handle<naga::Type>, u32> = HashMap::new();
        fn mark_buf_structs(
            types: &naga::UniqueArena<naga::Type>,
            th: Handle<naga::Type>,
            buf_structs: &mut std::collections::HashSet<Handle<naga::Type>>,
            struct_arr_stride: &mut HashMap<Handle<naga::Type>, u32>,
        ) {
            match &types[th].inner {
                TypeInner::Struct { members, .. } => {
                    if buf_structs.insert(th) {
                        for m in members {
                            mark_buf_structs(types, m.ty, buf_structs, struct_arr_stride);
                        }
                    }
                }
                TypeInner::Array { base, stride, .. } => {
                    if matches!(types[*base].inner, TypeInner::Struct { .. }) {
                        let e = struct_arr_stride.entry(*base).or_insert(0);
                        if *stride > *e { *e = *stride; }
                    }
                    mark_buf_structs(types, *base, buf_structs, struct_arr_stride);
                }
                TypeInner::Pointer { base, .. } => {
                    mark_buf_structs(types, *base, buf_structs, struct_arr_stride);
                }
                _ => {}
            }
        }
        for (_, gv) in module.global_variables.iter() {
            if matches!(gv.space, AddressSpace::Uniform | AddressSpace::Storage { .. }) {
                mark_buf_structs(&module.types, gv.ty, &mut buf_structs, &mut struct_arr_stride);
            }
        }
        fn naga_ty_wgsl_size(
            types: &naga::UniqueArena<naga::Type>,
            th: Handle<naga::Type>,
            struct_arr_stride: &HashMap<Handle<naga::Type>, u32>,
        ) -> Option<u32> {
            match types[th].inner {
                TypeInner::Scalar(s) | TypeInner::Atomic(s) => Some(s.width as u32),
                TypeInner::Vector { size, scalar } => Some(size as u32 * scalar.width as u32),
                TypeInner::Matrix { columns, rows, scalar } => {
                    let col_sz = if rows as u32 == 3 { 16 } else { rows as u32 * scalar.width as u32 };
                    Some(columns as u32 * col_sz)
                }
                TypeInner::Array { base, size: naga::ArraySize::Constant(n), stride } => {
                    let esz = naga_ty_wgsl_size(types, base, struct_arr_stride)?;
                    Some(n.get() * std::cmp::max(stride, esz))
                }
                TypeInner::Struct { span, .. } => {
                    Some(std::cmp::max(span, struct_arr_stride.get(&th).copied().unwrap_or(0)))
                }
                _ => None,
            }
        }
        if !buf_structs.is_empty() {
            let emitted_structs: Vec<(Handle<naga::Type>, u32)> = module
                .types
                .iter()
                .filter_map(|(th, ty)| {
                    if let TypeInner::Struct { span, .. } = ty.inner {
                        if !module.special_types.predeclared_types.values().any(|t| *t == th) {
                            return Some((th, span));
                        }
                    }
                    None
                })
                .collect();
            let mut out = String::with_capacity(wgsl_out.len() + 256);
            let mut lines = wgsl_out.lines().peekable();
            let mut s_idx = 0usize;
            while let Some(line) = lines.next() {
                if line.starts_with("struct ") && line.ends_with(" {") && s_idx < emitted_structs.len() {
                    let (th, span) = emitted_structs[s_idx];
                    s_idx += 1;
                    out.push_str(line);
                    out.push('\n');
                    let is_buf = buf_structs.contains(&th);
                    let eff_span = std::cmp::max(span, struct_arr_stride.get(&th).copied().unwrap_or(0));
                    let members_opt = if is_buf {
                        if let TypeInner::Struct { ref members, .. } = module.types[th].inner {
                            Some(members)
                        } else {
                            None
                        }
                    } else {
                        None
                    };
                    let mut mi = 0usize;
                    if let Some(members) = members_opt {
                        if let Some(m0) = members.first() {
                            if m0.offset >= 4 && m0.binding.is_none() {
                                out.push_str(&format!("    @size({}) _vmia_lead_pad: u32,\n", m0.offset));
                            }
                        }
                    }
                    while let Some(mline) = lines.next() {
                        if mline == "}" {
                            out.push_str("}\n");
                            break;
                        }
                        let mut patched = false;
                        if let Some(members) = members_opt {
                            if mi < members.len() && members[mi].binding.is_none() && !mline.contains("@size(") {
                                let next_off = if mi + 1 < members.len() {
                                    members[mi + 1].offset
                                } else {
                                    eff_span
                                };
                                if next_off > members[mi].offset {
                                    let slot_size = next_off - members[mi].offset;
                                    if let Some(nat_sz) = naga_ty_wgsl_size(&module.types, members[mi].ty, &struct_arr_stride) {
                                        if slot_size > nat_sz {
                                            let trimmed = mline.trim_start();
                                            let indent = &mline[..mline.len() - trimmed.len()];
                                            out.push_str(indent);
                                            out.push_str(&format!("@size({}) ", slot_size));
                                            out.push_str(trimmed);
                                            out.push('\n');
                                            patched = true;
                                        }
                                    }
                                }
                            }
                        }
                        if !patched {
                            out.push_str(mline);
                            out.push('\n');
                        }
                        mi += 1;
                    }
                } else {
                    out.push_str(line);
                    out.push('\n');
                }
            }
            wgsl_out = out;
        }
    }
    // Mesa Zink's frexp/ldexp lowering emits `bitcast<T>(select(ZERO_F, bitcast<FT>(INT_EXPR), COND))`
    // (for scalar and vec2/vec3/vec4) where `bitcast<f32>(-126i)` has NaN bits (0xFFFFFF82) and fails
    // Tint's compile-time const check. Rewrite to `select(ZERO_I, INT_EXPR, COND)`.
    for &(bc_prefix, zero_lit) in &[
        ("bitcast<i32>(select(0f, bitcast<f32>(", "0i"),
        ("bitcast<u32>(select(0f, bitcast<f32>(", "0u"),
        ("bitcast<vec2<i32>>(select(vec2(0f), bitcast<vec2<f32>>(", "vec2(0i)"),
        ("bitcast<vec2<u32>>(select(vec2(0f), bitcast<vec2<f32>>(", "vec2(0u)"),
        ("bitcast<vec3<i32>>(select(vec3(0f), bitcast<vec3<f32>>(", "vec3(0i)"),
        ("bitcast<vec3<u32>>(select(vec3(0f), bitcast<vec3<f32>>(", "vec3(0u)"),
        ("bitcast<vec4<i32>>(select(vec4(0f), bitcast<vec4<f32>>(", "vec4(0i)"),
        ("bitcast<vec4<u32>>(select(vec4(0f), bitcast<vec4<f32>>(", "vec4(0u)"),
    ] {
        let mut search_from = 0usize;
        while let Some(rel) = wgsl_out[search_from..].find(bc_prefix) {
            let pos = search_from + rel;
            let after = &wgsl_out[pos + bc_prefix.len()..];
            // Find matching ')' for the inner bitcast<...>(...) handling nested parens like vec2(-126i)
            let mut depth = 1usize;
            let mut close_int = None;
            for (idx, b) in after.bytes().enumerate() {
                if b == b'(' { depth += 1; }
                else if b == b')' {
                    depth -= 1;
                    if depth == 0 { close_int = Some(idx); break; }
                }
            }
            if let Some(ci) = close_int {
                let int_lit = &after[..ci];
                let rest = &after[ci + 1..];
                if let Some(rest_after_comma) = rest.strip_prefix(", ") {
                    // Find matching "))" for select(...) and outer bitcast<...>(...)
                    let mut d2 = 1usize;
                    let mut close_sel = None;
                    for (idx, b) in rest_after_comma.bytes().enumerate() {
                        if b == b'(' { d2 += 1; }
                        else if b == b')' {
                            d2 -= 1;
                            if d2 == 0 { close_sel = Some(idx); break; }
                        }
                    }
                    if let Some(cs) = close_sel {
                        if rest_after_comma[cs..].starts_with("))") {
                            let cond = &rest_after_comma[..cs];
                            let total_len = bc_prefix.len() + ci + 1 + 2 + cs + 2;
                            let repl = format!("select({}, {}, {})", zero_lit, int_lit, cond);
                            wgsl_out.replace_range(pos..pos + total_len, &repl);
                            search_from = pos + repl.len();
                            continue;
                        }
                    }
                }
            }
            search_from = pos + bc_prefix.len();
        }
    }
    // WebGPU WGSL forbids literal `nan` / `-nan` / `inf` / `-inf` (e.g. from SPIR-V OpConstant
    // in frexp/ldexp/IEEE-754 tests). Replace standalone non-finite float literals with runtime
    // bitcast helpers so Tint does not reject them during const evaluation.
    wgsl_out = replace_wgsl_nonfinite_literals(&wgsl_out);
    // WebGPU core only allows `read_write` storage texture access on r32uint/r32sint/r32float.
    // If a non-r32 storage texture is declared `read_write` (GLSL `image2D` without `writeonly`)
    // but is never passed to `textureLoad(...)`, downgrade its access mode to `write`.
    if wgsl_out.contains("read_write>") {
        let mut new_lines = Vec::new();
        for line in wgsl_out.lines() {
            let rw_pat = if line.contains(", read_write>") {
                Some(", read_write>")
            } else if line.contains(",read_write>") {
                Some(",read_write>")
            } else {
                None
            };
            if let Some(pat) = rw_pat {
                if line.contains("texture_storage_")
                    && !line.contains("<r32uint,") && !line.contains("<r32sint,") && !line.contains("<r32float,")
                {
                    let var_name = line.split("var ").nth(1).and_then(|s| s.split(':').next()).map(|s| s.trim());
                    if let Some(vn) = var_name {
                        let has_load = wgsl_out.contains(&format!("textureLoad({}", vn));
                        let has_store = wgsl_out.contains(&format!("textureStore({}", vn));
                        if !has_load {
                            new_lines.push(line.replace(pat, ", write>"));
                            continue;
                        } else if !has_store {
                            new_lines.push(line.replace(pat, ", read>"));
                            continue;
                        }
                    }
                }
            }
            new_lines.push(line.to_string());
        }
        wgsl_out = new_lines.join("\n") + "\n";
    }
    // WebGPU WGSL forbids `var<storage, read_write>` in vertex shaders (only `read` is allowed).
    // Mesa Zink declares SSBOs (e.g. Blender's object-matrix `ssbos32_`) as read_write in SPIR-V
    // even when a vertex shader only loads from them.
    if is_vertex_only {
        wgsl_out = wgsl_out.replace("var<storage, read_write>", "var<storage, read>");
    }
    let entry_points = module
        .entry_points
        .iter()
        .map(|ep| SpvEntryPoint {
            name: ep.name.clone(),
            stage: match ep.stage {
                ShaderStage::Vertex => "vertex",
                ShaderStage::Fragment => "fragment",
                ShaderStage::Compute => "compute",
            }
            .to_string(),
        })
        .collect();
    let mut bindings = Vec::new();
    for (_, gv) in module.global_variables.iter() {
        if let Some(ref rb) = gv.binding {
            let kind = match gv.space {
                AddressSpace::Uniform => "uniform",
                AddressSpace::Storage { .. } => "storage",
                AddressSpace::Handle => match module.types[gv.ty].inner {
                    TypeInner::Sampler { .. } => "sampler",
                    TypeInner::Image { .. } => "texture",
                    _ => "handle",
                },
                _ => "other",
            }
            .to_string();
            bindings.push(SpvBindingInfo {
                group: rb.group,
                binding: rb.binding,
                kind,
                name: gv.name.clone().unwrap_or_default(),
            });
        }
    }
    if !vs_loc_remaps.is_empty() {
        wgsl_out = apply_vs_input_components(&wgsl_out, &vs_loc_remaps);
    }
    if !gather_comps.is_empty() {
        let mut rebuilt = String::with_capacity(wgsl_out.len() + gather_comps.len() * 8);
        let mut rest = wgsl_out.as_str();
        let mut gi = 0usize;
        while let Some(pos) = rest.find("textureSample(") {
            rebuilt.push_str(&rest[..pos]);
            let comp = gather_comps.get(gi).copied().unwrap_or(*gather_comps.last().unwrap_or(&0));
            gi += 1;
            rebuilt.push_str(&format!("textureGather({}i, ", comp));
            rest = &rest[pos + "textureSample(".len()..];
        }
        rebuilt.push_str(rest);
        wgsl_out = rebuilt;
    }
    if let Some(orig_wg) = restored_sg_wg {
        let from = format!("@workgroup_size({}, 1, 1)", orig_wg[0]);
        let to = format!("@workgroup_size({}, {}, {})", orig_wg[0], orig_wg[1], orig_wg[2]);
        wgsl_out = wgsl_out.replacen(&from, &to, 1);
    }
    if let Some(total_wg) = lowered_sg_wg_total {
        let find_builtin_param = |src: &str, bi: &str| -> Option<String> {
            let needle = format!("@builtin({})", bi);
            let pos = src.find(&needle)?;
            let rest = src[pos + needle.len()..].trim_start();
            let name: String = rest.chars().take_while(|c| c.is_ascii_alphanumeric() || *c == '_').collect();
            if name.is_empty() { None } else { Some(name) }
        };
        let sz_p = find_builtin_param(&wgsl_out, "subgroup_size").unwrap_or_else(|| "32u".to_string());
        let num_sg_expr = format!("((({}u + {}) - 1u) / {})", total_wg, sz_p, sz_p);
        wgsl_out = wgsl_out.replace("1447908167u", &num_sg_expr);
        if lowered_sg_need_id {
            let lii_p = find_builtin_param(&wgsl_out, "local_invocation_index").unwrap_or_else(|| "0u".to_string());
            let sg_id_expr = format!("({} / {})", lii_p, sz_p);
            wgsl_out = wgsl_out.replace("1447908168u", &sg_id_expr);
        }
    }
    if has_draw_params {
        let decl = "@group(0) @binding(253) var<uniform> _vmia_draw_params: vec4<u32>;\n";
        if wgsl_out.starts_with("diagnostic(") {
            if let Some(nl) = wgsl_out.find('\n') {
                wgsl_out.insert_str(nl + 1, decl);
            } else {
                wgsl_out.push_str(decl);
            }
        } else {
            wgsl_out.insert_str(0, decl);
        }
        wgsl_out = wgsl_out
            .replace("1447905601u", "_vmia_draw_params.x")
            .replace("1447905601i", "bitcast<i32>(_vmia_draw_params.x)")
            .replace("1447905602u", "_vmia_draw_params.y")
            .replace("1447905602i", "bitcast<i32>(_vmia_draw_params.y)");
        bindings.push(SpvBindingInfo {
            group: 0,
            binding: 253,
            kind: "uniform".to_string(),
            name: "_vmia_draw_params".to_string(),
        });
    }
    if !s16_fields.is_empty() {
        let mut hdr = String::new();
        let mut need_u = false;
        let mut need_i = false;
        let mut need_f = false;
        let mut need_v2u = false;
        let mut need_v2i = false;
        let mut need_v2f = false;
        for (_, fname, sc, dims) in &s16_fields {
            let wrap = match *sc {
                "u32" => { need_u = true; "_vmia_s16_u32" }
                "i32" => { need_i = true; "_vmia_s16_i32" }
                "vec2<u32>" => { need_v2u = true; "_vmia_s16_v2u" }
                "vec2<i32>" => { need_v2i = true; "_vmia_s16_v2i" }
                "vec2<f32>" => { need_v2f = true; "_vmia_s16_v2f" }
                _ => { need_f = true; "_vmia_s16_f32" }
            };
            // Replace `<fname>: array<...array<<sc>` (1..N levels, fixed or runtime) with `<fname>: array<...array<<wrap>`
            let arr_prefix = "array<".repeat(*dims);
            let pat_decl = format!("{}: {}{}", fname, arr_prefix, sc);
            let rep_decl = format!("{}: {}{}", fname, arr_prefix, wrap);
            if wgsl_out.contains(&pat_decl) {
                wgsl_out = wgsl_out.replace(&pat_decl, &rep_decl);
                // Append `.v` after every `.<fname>[...]` (consuming `dims` consecutive `[...]` groups)
                let pat_acc = format!(".{}[", fname);
                let mut out = String::with_capacity(wgsl_out.len() + 64);
                let bytes = wgsl_out.as_bytes();
                let mut pos = 0usize;
                while let Some(rel) = wgsl_out[pos..].find(&pat_acc) {
                    let abs = pos + rel;
                    let mut idx = abs + pat_acc.len();
                    let mut matched_dims = 0usize;
                    let mut ok_dim = true;
                    for d in 0..*dims {
                        if d > 0 {
                            if idx < bytes.len() && bytes[idx] == b'[' {
                                idx += 1;
                            } else {
                                ok_dim = false;
                                break;
                            }
                        }
                        let mut depth = 1i32;
                        while idx < bytes.len() && depth > 0 {
                            if bytes[idx] == b'[' { depth += 1; }
                            else if bytes[idx] == b']' { depth -= 1; }
                            idx += 1;
                        }
                        if depth != 0 {
                            ok_dim = false;
                            break;
                        }
                        matched_dims += 1;
                    }
                    out.push_str(&wgsl_out[pos..idx]);
                    if ok_dim && matched_dims == *dims && !wgsl_out[idx..].starts_with(".v") {
                        // Guard against another struct having an array member with the same `fname`
                        // (e.g. `block.s[0].s[1]` where outer `s` is `array<InnerStruct, N>` and inner `s` is `array<f32, M>`).
                        // A scalar has no dot-members; a vec2 in Naga WGSL output only has `[xy]{1,4}` swizzles
                        // (and a 1-char swizzle is a scalar so cannot be followed by `[`).
                        let is_outer_struct_acc = if wgsl_out[idx..].starts_with('.') {
                            let is_vec2 = sc.starts_with("vec2<");
                            if !is_vec2 {
                                true
                            } else {
                                let after_dot = &wgsl_out[idx + 1..];
                                let ident_len = after_dot
                                    .bytes()
                                    .take_while(|b| b.is_ascii_alphanumeric() || *b == b'_')
                                    .count();
                                let ident = &after_dot[..ident_len];
                                let is_xy_swizzle = (1..=4).contains(&ident_len)
                                    && ident.bytes().all(|b| b == b'x' || b == b'y')
                                    && !(ident_len == 1 && after_dot.as_bytes().get(1) == Some(&b'['));
                                !is_xy_swizzle
                            }
                        } else {
                            false
                        };
                        if !is_outer_struct_acc {
                            out.push_str(".v");
                        }
                    }
                    pos = idx;
                }
                out.push_str(&wgsl_out[pos..]);
                wgsl_out = out;
            }
        }
        if need_u { hdr.push_str("struct _vmia_s16_u32 { @size(16) v: u32, }\n"); }
        if need_i { hdr.push_str("struct _vmia_s16_i32 { @size(16) v: i32, }\n"); }
        if need_f { hdr.push_str("struct _vmia_s16_f32 { @size(16) v: f32, }\n"); }
        if need_v2u { hdr.push_str("struct _vmia_s16_v2u { @size(16) v: vec2<u32>, }\n"); }
        if need_v2i { hdr.push_str("struct _vmia_s16_v2i { @size(16) v: vec2<i32>, }\n"); }
        if need_v2f { hdr.push_str("struct _vmia_s16_v2f { @size(16) v: vec2<f32>, }\n"); }
        if !hdr.is_empty() {
            wgsl_out = format!("{}{}", hdr, wgsl_out);
        }
    }
    if has_qf16 {
        let mut rewritten = wgsl_out.clone();
        for hi in 0..8usize {
            let tag = (b'a' + (hi as u8 % 26)) as char;
            let pat = format!("vmiaQf16{}(", tag);
            if rewritten.contains(&pat) {
                let fn_decl = format!("fn vmiaQf16{}(", tag);
                let placeholder = format!("__VMIA_QF16_DECL_{}(", hi);
                rewritten = rewritten.replace(&fn_decl, &placeholder);
                rewritten = rewritten.replace(&pat, "quantizeToF16(");
                rewritten = rewritten.replace(&placeholder, &fn_decl);
            }
        }
        wgsl_out = rewritten;
    }
    if has_clip_distance {
        wgsl_out = format!("/*_vmia_clip*/\n{}", wgsl_out);
    }
    if has_cull_distance {
        wgsl_out = format!("/*_vmia_cull*/\n{}", wgsl_out);
    }
    if wgsl_out.contains("texture_1d<")
        || wgsl_out.contains("texture_storage_1d<")
        || wgsl_out.contains("texture_depth_1d")
        || wgsl_out.contains("texture_1d_array<")
        || wgsl_out.contains("texture_storage_1d_array<")
    {
        wgsl_out = lower_d1_textures_in_wgsl(&wgsl_out);
    }
    // OpenGL / Vulkan shaders freely call textureSample() inside non-uniform control flow
    // (e.g. after a depth/material early-out branch); enable WGSL 1.0's standard diagnostic
    // directive so Dawn/WebGPU accepts implicit-derivative sampling in non-uniform branches.
    if wgsl_out.contains("textureSample") && !wgsl_out.starts_with("diagnostic(") {
        wgsl_out = format!("diagnostic(off, derivative_uniformity);\n{}", wgsl_out);
    }
    SpvCompileResult {
        ok: true,
        error: None,
        wgsl: Some(wgsl_out),
        entry_points,
        bindings,
    }
}

fn split_wgsl_args(s: &str) -> Vec<&str> {
    let mut args = Vec::new();
    let mut depth = 0i32;
    let mut start = 0usize;
    for (i, ch) in s.char_indices() {
        match ch {
            '(' | '<' | '[' => depth += 1,
            ')' | '>' | ']' => depth -= 1,
            ',' if depth == 0 => {
                args.push(s[start..i].trim());
                start = i + 1;
            }
            _ => {}
        }
    }
    if start <= s.len() {
        let tail = s[start..].trim();
        if !tail.is_empty() {
            args.push(tail);
        }
    }
    args
}

fn rewrite_d1_calls(src: &str, d1_vars: &[(String, bool)], fn_name: &str) -> String {
    let mut out = String::with_capacity(src.len() + 64);
    let bytes = src.as_bytes();
    let pat = format!("{}(", fn_name);
    let mut pos = 0usize;
    while let Some(rel) = src[pos..].find(&pat) {
        let abs = pos + rel;
        // Ensure whole-word match (not preceded by ident char)
        if abs > 0 {
            let prev = bytes[abs - 1];
            if prev.is_ascii_alphanumeric() || prev == b'_' {
                out.push_str(&src[pos..abs + pat.len()]);
                pos = abs + pat.len();
                continue;
            }
        }
        let arg_start = abs + pat.len();
        let mut depth = 1i32;
        let mut i = arg_start;
        while i < bytes.len() && depth > 0 {
            match bytes[i] {
                b'(' => depth += 1,
                b')' => depth -= 1,
                _ => {}
            }
            i += 1;
        }
        if depth != 0 {
            break;
        }
        let arg_end = i - 1;
        let args = split_wgsl_args(&src[arg_start..arg_end]);
        let found = args.first().and_then(|a| d1_vars.iter().find(|(v, _)| v == a));
        out.push_str(&src[pos..abs]);
        if let Some((_, is_arrayed)) = found {
            let arr = *is_arrayed;
            match fn_name {
                "textureDimensions" => {
                    out.push_str(&src[abs..i]);
                    out.push_str(".x");
                }
                "textureLoad" if args.len() >= 2 => {
                    let mut new_args: Vec<String> = args.iter().map(|s| (*s).to_string()).collect();
                    new_args[1] = format!("vec2<i32>(i32({}), 0i)", args[1]);
                    out.push_str(fn_name);
                    out.push('(');
                    out.push_str(&new_args.join(", "));
                    out.push(')');
                }
                "textureStore" if args.len() >= 3 => {
                    let mut new_args: Vec<String> = args.iter().map(|s| (*s).to_string()).collect();
                    new_args[1] = format!("vec2<i32>(i32({}), 0i)", args[1]);
                    out.push_str(fn_name);
                    out.push('(');
                    out.push_str(&new_args.join(", "));
                    out.push(')');
                }
                "textureSampleGrad" if args.len() >= (if arr { 6 } else { 5 }) => {
                    let mut new_args: Vec<String> = args.iter().map(|s| (*s).to_string()).collect();
                    new_args[2] = format!("vec2<f32>({}, 0.5)", args[2]);
                    let (dx_i, dy_i, off_i) = if arr { (4, 5, 6) } else { (3, 4, 5) };
                    new_args[dx_i] = format!("vec2<f32>({}, 0.0)", args[dx_i]);
                    new_args[dy_i] = format!("vec2<f32>({}, 0.0)", args[dy_i]);
                    if new_args.len() > off_i {
                        new_args[off_i] = format!("vec2<i32>({}, 0i)", args[off_i]);
                    }
                    out.push_str(fn_name);
                    out.push('(');
                    out.push_str(&new_args.join(", "));
                    out.push(')');
                }
                "textureSample" if args.len() >= 3 => {
                    let mut new_args: Vec<String> = args.iter().map(|s| (*s).to_string()).collect();
                    new_args[2] = format!("vec2<f32>({}, 0.5)", args[2]);
                    let off_i = if arr { 4 } else { 3 };
                    if new_args.len() > off_i {
                        new_args[off_i] = format!("vec2<i32>({}, 0i)", args[off_i]);
                    }
                    out.push_str(fn_name);
                    out.push('(');
                    out.push_str(&new_args.join(", "));
                    out.push(')');
                }
                _ if args.len() >= 3 => {
                    // textureSampleLevel, textureSampleBias, textureSampleCompare, textureSampleCompareLevel
                    let mut new_args: Vec<String> = args.iter().map(|s| (*s).to_string()).collect();
                    new_args[2] = format!("vec2<f32>({}, 0.5)", args[2]);
                    let off_i = if arr { 5 } else { 4 };
                    if new_args.len() > off_i {
                        new_args[off_i] = format!("vec2<i32>({}, 0i)", args[off_i]);
                    }
                    out.push_str(fn_name);
                    out.push('(');
                    out.push_str(&new_args.join(", "));
                    out.push(')');
                }
                _ => out.push_str(&src[abs..i]),
            }
        } else {
            out.push_str(&src[abs..i]);
        }
        pos = i;
    }
    out.push_str(&src[pos..]);
    out
}

fn lower_d1_textures_in_wgsl(src: &str) -> String {
    let mut d1_vars: Vec<(String, bool)> = Vec::new();
    for line in src.lines() {
        let is_arr = line.contains("texture_1d_array<")
            || line.contains("texture_depth_1d_array")
            || line.contains("texture_storage_1d_array<");
        let is_non_arr = !is_arr
            && (line.contains("texture_1d<")
                || line.contains("texture_storage_1d<")
                || line.contains("texture_depth_1d"));
        if is_arr || is_non_arr {
            if let Some(vi) = line.find("var ") {
                let after = &line[vi + 4..];
                if let Some(ci) = after.find(':') {
                    let name = after[..ci].trim();
                    if !name.is_empty() && !d1_vars.iter().any(|(v, _)| v == name) {
                        d1_vars.push((name.to_string(), is_arr));
                    }
                }
            }
        }
    }
    let mut s = src
        .replace("texture_depth_1d_array", "texture_depth_2d_array")
        .replace("texture_depth_1d", "texture_depth_2d")
        .replace("texture_1d_array<", "texture_2d_array<")
        .replace("texture_storage_1d_array<", "texture_storage_2d_array<")
        .replace("texture_1d<", "texture_2d<")
        .replace("texture_storage_1d<", "texture_storage_2d<");
    if !d1_vars.is_empty() {
        for fn_name in [
            "textureSampleCompareLevel",
            "textureSampleCompare",
            "textureSampleLevel",
            "textureSampleBias",
            "textureSampleGrad",
            "textureSample",
            "textureLoad",
            "textureStore",
            "textureDimensions",
        ] {
            if s.contains(fn_name) {
                s = rewrite_d1_calls(&s, &d1_vars, fn_name);
            }
        }
    }
    s
}

#[no_mangle]
pub extern "C" fn spv2wgsl_compile(spv_ptr: *const u8, spv_len: usize) -> usize {
    let bytes = unsafe { slice::from_raw_parts(spv_ptr, spv_len) };
    let res = compile_spirv(bytes);
    let json = serde_json::to_vec(&res).unwrap_or_else(|_| b"{\"ok\":false,\"error\":\"json\"}".to_vec());
    let len = json.len();
    unsafe {
        LAST_RESULT = json;
    }
    len
}

#[no_mangle]
pub extern "C" fn glsl2wgsl_result_ptr() -> *const u8 {
    unsafe { (*std::ptr::addr_of!(LAST_RESULT)).as_ptr() }
}

fn is_wgsl_ident_byte(b: u8) -> bool {
    b.is_ascii_alphanumeric() || b == b'_'
}

fn replace_wgsl_nonfinite_literals(src: &str) -> String {
    let bytes = src.as_bytes();
    let n = bytes.len();
    let mut out = String::with_capacity(n + 64);
    let mut i = 0usize;
    let mut need_nan = false;
    let mut need_pinf = false;
    let mut need_ninf = false;
    while i < n {
        let prev_ok = i == 0 || !is_wgsl_ident_byte(bytes[i - 1]);
        if prev_ok {
            if i + 4 <= n && &bytes[i..i + 4] == b"-nan" && (i + 4 == n || !is_wgsl_ident_byte(bytes[i + 4])) {
                out.push_str("_vmia_nan_f32()");
                need_nan = true;
                i += 4;
                continue;
            }
            if i + 3 <= n && &bytes[i..i + 3] == b"nan" && (i + 3 == n || !is_wgsl_ident_byte(bytes[i + 3])) {
                out.push_str("_vmia_nan_f32()");
                need_nan = true;
                i += 3;
                continue;
            }
            if i + 4 <= n && &bytes[i..i + 4] == b"-inf" && (i + 4 == n || !is_wgsl_ident_byte(bytes[i + 4])) {
                out.push_str("_vmia_ninf_f32()");
                need_ninf = true;
                i += 4;
                continue;
            }
            if i + 3 <= n && &bytes[i..i + 3] == b"inf" && (i + 3 == n || !is_wgsl_ident_byte(bytes[i + 3])) {
                out.push_str("_vmia_pinf_f32()");
                need_pinf = true;
                i += 3;
                continue;
            }
        }
        out.push(bytes[i] as char);
        i += 1;
    }
    if !need_nan && !need_pinf && !need_ninf {
        return src.to_string();
    }
    let mut header = String::new();
    if need_nan {
        header.push_str("fn _vmia_nan_f32() -> f32 { var u: u32 = 0x7fc00000u; return bitcast<f32>(u); }\n");
    }
    if need_pinf {
        header.push_str("fn _vmia_pinf_f32() -> f32 { var u: u32 = 0x7f800000u; return bitcast<f32>(u); }\n");
    }
    if need_ninf {
        header.push_str("fn _vmia_ninf_f32() -> f32 { var u: u32 = 0xff800000u; return bitcast<f32>(u); }\n");
    }
    header.push_str(&out);
    header
}

#[cfg(test)]
mod tests {
    use super::*;

    fn push_op(words: &mut Vec<u32>, op: u16, operands: &[u32]) {
        words.push((((operands.len() + 1) as u32) << 16) | (op as u32));
        words.extend_from_slice(operands);
    }

    #[test]
    fn test_flatten_ssbo_descriptor_array() {
        // Build a minimal SPIR-V compute shader with:
        //   @group(1) @binding(10) var<storage, read_write> ssbos: array<S, 3>;
        // where S = struct { data: array<u32> }, accessing ssbos[0].data[0], ssbos[1].data[0], ssbos[2].data[0].
        let mut w = vec![0x07230203u32, 0x00010300, 0, 32, 0];
        push_op(&mut w, 17, &[1]); // OpCapability Shader
        push_op(&mut w, 14, &[0, 1]); // OpMemoryModel Logical GLSL450
        // OpEntryPoint GLCompute %main "main"
        push_op(&mut w, 15, &[5, 4, u32::from_le_bytes(*b"main"), 0]);
        push_op(&mut w, 16, &[4, 17, 1, 1, 1]); // OpExecutionMode %main LocalSize 1 1 1
        // Decorations
        push_op(&mut w, 71, &[12, 6, 4]); // OpDecorate %rarray ArrayStride 4
        push_op(&mut w, 71, &[14, 2]); // OpDecorate %S Block
        push_op(&mut w, 72, &[14, 0, 35, 0]); // OpMemberDecorate %S 0 Offset 0
        push_op(&mut w, 71, &[18, 34, 1]); // OpDecorate %ssbos DescriptorSet 1
        push_op(&mut w, 71, &[18, 33, 10]); // OpDecorate %ssbos Binding 10
        // Types
        push_op(&mut w, 19, &[1]); // %void = OpTypeVoid
        push_op(&mut w, 33, &[2, 1]); // %fn_ty = OpTypeFunction %void
        push_op(&mut w, 21, &[10, 32, 0]); // %u32 = OpTypeInt 32 0
        push_op(&mut w, 43, &[10, 11, 0]); // %u0 = OpConstant %u32 0
        push_op(&mut w, 43, &[10, 13, 1]); // %u1 = OpConstant %u32 1
        push_op(&mut w, 43, &[10, 15, 2]); // %u2 = OpConstant %u32 2
        push_op(&mut w, 43, &[10, 16, 3]); // %u3 = OpConstant %u32 3
        push_op(&mut w, 29, &[12, 10]); // %rarray = OpTypeRuntimeArray %u32
        push_op(&mut w, 30, &[14, 12]); // %S = OpTypeStruct %rarray
        push_op(&mut w, 28, &[17, 14, 16]); // %arr3 = OpTypeArray %S %u3
        push_op(&mut w, 32, &[19, 12, 17]); // %ptr_arr3 = OpTypePointer StorageBuffer %arr3
        push_op(&mut w, 32, &[20, 12, 10]); // %ptr_u32 = OpTypePointer StorageBuffer %u32
        push_op(&mut w, 59, &[19, 18, 12]); // %ssbos = OpVariable %ptr_arr3 StorageBuffer
        // Function %main
        push_op(&mut w, 54, &[1, 4, 0, 2]); // OpFunction %void None %fn_ty
        push_op(&mut w, 248, &[5]); // OpLabel
        push_op(&mut w, 65, &[20, 21, 18, 11, 11, 11]); // %p0 = OpAccessChain %ptr_u32 %ssbos 0 0 0
        push_op(&mut w, 65, &[20, 22, 18, 13, 11, 11]); // %p1 = OpAccessChain %ptr_u32 %ssbos 1 0 0
        push_op(&mut w, 65, &[20, 23, 18, 15, 11, 11]); // %p2 = OpAccessChain %ptr_u32 %ssbos 2 0 0
        push_op(&mut w, 61, &[10, 24, 21]); // %v0 = OpLoad %u32 %p0
        push_op(&mut w, 61, &[10, 25, 22]); // %v1 = OpLoad %u32 %p1
        push_op(&mut w, 128, &[10, 26, 24, 25]); // %sum = OpIAdd %u32 %v0 %v1
        push_op(&mut w, 62, &[23, 26]); // OpStore %p2 %sum
        push_op(&mut w, 253, &[]); // OpReturn
        push_op(&mut w, 56, &[]); // OpFunctionEnd

        let bytes: Vec<u8> = w.iter().flat_map(|x| x.to_le_bytes()).collect();
        let res = compile_spirv(&bytes);
        assert!(res.ok, "expected ok, got error: {:?}", res.error);
        let wgsl = res.wgsl.expect("wgsl");
        assert!(wgsl.contains("@group(1) @binding(10)"), "missing @binding(10) in:\n{}", wgsl);
        assert!(wgsl.contains("@group(1) @binding(273)"), "missing @binding(273) in:\n{}", wgsl);
        assert!(wgsl.contains("@group(1) @binding(274)"), "missing @binding(274) in:\n{}", wgsl);
        assert!(!wgsl.contains(", 3>"), "array<S, 3> should have been flattened in:\n{}", wgsl);
    }

    #[test]
    fn test_lower_d1_image_to_d2() {
        // Minimal SPIR-V fragment shader sampling a 1D texture (Dim=0) with OpImageFetch -> lowered to texture_2d<f32>
        let mut w = vec![0x07230203u32, 0x00010300, 0, 24, 0];
        push_op(&mut w, 17, &[1]); // OpCapability Shader
        push_op(&mut w, 14, &[0, 1]); // OpMemoryModel Logical GLSL450
        push_op(&mut w, 15, &[4, 4, u32::from_le_bytes(*b"main"), 0, 9]); // OpEntryPoint Fragment %4 "main" %9
        push_op(&mut w, 16, &[4, 7]); // OpExecutionMode %4 OriginUpperLeft
        push_op(&mut w, 71, &[9, 30, 0]); // OpDecorate %9 Location 0
        push_op(&mut w, 71, &[13, 34, 0]); // OpDecorate %13 DescriptorSet 0
        push_op(&mut w, 71, &[13, 33, 1]); // OpDecorate %13 Binding 1
        push_op(&mut w, 19, &[1]); // %1 = OpTypeVoid
        push_op(&mut w, 33, &[2, 1]); // %2 = OpTypeFunction %1
        push_op(&mut w, 22, &[5, 32]); // %5 = OpTypeFloat 32
        push_op(&mut w, 23, &[6, 5, 4]); // %6 = OpTypeVector %5 4
        push_op(&mut w, 32, &[8, 3, 6]); // %8 = OpTypePointer Output %6
        push_op(&mut w, 59, &[8, 9, 3]); // %9 = OpVariable %8 Output
        push_op(&mut w, 21, &[10, 32, 1]); // %10 = OpTypeInt 32 1 (i32)
        push_op(&mut w, 25, &[11, 5, 0, 0, 0, 0, 1, 0]); // %11 = OpTypeImage %5 Dim=1D(0) depth=0 arrayed=0 ms=0 sampled=1 Unknown
        push_op(&mut w, 32, &[12, 0, 11]); // %12 = OpTypePointer UniformConstant %11
        push_op(&mut w, 59, &[12, 13, 0]); // %13 = OpVariable %12 UniformConstant
        push_op(&mut w, 43, &[10, 14, 7]); // %14 = OpConstant %10 7
        push_op(&mut w, 43, &[10, 17, 0]); // %17 = OpConstant %10 0 (lod)
        push_op(&mut w, 54, &[1, 4, 0, 2]); // OpFunction
        push_op(&mut w, 248, &[3]); // OpLabel
        push_op(&mut w, 61, &[11, 15, 13]); // %15 = OpLoad %11 %13
        push_op(&mut w, 95, &[6, 16, 15, 14, 2, 17]); // %16 = OpImageFetch %6 %15 %14 Lod %17
        push_op(&mut w, 62, &[9, 16]); // OpStore %9 %16
        push_op(&mut w, 253, &[]); // OpReturn
        push_op(&mut w, 56, &[]); // OpFunctionEnd

        let bytes: Vec<u8> = w.iter().flat_map(|x| x.to_le_bytes()).collect();
        let res = compile_spirv(&bytes);
        assert!(res.ok, "expected ok, got error: {:?}", res.error);
        let wgsl = res.wgsl.expect("wgsl");
        assert!(wgsl.contains("texture_2d<f32>"), "expected texture_2d<f32> in:\n{}", wgsl);
        assert!(!wgsl.contains("texture_1d<"), "texture_1d should be lowered to texture_2d in:\n{}", wgsl);
    }

    #[test]
    fn test_signed_atomic_minmax_on_u32_ssbo() {
        // Minimal SPIR-V compute shader executing OpAtomicSMin (236) on a uint[] SSBO
        let mut w = vec![0x07230203u32, 0x00010300, 0, 30, 0];
        push_op(&mut w, 17, &[1]); // OpCapability Shader
        push_op(&mut w, 14, &[0, 1]); // OpMemoryModel Logical GLSL450
        push_op(&mut w, 15, &[5, 4, u32::from_le_bytes(*b"main"), 0]); // OpEntryPoint GLCompute %4 "main"
        push_op(&mut w, 16, &[4, 17, 1, 1, 1]); // OpExecutionMode %4 LocalSize 1 1 1
        push_op(&mut w, 71, &[12, 6, 4]); // OpDecorate %12 ArrayStride 4
        push_op(&mut w, 71, &[13, 2]); // OpDecorate %13 Block
        push_op(&mut w, 72, &[13, 0, 35, 0]); // OpMemberDecorate %13 0 Offset 0
        push_op(&mut w, 71, &[15, 34, 0]); // OpDecorate %15 DescriptorSet 0
        push_op(&mut w, 71, &[15, 33, 0]); // OpDecorate %15 Binding 0
        push_op(&mut w, 19, &[1]); // %1 = OpTypeVoid
        push_op(&mut w, 33, &[2, 1]); // %2 = OpTypeFunction %1
        push_op(&mut w, 21, &[10, 32, 0]); // %10 = OpTypeInt 32 0 (u32)
        push_op(&mut w, 21, &[11, 32, 1]); // %11 = OpTypeInt 32 1 (i32)
        push_op(&mut w, 29, &[12, 10]); // %12 = OpTypeRuntimeArray %10
        push_op(&mut w, 30, &[13, 12]); // %13 = OpTypeStruct %12
        push_op(&mut w, 32, &[14, 12, 13]); // %14 = OpTypePointer StorageBuffer %13
        push_op(&mut w, 59, &[14, 15, 12]); // %15 = OpVariable %14 StorageBuffer
        push_op(&mut w, 32, &[16, 12, 10]); // %16 = OpTypePointer StorageBuffer %10
        push_op(&mut w, 43, &[10, 17, 0]); // %17 = OpConstant %10 0 (u32)
        push_op(&mut w, 43, &[10, 18, 1]); // %18 = OpConstant %10 1 (device scope)
        push_op(&mut w, 43, &[10, 19, 0xFFFFFE0Cu32]); // %19 = OpConstant %10 -500i as u32
        push_op(&mut w, 54, &[1, 4, 0, 2]); // OpFunction
        push_op(&mut w, 248, &[3]); // OpLabel
        push_op(&mut w, 65, &[16, 20, 15, 17, 17]); // %20 = OpAccessChain %16 %15 0 0
        push_op(&mut w, 236, &[10, 21, 20, 18, 17, 19]); // %21 = OpAtomicSMin %10 %20 %18 %17 %19
        push_op(&mut w, 253, &[]); // OpReturn
        push_op(&mut w, 56, &[]); // OpFunctionEnd

        let bytes: Vec<u8> = w.iter().flat_map(|x| x.to_le_bytes()).collect();
        let res = compile_spirv(&bytes);
        assert!(res.ok, "expected ok, got error: {:?}", res.error);
        let wgsl = res.wgsl.expect("wgsl");
        assert!(wgsl.contains("bitcast<i32>"), "expected signed bitcast CAS in:\n{}", wgsl);
        assert!(wgsl.contains("atomicCompareExchangeWeak"), "expected CAS loop in:\n{}", wgsl);
    }

    #[test]
    fn test_lower_cube_storage_to_2d_array() {
        // Minimal SPIR-V compute shader writing to imageCube (Dim=3, Sampled=2, Rgba8=4)
        let mut w = vec![0x07230203u32, 0x00010300, 0, 30, 0];
        push_op(&mut w, 17, &[1]); // OpCapability Shader
        push_op(&mut w, 14, &[0, 1]); // OpMemoryModel Logical GLSL450
        push_op(&mut w, 15, &[5, 4, u32::from_le_bytes(*b"main"), 0]); // OpEntryPoint GLCompute %4 "main"
        push_op(&mut w, 16, &[4, 17, 1, 1, 1]); // OpExecutionMode %4 LocalSize 1 1 1
        push_op(&mut w, 71, &[12, 34, 0]); // OpDecorate %12 DescriptorSet 0
        push_op(&mut w, 71, &[12, 33, 0]); // OpDecorate %12 Binding 0
        push_op(&mut w, 71, &[12, 25]); // OpDecorate %12 NonReadable
        push_op(&mut w, 19, &[1]); // %1 = OpTypeVoid
        push_op(&mut w, 33, &[2, 1]); // %2 = OpTypeFunction %1
        push_op(&mut w, 22, &[5, 32]); // %5 = OpTypeFloat 32
        push_op(&mut w, 23, &[6, 5, 4]); // %6 = OpTypeVector %5 4
        push_op(&mut w, 21, &[7, 32, 1]); // %7 = OpTypeInt 32 1 (i32)
        push_op(&mut w, 23, &[8, 7, 3]); // %8 = OpTypeVector %7 3 (ivec3)
        push_op(&mut w, 25, &[10, 5, 3, 0, 0, 0, 2, 4]); // %10 = OpTypeImage %5 Cube(3) depth=0 arrayed=0 ms=0 sampled=2 Rgba8(4)
        push_op(&mut w, 32, &[11, 0, 10]); // %11 = OpTypePointer UniformConstant %10
        push_op(&mut w, 59, &[11, 12, 0]); // %12 = OpVariable %11 UniformConstant
        push_op(&mut w, 43, &[7, 13, 0]); // %13 = OpConstant %7 0
        push_op(&mut w, 44, &[8, 14, 13, 13, 13]); // %14 = OpConstantComposite %8 0 0 0
        push_op(&mut w, 43, &[5, 15, 0x3f800000]); // %15 = OpConstant %5 1.0
        push_op(&mut w, 44, &[6, 16, 15, 15, 15, 15]); // %16 = OpConstantComposite %6 1 1 1 1
        push_op(&mut w, 54, &[1, 4, 0, 2]); // OpFunction
        push_op(&mut w, 248, &[3]); // OpLabel
        push_op(&mut w, 61, &[10, 17, 12]); // %17 = OpLoad %10 %12
        push_op(&mut w, 99, &[17, 14, 16]); // OpImageWrite %17 %14 %16
        push_op(&mut w, 253, &[]); // OpReturn
        push_op(&mut w, 56, &[]); // OpFunctionEnd

        let bytes: Vec<u8> = w.iter().flat_map(|x| x.to_le_bytes()).collect();
        let res = compile_spirv(&bytes);
        assert!(res.ok, "expected ok, got error: {:?}", res.error);
        let wgsl = res.wgsl.expect("wgsl");
        assert!(wgsl.contains("texture_storage_2d_array"), "expected 2d_array in:\n{}", wgsl);
    }

    #[test]
    fn test_replace_wgsl_nonfinite_literals() {
        let src = "let a = vec2<f32>(nan, -inf); let info = inf; let nan_x = -nan;";
        let dst = replace_wgsl_nonfinite_literals(src);
        assert!(dst.contains("fn _vmia_nan_f32() -> f32"));
        assert!(dst.contains("fn _vmia_pinf_f32() -> f32"));
        assert!(dst.contains("fn _vmia_ninf_f32() -> f32"));
        assert!(dst.contains("vec2<f32>(_vmia_nan_f32(), _vmia_ninf_f32())"));
        assert!(dst.contains("let info = _vmia_pinf_f32();"));
        assert!(dst.contains("let nan_x = _vmia_nan_f32();"));
    }

    #[test]
    fn test_lower_storage_image_array() {
        let mut w = vec![0x07230203u32, 0x00010300, 0, 30, 0];
        push_op(&mut w, 17, &[1]); // OpCapability Shader
        push_op(&mut w, 14, &[0, 1]); // OpMemoryModel Logical GLSL450
        push_op(&mut w, 15, &[5, 4, u32::from_le_bytes(*b"main"), 0]); // OpEntryPoint GLCompute %4 "main"
        push_op(&mut w, 16, &[4, 17, 1, 1, 1]); // LocalSize 1 1 1
        push_op(&mut w, 71, &[12, 34, 0]); // DescriptorSet 0
        push_op(&mut w, 71, &[12, 33, 0]); // Binding 0
        push_op(&mut w, 71, &[12, 25]); // NonReadable
        push_op(&mut w, 19, &[1]); // %1 = void
        push_op(&mut w, 33, &[2, 1]); // %2 = fn() -> void
        push_op(&mut w, 22, &[5, 32]); // %5 = f32
        push_op(&mut w, 23, &[6, 5, 4]); // %6 = vec4<f32>
        push_op(&mut w, 21, &[7, 32, 1]); // %7 = i32
        push_op(&mut w, 23, &[8, 7, 2]); // %8 = ivec2
        push_op(&mut w, 25, &[10, 5, 1, 0, 0, 0, 2, 0]); // %10 = image2D Sampled=2 Unknown(0)
        push_op(&mut w, 43, &[7, 18, 2]); // %18 = const 2
        push_op(&mut w, 28, &[19, 10, 18]); // %19 = array<image2D, 2>
        push_op(&mut w, 32, &[11, 0, 19]); // %11 = ptr UniformConstant array<image2D, 2>
        push_op(&mut w, 59, &[11, 12, 0]); // %12 = var %11
        push_op(&mut w, 32, &[20, 0, 10]); // %20 = ptr UniformConstant image2D
        push_op(&mut w, 43, &[7, 13, 0]); // %13 = const 0
        push_op(&mut w, 43, &[7, 21, 1]); // %21 = const 1
        push_op(&mut w, 44, &[8, 14, 13, 13]); // %14 = ivec2(0,0)
        push_op(&mut w, 43, &[5, 15, 0x3f800000]); // %15 = 1.0
        push_op(&mut w, 44, &[6, 16, 15, 15, 15, 15]); // %16 = vec4(1)
        push_op(&mut w, 54, &[1, 4, 0, 2]); // OpFunction
        push_op(&mut w, 248, &[3]); // OpLabel
        push_op(&mut w, 65, &[20, 22, 12, 21]); // %22 = OpAccessChain %20 %12 %21
        push_op(&mut w, 61, &[10, 17, 22]); // %17 = OpLoad %10 %22
        push_op(&mut w, 99, &[17, 14, 16]); // OpImageWrite %17 %14 %16
        push_op(&mut w, 253, &[]);
        push_op(&mut w, 56, &[]);
        let bytes: Vec<u8> = w.iter().flat_map(|x| x.to_le_bytes()).collect();
        let res = compile_spirv(&bytes);
        assert!(res.ok, "expected ok, got error: {:?}", res.error);
        let wgsl = res.wgsl.expect("wgsl");
        assert!(wgsl.contains("@binding(33)"), "expected flattened binding 33 in:\n{}", wgsl);
    }
}
