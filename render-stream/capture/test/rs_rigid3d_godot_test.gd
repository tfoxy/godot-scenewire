extends SceneTree

const Adapter = preload("res://adapter.gd")
const LIMIT := 240
const WORLD_SIZE := 61 + 103 * 2
const INDICES := [0, 1, 2, 0, 2, 3]

var capture: Object
var adapter: Adapter
var camera: Camera3D
var meshes: Array[MeshInstance3D] = []
var mount: Node3D
var hud: ColorRect
var armed := {}
var refused := {}
var samples := {}
var selected := {}
var arm_failure := ""  # The settings case only.
var peer: WebSocketPeer
var stream := {}
var seq := 0


func _initialize() -> void:
	_run.call_deferred()


func _fail(reason: String) -> bool:
	printerr("rigid3d: ", reason)
	quit(1)
	return false


func _run() -> void:
	if GDExtensionManager.load_extension(OS.get_environment("GRC_EXTENSION")) != OK:
		_fail("extension load failed")
		return
	capture = Engine.get_singleton("RenderStreamCapture")
	var version := OS.get_environment("GRC_RIGID3D")
	if version == "2":
		if _refused_load("GRC_RIGID3D"):
			print("verified invalid mode stays refused")
			quit()
		return
	if version == "3" and OS.get_environment("GRC_LIVE_AUTH") != "token":
		if _refused_load("GRC_LIVE_AUTH"):
			print("verified version %s without token auth stays refused" % version)
			quit()
		return
	if (version == "3"
			and OS.get_environment("GRC_RESOURCE_INLINE_MAX_BYTES").to_int() > 0):
		if _refused_load("GRC_RESOURCE_INLINE_MAX_BYTES"):
			print("verified version %s with inline payloads stays refused" % version)
			quit()
		return
	if OS.get_environment("GRC_RIGID3D_DELAY_FRAMES") == "invalid":
		if _refused_load("GRC_RIGID3D_DELAY_FRAMES"):
			print("verified invalid delay stays refused")
			quit()
		return
	if not OS.has_environment("GRC_RIGID3D_DELAY_FRAMES") and not await _reattach():
		return
	if (not OS.has_environment("GRC_RIGID3D")
			and OS.get_environment("RIGID3D_TEST_CASE") == "settings"):
		await _settings()
		return
	if not OS.has_environment("GRC_RIGID3D"):
		if capture.has_method("set_rigid3d_view") or capture.has_signal("capture_refused"):
			_fail("rigid3d API exposed with mode off")
			return
		print("verified disabled API")
		quit()
		return

	if (not capture.has_method("set_rigid3d_view") or not capture.has_signal("capture_refused")
			or not capture.has_signal("capture_sample") or not capture.has_signal("capture_selected")
			or not capture.call("state").get("supports_parameters_only", false)):
		_fail("missing capture capabilities")
		return
	if OS.get_environment("RIGID3D_TEST_CASE") == "settings":
		await _settings()
		return
	capture.connect("armed", func(info: Dictionary): armed = info)
	capture.connect("disarmed", func(_info: Dictionary): armed = {})
	capture.connect("arm_failed", func(reason: String): _fail("arm failed: " + reason))
	if OS.has_environment("RIGID3D_TEST_CASE"):
		await _registrations(OS.get_environment("RIGID3D_TEST_CASE"))
		return
	capture.connect("capture_sample", _sample)
	capture.connect("capture_selected", func(info: Dictionary): selected = info)
	capture.connect("capture_refused", func(info: Dictionary): refused = info)
	adapter = Adapter.new(capture)
	if not await _arm():
		return
	_make_scene()
	await process_frame
	await process_frame
	var delayed := OS.has_environment("GRC_RIGID3D_DELAY_FRAMES")
	if not delayed and not await _adapter_refusals(false):
		return
	if not _register() or not await _connect_peer():
		return
	if delayed:
		if not await _delay():
			return
		adapter.teardown()
		if not await _disarm():
			return
	else:
		if not await _ordinary():
			return
	quit()


func _refused_load(setting: String) -> bool:
	var state: Dictionary = capture.call("state")
	if state.state != "refused" or not state.supports_parameters_only:
		return _fail("expected refusal at load for " + setting)
	if capture.call("detach", {}) != OK:
		return _fail("could not detach refused load")
	if (capture.call("attach", {}) == OK
			or not capture.call("state").last_refusal.contains(setting)):
		return _fail("attach lost invalid " + setting)
	if capture.call("arm", {"GRC_SHADER_POLICY": "parametersOnly", "GRC_CAPTURE_FRAMES": "1"}) == OK:
		return _fail("arm accepted invalid " + setting)
	state = capture.call("state")
	if state.state != "refused" or state.can_arm or not state.last_refusal.contains(setting):
		return _fail("arm lost invalid " + setting)
	return true


func _reattach() -> bool:
	for tick in LIMIT:
		await process_frame
		if capture.call("state").state == "standby":
			if capture.call("detach", {}) != OK or capture.call("attach", {}) != OK:
				return _fail("valid load could not reattach")
			var state: Dictionary = capture.call("state")
			if state.state != "standby" or state.attachment_state != "attached":
				return _fail("reattach did not restore standby")
			print("verified valid reattachment")
			return true
	return _fail("standby timeout before reattach")


