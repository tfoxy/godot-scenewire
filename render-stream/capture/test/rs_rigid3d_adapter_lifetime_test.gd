extends SceneTree
# What becomes of an adapter's view when the adapter is freed without teardown()
# or the view is touched inside a `capture_sample` handler, and whose view
# teardown() and a refusal clear. A viewer that
# never returns credit makes every completed capture emit one signal:
# `capture_sample` when it carries a view, `capture_refused` when it carries none.
# A release template reports no script error, so every claim is read from these
# signals and from the adapters' own answers.
#
# RIGID3D_LIFETIME_CASE picks one run. Versions 1 and 3:
#   capture-first    the capture is freed before the adapter (a stand-in: the
#                    real one is the extension's, which this run still needs)
#   capture-gone     the capture is freed and the adapter stays (the stand-in):
#                    teardown() is safe and a registration is refused
#   freed            the adapter is freed: no view from the next capture on
#   replaced         freed after a newer adapter registered: that view stays
#   thread-freed     freed on another thread: no view after the deferred calls
#   thread-replaced  the same, with a replacement registered before they run
#   sample-freed     freed inside the handler
#   sample-notify    a notify inside the handler, which the capture refuses
#   sample-refused   a notify inside the handler, which the adapter refuses
#   register-after   a newer adapter registers after the handler, ahead of the
#                    old one's deferred clear: the newer view stays
#   reregister       the same, registered by the same adapter
#   two-handles      freed after a newer adapter on a second object of the
#                    capture's class registered: that view stays
#   loader-freed     freed inside a resource load on a loader thread, which has a
#                    queue of deferred calls of its own
#   loader-replaced  the same, with a replacement registered before the main
#                    thread runs the clear
#   old-teardown     teardown() after a newer adapter registered: that view stays
#   old-refused      the adapter's own check refuses it after a newer adapter
#                    registered: that view stays
#   new-refused      a newer adapter's first registration is refused by its own
#                    check: the older view stays
#   sample-old-teardown
#                    old-teardown, with teardown() inside the handler
#   direct-view      teardown() of an adapter that never registered, on a capture
#                    where none has: a view set with set_rigid3d_view directly
#                    stays
#   torn-direct-teardown
#                    teardown(), a view set directly, teardown() again: the
#                    direct view stays
#   torn-direct-freed
#                    teardown(), a view set directly, the adapter freed: the
#                    direct view stays
#   refused-busy-direct-freed, refused-invalid-direct-freed
#                    the capture refuses a notify, with 44 inside the handler or
#                    with 31 for its fov; then a view is set directly and the
#                    adapter is freed: the direct view stays
# Version 3 only, since version 1 watches no resource:
#   capture-gone-changed
#                    the capture is freed, then the surviving adapter hears a
#                    watched mesh's `changed`, from a load or the main thread
#   old-changed      a replaced adapter's mesh changes: the newer view stays
#   thread-changed   the same from another thread, with the replacement
#                    registered before the queue is flushed
#   sample-mesh      a watched mesh is edited inside the handler
#   sample-texture   a watched texture is updated inside the handler
#   register-after-mesh, register-after-texture
#                    that edit, then a fresh registration after the handler
#   loader-changed   a watched mesh signals `changed` inside such a load
#   loader-reload-mesh, loader-reload-texture
#                    a watched resource is reloaded on a loader thread

const AdapterV1 = preload("res://adapter.gd")
const AdapterV2 = preload("res://adapter_v2.gd")
const AdapterV4 = preload("res://adapter_v4.gd")
const LIMIT := 240
const PROBE_PATH := "res://load.lifetimeprobe"


class Stand extends Object:
	func set_rigid3d_view(_view: Dictionary) -> int:
		return OK

	func add_rigid3d_mesh(_mesh: Dictionary) -> int:
		return 1

	func add_rigid3d_texture(_texture: Dictionary) -> int:
		return 2

	func release_rigid3d_resource(_handle: int) -> int:
		return OK


