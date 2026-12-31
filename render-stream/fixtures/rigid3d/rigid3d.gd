extends Node3D
## The runner stages adapter.gd alongside this project. The scene changes only
## in collision callbacks and the explicitly requested prelude/refusal controls.

const Adapter = preload("res://adapter.gd")
const VIEW_SIZE: Vector2i = Vector2i(640, 360)
const CLICK_POINTS: Array[Vector2] = [Vector2(320, 180), Vector2(320, 180), Vector2(340, 180)]
const MAX_SAMPLES: int = 64
const WATCHDOG_US: int = 300_000_000
# The first source's default reference-injector pointer device.
const LOCAL_DEVICE: int = 64

var _root: Window
var _capture: Object
var _adapter: Adapter
var _camera: Camera3D
var _front: MeshInstance3D
var _rear: MeshInstance3D
var _hud: ColorRect
var _track: Node
var _journal: FileAccess
var _host_dir: String
var _control_dir: String
var _started_us: int
var _ordinal: int = 0
var _version: int = 0
var _step: int = 0
var _pose: Array[float] = [0.0, 0.0, 0.0, 0.0, 0.0, 0.0]
var _prelude: bool = false
var _local_input: bool = false
var _rigid3d: bool = false
var _armed: bool = false
var _finishing: bool = false
var _failed: bool = false
var _prelude_scheduled: bool = false
var _samples: Dictionary = {}
var _selected_version: int = 0
var _draw_version: int = 0
var _last_png_version: int = 0
var _messages: Dictionary = {}
var _received: Dictionary = {}
var _left_down: bool = false
var _press_count: int = 0
var _pending_closures: int = 0
var _local_next: int = 0
var _local_active: bool = false
var _controls_seen: Dictionary = {}
var _invalid: String = ""
var _restored: bool = false
var _saved_mesh: Mesh
var _saved_hud: Color
var _undrawn: String = ""
var _drawing: bool = true


func _ready() -> void:
	_started_us = Time.get_ticks_usec()
	_root = get_tree().root
	_start.call_deferred()


func _start() -> void:
	if not _parse_arguments():
		_fail("invalid host arguments", 2)
		return
	_host_dir = OS.get_environment("RS_RIGID3D_HOST_DIR")
	_control_dir = OS.get_environment("RS_RIGID3D_CONTROL_DIR")
	if not _host_dir.begins_with("/") or not _control_dir.begins_with("/"):
		_fail("absolute host and control directories required")
		return
	if (DirAccess.make_dir_recursive_absolute(_host_dir) != OK
			or DirAccess.make_dir_recursive_absolute(_control_dir) != OK):
		_fail("cannot create host or control directory")
		return
	_journal = FileAccess.open(_host_dir.path_join("host.jsonl"), FileAccess.WRITE)
	if _journal == null:
		_fail("cannot open host journal")
		return
	if not Engine.has_singleton("RenderStreamCapture"):
		_fail("capture singleton missing")
		return
	_capture = Engine.get_singleton("RenderStreamCapture")
	_rigid3d = OS.has_environment("GRC_RIGID3D")
	var state: Dictionary = _capture.call("state")
	var supports_parameters: bool = bool(state.get("supports_parameters_only", false))
	var has_sample: bool = _capture.has_signal("capture_sample")
	var has_selected: bool = _capture.has_signal("capture_selected")
	var has_refused: bool = _capture.has_signal("capture_refused")
	var has_view: bool = _capture.has_method("set_rigid3d_view")
	var version_info: Dictionary = Engine.get_version_info()
	_write("start", {
		"binary_version": str(version_info.get("string", "")),
		"pose": _pose,
		"options": {"prelude": _prelude, "local_input": _local_input},
		"supports_parameters_only": supports_parameters,
		"capture_sample": has_sample,
		"capture_selected": has_selected,
		"capture_refused": has_refused,
		"set_rigid3d_view": has_view,
	})
	if not supports_parameters:
		_fail("parametersOnly unsupported")
		return
	if _rigid3d:
		if OS.get_environment("GRC_RIGID3D") != "1" or not (has_sample and has_selected and has_refused and has_view):
			_fail("rigid3d capabilities missing")
			return
		_adapter = Adapter.new(_capture)
		_capture.connect("capture_sample", _on_sample)
		_capture.connect("capture_selected", _on_selected)
		_capture.connect("capture_refused", _on_refused)
	elif has_refused or has_view:
		_fail("rigid3d API exposed without opt-in")
		return

	# This observes the built-in receiver as it enters the root. The injector
	# has already connected its own message handler, so received can come first.
	_root.child_entered_tree.connect(_on_root_child)
	var existing: Node = _root.get_node_or_null("RsTrackInputInjector")
	if existing != null:
		_on_root_child(existing)
	_capture.connect("armed", _on_armed)
	_capture.connect("disarmed", _on_disarmed)
	_capture.connect("arm_failed", _on_arm_failed)
	RenderingServer.frame_pre_draw.connect(_on_pre_draw)
	RenderingServer.frame_post_draw.connect(_on_post_draw)
	Input.mouse_mode = Input.MOUSE_MODE_VISIBLE
	# With embedded subwindows the root's mouse-over processing uses the
	# coordinates of the input event, including a reference-injected move.
	_root.gui_embed_subwindows = true
	_root.physics_object_picking = true
	var result: int = _capture.call("arm", {
		"GRC_SHADER_POLICY": "parametersOnly",
		"GRC_CAPTURE_FRAMES": "1",
	})
	if result != OK:
		_fail("arm returned %d" % result)


