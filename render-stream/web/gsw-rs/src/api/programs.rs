//! Shader program delivery and linking.

use crate::*;

#[wasm_bindgen]
impl GswRs {
    // ------------------------------------------------------------------ G7s: shader programs

    /// Confirms the local policy to clients that may load an older wasm build.
    pub fn parameters_only(&self) -> bool {
        self.opts.parameters_only
    }

    /// Whether the session holds canvas textures' maps (`canvas2d`): the translator then reads
    /// SPECULAR_SHININESS from them.
    pub fn canvas_maps(&self) -> bool {
        self.validator
            .as_ref()
            .is_some_and(|v| v.session().canvas2d.is_some())
    }

    /// After `accept` (and every `provide`): the custom shaders the transaction's named materials
    /// name that have no program yet (`Applier::pending_shaders_held`: not one whose code a live
    /// client deferred and the store does not hold yet). Each must be answered with
    /// `define_program`, `refuse_program`, or `hold_program` before `apply`. Held entries follow
    /// the applier's pending list until defined, refused, no longer referenced, or reset.
    /// Returns their count.
    pub fn pending_shaders(&mut self) -> u32 {
        self.pending = match (self.validator.as_ref(), self.applier.as_mut()) {
            (Some(v), Some(a)) => program_hold::pending_shaders(
                &mut self.held, a, v.state(), &self.payloads,
            ),
            _ => Vec::new(),
        };
        self.pending_lit_start = self.pending.len();
        if let (Some(v), Some(a)) = (&self.validator, &mut self.applier) {
            if a.wants_lit_shaders() {
                for entry in a.pending_lit_shaders(v.state()) {
                    if self
                        .lit_links
                        .iter()
                        .any(|(_, link)| matches!(link, LitLink::Custom(_, h, _) if *h == entry.1))
                    {
                        a.take_lit_request(entry.1);
                    } else {
                        self.pending.push(entry);
                    }
                }
            }
        }
        self.pending.len() as u32
    }

    /// Outstanding driver links. Offline replay can wait for a settled picture
    /// without changing the live client's asynchronous linking policy.
    pub fn linking_programs(&self) -> usize {
        self.linking.len() + self.lit_links.len()
    }

    /// The first lit draw may arrive via a local move, with no pending transaction.
    pub fn pending_lighting(&self) -> bool {
        self.applier
            .as_ref()
            .is_some_and(Applier::wants_lit_shaders)
    }

    pub fn pending_lit(&self, i: u32) -> bool {
        (self.pending_lit_start..self.pending.len()).contains(&(i as usize))
    }

    /// A shader this call's budget did not reach: its materials are omitted, as for a link in
    /// flight, until a later call defines it. Pending indices stay stable for this snapshot.
    pub fn hold_program(&mut self, i: u32) -> i32 {
        let Some(entry) = self.pending.get(i as usize).copied() else {
            self.error = format!("hold_program: no pending shader {i}");
            return -1;
        };
        let Some(a) = self.applier.as_mut() else {
            self.error = "hold_program before start".into();
            return -1;
        };
        // A budgeted lit variant remains requested. Never hold its unlit fallback.
        if i as usize >= self.pending_lit_start {
            return 0;
        }
        self.held.hold(entry);
        a.mark_linking(entry.1);
        0
    }

    pub fn pending_hash(&self, i: u32) -> String {
        self.pending
            .get(i as usize)
            .map(|p| p.1.to_hex())
            .unwrap_or_default()
    }

    pub fn pending_shader_id(&self, i: u32) -> i64 {
        self.pending
            .get(i as usize)
            .map(|p| i64::from(p.0))
            .unwrap_or(-1)
    }

    /// Whether pending shader `i`'s code is `withheld` (it comes from the operator's library).
    pub fn pending_withheld(&self, i: u32) -> bool {
        self.pending
            .get(i as usize)
            .is_some_and(|p| p.2 == ShaderSource::Withheld)
    }

    /// Pending shader `i`'s code, once it is held (a payload's, or a library's after
    /// `provide_library`): crosses the boundary once per shader code hash (Q14c).
    pub fn pending_code(&self, i: u32) -> Option<String> {
        let (_, hash, _) = self.pending.get(i as usize)?;
        let code = self.payloads.shaders.get(hash)?;
        Some(if self.opts.vertex_flat_varyings {
            render_stream_core::apply::programs::flat_varyings(code)
        } else {
            code.clone()
        })
    }

