class_name RsResourceFetcher
extends RefCounted
## The live receiver's HTTP fetcher for out-of-band texture payloads ("Apply
## order per transaction" step 2, G2c2; render-stream.md "Out-of-band resources"): `GET <http_path><hash>`
## on the WebSocket's own loopback host and port, sequentially, on ONE keep-alive HTTPClient
## (core/io/http_client_tcp.h:73, read chunk 65536), polled from the receiver's _process so the
## rendered loop keeps presenting the previous state while a fetch runs.
##
## start(hashes) queues one transaction's misses; poll() advances them; done() is true once every
## queued hash has a result or one failed. Each result is {hash, status, bytes, data, start_us,
## end_us, delay_us, headers, error}: `start_us` is when the request was issued (after the injected
## delay), `end_us` when the body was complete, `headers` the response's Content-Type,
## Content-Length, Cache-Control and ETag. A stale keep-alive gets one fresh connection before
## response headers complete. HTTP 408, 429 and 503 back off until cancelled. Other HTTP failures,
## connection errors and attempts exceeding `timeout_ms` stop the queue. Verification, decoding and the
## cache are RsResourceCache's (add_fetched), never this class's.
##
## `no_second_try` (off by default; a rigid3d version 2 receiver sets it): a stale keep-alive gets
## no fresh connection, so the first timeout or lost connection stops the queue, HTTP 408 and 429
## are failures, and the backoff after a 503 keeps the deadline of the hash's first request.
##
## `max_body_bytes` (0: off; a rigid3d version 2 receiver sets the session's max_payload_bytes):
## no body may be longer, whether as declared by Content-Length, as received (a coded body too)
## or as decoded. The first two stop the read before the bytes are kept. A 200 over the limit is
## `resource-invalid`. A chunked response is checked per HTTP chunk, which HTTPClient holds whole
## (at most 16 MiB) before handing it over.
##
## G8kz (render-stream.md "Out-of-band resources"): a native fetcher sends
## `Accept-Encoding: <accept_encoding>` ("zstd, gzip" by default; "" sends none) and decodes a
## 200 whose `Content-Encoding` is zstd or gzip with PackedByteArray.decompress_dynamic
## (FileAccess.COMPRESSION_ZSTD / COMPRESSION_GZIP; core/io/compression.cpp). Godot's HTTPClient
## decodes nothing itself (only HTTPRequest does, and only gzip/deflate). `bytes` is the decoded
## (identity) length, `wire_bytes` the body as it crossed the wire, `content_encoding` what the
## response named ("identity" when none), `decode_us` the decode time. A body that does not decode,
## or a coding the receiver did not ask for, is `resource-invalid`; the hash is verified by the
## cache on the decoded bytes, as for any payload.
##
## Two Godot 4.5.1 HTTPClient facts this relies on (memory: godot-httpclient-framing-gotchas):
## request() needs its headers argument passed explicitly, and a bodyless response is framed by
## its explicit Content-Length: 0 (rs_ws always sends one), so the next GET on the same connection
## frames correctly.
##
## `delay_ms` (RS_RECEIVER_FETCH_DELAY_MS) is an injected wait before each fetch, timed against
## Time.get_ticks_msec(), never a blocked main loop. Nothing here touches the RenderingServer.
##
## `auth_token`, when non-empty, is sent as
## "Authorization: Bearer <auth_token>" on every GET. A missing or wrong token gets HTTP 401 from
## the host, which falls straight through the existing "non-200 status" rule above into
## resource-unavailable -- no separate handling needed.
##
## use_web_transport() sends every GET over a WebTransport session instead, each on its own stream
## (render-stream.md "Out-of-band resources"); only the byte source changes. A reply names a status
## and a coding, so `headers` holds Content-Length and, for a coded body, Content-Encoding. The
## session refuses a coding this receiver did not ask for before the body, so that result has no
## bytes and no Content-Length.
##

const READ_CHUNK: int = 65536
## A bound on the polls one poll() call makes (each one non-blocking).
const MAX_POLLS_PER_CALL: int = 64
## The largest decoded body a coded response may declare (a bound on a hostile frame header).
const MAX_DECODED_BYTES: int = 1 << 30
const KEPT_HEADERS: Array[String] = ["Content-Type", "Content-Length", "Cache-Control", "ETag", "Content-Encoding", "Vary", "Transfer-Encoding", "Connection"]
## RsWebTransport's answer to a GET whose session ended or was replaced.
const SESSION_CLOSED: String = "session closed"
## Starts its answer to a 200 in a coding the GET did not accept; the coding's name follows.
const CODING_REFUSED: String = "resource reply: coding not accepted: "

