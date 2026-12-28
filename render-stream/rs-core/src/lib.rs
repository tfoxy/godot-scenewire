//! `render-stream-core`: one crate that decodes, validates and
//! resolves render-stream/24 recordings, keeps the retained state, and
//! lowers it through D7's applier to `gsw-canvas-draw-list`'s packed list. It depends only on that
//! list, `sha2` and a JSON parser, with no wasm-bindgen, web-sys, wgpu or Godot crate, so every
//! adapter (the browser's `rs-gsw-wasm`, later the GDExtension C ABI) links it unchanged.
//!
//! The TypeScript decoder (`scripts/lib/render-stream-2.ts`) stays the checkers' decoder and this
//! crate's cross-check: `rs-core-check goldens` and `scripts/test/self-test-rs-core.ts` hold the two
//! equal (Q14d).

#[cfg(all(
    feature = "soft-sha",
    not(any(sha2_backend = "soft", sha2_256_backend = "soft"))
))]
compile_error!("soft-sha requires RUSTFLAGS='--cfg sha2_backend=\"soft\"' with sha2 0.11");

pub mod apply;
pub mod state;

pub mod canon;
pub mod client;
pub mod coding;
pub mod delivery;
pub mod flipbooks;
pub mod goldens;
pub mod idtable;
pub mod input_echo;
pub mod item_meta;
pub mod json;
pub mod meta;
pub mod motion;
pub mod payload;
pub mod predict;
pub mod prof;
pub mod rigid3d;
pub mod shader_globals;
pub mod tweens;
pub mod validate;
pub mod wire;

#[cfg(test)]
mod carried_tests;
#[cfg(test)]
mod pm1_tests;
#[cfg(test)]
mod pm5_tests;
#[cfg(test)]
mod predict_tests;
#[cfg(test)]
mod resource_hint_tests;
#[cfg(test)]
mod viewport_tests;

#[cfg(test)]
mod preview_tests;
