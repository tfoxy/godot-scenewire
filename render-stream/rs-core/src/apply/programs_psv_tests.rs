use super::*;
use crate::apply::particles::declared_switches;
use crate::state::VariantType;
use std::collections::{BTreeMap, BTreeSet};

// Synthetic shader: never replace this with captured product code.
const UBER: &str = r#"
shader_type particles;
const int CURVES = 3;
uniform bool use_tex_param[CURVES];
uniform bool use_color_ramp = true;
uniform bool has_initial_ramp;
uniform bool use_alpha_curve = false;
uniform bool use_emission_curve;
uniform bool use_limiter_curve;
uniform bool has_emission_color;
uniform bool turbulence_enabled;
// uniform bool use_color_ramp = false;
/* uniform bool use_tex_param[99]; */
uniform sampler2D first_curve;
uniform sampler2D second_curve;
uniform sampler2D ramp;
void unused() { vec4 x = texture(second_curve, vec2(0.0)); }
void helper() { if (use_color_ramp) { COLOR *= texture(ramp, vec2(0.0)); } }
void process() {
    if (use_tex_param[0]) { COLOR *= texture(first_curve, vec2(0.0)); }
    if (use_tex_param[1]) { unused(); } else { helper(); }
}
"#;

fn param(name: &str, value: ParamValue) -> Param {
    Param {
        name: name.into(),
        ty: VariantType::Bool,
        value,
    }
}

#[test]
fn folds_scalar_and_array_switches_only() {
    let values = process_switch_values(
        UBER,
        &[
            param("use_tex_param", ParamValue::Flat(vec![1.0, 0.0, -2.0])),
            param("use_color_ramp", ParamValue::Scalar(0.0)),
        ],
    )
    .unwrap();
    let out = fold_process_switches(UBER, &values).unwrap();
    assert!(out.contains("const bool use_tex_param[3] = bool[3](true, false, true);"));
    assert!(out.contains("const bool use_color_ramp = false;"));
    assert!(out.contains("// uniform bool use_color_ramp = false;"));
    assert!(out.contains("/* uniform bool use_tex_param[99]; */"));
    assert!(out.contains("if (use_tex_param[0])"));
    assert!(declared_switches(&out).is_empty());
    assert!(fold_process_switches(&out, &values).is_none());
    assert_eq!(
        fold_process_switches(&out, &values).unwrap_or(out.clone()),
        out
    );
    assert!(fold_process_switches("shader_type particles; void process() {}", &vec![]).is_none());
}

#[test]
fn uses_defaults_and_zero_pads_material_arrays() {
    let values = process_switch_values(
        UBER,
        &[
            param(
                "use_tex_param",
                ParamValue::Nested {
                    components: 1,
                    values: vec![0.0, 3.0],
                },
            ),
            param("use_color_ramp", ParamValue::Nil),
        ],
    )
    .unwrap();
    assert_eq!(values[0].1, [false, true, false]);
    assert_eq!(values[1].1, [true]);
    assert!(values[2..].iter().all(|(_, v)| v == &[false]));
    let code =
        "uniform bool use_tex_param[2] = bool[2](true, false); uniform bool use_color_ramp = true;";
    let defaults = process_switch_values(code, &[]).unwrap();
    assert_eq!(defaults[0].1, [true, false]);
    assert_eq!(defaults[1].1, [true]);
    assert_eq!(
        fold_process_switches(code, &vec![]),
        fold_process_switches(code, &defaults)
    );
    let overridden =
        process_switch_values(code, &[param("use_tex_param", ParamValue::Flat(vec![0.0]))])
            .unwrap();
    assert_eq!(overridden[0].1, [false, false]);
    let out = fold_process_switches(code, &overridden).unwrap();
    assert!(out.contains("bool[2](false, false)"));
}

#[test]
fn leaves_other_switches_and_lookalikes_alone() {
    let code = "uniform bool particle_flags[4]; uniform int emission_shape; uniform bool orbit_uses_curve_xyz; uniform bool attractor_enabled; uniform float use_alpha_curve; // uniform bool use_color_ramp;\nvoid process() { bool use_color_ramp = true; }";
    assert!(fold_process_switches(code, &process_switch_values(code, &[]).unwrap()).is_none());
    let values = process_switch_values(UBER, &[]).unwrap();
    let mut params = vec![param("unrelated", ParamValue::Scalar(12.0))];
    assert_eq!(process_switch_values(UBER, &params).unwrap(), values);
    params.push(param("has_initial_ramp", ParamValue::Scalar(1.0)));
    assert_ne!(process_switch_values(UBER, &params).unwrap(), values);
}

