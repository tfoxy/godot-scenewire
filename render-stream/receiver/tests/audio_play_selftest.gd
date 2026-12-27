extends SceneTree
## Plays an audio track from a real host and records what comes out of the player's bus. It checks the
## states, the lane reports, the threads and the freeing orders itself; the recordings (.f32,
## interleaved stereo at meta.json's rate) are judged by scripts/test/receiver-audio.ts, which runs it
## (run-receiver-wt.sh). It quits with the track still playing.
##
## Environment: RS_AUDIO_CARRIER (wt or ws), RS_AUDIO_URL, RS_AUDIO_CERT_SHA256 (wt),
## RS_AUDIO_RESOURCE_BASE (ws), RS_AUDIO_CREDENTIAL_FILE, RS_AUDIO_VIEW_TOKEN, RS_AUDIO_COMMANDS
## (rs_live_host's --audio-commands file), RS_AUDIO_OUT (a directory), RS_AUDIO_MP3 ("1": the run of
## the host's MP3 sample alone, _sample_arriving()).

const EXTENSION: String = "res://ext/rs_core.gdextension"
## Preloaded: a project imported before the wrapper was added does not know its class name.
const AudioTrack = preload("res://rs_audio_track.gd")
const BUS: String = "audio-selftest"
## Seconds over which every lane block has to be played.
const LANE_SECONDS: float = 20.0

var _checks: int = 0
var _failures: int = 0
var _capture := AudioEffectCapture.new()
var _reports := PackedInt64Array()
var _meta: Dictionary = {}
## Frames the capture dropped while a recording ran.
var _dropped: int = 0


func _initialize() -> void:
	_run.call_deferred()


## `ok` is a Variant because call() answers one.
func _check(ok: Variant, what: String) -> void:
	_checks += 1
	if ok != true:
		_failures += 1
		print("[audio-play-selftest] FAIL: %s" % what)


## The network threads of audio clients, of either carrier or of the one named.
func _threads(carrier: String = "") -> int:
	var count: int = 0
	for task: String in DirAccess.get_directories_at("/proc/self/task"):
		var comm: FileAccess = FileAccess.open("/proc/self/task/%s/comm" % task, FileAccess.READ)
		if comm == null:
			continue
		var name: String = comm.get_line()
		if name in (["rs-wt-audio", "rs-ws-audio"] if carrier == "" else ["rs-%s-audio" % carrier]):
			count += 1
	return count


func _settles_at(count: int) -> bool:
	var deadline: int = Time.get_ticks_msec() + 3000
	while _threads() != count:
		if Time.get_ticks_msec() > deadline:
			return false
		OS.delay_msec(2)
	return true


func _wait(seconds: float) -> void:
	var until: int = Time.get_ticks_msec() + int(seconds * 1000.0)
	while Time.get_ticks_msec() < until:
		await process_frame


func _command(command: String) -> void:
	var file: FileAccess = FileAccess.open(OS.get_environment("RS_AUDIO_COMMANDS"), FileAccess.READ_WRITE)
	file.seek_end()
	file.store_line(command)


## What the bus carries for `seconds`, from after `command` was given, as <name>.f32.
func _record(name: String, seconds: float, command: String, track: AudioTrack = null) -> void:
	_capture.clear_buffer()
	var discarded: int = _capture.get_discarded_frames()
	if command != "":
		_command(command)
	var frames := PackedVector2Array()
	var until: int = Time.get_ticks_msec() + int(seconds * 1000.0)
	while Time.get_ticks_msec() < until:
		await process_frame
		frames.append_array(_capture.get_buffer(_capture.get_frames_available()))
		if track != null:
			_reports.append_array(track.lane_reports())
	_dropped += _capture.get_discarded_frames() - discarded
	var file: FileAccess = FileAccess.open(OS.get_environment("RS_AUDIO_OUT").path_join(name + ".f32"), FileAccess.WRITE)
	file.store_buffer(frames.to_byte_array())


