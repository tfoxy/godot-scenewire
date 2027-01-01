//! `canvas2d` canvas texture maps and shading, through the planner's operations.

use super::globals::tests::Receiver;
use super::*;

/// The operations these tests read. Every other one the sessions here emit is only skipped.
#[derive(Clone, PartialEq, Debug)]
enum Call {
    /// (canvas texture RID word, channel, texture RID word)
    Channel(u32, u32, u32),
    Shading(u32, [f32; 4]),
    /// (item RID word, texture RID word)
    Draw(u32, u32),
    Clear(u32),
    Replace(u32),
    Free(u32),
}

const DIFFUSE: u32 = 0;
const NORMAL: u32 = 1;
const SPECULAR: u32 = 2;
const NO_RID: u32 = ops::KIND_NONE << 29;
const PLAIN: [f32; 4] = [1.0; 4];
const SHADING: [f32; 4] = [0.5, 0.25, 1.0, 0.75];

fn decode(ops: &OpBuf) -> Vec<Call> {
    let w = &ops.words;
    let mut out = Vec::new();
    let mut i = 0;
    while i < w.len() {
        let op = w[i];
        let a = i + 1;
        let is = |o: Op| op == o as u32;
        let len = if is(Op::CanvasTextureSetChannel) {
            out.push(Call::Channel(w[a], w[a + 1], w[a + 2]));
            3
        } else if is(Op::CanvasTextureSetShading) {
            out.push(Call::Shading(
                w[a],
                std::array::from_fn(|k| f32::from_bits(w[a + 1 + k])),
            ));
            5
        } else if is(Op::AddTextureRect) {
            // item, rect, texture, tile, modulate, transpose
            out.push(Call::Draw(w[a], w[a + 5]));
            12
        } else if is(Op::ItemClear) {
            out.push(Call::Clear(w[a]));
            1
        } else if is(Op::TextureReplaceWithImage) {
            out.push(Call::Replace(w[a]));
            9
        } else if is(Op::FreeRid) {
            out.push(Call::Free(w[a]));
            1
        } else if is(Op::Texture2dCreate) || is(Op::Texture2dUpdate) {
            9
        } else if is(Op::CanvasTextureCreate)
            || is(Op::Texture2dPlaceholderCreate)
            || is(Op::TextureReplaceWithPlaceholder)
            || is(Op::CanvasItemCreate)
            || is(Op::ViewportSetDefaultFilter)
            || is(Op::ViewportSetDefaultRepeat)
        {
            1
        } else if is(Op::CanvasTextureSetFilter)
            || is(Op::CanvasTextureSetRepeat)
            || is(Op::ViewportSetCanvasCullMask)
            || is(Op::ItemSetParent)
            || is(Op::ItemSetMaterial)
            || is(Op::ItemSetVisible)
            || is(Op::ItemSetClip)
            || is(Op::ItemSetZRelative)
            || is(Op::ItemSetDrawBehindParent)
            || is(Op::ItemSetDefaultFilter)
            || is(Op::ItemSetDefaultRepeat)
            || is(Op::ItemSetUseParentMaterial)
            || is(Op::ItemSetUseIdentityTransform)
        {
            2
        } else if is(Op::ItemSetVisibilityLayer)
            || is(Op::ItemSetZIndex)
            || is(Op::ItemSetDrawIndex)
        {
            3
        } else if is(Op::ItemSetCustomRect) {
            6
        } else if is(Op::SetDefaultClearColor) {
            4
        } else if is(Op::ItemSetModulate) || is(Op::ItemSetSelfModulate) {
            5
        } else if is(Op::ViewportSetCanvasTransform)
            || is(Op::ItemSetTransform)
            || is(Op::AddSetTransform)
        {
            7
        } else {
            panic!("operation {op} has no length here")
        };
        i = a + len;
    }
    out
}

fn apply(r: &mut Receiver) -> Vec<Call> {
    decode(&r.apply_ops().0)
}

