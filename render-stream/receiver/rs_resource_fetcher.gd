class_name RsResourceFetcher
extends RefCounted
## The live receiver's fetcher for out-of-band resource payloads ("Apply
## order per transaction" step 2, G2c2; render-stream.md "Out-of-band resources"): `GET <http_path><hash>`
## on the WebSocket's own host and port, or a GET on the WebTransport session. Up to four slots
## run concurrently, each with its own deadline and retry state. Each HTTP slot has its own
## keep-alive HTTPClient (read chunk 65536) and each WebTransport GET uses its own stream.
## The receiver polls from _process so the rendered loop keeps presenting the previous state
## while fetches run. With start(), `delay_ms` greater than zero selects one slot.
##
## start(hashes) queues one transaction's misses; poll() advances them; done() is true once every
## needed hash has a result or one failed. Results are delivered in the order requested, even
## when requests complete out of order. Each result is {hash, status, bytes, data, start_us,
## end_us, delay_us, headers, error}: `start_us` is when the request was issued (after the injected
## delay), `end_us` when the body was complete, `headers` the response's Content-Type,
## Content-Length, Cache-Control and ETag. A stale keep-alive gets one fresh connection before
## response headers complete. HTTP 408 backs off the affected slot. HTTP 429 and 503 (also 503
## over WebTransport) back off the whole queue, requeue the other unfinished requests and limit
## concurrency to one until the next start(). Other HTTP failures, connection errors and attempts
## exceeding `timeout_ms` stop the queue and cancel the remaining requests. `retain_needed()`
## discards superseded requests and bodies. Verification, payload decoding and the cache are
## RsResourceCache's (add_fetched), never this class's.
##
## `max_body_bytes` (0: off; a rigid3d version 3 receiver sets the session's max_payload_bytes):
## no body in any slot may be longer, whether as declared by Content-Length, as received (a coded body too)
## or as decoded. The first two stop the read before the bytes are kept. A 200 over the limit is
## `resource-invalid`. A chunked response is checked per HTTP chunk, which HTTPClient holds whole
## (at most 16 MiB) before handing it over.
## Over WebTransport the size check happens when the session hands over the body it has already read.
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
## (render-stream.md "Out-of-band resources"). A reply names a status
## and a coding, so `headers` holds Content-Length and, for a coded body, Content-Encoding. The
## session refuses a coding this receiver did not ask for before the body, so that result has no
## bytes and no Content-Length.
##
## want() in place of start() settles every GET on its own, for a receiver that draws while resources
## are missing (render-stream.md "Version 3"). A fetcher is used through one of the two, never both.
## The caller passes what the newest picture misses whenever that changes, polls every frame and pops
## `results`, which come in the order they complete. Each row also has an `outcome`:
## - `ok`: `data` is the body, for the caller to verify.
## - `temporary`: missing for now (408, 429, 5xx, a timeout, a lost connection, a broken reply).
##   Reported once, after the fast retries; the slow ones go on while the hash is wanted.
## - `missing`: missing for good (404 and every other status, redirects too). Asked again only once
##   the hash was left out of a want() and named again.
## - `refused`: the host sent a body that breaks a rule (size, coding, decoding). Never asked again
##   while wanted. Alone among the failures it is an error of the stream.
## `error` stays "" and done() says that nothing is left to ask for.
## The retries are the browser's (fetcher.ts, loop.ts), except that a 429 or 503 also holds back
## every new GET for THROTTLE_MS, while the running ones go on. `timeout_ms` counts from the last
## bytes. Over WebTransport the session counts it, because it hands over whole bodies only.
## When the WebTransport session ends, session_lost() turns true, nothing is reported for the GETs it
## took along and nothing more is asked: the receiver's next connection brings a new fetcher.

