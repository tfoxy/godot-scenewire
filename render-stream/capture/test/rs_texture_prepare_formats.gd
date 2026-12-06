extends SceneTree
## Exercise the format policy and resume directly from the capture's prepare and drain signals.

var _capture: Object


func _initialize() -> void:
	GDExtensionManager.load_extension(OS.get_environment("GRC_EXTENSION"))
	_run.call_deferred()


func _run() -> void:
	_capture = Engine.get_singleton("RenderStreamCapture")
	var idle_offset := _capture_frame_offset()
	var expected_large := "cache-miss" if OS.get_environment("GRC_RESOURCE_MAX_PAYLOAD_BYTES") == "" else "unavailable"
	var expected := [expected_large, "declined-format", "declined-format"]
	for i in expected.size():
		var texture := _fixture(i)
		var rid := texture.get_rid().get_id()
		if _capture.call("prepare_texture", {"rid": rid}) != OK:
			_fail("prepare_texture refused request")
			return
		var completion: Dictionary = await Signal(_capture, &"texture_prepare_done")
		if _capture_frame_offset() != idle_offset:
			_fail("texture_prepare_done ran inside the capture frame callback")
			return
		print("prepare formats: ", texture.get_class(), " ", texture.get_size(), " ", completion["status"])
		if completion["rid"] != rid or completion["status"] != expected[i]:
			_fail("expected %s for RID %s, got %s" % [expected[i], rid, completion])
			return
		var released := weakref(texture)
		texture = null
		if released.get_ref() != null:
			_fail("completed texture is still alive")
			return
		# Continue directly from this signal by preparing the next texture or disarming.
	if _capture.call("disarm", {"linger_ms": 0, "reason": "prepare-formats"}) != OK:
		_fail("disarm refused request")
		return
	var drained: Dictionary = await Signal(_capture, &"disarmed")
	if _capture_frame_offset() != idle_offset or drained["reason"] != "prepare-formats":
		_fail("expected disarmed outside the capture frame callback")
		return
	print("prepare formats: drained after ", expected.size(), " direct completions")
	quit()


func _fixture(index: int) -> Texture2D:
	if index == 0:
		return ImageTexture.create_from_image(Image.create_empty(4096, 4096, false, Image.FORMAT_RGBA8))
	if index == 1:
		return ImageTexture.create_from_image(Image.create_empty(16, 16, false, Image.FORMAT_RGBAH))
	var curve := CurveXYZTexture.new()
	curve.curve_x = Curve.new()
	curve.curve_y = Curve.new()
	return curve


func _capture_frame_offset() -> int:
	# Godot increments its process count after all extension frame callbacks return.
	var state: Dictionary = _capture.call("state")
	return state["frame_callbacks"] - Engine.get_process_frames()


func _fail(message: String) -> void:
	push_error("prepare formats: " + message)
	quit(1)