#[test]
fn leaves_qualified_switch_uniforms_unchanged() {
    for qualifier in ["global", "instance"] {
        let declaration = format!("{qualifier} uniform bool use_color_ramp;");
        let code = format!("shader_type particles;\n{declaration}\nvoid process() {{}}");
        let values = process_switch_values(&code, &[]).unwrap();
        assert!(
            values.is_empty(),
            "qualified switches must not enter the vector"
        );
        assert!(fold_process_switches(&code, &values).is_none());

        let mixed =
            format!("{code}\nuniform bool use_alpha_curve = true;\nuniform bool use_tex_param[2];");
        let values = process_switch_values(&mixed, &[]).unwrap();
        assert_eq!(values.len(), 2);
        assert!(values.iter().all(|(name, _)| name != "use_color_ramp"));
        let folded = fold_process_switches(&mixed, &values).unwrap();
        assert!(
            folded.starts_with(&code),
            "qualified declaration must remain byte-identical"
        );
        assert!(folded.contains("const bool use_alpha_curve = true;"));
        assert!(folded.contains("const bool use_tex_param[2] = bool[2](false, false);"));
        assert!(!folded.contains(&format!("{qualifier} const")));
    }
}

#[test]
fn refuses_unresolved_defaults_instead_of_changing_their_meaning() {
    for code in [
        "uniform bool use_color_ramp = !true;",
        "uniform bool use_tex_param[2] = bool[2](true, !false);",
        "uniform bool use_tex_param[UNKNOWN];",
    ] {
        assert!(process_switch_values(code, &[]).is_none());
        assert!(fold_process_switches(code, &vec![]).is_none());
    }
}

// A conservative test-only reachability walk: unknown conditions retain both branches. Only
// proven constant-false branches and functions unreachable from start/process are excluded.
fn close(t: &[&str], at: usize, open: &str, end: &str) -> usize {
    assert_eq!(t[at], open);
    let mut depth = 0;
    for (i, &token) in t.iter().enumerate().skip(at) {
        if token == open {
            depth += 1;
        }
        if token == end {
            depth -= 1;
        }
        if depth == 0 {
            return i;
        }
    }
    panic!("unclosed delimiter");
}

fn condition(t: &[&str], constants: &BTreeMap<String, Vec<i64>>) -> Option<bool> {
    if t.is_empty() {
        return None;
    }
    if t[0] == "(" && close(t, 0, "(", ")") == t.len() - 1 {
        return condition(&t[1..t.len() - 1], constants);
    }
    for operator in ["||", "&&"] {
        let mut depth = 0;
        for (i, &token) in t.iter().enumerate() {
            if token == "(" || token == "[" {
                depth += 1;
            }
            if token == ")" || token == "]" {
                depth -= 1;
            }
            if depth == 0 && token == operator {
                let a = condition(&t[..i], constants);
                let b = condition(&t[i + 1..], constants);
                return match (operator, a, b) {
                    ("&&", Some(false), _) | ("&&", _, Some(false)) => Some(false),
                    ("||", Some(true), _) | ("||", _, Some(true)) => Some(true),
                    (_, Some(a), Some(b)) => Some(if operator == "&&" { a && b } else { a || b }),
                    _ => None,
                };
            }
        }
    }
    if t[0] == "!" {
        return condition(&t[1..], constants).map(|b| !b);
    }
    match t {
        ["true"] => Some(true),
        ["false"] => Some(false),
        [name] => constants.get(*name)?.first().map(|n| *n != 0),
        [name, "[", index, "]"] => {
            let i = index
                .parse::<usize>()
                .ok()
                .or_else(|| usize::try_from(*constants.get(*index)?.first()?).ok())?;
            constants.get(*name)?.get(i).map(|n| *n != 0)
        }
        _ => None,
    }
}

fn reachable_tokens<'a>(t: &[&'a str], constants: &BTreeMap<String, Vec<i64>>) -> Vec<&'a str> {
    let mut out = Vec::new();
    let mut i = 0;
    while i < t.len() {
        if t[i] == "if" && t.get(i + 1) == Some(&"(") {
            let end = close(t, i + 1, "(", ")");
            // Every supported branch has braces; fail closed if the fixture changes shape.
            assert_eq!(
                t.get(end + 1),
                Some(&"{"),
                "sampler analysis requires braced branches"
            );
            let body_end = close(t, end + 1, "{", "}");
            let known = condition(&t[i + 2..end], constants);
            out.extend_from_slice(&t[i + 2..end]);
            if known != Some(false) {
                out.extend(reachable_tokens(&t[end + 2..body_end], constants));
            }
            i = body_end + 1;
            if t.get(i) == Some(&"else") {
                assert_eq!(
                    t.get(i + 1),
                    Some(&"{"),
                    "sampler analysis requires a braced else"
                );
                let else_end = close(t, i + 1, "{", "}");
                if known != Some(true) {
                    out.extend(reachable_tokens(&t[i + 2..else_end], constants));
                }
                i = else_end + 1;
            }
        } else {
            out.push(t[i]);
            i += 1;
        }
    }
    out
}

