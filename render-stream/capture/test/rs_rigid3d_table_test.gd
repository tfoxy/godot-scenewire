extends SceneTree
# Version 4's adapter and capture with the made-up table, in a stretched window, received by
# a loopback peer. RIGID3D_TABLE picks the table and the peer:
#   check     the 48 objects, uncoded: what arrives is what the scene shows, through a layer
#             exchange, a hidden, a freed and a changed object, and every named body is served
#   sizes     a measurement that no script runs, zstd-base: the size of each picture, for 48 and 235 objects, with only the
#             camera, 20 objects and all objects moving, and the cost of a notify

const Adapter = preload("res://adapter_v4.gd")
const Table = preload("res://table.gd")
const LIMIT := 600

var capture: Object
var adapter: Adapter
var table: Table
var peer: WebSocketPeer
var armed := {}
var coded := false
var stream_id := ""
var received := 0


func _initialize() -> void:
	root.content_scale_mode = Window.CONTENT_SCALE_MODE_VIEWPORT
	root.content_scale_aspect = Window.CONTENT_SCALE_ASPECT_KEEP
	root.content_scale_size = Vector2i(960, 540)
	_run.call_deferred()


func _expect(condition: Variant, what: String) -> bool:
	if not condition:
		printerr("rigid3d table: ", what)
		quit(1)
	return true if condition else false


func _run() -> void:
	Engine.max_fps = 60
	coded = OS.get_environment("RIGID3D_TABLE") == "sizes"
	if not await _arm():
		return
	if coded:
		for counts in [Table.ESSENTIAL, Table.WHOLE]:
			if not await _sizes(counts):
				return
	else:
		if not await _check():
			return
		# Freed without teardown(), the adapter still releases what it registered.
		var handles := Adapter._all_handles(adapter._mesh_handles, adapter._texture_handles)
		adapter = null
		await process_frame
		if not _expect(not handles.is_empty(), "no handles"):
			return
		for handle in handles:
			if not _expect(capture.call("release_rigid3d_resource", handle) == 31, "freed adapter"):
				return
	print("verified table ", OS.get_environment("RIGID3D_TABLE"))
	quit()


func _arm() -> bool:
	if not _expect(GDExtensionManager.load_extension(OS.get_environment("GRC_EXTENSION")) == OK, "load"):
		return false
	capture = Engine.get_singleton("RenderStreamCapture")
	capture.connect("armed", _on_armed)
	for tick in LIMIT:
		await process_frame
		if capture.call("state").state == "standby":
			break
	# With the ordinary shader policy, which versions 1 and 3 do not take.
	capture.call("arm", {"GRC_CAPTURE_FRAMES": "1"})
	for tick in LIMIT:
		if not armed.is_empty():
			break
		await process_frame
	adapter = Adapter.new(capture)
	return _expect(armed, "arm: %s" % [capture.call("state")])


func _on_armed(info: Dictionary) -> void:
	armed = info


func _build(counts: Dictionary) -> bool:
	var parent := Node3D.new()
	root.add_child(parent)
	table = Table.new()
	table.build(parent, counts)
	await process_frame
	var start := Time.get_ticks_usec()
	if not _expect(adapter.register_view(table.camera, table.objects), adapter.last_refusal):
		return false
	print("registration of %d objects: %.1f ms" % [counts.objects, (Time.get_ticks_usec() - start) / 1000.0])
	return _expect(adapter.notes.is_empty(), "notes: %s" % [adapter.notes])


func _connect_peer() -> bool:
	var hello := FileAccess.get_file_as_string("res://hello_v4.txt")
	hello = hello.replace('"token":null', '"token":"%s"' % armed.token)
	if not coded:
		hello = hello.replace('"live_coding":"zstd-base,zstd",', "")
	peer = WebSocketPeer.new()
	peer.supported_protocols = PackedStringArray(["render-stream.24"])
	peer.inbound_buffer_size = 16777216
	peer.connect_to_url("ws://%s/render-stream" % armed.listen)
	received = 0
	for tick in LIMIT:
		await process_frame
		peer.poll()
		if peer.get_ready_state() == WebSocketPeer.STATE_OPEN:
			peer.send_text(hello)
			var session := await _message()
			if not _expect(session, "session: %s" % peer.get_close_reason()):
				return false
			if coded:
				session = session.decompress(1 << 16, FileAccess.COMPRESSION_ZSTD)
			stream_id = _meta(session).stream.stream_id
			return true
	return _expect(false, "connection")


