//! Offline text-lift census. Each selected transaction is one JSONL record; the last record is
//! a summary. Areas use scissor-clipped cover bounds, union shares use exact rectangle unions.
//! Cover walking defaults on. Draw shares count only non-zero-area text; degenerate text is
//! reported separately by kind. Summary shares are ratios of summed areas/counts; fill screens
//! are the sampled-frame mean. Conservative vertex bounds preserve exact lift eligibility;
//! --vertex-bounds quad reports a ceiling assuming vertex programs keep serialized geometry.

use super::{fill_cmd, Args};
use gsw_canvas_draw_list::{
    cover::{self, CoverFacts, ProgramFacts, PxRect},
    fill::{self, FillOptions},
    lift::{self, Blocker},
    DrawList, DRAW_MSDF, DRAW_TEXT_GLYPH,
};
use render_stream_core::{
    apply::{lower::census_item_rows, programs::ProgramEntry, Applier},
    item_meta::ItemMetaTable,
    state::{Hash, Id, ResolvedState},
};
use serde_json::{json, Value as J};
use std::collections::{BTreeMap, HashMap, HashSet};
use std::process::ExitCode;

pub(crate) fn cmd(args: &Args) -> ExitCode {
    match Census::new(args) {
        Ok(c) => fill_cmd::replay(args, Some(c), &mut std::io::stdout().lock()),
        Err(e) => {
            eprintln!("rs-core-check census: {e}");
            ExitCode::from(2)
        }
    }
}

pub(crate) struct Census {
    from: i64,
    to: i64,
    every: u64,
    frames: u64,
    vertex_bounds: VertexBounds,
    totals: Totals,
    pub(crate) vertex_stage_programs: u32,
    pub(crate) skipped_hashes: HashSet<Hash>,
}

impl Census {
    fn new(args: &Args) -> Result<Self, String> {
        fn number(args: &Args, key: &str, default: i64) -> Result<i64, String> {
            args.get(key).map_or(Ok(default), |s| {
                s.parse().map_err(|_| format!("--{key} must be an integer"))
            })
        }
        let from = number(args, "from", 0)?;
        let to = number(args, "to", i64::MAX)?;
        let every = number(args, "every", 1)?;
        if from < 0 || to < from || every <= 0 {
            return Err("require 0 <= --from <= --to and --every > 0".into());
        }
        Ok(Self {
            from,
            to,
            every: every as u64,
            frames: 0,
            vertex_bounds: match args.get("vertex-bounds").unwrap_or("conservative") {
                "conservative" => VertexBounds::Conservative,
                "quad" => VertexBounds::Quad,
                _ => return Err("--vertex-bounds must be conservative or quad".into()),
            },
            totals: Totals::default(),
            skipped_hashes: HashSet::new(),
            vertex_stage_programs: 0,
        })
    }

    pub(crate) fn past_end(&self, seq: i64) -> bool {
        seq > self.to
    }

    /// Sequence-based cadence anchored at --from; replay still applies every preceding frame.
    pub(crate) fn wants(&self, seq: i64) -> bool {
        seq >= self.from && seq <= self.to && ((seq - self.from) as u64).is_multiple_of(self.every)
    }

    pub(crate) fn observe(
        &mut self,
        a: &Applier,
        state: &ResolvedState,
        meta: &ItemMetaTable,
    ) -> J {
        let rows = census_item_rows(a);
        let facts = BoundsFacts {
            inner: Facts(a),
            mode: self.vertex_bounds,
        };
        let mut frame = measure(&a.list, &facts);
        for blocked in &lift::lift_with_facts(&a.list, &facts).blocked {
            let area = cover::draw_bounds(&a.list, blocked.draw as usize, &facts).area() as u64;
            if area == 0 {
                continue;
            }
            let (program, texture, item) = match blocked.blocker {
                Blocker::Draw(d) => {
                    let draw = &a.list.draws[d as usize];
                    (
                        draw.program
                            .checked_sub(1)
                            .and_then(|s| a.binding_key(s))
                            .map(|k| k.hash.to_hex()),
                        state
                            .textures
                            .get(&(draw.texture as Id))
                            .and_then(|t| t.hash)
                            .map(|h| h.to_hex()),
                        draw_item(&a.list, d as usize, &rows),
                    )
                }
                Blocker::ScreenOp(_) => (None, None, None),
            };
            frame.record_blocker(
                BlockerKey {
                    rule: format!("{:?}", blocked.rule),
                    program_hash: program,
                    texture_hash: texture,
                    item_id: item,
                },
                area,
                matches!(blocked.blocker, Blocker::Draw(_)),
            );
        }
        for (d, draw) in a.list.draws.iter().enumerate() {
            if let Some(class) = draw_item(&a.list, d, &rows).and_then(|id| meta.field(id, "class"))
            {
                let counts = frame.classes.entry(class.into()).or_default();
                counts[usize::from(draw.flags & DRAW_TEXT_GLYPH != 0)] += 1;
            }
        }
        self.frames += 1;
        self.totals.add(&frame);
        let mut line = frame.report(1);
        line["type"] = json!("frame");
        line["seq"] = json!(state.seq);
        self.label_mode(&mut line);
        line
    }