func _arm() -> bool:
	if capture.call("arm", {"GRC_SHADER_POLICY": "parametersOnly", "GRC_CAPTURE_FRAMES": "1"}) != OK:
		return _fail("arm refused: %s" % [capture.call("state")])
	for tick in LIMIT:
		await process_frame
		if not armed.is_empty():
			if armed.get("shader_mode") != "parametersOnly" or armed.get("capture_frames") != true:
				return _fail("wrong active capture policy")
			return true
	return _fail("arm timeout")


func _disarm() -> bool:
	if capture.call("disarm", {"linger_ms": 0}) != OK:
		return _fail("disarm refused")
	for tick in LIMIT:
		await process_frame
		if armed.is_empty():
			peer.close()
			samples.clear()
			selected = {}
			refused = {}
			stream = {}
			seq = 0
			return true
	return _fail("disarm timeout")


# Version 3's stream settings are read again at every arm. RIGID3D_SETTING names the one
# changed after load: before the first arm, and between a disarm and the next arm. Version 1 and a
# stream without rigid3d arm with any change. GRC_TEXTURE_PENDING=publish is also set at load,
# which refuses nothing by itself: an arm may still set `hold`. With RIGID3D_AS_ARM_OPTION the game
# changes nothing: the value arrives as an option of the refused arm, and the next arm has none.
func _settings() -> void:
	var setting := OS.get_environment("RIGID3D_SETTING")
	var changed: String = {"GRC_LIVE_AUTH": "none", "GRC_RESOURCE_INLINE_MAX_BYTES": "1",
			"GRC_TEXTURE_PENDING": "publish"}[setting]
	var loaded := OS.get_environment(setting)
	var as_option := OS.has_environment("RIGID3D_AS_ARM_OPTION")
	var port := OS.get_environment("GRC_LIVE_LISTEN").get_slice(":", 1).to_int()
	# Methods, not lambdas. The capture is freed after this script, and a lambda
	# over a local that it still holds then corrupts the heap at exit.
	capture.connect("armed", _on_armed)
	capture.connect("disarmed", _on_disarmed)
	capture.connect("arm_failed", _on_arm_failed)
	for turn in ["first arm", "re-arm"]:
		var refused_options := {}
		if as_option:
			refused_options[setting] = changed
		else:
			OS.set_environment(setting, changed)
		if OS.get_environment("GRC_RIGID3D") == "3":
			var refusal: String = await _arm_outcome(refused_options)
			if refusal != "listen-refused" or capture.call("state").state != "standby":
				_fail("%s with %s=%s: expected a refused arm, got %s, state %s" % [
					turn, setting, changed, refusal, capture.call("state")])
				return
			if await _port_answers(port):
				_fail("%s: a port answers after a refused arm" % turn)
				return
			print("verified %s %s refused" % [setting, turn])
			if not as_option:
				OS.set_environment(setting, loaded)
		var options := {}
		if (not as_option and setting == "GRC_TEXTURE_PENDING"
				and OS.get_environment("GRC_RIGID3D") == "3"):
			options[setting] = "hold"
		var outcome: String = await _arm_outcome(options)
		if outcome != "armed" or capture.call("state").state != "armed":
			_fail("%s: expected an open stream, got %s, state %s" % [
				turn, outcome, capture.call("state")])
			return
		if not await _port_answers(port):
			_fail("%s: the armed stream's port does not answer" % turn)
			return
		print("verified %s %s armed" % [setting, turn])
		if capture.call("disarm", {"linger_ms": 0}) != OK:
			_fail("disarm refused")
			return
		var closed := false
		for tick in LIMIT:
			await process_frame
			if not armed.is_empty():
				continue
			if not await _port_answers(port):
				closed = true
				break
		if not closed:
			_fail("%s: the stream did not close at disarm" % turn)
			return
	quit()


func _on_armed(info: Dictionary) -> void:
	armed = info


func _on_disarmed(_info: Dictionary) -> void:
	armed = {}


func _on_arm_failed(reason: String) -> void:
	arm_failure = reason


# "armed", the reason the arm failed with, or "timeout".
func _arm_outcome(options := {}) -> String:
	armed = {}
	arm_failure = ""
	var arm := {"GRC_SHADER_POLICY": "parametersOnly", "GRC_CAPTURE_FRAMES": "1"}
	arm.merge(options)
	if capture.call("arm", arm) != OK:
		return "call refused: %s" % [capture.call("state")]
	for tick in LIMIT:
		await process_frame
		if not armed.is_empty():
			return "armed"
		if arm_failure != "":
			return arm_failure
	return "timeout"


func _port_answers(port: int) -> bool:
	var tcp := StreamPeerTCP.new()
	if tcp.connect_to_host("127.0.0.1", port) != OK:
		return false
	for tick in LIMIT:
		tcp.poll()
		if tcp.get_status() != StreamPeerTCP.STATUS_CONNECTING:
			break
		await process_frame
	var answers := tcp.get_status() == StreamPeerTCP.STATUS_CONNECTED
	tcp.disconnect_from_host()
	return answers


func _make_scene() -> void:
	camera = Camera3D.new()
	camera.set_perspective(90, 0.1, 20)
	camera.position = Vector3(0, 0, 4)
	root.add_child(camera)
	camera.make_current()
	mount = Node3D.new()
	mount.position = Vector3(0.25, 0.25, -0.25)
	mount.rotation.z = 0.25
	root.add_child(mount)
	for i in 2:
		var instance := MeshInstance3D.new()
		instance.mesh = _quad(i + 1)
		var material := StandardMaterial3D.new()
		material.shading_mode = BaseMaterial3D.SHADING_MODE_UNSHADED
		material.albedo_color = Color.RED if i == 0 else Color.BLUE
		instance.material_override = material
		instance.position = Vector3(i * 2 - 1, 0, -i)
		instance.rotation.z = 0.25 * i
		if i == 0:
			mount.add_child(instance)
		else:
			root.add_child(instance)
		meshes.append(instance)
	hud = ColorRect.new()
	hud.size = Vector2(24, 12)
	hud.color = Color.GREEN
	root.add_child(hud)


