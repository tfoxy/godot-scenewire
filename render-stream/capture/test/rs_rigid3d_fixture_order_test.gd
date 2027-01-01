extends SceneTree
# Version 3 on a host that builds its whole scene before arming, with the rigid3d
# runner's arm options (GRC_ADOPT=arm) and resource hints off, since a hint keeps a
# texture served. While armed it only assigns or clears material overrides and takes
# one object out; `textures2d` alone also draws a new 2D texture, and `failure` alone
# makes a Node2D draw again. A loopback peer
# reads every picture and HTTP asks for the mesh and the texture, so that the texture
# is shown to stay out of the 2D tables and to stop being served after its last use.
#
# A StandardMaterial3D gets its server material, and with it the texture, at the
# first get_rid(), which an override assignment calls. The textured materials
# therefore have to be asked for it before arming.
#
# RIGID3D_ORDER_CASE picks one run:
#   states      states 0 to 4
#   retire      states 0, 1 and R
#   unsent      the view is dropped while state 1 is pinned but not yet sent:
#               the texture must stop being served
#   freed       as unsent, but the adapter is freed without teardown()
#   sent        the view is dropped after state 1 was sent: the texture stays
#   textures2d  the view is dropped with 2D textures in the scene: the one the
#               last sent picture names stays served, and one drawn after the drop
#               is not served until a picture names it
#   failure     the capture fails while state 1 is pinned but not yet sent: the
#               texture must stop being served, also after a further registration.
#               The runner gives this run a small GRC_MIRROR_MAX_COMMANDS, and a
#               Node2D built before arming then draws more commands than that
#   kept        control: the texture stays in use, so the 404 check must fail
#   given       control: the texture is given to a material while armed, so the
#               2D check must fail
#   unrealized  the textured materials have no server material at arm: the
#               override assignment gives the texture to one, as in `given`

const Adapter = preload("res://adapter_v2.gd")
const LIMIT := 240
const ORDERS := {
	"states": ["0", "1", "2", "3", "4"],
	"retire": ["0", "1", "R"],
	"unsent": ["0"],
	"freed": ["0"],
	"sent": ["0", "1"],
	"textures2d": [],
	"failure": [],
	"kept": ["0", "1", "2", "3", "kept"],
	"given": ["0", "1"],
	"unrealized": ["0", "1"],
}
const HUDS := {
	"0": Color.GREEN, "1": Color.YELLOW, "2": Color.CYAN, "3": Color.WHITE,
	"4": Color.MAGENTA, "kept": Color.MAGENTA, "R": Color(1, 128.0 / 255.0, 0),
}
# The texture's sixteen 16x16 blocks, rows from the top. Alpha 0 marks a hole.
const BLOCKS := [
	[[255, 128, 0, 255], [0, 255, 0, 255], [128, 0, 255, 255], [255, 255, 0, 255]],
	[[0, 128, 255, 255], [255, 0, 128, 255], [255, 0, 255, 0], [255, 255, 255, 255]],
	[[128, 255, 0, 255], [255, 0, 255, 255], [0, 255, 128, 255], [192, 192, 192, 255]],
	[[255, 0, 255, 0], [0, 0, 255, 255], [255, 64, 64, 255], [64, 64, 255, 255]],
]

var kind := ""
var capture: Object
var adapter: Adapter
var armed := {}
var camera: Camera3D
var a: MeshInstance3D
var b: MeshInstance3D
var hud: ColorRect
var red: StandardMaterial3D
var textured_a: StandardMaterial3D
var textured_b: StandardMaterial3D
var spare: StandardMaterial3D
var texture: ImageTexture
var pixels := PackedByteArray()
# Payload names and lengths come from the protocol vectors of the same scene.
var mesh_name := ""
var mesh_bytes := 0
var texture_name := ""
var texture_bytes := 0
var drawn_name := ""  # textures2d: the 2D texture drawn before arming
var late_name := ""  # textures2d: the 2D texture drawn after the drop
var scribble: Node2D  # failure: the item that outgrows the command cap
var scribble_rects := 2
var refusals: Array[String] = []  # failure: the reasons of `capture_refused`
var peer: WebSocketPeer
var stream := {}
var http_path := ""
var seq := 0


func _initialize() -> void:
	_run.call_deferred()


func _fail(reason: String) -> bool:
	printerr("rigid3d order ", kind, ": ", reason)
	quit(1)
	return false


