extends "adapter.gd"

## Registration for a host started with GRC_RIGID3D=3: up to four objects that
## share meshes and textures. The calling contract is version 1's (adapter.gd):
## register after arming, then notify in the same callback as each scene or HUD
## change. A refusal drops the whole list, and recovery always requires a fresh
## registration. To take an object out, register the shorter list.
##
## An object draws with its geometry-wide material override, else with its
## mesh's own material. Materials are read anew at each notify, so a changed
## color or override needs no signal. A mesh's arrays and a texture's pixels are
## read once, when an object of the registered view first uses the resource, and
## kept only while an object of the view uses it. While kept, the resource's
## `changed` signal drops the registration; giving a mesh in use another material
## of its own emits it too. A signal emitted on another thread drops it at the
## main thread's next `process_frame`, unless the resource was released in
## between, even if it is in use again by then. After another adapter registered,
## the signal drops only this adapter's own list and leaves the newer view.
##
## The caller is responsible for edits that emit no signal, such as a mesh or
## texture update made directly through RenderingServer, or an emit_changed()
## inside a resource load on another thread, which the engine does not pass on:
## what was read before the edit is what is sent. A mesh embedded in a file can also
## be read anew in place by a load of that file with CACHE_MODE_REPLACE, without a
## signal. teardown() forgets what was read. As in version 1, overlapping surfaces
## of different colors in the same plane are also the caller's responsibility.
const MAX_OBJECTS := 4
const MAX_MESHES := 2
const MAX_TEXTURES := 2
const MAX_VERTICES := 1024
const MAX_INDICES := 3072
const MAX_SIDE := 256
const MESH_ARRAYS := [Mesh.ARRAY_VERTEX, Mesh.ARRAY_TEX_UV, Mesh.ARRAY_INDEX]

# What was read of each resource in use, as it is handed to the capture.
var _mesh_reads := {}
var _texture_reads := {}
# For each watched resource, the number of its watch and the callable connected
# to its `changed`.
var _watches := {}
# Numbers the watches, so that none is used twice.
var _watch_count := 0
var _plain_material := StandardMaterial3D.new()


func _init(capture: Object) -> void:
	super(capture)
	_plain_material.shading_mode = BaseMaterial3D.SHADING_MODE_UNSHADED


func register_view(camera: Variant, instances: Array) -> bool:
	if typeof(camera) != TYPE_OBJECT or not is_instance_valid(camera) or not camera is Camera3D:
		return _refuse("missing camera")
	if instances.size() > MAX_OBJECTS:
		return _refuse("too many objects")
	_camera = camera
	_meshes.clear()
	for instance in instances:
		if (typeof(instance) != TYPE_OBJECT or not is_instance_valid(instance)
				or not instance is MeshInstance3D):
			return _refuse("missing mesh instance")
		_meshes.append(instance)
	return notify_changed()


func notify_changed() -> bool:
	if not is_instance_valid(_capture):
		return _refuse("missing capture")
	var reason := _unsupported_view()
	if not reason.is_empty():
		return _refuse(reason)
	var world := _camera.get_tree().root.find_world_3d()
	# Each table is in order of first use, one entry per resource.
	var meshes: Array[ArrayMesh] = []
	var textures: Array[ImageTexture] = []
	var objects := []
	# A freed instance passes this loop, but could not be assigned to a typed variable.
	for entry in _meshes:
		reason = _unsupported_object(entry, world)
		if not reason.is_empty():
			return _refuse(reason)
		var instance := entry as MeshInstance3D
		var mesh := instance.mesh as ArrayMesh
		var active: Material = instance.material_override
		if active == null:
			active = mesh.surface_get_material(0)
		var material := active as StandardMaterial3D
		reason = _unsupported_material(material)
		if not reason.is_empty():
			return _refuse(reason)

		var mesh_index := meshes.find(mesh)
		if mesh_index < 0:
			if meshes.size() == MAX_MESHES:
				return _refuse("too many meshes")
			if not _mesh_reads.has(mesh):
				reason = _read_mesh(mesh)
				if not reason.is_empty():
					return _refuse(reason)
			mesh_index = meshes.size()
			meshes.append(mesh)

		var texture_index := -1
		if material.transparency == BaseMaterial3D.TRANSPARENCY_ALPHA_SCISSOR:
			var texture := material.albedo_texture as ImageTexture
			texture_index = textures.find(texture)
			if texture_index < 0:
				if textures.size() == MAX_TEXTURES:
					return _refuse("too many textures")
				if not _texture_reads.has(texture):
					reason = _read_texture(texture)
					if not reason.is_empty():
						return _refuse(reason)
				texture_index = textures.size()
				textures.append(texture)

		objects.append({
			"transform": instance.global_transform,
			"mesh": mesh_index,
			"color": material.albedo_color,
			"texture": texture_index,
		})
	_release(_mesh_reads, meshes)
	_release(_texture_reads, textures)

	# Capture checks the counts and values again and invalidates on a bad view.
	var result: int = _capture.call("set_rigid3d_view", {
		"camera": _camera.global_transform,
		"fov": _camera.fov, "near": _camera.near, "far": _camera.far,
		"meshes": meshes.map(func(mesh: ArrayMesh) -> Dictionary: return _mesh_reads[mesh]),
		"textures": textures.map(
				func(texture: ImageTexture) -> Dictionary: return _texture_reads[texture]),
		"objects": objects,
	})
	return _accept_view(result)


