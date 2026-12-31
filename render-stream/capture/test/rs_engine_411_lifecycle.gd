extends SceneTree

# The capture singleton retains this connection beyond the lifetime of the root.
class Listener:
	extends RefCounted
	var result = {}

	func hear(info = null):
		if info == null:
			print("late disarmed delivered")
		else:
			result = info


var capture
var active = {}
var listener = Listener.new()


func _initialize():
	_run.call_deferred()


func _fail(reason):
	printerr("lifecycle failed: ", reason)
	quit(1)


# A color no other part of the scene uses, so the recording can be searched for it.
func _change(item):
	RenderingServer.canvas_item_set_modulate(item.get_canvas_item(), Color(0.1234, 0.2345, 0.3456))


func _run():
	var scenario = OS.get_environment("LIFECYCLE_CASE")
	var no_draw = scenario in ["idle", "record", "force"]
	if no_draw:
		RenderingServer.render_loop_enabled = false
	if scenario == "early":
		# The project's own list loaded the library before the tree existed.
		capture = Engine.get_singleton("RenderStreamCapture")
		var reason = capture.state().last_reason
		if (reason != "frame-callback-unavailable" or capture.detach({}) != OK or capture.attach({}) == OK
				or capture.state().state != "refused" or capture.state().last_reason != reason
				or capture.state().table == "standby"
				or process_frame.is_connected(Callable(capture, "_rs_process_frame"))):
			_fail("a load without a tree attached: %s, %s" % [reason, capture.state()])
			return
		print("verified early refusal")
		quit()
		return
	if GDExtensionManager.load_extension(OS.get_environment("GRC_EXTENSION")) != OK:
		_fail("extension load")
		return
	capture = Engine.get_singleton("RenderStreamCapture")
	var status = capture.state()
	if scenario == "one":
		if status.state != "armed":
			_fail("expected armed at load, got %s %s" % [status.state, status.last_reason])
			return
		# Two drawn states before the disarm: only the first is within the limit.
		var rect = RenderingServer.canvas_item_create()
		RenderingServer.canvas_item_set_parent(rect, root.world_2d.canvas)
		RenderingServer.canvas_item_add_rect(rect, Rect2(0, 0, 100, 100), Color.WHITE)
		RenderingServer.force_draw()
		RenderingServer.canvas_item_set_modulate(rect, Color(0.1234, 0.2345, 0.3456))
		RenderingServer.force_draw()
		RenderingServer.free_rid(rect)
		for tick in 5:
			await process_frame
		print("verified one frame")
		quit()
		return
	if scenario.begins_with("refuse"):
		if status.state != "refused" or status.last_reason != "render-thread-separate":
			_fail("expected render-thread-separate, got %s %s" % [status.state, status.last_reason])
			return
		print("verified render-thread-separate")
		quit()
		return
	if status.state != "standby" or not status.frame_callback_registered:
		_fail("expected standby with process_frame, got %s %s" % [status.state, status.last_reason])
		return
	if not process_frame.is_connected(Callable(capture, "_rs_process_frame")):
		_fail("process_frame disconnected")
		return
	capture.armed.connect(func(info): active = info)
	# Keep a strong reference in the lambda even if the tree itself goes away.
	var sink = listener
	capture.disarmed.connect(func(info = null): sink.hear(info))
	var error = capture.arm({"GRC_SHADER_POLICY": "parametersOnly", "GRC_CAPTURE_FRAMES": "1"})
	if error != OK:
		_fail("arm request %d %s" % [error, capture.state().last_refusal])
		return
	await process_frame
	status = capture.state()
	if active.is_empty() or status.state != "armed" or status.table != "armed":
		_fail("arm point: %s %s" % [status.state, status.last_reason])
		return
	if not scenario in ["record", "physics", "nested"]:
		if not active.listen.begins_with("127.0.0.1:") or active.listen.get_slice(":", 1).to_int() <= 0:
			_fail("missing live port")
			return
		print("listening ", active.listen)
	var callback = Callable(capture, "_rs_node_added")
	if not node_added.is_connected(callback):
		_fail("node_added disconnected while armed")
		return
	var item = ColorRect.new()
	item.size = Vector2(100, 100)
	root.add_child(item)
	if scenario == "force":
		RenderingServer.force_draw()
	if scenario in ["physics", "nested"]:
		await RenderingServer.frame_post_draw
		if scenario == "physics":
			await physics_frame
			_change(item)
			RenderingServer.force_draw()
			RenderingServer.render_loop_enabled = false
		else:
			var once = [true]
			RenderingServer.frame_pre_draw.connect(func():
				if once[0]:
					once[0] = false
					RenderingServer.force_draw()
					_change(item)
					RenderingServer.render_loop_enabled = false)
		await process_frame
		await process_frame
		status = capture.state()
	var frame = status.frame_callbacks
	for tick in 3:
		await process_frame
		status = capture.state()
		if status.frame_callbacks != frame + tick + 1 or status.state != "armed":
			_fail("expected one iteration per process_frame while armed")
			return
	if scenario in ["exit", "late"]:
		if scenario == "late":
			var target = capture
			item.tree_exiting.connect(func():
				print("queue late disarmed")
				target.call_deferred("_rs_emit_deferred", "disarmed"))
		print("verified armed exit")
		quit()
		return
	if capture.disarm({"linger_ms": 0}) != OK:
		_fail("disarm request")
		return
	while listener.result.is_empty():
		await process_frame
	status = capture.state()
	if status.state != "standby" or status.table != "standby" or node_added.is_connected(callback):
		_fail("expected standby with node_added disconnected")
		return
	root.add_child(ColorRect.new())
	var count = listener.result.published
	if (scenario == "force" and count != 1) or (scenario != "force" and (count == 0) != no_draw):
		_fail("unexpected publication count %d" % count)
		return
	print("verified disarm published=", count)
	quit()