const MAX_SLOTS: int = 4
const READ_CHUNK: int = 65536
## A bound on the polls per slot in one poll() call (each one non-blocking).
const MAX_POLLS_PER_CALL: int = 64
## The largest decoded body a coded response may declare (a bound on a hostile frame header).
const MAX_DECODED_BYTES: int = 1 << 30
const KEPT_HEADERS: Array[String] = ["Content-Type", "Content-Length", "Cache-Control", "ETag", "Content-Encoding", "Vary", "Transfer-Encoding", "Connection"]
## RsWebTransport's answer to a GET whose session ended or was replaced.
const SESSION_CLOSED: String = "session closed"
## Starts its answer to a 200 in a coding the GET did not accept; the coding's name follows.
const CODING_REFUSED: String = "resource reply: coding not accepted: "
## Its answers to a reply that breaks the size or coding rule whatever the receiver asked for.
const REFUSED_REPLIES: Array[String] = ["resource reply: unknown coding", "resource reply: body too large"]
## want(): the waits after a temporary failure, the last one repeated. The fourth failure in a row is
## the one reported. A slow wait gets up to a tenth more, so that receivers do not ask in step.
const RETRY_DELAYS_MS: Array[int] = [250, 500, 1000, 2000, 4000]
const FAST_RETRIES: int = 3
## want(): short and fixed, because a host also answers 503 for a single resource it cannot make now.
## Under a busy host each hash backs off by itself.
const THROTTLE_MS: int = 250

var host: String = ""
var port: int = 0
var scheme: String = "http"
var path_prefix: String = "/resources/sha256/"
var timeout_ms: int = 10000
var delay_ms: int = 0
## HTTPClient never follows Location. Strict callers reject at headers, before reading a body.
var reject_redirects: bool = false
var max_body_bytes: int = 0
var auth_token: String = ""
## G8kz: the Accept-Encoding value sent by the native HTTPClient path ("" = none).
var accept_encoding: String = "zstd, gzip"

var results: Array[Dictionary] = []
var error: String = ""

var _slots: Array[FetchSlot] = []
var _slot_limit: int = 0
var _queue_delay_until_msec: int = 0
var _hashes: Array[String] = []
var _queue: Array[int] = []
## Retry state of requests returned to the queue by throttling.
var _queued_retries: Dictionary = {}
## Completed rows waiting for earlier requests, or null for a discarded request.
var _completed: Dictionary = {}
var _next_result: int = 0
var _wt: RefCounted = null
var _session_lost: bool = false
## want(): each wanted hash not yet fetched, as {attempt, running, settled}. In the order they get their
## turn: a new hash goes to the end, a failed one once its retry is due.
var _wanted: Dictionary = {}
## want(): when the retry of each hash that waits for one is due.
var _retries: Dictionary = {}
var _settles_alone: bool = false
# A speculative GET shares the session's response queue but never occupies a demand slot.
var _background: FetchSlot = null
var _background_bytes: int = 0
var _background_connects: int = 0
var _background_result: Dictionary = {}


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


## Queues `hashes` (results are delivered in this order). Clears the previous results.
func start(hashes: Array[String]) -> void:
	_slot_limit = 1 if delay_ms > 0 else MAX_SLOTS
	for i: int in _slots.size():
		_slots[i].reset(i >= _slot_limit)
	while _slots.size() < _slot_limit:
		_slots.append(FetchSlot.new())
	for slot: FetchSlot in _slots:
		slot.configure(self)
	_session_lost = false
	_queue_delay_until_msec = 0
	results.clear()
	error = ""
	_hashes = hashes.duplicate()
	_queue.assign(range(hashes.size()))
	_queued_retries.clear()
	_completed.clear()
	_next_result = 0
	if background_running():
		_background.index = _hashes.find(_background._current["hash"])
		if _background.index >= 0:
			_queue.erase(_background.index)
			_background._deadline_msec = Time.get_ticks_msec() + timeout_ms
	_fill_slots()


