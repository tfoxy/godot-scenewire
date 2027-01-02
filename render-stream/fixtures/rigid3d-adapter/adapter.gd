extends RefCounted

## The caller authorizes the complete ordered list, including occluded geometry.
## Register after arming, then notify in the same callback as each scene/HUD change.
## A refusal drops the list. Recovery always requires a fresh registration.
## The adapter judges only values readable at the call and never writes scene
## or renderer state. A renderer that no longer matches those values, such as
## after a move with transform notifications suppressed or ignored, is the
## caller's responsibility and needs rendered checks.
## Overlapping quads of different colors in the same plane are also the caller's
## responsibility. Their draw order is not sent, so the receiver may show either.
##
## An adapter freed without teardown() clears the view it registered. The capture
## takes no clear while a `capture_sample` handler runs or off the main thread. In
## a handler the adapter clears at the main thread's next flush of deferred calls,
## and the picture whose handler was running, captured before, may still be sent.
## From another thread, a resource loading thread included, the clear is left for
## the main thread, which runs it at the next SceneTree `process_frame`. One more
## picture can be captured with the old view, since the frame can be past that
## signal already. When its capture has been freed, an adapter makes no call to
## it: notify_changed() refuses with "missing capture", and teardown() and a
## `changed` signal forget only the adapter's own state.
##
## teardown() and a refusal end this adapter's registration and clear only the
## view it registered. Accepted registrations are numbered per capture, so no
## clear, late or not, removes a newer one, by this adapter or another. An adapter
## without a registration, because it never had one or teardown() or a refusal
## ended it, starts no clear: its refusal leaves an older adapter's view up, and a
## view set with set_rigid3d_view directly stays. Such a direct view is removed by
## the adapter's clear if it was set while the adapter was still registered, or
## before a clear left for later has run.
##
## For refusals, this holds for those of the adapter's own checks and for the
## capture's 44 and 2. When the capture refuses a malformed view (31), it drops
## the current view, whoever registered it. An adapter can reach 31 although it
## checks its values first, because it leaves some exact values to the capture:
## in both versions fov, near and far, and a camera or mesh instance that is
## scaled, mirrored or too far from the origin; in version 1 also the shape,
## size and index order of a quad and which color it has; in version 3 also the
## session's payload size limit and texture formats.

# The capture's metadata holding the number of the last accepted registration.
const VIEW_NUMBER := &"rigid3d_view_number"

# Calls left by threads other than the main one, for _run_queued. A Callable
# holds its object by id, so an adapter is not kept alive, and the capture is an
# engine-owned Object, which a reference here does not keep alive either.
static var _queued: Array[Callable] = []
static var _queued_mutex := Mutex.new()

var last_refusal := ""
var _capture: Object
var _camera: Camera3D
var _meshes: Array[MeshInstance3D] = []
var _material_defaults := StandardMaterial3D.new()
var _geometry_defaults := {}
# The number of this adapter's registration, 0 when it has none.
var _view_number := 0
# This file's script, also for a subclass, whose script does not count the static functions
# it inherits as its own. Keeps the static _clear_view alive for a deferred call.
var _script: Script


func _init(capture: Object) -> void:
	# Every RenderStreamCapture object drives the one registration, but the number
	# is kept on an object, so all adapters use the engine's singleton.
	if (is_instance_valid(capture) and capture.get_class() == "RenderStreamCapture"
			and Engine.has_singleton("RenderStreamCapture")):
		capture = Engine.get_singleton("RenderStreamCapture")
	_capture = capture
	_script = get_script()
	while _script.get_base_script() != null:
		_script = _script.get_base_script()


# Freed without teardown(). `self` is null here, as nothing can reference a dying
# object, so only members and static functions work. Godot 4.1 makes a plain call of a
# static function through `self`, so the call goes through the script.
func _notification(what: int) -> void:
	if what == NOTIFICATION_PREDELETE and _view_number > 0:
		_script.call("_clear_view", _capture, _view_number, _script)