# Runs `work` inside the load of a .lifetimeprobe resource, on the loading thread.
class Probe extends ResourceFormatLoader:
	var work: Callable
	var thread := 0

	func _get_recognized_extensions() -> PackedStringArray:
		return PackedStringArray(["lifetimeprobe"])

	func _load(_path, _original_path, _use_sub_threads, _cache_mode) -> Variant:
		thread = OS.get_thread_caller_id()
		return work.call()


var version := 0
var kind := ""
var capture: Object
var armed := {}
var peer: WebSocketPeer
var seen: Array[bool] = []  # One entry per completed capture: whether it had a view.
var camera: Camera3D
var plate: ArrayMesh  # The mesh of `a`.
var quad: ArrayMesh  # The mesh of `b`.
var a: MeshInstance3D
var b: MeshInstance3D
var image: Image
var texture: ImageTexture  # Version 3 only: drawn by `b`.
# Holds the only reference to the first adapter, so that clearing it frees it.
var holder := []
var newer: RefCounted
var handled := false
var taken := true
var registered := false
var reloaded := Semaphore.new()


func _initialize() -> void:
	_run.call_deferred()


func _fail(reason: String) -> bool:
	printerr("rigid3d lifetime ", version, " ", kind, ": ", reason)
	quit(1)
	return false


func _run() -> void:
	Engine.max_fps = 60  # Every wait below counts frames.
	version = OS.get_environment("GRC_RIGID3D").to_int()
	kind = OS.get_environment("RIGID3D_LIFETIME_CASE")
	if not await _arm():
		return
	_make_scene()
	await process_frame
	await process_frame
	var passed := false
	if kind == "capture-first":
		passed = await _capture_first()
	elif kind == "capture-gone":
		passed = await _capture_gone()
	elif kind == "capture-gone-changed":
		passed = await _capture_gone_changed()
	elif kind == "direct-view":
		passed = await _direct_view()
	else:
		passed = await _case()
	if not passed:
		return
	holder.clear()
	newer = null
	peer.close()
	if capture.call("disarm", {"linger_ms": 0}) != OK:
		_fail("disarm refused")
		return
	for tick in LIMIT:
		await process_frame
		if armed.is_empty():
			print("verified adapter lifetime ", kind)
			quit()
			return
	_fail("disarm timeout")


func _arm() -> bool:
	if GDExtensionManager.load_extension(OS.get_environment("GRC_EXTENSION")) != OK:
		return _fail("extension load failed")
	capture = Engine.get_singleton("RenderStreamCapture")
	# Methods, not lambdas: the capture is freed after this script, and a lambda
	# it still holds then can corrupt the heap at exit.
	capture.connect("armed", _on_armed)
	capture.connect("disarmed", _on_disarmed)
	capture.connect("arm_failed", _on_arm_failed)
	# Connected before any case's handler, so it records a capture first.
	capture.connect("capture_sample", _sampled)
	capture.connect("capture_refused", _refused)
	var standby := false
	for tick in LIMIT:
		await process_frame
		if capture.call("state").state == "standby":
			standby = true
			break
	if not standby:
		return _fail("standby timeout")
	if capture.call("arm", {"GRC_SHADER_POLICY": "parametersOnly", "GRC_CAPTURE_FRAMES": "1"}) != OK:
		return _fail("arm refused: %s" % [capture.call("state")])
	for tick in LIMIT:
		await process_frame
		if not armed.is_empty():
			return await _connect_peer()
	return _fail("arm timeout")


func _on_armed(info: Dictionary) -> void:
	armed = info


func _on_disarmed(_info: Dictionary) -> void:
	armed = {}


func _on_arm_failed(reason: String) -> void:
	_fail("arm failed: " + reason)


func _sampled(_info: Dictionary) -> void:
	seen.append(true)


func _refused(info: Dictionary) -> void:
	if info.reason == "rigid3d-invalid-view":
		seen.append(false)
	else:
		_fail("capture refused: " + info.reason)