# Version 1's camera and root checks, which its notify_changed holds inline.
func _unsupported_view() -> String:
	if not is_instance_valid(_camera) or not _camera.is_inside_tree():
		return "missing camera"
	# Subclasses can draw or move in ways that the base class does not report.
	if _camera.get_class() != "Camera3D":
		return "expected exact Camera3D"
	var root := _camera.get_tree().root
	if _camera.get_viewport() != root or root.get_camera_3d() != _camera:
		return "camera is not current in the root viewport"
	if (root.disable_3d or root.debug_draw != Viewport.DEBUG_DRAW_DISABLED
			or root.transparent_bg or root.use_xr):
		return "unsupported root rendering"
	# Scaling can enlarge the drawn picture while both sizes below still match.
	if root.content_scale_mode != Window.CONTENT_SCALE_MODE_DISABLED:
		return "root content scaling"
	if root.size != Vector2i(640, 360) or root.get_visible_rect().size != Vector2(640, 360):
		return "expected 640x360 root"
	var world := root.find_world_3d()
	if (_camera.environment != null or _camera.attributes != null
			or ("compositor" in _camera and _camera.get("compositor") != null)
			or world.environment != null or world.fallback_environment != null
			or world.camera_attributes != null):
		return "unsupported view environment"
	var camera_reason := _unsupported_pose(_camera)
	if not camera_reason.is_empty():
		return camera_reason
	if (_camera.projection != Camera3D.PROJECTION_PERSPECTIVE
			or _camera.keep_aspect != Camera3D.KEEP_HEIGHT):
		return "expected perspective KEEP_HEIGHT"
	if _camera.h_offset != 0.0 or _camera.v_offset != 0.0:
		return "camera offset"
	return ""


# What can be read of an instance and its mesh without reading the arrays.
func _unsupported_object(instance: Variant, world: World3D) -> String:
	if not is_instance_valid(instance) or not instance.is_inside_tree():
		return "missing mesh instance"
	var node := instance as MeshInstance3D
	if node.get_class() != "MeshInstance3D":
		return "expected exact MeshInstance3D"
	if not node.is_visible_in_tree():
		return "hidden mesh"
	if node.get_world_3d() != world:
		return "different World3D"
	var reason := _unsupported_pose(node)
	if not reason.is_empty():
		return reason
	if (node.layers & _camera.cull_mask) == 0:
		return "unmatched layer"
	var mesh := node.mesh as ArrayMesh
	if (mesh == null or mesh.get_class() != "ArrayMesh" or mesh.get_surface_count() != 1
			or mesh.surface_get_primitive_type(0) != Mesh.PRIMITIVE_TRIANGLES):
		return "expected one ArrayMesh triangle surface"
	if mesh.get_blend_shape_count() != 0:
		return "blend shapes"
	if node.get_base() != mesh.get_rid():
		return "mesh base mismatch"
	if mesh.custom_aabb != AABB():
		return "custom mesh bounds"
	if mesh.shadow_mesh != null:
		return "alternate shadow mesh"
	# Godot 4.1 does not expose a skin that only the engine still holds, so that is not refused.
	if (node.skin != null
			or (node.has_method("get_skin_reference") and node.call("get_skin_reference") != null)
			or (not node.skeleton.is_empty()
				and node.get_node_or_null(node.skeleton) is Skeleton3D)):
		return "skinned mesh"
	# The renderer can drop this override while the node still reports it.
	if node.get_surface_override_material(0) != null:
		return "surface material override"
	if mesh.surface_get_material(0) is ShaderMaterial:
		return "surface shader"
	# Version 1's check of the geometry's stored properties and shader
	# parameters. The plain material passes its material half.
	return _unsupported_state(node, _plain_material)


