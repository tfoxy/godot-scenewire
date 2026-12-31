extends SceneTree
## detach() from inside a draw is refused as busy and changes nothing. A hang hits the runner's
## time limit. The headless display never draws by itself, so force_draw() emits both signals. Runs on
## 4.5.1 and on 4.1.1, where the capture also works after the draw, inside the same hook.

var capture: Object
var ok := true


func _initialize() -> void:
	_run.call_deferred()


func _check(condition: bool, what: String) -> void:
	if not condition:
		ok = false
		printerr("detach in draw: ", what, " ", capture.call("state"))


func _refused(where: String) -> void:
	print("detach from ", where)
	_check(capture.call("detach", {}) == 44, where + " must return 44")
	var state: Dictionary = capture.call("state")
	_check(state.last_refusal == "busy" and state.attachment_state == "attached"
			and state.state == "standby" and state.can_arm, where + " must stay attached")


func _run() -> void:
	if GDExtensionManager.load_extension(OS.get_environment("GRC_EXTENSION")) != OK:
		quit(1)
		return
	capture = Engine.get_singleton("RenderStreamCapture")
	for tick in 240:
		await process_frame
		if capture.call("state").state == "standby":
			break
	_check(capture.call("state").state == "standby", "standby timeout")

	# Godot 4.1 cannot parse a typed loop variable.
	var names: Array[String] = ["frame_pre_draw", "frame_post_draw", "nested draw"]
	for index in names.size():
		var name: String = names[index]
		var retried: Array[int] = []
		var heard: Array[String] = []
		# Godot 4.1 drops a one-shot connection only after the call, so a nested draw would repeat it.
		var handler := func() -> void:
			if not heard.is_empty():
				return
			heard.append(name)
			if name == "nested draw":
				RenderingServer.force_draw(false)
			_refused(name)
			(func() -> void: retried.append(capture.call("detach", {}))).call_deferred()
		var signal_name := "frame_pre_draw" if name == "nested draw" else name
		RenderingServer.connect(signal_name, handler)
		RenderingServer.force_draw(false)
		await process_frame
		await process_frame
		RenderingServer.disconnect(signal_name, handler)
		_check(retried == [0] and capture.call("state").attachment_state == "detached",
				name + ": the deferred retry must detach")
		_check(capture.call("attach", {}) == 0 and capture.call("state").can_arm,
				name + ": attach after the retry")
	_check(capture.call("detach", {}) == 0, "second detach")
	if ok:
		print("verified detach in draw")
	quit(0 if ok else 1)