func _connect_peer() -> bool:
	var hello := FileAccess.get_file_as_string("res://hello_v%d.txt" % version if version > 1 else "res://hello.txt")
	if version > 1:
		hello = hello.replace('"token":null', '"token":"%s"' % armed.token)
	peer = WebSocketPeer.new()
	peer.supported_protocols = PackedStringArray(["render-stream.24"])
	peer.inbound_buffer_size = 16777216
	if hello.is_empty() or peer.connect_to_url("ws://%s/render-stream" % armed.listen) != OK:
		return _fail("could not connect")
	for tick in LIMIT:
		await process_frame
		peer.poll()
		if peer.get_ready_state() == WebSocketPeer.STATE_OPEN:
			if peer.send(hello.to_utf8_buffer(), WebSocketPeer.WRITE_MODE_TEXT) != OK:
				return _fail("could not send hello")
			return true
	return _fail("connection timeout: " + peer.get_close_reason())


func _make_scene() -> void:
	camera = Camera3D.new()
	camera.set_perspective(90, 0.1, 20)
	camera.position = Vector3(0, 0, 4)
	root.add_child(camera)
	camera.make_current()
	image = Image.create(4, 4, false, Image.FORMAT_RGBA8)
	image.fill(Color.WHITE)
	texture = ImageTexture.create_from_image(image)
	plate = _quad(1.0)
	quad = _quad(0.5)
	a = _instance(plate, _flat(Color.RED), Vector3(-1, 0, 0))
	var second := _flat(Color.BLUE)
	if version == 3:
		second.transparency = BaseMaterial3D.TRANSPARENCY_ALPHA_SCISSOR
		second.alpha_scissor_threshold = 0.5
		second.albedo_texture = texture
		second.texture_filter = BaseMaterial3D.TEXTURE_FILTER_NEAREST
		second.texture_repeat = false
	b = _instance(quad, second, Vector3(1, 0, -1))


func _quad(half: float) -> ArrayMesh:
	var arrays := []
	arrays.resize(Mesh.ARRAY_MAX)
	arrays[Mesh.ARRAY_VERTEX] = PackedVector3Array([
		Vector3(-half, 1, 0), Vector3(half, 1, 0), Vector3(half, -1, 0), Vector3(-half, -1, 0),
	])
	arrays[Mesh.ARRAY_TEX_UV] = PackedVector2Array([
		Vector2(0, 0), Vector2(1, 0), Vector2(1, 1), Vector2(0, 1),
	])
	arrays[Mesh.ARRAY_INDEX] = PackedInt32Array([0, 1, 2, 0, 2, 3])
	var mesh := ArrayMesh.new()
	mesh.add_surface_from_arrays(Mesh.PRIMITIVE_TRIANGLES, arrays)
	return mesh


func _flat(color: Color) -> StandardMaterial3D:
	var material := StandardMaterial3D.new()
	material.shading_mode = BaseMaterial3D.SHADING_MODE_UNSHADED
	material.albedo_color = color
	return material


func _instance(mesh: ArrayMesh, material: StandardMaterial3D, at: Vector3) -> MeshInstance3D:
	var instance := MeshInstance3D.new()
	instance.mesh = mesh
	instance.material_override = material
	instance.position = at
	root.add_child(instance)
	return instance


func _new_adapter() -> RefCounted:
	if version == 4:
		return AdapterV4.new(capture)
	if version == 3:
		return AdapterV2.new(capture)
	return AdapterV1.new(capture)


func _register(adapter: RefCounted, instances: Array) -> bool:
	if not adapter.register_view(camera, instances):
		return _fail("registration refused: " + adapter.last_refusal)
	return true


func _frames(count: int) -> void:
	for tick in count:
		await process_frame
		peer.poll()
		while peer.get_available_packet_count() > 0:
			peer.get_packet()


# Every capture recorded in `seen`, past the first `late` ones, has a view or has none.
func _check(view: bool, what: String, late := 0) -> bool:
	var entries := seen.slice(late)
	if entries.size() < 3 or entries.count(view) != entries.size():
		return _fail("%s: expected %s, captures had a view: %s" % [
			what, "a view" if view else "no view", seen])
	return true


func _expect(view: bool, what: String, late := 0) -> bool:
	seen.clear()
	await _frames(8)
	return _check(view, what, late)