func _open(track: Object) -> String:
	var credential: String = FileAccess.get_file_as_string(OS.get_environment("RS_AUDIO_CREDENTIAL_FILE")).strip_edges()
	var url: String = OS.get_environment("RS_AUDIO_URL")
	var view: String = OS.get_environment("RS_AUDIO_VIEW_TOKEN")
	var arguments: Array = [url, OS.get_environment("RS_AUDIO_CERT_SHA256"), 5000, "", credential, view]
	var method: StringName = &"open"
	if OS.get_environment("RS_AUDIO_CARRIER") == "ws":
		method = &"open_websocket"
		arguments = [url, OS.get_environment("RS_AUDIO_RESOURCE_BASE"), 5000, "", credential, view]
	return track.callv(method, arguments)


func _playing(track: AudioTrack) -> void:
	var deadline: int = Time.get_ticks_msec() + 10000
	while track.state() != AudioTrack.PLAYING and Time.get_ticks_msec() < deadline:
		await process_frame
	_check(track.state() == AudioTrack.PLAYING, "playing: state %d, %s" % [track.state(), track.reason()])
	_check_carrier()


## The track that plays is on the run's carrier and no other.
func _check_carrier() -> void:
	var carrier: String = OS.get_environment("RS_AUDIO_CARRIER")
	_check(carrier in ["wt", "ws"], "a carrier: '%s'" % carrier)
	var other: String = "wt" if carrier == "ws" else "ws"
	_check(_threads(carrier) > 0 and _threads(other) == 0, "over %s: %d threads of it, %d of %s" % [carrier, _threads(carrier), _threads(other), other])


func _node() -> AudioTrack:
	var node := AudioTrack.new()
	root.add_child(node)
	node.player.bus = BUS
	return node


func _run() -> void:
	_check(RsRustApplier.load_core(EXTENSION) == "", "the adapter loads")
	if _failures > 0 or not ClassDB.class_exists("RsAudioTrack"):
		_check(false, "RsAudioTrack is registered")
		_finish()
		return
	Engine.max_fps = 100
	AudioServer.add_bus()
	var bus: int = AudioServer.bus_count - 1
	AudioServer.set_bus_name(bus, BUS)
	_capture.buffer_length = 2.0
	AudioServer.add_bus_effect(bus, _capture)

	if OS.get_environment("RS_AUDIO_MP3") == "1":
		await _sample_arriving()
		_finish()
		return
	var track: AudioTrack = _node()
	await _play(track)
	track.queue_free()
	await _wait(0.2)
	_check(_settles_at(0), "freeing the node while it plays ends its thread: %d" % _threads())
	await _freeing()

	# Left playing: the quit has to end it.
	var last: AudioTrack = _node()
	_check(_open(last) == "", "open, never closed")
	await _playing(last)
	await _wait(1.0)
	_check(last.player.playing, "the player plays at the quit")
	_finish()


func _play(track: AudioTrack) -> void:
	_check(track.state() == AudioTrack.CLOSED and track.counters().is_empty(), "nothing before the first open")
	_check(_open(track) == "", "open")
	_check(track.player.playing, "the player starts at once")
	await _playing(track)
	_command("start")
	await _wait(2.0)
	await _record("all", 1.5, "cue")

	track.lane_reports()
	_reports.clear()
	await _record("long", LANE_SECONDS, "cue", track)
	_lane_reports()

	track.set_volume(0.0)
	await _wait(0.5)
	await _record("muted", 1.5, "cue")
	track.set_volume(1.0)

	track.player.stop()
	await _wait(0.5)
	await _record("stopped", 1.5, "cue")
	track.player.play()
	await _wait(0.5)
	await _record("resumed", 1.5, "cue")

	_command("stop")
	await _wait(0.2)
	track.close()
	_check(track.state() == AudioTrack.CLOSED and not track.player.playing, "closed")
	_check(_settles_at(0), "close ends the thread: %d" % _threads())
	await _wait(0.5)
	await _record("closed", 1.0, "")

	# The same object plays again without a touch of its player.
	_check(_open(track) == "", "open again")
	await _playing(track)
	_command("start")
	await _wait(2.0)
	await _record("reopened", 1.5, "cue")
	var counters: Dictionary = track.counters()
	_check(counters.get("sample_fetches_failed") == 0 and counters.get("samples_unplayable") == 0, "the sample played: %s" % str(counters))


