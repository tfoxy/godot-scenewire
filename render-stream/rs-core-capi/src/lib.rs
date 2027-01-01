//! `rs-core-capi`: the C ABI over `render-stream-core` for the Godot receiver's GDExtension
//! adapter. `receiver/ext/rs_core_ext.cpp` (C++ over the raw
//! `gdextension_interface.h`, no godot-cpp) links this staticlib, registers the `RsCore` class, hands
//! PackedByteArrays in, turns the Variant trees (`vt.rs`) into Variants and executes the
//! RenderingServer call stream (`ops.rs`) as ptrcalls. GDScript keeps configuration, I/O,
//! evidence and shots.
//!
//! The WebTransport client has a handle of its own ([`wt`], the `RsWebTransport` class), and so
//! does the audio track ([`audio`]).
//!
//! Every other function takes the handle `rsc_new()` returned. Answers land in three per-handle buffers
//! the shim reads right after the call: `rsc_vt` (a Variant tree), `rsc_text` (bytes) and
//! `rsc_ops_words`/`rsc_ops_arena` (RenderingServer calls). A panic is caught at this boundary and
//! reported as an `internal` error; the handle is unusable afterwards.
//!
//! The declarations are mirrored by hand in `receiver/ext/rs_core_capi.h`.

pub mod ablation;
pub mod audio;
pub mod core;
pub mod mm;
pub mod ops;
pub mod plan;
pub mod skip_readers;
pub mod vt;
mod world;
#[cfg(test)]
mod static_background_tests;
pub mod wt;

use crate::core::Core;
use std::panic::{catch_unwind, AssertUnwindSafe};

/// The C handle.
pub struct RsCore {
    core: Core,
    poisoned: bool,
}

unsafe fn bytes<'a>(ptr: *const u8, len: usize) -> &'a [u8] {
    if len == 0 || ptr.is_null() {
        &[]
    } else {
        std::slice::from_raw_parts(ptr, len)
    }
}

unsafe fn text<'a>(ptr: *const u8, len: usize) -> &'a str {
    std::str::from_utf8(bytes(ptr, len)).unwrap_or("")
}

/// Runs `f` on the core, catching a panic: returns `fallback` (and the error text in `text`) then.
fn guard<T>(h: *mut RsCore, fallback: T, f: impl FnOnce(&mut Core) -> T) -> T {
    let h = unsafe { &mut *h };
    if h.poisoned {
        h.core.text = b"internal: the core panicked earlier".to_vec();
        return fallback;
    }
    match catch_unwind(AssertUnwindSafe(|| f(&mut h.core))) {
        Ok(v) => v,
        Err(e) => {
            h.poisoned = true;
            let msg = e
                .downcast_ref::<&str>()
                .map(|s| s.to_string())
                .or_else(|| e.downcast_ref::<String>().cloned())
                .unwrap_or_else(|| "panic".into());
            h.core.text = format!("internal: {msg}").into_bytes();
            fallback
        }
    }
}

#[no_mangle]
pub extern "C" fn rsc_new() -> *mut RsCore {
    Box::into_raw(Box::new(RsCore {
        core: Core::new(),
        poisoned: false,
    }))
}

/// # Safety
/// `h` came from `rsc_new()` and is not used afterwards.
#[no_mangle]
pub unsafe extern "C" fn rsc_free(h: *mut RsCore) {
    if !h.is_null() {
        drop(Box::from_raw(h));
    }
}

/// The base opcode count (ops.rs `OP_COUNT`), checked against the shim's at load.
#[no_mangle]
pub extern "C" fn rsc_op_count() -> u32 {
    ops::OP_COUNT
}

/// # Safety
/// `name` points to `len` bytes.
#[no_mangle]
pub unsafe extern "C" fn rsc_set_sabotage(h: *mut RsCore, name: *const u8, len: usize) {
    let name = text(name, len).to_string();
    guard(h, (), |c| c.set_sabotage(&name));
}

/// Configure the native coverage optimization. Unknown options leave the setting unchanged.
/// # Safety
/// `name` points to `len` UTF-8 bytes. Configure before the first session.
#[no_mangle]
pub unsafe extern "C" fn rsc_set_hsr(h: *mut RsCore, name: *const u8, len: usize) -> i32 {
    let name = text(name, len);
    guard(h, 0, |c| i32::from(c.planner.configure_hsr(name)))
}

#[no_mangle]
pub extern "C" fn rsc_set_full_scan(h: *mut RsCore, on: i32) {
    guard(h, (), |c| c.planner.full_scan = on != 0);
}

/// Change GPU particle playback on the next apply, independently of shader time.
#[no_mangle]
pub extern "C" fn rsc_set_static_particles(h: *mut RsCore, on: i32) -> i32 {
    guard(h, 0, |c| {
        c.planner.static_particles = on != 0;
        1
    })
}

/// Opt in before the session. Execute the returned operations even when switching off.
#[no_mangle]
pub extern "C" fn rsc_set_static_background(h: *mut RsCore, on: i32) -> i32 {
    guard(h, 0, |c| i32::from(c.set_static_background(on != 0)))
}

