extends SceneTree
## The prepare sweep gets a compressed fixture, and the live arm verifies both payload GETs.

func _initialize() -> void:
	var fixture := OS.get_environment("RS_TEST_IMAGE")
	var extension := OS.get_environment("GRC_EXTENSION")
	if extension == "":
		var blocks := PackedByteArray()
		blocks.resize(8192)
		for offset in range(0, blocks.size(), 8):
			blocks[offset + 1] = 0xf8 # DXT1 red in RGB565, selected by every texel.
		var image := Image.create_from_data(128, 128, false, Image.FORMAT_DXT1, blocks)
		quit(ResourceSaver.save(image, fixture))
	else:
		GDExtensionManager.load_extension(extension)
		_verify.call_deferred(fixture)


func _verify(fixture: String) -> void:
	var capture := Engine.get_singleton("RenderStreamCapture")
	var texture := ImageTexture.create_from_image(ResourceLoader.load(fixture) as Image)
	var sprite := Sprite2D.new()
	sprite.texture = texture
	root.add_child(sprite)
	if capture.call("prepare_texture", {"rid": texture.get_rid().get_id()}) != OK:
		_fail("prepare request refused")
		return
	var completion: Dictionary = await Signal(capture, &"texture_prepare_done")
	if completion["status"] != "cache-hit":
		_fail("expected a warm UASTC hit, got " + completion["status"])
		return

	var decoded := ResourceLoader.load(fixture) as Image
	if decoded.decompress() != OK:
		_fail("fixture did not decode")
		return
	var uastc := FileAccess.get_file_as_bytes(OS.get_environment("RS_TEST_KTX2"))
	var expected := [_decoded_payload(decoded), uastc]
	var hashes := []
	for body in expected:
		var context := HashingContext.new()
		context.start(HashingContext.HASH_SHA256)
		context.update(body)
		hashes.append(context.finish().hex_encode())

	var live: Dictionary = JSON.parse_string(FileAccess.get_file_as_string(
		OS.get_environment("GRC_EVIDENCE_DIR").path_join("live.json")))
	var address := "127.0.0.1:%d" % live["port"]
	var ws := WebSocketPeer.new()
	ws.supported_protocols = PackedStringArray(["render-stream.24"])
	if ws.connect_to_url("ws://" + address + "/render-stream") != OK:
		_fail("failed to open live connection")
		return
	while ws.get_ready_state() == WebSocketPeer.STATE_CONNECTING:
		await process_frame
		ws.poll()
	if ws.get_ready_state() != WebSocketPeer.STATE_OPEN or ws.send_text(
		FileAccess.get_file_as_string(OS.get_environment("RS_TEST_HELLO"))) != OK:
		_fail("failed to send live hello")
		return
	while ws.get_ready_state() == WebSocketPeer.STATE_OPEN:
		ws.poll()
		while ws.get_available_packet_count() > 0:
			var packet := ws.get_packet().hex_encode()
			if packet.contains(hashes[0].to_utf8_buffer().hex_encode()) and packet.contains(
				hashes[1].to_utf8_buffer().hex_encode()):
				await _get_payloads(address, hashes, expected)
				return
		await process_frame
	_fail("live connection closed before offering both hashes")


func _decoded_payload(image: Image) -> PackedByteArray:
	var data := image.get_data()
	var meta := ('{"type":"texture-2d","format":"RGBA8","width":128,"height":128,'
		+ '"mipmaps":false,"data_bytes":%d}' % data.size()).to_utf8_buffer()
	var grt := PackedByteArray([0x47, 0x52, 0x54, 0x31, 0x0d, 0x0a, 0x1a, 0x0a])
	grt.resize(12)
	grt.encode_u32(8, meta.size())
	grt.append_array(meta)
	var data_offset := grt.size()
	grt.resize(data_offset + 4)
	grt.encode_u32(data_offset, data.size())
	grt.append_array(data)
	return grt


func _get_payloads(address: String, hashes: Array, expected: Array) -> void:
	var http := HTTPRequest.new()
	http.accept_gzip = false
	root.add_child(http)
	for i in hashes.size():
		var url := "http://" + address + "/resources/sha256/" + String(hashes[i])
		if http.request(url) != OK:
			_fail("failed to request " + url)
			return
		var response: Array = await http.request_completed
		if response[0] != HTTPRequest.RESULT_SUCCESS or response[1] != 200 or response[3] != expected[i]:
			_fail("payload GET failed for %s (result %d, HTTP %d)" % [url, response[0], response[1]])
			return
		print("verified GET ", hashes[i], " bytes=", response[3].size())
	quit()


func _fail(message: String) -> void:
	push_error(message)
	quit(1)
