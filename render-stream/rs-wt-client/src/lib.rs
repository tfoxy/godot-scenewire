//! render-stream's network clients. Over WebTransport: a view's render-stream/24 session
//! ([`Client`]; render-stream.md, "WebTransport"), with live messages on the live stream and each
//! resource GET on its own stream. Over WebTransport or a WebSocket: an audio session
//! ([`AudioClient`]; render-stream-audio-1.md).
//!
//! One network thread per client. No method blocks on the network: they only use queues, and
//! dropping the client joins the thread within 500 ms whatever the network does.
//!
//! A WebTransport certificate is checked against the given SHA-256 hashes and nothing else; a
//! `wss` one against the given authorities and the URL's name. There is no way to switch either
//! check off. No error text carries a bearer token.

mod audio;
mod close;
mod frame;
mod media;
mod net;
mod queue;
mod resource;

use std::net::SocketAddr;
use std::sync::atomic::{AtomicU64, Ordering};
use std::sync::Arc;
use std::thread::JoinHandle;
use std::time::Duration;

use tokio::sync::{mpsc, Notify};

pub use audio::{AudioClient, AudioEnd, AudioHandle, AudioSink, NotOpen, Wake};
#[cfg(feature = "websocket")]
pub use audio::WebSocketOptions;
pub use close::close_info;
pub use frame::{Message, MAX_MESSAGE_BYTES};
pub use media::{MediaParser, MediaReset, MediaStream, MediaViolation, MAX_BLOCK_BYTES};
pub use resource::accept_bits;

use net::Command;
use queue::Shared;

pub const DEFAULT_CONNECT_TIMEOUT: Duration = Duration::from_secs(10);
pub const DEFAULT_IDLE_TIMEOUT: Duration = Duration::from_secs(30);

pub struct Options {
    /// `https://<address>[:port]/path?query`; the host is an IPv4 or bracketed IPv6 literal.
    pub url: String,
    /// SHA-256 hashes of acceptable server certificates, 64 hex digits each. At least one.
    pub certificate_sha256: Vec<String>,
    /// The most bytes of received messages that wait for the owner. One message is always taken.
    /// An audio session queues none and ignores it.
    pub inbound_buffer_bytes: usize,
    pub connect_timeout: Duration,
    pub idle_timeout: Duration,
    /// The first 16 bytes of the destination connection ID of the connection's first packets, so
    /// that a host can forward packets by it; 4 bytes from the operating system's random source
    /// follow, fresh for every connection. It is neither a secret nor a check. None: QUIC's
    /// random ID.
    pub connection_id_prefix: Option<[u8; 16]>,
}

impl Options {
    pub fn new(url: impl Into<String>, certificate_sha256: Vec<String>, inbound_buffer_bytes: usize) -> Self {
        Self {
            url: url.into(),
            certificate_sha256,
            inbound_buffer_bytes,
            connect_timeout: DEFAULT_CONNECT_TIMEOUT,
            idle_timeout: DEFAULT_IDLE_TIMEOUT,
            connection_id_prefix: None,
        }
    }
}

/// The values of Godot's `WebSocketPeer.State`.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
#[repr(u8)]
pub enum State {
    Connecting = 0,
    Open = 1,
    Closing = 2,
    Closed = 3,
}

/// How a client's connect ended. It leaves [`Pending`](Self::Pending) once and never changes again,
/// whatever later happens to the session.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
#[repr(u8)]
pub enum ConnectOutcome {
    Pending = 0,
    /// The session opened, whether or not it is still open.
    Open = 1,
    /// The connect timeout passed: [`Options::connect_timeout`], or
    /// [`Options::idle_timeout`] where that ends the connect first.
    NoAnswer = 2,
    /// The connect ended any other way, a close by the owner included.
    Failed = 3,
}

/// A reply to a resource GET.
#[derive(Debug)]
pub struct ResponseBody {
    /// 200, 400, 401, 404 or 503.
    pub status: u16,
    /// 0 identity, 1 gzip, 2 zstd.
    pub coding: u8,
    /// As sent, in `coding`.
    pub body: Vec<u8>,
}