/// Report the most recent BackgroundBake after drawing. Only a matching
/// ticket replaces the operation buffer, including on failure (restore live).
#[no_mangle]
pub extern "C" fn rsc_background_drawn(h: *mut RsCore, ticket: u64, success: i32) -> i32 {
    guard(h, 0, |c| i32::from(c.planner.report_background(ticket, success != 0, &mut c.ops)))
}

/// Off the apply path. Returns the cache diagnostics in rsc_text.
#[no_mangle]
pub extern "C" fn rsc_static_background_stats(h: *mut RsCore) -> i32 {
    guard(h, 0, |c| {
        let Some(bg) = &c.planner.background else { return 0 };
        c.text = bg.stats().into_bytes();
        1
    })
}

/// Size-versioned C policy. Missing complete fields are off; unknown trailing bytes are ignored.
/// shader_time: 0 Live, 1 Pinned, 2 Quantised. damage: 0 Off, 1 Static, 2 Stepped.
#[repr(C)]
pub struct RscPolicy {
    pub shader_time: u32,
    pub shader_time_hz: u32,
    pub damage: u32,
}

/// Replace the policy. Returns 1 on success, 0 with an error in text (policy unchanged).
/// A null pointer with size zero resets to defaults. hz=0 means Live.
/// # Safety
/// `policy` addresses at least `struct_size` readable bytes, or is null with size zero.
#[no_mangle]
pub unsafe extern "C" fn rsc_set_policy(
    h: *mut RsCore,
    policy: *const RscPolicy,
    struct_size: u32,
) -> i32 {
    use render_stream_core::apply::{DamagePreset, RenderPolicy, ShaderTime};
    guard(h, 0, |c| {
        if policy.is_null() && struct_size != 0 {
            c.text = b"policy: null pointer with nonzero size".to_vec();
            return 0;
        }
        let field = |offset: usize| -> u32 {
            if struct_size as usize >= offset + 4 {
                std::ptr::read_unaligned((policy as *const u8).add(offset).cast::<u32>())
            } else {
                0
            }
        };
        let shader_time = match field(0) {
            0 => ShaderTime::Live,
            1 => ShaderTime::Pinned,
            2 => match u16::try_from(field(4)) {
                Ok(0) => ShaderTime::Live,
                Ok(hz) => ShaderTime::Quantised { hz },
                Err(_) => {
                    c.text = b"policy: hz exceeds u16".to_vec();
                    return 0;
                }
            },
            _ => {
                c.text = b"policy: unknown shader_time".to_vec();
                return 0;
            }
        };
        let damage = match field(8) {
            0 => DamagePreset::Off,
            1 => DamagePreset::Static,
            2 => DamagePreset::Stepped,
            _ => {
                c.text = b"policy: unknown damage".to_vec();
                return 0;
            }
        };
        if shader_time != c.planner.policy.shader_time {
            c.planner.pinned_shader_time = None;
        }
        c.planner.policy = RenderPolicy {
            shader_time,
            damage,
            caps: 0,
        };
        1
    })
}

/// The Godot RenderingServer executor supports shader TIME only, with no optional annotations.
#[no_mangle]
pub extern "C" fn rsc_policy_caps(h: *mut RsCore) -> u32 {
    guard(h, 0, |_| 0)
}

/// The session record at `offset` of `data`, with wire version 24:
/// returns 4 (session) or 0 (error); vt holds the accept_record()-shaped Dictionary either way.
///
/// # Safety
/// `data` points to `len` bytes.
#[no_mangle]
pub unsafe extern "C" fn rsc_session(
    h: *mut RsCore,
    data: *const u8,
    len: usize,
    offset: usize,
    version: u32,
) -> i32 {
    let data = bytes(data, len);
    let version = u8::try_from(version).unwrap_or(0);
    guard(h, 0, |c| c.session(data, offset, version))
}

/// the delivery preferences (`texture_encodings`,
/// `gpu_formats`). 1, or 0 with the error in text.
///
/// # Safety
/// Each pointer points to its `len` bytes of UTF-8.
#[no_mangle]
pub unsafe extern "C" fn rsc_set_delivery(
    h: *mut RsCore,
    encodings: *const u8,
    encodings_len: usize,
    gpu_formats: *const u8,
    gpu_formats_len: usize,
) -> i32 {
    let encodings = text(encodings, encodings_len);
    let gpu_formats = text(gpu_formats, gpu_formats_len);
    guard(h, 0, |c| i32::from(c.set_delivery(encodings, gpu_formats)))
}

/// `keep` (0, the default) or `upgrade` (1) for a variant
/// that appears at an equal version.
#[no_mangle]
pub extern "C" fn rsc_set_variant_upgrade(h: *mut RsCore, on: i32) {
    guard(h, (), |c| c.planner.delivery.upgrade = on != 0);
}

