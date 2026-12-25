extends SceneTree
## WebTransport in the live client, the resource fetcher and the receiver, without a capture host:
## a scripted session stands in for RsWebTransport, and the adapter's own connects to a UDP port
## that never answers. Needs the built adapter (scripts/build-rs-core-ext.sh).
##
##   godot --headless --path render-stream/receiver --script res://tests/wt_transport_selftest.gd

const EXTENSION: String = "res://ext/rs_core.gdextension"
const OPEN: int = WebSocketPeer.STATE_OPEN
const CLOSING: int = WebSocketPeer.STATE_CLOSING
const CLOSED: int = WebSocketPeer.STATE_CLOSED
const HASH: String = "cdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcd"


## RsWebTransport's methods, answering what the test put there.
class Session extends RefCounted:
	var current: int = WebSocketPeer.STATE_OPEN
	var open_reason: String = ""
	var opened: Array = []
	var messages: Array[Dictionary] = []
	## Added to the queue by the next take_message(), as if it arrived meanwhile.
	var arriving: Array[Dictionary] = []
	var sent: Array[String] = []
	var closes: Array = []
	var requests: Array = []
	var cancelled: Array[int] = []
	var replies: Array[Dictionary] = []

	func open(url: String, hashes: String, inbound: int, timeout_ms: int) -> String:
		opened = [url, hashes, inbound, timeout_ms]
		if open_reason == "":
			current = WebSocketPeer.STATE_CONNECTING
		return open_reason

	func state() -> int:
		return current

	func close_code() -> int:
		return 1006 if current == WebSocketPeer.STATE_CLOSED else -1

	func close_reason() -> String:
		return "gone" if current == WebSocketPeer.STATE_CLOSED else ""

	func available() -> int:
		return messages.size()

	func take_message() -> Variant:
		messages.append_array(arriving)
		arriving.clear()
		return messages.pop_front() if not messages.is_empty() else null

	func send_text(text: String) -> bool:
		if current != WebSocketPeer.STATE_OPEN:
			return false
		sent.append(text)
		return true

	func close(code: int, reason: String) -> void:
		closes.append([code, reason])
		current = WebSocketPeer.STATE_CLOSING

	func request_resource(path: String, token: String, accept_encoding: String) -> int:
		requests.append([path, token, accept_encoding])
		return requests.size()

	func cancel_resource(id: int) -> void:
		cancelled.append(id)

	func take_response() -> Variant:
		return replies.pop_front() if not replies.is_empty() else null

	func reply(id: int, status: int, data: PackedByteArray = PackedByteArray(), coding: int = 0) -> void:
		replies.append({"id": id, "status": status, "coding": coding, "data": data})


## A receiver that records how it ended and never quits the test.
class View extends "res://receiver.gd":
	var failures: Array[String] = []
	var finished_by: String = ""
	var exit_code: int = -1

	func _ready() -> void:
		set_process(false)

	func _fail(_seq: Variant, reason: String, _detail: String) -> void:
		failures.append(reason)
		_finished = true

	func _finish_live() -> void:
		finished_by = "live"
		_finished = true

	func _start_next_connection() -> void:
		finished_by = "next-connection"
		_finished = true

	func _quit(code: int) -> void:
		_finished = true
		exit_code = code


## The env-mode startup, which keeps its own report of a failure.
class StartView extends "res://receiver.gd":
	var exit_code: int = -1

	func _ready() -> void:
		set_process(false)

	func _quit(code: int) -> void:
		_finished = true
		exit_code = code


var _checks: int = 0
var _failures: int = 0
## Takes datagrams and never answers, so a connection to it stays connecting.
var _silent := PacketPeerUDP.new()


func _initialize() -> void:
	_run.call_deferred()


func _check(ok: Variant, what: String) -> void:
	_checks += 1
	if ok != true:
		_failures += 1
		print("[wt-transport-selftest] FAIL: %s" % what)


