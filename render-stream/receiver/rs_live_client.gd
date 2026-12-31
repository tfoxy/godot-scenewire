class_name RsLiveClient
extends RefCounted
## The transport for render-stream/24: WebSocket, or WebTransport when use_web_transport is set.
## The Rust client helpers encode the hello and acknowledgements, validate descriptors, and decode
## host errors; the WebTransport protocol is the adapter's RsWebTransport.

const CREDIT_STAGES: Array[String] = ["submitted", "applied"]

signal tapped(screen_pos: Vector2, item: int, game_pos: Vector2)
signal input_echo_ended

## RsWebTransport.connect_outcome()'s values, as `connect_outcome` words them.
const WT_CONNECT_OUTCOMES: Array[String] = ["", "open", "no_answer", "failed"]

var movement_active: bool = false
var request_background: bool = false

## Input echo: the receiver sets this while its statistics run is positive. Off, taps keep no
## echo state and take_tap_echo() does nothing.
var input_echo_active: bool = false:
	set(active):
		# A new positive run can replace another without passing through run 0.
		_clear_tap_echo()
		input_echo_active = active
var _echo_tap_us: int = -1
var _echo_core: Object = null

## Set the descriptor's page/origin before connect_descriptor for host-relative URLs.
var origin: String = "http://127.0.0.1/"
var descriptor: Dictionary = {}
var resource_base: String = ""
var last_error: String = ""
var _protocol_core: RefCounted = null
var _descriptor_hello: String = ""

var peer: WebSocketPeer = null
var url: String = ""
var inbound_buffer_bytes: int = 0

## Set before opening to carry the session over WebTransport (render-stream.md "WebTransport").
## `url` is then the https URL, without the subprotocol query. A failed connect closes with a
## reason; there is no fallback to WebSocket.
var use_web_transport: bool = false
## Comma-separated SHA-256 hashes of acceptable server certificates. WebTransport needs one;
## connect_descriptor takes them from the descriptor.
var certificate_sha256: String = ""
## The WebTransport connect timeout.
var connect_timeout_ms: int = 10000
## 32 hex digits: the first 16 bytes of the destination connection ID of a WebTransport
## connection's first packets, for a host that forwards by it; 4 random bytes follow. Empty: a
## random ID. Every open() uses it and refuses anything else. WebSocket has no use for it.
var connection_id_prefix: String = ""
## How the last open()'s connect ended: "" until known, then "open", "no_answer" (the connect
## timeout passed) or "failed" (anything else). A later loss or close() does not change it.
var connect_outcome: String:
	get:
		_note_connect_outcome()
		return _connect_outcome
var _connect_outcome: String = ""
## The subprotocol the last WebSocket open() asked for.
var _ws_protocol: String = ""
## The RsWebTransport, once a WebTransport session was opened; `peer` is then null.
var _wt: RefCounted = null
## Its state as of the last open(), poll() or close(), as a WebSocketPeer's is of its last poll.
var _wt_state: WebSocketPeer.State = WebSocketPeer.STATE_CLOSED

## The standalone loopback authority and decimal port, or {} before any socket opens.
static func loopback_origin(target_url: String) -> Dictionary:
	if not target_url.begins_with("ws://"):
		return {}
	var authority: String = target_url.substr(5)
	var slash: int = authority.find("/")
	if slash >= 0:
		authority = authority.substr(0, slash)
	var host: String
	var port_text: String
	if authority.begins_with("127.0.0.1:"):
		host = "127.0.0.1"
		port_text = authority.substr(10)
	elif authority.begins_with("[::1]:"):
		host = "::1"
		port_text = authority.substr(6)
	else:
		return {}
	if port_text.is_empty():
		return {}
	var port: int = 0
	for index: int in port_text.length():
		var digit: int = port_text.unicode_at(index) - 48
		if digit < 0 or digit > 9:
			return {}
		port = port * 10 + digit
		if port > 65535:
			return {}
	if port == 0:
		return {}
	return {"host": host, "port": port}