## Settles every GET on its own (see the top). `hashes` is all that the newest picture misses: a new
## one is queued, one already queued, running or settled is left as it is, and one no longer named is
## dropped with its GET and its result, a refused body's excepted.
func want(hashes: Array[String]) -> void:
	_settles_alone = true
	while _slots.size() < MAX_SLOTS:
		_slots.append(FetchSlot.new())
	var named := {}
	for hash_name: String in hashes:
		named[hash_name] = true
	results = results.filter(func(row: Dictionary) -> bool:
		return row["outcome"] == "refused" or named.has(row["hash"]))
	for slot: FetchSlot in _slots:
		if slot.index >= 0 and not named.has(slot._current["hash"]):
			slot.reset(true)
	for hash_name: String in _wanted.keys():
		if not named.has(hash_name):
			_wanted.erase(hash_name)
			_retries.erase(hash_name)
	# A body not popped yet is not in the caller's cache, so the caller still names it.
	for row: Dictionary in results:
		named.erase(row["hash"])
	for hash_name: String in named:
		if not _wanted.has(hash_name):
			_wanted[hash_name] = {"attempt": 0, "running": false, "settled": false}
	_fill_alone()


## Starts the wanted GETs that are due, in the order of `_wanted`, so that neither new hashes nor
## retries are passed over for ever.
func _fill_alone() -> void:
	var now: int = Time.get_ticks_msec()
	if _session_lost or now < _queue_delay_until_msec:
		return
	for hash_name: String in _retries.keys():
		if _retries[hash_name] <= now:
			_retries.erase(hash_name)
			var entry: Dictionary = _wanted[hash_name]
			_wanted.erase(hash_name)
			_wanted[hash_name] = entry
	for slot: FetchSlot in _slots:
		if slot.index >= 0:
			continue
		var next: String = ""
		for hash_name: String in _wanted:
			var entry: Dictionary = _wanted[hash_name]
			if not entry["running"] and not entry["settled"] and not _retries.has(hash_name):
				next = hash_name
				break
		if next == "":
			return
		_wanted[next]["running"] = true
		slot.configure(self)
		slot.start(next, 0, {})
		if slot.done():
			_settle_alone(slot)


func _settle_alone(slot: FetchSlot) -> void:
	if slot._session_lost:
		_session_lost = true
		for other: FetchSlot in _slots:
			other.reset(true)
		return
	var row: Dictionary = slot._current
	var hash_name: String = row["hash"]
	var entry: Dictionary = _wanted[hash_name]
	var outcome: String = _outcome(row)
	row["outcome"] = outcome
	slot.reset(false)
	entry["running"] = false
	if row["status"] in [429, 503]:
		_queue_delay_until_msec = Time.get_ticks_msec() + THROTTLE_MS
	if outcome == "ok":
		_wanted.erase(hash_name)
	elif outcome == "temporary":
		var attempt: int = entry["attempt"]
		var delay: int = RETRY_DELAYS_MS[mini(attempt, RETRY_DELAYS_MS.size() - 1)]
		if attempt >= FAST_RETRIES:
			delay += int(delay * randf_range(0.0, 0.1))
		_retries[hash_name] = Time.get_ticks_msec() + delay
		entry["attempt"] = attempt + 1
		if attempt != FAST_RETRIES:
			return
	else:
		entry["settled"] = true
	results.append(row)


static func _outcome(row: Dictionary) -> String:
	var failure: String = row["error"]
	if failure == "":
		return "ok"
	if failure.begins_with("resource-invalid"):
		return "refused"
	var status: Variant = row["status"]
	# 200: its body did not arrive whole.
	if status == null or status in [200, 408, 429] or (status >= 500 and status <= 599):
		return "temporary"
	return "missing"


func _poll_alone() -> bool:
	for _i: int in MAX_POLLS_PER_CALL:
		var progress: bool = false
		_fill_alone()
		if _wt != null:
			var answered: FetchSlot = _take_wt_reply()
			if answered != null:
				_settle_alone(answered)
				continue
		for slot: FetchSlot in _slots:
			if slot.index < 0:
				continue
			var before_phase: String = slot._phase
			var before_size: int = slot._current_size()
			slot._poll_once()
			if slot.done():
				_settle_alone(slot)
				progress = true
			elif slot._phase != before_phase or slot._current_size() != before_size:
				progress = true
		if not progress:
			break
	return done()