    /// A `withheld` shader's GRP1 from the operator's library, written by the caller at
    /// `alloc_payload`: verified against pending shader `i`'s hash (its name in the library) and
    /// decoded, as `RsResourceCache.library_code()` does. A library read is never a fetch.
    pub fn provide_library(&mut self, i: u32, len: usize) -> i32 {
        let result = (|| {
            let Some((_, hash, _)) = self.pending.get(i as usize).copied() else {
                self.error = format!("provide_library: no pending shader {i}");
                return -1;
            };
            match self
                .payloads
                .provide(&self.payload_buf[..len], &hash, wire::LATEST, true)
            {
                Ok(()) => 0,
                Err(e) => {
                    self.error = fail(e);
                    -1
                }
            }
        })();
        self.shrink_payload_buf();
        result
    }

    /// Pending shader `i` transpiled: compile `glsl` (the effects transpiler's item-space module)
    /// in the executor and register it with its metadata (the transpiler's result without
    /// `glsl` and `vertexGlsl`, JSON). `vertex_glsl` is the transpiler's `vertexGlsl` (P3-VX), or
    /// empty for a program on the plain vertex stage. Returns 0 when registered, 1 when GL refused
    /// it (registered as the typed refusal `gsw-shader-transpile` with the compile log), -1 on a
    /// usage error.
    pub fn define_program(&mut self, i: u32, glsl: &str, meta: &str, vertex_glsl: &str) -> i32 {
        let lit = self.pending_lit(i);
        let Some((sid, hash, _)) = self.pending.get(i as usize).copied() else {
            self.error = format!("define_program: no pending shader {i}");
            return -1;
        };
        let (Some(a), Some(x)) = (self.applier.as_mut(), self.executor.as_mut()) else {
            self.error = "define_program before start".into();
            return -1;
        };
        let id = self.next_program;
        let info = match ProgramInfo::from_meta_json(id, meta) {
            // The facts the transpiler's metadata does not carry come from the code it transpiled
            // (the store's, or the library's once provided): whether its final alpha is a
            // uniform's multiple, so its draws are no-ops while that uniform is 0.
            Ok(info) => match self.payloads.shaders.get(&hash) {
                Some(code) => info.with_code(code),
                None => info,
            },
            Err(e) => {
                self.error = e;
                return -1;
            }
        };
        self.held.remove(hash);
        let vertex = (!vertex_glsl.is_empty()).then_some(vertex_glsl);
        let primary = if self.async_programs || lit {
            x.begin_program(id, glsl, vertex)
        } else {
            x.define_program_with_vertex(id, glsl, vertex)
        };
        let shadow = self.oracle.as_mut().map(|o| {
            if self.async_programs || lit {
                o.executor.begin_program(id, glsl, vertex)
            } else {
                o.executor.define_program_with_vertex(id, glsl, vertex)
            }
        });
        // What the code proves of its vertex stage, which the executors hold only as GLSL: the
        // damage planner bounds a keeps-positions program's draws by their geometry.
        let keeps = info.vertex && !info.vertex_moves;
        if primary.is_ok() {
            x.set_vertex_keeps_positions(id, keeps);
        }
        if let (Some(o), Some(Ok(()))) = (self.oracle.as_mut(), shadow.as_ref()) {
            o.executor.set_vertex_keeps_positions(id, keeps);
        }
        // A shared refusal follows the primary's typed refusal path, as in poll_programs.
        if primary.is_ok() {
            if let Some(Err(log)) = shadow {
                self.error = format!("oracle program {id}: {log}");
                return -1;
            }
        }
        if self.async_programs || lit {
            // J1: the link runs in the driver's background; `poll_programs` registers it.
            return match primary {
                Ok(()) => {
                    self.next_program += 1;
                    if lit {
                        a.take_lit_request(hash);
                        self.lit_links.push((id, LitLink::Custom(sid, hash, info)));
                    } else {
                        a.mark_linking(hash);
                        self.linking.push((id, hash, info));
                    }
                    0
                }
                Err(log) if lit => {
                    self.refuse_lit(
                        Some((sid, hash)),
                        false,
                        "gsw-shader-transpile",
                        format!("compile: {log}").into(),
                    );
                    1
                }
                Err(log) => {
                    a.set_program(
                        hash,
                        ProgramEntry::Refused {
                            reason: "gsw-shader-transpile",
                            detail: format!("compile: {log}").into(),
                        },
                    );
                    1
                }
            };
        }
        match primary {
            Ok(()) => {
                self.next_program += 1;
                a.set_program(hash, ProgramEntry::Ready(info));
                0
            }
            Err(log) => {
                a.set_program(
                    hash,
                    ProgramEntry::Refused {
                        reason: "gsw-shader-transpile",
                        detail: format!("compile: {log}").into(),
                    },
                );
                1
            }
        }
    }

