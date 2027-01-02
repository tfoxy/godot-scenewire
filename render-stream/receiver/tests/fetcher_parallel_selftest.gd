extends SceneTree
## A loopback HTTP origin with independent response deadlines per connection.

class Connection extends RefCounted:
	var peer: StreamPeerTCP
	var input: String = ""
	var hash_name: String = ""
	var due: int = 0
	var code: int = 200
	var rest: String = ""  # a trickled body's bytes still to send


var _server := TCPServer.new()
var _connections: Array[Connection] = []
var _gets: Array[String] = []
var _get_times: Array[int] = []
var _answered: Array[String] = []
## Two codes that are no HTTP status: closed without an answer, and a 200 cut off in its body.
const CLOSED: int = -1
const CUT_OFF: int = -2

var _codes: Dictionary = {}  # response code or sequence per hash; subsequent requests succeed
var _delays: Dictionary = {}
var _trickle_ms: Dictionary = {}  # per hash: the pause before each byte of its body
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
		if connection.code == 200 and _trickle_ms.has(connection.hash_name):
			var start := connection.rest == ""
			if start:
				connection.rest = connection.hash_name
				connection.peer.put_data(("HTTP/1.1 200 X\r\nContent-Length: %d\r\nConnection: close\r\n\r\n" % connection.rest.length()).to_ascii_buffer())
			else:
				connection.peer.put_data(connection.rest.left(1).to_ascii_buffer())
				connection.rest = connection.rest.substr(1)
			connection.due = now + RsWire.as_int(_trickle_ms[connection.hash_name])
			if connection.rest == "":
				_answered.append(connection.hash_name)
				connection.hash_name = ""
			continue
		if connection.code < 0:
			if connection.code == CUT_OFF:
				connection.peer.put_data("HTTP/1.1 200 X\r\nContent-Length: 9\r\n\r\ncut".to_ascii_buffer())
			connection.peer.disconnect_from_host()
			_connections.erase(connection)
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
	_trickle_ms.clear()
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
	_reset()
	var fetcher := _fetcher()
	fetcher.delay_ms = 1
	fetcher.start(["a", "b", "c", "d"])
	await _finish(fetcher)
	_check("single-slot mode", _peak == 1 and _result_hashes(fetcher) == ["a", "b", "c", "d"] and fetcher.error == "")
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


func _outcomes(fetcher: RsResourceFetcher) -> Array:
	return fetcher.results.map(func(row: Dictionary) -> String: return "%s %s" % [row["hash"], row["outcome"]])


## Faults: a 404 or a refused body stops or cancels the others, a newer picture restarts a slow body
## or asks a 404 again, a result waits for the slower ones before it, a poll before the first request
## is a script error.
func _alone_among_newer_pictures() -> void:
	_reset()
	_default_delay = 5
	_delays = {"slow": 400}
	_codes = {"gone": 404}
	var fetcher := _fetcher()
	_check("a poll before the first request has nothing to do", fetcher.poll())
	fetcher.max_body_bytes = 4
	fetcher.want(["slow", "gone", "too-long"])
	var got: Array = []
	for i: int in 6:
		await _wait_for_gets(fetcher, 3 + i)
		got += _outcomes(fetcher)
		fetcher.results.clear()
		fetcher.want(["slow", "gone", "too-long", "n%d" % i])
	await _finish(fetcher)
	got += _outcomes(fetcher)
	_check("a slow body survives newer pictures, and comes last", _gets.count("slow") == 1 and got.find("slow ok") == got.size() - 1)
	_check("a 404 and a refused body settle alone, once: %s" % str(got), _gets.count("gone") == 1 and _gets.count("too-long") == 1
			and got.has("gone missing") and got.has("too-long refused") and got.has("n5 ok") and fetcher.error == "")
	fetcher.results.clear()
	fetcher.want([])
	fetcher.want(["gone", "too-long"])
	await _finish(fetcher)
	fetcher.want(["gone"])
	await _finish(fetcher)
	got = _outcomes(fetcher)
	got.sort()
	_check("a 404 named anew is asked again, an unread body is not, an unread refusal stays: %s" % str(got),
			_gets.count("gone") == 2 and got == ["gone ok", "too-long refused"])
	fetcher.cancel()


