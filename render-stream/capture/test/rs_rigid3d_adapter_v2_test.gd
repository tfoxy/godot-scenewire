extends SceneTree
# Version 3's adapter on a real scene and capture. A recorder stands between them,
# so each view is read as it was handed over and is still judged by the capture.

const Adapter = preload("res://adapter_v2.gd")
const LIMIT := 240


class Recorder:
	extends RefCounted
	var capture: Object
	var views: Array[Dictionary] = []
	var results: Array[int] = []
	var on_main: Array[bool] = []

	func set_rigid3d_view(view: Dictionary) -> int:
		on_main.append(OS.get_thread_caller_id() == OS.get_main_thread_id())
		var result: int = capture.call("set_rigid3d_view", view)
		views.append(view)
		results.append(result)
		return result


var capture: Object
var recorder: Recorder
var adapter: Adapter
var armed := false
var camera: Camera3D
var a: MeshInstance3D
var b: MeshInstance3D
var listed: Array = []
var plate: ArrayMesh
var own: StandardMaterial3D
var red: StandardMaterial3D
var texture: ImageTexture


func _initialize() -> void:
	_run.call_deferred()


# Takes a Variant, so that a comparison of Variants can be passed as it is.
func _expect(condition: Variant, what: String) -> bool:
	if condition:
		return true
	printerr("rigid3d v2: ", what)
	quit(1)
	return false


func _run() -> void:
	if not await _arm():
		return
	recorder = Recorder.new()
	recorder.capture = capture
	adapter = Adapter.new(recorder)
	_make_scene()
	await process_frame
	await process_frame
	if not (_materials() and _reads_once() and _last_use() and _changed_signals()):
		return
	if not await _thread_signals():
		return
	if not (_refusals() and _list_rules()):
		return
	adapter.teardown()
	if capture.call("disarm", {"linger_ms": 0}) != OK:
		_expect(false, "disarm refused")
		return
	for tick in LIMIT:
		await process_frame
		if not armed:
			print("verified adapter v2")
			quit()
			return
	_expect(false, "disarm timeout")


func _arm() -> bool:
	if not _expect(GDExtensionManager.load_extension(OS.get_environment("GRC_EXTENSION")) == OK,
			"extension load failed"):
		return false
	capture = Engine.get_singleton("RenderStreamCapture")
	capture.connect("armed", func(_info: Dictionary): armed = true)
	capture.connect("disarmed", func(_info: Dictionary): armed = false)
	capture.connect("arm_failed", func(reason: String): _expect(false, "arm failed: " + reason))
	for tick in LIMIT:
		await process_frame
		if capture.call("state").state == "standby":
			break
	if not _expect(capture.call("arm",
			{"GRC_SHADER_POLICY": "parametersOnly", "GRC_CAPTURE_FRAMES": "1"}) == OK, "arm refused"):
		return false
	for tick in LIMIT:
		await process_frame
		if armed:
			return true
	return _expect(false, "arm timeout")


# Two panels facing +Z, the right one half a unit nearer.
func _plate_arrays() -> Array:
	var arrays := []
	arrays.resize(Mesh.ARRAY_MAX)
	arrays[Mesh.ARRAY_VERTEX] = PackedVector3Array([
		Vector3(-1.5, 1.5, 0), Vector3(0, 1.5, 0), Vector3(0, -1.5, 0), Vector3(-1.5, -1.5, 0),
		Vector3(0, 1.5, 0.5), Vector3(1.5, 1.5, 0.5), Vector3(1.5, -1.5, 0.5), Vector3(0, -1.5, 0.5),
	])
	arrays[Mesh.ARRAY_TEX_UV] = PackedVector2Array([
		Vector2(0, 0), Vector2(0.5, 0), Vector2(0.5, 1), Vector2(0, 1),
		Vector2(0.5, 0), Vector2(1, 0), Vector2(1, 1), Vector2(0.5, 1),
	])
	arrays[Mesh.ARRAY_INDEX] = PackedInt32Array([0, 1, 2, 0, 2, 3, 4, 5, 6, 4, 6, 7])
	return arrays


