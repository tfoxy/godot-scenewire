//! The server of a WebSocket audio session: its name, TCP and TLS, and the asset GETs
//! (render-stream-audio-1.md, "Carriage per carrier").

use std::future::Future;
use std::io;
use std::net::{IpAddr, SocketAddr, ToSocketAddrs};
use std::sync::Arc;
use std::time::Duration;

use bytes::Bytes;
use http_body_util::{BodyExt, Empty};
use hyper::body::{Body, Incoming};
use hyper::client::conn::http1;
use hyper::header::{HeaderValue, ACCEPT_ENCODING, AUTHORIZATION, CONNECTION, CONTENT_ENCODING, HOST};
use hyper::{Request, Response};
use hyper_util::rt::TokioIo;
use rustls::pki_types::pem::PemObject;
use rustls::pki_types::{CertificateDer, ServerName};
use rustls::{ClientConfig, RootCertStore};
use tokio::io::{AsyncRead, AsyncWrite};
use tokio::net::TcpStream;
use tokio::time::timeout;
use tokio_rustls::TlsConnector;
use url::{Host, Url};

use crate::resource::{unstalled, Part, Parts, CODING_REFUSED, MAX_BODY_BYTES};
use crate::ResponseBody;

/// How a name becomes addresses.
#[derive(Clone, Copy)]
pub(super) struct Lookup {
    /// The addresses of a name. It blocks, for as long as the system's resolver does.
    pub resolve: fn(&str, u16) -> io::Result<Vec<SocketAddr>>,
    /// Keeps this code loaded; called before each lookup, which may outlast its session.
    pub pin: fn(),
}

const TOO_LARGE: &str = "resource reply: body too large";

pub(super) const SYSTEM_LOOKUP: Lookup = Lookup { resolve: system_resolve, pin: super::pin::module };

fn system_resolve(name: &str, port: u16) -> io::Result<Vec<SocketAddr>> {
    Ok((name, port).to_socket_addrs()?.collect())
}

pub(super) trait Io: AsyncRead + AsyncWrite + Unpin + Send {}
impl<T: AsyncRead + AsyncWrite + Unpin + Send> Io for T {}

/// A connection to the server, in TLS or not.
pub(super) type Stream = Box<dyn Io>;

enum Address {
    Literal(IpAddr),
    Name(String),
}

pub(super) struct Server {
    address: Address,
    port: u16,
    /// For `wss`: the authorities, and the name or address the certificate must be for.
    tls: Option<(TlsConnector, ServerName<'static>)>,
    lookup: Lookup,
    /// The `Host` of the asset requests.
    authority: String,
    /// What the asset paths are appended to, with no trailing slash.
    base_path: String,
    pub connect_timeout: Duration,
}

impl Server {
    /// The server of `url` and the URL to upgrade. Err: the URLs or the authorities cannot be
    /// used. No error text carries a path or a query.
    pub fn new(
        url: &str,
        resource_base: &str,
        authorities_pem: &str,
        connect_timeout: Duration,
        lookup: Lookup,
    ) -> Result<(Server, Url), String> {
        let mut url = Url::parse(url).map_err(|e| format!("invalid WebSocket URL: {e}"))?;
        let (secure, base_scheme) = match url.scheme() {
            "ws" => (false, "http"),
            "wss" => (true, "https"),
            _ => return Err("the WebSocket URL scheme must be ws or wss".into()),
        };
        url.set_fragment(None);
        let (address, name) = match url.host() {
            Some(Host::Ipv4(a)) => (Address::Literal(a.into()), a.to_string()),
            Some(Host::Ipv6(a)) => (Address::Literal(a.into()), a.to_string()),
            Some(Host::Domain(d)) if !d.is_empty() => (Address::Name(d.to_string()), d.to_string()),
            _ => return Err("the WebSocket URL has no host".into()),
        };
        let port = url.port_or_known_default().ok_or("the WebSocket URL has no port")?;

        let base = Url::parse(resource_base).map_err(|e| format!("invalid resource base: {e}"))?;
        if base.scheme() != base_scheme || base.host() != url.host() || base.port_or_known_default() != Some(port) {
            return Err(format!("the resource base must be {base_scheme} on the WebSocket URL's host and port"));
        }
        if base.query().is_some() {
            return Err("the resource base must have no query".into());
        }
        let host = url.host_str().unwrap_or_default();
        let authority = match url.port() {
            Some(port) => format!("{host}:{port}"),
            None => host.to_string(),
        };

        let tls = if secure {
            let name = ServerName::try_from(name).map_err(|_| "the WebSocket URL's host cannot be verified")?;
            Some((connector(authorities_pem)?, name))
        } else {
            None
        };
        let base_path = base.path().trim_end_matches('/').to_string();
        Ok((Server { address, port, tls, lookup, authority, base_path, connect_timeout }, url))
    }