var host: String = ""
var port: int = 0
var scheme: String = "http"
var path_prefix: String = "/resources/sha256/"
var timeout_ms: int = 10000
var delay_ms: int = 0
## HTTPClient never follows Location. Strict callers reject at headers, before reading a body.
var reject_redirects: bool = false
var no_second_try: bool = false
var max_body_bytes: int = 0
var auth_token: String = ""
## G8kz: the Accept-Encoding value sent by the native HTTPClient path ("" = none).
var accept_encoding: String = "zstd, gzip"

var results: Array[Dictionary] = []
var error: String = ""

var _client: HTTPClient = null
var _issue_frame: int = 0
var _queue: Array[String] = []
var _phase: String = "idle"  # idle | delay | connecting | requesting | body | retry
var _reused: bool = false
var _retry_ms: int = 250
var _current: Dictionary = {}
var _delay_until_msec: int = 0
var _deadline_msec: int = 0
var _connects: int = 0
var _http_poll_error: Error = OK
## The RsWebTransport every GET goes over, or null for HTTP.
var _wt: RefCounted = null
## The running GET's request id on it, or 0.
var _wt_id: int = 0
var _session_lost: bool = false


func _init(target_host: String, target_port: int, prefix: String, timeout: int, delay: int, token: String = "") -> void:
	host = target_host
	port = target_port
	path_prefix = prefix
	timeout_ms = timeout
	delay_ms = delay
	auth_token = token



## Every GET of this fetcher goes over `session` (an RsWebTransport); host, port and scheme are
## then unused. Call before start().
func use_web_transport(session: RefCounted) -> void:
	_wt = session


## Whether the queue failed because the WebTransport session ended under it.
func session_lost() -> bool:
	return _session_lost


## Queues `hashes` (fetched in this order). Clears the previous results.
func start(hashes: Array[String]) -> void:
	_cancel_wt_get()
	_session_lost = false
	results.clear()
	error = ""
	_queue = hashes.duplicate()
	_next()


## True when nothing is queued or running (every result is in, or an error stopped the queue).
func done() -> bool:
	return _phase == "idle"


## While backing off, the receiver can drop a GET superseded by a newer state.
func retry_hash() -> String:
	return _current["hash"] if _phase == "retry" else ""


## A newer state will requeue its own misses. Preserve a wanted retry's
## deadline and completed bodies it can use, but never suppress a failure.
func retain_needed(misses: Array[String]) -> void:
	var needed := {}
	for hash_name: String in misses:
		needed[hash_name] = true
	results = results.filter(func(result: Dictionary) -> bool:
		return result["error"] != "" or needed.has(result["hash"]))
	if _phase == "retry":
		_queue.clear()
		if not needed.has(retry_hash()):
			cancel()


## Forgets the completed bodies; each result keeps everything else.
func drop_bodies() -> void:
	for result: Dictionary in results:
		result["data"] = PackedByteArray()


## TCP connections made so far (1 while keep-alive holds).
func connects() -> int:
	return _connects


## Drops whatever is running or queued (a reconnect starts a fresh session).
func cancel() -> void:
	_queue.clear()
	_current = {}
	_phase = "idle"
	_session_lost = false
	_disconnect()


## Ends whatever carries the current GET.
func _disconnect() -> void:
	_cancel_wt_get()
	if _client != null:
		_client.close()
		_client = null


func _cancel_wt_get() -> void:
	if _wt_id != 0:
		_wt.call("cancel_resource", _wt_id)
		_wt_id = 0


func _next() -> void:
	if error != "" or _queue.is_empty():
		_phase = "idle"
		return
	var hash: String = _queue.pop_front()
	_retry_ms = 250
	_current = {
		"hash": hash, "status": null, "bytes": 0, "data": PackedByteArray(), "start_us": 0,
		"end_us": 0, "delay_us": 0, "headers": {}, "error": "",
		"wire_bytes": 0, "content_encoding": "identity", "decode_us": 0,
	}
	if delay_ms > 0:
		_delay_until_msec = Time.get_ticks_msec() + delay_ms
		_current["delay_us"] = delay_ms * 1000
		_phase = "delay"
	else:
		_issue()


