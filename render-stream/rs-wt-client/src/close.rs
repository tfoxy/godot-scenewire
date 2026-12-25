//! How a session's end is reported, the same mapping as the carrier's `close_info` (rs-net).

/// WebSocket's close-reason limit, shared by both carriers.
pub const MAX_REASON: usize = 123;

pub fn truncate_reason(s: &str) -> &str {
    let mut n = s.len().min(MAX_REASON);
    while !s.is_char_boundary(n) {
        n -= 1;
    }
    &s[..n]
}

/// The code and reason of a session this side did not end: the capsule's code (0 is 1005, a code
/// past u16 is 1002), else 1006 with the transport's error.
pub fn close_info(capsule: Option<(u32, Box<[u8]>)>, transport_error: &str) -> (u16, String) {
    match capsule {
        Some((code, reason)) => {
            let code = match code {
                0 => 1005,
                c => u16::try_from(c).unwrap_or(1002),
            };
            (code, truncate_reason(&String::from_utf8_lossy(&reason)).to_string())
        }
        None => (1006, truncate_reason(transport_error).to_string()),
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn capsule_codes_map_like_the_carrier() {
        let of = |code: u32| close_info(Some((code, Box::from(&b"why"[..]))), "unused");
        assert_eq!(of(0), (1005, "why".into()));
        assert_eq!(of(1000), (1000, "why".into()));
        assert_eq!(of(4001), (4001, "why".into()));
        assert_eq!(of(65_535), (65_535, "why".into()));
        assert_eq!(of(65_536), (1002, "why".into()));
        assert_eq!(of(u32::MAX), (1002, "why".into()));
        assert_eq!(close_info(None, "connection timed out"), (1006, "connection timed out".into()));
    }

    #[test]
    fn reasons_are_cut_at_a_character_boundary() {
        let long = "\u{e9}".repeat(100);
        let (_, reason) = close_info(Some((1000, long.as_bytes().into())), "");
        assert_eq!(reason, "\u{e9}".repeat(61));
        assert_eq!(truncate_reason("short"), "short");
    }
}
