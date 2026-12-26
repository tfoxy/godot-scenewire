extends RefCounted
## The `canvas2d` global shader parameters and canvas texture maps in the real adapter and engine
## (render-stream.md "Canvas 2D"). receiver_selftest.gd runs it; run(golden_24_dir) returns
## {checks, failures}.
##
## The sessions are the golden canvas2d session record followed by full transactions built here.
## Any engine error or warning fails the run.
##
## What it cannot see, headless and outside the editor: a global's value (the headless renderer
## keeps none, and a rendered one refuses to read it) and what a shader draws. So the values sent
## are checked by rs-core-capi's tests, and that the embedding project's global is left alone is
## checked by its presence and type only. A global removed while a live shader's code still names it
## is not visible in Godot either: the adapter's opt-in ledger (RS_RECEIVER_RID_LEDGER) reports one
## that is still named at the end of an apply.
##
## Nor can it see a map: the headless renderer keeps no channel of a canvas texture. The map checks
## show that Godot takes every call without an error. That the cached uniform sets are cleared
## before an image is replaced or freed is checked by rs-core-capi's tests and, on RD and GLES3, by
## teardown_selftest.gd.

## The golden recording's image payloads: two of 16x16 and one of 8x8.
const IMAGE_A: String = "e65a0caf1a46175e39e501f3000016c9b56958648fda140874f93c9fcbd03fa9"
const IMAGE_B: String = "2caeb3ac168881aa04708631b7cc1427c452c1a0393d096451a9eef6841bc740"
const IMAGE_SMALL: String = "f6627c820b3e0bce58471b2441627478709cf7d6f4886776d91f01ced28d48f3"
const LEVEL_SHADER: String = "shader_type canvas_item;\nglobal uniform float gl_level;\nvoid fragment() { COLOR.r = gl_level; }\n"
const MAP_SHADER: String = "shader_type canvas_item;\nglobal uniform sampler2D gl_map;\nvoid fragment() { COLOR = texture(gl_map, UV); }\n"


class Errors extends Logger:
	var seen: Array[String] = []
	var mutex := Mutex.new()

	func _log_error(_function: String, file: String, line: int, code: String, rationale: String, _editor_notify: bool, _error_type: int, _script_backtraces: Array[ScriptBacktrace]) -> void:
		mutex.lock()
		seen.append("%s %s (%s:%d)" % [code, rationale, file, line])
		mutex.unlock()


const View := preload("res://receiver.gd")


## One receiver: an applier, its viewport and canvas, and the stream it is sent.
class Peer:
	var view := SubViewport.new()
	var viewport: RID = view.get_viewport_rid()
	var canvas: RID = RenderingServer.canvas_create()
	var applier: RsRustApplier
	var cache := RsResourceCache.new()
	var seq: int = 0
	## The stream's globals: name -> a float, or a texture id.
	var globals: Dictionary = {}
	## Texture id -> {version, hash, side, bytes}.
	var textures: Dictionary = {}
	## Canvas texture id -> {version, diffuse, normal, specular, shading}; one item draws each.
	var canvas_textures: Dictionary = {}
	## Proxy texture id -> the texture it stands for.
	var proxies: Dictionary = {}
	## Whether the stream holds the shaders that read globals, each with its item.
	var shaders: bool = true
	## Shader bodies in place of the two that read globals, and the version the shaders state.
	var bodies: Array[String] = []
	var shader_version: int = 1
	## What the stream's root view states instead of the golden session's values.
	var root_view: Dictionary = {}
	var clear_color: Variant = null

	func _init() -> void:
		applier = RsRustApplier.new(viewport, canvas)
		applier.enable_canvas2d(view)
		RenderingServer.viewport_attach_canvas(viewport, canvas)

	func free_rids() -> void:
		applier.dispose()
		view.free()
		RenderingServer.free_rid(canvas)


var _golden: String
var _checks: int = 0
var _failures: Array[String] = []
var _session: PackedByteArray
var _template: Dictionary
var _floats := PackedFloat64Array()
var _item_floats := PackedByteArray()
var _canvas_floats := PackedByteArray()
var _payloads: Dictionary = {}
var _shaders: Array[PackedByteArray] = []


