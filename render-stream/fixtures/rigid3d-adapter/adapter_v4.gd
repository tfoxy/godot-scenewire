extends "adapter.gd"

## Registration for a host started with GRC_RIGID3D=4: a list of mesh instances, seen by
## the root viewport's camera. Register after arming, then call notify_changed() in the
## same callback as each change. The clearing and thread rules are version 1's (adapter.gd).
##
## What the stream cannot show does not stop the rest. An object that cannot be sent is
## left out, and one that will look different is sent, with a line in `notes` for what this
## adapter knows of. Only a camera or root viewport that cannot be followed refuses the
## whole view. Lights, environments and shading are never sent, and that gets no line. An object that is
## hidden, or on none of the camera's layers, is simply not in the picture.
##
## A mesh and a texture are read and registered when an object first shows them. They stay
## registered while a listed object uses them, shown or hidden, so an exchange of two
## objects costs nothing. After the resource's `changed` signal, from any thread, the next
## notify_changed() reads it again. Until then the last picture stands. Call it after the
## signal and not in a handler of it, which can run before the adapter's. An edit that emits
## no signal, such as one made through RenderingServer, is not seen, and neither is a new
## picture in a viewport's texture.
##
## MAX_TEXTURES counts texture resources here. The stream sends equal images once, but each
## of them takes a place of its own in this adapter's limit.
##
## Handles end with the arm. Call teardown() before a disarm, and register again after the
## next arm.

# The capture's metadata with the last object number given out, so that no two objects of
# a session have the same one, whichever adapter sent them.
const OBJECT_NUMBER := &"rigid3d_object_number"
# Ways a material can look different from what is sent. All are off by default.
const UNSENT := ["billboard_mode", "blend_mode", "uv1_triplanar", "grow", "no_depth_test",
		"proximity_fade_enabled", "distance_fade_mode", "vertex_color_use_as_albedo",
		"next_pass", "fixed_size", "albedo_texture_msdf"]
# The contract's limits.
const MAX_OBJECTS := 1024
const MAX_MATERIALS := 1024
const MAX_TEXTURES := 512

## Larger textures are reduced to this many texels on their longer side.
var max_texture_side := 256
## What the last notify_changed() left out or sent differently.
var notes: PackedStringArray = []

# For each resource that was read its handle, for a texture with what else is asked of it, or
# as a String why it cannot be sent, so that it is not read again for every picture.
var _mesh_handles := {}
var _texture_handles := {}
# The callable connected to each watched resource's `changed`.
var _watches := {}
# The ids of the watched resources that changed since the last notify, noted on any thread.
var _changed := {}
var _changed_mutex := Mutex.new()
# Object numbers by instance id.
var _numbers := {}
# Holds this file's static functions, as _script does version 1's.
var _own_script: Script


func _init(capture: Object) -> void:
	super(capture)
	_own_script = get_script()


# Through the script, for version 1's reason.
func _notification(what: int) -> void:
	if what == NOTIFICATION_PREDELETE:
		var handles: Array = _own_script.call("_all_handles", _mesh_handles, _texture_handles)
		_own_script.call("_release_handles", _capture, handles, _own_script)


func register_view(camera: Variant, instances: Array) -> bool:
	if typeof(camera) != TYPE_OBJECT or not is_instance_valid(camera) or not camera is Camera3D:
		return _refuse("missing camera")
	_camera = camera
	_meshes.clear()
	var numbers := {}
	var listed := {}
	for instance in instances:
		if not is_instance_valid(instance):
			continue
		if not instance is MeshInstance3D:
			return _refuse("expected mesh instances")
		var id: int = instance.get_instance_id()
		if listed.has(id):
			continue
		listed[id] = true
		_meshes.append(instance)
		if _numbers.has(id):
			numbers[id] = _numbers[id]
	_numbers = numbers
	return notify_changed()