#[derive(Debug)]
pub struct Response {
    pub id: u64,
    /// Err: no reply arrived, and why.
    pub result: Result<ResponseBody, String>,
}

pub struct Client {
    shared: Arc<Shared>,
    commands: Option<mpsc::UnboundedSender<Command>>,
    stop: Arc<Notify>,
    thread: Option<JoinHandle<()>>,
    next_get: AtomicU64,
}

fn target(options: &Options) -> Result<net::Target, String> {
    let url = url::Url::parse(&options.url).map_err(|e| format!("invalid WebTransport URL: {e}"))?;
    if url.scheme() != "https" {
        return Err("the WebTransport URL scheme must be https".into());
    }
    let port = url.port().unwrap_or(443);
    let address: SocketAddr = match url.host() {
        Some(url::Host::Ipv4(a)) => (a, port).into(),
        Some(url::Host::Ipv6(a)) => (a, port).into(),
        _ => return Err("the WebTransport URL's host must be an IPv4 or bracketed IPv6 address, not a name".into()),
    };
    if options.certificate_sha256.is_empty() {
        return Err("WebTransport needs a certificate SHA-256 hash".into());
    }
    let hashes = options.certificate_sha256.iter().map(|h| digest(h)).collect::<Option<_>>();
    Ok(net::Target {
        url: options.url.clone(),
        address,
        hashes: hashes.ok_or("a certificate hash is not 64 hex digits")?,
        connect_timeout: options.connect_timeout,
        idle_timeout: options.idle_timeout,
        connection_id_prefix: options.connection_id_prefix,
    })
}

fn digest(hex: &str) -> Option<[u8; 32]> {
    if hex.len() != 64 || !hex.bytes().all(|c| c.is_ascii_hexdigit()) {
        return None;
    }
    let mut out = [0u8; 32];
    for (i, b) in out.iter_mut().enumerate() {
        *b = u8::from_str_radix(&hex[2 * i..2 * i + 2], 16).ok()?;
    }
    Some(out)
}

impl Client {
    /// Starts connecting. Err: the options cannot be used and nothing was started. A connection
    /// that fails later shows as [`State::Closed`] with code 1006 and its reason.
    pub fn open(options: Options) -> Result<Client, String> {
        let target = target(&options)?;
        let shared = Arc::new(Shared::new(options.inbound_buffer_bytes));
        let (commands, receiver) = mpsc::unbounded_channel();
        let stop = Arc::new(Notify::new());
        let thread = std::thread::Builder::new()
            .name("rs-wt-client".into())
            .spawn({
                let (shared, stop) = (shared.clone(), stop.clone());
                move || net::run(target, shared, receiver, stop)
            })
            .map_err(|e| format!("network thread: {e}"))?;
        Ok(Client { shared, commands: Some(commands), stop, thread: Some(thread), next_get: AtomicU64::new(1) })
    }

    pub fn state(&self) -> State {
        self.shared.state()
    }

    /// How the connect ended, recorded by the network thread as it happens: a session that opened
    /// and closed before the owner first looked reads as [`ConnectOutcome::Open`].
    pub fn connect_outcome(&self) -> ConnectOutcome {
        self.shared.connect_outcome()
    }

    /// The code and reason once [`State::Closed`].
    pub fn close_info(&self) -> Option<(u16, String)> {
        self.shared.close_info()
    }

    /// Messages waiting.
    pub fn available(&self) -> usize {
        self.shared.available()
    }

    /// Bytes of them, as counted against the limit.
    pub fn queued_bytes(&self) -> usize {
        self.shared.queued_bytes()
    }

    pub fn take_message(&self) -> Option<Message> {
        self.shared.take_message()
    }

    fn command(&self, command: Command) {
        if let Some(commands) = &self.commands {
            let _ = commands.send(command);
        }
    }