/// Sets canvas texture `id` with maps, as a session with the grant resolves it.
fn canvas(
    r: &mut Receiver,
    id: Id,
    diffuse: Option<Id>,
    normal: Option<Id>,
    specular: Option<Id>,
    specular_shininess: [f32; 4],
) {
    entry(r, id, TextureKind::Canvas);
    r.st.textures.get_mut(&id).unwrap().canvas = Some(CanvasTexture {
        diffuse,
        filter: Filter::Default,
        repeat: Repeat::Default,
        maps: Some(CanvasMaps {
            normal,
            specular,
            specular_shininess,
        }),
    });
}

/// An entry without a payload; a later call with the same id is a newer version of it.
fn entry(r: &mut Receiver, id: Id, kind: TextureKind) {
    let version = r.st.textures.get(&id).map_or(1, |t| t.version + 1);
    r.st.textures.insert(
        id,
        Texture {
            id,
            origin: Origin::Created,
            adopted_content: None,
            kind,
            status: EntryStatus::Ok,
            reason: None,
            version,
            hash: None,
            format: None,
            source_format: None,
            width: 0,
            height: 0,
            mipmaps: false,
            payload_bytes: 0,
            variants: vec![],
            pending: Default::default(),
            size_override: None,
            viewport: None,
            target: None,
            canvas: None,
        },
    );
}

fn freed(r: &mut Receiver, id: Id) {
    let t = r.st.textures.get_mut(&id).unwrap();
    t.status = EntryStatus::Freed;
    t.version += 1;
    t.hash = None;
}

/// Item `id` draws texture `tex`.
fn item(r: &mut Receiver, id: Id, tex: Id) {
    r.draw(id, "shader_type canvas_item;");
    r.st.materials.remove(&id);
    r.st.shaders.remove(&id);
    let item = r.st.items.get_mut(&id).unwrap();
    item.material = None;
    item.commands = Commands {
        list: vec![Command::TextureRect {
            tex: Some(tex),
            tile: false,
            transpose: false,
            rect: [0.0, 0.0, 4.0, 4.0],
            modulate: WHITE,
        }],
        ..Commands::default()
    };
}

fn texture_word(r: &Receiver, id: Id) -> u32 {
    RidRef::Texture(r.p.textures[&id].handle).word()
}

fn item_word(r: &Receiver, id: Id) -> u32 {
    RidRef::Item(r.p.items[&id].handle).word()
}

/// The channel and shading calls, in order.
fn bindings(calls: &[Call]) -> Vec<Call> {
    calls
        .iter()
        .filter(|c| matches!(c, Call::Channel(..) | Call::Shading(..)))
        .cloned()
        .collect()
}

/// `canvas_channel_users` and what each canvas texture has bound are two views of one relation.
fn users_mirror_bindings(r: &Receiver) {
    let bound: BTreeSet<(Id, Id)> =
        r.p.textures
            .iter()
            .flat_map(|(&ct, t)| t.bound.images.iter().flatten().map(move |&i| (i, ct)))
            .collect();
    let users: BTreeSet<(Id, Id)> =
        r.p.canvas_channel_users
            .iter()
            .flat_map(|(&i, users)| users.iter().map(move |&ct| (i, ct)))
            .collect();
    assert_eq!(users, bound);
}

fn position(calls: &[Call], call: Call) -> usize {
    calls
        .iter()
        .position(|c| *c == call)
        .unwrap_or_else(|| panic!("{call:?} is not in {calls:?}"))
}

/// Diffuse 5, normal 7 and specular 8 on canvas texture 6, which item 1 draws.
fn lit() -> Receiver {
    let mut r = Receiver::new();
    r.image(5, 4);
    r.image(7, 4);
    r.image(8, 4);
    canvas(&mut r, 6, Some(5), Some(7), Some(8), SHADING);
    item(&mut r, 1, 6);
    r
}

#[test]
fn a_canvas_texture_binds_its_maps_and_shading() {
    let mut r = lit();
    let calls = apply(&mut r);
    let ct = texture_word(&r, 6);
    assert_eq!(
        bindings(&calls),
        [
            Call::Channel(ct, DIFFUSE, texture_word(&r, 5)),
            Call::Channel(ct, NORMAL, texture_word(&r, 7)),
            Call::Channel(ct, SPECULAR, texture_word(&r, 8)),
            Call::Shading(ct, SHADING),
        ]
    );
    assert!(calls.contains(&Call::Draw(item_word(&r, 1), ct)));
    assert_eq!(apply(&mut r), []);
    // The canvas texture goes before its channel images.
    let (ct, normal) = (texture_word(&r, 6), texture_word(&r, 7));
    let mut ops = OpBuf::default();
    r.p.dispose(&mut ops);
    let calls = decode(&ops);
    assert!(position(&calls, Call::Free(ct)) < position(&calls, Call::Free(normal)));
}

