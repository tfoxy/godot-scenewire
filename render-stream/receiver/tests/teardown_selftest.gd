extends SceneTree
## A hosted receiver survives a disconnect until its owner removes it from the tree.
## Run with --verbose to include Godot's real RID leak diagnostics on a rendered backend.

class RidErrors extends Logger:
	var invalid_frees: int = 0
	var mutex := Mutex.new()

	func _log_error(_function: String, _file: String, _line: int, code: String, rationale: String, _editor_notify: bool, _error_type: int, _script_backtraces: Array[ScriptBacktrace]) -> void:
		if "Attempted to free invalid ID" in code or "Attempted to free invalid ID" in rationale:
			mutex.lock()
			invalid_frees += 1
			mutex.unlock()

class View extends "res://receiver.gd":
	var exit_code: int = -1

	func _ready() -> void:
		set_process(false)

	func _quit(code: int) -> void:
		# A shell keeps its main loop alive to display the disconnected state.
		exit_code = code
		_finished = true
		set_process(false)

var _checks: int = 0
var _failed: int = 0
## The golden `canvas2d` session and first transaction, whose keys give a granted record's order.
var _canvas2d_session: Dictionary
var _canvas2d_transaction: Dictionary


func _initialize() -> void:
	_run.call_deferred()


func _check(label: String, ok: Variant) -> void:
	_checks += 1
	if not ok:
		_failed += 1
		print("[teardown-selftest] FAIL: " + label)


# JSON numbers must retain the wire's integer spelling when re-encoding metadata.
func _integers(value: Variant) -> Variant:
	if value is Dictionary:
		var dict: Dictionary = value
		for key: String in dict:
			dict[key] = _integers(dict[key])
	elif value is Array:
		var array: Array = value
		for i: int in array.size():
			array[i] = _integers(array[i])
	elif RsWire.is_int(value):
		return RsWire.as_int(value)
	return value


func _shader_payload() -> PackedByteArray:
	var code: PackedByteArray = "shader_type canvas_item; uniform sampler2D source_texture; void fragment() { COLOR *= texture(source_texture, UV); }".to_utf8_buffer()
	var meta: PackedByteArray = JSON.stringify({"type": "shader-code", "code_bytes": code.size()}, "", false).to_utf8_buffer()
	var bytes := PackedByteArray([71, 82, 80, 49, 13, 10, 26, 10])
	bytes.resize(12)
	bytes.encode_u32(8, meta.size())
	bytes.append_array(meta)
	bytes.append_array(code)
	return bytes


# The metadata of the record at `offset`.
func _meta(data: PackedByteArray, offset: int) -> Dictionary:
	var meta_end: int = offset + 8 + data.decode_u32(offset + 4)
	return _integers(JSON.parse_string(data.slice(offset + 8, meta_end).get_string_from_utf8()))


# `meta` with the keys the grant adds, in the order of the golden record `like`.
func _granted(meta: Dictionary, like: Dictionary, added: Dictionary) -> Dictionary:
	var out: Dictionary = {}
	for key: String in like:
		if meta.has(key):
			out[key] = meta[key]
		elif added.has(key):
			out[key] = added[key]
	return out


func _mipmap_notes(view: Node) -> int:
	var notes: Array = view.get("_unsupported")
	return notes.filter(func(note: Dictionary) -> bool: return note["reason"] == "canvas-mipmap-sampling").size()


# `data` is a file's header and its session record, which starts at `offset`.
func _granted_session(data: PackedByteArray, offset: int) -> PackedByteArray:
	var meta: Dictionary = _granted(_meta(data, offset), _canvas2d_session, {"canvas2d": _canvas2d_session["canvas2d"]})
	# A proxy entry needs viewports.
	meta["viewports"] = _canvas2d_session["viewports"]
	var out: PackedByteArray = data.slice(0, offset)
	out.append_array(_record(meta, data.slice(offset + 8 + data.decode_u32(offset + 4))))
	return out


func _record(meta: Dictionary, body: PackedByteArray) -> PackedByteArray:
	var text: PackedByteArray = JSON.stringify(meta, "", false).to_utf8_buffer()
	var bytes := PackedByteArray()
	bytes.resize(8)
	bytes.encode_u32(4, text.size())
	bytes.append_array(text)
	bytes.append_array(body)
	bytes.encode_u32(0, bytes.size() - 4)
	return bytes