    /// Queues a live text. False unless the session is open.
    pub fn send_text(&self, text: &str) -> bool {
        if self.shared.state() != State::Open {
            return false;
        }
        self.command(Command::Text(text.to_string()));
        true
    }

    /// Closes after the texts already queued, with CLOSE_WEBTRANSPORT_SESSION(code, reason).
    /// Messages that arrived stay available; later ones are dropped.
    pub fn close(&self, code: u16, reason: &str) {
        if self.shared.begin_close() {
            self.command(Command::Close { code, reason: close::truncate_reason(reason).to_string() });
        }
    }

    /// Requests a resource and returns the request's id; [`take_response`](Self::take_response)
    /// answers it. `token` is empty when the host wants none. With a `stall` the request fails once
    /// nothing has arrived for that long, however long the whole body takes; it counts from the time
    /// the request has a free slot in an open session. Without one only the session's end limits it.
    pub fn get(&self, path: &str, token: &str, accept_encoding: &str, stall: Option<Duration>) -> u64 {
        let id = self.next_get.fetch_add(1, Ordering::Relaxed);
        if self.shared.request(id) {
            match resource::request(path, token, accept_bits(accept_encoding)) {
                Ok(request) => self.command(Command::Get { id, request, stall }),
                Err(reason) => self.shared.answer(id, Err(reason.into())),
            }
        }
        id
    }

    /// Forgets a request: its stream is stopped and it is never answered.
    pub fn cancel(&self, id: u64) {
        self.shared.cancel(id);
        self.command(Command::Cancel(id));
    }

    pub fn take_response(&self) -> Option<Response> {
        self.shared.take_response()
    }

    /// Asks the network thread to end, without waiting for it: within 500 ms
    /// [`is_finished`](Self::is_finished) is true and dropping the client no longer blocks.
    /// Nothing is sent or received after this.
    pub fn shutdown(&mut self) {
        self.shared.discard();
        self.commands = None;
        self.stop.notify_one();
    }

    /// Whether the network thread has ended.
    pub fn is_finished(&self) -> bool {
        self.thread.as_ref().is_none_or(JoinHandle::is_finished)
    }
}

impl Drop for Client {
    fn drop(&mut self) {
        self.shutdown();
        if let Some(thread) = self.thread.take() {
            let _ = thread.join();
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn refusal(url: &str, hashes: &[&str]) -> String {
        let hashes = hashes.iter().map(|h| h.to_string()).collect();
        Client::open(Options::new(url, hashes, 1024)).err().expect("refused")
    }

    #[test]
    fn open_refuses_what_it_cannot_use() {
        let hash = "a".repeat(64);
        assert!(refusal("https://localhost:4433/render-stream", &[&hash]).contains("not a name"));
        assert!(refusal("https://host.example/x", &[&hash]).contains("not a name"));
        assert!(refusal("http://127.0.0.1:4433/x", &[&hash]).contains("https"));
        assert!(refusal("nonsense", &[&hash]).contains("invalid"));
        assert!(refusal("https://127.0.0.1/x", &[]).contains("needs a certificate"));
        assert!(refusal("https://127.0.0.1/x", &["ab"]).contains("64 hex"));
        assert!(refusal("https://127.0.0.1/x", &[&hash, &"g".repeat(64)]).contains("64 hex"));
    }

    #[test]
    fn literals_and_defaults() {
        let hash = "A".repeat(64);
        for (url, want) in [
            ("https://127.0.0.1:4433/x", "127.0.0.1:4433"),
            ("https://[::1]:5/x", "[::1]:5"),
            ("https://10.0.0.2/x", "10.0.0.2:443"),
        ] {
            let o = Options::new(url, vec![hash.clone()], 1);
            assert_eq!(target(&o).unwrap().address, want.parse().unwrap());
        }
        let o = Options::new("https://127.0.0.1/x", vec![hash], 1);
        assert_eq!((o.connect_timeout, o.idle_timeout), (Duration::from_secs(10), Duration::from_secs(30)));
    }
}
