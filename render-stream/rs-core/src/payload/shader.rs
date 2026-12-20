//! Shader source payload decoding.

use super::{err, payload_meta, GRP1_MAGIC};
use crate::wire::{le_u32, Error};

// ------------------------------------------------------------------------------------- GRP1

#[derive(Clone, Debug, PartialEq)]
pub struct ShaderPayload<'a> {
    pub code_bytes: i64,
    /// The code as `TextDecoder("utf-8", {fatal: true})` decodes it (a leading BOM is dropped).
    pub code: &'a str,
}

/// `decodeShaderPayload()`.
pub fn decode_shader(bytes: &[u8]) -> Result<ShaderPayload<'_>, Error> {
    if bytes.len() < 8 || bytes[..8] != GRP1_MAGIC {
        return Err(err(
            "payload-magic",
            "the first 8 bytes are not the GRP1 magic",
        ));
    }
    if bytes.len() < 12 {
        return Err(err(
            "payload-length",
            "the payload ends inside the meta_len prefix",
        ));
    }
    let meta_len = le_u32(bytes, 8) as usize;
    if 12 + meta_len > bytes.len() {
        return Err(err(
            "payload-length",
            "meta_len runs past the end of the payload",
        ));
    }
    let code_bytes = payload_meta(&bytes[12..12 + meta_len], |ck, v| {
        let f = ck.fields(v, &["type", "code_bytes"])?;
        if ck.string(f.at(0)) != Some(b"shader-code") {
            return None;
        }
        ck.int_ge(f.at(1), 0)
    })?;
    let at = 12 + meta_len;
    if at as u128 + code_bytes as u128 != bytes.len() as u128 {
        return Err(err(
            "payload-length",
            "the trailing bytes do not equal meta.code_bytes",
        ));
    }
    let code = std::str::from_utf8(&bytes[at..])
        .map_err(|_| err("payload-utf8", "the code bytes are not valid UTF-8"))?;
    let code = code.strip_prefix('\u{feff}').unwrap_or(code);
    Ok(ShaderPayload { code_bytes, code })
}