## Canvas textures 8 and 9 draw diffuse 1. With `maps`, under the grant: 8 draws diffuse and normal
## from image 1 and specular from image 2; 9 draws diffuse from image 2, normal from image 1 and,
## as its specular, a proxy, which this receiver has no RID for.
func _canvas_transaction(data: PackedByteArray, record: Dictionary, seq: int = 1, placeholder: bool = false, maps: bool = false) -> PackedByteArray:
	var offset: int = RsWire.as_int(record["offset"])
	var meta: Dictionary = _meta(data, offset)
	var floats := PackedFloat64Array()
	meta["seq"] = seq
	meta["frame"] = seq
	var textures: Array = meta["textures"]
	for texture: Dictionary in textures:
		if texture["id"] == 1:
			texture["version"] = seq
			if seq == 4:
				texture.merge({"status": "freed", "hash": null, "format": null, "width": 0, "height": 0, "payload_bytes": 0}, true)
			elif placeholder:
				texture.merge({"kind": "placeholder", "hash": null, "format": null, "width": 0, "height": 0, "payload_bytes": 0}, true)
	for id: int in [8, 9]:
		var canvas_texture: Dictionary = {
			"id": id, "origin": "created", "adopted_content": null, "kind": "canvas", "status": "ok", "reason": null,
			"version": seq, "hash": null, "format": null, "source_format": null, "width": 0, "height": 0,
			"mipmaps": false, "payload_bytes": 0, "variants": [],
			"canvas": {"diffuse": 1, "filter": "default", "repeat": "default"},
		}
		if seq == 5:
			if id == 8:
				canvas_texture["kind"] = "placeholder"
				canvas_texture["canvas"] = null
			else:
				# Cross the RID-owner boundary in both directions while keeping commands.
				var image_texture: Dictionary = textures[0]
				canvas_texture = image_texture.duplicate(true)
				canvas_texture["id"] = id
		if maps and canvas_texture["kind"] == "canvas":
			# A freed image 1 cannot be a map, so those maps are dropped with it.
			var from_one: Variant = null if seq == 4 else 1
			canvas_texture["canvas"] = {
				"diffuse": 1 if id == 8 else 2, "filter": "default", "repeat": "default",
				"normal": from_one, "specular": 2 if id == 8 else 10, "f": floats.size(),
			}
			floats.append_array([0.5, 0.25, 1.0, 0.75])
		textures.append(canvas_texture)
	if maps:
		var last: Dictionary = textures[-1]
		var proxy: Dictionary = last.duplicate(true)
		proxy.erase("canvas")
		proxy.merge({"id": 10, "kind": "proxy", "status": "ok", "reason": null, "version": 1, "hash": null, "format": null, "source_format": null, "width": 0, "height": 0, "mipmaps": false, "payload_bytes": 0, "variants": []}, true)
		proxy["target"] = 2
		proxy["canvas"] = null
		textures.append(proxy)
	meta["textures"] = textures
	var shader: PackedByteArray = _shader_payload()
	meta["shaders"] = [{
		"id": 1, "origin": "created", "status": "ok", "reason": null, "version": 1,
		"mode": "canvas_item", "source": "payload", "hash": RsWire.sha256_hex(shader),
		"payload_bytes": shader.size(), "builtin": null, "uses": [], "default_textures": [],
	}]
	meta["materials"] = [{
		"id": 1, "origin": "created", "status": "ok", "reason": null, "version": 1, "shader": 1,
		"params": [{"name": "source_texture", "type": "rid", "n": 1, "tex": 1, "f": 0}],
	}]
	var items: Array = meta["items"]
	for item: Dictionary in items:
		item["material"] = 1
		var commands: Array = item["commands"]
		for command: Dictionary in commands:
			if command.has("tex") and command["tex"] in [1, 2]:
				command["tex"] = 8 + RsWire.as_int(item["id"]) % 2
	# Draw one opaque red rect in canvas coordinates despite a nonidentity item transform.
	# Append the item and its command floats in wire traversal order.
	var template_item: Dictionary = items[0]
	var identity_item: Dictionary = template_item.duplicate(true)
	identity_item["id"] = 6
	identity_item["draw_index"] = 5
	identity_item["material"] = null
	identity_item["commands"] = [{"op": "add_rect", "aa": false, "f": meta["blocks"][2]["count"]}]
	var ordered_item: Dictionary = {}
	for key: String in identity_item:
		if key == "content_version":
			ordered_item["use_identity_transform"] = true
		ordered_item[key] = identity_item[key]
	items.append(ordered_item)
	var canvas: Dictionary = meta["canvases"][0]
	var canvas_items: Array = canvas["items"]
	canvas_items.append(6)
	var spans: Array = RsWire._frame(data, offset)["blocks"]
	var body := PackedByteArray()
	body.resize(4)
	body.encode_u32(0, spans.size())
	for i: int in spans.size():
		var start: int = spans[i][0]
		var size: int = spans[i][1]
		var block: PackedByteArray = data.slice(start, start + size)
		if maps and meta["blocks"][i]["name"] == "param_f64":
			# The canvas textures' numbers, then the root view's clear colour.
			var first: int = meta["blocks"][i]["count"]
			for texture: Dictionary in textures:
				var canvas_info: Variant = texture["canvas"]
				if canvas_info != null:
					canvas_info["f"] += first
			meta["root_view"] = {"canvas_cull_mask": 4294967295, "snap_2d": [false, false], "f": first + floats.size()}
			floats.append_array([0.0, 0.0, 0.0, 1.0])
			block.append_array(floats.to_byte_array())
			meta["blocks"][i]["count"] += floats.size()
		if i == 0:
			block.append_array(PackedFloat32Array([1, 0, 0, 1, 200, 100, 1, 1, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0]).to_byte_array())
			meta["blocks"][i]["count"] += 18
		elif i == 2:
			block.append_array(PackedFloat32Array([500, 300, 16, 16, 1, 0, 0, 1]).to_byte_array())
			meta["blocks"][i]["count"] += 8
		var length := PackedByteArray()
		length.resize(4)
		length.encode_u32(0, block.size())
		body.append_array(length)
		body.append_array(block)
	if maps:
		meta = _granted(meta, _canvas2d_transaction, {})
	return _record(meta, body)


