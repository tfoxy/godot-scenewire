//! Resource payload decoders, pure over `&[u8]`: render-stream-texture/1 (GRT1,
//! render-stream.md "Texture payload"), render-stream-mesh/1 (GRM1, render-stream.md "Mesh payload") and render-stream-shader/1 (GRP1, render-stream.md "Shader payload"). Errors carry
//! the TypeScript decoders' codes: `payload-magic`, `payload-meta`, `payload-length`,
//! `payload-size`, `payload-utf8`. render-stream-mesh3d/1 and /2 (GRG1 and GRG2,
//! render-stream.md "3D mesh payload") have no TypeScript decoder and add `payload-value` and `payload-index`.

use crate::json::Doc;
use crate::meta::{printable_ascii, Ck};
use crate::wire::Error;

mod opacity;
mod texture;
mod mesh;
mod mesh3d;
mod mesh3d_surfaces;
mod shader;

pub use opacity::{GOM1_MAGIC, OpacityError, OpacityMap, decode_opacity};
pub use texture::{
    pixel_size, float_pixel_size, expected_data_bytes, block_format, block_data_bytes,
    TexturePayload, decode_texture, decode_texture_v, TextureHeader, texture_header,
    KTX2_IDENTIFIER, Ktx2Payload, decode_ktx2, check_ktx2_shape,
};
pub use mesh::{
    ARRAY_FORMAT_COLOR, ARRAY_FORMAT_TEX_UV, ARRAY_FORMAT_BONES, ARRAY_FORMAT_WEIGHTS,
    ARRAY_FORMAT_INDEX, ARRAY_FLAG_USE_8_BONE_WEIGHTS, expected_mesh_buffer_bytes, MeshPayload,
    decode_mesh, mesh_body_bytes, decode_mesh_body,
};
pub use mesh3d::{decode_mesh3d, Mesh3dPayload};
pub use mesh3d_surfaces::{decode_mesh3d_surfaces, Mesh3dSurface};
pub use shader::{ShaderPayload, decode_shader};

pub const GRT1_MAGIC: [u8; 8] = [0x47, 0x52, 0x54, 0x31, 0x0d, 0x0a, 0x1a, 0x0a];
pub const GRG1_MAGIC: [u8; 8] = [0x47, 0x52, 0x47, 0x31, 0x0d, 0x0a, 0x1a, 0x0a];
pub const GRG2_MAGIC: [u8; 8] = [0x47, 0x52, 0x47, 0x32, 0x0d, 0x0a, 0x1a, 0x0a];
pub const GRM1_MAGIC: [u8; 8] = [0x47, 0x52, 0x4d, 0x31, 0x0d, 0x0a, 0x1a, 0x0a];
pub const GRP1_MAGIC: [u8; 8] = [0x47, 0x52, 0x50, 0x31, 0x0d, 0x0a, 0x1a, 0x0a];

fn err(code: &'static str, detail: impl Into<String>) -> Error {
    Error::new(code, detail)
}

/// Parses a payload meta: printable ASCII, JSON, then `check` (which reports `payload-meta` for a
/// schema failure), then canonical form.
fn payload_meta<T>(
    meta: &[u8],
    check: impl FnOnce(&mut Ck, crate::json::Value) -> Option<T>,
) -> Result<T, Error> {
    if !printable_ascii(meta) {
        return Err(err(
            "payload-meta",
            "meta contains a non-printable-ASCII byte",
        ));
    }
    let doc = Doc::parse(meta).map_err(|_| err("payload-meta", "meta is not valid JSON"))?;
    let mut ck = Ck::new(&doc, 0);
    let out = check(&mut ck, doc.root()).ok_or_else(|| {
        err(
            "payload-meta",
            "meta has the wrong keys or an invalid field",
        )
    })?;
    if ck.dups || !doc.lexically_canonical() {
        return Err(err("payload-meta", "meta is not canonical JSON"));
    }
    Ok(out)
}

/// The payload format a resource record's payload claims by its magic, as the validator tells them
/// apart at `version` (GOM1 from /20, KTX2 from /9, GRP1 from /5, GRM1 from /4;
/// anything else is read as GRT1).
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub enum PayloadKind {
    Texture,
    Mesh,
    Shader,
    /// /9 only: a `render-stream-texture/ktx2` payload, a delivery variant (never drawn directly).
    Ktx2,
    /// /20: a level-0 opacity proof, never a drawable texture.
    OpacityMap,
}

pub fn payload_kind(bytes: &[u8], _version: u8) -> PayloadKind {
    classify_payload(bytes)
}