/// PFB: the receiver renders with gl_compatibility, which
/// uploads a particles material's colour uniforms as given: when the session's host linearizes them
/// (RendererRD), the planner converts a particles material's `color` parameters before
/// `material_set_param`.
#[no_mangle]
pub extern "C" fn rsc_set_gl_compatibility(h: *mut RsCore, on: i32) {
    guard(h, (), |c| c.planner.gl_compatibility = on != 0);
}

/// WebGL's BC alignment rule (`on`: skips
/// BC `block` variants, and `uastc` variants while a BC family is stated, of a texture whose level
/// 0 is not 4-aligned). The web export sets it; the native receiver never does.
#[no_mangle]
pub extern "C" fn rsc_set_bc_aligned_only(h: *mut RsCore, on: i32) {
    guard(h, (), |c| c.planner.delivery.bc_aligned_only = on != 0);
}

/// The renderer's largest texture side (0: unknown). No compressed texture over it is chosen,
/// whatever the hello states.
#[no_mangle]
pub extern "C" fn rsc_set_max_texture_side(h: *mut RsCore, side: i64) {
    guard(h, (), |c| c.planner.delivery.max_texture_side = (side > 0).then_some(side));
}

/// the receiver could not transcode the variant whose hash is
/// the `hlen` hex bytes at `hash`; D3 skips it from now on. 1, or 0 for a malformed hash.
///
/// # Safety
/// `hash` points to `hlen` bytes of UTF-8.
#[no_mangle]
pub unsafe extern "C" fn rsc_refuse_variant(h: *mut RsCore, hash: *const u8, hlen: usize) -> i32 {
    let hash = text(hash, hlen).to_string();
    guard(h, 0, |c| i32::from(c.refuse_variant(&hash)))
}

/// Whether the `len` payload bytes at `data` can be uploaded as the compressed variant whose hash
/// is the `hlen` hex bytes at `hash`. 0 means the caller refuses the variant.
///
/// # Safety
/// `hash` points to `hlen` bytes of UTF-8 and `data` to `len` bytes (or is null with `len` 0).
#[no_mangle]
pub unsafe extern "C" fn rsc_check_variant(
    h: *mut RsCore,
    hash: *const u8,
    hlen: usize,
    data: *const u8,
    len: usize,
) -> i32 {
    let hash = text(hash, hlen).to_string();
    let bytes: &[u8] = if data.is_null() || len == 0 {
        &[]
    } else {
        std::slice::from_raw_parts(data, len)
    };
    guard(h, 0, |c| i32::from(c.check_variant(&hash, bytes)))
}

/// Godot refused `n` uploads of the last apply. Each word is a texture handle, with bit 31 set when
/// it was left with no RID. The ops that stop drawing from them follow, and the text is the refused
/// hashes, comma-separated.
///
/// # Safety
/// `words` points to `n` words.
#[no_mangle]
pub unsafe extern "C" fn rsc_uploads_failed(h: *mut RsCore, words: *const u32, n: usize) {
    let failed: Vec<(u32, bool)> = std::slice::from_raw_parts(words, n)
        .iter()
        .map(|w| (w & !(1 << 31), w >> 31 != 0))
        .collect();
    guard(h, (), |c| c.uploads_failed(&failed));
}

/// G8ku: the lowercase hex SHA-256 of `len` bytes at `data` into the 64 bytes at `out` (the
/// executor's `transcode-oracle` log of the blocks it uploaded).
///
/// # Safety
/// `data` points to `len` bytes (or is null with `len` 0); `out` points to 64 writable bytes.
#[no_mangle]
pub unsafe extern "C" fn rsc_sha256_hex(data: *const u8, len: usize, out: *mut u8) {
    if out.is_null() {
        return;
    }
    let bytes: &[u8] = if data.is_null() || len == 0 {
        &[]
    } else {
        std::slice::from_raw_parts(data, len)
    };
    let hex = render_stream_core::wire::sha256(bytes).to_hex();
    std::ptr::copy_nonoverlapping(hex.as_ptr(), out, 64.min(hex.len()));
}

/// G7o2 (D31): whether the next session defers the per-record digest (receiver.gd: the web
/// export's file mode).
#[no_mangle]
pub extern "C" fn rsc_set_digest_deferred(h: *mut RsCore, on: i32) {
    guard(h, (), |c| {
        c.set_digest_policy(if on != 0 { 1 } else { 0 });
    });
}

/// Replace apply upload evidence arrays with counts. Rendering operations are unchanged.
/// `uploads` and `mesh_uploads` count all rows; `upload_count` excludes texture placeholders.
#[no_mangle]
pub extern "C" fn rsc_set_summary_uploads(h: *mut RsCore, on: i32) {
    guard(h, (), |c| c.planner.summary_uploads = on != 0);
}

/// Disable shader source for the lifetime of a fresh receiver.
#[no_mangle]
pub extern "C" fn rsc_enable_parameters_only(h: *mut RsCore) -> i32 {
    guard(h, 0, |c| i32::from(c.enable_parameters_only()))
}

