//! The network thread: one per connection, on a current-thread runtime, so that dropping the
//! runtime ends every task before the thread does.

use std::collections::HashMap;
use std::future::Future;
use std::net::{SocketAddr, UdpSocket};
use std::pin::Pin;
use std::sync::Arc;
use std::time::Duration;

use ring::rand::{SecureRandom, SystemRandom};
use socket2::{Domain, Protocol, Socket, Type};
use tokio::sync::{mpsc, Notify, Semaphore};
use tokio::task::{AbortHandle, JoinHandle, JoinSet};
use tokio::time::timeout;
use wtransport::config::{DnsLookupFuture, DnsResolver};
use wtransport::endpoint::endpoint_side;
use wtransport::error::{ConnectingError, ConnectionError};
use wtransport::quinn::{ConnectionId, TransportConfig, VarInt as QuicVarInt};
use wtransport::tls::Sha256Digest;
use wtransport::{ClientConfig, Connection, Endpoint, RecvStream, SendStream, VarInt};

use crate::close::{close_info, truncate_reason};
use crate::frame::{frame_text, Parser, Violation};
use crate::queue::{Shared, SESSION_CLOSED};
use crate::resource;

const STREAM_LIVE: u8 = 0x00;
pub(crate) const KEEP_ALIVE: Duration = Duration::from_secs(5);
/// Asked of the kernel, which may give less.
const RECEIVE_BUFFER_BYTES: usize = 4 << 20;
/// The wait for the close capsule's acknowledgement.
const CLOSE_WAIT: Duration = Duration::from_secs(1);
/// A live stream the host resets this long before its session ends counts as a 1006 close.
pub(crate) const RESET_WAIT: Duration = Duration::from_secs(1);
/// The same for a live stream the host stops reading. Longer, as a closing carrier stops it at the
/// next text and then waits up to two seconds, on data still unread, before its capsule.
pub(crate) const STOP_WAIT: Duration = Duration::from_secs(3);
/// What a dropped client gives a close already under way.
pub(crate) const DROP_WAIT: Duration = Duration::from_millis(300);
/// And what it gives the last packets to leave.
pub(crate) const IDLE_WAIT: Duration = Duration::from_millis(100);

pub(crate) enum Command {
    /// A live text, already validated as UTF-8 by its type.
    Text(String),
    Close {
        code: u16,
        reason: String,
    },
    Get {
        id: u64,
        request: Vec<u8>,
        stall: Option<Duration>,
    },
    Cancel(u64),
}

pub(crate) struct Target {
    pub url: String,
    pub address: SocketAddr,
    pub hashes: Vec<[u8; 32]>,
    pub connect_timeout: Duration,
    pub idle_timeout: Duration,
    pub connection_id_prefix: Option<[u8; 16]>,
}

type Commands = mpsc::UnboundedReceiver<Command>;
pub(crate) type Client = Endpoint<endpoint_side::Client>;

/// Reports the session closed should the thread end any other way.
struct ClosedOnExit(Arc<Shared>);

impl Drop for ClosedOnExit {
    fn drop(&mut self) {
        self.0.closed(1006, "network thread stopped".into());
    }
}

/// `commands` closing means the client is being dropped; `stop` bounds what that may still take.
pub(crate) fn run(target: Target, shared: Arc<Shared>, commands: Commands, stop: Arc<Notify>) {
    let _guard = ClosedOnExit(shared.clone());
    let runtime = match tokio::runtime::Builder::new_current_thread().enable_all().build() {
        Ok(r) => r,
        Err(e) => return shared.closed(1006, format!("network runtime: {e}")),
    };
    runtime.block_on(async {
        let endpoint = match endpoint(&target, None) {
            Ok(e) => e,
            Err(reason) => return shared.closed(1006, truncate_reason(&reason).to_string()),
        };
        {
            let session = session(&endpoint, &target, &shared, commands);
            tokio::pin!(session);
            tokio::select! {
                _ = &mut session => {}
                _ = stop.notified() => { let _ = timeout(DROP_WAIT, &mut session).await; }
            }
        }
        endpoint.close(VarInt::from_u32(0), b"");
        let _ = timeout(IDLE_WAIT, endpoint.wait_idle()).await;
    });
}

