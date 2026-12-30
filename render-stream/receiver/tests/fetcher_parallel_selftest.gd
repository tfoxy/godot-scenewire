extends SceneTree
## A loopback HTTP origin with independent response deadlines per connection.

class Connection extends RefCounted:
	var peer: StreamPeerTCP
	var input: String = ""
	var hash_name: String = ""
	var due: int = 0
	var code: int = 200


var _server := TCPServer.new()
var _connections: Array[Connection] = []
var _gets: Array[String] = []
var _get_times: Array[int] = []
var _answered: Array[String] = []
var _codes: Dictionary = {}  # response code or sequence per hash; subsequent requests succeed
var _delays: Dictionary = {}
var _keep_alive: bool = false
var _default_delay: int = 100
var _peak: int = 0
var _peak_connections: int = 0
var _throttle_at: int = 0
var _peak_after_throttle: int = 0
var _checks: int = 0
var _failed: int = 0


func _initialize() -> void:
	if _server.listen(0, "127.0.0.1") != OK:
		quit(1)
		return
	_run.call_deferred()


func _process(_delta: float) -> bool:
	# Drop disconnected clients before counting newly accepted connections.
	for connection: Connection in _connections.duplicate():
		connection.peer.poll()
		if connection.peer.get_status() != StreamPeerTCP.STATUS_CONNECTED:
			_connections.erase(connection)
	while _server.is_connection_available():
		var connection := Connection.new()
		connection.peer = _server.take_connection()
		_connections.append(connection)
	_peak_connections = maxi(_peak_connections, _connections.size())
	var now := Time.get_ticks_msec()
	var outstanding := 0
	for connection: Connection in _connections:
		if connection.hash_name == "":
			var count := connection.peer.get_available_bytes()
			if count > 0:
				connection.input += connection.peer.get_string(count)
			if connection.input.contains("\r\n\r\n"):
				connection.hash_name = connection.input.get_slice(" ", 1).trim_prefix("/")
				connection.input = ""
				var code: Variant = _codes.get(connection.hash_name, 200)
				if code is Array:
					var sequence: Array = code
					connection.code = RsWire.as_int(sequence.pop_front())
					if sequence.is_empty():
						_codes.erase(connection.hash_name)
				else:
					connection.code = RsWire.as_int(code)
					_codes.erase(connection.hash_name)
				connection.due = now + RsWire.as_int(_delays.get(connection.hash_name, _default_delay))
				_gets.append(connection.hash_name)
				_get_times.append(now)
		if connection.hash_name != "":
			outstanding += 1
	_peak = maxi(_peak, outstanding)
	if _throttle_at > 0 and now >= _throttle_at + 250:
		_peak_after_throttle = maxi(_peak_after_throttle, outstanding)
	for connection: Connection in _connections.duplicate():
		if connection.hash_name == "" or now < connection.due:
			continue
		var body: String = connection.hash_name if connection.code == 200 else ""
		var keep: bool = _keep_alive and connection.code == 200
		var header := "HTTP/1.1 %d X\r\nContent-Length: %d\r\nConnection: %s\r\n\r\n" % [connection.code, body.length(), "keep-alive" if keep else "close"]
		connection.peer.put_data((header + body).to_ascii_buffer())
		_answered.append(connection.hash_name)
		if connection.code in [429, 503]:
			_throttle_at = now
		connection.hash_name = ""
		if not keep:
			connection.peer.disconnect_from_host()
			_connections.erase(connection)
	return false


func _check(label: String, ok: bool) -> void:
	_checks += 1
	if not ok:
		_failed += 1
		print("[fetcher-parallel-selftest] FAIL: " + label)


func _reset() -> void:
	for connection: Connection in _connections:
		connection.peer.disconnect_from_host()
	_connections.clear()
	while _server.is_connection_available():
		_server.take_connection().disconnect_from_host()
	_gets.clear()
	_get_times.clear()
	_answered.clear()
	_codes.clear()
	_delays.clear()
	_peak = 0
	_peak_connections = 0
	_throttle_at = 0
	_peak_after_throttle = 0
	_keep_alive = false
	_default_delay = 100


func _fetcher() -> RsResourceFetcher:
	return RsResourceFetcher.new("127.0.0.1", _server.get_local_port(), "/", 3000, 0)


func _step(fetcher: RsResourceFetcher) -> void:
	await process_frame
	fetcher.poll()
	OS.delay_usec(500)


func _finish(fetcher: RsResourceFetcher) -> void:
	var end := Time.get_ticks_msec() + 5000
	while not fetcher.done() and Time.get_ticks_msec() < end:
		await _step(fetcher)
	_check("queue finishes within test deadline", fetcher.done())


func _wait_for_gets(fetcher: RsResourceFetcher, count: int) -> void:
	var end := Time.get_ticks_msec() + 2000
	while _gets.size() < count and not fetcher.done() and Time.get_ticks_msec() < end:
		await _step(fetcher)
	_check("server received %d GETs" % count, _gets.size() >= count)