func run(golden_dir: String) -> Dictionary:
	_golden = golden_dir
	var errors := Errors.new()
	OS.add_logger(errors)
	var ledger: String = OS.get_environment("RS_RECEIVER_RID_LEDGER")
	OS.set_environment("RS_RECEIVER_RID_LEDGER", "1")
	var load_error: String = RsRustApplier.load_core(RsRustApplier.DEFAULT_EXTENSION)
	_check("the adapter loads: " + load_error, load_error == "")
	if load_error == "" and _read_fixtures():
		_run_sessions()
		_run_taken_names()
		_run_removals_within_an_apply()
		_run_maps()
		_run_root_view()
		_run_unsupported()
		_run_hello()
	if ledger == "":
		OS.unset_environment("RS_RECEIVER_RID_LEDGER")
	else:
		OS.set_environment("RS_RECEIVER_RID_LEDGER", ledger)
	RenderingServer.force_sync()
	OS.remove_logger(errors)
	for text: String in errors.seen:
		_check("engine error or warning: " + text, false)
	return {"checks": _checks, "failures": _failures}


func _run_sessions() -> void:
	var before: Array[String] = _listed()
	# The embedding project's own global, under a name the stream uses with another type.
	RenderingServer.global_shader_parameter_add("gl_level", RenderingServer.GLOBAL_VAR_TYPE_VEC4, Vector4(1, 2, 3, 4))
	var host: Array[String] = _listed()

	var first := Peer.new()
	var second := Peer.new()
	for peer: Peer in [first, second]:
		_open(peer)
		peer.textures = {1: _image(IMAGE_A, 16, 1135), 12: _image(IMAGE_B, 16, 1135)}
		peer.globals = {"gl_map": 12}
	first.globals["gl_level"] = 0.25
	second.globals["gl_level"] = 0.75
	_send(first, "first receiver", [])
	var mine: Array[String] = _new_names(host)
	var prefix: String = _prefix(mine)
	_check("first receiver adds its two private names %s" % [mine], mine == _sorted([prefix + "gl_level", prefix + "gl_map"]))
	_send(second, "second receiver", [])
	var both: Array[String] = _new_names(host)
	var theirs: Array[String] = _without(both, mine)
	var other: String = _prefix(theirs)
	_check("the second receiver has its own prefix %s" % [theirs], other != prefix and theirs == _sorted([other + "gl_level", other + "gl_map"]))
	_check("a float global is a float", _type(prefix + "gl_level") == RenderingServer.GLOBAL_VAR_TYPE_FLOAT and _type(other + "gl_level") == RenderingServer.GLOBAL_VAR_TYPE_FLOAT)
	_check("a sampler global is a sampler2D", _type(prefix + "gl_map") == RenderingServer.GLOBAL_VAR_TYPE_SAMPLER2D)

	first.globals["gl_level"] = 0.5
	_send(first, "change", [])
	_check("a change keeps the names", _new_names(host) == both)

	# A sampler global's texture: its content replaced, then the global pointed at another, then
	# the first one freed.
	first.textures[12] = _image(IMAGE_SMALL, 8, 447, 2)
	_send(first, "replaced sampler texture", [])
	first.globals["gl_map"] = 1
	_send(first, "another sampler texture", [])
	first.textures.erase(12)
	_send(first, "freed former sampler texture", [])
	_check("texture changes keep the names", _new_names(host) == both)

	first.globals.erase("gl_level")
	_send(first, "removal", [[1, "shader-global-missing"]])
	_check("a removed global leaves Godot, the other receiver's stays", _new_names(host) == _without(both, [prefix + "gl_level"]))
	first.globals["gl_level"] = 0.125
	_send(first, "return", [])
	_check("a returned global is added again", _new_names(host) == both)

	first.applier.dispose()
	_check("the end of a session removes its globals only", _new_names(host) == theirs)
	_open(first)
	_send(first, "second session", [])
	_check("a second session of a receiver adds the same names", _new_names(host) == both)

	first.free_rids()
	second.free_rids()
	_check("no private name is left", _listed() == host)
	_check("the embedding project's global keeps its type", _type("gl_level") == RenderingServer.GLOBAL_VAR_TYPE_VEC4)
	RenderingServer.global_shader_parameter_remove("gl_level")
	_check("the list is as before", _listed() == before)