## Starts one speculative GET only when demand is idle. Its answer is taken separately.
func start_background(hash: String, expected_bytes: int) -> bool:
	# want() never asks for one: its rows settle by other rules.
	if _settles_alone or not done() or background_running() or not _background_result.is_empty():
		return false
	_background = FetchSlot.new()
	_background.configure(self)
	_background.background = true
	_background_bytes = expected_bytes
	_background.start(hash, -1, {})
	return true


func background_running() -> bool:
	return _background != null


func take_background() -> Dictionary:
	var answer: Dictionary = _background_result
	_background_result = {}
	return answer


## True when nothing is queued or running (every result is in, or an error stopped the queue).
func done() -> bool:
	if _settles_alone:
		return _session_lost or _wanted.values().all(func(entry: Dictionary) -> bool: return entry["settled"])
	return _next_result == _hashes.size()


## While backing off, the receiver can drop a GET superseded by a newer state.
func retry_hash() -> String:
	for slot: FetchSlot in _slots:
		if slot._phase == "retry":
			return slot._current["hash"]
	if not _queue.is_empty() and Time.get_ticks_msec() < _queue_delay_until_msec:
		return _hashes[_queue.front()]
	return ""


## A newer state will requeue its own misses. Preserve wanted requests and their retry
## deadlines, and completed bodies it can use, but never suppress a failure.
func retain_needed(misses: Array[String]) -> void:
	var needed := {}
	for hash_name: String in misses:
		needed[hash_name] = true
	results = results.filter(func(result: Dictionary) -> bool:
		return result["error"] != "" or needed.has(result["hash"]))
	for request_index: int in _completed:
		var row: Variant = _completed[request_index]
		if row != null and row["error"] == "" and not needed.has(row["hash"]):
			_completed[request_index] = null
	for slot: FetchSlot in _slots:
		if slot.index >= 0 and not needed.has(_hashes[slot.index]):
			_completed[slot.index] = null
			slot.reset(true)
	# If a newer state supersedes a joined request, it is speculative again.
	if background_running() and _background.index >= 0 and not needed.has(_hashes[_background.index]):
		_completed[_background.index] = null
		_background.index = -1
	var wanted: Array[int] = []
	for request_index: int in _queue:
		if needed.has(_hashes[request_index]):
			wanted.append(request_index)
		else:
			_completed[request_index] = null
			_queued_retries.erase(request_index)
	_queue = wanted
	_publish_ready()


## Forgets the completed bodies; each result keeps everything else.
func drop_bodies() -> void:
	for result: Dictionary in results:
		result["data"] = PackedByteArray()
	for row: Variant in _completed.values():
		if row != null:
			row["data"] = PackedByteArray()


## TCP connections made so far (each slot may reuse its own keep-alive connection).
func connects() -> int:
	var count: int = _background_connects
	if background_running():
		count += _background._connects
	for slot: FetchSlot in _slots:
		count += slot._connects
	return count


## Drops whatever is running or queued (a reconnect starts a fresh session).
func cancel() -> void:
	_stop_queue()
	_wanted.clear()
	_retries.clear()
	if background_running():
		_background_connects += _background._connects
		_background.reset(true)
		_background = null
	_background_result = {}
	_session_lost = false


## Preserve completed rows in their requested order even if a failure or cancel leaves gaps.
func _stop_queue() -> void:
	if background_running():
		_background.index = -1
	_queue.clear()
	_queued_retries.clear()
	for slot: FetchSlot in _slots:
		slot.reset(true)
	var indices: Array = _completed.keys()
	indices.sort()
	for request_index: int in indices:
		var row: Variant = _completed[request_index]
		if row != null:
			results.append(row)
	_completed.clear()
	_next_result = _hashes.size()


func _publish_ready() -> void:
	while _completed.has(_next_result):
		var row: Variant = _completed[_next_result]
		if row != null:
			results.append(row)
		_completed.erase(_next_result)
		_next_result += 1