func _with(slot: int, value: Variant) -> Array:
	var arrays := _plate_arrays()
	arrays[slot] = value
	return arrays


# The plate's arrays with one value of one array changed.
func _altered(slot: int, at: int, value: Variant) -> Array:
	var arrays := _plate_arrays()
	var values: Variant = arrays[slot]
	values[at] = value
	arrays[slot] = values
	return arrays


func _sized(vertex_count: int, index_count: int) -> Array:
	var vertices := PackedVector3Array()
	vertices.resize(vertex_count)
	var uvs := PackedVector2Array()
	uvs.resize(vertex_count)
	var indices := PackedInt32Array()
	indices.resize(index_count)
	var arrays := _with(Mesh.ARRAY_VERTEX, vertices)
	arrays[Mesh.ARRAY_TEX_UV] = uvs
	arrays[Mesh.ARRAY_INDEX] = indices
	return arrays


func _unindexed() -> Array:
	var arrays := _sized(6, 3)
	arrays[Mesh.ARRAY_INDEX] = null
	return arrays


func _mesh(arrays: Array, primitive: Mesh.PrimitiveType = Mesh.PRIMITIVE_TRIANGLES,
		lods := {}) -> ArrayMesh:
	var mesh := ArrayMesh.new()
	mesh.add_surface_from_arrays(primitive, arrays, [], lods)
	mesh.surface_set_material(0, _flat(Color.BLUE))
	return mesh


func _two_surfaces() -> ArrayMesh:
	var mesh := _mesh(_plate_arrays())
	mesh.add_surface_from_arrays(Mesh.PRIMITIVE_TRIANGLES, _plate_arrays())
	return mesh


func _blend_mesh() -> ArrayMesh:
	var mesh := ArrayMesh.new()
	mesh.add_blend_shape("other")
	var shape := []
	shape.resize(Mesh.ARRAY_MAX)
	shape[Mesh.ARRAY_VERTEX] = _plate_arrays()[Mesh.ARRAY_VERTEX]
	mesh.add_surface_from_arrays(Mesh.PRIMITIVE_TRIANGLES, _plate_arrays(), [shape])
	return mesh


# The dummy renderer ignores vertex-region updates, so stale bounds are built directly.
func _stale_bounds() -> ArrayMesh:
	var data: Array = _mesh(_plate_arrays()).get("_surfaces")
	data[0].aabb = AABB(Vector3(1000, 0, 0), Vector3.ONE)
	var mesh := ArrayMesh.new()
	mesh.set("_surfaces", data)
	return mesh


# Without blocked signals this would be an edit the adapter sees.
func _rebuild(arrays: Array) -> void:
	plate.clear_surfaces()
	plate.add_surface_from_arrays(Mesh.PRIMITIVE_TRIANGLES, arrays)
	plate.surface_set_material(0, own)


func _flat(color: Color) -> StandardMaterial3D:
	var material := StandardMaterial3D.new()
	material.shading_mode = BaseMaterial3D.SHADING_MODE_UNSHADED
	material.albedo_color = color
	return material


func _cutout(albedo: Texture2D, color := Color.WHITE) -> StandardMaterial3D:
	var material := _flat(color)
	material.transparency = BaseMaterial3D.TRANSPARENCY_ALPHA_SCISSOR
	material.alpha_scissor_threshold = 0.5
	material.albedo_texture = albedo
	material.texture_filter = BaseMaterial3D.TEXTURE_FILTER_NEAREST
	material.texture_repeat = false
	return material


func _image(width: int, height: int, format: Image.Format = Image.FORMAT_RGBA8,
		mipmaps := false) -> ImageTexture:
	var image := Image.create(width, height, mipmaps, format)
	image.fill(Color(1, 0.5, 0))
	image.set_pixel(0, 0, Color(0, 1, 0))
	return ImageTexture.create_from_image(image)