# The next binary message, or an empty one after too long.
func _message() -> PackedByteArray:
	for tick in LIMIT:
		peer.poll()
		if peer.get_available_packet_count() > 0:
			return peer.get_packet()
		await process_frame
	return PackedByteArray()


# The next picture, acknowledged.
func _picture() -> PackedByteArray:
	var bytes := await _message()
	received += 1
	peer.send_text(JSON.stringify({"type": "ack", "stream_id": stream_id, "seq": received,
			"stage": "submitted", "t_us": 1}))
	return bytes


# The metadata of a message's record. The first message starts with the stream's magic.
func _meta(message: PackedByteArray) -> Dictionary:
	var at := 8 if message.decode_u32(0) == 0x4F535247 else 0
	return JSON.parse_string(message.slice(at + 8, at + 8 + message.decode_u32(at + 4)).get_string_from_utf8())


# What a picture's world block lists, read by the contract.
func _world(message: PackedByteArray) -> Dictionary:
	var blocks: Array = _meta(message).blocks
	var size: int = blocks.back().count
	var block := message.slice(message.size() - size)
	var counts := [block.decode_u16(60), block.decode_u16(62), block.decode_u16(64), block.decode_u16(66)]
	var world := {"counts": counts, "hashes": [], "objects": {}, "camera": block.slice(0, 48)}
	var surfaces := []
	for n in counts[0]:
		world.hashes.append(block.slice(68 + 37 * n, 100 + 37 * n).hex_encode())
		surfaces.append(block[104 + 37 * n])
	var at: int = 68 + 37 * counts[0]
	for n in counts[1]:
		world.hashes.append(block.slice(at + 40 * n, at + 40 * n + 32).hex_encode())
	at += 40 * counts[1] + 42 * counts[2]
	for n in counts[3]:
		var mesh := block.decode_u16(at + 52)
		world.objects[block.decode_u32(at)] = world.hashes[mesh]
		at += 54 + 2 * surfaces[mesh]
	_expect(at == block.size(), "block length")
	return world


func _check() -> bool:
	if not await _build(Table.ESSENTIAL) or not await _connect_peer():
		return false
	var world := _world(await _picture())
	# The second dome is on another layer, and nothing else uses its mesh.
	if not _expect(world.counts == [29, 28, 42, 47], "first picture: %s" % [world.counts]):
		return false
	if not await _served(world.hashes):
		return false
	var numbers: Array = world.objects.keys()

	table.swap[0].layers = 2
	table.swap[1].layers = 1
	table.objects[5].visible = false
	table.objects[6].free()
	table.camera.position.x += 1
	var next := await _after_change()
	if not _expect(next.objects.size() == 45 and next.camera != world.camera, "after the exchange"):
		return false
	var fresh: Array = next.objects.keys().filter(func(n: int) -> bool: return n not in numbers)
	if not _expect(fresh.size() == 1 and next.objects[fresh[0]] not in world.objects.values(),
			"the other dome comes under a number of its own"):
		return false
	table.swap[0].layers = 1
	table.objects[5].visible = true
	next = await _after_change()
	if not _expect(next.objects.size() == 47 and numbers.filter(
			func(n: int) -> bool: return next.objects.has(n)).size() == 46,
			"objects that return keep their numbers"):
		return false

	# One changed mesh, from another thread. Two objects that cannot be sent are left out.
	var dome: ArrayMesh = table.swap[0].mesh
	var old: String = next.objects[numbers.min() + 1]
	var handle: int = adapter._mesh_handles[dome]
	var arrays := BoxMesh.new().get_mesh_arrays()
	arrays[Mesh.ARRAY_NORMAL] = null
	arrays[Mesh.ARRAY_TANGENT] = null
	dome.set_block_signals(true)  # only the thread's signal reaches the adapter
	dome.clear_surfaces()
	dome.add_surface_from_arrays(Mesh.PRIMITIVE_TRIANGLES, arrays)
	dome.set_block_signals(false)
	var thread := Thread.new()
	thread.start(dome.emit_changed)
	thread.wait_to_finish()
	# With no frame in between, in which a queued call could run.
	if not _expect(adapter.notify_changed() and adapter._mesh_handles[dome] != handle,
			"the next notify reads the changed mesh"):
		return false
	table.objects[7].set_surface_override_material(0, ShaderMaterial.new())
	var unclear := StandardMaterial3D.new()
	unclear.albedo_color.g = NAN
	table.objects[8].set_surface_override_material(0, unclear)
	next = await _after_change()
	if not (_expect(next.objects.size() == 45 and old not in next.objects.values(), "changed mesh")
			and _expect(capture.call("release_rigid3d_resource", handle) == 31, "the old mesh is released")
			and _expect(adapter.notes.size() == 2 and "custom shader" in adapter.notes[0]
					and "color" in adapter.notes[1], "notes: %s" % [adapter.notes])):
		return false

	# The view that stands serves a later viewer a mesh whose handle is released.
	# The other dome's, which no other registered mesh equals.
	var kept: String = next.objects[fresh[0]]
	handle = adapter._mesh_handles[table.swap[1].mesh]
	return (_expect(capture.call("release_rigid3d_resource", handle) == OK, "release")
			and await _connect_peer()
			and _expect(kept in _world(await _picture()).hashes, "a later viewer's first picture")
			and await _served([kept]))