func notify_changed() -> bool:
	if not is_instance_valid(_capture):
		return _refuse("missing capture")
	_forget_changed()
	var reason := _unsupported_view()
	if not reason.is_empty():
		return _refuse(reason)
	notes.clear()
	var world := _camera.get_tree().root.find_world_3d()
	var used_meshes := {}
	var used_textures := {}
	var shown_textures := {}
	var materials := []
	var material_indices := {}
	var objects := []
	# Untyped until checked: a freed instance cannot be assigned to a typed variable.
	for entry in _meshes:
		if not is_instance_valid(entry) or not entry.is_inside_tree() or entry.is_queued_for_deletion():
			continue
		var instance := entry as MeshInstance3D
		var mesh := instance.mesh
		var surfaces := mesh.get_surface_count() if mesh != null else 0
		used_meshes[mesh] = true
		var active: Array[Material] = []
		for surface in surfaces:
			var material := instance.get_active_material(surface)
			active.append(material)
			if material is BaseMaterial3D:
				used_textures[material.albedo_texture] = true
		if (surfaces == 0 or not instance.is_visible_in_tree() or instance.transparency >= 1.0
				or (instance.layers & _camera.cull_mask) == 0 or instance.get_world_3d() != world):
			continue
		reason = _unsupported_instance(instance)
		if objects.size() == MAX_OBJECTS:
			reason = "more than %d objects" % MAX_OBJECTS
		if reason.is_empty():
			reason = _register_mesh(mesh)
		# What only this object adds. It counts once the whole object is accepted.
		var new_materials := []
		var new_indices := {}
		var new_textures := {}
		var indices := []
		for material in active:
			if not reason.is_empty():
				break
			if not material_indices.has(material) and not new_indices.has(material):
				var sent := _read_material(material, instance)
				if sent.has("refused"):
					reason = sent.refused
					break
				if sent.texture != 0 and not shown_textures.has(sent.texture):
					new_textures[sent.texture] = true
				new_indices[material] = materials.size() + new_materials.size()
				new_materials.append(sent)
				if (materials.size() + new_materials.size() > MAX_MATERIALS
						or shown_textures.size() + new_textures.size() > MAX_TEXTURES):
					reason = "too many materials or textures"
			indices.append(material_indices.get(material, new_indices.get(material)))
		if not reason.is_empty():
			notes.append("%s left out: %s" % [instance.get_path(), reason])
			continue
		materials.append_array(new_materials)
		material_indices.merge(new_indices)
		shown_textures.merge(new_textures)
		objects.append({
			"number": _number(instance),
			"transform": _pose(instance),
			"mesh": _mesh_handles[mesh],
			"materials": indices,
		})
	_forget_unused(_mesh_handles, used_meshes)
	_forget_unused(_texture_handles, used_textures)
	var result: int = _capture.call("set_rigid3d_view", {
		"camera": _camera.get_camera_transform(),
		"fov": _vertical_fov(), "near": _camera.near, "far": _camera.far,
		"materials": materials, "objects": objects,
	})
	return _accept_view(result)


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
	if _camera.projection != Camera3D.PROJECTION_PERSPECTIVE:
		return "expected a perspective camera"
	return ""


# The camera's angle is the vertical one, or with KEEP_WIDTH the horizontal one.
func _vertical_fov() -> float:
	if _camera.keep_aspect == Camera3D.KEEP_HEIGHT:
		return _camera.fov
	var size := _camera.get_tree().root.get_visible_rect().size
	return rad_to_deg(2.0 * atan(tan(deg_to_rad(_camera.fov) / 2.0) * size.y / size.x))


# The pose the engine draws, which physics interpolation can hold back.
func _pose(node: Node3D) -> Transform3D:
	if (node.has_method("is_physics_interpolated_and_enabled")
			and node.call("is_physics_interpolated_and_enabled")):
		return node.call("get_global_transform_interpolated")
	return node.global_transform


func _number(instance: MeshInstance3D) -> int:
	var id := instance.get_instance_id()
	if not _numbers.has(id):
		_numbers[id] = _capture.get_meta(OBJECT_NUMBER, 0) + 1
		_capture.set_meta(OBJECT_NUMBER, _numbers[id])
	return _numbers[id]


func _unsupported_instance(instance: MeshInstance3D) -> String:
	if instance.get_class() != "MeshInstance3D":
		return "expected exact MeshInstance3D"
	if not _pose(instance).is_finite():
		return "its pose is not finite"
	if instance.material_overlay != null:
		notes.append("%s: drawn without material_overlay" % instance.get_path())
	if instance.skin != null or instance.get_blend_shape_count() > 0:
		notes.append("%s: bones and blend shapes are not followed" % instance.get_path())
	if instance.transparency > 0.0:
		notes.append("%s: drawn without its transparency" % instance.get_path())
	return ""