func _make_scene() -> void:
	camera = Camera3D.new()
	camera.set_perspective(90, 0.1, 20)
	root.add_child(camera)
	camera.make_current()
	own = _flat(Color.BLUE)
	red = _flat(Color.RED)
	texture = _image(64, 64)
	plate = _mesh(_plate_arrays())
	plate.surface_set_material(0, own)
	a = MeshInstance3D.new()
	a.mesh = plate
	a.position = Vector3(0, 0, -3)
	a.material_override = red
	var mount := Node3D.new()
	mount.position = Vector3(0.25, 0.25, -0.25)
	mount.rotation.z = 0.25
	root.add_child(mount)
	mount.add_child(a)
	b = MeshInstance3D.new()
	b.mesh = plate
	b.position = Vector3(2, 0, -5)
	root.add_child(b)
	listed = [a, b]


func _last() -> Dictionary:
	return recorder.views.back()


# One row per object of the last view: mesh, color, texture.
func _rows() -> Array:
	var rows := []
	for object in _last().get("objects", []):
		rows.append([object.mesh, object.color, object.texture])
	return rows


func _taken(what: String, rows: Array, meshes: int, textures: int) -> bool:
	var view := _last()
	var mesh_count: int = view.get("meshes", []).size()
	var texture_count: int = view.get("textures", []).size()
	var result: int = recorder.results.back()
	return _expect(adapter.last_refusal.is_empty() and result == OK and mesh_count == meshes
			and texture_count == textures and _rows() == rows,
			"%s: '%s' %d %s" % [what, adapter.last_refusal, result, str(_rows())])


# The effective material: the mesh's own, an override, the override cleared.
func _materials() -> bool:
	if (not _expect(adapter.register_view(camera, listed), "registration: " + adapter.last_refusal)
			or not _taken("own and override", [[0, Color.RED, -1], [0, Color.BLUE, -1]], 1, 0)):
		return false
	var view := _last()
	var arrays := _plate_arrays()
	if not _expect(view.meshes[0].vertices == arrays[Mesh.ARRAY_VERTEX]
			and view.meshes[0].uvs == arrays[Mesh.ARRAY_TEX_UV]
			and view.meshes[0].indices == arrays[Mesh.ARRAY_INDEX], "mesh arrays"):
		return false
	if not _expect(view.camera == camera.global_transform and view.fov == camera.fov
			and view.near == camera.near and view.far == camera.far, "camera and pose"):
		return false
	if not _expect(view.objects[0].transform == a.global_transform
			and view.objects[1].transform == b.global_transform, "wrong object world transform"):
		return false
	a.material_override = _cutout(texture)
	if (not _expect(adapter.notify_changed(), "textured override")
			or not _taken("textured override", [[0, Color.WHITE, 0], [0, Color.BLUE, -1]], 1, 1)):
		return false
	var entry: Dictionary = _last().textures[0]
	if not _expect(entry.width == 64 and entry.height == 64
			and entry.data == texture.get_image().get_data(), "texture pixels"):
		return false
	a.material_override = red
	if (not _expect(adapter.notify_changed(), "override replaced")
			or not _taken("override replaced", [[0, Color.RED, -1], [0, Color.BLUE, -1]], 1, 0)):
		return false
	a.material_override = null
	own.albedo_color = Color.GREEN  # Read anew: a material's color needs no signal.
	if (not _expect(adapter.notify_changed(), "override cleared")
			or not _taken("override cleared", [[0, Color.GREEN, -1], [0, Color.GREEN, -1]], 1, 0)):
		return false
	own.albedo_color = Color.BLUE
	print("verified own and override materials")
	a.material_override = _cutout(texture)
	b.material_override = _cutout(texture, Color(0, 1, 1))
	if (not _expect(adapter.notify_changed(), "two textured objects")
			or not _taken("shared", [[0, Color.WHITE, 0], [0, Color(0, 1, 1), 0]], 1, 1)):
		return false
	print("verified shared mesh and texture")
	return true