func _collect(slot: FetchSlot) -> void:
	if slot == _background:
		_collect_background()
		return
	_completed[slot.index] = slot._current
	if slot.error != "":
		error = slot.error
		_session_lost = slot._session_lost
		_stop_queue()
		return
	if _slot_limit == 1:
		_queue_delay_until_msec = 0
	slot.reset(false)
	_publish_ready()


## A joined success has the ordinary demand result shape. If the speculative transfer failed,
## put that demand back in the queue for its fresh GET, with ordinary error handling.
func _collect_background() -> void:
	var row: Dictionary = _background._current
	var index: int = _background.index
	row["joined"] = index >= 0
	if index < 0 and row["error"] == "" and row["bytes"] != _background_bytes:
		row["size_mismatch"] = true
		row["error"] = RsWire.err("resource-invalid", "hinted payload length differs from selection")
	_background_result = row.duplicate()
	if index >= 0:
		_background_result["data"] = PackedByteArray()
		if row["error"] == "":
			_completed[index] = row
			_publish_ready()
		else:
			_queue.push_front(index)
			_queue.sort()
	_background_connects += _background._connects
	_background.reset(true)
	_background = null


func _fill_slots() -> void:
	if Time.get_ticks_msec() < _queue_delay_until_msec:
		return
	for i: int in _slot_limit:
		if _queue.is_empty():
			return
		var slot: FetchSlot = _slots[i]
		if slot.index >= 0:
			continue
		var request_index: int = _queue.pop_front()
		var retry: Dictionary = _queued_retries.get(request_index, {})
		_queued_retries.erase(request_index)
		slot.start(_hashes[request_index], request_index, retry)
		if slot.done():
			_collect(slot)
			if error != "":
				return


## A 429 or 503 backs off the entire queue. Keep the blocked request and its deadline;
## return the other unfinished requests to the queue and close their connections.
func _throttle(blocked: FetchSlot) -> void:
	for slot: FetchSlot in _slots:
		if slot == blocked:
			continue
		if slot.index >= 0:
			_queue.append(slot.index)
			var retry: Dictionary = {"retry_ms": slot._retry_ms, "start_us": slot._current["start_us"]}
			if slot._phase == "retry":
				retry["delay_until_msec"] = slot._delay_until_msec
			_queued_retries[slot.index] = retry
		slot.reset(true)
	_queue.sort()
	_slots.erase(blocked)
	_slots.push_front(blocked)
	_slot_limit = 1


func _queue_backoff(slot: FetchSlot) -> bool:
	if slot._phase != "retry" or slot._backoff_code not in [429, 503]:
		return false
	_queue_delay_until_msec = slot._delay_until_msec
	if _slot_limit > 1:
		_throttle(slot)
	_take_background_during_backoff()
	return true


## A session has one response queue for all GET streams. Dispatch by request id, dropping
## replies to cancelled or replaced requests, and stop after delivering one live reply.
func _take_wt_reply() -> FetchSlot:
	var reply: Variant = _wt.call("take_response")
	while reply != null:
		var id: int = RsWire.as_int(reply["id"])
		if background_running() and _background._wt_id != 0 and _background._wt_id == id:
			var answer: Dictionary = reply
			_background._accept_wt_reply(answer)
			return _background
		for slot: FetchSlot in _slots:
			if slot._wt_id != 0 and slot._wt_id == id:
				var answer: Dictionary = reply
				slot._accept_wt_reply(answer)
				return slot
		reply = _wt.call("take_response")
	return null


## Backoff leaves one demand slot with no live request id. Read the background reply before
## checking its deadline, including while demand waits to retry.
func _take_background_during_backoff() -> void:
	if _wt != null and background_running() and _slots[0]._wt_id == 0 and _take_wt_reply() == _background:
		_collect_background()