## Globals of the embedding project under names a receiver would take: the next instance's, and one
## of a higher number. Godot refuses to add a name that exists.
func _run_taken_names() -> void:
	var before: Array[String] = _listed()
	var probe := Peer.new()
	_open(probe)
	probe.textures = {1: _image(IMAGE_A, 16, 1135)}
	probe.globals = {"gl_level": 0.25, "gl_map": 1}
	_send(probe, "the instance before the project's names", [])
	var next: int = _prefix(_new_names(before)).trim_prefix("gsw_g").to_int() + 1
	probe.free_rids()

	var taken: Array[String] = ["gsw_g%d_gl_level" % next, "gsw_g%d_other" % (next + 4)]
	for name: String in taken:
		ProjectSettings.set_setting("shader_globals/" + name, {"type": "vec4", "value": Vector4(1, 2, 3, 4)})
		RenderingServer.global_shader_parameter_add(name, RenderingServer.GLOBAL_VAR_TYPE_VEC4, Vector4(1, 2, 3, 4))
	var host: Array[String] = _listed()
	var peers: Array[Peer] = [Peer.new(), Peer.new()]
	for peer: Peer in peers:
		var others: Array[String] = _listed()
		_open(peer)
		peer.textures = {1: _image(IMAGE_A, 16, 1135)}
		peer.globals = {"gl_level": 0.25, "gl_map": 1}
		_send(peer, "beside the project's names", [])
		var mine: Array[String] = _new_names(others)
		var number: int = _prefix(mine).trim_prefix("gsw_g").to_int()
		_check("a receiver is above the project's numbers %s" % [mine], mine.size() == 2 and number > next + 4)
		peer.globals["gl_level"] = 0.5
		_send(peer, "a change beside the project's names", [])
	for peer: Peer in peers:
		peer.free_rids()
	_check("the project's names stay", _listed() == host)
	for name: String in taken:
		_check("%s keeps its type" % name, _type(name) == RenderingServer.GLOBAL_VAR_TYPE_VEC4)
		RenderingServer.global_shader_parameter_remove(name)
		ProjectSettings.set_setting("shader_globals/" + name, null)
	_check("the list is as it was before the taken names", _listed() == before)


## A global that leaves Godot in the apply that also drops the code naming it, or adds the name
## again, is no error for the ledger: the planner removes it before the new code or the new add.
func _run_removals_within_an_apply() -> void:
	var before: Array[String] = _listed()
	var peer := Peer.new()
	_open(peer)
	peer.bodies = ["shader_type canvas_item;\nglobal uniform float gl_level;\nvoid fragment() { COLOR.r = gl_level; }\n"]
	peer.globals = {"gl_level": 0.25}
	_send(peer, "a shader with a global", [])
	peer.bodies = ["shader_type canvas_item;\nvoid fragment() { COLOR.r = 1.0; }\n"]
	peer.shader_version = 2
	peer.globals = {}
	_send(peer, "the global goes with the code that named it", [])
	_check("the unlisted global leaves Godot", _listed() == before)
	peer.bodies = ["shader_type canvas_item;\nglobal uniform vec4 gl_tint;\nvoid fragment() { COLOR = gl_tint; }\n"]
	peer.shader_version = 3
	peer.globals = {"gl_tint": {"type": "color", "values": [0.0, 0.25, 0.5, 1.0]}}
	_send(peer, "a shader with a vec4 global", [])
	var name: Array[String] = _new_names(before)
	peer.globals = {"gl_tint": {"type": "vector4", "values": [0.0, 0.25, 0.5, 1.0]}}
	_send(peer, "another value type under the same code", [])
	_check("the global is added again under its name %s" % [name], name.size() == 1 and _new_names(before) == name)
	peer.free_rids()
	_check("the list is as it was", _listed() == before)


