use std::env;
use std::fs;
use std::path::PathBuf;

fn main() {
    let manifest_dir = PathBuf::from(env::var("CARGO_MANIFEST_DIR").unwrap());
    let hrtf_dir = manifest_dir.join("hrtf");
    println!("cargo:rerun-if-changed={}", hrtf_dir.display());

    let mut files: Vec<String> = Vec::new();
    if let Ok(entries) = fs::read_dir(&hrtf_dir) {
        for entry in entries.flatten() {
            let path = entry.path();
            if !path.is_file() {
                continue;
            }
            if let Some(name) = path.file_name().and_then(|s| s.to_str()) {
                if name.to_ascii_lowercase().ends_with(".jochrtf") {
                    println!("cargo:rerun-if-changed={}", path.display());
                    files.push(name.to_string());
                }
            }
        }
    }
    files.sort();

    let mut code = String::new();
    code.push_str("pub const EMBEDDED_HRTFS: &[(&str, &[u8])] = &[\n");
    for name in &files {
        code.push_str(&format!(
            "    ({:?}, include_bytes!(concat!(env!(\"CARGO_MANIFEST_DIR\"), \"/hrtf/\", {:?}))),\n",
            name, name
        ));
    }
    code.push_str("];\n\n");
    code.push_str(
r#"pub fn lookup_embedded_hrtf(query: Option<&str>) -> Option<(&'static str, &'static [u8])> {
    let q = query.map(|s| s.trim()).unwrap_or("");
    if q.is_empty() || q.eq_ignore_ascii_case("default") {
        if let Some(found) = EMBEDDED_HRTFS
            .iter()
            .find(|(name, _)| name.eq_ignore_ascii_case("D2.jochrtf"))
        {
            return Some(*found);
        }
        return EMBEDDED_HRTFS.first().copied();
    }
    let normalized = q
        .rsplit(|c| c == '/' || c == '\\')
        .next()
        .unwrap_or(q);
    let q_stem = normalized
        .strip_suffix(".jochrtf")
        .or_else(|| normalized.strip_suffix(".JOCHRTF"))
        .unwrap_or(normalized);
    EMBEDDED_HRTFS
        .iter()
        .find(|(name, _)| {
            let stem = name.strip_suffix(".jochrtf").unwrap_or(name);
            name.eq_ignore_ascii_case(normalized) || stem.eq_ignore_ascii_case(q_stem)
        })
        .copied()
}

pub fn embedded_hrtf_names() -> String {
    EMBEDDED_HRTFS
        .iter()
        .map(|(name, _)| *name)
        .collect::<Vec<_>>()
        .join(", ")
}
"#
    );

    let out_dir = PathBuf::from(env::var("OUT_DIR").unwrap());
    fs::write(out_dir.join("embedded_hrtf.rs"), code).unwrap();
}