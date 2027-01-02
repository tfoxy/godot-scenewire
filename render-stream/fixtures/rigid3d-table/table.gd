extends RefCounted

## A made-up table for rigid3d version 4: a board with boxes, rods, domes and cards on it,
## in the counts and sizes that a real scene can have. The same call builds the same scene.
## The essential part is 48 objects with 30 meshes, 42 materials and 28 textures. The whole
## scene is 235 objects with 207 meshes, 96 materials and 75 textures.

const ESSENTIAL := {"objects": 48, "meshes": 30, "materials": 42, "textures": 28}
const WHOLE := {"objects": 235, "meshes": 207, "materials": 96, "textures": 75}
## 76 rings of 76 quads, 11552 triangles.
const LARGEST_DOME := 76

var camera: Camera3D
var objects: Array[MeshInstance3D] = []
## Two domes in one place, of which the camera's layers show the first.
var swap: Array[MeshInstance3D] = []


func build(parent: Node, counts: Dictionary) -> void:
	var random := RandomNumberGenerator.new()
	random.seed = 4
	var textures: Array[Texture2D] = []
	for n in counts.textures:
		textures.append(_compressed(n) if n % 2 == 1 and n % 7 != 3 else _texture(n))
	var materials: Array[StandardMaterial3D] = []
	for n in counts.materials:
		materials.append(_material(n, textures))
	var meshes: Array[Mesh] = []
	for n in counts.meshes:
		meshes.append(_mesh(n))

	camera = Camera3D.new()
	camera.set_perspective(65.5, 0.05, 4000)
	camera.cull_mask = 1
	parent.add_child(camera)
	camera.look_at_from_position(Vector3(0, 7, 8), Vector3.ZERO)
	camera.make_current()
	var material := 0
	for n in counts.objects:
		var object := MeshInstance3D.new()
		# The board and the two domes have meshes of their own.
		object.mesh = meshes[n if n < 3 else 3 + (n - 3) % (meshes.size() - 3)]
		for surface in object.mesh.get_surface_count():
			object.set_surface_override_material(surface, materials[material % materials.size()])
			material += 1
		if n == 0:  # the board under everything
			object.scale = Vector3(14, 0.3, 10)
			object.position.y = -0.3
		elif n > 2:
			object.position = Vector3(random.randf_range(-6, 6), random.randf_range(0, 1),
					random.randf_range(-4, 4))
			object.rotation = Vector3(0, random.randf_range(-PI, PI), 0)
			# Most objects of such a scene are scaled, some unevenly, and a few mirrored.
			if n % 4 != 0:
				object.scale = Vector3.ONE * random.randf_range(0.3, 1.2)
			if n % 10 == 0:
				object.scale *= Vector3(-1, 1.5, 0.5)
		parent.add_child(object)
		objects.append(object)
	swap = [objects[1], objects[2]]
	swap[1].layers = 2


func _texture(n: int) -> Texture2D:
	# Larger than what is sent, and never square, so that the host reduces it. A plain middle
	# gray comes first: with a mixed color it shows in which space a receiver multiplies.
	var image := Image.create(320, 200, false, Image.FORMAT_RGBA8)
	image.fill(Color(0.5, 0.5, 0.5))
	if n > 0:
		var cell := 8 + n % 5 * 8
		for y in range(0, 200, cell):
			for x in range(0, 320, cell):
				if (x + y) / cell % 2 == 0:
					image.fill_rect(Rect2i(x, y, cell, cell), Color.from_hsv(n * 0.13, 0.6, 0.9,
							0.0 if n % 7 == 3 else 1.0))
	image.generate_mipmaps()
	return ImageTexture.create_from_image(image)