/// No name is ever looked up: a stalled lookup could not be cancelled. The URL's host is checked
/// to be an address before the thread starts, and this refuses should that ever not hold.
#[derive(Debug)]
struct NoNames;

impl DnsResolver for NoNames {
    fn resolve(&self, _host: &str) -> Pin<Box<dyn DnsLookupFuture>> {
        Box::pin(async { Err(std::io::Error::other("host names are not supported")) })
    }
}

/// Bound by the target's address family: a dual-stack socket can be given a port another
/// process's IPv4 socket holds, which then receives the replies.
fn socket(target: SocketAddr) -> std::io::Result<UdpSocket> {
    let socket = Socket::new(Domain::for_address(target), Type::DGRAM, Some(Protocol::UDP))?;
    let any: SocketAddr = if target.is_ipv6() {
        socket.set_only_v6(true)?;
        (std::net::Ipv6Addr::UNSPECIFIED, 0).into()
    } else {
        (std::net::Ipv4Addr::UNSPECIFIED, 0).into()
    };
    let _ = socket.set_recv_buffer_size(RECEIVE_BUFFER_BYTES);
    socket.bind(&any.into())?;
    socket.set_nonblocking(true)?;
    Ok(socket.into())
}

/// The prefix and 4 random bytes. QUIC finds a new connection by this ID alone, so each
/// connection draws its own: a repeated ID would reach an earlier connection.
fn connection_id(prefix: [u8; 16]) -> ConnectionId {
    let mut id = [0u8; 20];
    id[..16].copy_from_slice(&prefix);
    // Panics, as QUIC's own random ID does, should the operating system give no random bytes.
    SystemRandom::new().fill(&mut id[16..]).expect("the operating system's random source");
    ConnectionId::new(&id)
}

/// What a session that reads streams the host opens sets apart from QUIC's defaults.
pub(crate) struct Inbound {
    /// The unidirectional streams the host may have open at once.
    pub uni_streams: u32,
    /// The bytes the host may have sent and not yet seen read, over all streams together.
    pub receive_window: u32,
}

/// None leaves QUIC's own stream limit and no connection-wide receive window.
pub(crate) fn endpoint(target: &Target, inbound: Option<Inbound>) -> Result<Client, String> {
    let socket = socket(target.address).map_err(|e| format!("UDP socket: {e}"))?;
    let mut config = ClientConfig::builder()
        .with_bind_socket(socket)
        .with_server_certificate_hashes(target.hashes.iter().copied().map(Sha256Digest::new))
        .max_idle_timeout(Some(target.idle_timeout))
        .map_err(|_| "idle timeout out of range".to_string())?
        .keep_alive_interval(Some(KEEP_ALIVE))
        .dns_resolver(NoNames)
        .build();
    if let Some(inbound) = inbound {
        // A transport configuration is replaced whole: the builder's two settings go in again.
        let mut transport = TransportConfig::default();
        transport
            .max_idle_timeout(Some(target.idle_timeout.try_into().map_err(|_| "idle timeout out of range")?))
            .keep_alive_interval(Some(KEEP_ALIVE))
            .max_concurrent_uni_streams(inbound.uni_streams.into())
            .receive_window(QuicVarInt::from_u32(inbound.receive_window));
        config.quic_config_mut().transport_config(Arc::new(transport));
    }
    if let Some(prefix) = target.connection_id_prefix {
        config.quic_config_mut().initial_dst_cid_provider(Arc::new(move || connection_id(prefix)));
    }
    Endpoint::client(config).map_err(|e| format!("endpoint: {e}"))
}