## Advance each running request without blocking, stopping once no slot makes progress.
func poll() -> bool:
	# Nothing was asked for yet.
	if _slots.is_empty() and not background_running():
		return done()
	if _settles_alone:
		return _poll_alone()
	for _i: int in MAX_POLLS_PER_CALL:
		var progress: bool = false
		if _queue_delay_until_msec != 0:
			_take_background_during_backoff()
		if background_running():
			var before_phase: String = _background._phase
			var before_size: int = _background._current_size()
			_background._poll_once()
			if _background.done():
				_collect_background()
				progress = true
			else:
				progress = _background._phase != before_phase or _background._current_size() != before_size
		_fill_slots()
		for i: int in _slot_limit:
			var slot: FetchSlot = _slots[i]
			if slot.index < 0:
				continue
			var before_phase: String = slot._phase
			var before_size: int = slot._current_size()
			slot._poll_once()
			if slot.done():
				_collect(slot)
				if error != "":
					return true
				progress = true
			elif _queue_backoff(slot):
				return false
			elif slot._phase != before_phase or slot._current_size() != before_size:
				if before_phase == "retry" and _slot_limit == 1:
					_queue_delay_until_msec = 0
				progress = true
		if _wt != null and (not done() or background_running()):
			var slot: FetchSlot = _take_wt_reply()
			if slot != null:
				progress = true
				if slot.done():
					_collect(slot)
					if error != "":
						return true
				elif _queue_backoff(slot):
					return false
		if (done() and not background_running()) or not progress:
			break
	return done()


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


