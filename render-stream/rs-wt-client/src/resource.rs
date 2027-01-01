//! One resource GET on its own bidirectional stream (render-stream.md, "Out-of-band resources").

use std::future::Future;
use std::time::Duration;

use tokio::sync::mpsc;
use tokio::time::timeout;
use wtransport::{Connection, RecvStream};

use crate::ResponseBody;

pub(crate) const STREAM_RESOURCE: u8 = 0x01;
/// GETs open at once; the carrier allows this many.
pub(crate) const MAX_CONCURRENT: usize = 16;
pub(crate) const MAX_BODY_BYTES: usize = 1 << 30;
const HEAD_BYTES: usize = 7;
/// The most read at once, and so the largest piece over a WebTransport stream.
const CHUNK_BYTES: usize = 64 * 1024;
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
        let refused = parts
            .any(|p| p.trim().strip_prefix("q=").and_then(|q| q.trim().parse::<f32>().ok()).is_some_and(|q| q <= 0.0));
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

/// One part of a reply that is handed on as it is read, in this order. A request that got no
/// reply has its end alone, and a status other than 200 has no piece.
pub(crate) enum Part {
    Head(u16),
    Piece(Vec<u8>),
    End(Result<(), String>),
}

/// Where the parts of the reply to request `id` go. The channel is bounded, so a reader waits while
/// the owner is busy, and the transport's flow control then holds the host.
pub(crate) struct Parts {
    pub id: u64,
    pub to: mpsc::Sender<(u64, Part)>,
}

impl Parts {
    /// Err: the session is over.
    pub async fn send(&self, part: Part) -> Result<(), String> {
        self.to.send((self.id, part)).await.map_err(|_| crate::queue::SESSION_CLOSED.into())
    }
}

/// The stall timeout is waited in this many parts.
const STALL_SLICES: u32 = 8;

/// `read`, given up when it has brought nothing for `stall`. It times the network alone, never
/// the wait for the owner to take what was read. The owner's calls hold the network thread, so
/// what has arrived meanwhile is not read yet: the time is counted in slices, and a call, however
/// long, takes one of them at most.
pub(crate) async fn unstalled<T>(stall: Duration, read: impl Future<Output = T>) -> Result<T, String> {
    let mut read = std::pin::pin!(read);
    for _ in 0..STALL_SLICES {
        if let Ok(read) = timeout(stall / STALL_SLICES, &mut read).await {
            return Ok(read);
        }
    }
    Err("resource reply: stalled".into())
}

/// `unstalled`, or without a limit for None.
async fn within<T>(stall: Option<Duration>, read: impl Future<Output = T>) -> Result<T, String> {
    match stall {
        Some(stall) => unstalled(stall, read).await,
        None => Ok(read.await),
    }
}

/// Opens a stream and sends `request` on it.
async fn ask(connection: &Connection, request: &[u8]) -> Result<RecvStream, String> {
    let (mut send, recv) = connection
        .open_bi()
        .await
        .map_err(|e| format!("resource stream: {e}"))?
        .await
        .map_err(|e| format!("resource stream: {e}"))?;
    send.write_all(request).await.map_err(|e| format!("resource request: {e}"))?;
    // The FIN only: wtransport's `finish` also waits for the acknowledgement.
    send.quic_stream_mut().finish().map_err(|e| format!("resource request: {e}"))?;
    Ok(recv)
}

struct Head {
    status: u16,
    coding: u8,
    /// The body's bytes; 0 for a status other than 200.
    length: usize,
}