func _parse_arguments() -> bool:
	var pose_seen: bool = false
	for arg in OS.get_cmdline_user_args():
		if arg == "--prelude" and not _prelude:
			_prelude = true
		elif arg == "--local-input" and not _local_input:
			_local_input = true
		elif arg in ["--undrawn=loop", "--undrawn=low-processor"] and _undrawn.is_empty():
			_undrawn = arg.trim_prefix("--undrawn=")
		elif arg.begins_with("--camera-pose=") and not pose_seen:
			pose_seen = true
			var parts: PackedStringArray = arg.trim_prefix("--camera-pose=").split(",")
			if parts.size() != 6:
				return false
			var limits: Array[float] = [8.0, 8.0, 8.0, 180.0, 89.0, 180.0]
			for i in range(parts.size()):
				if not parts[i].is_valid_float():
					return false
				var value: float = parts[i].to_float()
				if not is_finite(value) or absf(value) > limits[i]:
					return false
				_pose[i] = value
		else:
			return false
	return true


func _on_armed(info: Dictionary) -> void:
	var shader_mode: String = str(info.get("shader_mode", ""))
	var capture_frames: bool = info.get("capture_frames", false) == true
	_write("armed", {"shader_mode": shader_mode, "capture_frames": capture_frames})
	if shader_mode != "parametersOnly" or not capture_frames:
		_fail("wrong active capture policy")
		return
	_armed = true
	if _rigid3d:
		_make_scene.call_deferred()


func _on_arm_failed(_reason: String) -> void:
	_fail("capture arm failed")


func _make_scene() -> void:
	if _failed or _finishing:
		return
	_camera = Camera3D.new()
	_camera.keep_aspect = Camera3D.KEEP_HEIGHT
	_camera.set_perspective(90.0, 0.1, 20.0)
	_camera.rotation_order = EULER_ORDER_YXZ
	_set_initial_camera()
	add_child(_camera)
	_camera.make_current()
	_front = _make_quad("front", 0.5, -2.0, Color.RED)
	_rear = _make_quad("rear", 2.0, -4.0, Color.BLUE)
	_hud = ColorRect.new()
	_hud.position = Vector2(308, 148)
	_hud.size = Vector2(24, 12)
	_hud.mouse_filter = Control.MOUSE_FILTER_IGNORE
	_hud.color = Color.GREEN
	add_child(_hud)
	if _prelude:
		_step = -1
		_camera.position = Vector3(-0.5, 0.0, 0.0)
		_camera.rotation = Vector3.ZERO
		_hud.color = Color.CYAN
	var registered: bool = _record_state("prelude" if _prelude else "initial", _register())
	if not registered:
		_fail("initial registration refused")