func _run() -> void:
	Engine.max_fps = 60  # Every wait below counts frames.
	kind = OS.get_environment("RIGID3D_ORDER_CASE")
	if not ORDERS.has(kind):
		_fail("unknown case")
		return
	if GDExtensionManager.load_extension(OS.get_environment("GRC_EXTENSION")) != OK:
		_fail("extension load failed")
		return
	capture = Engine.get_singleton("RenderStreamCapture")
	capture.connect("armed", func(info: Dictionary): armed = info)
	capture.connect("disarmed", func(_info: Dictionary): armed = {})
	capture.connect("arm_failed", func(reason: String): _fail("arm failed: " + reason))
	if kind == "failure":
		capture.connect("capture_refused", func(info: Dictionary): refusals.append(info.reason))
	if not _build():
		return
	adapter = Adapter.new(capture)
	if not await _arm() or not await _connect_peer():
		return

	var picture := {}
	for state: String in ORDERS[kind]:
		if not _apply(state):
			return
		if not picture.is_empty():
			# The last sent picture still names the texture, the host no longer does.
			if state == "4" or state == "R":
				await _frames(2)
				if not await _expect_status(state + " held", "T", 200):
					return
			if not _ack():
				return
		picture = await _picture()
		if picture.is_empty() or not await _check(state, picture):
			return

	if kind == "given" or kind == "unrealized":
		if not await _control_2d(picture):
			return
	else:
		if kind == "textures2d" and not await _drop_view_2d():
			return
		if kind in ["unsent", "freed", "sent"] and not await _drop_view():
			return
		if kind == "failure" and not await _fail_capture():
			return
		if not await _drain():
			return
	if not await _disarm():
		return
	match kind:
		"states":
			print("verified fixture order states 0 to 4")
		"retire":
			print("verified fixture order retire")
		"unsent":
			print("verified a dropped view releases a body that no sent picture names")
		"freed":
			print("verified a freed adapter releases a body that no sent picture names")
		"sent":
			print("verified a dropped view keeps a body that the last sent picture names")
		"textures2d":
			print("verified a dropped view keeps a sent 2D body and serves no unsent one")
		"failure":
			print("verified a failed capture releases a body that no sent picture names")
		"kept":
			print("verified control: a texture kept in use fails the 404 check")
		"given":
			print("verified control: a texture given to a material while armed fails the 2D check")
		"unrealized":
			print("verified materials without a server object before arming "
					+ "put the texture in a 2D table")
	quit()


# Everything the run will ever draw. Nothing is created after this, except the 2D
# texture that textures2d draws after its drop.
func _build() -> bool:
	for y in 64:
		for x in 64:
			pixels.append_array(PackedByteArray(BLOCKS[y >> 4][x >> 4]))
	texture = ImageTexture.create_from_image(
			Image.create_from_data(64, 64, false, Image.FORMAT_RGBA8, pixels))
	var mesh_vector := FileAccess.get_file_as_bytes("res://plate.grg1")
	var texture_vector := FileAccess.get_file_as_bytes("res://texture.grt1")
	if mesh_vector.is_empty() or texture_vector.slice(texture_vector.size() - pixels.size()) != pixels:
		return _fail("the scene's texture is not the vectors' texture")
	mesh_name = _sha256(mesh_vector)
	mesh_bytes = mesh_vector.size()
	texture_name = _sha256(texture_vector)
	texture_bytes = texture_vector.size()

	camera = Camera3D.new()
	camera.set_perspective(90, 0.1, 20)
	root.add_child(camera)
	camera.make_current()
	var arrays := []
	arrays.resize(Mesh.ARRAY_MAX)
	arrays[Mesh.ARRAY_VERTEX] = PackedVector3Array([
		Vector3(-1.5, 1.5, 0), Vector3(0, 1.5, 0), Vector3(0, -1.5, 0), Vector3(-1.5, -1.5, 0),
		Vector3(0, 1.5, 0.5), Vector3(1.5, 1.5, 0.5), Vector3(1.5, -1.5, 0.5), Vector3(0, -1.5, 0.5),
	])
	arrays[Mesh.ARRAY_TEX_UV] = PackedVector2Array([
		Vector2(0, 0), Vector2(0.5, 0), Vector2(0.5, 1), Vector2(0, 1),
		Vector2(0.5, 0), Vector2(1, 0), Vector2(1, 1), Vector2(0.5, 1),
	])
	arrays[Mesh.ARRAY_INDEX] = PackedInt32Array([0, 1, 2, 0, 2, 3, 4, 5, 6, 4, 6, 7])
	var plate := ArrayMesh.new()
	plate.add_surface_from_arrays(Mesh.PRIMITIVE_TRIANGLES, arrays)
	plate.surface_set_material(0, _flat(Color.BLUE))
	red = _flat(Color.RED)
	textured_a = _cutout(Color.WHITE)
	textured_b = _cutout(Color(0, 1, 1))
	spare = _flat(Color.WHITE)
	spare.get_rid()
	if kind != "unrealized":
		textured_a.get_rid()
		textured_b.get_rid()

	a = MeshInstance3D.new()
	a.mesh = plate
	a.position = Vector3(0, 0, -3)
	a.material_override = red
	root.add_child(a)
	b = MeshInstance3D.new()
	b.mesh = plate
	b.position = Vector3(2, 0, -5)
	root.add_child(b)
	hud = ColorRect.new()
	hud.position = Vector2(308, 148)
	hud.size = Vector2(24, 12)
	hud.color = HUDS["0"]
	root.add_child(hud)
	if kind == "textures2d":
		# A 2D body's name is the hash of the same encoding as T's, so it is known
		# before any picture names it. T's own pixels check the encoding.
		if _texture_body(64, 64, pixels) != texture_vector:
			return _fail("the 2D body encoding is not the vectors'")
		drawn_name = _draw_2d(8, 8, Color8(16, 32, 48))
	if kind == "failure":
		scribble = Node2D.new()
		scribble.draw.connect(_draw_scribble)
		root.add_child(scribble)
	return true