# Flat: the albedo color. Cutout: one ImageTexture times that color, cut at 0.5.
# Both unshaded with back faces culled. Every other stored property has its
# default, including newly added properties.
func _unsupported_material(material: StandardMaterial3D) -> String:
	if (material == null or material.get_class() != "StandardMaterial3D"
			or material.shading_mode != BaseMaterial3D.SHADING_MODE_UNSHADED):
		return "expected unshaded StandardMaterial3D"
	var color := material.albedo_color
	if color.a != 1.0:
		return "translucent albedo color"
	for component in [color.r, color.g, color.b]:
		if not (component >= 0.0 and component <= 1.0):
			return "albedo color outside 0 to 1"
	var cutout := material.transparency == BaseMaterial3D.TRANSPARENCY_ALPHA_SCISSOR
	var judged := ["shading_mode", "albedo_color", "resource_name", "resource_path",
			"resource_local_to_scene", "resource_scene_unique_id"]
	if cutout:
		if material.alpha_scissor_threshold != 0.5:
			return "alpha scissor threshold"
		if material.texture_filter != BaseMaterial3D.TEXTURE_FILTER_NEAREST:
			return "expected nearest filter without mipmaps"
		if material.texture_repeat:
			return "texture repeat"
		var albedo := material.albedo_texture
		if albedo == null or albedo.get_class() != "ImageTexture":
			return "expected an ImageTexture albedo"
		judged.append_array(["transparency", "alpha_scissor_threshold", "albedo_texture",
				"texture_filter", "texture_repeat"])
	# Some texture slots lose their storage flag in unshaded mode.
	for slot in BaseMaterial3D.TEXTURE_MAX:
		if (material.get_texture(slot) != null
				and not (cutout and slot == BaseMaterial3D.TEXTURE_ALBEDO)):
			return "unsupported texture slot" if cutout else "textured flat material"
	for prop in material.get_property_list():
		if not (prop.usage & PROPERTY_USAGE_STORAGE):
			continue
		var key := String(prop.name)
		if key not in judged and material.get(key) != _material_defaults.get(key):
			return "unsupported material property: " + key
	# Unshaded materials also hide feature switches such as emission.
	for feature in BaseMaterial3D.FEATURE_MAX:
		if material.get_feature(feature) != _material_defaults.get_feature(feature):
			return "unsupported material feature"
	return ""


