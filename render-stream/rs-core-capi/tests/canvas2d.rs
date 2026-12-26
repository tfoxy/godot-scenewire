//! The C interface's receiver takes neither the maps nor the globals of `canvas2d`
//! (render-stream.md "Canvas 2D"), so it refuses a session that carries the grant.
use render_stream_core::wire;
use rs_core_capi::core::{Core, KIND_ERROR};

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