/// Take the `canvas2d` grant in the sessions that follow. The arguments are the receiver
/// viewport's canvas cull mask and 2D snap flags, which rsc_dispose puts back. `taken_instance` is
/// the highest `n` of the project's own global names `gsw_g<n>_...`, or 0: the private names stay
/// above it.
#[no_mangle]
pub extern "C" fn rsc_enable_canvas2d(
    h: *mut RsCore,
    canvas_cull_mask: u32,
    snap_transforms: bool,
    snap_vertices: bool,
    taken_instance: u64,
) {
    let found = plan::FoundRootView {
        canvas_cull_mask,
        snap_2d: [snap_transforms, snap_vertices],
    };
    guard(h, (), |c| c.enable_canvas2d(found, taken_instance));
}

/// Select the native rigid3d profile before accepting a session.
#[no_mangle]
pub extern "C" fn rsc_enable_rigid3d(h: *mut RsCore) -> i32 {
    guard(h, 0, |c| i32::from(c.enable_rigid3d()))
}

/// [`rsc_enable_rigid3d`] for version 3, whose world names meshes and textures, and which also draws
/// while resources are missing. One version for the receiver's life: 0 after the other was selected.
#[no_mangle]
pub extern "C" fn rsc_enable_rigid3d_missing(h: *mut RsCore) -> i32 {
    guard(h, 0, |c| i32::from(c.enable_rigid3d_missing()))
}

/// rigid3d 3: the newest accepted world as it is drawn with the resources held now, into vt. 1, or
/// 0 with "<code>: <detail>" in text.
#[no_mangle]
pub extern "C" fn rsc_rigid3d_drawn(h: *mut RsCore) -> i32 {
    guard(h, 0, |c| match c.rigid3d_drawn() {
        Ok(()) => 1,
        Err(e) => {
            c.text = e.into_bytes();
            0
        }
    })
}

/// rigid3d 3: the decoded arrays of the world resource `hash` (hex) into vt, once; an empty
/// Dictionary when it is not held or was already read.
///
/// # Safety
/// `hash` points to `hlen` bytes.
#[no_mangle]
pub unsafe extern "C" fn rsc_rigid3d_resource(h: *mut RsCore, hash: *const u8, hlen: usize) {
    let hash = text(hash, hlen).to_string();
    guard(h, (), |c| c.rigid3d_resource(&hash));
}

/// Return the native rigid3d picture credit after a successful submitted send.
#[no_mangle]
pub extern "C" fn rsc_rigid3d_submitted(h: *mut RsCore) {
    guard(h, (), |c| c.rigid3d_submitted());
}

/// Select the next session's digest policy (0 inline, 1 deferred, 2 never).
/// Returns 1 on success, 0 for an invalid policy, leaving the selection unchanged.
#[no_mangle]
pub extern "C" fn rsc_set_digest_policy(h: *mut RsCore, policy: i32) -> i32 {
    guard(h, 0, |c| i32::from(c.set_digest_policy(policy)))
}

/// G7o2 (D31): the record at `offset`'s SHA-256 hex into text: 1, or 0 with the error in text.
///
/// # Safety
/// `data` points to `len` bytes.
#[no_mangle]
pub unsafe extern "C" fn rsc_record_digest(
    h: *mut RsCore,
    data: *const u8,
    len: usize,
    offset: usize,
) -> i32 {
    let data = bytes(data, len);
    guard(h, 0, |c| match c.record_digest(data, offset) {
        Ok(()) => 1,
        Err(e) => {
            c.text = e.into_bytes();
            0
        }
    })
}

/// The session's RenderingServer calls (ops).
#[no_mangle]
pub extern "C" fn rsc_begin_session(h: *mut RsCore) {
    guard(h, (), |c| c.begin_session());
}

/// One record after the session: returns 1 resource, 2 transaction, 3 end or 0 error; vt holds
/// the accept_record()-shaped Dictionary.
///
/// # Safety
/// `data` points to `len` bytes.
#[no_mangle]
pub unsafe extern "C" fn rsc_accept(
    h: *mut RsCore,
    data: *const u8,
    len: usize,
    offset: usize,
) -> i32 {
    let data = bytes(data, len);
    guard(h, 0, |c| c.accept(data, offset))
}

/// The last resource record's inline payload into text; 0 when there is none.
#[no_mangle]
pub extern "C" fn rsc_resource_payload(h: *mut RsCore) -> i32 {
    guard(h, 0, |c| c.resource_payload() as i32)
}

/// needed() into vt.
#[no_mangle]
pub extern "C" fn rsc_needed(h: *mut RsCore) {
    guard(h, (), |c| c.needed());
}

/// A payload for the next apply: 1 when kept, 0 with "<code>: <detail>" in text.
///
/// # Safety
/// `hash` points to `hlen` bytes, `data` to `len` bytes.
#[no_mangle]
pub unsafe extern "C" fn rsc_provide(
    h: *mut RsCore,
    hash: *const u8,
    hlen: usize,
    data: *const u8,
    len: usize,
) -> i32 {
    let hash = text(hash, hlen).to_string();
    let data = bytes(data, len);
    guard(h, 0, |c| match c.provide(&hash, data) {
        Ok(()) => 1,
        Err(e) => {
            c.text = e.into_bytes();
            0
        }
    })
}