func _draw_scribble() -> void:
	for i in scribble_rects:
		scribble.draw_rect(Rect2(8 + 6 * i, 8, 4, 4), Color.WHITE)


func _texture_body(width: int, height: int, data: PackedByteArray) -> PackedByteArray:
	var meta := ('{"type":"texture-2d","format":"RGBA8","width":%d,"height":%d,' % [width, height]
			+ '"mipmaps":false,"data_bytes":%d}' % data.size()).to_ascii_buffer()
	var body := PackedByteArray([0x47, 0x52, 0x54, 0x31, 0x0d, 0x0a, 0x1a, 0x0a])
	for part: PackedByteArray in [meta, data]:
		body.append_array(PackedInt32Array([part.size()]).to_byte_array())
		body.append_array(part)
	return body


# Draws a one-color 2D texture and returns the name its body has.
func _draw_2d(width: int, height: int, color: Color) -> String:
	var image := Image.create_empty(width, height, false, Image.FORMAT_RGBA8)
	image.fill(color)
	var sprite := Sprite2D.new()
	sprite.texture = ImageTexture.create_from_image(image)
	sprite.position = Vector2(32, 32)
	root.add_child(sprite)
	return _sha256(_texture_body(width, height, image.get_data()))


func _flat(color: Color) -> StandardMaterial3D:
	var material := StandardMaterial3D.new()
	material.shading_mode = BaseMaterial3D.SHADING_MODE_UNSHADED
	material.albedo_color = color
	return material


func _cutout(color: Color) -> StandardMaterial3D:
	var material := _flat(color)
	material.transparency = BaseMaterial3D.TRANSPARENCY_ALPHA_SCISSOR
	material.alpha_scissor_threshold = 0.5
	material.albedo_texture = texture
	material.texture_filter = BaseMaterial3D.TEXTURE_FILTER_NEAREST
	material.texture_repeat = false
	return material


func _frames(count: int) -> void:
	for tick in count:
		await process_frame
		peer.poll()


func _arm() -> bool:
	var standby := false
	for tick in LIMIT:
		await process_frame
		if capture.call("state").state == "standby":
			standby = true
			break
	if not standby:
		return _fail("standby timeout")
	# A frame passes between the last resource and the arm.
	await process_frame
	await process_frame
	if capture.call("arm", {"GRC_SHADER_POLICY": "parametersOnly", "GRC_CAPTURE_FRAMES": "1"}) != OK:
		return _fail("arm refused: %s" % [capture.call("state")])
	for tick in LIMIT:
		await process_frame
		if not armed.is_empty():
			return true
	return _fail("arm timeout")