## Maps and shading of two canvas textures that items draw: 20 and 21. A new id is above every
## earlier one.
func _run_maps() -> void:
	var peer := Peer.new()
	peer.shaders = false
	_open(peer)
	peer.textures = {1: _image(IMAGE_A, 16, 1135), 2: _image(IMAGE_B, 16, 1135), 3: _image(IMAGE_SMALL, 8, 447)}
	peer.canvas_textures = {20: _canvas_texture(1), 21: _canvas_texture(3)}
	_send(peer, "diffuse only", [])
	# A map that arrives after the diffuse, shared by both, and one that is also a diffuse.
	peer.textures[30] = _image(IMAGE_B, 16, 1135)
	_change(peer, 20, {"normal": 30, "specular": 3})
	_change(peer, 21, {"normal": 30})
	var stats: Dictionary = _send(peer, "maps arrive", [])
	_check("the map's image is created", _resource(stats, "created") == 1)
	_change(peer, 20, {"shading": [0.5, 0.25, 1.0, 0.75]})
	stats = _send(peer, "only the shading changes", [])
	_check("a change of the shading creates and replaces nothing", _resource(stats, "created") == 0 and _resource(stats, "replaced") == 0)
	# The draws still use both canvas textures.
	peer.textures[30] = _image(IMAGE_SMALL, 8, 447, 2)
	stats = _send(peer, "replaced map", [])
	_check("the map's image is replaced", _resource(stats, "replaced") == 1)
	_change(peer, 20, {"normal": 2})
	_send(peer, "another map", [])
	peer.textures.erase(30)
	_change(peer, 21, {"normal": null})
	stats = _send(peer, "freed map", [])
	_check("the map's image is freed", _resource(stats, "freed") == 1)
	peer.proxies = {31: 2}
	_change(peer, 20, {"specular": 31})
	_send(peer, "a proxy as a map", [], [[20, "specular"]])
	_send(peer, "the same proxy", [])
	_check("the end of a session frees the maps", peer.applier.dispose() > 0 and peer.applier.owned_rids() == 0)
	_open(peer)
	_send(peer, "maps in a second session", [], [[20, "specular"]])
	peer.free_rids()


static func _canvas_texture(diffuse: int) -> Dictionary:
	return {"version": 1, "diffuse": diffuse, "normal": null, "specular": null, "shading": [1.0, 1.0, 1.0, 1.0]}


static func _change(peer: Peer, id: int, what: Dictionary) -> void:
	var entry: Dictionary = peer.canvas_textures[id]
	entry.merge(what, true)
	var version: int = entry["version"]
	entry["version"] = version + 1


static func _resource(stats: Dictionary, counter: String) -> int:
	var resources: Dictionary = stats.get("resources", {})
	return RsWire.as_int(resources.get(counter, -1))


## The host's `snap-2d` entry is among the receiver's unsupported ones only without the grant, which
## draws the flags.
func _run_unsupported() -> void:
	var peer := Peer.new()
	peer.shaders = false
	_open(peer)
	var stats: Dictionary = _send(peer, "stats for the unsupported list", [])
	var listed: Array = [
		{"op": "viewport_set_snap_2d_transforms_to_pixel", "item": null, "reason": "snap-2d"},
		{"op": "canvas_item_add_lcd_texture_rect_region", "item": 1, "reason": "unsupported-op"},
	]
	for granted: bool in [true, false]:
		var view: Node = View.new()
		view.set("_applier", peer.applier)
		view.set("_cache", peer.cache)
		view.call("_note_canvas2d_session", {"canvas2d": {"mipmap_blend": "linear", "anisotropy": 4, "mipmap_bias": 0.0}} if granted else {})
		view.call("_note_applied", {"seq": 1, "frame": 1}, {"unsupported": listed}, stats)
		var reasons: Array = []
		var notes: Array = view.get("_unsupported")
		for note: Dictionary in notes:
			if note["reason"] != "canvas-mipmap-sampling":
				reasons.append(note["reason"])
		var expected: Array = ["unsupported-op"] if granted else ["snap-2d", "unsupported-op"]
		_check("the receiver's unsupported list %s the grant: %s" % ["with" if granted else "without", reasons], reasons == expected)
		view.free()
	peer.free_rids()