func _set_initial_camera() -> void:
	_camera.position = Vector3(_pose[0], _pose[1], _pose[2])
	# Godot YXZ Euler order: the argument is yaw, pitch, roll.
	_camera.rotation_degrees = Vector3(_pose[4], _pose[3], _pose[5])


func _make_quad(recipient: String, half: float, z: float, color: Color) -> MeshInstance3D:
	var instance: MeshInstance3D = MeshInstance3D.new()
	instance.name = recipient
	instance.mesh = _quad(half)
	instance.position = Vector3(0.0, 0.0, z)
	var material: StandardMaterial3D = StandardMaterial3D.new()
	material.shading_mode = BaseMaterial3D.SHADING_MODE_UNSHADED
	material.albedo_color = color
	instance.material_override = material
	var area: Area3D = Area3D.new()
	area.input_ray_pickable = true
	area.input_capture_on_drag = false
	var collider: CollisionShape3D = CollisionShape3D.new()
	var box: BoxShape3D = BoxShape3D.new()
	box.size = Vector3(half * 2.0, half * 2.0, 0.01)
	collider.shape = box
	area.add_child(collider)
	instance.add_child(area)
	area.input_event.connect(_on_pick.bind(recipient))
	add_child(instance)
	return instance


func _quad(half: float, invalid: bool = false) -> ArrayMesh:
	var arrays: Array = []
	arrays.resize(Mesh.ARRAY_MAX)
	# Godot's clockwise front-face convention, facing +Z.
	arrays[Mesh.ARRAY_VERTEX] = PackedVector3Array([
		Vector3(-half, half, 0.0), Vector3(half, half, 0.0),
		Vector3(half, -half, 0.0), Vector3(-half, -half, 1.0 if invalid else 0.0),
	])
	arrays[Mesh.ARRAY_INDEX] = PackedInt32Array([0, 1, 2, 0, 2, 3])
	var mesh: ArrayMesh = ArrayMesh.new()
	mesh.add_surface_from_arrays(Mesh.PRIMITIVE_TRIANGLES, arrays)
	return mesh


func _register() -> bool:
	var meshes: Array[MeshInstance3D] = []
	if is_instance_valid(_front):
		meshes.append(_front)
	meshes.append(_rear)
	return _adapter.register_view(_camera, meshes)


func _on_pick(_event_camera: Node, event: InputEvent, _point: Vector3,
		_normal: Vector3, _shape: int, recipient: String) -> void:
	var button: InputEventMouseButton = event as InputEventMouseButton
	if button == null:
		# The engine also produces passive hover events for Area3D.
		return
	var transition: Variant = "none"
	var accepted: bool = true
	if button.pressed and button.button_index == MOUSE_BUTTON_LEFT and _invalid.is_empty() and not _finishing:
		if recipient == "front" and _step == 0:
			_front.position.x += 0.75
			_hud.color = Color.YELLOW
			_step = 1
			accepted = _record_state("pick", _adapter.notify_changed())
			transition = _version
		elif recipient == "rear" and _step == 1:
			_camera.position.x += 0.5
			_step = 2
			accepted = _record_state("pick", _adapter.notify_changed())
			transition = _version
		elif recipient == "front" and _step == 2:
			# Remove both the mesh and its collider now. Destruction itself is
			# deferred by Godot because the Area3D is emitting this signal.
			remove_child(_front)
			_front.queue_free()
			_front = null
			_hud.color = Color.WHITE
			_step = 3
			accepted = _record_state("pick", _register())
			transition = _version
	_write("pick", {
		"recipient": recipient, "position": _point2(button.position),
		"button": int(button.button_index), "pressed": button.pressed,
		"transition": transition,
	})
	if not accepted:
		_fail("pick registration refused")