## Opens the connection with the current subprotocol. The bearer token travels in the hello.
func open(target_url: String, inbound_bytes: int) -> Error:
	_descriptor_hello = ""
	url = target_url
	inbound_buffer_bytes = inbound_bytes
	_connect_outcome = ""
	var opened: Error = _open_web_transport() if use_web_transport else _open_web_socket()
	if opened != OK:
		_connect_outcome = "failed"
	return opened


func _open_web_socket() -> Error:
	_wt = null
	peer = WebSocketPeer.new()
	peer.inbound_buffer_size = inbound_buffer_bytes
	_ws_protocol = protocol_call("subprotocol", str(RsWire.VERSION))
	peer.supported_protocols = PackedStringArray([_ws_protocol])
	return peer.connect_to_url(url)


## Replaces any connection without waiting for the network; `url` keeps the caller's form.
func _open_web_transport() -> Error:
	peer = null
	_wt_state = WebSocketPeer.STATE_CLOSED
	# Also loads the adapter that registers RsWebTransport.
	var subprotocol: String = protocol_call("subprotocol", str(RsWire.VERSION))
	if _wt == null:
		if not ClassDB.class_exists("RsWebTransport"):
			last_error = "this receiver's adapter has no WebTransport"
			return ERR_UNAVAILABLE
		_wt = ClassDB.instantiate("RsWebTransport")
	var reason: String = _wt.call("open", web_transport_url(url, subprotocol), certificate_sha256, inbound_buffer_bytes, connect_timeout_ms, connection_id_prefix)
	if reason != "":
		last_error = reason
		return ERR_CANT_CONNECT
	_wt_state = WebSocketPeer.STATE_CONNECTING
	return OK


## `target` with the subprotocol as its `protocol` query parameter, which the host reads.
static func web_transport_url(target: String, subprotocol: String) -> String:
	var parts: PackedStringArray = target.get_slice("#", 0).split("?", true, 1)
	var query: PackedStringArray = []
	if parts.size() > 1:
		for pair: String in parts[1].split("&", false):
			if pair.get_slice("=", 0) != "protocol":
				query.append(pair)
	query.append("protocol=" + subprotocol)
	return parts[0] + "?" + "&".join(query)


## The session's RsWebTransport, for resource GETs; null on WebSocket.
func web_transport() -> RefCounted:
	return _wt


func selected_protocol() -> String:
	if _wt != null:
		return protocol_call("subprotocol", str(RsWire.VERSION))
	return peer.get_selected_protocol() if peer != null else ""


func poll() -> void:
	if _wt != null:
		_wt_state = _wt.call("state")
	elif peer != null:
		peer.poll()
	else:
		return
	_note_connect_outcome()
	var current: WebSocketPeer.State = state()
	if input_echo_active and current in [WebSocketPeer.STATE_CLOSING, WebSocketPeer.STATE_CLOSED]:
		end_input_echo()
	if not _descriptor_hello.is_empty() and current == WebSocketPeer.STATE_OPEN:
		_send(_descriptor_hello)
		_descriptor_hello = ""


func state() -> WebSocketPeer.State:
	if _wt != null:
		return _wt_state
	if peer == null:
		return WebSocketPeer.STATE_CLOSED
	return peer.get_ready_state()


## The owner's own connect clock ran out: records "no_answer" unless the connect already ended.
## Call it before close(), which would end a pending connect as "failed".
func give_up_connect() -> void:
	_note_connect_outcome()
	if _connect_outcome == "":
		_connect_outcome = "no_answer"


## Keeps the first known outcome. WebTransport's is the Rust client's record, which sees a session
## that opened and closed between two polls; a WebSocket shows that by its selected subprotocol.
func _note_connect_outcome() -> void:
	if _connect_outcome != "":
		return
	if _wt != null:
		_connect_outcome = WT_CONNECT_OUTCOMES[_wt.call("connect_outcome")]
	elif peer != null:
		if peer.get_selected_protocol() == _ws_protocol:
			_connect_outcome = "open"
		elif peer.get_ready_state() == WebSocketPeer.STATE_CLOSED:
			_connect_outcome = "failed"