#[test]
fn a_canvas_texture_without_maps_sends_what_it_sent_before() {
    let session = |maps: bool| {
        let mut r = Receiver::with_grant(maps);
        r.image(5, 4);
        canvas(&mut r, 6, Some(5), None, None, PLAIN);
        if !maps {
            r.st.textures
                .get_mut(&6)
                .unwrap()
                .canvas
                .as_mut()
                .unwrap()
                .maps = None;
        }
        item(&mut r, 1, 6);
        let ops = r.apply_ops().0;
        (ops.words, ops.arena)
    };
    assert_eq!(session(true), session(false));
}

#[test]
fn a_change_of_only_the_shading_sends_it_and_no_map() {
    let mut r = lit();
    apply(&mut r);
    canvas(&mut r, 6, Some(5), Some(7), Some(8), PLAIN);
    let calls = apply(&mut r);
    let ct = texture_word(&r, 6);
    assert_eq!(
        bindings(&calls),
        [
            Call::Channel(ct, DIFFUSE, texture_word(&r, 5)),
            Call::Shading(ct, PLAIN),
        ]
    );
}

#[test]
fn one_texture_as_diffuse_and_as_a_map_clears_each_user_on_its_channel() {
    let mut r = Receiver::new();
    r.image(5, 4);
    r.image(7, 4);
    canvas(&mut r, 6, Some(5), Some(5), None, PLAIN);
    canvas(&mut r, 9, Some(7), None, Some(5), PLAIN);
    item(&mut r, 1, 6);
    item(&mut r, 2, 9);
    apply(&mut r);
    let (image, a, b) = (
        texture_word(&r, 5),
        texture_word(&r, 6),
        texture_word(&r, 9),
    );
    r.image(5, 8);
    let calls = apply(&mut r);
    // One call per canvas texture drops its cached sets, before the image's RD texture goes.
    assert_eq!(
        calls,
        [
            Call::Channel(a, DIFFUSE, image),
            Call::Channel(b, SPECULAR, image),
            Call::Replace(image),
        ]
    );
}

#[test]
fn a_map_shared_by_two_canvas_textures_is_cleared_before_it_is_replaced_or_freed() {
    let mut r = Receiver::new();
    r.image(5, 4);
    r.image(7, 4);
    canvas(&mut r, 6, Some(5), Some(7), None, PLAIN);
    canvas(&mut r, 9, Some(5), Some(7), None, PLAIN);
    item(&mut r, 1, 6);
    item(&mut r, 2, 9);
    apply(&mut r);
    let (map, a, b) = (
        texture_word(&r, 7),
        texture_word(&r, 6),
        texture_word(&r, 9),
    );

    r.image(7, 8);
    assert_eq!(
        apply(&mut r),
        [
            Call::Channel(a, NORMAL, map),
            Call::Channel(b, NORMAL, map),
            Call::Replace(map),
        ]
    );

    freed(&mut r, 7);
    canvas(&mut r, 6, Some(5), None, None, PLAIN);
    canvas(&mut r, 9, Some(5), None, None, PLAIN);
    let calls = apply(&mut r);
    let gone = position(&calls, Call::Free(map));
    for ct in [a, b] {
        assert!(
            position(&calls, Call::Channel(ct, NORMAL, map)) < gone,
            "{calls:?}"
        );
        assert!(
            gone < position(&calls, Call::Channel(ct, NORMAL, NO_RID)),
            "{calls:?}"
        );
    }
    assert!(!r.p.canvas_channel_users.contains_key(&7));
}

#[test]
fn a_dropped_map_is_cleared_and_no_longer_used() {
    let mut r = lit();
    apply(&mut r);
    let (ct, normal) = (texture_word(&r, 6), texture_word(&r, 7));
    canvas(&mut r, 6, Some(5), None, Some(8), SHADING);
    let calls = apply(&mut r);
    assert_eq!(
        bindings(&calls),
        [
            Call::Channel(ct, DIFFUSE, texture_word(&r, 5)),
            Call::Channel(ct, NORMAL, NO_RID),
        ]
    );
    freed(&mut r, 7);
    assert_eq!(apply(&mut r), [Call::Free(normal)]);
}

