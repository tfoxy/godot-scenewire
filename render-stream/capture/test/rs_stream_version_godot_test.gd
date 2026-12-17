extends SceneTree


func _initialize() -> void:
	_run.call_deferred()


func _run() -> void:
	var version := "<unset>"
	if OS.has_environment("GRC_STREAM_VERSION"):
		version = OS.get_environment("GRC_STREAM_VERSION")
	print("fixture: GRC_STREAM_VERSION=", version)
	if GDExtensionManager.load_extension(OS.get_environment("GRC_EXTENSION")) != OK:
		push_error("capture extension failed to load")
		quit(1)
		return

	var rect := ColorRect.new()
	rect.size = Vector2(16, 16)
	rect.color = Color.RED
	root.add_child(rect)
	for i in range(3):
		await process_frame
	if Engine.has_singleton("RenderStreamCapture"):
		var capture := Engine.get_singleton("RenderStreamCapture")
		var evidence := OS.get_environment("GRC_EVIDENCE_DIR")
		var state := FileAccess.open(evidence.path_join("arm-state.json"), FileAccess.WRITE)
		state.store_string(JSON.stringify(capture.call("state")))
	quit()
