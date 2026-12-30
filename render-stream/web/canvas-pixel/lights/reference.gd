extends Node2D



func rgba(values: Array) -> Color:
	return Color(values[0], values[1], values[2], values[3])


func texture(size: int, values: Array) -> ImageTexture:
	var image := Image.create(size, size, false, Image.FORMAT_RGBA8)
	image.fill(Color8(int(values[0]), int(values[1]), int(values[2]), int(values[3])))
	return ImageTexture.create_from_image(image)


func render_case(row: Dictionary, out: String) -> void:
	var handles: Array[RID] = []
	var canvas := get_canvas()
	var surface: SubViewport
	if row.name == "surface":
		surface = SubViewport.new()
		surface.size = Vector2i(256, 256)
		surface.render_target_update_mode = SubViewport.UPDATE_ALWAYS
		add_child(surface)
		canvas = surface.world_2d.canvas
		var quad := RenderingServer.canvas_item_create()
		handles.append(quad)
		RenderingServer.canvas_item_set_parent(quad, get_canvas())
		RenderingServer.canvas_item_add_texture_rect(quad, Rect2(0, 0, 256, 256), surface.get_texture().get_rid())

	var moving: bool = row.name in ["covered", "groups"]
	var moved_light := RID()
	var light_canvas := canvas
	if row.name == "transforms":
		var viewport := get_viewport().get_viewport_rid()
		light_canvas = RenderingServer.canvas_create()
		canvas = RenderingServer.canvas_create()
		handles.append(light_canvas)
		handles.append(canvas)
		RenderingServer.viewport_attach_canvas(viewport, light_canvas)
		RenderingServer.viewport_attach_canvas(viewport, canvas)
		RenderingServer.viewport_set_canvas_stacking(viewport, canvas, 1, 0)
		RenderingServer.viewport_set_canvas_transform(viewport, light_canvas, Transform2D(Vector2(2, 0), Vector2(0, 0.5), Vector2(-120, 64)))
		RenderingServer.viewport_set_canvas_transform(viewport, canvas, Transform2D(Vector2(0.5, 0), Vector2(0, 2), Vector2(4, 8)))
	var light_texture := texture(256, [255, 255, 255, 255])
	for src in row.lights:
		var light := RenderingServer.canvas_light_create()
		handles.append(light)
		RenderingServer.canvas_light_attach_to_canvas(light, light_canvas)
		RenderingServer.canvas_light_set_texture(light, light_texture.get_rid())
		RenderingServer.canvas_light_set_transform(light, Transform2D(0, Vector2(32 if moving else 128, 128)))
		if moving:
			moved_light = light
			RenderingServer.canvas_light_set_texture_scale(light, 0.25)
		RenderingServer.canvas_light_set_height(light, 128)
		RenderingServer.canvas_light_set_color(light, rgba(src.color))
		RenderingServer.canvas_light_set_item_cull_mask(light, int(src.mask))
		RenderingServer.canvas_light_set_z_range(light, int(src.z[0]), int(src.z[1]))
		RenderingServer.canvas_light_set_layer_range(light, int(src.layers[0]), int(src.layers[1]))
		if src.blend == "mix":
			RenderingServer.canvas_light_set_blend_mode(light, RenderingServer.CANVAS_LIGHT_BLEND_MODE_MIX)

	var groups: Array[RID] = []
	for i in range(2 if row.name == "groups" else (1 if row.name == "group" else 0)):
		var group := RenderingServer.canvas_item_create()
		groups.append(group)
		handles.append(group)
		RenderingServer.canvas_item_set_parent(group, canvas)
		if row.name == "groups":
			RenderingServer.canvas_item_set_canvas_group_mode(group, RenderingServer.CANVAS_GROUP_MODE_CLIP_AND_DRAW, 1)
			RenderingServer.canvas_item_set_light_mask(group, 0)
			RenderingServer.canvas_item_add_rect(group, Rect2(4 + 128 * i, 76, 120, 104), Color.BLACK)
		else:
			RenderingServer.canvas_item_set_canvas_group_mode(group, RenderingServer.CANVAS_GROUP_MODE_TRANSPARENT, 5, true, 5)

	var materials: Array[Material] = []
	var mapped := CanvasTexture.new()
	if row.name in ["normal", "transforms"]:
		mapped.diffuse_texture = texture(8, row.diffuse)
		mapped.normal_texture = texture(8, row.normal)
		var shader := Shader.new()
		shader.code = row.shader
		var custom := ShaderMaterial.new()
		custom.shader = shader
		materials.append(custom)

	for i in range(row.items.size()):
		var entry: Dictionary = row.items[i]
		var parent := canvas
		if not groups.is_empty():
			parent = groups[1 if row.name == "groups" and i >= 2 else 0]
		if row.name == "layers":
			parent = RenderingServer.canvas_create()
			handles.append(parent)
			RenderingServer.viewport_attach_canvas(get_viewport().get_viewport_rid(), parent)
			RenderingServer.viewport_set_canvas_stacking(get_viewport().get_viewport_rid(), parent, int(entry.layer), 1)
		var item := RenderingServer.canvas_item_create()
		handles.append(item)
		RenderingServer.canvas_item_set_parent(item, parent)
		RenderingServer.canvas_item_set_light_mask(item, int(entry.mask))
		RenderingServer.canvas_item_set_z_index(item, int(entry.z))
		var r: Array = entry.rect
		var rect := Rect2(r[0], r[1], r[2], r[3])
		if entry.mode != "normal":
			var material := CanvasItemMaterial.new()
			material.light_mode = CanvasItemMaterial.LIGHT_MODE_LIGHT_ONLY if entry.mode == "light_only" else CanvasItemMaterial.LIGHT_MODE_UNSHADED
			materials.append(material)
			RenderingServer.canvas_item_set_material(item, material.get_rid())
		if row.name in ["normal", "transforms"]:
			RenderingServer.canvas_item_set_material(item, materials[0].get_rid())
			RenderingServer.canvas_item_add_texture_rect(item, rect, mapped.get_rid())
		else:
			RenderingServer.canvas_item_add_rect(item, rect, rgba(row.color))

	await RenderingServer.frame_post_draw
	if moving:
		await RenderingServer.frame_post_draw
		if get_viewport().get_texture().get_image().save_png(out + "/" + row.name + "-first.png") != OK:
			push_error("could not save first " + row.name)
		RenderingServer.canvas_light_set_transform(moved_light, Transform2D(0, Vector2(160, 128)))
	if row.name == "replace":
		var image := Image.create(256, 256, false, Image.FORMAT_RGBA8)
		image.fill(Color8(int(row.texture[0]), int(row.texture[1]), int(row.texture[2]), 255))
		# set_image replaces the resource under its RID and refreshes the atlas.
		var previous := light_texture.get_rid()
		light_texture.set_image(image)
		if light_texture.get_rid() != previous:
			push_error("light texture changed RID")
	await RenderingServer.frame_post_draw
	await RenderingServer.frame_post_draw
	if get_viewport().get_texture().get_image().save_png(out + "/" + row.name + ".png") != OK:
		push_error("could not save " + row.name)
	handles.reverse()
	for handle in handles:
		RenderingServer.free_rid(handle)
	if surface:
		surface.free()


func _ready() -> void:
	var out := OS.get_cmdline_user_args()[0]
	var input: Array = JSON.parse_string(FileAccess.get_file_as_string(out + "/cases.json"))
	for row in input:
		await render_case(row, out)
	get_tree().quit()