/// `accept` is the request's second byte.
async fn read_head(recv: &mut RecvStream, accept: u8) -> Result<Head, String> {
    let mut head = [0u8; HEAD_BYTES];
    recv.read_exact(&mut head).await.map_err(|e| format!("resource reply: {e}"))?;
    let status = u16::from_le_bytes([head[0], head[1]]);
    let coding = head[2];
    let length = u32::from_le_bytes([head[3], head[4], head[5], head[6]]) as usize;
    let accepted = match coding {
        0 => true,
        1 => accept & ACCEPT_GZIP != 0,
        2 => accept & ACCEPT_ZSTD != 0,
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
    Ok(Head { status, coding, length })
}

/// The next bytes of a body with `left` still to come, taken off `left`; None at its end.
async fn read_body(recv: &mut RecvStream, chunk: &mut [u8], left: &mut usize) -> Result<Option<usize>, String> {
    match recv.read(chunk).await.map_err(|e| format!("resource reply: {e}"))? {
        Some(n) => {
            *left = left.checked_sub(n).ok_or("resource reply: body longer than declared")?;
            Ok(Some(n))
        }
        None if *left == 0 => Ok(None),
        None => Err("resource reply: body shorter than declared".into()),
    }
}

/// Sends `request` and reads the whole reply. Err also for a request, a reply or a next piece of one
/// that takes longer than `stall`, as for [`stream`]. Dropping the future stops the stream. No error
/// text carries anything of the request.
pub(crate) async fn fetch(
    connection: &Connection,
    request: &[u8],
    stall: Option<Duration>,
) -> Result<ResponseBody, String> {
    let mut recv = within(stall, ask(connection, request)).await??;
    let Head { status, coding, length } = within(stall, read_head(&mut recv, request[1])).await??;
    let mut body = Vec::new();
    let mut chunk = vec![0u8; CHUNK_BYTES];
    let mut left = length;
    while let Some(n) = within(stall, read_body(&mut recv, &mut chunk, &mut left)).await?? {
        body.extend_from_slice(&chunk[..n]);
    }
    Ok(ResponseBody { status, coding, body })
}

/// Sends `request`, which accepts no coding, and hands the reply's head and body on as they are
/// read; the caller sends the end. Err also for a request, a reply or a next piece of one that takes
/// longer than `stall`: a host that grants no stream holds the request itself. Dropping the future
/// stops the stream. No error text carries anything of the request.
pub(crate) async fn stream(
    connection: &Connection,
    request: &[u8],
    stall: Duration,
    parts: &Parts,
) -> Result<(), String> {
    let mut recv = unstalled(stall, ask(connection, request)).await??;
    let head = unstalled(stall, read_head(&mut recv, request[1])).await??;
    parts.send(Part::Head(head.status)).await?;
    let mut chunk = vec![0u8; CHUNK_BYTES];
    let mut left = head.length;
    while let Some(n) = unstalled(stall, read_body(&mut recv, &mut chunk, &mut left)).await?? {
        parts.send(Part::Piece(chunk[..n].to_vec())).await?;
    }
    Ok(())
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
    fn a_held_thread_is_not_a_stall() {
        let stall = Duration::from_millis(400);
        let runtime = tokio::runtime::Builder::new_current_thread().enable_time().build().unwrap();
        runtime.block_on(async {
            let (arrives, read) = tokio::sync::oneshot::channel();
            // The owner's call holds the thread past the timeout, and what had arrived takes the
            // network a moment more to hand on.
            tokio::spawn(async move {
                std::thread::sleep(stall * 2);
                tokio::time::sleep(stall / STALL_SLICES).await;
                arrives.send(()).unwrap();
            });
            assert_eq!(unstalled(stall, read).await, Ok(Ok(())));
            let nothing = unstalled(stall, std::future::pending::<()>()).await;
            assert_eq!(nothing, Err("resource reply: stalled".into()));
        });
    }

    /// A self-signed identity a client can pin: ECDSA P-256, valid for days.
    fn identity() -> wtransport::Identity {
        use wtransport::tls::{Certificate, CertificateChain, PrivateKey};
        let day = Duration::from_secs(24 * 3600);
        let now = std::time::SystemTime::now();
        let mut params = rcgen::CertificateParams::default();
        params.not_before = (now - day).into();
        params.not_after = (now + day).into();
        let key = rcgen::KeyPair::generate_for(&rcgen::PKCS_ECDSA_P256_SHA256).unwrap();
        let der = params.self_signed(&key).unwrap().der().to_vec();
        wtransport::Identity::new(
            CertificateChain::single(Certificate::from_der(der).unwrap()),
            PrivateKey::from_der_pkcs8(key.serialize_der()),
        )
    }

    #[test]
    fn a_request_without_stream_credit_stalls() {
        let runtime = tokio::runtime::Builder::new_current_thread().enable_all().build().unwrap();
        runtime.block_on(async {
            let identity = identity();
            let hash = *identity.certificate_chain().as_slice()[0].hash().as_ref();
            // The stream of the session's CONNECT request takes the one the host grants.
            let mut transport = wtransport::config::QuicTransportConfig::default();
            transport.max_concurrent_bidi_streams(1u32.into());
            let config = wtransport::ServerConfig::builder()
                .with_bind_default(0)
                .with_custom_transport(identity, transport)
                .build();
            let server = wtransport::Endpoint::server(config).unwrap();
            let port = server.local_addr().unwrap().port();
            let host = tokio::spawn(async move {
                let session = server.accept().await.await.unwrap().accept().await.unwrap();
                session.closed().await;
            });
            let target = crate::net::Target {
                url: format!("https://127.0.0.1:{port}/"),
                address: ([127, 0, 0, 1], port).into(),
                hashes: vec![hash],
                connect_timeout: Duration::from_secs(10),
                idle_timeout: Duration::from_secs(10),
                connection_id_prefix: None,
            };
            let client = crate::net::endpoint(&target, None).unwrap();
            // Not `net::connect`, which opens a stream of its own.
            let connection = client.connect(&target.url).await.unwrap();
            let (to, mut got) = mpsc::channel(8);
            let parts = Parts { id: 1, to };
            let sent = request("/resources/sha256/ab", "cd", 0).unwrap();
            let stall = Duration::from_millis(400);
            let reply = timeout(stall * 10, stream(&connection, &sent, stall, &parts)).await;
            assert_eq!(reply.expect("the request waits without end"), Err("resource reply: stalled".into()));
            assert!(got.try_recv().is_err());
            let reply = timeout(stall * 10, fetch(&connection, &sent, Some(stall))).await;
            assert_eq!(reply.expect("the request waits without end").err(), Some("resource reply: stalled".into()));
            host.abort();
        });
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