func _reads_once() -> bool:
	var before := _last()
	var original: PackedVector3Array = _plate_arrays()[Mesh.ARRAY_VERTEX]
	var moved := original.duplicate()
	moved[0] = Vector3(-2, 1.5, 0)
	plate.set_block_signals(true)
	_rebuild(_with(Mesh.ARRAY_VERTEX, moved))
	plate.set_block_signals(false)
	if not _expect(adapter.notify_changed(), "second notify: " + adapter.last_refusal):
		return false
	var after := _last()
	if not _expect(is_same(after.meshes[0], before.meshes[0])
			and after.meshes[0].vertices == original
			and is_same(after.textures[0], before.textures[0]), "resources were read again"):
		return false
	# Taking an object out keeps what the other one still uses.
	if (not _expect(adapter.register_view(camera, [b]), "removal: " + adapter.last_refusal)
			or not _taken("removal", [[0, Color(0, 1, 1), 0]], 1, 1)
			or not _expect(is_same(_last().meshes[0], before.meshes[0])
				and is_same(_last().textures[0], before.textures[0]), "removal read again")):
		return false
	adapter.teardown()
	if (not _expect(_last().is_empty(), "teardown left the view")
			or not _expect(adapter.register_view(camera, listed), "after teardown")
			or not _expect(_last().meshes[0].vertices == moved, "teardown kept the arrays")):
		return false
	adapter.teardown()
	_rebuild(_plate_arrays())
	print("verified reads once")
	return _expect(adapter.register_view(camera, listed), "restored: " + adapter.last_refusal)


# A resource no object uses any more is forgotten and no longer watched.
func _last_use() -> bool:
	a.material_override = red
	b.material_override = null
	if (not _expect(adapter.notify_changed(), "texture unused")
			or not _taken("texture unused", [[0, Color.RED, -1], [0, Color.BLUE, -1]], 1, 0)):
		return false
	var sent := recorder.views.size()
	texture.emit_changed()
	if not _expect(adapter.last_refusal.is_empty() and recorder.views.size() == sent,
			"unused texture still watched"):
		return false
	var other := _mesh(_plate_arrays())
	b.mesh = other
	if (not _expect(adapter.notify_changed(), "two meshes")
			or not _taken("two meshes", [[0, Color.RED, -1], [1, Color.BLUE, -1]], 2, 0)):
		return false
	var first: Dictionary = _last().meshes[0]
	a.mesh = other
	if (not _expect(adapter.notify_changed(), "one mesh unused")
			or not _taken("one mesh unused", [[0, Color.RED, -1], [0, Color.BLUE, -1]], 1, 0)):
		return false
	sent = recorder.views.size()
	plate.emit_changed()
	if not _expect(adapter.last_refusal.is_empty() and recorder.views.size() == sent,
			"unused mesh still watched"):
		return false
	a.mesh = plate
	b.mesh = plate
	if (not _expect(adapter.notify_changed(), "mesh back")
			or not _expect(not is_same(_last().meshes[0], first), "an unused mesh was kept")):
		return false
	print("verified removed object and last use")
	return true


func _changed_signals() -> bool:
	a.material_override = _cutout(texture)
	b.material_override = null
	if not _expect(adapter.register_view(camera, listed), "textured: " + adapter.last_refusal):
		return false
	var edits := [
		["texture changed", texture.update.bind(texture.get_image())],
		["mesh changed", plate.surface_set_material.bind(0, _flat(Color.BLUE))],
		["mesh changed", plate.emit_changed],
	]
	for row in edits:
		var reason: String = row[0]
		row[1].call()
		if not _expect(adapter.last_refusal == reason and _last().is_empty(),
				"%s: '%s'" % [reason, adapter.last_refusal]):
			return false
		# The refusal stopped watching both resources.
		var sent := recorder.views.size()
		texture.emit_changed()
		plate.emit_changed()
		if not _expect(adapter.last_refusal == reason and recorder.views.size() == sent,
				"watched after " + reason):
			return false
		if (not _expect(not adapter.notify_changed()
				and adapter.last_refusal == "missing camera", "registration kept after " + reason)
				or not _expect(adapter.register_view(camera, listed), "recovery after " + reason)):
			return false
	adapter.teardown()
	texture.emit_changed()
	plate.emit_changed()
	if not _expect(adapter.last_refusal.is_empty(), "watched after teardown"):
		return false
	plate.surface_set_material(0, own)
	a.material_override = red
	print("verified changed signals")
	return true


