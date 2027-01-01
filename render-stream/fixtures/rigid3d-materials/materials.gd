extends "rigid3d.gd"
## Version 2 host: two objects, A and B, that share one plate mesh and one
## cutout texture. It is staged flat, beside version 1's rigid3d.gd and loader.gd
## and the adapter scripts, and takes its journal, samples, pictures, input
## tracks, barriers and local input from the base.
##
## The mesh, the texture and all materials are built before arming. While armed
## the scene only assigns or clears material overrides, so the texture never
## enters the 2D side of the capture.
##
## User arguments: --camera-pose=x,y,z,yaw,pitch,roll, --local-input, and
## --start-state=0|1|2|3|4|R, which builds that state before the first
## registration (for looking at a state; no leg uses it).
## Control files: finish, barrier, advance (without a click, from the present
## state to the next one, up to state 4; taken again each time the file is made
## anew) and retire (state 1 to R).

const AdapterV2 = preload("res://adapter_v2.gd")
# The click that leaves states 0 to 3: the point of the local input, and the
# object whose pick makes the change.
const STATE_CLICKS: Array[Vector2] = [
	Vector2(290, 200), Vector2(350, 145), Vector2(405, 215), Vector2(350, 145),
]
const STATE_RECIPIENTS: Array[String] = ["A", "B", "A", "B"]
# Per control, the state it leads to from each state it is allowed in.
const CONTROLS: Dictionary = {
	"advance": {"0": "1", "1": "2", "2": "3", "3": "4"},
	"retire": {"1": "R"},
}
# What each state sets: A's override (A is gone in states 3 and 4), B's override
# and the HUD color.
const STATES: Dictionary = {
	"0": {"a": "red", "b": "own", "hud": Color(0, 1, 0)},
	"1": {"a": "textured", "b": "own", "hud": Color(1, 1, 0)},
	"2": {"a": "textured", "b": "textured", "hud": Color(0, 1, 1)},
	"3": {"a": "gone", "b": "textured", "hud": Color(1, 1, 1)},
	"4": {"a": "gone", "b": "own", "hud": Color(1, 0, 1)},
	"R": {"a": "red", "b": "own", "hud": Color(1.0, 128.0 / 255.0, 0.0)},
}
const BLOCK_PIXELS: int = 16
const BLOCK_WORLD: float = 0.75
# T's RGBA8 blocks, BLOCKS[row][column] from the top left; the two holes have
# alpha 0. Bytes, so that no color conversion rounds them.
const BLOCKS: Array = [
	[[255, 128, 0, 255], [0, 255, 0, 255], [128, 0, 255, 255], [255, 255, 0, 255]],
	[[0, 128, 255, 255], [255, 0, 128, 255], [255, 0, 255, 0], [255, 255, 255, 255]],
	[[128, 255, 0, 255], [255, 0, 255, 255], [0, 255, 128, 255], [192, 192, 192, 255]],
	[[255, 0, 255, 0], [0, 0, 255, 255], [255, 64, 64, 255], [64, 64, 255, 255]],
]
const HOLES: Array[Vector2i] = [Vector2i(2, 1), Vector2i(0, 3)]

var _plate: ArrayMesh
var _texture: ImageTexture
var _own: StandardMaterial3D
var _red: StandardMaterial3D
var _textured_a: StandardMaterial3D
var _textured_b: StandardMaterial3D
var _a: MeshInstance3D
var _b: MeshInstance3D
# Per object, the colliders of its two hole blocks.
var _hole_boxes: Dictionary = {}
var _start_state: String = "0"
var _scene_state: String = "0"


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
	var rigid3d_value: String = OS.get_environment("GRC_RIGID3D")
	var hints_value: String = OS.get_environment("GRC_RESOURCE_HINTS")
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
		"options": {"local_input": _local_input},
		"start_state": _start_state,
		"grc_rigid3d": rigid3d_value,
		"grc_resource_hints": hints_value,
		"supports_parameters_only": supports_parameters,
		"capture_sample": has_sample,
		"capture_selected": has_selected,
		"capture_refused": has_refused,
		"set_rigid3d_view": has_view,
	})
	if not supports_parameters:
		_fail("parametersOnly unsupported")
		return
	if rigid3d_value not in ["2", "3"] or not (has_sample and has_selected and has_refused and has_view):
		_fail("rigid3d 2 or 3 capabilities missing")
		return
	if hints_value != "off":
		_fail("GRC_RESOURCE_HINTS must be off")
		return
	_rigid3d = true
	_adapter = AdapterV2.new(_capture)
	_capture.connect("capture_sample", _on_sample)
	_capture.connect("capture_selected", _on_selected)
	_capture.connect("capture_refused", _on_refused)

	# As in the base: the injector may enter the root at any time.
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
	_root.gui_embed_subwindows = true
	_root.physics_object_picking = true

	_build_scene()
	_write_content()
	# One whole frame passes between the last resource and the arm.
	await get_tree().process_frame
	await RenderingServer.frame_post_draw
	if _failed:
		return
	var result: int = _capture.call("arm", {
		"GRC_SHADER_POLICY": "parametersOnly",
		"GRC_CAPTURE_FRAMES": "1",
	})
	if result != OK:
		_fail("arm returned %d" % result)