    pub(crate) fn summary(&self) -> J {
        let mut line = self.totals.report(self.frames);
        line["type"] = json!("summary");
        line["sampled_frames"] = json!(self.frames);
        line["skipped_hashes"] = json!(self.skipped_hashes.len());
        line["vertex_stage_programs"] = json!(self.vertex_stage_programs);
        self.label_mode(&mut line);
        line
    }

    fn label_mode(&self, line: &mut J) {
        line["vertex_bounds"] = json!(match self.vertex_bounds {
            VertexBounds::Conservative => "conservative",
            VertexBounds::Quad => "quad",
        });
        line["exact"] = json!(self.vertex_bounds == VertexBounds::Conservative);
    }
}

#[derive(Clone, Copy, PartialEq, Eq)]
enum VertexBounds {
    Conservative,
    Quad,
}

// Census-only ceiling: keep screen reads and alpha facts, but bound vertex programs by their
// transformed, clipped serialized geometry. A vertex shader may move outside those bounds;
// this is never a safe lifting policy for an executor. The applier's cover walk is unchanged.
struct BoundsFacts<F> {
    inner: F,
    mode: VertexBounds,
}
impl<F: CoverFacts> CoverFacts for BoundsFacts<F> {
    fn opacity(&self, texture: u32) -> Option<&gsw_canvas_draw_list::opacity::Opacity> {
        self.inner.opacity(texture)
    }
    fn program(&self, slot: u32) -> ProgramFacts {
        let mut p = self.inner.program(slot);
        if self.mode == VertexBounds::Quad {
            p.vertex_stage = false;
        }
        p
    }
}

struct Facts<'a>(&'a Applier);
impl CoverFacts for Facts<'_> {
    fn opacity(&self, _: u32) -> Option<&gsw_canvas_draw_list::opacity::Opacity> {
        None
    }
    fn program(&self, slot: u32) -> ProgramFacts {
        self.0
            .binding_key(slot)
            .and_then(|k| self.0.program_entry(&k.hash))
            .map_or(ProgramFacts::UNKNOWN, |entry| match entry {
                ProgramEntry::Ready(p) => ProgramFacts {
                    reads_screen: p.screen.is_some(),
                    vertex_stage: p.vertex,
                    vertex_moves: p.vertex_moves,
                    alpha: p.alpha,
                },
                _ => ProgramFacts::UNKNOWN,
            })
    }
}

fn draw_item(list: &DrawList, d: usize, rows: &HashMap<u32, Id>) -> Option<Id> {
    let draw = list.draws.get(d)?;
    if draw.index_count == 0 {
        return None;
    }
    let vertex = list
        .vertices
        .get(*list.indices.get(draw.first_index as usize)? as usize)?;
    rows.get(&vertex.item).copied()
}

#[derive(Clone, Debug, Default, PartialEq, Eq, PartialOrd, Ord)]
struct BlockerKey {
    rule: String,
    program_hash: Option<String>,
    texture_hash: Option<String>,
    item_id: Option<Id>,
}

#[derive(Default)]
struct BlockedArea {
    draws: u64,
    area: u64,
}