func _run() -> void:
	_check(RsRustApplier.load_core(EXTENSION) == "", "the adapter loads")
	_check(_silent.bind(0, "127.0.0.1") == OK, "a silent UDP port")
	_client_checks()
	_fetcher_checks()
	_receiver_checks()
	_adapter_checks()
	await _startup_checks()
	print("[wt-transport-selftest] %d checks, %d failed" % [_checks, _failures])
	quit(0 if _failures == 0 else 1)


func _silent_url() -> String:
	return "https://127.0.0.1:%d/render-stream" % _silent.get_local_port()


func _client(session: Session) -> RsLiveClient:
	var client := RsLiveClient.new()
	client.use_web_transport = true
	client.certificate_sha256 = HASH
	client.connect_timeout_ms = 1234
	client._wt = session
	_check(client.open("https://127.0.0.1:5/render-stream", 4096) == OK, "open over the session")
	return client


func _text(value: String) -> Dictionary:
	return {"binary": false, "data": value.to_utf8_buffer()}


func _client_checks() -> void:
	var session := Session.new()
	var client: RsLiveClient = _client(session)
	_check(session.opened == ["https://127.0.0.1:5/render-stream?protocol=render-stream.24", HASH, 4096, 1234],
			"open passes the query, hashes, limit and timeout: %s" % str(session.opened))
	_check(client.peer == null and client.url == "https://127.0.0.1:5/render-stream", "no WebSocket, the caller's url")
	client.queue_descriptor_hello({"protocol": 24, "creditWindow": 2, "token": null, "backing": [1, 1], "css": [1, 1], "dprMilli": 1000})
	client.poll()
	_check(client.state() == WebSocketPeer.STATE_CONNECTING and session.sent.is_empty(), "no hello before open")
	_check(client.send_ack("s", 1, "applied", 2) == ERR_CONNECTION_ERROR, "no ack before open")
	session.current = OPEN
	_check(client.state() == WebSocketPeer.STATE_CONNECTING, "the state is the last poll's")
	client.poll()
	_check(client.state() == OPEN and session.sent.size() == 1, "open sends the hello once")
	client.poll()
	_check(session.sent.size() == 1 and client.selected_protocol() == "render-stream.24", "once, with the protocol")
	_check(client.send_ack("s", 1, "applied", 2) == OK and client.send_text("t") == OK and client.send({"type": "x"}) == OK
			and session.sent.size() == 4, "texts go to the session")

	session.messages = [_text("a"), _text("b")]
	session.arriving = [_text("c")]
	var packets: Array[Dictionary] = client.take_packets()
	_check(packets.size() == 2 and session.messages.size() == 1, "only what waited when asked: %d" % packets.size())

	client.close(4000, "bye")
	_check(session.closes == [[4000, "bye"]] and client.state() == CLOSING, "close")
	client.close(1000, "again")
	_check(session.closes.size() == 1 and client.send_text("late") == ERR_CONNECTION_ERROR, "closed once, nothing after")
	session.current = CLOSED
	client.poll()
	_check(client.state() == CLOSED and client.close_code() == 1006 and client.close_reason() == "gone", "closed")

	# Closed while still connecting: the session is closed and the queued hello never goes out, even
	# if the handshake completes afterwards.
	var early := Session.new()
	var held: RsLiveClient = _client(early)
	held.queue_descriptor_hello({"protocol": 24, "creditWindow": 2, "token": null, "backing": [1, 1], "css": [1, 1], "dprMilli": 1000})
	held.poll()
	held.close(1000, "gave up")
	_check(early.closes == [[1000, "gave up"]] and held.state() == CLOSING, "close while connecting: %s, state %d" % [str(early.closes), held.state()])
	early.current = OPEN
	held.poll()
	_check(early.sent.is_empty(), "no hello after that close: %s" % str(early.sent))

	session.open_reason = "refused"
	_check(client.open("https://127.0.0.1:5/render-stream", 4096) == ERR_CANT_CONNECT and client.last_error == "refused"
			and client.state() == CLOSED, "a refused open")