# Runs `handler` inside the next `capture_sample`, then lets further captures
# happen. The handler clears `seen`, so only captures after it are judged.
func _in_sample(handler: Callable) -> bool:
	capture.connect("capture_sample", handler, CONNECT_ONE_SHOT)
	for tick in LIMIT:
		await _frames(1)
		if handled:
			break
	if not handled:
		return _fail("no capture_sample reached the handler")
	await _frames(8)
	return true


func _done_in_sample() -> void:
	seen.clear()
	handled = true


# Registers the first adapter, which `holder` alone then holds. In a function of
# its own: a running function can keep a temporary copy of what it passed on.
func _register_first() -> bool:
	holder.append(_new_adapter())
	return _register(holder[0], [a, b])


# The first adapter's refusal, for a case that frees it afterwards: read in an
# `if` condition of that case itself, a temporary would keep the adapter.
func _first_refusal() -> String:
	return holder[0].last_refusal


# Drops the only reference to the first adapter and requires that it went away.
func _free_first() -> bool:
	var weak: WeakRef = weakref(holder[0])
	holder.clear()
	if weak.get_ref() != null:
		return _fail("the adapter was not freed")
	return true


# Frees the first adapter on another thread. Its deferred clear is still queued
# when this returns.
func _free_on_thread() -> bool:
	var weak: WeakRef = weakref(holder[0])
	var drop := func() -> void: holder.clear()
	var thread := Thread.new()
	if thread.start(drop) != OK:
		return _fail("thread start")
	thread.wait_to_finish()
	if weak.get_ref() != null:
		return _fail("the thread did not free the adapter")
	return true


# Runs `work` inside a resource load on a loader thread. The load has run when
# this returns, and the main thread has run no frame meanwhile.
func _in_load(work: Callable, mode := ResourceLoader.CACHE_MODE_REUSE) -> bool:
	var probe := Probe.new()
	probe.work = work
	ResourceLoader.add_resource_format_loader(probe, true)
	var requested := ResourceLoader.load_threaded_request(PROBE_PATH, "", false, mode)
	var loaded: Resource = null
	if requested == OK:
		loaded = ResourceLoader.load_threaded_get(PROBE_PATH)
	ResourceLoader.remove_resource_format_loader(probe)
	if loaded == null:
		return _fail("threaded load failed: %d" % requested)
	if probe.thread == 0 or probe.thread == OS.get_main_thread_id():
		return _fail("the load did not run on a loader thread")
	return true


# Drops the only reference to the first adapter inside a resource load.
func _free_in_load() -> bool:
	var weak: WeakRef = weakref(holder[0])
	var drop := func() -> Resource:
		holder.clear()
		return Resource.new()
	if not _in_load(drop):
		return false
	if weak.get_ref() != null:
		return _fail("the load did not free the adapter")
	return true


# emit_changed() is not passed on inside a load, so the signal is emitted itself.
func _signal_in_load() -> Resource:
	plate.changed.emit()
	return Resource.new()


func _new_plate() -> Resource:
	return _quad(0.75)


func _new_texture() -> Resource:
	var other := Image.create(4, 4, false, Image.FORMAT_RGBA8)
	other.fill(Color.RED)
	return ImageTexture.create_from_image(other)


# Reloads `resource` from `make` on a loader thread. The engine copies the loaded
# resource into the cached one, which signals `changed` on that thread, after the
# load has reported its result.
func _reload_refuses(resource: Resource, make: Callable, refusal: String) -> bool:
	resource.take_over_path(PROBE_PATH)
	# Connected after the adapter's handler, so it runs when that one has run.
	resource.changed.connect(reloaded.post)
	if not _in_load(make, ResourceLoader.CACHE_MODE_REPLACE):
		return false
	var signalled := false
	for tick in 5000:
		signalled = reloaded.try_wait()
		if signalled:
			break
		# The copy can need the main thread to run rendering commands.
		RenderingServer.force_sync()
		OS.delay_msec(1)
	if not signalled:
		return _fail("the reload did not signal `changed`")
	return await _refused_after_load(refusal, "reloaded on a loader thread")


