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
uniform sampler2D scale_curve;
uniform sampler2D angle_texture;
uniform sampler2D color_ramp;
void unused() { vec4 x = texture(angle_texture, vec2(0.0)); }
void helper() { if (use_color_ramp) { COLOR *= texture(color_ramp, vec2(0.0)); } }
void process() {
    if (use_tex_param[0]) { COLOR *= texture(scale_curve, vec2(0.0)); }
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

fn share(code: &str, allowed: &ProcessSwitchValues) -> Option<String> {
    write_process_switches(code, &process_switch_decls(code)?, allowed)
}

/// What a shared shader computes for a material: its uniforms replaced by the material's values.
fn with_values(shared: &str, values: &ProcessSwitchValues) -> String {
    let mut out = shared.to_owned();
    for decl in process_switch_decls(shared.replace("rs_may_", "may_").as_str()).unwrap() {
        let (_, v) = values.iter().find(|(n, _)| *n == decl.name).unwrap();
        let start = out.find(&format!("uniform bool {}", decl.name)).unwrap();
        let end = start + out[start..].find(';').unwrap();
        let list = v.iter().map(bool::to_string).collect::<Vec<_>>().join(", ");
        let text = if decl.default_array.is_some() {
            format!(
                "const bool {}[{}] = bool[{}]({list})",
                decl.name,
                v.len(),
                v.len()
            )
        } else {
            format!("const bool {} = {list}", decl.name)
        };
        out.replace_range(start..end, &text);
    }
    out
}

#[test]
fn guards_scalar_and_array_reads_and_keeps_the_uniforms() {
    let values = process_switch_values(
        UBER,
        &[
            param("use_tex_param", ParamValue::Flat(vec![1.0, 0.0, -2.0])),
            param("use_color_ramp", ParamValue::Scalar(0.0)),
        ],
    )
    .unwrap();
    let out = share(UBER, &values).unwrap();
    assert!(out.contains(
        "uniform bool use_tex_param[CURVES]; const bool rs_may_use_tex_param[3] = bool[3](true, false, true);"
    ));
    assert!(out
        .contains("uniform bool use_color_ramp = true; const bool rs_may_use_color_ramp = false;"));
    assert!(out.contains("// uniform bool use_color_ramp = false;"));
    assert!(out.contains("/* uniform bool use_tex_param[99]; */"));
    assert!(out.contains("if ((rs_may_use_tex_param[0] && use_tex_param[0]))"));
    assert!(out.contains("if ((rs_may_use_color_ramp && use_color_ramp))"));
    assert_eq!(declared_switches(&out), declared_switches(UBER));
    let again = process_switch_decls(&out).unwrap();
    assert!(
        again.iter().all(|decl| decl.uses.is_none()),
        "a shared text is not shared again"
    );
    assert!(share("shader_type particles; void process() {}", &vec![]).is_none());
    assert!(share(UBER, &vec![]).is_none(), "another shader's switches");
}

#[test]
fn a_shader_that_cannot_be_guarded_gets_its_exact_values() {
    let head = "shader_type particles; uniform bool use_color_ramp; uniform bool use_tex_param[2];";
    let on = [param("use_tex_param", ParamValue::Flat(vec![0.0, 1.0]))];
    for (before, body) in [
        ("", "struct S { bool a, use_color_ramp; };"),
        ("", "struct S { bool[2] use_color_ramp; };"),
        ("", "void f(bool use_color_ramp) {}"),
        ("", "void process() { bool all[2] = use_tex_param; }"),
        ("", "void process() { f(use_tex_param.length()); }"),
        ("", "void process() { if (use_tex_param[1 + 0]) {} }"),
        ("", "const bool rs_may_use_color_ramp = true;"),
        ("const bool rs_may_use_color_ramp = true;", ""),
        ("uniform sampler2D noise_map;", ""),
        ("global uniform vec4 wind;", ""),
        ("", "uniform highp sampler2D noise_map : repeat_enable;"),
        ("", "uniform sampler2DArray scale_curve;"),
        ("", "uniform usampler2D scale_curve;"),
        ("", "uniform highp isampler2D scale_curve;"),
        ("", "uniform sampler2D scale_curve[4];"),
        ("", "uniform sampler2D[4] scale_curve;"),
        (
            "uniform sampler2D turbulence_color_ramp;",
            "void process() { COLOR = texture(turbulence_color_ramp, vec2(0.0)); }",
        ),
    ] {
        let code = format!("{before} {head} {body}");
        let decls = process_switch_decls(&code).unwrap();
        let values = process_switch_values_from_decls(&decls, &on);
        let out = write_process_switches(&code, &decls, &values).unwrap();
        let expected = code
            .replace(
                "uniform bool use_color_ramp;",
                "const bool use_color_ramp = false;",
            )
            .replace(
                "uniform bool use_tex_param[2];",
                "const bool use_tex_param[2] = bool[2](false, true);",
            );
        assert_eq!(out, expected);
        assert!(process_switches_fit(&decls, &on, &values));
        assert!(
            !process_switches_fit(&decls, &[], &values),
            "no subset: {body}"
        );
        assert_eq!(unset_switch_arrays(&decls, &[]).count(), 0);
        let other = process_switch_values_from_decls(&decls, &[]);
        let known = std::iter::once(values.clone());
        assert_eq!(shared_process_switches(&decls, other.clone(), known), other);
    }
    let ok = format!(
        "{head} bool f(S s) {{ if (s.use_color_ramp) {{}} return use_color_ramp == true; }}"
    );
    let out = share(&ok, &process_switch_values(&ok, &[]).unwrap()).unwrap();
    assert!(out.contains("s.use_color_ramp)"));
    assert!(out.contains("return (rs_may_use_color_ramp && use_color_ramp) == true;"));
}

#[test]
fn arrays_a_material_leaves_out_are_sent_with_their_defaults() {
    let decls = process_switch_decls(
        "uniform bool use_tex_param[2] = bool[2](false, true); uniform bool use_color_ramp;",
    )
    .unwrap();
    let nil = [param("use_tex_param", ParamValue::Nil)];
    for params in [&[][..], &nil] {
        let sent: Vec<_> = unset_switch_arrays(&decls, params).collect();
        assert_eq!(sent.len(), 1);
        assert_eq!(&*sent[0].name, "use_tex_param");
        assert_eq!(sent[0].value, ParamValue::Flat(vec![0.0, 1.0]));
    }
    let set = [param("use_tex_param", ParamValue::Flat(vec![1.0]))];
    assert_eq!(unset_switch_arrays(&decls, &set).count(), 0);
}

/// A shader with the generator's samplers, each behind its switch, and the four behind none.
fn every_sampler() -> String {
    let scalars = [
        ("use_color_ramp", "color_ramp"),
        ("has_initial_ramp", "color_initial_ramp"),
        ("use_alpha_curve", "alpha_curve"),
        ("use_emission_curve", "emission_curve"),
        ("use_limiter_curve", "velocity_limit_curve"),
        ("has_emission_color", "emission_texture_color"),
    ];
    let textures = [
        (1, "angular_velocity_texture"),
        (3, "linear_accel_texture"),
        (4, "radial_accel_texture"),
        (5, "tangent_accel_texture"),
        (6, "damping_texture"),
        (7, "angle_texture"),
        (8, "scale_curve"),
        (9, "hue_rot_curve"),
        (10, "animation_speed_curve"),
        (11, "animation_offset_curve"),
        (12, "turbulence_influence_over_life"),
        (15, "radial_velocity_curve"),
        (16, "directional_velocity_curve"),
        (17, "scale_over_velocity_curve"),
    ];
    let mut head = "shader_type particles; uniform bool turbulence_enabled; uniform bool use_tex_param[18]; uniform bool particle_flags[4]; uniform sampler2D emission_texture_points; uniform sampler2D emission_texture_normal; uniform sampler2D orbit_velocity_curve; ".to_owned();
    let mut body = "s(emission_texture_points); s(emission_texture_normal); if (use_tex_param[2] || particle_flags[2]) { s(orbit_velocity_curve); } ".to_owned();
    for (switch, sampler) in scalars {
        head += &format!("uniform bool {switch}; uniform sampler2D {sampler}; ");
        body += &format!("if ({switch}) {{ s({sampler}); }} ");
    }
    for (index, sampler) in textures {
        head += &format!("uniform sampler2D {sampler}; ");
        body += &format!("if (use_tex_param[{index}]) {{ s({sampler}); }} ");
    }
    format!(
        "{head} void s(sampler2D t) {{ }} void both() {{ {body} }} void process() {{ both(); }}"
    )
}

#[test]
fn every_merged_set_links_with_sixteen_samplers() {
    let code = every_sampler();
    let decls = process_switch_decls(&code).unwrap();
    let all = process_switch_values_from_decls(&decls, &[]);
    // Only slots that read a sampler here: another would take a place in the set and hide the limit.
    let unread = |d: usize, i: usize| all[d].0 == "use_tex_param" && matches!(i, 0 | 13 | 14);
    let slots: Vec<(usize, usize)> = (0..all.len())
        .flat_map(|d| (0..all[d].1.len()).map(move |i| (d, i)))
        .filter(|(d, i)| !unread(*d, *i))
        .collect();
    let one = |(d, i): (usize, usize)| {
        let mut set = all.clone();
        set[d].1[i] = true;
        set
    };
    // Every start and direction: what is merged depends on the order the materials are known in.
    let (mut most, n) = (0, slots.len());
    for (start, step) in (0..n).flat_map(|start| [1, 2, 3, n - 1].map(|step| (start, step))) {
        let known = (0..2 * n).map(|k| one(slots[(start + k * step) % n]));
        let allowed = shared_process_switches(&decls, one(slots[start]), known);
        let text = write_process_switches(&code, &decls, &allowed).unwrap();
        most = most.max(live_samplers(&text).len());
    }
    // The engine's height field is one of them.
    assert_eq!(most, 16, "the limit is reached and never passed");
}

#[test]
fn a_shared_shader_fits_every_subset_and_reads_the_same_samplers() {
    let decls = process_switch_decls(UBER).unwrap();
    let tex = |v: [f64; 3]| vec![param("use_tex_param", ParamValue::Flat(v.to_vec()))];
    let allowed = process_switch_values(UBER, &tex([1.0, 1.0, 0.0])).unwrap();
    let shared = write_process_switches(UBER, &decls, &allowed).unwrap();
    for v in [
        [0.0, 0.0, 0.0],
        [1.0, 0.0, 0.0],
        [0.0, 1.0, 0.0],
        [1.0, 1.0, 0.0],
    ] {
        assert!(process_switches_fit(&decls, &tex(v), &allowed));
        let values = process_switch_values(UBER, &tex(v)).unwrap();
        // The unguarded shader with the same values decides what must be read.
        assert_eq!(
            live_samplers(&with_values(&shared, &values)),
            live_samplers(&with_values(UBER, &values)),
            "{v:?}"
        );
    }
    assert!(!process_switches_fit(
        &decls,
        &tex([0.0, 0.0, 1.0]),
        &allowed
    ));
}

#[test]
fn a_new_shared_shader_takes_known_sets_whole_up_to_the_limit() {
    let set = |on: &[usize]| -> ProcessSwitchValues {
        vec![(
            "use_tex_param".into(),
            (0..18).map(|i| on.contains(&i)).collect(),
        )]
    };
    let decls = process_switch_decls("uniform bool use_tex_param[18];").unwrap();
    let known = [
        set(&[3, 4]),
        set(&(5..16).collect::<Vec<_>>()),
        set(&(5..14).collect::<Vec<_>>()),
        set(&[17]),
        set(&[2]),
    ];
    // 0, 3, 4 leave no room for eleven more; nine more fit, and then only the orbit curve, which
    // every program is counted with.
    assert_eq!(
        shared_process_switches(&decls, set(&[0]), known.iter().cloned()),
        set(&[0, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13])
    );
    let wide = set(&(0..15).collect::<Vec<_>>());
    assert_eq!(
        shared_process_switches(&decls, wide.clone(), known.into_iter()),
        wide
    );
}

const NOISY: &str = "shader_type particles;
uniform float turbulence_noise_scale;
float noise(vec4 p) { return p.x; }
@CURL@
void process() { VELOCITY = curl_3d(vec4(1.0), 0.0); }
";

#[test]
fn turbulence_noise_becomes_a_loop() {
    let code = NOISY.replace("@CURL@", CURL_3D);
    let out = loop_turbulence(&code).unwrap();
    assert_eq!(out.matches("vec3 curl_3d(").count(), 1);
    assert!(out.contains("rs_curl_i < rs_curl_count"));
    assert!(!out.contains("vec3 x0"));
    assert!(out.ends_with("}\nvoid process() { VELOCITY = curl_3d(vec4(1.0), 0.0); }\n"));
    assert!(loop_turbulence(&out).is_none(), "nothing left to replace");
    let spaced = code
        .replace('\n', "\n\n")
        .replace("vec3 c =", "/* sum */ vec3  c =");
    assert!(loop_turbulence(&spaced).is_some());
    for (from, to) in [
        ("1.7320508", "1.8"),
        ("(z1.y - z0.y)", "(z1.y + z0.y)"),
        ("uniform float turbulence_noise_scale;", ""),
        (
            "uniform float turbulence_noise_scale;",
            "global uniform vec2 turbulence_noise_scale;",
        ),
    ] {
        assert!(
            loop_turbulence(&code.replacen(from, to, 1)).is_none(),
            "{from}"
        );
    }
}

/// The loop's index arithmetic against the written-out samples, with a noise that is not symmetric.
#[test]
fn turbulence_loop_takes_the_same_samples() {
    let off = 1.7320508 * 2048.333333;
    let noise =
        |p: [f64; 4]| (p[0] * 1.3 + p[1] * 0.7 - p[2] * 2.1 + p[3] * 0.013).sin() + p[0] * p[1];
    let add = |a: [f64; 4], b: [f64; 4], s: f64| std::array::from_fn(|i| a[i] + s * b[i]);
    let w = [0.0, 0.0, 0.0, off];
    let p = [0.3, -1.7, 2.9, 0.41];
    let axis = |k: usize| std::array::from_fn(|i| if i == k { 0.001 } else { 0.0 });
    let three = |p: [f64; 4]| [noise(p), noise(add(p, w, 1.0)), noise(add(p, w, -1.0))];
    let written: Vec<[f64; 3]> = (0..3)
        .flat_map(|k| [three(add(p, axis(k), -1.0)), three(add(p, axis(k), 1.0))])
        .collect();
    let mut n = [[f64::NAN; 3]; 6];
    for i in 0..12 {
        let k = i / 2;
        let a = k / 2;
        let j = (a + 1 + (i & 1)) % 3;
        let mut q = add(p, axis(a), if k & 1 == 0 { -1.0 } else { 1.0 });
        if j > 0 {
            q = add(q, w, if j == 1 { 1.0 } else { -1.0 });
        }
        n[k][j] = noise(q);
    }
    // The curl reads every component but the one of the sample's own axis.
    for (k, (looped, written)) in n.iter().zip(&written).enumerate() {
        for j in 0..3 {
            if j == k / 2 {
                assert!(looped[j].is_nan());
            } else {
                assert_eq!(looped[j], written[j], "sample {k}, component {j}");
            }
        }
    }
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
    let overridden =
        process_switch_values(code, &[param("use_tex_param", ParamValue::Flat(vec![0.0]))])
            .unwrap();
    assert_eq!(overridden[0].1, [false, false]);
    let out = share(code, &overridden).unwrap();
    assert!(out.contains("rs_may_use_tex_param[2] = bool[2](false, false)"));
}

#[test]
fn leaves_other_switches_and_lookalikes_alone() {
    let code = "uniform bool particle_flags[4]; uniform int emission_shape; uniform bool orbit_uses_curve_xyz; uniform bool attractor_enabled; uniform float use_alpha_curve; // uniform bool use_color_ramp;\nvoid process() { bool use_color_ramp = true; }";
    assert!(share(code, &process_switch_values(code, &[]).unwrap()).is_none());
    let values = process_switch_values(UBER, &[]).unwrap();
    let mut params = vec![param("unrelated", ParamValue::Scalar(12.0))];
    assert_eq!(process_switch_values(UBER, &params).unwrap(), values);
    params.push(param("has_initial_ramp", ParamValue::Scalar(1.0)));
    assert_ne!(process_switch_values(UBER, &params).unwrap(), values);
}

#[test]
fn leaves_qualified_switch_uniforms_unchanged() {
    // A shader with global parameters is not shared: its own switches become constants themselves.
    for (qualifier, name) in [("global", ""), ("instance", "rs_may_")] {
        let declaration = format!("{qualifier} uniform bool use_color_ramp;");
        let code = format!("shader_type particles;\n{declaration}\nvoid process() {{}}");
        let values = process_switch_values(&code, &[]).unwrap();
        assert!(
            values.is_empty(),
            "qualified switches must not enter the vector"
        );
        assert!(share(&code, &values).is_none());

        let mixed =
            format!("{code}\nuniform bool use_alpha_curve = true;\nuniform bool use_tex_param[2];");
        let values = process_switch_values(&mixed, &[]).unwrap();
        assert_eq!(values.len(), 2);
        assert!(values.iter().all(|(name, _)| name != "use_color_ramp"));
        let shared = share(&mixed, &values).unwrap();
        assert!(
            shared.starts_with(&code),
            "qualified declaration must remain byte-identical"
        );
        assert!(shared.contains(&format!("const bool {name}use_alpha_curve = true;")));
        assert!(shared.contains(&format!(
            "const bool {name}use_tex_param[2] = bool[2](false, false);"
        )));
        assert_eq!(shared.contains("rs_may_"), !name.is_empty());
        assert!(!shared.contains(&format!("{qualifier} const")));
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
    let out = share(UBER, &process_switch_values(UBER, &[]).unwrap()).unwrap();
    assert_eq!(
        live_samplers(&out),
        BTreeSet::from(["height_field_texture".into(), "color_ramp".into()])
    );
    let values = process_switch_values(
        UBER,
        &[param(
            "use_tex_param",
            ParamValue::Flat(vec![1.0, 1.0, 0.0]),
        )],
    )
    .unwrap();
    let out = share(UBER, &values).unwrap();
    assert_eq!(
        live_samplers(&out),
        BTreeSet::from([
            "height_field_texture".into(),
            "scale_curve".into(),
            "angle_texture".into(),
            // An allowed switch may still be off, so its `else` branch stays too.
            "color_ramp".into()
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
    let decls = process_switch_decls(code).unwrap();
    for (index, (values, materials)) in vectors.iter().enumerate() {
        let allowed = shared_process_switches(&decls, values.clone(), vectors.keys().cloned());
        let live = live_samplers(&write_process_switches(code, &decls, &allowed).unwrap());
        println!(
            "vector {index}: materials={materials:?} live_samplers={} values={values:?}",
            live.len()
        );
        assert!(
            live.len() <= 16,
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
            assert!(process_switches_fit(&decls, &params, &values));
        }
        assert!(write_process_switches(UBER, &decls, &values).is_some());
        for (d, i) in (0..values.len()).flat_map(|d| (0..values[d].1.len()).map(move |i| (d, i))) {
            let mut changed = values.clone();
            changed[d].1[i] = !changed[d].1[i];
            assert_eq!(
                process_switches_fit(&decls, &params, &changed),
                changed[d].1[i]
            );
        }
    }
    assert_eq!(PROCESS_SWITCH_SCANS.with(|n| n.get()), scans);
}