/// G7o3 (D31): a payload as it arrives, verified and decoded now and held for the apply that first
/// uses it: 1 when staged, 0 with "<code>: <detail>" in text.
///
/// # Safety
/// `hash` points to `hlen` bytes, `data` to `len` bytes.
#[no_mangle]
pub unsafe extern "C" fn rsc_stage(
    h: *mut RsCore,
    hash: *const u8,
    hlen: usize,
    data: *const u8,
    len: usize,
) -> i32 {
    let hash = text(hash, hlen).to_string();
    let data = bytes(data, len);
    guard(h, 0, |c| match c.stage(&hash, data) {
        Ok(()) => 1,
        Err(e) => {
            c.text = e.into_bytes();
            0
        }
    })
}

/// The textures that `rsc_upload` can make before the next apply (see `Planner::uploadable`), as
/// comma-separated hashes in text.
///
/// # Safety
/// `h` is a live handle.
#[no_mangle]
pub unsafe extern "C" fn rsc_uploadable(h: *mut RsCore) {
    guard(h, (), |c| c.uploadable());
}

/// One texture made before the apply that first uses it: 1 with a `Texture2dUpload` in ops.
///
/// # Safety
/// `hash` points to `hlen` bytes.
#[no_mangle]
pub unsafe extern "C" fn rsc_upload(h: *mut RsCore, hash: *const u8, hlen: usize) -> i32 {
    let hash = text(hash, hlen).to_string();
    guard(h, 0, |c| i32::from(c.upload(&hash)))
}

/// G7o3: drops a staged payload (the receiver's memory cache evicted it).
///
/// # Safety
/// `hash` points to `hlen` bytes.
#[no_mangle]
pub unsafe extern "C" fn rsc_unstage(h: *mut RsCore, hash: *const u8, hlen: usize) {
    let hash = text(hash, hlen).to_string();
    guard(h, (), |c| c.unstage(&hash));
}

/// Before the first session and after `rsc_enable_parameters_only`: draw a picture at once, without
/// what needs a missing image or mesh. Excludes `rsc_set_static_background`. 1 when it is on.
#[no_mangle]
pub extern "C" fn rsc_enable_omit_missing(h: *mut RsCore) -> i32 {
    guard(h, 0, |c| i32::from(c.enable_omit_missing()))
}

/// Instead of `rsc_provide`, for a hash `rsc_needed` named and the receiver does not have: the next
/// applies leave out what needs it. When it arrives, `rsc_needed`, `rsc_provide` and `rsc_apply`
/// draw the same state again with it. 0 when the option is off or the hash is malformed.
///
/// # Safety
/// `hash` points to `hlen` bytes.
#[no_mangle]
pub unsafe extern "C" fn rsc_mark_missing(h: *mut RsCore, hash: *const u8, hlen: usize) -> i32 {
    let hash = text(hash, hlen).to_string();
    guard(h, 0, |c| i32::from(c.mark_missing(&hash)))
}

/// 1 when the newest accepted picture names `hash` (hex), also where nothing draws it.
///
/// # Safety
/// `hash` points to `hlen` bytes.
#[no_mangle]
pub unsafe extern "C" fn rsc_names(h: *mut RsCore, hash: *const u8, hlen: usize) -> i32 {
    let hash = text(hash, hlen).to_string();
    guard(h, 0, |c| i32::from(c.names(&hash)))
}

/// A `withheld` shader's library answer: `ok` with its code, or not with the detail.
///
/// # Safety
/// `hash` points to `hlen` bytes, `body` to `blen` bytes.
#[no_mangle]
pub unsafe extern "C" fn rsc_provide_library(
    h: *mut RsCore,
    hash: *const u8,
    hlen: usize,
    ok: i32,
    body: *const u8,
    blen: usize,
) {
    let hash = text(hash, hlen).to_string();
    let body = text(body, blen).to_string();
    guard(h, (), |c| c.provide_library(&hash, ok != 0, &body));
}

/// apply_state(): 1 with ops and the stats vt, or 0 with "<code>: <detail>" in text.
#[no_mangle]
pub extern "C" fn rsc_apply(h: *mut RsCore) -> i32 {
    guard(h, 0, |c| match c.apply() {
        Ok(()) => 1,
        Err(e) => {
            c.text = e.into_bytes();
            0
        }
    })
}

/// dispose(): the frees into ops; returns how many RIDs.
#[no_mangle]
pub extern "C" fn rsc_dispose(h: *mut RsCore) -> i64 {
    guard(h, 0, |c| c.dispose())
}

/// The resolved state dump (JSON) into text.
#[no_mangle]
pub extern "C" fn rsc_state_json(h: *mut RsCore) {
    guard(h, (), |c| c.state_json());
}