func _wait_for_cancel() -> void:
	var end := Time.get_ticks_msec() + 1000
	while not _connections.is_empty() and Time.get_ticks_msec() < end:
		await process_frame
	_check("all cancelled sockets closed", _connections.is_empty())


func _result_hashes(fetcher: RsResourceFetcher) -> Array:
	return fetcher.results.map(func(row: Dictionary) -> String: return row["hash"])


func _speed(keep_alive: bool) -> void:
	_reset()
	_keep_alive = keep_alive
	var fetcher := _fetcher()
	var hashes: Array[String] = []
	for i: int in 20:
		hashes.append(str(i))
	var start := Time.get_ticks_msec()
	fetcher.start(hashes)
	await _finish(fetcher)
	var elapsed := Time.get_ticks_msec() - start
	var label := "keep-alive" if keep_alive else "close"
	print("[fetcher-parallel-selftest] %s: 20 GETs, %d ms, peak %d requests / %d sockets, %d connects" % [label, elapsed, _peak, _peak_connections, fetcher.connects()])
	_check(label + " 20 GETs under 700 ms (%d ms)" % elapsed, elapsed < 700)
	_check(label + " four overlapping GETs (%d)" % _peak, _peak == 4)
	_check(label + " at most four sockets (%d)" % _peak_connections, _peak_connections <= 4)
	_check(label + " connects", fetcher.connects() == (4 if keep_alive else 20))
	_check(label + " results in requested order", _result_hashes(fetcher) == hashes and fetcher.error == "")
	_check(label + " exactly one correct response per GET", _gets.size() == 20 and fetcher.results.all(func(row: Dictionary) -> bool:
		var data: PackedByteArray = row["data"]
		return row["status"] == 200 and data.get_string_from_ascii() == row["hash"]))
	fetcher.cancel()
	await _wait_for_cancel()


func _out_of_order() -> void:
	_reset()
	_delays = {"a": 200, "b": 5, "c": 5, "d": 5}
	var fetcher := _fetcher()
	fetcher.start(["a", "b", "c", "d", "e"])
	var seen: Array[String] = []
	var end := Time.get_ticks_msec() + 3000
	while not fetcher.done() and Time.get_ticks_msec() < end:
		await _step(fetcher)
		while not fetcher.results.is_empty():
			seen.append(fetcher.results.pop_front()["hash"])
	_check("server answered out of order", not _answered.is_empty() and _answered[0] != "a")
	_check("streamed results preserve requested order", fetcher.done() and seen == ["a", "b", "c", "d", "e"])
	fetcher.cancel()


func _retain() -> void:
	_reset()
	var fetcher := _fetcher()
	fetcher.start(["a", "b", "c", "d", "e", "f"])
	await _wait_for_gets(fetcher, 4)
	fetcher.retain_needed(["b", "d", "f"])
	await _finish(fetcher)
	_check("retain drops queued E", not _gets.has("e"))
	_check("retain cancels running A and C", not _answered.has("a") and not _answered.has("c"))
	_check("retain keeps requested order without gaps", _result_hashes(fetcher) == ["b", "d", "f"] and fetcher.error == "")
	fetcher.cancel()


func _terminal_failure() -> void:
	_reset()
	_default_delay = 200
	_delays = {"b": 30}
	_codes = {"b": 404}
	var fetcher := _fetcher()
	fetcher.start(["a", "b", "c", "d", "e"])
	await _finish(fetcher)
	_check("failure occurred with other GETs running", _peak == 4 and _gets.size() == 4)
	_check("first fatal failure returned with its hash and status", _result_hashes(fetcher) == ["b"] and fetcher.error.contains("HTTP 404"))
	await _wait_for_cancel()
	_check("failure cancels other responses and queued E", _answered == ["b"] and not _gets.has("e"))


func _backoff(code: int, superseded: bool) -> void:
	_reset()
	_default_delay = 100
	_delays = {"b": 30}
	_codes = {"b": code}
	var fetcher := _fetcher()
	fetcher.start(["a", "b", "c", "d", "e"])
	var end := Time.get_ticks_msec() + 2000
	while fetcher.retry_hash() == "" and not fetcher.done() and Time.get_ticks_msec() < end:
		await _step(fetcher)
	_check("HTTP %d backs off B while others are running" % code, fetcher.retry_hash() == "b" and _peak == 4)
	if superseded:
		# A newer state still needs D but no longer needs the blocked B.
		fetcher.retain_needed(["d"])
		await _finish(fetcher)
		_check("newer state cancels obsolete retry", _gets.count("b") == 1 and _result_hashes(fetcher) == ["d"] and fetcher.error == "")
	else:
		await _finish(fetcher)
		_check("HTTP %d delays the whole queue" % code, _get_times.size() > 4 and _get_times[4] >= _throttle_at + 250)
		_check("HTTP %d reduces parallelism to one" % code, _peak_after_throttle == 1)
		_check("HTTP %d retries successfully with ordered results" % code, _gets.count("b") == 2 and _result_hashes(fetcher) == ["a", "b", "c", "d", "e"] and fetcher.error == "")
		_reset()
		fetcher.start(["a", "b", "c", "d"])
		await _finish(fetcher)
		_check("next start restores four slots", _peak == 4 and fetcher.error == "")
	fetcher.cancel()