# The connections of the adapter alone: the mesh's instances watch it too.
func _watchers(resource: Resource) -> int:
	var count := 0
	for connection in resource.changed.get_connections():
		var handler: Callable = connection.callable
		if handler.get_object() == adapter:
			count += 1
	return count


func _emit_on_thread(resource: Resource) -> bool:
	var thread := Thread.new()
	if not _expect(thread.start(resource.emit_changed) == OK, "thread start"):
		return false
	thread.wait_to_finish()
	return true


# The deferred calls of a frame run after its process_frame signal.
func _pass_frame() -> void:
	await process_frame
	await process_frame


# A signal from another thread is judged on the main thread, where it drops the
# registration only if the watch that received it is still in place.
func _thread_signals() -> bool:
	a.material_override = _cutout(texture)
	b.material_override = null
	if not _expect(adapter.register_view(camera, listed), "textured: " + adapter.last_refusal):
		return false
	for row in [["texture changed", texture], ["mesh changed", plate]]:
		var reason: String = row[0]
		var resource: Resource = row[1]
		if not _expect(adapter.notify_changed() and _watchers(texture) == 1
				and _watchers(plate) == 1, "not one connection for each resource"):
			return false
		var sent := recorder.views.size()
		if not _emit_on_thread(resource):
			return false
		if not _expect(adapter.last_refusal.is_empty() and recorder.views.size() == sent,
				reason + ": handled on the emitting thread"):
			return false
		await _pass_frame()
		if not _expect(adapter.last_refusal == reason and recorder.views.size() == sent + 1
				and _last().is_empty() and recorder.on_main.back() and recorder.results.back() != 2,
				"%s from a thread: '%s'" % [reason, adapter.last_refusal]):
			return false
		if (not _expect(_watchers(texture) == 0 and _watchers(plate) == 0,
					"a connection was left after " + reason)
				or not _expect(adapter.register_view(camera, listed), "recovery after " + reason)):
			return false
		# A notify that keeps the resource in use must not hide the queued signal.
		if not _emit_on_thread(resource):
			return false
		sent = recorder.views.size()
		if not _expect(adapter.notify_changed() and recorder.views.size() == sent + 1,
				"notify before " + reason):
			return false
		await _pass_frame()
		if not _expect(adapter.last_refusal == reason and recorder.views.size() == sent + 2
				and _last().is_empty(),
				"%s hidden by a notify: '%s'" % [reason, adapter.last_refusal]):
			return false
		if not _expect(adapter.register_view(camera, listed), "recovery after a notify, " + reason):
			return false
		# Released and registered again before the deferred call runs.
		if not _emit_on_thread(resource):
			return false
		adapter.teardown()
		if not _expect(adapter.register_view(camera, listed), "registered again, " + reason):
			return false
		sent = recorder.views.size()
		await _pass_frame()
		if not _expect(adapter.last_refusal.is_empty() and recorder.views.size() == sent
				and _watchers(resource) == 1,
				"%s from an earlier watch dropped a newer registration: '%s'"
				% [reason, adapter.last_refusal]):
			return false
		resource.emit_changed()
		if not _expect(adapter.last_refusal == reason and _last().is_empty(),
				"the new watch missed " + reason):
			return false
		if not _expect(adapter.register_view(camera, listed), "final recovery, " + reason):
			return false
	# The resource is released before the deferred call runs.
	if not _emit_on_thread(texture):
		return false
	a.material_override = red
	if not _expect(adapter.notify_changed() and _watchers(texture) == 0, "texture released"):
		return false
	var handed := recorder.views.size()
	await _pass_frame()
	if not _expect(adapter.last_refusal.is_empty() and recorder.views.size() == handed,
			"a released texture dropped a newer view: " + adapter.last_refusal):
		return false
	var other := _mesh(_plate_arrays())
	if not _emit_on_thread(plate):
		return false
	a.mesh = other
	b.mesh = other
	if not _expect(adapter.notify_changed() and _watchers(plate) == 0 and _watchers(other) == 1,
			"mesh released"):
		return false
	handed = recorder.views.size()
	await _pass_frame()
	if not _expect(adapter.last_refusal.is_empty() and recorder.views.size() == handed
			and adapter.notify_changed(),
			"a released mesh dropped a newer view: " + adapter.last_refusal):
		return false
	adapter.teardown()
	if not _expect(_watchers(other) == 0, "a connection was left after teardown"):
		return false
	a.mesh = plate
	b.mesh = plate
	print("verified changed signals from another thread")
	return true


