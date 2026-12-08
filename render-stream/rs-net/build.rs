// Windows version resource for render_stream_net.dll; other targets build exactly as without
// this script. The resource template (capture/cmake/windows-version.rc.in) and the version source
// (the repository's package.json) are shared with the CMake-built DLLs, so every Scenewire DLL
// of a release carries the same ProductName and ProductVersion. It is compiled with llvm-mingw's
// resource compiler instead of a crate, keeping the dependency tree unchanged.
use std::env;
use std::fs;
use std::path::{Path, PathBuf};
use std::process::Command;

const FILE_NAME: &str = "render_stream_net.dll";
const DESCRIPTION: &str = "Scenewire network module";

fn main() {
    println!("cargo:rerun-if-changed=build.rs");
    if env::var("CARGO_CFG_TARGET_OS").as_deref() != Ok("windows") {
        return;
    }
    let manifest = PathBuf::from(env::var("CARGO_MANIFEST_DIR").expect("CARGO_MANIFEST_DIR"));
    let package_json = manifest.join("../../package.json");
    let template = manifest.join("../capture/cmake/windows-version.rc.in");
    println!("cargo:rerun-if-changed={}", package_json.display());
    println!("cargo:rerun-if-changed={}", template.display());
    println!("cargo:rerun-if-env-changed=LLVM_MINGW_ROOT");
    println!("cargo:rerun-if-env-changed=SCENEWIRE_WINDRES");

    let package = read(&package_json);
    let version = package_version(&package).unwrap_or_else(|| {
        fail(&format!(
            "no top-level \"version\" string in {}",
            package_json.display()
        ))
    });
    let commas = version_commas(&version).unwrap_or_else(|| {
        fail(&format!("package.json version '{version}' is not MAJOR.MINOR.PATCH[-pre][+build] with parts <= 65535"))
    });
    let stem = FILE_NAME.trim_end_matches(".dll");
    let rc = read(&template)
        .replace("@SCENEWIRE_VERSION_COMMAS@", &commas)
        .replace("@SCENEWIRE_VERSION@", &version)
        .replace("@SCENEWIRE_FILE_DESCRIPTION@", DESCRIPTION)
        .replace("@SCENEWIRE_INTERNAL_NAME@", stem)
        .replace("@SCENEWIRE_FILE_NAME@", FILE_NAME);
    if rc.contains("@SCENEWIRE_") {
        fail("windows-version.rc.in has a field this build script does not fill");
    }
    let out = PathBuf::from(env::var("OUT_DIR").expect("OUT_DIR"));
    let rc_path = out.join("render_stream_net-version.rc");
    let object = out.join("render_stream_net-version.o");
    fs::write(&rc_path, rc).unwrap_or_else(|e| fail(&format!("write {}: {e}", rc_path.display())));

    let windres = windres();
    // The template needs no preprocessing (no includes or macros), so none is run and no C
    // preprocessor has to be found.
    let status = Command::new(&windres)
        .args([
            "--no-preprocess",
            "--target",
            "pe-x86-64",
            "-O",
            "coff",
            "-i",
        ])
        .arg(&rc_path)
        .arg("-o")
        .arg(&object)
        .status()
        .unwrap_or_else(|e| fail(&format!("run {}: {e}", windres.display())));
    if !status.success() {
        fail(&format!(
            "{} failed on {}: {status}",
            windres.display(),
            rc_path.display()
        ));
    }
    // Only the shipped cdylib gets the resource; test harnesses and tools do not need one.
    println!("cargo:rustc-link-arg-cdylib={}", object.display());
}

// The resource compiler: SCENEWIRE_WINDRES, else llvm-mingw's from LLVM_MINGW_ROOT (exported by
// scripts/lib/llvm-mingw.sh, which build-rs-net.sh sources), else llvm-windres on PATH.
fn windres() -> PathBuf {
    if let Some(path) = env::var_os("SCENEWIRE_WINDRES") {
        return PathBuf::from(path);
    }
    if let Some(root) = env::var_os("LLVM_MINGW_ROOT") {
        let path = Path::new(&root).join("bin/llvm-windres");
        if path.is_file() {
            return path;
        }
        fail(&format!("LLVM_MINGW_ROOT has no {}", path.display()));
    }
    PathBuf::from("llvm-windres")
}

fn read(path: &Path) -> String {
    fs::read_to_string(path).unwrap_or_else(|e| fail(&format!("read {}: {e}", path.display())))
}

fn fail(message: &str) -> ! {
    panic!("render-stream-net build.rs: {message}");
}

// The value of the top-level "version" key. package.json is plain JSON written by tooling; this
// scanner tracks string and nesting state so a nested "version" key is never taken.
fn package_version(json: &str) -> Option<String> {
    let bytes = json.as_bytes();
    let mut depth = 0usize;
    let mut i = 0usize;
    let mut expect_key = false;
    while i < bytes.len() {
        match bytes[i] {
            b'{' => {
                depth += 1;
                expect_key = true;
                i += 1;
            }
            b'[' => {
                depth += 1;
                expect_key = false;
                i += 1;
            }
            b'}' | b']' => {
                depth = depth.checked_sub(1)?;
                i += 1;
            }
            b',' => {
                expect_key = depth >= 1;
                i += 1;
            }
            b'"' => {
                let (text, next) = json_string(json, i)?;
                i = next;
                if depth == 1 && expect_key && text == "version" {
                    while i < bytes.len() && (bytes[i] as char).is_ascii_whitespace() {
                        i += 1;
                    }
                    if bytes.get(i) != Some(&b':') {
                        return None;
                    }
                    i += 1;
                    while i < bytes.len() && (bytes[i] as char).is_ascii_whitespace() {
                        i += 1;
                    }
                    return if bytes.get(i) == Some(&b'"') {
                        json_string(json, i).map(|(v, _)| v)
                    } else {
                        None
                    };
                }
                expect_key = false;
            }
            _ => i += 1,
        }
    }
    None
}

// A JSON string starting at `start` (the opening quote) and the index after its closing quote.
// Escapes are kept verbatim except \" and \\; a version string never needs them.
fn json_string(json: &str, start: usize) -> Option<(String, usize)> {
    let bytes = json.as_bytes();
    let mut text = String::new();
    let mut i = start + 1;
    while i < bytes.len() {
        match bytes[i] {
            b'"' => return Some((text, i + 1)),
            b'\\' => {
                let escaped = *bytes.get(i + 1)?;
                if escaped != b'"' && escaped != b'\\' {
                    text.push('\\');
                }
                text.push(escaped as char);
                i += 2;
            }
            _ => {
                let ch = json[i..].chars().next()?;
                text.push(ch);
                i += ch.len_utf8();
            }
        }
    }
    None
}

// "1,2,3,0" for "1.2.3", "1.2.3-rc.1" or "1.2.3+build"; the suffix stays in the string fields.
fn version_commas(version: &str) -> Option<String> {
    let core = version.split(['-', '+']).next()?;
    let suffix = &version[core.len()..];
    if !suffix.is_empty() && suffix.len() == 1 {
        return None;
    }
    let parts: Vec<&str> = core.split('.').collect();
    if parts.len() != 3 {
        return None;
    }
    let mut numbers = Vec::with_capacity(4);
    for part in parts {
        if part.is_empty() || !part.bytes().all(|b| b.is_ascii_digit()) {
            return None;
        }
        let n: u32 = part.parse().ok()?;
        if n > 65535 {
            return None;
        }
        numbers.push(n.to_string());
    }
    numbers.push("0".to_string());
    Some(numbers.join(","))
}