# One capture may still carry the old view. The refusal is the main thread's.
func _refused_after_load(refusal: String, what: String) -> bool:
	if not await _expect(false, what, 1):
		return false
	if holder[0].last_refusal != refusal:
		return _fail("expected '%s', got '%s'" % [refusal, holder[0].last_refusal])
	return true


# A replacement on a second object of the capture's class. The first adapter is on
# the singleton, and in version 3 it alone watches the plate.
func _two_handles() -> bool:
	var second: Object = ClassDB.instantiate("RenderStreamCapture")
	if second == null or second == capture:
		return _fail("no second capture object")
	var singleton := capture
	capture = second
	newer = _new_adapter()
	capture = singleton
	if not _register(newer, [b]):
		return false
	if version == 3:
		_edit_mesh()
		if _first_refusal() != "mesh changed":
			return _fail("old adapter kept its list: '%s'" % _first_refusal())
		if not await _expect(true, "the first adapter's mesh changed"):
			return false
	if not _free_first() or not await _expect(true, "freed after a registration on the second object"):
		return false
	newer = null
	second.free()
	return true


# A typed argument would refuse the freed stand-in. On the deferred path the
# engine reports that even in a release template, and the runner reads the log.
func _capture_first() -> bool:
	var real := capture
	for on_thread in [false, true]:
		var stand := Stand.new()
		capture = stand
		if not _register_first():
			return false
		if on_thread:
			if not _free_on_thread():
				return false
			stand.free()
		else:
			stand.free()
			if not _free_first():
				return false
		await _frames(4)
	capture = real
	return true


# What some cases ask of the first adapter. Each in a function of its
# own, as _first_refusal() is.
func _teardown_first() -> void:
	holder[0].teardown()


func _register_first_again() -> bool:
	return holder[0].register_view(camera, [a, b])


# The connections of the plate's `changed` to the first adapter.
func _first_watches() -> int:
	var count := 0
	for connection in plate.changed.get_connections():
		if connection.callable.get_object_id() == holder[0].get_instance_id():
			count += 1
	return count


# The capture goes first and the adapter stays, on a stand-in as above.
func _capture_gone() -> bool:
	var real := capture
	var stand := Stand.new()
	capture = stand
	if not _register_first():
		return false
	stand.free()
	_teardown_first()
	if _register_first_again():
		return _fail("registered after the capture was freed")
	if _first_refusal() != "missing capture":
		return _fail("expected 'missing capture', got '%s'" % _first_refusal())
	if not _free_first():
		return false
	await _frames(4)
	capture = real
	return true


# A surviving adapter hears `changed` once its capture is gone: first as a loader
# thread left it for the main thread, then emitted on the main thread.
func _capture_gone_changed() -> bool:
	var real := capture
	for in_load in [true, false]:
		var stand := Stand.new()
		capture = stand
		if not _register_first():
			return false
		if _first_watches() != 1:
			return _fail("the plate is not watched")
		# No frame runs between a load and the free below.
		if in_load and not _in_load(_signal_in_load):
			return false
		stand.free()
		if not in_load:
			plate.changed.emit()
		await _frames(4)
		if _first_refusal() != "mesh changed":
			return _fail("expected 'mesh changed', got '%s'" % _first_refusal())
		if _first_watches() != 0:
			return _fail("the plate is still watched")
		if not _free_first():
			return false
	capture = real
	return true


# Waits for the first capture with a view, then requires that they all have one.
func _view_up(what: String) -> bool:
	for tick in LIMIT:
		await _frames(1)
		if seen.has(true):
			break
	return await _expect(true, what)


# No registration by an adapter comes first, so the capture has no number.
func _direct_view() -> bool:
	if capture.has_meta(AdapterV1.VIEW_NUMBER):
		return _fail("an adapter has registered on this capture")
	if not await _set_direct_view():
		return false
	newer = _new_adapter()
	newer.teardown()
	return await _expect(true, "teardown of an adapter that never registered")


