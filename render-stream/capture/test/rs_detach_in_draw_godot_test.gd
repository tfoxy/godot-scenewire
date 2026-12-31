extends SceneTree
## detach() from inside a draw is refused as busy and changes nothing. A hang hits the runner's
## time limit. The headless display never draws by itself, so force_draw() emits both signals.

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

	for name: String in ["frame_pre_draw", "frame_post_draw", "nested draw"]:
		var retried: Array[int] = []
		var handler := func() -> void:
			if name == "nested draw":
				RenderingServer.force_draw(false)
			_refused(name)
			(func() -> void: retried.append(capture.call("detach", {}))).call_deferred()
		var signal_name := "frame_pre_draw" if name == "nested draw" else name
		RenderingServer.connect(signal_name, handler, CONNECT_ONE_SHOT)
		RenderingServer.force_draw(false)
		await process_frame
		await process_frame
		_check(retried == [0] and capture.call("state").attachment_state == "detached",
				name + ": the deferred retry must detach")
		_check(capture.call("attach", {}) == 0 and capture.call("state").can_arm,
				name + ": attach after the retry")
	_check(capture.call("detach", {}) == 0, "second detach")
	if ok:
		print("verified detach in draw")
	quit(0 if ok else 1)