fn pending_delivery(r: &mut Receiver) {
    r.p.delivery = DeliveryPrefs::parse("block,astc,decoded", "etc2,astc").unwrap();
}

#[test]
fn a_draw_waits_for_a_map_that_arrives_after_the_diffuse() {
    for channel in [NORMAL, SPECULAR] {
        let mut r = Receiver::new();
        pending_delivery(&mut r);
        r.image(5, 4);
        r.image(7, 4);
        r.st.textures.get_mut(&7).unwrap().pending = PendingVariants::ASTC;
        let (normal, specular) = if channel == NORMAL {
            (Some(7), None)
        } else {
            (None, Some(7))
        };
        canvas(&mut r, 6, Some(5), normal, specular, PLAIN);
        item(&mut r, 1, 6);
        let calls = apply(&mut r);
        let (ct, drawn) = (texture_word(&r, 6), item_word(&r, 1));
        assert!(!calls.contains(&Call::Draw(drawn, ct)), "{calls:?}");
        assert!(!r.p.textures.contains_key(&7));

        r.st.textures.get_mut(&7).unwrap().pending = PendingVariants::NONE;
        let calls = apply(&mut r);
        let bound = position(&calls, Call::Channel(ct, channel, texture_word(&r, 7)));
        assert!(bound < position(&calls, Call::Draw(drawn, ct)), "{calls:?}");
    }
}

#[test]
fn a_map_awaited_after_it_drew_clears_the_draw_until_it_is_back() {
    let mut r = lit();
    pending_delivery(&mut r);
    apply(&mut r);
    let (ct, normal, drawn) = (texture_word(&r, 6), texture_word(&r, 7), item_word(&r, 1));
    r.image(7, 8);
    r.st.textures.get_mut(&7).unwrap().pending = PendingVariants::ASTC;
    let calls = apply(&mut r);
    assert!(
        position(&calls, Call::Channel(ct, NORMAL, normal)) < position(&calls, Call::Free(normal))
    );
    assert!(
        calls.contains(&Call::Channel(ct, NORMAL, NO_RID)),
        "{calls:?}"
    );
    assert!(calls.contains(&Call::Clear(drawn)), "{calls:?}");
    assert!(!calls.contains(&Call::Draw(drawn, ct)), "{calls:?}");
    r.st.textures.get_mut(&7).unwrap().pending = PendingVariants::NONE;
    assert!(apply(&mut r).contains(&Call::Draw(drawn, ct)));
}

#[test]
fn a_refused_map_upload_is_unbound_and_the_draw_waits_for_the_fallback() {
    let mut r = Receiver::new();
    pending_delivery(&mut r);
    r.image(5, 4);
    r.image(7, 4);
    let body = {
        let meta = br#"{"type":"texture-2d","format":"ASTC_4x4","width":4,"height":4,"mipmaps":false,"data_bytes":16}"#;
        let mut body = payload::GRT1_MAGIC.to_vec();
        body.extend((meta.len() as u32).to_le_bytes());
        body.extend(meta);
        body.extend(16u32.to_le_bytes());
        body.extend([0; 16]);
        body
    };
    let astc = Hash([9; 32]);
    r.st.textures.get_mut(&7).unwrap().variants = vec![TextureVariant {
        encoding: VariantEncoding::Astc,
        opacity: None,
        hash: astc,
        payload_bytes: body.len() as i64,
        format: Some("ASTC_4x4".into()),
        params: None,
    }];
    r.provided.insert(astc, body);
    canvas(&mut r, 6, Some(5), Some(7), None, PLAIN);
    item(&mut r, 1, 6);
    apply(&mut r);
    let (ct, drawn) = (texture_word(&r, 6), item_word(&r, 1));
    let handle = r.p.textures[&7].handle;
    let mut ops = OpBuf::default();
    assert_eq!(
        r.p.uploads_failed(&r.st, &[(handle, true)], &mut ops),
        [astc]
    );
    assert_eq!(decode(&ops), [Call::Clear(drawn)]);
    assert!(!r.p.canvas_channel_users.contains_key(&7));
    users_mirror_bindings(&r);
    let calls = apply(&mut r);
    let bound = position(&calls, Call::Channel(ct, NORMAL, texture_word(&r, 7)));
    assert!(bound < position(&calls, Call::Draw(drawn, ct)), "{calls:?}");
}