## Sends one text on an open connection.
func _send(text: String) -> Error:
	if _wt != null:
		return OK if _wt.call("send_text", text) else ERR_CONNECTION_ERROR
	if peer == null or peer.get_ready_state() != WebSocketPeer.STATE_OPEN:
		return ERR_CONNECTION_ERROR
	return peer.send_text(text)


## Bytes a WebSocket still holds unsent. WebSocket only, which is all that rigid3d uses; a
## WebTransport session answers 0.
func outbound_buffered_amount() -> int:
	return peer.get_current_outbound_buffered_amount() if peer != null else 0


## Every packet available now, in order: {binary: bool, data: PackedByteArray}.
func take_packets() -> Array[Dictionary]:
	var out: Array[Dictionary] = []
	if _wt != null:
		# Only what is waiting now: a session seen closed has all its messages queued, and more
		# arriving during an open one wait for the next call.
		var waiting: int = _wt.call("available")
		for _i: int in waiting:
			var message: Variant = _wt.call("take_message")
			if message == null:
				break
			out.append(message)
		return out
	if peer == null:
		return out
	while peer.get_available_packet_count() > 0:
		var data: PackedByteArray = peer.get_packet()
		# was_string_packet() refers to the packet get_packet() just returned.
		var is_text: bool = peer.was_string_packet()
		out.append({"binary": not is_text, "data": data})
	return out


## Sends one control message as a text frame.
func send(message: Dictionary) -> Error:
	return _send(encode(message))


func close(code: int, reason: String) -> void:
	end_input_echo()
	# A connection still connecting must not open later and send the queued hello.
	_descriptor_hello = ""
	if _wt != null:
		if _wt.call("state") in [WebSocketPeer.STATE_CONNECTING, WebSocketPeer.STATE_OPEN]:
			_wt.call("close", code, reason)
			_wt_state = _wt.call("state")
	elif peer != null and peer.get_ready_state() in [WebSocketPeer.STATE_CONNECTING, WebSocketPeer.STATE_OPEN]:
		peer.close(code, reason)


## Drop the transport without letting WebSocket close flush an unfinished frame. WebSocket only,
## which is all that rigid3d uses; a WebTransport session is left as it is.
func abort() -> void:
	end_input_echo()
	if peer != null:
		peer.close(-1)


func end_input_echo() -> void:
	if input_echo_active:
		input_echo_active = false
		input_echo_ended.emit()


func close_code() -> int:
	if _wt != null:
		return _wt.call("close_code")
	return peer.get_close_code() if peer != null else -1


func close_reason() -> String:
	if _wt != null:
		return _wt.call("close_reason")
	return peer.get_close_reason() if peer != null else ""


static func item_meta_request(movement: bool, background: bool) -> Dictionary:
	return {
		"fields": ["instance_id", "mouse_filter"] if movement else ["mouse_filter"],
		"groups": ["scenewire_background_root"] if background else [],
		"meta_keys": [],
	}


static func encode(message: Dictionary) -> String:
	return JSON.stringify(message, "", false)


## Whether text is a 64-digit lowercase hex token or manifest digest.
static func is_hex64(text: String) -> bool:
	if text.length() != 64:
		return false
	for i: int in text.length():
		var c: String = text[i]
		if not ((c >= "0" and c <= "9") or (c >= "a" and c <= "f")):
			return false
	return true


static func ack(stream_id: String, seq: int, stage: String, t_us: int) -> Dictionary:
	return {"type": "ack", "stream_id": stream_id, "seq": seq, "stage": stage, "t_us": t_us}


static func resync(stream_id: String, seq: int, reason: String) -> Dictionary:
	return {"type": "resync", "stream_id": stream_id, "seq": seq, "reason": reason}


## Shared Rust protocol seam. The cached handle carries no scene or per-frame applier.
func protocol_call(method: String, input: String) -> String:
	if _protocol_core == null:
		last_error = RsRustApplier.load_core(RsRustApplier.DEFAULT_EXTENSION)
		if last_error != "":
			return JSON.stringify({"error": last_error})
		_protocol_core = ClassDB.instantiate("RsCore")
	var result: String = _protocol_core.call(method, input)
	return result