func _fail(detail: String) -> void:
	_trace("failure")
	_current["end_us"] = Time.get_ticks_usec()
	_current["error"] = RsWire.err("resource-unavailable", detail)
	error = _current["error"]
	results.append(_current)
	_current = {}
	_queue.clear()
	_phase = "idle"
	_disconnect()


## Starts the current fetch: on the open connection if it is still connected, else a new one.
func _issue() -> void:
	var first: bool = _current["start_us"] == 0
	if first:
		_current["start_us"] = Time.get_ticks_usec()
	_reused = false
	_http_poll_error = OK
	if first or not no_second_try:
		_deadline_msec = Time.get_ticks_msec() + timeout_ms
	if _wt != null:
		_wt_id = _wt.call("request_resource", path_prefix + str(_current["hash"]), auth_token, accept_encoding)
		_phase = "requesting"
		return
	if _client != null:
		_client.poll()
		if _client.get_status() == HTTPClient.STATUS_CONNECTED:
			_reused = true
			_request()
			return
		_client.close()
	_client = HTTPClient.new()
	_client.read_chunk_size = READ_CHUNK
	var tls: TLSOptions = TLSOptions.client() if scheme == "https" else null
	var err: Error = _client.connect_to_host(host, port, tls)
	_connects += 1
	if err != OK:
		_fail("connect_to_host(%s:%d): %s" % [host, port, error_string(err)])
		return
	_phase = "connecting"


## HTTPClient hides partial headers. A GET on a reused socket is safe to repeat
## until the header block is complete. The new socket cannot take this path again.
func _request_failed(detail: String) -> void:
	if not _reused or no_second_try:
		_fail(detail)
		return
	_client.close()
	_client = null
	_issue()


func _backoff(code: int) -> void:
	# Discard any error body with its connection. The next attempt gets a fresh deadline.
	_disconnect()
	_phase = "retry"
	_delay_until_msec = Time.get_ticks_msec() + _retry_ms
	print("[receiver-fetch] HTTP %d for %s, retry in %d ms" % [code, _current["hash"], _retry_ms])
	_retry_ms = mini(_retry_ms * 2, 4000)


func _request() -> void:
	var hash: String = _current["hash"]
	# The headers argument is not optional in 4.5.1 (a parse error without it).
	var headers := PackedStringArray()
	if auth_token != "":
		headers.append("Authorization: Bearer " + auth_token)
	# A browser owns Accept-Encoding (a forbidden request header) and decodes the body itself.
	if accept_encoding != "":
		headers.append("Accept-Encoding: " + accept_encoding)
	var err: Error = _client.request(HTTPClient.METHOD_GET, path_prefix + hash, headers)
	if err != OK:
		_request_failed("GET %s%s: request() %s" % [path_prefix, hash, error_string(err)])
		return
	_phase = "requesting"


## Advances the running fetch; call once per _process. Within one call it keeps polling while that
## makes progress without waiting (a body chunk read, a response completed, the next GET issued on
## the open connection), and stops at the first poll that has to wait for the network or the
## delay, so a fetch costs about one frame, not one frame per HTTPClient state. Returns done().
func poll() -> bool:
	for _i: int in MAX_POLLS_PER_CALL:
		var before: String = "%s/%d/%d/%d" % [_phase, results.size(), _current_size(), _queue.size()]
		_poll_once()
		var after: String = "%s/%d/%d/%d" % [_phase, results.size(), _current_size(), _queue.size()]
		if done() or before == after:
			break
	return done()


func _current_size() -> int:
	if _current.is_empty():
		return -1
	var data: PackedByteArray = _current["data"]
	return data.size()