func _quad(width: float, invalid := false, lods := {}) -> ArrayMesh:
	var arrays := []
	arrays.resize(Mesh.ARRAY_MAX)
	arrays[Mesh.ARRAY_VERTEX] = PackedVector3Array([
		Vector3(-width, 1, 0), Vector3(width, 1, 0),
		Vector3(width, -1, 0), Vector3(-width, -1, 1 if invalid else 0),
	])
	arrays[Mesh.ARRAY_INDEX] = PackedInt32Array(INDICES)
	var mesh := ArrayMesh.new()
	mesh.add_surface_from_arrays(Mesh.PRIMITIVE_TRIANGLES, arrays, [], lods)
	return mesh


func _register() -> bool:
	if not adapter.register_view(camera, meshes):
		return _fail("registration failed: " + adapter.last_refusal)
	return true


func _reject(reason: String) -> bool:
	if adapter.register_view(camera, meshes) or adapter.last_refusal != reason:
		return _fail("expected %s, got '%s'" % [reason, adapter.last_refusal])
	return true


# Each mutation starts with a valid registration. Repeat the marked cases
# over a live connection, with credit still held by the preceding picture.
func _case(label: String, apply: Callable, restore: Callable, reason: String, live := false, swap := false) -> Dictionary:
	return {"swap": swap, "label": label, "apply": apply, "restore": restore, "reason": reason, "live": live}


func _property(target: Object, key: String, value: Variant, reason: String, live := false) -> Dictionary:
	return _case(key, target.set.bind(key, value), target.set.bind(key, target.get(key)), reason, live)


func _stale_bounds() -> ArrayMesh:
	# The dummy renderer ignores vertex-region updates. Build the same
	# mismatch directly, with legal vertices and stale surface bounds.
	var data: Array = _quad(1).get("_surfaces")
	data[0].aabb = AABB(Vector3(1000, 0, 0), Vector3.ONE)
	var result := ArrayMesh.new()
	result.set("_surfaces", data)
	return result


func _restore_camera() -> void:
	root.add_child(camera)
	camera.make_current()


func _move(node: Node3D, notifications: bool) -> void:
	node.set_notify_transform(notifications)
	node.position.x += -1 if notifications else 1


func _interpolate(subject: Node3D, enabled: bool) -> void:
	# Isolate the selected node. In the mount case the child itself is
	# explicitly off, but it still receives its parent's interpolated pose.
	# Set by name and number: Godot 4.1 has neither the properties nor the constants.
	set("physics_interpolation", false)
	for node in [camera, mount, meshes[0], meshes[1]]:
		node.set("physics_interpolation_mode", 2 if enabled else 0)  # Off or inherit.
	if enabled:
		subject.set("physics_interpolation_mode", 1)  # On.
		set("physics_interpolation", true)


# Keep the window and logical sizes at 640x360 while the drawn picture grows.
func _scale(mode: Window.ContentScaleMode) -> void:
	var scaled := mode != Window.CONTENT_SCALE_MODE_DISABLED
	root.content_scale_size = Vector2i(1280, 720) if scaled else Vector2i(640, 360)
	root.content_scale_factor = 2.0 if scaled else 1.0
	# Integer or fractional. Godot 4.1 has no such property and ignores this.
	root.set("content_scale_stretch", 1 if scaled else 0)
	root.content_scale_mode = mode


# A red override on a blue mesh. Both colors are valid on their own.
func _surface_override(target: MeshInstance3D, geometry: Material, reset_base: bool) -> void:
	var own := geometry.duplicate() as StandardMaterial3D
	own.albedo_color = Color.BLUE
	target.mesh.surface_set_material(0, own)
	target.set_surface_override_material(0, geometry)
	target.material_override = null
	if reset_base:
		target.set_base(RID())
		target.set_base(target.mesh.get_rid())


func _clear_surface_override(target: MeshInstance3D, geometry: Material) -> void:
	target.material_override = geometry
	target.set_surface_override_material(0, null)
	target.mesh.surface_set_material(0, null)


# A soft body copies its mesh on entry. Its points still match that quad here.
func _use_soft_body(ordinary: MeshInstance3D) -> void:
	var soft := SoftBody3D.new()
	soft.mesh = _quad(1)
	soft.material_override = ordinary.material_override
	mount.remove_child(ordinary)
	mount.add_child(soft)
	meshes[0] = soft


func _use_mesh(ordinary: MeshInstance3D) -> void:
	meshes[0].free()
	mount.add_child(ordinary)
	meshes[0] = ordinary


func _use_xr_camera(ordinary: Camera3D) -> void:
	camera = XRCamera3D.new()
	camera.set_perspective(ordinary.fov, ordinary.near, ordinary.far)
	camera.transform = ordinary.transform
	root.add_child(camera)
	camera.make_current()


func _use_camera(ordinary: Camera3D) -> void:
	camera.free()
	camera = ordinary
	camera.make_current()


