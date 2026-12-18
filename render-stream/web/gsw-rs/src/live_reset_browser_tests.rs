//! Browser live session reset and context restoration tests.

use super::*;

fn fixture() -> (&'static [u8], &'static [u8]) {
    let data = include_bytes!("../../../protocol/golden-24/scene-full.rs24");
    let spans = wire::split_records(data, 24).unwrap();
    (&data[..spans[1].offset], spans[1].bytes(data))
}

fn start(g: &mut GswRs, session: &[u8]) {
    g.rx(session.len());
    g.rx[..session.len()].copy_from_slice(session);
    assert_eq!(g.live_session(session.len(), 24.0), 0, "{}", g.error());
}

fn accept(g: &mut GswRs) -> i32 {
    let (_, tx) = fixture();
    g.rx(tx.len());
    g.rx[..tx.len()].copy_from_slice(tx);
    g.live_accept(tx.len())
}

fn bodies() -> [(Hash, &'static [u8]); 2] {
    [
        include_bytes!("../../../protocol/golden-24/sha256/e65a0caf1a46175e39e501f3000016c9b56958648fda140874f93c9fcbd03fa9.grt").as_slice(),
        include_bytes!("../../../protocol/golden-24/sha256/010fa78f5252bba55d7f689e94974819078dbe444ca78233993e50f709184047.grt").as_slice(),
    ]
    .map(|body| (wire::sha256(body), body))
}

fn stage(g: &mut GswRs, hash: Hash) {
    let (_, body) = bodies().into_iter().find(|(h, _)| *h == hash).unwrap();
    stage_body(g, hash, body);
}

fn stage_body(g: &mut GswRs, hash: Hash, body: &[u8]) {
    g.alloc_payload(body.len());
    g.payload_buf[..body.len()].copy_from_slice(body);
    assert_eq!(g.stage_payload(body.len(), &hash.to_hex()), 0, "{}", g.error());
}

fn provide_needed(g: &mut GswRs) {
    for hash in g.needed.clone() {
        stage(g, hash);
        assert_eq!(g.provide_staged(), 0, "{}", g.error());
    }
}

fn apply_and_draw(g: &mut GswRs) {
    assert_eq!(g.apply(), 0, "{}", g.error());
    assert_eq!(g.draw(), 0, "{}", g.error());
}

fn receiver(canvas: web_sys::HtmlCanvasElement, release: bool) -> GswRs {
    std::panic::set_hook(Box::new(|p| web_sys::console::error_1(&p.to_string().into())));
    let mut g = GswRs::new(canvas.into(), r#"{"live_protocol":24}"#).unwrap();
    g.set_window(640, 360);
    g.set_release_uploaded(release);
    g
}

fn initial_draw(canvas: web_sys::HtmlCanvasElement, release: bool) -> GswRs {
    let mut g = receiver(canvas, release);
    start(&mut g, fixture().0);
    assert_eq!(accept(&mut g), ACCEPT_NEEDS_PAYLOADS, "{}", g.error());
    assert_eq!(g.needed.len(), bodies().len());
    provide_needed(&mut g);
    apply_and_draw(&mut g);
    assert_eq!(g.release_step(u32::MAX), 0);
    assert_eq!(g.payloads.has_pixels(&bodies()[0].0), !release);
    g
}

#[wasm_bindgen]
pub fn browser_live_presentation_reset(canvas: web_sys::HtmlCanvasElement) {
    let mut g = initial_draw(canvas.clone(), true);
    let (session, _) = fixture();
    let mut resized = session.to_vec();
    for key in [
        br#""logical_size":[640,360]"#.as_slice(),
        br#""presentation_size":[640,360]"#,
        br#""host_window_size":[640,360]"#,
    ] {
        let pos = resized.windows(key.len()).position(|s| s == key).unwrap() + key.len() - 8;
        resized[pos..pos + 7].copy_from_slice(b"800,450");
    }
    // The session also carries the host-visible size in a binary f32 block.
    let old_size = [640f32, 360.].map(f32::to_le_bytes).concat();
    let new_size = [800f32, 450.].map(f32::to_le_bytes).concat();
    let pos = resized
        .windows(old_size.len())
        .position(|s| s == old_size)
        .unwrap();
    resized[pos..pos + new_size.len()].copy_from_slice(&new_size);
    let read_canvas = |g: &mut GswRs| {
        let mut pixels = vec![0; (640 * 360 * 4) as usize];
        g.executor.as_mut().unwrap().read_canvas(&mut pixels).unwrap();
        pixels
    };
    let previous_pixels = read_canvas(&mut g);
    assert_eq!([canvas.width(), canvas.height()], [640, 360]);

    g.live_reset(true);
    g.live_reset(true); // A connection can close again before its session arrives.
    start(&mut g, &resized);
    g.set_backing_scale(0.5).unwrap();
    let revisit = g.revisit();
    let reapply = g.reapply();
    assert_eq!([canvas.width(), canvas.height()], [640, 360]);
    assert!(read_canvas(&mut g) == previous_pixels, "the old frame should still be visible");
    let accepted = accept(&mut g);
    assert!(
        g.needed.is_empty(),
        "replacement needs {} payloads after a pre-transaction revisit",
        g.needed.len()
    );
    assert_eq!(accepted, ACCEPT_TRANSACTION, "{}", g.error());
    assert_eq!([revisit, reapply], [0, 0]);
    assert_eq!(g.presentation.window, [800, 450]);
    assert!(g.presentation.typed.is_empty());
    assert_eq!(g.apply(), 0, "{}", g.error());
    assert_eq!([canvas.width(), canvas.height()], [640, 360]);
    assert!(read_canvas(&mut g) == previous_pixels, "the old frame should still be visible");
    assert_eq!(g.draw(), 0, "{}", g.error());
    assert_eq!([canvas.width(), canvas.height()], [400, 225]);
    assert_eq!(g.last_exec.texture_uploads, 0);
    assert!(g.executor.as_ref().unwrap().has_texture(1));

    g.live_reset(true);
    start(&mut g, &resized);
    assert_eq!(accept(&mut g), ACCEPT_TRANSACTION, "{}", g.error());
    assert_eq!(g.apply(), 0, "{}", g.error());
    assert_eq!(g.draw(), 0, "{}", g.error());
    assert_eq!(g.last_exec.texture_uploads, 0);

    // A cold reset must retire even the textures stashed by an earlier warm reset.
    g.live_reset(true);
    g.live_reset(false);
    let empty = include_bytes!("../../../protocol/golden-24/adoption-off.rs24");
    let spans = wire::split_records(empty, 24).unwrap();
    start(&mut g, &empty[..spans[1].offset]);
    let tx = spans[1].bytes(empty);
    g.rx(tx.len());
    g.rx[..tx.len()].copy_from_slice(tx);
    assert_eq!(g.live_accept(tx.len()), ACCEPT_TRANSACTION, "{}", g.error());
    assert_eq!(g.apply(), 0, "{}", g.error());
    assert_eq!(g.draw(), 0, "{}", g.error());
    assert!(!g.executor.as_ref().unwrap().has_texture(1));
}

#[wasm_bindgen]
pub fn browser_live_reset_pending_releases(canvas: web_sys::HtmlCanvasElement) {
    let [(old_hash, old_body), (small_hash, small_body)] = bodies();
    // The upload draw resolves one slice. Use a texture large enough to leave work queued.
    let side = 1024;
    let data_bytes = side * side * 4;
    let image_meta = format!(
        r#"{{"type":"texture-2d","format":"RGBA8","width":{side},"height":{side},"mipmaps":false,"data_bytes":{data_bytes}}}"#
    );
    let mut body = old_body[..8].to_vec();
    body.extend((image_meta.len() as u32).to_le_bytes());
    body.extend(image_meta.bytes());
    body.extend((data_bytes as u32).to_le_bytes());
    body.resize(body.len() + data_bytes, 0);
    let hash = wire::sha256(&body);

    let (session, tx) = fixture();
    let frame = wire::frame(tx, 0).unwrap();
    let tx_meta = std::str::from_utf8(frame.meta).unwrap();
    let texture = |hash: Hash, side: usize, len: usize| {
        format!(
            r#""hash":"{}","format":"RGBA8","source_format":null,"width":{side},"height":{side},"mipmaps":false,"payload_bytes":{len}"#,
            hash.to_hex()
        )
    };
    let tx_meta = tx_meta.replace(
        &texture(old_hash, 16, old_body.len()),
        &texture(hash, side, body.len()),
    );
    let blocks = &tx[frame.body..];
    let mut tx = ((4 + tx_meta.len() + blocks.len()) as u32).to_le_bytes().to_vec();
    tx.extend((tx_meta.len() as u32).to_le_bytes());
    tx.extend(tx_meta.bytes());
    tx.extend(blocks);

    let mut g = receiver(canvas, true);
    let accept = |g: &mut GswRs| {
        start(g, session);
        g.rx(tx.len());
        g.rx[..tx.len()].copy_from_slice(&tx);
        g.live_accept(tx.len())
    };
    let draw_with_upload = |g: &mut GswRs| {
        assert_eq!(accept(g), ACCEPT_NEEDS_PAYLOADS, "{}", g.error());
        for needed in g.needed.clone() {
            let bytes = if needed == hash {
                body.as_slice()
            } else {
                assert_eq!(needed, small_hash);
                small_body
            };
            stage_body(g, needed, bytes);
            assert_eq!(g.provide_staged(), 0, "{}", g.error());
        }
        apply_and_draw(g);
        assert!(g.executor.as_ref().unwrap().has_texture(1));
    };
    let pending = |g: &GswRs| {
        assert!(g.payloads.has_pixels(&hash));
        assert!(g.opacity_resolve.iter().any(|&(h, _, _)| h == hash));
    };
    draw_with_upload(&mut g);
    pending(&g);
    g.live_reset(true);
    assert_eq!(accept(&mut g), ACCEPT_TRANSACTION, "{}", g.error());
    assert!(g.needed.is_empty());
    apply_and_draw(&mut g);
    assert_eq!(g.last_exec.texture_uploads, 0);
    assert_eq!(g.release_step(u32::MAX), 0);
    assert!(
        !g.payloads.has_pixels(&hash),
        "the carried release must drop CPU pixels"
    );

    g.live_reset(false);
    draw_with_upload(&mut g);
    pending(&g);
    g.live_reset(false);
    assert!(g.opacity_resolve.is_empty());
}

#[wasm_bindgen]
pub struct BrowserLiveResetContextLoss {
    g: GswRs,
    pixels: Vec<u8>,
    released: Vec<Hash>,
}

fn target_pixels(g: &mut GswRs) -> Vec<u8> {
    let x = g.executor.as_mut().unwrap();
    let (w, h) = x.target_size().unwrap();
    let mut out = vec![0; (w * h * 4) as usize];
    x.read_target(&mut out).unwrap();
    out
}

#[wasm_bindgen]
impl BrowserLiveResetContextLoss {
    #[wasm_bindgen(constructor)]
    pub fn new(canvas: web_sys::HtmlCanvasElement, release: bool) -> Self {
        let mut g = initial_draw(canvas, release);
        let pixels = target_pixels(&mut g);
        let released = bodies()
            .into_iter()
            .map(|(h, _)| h)
            .filter(|h| !g.payloads.has_pixels(h))
            .collect();
        Self {
            g,
            pixels,
            released,
        }
    }

    pub fn reset(&mut self) {
        assert_eq!(self.g.live_reset(true), 0);
    }

    pub fn accept_replacement(&mut self) {
        start(&mut self.g, fixture().0);
        assert_eq!(accept(&mut self.g), ACCEPT_TRANSACTION, "{}", self.g.error());
        assert!(self.g.needed.is_empty());
    }

    pub fn check_restored(&mut self, after_accept: bool) {
        let g = &mut self.g;
        assert_eq!(g.prepare_executor(), 0, "{}", g.error());
        loop {
            match g.prepare_step() {
                0 => break,
                1 => {}
                code => panic!("prepare_step {code}: {}", g.error()),
            }
        }
        if after_accept {
            let wanted = g.restore_missing();
            let missing: Vec<Hash> = wanted.split(',').filter_map(Hash::from_hex).collect();
            assert_eq!(missing, self.released);
            for hash in missing {
                stage(g, hash);
                assert_eq!(g.restore_take(&hash.to_hex()), 0, "{}", g.error());
            }
        } else {
            start(g, fixture().0);
            let expected = if self.released.is_empty() {
                ACCEPT_TRANSACTION
            } else {
                ACCEPT_NEEDS_PAYLOADS
            };
            assert_eq!(accept(g), expected, "replacement accept: {}", g.error());
            assert_eq!(g.needed, self.released);
            provide_needed(g);
        }
        apply_and_draw(g);
        let actual = target_pixels(g);
        let diff = actual
            .chunks_exact(4)
            .zip(self.pixels.chunks_exact(4))
            .filter(|(a, b)| a != b)
            .count();
        assert_eq!(actual.len(), self.pixels.len());
        assert_eq!(diff, 0, "pixels changed after context restoration");
    }
}