pub(crate) struct ConnectError {
    pub reason: String,
    /// Nothing answered before QUIC's idle timeout, which can be the shorter clock.
    pub unanswered: bool,
    /// The HTTP status of a session the host refused.
    pub status: Option<u16>,
}

impl From<String> for ConnectError {
    fn from(reason: String) -> Self {
        Self { reason, unanswered: false, status: None }
    }
}

pub(crate) async fn connect(
    endpoint: &Client,
    url: &str,
) -> Result<(Connection, SendStream, RecvStream), ConnectError> {
    let connection = endpoint.connect(url).await.map_err(|e| ConnectError {
        reason: format!("connect: {e}"),
        unanswered: matches!(e, ConnectingError::ConnectionError(ConnectionError::TimedOut)),
        status: match e {
            ConnectingError::SessionRejectedStatus(status) => Some(status),
            _ => None,
        },
    })?;
    let (mut send, recv) = connection
        .open_bi()
        .await
        .map_err(|e| format!("live stream: {e}"))?
        .await
        .map_err(|e| format!("live stream: {e}"))?;
    send.write_all(&[STREAM_LIVE]).await.map_err(|e| format!("live stream: {e}"))?;
    Ok((connection, send, recv))
}

/// The open session's resource GETs.
struct Gets {
    connection: Arc<Connection>,
    slots: Arc<Semaphore>,
    tasks: JoinSet<u64>,
    running: HashMap<u64, AbortHandle>,
}

impl Gets {
    fn start(&mut self, shared: &Arc<Shared>, id: u64, request: Vec<u8>, stall: Option<Duration>) {
        let (connection, slots, shared) = (self.connection.clone(), self.slots.clone(), shared.clone());
        let handle = self.tasks.spawn(async move {
            // The semaphore is never closed, and it serves its waiters in order.
            let Ok(_slot) = slots.acquire_owned().await else { return id };
            let result = resource::fetch(&connection, &request, stall).await;
            shared.answer(
                id,
                result.map_err(|e| {
                    if connection.quic_connection().close_reason().is_some() {
                        SESSION_CLOSED.into()
                    } else {
                        e
                    }
                }),
            );
            id
        });
        self.running.insert(id, handle);
    }

    fn cancel(&mut self, id: u64) {
        if let Some(task) = self.running.remove(&id) {
            task.abort();
        }
    }
}

/// Why the live reader stopped before the stream's end.
enum ReadError {
    Violation(Violation),
    Failed(String),
}

/// Reads the live stream to its end. A message's body is read only once the queue has room for
/// it; until then QUIC's flow control holds the host.
async fn read_live(mut recv: RecvStream, shared: Arc<Shared>) -> Result<(), ReadError> {
    let mut parser = Parser::default();
    let mut chunk = vec![0u8; 64 * 1024];
    loop {
        let read = recv.read(&mut chunk).await.map_err(|e| ReadError::Failed(format!("live stream: {e}")))?;
        let Some(n) = read else { return parser.finish().map_err(ReadError::Violation) };
        let mut input = &chunk[..n];
        while !input.is_empty() {
            let Some(len) = parser.declared(&mut input).map_err(ReadError::Violation)? else { break };
            shared.wait_for_room(len).await;
            if let Some(message) = parser.next(&mut input).map_err(ReadError::Violation)? {
                shared.push(message);
            }
        }
    }
}

/// Writes the live texts in order and hands the stream back when there are no more. Fails once
/// the stream takes no more, whether or not there is a text to write.
pub(crate) async fn write_live(
    mut send: SendStream,
    mut texts: mpsc::UnboundedReceiver<String>,
) -> Result<SendStream, String> {
    let stopped = send.quic_stream().stopped();
    tokio::pin!(stopped);
    loop {
        let text = tokio::select! {
            text = texts.recv() => text,
            end = &mut stopped => return Err(match end {
                Ok(_) => "live stream: stopped by the host".into(),
                Err(e) => format!("live stream: {e}"),
            }),
        };
        let Some(text) = text else { return Ok(send) };
        send.write_all(&frame_text(&text)).await.map_err(|e| format!("live stream: {e}"))?;
    }
}