func _parse_arguments() -> bool:
	var pose_seen: bool = false
	var state_seen: bool = false
	for arg: String in OS.get_cmdline_user_args():
		if arg == "--local-input" and not _local_input:
			_local_input = true
		elif arg.begins_with("--start-state=") and not state_seen:
			state_seen = true
			_start_state = arg.trim_prefix("--start-state=")
			if not STATES.has(_start_state):
				return false
		elif arg.begins_with("--camera-pose=") and not pose_seen:
			pose_seen = true
			var parts: PackedStringArray = arg.trim_prefix("--camera-pose=").split(",")
			if parts.size() != 6:
				return false
			var limits: Array[float] = [8.0, 8.0, 8.0, 180.0, 89.0, 180.0]
			for i: int in range(parts.size()):
				if not parts[i].is_valid_float():
					return false
				var value: float = parts[i].to_float()
				if not is_finite(value) or absf(value) > limits[i]:
					return false
				_pose[i] = value
		else:
			return false
	return true


# Everything the run draws. No mesh, texture or material is created or edited
# after this.
func _build_scene() -> void:
	_texture = _make_texture()
	_own = _make_flat(Color(0, 0, 1))
	_plate = _make_plate()
	_plate.surface_set_material(0, _own)
	_red = _make_flat(Color(1, 0, 0))
	_textured_a = _make_cutout(Color(1, 1, 1))
	_textured_b = _make_cutout(Color(0, 1, 1))
	# A material's server side is created at the first get_rid(), which an
	# override assignment calls. Made while armed, it would put T in a 2D table.
	_textured_a.get_rid()
	_textured_b.get_rid()

	_camera = Camera3D.new()
	_camera.keep_aspect = Camera3D.KEEP_HEIGHT
	_camera.set_perspective(90.0, 0.1, 20.0)
	_camera.rotation_order = EULER_ORDER_YXZ
	_set_initial_camera()
	add_child(_camera)
	_camera.make_current()
	_a = _make_object("A", Vector3(0.0, 0.0, -3.0))
	_b = _make_object("B", Vector3(2.0, 0.0, -5.0))
	_a.material_override = _red
	_hud = ColorRect.new()
	_hud.position = Vector2(308, 148)
	_hud.size = Vector2(24, 12)
	_hud.mouse_filter = Control.MOUSE_FILTER_IGNORE
	_hud.color = STATES["0"]["hud"]
	add_child(_hud)


func _make_texture() -> ImageTexture:
	var side: int = 4 * BLOCK_PIXELS
	var pixels: PackedByteArray = PackedByteArray()
	for y: int in range(side):
		for x: int in range(side):
			pixels.append_array(PackedByteArray(BLOCKS[y / BLOCK_PIXELS][x / BLOCK_PIXELS]))
	return ImageTexture.create_from_image(
			Image.create_from_data(side, side, false, Image.FORMAT_RGBA8, pixels))


# Two panels facing +Z, the right one 0.5 nearer; one UV square over both.
func _make_plate() -> ArrayMesh:
	var arrays: Array = []
	arrays.resize(Mesh.ARRAY_MAX)
	arrays[Mesh.ARRAY_VERTEX] = PackedVector3Array([
		Vector3(-1.5, 1.5, 0.0), Vector3(0.0, 1.5, 0.0),
		Vector3(0.0, -1.5, 0.0), Vector3(-1.5, -1.5, 0.0),
		Vector3(0.0, 1.5, 0.5), Vector3(1.5, 1.5, 0.5),
		Vector3(1.5, -1.5, 0.5), Vector3(0.0, -1.5, 0.5),
	])
	arrays[Mesh.ARRAY_TEX_UV] = PackedVector2Array([
		Vector2(0.0, 0.0), Vector2(0.5, 0.0), Vector2(0.5, 1.0), Vector2(0.0, 1.0),
		Vector2(0.5, 0.0), Vector2(1.0, 0.0), Vector2(1.0, 1.0), Vector2(0.5, 1.0),
	])
	arrays[Mesh.ARRAY_INDEX] = PackedInt32Array([0, 1, 2, 0, 2, 3, 4, 5, 6, 4, 6, 7])
	var mesh: ArrayMesh = ArrayMesh.new()
	mesh.add_surface_from_arrays(Mesh.PRIMITIVE_TRIANGLES, arrays)
	return mesh


