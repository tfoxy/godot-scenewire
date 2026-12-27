//! One resource GET on its own bidirectional stream (render-stream.md, "Out-of-band resources").

use wtransport::Connection;

use crate::ResponseBody;

pub(crate) const STREAM_RESOURCE: u8 = 0x01;
/// GETs open at once; the carrier allows this many.
pub(crate) const MAX_CONCURRENT: usize = 16;
pub(crate) const MAX_BODY_BYTES: usize = 1 << 30;
const HEAD_BYTES: usize = 7;
const ACCEPT_GZIP: u8 = 1;
const ACCEPT_ZSTD: u8 = 2;
/// Starts the error for a 200 in a coding the request did not accept; the coding's name follows.
/// The receiver recognises it (rs_resource_fetcher.gd), so the two change together.
pub(crate) const CODING_REFUSED: &str = "resource reply: coding not accepted: ";

/// The accept bits for an HTTP `Accept-Encoding` value: bit 0 gzip, bit 1 zstd. A coding with a
/// zero quality is not accepted.
pub fn accept_bits(accept_encoding: &str) -> u8 {
    let mut bits = 0;
    for item in accept_encoding.split(',') {
        let mut parts = item.split(';');
        let name = parts.next().unwrap_or("").trim().to_ascii_lowercase();
        let refused = parts.any(|p| {
            p.trim()
                .strip_prefix("q=")
                .and_then(|q| q.trim().parse::<f32>().ok())
                .is_some_and(|q| q <= 0.0)
        });
        if refused {
            continue;
        }
        match name.as_str() {
            "gzip" => bits |= ACCEPT_GZIP,
            "zstd" => bits |= ACCEPT_ZSTD,
            _ => {}
        }
    }
    bits
}

/// The request's bytes, the stream type included. It holds the token: never print it.
pub(crate) fn request(path: &str, token: &str, accept: u8) -> Result<Vec<u8>, &'static str> {
    let path_len = u16::try_from(path.len()).map_err(|_| "resource path too long")?;
    let token_len = u8::try_from(token.len()).map_err(|_| "bearer token too long")?;
    let mut v = Vec::with_capacity(5 + path.len() + token.len());
    v.push(STREAM_RESOURCE);
    v.push(accept);
    v.extend_from_slice(&path_len.to_le_bytes());
    v.extend_from_slice(path.as_bytes());
    v.push(token_len);
    v.extend_from_slice(token.as_bytes());
    Ok(v)
}

/// Sends `request` and reads the whole reply. Dropping the future stops the stream. No error text
/// carries anything of the request.
pub(crate) async fn fetch(connection: &Connection, request: &[u8]) -> Result<ResponseBody, String> {
    let (mut send, mut recv) = connection
        .open_bi()
        .await
        .map_err(|e| format!("resource stream: {e}"))?
        .await
        .map_err(|e| format!("resource stream: {e}"))?;
    send.write_all(request).await.map_err(|e| format!("resource request: {e}"))?;
    // The FIN only: wtransport's `finish` also waits for the acknowledgement.
    send.quic_stream_mut().finish().map_err(|e| format!("resource request: {e}"))?;

    let mut head = [0u8; HEAD_BYTES];
    recv.read_exact(&mut head).await.map_err(|e| format!("resource reply: {e}"))?;
    let status = u16::from_le_bytes([head[0], head[1]]);
    let coding = head[2];
    let length = u32::from_le_bytes([head[3], head[4], head[5], head[6]]) as usize;
    // The request's second byte is what it accepts.
    let accepted = match coding {
        0 => true,
        1 => request[1] & ACCEPT_GZIP != 0,
        2 => request[1] & ACCEPT_ZSTD != 0,
        _ => return Err("resource reply: unknown coding".into()),
    };
    if status != 200 {
        if coding != 0 || length != 0 {
            return Err("resource reply: error status with a body".into());
        }
    } else if !accepted {
        let name = if coding == 1 { "gzip" } else { "zstd" };
        return Err(format!("{CODING_REFUSED}{name}"));
    }
    if length > MAX_BODY_BYTES {
        return Err("resource reply: body too large".into());
    }
    let mut body = Vec::new();
    let mut chunk = vec![0u8; 64 * 1024];
    while let Some(n) = recv.read(&mut chunk).await.map_err(|e| format!("resource reply: {e}"))? {
        if n > length - body.len() {
            return Err("resource reply: body longer than declared".into());
        }
        body.extend_from_slice(&chunk[..n]);
    }
    if body.len() != length {
        return Err("resource reply: body shorter than declared".into());
    }
    Ok(ResponseBody { status, coding, body })
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn accept_bits_follow_names_and_quality() {
        assert_eq!(accept_bits(""), 0);
        assert_eq!(accept_bits("identity"), 0);
        assert_eq!(accept_bits("gzip"), 1);
        assert_eq!(accept_bits("zstd"), 2);
        assert_eq!(accept_bits("zstd, gzip"), 3);
        assert_eq!(accept_bits("GZIP;q=0.5, zstd;q=0"), 1);
        assert_eq!(accept_bits("gzip; q=0.0"), 0);
        assert_eq!(accept_bits("br, deflate"), 0);
    }

    #[test]
    fn request_layout() {
        let r = request("/resources/sha256/ab", "cd", 3).unwrap();
        let mut want = vec![0x01, 3, 20, 0];
        want.extend_from_slice(b"/resources/sha256/ab");
        want.push(2);
        want.extend_from_slice(b"cd");
        assert_eq!(r, want);
        assert_eq!(request("p", "", 0).unwrap(), vec![0x01, 0, 1, 0, b'p', 0]);
        assert!(request(&"a".repeat(70_000), "", 0).is_err());
        assert!(request("p", &"a".repeat(300), 0).is_err());
    }
}
