//! The C interface's receiver refuses a session with the `canvas2d` grant (render-stream.md
//! "Canvas 2D") unless it is told to take it.
use render_stream_core::wire;
use rs_core_capi::core::{Core, KIND_ERROR, KIND_SESSION, KIND_TRANSACTION};
use rs_core_capi::plan::FoundRootView;
use std::collections::HashMap;

#[test]
fn a_canvas2d_session_is_refused() {
    let data = std::fs::read(concat!(
        env!("CARGO_MANIFEST_DIR"),
        "/../protocol/golden-24/canvas2d/canvas2d-small.rs24"
    ))
    .unwrap();
    let mut core = Core::default();
    assert_eq!(core.session(&data, wire::MAGIC_LEN, 24), KIND_ERROR);
    let result = String::from_utf8_lossy(&core.vt.out);
    assert!(result.contains("canvas2d-grant"), "{result}");
}

#[test]
fn an_enabled_native_core_refuses_v2_and_v3_live_and_replayed() {
    for name in ["canvas2d-input-echo", "canvas2d-small"] {
        let mut data = std::fs::read(format!(
            "{}/../protocol/golden-24/canvas2d/{name}.rs24",
            env!("CARGO_MANIFEST_DIR")
        ))
        .unwrap();
        let prefix = br#""canvas2d":{"version":"#;
        let at = data.windows(prefix.len()).position(|w| w == prefix).unwrap() + prefix.len();
        for version in [2, 3] {
            data[at] = b'0' + version;
            let mut core = Core::default();
            core.enable_canvas2d(
                FoundRootView { canvas_cull_mask: u32::MAX, snap_2d: [false, false] },
                0,
            );
            assert_eq!(core.session(&data, wire::MAGIC_LEN, 24), KIND_ERROR);
            let result = String::from_utf8_lossy(&core.vt.out);
            assert!(result.contains("canvas2d-grant"), "{name} v{version}: {result}");
        }
    }
}

/// The golden recordings replay through a receiver that takes the grant. Their marked shader
/// declares no global in its text, so it is noted rather than drawn with guessed values.
#[test]
fn an_enabled_core_replays_the_golden_globals() {
    let store: HashMap<_, _> = std::fs::read_dir(concat!(
        env!("CARGO_MANIFEST_DIR"),
        "/../protocol/golden-24/sha256"
    ))
    .unwrap()
    .map(|e| {
        let body = std::fs::read(e.unwrap().path()).unwrap();
        (wire::sha256(&body), body)
    })
    .collect();
    for name in ["canvas2d", "canvas2d-inline"] {
        let data = std::fs::read(format!(
            "{}/../protocol/golden-24/canvas2d/{name}.rs24",
            env!("CARGO_MANIFEST_DIR"),
        ))
        .unwrap();
        let mut core = Core::default();
        core.enable_canvas2d(
            FoundRootView {
                canvas_cull_mask: u32::MAX,
                snap_2d: [false, false],
            },
            0,
        );
        let mut noted = false;
        for (i, span) in wire::split_records(&data, 24).unwrap().iter().enumerate() {
            if i == 0 {
                assert_eq!(core.session(&data, span.offset, 24), KIND_SESSION, "{name}");
                core.begin_session();
                continue;
            }
            let kind = core.accept(&data, span.offset);
            assert_ne!(kind, KIND_ERROR, "{name}: record {i}");
            if kind != KIND_TRANSACTION {
                continue;
            }
            for hash in core.needed_raw().hashes {
                core.provide(&hash.to_hex(), &store[&hash]).unwrap();
            }
            core.apply()
                .unwrap_or_else(|e| panic!("{name}: record {i}: {e}"));
            let note = b"shader-global-rewrite";
            noted |= core.vt.out.windows(note.len()).any(|w| w == note);
        }
        assert!(noted, "{name}");
        core.dispose();
    }
}