# Sets a view with set_rigid3d_view and waits for the captures to carry it.
func _set_direct_view() -> bool:
	var view := {
		"camera": camera.global_transform,
		"fov": camera.fov, "near": camera.near, "far": camera.far,
		"meshes": [],
	}
	if version == 3:
		view.merge({"textures": [], "objects": []})
	var result: int = capture.call("set_rigid3d_view", view)
	if result != OK:
		return _fail("direct view refused: %d" % result)
	return await _view_up("direct view")


# teardown() and the first view gone, then a direct view in its place.
func _torn_then_direct() -> bool:
	_teardown_first()
	if not await _expect(false, "torn down"):
		return false
	return await _set_direct_view()


# Frees the first adapter, which has given its registration up, over a direct view.
func _direct_view_outlives_first() -> bool:
	if not _free_first():
		return false
	return await _expect(true, "freed over a direct view")


func _case() -> bool:
	if not _register_first():
		return false
	if not await _view_up("first registration"):
		return false

	match kind:
		"freed":
			if not _free_first():
				return false
			return await _expect(false, "freed")
		"replaced":
			newer = _new_adapter()
			if not _register(newer, [a, b]) or not _free_first():
				return false
			return await _expect(true, "freed after a newer registration")
		"thread-freed":
			if not _free_on_thread():
				return false
			# One capture may still carry the old view.
			return await _expect(false, "freed on a thread", 1)
		"thread-replaced":
			if not _free_on_thread():
				return false
			newer = _new_adapter()
			if not _register(newer, [a, b]):
				return false
			return await _expect(true, "replaced before the flush")
		"sample-freed":
			var freed := func(_info: Dictionary) -> void:
				_free_first()
				_done_in_sample()
			if not await _in_sample(freed):
				return false
			return _check(false, "freed in the handler")
		"sample-notify":
			if not await _refused_in_sample(_notify, "capture refused view (44)"):
				return false
			return _check(false, "refused notify in the handler")
		"sample-refused":
			if not await _refused_in_sample(_notify_hidden, "hidden mesh"):
				return false
			return _check(false, "adapter refusal in the handler")
		"register-after":
			return await _register_after(_notify, "capture refused view (44)", false)
		"reregister":
			if not await _register_after(_notify, "", true):
				return false
			# The success overwrote the refusal, so it is read from the answer.
			if taken:
				return _fail("the notify inside the handler was not refused")
			return true
		"two-handles":
			return await _two_handles()
		"old-teardown":
			newer = _new_adapter()
			if not _register(newer, [a, b]):
				return false
			_teardown_first()
			return await _expect(true, "torn down after a newer registration")
		"old-refused":
			newer = _new_adapter()
			if not _register(newer, [a, b]):
				return false
			_notify_hidden()
			if taken or _first_refusal() != "hidden mesh":
				return _fail("expected 'hidden mesh', got '%s'" % _first_refusal())
			return await _expect(true, "refused after a newer registration")
		"new-refused":
			newer = _new_adapter()
			b.visible = false
			var accepted: bool = newer.register_view(camera, [a, b])
			b.visible = true
			if accepted or newer.last_refusal != "hidden mesh":
				return _fail("expected 'hidden mesh', got '%s'" % newer.last_refusal)
			return await _expect(true, "a newer adapter's first registration refused")
		"sample-old-teardown":
			newer = _new_adapter()
			if not _register(newer, [a, b]):
				return false
			var torn := func(_info: Dictionary) -> void:
				_teardown_first()
				_done_in_sample()
			if not await _in_sample(torn):
				return false
			return _check(true, "torn down in the handler after a newer registration")
		"torn-direct-teardown":
			if not await _torn_then_direct():
				return false
			_teardown_first()
			return await _expect(true, "torn down again over a direct view")
		"torn-direct-freed":
			if not await _torn_then_direct():
				return false
			return await _direct_view_outlives_first()
		"refused-busy-direct-freed":
			if not await _refused_in_sample(_notify, "capture refused view (44)"):
				return false
			# The late clear has run: the refused adapter's view is gone.
			if not _check(false, "refused notify in the handler") or not await _set_direct_view():
				return false
			return await _direct_view_outlives_first()
		"refused-invalid-direct-freed":
			var fov := camera.fov
			camera.fov = 60.0
			_notify()
			camera.fov = fov
			if taken or _first_refusal() != "capture refused view (31)":
				return _fail("expected a 31 refusal, got '%s'" % _first_refusal())
			if not await _expect(false, "refused with 31") or not await _set_direct_view():
				return false
			return await _direct_view_outlives_first()
		"loader-freed":
			if not _free_in_load():
				return false
			# One capture may still carry the old view.
			return await _expect(false, "freed in a load", 1)
		"loader-replaced":
			if not _free_in_load():
				return false
			newer = _new_adapter()
			if not _register(newer, [a, b]):
				return false
			return await _expect(true, "replaced before the load's clear was run")
		"loader-changed":
			if not _in_load(_signal_in_load):
				return false
			return await _refused_after_load("mesh changed", "changed in a load")
		"loader-reload-mesh":
			return await _reload_refuses(plate, _new_plate, "mesh changed")
		"loader-reload-texture":
			return await _reload_refuses(texture, _new_texture, "texture changed")
		"old-changed":
			newer = _new_adapter()
			if not _register(newer, [b]):
				return false
			_edit_mesh()
			if holder[0].last_refusal != "mesh changed":
				return _fail("old adapter kept its list: '%s'" % holder[0].last_refusal)
			return await _expect(true, "replaced adapter's mesh changed")
		"thread-changed":
			var thread := Thread.new()
			if thread.start(plate.emit_changed) != OK:
				return _fail("thread start")
			thread.wait_to_finish()
			newer = _new_adapter()
			if not _register(newer, [b]) or not await _expect(true, "changed before the replacement"):
				return false
			if holder[0].last_refusal != "mesh changed":
				return _fail("the signal did not arrive: '%s'" % holder[0].last_refusal)
			return true
		"sample-mesh":
			if not await _refused_in_sample(_edit_mesh, "mesh changed"):
				return false
			return _check(false, "mesh edited in the handler")
		"sample-texture":
			if not await _refused_in_sample(_edit_texture, "texture changed"):
				return false
			return _check(false, "texture updated in the handler")
		"register-after-mesh":
			return await _register_after(_edit_mesh, "mesh changed", false)
		"register-after-texture":
			return await _register_after(_edit_texture, "texture changed", false)
	return _fail("unknown case")