func _fetcher(session: RefCounted, timeout_ms: int = 5000) -> RsResourceFetcher:
	var fetcher := RsResourceFetcher.new("", 0, "/resources/sha256/", timeout_ms, 0, "token")
	fetcher.use_web_transport(session)
	return fetcher


func _fetcher_checks() -> void:
	var plain: PackedByteArray = "a texture payload, ".repeat(64).to_utf8_buffer()
	var zstd: PackedByteArray = plain.compress(FileAccess.COMPRESSION_ZSTD)
	var gzip: PackedByteArray = plain.compress(FileAccess.COMPRESSION_GZIP)
	var session := Session.new()
	var fetcher: RsResourceFetcher = _fetcher(session)
	fetcher.start(["aa", "bb", "cc"])
	_check(session.requests == [["/resources/sha256/aa", "token", "zstd, gzip"]], "one GET at a time: %s" % str(session.requests))
	_check(not fetcher.poll(), "waits for the reply")
	session.reply(1, 200, plain)
	session.reply(2, 200, zstd, 2)
	session.reply(3, 200, gzip, 1)
	_check(fetcher.poll() and fetcher.error == "" and fetcher.results.size() == 3, "three replies: " + fetcher.error)
	var codings: Array = fetcher.results.map(func(r: Dictionary) -> String: return r["content_encoding"])
	var wire: Array = fetcher.results.map(func(r: Dictionary) -> int: return r["wire_bytes"])
	_check(codings == ["identity", "zstd", "gzip"] and wire == [plain.size(), zstd.size(), gzip.size()], "codings %s, wire %s" % [str(codings), str(wire)])
	_check(fetcher.results.all(func(r: Dictionary) -> bool: return r["data"] == plain and r["bytes"] == plain.size() and r["status"] == 200 and r["error"] == ""), "decoded bodies")
	_check(fetcher.results[0]["headers"] == {"Content-Length": str(plain.size())}
			and fetcher.results[1]["headers"] == {"Content-Length": str(zstd.size()), "Content-Encoding": "zstd"}, "headers")
	_check(fetcher.connects() == 0 and not fetcher.session_lost(), "no HTTP connection")

	session = Session.new()
	fetcher = _fetcher(session)
	fetcher.accept_encoding = "gzip"
	fetcher.start(["aa"])
	# The adapter's answer for it: the session refuses the coding before the body.
	session.replies.append({"id": 1, "error": "resource reply: coding not accepted: zstd"})
	_check(fetcher.poll() and fetcher.error.begins_with("resource-invalid")
			and fetcher.error.contains("Content-Encoding zstd, which this receiver did not ask for (Accept-Encoding: gzip)"), "an unasked coding: " + fetcher.error)
	var unasked: Dictionary = fetcher.results[0]
	_check(unasked["status"] == 200 and unasked["content_encoding"] == "zstd" and unasked["headers"] == {"Content-Encoding": "zstd"}
			and unasked["wire_bytes"] == 0 and not fetcher.session_lost(), "its result: %s" % str(unasked))

	session = Session.new()
	fetcher = _fetcher(session)
	fetcher.start(["aa"])
	session.replies.append({"id": 1, "error": "resource reply: unknown coding"})
	_check(fetcher.poll() and fetcher.error.begins_with("resource-unavailable"), "another broken reply: " + fetcher.error)

	for status: int in [401, 404]:
		session = Session.new()
		fetcher = _fetcher(session)
		fetcher.start(["aa", "bb"])
		session.reply(1, status)
		_check(fetcher.poll() and fetcher.error.begins_with("resource-unavailable") and fetcher.error.contains("answered HTTP %d" % status)
				and fetcher.results.size() == 1 and session.requests.size() == 1 and not fetcher.session_lost(), "HTTP %d: %s" % [status, fetcher.error])

	session = Session.new()
	fetcher = _fetcher(session)
	fetcher.start(["aa"])
	session.reply(1, 503)
	_check(not fetcher.poll() and fetcher.retry_hash() == "aa", "503 backs off")
	OS.delay_msec(300)
	_check(not fetcher.poll() and session.requests.size() == 2, "and asks again")
	session.reply(2, 200, plain)
	_check(fetcher.poll() and fetcher.error == "" and fetcher.results.size() == 1, "after the back-off")

	session = Session.new()
	fetcher = _fetcher(session, 20)
	fetcher.start(["aa"])
	OS.delay_msec(40)
	_check(fetcher.poll() and fetcher.error.contains("no complete response within 20 ms") and session.cancelled == [1], "the timeout cancels: " + fetcher.error)

	# A late reply to a cancelled or replaced request is not the new one's.
	session = Session.new()
	fetcher = _fetcher(session)
	fetcher.start(["aa"])
	fetcher.cancel()
	_check(session.cancelled == [1] and fetcher.done(), "cancel stops the GET")
	fetcher.start(["bb"])
	session.reply(1, 200, "old".to_utf8_buffer())
	_check(not fetcher.poll() and fetcher.results.is_empty(), "the old reply is dropped")
	session.reply(2, 200, plain)
	_check(fetcher.poll() and fetcher.results.size() == 1 and fetcher.results[0]["data"] == plain and fetcher.results[0]["hash"] == "bb", "the new one is taken")

	session = Session.new()
	fetcher = _fetcher(session)
	fetcher.start(["aa"])
	session.reply(1, 503)
	_check(not fetcher.poll(), "backing off")
	fetcher.retain_needed([])
	_check(fetcher.done() and fetcher.error == "", "a superseded retry is dropped")

	session = Session.new()
	fetcher = _fetcher(session)
	fetcher.start(["aa", "bb"])
	session.replies.append({"id": 1, "error": "session closed"})
	_check(fetcher.poll() and fetcher.error.begins_with("resource-unavailable") and fetcher.error.contains("session closed")
			and fetcher.session_lost(), "the session ended: " + fetcher.error)
	fetcher.cancel()
	_check(not fetcher.session_lost(), "cancel forgets it")
	fetcher.start(["aa"])
	session.replies.append({"id": 2, "error": "the stream was reset"})
	_check(fetcher.poll() and not fetcher.session_lost() and fetcher.error.contains("reset"), "a failed stream is not a lost session")


