extends Node2D

const BASE = Transform2D(Vector2(0, 2), Vector2(-3, 0), Vector2(64, 32))
const TURN = Transform2D(Vector2(0, 1), Vector2(-1, 0), Vector2(6, 9))
const SHIFT = Transform2D(Vector2(1, 0), Vector2(0, 1), Vector2(4, 12))

var frame := 0
var early: RID
var body: RID
var items: Array[RID] = []
var meshes: Array[ArrayMesh] = []
var correction := false


func _ready() -> void:
	early = RenderingServer.skeleton_create()
	if early.is_valid():
		RenderingServer.skeleton_allocate_data(early, 2, true)
	print("early skeleton valid=", early.is_valid())
	RenderingServer.frame_pre_draw.connect(_correct)


func _correct() -> void:
	if correction:
		RenderingServer.skeleton_bone_set_transform_2d(body, 1, TURN)
		correction = false


func _mesh(width: int) -> ArrayMesh:
	var mesh := ArrayMesh.new()
	var arrays := []
	arrays.resize(Mesh.ARRAY_MAX)
	arrays[Mesh.ARRAY_VERTEX] = PackedVector2Array([Vector2.ZERO, Vector2(32, 0), Vector2(0, 32)])
	var bones := PackedInt32Array()
	var weights := PackedFloat32Array()
	for i in 3:
		for j in width:
			bones.append((i + j) % 2)
			weights.append(1.0 if j == 0 else 0.0)
	arrays[Mesh.ARRAY_BONES] = bones
	arrays[Mesh.ARRAY_WEIGHTS] = weights
	var flags := Mesh.ARRAY_FLAG_USE_8_BONE_WEIGHTS if width == 8 else 0
	mesh.add_surface_from_arrays(Mesh.PRIMITIVE_TRIANGLES, arrays, [], {}, flags)
	return mesh


func _setup() -> void:
	body = RenderingServer.skeleton_create()
	print("skeleton shim=", (body.get_id() >> 32) == 0x47524353)
	RenderingServer.skeleton_allocate_data(body, 2, true)
	RenderingServer.skeleton_set_base_transform_2d(body, BASE)
	RenderingServer.skeleton_bone_set_transform_2d(body, 0, SHIFT)
	for i in 3:
		var item := RenderingServer.canvas_item_create()
		items.append(item)
		RenderingServer.canvas_item_set_parent(item, get_canvas_item())
		RenderingServer.canvas_item_set_draw_index(item, 100 + i)
		RenderingServer.canvas_item_set_transform(item, Transform2D(Vector2(2, 0), Vector2(0, 1), Vector2(40*i, 20)))
		RenderingServer.canvas_item_attach_skeleton(item, early if i == 2 else body)
		var mesh := _mesh(8 if i == 1 else 4)
		meshes.append(mesh)
		RenderingServer.canvas_item_add_mesh(item, mesh.get_rid())


func _process(_delta: float) -> void:
	frame += 1
	if frame == 3:
		var path := OS.get_environment("GRC_EXTENSION")
		print("extension status=", GDExtensionManager.load_extension(path))
	if frame >= 12 and frame % 4 == 0:
		var step := (frame - 12) / 4
		match step:
			0:
				_setup()
			1:
				RenderingServer.skeleton_bone_set_transform_2d(body, 1, SHIFT)
				correction = true
			2:
				RenderingServer.skeleton_allocate_data(body, 2, true)
				RenderingServer.canvas_item_attach_skeleton(items[0], RID())
			3:
				RenderingServer.canvas_item_attach_skeleton(items[1], RID())
			4:
				RenderingServer.canvas_item_attach_skeleton(items[0], body)
				RenderingServer.canvas_item_attach_skeleton(items[1], body)
			5:
				RenderingServer.free_rid(body)
			6:
				for item in items:
					RenderingServer.free_rid(item)
				if early.is_valid():
					RenderingServer.free_rid(early)
				get_tree().quit()
				return
		for item in items:
			RenderingServer.canvas_item_set_z_index(item, step + 1)