func _make_flat(color: Color) -> StandardMaterial3D:
	var material: StandardMaterial3D = StandardMaterial3D.new()
	material.shading_mode = BaseMaterial3D.SHADING_MODE_UNSHADED
	material.albedo_color = color
	return material


func _make_cutout(color: Color) -> StandardMaterial3D:
	var material: StandardMaterial3D = _make_flat(color)
	material.transparency = BaseMaterial3D.TRANSPARENCY_ALPHA_SCISSOR
	material.alpha_scissor_threshold = 0.5
	material.albedo_texture = _texture
	material.texture_filter = BaseMaterial3D.TEXTURE_FILTER_NEAREST
	material.texture_repeat = false
	return material


# One pick box per block of the plate, following its step.
func _make_object(recipient: String, origin: Vector3) -> MeshInstance3D:
	var instance: MeshInstance3D = MeshInstance3D.new()
	instance.name = recipient
	instance.mesh = _plate
	instance.position = origin
	var holes: Array[CollisionShape3D] = []
	for block_row: int in range(4):
		for column: int in range(4):
			var area: Area3D = Area3D.new()
			area.input_ray_pickable = true
			area.input_capture_on_drag = false
			area.position = Vector3(-1.5 + (column + 0.5) * BLOCK_WORLD,
					1.5 - (block_row + 0.5) * BLOCK_WORLD, 0.0 if column < 2 else 0.5)
			var collider: CollisionShape3D = CollisionShape3D.new()
			var box: BoxShape3D = BoxShape3D.new()
			box.size = Vector3(BLOCK_WORLD, BLOCK_WORLD, 0.01)
			collider.shape = box
			area.add_child(collider)
			instance.add_child(area)
			area.input_event.connect(_on_block_pick.bind(recipient, column, block_row))
			if Vector2i(column, block_row) in HOLES:
				holes.append(collider)
	_hole_boxes[recipient] = holes
	add_child(instance)
	return instance


# The content that never changes, read back from the resources.
func _write_content() -> void:
	var arrays: Array = _plate.surface_get_arrays(0)
	var vertices: Array = []
	for vertex: Vector3 in arrays[Mesh.ARRAY_VERTEX]:
		vertices.append(_vec3(vertex))
	var uvs: Array = []
	for uv: Vector2 in arrays[Mesh.ARRAY_TEX_UV]:
		uvs.append(_point2(uv))
	var image: Image = _texture.get_image()
	if image == null or image.get_format() != Image.FORMAT_RGBA8:
		_fail("texture readback is not RGBA8")
		return
	var hashing: HashingContext = HashingContext.new()
	hashing.start(HashingContext.HASH_SHA256)
	hashing.update(image.get_data())
	# Instance ids are strings: they do not fit a JSON number exactly.
	_write("content", {
		"vertices": vertices,
		"uvs": uvs,
		"indices": Array(arrays[Mesh.ARRAY_INDEX]),
		"texture_size": [image.get_width(), image.get_height()],
		"texture_sha256": hashing.finish().hex_encode(),
		"mesh_id": str(_plate.get_instance_id()),
		"texture_id": str(_texture.get_instance_id()),
		"material_ids": {
			"own": str(_own.get_instance_id()),
			"red": str(_red.get_instance_id()),
			"textured_a": str(_textured_a.get_instance_id()),
			"textured_b": str(_textured_b.get_instance_id()),
		},
	})


# Called by the base once armed: the first registration.
func _make_scene() -> void:
	if _failed or _finishing:
		return
	_apply_state(_start_state)
	if not _record_state("initial", _register()):
		_fail("initial registration refused")


# The host's changes of one state. No adapter call.
func _apply_state(target: String) -> void:
	var settings: Dictionary = STATES[target]
	if settings["a"] == "gone":
		if _a != null:
			# Destruction is deferred: A's Area3D may be emitting the pick.
			remove_child(_a)
			_a.queue_free()
			_a = null
	else:
		_set_material(_a, "A", _red if settings["a"] == "red" else _textured_a)
	_set_material(_b, "B", _textured_b if settings["b"] == "textured" else null)
	_hud.color = settings["hud"]
	_scene_state = target


# A textured object's holes are not pickable.
func _set_material(instance: MeshInstance3D, recipient: String, override: Material) -> void:
	instance.material_override = override
	var textured: bool = override != null and (override == _textured_a or override == _textured_b)
	for collider: CollisionShape3D in _hole_boxes[recipient]:
		collider.disabled = textured


