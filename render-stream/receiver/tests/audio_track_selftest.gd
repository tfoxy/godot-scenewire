extends SceneTree
## The adapter's audio classes without a host: the shapes they answer with, silence without a track,
## one playback at a time, freeing in each order, and no network thread left once an object is freed
## or the extension is deinitialised. Linux only (it counts the threads in /proc). Needs the built
## adapter (scripts/build-rs-core-ext.sh).
##
##   godot --headless --path render-stream/receiver --script res://tests/audio_track_selftest.gd

const EXTENSION: String = "res://ext/rs_core.gdextension"
const CREDENTIAL: String = "c0ffee00c0ffee00c0ffee00c0ffee00"
const VIEW_TOKEN: String = "beefbeefbeefbeefbeefbeefbeefbeef"
const COUNTERS: int = 17

var _checks: int = 0
var _failures: int = 0
## Takes datagrams and never answers, so a connection to it stays connecting.
var _silent := PacketPeerUDP.new()


func _initialize() -> void:
	_run.call_deferred()


## `ok` is a Variant because call() answers one.
func _check(ok: Variant, what: String) -> void:
	_checks += 1
	if ok != true:
		_failures += 1
		print("[audio-track-selftest] FAIL: %s" % what)


func _threads() -> int:
	var count: int = 0
	for task: String in DirAccess.get_directories_at("/proc/self/task"):
		var comm: FileAccess = FileAccess.open("/proc/self/task/%s/comm" % task, FileAccess.READ)
		if comm != null and comm.get_line() in ["rs-wt-audio", "rs-ws-audio"]:
			count += 1
	return count


## The kernel may list a joined thread for a moment more, and a replaced connection ends on its own.
func _settles_at(count: int) -> bool:
	var deadline: int = Time.get_ticks_msec() + 3000
	while _threads() != count:
		if Time.get_ticks_msec() > deadline:
			return false
		OS.delay_msec(2)
	return true


func _run() -> void:
	_check(RsRustApplier.load_core(EXTENSION) == "", "the adapter loads")
	if _failures > 0 or not ClassDB.class_exists("RsAudioTrack"):
		_check(false, "RsAudioTrack is registered")
		_finish()
		return
	_check(ClassDB.class_exists("RsAudioStream") and ClassDB.class_exists("RsAudioPlayback"), "the stream classes are registered")
	_check(_silent.bind(0, "127.0.0.1") == OK, "a silent UDP port")
	var url: String = "https://127.0.0.1:%d/render-stream?protocol=render-stream-audio.1" % _silent.get_local_port()
	_answers(url)
	_check(_settles_at(0), "freeing the objects ends their threads: %d left" % _threads())
	_websocket()
	_check(_settles_at(0), "over a WebSocket too: %d left" % _threads())
	_playbacks(url)
	_check(_settles_at(0), "and in each order: %d left" % _threads())
	_unmade()
	_unload(url)
	_finish()


func _open(track: Object, url: String) -> String:
	return track.call("open", url, "ab".repeat(32), 0, "", CREDENTIAL, VIEW_TOKEN)


## The largest sample of `frames` frames of the playback.
func _peak(playback: AudioStreamPlayback, frames: int = 512) -> float:
	var mixed: PackedVector2Array = playback.mix_audio(1.0, frames)
	_check(mixed.size() == frames, "the playback returns every frame asked for: %d" % mixed.size())
	var peak: float = 0.0
	for frame: Vector2 in mixed:
		peak = maxf(peak, maxf(absf(frame.x), absf(frame.y)))
	return peak


func _answers(url: String) -> void:
	var track: Object = ClassDB.instantiate("RsAudioTrack")
	_check(track.call("state") == 0 and track.call("reason") == "", "a new track is closed")
	var counters: Dictionary = track.call("counters")
	var total: int = 0
	for value: int in counters.values():
		total += value
	_check(counters.size() == COUNTERS and total == 0, "and its counts are zero: %s" % str(counters))
	var reports: PackedInt64Array = track.call("lane_reports")
	_check(reports.is_empty(), "and it has no lane reports")
	track.call("poll")
	track.call("close")
	track.call("set_volume", 1)
	track.call("set_output_latency", 0.02)

	for attempt: Array in [
		["https://localhost:1/x", "ab".repeat(32), ""],
		[url, "", ""],
		[url, "ab".repeat(32), "0".repeat(31)],
	]:
		var refused: String = track.call("open", attempt[0], attempt[1], 0, attempt[2], CREDENTIAL, VIEW_TOKEN)
		_check(refused != "" and track.call("state") == 0, "a refused open: %s" % refused)
		_check(track.call("reason") == refused, "whose reason stays: %s" % str(track.call("reason")))
		_check(not refused.contains(CREDENTIAL) and not refused.contains(VIEW_TOKEN), "with no token in it")
	_check(_threads() == 0, "a refused open starts nothing")

	_check(_open(track, url) == "", "open")
	_check(track.call("state") == 1, "connecting: %s" % str(track.call("state")))
	_check(_settles_at(1), "one network thread: %d" % _threads())
	_check(_open(track, url) == "", "a second open replaces the track")
	_check(_settles_at(1), "with one network thread: %d" % _threads())
	track.call("close")
	_check(track.call("state") == 0 and _settles_at(0), "close ends it: %d" % _threads())

	var other: Object = ClassDB.instantiate("RsAudioTrack")
	_check(_open(track, url) == "" and _open(other, url) == "", "two tracks")
	_check(_settles_at(2), "two network threads: %d" % _threads())
	# Both are freed on return.