func _poll_once() -> bool:
	if _phase == "idle":
		return true
	if _phase == "delay" or _phase == "retry":
		if no_second_try and _phase == "retry" and Time.get_ticks_msec() > _deadline_msec:
			_fail("GET %s%s: no complete response within %d ms (RS_RECEIVER_FETCH_TIMEOUT_MS)" % [path_prefix, _current["hash"], timeout_ms])
		elif Time.get_ticks_msec() >= _delay_until_msec:
			_issue()
		return done()
	if Time.get_ticks_msec() > _deadline_msec:
		var detail := "GET %s%s: no complete response within %d ms (RS_RECEIVER_FETCH_TIMEOUT_MS)" % [path_prefix, _current["hash"], timeout_ms]
		if _phase == "requesting" and _wt == null:
			_request_failed(detail)
		else:
			_fail(detail)
		return done()
	if _wt != null:
		_poll_web_transport()
		return done()
	# Read buffered data before checking the connection again. A TLS peer
	# can close after sending the final record while HTTPClient still has
	# more than one read chunk to drain. poll() may discard that tail.
	if _phase == "body" and _client.get_status() == HTTPClient.STATUS_BODY:
		var before := _current_size()
		_read_body(HTTPClient.STATUS_BODY)
		if _phase != "body" or _current_size() != before:
			return done()
	_http_poll_error = _client.poll()
	var status: HTTPClient.Status = _client.get_status()
	match _phase:
		"connecting":
			if status == HTTPClient.STATUS_CONNECTED:
				_request()
			elif status != HTTPClient.STATUS_CONNECTING and status != HTTPClient.STATUS_RESOLVING:
				_fail("cannot connect to %s:%d (HTTPClient status %d)" % [host, port, status])
		"requesting":
			if status == HTTPClient.STATUS_BODY or status == HTTPClient.STATUS_CONNECTED:
				var code: int = _client.get_response_code()
				if code == 503 or (code in [408, 429] and not no_second_try):
					_backoff(code)
					return false
				_headers_ready()
				if reject_redirects and code >= 300 and code < 400:
					_fail("resource redirect rejected (HTTP %d)" % code)
					return true
				var declared: int = _current["body_length"]
				if max_body_bytes > 0 and declared > max_body_bytes:
					_fail_oversize("Content-Length %d" % declared)
					return true
				_phase = "body"
				_read_body(status)
			elif status != HTTPClient.STATUS_REQUESTING:
				_request_failed("GET %s%s: connection lost while requesting (HTTPClient status %d)" % [path_prefix, _current["hash"], status])
		"body":
			_read_body(status)
	return done()


## Takes the running GET's reply, skipping those of replaced or cancelled requests.
func _poll_web_transport() -> void:
	var reply: Variant = _wt.call("take_response")
	while reply != null and RsWire.as_int(reply["id"]) != _wt_id:
		reply = _wt.call("take_response")
	if reply == null:
		return
	var answer: Dictionary = reply
	# Answered: nothing to cancel.
	_wt_id = 0
	if answer.has("error"):
		var reason: String = answer["error"]
		if reason.begins_with(CODING_REFUSED):
			var refused: String = reason.trim_prefix(CODING_REFUSED)
			_current["status"] = 200
			_current["headers"] = {"Content-Encoding": refused}
			_current["content_encoding"] = refused
			_fail_unasked(refused)
			return
		_session_lost = reason == SESSION_CLOSED
		_fail("GET %s%s: %s" % [path_prefix, _current["hash"], reason])
		return
	var code: int = answer["status"]
	if code == 503:
		_backoff(code)
		return
	var data: PackedByteArray = answer["data"]
	var coding: int = answer["coding"]
	var headers: Dictionary = {"Content-Length": str(data.size())}
	if coding != 0:
		headers["Content-Encoding"] = {1: "gzip", 2: "zstd"}.get(coding, "coding %d" % coding)
	_current["status"] = code
	_current["headers"] = headers
	_current["data"] = data
	_trace("reply")
	_complete()


func _headers_ready() -> void:
	_current["status"] = _client.get_response_code()
	_current["body_length"] = _client.get_response_body_length()
	_current["chunked"] = _client.is_response_chunked()
	var all: Dictionary = _client.get_response_headers_as_dictionary()
	# Header names are case-insensitive. Record kept headers under the spelling rs_ws uses.
	var by_lower: Dictionary = {}
	for key: Variant in all:
		var text: String = str(key)
		by_lower[text.to_lower()] = all[key]
	var kept: Dictionary = {}
	for name: String in KEPT_HEADERS:
		if all.has(name):
			kept[name] = all[name]
		elif by_lower.has(name.to_lower()):
			kept[name] = by_lower[name.to_lower()]
	_current["headers"] = kept
	_trace("headers")