func _register() -> bool:
	var objects: Array[MeshInstance3D] = []
	if _a != null:
		objects.append(_a)
	objects.append(_b)
	return _adapter.register_view(_camera, objects)


# A change while armed, told to the adapter in the same callback.
func _change_to(target: String, cause: String) -> bool:
	var had_a: bool = _a != null
	_apply_state(target)
	# Taking an object out means registering the shorter list.
	var taken: bool = _register() if had_a and _a == null else _adapter.notify_changed()
	return _record_state(cause, taken)


func _on_block_pick(_event_camera: Node, event: InputEvent, _point: Vector3,
		_normal: Vector3, _shape: int, recipient: String, column: int, block_row: int) -> void:
	var button: InputEventMouseButton = event as InputEventMouseButton
	if button == null:
		return
	var transition: Variant = "none"
	var accepted: bool = true
	if button.pressed and button.button_index == MOUSE_BUTTON_LEFT and not _finishing:
		var click: int = _next_click()
		if click >= 0 and STATE_RECIPIENTS[click] == recipient:
			accepted = _change_to(str(click + 1), "pick")
			transition = _version
	_write("pick", {
		"recipient": recipient, "column": column, "row": block_row,
		"position": _point2(button.position),
		"button": int(button.button_index), "pressed": button.pressed,
		"transition": transition,
	})
	if not accepted:
		_fail("pick registration refused")


# The index of the click that leaves the current state, or -1 in states 4 and R.
func _next_click() -> int:
	if not _scene_state.is_valid_int() or _scene_state.to_int() >= STATE_CLICKS.size():
		return -1
	return _scene_state.to_int()


func _world() -> Dictionary:
	# Read directly from the nodes every time, including within capture_sample.
	var color: Color = _hud.color
	return {
		"scene_state": _scene_state,
		"camera": _node_pose(_camera),
		"a": _object_row(_a, "A"),
		"b": _object_row(_b, "B"),
		"hud": [color.r8, color.g8, color.b8, color.a8],
	}


func _object_row(instance: MeshInstance3D, recipient: String) -> Variant:
	if not is_instance_valid(instance) or not instance.is_inside_tree():
		return null
	var mesh: ArrayMesh = instance.mesh as ArrayMesh
	var material: StandardMaterial3D = instance.material_override as StandardMaterial3D
	var source: String = "override"
	if instance.material_override == null:
		material = mesh.surface_get_material(0) as StandardMaterial3D
		source = "own"
	var kind: String = "other"
	var albedo: Texture2D = material.albedo_texture
	if material.shading_mode == BaseMaterial3D.SHADING_MODE_UNSHADED:
		if material.transparency == BaseMaterial3D.TRANSPARENCY_DISABLED and albedo == null:
			kind = "flat"
		elif (material.transparency == BaseMaterial3D.TRANSPARENCY_ALPHA_SCISSOR
				and albedo is ImageTexture):
			kind = "cutout"
	var tint: Color = material.albedo_color
	var holes_pickable: bool = true
	for collider: CollisionShape3D in _hole_boxes[recipient]:
		holes_pickable = holes_pickable and not collider.disabled
	return {
		"pose": _node_pose(instance),
		"mesh_id": str(mesh.get_instance_id()),
		"material_source": source,
		"material_id": str(material.get_instance_id()),
		"kind": kind,
		"color": [tint.r, tint.g, tint.b, tint.a],
		"texture_id": null if albedo == null else str(albedo.get_instance_id()),
		"holes_pickable": holes_pickable,
	}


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
	for command: String in CONTROLS:
		if _take_control(command):
			_run_control(command)
			if _failed:
				return
	if _take_control("barrier"):
		_begin_barrier.call_deferred("drained", false, _press_count)
	if (_local_input and not _local_active and _pending_closures == 0
			and _local_next < STATE_CLICKS.size() and _next_click() == _local_next
			and _selected_version == _version and _last_png_version == _version and _neutral()):
		_local_active = true
		var point: Vector2 = STATE_CLICKS[_local_next]
		_local_next += 1
		_drive_local(point)


# The base takes each control once. `advance` is used for every step, so it is
# taken by removing its file. The runner makes the next one only after it has
# seen a picture of the state that the last one led to.
func _take_control(command: String) -> bool:
	if command != "advance":
		return super(command)
	var path: String = _control_dir.path_join(command)
	if not FileAccess.file_exists(path):
		return false
	if DirAccess.remove_absolute(path) != OK:
		_fail("cannot take control %s" % command)
		return false
	return true


func _run_control(command: String) -> void:
	var targets: Dictionary = CONTROLS[command]
	if not targets.has(_scene_state):
		_fail("control %s in state %s" % [command, _scene_state])
		return
	if not _change_to(targets[_scene_state], command):
		_fail("%s registration refused" % command)