## Opens one descriptor connection. poll/take_packets retain their platform I/O contract.
## The Rust core resolves/validates the descriptor and constructs its /24 hello.
func connect_descriptor(d: Dictionary) -> Error:
	var resolved: Variant = JSON.parse_string(protocol_call("resolve_descriptor", JSON.stringify({"descriptor": d, "origin": origin})))
	if not resolved is Dictionary:
		last_error = "invalid descriptor"
		return ERR_INVALID_PARAMETER
	var result: Dictionary = resolved
	if result.has("error"):
		last_error = str(result["error"])
		return ERR_INVALID_PARAMETER
	var wire_version: int = RsWire.as_int(result["protocol"])
	if wire_version != RsWire.VERSION:
		last_error = "connect_descriptor requires protocol 24"
		return ERR_INVALID_PARAMETER
	var target: String = str(result["url"])
	if use_web_transport:
		var endpoint: Dictionary = result.get("webTransport", {})
		var hashes: Array = endpoint.get("certificateHashes", [])
		if hashes.is_empty():
			last_error = "use_web_transport needs a descriptor with webTransport.certificateHashes"
			return ERR_INVALID_PARAMETER
		target = str(endpoint["url"])
		certificate_sha256 = ",".join(PackedStringArray(hashes))
	descriptor = result
	resource_base = str(descriptor["resourceBase"])
	var presentation: Array = descriptor.get("presentation", [640, 360])
	var err: Error = open(target, 16777216)
	if err != OK:
		return err
	_descriptor_hello = protocol_call("client_hello", JSON.stringify({
		"protocol": RsWire.VERSION, "creditWindow": 2, "token": descriptor["token"],
		"backing": presentation, "css": presentation, "dprMilli": 1000, "gpuFormats": "none",
		"itemMeta": item_meta_request(movement_active, request_background),
		"inputEcho": descriptor.get("inputEcho") == true,
	}))
	last_error = ""
	return OK


## The view supplies presentation coordinates. Singular mappings emit nothing.
func tap(screen_pos: Vector2, core: Object) -> void:
	var point: PackedFloat64Array = core.call("to_game", screen_pos.x, screen_pos.y)
	if point.size() == 3:
		if input_echo_active:
			# The tap's recognition time, on the clock presentation is measured with.
			_echo_tap_us = Time.get_ticks_usec()
			_echo_core = core
		tapped.emit(screen_pos, int(point[0]), Vector2(point[1], point[2]))


func _clear_tap_echo() -> void:
	_echo_tap_us = -1
	_echo_core = null


## Input echo: a tag {stream_id, run, seq} for the tap `tapped` just emitted, for the game's own
## input path to carry (render-stream.md "Input echo"). One tag per tap; null without a grant,
## a ready record, an active run or a tap to tag. The call time is kept as the send time.
func take_tap_echo() -> Variant:
	var tap_us: int = _echo_tap_us
	var core: Object = _echo_core
	_clear_tap_echo()
	if not input_echo_active or tap_us < 0 or core == null:
		return null
	var answer: Dictionary = core.call("input_echo", {"op": "mint", "tap_us": tap_us, "send_us": Time.get_ticks_usec()})
	var tag: Variant = answer.get("tag")
	if not tag is Dictionary:
		return null
	var minted: Dictionary = tag
	return {"stream_id": str(minted["stream_id"]), "run": RsWire.as_int(minted["run"]), "seq": RsWire.as_int(minted["seq"])}


## Sends a control message the Rust core encoded.
func send_text(text: String) -> Error:
	return _send(text)


func send_ack(stream_id: String, seq: int, stage: String, t_us: int) -> Error:
	if state() != WebSocketPeer.STATE_OPEN:
		return ERR_CONNECTION_ERROR
	return _send(protocol_call("encode_ack", JSON.stringify({"stream_id": stream_id, "seq": seq, "stage": stage, "t_us": t_us})))


func host_error(text: String) -> Dictionary:
	var parsed: Dictionary = JSON.parse_string(protocol_call("parse_host_error", text))
	return parsed


## Replace the queued descriptor hello with the view's actual platform facts before polling.
func queue_descriptor_hello(facts: Dictionary) -> void:
	_descriptor_hello = protocol_call("client_hello", JSON.stringify(facts))
