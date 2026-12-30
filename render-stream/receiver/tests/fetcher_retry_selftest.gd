extends SceneTree
## Scripted loopback HTTP responses and a live receiver without a renderer.

class Client extends RsLiveClient:
	var open_socket := true

	func state() -> WebSocketPeer.State:
		return WebSocketPeer.STATE_OPEN if open_socket else WebSocketPeer.STATE_CLOSED

	func close(_code: int, _reason: String) -> void:
		open_socket = false


class Cache extends RsResourceCache:
	var staged: Array[String] = []

	# Stand in for the core at the verification and staging boundary.
	func _verify(hash: String, _payload: PackedByteArray, _origin: String, _check_hash: bool, _detail: String = "") -> Dictionary:
		staged.append(hash)
		return {"ok": true}


class View extends "res://receiver.gd":
	var failure := ""
	var applied := 0
	var needed: Array[String] = []
	var final_packet := false
	var closed := false

	func _init() -> void:
		_cache = Cache.new()
		_client = Client.new()
		_live_phase = "streaming"
		_granted_window = 2

	func _drain_packets() -> void:
		if final_packet:
			final_packet = false
			_waiting.append({"entry": {"seq": 1}, "meta": {}})
			_end_seen = true

	func _http_misses() -> Array[String]:
		var misses: Array[String] = []
		for hash_name: String in needed:
			if not _cache.has_in_memory(hash_name):
				misses.append(hash_name)
		return misses

	func _begin_apply(entry: Dictionary, meta: Dictionary, resources: Dictionary) -> void:
		var misses := _http_misses()
		if not misses.is_empty():
			_pending_apply = {"entry": entry, "meta": meta, "resources": resources}
			_fetcher.start(misses)
			_poll_fetches()
			return
		applied = entry["seq"]

	func _finish_live() -> void:
		closed = true
		_finished = true

	func _fail(_seq: Variant, reason: String, _detail: String) -> void:
		failure = reason
		_finished = true


var _server := TCPServer.new()
var _peer: StreamPeerTCP
var _input := ""
var _responses: Array[int] = []
var _requests: Array[String] = []
var _before_poll := 0
var _checks := 0
var _failed := 0


func _initialize() -> void:
	if _server.listen(0, "127.0.0.1") != OK:
		quit(1)
		return
	_run.call_deferred()


func _process(_delta: float) -> bool:
	if _peer == null and _server.is_connection_available():
		_peer = _server.take_connection()
		_input = ""
	if _peer == null:
		return false
	_peer.poll()
	if _peer.get_status() != StreamPeerTCP.STATUS_CONNECTED:
		_peer = null
		return false
	var available := _peer.get_available_bytes()
	if available > 0:
		_input += _peer.get_string(available)
	if not _input.contains("\r\n\r\n"):
		return false
	_requests.append(_input.get_slice("\r\n", 0))
	_input = ""
	var code: int = _responses.pop_front() if not _responses.is_empty() else 500
	if code == 200:
		_peer.put_data("HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nok".to_ascii_buffer())
		return false
	if code == -1:
		_peer.put_data("HTTP/1.1 200 OK\r\nContent-Len".to_ascii_buffer())
	elif code == -2:
		_peer.put_data("HTTP/1.1 200 OK\r\nContent-Length: 9\r\n\r\nshort".to_ascii_buffer())
	else:
		_peer.put_data(("HTTP/1.1 %d Busy\r\nContent-Length: 0\r\nConnection: close\r\n\r\n" % code).to_ascii_buffer())
	_peer.disconnect_from_host()
	_peer = null
	return false


func _check(label: String, ok: bool) -> void:
	_checks += 1
	if not ok:
		_failed += 1
		print("[fetcher-retry-selftest] FAIL: " + label)


func _start(codes: Array[int], hashes: Array[String]) -> RsResourceFetcher:
	_peer = null
	_requests.clear()
	_responses = codes
	var fetcher := RsResourceFetcher.new("127.0.0.1", _server.get_local_port(), "/", 3000, 1)
	fetcher.start(hashes)
	return fetcher


func _advance(fetcher: RsResourceFetcher) -> void:
	var limit := Time.get_ticks_msec() + 5000
	var previous_retry := fetcher._slots[0]._delay_until_msec if fetcher._slots[0]._phase == "retry" else -1
	while not fetcher.done() and Time.get_ticks_msec() < limit:
		await process_frame
		_before_poll = Time.get_ticks_msec()
		fetcher.poll()
		if fetcher._slots[0]._phase == "retry" and fetcher._slots[0]._delay_until_msec != previous_retry:
			return
	_check("queue finished before deadline", fetcher.done())


func _live_retry(disconnect: bool) -> void:
	var fetcher := _start([503], ["old"])
	await _advance(fetcher)
	_check("live GET waiting", fetcher._slots[0]._phase == "retry")
	var view := View.new()
	view._fetcher = fetcher
	var first := {"seq": 1}
	view._pending_apply = {"entry": first, "meta": {}, "resources": view._empty_resources()}
	if disconnect:
		(view._client as Client).open_socket = false
		view._process_live()
		_check("disconnect noticed during backoff", view.failure == "live-disconnected")
	else:
		view.needed.append("old")
		view._waiting.append({"entry": {"seq": 2}, "meta": {}})
		var due := fetcher._slots[0]._delay_until_msec
		view._process_live()
		_check("still needed keeps deadline", view.applied == 0 and fetcher._slots[0]._phase == "retry" and fetcher._slots[0]._delay_until_msec == due)
		view.needed.clear()
		view._waiting.append({"entry": {"seq": 3}, "meta": {}})
		view._process_live()
		_check("new state applies during backoff", view.applied == 3 and RsWire.as_int(first.get("coalesced_into", 0)) == 3)
	_check("obsolete GET cancelled", fetcher.done() and view._pending_apply.is_empty() and _requests.size() == 1)
	view.free()