func register_view(camera: Variant, meshes: Array) -> bool:
	if typeof(camera) != TYPE_OBJECT or not is_instance_valid(camera) or not camera is Camera3D:
		return _refuse("missing camera")
	if meshes.size() > 2:
		return _refuse("too many meshes")
	_camera = camera
	_meshes.clear()
	for instance in meshes:
		if (typeof(instance) != TYPE_OBJECT or not is_instance_valid(instance)
				or not instance is MeshInstance3D):
			return _refuse("missing mesh instance")
		_meshes.append(instance)
	return notify_changed()


func notify_changed() -> bool:
	if not is_instance_valid(_capture):
		return _refuse("missing capture")
	if not is_instance_valid(_camera) or not _camera.is_inside_tree():
		return _refuse("missing camera")
	# Subclasses can draw or move in ways that the base class does not report.
	if _camera.get_class() != "Camera3D":
		return _refuse("expected exact Camera3D")
	var root := _camera.get_tree().root
	if _camera.get_viewport() != root or root.get_camera_3d() != _camera:
		return _refuse("camera is not current in the root viewport")
	if (root.disable_3d or root.debug_draw != Viewport.DEBUG_DRAW_DISABLED
			or root.transparent_bg or root.use_xr):
		return _refuse("unsupported root rendering")
	# Scaling can enlarge the drawn picture while both sizes below still match.
	if root.content_scale_mode != Window.CONTENT_SCALE_MODE_DISABLED:
		return _refuse("root content scaling")
	if root.size != Vector2i(640, 360) or root.get_visible_rect().size != Vector2(640, 360):
		return _refuse("expected 640x360 root")
	var world := root.find_world_3d()
	if (_camera.environment != null or _camera.attributes != null
			or ("compositor" in _camera and _camera.get("compositor") != null)
			or world.environment != null or world.fallback_environment != null
			or world.camera_attributes != null):
		return _refuse("unsupported view environment")
	var camera_reason := _unsupported_pose(_camera)
	if not camera_reason.is_empty():
		return _refuse(camera_reason)
	if (_camera.projection != Camera3D.PROJECTION_PERSPECTIVE
			or _camera.keep_aspect != Camera3D.KEEP_HEIGHT):
		return _refuse("expected perspective KEEP_HEIGHT")
	if _camera.h_offset != 0.0 or _camera.v_offset != 0.0:
		return _refuse("camera offset")

	var surfaces := []
	for instance in _meshes:
		if not is_instance_valid(instance) or not instance.is_inside_tree():
			return _refuse("missing mesh instance")
		if instance.get_class() != "MeshInstance3D":
			return _refuse("expected exact MeshInstance3D")
		if not instance.is_visible_in_tree():
			return _refuse("hidden mesh")
		if instance.get_world_3d() != world:
			return _refuse("different World3D")
		var reason := _unsupported_pose(instance)
		if not reason.is_empty():
			return _refuse(reason)
		if (instance.layers & _camera.cull_mask) == 0:
			return _refuse("unmatched layer")
		var mesh := instance.mesh as ArrayMesh
		if (mesh == null or mesh.get_class() != "ArrayMesh"
				or mesh.get_surface_count() != 1 or mesh.get_blend_shape_count() != 0
				or mesh.surface_get_primitive_type(0) != Mesh.PRIMITIVE_TRIANGLES
				or mesh.surface_get_array_len(0) != 4 or mesh.surface_get_array_index_len(0) != 6):
			return _refuse("expected one indexed ArrayMesh quad")
		if instance.get_base() != mesh.get_rid():
			return _refuse("mesh base mismatch")
		if mesh.custom_aabb != AABB():
			return _refuse("custom mesh bounds")
		if mesh.shadow_mesh != null:
			return _refuse("alternate shadow mesh")
		# Godot 4.5 exposes LODs separately from surface_get_arrays().
		# Read the stored surface to avoid the server getter's cyclic LOD array.
		var stored: Array = mesh.get("_surfaces")
		if stored.size() != 1 or stored[0].has("lods"):
			return _refuse("expected one surface without LODs")
		if (instance.skin != null
				or (instance.has_method("get_skin_reference") and instance.call("get_skin_reference") != null)
				or (not instance.skeleton.is_empty()
					and instance.get_node_or_null(instance.skeleton) is Skeleton3D)):
			return _refuse("skinned mesh")
		# The renderer can drop this override while the node still reports it.
		if instance.get_surface_override_material(0) != null:
			return _refuse("surface material override")
		if mesh.surface_get_material(0) is ShaderMaterial:
			return _refuse("surface shader")
		var material := instance.get_active_material(0) as StandardMaterial3D
		reason = _unsupported_state(instance, material)
		if not reason.is_empty():
			return _refuse(reason)
		var arrays := mesh.surface_get_arrays(0)
		if (arrays.size() != Mesh.ARRAY_MAX or arrays[Mesh.ARRAY_BONES] != null
				or not arrays[Mesh.ARRAY_VERTEX] is PackedVector3Array):
			return _refuse("expected rigid mesh arrays")
		# A vertex-region update can leave the original culling bounds behind.
		var bounds := mesh.get_aabb()
		for vertex in arrays[Mesh.ARRAY_VERTEX]:
			if not bounds.is_finite() or not bounds.has_point(vertex):
				return _refuse("mesh bounds exclude vertices")
		surfaces.append({
			"transform": instance.global_transform,
			"vertices": arrays[Mesh.ARRAY_VERTEX],
			"indices": arrays[Mesh.ARRAY_INDEX],
			"color": material.albedo_color,
		})

	# Capture checks the exact values and invalidates on malformed geometry.
	var result: int = _capture.call("set_rigid3d_view", {
		"camera": _camera.global_transform,
		"fov": _camera.fov, "near": _camera.near, "far": _camera.far,
		"meshes": surfaces,
	})
	return _accept_view(result)


