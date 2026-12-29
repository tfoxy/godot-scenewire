extends Node2D

var frame := 0
var items: Array[RID] = []
var lights: Array[RID] = []
var canvases: Array[RID] = []
var textures: Array[Texture2D] = []
var early: PointLight2D
var mapped: CanvasTexture
var capture_step := -1

func _ready() -> void:
	# These objects predate the extension and must produce the adoption report.
	light_mask = 2
	early = PointLight2D.new()
	add_child(early)
	print("early Light2D ready=", early.is_inside_tree())
	# No item draws this pre-arm image. Its first reference is a newly created light.
	_texture(96)

func _texture(size: int, normal := false, format := Image.FORMAT_RGBA8) -> ImageTexture:
	var image := Image.create_empty(size, size, false, format)
	if normal:
		image.fill(Color(0.5, 0.5, 1, 1))
	else:
		for y in size:
			for x in size:
				var d := Vector2(x + 0.5, y + 0.5).distance_to(Vector2(size, size) / 2.0)
				image.set_pixel(x, y, Color(1, 1, 1, clampf(1.0 - d / (size / 2.0), 0, 1)))
	var texture := ImageTexture.create_from_image(image)
	textures.append(texture)
	return texture

func _canvas() -> RID:
	var canvas := RenderingServer.canvas_create()
	canvases.append(canvas)
	return canvas

func _attach(canvas: RID, layer: int) -> void:
	RenderingServer.viewport_attach_canvas(get_viewport().get_viewport_rid(), canvas)
	RenderingServer.viewport_set_canvas_stacking(get_viewport().get_viewport_rid(), canvas, layer, 0)

func _light(canvas: RID, x: float, texture: Texture2D) -> RID:
	var light := RenderingServer.canvas_light_create()
	if not light.is_valid():
		push_error("engine returned an invalid point light RID")
		get_tree().quit(1)
	lights.append(light)
	RenderingServer.canvas_light_attach_to_canvas(light, canvas)
	RenderingServer.canvas_light_set_texture(light, texture.get_rid())
	RenderingServer.canvas_light_set_transform(light, Transform2D(0, Vector2(x, 96)))
	# At height 0 a light gives nothing on a flat normal map, and the order of mixed lights is not seen.
	RenderingServer.canvas_light_set_height(light, 40)
	return light

func _mix(light: RID, color: Color) -> void:
	RenderingServer.canvas_light_set_blend_mode(light, RenderingServer.CANVAS_LIGHT_BLEND_MODE_MIX)
	RenderingServer.canvas_light_set_color(light, color)
	RenderingServer.canvas_light_set_layer_range(light, -2, 4)

func _setup() -> void:
	var light_texture := textures[0]
	_texture(128)
	var diffuse := _texture(16, true)
	var normal := _texture(32, true)
	mapped = CanvasTexture.new()
	mapped.diffuse_texture = diffuse
	mapped.normal_texture = normal
	for i in 3:
		var item := RenderingServer.canvas_item_create()
		items.append(item)
		RenderingServer.canvas_item_set_parent(item, get_canvas())
		RenderingServer.canvas_item_set_draw_index(item, 100 + i)
		RenderingServer.canvas_item_set_light_mask(item, [0, 2, -1][i])
		var rect := Rect2(32 + 96 * i, 48, 88, 96)
		if i == 2:
			RenderingServer.canvas_item_add_texture_rect(item, rect, mapped.get_rid())
		else:
			RenderingServer.canvas_item_add_rect(item, rect, Color(0.45, 0.55, 0.65, 1))
	_light(get_canvas(), 76, light_texture)
	_light(get_canvas(), 172, light_texture)
	_light(get_canvas(), 268, light_texture)
	print("captured light IDs valid=true")

func _change(step: int) -> void:
	match step:
		0: _setup()
		1:
			RenderingServer.canvas_light_set_transform(lights[0], Transform2D(Vector2(0, 2), Vector2(-3, 0), Vector2(112, 96)))
			RenderingServer.canvas_light_set_texture_scale(lights[0], 1.5)
		2:
			RenderingServer.canvas_light_set_color(lights[0], Color(0.25, 0.5, 0.75, 1))
			RenderingServer.canvas_light_set_energy(lights[0], 2)
			RenderingServer.canvas_light_set_height(lights[0], 0.5)
			RenderingServer.canvas_light_set_blend_mode(lights[0], RenderingServer.CANVAS_LIGHT_BLEND_MODE_SUB)
			RenderingServer.canvas_light_set_item_cull_mask(lights[0], 2)
			RenderingServer.canvas_light_set_z_range(lights[0], -10, 120)
			RenderingServer.canvas_light_set_layer_range(lights[0], -2, 4)
			RenderingServer.canvas_light_set_texture(lights[0], textures[1].get_rid())
			RenderingServer.canvas_light_set_texture_offset(lights[0], Vector2(4, -8))
		3: RenderingServer.canvas_light_attach_to_canvas(lights[0], RID())
		4: RenderingServer.canvas_light_attach_to_canvas(lights[0], get_canvas())
		5: RenderingServer.canvas_light_set_enabled(lights[1], false)
		6: RenderingServer.canvas_light_set_enabled(lights[1], true)
		7:
			RenderingServer.free_rid(lights[2])
			lights[2] = RID()
		8:
			var canvas := _canvas()
			_attach(canvas, 1)
			_light(canvas, 268, textures[0])
		9:
			RenderingServer.free_rid(canvases[0])
			canvases[0] = RID()
		10:
			var a := _canvas()
			var b := _canvas()
			_attach(b, 2)
			_attach(a, 1)
			_mix(_light(a, 268, textures[0]), Color(1, 0, 0, 1))
			_mix(_light(b, 268, textures[0]), Color(0, 1, 0, 1))
		11: RenderingServer.canvas_light_set_shadow_enabled(lights[0], true)
		12: RenderingServer.canvas_light_set_mode(lights[1], RenderingServer.CANVAS_LIGHT_MODE_DIRECTIONAL)
		13:
			var unsupported := _texture(64, false, Image.FORMAT_RGBAF)
			RenderingServer.canvas_light_set_texture(lights[4], unsupported.get_rid())
	RenderingServer.canvas_item_set_z_index(items[0], 100 + step)

func _picture(step: int) -> void:
	await RenderingServer.frame_post_draw
	var image := get_viewport().get_texture().get_image()
	var result := image.save_png(OS.get_environment("GRC_LIGHT_PICTURES") + "/step-%02d.png" % step)
	if result != OK:
		push_error("could not save light reference picture")
		get_tree().quit(1)

func _process(_delta: float) -> void:
	frame += 1
	if frame == 3:
		print("extension status=", GDExtensionManager.load_extension(OS.get_environment("GRC_EXTENSION")))
	if frame >= 12 and (frame - 12) % 6 == 0:
		var step := (frame - 12) / 6
		if step == 14:
			get_tree().quit()
			return
		_change(step)
		capture_step = step
	elif frame >= 14 and (frame - 14) % 6 == 0 and DisplayServer.get_name() != "headless":
		_picture(capture_step)

func _exit_tree() -> void:
	for light in lights:
		if light.is_valid(): RenderingServer.free_rid(light)
	for item in items:
		RenderingServer.free_rid(item)
	for canvas in canvases:
		if canvas.is_valid(): RenderingServer.free_rid(canvas)