## The offer is the receiver's option, and without it the hello is the one sent before it existed.
func _run_hello() -> void:
	var saved: Variant = OS.get_environment("RS_RECEIVER_CANVAS2D") if OS.has_environment("RS_RECEIVER_CANVAS2D") else null
	OS.unset_environment("RS_RECEIVER_CANVAS2D")
	var view: Node = View.new()
	view.set("_credit_window", 2)
	view.set("_gpu_formats", "none")
	view.set("_inbound_bytes", 1024)
	view.set("_live_coding", "zstd")
	var expected: String = '{"protocol":24,"creditWindow":2,"creditStage":"%s","token":null,"backing":[640,360],"css":[640,360],"dprMilli":1000,"textureEncodings":"%s","gpuFormats":"none","receiver":"godot-receiver","receiverKind":"native","inboundBufferBytes":1024,"manifestSha256":null,"liveCoding":"zstd","itemMeta":{"fields":["mouse_filter"],"groups":[],"meta_keys":[]},"inputEcho":false}' % [view.get("_credit_stage"), view.call("_hello_texture_encodings")]
	_check("the option is off by default", view.get("canvas2d") == false)
	_check("the hello without the option is unchanged: " + _facts(view), _facts(view) == expected)
	view.set("canvas2d", true)
	_check("the option offers canvas2d", _facts(view) == expected.trim_suffix("}") + ',"canvas2d":1}')
	view.set("canvas2d", false)
	OS.set_environment("RS_RECEIVER_CANVAS2D", "1")
	_check("the environment turns the option on", view.call("_parse_wire_env") and view.get("canvas2d") == true)
	view.free()
	if saved == null:
		OS.unset_environment("RS_RECEIVER_CANVAS2D")
	else:
		OS.set_environment("RS_RECEIVER_CANVAS2D", str(saved))


static func _facts(view: Node) -> String:
	return JSON.stringify(view.call("_native_hello_facts"), "", false)


## Each field of the root view alone. Only the clear colour can be read back, so the others are
## counted: this also loads the snap flags' two methods.
func _run_root_view() -> void:
	var before: Color = RenderingServer.get_default_clear_color()
	var peer := Peer.new()
	peer.shaders = false
	_open(peer)
	_send(peer, "root view first", [])
	var unchanged: int = _calls(peer, "root view unchanged")
	peer.clear_color = [0.25, 0.5, 0.75, 1.0]
	_check("a new clear colour is one call", _calls(peer, "clear colour") - unchanged == 1)
	_check("the clear colour is set", RenderingServer.get_default_clear_color().is_equal_approx(Color(0.25, 0.5, 0.75, 1.0)))
	peer.root_view["canvas_cull_mask"] = 3
	_check("a new cull mask is one call", _calls(peer, "cull mask") - unchanged == 1)
	peer.root_view["snap_2d"] = [true, false]
	_check("new snap flags are two calls", _calls(peer, "snap flags") - unchanged == 2)
	var calls: int = peer.applier.rs_calls
	peer.applier.dispose()
	_check("dispose puts back the mask and the snap flags", peer.applier.rs_calls - calls >= 3)
	_check("dispose leaves the clear colour", RenderingServer.get_default_clear_color().is_equal_approx(Color(0.25, 0.5, 0.75, 1.0)))
	peer.free_rids()
	RenderingServer.set_default_clear_color(before)


## The RenderingServer calls of one more transaction.
func _calls(peer: Peer, label: String) -> int:
	var calls: int = peer.applier.rs_calls
	_send(peer, label, [])
	return peer.applier.rs_calls - calls


func _check(label: String, ok: Variant) -> void:
	_checks += 1
	if not ok:
		_failures.append("canvas2d: " + label)


static func _listed() -> Array[String]:
	var out: Array[String] = []
	for name: StringName in RenderingServer.global_shader_parameter_get_list():
		out.append(String(name))
	return _sorted(out)