    /// J1: settle the links `define_program` began (`CanvasItemsExecutor::poll_programs`): call
    /// once per frame, before that frame's applier run. Each settled program is registered with
    /// the applier (its metadata, or the typed refusal `gsw-shader-transpile` with GL's log), and
    /// the next apply, or with none waiting a `revisit`, draws its materials. Returns
    /// `ready | (failed << 16)`: 0 when nothing settled.
    pub fn poll_programs(&mut self) -> i32 {
        let builtin_settled = match self.begin_builtins() {
            Ok(changed) => changed,
            Err(log) => {
                self.error = log;
                return -1;
            }
        };
        if self.linking.is_empty()
            && self.lit_links.is_empty()
            && !self
                .executor
                .as_ref()
                .is_some_and(|x| x.particle_links_pending())
            && !self
                .oracle
                .as_ref()
                .is_some_and(|o| o.executor.particle_links_pending())
        {
            return i32::from(builtin_settled);
        }
        let Some(x) = self.executor.as_mut() else {
            return 0;
        };
        // The executor reports every begun id exactly once (settled, failed, or recompiled by a
        // context restore, a link polled on a lost context included), so `linking` empties.
        let mut done = x.poll_programs();
        if let Some(o) = self.oracle.as_mut() {
            o.primary_links.extend(done);
            o.shadow_links.extend(o.executor.poll_programs());
            done = Vec::new();
            for (id, primary) in std::mem::take(&mut o.primary_links) {
                if let Some(shadow) = o.shadow_links.remove(&id) {
                    if primary.is_ok() && shadow.is_err() {
                        self.error = format!("oracle program {id}: {shadow:?}");
                        return -1;
                    }
                    done.push((id, primary));
                } else {
                    o.primary_links.push((id, primary));
                }
            }
        }
        let (mut ready, mut failed) = (i32::from(builtin_settled), 0i32);
        for (id, result) in done {
            if let Some(k) = self.lit_links.iter().position(|l| l.0 == id) {
                let (_, link) = self.lit_links.swap_remove(k);
                // Only custom programs were counted as defined by the translator.
                if matches!(link, LitLink::Custom(..)) && result.is_err() {
                    failed += 1;
                } else {
                    ready += 1;
                }
                self.settle_lit(id, link, result);
                continue;
            }
            let Some(k) = self.linking.iter().position(|l| l.0 == id) else {
                continue;
            };
            let (_, hash, info) = self.linking.swap_remove(k);
            let entry = match result {
                Ok(()) => {
                    ready += 1;
                    ProgramEntry::Ready(info)
                }
                Err(log) => {
                    failed += 1;
                    ProgramEntry::Refused {
                        reason: "gsw-shader-transpile",
                        detail: format!("compile: {log}").into(),
                    }
                }
            };
            if let Some(a) = self.applier.as_mut() {
                a.set_program(hash, entry);
            }
        }
        ready.min(0xffff) | (failed.min(0x7fff) << 16)
    }

    /// Pending shader `i` is not drawn with its code: `reason` `gsw-shader-transpile` (the
    /// transpiler refused it; `detail` is its message) or `shader-withheld` (no library code).
    pub fn refuse_program(&mut self, i: u32, reason: &str, detail: &str) -> i32 {
        let Some((sid, hash, _)) = self.pending.get(i as usize).copied() else {
            self.error = format!("refuse_program: no pending shader {i}");
            return -1;
        };
        let reason: &'static str = match reason {
            "gsw-shader-transpile" => "gsw-shader-transpile",
            "shader-withheld" => "shader-withheld",
            other => {
                self.error = format!("refuse_program: unknown reason {other:?}");
                return -1;
            }
        };
        if self.pending_lit(i) {
            self.refuse_lit(Some((sid, hash)), false, reason, detail.into());
            return 0;
        }
        let Some(a) = self.applier.as_mut() else {
            self.error = "refuse_program before start".into();
            return -1;
        };
        a.set_program(
            hash,
            ProgramEntry::Refused {
                reason,
                detail: detail.into(),
            },
        );
        self.held.remove(hash);
        0
    }
}

impl GswRs {
    fn begin_builtins(&mut self) -> Result<bool, String> {
        let mut settled = false;
        for only in [false, true] {
            if !self.applier.as_ref().is_some_and(|a| a.wants_builtin(only))
                || self
                    .lit_links
                    .iter()
                    .any(|(_, link)| matches!(link, LitLink::Builtin(mode) if *mode == only))
            {
                continue;
            }
            let Some(x) = self.executor.as_mut() else {
                break;
            };
            let id = self.next_program;
            let begin = |executor: &mut CanvasItemsExecutor| {
                if only {
                    executor.begin_builtin_light_only_program(id)
                } else {
                    executor.begin_builtin_lit_program(id)
                }
            };
            match begin(x) {
                Ok(()) => {
                    if let Some(o) = self.oracle.as_mut() {
                        begin(&mut o.executor)
                            .map_err(|log| format!("oracle program {id}: {log}"))?;
                    }
                    self.next_program += 1;
                    self.lit_links.push((id, LitLink::Builtin(only)));
                }
                Err(log) => {
                    self.settle_lit(id, LitLink::Builtin(only), Err(log));
                    settled = true;
                }
            }
        }
        Ok(settled)
    }