func _disarm() -> bool:
	if adapter != null:
		adapter.teardown()
	peer.close()
	if not a.is_inside_tree():
		a.free()
	if capture.call("disarm", {"linger_ms": 0}) != OK:
		return _fail("disarm refused")
	for tick in LIMIT:
		await process_frame
		if armed.is_empty():
			return true
	return _fail("disarm timeout")


# The host's change into one state, made in one callback.
func _apply(state: String) -> bool:
	var taken := false
	hud.color = HUDS[state]
	match state:
		"0":
			taken = adapter.register_view(camera, [a, b])
		"1":
			a.material_override = textured_a
			if kind == "given":
				spare.albedo_texture = texture
			taken = adapter.notify_changed()
		"2":
			b.material_override = textured_b
			taken = adapter.notify_changed()
		"3":
			root.remove_child(a)
			taken = adapter.register_view(camera, [b])
		"4":
			b.material_override = null
			taken = adapter.notify_changed()
		"kept":
			taken = adapter.notify_changed()
		"R":
			a.material_override = red
			taken = adapter.notify_changed()
	if not taken:
		return _fail("state %s refused: %s" % [state, adapter.last_refusal])
	return true


func _connect_peer() -> bool:
	var hello := FileAccess.get_file_as_string("res://hello_v3.txt")
	var signed := hello.replace('"token":null', '"token":"%s"' % armed.token)
	if signed == hello or String(armed.token).is_empty():
		return _fail("no token for the hello")
	peer = WebSocketPeer.new()
	peer.supported_protocols = PackedStringArray(["render-stream.24"])
	peer.inbound_buffer_size = 16777216
	if peer.connect_to_url("ws://%s/render-stream" % armed.listen) != OK:
		return _fail("could not connect")
	for tick in LIMIT:
		await process_frame
		peer.poll()
		if peer.get_ready_state() == WebSocketPeer.STATE_OPEN:
			if peer.send(signed.to_utf8_buffer(), WebSocketPeer.WRITE_MODE_TEXT) != OK:
				return _fail("could not send hello")
			return true
	return _fail("connection timeout: " + peer.get_close_reason())


# One record of the stream: a session, which is judged here, or a transaction.
# Anything else, a resource record included, fails.
func _record() -> Dictionary:
	var packet := peer.get_packet()
	if peer.was_string_packet():
		_fail("unexpected text: " + packet.get_string_from_utf8())
		return {}
	var offset := 8 if packet.slice(0, 4).get_string_from_ascii() == "GRSO" else 0
	var body := offset + 8 + packet.decode_u32(offset + 4)
	var text := packet.slice(offset + 8, body).get_string_from_utf8()
	var meta: Dictionary = JSON.parse_string(text)
	if meta.type == "session":
		var resources: Dictionary = meta.get("resources", {})
		if (not stream.is_empty() or meta.get("rigid3d") != 3
				or meta.publication.credit_window != 1 or resources.get("auth") != "bearer"
				or resources.get("inline_max_bytes") != 0
				or resources.get("payloads") != ["render-stream-mesh/1", "render-stream-mesh3d/1",
					"render-stream-shader/1", "render-stream-texture/1"]):
			_fail("unexpected session or grant")
			return {}
		stream = meta.stream
		http_path = resources.http_path
	elif stream.is_empty() or meta.type != "transaction":
		_fail("unexpected record: %s" % meta.type)
		return {}
	return {"packet": packet, "body": body, "text": text, "meta": meta}


# The next transaction, not yet acknowledged.
func _picture() -> Dictionary:
	for tick in LIMIT:
		await process_frame
		peer.poll()
		if peer.get_ready_state() != WebSocketPeer.STATE_OPEN:
			_fail("closed waiting for picture %d: %s" % [seq + 1, peer.get_close_reason()])
			return {}
		if peer.get_available_packet_count() == 0:
			continue
		var record := _record()
		if record.is_empty():
			return {}
		if record.meta.type == "session":
			continue
		seq += 1
		if record.meta.seq != seq:
			_fail("picture %d arrived as %s" % [seq, record.meta.seq])
			return {}
		return record
	_fail("timeout waiting for picture %d" % (seq + 1))
	return {}


func _ack() -> bool:
	peer.poll()
	if peer.get_available_packet_count() != 0:
		return _fail("a record before credit")
	if peer.send_text(JSON.stringify({
		"type": "ack", "stream_id": stream.stream_id, "seq": seq,
		"stage": "submitted", "t_us": Time.get_ticks_usec(),
	}, "", false)) != OK:
		return _fail("could not return credit")
	return true