# Takes the capture's answer to a registration.
func _accept_view(result: int) -> bool:
	if result == OK:
		# Accepted on the main thread only. The connection stays for the life of
		# the process: it holds no object, and the tree is freed before scripts.
		var tree := Engine.get_main_loop() as SceneTree
		# Made from the script: Godot 4.1 binds a static function named alone to `self`.
		var run_queued := Callable(_script, "_run_queued")
		if not tree.process_frame.is_connected(run_queued):
			tree.process_frame.connect(run_queued)
		_view_number = _capture.get_meta(VIEW_NUMBER, 0) + 1
		_capture.set_meta(VIEW_NUMBER, _view_number)
		last_refusal = ""
		return true
	_clear()
	last_refusal = "capture refused view (%d)" % result
	var number := _give_up()
	# With 44 and 2 the capture keeps the previous view, which may be this adapter's.
	if (result == 44 or result == 2) and number > 0:
		_clear_view(_capture, number, _script)
	return false


# Ends the adapter's registration and returns its number, 0 without one. A clear
# takes the number with it, so one left for later still finds its view.
func _give_up() -> int:
	var number := _view_number
	_view_number = 0
	return number


# Clears the capture's view unless a registration numbered after `number` replaced
# it. Static, with all it uses passed in: it serves a dying adapter, and a
# call left for later must outlive one. `keep` only holds the script for that call.
# `capture` is untyped because it can be freed first, and a typed argument refuses
# a freed object at the call, before is_instance_valid can judge it.
static func _clear_view(capture: Variant, number: int, keep: Script) -> void:
	if OS.get_thread_caller_id() != OS.get_main_thread_id():
		_queue(Callable(keep, "_clear_view").bind(capture, number, keep))
		return
	if (not is_instance_valid(capture) or capture.get_meta(VIEW_NUMBER, 0) != number
			or capture.call("set_rigid3d_view", {}) != 44):
		return
	Callable(keep, "_clear_view").bind(capture, number, keep).call_deferred()