# A block-compressed image, written by hand because a release build of the engine has no
# encoder. Each 4x4 block is half one color and half another.
func _compressed(n: int) -> Texture2D:
	var data := PackedByteArray()
	data.resize(320 * 200 / 2)
	for at in range(0, data.size(), 8):
		data.encode_u16(at, 0xFFFF - n * 97)
		data.encode_u16(at + 2, n * 131)
		data.encode_u32(at + 4, 0x55550000)
	return ImageTexture.create_from_image(
			Image.create_from_data(320, 200, false, Image.FORMAT_DXT1, data))


func _material(n: int, textures: Array[Texture2D]) -> StandardMaterial3D:
	var material := StandardMaterial3D.new()
	material.albedo_color = Color.from_hsv(n * 0.07, 0.5, 0.8)
	material.cull_mode = BaseMaterial3D.CULL_BACK if n % 9 == 0 else BaseMaterial3D.CULL_DISABLED
	if n < textures.size():
		material.albedo_texture = textures[n]
		material.uv1_scale = Vector3(1 + n % 3, 1 + n % 2, 1)
		material.uv1_offset = Vector3(0.25 * (n % 4), 0, 0)
		if n % 2 == 0:
			material.texture_filter = BaseMaterial3D.TEXTURE_FILTER_NEAREST
		if n % 7 == 3:
			material.transparency = BaseMaterial3D.TRANSPARENCY_ALPHA_SCISSOR
			material.alpha_scissor_threshold = 0.3
	return material


func _mesh(n: int) -> Mesh:
	if n == 0:
		return BoxMesh.new()
	if n <= 2:
		return _dome(LARGEST_DOME, n)
	match n % 4:
		0:
			var plane := PlaneMesh.new()
			plane.size = Vector2(0.6, 1 + n * 0.001)
			return plane
		1:
			return _blocks(1 + n % 6, n)
		2:
			var rod := CylinderMesh.new()
			rod.height = 1 + n * 0.001
			rod.radial_segments = 12
			rod.rings = 1
			return rod
	return _dome(8 + n % 8, n)


## A half sphere with a seam, `n` only makes each one different.
func _dome(rings: int, n: int) -> ArrayMesh:
	var vertices := PackedVector3Array()
	var uvs := PackedVector2Array()
	var indices := PackedInt32Array()
	for ring in rings + 1:
		for side in rings + 1:
			var down := PI / 2 * ring / rings
			var around := TAU * side / rings
			vertices.append(Vector3(sin(down) * cos(around), cos(down) * (1 + n * 0.01),
					sin(down) * sin(around)))
			uvs.append(Vector2(4.0 * side / rings, float(ring) / rings))
			if ring < rings and side < rings:
				var at := ring * (rings + 1) + side
				indices.append_array([at, at + 1, at + rings + 2, at, at + rings + 2, at + rings + 1])
	return _array_mesh([[vertices, uvs, indices]])


## One box per surface, in a row.
func _blocks(count: int, n: int) -> ArrayMesh:
	var surfaces := []
	for block in count:
		var box := BoxMesh.new()
		box.size = Vector3(0.3, 0.4 + n * 0.001, 0.3)
		var arrays := box.get_mesh_arrays()
		var vertices: PackedVector3Array = arrays[Mesh.ARRAY_VERTEX]
		for at in vertices.size():
			vertices[at] += Vector3(0.4 * block, 0, 0)
		surfaces.append([vertices, arrays[Mesh.ARRAY_TEX_UV], arrays[Mesh.ARRAY_INDEX]])
	return _array_mesh(surfaces)


func _array_mesh(surfaces: Array) -> ArrayMesh:
	var mesh := ArrayMesh.new()
	for surface in surfaces:
		var arrays := []
		arrays.resize(Mesh.ARRAY_MAX)
		arrays[Mesh.ARRAY_VERTEX] = surface[0]
		arrays[Mesh.ARRAY_TEX_UV] = surface[1]
		arrays[Mesh.ARRAY_INDEX] = surface[2]
		mesh.add_surface_from_arrays(Mesh.PRIMITIVE_TRIANGLES, arrays)
	return mesh