# A material as the view lists it, or `refused` with a reason. Null draws as Godot's plain
# white material does.
func _read_material(material: Material, instance: MeshInstance3D) -> Dictionary:
	if material == null:
		material = _material_defaults
	var base := material as BaseMaterial3D
	if base == null:
		return {"refused": "custom shader"}
	if base.cull_mode == BaseMaterial3D.CULL_FRONT:
		return {"refused": "front face culling"}
	if not base.uv1_offset.is_finite() or not base.uv1_scale.is_finite():
		return {"refused": "texture offset or scale is not finite"}
	var color := base.albedo_color
	if not Vector4(color.r, color.g, color.b, color.a).is_finite():
		return {"refused": "color is not finite"}
	var scissor := base.transparency == BaseMaterial3D.TRANSPARENCY_ALPHA_SCISSOR
	if scissor and not is_finite(base.alpha_scissor_threshold):
		return {"refused": "cutout limit is not finite"}
	if base.texture_filter < 0 or base.texture_filter >= BaseMaterial3D.TEXTURE_FILTER_MAX:
		return {"refused": "unknown texture filter"}
	for property in UNSENT:
		if base.get(property):
			notes.append("%s: drawn without %s" % [instance.get_path(), property])
	var handle := 0
	var sampling: int = base.texture_filter
	if sampling >= BaseMaterial3D.TEXTURE_FILTER_NEAREST_WITH_MIPMAPS_ANISOTROPIC:
		sampling -= 2
	if base.albedo_texture != null:
		var reason := _register_texture(base.albedo_texture)
		if not reason.is_empty():
			return {"refused": reason}
		handle = _texture_handles[base.albedo_texture].handle
		# The engine has no smaller levels to sample, so the receiver builds none.
		if sampling >= 2 and not _texture_handles[base.albedo_texture].mipmaps:
			sampling -= 2
	# Smooth transparency is not drawn yet: a cutout at the middle stands in for it.
	var cutoff := 0.5
	if scissor:
		cutoff = clampf(base.alpha_scissor_threshold, 0.0, 1.0)
	elif base.transparency != BaseMaterial3D.TRANSPARENCY_DISABLED:
		notes.append("%s: smooth transparency drawn as a cutout" % instance.get_path())
	return {
		"color": color.clamp(),
		"texture": handle,
		"uv_offset": Vector2(base.uv1_offset.x, base.uv1_offset.y),
		"uv_scale": Vector2(base.uv1_scale.x, base.uv1_scale.y),
		"two_sided": base.cull_mode == BaseMaterial3D.CULL_DISABLED,
		"repeat": base.texture_repeat,
		"sampling": sampling,
		"transparency": 0 if base.transparency == BaseMaterial3D.TRANSPARENCY_DISABLED else 1,
		"cutoff": cutoff,
	}


# Empty when the mesh is registered, now or before.
func _register_mesh(mesh: Mesh) -> String:
	if not _mesh_handles.has(mesh):
		_watch(mesh)
		_mesh_handles[mesh] = _add_mesh(mesh)
	return _refusal(_mesh_handles[mesh])


func _register_texture(texture: Texture2D) -> String:
	if not _texture_handles.has(texture):
		_watch(texture)
		_texture_handles[texture] = _add_texture(texture)
	return _refusal(_texture_handles[texture])


func _refusal(held: Variant) -> String:
	return held if held is String else ""


# The handle, or as a String why there is none.
func _add_mesh(mesh: Mesh) -> Variant:
	if not (mesh is ArrayMesh or mesh is PrimitiveMesh):
		return "expected an ArrayMesh or PrimitiveMesh"
	var surfaces := []
	for surface in mesh.get_surface_count():
		if mesh is ArrayMesh and mesh.surface_get_primitive_type(surface) != Mesh.PRIMITIVE_TRIANGLES:
			return "expected triangles"
		var arrays := mesh.surface_get_arrays(surface)
		if arrays.size() != Mesh.ARRAY_MAX or not arrays[Mesh.ARRAY_VERTEX] is PackedVector3Array:
			return "unreadable mesh"
		var vertices: PackedVector3Array = arrays[Mesh.ARRAY_VERTEX]
		var uvs := PackedVector2Array()
		if arrays[Mesh.ARRAY_TEX_UV] is PackedVector2Array:
			uvs = arrays[Mesh.ARRAY_TEX_UV]
		else:
			uvs.resize(vertices.size())
		var indices := PackedInt32Array()
		if arrays[Mesh.ARRAY_INDEX] is PackedInt32Array and not arrays[Mesh.ARRAY_INDEX].is_empty():
			indices = arrays[Mesh.ARRAY_INDEX]
		else:
			indices = PackedInt32Array(range(vertices.size()))
		surfaces.append({"vertices": vertices, "uvs": uvs, "indices": indices})
	var handle: int = _capture.call("add_rigid3d_mesh", {"surfaces": surfaces})
	if handle <= 0:
		return "capture refused mesh (%d)" % -handle
	return handle