# queue_free cannot be undone. Replace the queued node before the next frame.
func _replace_camera() -> void:
	var old := camera
	camera = old.duplicate() as Camera3D
	root.remove_child(old)
	_restore_camera()


func _replace_mesh() -> void:
	var old := meshes[0]
	meshes[0] = old.duplicate() as MeshInstance3D
	mount.remove_child(old)
	mount.add_child(meshes[0])


func _replace_mount() -> void:
	var old := mount
	mount = Node3D.new()
	root.add_child(mount)
	meshes[0].reparent(mount)
	root.remove_child(old)


func _cases(other: SubViewport, replacement: Camera3D) -> Array:
	var target := meshes[0]
	var mesh := target.mesh as ArrayMesh
	var material := target.material_override as StandardMaterial3D
	var world := root.find_world_3d()
	var lod := _quad(1, false, {0.0001: PackedInt32Array([0, 1, 2])})
	var environment := Environment.new()
	environment.background_mode = Environment.BG_COLOR
	environment.background_color = Color.GREEN
	# Godot 4.1 has no compositor and no physics interpolation in 3D, and headless it drops the
	# LODs of a mesh.
	var later := []
	if Engine.get_version_info().hex >= 0x040200:
		later = [
			_property(camera, "compositor", ClassDB.instantiate("Compositor"),
					"unsupported view environment"),
			_case("surface LOD", target.set_mesh.bind(lod), target.set_mesh.bind(mesh),
					"expected one surface without LODs"),
			_property(self, "physics_interpolation", true, "interpolated pose"),
			_case("camera interpolation", _interpolate.bind(camera, true),
					_interpolate.bind(camera, false), "interpolated pose"),
			_case("mesh interpolation", _interpolate.bind(target, true),
					_interpolate.bind(target, false), "interpolated pose"),
			_case("parent interpolation", _interpolate.bind(mount, true),
					_interpolate.bind(mount, false), "interpolated pose"),
		]
	return later + [
		_case("missing camera", root.remove_child.bind(camera), _restore_camera, "missing camera", true),
		_case("invalid geometry", target.set_mesh.bind(_quad(1, true)), target.set_mesh.bind(mesh),
				"capture refused view (31)", true),
		_case("front culling", material.set.bind("cull_mode", BaseMaterial3D.CULL_FRONT),
				material.set.bind("cull_mode", BaseMaterial3D.CULL_BACK),
				"unsupported material property: cull_mode", true),
		_property(camera, "h_offset", 0.5, "camera offset"),
		_property(target, "visible", false, "hidden mesh"),
		_case("other world", target.reparent.bind(other), target.reparent.bind(mount), "different World3D"),
		_property(camera, "cull_mask", 2, "unmatched layer"),
		_property(material, "shading_mode", BaseMaterial3D.SHADING_MODE_PER_PIXEL,
				"expected opaque unshaded StandardMaterial3D"),
		_property(material, "transparency", BaseMaterial3D.TRANSPARENCY_ALPHA,
				"unsupported material property: transparency"),
		_property(material, "albedo_texture", GradientTexture1D.new(), "textured material"),
		_property(material, "no_depth_test", true, "unsupported material property: no_depth_test"),
		_property(material, "grow", true, "unsupported material property: grow"),
		_property(material, "emission_enabled", true, "unsupported material feature"),
		_property(target, "visibility_range_end", 0.5, "unsupported geometry property: visibility_range_end"),
		_property(camera, "environment", environment, "unsupported view environment"),
		_property(camera, "attributes", CameraAttributesPractical.new(), "unsupported view environment"),
		_case("other camera", replacement.make_current, camera.make_current,
				"camera is not current in the root viewport"),

		_case("mesh base", target.set_base.bind(RID()), target.set_base.bind(mesh.get_rid()),
				"mesh base mismatch", true),
		_case("surface override", _surface_override.bind(target, material, false),
				_clear_surface_override.bind(target, material), "surface material override"),
		_case("surface override after base reset", _surface_override.bind(target, material, true),
				_clear_surface_override.bind(target, material), "surface material override"),
		_property(mesh, "custom_aabb", AABB(Vector3(1000, 0, 0), Vector3.ONE), "custom mesh bounds"),
		_property(mesh, "shadow_mesh", _quad(0.5), "alternate shadow mesh"),
		_case("stale bounds", target.set_mesh.bind(_stale_bounds()), target.set_mesh.bind(mesh),
				"mesh bounds exclude vertices"),

		_property(root, "disable_3d", true, "unsupported root rendering"),
		_property(root, "debug_draw", Viewport.DEBUG_DRAW_WIREFRAME, "unsupported root rendering"),
		_property(root, "transparent_bg", true, "unsupported root rendering"),
		_property(root, "use_xr", true, "unsupported root rendering"),
		_property(root, "size", Vector2i(800, 360), "expected 640x360 root"),
		_property(root, "content_scale_factor", 2.0, "expected 640x360 root"),
		_case("canvas_items scaling", _scale.bind(Window.CONTENT_SCALE_MODE_CANVAS_ITEMS),
				_scale.bind(Window.CONTENT_SCALE_MODE_DISABLED), "root content scaling"),
		_case("viewport scaling", _scale.bind(Window.CONTENT_SCALE_MODE_VIEWPORT),
				_scale.bind(Window.CONTENT_SCALE_MODE_DISABLED), "root content scaling"),
		_case("world environment", world.set.bind("environment", environment),
				world.set.bind("environment", null), "unsupported view environment"),
		_property(world, "fallback_environment", environment, "unsupported view environment", true),
		_property(world, "camera_attributes", CameraAttributesPractical.new(), "unsupported view environment"),

		_property(target, "visibility_parent", target.get_path_to(meshes[1]), "visibility parent"),
		_case("inherited visibility", mount.set.bind("visibility_parent", mount.get_path_to(meshes[1])),
				mount.set.bind("visibility_parent", NodePath()), "visibility parent", true),

		_case("camera notifications", _move.bind(camera, false), _move.bind(camera, true),
				"transform notifications disabled", true),
		_case("mesh notifications", _move.bind(target, false), _move.bind(target, true),
				"transform notifications disabled"),
		# These offer a subclass in place of the registered object.
		_case("SoftBody3D", _use_soft_body.bind(target), _use_mesh.bind(target),
				"expected exact MeshInstance3D", true, true),
		_case("XRCamera3D", _use_xr_camera.bind(camera), _use_camera.bind(camera),
				"expected exact Camera3D", true, true),
		# Last because restoration replaces the objects bound above.
		_case("queued camera", camera.queue_free, _replace_camera, "queued for deletion"),
		_case("queued mesh", target.queue_free, _replace_mesh, "queued for deletion"),
		_case("queued parent", mount.queue_free, _replace_mount, "queued for deletion"),
	]


