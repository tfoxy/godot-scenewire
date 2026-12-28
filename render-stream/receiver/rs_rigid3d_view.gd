class_name RsRigid3DView
extends RefCounted
## Stages detached 3D nodes from the accepted native transaction. The receiver attaches
## them in the same main-loop iteration as the canvas apply, before the viewport draws.
##
## Version 1 (stage, replace) builds a world's inline meshes anew for every picture. Version 2
## (add_mesh, add_texture, stage_materials, replace_materials, retain) keeps one Godot mesh per
## mesh hash and one texture per texture hash, shared by the objects and kept across pictures
## while the drawn one names them. Its materials are new per object and picture.

const SIZE := Vector2i(640, 360)

var reverse_order: bool = false
var disable_depth: bool = false
var _active: Node3D
var _meshes: Dictionary[String, ArrayMesh] = {}
var _textures: Dictionary[String, ImageTexture] = {}


func stage(world: Dictionary) -> Node3D:
	if world.is_empty():
		return null
	var scene := Node3D.new()
	var camera := Camera3D.new()
	var camera_pose: Array = world["camera"]
	camera.transform = _pose(camera_pose)
	camera.keep_aspect = Camera3D.KEEP_HEIGHT
	var fov: float = world["fov"]
	var near: float = world["near"]
	var far: float = world["far"]
	camera.set_perspective(fov, near, far)
	scene.add_child(camera)

	var meshes: Array = world["meshes"]
	if reverse_order:
		meshes = meshes.duplicate()
		meshes.reverse()
	var negative_shader: Shader
	if disable_depth:
		negative_shader = Shader.new()
		# Transparent priority fixes the adverse order when depth testing is disabled.
		negative_shader.code = """
shader_type spatial;
render_mode unshaded, depth_test_disabled, depth_draw_never;
uniform vec4 primary_color : source_color;
void fragment() {
	ALBEDO = primary_color.rgb;
	ALPHA = 1.0;
}
"""
	for index: int in range(meshes.size()):
		var row: Dictionary = meshes[index]
		var mesh := ArrayMesh.new()
		var vertices: Array = row["vertices"]
		var indices: Array = row["indices"]
		var arrays: Array = []
		arrays.resize(Mesh.ARRAY_MAX)
		arrays[Mesh.ARRAY_VERTEX] = PackedVector3Array(vertices)
		arrays[Mesh.ARRAY_INDEX] = PackedInt32Array(indices)
		mesh.add_surface_from_arrays(Mesh.PRIMITIVE_TRIANGLES, arrays)
		if mesh.get_surface_count() != 1:
			scene.free()
			return null
		var color_id: int = row["color"]
		var color: Color = Color.RED if color_id == 1 else Color.BLUE
		if negative_shader != null:
			var negative := ShaderMaterial.new()
			negative.shader = negative_shader
			negative.render_priority = index
			negative.set_shader_parameter("primary_color", color)
			mesh.surface_set_material(0, negative)
		else:
			var material := StandardMaterial3D.new()
			material.shading_mode = BaseMaterial3D.SHADING_MODE_UNSHADED
			material.albedo_color = color
			mesh.surface_set_material(0, material)
		var instance := MeshInstance3D.new()
		instance.mesh = mesh
		var mesh_pose: Array = row["pose"]
		instance.transform = _pose(mesh_pose)
		instance.cast_shadow = GeometryInstance3D.SHADOW_CASTING_SETTING_OFF
		scene.add_child(instance)
	return scene


func replace(parent: Node, scene: Node3D) -> void:
	clear()
	_active = scene
	parent.add_child(scene)
	var camera: Camera3D = scene.get_child(0) as Camera3D
	camera.make_current()


## Drops the picture and every mesh and texture held for it.
func clear() -> void:
	if _active != null:
		_active.free()
		_active = null
	_meshes.clear()
	_textures.clear()


func has_mesh(hash_name: String) -> bool:
	return _meshes.has(hash_name)


func has_texture(hash_name: String) -> bool:
	return _textures.has(hash_name)


## Builds the mesh of one decoded mesh payload: {positions, uvs, indices}.
func add_mesh(hash_name: String, body: Dictionary) -> bool:
	var positions: PackedVector3Array = body["positions"]
	var uvs: PackedVector2Array = body["uvs"]
	var indices: PackedInt32Array = body["indices"]
	var arrays: Array = []
	arrays.resize(Mesh.ARRAY_MAX)
	arrays[Mesh.ARRAY_VERTEX] = positions
	arrays[Mesh.ARRAY_TEX_UV] = uvs
	arrays[Mesh.ARRAY_INDEX] = indices
	var mesh := ArrayMesh.new()
	mesh.add_surface_from_arrays(Mesh.PRIMITIVE_TRIANGLES, arrays)
	if mesh.get_surface_count() != 1:
		return false
	_meshes[hash_name] = mesh
	return true


## Builds the texture of one decoded texture payload: {width, height, rgba8}, without mipmaps.
func add_texture(hash_name: String, body: Dictionary) -> bool:
	var width: int = body["width"]
	var height: int = body["height"]
	var rgba8: PackedByteArray = body["rgba8"]
	var image: Image = Image.create_from_data(width, height, false, Image.FORMAT_RGBA8, rgba8)
	if image == null or image.is_empty():
		return false
	var texture: ImageTexture = ImageTexture.create_from_image(image)
	if texture == null:
		return false
	_textures[hash_name] = texture
	return true


