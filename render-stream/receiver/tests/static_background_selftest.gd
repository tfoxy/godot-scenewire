extends SceneTree
## Replay the fixture one transaction per draw. Pause at the one-shot to let
## the GPU simulate it without receiving another host transaction.

class View extends "res://receiver.gd":
	const SKY := Rect2i(0, 0, 640, 150)
	const FIGURE := Rect2i(0, 150, 640, 90)
	const BURST := Rect2i(0, 240, 640, 120)
	const FRAMES := [3, 4, 5, 6, 7, 9, 10, 11, 12, 13, 14, 15, 16, 17, 19]
	var checked: Array[int] = []
	var failures := 0
	var sky: PackedByteArray
	var figure: PackedByteArray
	var empty_burst: PackedByteArray
	var opaque_target: RID

	func _check(label: String, ok: bool) -> void:
		if not ok:
			printerr("[static-background] failed: ", label)
			failures += 1

	func _picture(label: String) -> Image:
		var image := get_viewport().get_texture().get_image()
		_check(label + " save", image.save_png(_shot_dir.path_join(label + ".png")) == OK)
		return image

	func _state() -> String:
		var stats := static_background_stats()
		var roots: Array = stats.get("roots", [])
		return str(roots[0]["state"]) if roots.size() == 1 else ""

	func check_hello() -> void:
		var client := live_client()
		for stage: int in range(3):
			if stage == 1:
				static_background = false
			if stage == 2:
				enable_movement()
				static_background = true
			var facts := _native_hello_facts()
			var hello: Dictionary = JSON.parse_string(client.protocol_call("client_hello", JSON.stringify(facts)))
			var request: Dictionary = hello.get("item_meta", {})
			var groups: Array = request.get("groups", [])
			var fields: Array = request.get("fields", [])
			_check("hello groups %d" % stage, groups == ([] if stage == 0 else ["scenewire_background_root"]))
			_check("hello fields %d" % stage, fields == (["instance_id", "mouse_filter"] if stage == 2 else ["mouse_filter"]))
			_check("descriptor request %d" % stage, request == RsLiveClient.item_meta_request(client.movement_active, client.request_background))

	func _record_transaction(meta: Dictionary, record: Dictionary, stats: Dictionary) -> void:
		super(meta, record, stats)
		var frame := _last_applied_frame
		if frame not in FRAMES:
			return
		_busy = true
		if frame in [5, 10, 12, 14, 16]:
			_check("pending before draw %d" % frame, _state() == "pending")
		if frame == 14:
			# Cancels before frame_post_draw. A stale callback must not re-show it.
			static_background = false
		await RenderingServer.frame_post_draw
		var image := _picture("frame-%02d" % frame)
		var current := image.get_region(SKY).get_data()
		var pose := image.get_region(FIGURE).get_data()
		var particles := image.get_region(BURST).get_data()
		var report := static_background_stats()
		var totals: Dictionary = report.get("totals", {})
		var background: Dictionary = report.get("background", {})
		print("[static-background] frame %d %s" % [frame, JSON.stringify(report)])
		if frame > 3:
			_check("moving figure %d" % frame, pose != figure)
		figure = pose
		if frame in [5, 6, 7, 9, 10, 11, 12, 13, 16, 17]:
			_check("completed draw %d" % frame, _state() == "baked")
		match frame:
			3:
				sky = current
				empty_burst = particles
			4:
				_check("initially live", sky != current and _state().is_empty())
				_check("visible background", image.get_pixel(120, 60) != image.get_pixel(0, 0))
				sky = current
				static_background = true
			5, 6, 7, 9:
				_check("live reference %d" % frame, sky == current)
				if frame == 7:
					# Compatibility can submit the restart one draw later.
					await get_tree().create_timer(0.2).timeout
					await RenderingServer.frame_post_draw
					var burst := _picture("burst")
					_check("visible one-shot", burst.get_region(BURST).get_data() != empty_burst)
					await get_tree().create_timer(1.2).timeout
					await RenderingServer.frame_post_draw
					var expired := _picture("expired")
					_check("one-shot expired", expired.get_region(BURST).get_data() == empty_burst)
					_check("held during burst", expired.get_region(SKY).get_data() == sky)
			10:
				_check("old picture during refresh", sky == current)
			11:
				_check("new child in refreshed picture", sky != current and image.get_pixel(400, 80).g > 0.95)
				_check("only two bakes", RsWire.as_int(totals.get("bakes", -1)) == 2)
				opaque_target = _applier._background._target
				get_viewport().transparent_bg = true
			12, 13:
				_check("alpha after owner change %d" % frame, image.get_pixel(0, 0).a == 0.0)
				_check("new transparent target", _applier._background._target != opaque_target)
				if frame == 12:
					sky = current
				else:
					_check("transparent hold", sky == current)
					static_background = false
					_check("switch releases immediately", _state().is_empty())
					static_background = true
			14, 15:
				_check("resumed motion %d" % frame, sky != current and _state().is_empty())
				sky = current
				if frame == 15:
					static_background = true
			16:
				_check("transparent clear", image.get_pixel(0, 0).a == 0.0)
				var alpha := image.get_pixel(270, 60).a
				_check("translucent background", alpha > 0.0 and alpha < 1.0)
				sky = current
				_check("no draw failures", RsWire.as_int(background.get("failedDraws", -1)) == 0)
				get_viewport().msaa_2d = Viewport.MSAA_2X
				_check("apply with MSAA", not _applier.apply_state(_cache).has("error"))
				_check("MSAA releases hold", _state().is_empty())
				_check("MSAA drops target", not _applier._background._target.is_valid())
				await RenderingServer.frame_post_draw
				_picture("msaa-live")
				get_viewport().msaa_2d = Viewport.MSAA_DISABLED
				_check("apply after MSAA", not _applier.apply_state(_cache).has("error"))
				_check("fresh draw after MSAA", _state() == "pending")
				await RenderingServer.frame_post_draw
				_check("held after MSAA", _state() == "baked" and _applier._background._target.is_valid())
			17:
				_check("second hold", current == sky)
				# Resize without another apply. The old image must disappear immediately.
				get_window().size = Vector2i(512, 320)
				await RenderingServer.frame_post_draw
				var resized := _picture("resized")
				_check("owner resized", resized.get_size() == Vector2i(512, 320))
				_check("resize releases hold", _state().is_empty())
				_check("resize drops target", not _applier._background._target.is_valid())
				# The live left edge has advanced from x=244 to x=259.
				_check("live position after resize", image.get_pixel(250, 60).a > 0.0
					and resized.get_pixel(250, 60).a == 0.0 and resized.get_pixel(270, 60).a > 0.0)
			19:
				_check("gone", _state().is_empty() and image.get_pixel(400, 80) == image.get_pixel(0, 0))
				_check("only MSAA refused", RsWire.as_int(background.get("failedDraws", -1)) == 1)
		checked.append(frame)
		_busy = false

	func _finish() -> void:
		_check("fixture checkpoints: %s" % str(checked), checked == FRAMES)
		if failures:
			_quit(1)
			return
		print("[static-background] passed ", RenderingServer.get_current_rendering_method())
		super()


func _initialize() -> void:
	var probe := View.new()
	probe.check_hello()
	var view := View.new()
	view.failures = probe.failures
	probe.free()
	# This session has no canvas2d grant and both host snap flags are off.
	root.snap_2d_transforms_to_pixel = true
	view.static_background = false
	root.add_child.call_deferred(view)
