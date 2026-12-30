extends SceneTree
## Replay gate8-pt. Pause record delivery for each pair so only the renderer advances.

class View extends "res://receiver.gd":
	# A_BOX, the variable-rate B cell, C_RING and D_ONESHOT in the 640x360 viewport.
	const BOX := Rect2i(0, 0, 210, 120)
	const VARIABLE := Rect2i(230, 0, 175, 120)
	const RING := Rect2i(430, 0, 210, 120)
	const BURST := Rect2i(0, 120, 210, 120)
	const FRAMES := [4, 5, 6, 19, 20, 21, 22, 23, 40]
	var checked: Array[int] = []
	var failures: int = 0

	func _check(label: String, ok: bool) -> void:
		if not ok:
			printerr("[static-particles] failed: ", label)
			failures += 1

	func _picture(label: String, area: Rect2i, visible: bool = true) -> PackedByteArray:
		var image: Image = get_viewport().get_texture().get_image()
		var path: String = _shot_dir.path_join(label + ".png")
		_check(label + " save", image.save_png(path) == OK)
		var background: Color = image.get_pixel(0, 0)
		var pixels: int = 0
		for y: int in range(area.position.y, area.end.y):
			for x: int in range(area.position.x, area.end.x):
				if image.get_pixel(x, y) != background:
					pixels += 1
		print("[static-particles] %s: %d foreground pixels" % [label, pixels])
		_check(label + " visibility", (pixels > 0) == visible)
		return image.get_region(area).get_data()

	func _pair(label: String, held: bool, area: Rect2i) -> void:
		# Give a freshly restarted live emitter time to populate.
		await get_tree().create_timer(0.25).timeout
		await RenderingServer.frame_post_draw
		var first: PackedByteArray = _picture(label + "-a", area)
		await get_tree().create_timer(0.5).timeout
		await RenderingServer.frame_post_draw
		var second: PackedByteArray = _picture(label + "-b", area)
		_check(label + " motion", (first == second) == held)

	func _record_transaction(meta: Dictionary, record: Dictionary, stats: Dictionary) -> void:
		super(meta, record, stats)
		var frame: int = _last_applied_frame
		if frame not in FRAMES:
			return
		_busy = true
		match frame:
			4:
				await _pair("initial-static", true, RING)
				await _pair("variable-static", true, VARIABLE)
				static_particles = false
			5:
				await _pair("variable-live", false, VARIABLE)
				await _pair("live", false, RING)
				static_particles = true
			6:
				await _pair("static-again", true, RING)
				await _pair("variable-static-again", true, VARIABLE)
			19:
				static_particles = false
			20:
				# Let the renderer consume A_BOX's two live emits before holding it.
				await RenderingServer.frame_post_draw
				static_particles = true
			21:
				# One second of lifetime at full explosiveness. Keep the captured
				# emitting flag true past that window until the next apply.
				await RenderingServer.frame_post_draw
				var burst: PackedByteArray = _picture("burst", BURST)
				await get_tree().create_timer(1.1).timeout
				await RenderingServer.frame_post_draw
				_check("held until apply", burst == _picture("before-expiry-apply", BURST))
				await _pair("box-after-emit", true, BOX)
			22:
				await RenderingServer.frame_post_draw
				_picture("expired", BURST, false)
				static_particles = false
			23:
				await _pair("box-live-again", false, BOX)
				static_particles = true
			40:
				await RenderingServer.frame_post_draw
				_picture("restarted", BURST)
		checked.append(frame)
		_busy = false

	func _finish() -> void:
		_check("fixture checkpoints: %s" % str(checked), checked == FRAMES)
		if failures:
			_quit(1)
			return
		print("[static-particles] passed ", RenderingServer.get_current_rendering_method())
		super()


func _initialize() -> void:
	var view := View.new()
	view.static_particles = true
	root.add_child.call_deferred(view)