# Whatever still arrives after the last state is held to the same rules.
func _drain() -> bool:
	for tick in 16:
		await process_frame
		peer.poll()
		if peer.get_ready_state() != WebSocketPeer.STATE_OPEN:
			return _fail("closed after the last state: " + peer.get_close_reason())
		while peer.get_available_packet_count() != 0:
			var record := _record()
			if record.is_empty():
				return false
			var named := _named_in_2d(record)
			if not named.is_empty():
				return _fail("after the last state: " + named)
	return true


# Empty when no 2D table holds the texture. The world block is binary, so a hex
# name anywhere in the JSON is a 2D table's. A texture still waiting for its hash
# shows by its size; the scene has no other 64x64 texture.
func _named_in_2d(picture: Dictionary) -> String:
	if picture.text.contains(texture_name):
		return "a 2D table names the texture's hash"
	for entry: Dictionary in picture.meta.get("textures", []):
		if entry.width == 64 and entry.height == 64:
			return "the 2D texture table holds a 64x64 texture: %s" % [entry]
	return ""


# The world block's tables, names spelled as hex. Empty when it is not one block.
func _world(picture: Dictionary) -> Dictionary:
	var last: Dictionary = picture.meta.blocks[-1]
	if last.name != "rigid3d":
		return {}
	var packet: PackedByteArray = picture.packet
	var block := packet.slice(packet.size() - int(last.count))
	if (block.size() < 63
			or block.slice(48, 60) != PackedFloat32Array([90, 0.1, 20]).to_byte_array()):
		return {}
	var at := 60
	var meshes := []
	var count: int = block[at]
	at += 1
	for i in count:
		meshes.append([block.slice(at, at + 32).hex_encode(), block.decode_u32(at + 32)])
		at += 36
	var textures := []
	count = block[at]
	at += 1
	for i in count:
		textures.append([block.slice(at, at + 32).hex_encode(), block.decode_u32(at + 32),
				block.decode_u16(at + 36), block.decode_u16(at + 38)])
		at += 40
	var objects := []
	count = block[at]
	at += 1
	for i in count:
		# The pose ends with its origin, which tells A from B.
		var origin := Vector3(block.decode_float(at + 36), block.decode_float(at + 40),
				block.decode_float(at + 44))
		var color := Color(block.decode_float(at + 50), block.decode_float(at + 54),
				block.decode_float(at + 58))
		objects.append([origin, block[at + 48], block[at + 49], color, block[at + 62]])
		at += 63
	if at != block.size():
		return {}
	return {"meshes": meshes, "textures": textures, "objects": objects}


# What each state uses: the mesh always, the texture in states 1 to 3.
func _expected_world(state: String) -> Dictionary:
	var at_a := Vector3(0, 0, -3)
	var at_b := Vector3(2, 0, -5)
	var a_red := [at_a, 0, 1, Color.RED, 255]
	var a_textured := [at_a, 0, 2, Color.WHITE, 0]
	var b_blue := [at_b, 0, 1, Color.BLUE, 255]
	var b_textured := [at_b, 0, 2, Color(0, 1, 1), 0]
	var objects: Array = {
		"0": [a_red, b_blue], "1": [a_textured, b_blue], "2": [a_textured, b_textured],
		"3": [b_textured], "4": [b_blue], "R": [a_red, b_blue],
	}[state]
	var textures := []
	if state in ["1", "2", "3"]:
		textures.append([texture_name, texture_bytes, 64, 64])
	return {"meshes": [[mesh_name, mesh_bytes]], "textures": textures, "objects": objects}


func _hud_of(picture: Dictionary) -> Variant:
	var packet: PackedByteArray = picture.packet
	# The third block is the HUD's one add_rect: XYWH and RGBA.
	var at: int = picture.body + 4
	for i in 2:
		at += 4 + packet.decode_u32(at)
	if picture.meta.blocks[2].name != "cmd_f32" or packet.decode_u32(at) != 32:
		return null
	var rgba := packet.slice(at + 20, at + 36).to_float32_array()
	return Color(rgba[0], rgba[1], rgba[2], rgba[3])