pub(crate) fn classify_payload(bytes: &[u8]) -> PayloadKind {
    let head = bytes.get(..8);
    if head == Some(&GOM1_MAGIC[..]) {
        PayloadKind::OpacityMap
    } else if bytes.get(..12) == Some(&KTX2_IDENTIFIER[..]) {
        PayloadKind::Ktx2
    } else if head == Some(&GRP1_MAGIC[..]) {
        PayloadKind::Shader
    } else if head == Some(&GRM1_MAGIC[..]) {
        PayloadKind::Mesh
    } else {
        PayloadKind::Texture
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn block_sizes_follow_godots_dst_image_size() {
        // Godot's _get_dst_image_size, by hand: the same values the TypeScript self-test pins.
        assert_eq!(block_data_bytes("DXT1", 4, 4, false), Some(8));
        assert_eq!(block_data_bytes("DXT5", 16, 16, true), Some(368));
        assert_eq!(block_data_bytes("ASTC_8x8", 16, 16, true), Some(128));
        assert_eq!(block_data_bytes("ETC2_RGB8", 5, 5, false), Some(32));
        assert_eq!(block_data_bytes("RGTC_R", 1, 1, true), Some(8));
        assert_eq!(block_data_bytes("RGBA8", 4, 4, false), None);
        // Block formats are sized from /9 only.
        assert_eq!(expected_data_bytes("DXT5", 4, 4, false), Some(16));
        // A product past u128 must not wrap to 0, which an empty body would match.
        assert_eq!(expected_data_bytes("RGBAF", 1 << 62, 1 << 62, false), Some(u128::MAX));
    }

    #[test]
    fn a_ktx2_header_is_checked_field_by_field() {
        // The committed UASTC + Zstandard file Godot's editor binary wrote.
        let good = include_bytes!("../../protocol/golden-24/inputs/ktx2-16x16-mips.ktx2");
        let k = decode_ktx2(good).unwrap();
        assert_eq!((k.width, k.height, k.levels, k.uastc), (16, 16, 5, true));
        assert!(check_ktx2_shape(&k, "uastc", 16, 16, true).is_ok());
        assert_eq!(check_ktx2_shape(&k, "etc1s", 16, 16, true).unwrap_err().code, "ktx2-shape");
        assert_eq!(check_ktx2_shape(&k, "uastc", 16, 16, false).unwrap_err().code, "ktx2-shape");
        assert_eq!(check_ktx2_shape(&k, "uastc", 8, 8, true).unwrap_err().code, "ktx2-shape");
        let mut bad = good.to_vec();
        bad[12] = 37; // vkFormat
        assert_eq!(decode_ktx2(&bad).unwrap_err().code, "ktx2-header");
        assert_eq!(decode_ktx2(&good[..60]).unwrap_err().code, "ktx2-header");
        let mut srgb = good.to_vec();
        let dfd = u32::from_le_bytes(srgb[48..52].try_into().unwrap()) as usize;
        srgb[dfd + 14] = 2; // transfer: sRGB
        assert_eq!(decode_ktx2(&srgb).unwrap_err().code, "ktx2-header");
        assert_eq!(payload_kind(good, 24), PayloadKind::Ktx2);
    }
}

#[cfg(test)]
mod opacity_tests {
    use super::*;
    use gsw_canvas_draw_list::opacity::Opacity;

    fn encode(w: u32, h: u32, cell: u8, rgba: &[u8]) -> Vec<u8> {
        let bw = w.div_ceil(32);
        let n = bw * h.div_ceil(32);
        let mut classes = vec![0; n.div_ceil(4) as usize];
        let mut masks = Vec::new();
        let side = 32 >> cell;
        for i in 0..n {
            let x0 = i % bw * 32;
            let y0 = i / bw * 32;
            let alpha = |x, y| rgba[4 * (y * w + x) as usize + 3];
            let values = (y0..(y0 + 32).min(h)).flat_map(|y|
                (x0..(x0 + 32).min(w)).map(move |x| alpha(x, y)));
            let class = if values.clone().all(|a| a == 255) { 1 }
                else if values.clone().all(|a| a == 0) { 2 } else { 3 };
            classes[i as usize / 4] |= class << (2 * (i % 4));
            if class == 3 {
                let mut mask = vec![0u8; (side * side) as usize / 8];
                for cy in 0..side {
                    for cx in 0..side {
                        let x = x0 + (cx << cell);
                        let y = y0 + (cy << cell);
                        if x < w && y < h && (y..(y + (1 << cell)).min(h)).all(|ty|
                            (x..(x + (1 << cell)).min(w)).all(|tx| alpha(tx, ty) == 255))
                        {
                            let bit = (cy * side + cx) as usize;
                            mask[bit / 8] |= 1 << (bit % 8);
                        }
                    }
                }
                masks.extend(mask);
            }
        }
        let mut bytes = GOM1_MAGIC.to_vec();
        bytes.extend(w.to_le_bytes());
        bytes.extend(h.to_le_bytes());
        bytes.extend([cell, 0]);
        bytes.extend(classes);
        bytes.extend(masks);
        bytes
    }

    fn table(bytes: &[u8]) -> Opacity {
        let map = decode_opacity(bytes).unwrap();
        Opacity::from_cell_map(map.width, map.height, map.cell_log2, map.classes, map.masks)
    }

    #[test]
    fn random_rgba_round_trip_matches_brute_force_cell_regions() {
        let (w, h) = (67u32, 71u32);
        let mut seed = 0x12345678u32;
        let mut next = || { seed ^= seed << 13; seed ^= seed >> 17; seed ^= seed << 5; seed };
        let mut rgba = vec![0; (4 * w * h) as usize];
        for pixel in rgba.chunks_exact_mut(4) {
            let r = next();
            pixel.copy_from_slice(&r.to_le_bytes());
            pixel[3] = if r % 97 == 0 { 254 } else { 255 };
        }
        for cell in 0..=3 {
            let bytes = encode(w, h, cell, &rgba);
            let o = table(&bytes);
            let bit = |x: u32, y: u32| {
                let x0 = x >> cell << cell;
                let y0 = y >> cell << cell;
                (y0..(y0 + (1 << cell)).min(h)).all(|ty|
                    (x0..(x0 + (1 << cell)).min(w)).all(|tx|
                        rgba[4 * (ty * w + tx) as usize + 3] == 255))
            };
            let mut any = false;
            let mut all = true;
            for y in 0..h {
                for x in 0..w {
                    let proven = bit(x, y);
                    assert_eq!(o.texel(x as i64, y as i64), proven);
                    any |= proven;
                    all &= proven;
                }
            }
            assert_eq!(o.any(), any);
            assert_eq!(o.all(), all);
            assert!(o.nonzero().is_none());
            for _ in 0..500 {
                let (xa, xb, ya, yb) = (next() % w, next() % w, next() % h, next() % h);
                let (x0, x1, y0, y1) = (xa.min(xb), xa.max(xb), ya.min(yb), ya.max(yb));
                let want = (y0..=y1).all(|y| (x0..=x1).all(|x| bit(x, y)));
                assert_eq!(o.region(x0 as i64, y0 as i64, x1 as i64, y1 as i64), want);
            }
            assert!(!o.region(-1, 0, 0, 0));
            assert!(!o.region(0, 0, w as i64, h as i64));
        }
    }

    #[test]
    #[ignore = "requires GRC_OPACITY_TOOL pointing to capture/build/rs_opacity_test"]
    fn capture_map_round_trip_matches_brute_force_cells() {
        let tool = std::env::var_os("GRC_OPACITY_TOOL").expect("GRC_OPACITY_TOOL");
        let path = std::env::temp_dir().join(format!("gom1-capture-{}.bin", std::process::id()));
        let status = std::process::Command::new(tool).arg("--write").arg(&path).status().unwrap();
        assert!(status.success());
        let bytes = std::fs::read(&path).unwrap();
        std::fs::remove_file(path).unwrap();
        let map = decode_opacity(&bytes).unwrap();
        assert_eq!((map.width, map.height, map.cell_log2, map.flags), (67, 71, 2, 0));
        let o = table(&bytes);
        let (w, h) = (67u32, 71u32);
        let mut seed = 0x12345678u32;
        let alpha: Vec<u8> = (0..w * h).map(|_| {
            seed ^= seed << 13; seed ^= seed >> 17; seed ^= seed << 5;
            if seed % 97 == 0 { 254 } else { 255 }
        }).collect();
        let proven = |x: u32, y: u32| {
            let (x0, y0) = (x / 4 * 4, y / 4 * 4);
            (y0..(y0 + 4).min(h)).all(|ty|
                (x0..(x0 + 4).min(w)).all(|tx| alpha[(ty * w + tx) as usize] == 255))
        };
        for y in 0..h { for x in 0..w {
            assert_eq!(o.texel(x as i64, y as i64), proven(x, y), "texel {x},{y}");
            let (x1, y1) = ((x + 5).min(w - 1), (y + 7).min(h - 1));
            let want = (y..=y1).all(|ty| (x..=x1).all(|tx| proven(tx, ty)));
            assert_eq!(o.region(x as i64, y as i64, x1 as i64, y1 as i64), want);
        }}
        assert!(!o.all());
        assert!(o.any());
    }

    #[test]
    fn alpha_254_makes_its_entire_cell_unproven() {
        for cell in 0..=3 {
            let (w, h) = (35u32, 37u32);
            let mut rgba = vec![255; (4 * w * h) as usize];
            rgba[4 * (33 * w + 33) as usize + 3] = 254;
            let bytes = encode(w, h, cell, &rgba);
            let o = table(&bytes);
            let start = 33 >> cell << cell;
            for y in start..(start + (1 << cell)).min(h) {
                for x in start..(start + (1 << cell)).min(w) {
                    assert!(!o.texel(x as i64, y as i64));
                    assert!(!o.region(0, 0, x as i64, y as i64));
                }
            }
            assert!(o.region(0, 0, 31, 31));
            assert!(!o.all());
            assert!(o.any());
        }
    }

    #[test]
    fn whole_flags_and_typed_errors() {
        let good = include_bytes!("../../protocol/golden-24/sha256/5abd2cefb9f1d2ddd8953685784baa825074975933883052c6e71f54b2e15ca4.gom1");
        assert_eq!(decode_opacity(good).unwrap().flags, 1);
        assert_eq!(decode_opacity(&good[..7]), Err(OpacityError::Magic));
        assert_eq!(decode_opacity(&good[..17]), Err(OpacityError::Length));
        assert_eq!(payload_kind(good, 24), PayloadKind::OpacityMap);
    }
}