/// The counters Dictionary into vt.
#[no_mangle]
pub extern "C" fn rsc_counters(h: *mut RsCore) {
    guard(h, (), |c| c.counters());
}

/// # Safety
/// `n` is writable.
#[no_mangle]
pub unsafe extern "C" fn rsc_vt(h: *mut RsCore, n: *mut usize) -> *const u8 {
    let c = &(*h).core;
    *n = c.vt.out.len();
    c.vt.out.as_ptr()
}

/// # Safety
/// `n` is writable.
#[no_mangle]
pub unsafe extern "C" fn rsc_text(h: *mut RsCore, n: *mut usize) -> *const u8 {
    let c = &(*h).core;
    *n = c.text.len();
    c.text.as_ptr()
}

/// # Safety
/// `n` is writable.
#[no_mangle]
pub unsafe extern "C" fn rsc_ops_words(h: *mut RsCore, n: *mut usize) -> *const u32 {
    let c = &(*h).core;
    *n = c.ops.words.len();
    c.ops.words.as_ptr()
}

/// # Safety
/// `n` is writable.
#[no_mangle]
pub unsafe extern "C" fn rsc_ops_arena(h: *mut RsCore, n: *mut usize) -> *const u8 {
    let c = &(*h).core;
    *n = c.ops.arena.len();
    c.ops.arena.as_ptr()
}

// ------------------------------------------------------------------------- W11t: live coding
//
// the /11 live coding's decoder (rs-core `coding`), one
// handle per connection, apart from `RsCore` so a receiver adds it without touching the core.
// The one call a receiver makes is `rsc_coding_decode` on every WebSocket message before it
// parses it (`rsc_session` / `rsc_accept`); with it, the hello offers `live_coding`
// (`zstd-base,zstd`, or `zstd` for a receiver that keeps no bases), and a -1 whose
// `rsc_coding_seq` is not 0 is answered with `resync` (reason `coding`).

/// A connection's live-coding decoder.
pub struct RscCoding {
    d: render_stream_core::coding::LiveDecoder,
    text: Vec<u8>,
}

/// `offer` is the hello's `live_coding` value (empty: none was sent, every message passes
/// through); `max_bytes` the hello's `inbound_buffer_bytes`.
///
/// # Safety
/// `offer` points to `len` bytes.
#[no_mangle]
pub unsafe extern "C" fn rsc_coding_new(
    offer: *const u8,
    len: usize,
    max_bytes: u64,
) -> *mut RscCoding {
    let keep = text(offer, len).split(',').any(|t| t == "zstd-base");
    Box::into_raw(Box::new(RscCoding {
        d: render_stream_core::coding::LiveDecoder::new(keep, max_bytes),
        text: Vec::new(),
    }))
}

/// # Safety
/// `h` came from `rsc_coding_new` and is not used afterwards.
#[no_mangle]
pub unsafe extern "C" fn rsc_coding_free(h: *mut RscCoding) {
    if !h.is_null() {
        drop(Box::from_raw(h));
    }
}

/// Decodes one WebSocket message. Returns 1 (decoded: `*out`/`*out_len` is the uncoded message,
/// valid until the next call on `h`), 2 (an uncoded connection: the message is its own bytes,
/// `*out` = `data`), 0 (a based transaction skipped while a resync is pending: drop it, no ack) or
/// -1 (`rsc_coding_error`, code `coding`; resync `rsc_coding_seq` when it is not 0, else fail).
///
/// # Safety
/// `data` points to `len` bytes; `out` and `out_len` are writable.
#[no_mangle]
pub unsafe extern "C" fn rsc_coding_decode(
    h: *mut RscCoding,
    data: *const u8,
    len: usize,
    out: *mut *const u8,
    out_len: *mut usize,
) -> i32 {
    use render_stream_core::coding::Outcome;
    let c = &mut *h;
    let msg = bytes(data, len);
    *out = std::ptr::null();
    *out_len = 0;
    match catch_unwind(AssertUnwindSafe(|| c.d.decode(msg))) {
        Ok(Ok(Outcome::Decoded)) => {
            let o = c.d.output();
            *out = o.as_ptr();
            *out_len = o.len();
            1
        }
        Ok(Ok(Outcome::Plain)) => {
            *out = data;
            *out_len = len;
            2
        }
        Ok(Ok(Outcome::Skipped)) => 0,
        Ok(Err(e)) => {
            c.text = e.to_string().into_bytes();
            -1
        }
        Err(_) => {
            c.text = b"coding: the decoder panicked".to_vec();
            -1
        }
    }
}

/// The last message's envelope seq (0: not a transaction): the seq to resync after a -1.
///
/// # Safety
/// `h` came from `rsc_coding_new`.
#[no_mangle]
pub unsafe extern "C" fn rsc_coding_seq(h: *mut RscCoding) -> u64 {
    (*h).d.seq()
}

/// The last error (`coding: ...`).
///
/// # Safety
/// `n` is writable.
#[no_mangle]
pub unsafe extern "C" fn rsc_coding_error(h: *mut RscCoding, n: *mut usize) -> *const u8 {
    let c = &*h;
    *n = c.text.len();
    c.text.as_ptr()
}