# Notifies, and reads on until a picture holds the result.
func _after_change() -> Dictionary:
	_expect(adapter.notify_changed(), adapter.last_refusal)
	# A picture captured before can be on its way.
	await _picture()
	var world := {}
	for tick in 2:
		table.camera.position.y += 0.01
		_expect(adapter.notify_changed(), adapter.last_refusal)
		world = _world(await _picture())
	return world


func _served(hashes: Array) -> bool:
	var client := HTTPClient.new()
	client.connect_to_host(armed.listen.get_slice(":", 0), armed.listen.get_slice(":", 1).to_int())
	for hash_name in hashes:
		while client.get_status() in [HTTPClient.STATUS_RESOLVING, HTTPClient.STATUS_CONNECTING]:
			client.poll()
			await process_frame
		client.request(HTTPClient.METHOD_GET, "/resources/sha256/" + hash_name,
				["Authorization: Bearer " + armed.token])
		var body := PackedByteArray()
		while client.get_status() in [HTTPClient.STATUS_REQUESTING, HTTPClient.STATUS_BODY]:
			client.poll()
			if client.get_status() == HTTPClient.STATUS_BODY:
				body.append_array(client.read_response_body_chunk())
			else:
				await process_frame
		var hashing := HashingContext.new()
		hashing.start(HashingContext.HASH_SHA256)
		hashing.update(body)
		if not _expect(hashing.finish().hex_encode() == hash_name, "body of " + hash_name):
			return false
	return true


# The size that the zstd frame behind the 24 bytes of the envelope declares.
func _uncoded_size(message: PackedByteArray) -> int:
	var descriptor := message[28]
	var at := 29 if descriptor & 0x20 else 30
	return message.decode_u16(at) + 256 if descriptor >> 6 == 1 else message.decode_u32(at)


func _sizes(counts: Dictionary) -> bool:
	if not await _build(counts) or not await _connect_peer():
		return false
	var first := await _picture()
	print("table %d: first picture %d bytes coded, %d uncoded" % [counts.objects, first.size(),
			_uncoded_size(first)])
	for moving in [0, 20, counts.objects]:
		var total := 0
		var largest := 0
		var uncoded := 0
		for n in 24:
			table.camera.position.x += 0.01
			for at in moving:
				var object := table.objects[at]
				# Every number of the pose changes.
				object.position += Vector3(0.007, 0.013, 0.011)
				object.rotate(Vector3(1, 2, 3).normalized(), 0.021)
			if not _expect(adapter.notify_changed(), adapter.last_refusal):
				return false
			var picture := await _picture()
			var size := picture.size()
			uncoded = _uncoded_size(picture)
			if n >= 4:  # the pictures before can hold less, or an earlier change
				total += size
				largest = maxi(largest, size)
		print("table %d: %d moving: %.2f KB a picture, largest %.2f KB, %.1f KB uncoded" % [counts.objects,
				moving, total / 20.0 / 1000, largest / 1000.0, uncoded / 1000.0])
	var begin := Time.get_ticks_usec()
	for n in 50:
		adapter.notify_changed()
	print("table %d: notify %.2f ms" % [counts.objects, (Time.get_ticks_usec() - begin) / 50000.0])
	peer.close()
	table.camera.get_parent().free()
	await process_frame
	return true