#[derive(Default)]
struct Totals {
    msdf: u64,
    glyph: u64,
    degenerate_msdf: u64,
    degenerate_glyph: u64,
    lifted: u64,
    text_area: u64,
    lifted_area: u64,
    screen_area: u64,
    text_union: u64,
    lifted_union: u64,
    non_lifted_fill: f64,
    blockers: BTreeMap<BlockerKey, u64>,
    blocking_programs: BTreeMap<Option<String>, BlockedArea>,
    // Per class: [not Glyph, Glyph]. Include non-text draws to expose false negatives too.
    classes: BTreeMap<String, [u64; 2]>,
}
impl Totals {
    fn record_blocker(&mut self, key: BlockerKey, area: u64, is_draw: bool) {
        if is_draw {
            let program = self
                .blocking_programs
                .entry(key.program_hash.clone())
                .or_default();
            program.draws += 1;
            program.area += area;
        }
        *self.blockers.entry(key).or_default() += 1;
    }
    fn add(&mut self, other: &Self) {
        self.msdf += other.msdf;
        self.glyph += other.glyph;
        self.degenerate_msdf += other.degenerate_msdf;
        self.degenerate_glyph += other.degenerate_glyph;
        self.lifted += other.lifted;
        self.text_area += other.text_area;
        self.lifted_area += other.lifted_area;
        self.screen_area += other.screen_area;
        self.text_union += other.text_union;
        self.lifted_union += other.lifted_union;
        self.non_lifted_fill += other.non_lifted_fill;
        for (k, n) in &other.blockers {
            *self.blockers.entry(k.clone()).or_default() += n;
        }
        for (k, n) in &other.blocking_programs {
            let counts = self.blocking_programs.entry(k.clone()).or_default();
            counts.draws += n.draws;
            counts.area += n.area;
        }
        for (k, n) in &other.classes {
            let counts = self.classes.entry(k.clone()).or_default();
            counts[0] += n[0];
            counts[1] += n[1];
        }
    }
    fn report(&self, frames: u64) -> J {
        let mut blockers: Vec<_> = self.blockers.iter().collect();
        blockers.sort_by(|(ka, a), (kb, b)| b.cmp(a).then(ka.cmp(kb)));
        let mut programs: Vec<_> = self.blocking_programs.iter().collect();
        programs.sort_by(|(ka, a), (kb, b)| b.area.cmp(&a.area).then(ka.cmp(kb)));
        let classes: BTreeMap<_, _> = self
            .classes
            .iter()
            .map(|(class, n)| {
                (
                    class,
                    json!({
                        "glyph": n[1], "not_glyph": n[0],
                    }),
                )
            })
            .collect();
        json!({
            "text_draws": {"msdf": self.msdf, "glyph": self.glyph},
            "degenerate_text_draws": {"msdf": self.degenerate_msdf, "glyph": self.degenerate_glyph},
            "text_bounds_area_px": self.text_area,
            "lifted": {"draws": self.lifted, "draw_share": ratio(self.lifted, self.msdf + self.glyph),
                "bounds_area_px": self.lifted_area, "area_share": ratio(self.lifted_area, self.text_area)},
            "union_screen_share": {"text": ratio(self.text_union, self.screen_area),
                "lifted": ratio(self.lifted_union, self.screen_area)},
            "non_lifted_fill_screens": self.non_lifted_fill / frames.max(1) as f64,
            "top_blockers": blockers.into_iter().take(10).map(|(k, n)| json!({
                "rule": k.rule, "program_hash": k.program_hash, "texture_hash": k.texture_hash,
                "item_id": k.item_id, "count": n,
            })).collect::<Vec<_>>(),
            // Each non-degenerate blocked text draw contributes its full bounds area once to
            // its first blocker (including intrinsic exclusions). Null names built-in draws;
            // screen-op blockers stay in the denominator but have no blocking program.
            "top_blocking_programs": programs.into_iter().take(10).map(|(program, n)| json!({
                "program_hash": program, "blocked_text_draws": n.draws,
                "blocked_text_bounds_area_px": n.area,
                "blocked_text_area_share": ratio(n.area, self.text_area - self.lifted_area),
            })).collect::<Vec<_>>(),
            "glyph_class_agreement": classes,
        })
    }
}
fn ratio(n: u64, d: u64) -> f64 {
    if d == 0 {
        0.
    } else {
        n as f64 / d as f64
    }
}