func _streaming_view(session: Session) -> View:
	var view := View.new()
	var client: RsLiveClient = _client(session)
	session.current = OPEN
	view.set("_client", client)
	view.set("_live_phase", "streaming")
	view.set("_stream_report", {"closed_by": null, "close_code": null})
	view.set("_fetcher", _fetcher(session))
	return view


## Runs frames until the view ends, at most `limit_ms`; answers how long it took.
func _run_until_ended(view: Node, ended: Callable, limit_ms: int) -> int:
	var started: int = Time.get_ticks_msec()
	while not ended.call() and Time.get_ticks_msec() - started < limit_ms:
		view.call("_process_live")
		OS.delay_msec(5)
	return Time.get_ticks_msec() - started


func _receiver_checks() -> void:
	# A session that stays closing does not hold the receiver past its own deadlines.
	for phase: String in ["draining", "reconnect-closing"]:
		var session := Session.new()
		var view: View = _streaming_view(session)
		var client: RsLiveClient = view.get("_client")
		client.close(1000, "test")
		view.set("_live_phase", phase)
		view.set("_deadline_msec", Time.get_ticks_msec() + 100)
		var took: int = _run_until_ended(view, func() -> bool: return view.finished_by != "", 2000)
		var want: String = "live" if phase == "draining" else "next-connection"
		_check(view.finished_by == want and took >= 90 and took < 1000, "%s: %s after %d ms" % [phase, view.finished_by, took])
		view.free()

	# The session ends under a pending GET: the close is what gets reported, not the fetch.
	var session := Session.new()
	var view: View = _streaming_view(session)
	var fetcher: RsResourceFetcher = view.get("_fetcher")
	view.set("_pending_apply", {"entry": {"seq": 1}, "meta": {}, "resources": view._empty_resources()})
	fetcher.start(["aa"])
	session.replies.append({"id": 1, "error": "session closed"})
	view._process_live()
	var held: Dictionary = view.get("_pending_apply")
	_check(view.failures.is_empty() and not held.is_empty(), "held for the close: %s" % str(view.failures))
	session.current = CLOSED
	view._process_live()
	_check(view.failures == ["live-disconnected"], "the close: %s" % str(view.failures))
	view.free()

	# After the end record there is no close to wait for: the fetch's own error stands.
	session = Session.new()
	view = _streaming_view(session)
	fetcher = view.get("_fetcher")
	view.set("_end_seen", true)
	view.set("_pending_apply", {"entry": {"seq": 1}, "meta": {}, "resources": view._empty_resources()})
	fetcher.start(["aa"])
	session.replies.append({"id": 1, "error": "session closed"})
	session.current = CLOSED
	view._process_live()
	_check(view.failures == ["resource-unavailable"], "a fetch at the end: %s" % str(view.failures))
	view.free()