# One change to a valid scene, refused at registration, then recovered from.
func _refusal(reason: String, apply: Callable, restore: Callable) -> bool:
	adapter.teardown()
	apply.call()
	var taken := adapter.register_view(camera, listed)
	var text := adapter.last_refusal
	# The capture's own refusal has already dropped the view it was handed.
	var dropped := _last().is_empty() or reason.begins_with("capture refused")
	restore.call()
	if not _expect(not taken and text == reason and dropped,
			"expected '%s', got '%s'" % [reason, text]):
		return false
	return _expect(adapter.register_view(camera, listed),
			"recovery after %s: '%s'" % [reason, adapter.last_refusal])


func _property(target: Object, key: String, value: Variant, reason: String) -> Array:
	return [reason, target.set.bind(key, value), target.set.bind(key, target.get(key))]


# b has no override of its own, so this becomes its effective material.
func _override(material: Material, reason: String) -> Array:
	return _property(b, "material_override", material, reason)


func _textured(albedo: Texture2D, reason: String) -> Array:
	return _override(_cutout(albedo), reason)


# A cutout with one property off, and a flat material with one property off.
func _off_cutout(key: String, value: Variant, reason: String) -> Array:
	var material := _cutout(texture)
	material.set(key, value)
	return _override(material, reason)


func _off_flat(key: String, value: Variant, reason: String) -> Array:
	var material := _flat(Color.WHITE)
	material.set(key, value)
	return _override(material, reason)


func _shape(mesh: Mesh, reason: String) -> Array:
	return _property(b, "mesh", mesh, reason)


