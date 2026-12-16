extends SceneTree

var page: ImageTexture


func _initialize() -> void:
	# The first source exists before capture, so the grant must resolve its image itself.
	page = _texture(Color.DARK_GREEN)
	_verify.call_deferred()


func _texture(color: Color) -> ImageTexture:
	var image := Image.create(16, 16, false, Image.FORMAT_RGBA8)
	image.fill(color)
	return ImageTexture.create_from_image(image)


func _verify() -> void:
	# The Dummy audio driver probe plays samples through nodes in the initialized tree.
	if GDExtensionManager.load_extension(OS.get_environment("GRC_EXTENSION")) != OK:
		_fail("capture extension failed to load")
		return
	var capture := Engine.get_singleton("RenderStreamCapture")
	var live_path := OS.get_environment("GRC_EVIDENCE_DIR").path_join("live.json")
	while not FileAccess.file_exists(live_path):
		await process_frame
	var live: Dictionary = JSON.parse_string(FileAccess.get_file_as_string(live_path))
	if live.get("status") != "listening":
		_fail("capture did not start a live listener: %s" % live)
		return

	var drawn := _texture(Color.WHITE)
	var target := Node2D.new()
	root.add_child(target)
	await process_frame
	await process_frame
	RenderingServer.canvas_item_add_texture_rect(
		target.get_canvas_item(), Rect2(0, 0, 16, 16), drawn.get_rid())

	var dropped := _texture(Color.BLUE)
	var weak := weakref(dropped)
	capture.call("flipbook_begin", {
		"flipbook_id": 90, "object_id": target.get_instance_id(),
		"frames": [dropped], "fps": 12.0, "loop": true,
	})
	if capture.call("state")["client_flipbooks"]["begins_accepted"] != 1:
		_fail("plain frame failed to resolve")
		return
	dropped = null
	if weak.get_ref() != null:
		_fail("an ungranted flip-book retained the page")
		return

	var atlas := AtlasTexture.new()
	atlas.atlas = page
	atlas.region = Rect2(1, 2, 7, 8)
	atlas.margin = Rect2(2, -1, 3, 2)
	capture.call("flipbook_begin", {
		"flipbook_id": 91, "object_id": target.get_instance_id(),
		"frames": [atlas, {"texture": atlas, "rect": Rect2(20, 30, 20, 30)}],
		"fps": 12.0, "loop": true,
	})
	var books: Dictionary = capture.call("state")["client_flipbooks"]
	if books["begins_accepted"] != 2 or books["retired"] != 1 or books["texture_reads"] != 0:
		_fail("real AtlasTexture did not resolve without reading pixels: %s" % books)
		return
	# The bare frame takes the destination from this draw when the book binds.
	var bound_destination := Rect2(5, 6, 11, 12)
	RenderingServer.canvas_item_clear(target.get_canvas_item())
	RenderingServer.canvas_item_add_texture_rect(
		target.get_canvas_item(), bound_destination, drawn.get_rid())
	await process_frame

	var ws := WebSocketPeer.new()
	ws.supported_protocols = PackedStringArray(["render-stream.24"])
	if ws.connect_to_url("ws://127.0.0.1:%d/render-stream" % live["port"]) != OK:
		_fail("could not open live connection")
		return
	while ws.get_ready_state() == WebSocketPeer.STATE_CONNECTING:
		await process_frame
		ws.poll()
	var hello := {
		"type": "hello", "protocol": "render-stream/24", "receiver": "browser",
		"receiver_kind": "gsw-canvas", "credit_stage": "submitted", "credit_window": 2,
		"inbound_buffer_bytes": 16777216, "token": null, "manifest_sha256": "e".repeat(64),
		"presentation_backing_w": 640, "presentation_backing_h": 360,
		"presentation_css_w": 640, "presentation_css_h": 360, "dpr_milli": 1000,
		"texture_encodings": "decoded", "gpu_formats": "rgba8", "client_flipbooks": true,
	}
	if ws.get_ready_state() != WebSocketPeer.STATE_OPEN or ws.send_text(
		JSON.stringify(hello, "", false)) != OK:
		_fail("could not send protocol 24 hello")
		return

	var stream_id := ""
	var frame_texture := 0
	var cancelled := false
	while ws.get_ready_state() == WebSocketPeer.STATE_OPEN:
		ws.poll()
		while ws.get_available_packet_count() > 0:
			var packet := ws.get_packet()
			var offset := 8 if packet.slice(0, 4).get_string_from_ascii() == "GRSO" else 0
			var meta_len := packet.decode_u32(offset + 4)
			var meta: Dictionary = JSON.parse_string(
				packet.slice(offset + 8, offset + 8 + meta_len).get_string_from_utf8())
			match meta["type"]:
				"session":
					if meta.get("client_flipbooks") != true:
						_fail("the session did not grant flip-books")
						return
					stream_id = meta["stream"]["stream_id"]
				"flipbook":
					var event: Dictionary = meta["events"][0]
					if event["op"] == "cancel":
						cancelled = event["flipbook_id"] == "91"
						continue
					var frame: Array = event["frames"][0]
					var region := Rect2(frame[1], frame[2], frame[3], frame[4])
					if event["flipbook_id"] != "91" or region != atlas.region:
						_fail("unexpected live flip-book event: %s" % event)
						return
					var destination := Rect2(frame[5], frame[6], frame[7], frame[8])
					var explicit: Array = event["frames"][1]
					var explicit_source := Rect2(explicit[1], explicit[2], explicit[3], explicit[4])
					var explicit_destination := Rect2(explicit[5], explicit[6], explicit[7], explicit[8])
					if (destination != bound_destination
							or explicit_source != Rect2(1, 3, 7, 7)
							or explicit_destination != Rect2(24, 30, 14, 21)):
						_fail("unexpected flip-book frame rectangles: %s" % event["frames"])
						return
					frame_texture = int(frame[0])
				"transaction":
					ws.send_text(JSON.stringify({
						"type": "ack", "stream_id": stream_id, "seq": int(meta["seq"]),
						"stage": "submitted", "t_us": Time.get_ticks_usec(),
					}, "", false))
					if cancelled:
						print("verified Godot AtlasTexture flip-book begin, cancel and page release")
						await _verify_rearm_audio(capture)
						return
					if frame_texture != 0:
						var tables: Dictionary = meta.get("state", meta)
						var found := false
						for row: Dictionary in tables.get("textures", []):
							if (row["id"] == frame_texture and row.get("status") == "ok"
									and row.get("hash") is String):
								found = true
						if not found:
							_fail("the real atlas page did not supply a texture payload for %d: %s" % [
								frame_texture, tables.get("textures", [])])
							return
						capture.call("flipbook_cancel", 91)
						if capture.call("state")["client_flipbooks"]["cancels_accepted"] != 1:
							_fail("real flip-book cancel failed")
							return
						frame_texture = 0
		await process_frame
	_fail("live connection closed before the cancellation")


