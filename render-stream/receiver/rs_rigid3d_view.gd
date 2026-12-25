class_name RsRigid3DView
extends RefCounted
## Stages detached 3D nodes from the accepted native transaction. The receiver attaches
## them in the same main-loop iteration as the canvas apply, before the viewport draws.

const SIZE := Vector2i(640, 360)

var reverse_order: bool = false
var disable_depth: bool = false
var _active: Node3D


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


func clear() -> void:
	if _active != null:
		_active.free()
		_active = null


static func _pose(columns: Array) -> Transform3D:
	var x: Vector3 = columns[0]
	var y: Vector3 = columns[1]
	var z: Vector3 = columns[2]
	var origin: Vector3 = columns[3]
	return Transform3D(Basis(x, y, z), origin)