func _record_state(cause: String, adapter_result: Variant = null) -> bool:
	_version += 1
	var row: Dictionary = _world()
	row.merge({"version": _version, "cause": cause})
	if adapter_result != null:
		row["adapter_result"] = adapter_result
		if not adapter_result:
			row["reason"] = _adapter.last_refusal
	_write("state", row)
	return adapter_result == true


func _world() -> Dictionary:
	# Read directly from the nodes every time, including within capture_sample.
	var color: Color = _hud.color
	return {
		"camera": _node_pose(_camera),
		"front": _node_pose(_front),
		"rear": _node_pose(_rear),
		"front_mesh": _node_mesh(_front),
		"rear_mesh": _node_mesh(_rear),
		"hud": [color.r8, color.g8, color.b8, color.a8],
	}


func _node_mesh(node: MeshInstance3D) -> Variant:
	if not is_instance_valid(node) or not node.is_inside_tree():
		return null
	var mesh: ArrayMesh = node.mesh as ArrayMesh
	if mesh == null:
		return null
	var count: int = mesh.get_surface_count()
	var geometry: Dictionary = {"surface_count": count}
	if count != 1:
		return geometry
	var arrays: Array = mesh.surface_get_arrays(0)
	var vertices: Array = []
	for vertex in arrays[Mesh.ARRAY_VERTEX]:
		vertices.append(_vec3(vertex))
	geometry["primitive"] = int(mesh.surface_get_primitive_type(0))
	geometry["vertices"] = vertices
	geometry["indices"] = Array(arrays[Mesh.ARRAY_INDEX])
	return geometry


func _node_pose(node: Node3D) -> Variant:
	if not is_instance_valid(node) or not node.is_inside_tree():
		return null
	var transform: Transform3D = node.global_transform
	return [_vec3(transform.basis.x), _vec3(transform.basis.y),
		_vec3(transform.basis.z), _vec3(transform.origin)]


func _vec3(vector: Vector3) -> Array[float]:
	return [vector.x, vector.y, vector.z]


func _point2(vector: Vector2) -> Array[float]:
	return [vector.x, vector.y]


func _sample_key(info: Dictionary) -> String:
	return "%s:%d" % [info["session_id"], info["frame"]]


func _on_sample(info: Dictionary) -> void:
	if _version == 0:
		_fail("capture sampled before registration")
		return
	var key: String = _sample_key(info)
	var row: Dictionary = _world()
	row.merge({"session_id": info["session_id"], "frame": info["frame"], "version": _version})
	_write("sample", row)
	if not _samples.has(key) and _samples.size() >= MAX_SAMPLES:
		var oldest_key: String = str(_samples.keys()[0])
		var oldest: Dictionary = _samples[oldest_key]
		_samples.erase(oldest_key)
		if not oldest["selected"]:
			_write("sample_dropped", {
				"session_id": oldest["session_id"], "frame": oldest["frame"],
				"version": oldest["version"],
			})
	_samples[key] = {"session_id": info["session_id"], "frame": info["frame"],
		"version": _version, "selected": false}
	# Registration is forbidden inside capture_sample; the prelude transition
	# runs after this synchronous observation has returned.
	if _step == -1 and not _prelude_scheduled:
		_prelude_scheduled = true
		_finish_prelude.call_deferred()


func _finish_prelude() -> void:
	if _finishing or _failed:
		return
	# Preserve a post-draw picture of the labeled prelude if capture sampled it
	# before the first rendered frame of that version.
	if _last_png_version < _version:
		await RenderingServer.frame_post_draw
		_finish_prelude.call_deferred()
		return
	_set_initial_camera()
	_hud.color = Color.GREEN
	_step = 0
	if not _record_state("initial", _adapter.notify_changed()):
		_fail("prelude exit registration refused")