    fn settle_lit(&mut self, id: u32, link: LitLink, result: Result<(), String>) {
        let Some(a) = self.applier.as_mut() else {
            return;
        };
        match (link, result) {
            (LitLink::Builtin(only), Ok(())) => a.set_builtin_lit_program(only, id),
            (LitLink::Custom(_, hash, info), Ok(())) => {
                a.set_lit_program(hash, ProgramEntry::Ready(info))
            }
            (link, Err(log)) => {
                let (custom, only) = match link {
                    LitLink::Builtin(only) => (None, only),
                    LitLink::Custom(sid, hash, _) => (Some((sid, hash)), false),
                };
                self.refuse_lit(
                    custom,
                    only,
                    "gsw-shader-transpile",
                    format!("compile: {log}").into(),
                );
            }
        }
    }

    fn refuse_lit(
        &mut self,
        custom: Option<(Id, Hash)>,
        only: bool,
        reason: &'static str,
        detail: Box<str>,
    ) {
        let (Some(v), Some(a)) = (&self.validator, &mut self.applier) else {
            return;
        };
        let name = if let Some((sid, hash)) = custom {
            a.set_lit_program(
                hash,
                ProgramEntry::Refused {
                    reason,
                    detail: detail.clone(),
                },
            );
            if v.state().shaders.get(&sid).and_then(|s| s.hash) != Some(hash) {
                return;
            }
            "shader_set_code_lit"
        } else {
            a.set_builtin_lit_program(only, 0);
            if only {
                "canvas-light-only"
            } else {
                "canvas-light"
            }
        };
        self.unsupported_out.push(UnsupportedOut {
            seq: v.state().seq,
            item: None,
            name: name.into(),
            reason,
            shader: custom.map(|c| c.0),
            detail: Some(detail),
        });
    }
}

#[cfg(test)]
#[test]
#[wasm_bindgen]
pub fn lit_refusals_name_the_variant_and_keep_the_ordinary_program() {
    let mut g = GswRs::new_without_canvas(r#"{"live_protocol":24}"#).unwrap();
    g.data = include_bytes!("../../../../protocol/golden-24/params.rs24").to_vec();
    let count = g.load(g.data.len());
    g.validator = Some(g.session_validator().unwrap());
    let vp = Viewport {
        width: 640,
        height: 360,
        clear: [0.; 4],
        global_xform: geom::IDENTITY,
        cull_mask: u32::MAX,
        format: Format::Rgba8,
    };
    g.viewport = Some(vp);
    g.applier = Some(Applier::new(vp));
    for i in 1..count as usize {
        let result = g.accept(i);
        assert!(result >= 0, "{}", g.error());
        if result == ACCEPT_TRANSACTION || result == ACCEPT_NEEDS_PAYLOADS {
            break;
        }
    }
    let shader = g
        .validator
        .as_ref()
        .unwrap()
        .state()
        .shaders
        .values()
        .find(|s| s.hash.is_some() && s.source.is_some())
        .unwrap();
    let (sid, hash, source) = (shader.id, shader.hash.unwrap(), shader.source.unwrap());
    let info = ProgramInfo::from_meta_json(
        1,
        r#"{"blend":"mix","lightMode":"normal","uniforms":[],"samplers":[]}"#,
    )
    .unwrap();
    let ordinary = ProgramEntry::Ready(info.clone());
    g.applier
        .as_mut()
        .unwrap()
        .set_program(hash, ordinary.clone());
    g.pending = vec![(sid, hash, source)];
    g.pending_lit_start = 0;
    assert!(g.pending_lit(0));
    assert_eq!(g.hold_program(0), 0);
    assert!(!g.applier.as_ref().unwrap().is_linking(&hash));
    assert_eq!(g.refuse_program(0, "gsw-shader-transpile", "unit limit"), 0);
    assert_eq!(
        g.applier.as_ref().unwrap().program_entry(&hash),
        Some(&ordinary)
    );
    assert_eq!(g.unsupported_out.len(), 1);
    assert_eq!(g.unsupported_out[0].shader, Some(sid));
    assert_eq!(g.unsupported_out[0].detail.as_deref(), Some("unit limit"));
    assert_eq!(g.pending_shaders(), 0);
    g.settle_lit(3, LitLink::Builtin(true), Err("driver".into()));
    assert_eq!(&*g.unsupported_out[1].name, "canvas-light-only");
    // A completion after the shader was removed is benign.
    g.settle_lit(
        4,
        LitLink::Custom(sid, Hash([4; 32]), info),
        Err("unused".into()),
    );
    assert_eq!(g.unsupported_out.len(), 2);
}