## Faults: another schedule than the browser's, a report at every failure, none or too early, a broken
## reply taken for missing for good, a failing hash that holds up another one.
func _alone_retries() -> void:
	_reset()
	_default_delay = 5
	_codes = {"bad": [503, 408, CUT_OFF, CLOSED]}
	var fetcher := _fetcher()
	fetcher.want(["bad", "good"])
	while fetcher.results.size() < 2 and not fetcher.done():
		await _step(fetcher)
	_check("reported at the fourth failure", _gets.count("bad") == 4)
	await _finish(fetcher)
	_check("one report, then the late body", _outcomes(fetcher) == ["good ok", "bad temporary", "bad ok"])
	var at: Array[int] = []
	for i: int in _gets.size():
		if _gets[i] == "bad":
			at.append(_get_times[i])
	var least: Array[int] = [250, 500, 1000, 2000]
	for i: int in least.size():
		_check("retry %d after at least %d ms" % [i, least[i]], at.size() == 5 and at[i + 1] - at[i] >= least[i])
	fetcher.cancel()


## Faults: a 503 cancels a running GET, or no longer holds back the queued ones, or a hash that gets
## several holds the others back for longer each time.
func _alone_throttled() -> void:
	_reset()
	_default_delay = 5
	_delays = {"slow": 400, "busy": 50, "b": 200, "c": 200}
	_codes = {"busy": [503, 503]}
	var fetcher := _fetcher()
	fetcher.want(["slow", "busy", "b", "c", "queued"])
	await _wait_for_gets(fetcher, 5)
	_check("a 503 holds back the queue", _get_times[_gets.find("queued")] >= _throttle_at + 250)
	while not fetcher.done() and fetcher._wanted["busy"]["attempt"] < 2:
		await _step(fetcher)
	fetcher.want(["slow", "busy", "b", "c", "queued", "late"])
	await _finish(fetcher)
	_check("a second one holds it back no longer", _get_times[_gets.find("late")] + 100 < _get_times[_gets.rfind("busy")])
	_check("the running GETs go on", _gets.count("slow") == 1 and _gets.count("b") == 1 and _gets.count("busy") == 3)
	_check("all arrive", fetcher.results.size() == 6)
	fetcher.cancel()


## Faults: a body that keeps arriving is cut off at the timeout, a silent host is waited for without
## end, a GET nobody names any more goes on, a retry goes ahead of hashes named before it was due, a
## body that waited through a long frame is thrown away.
func _alone_deadline() -> void:
	_reset()
	_default_delay = 5
	_delays = {"silent": 100000}
	_trickle_ms = {"trickled": 100}
	var fetcher := _fetcher()
	fetcher.timeout_ms = 400
	fetcher.want(["trickled", "silent"])
	await _wait_for_gets(fetcher, 3)
	_check("a silent GET is given up and asked again", _gets.count("silent") == 2)
	var end := Time.get_ticks_msec() + 3000
	while fetcher.results.is_empty() and Time.get_ticks_msec() < end:
		await _step(fetcher)
	_check("a body longer under way than the timeout arrives", _gets.count("trickled") == 1 and _outcomes(fetcher) == ["trickled ok"])
	fetcher.want([])
	await _wait_for_cancel()
	_check("nothing named, nothing running or reported", fetcher.done() and fetcher.results.is_empty())
	var silent: Array[String] = ["s0", "s1", "s2", "s3"]
	var newer: Array[String] = []
	for hash_name: String in silent:
		_delays[hash_name] = 100000
	for i: int in 12:
		newer.append("m%d" % i)
		_delays["m%d" % i] = 150
	fetcher.want(silent)
	while not fetcher.done() and fetcher._wanted.values().any(func(entry: Dictionary) -> bool: return entry["attempt"] == 0):
		await _step(fetcher)
	var before: int = _gets.size()
	fetcher.want(silent + newer)
	await _wait_for_gets(fetcher, before + 13)
	_check("a retry waits for the hashes named before it was due", _gets.slice(before, before + 12) == newer)
	fetcher.want([])
	await _wait_for_cancel()
	fetcher.want(["waiting"])
	await _wait_for_gets(fetcher, _gets.size() + 1)
	while not _answered.has("waiting"):
		await process_frame
	OS.delay_msec(450)
	await _finish(fetcher)
	_check("a long frame loses no body", _gets.count("waiting") == 1)
	fetcher.cancel()