fn measure(list: &DrawList, facts: &impl CoverFacts) -> Totals {
    let decision = lift::lift_with_facts(list, facts);
    let lifted: HashSet<_> = decision.lifted.iter().copied().collect();
    let mut t = Totals {
        screen_area: u64::from(list.target.width) * u64::from(list.target.height),
        ..Default::default()
    };
    let mut text_rects = Vec::new();
    let mut lifted_rects = Vec::new();
    for (i, d) in list.draws.iter().enumerate() {
        if d.flags & (DRAW_MSDF | DRAW_TEXT_GLYPH) == 0 {
            continue;
        }
        let r = cover::draw_bounds(list, i, facts);
        if r.is_empty() {
            if d.flags & DRAW_MSDF != 0 {
                t.degenerate_msdf += 1;
            } else {
                t.degenerate_glyph += 1;
            }
            continue;
        }
        if d.flags & DRAW_MSDF != 0 {
            t.msdf += 1;
        } else {
            t.glyph += 1;
        }
        t.text_area += r.area() as u64;
        text_rects.push(r);
        if lifted.contains(&(i as u32)) {
            t.lifted += 1;
            t.lifted_area += r.area() as u64;
            lifted_rects.push(r);
        }
    }
    t.text_union = union_area(&text_rects);
    t.lifted_union = union_area(&lifted_rects);
    // Preserve draw indices and every side table, including depth/group ranges and screen ops.
    // Zero index counts remove lifted geometry without invalidating the remaining accounting.
    let mut non_lifted = list.clone();
    for d in decision.lifted {
        non_lifted.draws[d as usize].index_count = 0;
    }
    let screen_slots: Vec<_> = (0..list.bindings.len())
        .map(|s| facts.program(s as u32).reads_screen)
        .collect();
    let report = fill::account(
        &non_lifted,
        &FillOptions {
            screen_slots: Some(&screen_slots),
            ..Default::default()
        },
    );
    t.non_lifted_fill = report.total() / report.screen();
    t
}

/// Sweep exact integer bounds; merge y intervals in each x slab. Overlapping text counts only
/// once in union share, whereas the text-area denominator deliberately sums each draw's bounds.
fn union_area(rects: &[PxRect]) -> u64 {
    let mut xs: Vec<_> = rects
        .iter()
        .filter(|r| !r.is_empty())
        .flat_map(|r| [r.x0, r.x1])
        .collect();
    xs.sort_unstable();
    xs.dedup();
    let mut area = 0;
    for xx in xs.windows(2) {
        let mut ys: Vec<_> = rects
            .iter()
            .filter(|r| !r.is_empty() && r.x0 < xx[1] && r.x1 > xx[0])
            .map(|r| (r.y0, r.y1))
            .collect();
        ys.sort_unstable();
        let mut end = i32::MIN;
        let mut height = 0u64;
        for (a, b) in ys {
            height += (i64::from(b) - i64::from(a.max(end))).max(0) as u64;
            end = end.max(b);
        }
        area += (i64::from(xx[1]) - i64::from(xx[0])) as u64 * height;
    }
    area
}

#[cfg(test)]
mod tests {
    use super::*;
    use gsw_canvas_draw_list::{Draw, Item, ScreenOp, ScreenOpKind, Vertex, DRAW_SCISSOR};
    use std::path::PathBuf;

