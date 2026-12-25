//! The live stream's framing: `u8 kind, u32le length, bytes[length]`, kind 0 binary and 1 UTF-8
//! text (render-stream.md, "WebTransport").

pub const KIND_BINARY: u8 = 0;
pub const KIND_TEXT: u8 = 1;
/// The largest message accepted from the host.
pub const MAX_MESSAGE_BYTES: usize = 64 << 20;

/// One message from the host.
#[derive(Debug, PartialEq, Eq)]
pub struct Message {
    pub text: bool,
    pub data: Vec<u8>,
}

/// A framing violation: the close code and reason this side ends the session with.
pub type Violation = (u16, &'static str);

/// A live message from this side. Texts are the only uplink kind.
pub fn frame_text(text: &str) -> Vec<u8> {
    let mut v = Vec::with_capacity(5 + text.len());
    v.push(KIND_TEXT);
    v.extend_from_slice(&(text.len() as u32).to_le_bytes());
    v.extend_from_slice(text.as_bytes());
    v
}

/// Incremental parser for any chunk boundary. A body grows as its bytes arrive; the declared
/// length alone allocates nothing.
#[derive(Default)]
pub struct Parser {
    head: [u8; 5],
    head_len: usize,
    /// Declared body length once the header is complete.
    len: Option<usize>,
    body: Vec<u8>,
}

impl Parser {
    /// Consumes from `input` no further than the header: the next message's declared length once
    /// the header is complete, `Ok(None)` when `input` is used up inside it. After an error the
    /// parser must not be used again.
    pub fn declared(&mut self, input: &mut &[u8]) -> Result<Option<usize>, Violation> {
        if self.len.is_some() {
            return Ok(self.len);
        }
        let n = (5 - self.head_len).min(input.len());
        self.head[self.head_len..self.head_len + n].copy_from_slice(&input[..n]);
        self.head_len += n;
        *input = &input[n..];
        if self.head_len < 5 {
            return Ok(None);
        }
        if !matches!(self.head[0], KIND_BINARY | KIND_TEXT) {
            return Err((1002, "unknown message kind"));
        }
        let len = u32::from_le_bytes([self.head[1], self.head[2], self.head[3], self.head[4]]) as usize;
        if len > MAX_MESSAGE_BYTES {
            return Err((1009, "message too large"));
        }
        self.len = Some(len);
        Ok(self.len)
    }

    /// Consumes from `input` up to the end of one message. `Ok(None)` means `input` is used up
    /// inside a message. After an error the parser must not be used again.
    pub fn next(&mut self, input: &mut &[u8]) -> Result<Option<Message>, Violation> {
        let Some(len) = self.declared(input)? else {
            return Ok(None);
        };
        let n = (len - self.body.len()).min(input.len());
        self.body.extend_from_slice(&input[..n]);
        *input = &input[n..];
        if self.body.len() < len {
            return Ok(None);
        }
        let data = std::mem::take(&mut self.body);
        self.head_len = 0;
        self.len = None;
        let text = self.head[0] == KIND_TEXT;
        if text && std::str::from_utf8(&data).is_err() {
            return Err((1007, "text message is not UTF-8"));
        }
        Ok(Some(Message { text, data }))
    }

    /// The stream's FIN: a violation inside a header or a body.
    pub fn finish(&self) -> Result<(), Violation> {
        if self.head_len != 0 {
            return Err((1002, "live stream ended inside a message"));
        }
        Ok(())
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn frame(kind: u8, body: &[u8]) -> Vec<u8> {
        let mut v = vec![kind];
        v.extend_from_slice(&(body.len() as u32).to_le_bytes());
        v.extend_from_slice(body);
        v
    }

    fn parse(chunks: &[&[u8]]) -> Result<Vec<Message>, Violation> {
        let mut p = Parser::default();
        let mut out = Vec::new();
        for c in chunks {
            let mut input = *c;
            while !input.is_empty() {
                match p.next(&mut input)? {
                    Some(m) => out.push(m),
                    None => assert!(input.is_empty()),
                }
            }
        }
        Ok(out)
    }

    #[test]
    fn every_split_point_of_a_coalesced_run() {
        let mut all = frame(KIND_BINARY, b"abc");
        all.extend(frame(KIND_TEXT, "\u{e9}".as_bytes()));
        all.extend(frame(KIND_BINARY, b""));
        all.extend(frame(KIND_TEXT, b"end"));
        let want = [(false, &b"abc"[..]), (true, "\u{e9}".as_bytes()), (false, b""), (true, b"end")];
        for a in 0..=all.len() {
            for b in a..=all.len() {
                let got = parse(&[&all[..a], &all[a..b], &all[b..]]).unwrap();
                let got: Vec<_> = got.iter().map(|m| (m.text, &m.data[..])).collect();
                assert_eq!(got, want, "split at {a},{b}");
            }
        }
    }

    #[test]
    fn violations_carry_their_close_code() {
        assert_eq!(parse(&[&frame(2, b"x")]).unwrap_err().0, 1002);
        let mut big = vec![KIND_BINARY];
        big.extend_from_slice(&((MAX_MESSAGE_BYTES + 1) as u32).to_le_bytes());
        assert_eq!(parse(&[&big]).unwrap_err().0, 1009);
        assert_eq!(parse(&[&frame(KIND_TEXT, &[0xff, 0xfe])]).unwrap_err().0, 1007);
        // The same bytes are a valid binary message.
        assert_eq!(parse(&[&frame(KIND_BINARY, &[0xff, 0xfe])]).unwrap().len(), 1);
    }

    #[test]
    fn a_fin_inside_a_header_or_a_body_is_a_violation() {
        for body in [&b""[..], b"abc"] {
            let all = frame(KIND_BINARY, body);
            for cut in 0..=all.len() {
                let mut p = Parser::default();
                let mut input = &all[..cut];
                while !input.is_empty() {
                    p.next(&mut input).unwrap();
                }
                let want = (cut != 0 && cut != all.len()).then_some(1002);
                assert_eq!(p.finish().err().map(|v| v.0), want, "{cut} of {}", all.len());
            }
        }
    }

    #[test]
    fn the_declared_length_comes_before_any_body_byte() {
        let all = frame(KIND_BINARY, b"abc");
        let mut p = Parser::default();
        let mut input = &all[..3];
        assert_eq!(p.declared(&mut input), Ok(None));
        let mut input = &all[3..];
        assert_eq!(p.declared(&mut input), Ok(Some(3)));
        assert_eq!(input, b"abc", "the body is left");
        assert_eq!(p.declared(&mut input), Ok(Some(3)));
        assert_eq!(p.next(&mut input).unwrap().unwrap().data, b"abc");
        assert_eq!(p.declared(&mut input), Ok(None), "the next header");
    }

    #[test]
    fn the_largest_declared_length_allocates_nothing() {
        let mut head = vec![KIND_BINARY];
        head.extend_from_slice(&(MAX_MESSAGE_BYTES as u32).to_le_bytes());
        head.push(7);
        let mut p = Parser::default();
        let mut input = &head[..];
        assert_eq!(p.next(&mut input), Ok(None));
        assert!(p.body.capacity() < 4096, "capacity {}", p.body.capacity());
    }

    #[test]
    fn text_frames_round_trip() {
        let got = parse(&[&frame_text("{\"a\":\"\u{e9}\"}")]).unwrap();
        assert_eq!(got, vec![Message { text: true, data: "{\"a\":\"\u{e9}\"}".as_bytes().to_vec() }]);
    }
}