## The detached nodes of a version 2 world whose meshes and textures are all held, else null.
## The objects are the scene's children after the camera, in the world's order.
func stage_materials(world: Dictionary) -> Node3D:
	var scene := Node3D.new()
	var camera := Camera3D.new()
	var camera_pose: Array = world["camera"]
	camera.transform = _pose(camera_pose)
	camera.keep_aspect = Camera3D.KEEP_HEIGHT
	var fov: float = world["fov"]
	var near: float = world["near"]
	var far: float = world["far"]
	camera.set_perspective(fov, near, far)
	scene.add_child(camera)
	var objects: Array = world["objects"]
	for object: Dictionary in objects:
		var mesh_hash: String = object["mesh"]
		var texture_hash: String = object["texture"]
		if not _meshes.has(mesh_hash) or (texture_hash != "" and not _textures.has(texture_hash)):
			scene.free()
			return null
		var mesh: ArrayMesh = _meshes[mesh_hash]
		var instance := MeshInstance3D.new()
		instance.mesh = mesh
		var color: Color = object["color"]
		instance.material_override = _material(color, texture_hash)
		var pose: Array = object["pose"]
		instance.transform = _pose(pose)
		instance.cast_shadow = GeometryInstance3D.SHADOW_CASTING_SETTING_OFF
		scene.add_child(instance)
	return scene


## A flat material, or with a texture hash a cutout one. Unshaded, back faces culled, no vertex
## color. Both colors are the encoded sRGB values Godot shows, so the texture's stored bytes show
## unchanged at color 1,1,1. Cutout samples nearest without repeat or mipmaps and drops alpha
## below 0.5 in the opaque pass, so nothing blends.
func _material(color: Color, texture_hash: String) -> StandardMaterial3D:
	var material := StandardMaterial3D.new()
	material.shading_mode = BaseMaterial3D.SHADING_MODE_UNSHADED
	material.cull_mode = BaseMaterial3D.CULL_BACK
	material.vertex_color_use_as_albedo = false
	material.albedo_color = color
	if texture_hash == "":
		return material
	var texture: ImageTexture = _textures[texture_hash]
	material.albedo_texture = texture
	material.albedo_texture_force_srgb = false
	material.texture_filter = BaseMaterial3D.TEXTURE_FILTER_NEAREST
	material.texture_repeat = false
	material.transparency = BaseMaterial3D.TRANSPARENCY_ALPHA_SCISSOR
	material.alpha_scissor_threshold = 0.5
	material.alpha_antialiasing_mode = BaseMaterial3D.ALPHA_ANTIALIASING_OFF
	return material


## replace() for version 2: the held meshes and textures stay.
func replace_materials(parent: Node, scene: Node3D) -> void:
	if _active != null:
		_active.free()
	_active = scene
	parent.add_child(scene)
	var camera: Camera3D = scene.get_child(0) as Camera3D
	camera.make_current()


## Drops the meshes and textures the drawn world does not name.
func retain(world: Dictionary) -> void:
	var meshes: Dictionary[String, bool] = {}
	var textures: Dictionary[String, bool] = {}
	var objects: Array = world["objects"]
	for object: Dictionary in objects:
		var mesh_hash: String = object["mesh"]
		var texture_hash: String = object["texture"]
		meshes[mesh_hash] = true
		textures[texture_hash] = true
	for hash_name: String in _meshes.keys():
		if not meshes.has(hash_name):
			_meshes.erase(hash_name)
	for hash_name: String in _textures.keys():
		if not textures.has(hash_name):
			_textures.erase(hash_name)


## Test evidence after replace_materials(): the held hashes, and per object of the drawn world
## the instance ids of its mesh, texture and material, as strings (they exceed a JSON number's
## exact range). A flat object's texture id is null.
func live_rows(world: Dictionary) -> Dictionary:
	var mesh_hashes: Array = _meshes.keys()
	mesh_hashes.sort()
	var texture_hashes: Array = _textures.keys()
	texture_hashes.sort()
	var rows: Array[Dictionary] = []
	var objects: Array = world["objects"]
	for index: int in range(objects.size()):
		var object: Dictionary = objects[index]
		var instance: MeshInstance3D = _active.get_child(index + 1) as MeshInstance3D
		var material: StandardMaterial3D = instance.material_override as StandardMaterial3D
		var texture_id: Variant = null
		if material.albedo_texture != null:
			texture_id = str(material.albedo_texture.get_instance_id())
		rows.append({
			"mesh": object["mesh"], "mesh_id": str(instance.mesh.get_instance_id()),
			"texture": object["texture"], "texture_id": texture_id,
			"material_id": str(material.get_instance_id()),
		})
	return {"live_meshes": mesh_hashes, "live_textures": texture_hashes, "live_objects": rows}


static func _pose(columns: Array) -> Transform3D:
	var x: Vector3 = columns[0]
	var y: Vector3 = columns[1]
	var z: Vector3 = columns[2]
	var origin: Vector3 = columns[3]
	return Transform3D(Basis(x, y, z), origin)