## The same object over a WebSocket, to a port that takes the connection and never answers it.
func _websocket() -> void:
	var server := TCPServer.new()
	_check(server.listen(0, "127.0.0.1") == OK, "a silent TCP port")
	var url: String = "ws://127.0.0.1:%d/render-stream" % server.get_local_port()
	var base: String = "http://127.0.0.1:%d" % server.get_local_port()
	var track: Object = ClassDB.instantiate("RsAudioTrack")
	for attempt: Array in [
		["http://127.0.0.1:1/x", base, ""],
		[url, "http://127.0.0.1:1", ""],
		[url.replace("ws:", "wss:"), base.replace("http:", "https:"), "no certificate"],
	]:
		var refused: String = track.call("open_websocket", attempt[0], attempt[1], 0, attempt[2], CREDENTIAL, VIEW_TOKEN)
		_check(refused != "" and track.call("state") == 0, "a refused open: %s" % refused)
		_check(not refused.contains(CREDENTIAL) and not refused.contains(VIEW_TOKEN), "with no token in it")
	_check(_threads() == 0, "a refused open starts nothing")
	_check(track.call("open_websocket", url, base, 0, "", CREDENTIAL, VIEW_TOKEN) == "", "open_websocket")
	_check(track.call("state") == 1, "connecting: %s" % str(track.call("state")))
	_check(_settles_at(1), "one network thread: %d" % _threads())
	track.call("close")
	_check(track.call("state") == 0 and _settles_at(0), "close ends it: %d" % _threads())


func _playbacks(url: String) -> void:
	var track: Object = ClassDB.instantiate("RsAudioTrack")
	var early: AudioStream = track.call("stream")
	var unopened: AudioStreamPlayback = early.instantiate_playback()
	_check(_peak(unopened) == 0.0, "a playback taken before the open is silent")
	_check(_open(track, url) == "", "open")
	var stream: AudioStream = track.call("stream")
	var first: AudioStreamPlayback = stream.instantiate_playback()
	var second: AudioStreamPlayback = stream.instantiate_playback()
	first.start()
	_check(first.is_playing() and second.is_playing(), "a playback is always playing")
	# Nothing has arrived, so the mixer's own idle level is all the first one has; the second has none.
	_check(_peak(first) < 0.001 and _peak(second) == 0.0, "a second playback is silent")
	_check(first.get_playback_position() > 0.0, "the position counts the frames mixed")
	second = null
	first = null
	var third: AudioStreamPlayback = stream.instantiate_playback()
	_check(_peak(third) < 0.001, "the render side comes back when its playback goes")

	track = null
	_check(_peak(third) == 0.0, "freeing the track leaves its playback silent")
	_check(_settles_at(0), "and joins its thread: %d left" % _threads())
	var late: AudioStreamPlayback = stream.instantiate_playback()
	_check(_peak(late) == 0.0, "a stream held past its track is silent")
	third = null
	late = null
	stream = null

	track = ClassDB.instantiate("RsAudioTrack")
	_check(_open(track, url) == "", "open")
	stream = track.call("stream")
	first = stream.instantiate_playback()
	stream = null
	first = null
	track.call("close")


## A stream or playback that no track made.
func _unmade() -> void:
	var stream: AudioStream = ClassDB.instantiate("RsAudioStream")
	var playback: AudioStreamPlayback = stream.instantiate_playback()
	_check(_peak(playback) == 0.0, "a stream of no track is silent")
	var alone: AudioStreamPlayback = ClassDB.instantiate("RsAudioPlayback")
	_check(_peak(alone) == 0.0, "so is a playback of no stream")


## A track that is never freed must not keep its thread past deinitialisation: the library goes away
## under it.
func _unload(url: String) -> void:
	var leaked: RefCounted = ClassDB.instantiate("RsAudioTrack")
	_check(_open(leaked, url) == "", "open, never freed")
	_check(_settles_at(1), "its network thread: %d" % _threads())
	leaked.reference()
	leaked = null
	_check(_threads() == 1, "the track outlives its variable")
	var started: int = Time.get_ticks_msec()
	var status: GDExtensionManager.LoadStatus = GDExtensionManager.unload_extension(EXTENSION)
	var took: int = Time.get_ticks_msec() - started
	_check(status == GDExtensionManager.LOAD_STATUS_OK, "the extension unloads: %d" % status)
	_check(took < 1500, "joining is bounded: %d ms" % took)
	_check(_settles_at(0), "deinitialisation ends the thread: %d left" % _threads())


func _finish() -> void:
	print("[audio-track-selftest] %d checks, %d failed" % [_checks, _failures])
	quit(0 if _failures == 0 else 1)