func _adapter_client(timeout_ms: int) -> RsLiveClient:
	var client := RsLiveClient.new()
	client.use_web_transport = true
	client.certificate_sha256 = HASH
	client.connect_timeout_ms = timeout_ms
	_check(client.open(_silent_url(), 1 << 20) == OK, "open: " + client.last_error)
	return client


func _until_closed(client: RsLiveClient) -> int:
	var started: int = Time.get_ticks_msec()
	while client.state() != CLOSED and Time.get_ticks_msec() - started < 5000:
		client.poll()
		OS.delay_msec(5)
	return Time.get_ticks_msec() - started


func _adapter_checks() -> void:
	var client: RsLiveClient = _adapter_client(300)
	_check(client.web_transport() != null and client.state() == WebSocketPeer.STATE_CONNECTING, "connecting")
	var old: RsResourceFetcher = _fetcher(client.web_transport())
	old.start(["aa"])
	old.cancel()
	# Left running, so that the replaced session answers it.
	old.start(["bb"])
	_check(client.open(_silent_url(), 1 << 20) == OK, "a reconnect")
	var next: RsResourceFetcher = _fetcher(client.web_transport())
	next.start(["cc"])
	_check(not next.poll() and next.results.is_empty(), "the replaced session's answer is not the new request's: " + next.error)
	var took: int = _until_closed(client)
	_check(client.close_code() == 1006 and client.close_reason() == "connect timed out" and took < 3000,
			"the connect timeout: %d %s after %d ms" % [client.close_code(), client.close_reason(), took])
	_check(next.poll() and next.session_lost() and next.results.size() == 1 and next.results[0]["hash"] == "cc", "a waiting GET fails: " + next.error)

	client = _adapter_client(30000)
	client.queue_descriptor_hello({"protocol": 24, "creditWindow": 2, "token": null, "backing": [1, 1], "css": [1, 1], "dprMilli": 1000})
	client.close(1000, "gave up")
	var gave_up: int = _until_closed(client)
	_check(client.state() == CLOSED and gave_up < 3000, "a connecting session closes when asked: state %d after %d ms" % [client.state(), gave_up])

	client = _adapter_client(0)
	var waiting: RsResourceFetcher = _fetcher(client.web_transport())
	waiting.start(["aa"])
	var started: int = Time.get_ticks_msec()
	client.close(1000, "quit")
	waiting.cancel()
	client = null
	waiting = null
	_check(Time.get_ticks_msec() - started < 700, "dropping a connecting session: %d ms" % (Time.get_ticks_msec() - started))