# The handle and whether the texture has mipmaps, or as a String why it cannot be sent.
func _add_texture(texture: Texture2D) -> Variant:
	var image := texture.get_image()
	if image == null or image.is_empty():
		return "unreadable texture"
	# What was read can be the texture's own copy.
	image = image.duplicate()
	var mipmaps := image.has_mipmaps()
	if image.is_compressed() and image.decompress() != OK:
		return "unreadable texture"
	image.clear_mipmaps()
	image.convert(Image.FORMAT_RGBA8)
	var size := image.get_size()
	var longest := maxi(size.x, size.y)
	if longest > max_texture_side:
		size = size * max_texture_side / longest
		size = Vector2i(maxi(size.x, 1), maxi(size.y, 1))
		image.resize(size.x, size.y, Image.INTERPOLATE_LANCZOS)
	var handle: int = _capture.call("add_rigid3d_texture",
			{"width": size.x, "height": size.y, "data": image.get_data()})
	if handle <= 0:
		return "capture refused texture (%d)" % -handle
	return {"handle": handle, "mipmaps": mipmaps}


# The id and not the resource is bound, so the connection does not keep it alive.
func _watch(resource: Resource) -> void:
	var handler := _on_changed.bind(resource.get_instance_id())
	resource.changed.connect(handler)
	_watches[resource] = handler


# `changed` can be emitted on any thread, so it is only noted here. One that comes late only
# causes one more reading.
func _on_changed(id: int) -> void:
	_changed_mutex.lock()
	_changed[id] = true
	_changed_mutex.unlock()


# On the main thread, at the start of a notify.
func _forget_changed() -> void:
	_changed_mutex.lock()
	var ids := _changed.keys()
	_changed.clear()
	_changed_mutex.unlock()
	for id in ids:
		var resource := instance_from_id(id)
		_forget(_mesh_handles, resource)
		_forget(_texture_handles, resource)


func _forget_unused(handles: Dictionary, used: Dictionary) -> void:
	for resource in handles.keys():
		if not used.has(resource):
			_forget(handles, resource)


# The view that stands keeps what it names.
func _forget(handles: Dictionary, resource: Variant) -> void:
	if not handles.has(resource):
		return
	_release_handles(_capture, _all_handles({resource: handles[resource]}, {}), _own_script)
	resource.changed.disconnect(_watches[resource])
	_watches.erase(resource)
	handles.erase(resource)


static func _all_handles(meshes: Dictionary, textures: Dictionary) -> Array:
	var handles := []
	for held in meshes.values() + textures.values():
		if not held is String:
			handles.append(held.handle if held is Dictionary else held)
	return handles


# Static and left for later as _clear_view is, for the same reasons. No number is needed,
# because no handle is given out twice.
static func _release_handles(capture: Variant, handles: Array, keep: Script) -> void:
	if handles.is_empty():
		return
	if OS.get_thread_caller_id() != OS.get_main_thread_id():
		keep.get_base_script().call("_queue",
				Callable(keep, "_release_handles").bind(capture, handles, keep))
		return
	if not is_instance_valid(capture):
		return
	for handle in handles:
		if capture.call("release_rigid3d_resource", handle) == 44:
			# Inside a capture_sample handler, which refuses them all.
			Callable(keep, "_release_handles").bind(capture, handles, keep).call_deferred()
			return


# teardown() and every refusal pass through here.
func _clear() -> void:
	_forget_unused(_mesh_handles, {})
	_forget_unused(_texture_handles, {})
	super()