func _adapter_refusals(live: bool) -> bool:
	var other := SubViewport.new()
	var replacement := Camera3D.new()
	if not live:
		other.own_world_3d = true
		root.add_child(other)
		root.add_child(replacement)
	var cases := _cases(other, replacement)
	for row in cases:
		if live and not row.live:
			continue
		if not live and not _register():
			return false
		row.apply.call()
		if live:
			hud.color = Color.YELLOW if hud.color != Color.YELLOW else Color.MAGENTA
		var accepted: bool = (adapter.register_view(camera, meshes) if row.swap
				else adapter.notify_changed())
		if accepted or adapter.last_refusal != row.reason:
			return _fail("%s: expected %s, got %s" % [row.label, row.reason,
					"acceptance" if accepted else adapter.last_refusal])
		if adapter.notify_changed() or adapter.last_refusal != "missing camera":
			return _fail("%s: refusal kept the old registration" % row.label)
		if live:
			if not _ack() or not await _expect_silence():
				return false
		elif not _reject(row.reason):
			return false
		row.restore.call()
		if live:
			if not await _expect_silence():
				return false
			camera.position.y += 0.25
		if not _register():
			return false
		if live:
			if not await _picture(_world(), hud.color):
				return false
			print("verified ", row.label, " refusal and fresh recovery")
		else:
			print("verified refusal ", row.label)
	other.free()
	replacement.free()
	if not live:
		print("verified adapter refusals")
	return true


func _connect_peer() -> bool:
	peer = WebSocketPeer.new()
	peer.supported_protocols = PackedStringArray(["render-stream.24"])
	peer.inbound_buffer_size = 16777216
	if peer.connect_to_url("ws://%s/render-stream" % armed.listen) != OK:
		return _fail("could not connect")
	for tick in LIMIT:
		await process_frame
		peer.poll()
		if peer.get_ready_state() == WebSocketPeer.STATE_OPEN:
			var hello := FileAccess.get_file_as_bytes("res://hello.txt")
			if hello.is_empty() or peer.send(hello, WebSocketPeer.WRITE_MODE_TEXT) != OK:
				return _fail("could not send hello")
			return true
	return _fail("connection timeout: " + peer.get_close_reason())


func _ack() -> bool:
	if peer.send_text(JSON.stringify({
		"type": "ack", "stream_id": stream.stream_id, "seq": seq,
		"stage": "submitted", "t_us": Time.get_ticks_usec(),
	}, "", false)) != OK:
		return _fail("could not return credit")
	return true


# Independent expected bytes for this scene only. The wire pose uses rows,
# while Godot exposes the basis axes as columns.
func _pose(t: Transform3D) -> PackedByteArray:
	var b := t.basis
	return PackedFloat32Array([
		b.x.x, b.y.x, b.z.x, b.x.y, b.y.y, b.z.y, b.x.z, b.y.z, b.z.z,
		t.origin.x, t.origin.y, t.origin.z,
	]).to_byte_array()


func _world() -> PackedByteArray:
	var bytes := _pose(camera.global_transform)
	bytes.append_array(PackedFloat32Array([camera.fov, camera.near, camera.far]).to_byte_array())
	bytes.append(meshes.size())
	for instance in meshes:
		bytes.append_array(_pose(instance.global_transform))
		var arrays := instance.mesh.surface_get_arrays(0)
		bytes.append_array(arrays[Mesh.ARRAY_VERTEX].to_byte_array())
		bytes.append_array(PackedByteArray(Array(arrays[Mesh.ARRAY_INDEX])))
		var material := instance.get_active_material(0) as StandardMaterial3D
		bytes.append(1 if material.albedo_color == Color.RED else 2)
	return bytes


func _sample(info: Dictionary) -> void:
	# Read only. Selection and transport can both arrive on a later callback.
	if samples.size() >= 64:
		samples.erase(samples.keys()[0])
	samples[info.frame] = {"session": info.session_id, "world": _world(), "hud": hud.color}


