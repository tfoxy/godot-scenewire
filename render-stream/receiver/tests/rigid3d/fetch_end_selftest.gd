extends SceneTree
## Offline test of a timed 3D quit: the 5 s a picture has to be drawn after its fetch count from the
## end of that fetch, not from the start of the frame that polled it. A stall between the two must not
## shorten them. The quit check takes its time as an argument, so no case waits those 5 s out.

## The quit timer and the fetch timeout the cases set, and the receiver's limits that follow.
const QUIT_AFTER_S: int = 1
const FETCH_TIMEOUT_MS: int = 1000
const DRAW_US: int = 5_000_000
const LAST_LIMIT_US: int = FETCH_TIMEOUT_MS * 1000 + 10_000_000
const FETCH_STALL_MS: int = 200
const CHECKS: int = 8


## The receiver with its frames, its connection and its ending taken over by the test.
class View extends "res://receiver.gd":
	var reason: String = ""

	func _ready() -> void:
		set_process(false)

	func _fail(_seq: Variant, why: String, _text: String) -> void:
		reason = why
		_finished = true

	func _finish_live() -> void:
		reason = "ok"
		_finished = true

	func _cancel_rigid3d_draw() -> bool:
		return true

	func _revoke_rigid3d(_why: String, _extra: Dictionary = {}) -> bool:
		return true

	## The applied picture's draw stays suspended.
	func _begin_apply(_entry: Dictionary, _meta: Dictionary, _resources: Dictionary) -> void:
		_submit_pending = true


class Connection extends RsLiveClient:
	func state() -> WebSocketPeer.State:
		return WebSocketPeer.STATE_OPEN

	func outbound_buffered_amount() -> int:
		return 0


## A fetch queue that completes on its first poll, after stalling it.
class SlowFetcher extends RsResourceFetcher:
	var done_us: int = 0

	func _init() -> void:
		super("127.0.0.1", 1, "", FETCH_TIMEOUT_MS, 0)

	func poll() -> bool:
		OS.delay_msec(FETCH_STALL_MS)
		done_us = Time.get_ticks_usec()
		return true

	func session_lost() -> bool:
		return false

	func retry_hash() -> String:
		return ""


var _passed: int = 0
var _failed: int = 0


func _initialize() -> void:
	_run.call_deferred()


func _check(label: String, ok: bool, got: Variant) -> void:
	if ok:
		_passed += 1
	else:
		_failed += 1
		printerr("fetch-end self-test: %s: got %s" % [label, JSON.stringify(got)])


## A live receiver whose picture waits for its fetch.
func _view(three_d: bool) -> View:
	var view := View.new()
	root.add_child(view)
	view._client = Connection.new()
	view._fetcher = SlowFetcher.new()
	view._live = true
	view._quit_after_s = QUIT_AFTER_S
	view._fetch_timeout_ms = FETCH_TIMEOUT_MS
	view._live_phase = "streaming"
	view._pending_apply = {"entry": {"seq": 2}, "meta": {}, "resources": {}}
	if three_d:
		view._rigid3d_observer = RsRigid3DObserver.new()
	return view


## One frame as _process runs it: the quit check at its start, then the fetch poll. The quit timer is
## due `due_offset_us` from the frame start.
func _case(label: String, due_offset_us: int) -> void:
	var view: View = _view(true)
	var fetcher: SlowFetcher = view._fetcher
	var start_us: int = Time.get_ticks_usec()
	var due_us: int = start_us + due_offset_us
	view._live_first_applied_us = due_us - QUIT_AFTER_S * 1_000_000
	view._maybe_finish_live(start_us)
	view._poll_fetches()
	var after_us: int = Time.get_ticks_usec()
	# A later end would let the limit after the timer fail the picture instead.
	_check("%s: the fetch ended in time" % label, after_us + DRAW_US <= due_us + LAST_LIMIT_US, after_us - due_us)
	# The receiver's stamp of the fetch's end lies between done_us and after_us.
	view._maybe_finish_live(fetcher.done_us + DRAW_US - 1)
	_check("%s: still waiting just before 5 s from the fetch's end" % label, view.reason == "", view.reason)
	view._maybe_finish_live(after_us + DRAW_US)
	_check("%s: failed 5 s from the fetch's end" % label, view.reason == "rigid3d-draw", view.reason)


func _run() -> void:
	# A first apply lies the quit timer back from its due time: let the clock get that far.
	var early_ms: int = QUIT_AFTER_S * 1000 + 500 - Time.get_ticks_msec()
	if early_ms > 0:
		OS.delay_msec(early_ms)
	_case("frame starts after the timer", -100_000)
	_case("frame starts before the timer", 50_000)
	var flat: View = _view(false)
	flat._poll_fetches()
	_check("2D: the fetch poll handed the picture on", flat._submit_pending, flat._submit_pending)
	_check("2D: no fetch end is recorded", flat._rigid3d_quit_fetch_us == 0, flat._rigid3d_quit_fetch_us)
	print("fetch-end self-test: %d passed, %d failed" % [_passed, _failed])
	# A script error skips the checks after it, so their count is part of the result.
	quit(0 if _failed == 0 and _passed == CHECKS else 1)