func _refusals() -> bool:
	var other := Camera3D.new()
	root.add_child(other)
	var shader_material := ShaderMaterial.new()
	var oversized := _image(300, 4)
	oversized.set_size_override(Vector2i(16, 4))
	var unshaded := "expected unshaded StandardMaterial3D"
	var positions := "expected positions, UVs and indices"
	var counts := "mesh vertex or index count"
	var values := "mesh value out of range"
	var surface := "expected one ArrayMesh triangle surface"
	var filter := "expected nearest filter without mipmaps"
	var normals := PackedVector3Array()
	normals.resize(8)
	normals.fill(Vector3(0, 0, 1))
	var colors := PackedColorArray()
	colors.resize(8)
	var cases := [
		# Materials.
		["surface material override", b.set_surface_override_material.bind(0, red),
				b.set_surface_override_material.bind(0, null)],
		[unshaded, plate.surface_set_material.bind(0, null),
				plate.surface_set_material.bind(0, own)],
		["surface shader", plate.surface_set_material.bind(0, shader_material),
				plate.surface_set_material.bind(0, own)],
		_override(shader_material, unshaded),
		_override(StandardMaterial3D.new(), unshaded),
		_override(ORMMaterial3D.new(), unshaded),
		_override(_flat(Color(1, 0, 0, 0.5)), "translucent albedo color"),
		_override(_flat(Color(2, 0, 0)), "albedo color outside 0 to 1"),
		_off_flat("albedo_texture", texture, "textured flat material"),
		_off_flat("cull_mode", BaseMaterial3D.CULL_FRONT, "unsupported material property: cull_mode"),
		_off_flat("texture_filter", BaseMaterial3D.TEXTURE_FILTER_NEAREST,
				"unsupported material property: texture_filter"),
		_off_flat("transparency", BaseMaterial3D.TRANSPARENCY_ALPHA,
				"unsupported material property: transparency"),
		_off_flat("emission_enabled", true, "unsupported material feature"),
		_off_cutout("albedo_color", Color(1, 1, 1, 0.5), "translucent albedo color"),
		_off_cutout("alpha_scissor_threshold", 0.25, "alpha scissor threshold"),
		_off_cutout("texture_filter", BaseMaterial3D.TEXTURE_FILTER_LINEAR, filter),
		_off_cutout("texture_filter", BaseMaterial3D.TEXTURE_FILTER_NEAREST_WITH_MIPMAPS, filter),
		_off_cutout("texture_repeat", true, "texture repeat"),
		_off_cutout("cull_mode", BaseMaterial3D.CULL_DISABLED,
				"unsupported material property: cull_mode"),
		_off_cutout("normal_texture", texture, "unsupported texture slot"),
		_off_cutout("emission_enabled", true, "unsupported material feature"),
		_textured(null, "expected an ImageTexture albedo"),
		_textured(PlaceholderTexture2D.new(), "expected an ImageTexture albedo"),
		# Textures.
		_textured(_image(4, 4, Image.FORMAT_RGB8), "expected RGBA8 texture"),
		_textured(_image(4, 4, Image.FORMAT_RGBA8, true), "texture mipmaps"),
		_textured(_image(257, 1), "texture size"),
		_textured(_image(1, 257), "texture size"),
		_textured(oversized, "texture size"),
		# Meshes.
		_shape(QuadMesh.new(), surface),
		_shape(_two_surfaces(), surface),
		_shape(_mesh(_plate_arrays(), Mesh.PRIMITIVE_LINES), surface),
		_shape(_blend_mesh(), "blend shapes"),
		_shape(_mesh(_with(Mesh.ARRAY_TEX_UV, null)), positions),
		_shape(_mesh(_unindexed()), positions),
		_shape(_mesh(_with(Mesh.ARRAY_NORMAL, normals)), "unsupported mesh array"),
		_shape(_mesh(_with(Mesh.ARRAY_COLOR, colors)), "unsupported mesh array"),
		_shape(_mesh(_sized(1025, 3)), counts),
		_shape(_mesh(_sized(3, 3075)), counts),
		_shape(_mesh(_sized(3, 4)), counts),
		_shape(_mesh(_sized(2, 3)), counts),
		_shape(_mesh(_altered(Mesh.ARRAY_VERTEX, 0, Vector3(4.5, 0, 0))), values),
		_shape(_mesh(_altered(Mesh.ARRAY_TEX_UV, 0, Vector2(1.5, 0))), values),
		_shape(_mesh(_altered(Mesh.ARRAY_INDEX, 0, 8)), values),
		_shape(_stale_bounds(), "mesh bounds exclude vertices"),
		_property(plate, "shadow_mesh", _mesh(_plate_arrays()), "alternate shadow mesh"),
		_property(plate, "custom_aabb", AABB(Vector3.ZERO, Vector3.ONE), "custom mesh bounds"),
		["mesh base mismatch", b.set_base.bind(RID()), b.set_base.bind(plate.get_rid())],
		# Instances, as version 1 judges them.
		_property(b, "visible", false, "hidden mesh"),
		_property(b, "layers", 0, "unmatched layer"),
		_property(b, "skin", Skin.new(), "skinned mesh"),
		_property(b, "cast_shadow", GeometryInstance3D.SHADOW_CASTING_SETTING_OFF,
				"unsupported geometry property: cast_shadow"),
		_property(b, "material_overlay", red, "unsupported geometry property: material_overlay"),
		["transform notifications disabled", b.set_notify_transform.bind(false),
				b.set_notify_transform.bind(true)],
		# The view, as version 1 judges it, and the capture's own checks.
		["camera is not current in the root viewport", other.make_current, camera.make_current],
		_property(camera, "h_offset", 1.0, "camera offset"),
		_property(camera, "projection", Camera3D.PROJECTION_ORTHOGONAL,
				"expected perspective KEEP_HEIGHT"),
		_property(camera, "environment", Environment.new(), "unsupported view environment"),
		_property(root, "disable_3d", true, "unsupported root rendering"),
		_property(root, "content_scale_mode", Window.CONTENT_SCALE_MODE_CANVAS_ITEMS,
				"root content scaling"),
		_property(camera, "fov", 60.0, "capture refused view (31)"),
		_property(b, "scale", Vector3(2, 1, 1), "capture refused view (31)"),
	]
	# Headless Godot 4.1 drops the LODs of a mesh, so there is nothing to refuse.
	if Engine.get_version_info().hex >= 0x040200:
		cases.append(_shape(_mesh(_plate_arrays(), Mesh.PRIMITIVE_TRIANGLES,
				{1.0: PackedInt32Array([0, 1, 2])}), "expected one surface without LODs"))
	for row in cases:
		if not _refusal(row[0], row[1], row[2]):
			return false
	other.free()
	print("verified adapter v2 refusals: ", cases.size())
	return true