func _picture(world: PackedByteArray, color: Color, changed_hud := true) -> bool:
	var packet := PackedByteArray()
	var meta := {}
	var body := 0
	for tick in LIMIT:
		await process_frame
		peer.poll()
		if peer.get_ready_state() != WebSocketPeer.STATE_OPEN:
			return _fail("closed waiting for picture: " + peer.get_close_reason())
		if peer.get_available_packet_count() > 0:
			if not meta.is_empty():
				return _fail("second packet before submitted credit")
			packet = peer.get_packet()
			if peer.was_string_packet():
				return _fail("unexpected text: " + packet.get_string_from_utf8())
			var offset := 8 if packet.slice(0, 4).get_string_from_ascii() == "GRSO" else 0
			body = offset + 8 + packet.decode_u32(offset + 4)
			meta = JSON.parse_string(packet.slice(offset + 8, body).get_string_from_utf8())
			if meta.type == "session":
				if (not stream.is_empty() or meta.get("rigid3d") != 1
						or meta.session_id != armed.session_id or meta.publication.credit_window != 1):
					return _fail("unexpected session or grant")
				stream = meta.stream
				meta = {}
				continue
			if stream.is_empty() or meta.type != "transaction":
				return _fail("unexpected record: %s" % meta.type)
		if not meta.is_empty() and not selected.is_empty():
			break
	if meta.is_empty() or selected.is_empty():
		return _fail("timeout waiting for transaction and selection %d: %s" % [seq + 1, refused])
	seq += 1
	var frame := int(meta.frame)
	if (meta.seq != seq or meta.encoding != ("full" if seq == 1 else "patch")
			or selected.connection != stream.connection or selected.stream_id != stream.stream_id
			or selected.seq != seq or selected.session_id != armed.session_id
			or selected.frame != frame or not samples.has(frame)):
		return _fail("selection mismatch for seq %d frame %d: %s" % [seq, frame, selected])
	var sample: Dictionary = samples[frame]
	if (sample.session != selected.session_id or sample.world != world or sample.hud != color
			or meta.blocks[-1].name != "rigid3d" or meta.blocks[-1].count != WORLD_SIZE
			or packet.slice(packet.size() - WORLD_SIZE) != sample.world):
		return _fail("world/sample mismatch at frame %d" % frame)
	# In this scene the third block is empty or one add_rect (XYWH and RGBA).
	var cmd := body + 4
	for i in 2:
		cmd += 4 + packet.decode_u32(cmd)
	var size := packet.decode_u32(cmd)
	if meta.blocks[2].name != "cmd_f32" or (size != 32 and (changed_hud or size != 0)):
		return _fail("unexpected HUD block size %d at frame %d" % [size, frame])
	if size == 32:
		var rgba := packet.slice(cmd + 20, cmd + 36).to_float32_array()
		if Color(rgba[0], rgba[1], rgba[2], rgba[3]) != sample.hud:
			return _fail("HUD/sample mismatch at frame %d" % frame)
	selected = {}
	return true


func _delay() -> bool:
	var old := _world()
	var old_hud := hud.color
	for tick in LIMIT:
		await process_frame
		if not samples.is_empty():
			break
	if samples.is_empty():
		return _fail("no initial sample")
	var first: int = samples.keys()[0]
	camera.position.x += 1
	meshes[1].position.y += 1
	hud.color = Color.YELLOW
	if not adapter.notify_changed():
		return _fail(adapter.last_refusal)
	var newer := _world()
	if not await _picture(old, old_hud):
		return false
	var waiting := -1
	for frame in samples:
		if frame > first and samples[frame].world == newer and samples[frame].hud == hud.color:
			waiting = frame
			break
	if waiting < 0:
		return _fail("no newer pose and HUD sampled during delay")
	print("delay seq=%d first=%d waiting=%d" % [seq, first, waiting])
	if not _ack() or not await _picture(newer, hud.color):
		return false
	print("verified delayed pose and HUD")
	return true


func _expect_silence() -> bool:
	refused = {}
	for tick in 16:
		await process_frame
		peer.poll()
		if (peer.get_ready_state() != WebSocketPeer.STATE_OPEN
				or peer.get_available_packet_count() != 0 or not selected.is_empty()):
			return _fail("invalid registration closed, selected or delivered a picture")
	if (refused.get("reason") != "rigid3d-invalid-view"
			or refused.session_id != armed.session_id or refused.frame < 0):
		return _fail("expected completed refusal, got %s" % [refused])
	return true


func _ordinary() -> bool:
	if not await _picture(_world(), hud.color):
		return false
	print("verified first full world and HUD joined to sample")
	camera.rotation.y = 0.125
	if not adapter.notify_changed():
		return _fail(adapter.last_refusal)
	if not _ack() or not await _picture(_world(), hud.color, false):
		return false
	print("verified camera-only patch")

	if not await _adapter_refusals(true):
		return false

	adapter.teardown()
	hud.color = Color.CYAN
	if not _ack() or not await _expect_silence():
		return false
	if adapter.notify_changed() or adapter.last_refusal != "missing camera":
		return _fail("teardown retained registration")
	print("verified adapter teardown")
	if not _register() or not await _picture(_world(), hud.color):
		return false
	# Disarm while valid, without first invalidating via adapter teardown.
	if not await _disarm() or not await _arm() or not await _connect_peer():
		return false
	if not await _expect_silence():
		return false
	if not _register() or not await _picture(_world(), hud.color):
		return false
	print("verified disarm cleared registration")
	adapter.teardown()
	return await _disarm()