    struct Plain;
    impl CoverFacts for Plain {
        fn opacity(&self, _: u32) -> Option<&gsw_canvas_draw_list::opacity::Opacity> {
            None
        }
        fn program(&self, _: u32) -> ProgramFacts {
            ProgramFacts::UNKNOWN
        }
    }
    pub(super) fn scene() -> DrawList {
        let mut l = DrawList::default();
        l.target.width = 100;
        l.target.height = 100;
        l.items.push(Item {
            xform: [1., 0., 0., 1., 0., 0.],
            modulate: [1.; 4],
            ..Default::default()
        });
        l
    }
    pub(super) fn rect(l: &mut DrawList, r: [f32; 4], flags: u32) {
        let base = l.vertices.len() as u32;
        let first_index = l.indices.len() as u32;
        for [x, y] in [
            [r[0], r[1]],
            [r[0] + r[2], r[1]],
            [r[0] + r[2], r[1] + r[3]],
            [r[0], r[1] + r[3]],
        ] {
            l.vertices.push(Vertex {
                pos: [x, y],
                color: [1.; 4],
                ..Default::default()
            });
        }
        l.indices.extend([0, 1, 2, 0, 2, 3].map(|i| base + i));
        l.draws.push(Draw {
            first_index,
            index_count: 6,
            flags,
            ..Default::default()
        });
    }
    #[test]
    fn census_vertex_program_blocks_disjoint_serialized_sprite() {
        use render_stream_core::{
            apply::{payloads::PayloadStore, Viewport},
            state::TxDelta,
            validate::{Options, Validator},
            wire,
        };
        let data = std::fs::read(
            PathBuf::from(env!("CARGO_MANIFEST_DIR")).join("../protocol/golden-24/scene-inline.rs24"),
        )
        .unwrap();
        let spans = wire::split_records(&data, 24).unwrap();
        let mut v =
            Validator::new(spans[0].bytes(&data), spans[0].offset, Options::new(24)).unwrap();
        for span in &spans[1..] {
            v.accept(span.bytes(&data), span.offset).unwrap();
        }
        let mut state = v.state().clone();
        let (material, shader) = state
            .materials
            .iter()
            .find_map(|(id, m)| m.shader.map(|shader| (*id, shader)))
            .unwrap();
        let hash = state.shaders[&shader].hash.unwrap();
        for id in state.items.keys().copied().collect::<Vec<_>>() {
            let item = state.items.get_mut(&id).unwrap();
            item.material = Some(material);
            item.use_parent_material = false;
        }
        for (code, vertex) in [
            (
                Some("shader_type canvas_item; void vertex() { VERTEX -= vec2(50.); }"),
                true,
            ),
            (
                Some("shader_type canvas_item; void\n vertex \t( ) {}"),
                true,
            ),
            (
                Some("shader_type canvas_item; render_mode skip_vertex_transform;"),
                true,
            ),
            (Some(""), true),
            (None, true),
            (
                Some("shader_type canvas_item; void fragment() { COLOR = vec4(1.); }"),
                false,
            ),
            (
                Some("shader_type canvas_item; void vertex_offset() {}"),
                false,
            ),
        ] {
            for census in [true, false] {
                let mut a = Applier::new(Viewport {
                    width: 100,
                    height: 100,
                    clear: [0.; 4],
                    global_xform: [1., 0., 0., 1., 0., 0.],
                    cull_mask: u32::MAX,
                    format: gsw_canvas_draw_list::Format::Rgb10A2,
                });
                let mut payloads = PayloadStore::default();
                if let Some(code) = code {
                    payloads.shaders.insert(hash, code.into());
                }
                let delta = TxDelta {
                    full: true,
                    ..Default::default()
                };
                a.prepare(&state, &delta);
                let mut next = 0;
                let count = if census {
                    fill_cmd::register_census_programs(&mut a, &state, &payloads, &mut next, None)
                        .unwrap()
                } else {
                    fill_cmd::register_synthetic_programs(
                        &mut a, &state, &payloads, &mut next, None,
                    )
                    .unwrap();
                    0
                };
                a.apply(&state, &delta, &payloads);
                let program = a
                    .list
                    .draws
                    .iter()
                    .find(|d| d.program != 0)
                    .unwrap()
                    .program;
                let mut l = scene();
                rect(&mut l, [0., 0., 10., 10.], DRAW_MSDF);
                rect(&mut l, [50., 50., 10., 10.], 0);
                l.draws[1].program = program;
                a.list = l;
                let decision = lift::lift_with_facts(&a.list, &Facts(&a));
                if census && vertex {
                    assert_eq!(
                        decision.blocked,
                        vec![lift::Blocked {
                            draw: 0,
                            blocker: Blocker::Draw(1),
                            rule: lift::Rule::LaterDraw
                        }],
                        "code={code:?}"
                    );
                    assert_eq!(count, 1);
                    assert_eq!(measure(&a.list, &Facts(&a)).lifted, 0);
                    let mut ceiling = Census::new(&args(&["--vertex-bounds", "quad"])).unwrap();
                    let frame = ceiling.observe(&a, &state, &ItemMetaTable::default());
                    assert_eq!(frame["lifted"]["draws"], 1, "quad code={code:?}");
                } else {
                    assert_eq!(decision.lifted, vec![0], "code={code:?}, census={census}");
                    assert_eq!(count, 0);
                }
            }
        }
    }
    #[test]
    fn census_vertex_bounds_mode_is_explicit_and_validated() {
        let conservative = replay(&[]);
        let explicit = replay(&["--vertex-bounds", "conservative"]);
        assert_eq!(conservative, explicit);
        let exact = conservative.last().unwrap();
        assert_eq!(exact["vertex_bounds"], "conservative");
        assert_eq!(exact["exact"], true);
        let quad = replay(&["--vertex-bounds", "quad"]);
        let ceiling = quad.last().unwrap();
        assert_eq!(ceiling["vertex_bounds"], "quad");
        assert_eq!(ceiling["exact"], false);
        assert!(Census::new(&args(&["--vertex-bounds", "invalid"])).is_err());
    }
    #[test]
    fn census_blocking_programs_rank_summed_area_and_include_all_blocked_area() {
        let mut first = Totals {
            text_area: 1000,
            lifted_area: 100,
            ..Default::default()
        };
        let key = |program: &str| BlockerKey {
            program_hash: Some(program.into()),
            ..Default::default()
        };
        first.record_blocker(key("many-small"), 100, true);
        first.record_blocker(key("many-small"), 100, true);
        first.record_blocker(key("large"), 500, true);
        first.record_blocker(BlockerKey::default(), 200, false);
        let mut second = Totals {
            text_area: 100,
            lifted_area: 0,
            ..Default::default()
        };
        second.record_blocker(key("large"), 100, true);
        first.add(&second);
        let j = first.report(2);
        assert_eq!(
            j["top_blocking_programs"][0],
            json!({
                "program_hash": "large", "blocked_text_draws": 2,
                "blocked_text_bounds_area_px": 600, "blocked_text_area_share": 0.6,
            })
        );
        assert_eq!(
            j["top_blocking_programs"][1]["blocked_text_area_share"],
            0.2
        );
        assert_eq!(j["top_blocking_programs"].as_array().unwrap().len(), 2);
    }
    #[test]
    fn census_quad_bounds_preserve_transform_clip_and_screen_read_exclusion() {
        let mut l = scene();
        rect(&mut l, [0., 0., 10., 10.], DRAW_MSDF);
        l.draws[0].program = 1;
        l.items[0].xform[4] = 50.;
        l.draws[0].flags |= DRAW_SCISSOR;
        l.draws[0].scissor = [55, 0, 5, 10];
        let facts = BoundsFacts {
            inner: Plain,
            mode: VertexBounds::Quad,
        };
        assert_eq!(
            cover::draw_bounds(&l, 0, &facts),
            PxRect::xywh([55, 0, 5, 10])
        );
        // Unknown programs read the screen; quad mode must not erase that exclusion.
        assert_eq!(
            lift::lift_with_facts(&l, &facts).blocked[0].rule,
            lift::Rule::ReadsScreen
        );
    }
    #[test]
    fn census_counts_kind_area_lift_and_restricted_fill() {
        let mut l = scene();
        rect(&mut l, [0., 0., 10., 10.], DRAW_MSDF);
        rect(&mut l, [5., 0., 10., 10.], DRAW_TEXT_GLYPH);
        rect(&mut l, [50., 50., 20., 20.], 0);
        let t = measure(&l, &Plain);
        let j = t.report(1);
        assert_eq!(j["text_draws"], json!({"msdf":1,"glyph":1}));
        assert_eq!(j["text_bounds_area_px"], 200);
        assert_eq!(
            j["lifted"],
            json!({"draws":2,"draw_share":1.0,"bounds_area_px":200,"area_share":1.0})
        );
        assert_eq!(
            j["union_screen_share"],
            json!({"text":0.015,"lifted":0.015})
        );
        // Clear + present + the sprite; both overlapping texts are lifted together.
        assert!((t.non_lifted_fill - 2.04).abs() < 1e-10);
        assert_eq!(l.draws[1].index_count, 6, "input is unchanged");
    }
    #[test]
    fn census_degenerate_text_is_separate_from_visible_draw_shares() {
        let mut l = scene();
        rect(&mut l, [0., 0., 10., 10.], DRAW_MSDF);
        rect(&mut l, [20., 20., 0., 10.], DRAW_MSDF);
        rect(&mut l, [20., 20., 10., 10.], DRAW_TEXT_GLYPH | DRAW_SCISSOR);
        l.draws[2].scissor = [50, 50, 5, 5];
        rect(&mut l, [20., 20., 10., 0.], DRAW_TEXT_GLYPH);
        let j = measure(&l, &Plain).report(1);
        assert_eq!(j["text_draws"], json!({"msdf":1,"glyph":0}));
        assert_eq!(j["degenerate_text_draws"], json!({"msdf":1,"glyph":2}));
        assert_eq!(j["lifted"]["draws"], 1);
        assert_eq!(j["lifted"]["draw_share"], 1.0);
        let mut totals = Totals::default();
        totals.add(&measure(&l, &Plain));
        totals.add(&measure(&l, &Plain));
        assert_eq!(
            totals.report(2)["degenerate_text_draws"],
            json!({"msdf":2,"glyph":4})
        );
    }
    #[test]
    fn census_cover_walk_defaults_on_and_can_be_disabled() {
        assert_eq!(replay(&[]), replay(&["--cover", "on"]));
        assert_ne!(replay(&[]), replay(&["--cover", "off"]));
    }
    #[test]
    fn census_scissored_area_and_screen_copy() {
        let mut l = scene();
        rect(&mut l, [0., 0., 20., 20.], DRAW_TEXT_GLYPH | DRAW_SCISSOR);
        l.draws[0].scissor = [0, 0, 5, 5];
        l.screen_ops.push(ScreenOp {
            before: 1,
            kind: ScreenOpKind::Copy,
            region: [0, 0, 10, 10],
            mipmaps: false,
            sample_mips: false,
        });
        // Executors consume ops before draws, so give the Copy a following empty rect.
        rect(&mut l, [50., 50., 0., 0.], 0);
        let t = measure(&l, &Plain);
        assert_eq!(t.text_area, 25);
        assert_eq!(t.lifted, 0);
        assert!((t.non_lifted_fill - 2.0125).abs() < 1e-10);
    }
    #[test]
    fn census_exact_union_handles_duplicate_nested_and_empty_bounds() {
        let rects = [
            [0, 0, 10, 10],
            [5, 5, 10, 10],
            [6, 6, 1, 1],
            [0, 0, 10, 10],
            [50, 50, 0, 5],
        ]
        .map(PxRect::xywh);
        assert_eq!(union_area(&rects), 175);
        assert_eq!(union_area(&[]), 0);
        let j = measure(&scene(), &Plain).report(1);
        assert_eq!(j["lifted"]["draw_share"], 0.);
        assert_eq!(j["lifted"]["area_share"], 0.);
        assert_eq!(j["non_lifted_fill_screens"], 2.);
    }
    fn args(flags: &[&str]) -> Args {
        let mut raw = vec![PathBuf::from(env!("CARGO_MANIFEST_DIR"))
            .join("../protocol/golden-24/scene-full.rs24")
            .display()
            .to_string()];
        raw.extend(flags.iter().map(|s| s.to_string()));
        Args::parse(&raw).unwrap()
    }
    fn replay(flags: &[&str]) -> Vec<J> {
        let args = args(flags);
        let mut out = Vec::new();
        assert_eq!(
            fill_cmd::replay(&args, Some(Census::new(&args).unwrap()), &mut out),
            ExitCode::SUCCESS
        );
        String::from_utf8(out)
            .unwrap()
            .lines()
            .map(|s| serde_json::from_str(s).unwrap())
            .collect()
    }
    #[test]
    fn census_replay_warms_up_samples_window_counts_missing_and_metadata() {
        let all = replay(&[]);
        let frames: Vec<_> = all.iter().filter(|r| r["type"] == "frame").collect();
        assert!(frames.len() > 3);
        let from = frames[1]["seq"].as_i64().unwrap();
        let to = frames[frames.len() - 2]["seq"].as_i64().unwrap();
        let selected = replay(&[
            "--from",
            &from.to_string(),
            "--to",
            &to.to_string(),
            "--every",
            "2",
            "--cover",
        ]);
        let actual: Vec<_> = selected
            .iter()
            .filter(|r| r["type"] == "frame")
            .map(|r| r["seq"].as_i64().unwrap())
            .collect();
        let expected: Vec<_> = frames
            .iter()
            .map(|r| r["seq"].as_i64().unwrap())
            .filter(|&s| s >= from && s <= to && (s - from) % 2 == 0)
            .collect();
        assert_eq!(actual, expected);
        let summary = all.last().unwrap();
        assert_eq!(summary["type"], "summary");
        assert_eq!(summary["sampled_frames"], frames.len());
        assert!(summary["skipped_hashes"].as_u64().unwrap() > 0);
        assert_eq!(selected.last().unwrap()["sampled_frames"], expected.len());
        // A selected frame must match a continuous replay's same frame exactly.
        let single = replay(&["--from", &from.to_string(), "--to", &from.to_string()]);
        assert_eq!(&single[0], frames[1]);
    }
    #[test]
    fn census_options_reject_invalid_ranges_and_preserve_cover_values() {
        for flags in [
            vec!["--every", "0"],
            vec!["--every", "bad"],
            vec!["--from", "-1"],
            vec!["--from", "5", "--to", "4"],
        ] {
            assert!(Census::new(&args(&flags)).is_err());
        }
        for (flags, value) in [
            (vec!["--cover"], "1"),
            (vec!["--cover", "off"], "off"),
            (vec!["--cover", "eager"], "eager"),
            (vec!["--cover", "1"], "1"),
            (vec!["--cover", "--every", "5"], "1"),
        ] {
            let parsed = args(&flags);
            assert_eq!(parsed.get("cover"), Some(value));
            assert_eq!(parsed.positional.len(), 1);
        }
        let c = Census::new(&args(&["--from", "4000", "--to", "4200", "--every", "50"])).unwrap();
        assert!(c.wants(4000) && c.wants(4200));
        assert!(!c.wants(3999) && !c.wants(4001) && c.past_end(4201));
        assert_eq!(c.summary()["sampled_frames"], 0);
    }
    #[test]
    fn census_summary_weights_areas_and_orders_blockers_deterministically() {
        let mut a = Totals {
            msdf: 1,
            text_area: 100,
            screen_area: 10000,
            text_union: 100,
            ..Default::default()
        };
        let b = Totals {
            glyph: 3,
            lifted: 3,
            text_area: 300,
            lifted_area: 300,
            screen_area: 10000,
            text_union: 200,
            lifted_union: 200,
            non_lifted_fill: 3.,
            ..Default::default()
        };
        a.add(&b);
        let key = BlockerKey {
            rule: "Copy".into(),
            ..Default::default()
        };
        a.blockers.insert(key, 7);
        a.blockers.insert(
            BlockerKey {
                rule: "LaterDraw".into(),
                program_hash: Some("abc".into()),
                item_id: Some(42),
                ..Default::default()
            },
            9,
        );
        let j = a.report(2);
        assert_eq!(j["lifted"]["draw_share"], 0.75);
        assert_eq!(j["lifted"]["area_share"], 0.75);
        assert_eq!(j["union_screen_share"]["text"], 0.015);
        assert_eq!(j["non_lifted_fill_screens"], 1.5);
        assert_eq!(j["top_blockers"][0]["item_id"], 42);
        assert_eq!(j["top_blockers"][1]["rule"], "Copy");
    }
}