# Reads a mesh that passed _unsupported_object, and watches it from then on.
func _read_mesh(mesh: ArrayMesh) -> String:
	# Both lengths are readable without the arrays.
	if (mesh.surface_get_array_len(0) > MAX_VERTICES
			or mesh.surface_get_array_index_len(0) > MAX_INDICES):
		return "mesh vertex or index count"
	# Godot 4.5 exposes LODs separately from surface_get_arrays().
	# Read the stored surface to avoid the server getter's cyclic LOD array.
	var stored: Array = mesh.get("_surfaces")
	if stored.size() != 1 or stored[0].has("lods"):
		return "expected one surface without LODs"
	var arrays := mesh.surface_get_arrays(0)
	if (arrays.size() != Mesh.ARRAY_MAX
			or not arrays[Mesh.ARRAY_VERTEX] is PackedVector3Array
			or not arrays[Mesh.ARRAY_TEX_UV] is PackedVector2Array
			or not arrays[Mesh.ARRAY_INDEX] is PackedInt32Array):
		return "expected positions, UVs and indices"
	for slot in Mesh.ARRAY_MAX:
		if slot not in MESH_ARRAYS and typeof(arrays[slot]) != TYPE_NIL:
			return "unsupported mesh array"
	var vertices: PackedVector3Array = arrays[Mesh.ARRAY_VERTEX]
	var uvs: PackedVector2Array = arrays[Mesh.ARRAY_TEX_UV]
	var indices: PackedInt32Array = arrays[Mesh.ARRAY_INDEX]
	if (vertices.size() < 3 or uvs.size() != vertices.size()
			or indices.size() < 3 or indices.size() % 3 != 0):
		return "mesh vertex or index count"
	# The comparisons are false for NaN, so it is refused with the infinities.
	for vertex in vertices:
		var reach := vertex.abs()
		if not (reach.x <= 4.0 and reach.y <= 4.0 and reach.z <= 4.0):
			return "mesh value out of range"
	for uv in uvs:
		if not (uv.x >= 0.0 and uv.x <= 1.0 and uv.y >= 0.0 and uv.y <= 1.0):
			return "mesh value out of range"
	for index in indices:
		if index < 0 or index >= vertices.size():
			return "mesh value out of range"
	# A vertex-region update can leave the original culling bounds behind.
	var bounds := mesh.get_aabb()
	for vertex in vertices:
		if not bounds.is_finite() or not bounds.has_point(vertex):
			return "mesh bounds exclude vertices"
	_mesh_reads[mesh] = {"vertices": vertices, "uvs": uvs, "indices": indices}
	_watch(mesh, "mesh changed")
	return ""


func _read_texture(texture: ImageTexture) -> String:
	# The size and format are readable without the pixels.
	if texture.get_width() > MAX_SIDE or texture.get_height() > MAX_SIDE:
		return "texture size"
	if texture.get_format() != Image.FORMAT_RGBA8:
		return "expected RGBA8 texture"
	var image := texture.get_image()
	if image == null or image.get_format() != Image.FORMAT_RGBA8:
		return "expected RGBA8 texture"
	if image.has_mipmaps():
		return "texture mipmaps"
	# A size override hides the stored size from the check above.
	var width := image.get_width()
	var height := image.get_height()
	if width < 1 or width > MAX_SIDE or height < 1 or height > MAX_SIDE:
		return "texture size"
	_texture_reads[texture] = {"width": width, "height": height, "data": image.get_data()}
	_watch(texture, "texture changed")
	return ""


# The id and not the resource is bound, so the connection does not keep it alive.
func _watch(resource: Resource, reason: String) -> void:
	_watch_count += 1
	var handler := _on_changed.bind(resource.get_instance_id(), _watch_count, reason)
	resource.changed.connect(handler)
	_watches[resource] = {"number": _watch_count, "handler": handler}


# Forgets and stops watching every resource that is not in `used`.
func _release(reads: Dictionary, used: Array) -> void:
	for resource in reads.keys():
		if resource not in used:
			resource.changed.disconnect(_watches[resource].handler)
			_watches.erase(resource)
			reads.erase(resource)


# `changed` can be emitted on any thread. Another thread changes nothing here: the
# signal is queued and judged again on the main thread, where it refuses only if the watch
# that received it is still the resource's watch. Disconnecting does not cancel a
# queued call, and the resource may have been released and read anew meanwhile.
func _on_changed(id: int, number: int, reason: String) -> void:
	if OS.get_thread_caller_id() != OS.get_main_thread_id():
		_queue(_on_changed.bind(id, number, reason))
		return
	var resource := instance_from_id(id)
	if not _watches.has(resource) or _watches[resource].number != number:
		return
	if is_instance_valid(_capture) and _capture.get_meta(VIEW_NUMBER, 0) == _view_number:
		_refuse(reason)
	else:
		# Another registration replaced this adapter's view: only its own state is stale.
		_clear()
		last_refusal = reason


# teardown() and every refusal pass through here.
func _clear() -> void:
	_release(_mesh_reads, [])
	_release(_texture_reads, [])
	super()