## Opt-in framing diagnostics; never include request headers or credentials.
func _trace(stage: String) -> void:
	if RsConfig.get_env("RS_RECEIVER_FETCH_TRACE") != "1" or _current.is_empty():
		return
	var headers: Dictionary = _current.get("headers", {})
	print("[receiver-fetch] %s code=%s length=%s transfer=%s encoding=%s connection=%s bytes=%d status=%d poll_error=%s elapsed_ms=%.3f" % [
		stage, str(_current.get("status")), str(headers.get("Content-Length", "absent")),
		str(headers.get("Transfer-Encoding", "absent")), str(headers.get("Content-Encoding", "identity")),
		str(headers.get("Connection", "absent")), _current_size(), _client.get_status() if _client != null else -1,
		error_string(_http_poll_error),
		(Time.get_ticks_usec() - RsWire.as_int(_current.get("start_us", 0))) / 1000.0])


func _read_body(status: HTTPClient.Status) -> void:
	if status == HTTPClient.STATUS_BODY:
		var chunk: PackedByteArray = _client.read_response_body_chunk()
		if chunk.size() > 0:
			var data: PackedByteArray = _current["data"]
			if max_body_bytes > 0 and data.size() + chunk.size() > max_body_bytes:
				_fail_oversize("a body of over %d bytes" % max_body_bytes)
				return
			data.append_array(chunk)
			_current["data"] = data
		if _client.get_status() != HTTPClient.STATUS_BODY:
			_trace("body-read-ended")
		# Consume the framing result before poll() can replace CONNECTED with a socket error
		# when a Connection: close peer has already sent FIN after the complete response.
		status = _client.get_status()
		if status == HTTPClient.STATUS_BODY:
			return
	if status != HTTPClient.STATUS_CONNECTED and status != HTTPClient.STATUS_DISCONNECTED:
		_fail("GET %s%s: connection lost while reading the body (HTTPClient status %d)" % [path_prefix, _current["hash"], status])
		return
	var data: PackedByteArray = _current["data"]
	var body_length: int = _current["body_length"]
	var chunked: bool = _current["chunked"]
	if (body_length >= 0 and data.size() != body_length) or (chunked and status == HTTPClient.STATUS_DISCONNECTED):
		_fail("GET %s%s: truncated response body (%d bytes, Content-Length %d, chunked %s)" % [path_prefix, _current["hash"], data.size(), body_length, chunked])
		return
	_complete()


## The whole body is in `_current`: check the status, decode, and start the next GET.
func _complete() -> void:
	var data: PackedByteArray = _current["data"]
	_current["bytes"] = data.size()
	_current["wire_bytes"] = data.size()
	_current["end_us"] = Time.get_ticks_usec()
	var code: int = _current["status"]
	if code != 200:
		_fail("GET %s%s answered HTTP %d" % [path_prefix, _current["hash"], code])
		return
	if not _decode_content_encoding():
		return
	var headers: Dictionary = _current["headers"]
	for directive: String in str(headers.get("Connection", "")).split(","):
		if directive.strip_edges().to_lower() == "close":
			_client.close()
			break
	results.append(_current)
	_current = {}
	_next()


## A body longer than max_body_bytes. Another status than 200 is reported as itself.
func _fail_oversize(what: String) -> void:
	var hash: String = _current["hash"]
	var code: int = _current["status"]
	_current["data"] = PackedByteArray()
	if code != 200:
		_fail("GET %s%s answered HTTP %d" % [path_prefix, hash, code])
		return
	_fail_invalid("GET %s%s: %s, over the session's max_payload_bytes %d" % [path_prefix, hash, what, max_body_bytes])


