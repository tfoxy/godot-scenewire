class_name RsLiveClient
extends RefCounted
## WebSocket transport for render-stream/24. The Rust client helpers encode the
## hello and acknowledgements, validate descriptors, and decode host errors.

const CREDIT_STAGES: Array[String] = ["submitted", "applied"]

signal tapped(screen_pos: Vector2, item: int, game_pos: Vector2)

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


## Opens the socket with the current subprotocol. The bearer token travels in the hello.
func open(target_url: String, inbound_bytes: int) -> Error:
	_descriptor_hello = ""
	url = target_url
	inbound_buffer_bytes = inbound_bytes
	peer = WebSocketPeer.new()
	peer.inbound_buffer_size = inbound_bytes
	peer.supported_protocols = PackedStringArray([protocol_call("subprotocol", str(RsWire.VERSION))])
	return peer.connect_to_url(target_url)


func poll() -> void:
	if peer != null:
		peer.poll()
		if not _descriptor_hello.is_empty() and peer.get_ready_state() == WebSocketPeer.STATE_OPEN:
			peer.send_text(_descriptor_hello)
			_descriptor_hello = ""


func state() -> WebSocketPeer.State:
	if peer == null:
		return WebSocketPeer.STATE_CLOSED
	return peer.get_ready_state()


## Every packet available now, in order: {binary: bool, data: PackedByteArray}.
func take_packets() -> Array[Dictionary]:
	var out: Array[Dictionary] = []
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
	if peer == null or peer.get_ready_state() != WebSocketPeer.STATE_OPEN:
		return ERR_CONNECTION_ERROR
	return peer.send_text(encode(message))


func close(code: int, reason: String) -> void:
	if peer != null and peer.get_ready_state() == WebSocketPeer.STATE_OPEN:
		peer.close(code, reason)


func close_code() -> int:
	return peer.get_close_code() if peer != null else -1


func close_reason() -> String:
	return peer.get_close_reason() if peer != null else ""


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
	descriptor = result
	resource_base = str(descriptor["resourceBase"])
	var presentation: Array = descriptor.get("presentation", [640, 360])
	var err: Error = open(str(descriptor["url"]), 16777216)
	if err != OK:
		return err
	_descriptor_hello = protocol_call("client_hello", JSON.stringify({
		"protocol": RsWire.VERSION, "creditWindow": 2, "token": descriptor["token"],
		"backing": presentation, "css": presentation, "dprMilli": 1000, "gpuFormats": "none",
		"itemMeta": {"fields": ["mouse_filter"], "groups": [], "meta_keys": []},
	}))
	last_error = ""
	return OK


## The view supplies presentation coordinates. Singular mappings emit nothing.
func tap(screen_pos: Vector2, core: Object) -> void:
	var point: PackedFloat64Array = core.call("to_game", screen_pos.x, screen_pos.y)
	if point.size() == 3:
		tapped.emit(screen_pos, int(point[0]), Vector2(point[1], point[2]))


func send_ack(stream_id: String, seq: int, stage: String, t_us: int) -> Error:
	if peer == null or peer.get_ready_state() != WebSocketPeer.STATE_OPEN:
		return ERR_CONNECTION_ERROR
	return peer.send_text(protocol_call("encode_ack", JSON.stringify({"stream_id": stream_id, "seq": seq, "stage": stage, "t_us": t_us})))


func host_error(text: String) -> Dictionary:
	var parsed: Dictionary = JSON.parse_string(protocol_call("parse_host_error", text))
	return parsed


## Replace the queued descriptor hello with the view's actual platform facts before polling.
func queue_descriptor_hello(facts: Dictionary) -> void:
	_descriptor_hello = protocol_call("client_hello", JSON.stringify(facts))