/// The capsule's verdict, or the connection's error without one.
pub(crate) async fn session_end(connection: Arc<Connection>) -> (u16, String) {
    match connection.session_closed().await {
        Some(capsule) => close_info(Some(capsule), ""),
        None => close_info(None, &connection.closed().await.to_string()),
    }
}

/// CLOSE_WEBTRANSPORT_SESSION(code, reason); the connection closes once it is acknowledged.
pub(crate) async fn close_session(connection: &Connection, code: u16, reason: &str) {
    connection.close_session(u32::from(code), reason.as_bytes());
    if timeout(CLOSE_WAIT, connection.closed()).await.is_err() {
        connection.close(VarInt::from_u32(0), reason.as_bytes());
    }
}

/// Why the open session's loop ended.
pub(crate) enum End {
    /// The host or the network ended it.
    Peer(u16, String),
    /// This side ends it over what the host sent.
    Fault(u16, String),
    /// The owner asked.
    Close(u16, String),
    Dropped,
}

/// A live stream that failed: the session's own end decides the code should it come within
/// `wait`, else this side ends it as 1006. A wait during which the reader held the host back for
/// the owner does not count: the host's close comes after what it still has to send. `pauses` is
/// odd while the reader does so and changes with every such wait.
pub(crate) async fn live_failed(
    ending: impl Future<Output = (u16, String)>,
    pauses: impl Fn() -> u64,
    wait: Duration,
    error: &str,
) -> End {
    tokio::pin!(ending);
    loop {
        let before = pauses();
        match timeout(wait, ending.as_mut()).await {
            Ok((code, reason)) => return End::Peer(code, reason),
            Err(_) if before % 2 == 1 || pauses() != before => {}
            Err(_) => return End::Fault(1006, truncate_reason(error).to_string()),
        }
    }
}

pub(crate) const READER_STOPPED: &str = "live reader stopped";
pub(crate) const WRITER_STOPPED: &str = "live writer stopped";

/// The owner's close: the queued texts go first, and are acknowledged, as the capsule travels on
/// another stream. A host that takes them late is waited for as long as `limit`.
pub(crate) async fn close_after_texts(
    writer: &mut JoinHandle<Result<SendStream, String>>,
    mut ending: Pin<&mut impl Future<Output = (u16, String)>>,
    pauses: impl Fn() -> u64,
    limit: Duration,
    code: u16,
    reason: String,
) -> End {
    let sent = timeout(limit, async {
        let mut send = writer.await.map_err(|_| WRITER_STOPPED.to_string())??;
        send.finish().await.map_err(|e| format!("live stream: {e}"))
    });
    tokio::select! {
        biased;
        sent = sent => match sent {
            Ok(Ok(())) => End::Close(code, reason),
            Ok(Err(error)) => live_failed(ending, pauses, STOP_WAIT, &error).await,
            Err(_) => End::Fault(1006, "close: the live texts could not be sent".into()),
        },
        (code, reason) = &mut ending => End::Peer(code, reason),
    }
}