# Version 3's dictionary, given to set_rigid3d_view directly: no adapter, scene or peer.
func _registrations(kind: String) -> void:
	if not await _arm():
		return
	var ok := false
	match kind:
		"views":
			ok = _version_3_views()
		"limit":
			ok = _version_3_limit()
		"formats":
			ok = _version_3_formats()
		"version-1":
			ok = (_accepts("version 1 view", _view_1())
					and _refuses("version 3 view on a version 1 host", _view_3())
					and _accepts("version 1 view after the refusal", _view_1()))
		_:
			_fail("unknown case " + kind)
	if not ok:
		return
	if capture.call("disarm", {"linger_ms": 0}) != OK:
		_fail("disarm refused")
		return
	for tick in LIMIT:
		await process_frame
		if armed.is_empty():
			print("verified registrations ", kind)
			quit()
			return
	_fail("disarm timeout")


func _accepts(label: String, view: Dictionary) -> bool:
	var result: int = capture.call("set_rigid3d_view", view)
	if result != OK:
		return _fail("%s: refused with %d" % [label, result])
	return true


func _refuses(label: String, view: Dictionary) -> bool:
	var result: int = capture.call("set_rigid3d_view", view)
	if result != 31 or capture.call("state").last_refusal != "rigid3d-invalid-view":
		return _fail("%s: expected an invalid view, got %d" % [label, result])
	return true


func _view_1() -> Dictionary:
	return {
		"camera": Transform3D(), "fov": 90.0, "near": 0.1, "far": 20.0,
		"meshes": [{
			"transform": Transform3D(Basis(), Vector3(0, 0, -3)),
			"vertices": _mesh_2().vertices, "indices": PackedInt32Array(INDICES),
			"color": Color.RED,
		}],
	}


func _mesh_2() -> Dictionary:
	return {
		"vertices": PackedVector3Array([
			Vector3(-1, 1, 0), Vector3(1, 1, 0), Vector3(1, -1, 0), Vector3(-1, -1, 0),
		]),
		"uvs": PackedVector2Array([Vector2(0, 0), Vector2(1, 0), Vector2(1, 1), Vector2(0, 1)]),
		"indices": PackedInt32Array(INDICES),
	}


func _texture_2(side: int, value: int) -> Dictionary:
	var pixels := PackedByteArray()
	pixels.resize(side * side * 4)
	pixels.fill(value)
	return {"width": side, "height": side, "data": pixels}


func _object_2(x: float, z: float, color: Color, texture: int) -> Dictionary:
	return {
		"transform": Transform3D(Basis(), Vector3(x, 0, z)),
		"mesh": 0, "color": color, "texture": texture,
	}


# One mesh, a flat object and a textured one.
func _view_3() -> Dictionary:
	return {
		"camera": Transform3D(), "fov": 90.0, "near": 0.1, "far": 20.0,
		"meshes": [_mesh_2()],
		"textures": [_texture_2(64, 255)],
		"objects": [_object_2(0, -3, Color.RED, -1), _object_2(2, -5, Color(0, 1, 1), 0)],
	}


func _flat_view_3() -> Dictionary:
	var view := _view_3()
	view.textures = []
	view.objects[1].texture = -1
	return view


func _full_view_3() -> Dictionary:
	var view := _view_3()
	view.meshes.append(_mesh_2())
	view.textures.append(_texture_2(1, 0))
	view.objects.append(_object_2(-2, -5, Color.WHITE, 1))
	view.objects.append(_object_2(0, -5, Color.WHITE, -1))
	view.objects[3].mesh = 1
	return view


# The path runs through Dictionaries and Arrays, which are changed in place.
func _parent(view: Dictionary, path: Array) -> Variant:
	var at: Variant = view
	for key in path.slice(0, -1):
		at = at[key]
	return at


func _put(view: Dictionary, path: Array, value: Variant) -> void:
	var parent: Variant = _parent(view, path)
	parent[path.back()] = value


func _drop(view: Dictionary, path: Array) -> void:
	_parent(view, path).erase(path.back())


func _three_meshes(view: Dictionary) -> void:
	view.meshes = [_mesh_2(), _mesh_2(), _mesh_2()]
	view.objects.append(_object_2(-2, -5, Color.WHITE, -1))
	view.objects[1].mesh = 1
	view.objects[2].mesh = 2


func _three_textures(view: Dictionary) -> void:
	view.textures = [_texture_2(1, 0), _texture_2(1, 1), _texture_2(1, 2)]
	view.objects.append(_object_2(-2, -5, Color.WHITE, 2))
	view.objects[0].texture = 1


func _five_objects(view: Dictionary) -> void:
	while view.objects.size() < 5:
		view.objects.append(_object_2(0, -3, Color.RED, -1))


func _vertex(view: Dictionary, point: Vector3) -> void:
	var points: PackedVector3Array = view.meshes[0].vertices
	points[0] = point
	view.meshes[0].vertices = points


func _uv(view: Dictionary, uv: Vector2) -> void:
	var uvs: PackedVector2Array = view.meshes[0].uvs
	uvs[0] = uv
	view.meshes[0].uvs = uvs


func _vertex_count(view: Dictionary, count: int) -> void:
	var points := PackedVector3Array()
	points.resize(count)
	var uvs := PackedVector2Array()
	uvs.resize(count)
	view.meshes[0].vertices = points
	view.meshes[0].uvs = uvs


func _pixel_count(view: Dictionary, count: int) -> void:
	var pixels := PackedByteArray()
	pixels.resize(count)
	view.textures[0].data = pixels