    /// Resolves, connects and, for `wss`, completes the TLS handshake. The caller bounds the time.
    pub async fn connect(&self) -> Result<Stream, String> {
        let addresses = match &self.address {
            Address::Literal(ip) => vec![SocketAddr::new(*ip, self.port)],
            Address::Name(name) => {
                // On a thread of its own, which the network thread's end does not wait for, so the
                // code it returns into must not be unloaded.
                (self.lookup.pin)();
                let (name, port, resolve) = (name.clone(), self.port, self.lookup.resolve);
                tokio::task::spawn_blocking(move || resolve(&name, port))
                    .await
                    .map_err(|_| "name lookup stopped".to_string())?
                    .map_err(|e| format!("name lookup: {e}"))?
            }
        };
        let mut failed = "name lookup: no address".to_string();
        let mut connected = None;
        for address in addresses {
            match TcpStream::connect(address).await {
                Ok(stream) => {
                    connected = Some(stream);
                    break;
                }
                Err(e) => failed = format!("connect: {e}"),
            }
        }
        let stream = connected.ok_or(failed)?;
        stream.set_nodelay(true).map_err(|e| format!("connect: {e}"))?;
        Ok(match &self.tls {
            None => Box::new(stream),
            Some((tls, name)) => Box::new(tls.connect(name.clone(), stream).await.map_err(|e| format!("TLS: {e}"))?),
        })
    }

    /// `GET <resource base><path>` on a connection of its own. Dropping the future closes it. No
    /// error text carries the path or the token.
    pub async fn get(&self, path: &str, token: &str) -> Result<ResponseBody, String> {
        self.ask(path, token, None, read_reply).await
    }

    /// As [`get`](Self::get), with the reply's head and body handed on as they are read; the
    /// caller sends the end. Err also for a reply, or a next piece of one, that takes longer
    /// than `stall`.
    pub async fn get_pieces(&self, path: &str, token: &str, stall: Duration, parts: &Parts) -> Result<(), String> {
        self.ask(path, token, Some(stall), |response| stream_reply(response, stall, parts)).await
    }