static func _sorted(names: Array[String]) -> Array[String]:
	names.sort()
	return names


static func _without(names: Array[String], gone: Array[String]) -> Array[String]:
	return names.filter(func(name: String) -> bool: return not gone.has(name))


func _new_names(host: Array[String]) -> Array[String]:
	return _without(_listed(), host)


## "gsw_g<instance>_" of a private name, or "" when the first name is not one.
static func _prefix(names: Array[String]) -> String:
	if names.is_empty() or not names[0].begins_with("gsw_g"):
		return ""
	return names[0].substr(0, names[0].find("_", 5) + 1)


## Asked only for a listed name: the headless renderer prints for another.
func _type(name: String) -> int:
	return RenderingServer.global_shader_parameter_get_type(name) if _listed().has(name) else -1


func _read_fixtures() -> bool:
	var data: PackedByteArray = FileAccess.get_file_as_bytes(_golden.path_join("canvas2d/canvas2d-small.rs24"))
	var records: Array[Dictionary] = RsWire.split_records(data)["records"]
	_check("the golden session reads", records.size() > 1)
	if records.size() <= 1:
		return false
	_session = data.slice(0, 8 + RsWire.as_int(records[0]["byte_length"]))
	var offset: int = RsWire.as_int(records[1]["offset"])
	var meta_end: int = offset + 8 + data.decode_u32(offset + 4)
	_template = _integers(JSON.parse_string(data.slice(offset + 8, meta_end).get_string_from_utf8()))
	var blocks: Array = RsWire._frame(data, offset)["blocks"]
	var metas: Array = _template["blocks"]
	for i: int in metas.size():
		var start: int = blocks[i][0]
		var size: int = blocks[i][1]
		match metas[i]["name"]:
			"item_f32":
				_item_floats = data.slice(start, start + size)
			"canvas_f32":
				_canvas_floats = data.slice(start, start + size)
			"param_f64":
				_floats = data.slice(start, start + size).to_float64_array()
	var store: String = _golden.path_join("sha256")
	for file: String in DirAccess.get_files_at(store):
		var body: PackedByteArray = FileAccess.get_file_as_bytes(store.path_join(file))
		_payloads[RsWire.sha256_hex(body)] = body
	for code: String in [LEVEL_SHADER, MAP_SHADER]:
		var bytes: PackedByteArray = _shader_payload(code)
		_shaders.append(bytes)
		_payloads[RsWire.sha256_hex(bytes)] = bytes
	var have: bool = _payloads.has(IMAGE_A) and _payloads.has(IMAGE_B) and _payloads.has(IMAGE_SMALL)
	_check("the golden image payloads are there", have)
	return have


# JSON numbers must retain the wire's integer spelling when re-encoding metadata.
static func _integers(value: Variant) -> Variant:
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


static func _shader_payload(code: String) -> PackedByteArray:
	var text: PackedByteArray = code.to_utf8_buffer()
	var meta: PackedByteArray = JSON.stringify({"type": "shader-code", "code_bytes": text.size()}, "", false).to_utf8_buffer()
	var bytes := PackedByteArray([71, 82, 80, 49, 13, 10, 26, 10])
	bytes.resize(12)
	bytes.encode_u32(8, meta.size())
	bytes.append_array(meta)
	bytes.append_array(text)
	return bytes


static func _image(hash: String, side: int, bytes: int, version: int = 1) -> Dictionary:
	return {"version": version, "hash": hash, "side": side, "bytes": bytes}


func _open(peer: Peer) -> void:
	peer.seq = 0
	var accepted: Dictionary = peer.applier.accept_session(_session, 8)
	_check("the session is accepted %s" % [accepted.get("errors", [])], accepted["kind"] == "session")
	peer.applier.begin_session()


## The golden transaction's texture entry of this kind.
func _golden_texture(kind: String) -> Dictionary:
	var golden_textures: Array = _template["textures"]
	for entry: Dictionary in golden_textures:
		if entry["kind"] == kind:
			return entry.duplicate(true)
	return {}