#[cfg(test)]
mod identity_tests {
    use super::*;
    use render_stream_core::item_meta::{ItemMetaCol, ItemMetaRequest, ItemMetaRow};
    use render_stream_core::{
        apply::{payloads::PayloadStore, Viewport},
        validate::{Options, Validator},
        wire,
    };
    #[test]
    fn census_observer_resolves_slab_rows_and_aggregates_class_and_blocker_identity() {
        let path = std::path::Path::new(env!("CARGO_MANIFEST_DIR"))
            .join("../protocol/golden-24/scene-full.rs24");
        let data = std::fs::read(path).unwrap();
        let spans = wire::split_records(&data, 24).unwrap();
        let mut v =
            Validator::new(spans[0].bytes(&data), spans[0].offset, Options::new(24)).unwrap();
        for s in &spans[1..] {
            v.accept(s.bytes(&data), s.offset).unwrap();
        }
        let mut a = Applier::new(Viewport {
            width: 100,
            height: 100,
            clear: [0.; 4],
            global_xform: [1., 0., 0., 1., 0., 0.],
            cull_mask: u32::MAX,
            format: gsw_canvas_draw_list::Format::Rgb10A2,
        });
        a.apply(
            v.state(),
            &render_stream_core::state::TxDelta {
                full: true,
                ..Default::default()
            },
            &PayloadStore::default(),
        );
        let rows = census_item_rows(&a);
        assert!(rows.len() >= 2);
        let mut rows: Vec<_> = rows.into_iter().collect();
        rows.sort_unstable();
        let (row, id) = rows[0];
        let mut l = tests::scene();
        tests::rect(&mut l, [0., 0., 10., 10.], DRAW_TEXT_GLYPH);
        tests::rect(&mut l, [0., 0., 10., 10.], 0);
        l.items.resize(row as usize + 1, l.items[0]);
        for vx in &mut l.vertices {
            vx.item = row;
        }
        a.list = l;
        let meta = ItemMetaTable {
            grant: Some(ItemMetaRequest {
                fields: vec!["class".into()],
                ..Default::default()
            }),
            strings: vec!["Label".into()],
            rows: BTreeMap::from([(
                id,
                ItemMetaRow::Node(vec![ItemMetaCol::Uint(0)].into_boxed_slice()),
            )]),
        };
        let args = Args {
            positional: vec![],
            flags: vec![],
        };
        let mut c = Census::new(&args).unwrap();
        let j = c.observe(&a, v.state(), &meta);
        assert_eq!(
            j["glyph_class_agreement"]["Label"],
            json!({"glyph":1,"not_glyph":1})
        );
        assert_eq!(j["top_blockers"][0]["item_id"], id);
        assert_eq!(j["top_blockers"][0]["rule"], "LaterDraw");
        assert_eq!(j["top_blockers"][0]["count"], 1);
        assert_eq!(
            j["top_blocking_programs"][0],
            json!({
                "program_hash": null, "blocked_text_draws": 1,
                "blocked_text_bounds_area_px": 100, "blocked_text_area_share": 1.0,
            })
        );
        c.observe(&a, v.state(), &meta);
        assert_eq!(
            c.summary()["top_blocking_programs"][0]["blocked_text_bounds_area_px"],
            200
        );
    }
}