func _cancel_middle() -> void:
	_reset()
	var fetcher := _fetcher()
	fetcher.start(["a", "b", "c", "d", "e"])
	await _wait_for_gets(fetcher, 4)
	fetcher.cancel()
	await _wait_for_cancel()
	_check("cancel drops all running and queued GETs", fetcher.done() and fetcher.results.is_empty() and _answered.is_empty() and _gets.size() == 4)
	fetcher.start(["new"])
	await _finish(fetcher)
	_check("start after cancel has only its new result", _result_hashes(fetcher) == ["new"] and fetcher.error == "")
	fetcher.cancel()


func _backoff_overlap() -> void:
	_reset()
	_default_delay = 5
	_delays = {"b": 330}
	_codes = {"a": [408, 408], "b": 503}
	var fetcher := _fetcher()
	var hashes: Array[String] = ["a", "b", "c", "d"]
	fetcher.start(hashes)
	var end := Time.get_ticks_msec() + 2000
	while _throttle_at == 0 and Time.get_ticks_msec() < end:
		await _step(fetcher)
		if fetcher._slots[0]._phase == "retry" and fetcher._slots[0]._retry_ms == 1000:
			break
	var due: int = fetcher._slots[0]._delay_until_msec
	var start_us: int = RsWire.as_int(fetcher._slots[0]._current.get("start_us", 0))
	_check("A is waiting for its second retry before B throttles", _throttle_at == 0 and fetcher._slots[0]._phase == "retry" and fetcher._slots[0]._retry_ms == 1000)
	_delays["b"] = 5  # The first B already has its 330 ms response deadline.
	await _finish(fetcher)
	_check("A's third GET waits until its own retry is due", _gets.count("a") == 3 and _get_times[_gets.rfind("a")] >= due)
	_check("503 keeps one GET at a time", _throttle_at > 0 and _peak_after_throttle == 1)
	_check("overlapping backoffs finish in requested order", _result_hashes(fetcher) == hashes and fetcher.error == "")
	_check("A retains the original start time through throttle", not fetcher.results.is_empty() and RsWire.as_int(fetcher.results[0]["start_us"]) == start_us)
	fetcher.cancel()


func _single_slot() -> void:
	for strict: bool in [false, true]:
		_reset()
		var fetcher := _fetcher()
		fetcher.no_second_try = strict
		fetcher.delay_ms = 0 if strict else 1
		fetcher.start(["a", "b", "c", "d"])
		await _finish(fetcher)
		_check("single-slot mode (no_second_try=%s)" % strict, _peak == 1 and _result_hashes(fetcher) == ["a", "b", "c", "d"] and fetcher.error == "")
		fetcher.cancel()


func _backoff_interrupts_running_retry() -> void:
	_reset()
	_default_delay = 5
	_delays = {"b": 330}
	_codes = {"a": 408, "b": 503}
	var fetcher := _fetcher()
	var hashes: Array[String] = ["a", "b"]
	fetcher.start(hashes)
	await _wait_for_gets(fetcher, 2)
	var start_us: int = RsWire.as_int(fetcher._slots[0]._current["start_us"])
	_delays["a"] = 200  # A's second GET is still running when B answers 503.
	await _wait_for_gets(fetcher, 3)
	_check("A's second GET is running before B throttles", _gets.count("a") == 2 and _throttle_at == 0)
	_delays = {}  # Both GETs after the throttle succeed after 5 ms.
	await _finish(fetcher)
	_check("A's interrupted retry is sent again", _gets.count("a") == 3 and _answered.count("a") == 2)
	_check("interrupted retries finish in requested order", _result_hashes(fetcher) == hashes and fetcher.error == "")
	_check("interrupted A retains its first start time", not fetcher.results.is_empty() and RsWire.as_int(fetcher.results[0]["start_us"]) == start_us)
	fetcher.cancel()


func _run() -> void:
	await _speed(false)
	await _speed(true)
	await _out_of_order()
	await _retain()
	await _terminal_failure()
	await _backoff(429, false)
	await _backoff(503, false)
	await _backoff(503, true)
	await _backoff_overlap()
	await _backoff_interrupts_running_retry()
	await _cancel_middle()
	await _single_slot()
	_reset()
	_server.stop()
	print("[fetcher-parallel-selftest] %d checks, %d failed" % [_checks, _failed])
	quit(0 if _failed == 0 else 1)
