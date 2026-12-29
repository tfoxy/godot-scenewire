extends Node2D


func transform_of(v: Array) -> Transform2D:
	return Transform2D(Vector2(v[0], v[1]), Vector2(v[2], v[3]), Vector2(v[4], v[5]))

func _ready() -> void:
	var out := OS.get_cmdline_user_args()[0]
	var input: Array = JSON.parse_string(FileAccess.get_file_as_string(out + "/cases.json"))
	var rgba := FileAccess.get_file_as_bytes(out + "/texture.rgba")
	var texture := ImageTexture.create_from_image(Image.create_from_data(96, 96, false, Image.FORMAT_RGBA8, rgba))
	for row in input:
		var slots := int(row.slots)
		var points := PackedVector2Array()
		var uvs := PackedVector2Array()
		var bones := PackedInt32Array()
		var weights := PackedFloat32Array()
		for i in row.points.size():
			points.append(Vector2(row.points[i][0], row.points[i][1]))
			uvs.append(Vector2(row.uvs[i][0], row.uvs[i][1]))
			for j in slots:
				bones.append(int(row.skin[i * slots * 2 + j]))
				weights.append(row.skin[i * slots * 2 + slots + j] / 65535.0)
		var arrays := []
		arrays.resize(Mesh.ARRAY_MAX)
		arrays[Mesh.ARRAY_VERTEX] = points
		arrays[Mesh.ARRAY_TEX_UV] = uvs
		arrays[Mesh.ARRAY_BONES] = bones
		arrays[Mesh.ARRAY_WEIGHTS] = weights
		arrays[Mesh.ARRAY_INDEX] = PackedInt32Array(row.indices)
		var mesh := ArrayMesh.new()
		var flags := Mesh.ARRAY_FLAG_USE_8_BONE_WEIGHTS if slots == 8 else 0
		mesh.add_surface_from_arrays(Mesh.PRIMITIVE_TRIANGLES, arrays, [], {}, flags)
		var skeleton := RenderingServer.skeleton_create()
		RenderingServer.skeleton_allocate_data(skeleton, row.bones.size(), true)
		RenderingServer.skeleton_set_base_transform_2d(skeleton, transform_of(row.base))
		for i in row.bones.size():
			RenderingServer.skeleton_bone_set_transform_2d(skeleton, i, transform_of(row.bones[i]))
		var group := RenderingServer.canvas_item_create()
		RenderingServer.canvas_item_set_parent(group, get_canvas_item())
		if row.name == "group":
			RenderingServer.canvas_item_set_canvas_group_mode(group, RenderingServer.CANVAS_GROUP_MODE_TRANSPARENT, 5, true, 48)
		var item := RenderingServer.canvas_item_create()
		RenderingServer.canvas_item_set_parent(item, group)
		RenderingServer.canvas_item_set_transform(item, transform_of(row.item))
		RenderingServer.canvas_item_set_default_texture_filter(item, RenderingServer.CANVAS_ITEM_TEXTURE_FILTER_NEAREST)
		var material := ShaderMaterial.new()
		if row.name == "vertex":
			material.shader = Shader.new()
			material.shader.code = row.shader
			RenderingServer.canvas_item_set_material(item, material.get_rid())
		RenderingServer.canvas_item_attach_skeleton(item, skeleton)
		RenderingServer.canvas_item_add_mesh(item, mesh.get_rid(), transform_of(row.command), Color.WHITE, texture.get_rid())
		for frame in 3:
			await RenderingServer.frame_post_draw
		var image := get_viewport().get_texture().get_image()
		if image.save_png(out + "/" + row.name + ".png") != OK:
			get_tree().quit(1)
			return
		RenderingServer.free_rid(item)
		RenderingServer.free_rid(group)
		RenderingServer.free_rid(skeleton)
	get_tree().quit()