func _check(state: String, picture: Dictionary) -> bool:
	if _hud_of(picture) != hud.color:
		return _fail("state %s: not this state's HUD" % state)
	# Each control judges only the check it is there to fail.
	if kind == "given" or kind == "unrealized":
		if state == "0":
			var early := _named_in_2d(picture)
			if not early.is_empty():
				return _fail("state 0: " + early)
		return true
	if state == "kept":
		if not _ack():
			return false
		await _frames(2)
		var status: int = await _fetch("kept", "T", true)
		if status != 200:
			return _fail("control: the kept texture answered %d" % status)
		return true

	var named := _named_in_2d(picture)
	if not named.is_empty():
		return _fail("state %s: %s" % [state, named])
	var world := _world(picture)
	var expected := _expected_world(state)
	if world != expected:
		return _fail("state %s: world %s, expected %s" % [state, world, expected])
	print("state %s seq %d: world as expected, no 2D table names the texture" % [state, seq])

	# After its last use: only once the picture without it is acknowledged.
	var last := state == "4" or state == "R"
	if last:
		if not _ack():
			return false
		await _frames(2)
	if not await _expect_status(state, "P", 200):
		return false
	if not await _expect_status(state, "T", 200 if state in ["1", "2", "3"] else 404):
		return false
	if state == "1":
		for name in ["P", "T"]:
			var status: int = await _fetch(state, name, false)
			if status != 401:
				return _fail("a request without the token answered %d" % status)
	return true


func _expect_status(state: String, name: String, expected: int) -> bool:
	var status: int = await _fetch(state, name, true)
	if status != expected:
		return _fail("state %s: %s answered %d, expected %d" % [state, name, status, expected])
	return true


# No registration follows the drop, so no further picture is published.
func _drop_view() -> bool:
	if kind == "unsent" or kind == "freed":
		# State 1 is captured and T pinned, but the one credit is still out.
		if not _apply("1"):
			return false
		await _frames(2)
		if not await _expect_status("1 unsent", "T", 200):
			return false
		if peer.get_available_packet_count() != 0:
			return _fail("state 1 was sent without credit")
	if kind == "freed":
		var weak: WeakRef = weakref(adapter)
		adapter = null  # The only reference.
		if weak.get_ref() != null:
			return _fail("the adapter was not freed")
	else:
		adapter.teardown()
	await _frames(2)
	if not await _expect_status("dropped", "P", 200):
		return false
	return await _expect_status("dropped", "T", 200 if kind == "sent" else 404)


# The view is dropped with the one credit still out. What the last sent picture
# names stays served. A 2D texture drawn since is named by no picture, so it must
# not be served until the registration that follows gets one sent.
func _drop_view_2d() -> bool:
	if not _apply("0"):
		return false
	var picture: Dictionary = await _picture()
	picture = await _picture_naming(picture, drawn_name)
	if picture.is_empty():
		return false
	adapter.teardown()
	await _frames(2)
	if not await _expect_status("2D dropped", "drawn", 200):
		return false
	late_name = _draw_2d(16, 8, Color8(48, 32, 16))
	# Long enough for the host to draw the sprite and hash its texture.
	await _frames(30)
	if not await _expect_status("2D unsent", "late", 404):
		return false
	if peer.get_available_packet_count() != 0:
		return _fail("a picture was sent after the drop")
	if not _apply("0") or not _ack():
		return false
	picture = await _picture()
	picture = await _picture_naming(picture, late_name)
	if picture.is_empty():
		return false
	if _world(picture) != _expected_world("0"):
		return _fail("2D: not the registered view's world")
	if not await _expect_status("2D sent", "late", 200):
		return false
	return await _expect_status("2D sent", "drawn", 200)