func _on_selected(info: Dictionary) -> void:
	var row: Dictionary = {
		"session_id": info["session_id"], "frame": info["frame"],
		"connection": info["connection"], "stream_id": info["stream_id"], "seq": info["seq"],
	}
	var key: String = _sample_key(info)
	if _samples.has(key):
		var sample: Dictionary = _samples[key]
		row["version"] = sample["version"]
		sample["selected"] = true
		_selected_version = maxi(_selected_version, int(sample["version"]))
	else:
		row["reason"] = "sample not retained"
	_write("selected", row)


func _on_refused(info: Dictionary) -> void:
	var row: Dictionary = _world()
	row.merge({"session_id": info["session_id"], "frame": info["frame"],
		"reason": info["reason"], "adapter_reason": _adapter.last_refusal})
	_write("refused", row)


func _on_pre_draw() -> void:
	_draw_version = _version


func _on_post_draw() -> void:
	if _draw_version <= _last_png_version or _failed:
		return
	var image: Image = _root.get_texture().get_image()
	if image == null or image.get_size() != VIEW_SIZE:
		_fail("host readback has wrong size")
		return
	image.convert(Image.FORMAT_RGBA8)
	var filename: String = "host-%04d.png" % _draw_version
	var result: Error = image.save_png(_host_dir.path_join(filename))
	if result != OK:
		_fail("host PNG save returned %d" % result)
		return
	_last_png_version = _draw_version
	_write("png", {"version": _draw_version, "frame": Engine.get_process_frames(), "path": filename})
	if not _undrawn.is_empty() and _drawing:
		_drawing = false
		_stop_drawing.call_deferred()


# The host keeps running and its window keeps the first picture. Players join after this row.
func _stop_drawing() -> void:
	if _undrawn == "loop":
		RenderingServer.render_loop_enabled = false
	else:
		OS.low_processor_usage_mode = true
	for i in range(10):
		await get_tree().process_frame
	_write("undrawn", {"drawn": Engine.get_frames_drawn()})


func _advance() -> void:
	_front.position.x += 0.75
	_hud.color = Color.YELLOW
	_step = 1
	if not _record_state("advance", _adapter.notify_changed()):
		_fail("advance registration refused")


func _on_root_child(node: Node) -> void:
	if node.name != "RsTrackInputInjector" or node == _track:
		return
	_track = node
	_track.connect("opened", _on_track_opened)
	_track.connect("message", _on_track_message)
	_track.connect("received", _on_track_received)
	_track.connect("closed", _on_track_closed)


func _on_track_opened(source: int, _info: Dictionary) -> void:
	_write("track_opened", {"source": source})


func _on_track_message(source: int, message: String) -> void:
	var ordinal: int = int(_messages.get(source, 0)) + 1
	_messages[source] = ordinal
	var row: Dictionary = {"source": source, "source_ordinal": ordinal}
	var parsed: Variant = JSON.parse_string(message)
	if parsed is Dictionary:
		var payload: Dictionary = parsed
		for field in ["epoch", "seq"]:
			var value: Variant = payload.get(field)
			if (value is int or value is float) and is_finite(float(value)) and float(value) == floorf(float(value)):
				row[field] = int(value)
		var kind: String = _message_kind(payload)
		if not kind.is_empty():
			row["kind"] = kind
	# Keep identities and the event classification, never the payload itself.
	_write("track_message", row)


func _message_kind(payload: Dictionary) -> String:
	var message_type: Variant = payload.get("type")
	if message_type == "hello" or message_type == "bye":
		return str(message_type)
	var records: Variant = payload.get("events")
	if message_type != "events" or not records is Array:
		return ""
	var events: Array = records
	if events.size() != 1 or not events[0] is Dictionary:
		return ""
	var record: Dictionary = events[0]
	if record.get("event") == "mouse_motion":
		return "move"
	if record.get("event") == "mouse_button" and record.get("pressed") is bool:
		return "down" if record["pressed"] else "up"
	return ""