# Leaves a call for the main thread. call_deferred cannot do that: a thread that
# loads a resource has a queue of its own, which it flushes itself.
static func _queue(queued: Callable) -> void:
	_queued_mutex.lock()
	_queued.append(queued)
	_queued_mutex.unlock()


# Runs on the main thread at each process_frame and hands the calls to its
# deferred calls, which the tree runs right after the signal, before the frame is
# captured. There the engine skips the call of a freed adapter and reports a
# refused one.
static func _run_queued() -> void:
	_queued_mutex.lock()
	var calls := _queued.duplicate()
	_queued.clear()
	_queued_mutex.unlock()
	for queued in calls:
		queued.call_deferred()


func _unsupported_pose(node: Node3D) -> String:
	if not node.is_transform_notification_enabled():
		return "transform notifications disabled"
	# A top-level node breaks transform inheritance, but visibility still
	# follows the Node3D chain and deletion follows every parent.
	var ancestor: Node = node
	var inherits_pose := true
	var inherits_visibility := node is MeshInstance3D
	while ancestor != null:
		if ancestor.is_queued_for_deletion():
			return "queued for deletion"
		if ancestor is Node3D:
			if inherits_visibility and not ancestor.visibility_parent.is_empty():
				return "visibility parent"
			if (inherits_pose and ancestor.has_method("is_physics_interpolated_and_enabled")
					and ancestor.call("is_physics_interpolated_and_enabled")):
				return "interpolated pose"
			if ancestor.top_level:
				inherits_pose = false
		else:
			inherits_pose = false
			inherits_visibility = false
		ancestor = ancestor.get_parent()
	return ""


# The receiver creates fresh instances. Only the active material's flat color
# and unshaded mode travel with the geometry, so all other stored rendering
# properties must match those defaults, including newly added properties.
func _unsupported_state(instance: MeshInstance3D, material: StandardMaterial3D) -> String:
	if _geometry_defaults.is_empty():
		var fresh := MeshInstance3D.new()
		# Include inherited sorting properties. Layers are checked against
		# the camera above, and the active material is checked below.
		for base in ["GeometryInstance3D", "VisualInstance3D"]:
			for prop in ClassDB.class_get_property_list(base, true):
				var field := String(prop.name)
				if (prop.usage & PROPERTY_USAGE_STORAGE) and field not in ["material_override", "layers"]:
					_geometry_defaults[field] = fresh.get(field)
		fresh.free()
	for key in _geometry_defaults:
		if instance.get(key) != _geometry_defaults[key]:
			return "unsupported geometry property: " + String(key)
	for prop in instance.get_property_list():
		if String(prop.name).begins_with("instance_shader_parameters/"):
			return "instance shader parameter"
	if (material == null or material.get_class() != "StandardMaterial3D"
			or material.shading_mode != BaseMaterial3D.SHADING_MODE_UNSHADED
			or material.albedo_color.a != 1.0):
		return "expected opaque unshaded StandardMaterial3D"
	# Some texture slots lose their storage flag in unshaded mode.
	for slot in BaseMaterial3D.TEXTURE_MAX:
		if material.get_texture(slot) != null:
			return "textured material"
	for prop in material.get_property_list():
		if not (prop.usage & PROPERTY_USAGE_STORAGE):
			continue
		var key := String(prop.name)
		if key in ["shading_mode", "albedo_color", "resource_name", "resource_path",
				"resource_local_to_scene", "resource_scene_unique_id"]:
			continue
		if material.get(key) != _material_defaults.get(key):
			return "unsupported material property: " + key
	# Unshaded materials also hide feature switches such as emission.
	for feature in BaseMaterial3D.FEATURE_MAX:
		if material.get_feature(feature) != _material_defaults.get_feature(feature):
			return "unsupported material feature"
	return ""


func _clear() -> void:
	_camera = null
	_meshes.clear()


func teardown() -> void:
	_clear()
	var number := _give_up()
	if number > 0:
		_clear_view(_capture, number, _script)


func _refuse(reason: String) -> bool:
	teardown()
	last_refusal = reason
	return false