func _verify_rearm_audio(capture: Object) -> void:
	var token_path := OS.get_environment("GRC_EVIDENCE_DIR").path_join("live-track-audio-token")
	var first_credential := FileAccess.get_file_as_string(token_path).strip_edges()
	if first_credential.is_empty():
		_fail("arm 1 did not publish a root audio credential")
		return
	if capture.call("disarm", {"linger_ms": 0}) != OK:
		_fail("could not disarm capture")
		return
	await Signal(capture, "disarmed")
	capture.connect("arm_failed", func(reason: String) -> void: _fail("arm 2 failed: " + reason),
		CONNECT_ONE_SHOT)
	if capture.call("arm", {}) != OK:
		_fail("could not request arm 2")
		return
	var info: Dictionary = await Signal(capture, "armed")
	if info.get("arm_index") != 2:
		_fail("expected arm 2, got %s" % info.get("arm_index"))
		return
	# Read at the signal, as a consumer does when the new listener is announced.
	var credential := FileAccess.get_file_as_string(token_path).strip_edges()
	if credential.is_empty():
		_fail("arm 2 did not publish a root audio credential")
		return

	var track := WebSocketPeer.new()
	track.supported_protocols = PackedStringArray(["render-stream-audio.1"])
	if track.connect_to_url("ws://%s/render-stream" % info["listen"]) != OK:
		_fail("could not connect to the arm 2 audio track")
		return
	while track.get_ready_state() == WebSocketPeer.STATE_CONNECTING:
		await process_frame
		track.poll()
	var hello := {
		"type": "track-hello", "protocol": "render-stream-audio/1", "kind": "audio",
		"formats": ["gsw-audio/1"], "credential": credential,
	}
	if track.get_ready_state() != WebSocketPeer.STATE_OPEN or track.send_text(JSON.stringify(hello)) != OK:
		_fail("could not send the arm 2 audio hello")
		return
	while track.get_ready_state() == WebSocketPeer.STATE_OPEN:
		await process_frame
		track.poll()
		if track.get_available_packet_count() > 0:
			var reply: Dictionary = JSON.parse_string(track.get_packet().get_string_from_utf8())
			if reply.get("type") != "track-ready" or reply.get("kind") != "audio":
				_fail("arm 2 audio hello with root credential got %s" % reply)
				return
			if credential == first_credential:
				_fail("arm 2 reused the arm 1 audio credential")
				return
			print("verified audio track using the root credential on arm 2")
			quit()
			return
	_fail("arm 2 audio track closed before its reply: %s" % track.get_close_reason())


func _fail(message: String) -> void:
	push_error(message)
	quit(1)