fn live_samplers(code: &str) -> BTreeSet<String> {
    let toks = tokens(code).expect("shader must be tokenizable for sampler analysis");
    let t: Vec<&str> = toks
        .iter()
        .map(|t| match t {
            Tok::Word(s) | Tok::Num(s) | Tok::Punct(s) => *s,
        })
        .collect();
    let mut constants = BTreeMap::new();
    let mut samplers = BTreeSet::new();
    let mut functions = BTreeMap::new();
    let mut i = 0;
    while i < t.len() {
        if t[i] == "const" && matches!(t.get(i + 1), Some(&"bool" | &"int")) {
            let end = i + t[i..].iter().position(|t| *t == ";").unwrap();
            let eq = i + t[i..end].iter().position(|t| *t == "=").unwrap();
            let values = t[eq + 1..end]
                .iter()
                .filter_map(|v| match *v {
                    "true" => Some(1),
                    "false" => Some(0),
                    _ if t[i + 1] == "int" => v.parse().ok(),
                    _ => None,
                })
                .collect();
            constants.insert(t[i + 2].to_owned(), values);
            i = end + 1;
        } else if t[i] == "uniform" && t.get(i + 1) == Some(&"sampler2D") {
            samplers.insert(t[i + 2].to_owned());
            i += 3;
        } else if t.get(i + 2) == Some(&"(") {
            let end = close(&t, i + 2, "(", ")");
            if t.get(end + 1) == Some(&"{") {
                let body_end = close(&t, end + 1, "{", "}");
                functions.insert(t[i + 1], &t[end + 2..body_end]);
                i = body_end + 1;
            } else {
                i += 1;
            }
        } else {
            i += 1;
        }
    }
    let mut pending = vec!["start", "process"];
    let mut visited = BTreeSet::new();
    let mut live = BTreeSet::from(["height_field_texture".to_owned()]);
    while let Some(name) = pending.pop() {
        if !visited.insert(name) {
            continue;
        }
        if let Some(body) = functions.get(name) {
            let body = reachable_tokens(body, &constants);
            for (i, &token) in body.iter().enumerate() {
                if samplers.contains(token) {
                    live.insert(token.to_owned());
                }
                if body.get(i + 1) == Some(&"(") && functions.contains_key(token) {
                    pending.push(token);
                }
            }
        }
    }
    assert!(
        visited.len() > 2,
        "sampler analysis must reach shader helper functions"
    );
    live
}

#[test]
fn sampler_analysis_prunes_branches_and_uncalled_functions() {
    let out = fold_process_switches(UBER, &process_switch_values(UBER, &[]).unwrap()).unwrap();
    assert_eq!(
        live_samplers(&out),
        BTreeSet::from(["height_field_texture".into(), "ramp".into()])
    );
    let values = process_switch_values(
        UBER,
        &[param(
            "use_tex_param",
            ParamValue::Flat(vec![1.0, 1.0, 0.0]),
        )],
    )
    .unwrap();
    let out = fold_process_switches(UBER, &values).unwrap();
    assert_eq!(
        live_samplers(&out),
        BTreeSet::from([
            "height_field_texture".into(),
            "first_curve".into(),
            "second_curve".into()
        ])
    );
}

