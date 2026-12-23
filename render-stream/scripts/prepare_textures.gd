extends SceneTree
## The texture prepare step's headless script, run by
## scripts/prepare-textures.sh on the pinned stock 4.5.1 release template with the capture armed
## (GRC_EXTENSION), GRC_TEXTURE_CACHE_DIR set and GRC_TEXTURE_PREPARE_ONLY=1.
##
## It loads every file of RS_PREPARE_LIST (one absolute path per line) exactly as a game would:
## a `.ctex` through ResourceLoader (so the engine's own CompressedTexture2D loader creates the
## texture), a `.res` as an Image resource (any format and mip chain; G8kf's fixture dumps) turned
## into an ImageTexture, any other file as an Image turned into an ImageTexture. The capture's texture hooks
## then see the same texture_2d_create the game would make, compute the same D7 source key and
## fill the cache through the same code as a live session. Hold each texture until the capture
## reports its encode outcome, with at most two outstanding textures per worker. Under ASTC a texture
## with a side over 4096 has two variants, and the capture reports once, when both have an outcome.
##
## Environment: RS_PREPARE_LIST (absolute path of the list), RS_PREPARE_LOG (optional: one JSONL
## line per file), GRC_EXTENSION (absolute path of the .gdextension).

signal file_completed

var _items: Array[String] = []
var _log: FileAccess
var _capture: Object
var _basis: bool = OS.get_environment("GRC_TEXTURE_DELIVERY") in ["basis-uastc", "astc"]
var _pending: Dictionary = {}
var _held: Texture2D
var _failed: int = 0
var _encoded: int = 0
var _hits: int = 0


func _initialize() -> void:
	var extension_path: String = OS.get_environment("GRC_EXTENSION")
	if extension_path != "":
		var status: GDExtensionManager.LoadStatus = GDExtensionManager.load_extension(extension_path)
		print("[prepare] extension load status=%d path=%s" % [status, extension_path])
	var list_path: String = OS.get_environment("RS_PREPARE_LIST")
	var list := FileAccess.open(list_path, FileAccess.READ)
	if list == null:
		push_error("prepare: cannot read RS_PREPARE_LIST=%s" % list_path)
		quit(2)
		return
	while not list.eof_reached():
		var line: String = list.get_line().strip_edges()
		if line != "":
			_items.append(line)
	var log_path: String = OS.get_environment("RS_PREPARE_LOG")
	if log_path != "":
		_log = FileAccess.open(log_path, FileAccess.WRITE)
	_start.call_deferred()


func _start() -> void:
	if not Engine.has_singleton("RenderStreamCapture"):
		_capture_failed("RenderStreamCapture singleton is unavailable")
		return
	_capture = Engine.get_singleton("RenderStreamCapture")
	if _basis and not _capture.has_method("prepare_texture"):
		_capture_failed("capture with texture prepare support is required")
		return
	_capture.connect("arm_failed", _capture_failed)
	_capture.connect("stream_ended", _capture_failed)
	var state: Dictionary = _capture.call("state")
	match state["state"]:
		"armed":
			_prepare()
		"loading", "arming":
			_capture.connect("armed", _on_armed, CONNECT_ONE_SHOT | CONNECT_DEFERRED)
		_:
			_capture_failed("capture state %s (%s)" % [state["state"], state["last_reason"]])


func _on_armed(_info: Dictionary) -> void:
	_prepare()


func _capture_failed(reason: String) -> void:
	push_error("prepare: %s" % reason)
	quit(2)


func _prepare() -> void:
	var env_workers: String = OS.get_environment("GRC_TEXTURE_ENCODE_WORKERS")
	var workers := 2 if env_workers == "" else env_workers.to_int()
	var limit := maxi(1, workers * 2)
	if _basis:
		_capture.connect("texture_prepare_done", _on_texture_done)
	for index in _items.size():
		while _pending.size() >= limit:
			await file_completed
		_prepare_file(_items[index], index + 1)
		await process_frame
		_held = null
	while not _pending.is_empty():
		await file_completed
	if _basis:
		var error: int = _capture.call("disarm", {"reason": "texture-prepare", "linger_ms": 0})
		if error != OK:
			_capture_failed("disarm returned %d" % error)
			return
		await Signal(_capture, &"disarmed")
		print("[prepare] drained encodes=%d cache_hits=%d" % [_encoded, _hits])
	print("[prepare] done files=%d failed=%d" % [_items.size(), _failed])
	# Continue past files that failed so the remaining cache entries are still prepared.
	quit(1 if _failed >= _items.size() else 0)


func _prepare_file(path: String, number: int) -> void:
	var resource: Texture2D
	var kind: String = "ctex"
	if path.get_extension() == "ctex":
		resource = ResourceLoader.load(path, "", ResourceLoader.CACHE_MODE_IGNORE) as Texture2D
	elif path.get_extension() == "res":
		kind = "image-res"
		var loaded: Variant = ResourceLoader.load(path, "", ResourceLoader.CACHE_MODE_IGNORE)
		if loaded is Image and not (loaded as Image).is_empty():
			resource = ImageTexture.create_from_image(loaded as Image)
	else:
		kind = "image"
		var image := Image.load_from_file(path)
		if image != null and not image.is_empty():
			resource = ImageTexture.create_from_image(image)
	var file := {"path": path, "kind": kind, "number": number, "texture": resource}
	if resource == null:
		push_error("prepare: cannot load %s" % path)
		_record_result(file, "load-failed")
	elif _basis:
		var rid := resource.get_rid().get_id()
		var error: int = _capture.call("prepare_texture", {"rid": rid})
		if error != OK:
			push_error("prepare: prepare_texture returned %d for %s" % [error, path])
			_record_result(file, "failed")
		else:
			_pending[rid] = file
	else:
		_held = resource
		_record_result(file, "loaded")


func _on_texture_done(event: Dictionary) -> void:
	var rid: int = event["rid"]
	if _pending.has(rid):
		var file: Dictionary = _pending[rid]
		_pending.erase(rid)
		_record_result(file, event["status"])
		file_completed.emit()


func _record_result(file: Dictionary, status: String) -> void:
	match status:
		"load-failed", "failed", "unavailable", "cancelled":
			_failed += 1
		"store-failed":
			_failed += 1
			_encoded += 1
		"encoded":
			_encoded += 1
		"cache-hit":
			_hits += 1
	print("[prepare] texture %d/%d %s %s" % [file["number"], _items.size(), status, file["path"]])
	if _log != null:
		_log.store_line(JSON.stringify({
			"path": file["path"], "kind": file["kind"], "loaded": file["texture"] != null, "status": status
		}))
		_log.flush()