## The host's MP3 sample, played while it arrives. The relay between host and client keeps the later
## part of the file from `hold` to `release`, so what "held" carries was heard before the last piece
## reached the client. "again" plays the sample once more, from what was kept.
func _sample_arriving() -> void:
	var track: AudioTrack = _node()
	_check(_open(track) == "", "open")
	await _playing(track)
	# The demo's lane would sound over the sample and fill the relay.
	_command("quiet")
	await _wait(1.0)
	_command("hold")
	await _wait(0.5)
	await _record("held", 2.5, "mp3")
	await _record("released", 2.0, "release")
	await _wait(3.0)
	await _record("again", 4.0, "mp3")
	var counters: Dictionary = track.counters()
	_check(counters.get("sample_fetches_failed") == 0 and counters.get("samples_unplayable") == 0, "the sample played: %s" % str(counters))
	track.close()
	_check(_settles_at(0), "close ends the thread: %d" % _threads())


## Reports come as blocks arrive, which is not always their order, so the gaps are counted over the
## sorted blocks.
func _lane_reports() -> void:
	var count: int = _reports.size() / 4
	var played: int = 0
	var blocks: Array[int] = []
	for i: int in count:
		if _reports[i * 4 + 3] == 0:
			played += 1
		# Epoch above the block.
		blocks.append((_reports[i * 4 + 1] << 32) | _reports[i * 4 + 2])
	blocks.sort()
	var gaps: int = 0
	for i: int in range(1, blocks.size()):
		if blocks[i] != blocks[i - 1] + 1:
			gaps += 1
	_meta["lane"] = {"reports": count, "played": played, "gaps": gaps}
	# A block is 512 frames at 48 kHz; the rest is the driver's pace against the host's.
	_check(count >= int(LANE_SECONDS * 0.95 * 48000.0 / 512.0), "lane blocks over %d s: %d" % [int(LANE_SECONDS), count])
	_check(played == count and gaps == 0, "every one played, none missing: %d of %d, %d gaps" % [played, count, gaps])


## A player on a raw track, playing.
func _raw(track: Object) -> AudioStreamPlayer:
	var player := AudioStreamPlayer.new()
	player.bus = BUS
	root.add_child(player)
	_check(_open(track) == "", "open")
	player.stream = track.call("stream")
	player.play()
	var deadline: int = Time.get_ticks_msec() + 10000
	while track.call("state") != AudioTrack.PLAYING and Time.get_ticks_msec() < deadline:
		track.call("poll")
		await process_frame
	_check(track.call("state") == AudioTrack.PLAYING, "a raw track plays")
	_check_carrier()
	return player


func _freeing() -> void:
	# The track goes first, under a player that keeps mixing its stream.
	var track: Object = ClassDB.instantiate("RsAudioTrack")
	var player: AudioStreamPlayer = await _raw(track)
	# The await above holds the track until the frame ends.
	await process_frame
	track = null
	_check(_settles_at(0), "freeing the track ends its thread: %d" % _threads())
	await _wait(0.5)
	await _record("orphan", 1.0, "cue")
	_check(player.playing, "its player plays on")
	player.queue_free()
	await _wait(0.2)

	# The player goes first.
	track = ClassDB.instantiate("RsAudioTrack")
	player = await _raw(track)
	player.free()
	await _wait(0.2)
	_check(track.call("state") == AudioTrack.PLAYING, "the track outlives its player")
	track = null
	_check(_settles_at(0), "and then ends: %d" % _threads())

	# Both in one frame.
	track = ClassDB.instantiate("RsAudioTrack")
	player = await _raw(track)
	await process_frame
	track = null
	player.free()
	_check(_settles_at(0), "both at once: %d" % _threads())


func _finish() -> void:
	_meta["rate"] = AudioServer.get_mix_rate()
	_meta["discarded"] = _dropped
	var file: FileAccess = FileAccess.open(OS.get_environment("RS_AUDIO_OUT").path_join("meta.json"), FileAccess.WRITE)
	if file != null:
		file.store_string(JSON.stringify(_meta))
	print("[audio-play-selftest] %d checks, %d failed" % [_checks, _failures])
	quit(0 if _failures == 0 else 1)
