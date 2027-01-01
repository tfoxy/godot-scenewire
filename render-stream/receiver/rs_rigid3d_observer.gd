class_name RsRigid3DObserver
extends RefCounted
## Test-only local journal. A consumer uses a ready record at most once and discards
## it on invalidation, including before it sends input for the current connection.

var _directory: String
var _run: String
var _path: String
var _file: FileAccess
var _ordinal: int = 0
var _bytes_written: int = 0
var _ready: Dictionary = {}
var append_failure: Dictionary = {}
var replay_short_write_event: String = ""
var replay_short_write_seq: int = 0
var replay_short_png_seq: int = 0


func open(directory: String) -> Error:
	if not directory.is_absolute_path():
		return ERR_INVALID_PARAMETER
	_directory = directory
	_run = directory.get_file().get_basename()
	var made: Error = DirAccess.make_dir_recursive_absolute(directory)
	if made != OK:
		return made
	_path = directory.path_join("observations.jsonl")
	if FileAccess.file_exists(_path):
		return ERR_ALREADY_EXISTS
	_file = FileAccess.open(_path, FileAccess.WRITE)
	return OK if _file != null else FileAccess.get_open_error()


## Whether a journal is open. Without one every record succeeds and nothing is read back.
func records() -> bool:
	return _file != null


func event(kind: String, picture: Dictionary, extra: Dictionary = {}) -> bool:
	if not records():
		return true
	if not append_failure.is_empty():
		return false
	_ordinal += 1
	var row: Dictionary = picture.duplicate()
	row.merge(extra)
	row["event"] = kind
	row["run"] = _run
	row["ordinal"] = _ordinal
	row["process_frame"] = Engine.get_process_frames()
	row["observer_us"] = Time.get_ticks_usec()
	var bytes: PackedByteArray = (JSON.stringify(row) + "\n").to_utf8_buffer()
	var file: FileAccess = _file
	var path: String = _path
	var expected: int = _bytes_written + bytes.size()
	var payload: PackedByteArray = bytes
	if kind == replay_short_write_event and picture.get("seq") == replay_short_write_seq:
		# Simulate a short write to a separate replay artifact by omitting the
		# closing brace and newline. The size check still expects the complete row.
		path = _directory.path_join("short-write.jsonl.partial")
		file = FileAccess.open(path, FileAccess.WRITE)
		expected = bytes.size()
		payload = bytes.slice(0, expected - 2)
	var stored: bool = file != null and file.store_buffer(payload)
	if file != null:
		file.flush()
	# FileAccess.flush() has no error return and get_error() can still be OK.
	var flushed_size: int = FileAccess.get_size(path) if file != null else -1
	if not stored or file.get_error() != OK or flushed_size != expected:
		_ready = {}
		append_failure = {
			"event": kind, "seq": picture.get("seq"), "stored": stored,
			"expected_bytes": expected, "flushed_bytes": flushed_size,
		}
		return false
	_bytes_written = expected
	return true


func revoke(reason: String, picture: Dictionary, extra: Dictionary) -> bool:
	var revoked: Dictionary = _ready if not _ready.is_empty() else picture
	_ready = {}
	var fields: Dictionary = extra.duplicate()
	fields["reason"] = reason
	return event("invalidated", revoked, fields)


func current() -> Dictionary:
	return _ready.duplicate(true)


## Saves what `viewport` shows, at the size it draws: backing_scale makes a SubViewport smaller.
func readback(viewport: Viewport, picture: Dictionary, stem: String = "draw") -> String:
	if not records():
		return ""
	var generation: int = picture["generation"]
	var seq: int = picture["seq"]
	var path: String = _directory.path_join("%s-%d-%d.png" % [stem, generation, seq])
	var image: Image = viewport.get_texture().get_image()
	if image == null or image.is_empty():
		return ""
	var encoded: PackedByteArray = image.save_png_to_buffer()
	if encoded.is_empty():
		return ""
	var short_write: bool = seq == replay_short_png_seq
	var payload: PackedByteArray = encoded
	if short_write:
		# Omit the 12-byte IEND chunk and keep the fragment as replay evidence.
		path = _directory.path_join("short-write.png.partial")
		payload = encoded.slice(0, encoded.size() - 12)
	var file: FileAccess = FileAccess.open(path, FileAccess.WRITE)
	if file == null:
		return ""
	var stored: bool = file.store_buffer(payload) and file.get_error() == OK
	file.close()
	# Buffered writes can fail on close. Publish only the complete encoded PNG.
	var closed_size: int = FileAccess.get_size(path)
	if not stored or closed_size != encoded.size():
		if not short_write:
			DirAccess.remove_absolute(path)
		return ""
	return path


## Version 3: a GET for a payload `picture` lacks has finished, well or not. `status` is
## the HTTP status, or null without one. `verified` false means no body, or one whose hash did
## not match; true alone does not prove the hash was compared: a body can be refused before
## that, and then the connection ends.
## The row holds no URL, header or token.
func fetched(picture: Dictionary, hash_name: String, status: Variant, verified: bool) -> bool:
	return event("fetched", picture, {"hash": hash_name, "status": status, "verified": verified})


func ready(picture: Dictionary, path: String) -> bool:
	if not event("ready", picture, {"png": path}):
		return false
	_ready = picture.duplicate(true)
	_ready["png"] = path
	return true