## A full transaction of the peer's stream: one item per shader, each with its own material, and
## one per canvas texture that draws it.
func _transaction(peer: Peer) -> PackedByteArray:
	peer.seq += 1
	var meta: Dictionary = _template.duplicate(true)
	meta["seq"] = peer.seq
	meta["frame"] = peer.seq
	var table: Dictionary = {}
	for id: int in peer.textures:
		var entry: Dictionary = _golden_texture("image")
		var from: Dictionary = peer.textures[id]
		entry.merge({"id": id, "version": from["version"], "hash": from["hash"], "width": from["side"], "height": from["side"], "payload_bytes": from["bytes"]}, true)
		table[id] = entry
	for id: int in peer.canvas_textures:
		var entry: Dictionary = _golden_texture("canvas")
		var from: Dictionary = peer.canvas_textures[id]
		entry.merge({"id": id, "version": from["version"]}, true)
		entry["canvas"] = {"diffuse": from["diffuse"], "filter": "default", "repeat": "default", "normal": from["normal"], "specular": from["specular"], "f": 0}
		table[id] = entry
	for id: int in peer.proxies:
		var entry: Dictionary = _golden_texture("proxy")
		entry.merge({"id": id, "target": peer.proxies[id]}, true)
		table[id] = entry
	var ids: Array = table.keys()
	ids.sort()
	var textures: Array = []
	for id: int in ids:
		textures.append(table[id])
	meta["textures"] = textures
	var items: Array = []
	var shaders: Array = []
	var materials: Array = []
	var item_floats := PackedByteArray()
	var golden_items: Array = _template["items"]
	var command_floats := PackedFloat32Array()
	var drawn: Array = []
	var sources: Array[PackedByteArray] = _shaders
	if not peer.bodies.is_empty():
		sources = []
		for code: String in peer.bodies:
			sources.append(_shader_payload(code))
			_payloads[RsWire.sha256_hex(sources[-1])] = sources[-1]
	for i: int in sources.size() if peer.shaders else 0:
		var id: int = i + 1
		var hash: String = RsWire.sha256_hex(sources[i])
		shaders.append({
			"id": id, "origin": "created", "status": "ok", "reason": null, "version": peer.shader_version,
			"mode": "canvas_item", "source": "payload", "hash": hash,
			"payload_bytes": sources[i].size(), "builtin": null, "uses": ["global_uniform"] if peer.bodies.is_empty() or peer.bodies[i].contains("global ") else [], "default_textures": [],
		})
		materials.append({"id": id, "origin": "created", "status": "ok", "reason": null, "version": 1, "shader": id, "params": []})
		var first_item: Dictionary = golden_items[0]
		var item: Dictionary = first_item.duplicate(true)
		item["id"] = id
		item["draw_index"] = i
		item["material"] = id
		items.append(item)
		drawn.append(id)
		item_floats.append_array(_item_floats)
	for texture: int in ids:
		if not peer.canvas_textures.has(texture):
			continue
		var first_item: Dictionary = golden_items[0]
		var item: Dictionary = first_item.duplicate(true)
		item["id"] = 100 + texture
		item["draw_index"] = items.size()
		item["material"] = null
		item["commands"] = [{"op": "add_texture_rect", "tex": texture, "tile": false, "transpose": false, "f": command_floats.size()}]
		command_floats.append_array([0.0, 0.0, 8.0, 8.0, 1.0, 1.0, 1.0, 1.0])
		items.append(item)
		drawn.append(100 + texture)
		item_floats.append_array(_item_floats)
	meta["shaders"] = shaders
	meta["materials"] = materials
	meta["items"] = items
	var canvas: Dictionary = meta["canvases"][0]
	canvas["items"] = drawn

	# param_f64 holds the globals' numbers first (a texture takes none), then the canvas textures'
	# shading in table order, then the root view's.
	var floats := PackedFloat64Array()
	var globals: Array = []
	var names: Array = peer.globals.keys()
	names.sort()
	for name: String in names:
		var value: Variant = peer.globals[name]
		var texture: Variant = value if value is int else null
		var type: String = "rid" if value is int else "float"
		var numbers: Array = [value] if value is float else []
		if value is Dictionary:
			type = value["type"]
			numbers = value["values"]
		globals.append({"name": name, "type": type, "n": 1, "tex": texture, "f": floats.size()})
		floats.append_array(numbers)
	# An empty table is the absent key.
	meta.erase("globals")
	if not globals.is_empty():
		var keys: Array = meta.keys()
		var after: Dictionary = {}
		for key: String in keys.slice(keys.find("root_view")):
			after[key] = meta[key]
			meta.erase(key)
		meta["globals"] = globals
		meta.merge(after)
	for id: int in ids:
		if peer.canvas_textures.has(id):
			var from: Dictionary = peer.canvas_textures[id]
			var shading: Array = from["shading"]
			table[id]["canvas"]["f"] = floats.size()
			floats.append_array(shading)
	var root_view: Dictionary = meta["root_view"]
	var at: int = root_view["f"]
	root_view["f"] = floats.size()
	root_view.merge(peer.root_view, true)
	# A transaction with a snap flag declares it.
	if peer.root_view.has("snap_2d"):
		meta["unsupported"] = [{"op": "viewport_set_snap_2d_transforms_to_pixel", "item": null, "reason": "snap-2d"}]
	var rest: PackedFloat64Array = _floats.slice(at)
	if peer.clear_color != null:
		for i: int in 4:
			rest[i] = peer.clear_color[i]
	floats.append_array(rest)

	var body := PackedByteArray()
	var metas: Array = meta["blocks"]
	body.resize(4)
	body.encode_u32(0, metas.size())
	for block: Dictionary in metas:
		var bytes := PackedByteArray()
		var stride: int = 4
		match block["name"]:
			"item_f32":
				bytes = item_floats
			"canvas_f32":
				bytes = _canvas_floats
			"cmd_f32":
				bytes = command_floats.to_byte_array()
			"param_f64":
				bytes = floats.to_byte_array()
				stride = 8
		@warning_ignore("integer_division")
		block["count"] = bytes.size() / stride
		var length := PackedByteArray()
		length.resize(4)
		length.encode_u32(0, bytes.size())
		body.append_array(length)
		body.append_array(bytes)

	var text: PackedByteArray = JSON.stringify(meta, "", false).to_utf8_buffer()
	var record := PackedByteArray()
	record.resize(8)
	record.encode_u32(4, text.size())
	record.append_array(text)
	record.append_array(body)
	record.encode_u32(0, record.size() - 4)
	return record