/// `{"coded":..,"messages":..,"prefixed":..,"skipped":..,"errors":..,"coded_bytes":..,
/// "decoded_bytes":..,"retained":[..],"retained_bytes":..}` for the receiver's evidence.
///
/// # Safety
/// `n` is writable.
#[no_mangle]
pub unsafe extern "C" fn rsc_coding_stats(h: *mut RscCoding, n: *mut usize) -> *const u8 {
    let c = &mut *h;
    let s = c.d.stats;
    let coded = match c.d.coded() {
        None => "null",
        Some(true) => "true",
        Some(false) => "false",
    };
    c.text = format!(
        "{{\"coded\":{coded},\"messages\":{},\"prefixed\":{},\"skipped\":{},\"errors\":{},\"coded_bytes\":{},\"decoded_bytes\":{},\"retained\":{:?},\"retained_bytes\":{}}}",
        s.messages, s.prefixed, s.skipped, s.errors, s.coded_bytes, s.decoded_bytes,
        c.d.retained(), c.d.retained_bytes()
    )
    .into_bytes();
    *n = c.text.len();
    c.text.as_ptr()
}

// ------------------------------------------------------------------- W11d: the /11 receiver API
//
// the native receiver's (and the web export's) calls into
// W11c's rs-core receiver API. The core ingests each transaction's dynamic bodies and runs the
// retention rule inside `rsc_accept` and `rsc_apply`; the receiver drains the hashes the rule
// dropped (`rsc_take_released`) after each, asks `rsc_check_fetch` before every origin fetch,
// and calls `rsc_transport_skip` after a `coding` error it resyncs.

/// The hashes the retention rule dropped since the last call into vt (an Array of hex Strings);
/// the receiver's cache forgets each.
#[no_mangle]
pub extern "C" fn rsc_take_released(h: *mut RsCore) {
    guard(h, (), |c| c.take_released());
}

/// `inline-fetch-zero`: 1 when `hash` may be fetched from the origin now, 0 with
/// "inline-fetch-zero: <detail>" in text.
///
/// # Safety
/// `hash` points to `hlen` bytes.
#[no_mangle]
pub unsafe extern "C" fn rsc_check_fetch(h: *mut RsCore, hash: *const u8, hlen: usize) -> i32 {
    let hash = text(hash, hlen).to_string();
    guard(h, 0, |c| match c.check_fetch(&hash) {
        Ok(()) => 1,
        Err(e) => {
            c.text = e.into_bytes();
            0
        }
    })
}

/// The selected hinted payload as JSON in text (empty if unavailable).
///
/// # Safety
/// `hash` points to `hlen` bytes.
#[no_mangle]
pub unsafe extern "C" fn rsc_hint_select(h: *mut RsCore, hash: *const u8, hlen: usize) {
    let hash = text(hash, hlen).to_string();
    guard(h, (), |c| c.hint_select(&hash));
}

/// rs-core `Validator::transport_skip`: the live coding skipped transactions (a `coding` resync).
#[no_mangle]
pub extern "C" fn rsc_transport_skip(h: *mut RsCore) {
    guard(h, (), |c| c.transport_skip());
}

/// Evidence: GSW's `dynamic_sha256` digest of the dynamic bodies held (hex) into text.
#[no_mangle]
pub extern "C" fn rsc_dynamic_sha256(h: *mut RsCore) {
    guard(h, (), |c| c.dynamic_sha256());
}

/// Replace GUI filters atomically; 1 on success, 0 with an error in text.
/// # Safety
/// Both arrays contain `n` elements; `h` is a live handle.
#[no_mangle]
pub unsafe extern "C" fn rsc_set_hit_filters(
    h: *mut RsCore,
    ids: *const u32,
    filters: *const u8,
    n: usize,
) -> i32 {
    if n > 0 && (ids.is_null() || filters.is_null()) {
        return guard(h, 0, |c| {
            c.text = b"hit-filters: null table pointer".to_vec();
            0
        });
    }
    let ids = if n == 0 {
        &[]
    } else {
        std::slice::from_raw_parts(ids, n)
    };
    let filters = bytes(filters, n);
    guard(h, 0, |c| match c.set_hit_filters(ids, filters) {
        Ok(()) => 1,
        Err(e) => {
            c.text = e.into_bytes();
            0
        }
    })
}

/// GUI tree order only; no filters means no hit (-1).
#[no_mangle]
pub extern "C" fn rsc_pick(h: *mut RsCore, x: f32, y: f32) -> i64 {
    guard(h, -1, |c| c.pick(x, y))
}

/// Map a presentation point into game space; false leaves `out` untouched.
/// # Safety
/// `out` points to three writable doubles; `h` is a live handle.
#[no_mangle]
pub unsafe extern "C" fn rsc_to_game(h: *mut RsCore, x: f32, y: f32, out: *mut f64) -> bool {
    if out.is_null() {
        return false;
    }
    guard(h, false, |c| match c.to_game(x, y) {
        Some(p) => {
            std::ptr::copy_nonoverlapping(p.as_ptr(), out, 3);
            true
        }
        None => false,
    })
}

