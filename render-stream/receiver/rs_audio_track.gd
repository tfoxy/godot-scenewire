class_name RsAudioTrackNode
extends Node
## One seat's render-stream-audio/1 track, played: it polls the adapter's RsAudioTrack and owns the
## AudioStreamPlayer that plays its stream. The adapter (res://ext/rs_core.gdextension) must be
## loaded before the first open. See README.md, "Audio track".
##
## The node runs while the tree is paused: the track is live, and a paused poll would let it fall
## behind.

## The values of state().
const CLOSED: int = 0
const CONNECTING: int = 1
const PLAYING: int = 2
const WAITING: int = 3
const GIVEN_UP: int = 4

const LATENCY_PERIOD_MS: int = 5000

## Plays the track; its bus and volume are the app's to set. open() and close() start and stop it.
var player := AudioStreamPlayer.new()

var _track: Object = null  # RsAudioTrack, made at the first open
var _volume: float = 1.0
var _start_pending: bool = false
var _latency_read_ms: int = 0


func _init() -> void:
	process_mode = Node.PROCESS_MODE_ALWAYS
	add_child(player)


## Replaces the track, starts to connect over WebTransport and plays it. Answers why not, or "". The
## arguments are RsAudioTrack.open's.
func open(url: String, hashes: String, connect_timeout_ms: int, prefix: String, credential: String, view_token: String) -> String:
	return _open(&"open", [url, hashes, connect_timeout_ms, prefix, credential, view_token])


## open() over a WebSocket: url is ws:// or wss://, resource_base the http:// or https:// of the same
## host and port that assets are fetched from, and authorities_pem the certificate authorities
## trusted for wss, "" for the built-in Mozilla list. The arguments are RsAudioTrack.open_websocket's.
func open_websocket(url: String, resource_base: String, connect_timeout_ms: int, authorities_pem: String, credential: String, view_token: String) -> String:
	return _open(&"open_websocket", [url, resource_base, connect_timeout_ms, authorities_pem, credential, view_token])


func _open(method: StringName, arguments: Array) -> String:
	if _track == null:
		if not ClassDB.class_exists(&"RsAudioTrack"):
			return "the adapter is not loaded"
		_track = ClassDB.instantiate(&"RsAudioTrack")
		_track.call("set_volume", _volume)
	_stop()
	var refused: String = _track.callv(method, arguments)
	if refused == "":
		# A playback plays the track it was made for, so each open needs a new one.
		var stream: AudioStream = _track.call("stream")
		player.stream = stream
		_start_pending = true
		_start()
	return refused


## Ends the track and stops the player. The object can be opened again.
func close() -> void:
	_stop()
	if _track != null:
		_track.call("close")


func state() -> int:
	return CLOSED if _track == null else _track.call("state")


## Why the track ended or did not open, or "".
func reason() -> String:
	return "" if _track == null else _track.call("reason")


## The track's own volume, 0..1; kept across opens.
func set_volume(volume: float) -> void:
	_volume = volume
	if _track != null:
		_track.call("set_volume", volume)


func counters() -> Dictionary:
	return {} if _track == null else _track.call("counters")


## Lane blocks reported since the last call, four ints each: lane, epoch, block, outcome (0 played,
## 1 late, 2 dropped).
func lane_reports() -> PackedInt64Array:
	return PackedInt64Array() if _track == null else _track.call("lane_reports")


func _stop() -> void:
	_start_pending = false
	player.stop()
	player.stream = null


## Starts the player once it is in the tree.
func _start() -> void:
	if not player.is_inside_tree():
		return
	_start_pending = false
	player.play()
	_read_latency()


## Not part of poll(): the audio driver may take a lock to answer.
func _read_latency() -> void:
	_latency_read_ms = Time.get_ticks_msec()
	_track.call("set_output_latency", AudioServer.get_output_latency())


func _process(_delta: float) -> void:
	if _track == null:
		return
	_track.call("poll")
	if _start_pending:
		_start()
	elif player.playing and Time.get_ticks_msec() - _latency_read_ms >= LATENCY_PERIOD_MS:
		_read_latency()