func _start(settings: Dictionary) -> Array:
	var base: String = ProjectSettings.globalize_path("res://../../.local/wt-transport-%d" % OS.get_process_id())
	var all: Dictionary = {
		"RS_RECEIVER_OUT": base.path_join("applied.json"), "RS_RECEIVER_MODE": "live",
		"RS_RECEIVER_RECEIVED_MAX_BYTES": "0", "RS_RECEIVER_URL": "", "RS_RECEIVER_WT_URL": "",
		"RS_RECEIVER_WT_CERT_SHA256": "", "RS_RECEIVER_ALLOW_LAN": "", "RS_RECEIVER_CONNECT_TIMEOUT": "400",
	}
	all.merge(settings, true)
	var saved: Dictionary = {}
	for key: String in all:
		saved[key] = OS.get_environment(key) if OS.has_environment(key) else null
		OS.set_environment(key, str(all[key]))
	DirAccess.remove_absolute(base.path_join("applied.json"))
	var view := StartView.new()
	root.add_child(view)
	var started: int = Time.get_ticks_msec()
	await view._ready_live()
	view.set_process(false)
	while view.exit_code == -1 and Time.get_ticks_msec() - started < 5000:
		view._process_live()
		OS.delay_msec(5)
	var out: Array = [view.exit_code, Time.get_ticks_msec() - started,
			FileAccess.get_file_as_string(base.path_join("applied.json"))]
	view._dispose_applier()
	view.free()
	for key: String in saved:
		if saved[key] == null:
			OS.unset_environment(key)
		else:
			OS.set_environment(key, str(saved[key]))
	return out


func _startup_checks() -> void:
	var usage: int = preload("res://receiver.gd").EXIT_USAGE
	for refused: Dictionary in [
		{"RS_RECEIVER_WT_URL": "https://10.0.0.2:1/render-stream", "RS_RECEIVER_WT_CERT_SHA256": HASH},
		{"RS_RECEIVER_WT_URL": "https://127.0.0.1:1@10.0.0.2/render-stream", "RS_RECEIVER_WT_CERT_SHA256": HASH},
		{"RS_RECEIVER_WT_URL": "http://127.0.0.1:1/render-stream", "RS_RECEIVER_WT_CERT_SHA256": HASH},
		{"RS_RECEIVER_WT_URL": _silent_url(), "RS_RECEIVER_WT_CERT_SHA256": HASH, "RS_RECEIVER_URL": "ws://127.0.0.1:1/render-stream"},
		{"RS_RECEIVER_WT_CERT_SHA256": HASH, "RS_RECEIVER_URL": "ws://127.0.0.1:1/render-stream"},
	]:
		var result: Array = await _start(refused)
		_check(result[0] == usage, "refused as usage: %s gave %d" % [str(refused), result[0]])

	var missing: Array = await _start({"RS_RECEIVER_WT_URL": _silent_url()})
	_check(missing[0] != 0 and str(missing[2]).contains("live-connect-failed") and str(missing[2]).contains("needs a certificate"),
			"a missing hash: %d" % missing[0])

	for url: String in [_silent_url(), "https://127.0.0.2:9/render-stream"]:
		var late: Array = await _start({"RS_RECEIVER_WT_URL": url, "RS_RECEIVER_WT_CERT_SHA256": HASH,
				"RS_RECEIVER_ALLOW_LAN": "" if url == _silent_url() else "1"})
		var text: String = late[2]
		var report: Dictionary = JSON.parse_string(text) if text != "" else {}
		var live: Dictionary = report.get("live", {})
		_check(late[0] > 0 and late[0] != usage and str(late[2]).contains("live-connect-failed") and late[1] < 3000,
				"the connect deadline: exit %d after %d ms" % [late[0], late[1]])
		_check(live.get("url") == url, "the report names the url: %s" % str(live.get("url")))
		_check(url != _silent_url() or text.contains("connect timed out") or text.contains("close code -1"),
				"and the reason")
