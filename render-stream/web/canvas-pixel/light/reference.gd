extends Node2D

func color_of(v: Array) -> Color:
	return Color(v[0], v[1], v[2], v[3])

func vec(v: Array) -> Vector2:
	return Vector2(v[0], v[1])

func texture_of(size: int, pixels: Array) -> ImageTexture:
	return ImageTexture.create_from_image(Image.create_from_data(size, size, false, Image.FORMAT_RGBA8, PackedByteArray(pixels)))

func transform_of(t: Array) -> Transform2D:
	return Transform2D(Vector2(t[0], t[1]), Vector2(t[2], t[3]), Vector2(t[4], t[5]))

func shot(path: String) -> Image:
	for frame in 3:
		await RenderingServer.frame_post_draw
	var image := get_viewport().get_texture().get_image()
	if image.save_png(path) != OK:
		get_tree().quit(1)
	return image

func _ready() -> void:
	var out := OS.get_cmdline_user_args()[0]
	var input: Dictionary = JSON.parse_string(FileAccess.get_file_as_string(out + "/cases.json"))
	var diffuse := texture_of(1, input.diffuse)
	var normal := texture_of(1, input.normal)
	var specular := texture_of(1, input.specular)
	var light_texture := texture_of(input.size, input.pixels)
	var replaced_texture := texture_of(input.size, input.replacement)
	var white_light := texture_of(input.size, input.whitePixels)
	var white_diffuse := texture_of(1, [255, 255, 255, 255])
	for row in input.cases:
		get_viewport().canvas_transform = transform_of(row.get("canvas", [1, 0, 0, 1, 0, 0]))
		RenderingServer.set_default_clear_color(color_of(row.get("clear", [0, 0, 0, 1])))
		var diffuse_map := white_diffuse if row.get("whiteTextures", false) else diffuse
		var normal_map := normal
		var specular_map := specular
		if row.has("maps"):
			var maps: Dictionary = input[row.maps]
			diffuse_map = texture_of(input.mapSize, maps.diffuse)
			normal_map = texture_of(input.mapSize, maps.normal)
			specular_map = texture_of(input.mapSize, maps.specular)
		var group := Node2D.new()
		add_child(group)
		var tint := CanvasModulate.new()
		tint.color = color_of(row.tint)
		group.add_child(tint)
		var resources: Array = []
		var items: Array[RID] = []
		for i in row.items.size():
			var data: Dictionary = row.items[i]
			var texture := CanvasTexture.new()
			texture.diffuse_texture = diffuse_map
			if data.normal:
				texture.normal_texture = normal_map
			if data.specular:
				texture.specular_texture = specular_map
			texture.specular_color = color_of(input.specularColor)
			texture.specular_shininess = data.shininess
			resources.append(texture)
			var item := RenderingServer.canvas_item_create()
			items.append(item)
			RenderingServer.canvas_item_set_parent(item, group.get_canvas_item())
			var t: Array = data.transform
			RenderingServer.canvas_item_set_transform(item, Transform2D(Vector2(t[0], t[1]), Vector2(t[2], t[3]), Vector2(t[4], t[5])))
			RenderingServer.canvas_item_set_modulate(item, color_of(data.modulate))
			RenderingServer.canvas_item_set_light_mask(item, 1 << i)
			RenderingServer.canvas_item_set_default_texture_filter(item, RenderingServer.CANVAS_ITEM_TEXTURE_FILTER_LINEAR if data.filter == "linear" else RenderingServer.CANVAS_ITEM_TEXTURE_FILTER_NEAREST)
			if not data.shader.is_empty():
				var material := ShaderMaterial.new()
				material.shader = Shader.new()
				material.shader.code = data.shader
				resources.append(material)
				RenderingServer.canvas_item_set_material(item, material.get_rid())
			var r: Array = data.rect
			var rect := Rect2(r[0], r[1], -r[2] if data.mirror else r[2], r[3])
			if data.has("region"):
				var region: Array = data.region
				RenderingServer.canvas_item_add_texture_rect_region(item, rect, texture.get_rid(), Rect2(region[0], region[1], region[2], region[3]), Color.WHITE, data.transpose, false)
			else:
				RenderingServer.canvas_item_add_texture_rect(item, rect, texture.get_rid(), false, Color.WHITE, data.transpose)
		var lights: Array[RID] = []
		for i in row.lights.size():
			var data: Dictionary = row.lights[i]
			var light := RenderingServer.canvas_light_create()
			var texture := replaced_texture if row.get("replacement", false) or data.texture == 11 else light_texture
			if row.get("whiteTextures", false):
				texture = white_light
			RenderingServer.canvas_light_set_mode(light, RenderingServer.CANVAS_LIGHT_MODE_POINT)
			RenderingServer.canvas_light_set_texture(light, texture.get_rid())
			RenderingServer.canvas_light_set_transform(light, Transform2D(data.rotation, vec(data.position)))
			RenderingServer.canvas_light_set_height(light, data.height)
			RenderingServer.canvas_light_set_texture_scale(light, data.scale)
			RenderingServer.canvas_light_set_texture_offset(light, vec(data.offset))
			RenderingServer.canvas_light_set_color(light, color_of(data.color))
			RenderingServer.canvas_light_set_energy(light, data.energy)
			RenderingServer.canvas_light_set_blend_mode(light, int(data.blend))
			var mask := 0
			for j in row.items.size():
				for index in row.items[j].lights:
					if int(index) == i:
						mask |= 1 << j
			RenderingServer.canvas_light_set_item_cull_mask(light, mask)
			RenderingServer.canvas_light_attach_to_canvas(light, get_canvas())
			RenderingServer.canvas_light_set_enabled(light, true)
			lights.append(light)
		var lit := await shot(out + "/" + row.name + ".png")
		for light in lights:
			RenderingServer.free_rid(light)
		var unlit := await shot(out + "/" + row.name + "-unlit.png")
		if lit.get_data() == unlit.get_data():
			push_error("Light case has no visible light contribution: " + row.name)
			get_tree().quit(1)
			return
		for item in items:
			RenderingServer.free_rid(item)
		group.free()
	get_tree().quit()