func _run() -> void:
	var rid_errors := RidErrors.new()
	OS.add_logger(rid_errors)
	var base: String = ProjectSettings.globalize_path("res://../../.local/teardown-selftest")
	var data: PackedByteArray = FileAccess.get_file_as_bytes("res://../protocol/golden-24/scene-inline.rs24")
	var records: Array[Dictionary] = RsWire.split_records(data)["records"]
	var session: PackedByteArray = data.slice(0, 8 + RsWire.as_int(records[0]["byte_length"]))
	var transaction := PackedByteArray()
	var transaction_record: Dictionary = {}
	var resources: Array[PackedByteArray] = []
	for record: Dictionary in records:
		var offset: int = RsWire.as_int(record["offset"])
		var meta: Dictionary = JSON.parse_string(data.slice(offset + 8, offset + 8 + data.decode_u32(offset + 4)).get_string_from_utf8())
		if meta["type"] == "resource":
			resources.append(data.slice(offset, offset + RsWire.as_int(record["byte_length"])))
		if meta["type"] == "transaction":
			transaction_record = record
			break
	var golden: PackedByteArray = FileAccess.get_file_as_bytes("res://../protocol/golden-24/canvas2d/canvas2d-small.rs24")
	var golden_records: Array[Dictionary] = RsWire.split_records(golden)["records"]
	_canvas2d_session = _meta(golden, RsWire.as_int(golden_records[0]["offset"]))
	_canvas2d_transaction = _meta(golden, RsWire.as_int(golden_records[1]["offset"]))
	var shader: PackedByteArray = _shader_payload()
	var shader_body := PackedByteArray()
	shader_body.resize(8)
	shader_body.encode_u32(0, 1)
	shader_body.encode_u32(4, shader.size())
	shader_body.append_array(shader)
	resources.append(_record({
		"type": "resource", "hash": RsWire.sha256_hex(shader), "bytes": shader.size(),
		"blocks": [{"name": "payload", "type": "u8", "count": shader.size()}],
	}, shader_body))
	var saved: Dictionary = {}
	var settings: Dictionary = {
		"RS_RECEIVER_OUT": base.path_join("applied.json"),
		"RS_RECEIVER_URL": "ws://127.0.0.1:1/render-stream",
		"RS_RECEIVER_PROTOCOL": "24", "RS_RECEIVER_RECEIVED_MAX_BYTES": "0",
	}
	for key: String in settings:
		saved[key] = OS.get_environment(key) if OS.has_environment(key) else null
		OS.set_environment(key, str(settings[key]))
	for mode: String in ["normal", "disconnect", "reconnect", "disposed", "maps"]:
		var maps: bool = mode == "maps"
		transaction = _canvas_transaction(data, transaction_record, 1, false, maps)
		var viewport := SubViewport.new()
		viewport.size = Vector2i(640, 360)
		viewport.render_target_update_mode = SubViewport.UPDATE_ALWAYS
		root.add_child(viewport)
		var view := View.new()
		viewport.add_child(view)
		await view._ready_live()
		# Drive the fake transport explicitly, independently of renderer frame scheduling.
		view.set_process(false)
		var applier: RsRustApplier = view.get("_applier")
		if maps:
			applier.enable_canvas2d(viewport)
		var nearest_key := "rendering/textures/default_filters/use_nearest_mipmap_filter"
		var nearest: bool = ProjectSettings.get_setting(nearest_key)
		var grant: Dictionary = _canvas2d_session["canvas2d"]
		# A project that blends mipmap levels otherwise than the host does.
		if maps:
			ProjectSettings.set_setting(nearest_key, grant["mipmap_blend"] != "nearest")
		view._receive_binary(_granted_session(session, RsWire.as_int(records[0]["offset"])) if maps else session)
		_check(mode + " knows whether the session has the grant", view.get("_canvas2d_granted") == maps)
		_check(mode + " notes differing mipmap sampling once", _mipmap_notes(view) == (1 if maps else 0))
		if maps:
			view._note_mipmap_sampling(_canvas2d_session)
			_check("a second session adds no mipmap note", _mipmap_notes(view) == 1)
			var reported: Dictionary = view.get("_withheld_reported")
			reported.erase("mipmap-sampling")
			ProjectSettings.set_setting(nearest_key, grant["mipmap_blend"] == "nearest")
			# The golden grant states a mipmap bias, which the canvas here never applies.
			var matching: Dictionary = _canvas2d_session.duplicate(true)
			matching["canvas2d"]["mipmap_bias"] = 0.0
			view._note_mipmap_sampling(matching)
			_check("matching mipmap sampling is not noted", _mipmap_notes(view) == 1)
			var biased: Dictionary = matching.duplicate(true)
			biased["canvas2d"]["mipmap_bias"] = -0.5
			view._note_mipmap_sampling(biased)
			_check("a host mipmap bias alone is noted", _mipmap_notes(view) == 2)
			ProjectSettings.set_setting(nearest_key, nearest)
		for resource: PackedByteArray in resources:
			view._receive_binary(resource)
		var accepted: Dictionary = applier.accept(transaction, 0)
		var errors: PackedStringArray = accepted["errors"]
		_check(mode + " accepts CanvasTextures", accepted["kind"] == "transaction" and errors.is_empty())
		if not errors.is_empty():
			print(errors)
			viewport.free()
			quit(1)
			return
		var applied: Dictionary = view._fetch_and_apply(1, 1)
		_check(mode + " applies CanvasTextures", applied["ok"])
		var stats: Dictionary = applied["stats"]
		var canvas_uploads: int = 0
		var uploads: Array = stats["uploads"]
		for upload: Dictionary in uploads:
			if upload["op"] == "canvas":
				canvas_uploads += 1
		_check(mode + " creates both CanvasTextures", canvas_uploads == 2)
		var material_resources: Dictionary = stats["material_resources"]
		_check(mode + " creates a material with a texture parameter", material_resources["materials_created"] == 1 and material_resources["param_sets"] == 1)
		# Draw each channel image before replacing it, so RD has cached dependent uniform sets.
		for seq: int in [2, 3, 4]:
			await process_frame
			if DisplayServer.get_name() != "headless":
				await RenderingServer.frame_post_draw
				var image: Image = viewport.get_texture().get_image()
				_check(mode + " applies identity transform %d" % seq, image.get_pixel(508, 308).is_equal_approx(Color.RED))
				print("[teardown-selftest] %s seq %d pixels %s" % [mode, seq - 1, RsWire.sha256_hex(image.get_data())])
			accepted = applier.accept(_canvas_transaction(data, transaction_record, seq, seq == 2, maps), 0)
			errors = accepted["errors"]
			_check(mode + " accepts replacement %d" % seq, errors.is_empty())
			applied = view._fetch_and_apply(1, seq)
			_check(mode + " applies replacement %d" % seq, applied["ok"])
			stats = applied["stats"]
			var texture_resources: Dictionary = stats["resources"]
			_check(mode + " changes one texture %d" % seq, texture_resources["freed" if seq == 4 else "replaced"] == 1)
		for seq: int in [5, 6]:
			await process_frame
			if DisplayServer.get_name() != "headless":
				await RenderingServer.frame_post_draw
			accepted = applier.accept(_canvas_transaction(data, transaction_record, seq, false, maps), 0)
			errors = accepted["errors"]
			_check(mode + " accepts kind flip %d" % seq, errors.is_empty())
			applied = view._fetch_and_apply(1, seq)
			_check(mode + " applies kind flip %d" % seq, applied["ok"])
			stats = applied["stats"]
			var changed: Dictionary = stats["resources"]
			_check(mode + " recreates both RID kinds %d" % seq, changed["freed"] == 2 and changed["created"] >= 2)
		if mode == "reconnect":
			var before: int = applier.owned_rids()
			view.set("_reconnect_record", {})
			view._start_next_connection()
			_check("reconnect frees all first-connection RIDs", applier.disposed_frees == before and applier.owned_rids() == 0)
			view._receive_binary(session)
			for resource: PackedByteArray in resources:
				view._receive_binary(resource)
			applier.accept(transaction, 0)
			view._fetch_and_apply(2, 1)
		# Exercise real rendering before the owner removes the borrowed viewport canvas.
		await process_frame
		if DisplayServer.get_name() != "headless":
			await RenderingServer.frame_post_draw
			print("[teardown-selftest] %s final pixels %s" % [mode, RsWire.sha256_hex(viewport.get_texture().get_image().get_data())])
		if mode in ["disconnect", "reconnect"]:
			# An unopened local peer has the same closed transport state as a lost host.
			view.set("_live_phase", "streaming")
			view._process_live()
			var report: Dictionary = view.get("_report")
			_check(mode + " handles live disconnect", report["failure"]["reason"] == "live-disconnected")
		if maps:
			var noted: Array = []
			var report_rows: Array = view.get("_unsupported")
			for row: Dictionary in report_rows:
				if row["reason"] == "canvas-map-default":
					noted.append([row["texture"], row["map"]])
			_check("a map without a RID is noted once %s" % [noted], noted == [[9, "specular"]])
		var owned: int = applier.owned_rids()
		_check(mode + " owns RIDs before tree exit", owned >= 2)
		if mode == "disposed":
			view._dispose_applier()
		viewport.free()
		_check(mode + " frees all RIDs on tree exit", applier.owned_rids() == 0)
		_check(mode + " frees each RID once", applier.disposed_frees == owned)
		# Do not hide a missing teardown by cleaning up its leaked RIDs in this assertion.
		_check(mode + " repeated dispose frees nothing", applier.owned_rids() == 0 and applier.dispose() == 0)
	for key: String in saved:
		if saved[key] == null:
			OS.unset_environment(key)
		else:
			OS.set_environment(key, str(saved[key]))
	RenderingServer.force_sync()
	_check("no invalid RD frees", rid_errors.invalid_frees == 0)
	OS.remove_logger(rid_errors)
	print("[teardown-selftest] %d checks, %d failed" % [_checks, _failed])
	quit(0 if _failed == 0 else 1)