func _instance(mesh: Mesh, material: Material) -> MeshInstance3D:
	var instance := MeshInstance3D.new()
	instance.mesh = mesh
	instance.material_override = material
	instance.position = Vector3(0, 0, -4)
	root.add_child(instance)
	return instance


# Refusals of the list as a whole, and the largest accepted one.
func _list_rules() -> bool:
	var second := _mesh(_plate_arrays())
	var narrow := _image(1, 256)
	var c := _instance(second, _cutout(narrow))
	var d := _instance(plate, _cutout(_image(256, 1)))
	b.material_override = _cutout(narrow)
	if (not _expect(adapter.register_view(camera, [a, b, c, d]), "four: " + adapter.last_refusal)
			or not _taken("four objects", [[0, Color.RED, -1], [0, Color.WHITE, 0],
				[1, Color.WHITE, 0], [0, Color.WHITE, 1]], 2, 2)):
		return false
	var third := _instance(_mesh(_plate_arrays()), red)
	var extra := _instance(plate, _cutout(texture))
	var soft := SoftBody3D.new()
	soft.mesh = _mesh(_plate_arrays())
	soft.material_override = red
	root.add_child(soft)
	var rows := [
		["too many objects", [a, b, c, d, a]],
		["too many meshes", [a, c, third]],
		["too many textures", [b, d, extra]],
		["missing mesh instance", [a, null]],
		["expected exact MeshInstance3D", [a, soft]],
	]
	for row in rows:
		var reason: String = row[0]
		if not _expect(not adapter.register_view(camera, row[1])
				and adapter.last_refusal == reason and _last().is_empty(),
				"expected '%s', got '%s'" % [reason, adapter.last_refusal]):
			return false
	if not _expect(not adapter.register_view(null, [a])
			and adapter.last_refusal == "missing camera", "no camera"):
		return false
	if not _expect(adapter.register_view(camera, [a, c]), "before the free"):
		return false
	c.free()
	if not _expect(not adapter.notify_changed() and adapter.last_refusal == "missing mesh instance",
			"freed instance: " + adapter.last_refusal):
		return false
	if (not _expect(adapter.register_view(camera, []), "empty list: " + adapter.last_refusal)
			or not _taken("empty list", [], 0, 0)):
		return false
	print("verified adapter v2 list rules")
	return true
