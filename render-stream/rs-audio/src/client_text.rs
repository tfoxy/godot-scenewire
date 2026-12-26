//! What the client sends: the hello, its JSON texts and the empty keepalive.

use serde::Serialize;

use crate::json::MAX_SAFE_INTEGER;
use crate::{require, Bankset, Hex, KeyId, ProtocolError, SampleCodec, FORMAT, KIND, PROTOCOL};

/// The limit of every client text, the hello included.
pub const CLIENT_TEXT_MAX_BYTES: usize = 4096;
pub const HAVE_MAX_IDS: usize = 100;
/// The take-block window a hello asks for when it arms credit.
pub const CREDIT_BYTES: u32 = 65_536;
pub const KEEPALIVE_TEXT: &str = "";
const CLIENT_LABEL_MAX: usize = 64;

#[derive(Debug, Clone, Copy, PartialEq, Serialize)]
#[serde(tag = "type", rename_all = "lowercase")]
pub enum ClientText<'a> {
    /// Cumulative take-block bytes handled on this connection.
    Ack { bytes: u64 },
    /// A clock sample request: `c` is the client's clock in ms.
    Clock { c: f64 },
    /// The lanes wanted, which replace the previous set.
    Lanes { ids: &'a [u8] },
    /// Takes the client holds. The first after open has `reset`.
    Have {
        bankset: Bankset,
        key_ids: &'a [KeyId],
        reset: bool,
    },
}

impl ClientText<'_> {
    pub fn encode(&self) -> Result<String, ProtocolError> {
        match *self {
            ClientText::Ack { bytes } => require(bytes <= MAX_SAFE_INTEGER, "bytes")?,
            ClientText::Clock { c } => require(c.is_finite() && c >= 0.0, "c")?,
            ClientText::Lanes { ids } => {
                let mut seen = 0u16;
                for id in ids {
                    require((1..=15).contains(id) && seen & 1 << id == 0, "ids")?;
                    seen |= 1 << id;
                }
            }
            ClientText::Have { key_ids, .. } => require(key_ids.len() <= HAVE_MAX_IDS, "key_ids")?,
        }
        encode(self)
    }
}

fn encode(value: &impl Serialize) -> Result<String, ProtocolError> {
    let text = serde_json::to_string(value).map_err(|_| ProtocolError("json"))?;
    require(text.len() <= CLIENT_TEXT_MAX_BYTES, "text-length")?;
    Ok(text)
}

/// The view connection a track belongs to, advisory.
#[derive(Debug, Clone, Copy, PartialEq, Eq, Serialize)]
pub struct View {
    pub stream_id: Hex<16>,
    pub connection: u64,
}

/// The `track-hello` of an audio connection.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct Hello<'a> {
    /// The audio credential, never the view token.
    pub credential: &'a str,
    pub client: Option<&'a str>,
    pub view: Option<View>,
    /// The asset codecs the client decodes, its preference first.
    pub sample_codecs: &'a [SampleCodec],
    /// Arms take-block credit of [`CREDIT_BYTES`]. Only for media on a WebSocket.
    pub credit: bool,
}

#[derive(Serialize)]
struct HelloText<'a> {
    #[serde(rename = "type")]
    kind_of_text: &'static str,
    protocol: &'static str,
    kind: &'static str,
    formats: [&'static str; 1],
    down_formats: [&'static str; 0],
    credential: &'a str,
    #[serde(skip_serializing_if = "Option::is_none")]
    client: Option<&'a str>,
    #[serde(skip_serializing_if = "Option::is_none")]
    view: Option<View>,
    audio: HelloAudio<'a>,
}

#[derive(Serialize)]
struct HelloAudio<'a> {
    codecs: [&'static str; 1],
    sample_codecs: &'a [SampleCodec],
    #[serde(skip_serializing_if = "Option::is_none")]
    credit_bytes: Option<u32>,
}

impl Hello<'_> {
    pub fn encode(&self) -> Result<String, ProtocolError> {
        require(!self.credential.is_empty(), "credential")?;
        if let Some(client) = self.client {
            let plain = |c: u8| c.is_ascii_alphanumeric() || b"._:-".contains(&c);
            require(
                client.len() <= CLIENT_LABEL_MAX && client.bytes().all(plain),
                "client",
            )?;
        }
        if let Some(view) = self.view {
            require((1..=MAX_SAFE_INTEGER).contains(&view.connection), "view")?;
        }
        encode(&HelloText {
            kind_of_text: "track-hello",
            protocol: PROTOCOL,
            kind: KIND,
            formats: [FORMAT],
            down_formats: [],
            credential: self.credential,
            client: self.client,
            view: self.view,
            audio: HelloAudio {
                codecs: ["pcm16"],
                sample_codecs: self.sample_codecs,
                credit_bytes: self.credit.then_some(CREDIT_BYTES),
            },
        })
    }
}