func _notify() -> void:
	taken = holder[0].notify_changed()


# A notify that the adapter's own check refuses.
func _notify_hidden() -> void:
	b.visible = false
	_notify()
	b.visible = true


func _edit_mesh() -> void:
	plate.surface_set_material(0, _flat(Color.GREEN))


func _edit_texture() -> void:
	image.fill(Color.RED)
	texture.update(image)


# Does `action` inside a handler and requires the first adapter to have refused.
func _refused_in_sample(action: Callable, refusal: String) -> bool:
	var handler := func(_info: Dictionary) -> void:
		action.call()
		_done_in_sample()
	if not await _in_sample(handler):
		return false
	if holder[0].last_refusal != refusal:
		return _fail("expected '%s', got '%s'" % [refusal, holder[0].last_refusal])
	return true


# `action` leaves a deferred clear behind, and a registration queued ahead of it
# runs first: by a newer adapter, or by the same one with `same`. The newer view
# must survive the clear. With `same` the refusal is overwritten by the success.
func _register_after(action: Callable, refusal: String, same: bool) -> bool:
	var later := func(_info: Dictionary) -> void:
		if not same:
			newer = _new_adapter()
		var adapter: RefCounted = holder[0] if same else newer
		registered = adapter.register_view(camera, [a, b])
	# Connected first, so its deferred call enters the queue before the clear.
	capture.connect("capture_sample", later, CONNECT_DEFERRED | CONNECT_ONE_SHOT)
	if not await _refused_in_sample(action, refusal):
		return false
	if not registered:
		return _fail("the registration after the handler was refused")
	return _check(true, "registered after the handler")