## G8kz: decodes the current 200's body per its Content-Encoding (the native HTTPClient path).
## Returns false after _fail() when the coding is not one this fetcher asked for or the body does
## not decode.
func _decode_content_encoding() -> bool:
	var headers: Dictionary = _current["headers"]
	var coding: String = str(headers.get("Content-Encoding", "")).strip_edges().to_lower()
	if coding == "" or coding == "identity":
		return true
	var mode: int = -1
	if coding == "zstd" and accept_encoding.contains("zstd"):
		mode = FileAccess.COMPRESSION_ZSTD
	elif coding == "gzip" and accept_encoding.contains("gzip"):
		mode = FileAccess.COMPRESSION_GZIP
	var hash: String = _current["hash"]
	_current["content_encoding"] = coding
	if mode < 0:
		_fail_unasked(coding)
		return false
	var start_us: int = Time.get_ticks_usec()
	var coded: PackedByteArray = _current["data"]
	var plain: PackedByteArray = PackedByteArray()
	var ceiling: int = mini(max_body_bytes, MAX_DECODED_BYTES) if max_body_bytes > 0 else MAX_DECODED_BYTES
	if mode == FileAccess.COMPRESSION_ZSTD:
		var size: int = zstd_content_size(coded)
		if max_body_bytes > 0 and size > ceiling:
			_fail_oversize("a Content-Encoding %s body that decodes to %d bytes" % [coding, size])
			return false
		if size > 0 and size <= ceiling:
			plain = coded.decompress(size, mode)
			if plain.size() != size:
				plain = PackedByteArray()
	else:
		plain = coded.decompress_dynamic(ceiling, mode)
	_current["decode_us"] = Time.get_ticks_usec() - start_us
	if plain.is_empty():
		if max_body_bytes > 0:
			_current["data"] = PackedByteArray()
		var over: String = " within max_payload_bytes %d" % max_body_bytes if max_body_bytes > 0 else ""
		_fail_invalid("GET %s%s: the Content-Encoding %s body (%d B) does not decode%s" % [path_prefix, hash, coding, coded.size(), over])
		return false
	_current["data"] = plain
	_current["bytes"] = plain.size()
	return true


## The Frame_Content_Size of a zstd frame (RFC 8878 3.1.1.1), or -1 when the bytes are not a zstd
## frame or its header names none.
static func zstd_content_size(frame: PackedByteArray) -> int:
	if frame.size() < 6 or frame[0] != 0x28 or frame[1] != 0xB5 or frame[2] != 0x2F or frame[3] != 0xFD:
		return -1
	var descriptor: int = frame[4]
	var single_segment: bool = (descriptor >> 5) & 1 == 1
	var field: int = descriptor >> 6
	var offset: int = 5 + (0 if single_segment else 1) + [0, 1, 2, 4][descriptor & 3]
	if field == 0 and not single_segment:
		return -1
	var width: int = 1 if field == 0 else [1, 2, 4, 8][field]
	if frame.size() < offset + width:
		return -1
	match width:
		1:
			return frame.decode_u8(offset)
		2:
			return frame.decode_u16(offset) + 256
		4:
			return frame.decode_u32(offset)
	var wide: int = frame.decode_s64(offset)
	return wide if wide > 0 else -1


func _fail_unasked(coding: String) -> void:
	_fail_invalid("GET %s%s: Content-Encoding %s, which this receiver did not ask for (Accept-Encoding: %s)" % [path_prefix, _current["hash"], coding, accept_encoding])


## G8kz: _fail() with the resource-invalid code (a body that arrived but cannot be used).
func _fail_invalid(detail: String) -> void:
	_fail(detail)
	var failed: Dictionary = results[results.size() - 1]
	failed["error"] = RsWire.err("resource-invalid", detail)
	error = failed["error"]



## Adapt an absolute resourceBase to HTTPClient's host/port/path/TLS interface.
## This is called before start(); Rust has already resolved the descriptor's relative URLs.
func configure_base(base: String) -> Error:
	var pattern: RegEx = RegEx.create_from_string("^(https?)://(\\[[^\\]]+\\]|[^/:?#]+)(?::([0-9]+))?([^?#]*)$")
	var matched: RegExMatch = pattern.search(base)
	if matched == null:
		return ERR_INVALID_PARAMETER
	var next_scheme: String = matched.get_string(1)
	var next_port: int = 443 if next_scheme == "https" else 80
	if matched.get_string(3) != "":
		next_port = matched.get_string(3).to_int()
	if next_port < 1 or next_port > 65535:
		return ERR_INVALID_PARAMETER
	scheme = next_scheme
	host = matched.get_string(2).trim_prefix("[").trim_suffix("]")
	port = next_port
	path_prefix = matched.get_string(4) + path_prefix
	return OK
