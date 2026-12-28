extends SceneTree
## RsResourceFetcher.max_body_bytes against a local HTTP stub: a body over the ceiling as
## declared, as received without a declared length, or as decoded is refused, a body exactly at it
## is taken, and with the ceiling off (the default) nothing changes. The gzip and zstd cases whose
## coded body is small need no capture host or renderer. Run:
##   godot --headless --path receiver --script res://tests/fetcher_limit_selftest.gd

const LIMIT: int = 4096

var _server := TCPServer.new()
var _peer: StreamPeerTCP
var _request := PackedByteArray()
var _response := PackedByteArray()
var _sent: int = 0
var _failures: int = 0
var _checks: int = 0
var _body := PackedByteArray()
var _framing: String = "length"
var _coding: String = ""
var _status: int = 200


func _initialize() -> void:
	if _server.listen(0, "127.0.0.1") != OK:
		print("[fetcher-limit-selftest] FAIL: cannot listen on loopback")
		quit(1)
		return
	_run.call_deferred()


func _response_bytes() -> PackedByteArray:
	var data: PackedByteArray = _body
	var head: String = "HTTP/1.1 %d X\r\nConnection: close\r\n" % _status
	if _coding == "gzip":
		data = _body.compress(FileAccess.COMPRESSION_GZIP)
		head += "Content-Encoding: gzip\r\n"
	elif _coding == "zstd":
		data = _body.compress(FileAccess.COMPRESSION_ZSTD)
		head += "Content-Encoding: zstd\r\n"
	if _framing == "length":
		head += "Content-Length: %d\r\n" % data.size()
	elif _framing == "chunked":
		# Many HTTP chunks, each under the ceiling: only their sum can be over it.
		head += "Transfer-Encoding: chunked\r\n"
		var framed := PackedByteArray()
		var at: int = 0
		while at < data.size():
			var piece: PackedByteArray = data.slice(at, mini(at + 1000, data.size()))
			framed += ("%x\r\n" % piece.size()).to_ascii_buffer() + piece + "\r\n".to_ascii_buffer()
			at += piece.size()
		data = framed + "0\r\n\r\n".to_ascii_buffer()
	return (head + "\r\n").to_ascii_buffer() + data


func _process(_delta: float) -> bool:
	if _peer == null and _server.is_connection_available():
		_peer = _server.take_connection()
		_request.clear()
		_response.clear()
		_sent = 0
	if _peer == null:
		return false
	_peer.poll()
	if _peer.get_status() != StreamPeerTCP.STATUS_CONNECTED:
		_peer = null
		return false
	if _response.is_empty():
		var available: int = _peer.get_available_bytes()
		if available > 0:
			var got: Array = _peer.get_partial_data(available)
			var bytes: PackedByteArray = got[1]
			_request.append_array(bytes)
		if not _request.get_string_from_ascii().contains("\r\n\r\n"):
			return false
		_response = _response_bytes()
	var wrote: Array = _peer.put_partial_data(_response.slice(_sent))
	_sent += RsWire.as_int(wrote[1])
	if _sent == _response.size():
		_peer.disconnect_from_host()
		_peer = null
	return false


func _check(label: String, ok: bool, detail: String = "") -> void:
	_checks += 1
	if not ok:
		_failures += 1
		print("[fetcher-limit-selftest] FAIL: %s %s" % [label, detail])


## One GET of `size` bytes under `ceiling`; returns the finished fetcher.
func _get_body(size: int, ceiling: int, framing: String, coding: String = "", status: int = 200) -> RsResourceFetcher:
	_body = PackedByteArray()
	for i: int in size:
		_body.append(i % 7)
	_framing = framing
	_coding = coding
	_status = status
	var fetcher := RsResourceFetcher.new("127.0.0.1", _server.get_local_port(), "/resources/sha256/", 5000, 0)
	fetcher.max_body_bytes = ceiling
	var hashes: Array[String] = ["a".repeat(64)]
	fetcher.start(hashes)
	while not fetcher.done():
		await process_frame
		fetcher.poll()
	fetcher.cancel()
	if _peer != null:
		_peer.disconnect_from_host()
		_peer = null
	return fetcher


func _run() -> void:
	_check("the ceiling is off by default", RsResourceFetcher.new("127.0.0.1", 1, "/", 1, 0).max_body_bytes == 0)
	var cases: Array[Array] = [
		# label, framing, coding, what the refusal names
		["declared length", "length", "", "Content-Length"],
		["no declared length", "eof", "", "a body of over"],
		["chunked", "chunked", "", "a body of over"],
		["gzip", "length", "gzip", "does not decode within max_payload_bytes"],
		["zstd", "length", "zstd", "decodes to"],
	]
	for case: Array in cases:
		var label: String = case[0]
		var framing: String = case[1]
		var coding: String = case[2]
		var named: String = case[3]
		# 100 times the ceiling, and one byte over it.
		for size: int in [100 * LIMIT, LIMIT + 1]:
			var over: RsResourceFetcher = await _get_body(size, LIMIT, framing, coding)
			var what: String = "%s %d bytes" % [label, size]
			# The one-byte excess of a gzip body may be named by its coded length or by the decoder.
			_check(what + " is refused", over.error.begins_with("resource-invalid") and over.error.contains(named) and over.error.contains(str(LIMIT)), over.error)
			_check(what + " keeps no body", over.results.size() == 1 and _held(over) == 0, str(_held(over)))
		if coding != "":
			# The case is a small coded body that unpacks over the ceiling.
			var coded: int = _body.compress(FileAccess.COMPRESSION_GZIP if coding == "gzip" else FileAccess.COMPRESSION_ZSTD).size()
			_check(label + " coded body is under the ceiling", coded < LIMIT, str(coded))
		var exact: RsResourceFetcher = await _get_body(LIMIT, LIMIT, framing, coding)
		_check(label + " at the ceiling is taken", exact.error == "" and exact.results.size() == 1 and _is(exact.results[0]["data"], _body), exact.error)
		var off: RsResourceFetcher = await _get_body(2 * LIMIT, 0, framing, coding)
		_check(label + " without a ceiling is taken", off.error == "" and off.results.size() == 1 and _is(off.results[0]["data"], _body), off.error)

	var missing: RsResourceFetcher = await _get_body(2 * LIMIT, LIMIT, "length", "", 404)
	_check("an oversized error body reports its status", missing.error.begins_with("resource-unavailable") and missing.error.contains("answered HTTP 404"), missing.error)

	var kept: RsResourceFetcher = await _get_body(LIMIT, 0, "length")
	kept.drop_bodies()
	var row: Dictionary = kept.results[0]
	_check("drop_bodies frees the body", _held(kept) == 0)
	_check("drop_bodies keeps the row", _is(row["hash"], "a".repeat(64)) and _is(row["bytes"], LIMIT) and _is(row["status"], 200) and _is(row["error"], ""))

	_server.stop()
	print("[fetcher-limit-selftest] %d checks, %d failed" % [_checks, _failures])
	quit(0 if _failures == 0 else 1)


static func _held(fetcher: RsResourceFetcher) -> int:
	var total: int = 0
	for row: Dictionary in fetcher.results:
		var data: PackedByteArray = row["data"]
		total += data.size()
	return total


## A Variant comparison as a bool: strict typing refuses the bare expression as an argument.
static func _is(value: Variant, expected: Variant) -> bool:
	var same: bool = value == expected
	return same
