//! Native uploads reuse the browser's level zero. Godot also requires all lower mip levels.

use gsw_canvas_draw_list::{
    downscale_factor, downscale_rgba8, downscale_texels_nearest, downscaled_size, mip_rgba8,
};
use half::f16;
use render_stream_core::apply::payloads::{texture_rgba16f, texture_rgba8};
use render_stream_core::payload::TexturePayload;

/// GRT1 validation has checked the source byte count and preparation has excluded block formats.
/// Keep the original payload borrowed on the common path and hold at most one reduced upload.
pub(super) fn fit<'a>(
    mut image: TexturePayload<'a>,
    limit: Option<i64>,
    bytes: &'a mut Vec<u8>,
) -> TexturePayload<'a> {
    let Some(limit) = limit.filter(|&n| image.width > n || image.height > n) else {
        return image;
    };
    let (w, h) = (image.width as u32, image.height as u32);
    let k = downscale_factor(w, h, limit as u32);
    let (width, height) = downscaled_size(w, h, k);
    let data = image.data;
    let format = image.format.as_str();
    let (format, level) = match format {
        "RGBA8" => ("RGBA8", downscale_rgba8(data, w, h, k)),
        "RGBAH" => ("RGBAH", downscale_texels_nearest(data, w, h, k, 8)),
        _ => match texture_rgba16f(format, w, h, data) {
            Some(pixels) => {
                let half = pixels.expect("validated half image").half.unwrap();
                ("RGBAH", downscale_texels_nearest(&half, w, h, k, 8))
            }
            None => {
                let Ok(pixels) = texture_rgba8(format, w, h, data) else {
                    // Unknown names retain the executor's normal invalid-format error.
                    return image;
                };
                ("RGBA8", downscale_rgba8(&pixels.rgba, w, h, k))
            }
        },
    };
    *bytes = level;
    if image.mipmaps {
        append_mips(bytes, width as usize, height as usize, format == "RGBAH");
    }
    image.format = format.into();
    image.width = width.into();
    image.height = height.into();
    image.data = bytes;
    image
}

/// Each level floors both dimensions, repeating a singleton side in the 2x2 box.
fn append_mips(bytes: &mut Vec<u8>, mut w: usize, mut h: usize, half: bool) {
    let channel = if half { 2 } else { 1 };
    let stride = 4 * channel;
    while w > 1 || h > 1 {
        let start = bytes.len() - w * h * stride;
        let (nw, nh) = ((w / 2).max(1), (h / 2).max(1));
        if !half {
            let end = bytes.len();
            bytes.resize(end + nw * nh * stride, 0);
            let (src, dst) = bytes.split_at_mut(end);
            mip_rgba8(&src[start..], w, h, dst);
            (w, h) = (nw, nh);
            continue;
        }
        bytes.reserve(nw * nh * stride);
        let right = if w > 1 { stride } else { 0 };
        let below = if h > 1 { w * stride } else { 0 };
        for y in 0..nh {
            for x in 0..nw {
                for c in 0..4 {
                    let i = start + (2 * y * w + 2 * x) * stride + c * channel;
                    let indices = [i, i + right, i + below, i + below + right];
                    let sum: f32 = indices
                        .into_iter()
                        .map(|j| f16::from_le_bytes([bytes[j], bytes[j + 1]]).to_f32())
                        .sum();
                    bytes.extend_from_slice(&f16::from_f32(sum * 0.25).to_le_bytes());
                }
            }
        }
        (w, h) = (nw, nh);
    }
}