/// Opt-in external evidence only: no captured code or excerpts belong in this fixture.
#[test]
#[ignore = "requires GSW_PSV_REAL_SHADER and a recording (GSW_PSV_REAL_RECORDING or adjacent combat-og.rs19)"]
fn psv_real() {
    use crate::{payload, wire};
    use serde_json::Value;
    use std::io::{Read, Seek, SeekFrom};
    let path = std::path::PathBuf::from(
        std::env::var_os("GSW_PSV_REAL_SHADER").expect("GSW_PSV_REAL_SHADER"),
    );
    let payload = std::fs::read(&path).unwrap();
    let code = payload::decode_shader(&payload).unwrap().code;
    let recording = std::env::var_os("GSW_PSV_REAL_RECORDING")
        .map(std::path::PathBuf::from)
        .unwrap_or_else(|| path.ancestors().nth(3).unwrap().join("combat-og.rs19"));
    let mut file = std::fs::File::open(recording).unwrap();
    let mut magic = [0; 8];
    file.read_exact(&mut magic).unwrap();
    assert_eq!(magic, wire::magic(19));
    let names: BTreeSet<String> = process_switch_values(code, &[])
        .unwrap()
        .into_iter()
        .map(|(n, _)| n)
        .collect();
    let mut materials = BTreeMap::new();
    let mut emitters = BTreeMap::new();
    let mut vectors: BTreeMap<ProcessSwitchValues, BTreeSet<i64>> = BTreeMap::new();
    while file.stream_position().unwrap() < file.metadata().unwrap().len() {
        let mut header = [0; 8];
        file.read_exact(&mut header).unwrap();
        let len = wire::le_u32(&header, 0) as usize;
        let meta_len = wire::le_u32(&header, 4) as usize;
        let mut meta = vec![0; meta_len];
        file.read_exact(&mut meta).unwrap();
        let meta: Value = serde_json::from_slice(&meta).unwrap();
        if meta["type"] != "transaction" {
            file.seek(SeekFrom::Current((len - 4 - meta_len) as i64))
                .unwrap();
            continue;
        }
        let mut body = vec![0; len - 4 - meta_len];
        file.read_exact(&mut body).unwrap();
        let mut at = 4;
        let mut numbers = &[][..];
        for block in meta["blocks"].as_array().unwrap() {
            let n = wire::le_u32(&body, at) as usize;
            at += 4;
            if block["name"] == "param_f64" {
                numbers = &body[at..at + n];
            }
            at += n;
        }
        for material in meta["materials"].as_array().into_iter().flatten() {
            let params = material["params"]
                .as_array()
                .unwrap()
                .iter()
                .filter_map(|p| {
                    let name = p["name"].as_str()?;
                    if !names.contains(name) {
                        return None;
                    }
                    let at = p["f"].as_u64()? as usize * 8;
                    let n = p["n"].as_u64()? as usize;
                    Some(param(
                        name,
                        ParamValue::Flat(
                            (0..n).map(|i| wire::le_f64(numbers, at + i * 8)).collect(),
                        ),
                    ))
                })
                .collect::<Vec<_>>();
            materials.insert(
                material["id"].as_i64().unwrap(),
                process_switch_values(code, &params).unwrap(),
            );
        }
        for particle in meta["particles"].as_array().into_iter().flatten() {
            let id = particle["id"].as_i64().unwrap();
            if let Some(material) = particle["process_material"].as_i64() {
                emitters.insert(id, material);
            } else {
                // An emitter without a process material uses no variant of this shader.
                emitters.remove(&id);
            }
        }
        for id in emitters.values() {
            if let Some(values) = materials.get(id) {
                vectors.entry(values.clone()).or_default().insert(*id);
            }
        }
    }
    assert!(
        !vectors.is_empty(),
        "recording must contain process materials"
    );
    assert!(
        vectors.len() <= 17,
        "too many distinct process variants: {}",
        vectors.len()
    );
    for (index, (values, materials)) in vectors.iter().enumerate() {
        let folded = fold_process_switches(code, values).unwrap();
        let live = live_samplers(&folded);
        println!(
            "vector {index}: materials={materials:?} live_samplers={} values={values:?}",
            live.len()
        );
        assert!(
            live.len() <= 13,
            "vector {index}: {} live samplers",
            live.len()
        );
    }
    println!("{} vectors verified", vectors.len());
}

#[test]
fn cached_switch_resolution_never_scans_source() {
    let decls = process_switch_decls(UBER).unwrap();
    let scans = PROCESS_SWITCH_SCANS.with(|n| n.get());
    for params in [
        vec![],
        vec![param("use_tex_param", ParamValue::Flat(vec![0.0, 2.0]))],
        vec![param("use_color_ramp", ParamValue::Nil)],
        vec![param("use_color_ramp", ParamValue::Scalar(f64::NAN))],
    ] {
        let values = process_switch_values_from_decls(&decls, &params);
        for _ in 0..10 {
            assert!(process_switch_values_match(&decls, &params, &values));
        }
        assert!(fold_process_switches_from_decls(UBER, &decls, &values).is_some());
        let mut changed = values.clone();
        changed[0].1[0] = !changed[0].1[0];
        assert!(!process_switch_values_match(&decls, &params, &changed));
    }
    assert_eq!(PROCESS_SWITCH_SCANS.with(|n| n.get()), scans);
}