async fn session(endpoint: &Client, target: &Target, shared: &Arc<Shared>, mut commands: Commands) {
    let mut waiting: Vec<(u64, Vec<u8>, Option<Duration>)> = Vec::new();
    let (connection, send, recv) = {
        let connecting = timeout(target.connect_timeout, connect(endpoint, &target.url));
        tokio::pin!(connecting);
        loop {
            tokio::select! {
                connected = &mut connecting => match connected {
                    Ok(Ok(link)) => break link,
                    Ok(Err(e)) if e.unanswered => return shared.unanswered(truncate_reason(&e.reason).to_string()),
                    Ok(Err(e)) => return shared.closed(1006, truncate_reason(&e.reason).to_string()),
                    Err(_) => return shared.unanswered("connect timed out".into()),
                },
                command = commands.recv() => match command {
                    Some(Command::Get { id, request, stall }) => waiting.push((id, request, stall)),
                    Some(Command::Cancel(id)) => waiting.retain(|(i, ..)| *i != id),
                    Some(Command::Close { code, reason }) => return shared.closed(code, reason),
                    Some(Command::Text(_)) => {}
                    None => return,
                },
            }
        }
    };
    shared.set_open();

    let connection = Arc::new(connection);
    let (texts, texts_rx) = mpsc::unbounded_channel();
    let mut writer = tokio::spawn(write_live(send, texts_rx));
    let mut reader = tokio::spawn(read_live(recv, shared.clone()));
    let mut gets = Gets {
        connection: connection.clone(),
        slots: Arc::new(Semaphore::new(resource::MAX_CONCURRENT)),
        tasks: JoinSet::new(),
        running: HashMap::new(),
    };
    for (id, request, stall) in waiting {
        gets.start(shared, id, request, stall);
    }

    let ending = session_end(connection.clone());
    tokio::pin!(ending);
    let mut reading = true;
    let end = loop {
        tokio::select! {
            (code, reason) = &mut ending => break End::Peer(code, reason),
            read = &mut reader, if reading => {
                reading = false;
                match read {
                    Ok(Ok(())) => {}
                    Ok(Err(ReadError::Violation((code, reason)))) => break End::Fault(code, reason.into()),
                    // Usually the session ending.
                    Ok(Err(ReadError::Failed(error))) => {
                        break live_failed(ending.as_mut(), || shared.reader_pauses(), RESET_WAIT, &error).await
                    }
                    // It panicked.
                    Err(_) => break End::Fault(1006, READER_STOPPED.into()),
                }
            }
            // `texts` is still open, so the writer ends here only by failing.
            written = &mut writer => break match written {
                Ok(Err(error)) => live_failed(ending.as_mut(), || shared.reader_pauses(), STOP_WAIT, &error).await,
                _ => End::Fault(1006, WRITER_STOPPED.into()),
            },
            Some(done) = gets.tasks.join_next() => {
                if let Ok(id) = done {
                    gets.running.remove(&id);
                }
            }
            command = commands.recv() => match command {
                Some(Command::Text(text)) => { let _ = texts.send(text); }
                Some(Command::Get { id, request, stall }) => gets.start(shared, id, request, stall),
                Some(Command::Cancel(id)) => gets.cancel(id),
                Some(Command::Close { code, reason }) => break End::Close(code, reason),
                None => break End::Dropped,
            },
        }
    };
    drop(texts);

    let end = match end {
        End::Close(code, reason) => {
            let pauses = || shared.reader_pauses();
            close_after_texts(&mut writer, ending.as_mut(), pauses, target.idle_timeout, code, reason).await
        }
        end => end,
    };
    let peer_ended = matches!(end, End::Peer(..));
    let (mut code, mut reason) = match end {
        End::Peer(code, reason) => (code, reason),
        End::Fault(code, reason) | End::Close(code, reason) => {
            close_session(&connection, code, &reason).await;
            (code, reason)
        }
        End::Dropped => return,
    };

    // Everything that arrived is queued before the state says Closed.
    let drained = async {
        let read = if reading { Some((&mut reader).await) } else { None };
        while gets.tasks.join_next().await.is_some() {}
        read
    };
    tokio::pin!(drained);
    let read = loop {
        tokio::select! {
            read = &mut drained => break read,
            command = commands.recv() => match command {
                Some(Command::Get { id, .. }) => shared.answer(id, Err(SESSION_CLOSED.into())),
                Some(_) => {}
                None => return,
            },
        }
    };
    match read {
        Some(Err(_)) => (code, reason) = (1006, READER_STOPPED.into()),
        // The host's clean end does not hide that what it sent before was broken.
        Some(Ok(Err(ReadError::Violation((broken, why))))) if peer_ended => (code, reason) = (broken, why.into()),
        _ => {}
    }
    shared.closed(code, reason);
}