## Accepts and applies the peer's stream, and returns the statistics. `skipped` is the [shader,
## note] pairs expected, `defaults` the [canvas texture, map] pairs bound as the engine's default.
func _send(peer: Peer, label: String, skipped: Array, defaults: Array = []) -> Dictionary:
	var accepted: Dictionary = peer.applier.accept(_transaction(peer), 0)
	var errors: PackedStringArray = accepted.get("errors", PackedStringArray())
	_check("%s: accepted %s" % [label, errors], accepted["kind"] == "transaction" and errors.is_empty())
	if accepted["kind"] != "transaction" or not errors.is_empty():
		return {}
	var hashes: Array = peer.applier.needed()["hashes"]
	for hash: String in hashes:
		var payload: PackedByteArray = _payloads.get(hash, PackedByteArray())
		var added: String = peer.cache.add_inline(hash, payload)
		_check("%s: payload %s" % [label, added], added == "")
	var stats: Dictionary = peer.applier.apply_state(peer.cache)
	_check("%s: applied %s" % [label, stats.get("error", "")], not stats.has("error"))
	var noted: Array = []
	for row: Dictionary in stats.get("skipped_shaders", []):
		noted.append([RsWire.as_int(row["id"]), row["reason"]])
	_check("%s: skipped shaders %s" % [label, noted], noted == skipped)
	var defaulted: Array = []
	for row: Dictionary in stats.get("default_maps", []):
		defaulted.append([RsWire.as_int(row["texture"]), row["map"]])
	_check("%s: default maps %s" % [label, defaulted], defaulted == defaults)
	return stats