func _version_3_views() -> bool:
	for row in [
		["a valid view", _view_3()], ["the same view again", _view_3()],
		["flat objects only", _flat_view_3()], ["two of each and four objects", _full_view_3()],
		["an empty view", {"camera": Transform3D(), "fov": 90.0, "near": 0.1, "far": 20.0,
				"meshes": [], "textures": [], "objects": []}],
	]:
		if not _accepts(row[0], row[1]):
			return false
	print("verified valid version 3 views")

	# One wrong view per rule, each a single change to a valid one.
	var cases := [
		["missing key", _drop.bind(["textures"])],
		["extra key", _put.bind(["light"], 1.0)],
		["camera type", _put.bind(["camera"], Basis())],
		["integer field of view", _put.bind(["fov"], 90)],
		["field of view", _put.bind(["fov"], 89.0)],
		["near plane", _put.bind(["near"], 0.2)],
		["far plane", _put.bind(["far"], 21.0)],
		["three meshes", _three_meshes],
		["three textures", _three_textures],
		["five objects", _five_objects],
		["missing mesh key", _drop.bind(["meshes", 0, "uvs"])],
		["extra mesh key", _put.bind(["meshes", 0, "normals"], PackedVector3Array())],
		["vertices type", _put.bind(["meshes", 0, "vertices"], Array(_mesh_2().vertices))],
		["uvs type", _put.bind(["meshes", 0, "uvs"], Array(_mesh_2().uvs))],
		["indices type", _put.bind(["meshes", 0, "indices"], Array(INDICES))],
		["too few vertices", _vertex_count.bind(2)],
		["too many vertices", _vertex_count.bind(1025)],
		["UV count", _put.bind(["meshes", 0, "uvs"], PackedVector2Array([Vector2()]))],
		["vertex beyond 4", _vertex.bind(Vector3(4.5, 0, 0))],
		["vertex not finite", _vertex.bind(Vector3(NAN, 0, 0))],
		["UV beyond 1", _uv.bind(Vector2(1.5, 0))],
		["index count", _put.bind(["meshes", 0, "indices"], PackedInt32Array([0, 1, 2, 0]))],
		["index past the vertices", _put.bind(["meshes", 0, "indices"], PackedInt32Array([0, 1, 4]))],
		["negative index", _put.bind(["meshes", 0, "indices"], PackedInt32Array([0, 1, -1]))],
		["missing texture key", _drop.bind(["textures", 0, "width"])],
		["texture width 0", _put.bind(["textures", 0, "width"], 0)],
		["texture height 257", _put.bind(["textures", 0, "height"], 257)],
		["texture width type", _put.bind(["textures", 0, "width"], 64.0)],
		["pixel type", _put.bind(["textures", 0, "data"], PackedInt32Array())],
		["too few pixel bytes", _pixel_count.bind(64 * 64 * 4 - 1)],
		["no pixel bytes", _pixel_count.bind(0)],
		["too many pixel bytes", _pixel_count.bind(256 * 256 * 4 + 1)],
		["missing object key", _drop.bind(["objects", 0, "color"])],
		["extra object key", _put.bind(["objects", 0, "visible"], true)],
		["object pose", _put.bind(["objects", 0, "transform"],
				Transform3D(Basis().scaled(Vector3(2, 1, 1)), Vector3(0, 0, -3)))],
		["mesh index below 0", _put.bind(["objects", 0, "mesh"], -1)],
		["mesh index past the list", _put.bind(["objects", 0, "mesh"], 1)],
		["mesh index type", _put.bind(["objects", 0, "mesh"], 0.0)],
		["texture index below -1", _put.bind(["objects", 0, "texture"], -2)],
		["texture index past the list", _put.bind(["objects", 0, "texture"], 1)],
		["color alpha", _put.bind(["objects", 0, "color"], Color(1, 0, 0, 0.5))],
		["color component", _put.bind(["objects", 0, "color"], Color(2, 0, 0))],
		["color type", _put.bind(["objects", 0, "color"], Vector3(1, 0, 0))],
		["unused mesh", _put.bind(["meshes"], [_mesh_2(), _mesh_2()])],
		["unused texture", _put.bind(["objects", 1, "texture"], -1)],
	]
	for row in cases:
		var view := _view_3()
		row[1].call(view)
		if not _refuses(row[0], view) or not _accepts("after " + row[0], _view_3()):
			return false
	print("verified version 3 view rules: ", cases.size())
	if (not _refuses("version 1 view on a version 3 host", _view_1())
			or not _accepts("after the version 1 view", _view_3())):
		return false
	print("verified version 1 view refused by version 3")
	return true


# GRC_RESOURCE_MAX_PAYLOAD_BYTES=4096: the mesh fits, the 64x64 texture does not.
func _version_3_limit() -> bool:
	if (not _accepts("bodies within the limit", _flat_view_3())
			or not _refuses("a texture above the limit", _view_3())
			or not _accepts("after the limit refusal", _flat_view_3())):
		return false
	print("verified payload limit at registration")
	return true


# GRC_RESOURCE_FORMATS=RGB8: world textures are RGBA8, which the session does not permit.
func _version_3_formats() -> bool:
	if (not _accepts("flat objects without RGBA8", _flat_view_3())
			or not _refuses("a texture without RGBA8", _view_3())
			or not _accepts("after the format refusal", _flat_view_3())):
		return false
	print("verified texture format at registration")
	return true