## Faults: a deadline stops a progressing picture GET or never stops a silent one.
func _start_deadline() -> void:
	_reset()
	_default_delay = 5
	_trickle_ms = {"trickled": 100}
	var fetcher := _fetcher()
	fetcher.timeout_ms = 400
	fetcher.start(["trickled"])
	await _finish(fetcher)
	var data: PackedByteArray = fetcher.results[0]["data"] if fetcher.results.size() == 1 else PackedByteArray()
	_check("start: a body longer under way than the timeout arrives", _gets == ["trickled"] and fetcher.error == "" and data == "trickled".to_ascii_buffer())

	_reset()
	_delays["silent"] = 100000
	fetcher.start(["silent"])
	await _finish(fetcher)
	_check("start: a silent GET times out", _gets == ["silent"] and fetcher.error.begins_with("resource-unavailable") and fetcher.error.contains("no complete response within 400 ms"))

	_reset()
	fetcher.start(["waiting"])
	await _wait_for_gets(fetcher, 1)
	var end: int = Time.get_ticks_msec() + 2000
	while not _answered.has("waiting") and Time.get_ticks_msec() < end:
		await process_frame
	OS.delay_msec(450)
	await _finish(fetcher)
	_check("start: a long frame loses no body", _gets == ["waiting"] and fetcher.error == "")
	fetcher.cancel()


func _finish_background(fetcher: RsResourceFetcher) -> Dictionary:
	var deadline := Time.get_ticks_msec() + 5000
	while fetcher.background_running() and Time.get_ticks_msec() < deadline:
		await _step(fetcher)
	return fetcher.take_background()


func _background_fetches() -> void:
	_reset()
	_default_delay = 5
	_trickle_ms = {"trickled": 100}
	var fetcher := _fetcher()
	fetcher.timeout_ms = 400
	fetcher.start_background("trickled", 8)
	var answer: Dictionary = await _finish_background(fetcher)
	var data: PackedByteArray = answer.get("data", PackedByteArray())
	_check("background: a body longer under way than the timeout arrives", _gets == ["trickled"] and str(answer.get("error", "missing")) == "" and data == "trickled".to_ascii_buffer())

	_reset()
	fetcher = _fetcher()
	_delays["hint"] = 250
	_check("start background", fetcher.start_background("hint", 4))
	fetcher.start(["demand"])
	fetcher.retain_needed(["demand"])
	await _finish(fetcher)
	answer = await _finish_background(fetcher)
	data = answer.get("data", PackedByteArray())
	_check("background survives demand start and retention", data == "hint".to_ascii_buffer() and _gets.count("hint") == 1)

	_reset()
	fetcher = _fetcher()
	_codes["hint"] = 503
	fetcher.start_background("hint", 4)
	fetcher.start(["other"])
	await _finish(fetcher)
	answer = await _finish_background(fetcher)
	_check("background 503 is silent and unretried", str(answer.get("error", "")) != "" and fetcher.error == "" and _result_hashes(fetcher) == ["other"] and _gets.count("hint") == 1)

	_reset()
	fetcher = _fetcher()
	fetcher.start_background("hint", 4)
	var deadline := Time.get_ticks_msec() + 2000
	while _gets.is_empty() and Time.get_ticks_msec() < deadline:
		await _step(fetcher)
	# A joined GET must survive its old deadline even if demand arrives at the last moment.
	fetcher._background._deadline_msec = Time.get_ticks_msec() - 1
	fetcher.start(["hint"])
	await _finish(fetcher)
	var joined: bool = not fetcher.results.is_empty() and fetcher.results[0].get("joined", false)
	_check("joined GET gets a fresh deadline and keeps its transfer", fetcher.error == "" and _gets == ["hint"] and fetcher.results.size() == 1 and joined)

	_reset()
	fetcher = _fetcher()
	_codes["hint"] = 404
	fetcher.start_background("hint", 4)
	fetcher.start(["hint"])
	await _finish(fetcher)
	_check("joined transfer failure gets a fresh GET", fetcher.error == "" and _gets == ["hint", "hint"] and _result_hashes(fetcher) == ["hint"])
	_check("joined failure is counted separately", str(fetcher.take_background().get("error", "")) != "")

	_reset()
	fetcher = _fetcher()
	fetcher.start_background("hint", 3)
	answer = await _finish_background(fetcher)
	var mismatch: bool = answer.get("size_mismatch", false)
	_check("wrong decoded length is a background failure", mismatch and str(answer.get("error", "")) != "" and fetcher.error == "")


func _run() -> void:
	await _alone_among_newer_pictures()
	await _alone_retries()
	await _alone_throttled()
	await _alone_deadline()
	await _start_deadline()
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
	await _background_fetches()
	_reset()
	_server.stop()
	print("[fetcher-parallel-selftest] %d checks, %d failed" % [_checks, _failed])
	quit(0 if _failed == 0 else 1)