# The capture fails with the one credit still out, and stays failed for the arm. No
# picture is sent from then on, so only what the sent one names may stay served.
func _fail_capture() -> bool:
	if not _apply("0"):
		return false
	var picture: Dictionary = await _picture()
	if picture.is_empty():
		return false
	if _world(picture) != _expected_world("0"):
		return _fail("failure: not state 0's world")
	# State 1 is captured and T pinned, but the one credit is still out.
	if not _apply("1"):
		return false
	await _frames(2)
	if not await _expect_status("1 unsent", "T", 200):
		return false
	if peer.get_available_packet_count() != 0:
		return _fail("state 1 was sent without credit")

	if refusals.has("capture-failure"):
		return _fail("the capture failed before the redraw")
	scribble_rects = 16  # Over the runner's command cap.
	scribble.queue_redraw()
	for tick in LIMIT:
		await process_frame
		peer.poll()
		if refusals.has("capture-failure"):
			break
	if not refusals.has("capture-failure"):
		return _fail("timeout waiting for the capture failure")
	await _frames(2)
	if not await _expect_status("failed", "T", 404):
		return false
	if not await _expect_status("failed", "P", 200):
		return false

	# A valid view without T: the flat state 0 again.
	a.material_override = red
	if not _apply("0"):
		return false
	await _frames(2)
	if not await _expect_status("registered after failure", "T", 404):
		return false
	if not await _expect_status("registered after failure", "P", 200):
		return false

	adapter.teardown()
	await _frames(2)
	if not await _expect_status("dropped after failure", "T", 404):
		return false
	if not await _expect_status("dropped after failure", "P", 200):
		return false
	if peer.get_available_packet_count() != 0:
		return _fail("a picture was sent after state 0")
	return true


# `picture`, or the first one after it, that names the 2D texture: its hash may
# follow by a few pictures. Empty after a failure.
func _picture_naming(picture: Dictionary, hash_name: String) -> Dictionary:
	for attempt in 8:
		if picture.is_empty() or picture.text.contains(hash_name):
			return picture
		hud.color = Color.BLACK if attempt % 2 == 0 else Color.GRAY
		if not adapter.notify_changed():
			_fail("2D: " + adapter.last_refusal)
			return {}
		if not _ack():
			return {}
		picture = await _picture()
	_fail("no picture named the 2D texture " + hash_name)
	return {}


# The picture after the texture was given must name its hash, at once or after the
# hook-time copy has settled.
func _control_2d(first: Dictionary) -> bool:
	var picture := first
	for attempt in 8:
		if picture.text.contains(texture_name):
			if _named_in_2d(picture).is_empty():
				return _fail("control: the 2D check passed a named texture")
			print("control: a 2D table names the texture's hash at seq %d" % seq)
			return true
		hud.color = Color.BLACK if attempt % 2 == 0 else Color.GRAY
		if not adapter.notify_changed():
			return _fail("control: " + adapter.last_refusal)
		if not _ack():
			return false
		picture = await _picture()
		if picture.is_empty():
			return false
	return _fail("control: no 2D table named the texture, so the 2D side is not proven")


func _sha256(bytes: PackedByteArray) -> String:
	var context := HashingContext.new()
	context.start(HashingContext.HASH_SHA256)
	if not bytes.is_empty():
		context.update(bytes)
	return context.finish().hex_encode()


# One GET of the mesh (P), the texture (T) or a 2D texture (drawn, late), recorded
# by status and body hash.
# A served body must hash to its name. Returns -1 when no response came.
func _fetch(state: String, name: String, with_token: bool) -> int:
	var hash_name: String = {
		"P": mesh_name, "T": texture_name, "drawn": drawn_name, "late": late_name,
	}[name]
	var address: PackedStringArray = String(armed.listen).rsplit(":", true, 1)
	var client := HTTPClient.new()
	if client.connect_to_host(address[0], address[1].to_int()) != OK:
		return -1
	for tick in LIMIT:
		await process_frame
		peer.poll()
		client.poll()
		if client.get_status() not in [HTTPClient.STATUS_RESOLVING, HTTPClient.STATUS_CONNECTING]:
			break
	if client.get_status() != HTTPClient.STATUS_CONNECTED:
		return -1
	var headers := PackedStringArray()
	if with_token:
		headers.append("Authorization: Bearer " + String(armed.token))
	if client.request(HTTPClient.METHOD_GET, http_path + hash_name, headers) != OK:
		return -1
	var status := -1
	var body := PackedByteArray()
	var complete := false
	for tick in LIMIT:
		await process_frame
		peer.poll()
		client.poll()
		if client.has_response():
			status = client.get_response_code()
		if client.get_status() == HTTPClient.STATUS_REQUESTING:
			continue
		if client.get_status() == HTTPClient.STATUS_BODY:
			body.append_array(client.read_response_body_chunk())
			continue
		complete = true
		break
	client.close()
	if not complete or status < 0:
		return -1
	var body_name := _sha256(body)
	print("http state=%s %s token=%s status=%d bytes=%d sha256=%s" % [
		state, name, "yes" if with_token else "no", status, body.size(), body_name])
	if status == 200 and body_name != hash_name:
		return -1
	return status