func _on_track_received(source: int, bytes: int, result: String) -> void:
	var ordinal: int = int(_received.get(source, 0)) + 1
	_received[source] = ordinal
	_write("track_received", {"source": source, "source_ordinal": ordinal, "bytes": bytes, "result": result})


func _on_track_closed(source: int, _code: int, reason: String) -> void:
	_write("track_closed", {"source": source, "reason": reason})


func _input(event: InputEvent) -> void:
	if _version == 0:
		return
	var motion: InputEventMouseMotion = event as InputEventMouseMotion
	if motion != null:
		_write("ingress", {"kind": "move", "position": _point2(motion.position),
			"button": 0, "pressed": false})
		return
	var button: InputEventMouseButton = event as InputEventMouseButton
	if button == null:
		return
	_write("ingress", {"kind": "down" if button.pressed else "up",
		"position": _point2(button.position), "button": int(button.button_index), "pressed": button.pressed})
	if button.button_index != MOUSE_BUTTON_LEFT:
		return
	if button.pressed:
		_left_down = true
		_press_count += 1
	else:
		var release_seen: bool = _left_down
		_left_down = false
		_pending_closures += 1
		# Do not flush recursively from within an Input event dispatch.
		_begin_barrier.call_deferred("closed", release_seen, _press_count)


func _neutral() -> bool:
	return not _left_down and Input.get_mouse_button_mask() == 0


func _begin_barrier(event_name: String, release_seen: bool, press_count: int) -> void:
	Input.flush_buffered_events()
	var neutral: bool = _neutral()
	var flush_frame: int = Engine.get_physics_frames()
	# SceneTree.physics_frame is emitted BEFORE physics picking. After a
	# subsequent physics_frame, process_frame therefore proves that picking,
	# the transform-notification flush and the physics step have completed.
	await get_tree().physics_frame
	while Engine.get_physics_frames() <= flush_frame:
		await get_tree().physics_frame
	await get_tree().process_frame
	_after_barrier_physics.call_deferred(event_name, release_seen, neutral, press_count)


func _after_barrier_physics(event_name: String, release_seen: bool, neutral: bool, press_count: int) -> void:
	await RenderingServer.frame_post_draw
	neutral = neutral and _neutral() and _press_count == press_count
	var ok: bool = neutral and (event_name != "closed" or release_seen)
	var row: Dictionary = {"neutral": neutral, "flushed": true, "deferred": true, "post_draw": true, "ok": ok}
	if event_name == "closed":
		row["release_seen"] = release_seen
		_pending_closures -= 1
		if _local_input and ok:
			_local_active = false
	_write(event_name, row)


func _drive_local(point: Vector2) -> void:
	# Construct fresh events just as the reference injector does. The ordinary
	# window input path updates mouse-over from their viewport positions.
	var motion: InputEventMouseMotion = InputEventMouseMotion.new()
	motion.device = LOCAL_DEVICE
	motion.position = point
	motion.global_position = point
	motion.velocity = Input.get_last_mouse_velocity()
	if "screen_velocity" in motion and Input.has_method("get_last_mouse_screen_velocity"):
		motion.set("screen_velocity", Input.call("get_last_mouse_screen_velocity"))
	Input.parse_input_event(motion)
	await get_tree().process_frame
	_local_button(point, true)
	await get_tree().process_frame
	_local_button(point, false)


func _local_button(point: Vector2, pressed: bool) -> void:
	var button: InputEventMouseButton = InputEventMouseButton.new()
	button.device = LOCAL_DEVICE
	button.position = point
	button.global_position = point
	button.button_index = MOUSE_BUTTON_LEFT
	button.pressed = pressed
	button.button_mask = MOUSE_BUTTON_MASK_LEFT if pressed else (0 as MouseButtonMask)
	Input.parse_input_event(button)