/// The (canvas texture, map) rows of an apply's `default_maps` statistic.
fn default_maps(stats: &Vt) -> Vec<(Id, String)> {
    let out = &stats.out;
    let key = b"default_maps";
    let Some(found) = out.windows(key.len()).position(|w| w == key) else {
        return Vec::new();
    };
    let mut at = found + key.len();
    let u32_at = |at: &mut usize| {
        let v = u32::from_le_bytes(out[*at..*at + 4].try_into().unwrap());
        *at += 4;
        v as usize
    };
    assert_eq!(out[at], crate::vt::T_ARRAY);
    at += 1;
    let mut rows = Vec::new();
    for _ in 0..u32_at(&mut at) {
        assert_eq!(out[at], crate::vt::T_DICT);
        at += 1;
        let (mut id, mut map) = (0, String::new());
        for _ in 0..u32_at(&mut at) {
            let n = u32_at(&mut at);
            at += n;
            let ty = out[at];
            at += 1;
            if ty == crate::vt::T_INT {
                id = i64::from_le_bytes(out[at..at + 8].try_into().unwrap()) as Id;
                at += 8;
            } else {
                assert_eq!(ty, crate::vt::T_STRING);
                let n = u32_at(&mut at);
                map = String::from_utf8(out[at..at + n].to_vec()).unwrap();
                at += n;
            }
        }
        rows.push((id, map));
    }
    rows
}

#[test]
fn a_map_that_loses_its_picture_to_another_kind_drops_the_old_image() {
    for kind in [TextureKind::Viewport, TextureKind::Proxy] {
        let mut r = lit();
        apply(&mut r);
        let (ct, normal) = (texture_word(&r, 6), texture_word(&r, 7));
        // The canvas texture's own version does not change.
        entry(&mut r, 7, kind);
        let (ops, stats) = r.apply_ops();
        let calls = decode(&ops);
        assert!(calls.contains(&Call::Free(normal)), "{kind:?}: {calls:?}");
        assert!(calls.contains(&Call::Channel(ct, NORMAL, NO_RID)));
        assert!(calls.contains(&Call::Draw(item_word(&r, 1), ct)));
        assert_eq!(default_maps(&stats), [(6, "normal".into())]);
        assert_eq!(apply(&mut r), []);
    }
}

#[test]
fn without_the_grant_an_image_that_turns_into_another_kind_changes_nothing() {
    for kind in [TextureKind::Viewport, TextureKind::Proxy] {
        let mut r = Receiver::with_grant(false);
        r.image(5, 4);
        canvas(&mut r, 6, Some(5), None, None, PLAIN);
        r.st.textures
            .get_mut(&6)
            .unwrap()
            .canvas
            .as_mut()
            .unwrap()
            .maps = None;
        item(&mut r, 1, 6);
        apply(&mut r);
        entry(&mut r, 5, kind);
        assert_eq!(apply(&mut r), [], "{kind:?}");
    }
}

#[test]
fn a_map_without_a_rid_takes_the_default_and_is_noted_once() {
    for kind in [TextureKind::Viewport, TextureKind::Proxy] {
        let mut r = lit();
        apply(&mut r);
        let ct = texture_word(&r, 6);
        entry(&mut r, 10, kind);
        canvas(&mut r, 6, Some(5), Some(10), Some(10), SHADING);
        let (ops, stats) = r.apply_ops();
        assert_eq!(
            bindings(&decode(&ops)),
            [
                Call::Channel(ct, DIFFUSE, texture_word(&r, 5)),
                Call::Channel(ct, NORMAL, NO_RID),
                Call::Channel(ct, SPECULAR, NO_RID),
            ]
        );
        assert_eq!(
            default_maps(&stats),
            [(6, "normal".into()), (6, "specular".into())]
        );
        assert_eq!(default_maps(&r.apply_ops().1), []);
    }
}
