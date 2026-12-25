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
var last_refusal := ""
var _capture: Object
var _camera: Camera3D
var _meshes: Array[MeshInstance3D] = []
var _material_defaults := StandardMaterial3D.new()
var _geometry_defaults := {}


func _init(capture: Object) -> void:
	_capture = capture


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
	if (_camera.environment != null or _camera.attributes != null or _camera.compositor != null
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
		if (instance.skin != null or instance.get_skin_reference() != null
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
	if result != OK:
		_clear()
		last_refusal = "capture refused view (%d)" % result
		return false
	last_refusal = ""
	return true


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
			if inherits_pose and ancestor.is_physics_interpolated_and_enabled():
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
	_capture.call("set_rigid3d_view", {})


func _refuse(reason: String) -> bool:
	teardown()
	last_refusal = reason
	return false