func _process(_delta: float) -> void:
	if _failed:
		return
	if Time.get_ticks_usec() - _started_us >= WATCHDOG_US:
		_fail("five minute watchdog", 3)
		return
	if not _armed or _finishing:
		return
	if _take_control("finish"):
		_finish()
		return
	if _version == 0:
		return
	if _take_control("advance"):
		_write("undrawn", {"drawn": Engine.get_frames_drawn()})
		_advance()
	if _take_control("draw"):
		_write("undrawn", {"drawn": Engine.get_frames_drawn()})
		RenderingServer.render_loop_enabled = true
	if _take_control("invalidate-camera"):
		_invalidate("camera")
	if _take_control("invalidate-geometry"):
		_invalidate("geometry")
	if _take_control("restore"):
		_restore()
	if _take_control("register"):
		_reregister()
	if _take_control("barrier"):
		_begin_barrier.call_deferred("drained", false, _press_count)
	if (_local_input and not _local_active and _pending_closures == 0
			and _local_next < CLICK_POINTS.size() and _step == _local_next
			and _selected_version == _version and _last_png_version == _version and _neutral()):
		_local_active = true
		var point: Vector2 = CLICK_POINTS[_local_next]
		_local_next += 1
		_drive_local(point)


func _take_control(command: String) -> bool:
	if _controls_seen.has(command) or not FileAccess.file_exists(_control_dir.path_join(command)):
		return false
	_controls_seen[command] = true
	return true


func _invalidate(kind: String) -> void:
	if not _invalid.is_empty() or _front == null:
		_fail("invalid control order")
		return
	_invalid = kind
	_restored = false
	_saved_hud = _hud.color
	if kind == "camera":
		remove_child(_camera)
	else:
		_saved_mesh = _front.mesh
		_front.mesh = _quad(0.5, true)
	_hud.color = Color.MAGENTA
	if _record_state("invalidate-" + kind, _adapter.notify_changed()):
		_fail("invalid registration accepted")


func _restore() -> void:
	if _invalid.is_empty() or _restored:
		_fail("invalid restore order")
		return
	if _invalid == "camera":
		add_child(_camera)
		_camera.make_current()
	else:
		_front.mesh = _saved_mesh
		_saved_mesh = null
	_restored = true
	# Restoration alone does not notify the adapter or restore the HUD.
	_record_state("restore")


func _reregister() -> void:
	if not _restored:
		_fail("registration before restore")
		return
	_hud.color = _saved_hud
	_invalid = ""
	_restored = false
	if not _record_state("register", _register()):
		_fail("fresh registration refused")


func _finish() -> void:
	_finishing = true
	var result: int = _capture.call("disarm", {"linger_ms": 3000})
	if result != OK:
		_fail("disarm returned %d" % result)


func _on_disarmed(_info: Dictionary) -> void:
	if not _finishing:
		_fail("unexpected disarm")
		return
	_write("end", {"reason": "disarmed"})
	get_tree().quit()


func _exit_tree() -> void:
	# A run may finish while the camera is deliberately detached.
	if _invalid == "camera" and not _restored and is_instance_valid(_camera):
		_camera.free()


func _write(event_name: String, details: Dictionary) -> void:
	if _journal == null:
		return
	_ordinal += 1
	details.merge({
		"event": event_name, "ordinal": _ordinal, "process_frame": Engine.get_process_frames(),
		"physics_frame": Engine.get_physics_frames(), "us": Time.get_ticks_usec(),
	})
	_journal.store_line(JSON.stringify(details))
	_journal.flush()


func _fail(reason: String, code: int = 1) -> void:
	if _failed:
		return
	_failed = true
	_write("error", {"reason": reason})
	printerr("rigid3d host: ", reason)
	get_tree().quit(code)