/// Borrowed result of rsc_pick_snapshot. Lengths count elements.
#[repr(C)]
pub struct RscPickSnapshot {
    pub u32_ptr: *const u32,
    pub u32_len: usize,
    pub f32_ptr: *const f32,
    pub f32_len: usize,
    pub unchanged: bool,
}

/// Rebuild the GUI tree pick snapshot. Returns false on failure, leaving `out` untouched.
///
/// # Safety
/// `h` is a live handle and `out` points to writable storage. The buffers remain readable
/// until the next snapshot build or until the handle is freed.
#[no_mangle]
pub unsafe extern "C" fn rsc_pick_snapshot(h: *mut RsCore, out: *mut RscPickSnapshot) -> bool {
    if out.is_null() {
        return false;
    }
    guard(h, false, |c| {
        let (snapshot, unchanged) = c.pick_snapshot();
        let (words, floats) = snapshot.buffers();
        out.write(RscPickSnapshot {
            u32_ptr: words.as_ptr(),
            u32_len: words.len(),
            f32_ptr: floats.as_ptr(),
            f32_len: floats.len(),
            unchanged,
        });
        true
    })
}

// Pure client helpers share the handle's text output, like the other text-returning C calls.
fn client_call(h: *mut RsCore, operation: &str, data: *const u8, len: usize) -> i32 {
    guard(h, 0, |c| {
        let input = unsafe { bytes(data, len) };
        let result = std::str::from_utf8(input)
            .map_err(|_| "render-stream client: invalid UTF-8".to_owned())
            .and_then(|input| render_stream_core::client::call(operation, input));
        match result {
            Ok(text) => {
                c.text = text.into_bytes();
                1
            }
            Err(error) => {
                c.text = serde_json::json!({"error":error}).to_string().into_bytes();
                0
            }
        }
    })
}

/// Local retained movement. The JSON reply is in text. A positive result requests
/// execution of the local op buffer without submitting or acknowledging a picture.
/// # Safety
/// `data` contains `len` readable bytes; `h` is a live handle.
#[no_mangle]
pub unsafe extern "C" fn rsc_movement(h: *mut RsCore, data: *const u8, len: usize) -> i32 {
    guard(h, 0, |c| {
        let request = unsafe { text(data, len) };
        i32::from(c.movement_request(request))
    })
}

/// Input echo (render-stream.md "Input echo"): one JSON operation on this stream's matcher
/// (rs-core `input_echo::call`), answered in text. 1 success, 0 error.
/// # Safety
/// `data` contains `len` readable bytes; `h` is a live handle.
#[no_mangle]
pub unsafe extern "C" fn rsc_input_echo(h: *mut RsCore, data: *const u8, len: usize) -> i32 {
    guard(h, 0, |c| {
        let input = unsafe { bytes(data, len) };
        c.input_echo(input)
    })
}

/// Pure client helper: 1 success, 0 error; result (or JSON error) is in text.
/// # Safety
/// `data` contains `len` readable bytes; `h` is a live handle.
#[no_mangle]
pub unsafe extern "C" fn rsc_client_hello(h: *mut RsCore, data: *const u8, len: usize) -> i32 {
    client_call(h, "client_hello", data, len)
}

/// Pure client helper: 1 success, 0 error; result (or JSON error) is in text.
/// # Safety
/// `data` contains `len` readable bytes; `h` is a live handle.
#[no_mangle]
pub unsafe extern "C" fn rsc_resolve_descriptor(
    h: *mut RsCore,
    data: *const u8,
    len: usize,
) -> i32 {
    client_call(h, "resolve_descriptor", data, len)
}

/// Pure client helper: 1 success, 0 error; result (or JSON error) is in text.
/// # Safety
/// `data` contains `len` readable bytes; `h` is a live handle.
#[no_mangle]
pub unsafe extern "C" fn rsc_parse_host_error(h: *mut RsCore, data: *const u8, len: usize) -> i32 {
    client_call(h, "parse_host_error", data, len)
}

/// Pure client helper: 1 success, 0 error; result (or JSON error) is in text.
/// # Safety
/// `data` contains `len` readable bytes; `h` is a live handle.
#[no_mangle]
pub unsafe extern "C" fn rsc_encode_ack(h: *mut RsCore, data: *const u8, len: usize) -> i32 {
    client_call(h, "encode_ack", data, len)
}

/// Pure client helper: 1 success, 0 error; result (or JSON error) is in text.
/// # Safety
/// `data` contains `len` readable bytes; `h` is a live handle.
#[no_mangle]
pub unsafe extern "C" fn rsc_subprotocol(h: *mut RsCore, data: *const u8, len: usize) -> i32 {
    client_call(h, "subprotocol", data, len)
}

#[cfg(test)]
mod policy_tests;