    /// The request, on a connection of its own, and `read` of its response while that connection
    /// is driven.
    async fn ask<T, F: Future<Output = Result<T, String>>>(
        &self,
        path: &str,
        token: &str,
        stall: Option<Duration>,
        read: impl FnOnce(Response<Incoming>) -> F,
    ) -> Result<T, String> {
        let slash = if path.starts_with('/') { "" } else { "/" };
        let mut request = Request::get(format!("{}{slash}{path}", self.base_path))
            .header(HOST, &self.authority)
            .header(ACCEPT_ENCODING, "identity")
            .header(CONNECTION, "close");
        if !token.is_empty() {
            let mut value = HeaderValue::from_str(&format!("Bearer {token}"))
                .map_err(|_| "resource request: the bearer token cannot be sent")?;
            value.set_sensitive(true);
            request = request.header(AUTHORIZATION, value);
        }
        let request = request.body(Empty::<Bytes>::new()).map_err(|_| "resource request: unusable path")?;

        let stream = timeout(self.connect_timeout, self.connect())
            .await
            .map_err(|_| "resource request: the connect timed out".to_string())?
            .map_err(|e| format!("resource request: {e}"))?;
        let (mut sender, connection) =
            http1::handshake(TokioIo::new(stream)).await.map_err(|e| format!("resource request: {e}"))?;
        let reply = async move {
            let response = sender.send_request(request);
            let response = match stall {
                Some(stall) => unstalled(stall, response).await?,
                None => response.await,
            };
            read(response.map_err(|e| format!("resource reply: {e}"))?).await
        };
        tokio::pin!(reply);
        // The connection is driven here, so that a dropped request leaves nothing behind.
        tokio::select! {
            biased;
            result = &mut reply => result,
            // It has ended: what it delivered is still to be read.
            _ = connection => reply.await,
        }
    }
}

/// The head of a reply.
enum Opened {
    /// A status other than 200: whatever body it has is not read.
    Error(u16),
    Body(Incoming),
}

fn open_reply(response: Response<Incoming>) -> Result<Opened, String> {
    let status = response.status().as_u16();
    if status != 200 {
        return Ok(Opened::Error(status));
    }
    if let Some(coding) = response.headers().get(CONTENT_ENCODING) {
        if !coding.as_bytes().eq_ignore_ascii_case(b"identity") {
            // The host's own words stay out: they could repeat the token.
            let name =
                ["gzip", "zstd"].into_iter().find(|name| coding.as_bytes().eq_ignore_ascii_case(name.as_bytes()));
            return Err(format!("{CODING_REFUSED}{}", name.unwrap_or("unknown")));
        }
    }
    let body = response.into_body();
    if body.size_hint().lower() > MAX_BODY_BYTES as u64 {
        return Err(TOO_LARGE.into());
    }
    Ok(Opened::Body(body))
}

/// The next data of a body of which `length` bytes are read; None at its end.
async fn read_data(body: &mut Incoming, length: &mut usize) -> Result<Option<Bytes>, String> {
    while let Some(frame) = body.frame().await {
        if let Ok(data) = frame.map_err(|e| format!("resource reply: {e}"))?.into_data() {
            if data.len() > MAX_BODY_BYTES - *length {
                return Err(TOO_LARGE.into());
            }
            *length += data.len();
            return Ok(Some(data));
        }
    }
    Ok(None)
}

/// An error status is an answer with an empty body.
async fn read_reply(response: Response<Incoming>) -> Result<ResponseBody, String> {
    let mut reply = match open_reply(response)? {
        Opened::Error(status) => return Ok(ResponseBody { status, coding: 0, body: Vec::new() }),
        Opened::Body(body) => body,
    };
    let mut body = Vec::new();
    let mut length = 0;
    while let Some(data) = read_data(&mut reply, &mut length).await? {
        body.extend_from_slice(&data);
    }
    Ok(ResponseBody { status: 200, coding: 0, body })
}

async fn stream_reply(response: Response<Incoming>, stall: Duration, parts: &Parts) -> Result<(), String> {
    let mut body = match open_reply(response)? {
        Opened::Error(status) => return parts.send(Part::Head(status)).await,
        Opened::Body(body) => body,
    };
    parts.send(Part::Head(200)).await?;
    let mut length = 0;
    while let Some(data) = unstalled(stall, read_data(&mut body, &mut length)).await?? {
        parts.send(Part::Piece(data.to_vec())).await?;
    }
    Ok(())
}

/// TLS that trusts the authorities of `pem`, or the built-in Mozilla list when it is empty. A
/// section that cannot be read is passed over, as long as one authority is left.
fn connector(pem: &str) -> Result<TlsConnector, String> {
    let mut roots = RootCertStore::empty();
    if pem.is_empty() {
        roots.extend(webpki_roots::TLS_SERVER_ROOTS.iter().cloned());
    } else {
        roots.add_parsable_certificates(CertificateDer::pem_slice_iter(pem.as_bytes()).filter_map(Result::ok));
        if roots.is_empty() {
            return Err("the trusted authorities hold no usable certificate".into());
        }
    }
    let config = ClientConfig::builder_with_provider(Arc::new(rustls::crypto::ring::default_provider()))
        .with_safe_default_protocol_versions()
        .map_err(|e| format!("TLS: {e}"))?
        .with_root_certificates(roots)
        .with_no_client_auth();
    Ok(TlsConnector::from(Arc::new(config)))
}