func _drive(view: View, until_retry: bool = false) -> void:
	var limit := Time.get_ticks_msec() + 5000
	while not view._finished and view.applied == 0 and Time.get_ticks_msec() < limit:
		await process_frame
		view._process_live()
		if until_retry and view._fetcher.retry_hash() != "":
			return


func _supersede(keep_first: bool) -> void:
	var view := View.new()
	var codes: Array[int] = []
	codes.assign([503, 200] if keep_first else [200, 503])
	view._fetcher = _start(codes, ["a", "b"])
	view._pending_apply = {"entry": {"seq": 1}, "meta": {}, "resources": view._empty_resources()}
	await _drive(view, true)
	var due := view._fetcher._slots[0]._delay_until_msec
	if keep_first:
		view.needed.append("a")
	else:
		_check("A completed before B backed off", view._fetcher.results.size() == 1 and view._fetcher.retry_hash() == "b")
		view._cache.release("a")
	view._waiting.append({"entry": {"seq": 2}, "meta": {}})
	view._process_live()
	var cache := view._cache as Cache
	if keep_first:
		_check("A retains retry deadline", view._fetcher.retry_hash() == "a" and view._fetcher._slots[0]._delay_until_msec == due)
		view._fetcher._slots[0]._delay_until_msec = 0
		await _drive(view)
		_check("B never issued", _requests == ["GET /a HTTP/1.1", "GET /a HTTP/1.1"])
		_check("needed A cached and staged", cache.has_in_memory("a") and cache.staged == ["a"])
	else:
		_check("released A stays absent", not cache.has_in_memory("a") and cache.staged.is_empty())
		_check("obsolete response discarded", view._fetcher.results.is_empty())
	_check("newest transaction applied", view.applied == 2 and view.failure == "")
	view._fetcher.cancel()
	view.free()


func _final_retry() -> void:
	var view := View.new()
	view._fetcher = _start([503, 200], [])
	view.needed.append("final")
	view.final_packet = true
	await _drive(view, true)
	_check("end waits through backoff", view._live_phase == "streaming" and view._fetcher.retry_hash() == "final")
	view._fetcher._slots[0]._delay_until_msec = 0
	await _drive(view)
	_check("final transaction applied before draining", view.applied == 1 and view._live_phase == "draining" and _requests.size() == 2)
	view._process_live()
	_check("successful close after final apply", view.closed and view.failure == "" and RsWire.as_int(view._stream_report.get("close_code", 0)) == 1000)
	view._fetcher.cancel()
	view.free()


func _run() -> void:
	var fetcher := _start([200, -1, 200], ["a", "b"])
	await _advance(fetcher)
	_check("partial headers on reused connection retry once", fetcher.error == "" and fetcher.connects() == 2 and fetcher.results.size() == 2)
	_check("same GET repeated", _requests == ["GET /a HTTP/1.1", "GET /b HTTP/1.1", "GET /b HTTP/1.1"])
	fetcher.cancel()

	for codes: Array in [[200, -1, -1], [200, -2], [200, 404]]:
		var script: Array[int] = []
		script.assign(codes)
		fetcher = _start(script, ["a", "b", "c"])
		await _advance(fetcher)
		_check("terminal failure stops queue %s" % [codes], fetcher.error != "" and _requests.size() == codes.size() and fetcher.results.size() == 2)
		fetcher.cancel()

	fetcher = _start([503, 429, 408, 503, 503, 503, 200], ["busy"])
	for delay: int in [250, 500, 1000, 2000, 4000, 4000]:
		await _advance(fetcher)
		_check("retry scheduled for %d ms" % delay, fetcher._slots[0]._phase == "retry" and fetcher.results.is_empty())
		if fetcher.done():
			break
		_check("backoff %d ms" % delay, fetcher._slots[0]._delay_until_msec >= _before_poll + delay and fetcher._slots[0]._delay_until_msec <= Time.get_ticks_msec() + delay)
		fetcher._slots[0]._deadline_msec = -1
		_check("waiting does not stall or issue", not fetcher.poll() and fetcher._slots[0]._phase == "retry")
		# Let _advance poll through the first real deadline. A SceneTree timer
		# can fire before the fetcher's monotonic clock reaches that deadline.
		if delay != 250:
			fetcher._slots[0]._delay_until_msec = 0
	await _advance(fetcher)
	_check("retry resolves to one success", _requests.size() == 7 and fetcher.results.size() == 1 and fetcher.error == "")
	fetcher.cancel()
	await _live_retry(true)
	await _live_retry(false)
	await _supersede(false)
	await _supersede(true)
	await _final_retry()
	_server.stop()
	print("[fetcher-retry-selftest] %d checks, %d failed" % [_checks, _failed])
	quit(0 if _failed == 0 else 1)