## One request at a time, with its own connection, body, deadline and backoff.
class FetchSlot extends RefCounted:
	var host: String = ""
	var port: int = 0
	var scheme: String = "http"
	var path_prefix: String = "/resources/sha256/"
	var timeout_ms: int = 10000
	var delay_ms: int = 0
	## HTTPClient never follows Location. Strict callers reject at headers, before reading a body.
	var reject_redirects: bool = false
	var max_body_bytes: int = 0
	var auth_token: String = ""
	## G8kz: the Accept-Encoding value sent by the native HTTPClient path ("" = none).
	var accept_encoding: String = "zstd, gzip"

	## want(): a 408, 429 or 503 ends the GET like any failure, and over HTTP the deadline moves with the
	## bytes. Over WebTransport the session keeps it.
	var settles_alone: bool = false

	var index: int = -1
	var background: bool = false
	var error: String = ""
	var _backoff_code: int = 0
	var _client: HTTPClient = null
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


	func configure(fetcher: RsResourceFetcher) -> void:
		host = fetcher.host
		port = fetcher.port
		scheme = fetcher.scheme
		path_prefix = fetcher.path_prefix
		timeout_ms = fetcher.timeout_ms
		delay_ms = fetcher.delay_ms
		reject_redirects = fetcher.reject_redirects
		settles_alone = fetcher._settles_alone
		max_body_bytes = fetcher.max_body_bytes
		auth_token = fetcher.auth_token
		accept_encoding = fetcher.accept_encoding
		_wt = fetcher._wt


	func reset(close_connection: bool) -> void:
		if close_connection or not done():
			_disconnect()
		index = -1
		_current = {}
		_phase = "idle"
		error = ""
		_session_lost = false
		_backoff_code = 0


	func done() -> bool:
		return _phase == "idle"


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


	func start(hash: String, request_index: int, retry: Dictionary) -> void:
		index = request_index
		_retry_ms = RsWire.as_int(retry.get("retry_ms", 250))
		_current = {
			"hash": hash, "status": null, "bytes": 0, "data": PackedByteArray(), "start_us": retry.get("start_us", 0),
			"end_us": 0, "delay_us": 0, "headers": {}, "error": "",
			"wire_bytes": 0, "content_encoding": "identity", "decode_us": 0,
		}
		if retry.has("delay_until_msec"):
			_delay_until_msec = RsWire.as_int(retry["delay_until_msec"])
			_phase = "retry"
		elif delay_ms > 0:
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
		_phase = "idle"
		_disconnect()


	## Starts the current fetch: on the open connection if it is still connected, else a new one.
	func _issue() -> void:
		var first: bool = _current["start_us"] == 0
		if first:
			_current["start_us"] = Time.get_ticks_usec()
		_backoff_code = 0
		_reused = false
		_http_poll_error = OK
		_deadline_msec = Time.get_ticks_msec() + timeout_ms
		if _wt != null:
			_wt_id = _wt.call("request_resource", path_prefix + str(_current["hash"]), auth_token, accept_encoding,
					timeout_ms if settles_alone else 0)
			_phase = "requesting"
			# No request was made, so no answer comes and the session times nothing.
			if settles_alone and _wt_id == 0:
				_fail("GET %s%s: no request" % [path_prefix, _current["hash"]])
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
		if background or not _reused:
			_fail(detail)
			return
		_client.close()
		_client = null
		_issue()


	func _backoff(code: int) -> void:
		if settles_alone:
			_current["status"] = code
			_fail("GET %s%s answered HTTP %d" % [path_prefix, _current["hash"], code])
			return
		_backoff_code = code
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


	func _current_size() -> int:
		if _current.is_empty():
			return -1
		var data: PackedByteArray = _current["data"]
		return data.size()


	func _poll_once() -> bool:
		if _phase == "idle":
			return true
		if _phase == "delay" or _phase == "retry":
			if Time.get_ticks_msec() >= _delay_until_msec:
				_issue()
			return done()
		if Time.get_ticks_msec() > _deadline_msec and not settles_alone:
			var detail := "GET %s%s: no complete response within %d ms (RS_RECEIVER_FETCH_TIMEOUT_MS)" % [path_prefix, _current["hash"], timeout_ms]
			if _phase == "requesting" and _wt == null:
				_request_failed(detail)
			else:
				_fail(detail)
			return done()
		if _wt != null:
			return false  # The fetcher dispatches the session's replies to their slots.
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
					if not background and code in [408, 429, 503]:
						_backoff(code)
						return done()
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
		# Only now: after a long frame the bytes may have been waiting, and reading them moves the deadline.
		if settles_alone and not done() and Time.get_ticks_msec() > _deadline_msec:
			_fail("GET %s%s: no complete response within %d ms (RS_RECEIVER_FETCH_TIMEOUT_MS)" % [path_prefix, _current["hash"], timeout_ms])
		return done()


	## Handles the reply dispatched to this running GET by the fetcher.
	func _accept_wt_reply(answer: Dictionary) -> void:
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
			if settles_alone and reason in REFUSED_REPLIES:
				_fail_invalid("GET %s%s: %s" % [path_prefix, _current["hash"], reason])
				return
			_session_lost = reason == SESSION_CLOSED
			_fail("GET %s%s: %s" % [path_prefix, _current["hash"], reason])
			return
		var code: int = answer["status"]
		if code == 503 and not background:
			_backoff(code)
			return
		var data: PackedByteArray = answer["data"]
		var coding: int = answer["coding"]
		var headers: Dictionary = {"Content-Length": str(data.size())}
		if coding != 0:
			headers["Content-Encoding"] = {1: "gzip", 2: "zstd"}.get(coding, "coding %d" % coding)
		_current["status"] = code
		_current["headers"] = headers
		if max_body_bytes > 0 and data.size() > max_body_bytes:
			_fail_oversize("Content-Length %d" % data.size())
			return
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
		_bytes_came()
		_trace("headers")


	func _bytes_came() -> void:
		if settles_alone:
			_deadline_msec = Time.get_ticks_msec() + timeout_ms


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
				_bytes_came()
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


	## The whole body is in `_current`: check the status and decode it.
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
		_phase = "idle"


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
			var size: int = RsResourceFetcher.zstd_content_size(coded)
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


	func _fail_unasked(coding: String) -> void:
		_fail_invalid("GET %s%s: Content-Encoding %s, which this receiver did not ask for (Accept-Encoding: %s)" % [path_prefix, _current["hash"], coding, accept_encoding])


	## G8kz: _fail() with the resource-invalid code (a body that arrived but cannot be used).
	func _fail_invalid(detail: String) -> void:
		_fail(detail)
		_current["error"] = RsWire.err("resource-invalid", detail)
		error = _current["error"]
