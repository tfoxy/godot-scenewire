extends Node2D

const SIZE := Vector2i(64, 64)
var frame := 0
var step := 0
var drawn_at := 0
var second_at := 0
var holder: SubViewport
var chain: Array[SubViewport] = []
var image_sprite: Sprite2D
var image_texture: ImageTexture
var sampled: Sprite2D
var stage_dir := OS.get_environment("GRC_ONCE_STAGE")
var pictures := OS.get_environment("GRC_ONCE_PICTURES")
var budget_drop := OS.get_environment("GRC_ONCE_BUDGET_DROP") == "1"

func _ready() -> void:
	get_viewport().canvas_cull_mask = 1
	visibility_layer = 3

func _viewport(parent: Node, shared_world := false) -> SubViewport:
	var vp := SubViewport.new()
	vp.size = SIZE
	vp.render_target_update_mode = SubViewport.UPDATE_DISABLED
	vp.render_target_clear_mode = SubViewport.CLEAR_MODE_ALWAYS
	vp.world_2d = get_viewport().world_2d if shared_world else World2D.new()
	vp.canvas_cull_mask = 2 if shared_world else 1
	parent.add_child(vp)
	return vp

func _sprite(parent: Node, texture: Texture2D) -> Sprite2D:
	var sprite := Sprite2D.new()
	sprite.centered = false
	sprite.texture = texture
	parent.add_child(sprite)
	return sprite

func _shade(vp: SubViewport, source: Texture2D, tint: String) -> void:
	var sprite := _sprite(vp, source)
	var shader := Shader.new()
	shader.code = "shader_type canvas_item; void fragment() { COLOR = texture(TEXTURE, UV) * vec4(%s); }" % tint
	var material := ShaderMaterial.new()
	material.shader = shader
	sprite.material = material

func _draw_step(next_step: int) -> void:
	step = next_step
	drawn_at = frame
	if holder == null:
		holder = _viewport(self)
		sampled = _sprite(holder, null)
		var display := _sprite(self, holder.get_texture())
		display.position = Vector2(32, 32)
		display.scale = Vector2(4, 4)
	# The nested viewport order draws the innermost before its consumer.
	var third := _viewport(holder)
	var second := _viewport(third)
	var first := _viewport(second, true)
	chain = [first, second, third]

	var image := Image.create_empty(SIZE.x, SIZE.y, false, Image.FORMAT_RGBA8)
	image.fill(Color(0.9, 0.2, 0.15, 1) if step == 1 else Color(0.12, 0.8, 0.35, 1))
	image.fill_rect(Rect2i(8, 8, 16, 16), Color.WHITE)
	image_texture = ImageTexture.create_from_image(image)
	image_sprite = _sprite(self, image_texture)
	image_sprite.visibility_layer = 2

	_shade(second, first.get_texture(), "1.0, 0.8, 1.0, 1.0" if step == 1 else "0.6, 1.0, 1.0, 1.0")
	_shade(third, second.get_texture(), "0.8, 1.0, 0.6, 1.0" if step == 1 else "1.0, 0.9, 0.8, 1.0")
	sampled.texture = third.get_texture()
	for vp in chain:
		vp.render_target_update_mode = SubViewport.UPDATE_ONCE
	holder.render_target_update_mode = SubViewport.UPDATE_ONCE
	print("once-late drawing ", step, " frame=", frame)

func _free_inputs() -> void:
	sampled.texture = null
	chain[2].free()
	chain.clear()
	image_sprite.free()
	image_texture = null
	print("once-late freed ", step, " frame=", frame)

func _grow_budget() -> void:
	var image := Image.create_empty(SIZE.x, SIZE.y, false, Image.FORMAT_RGBA8)
	image.fill(Color(0.1, 0.3, 0.8, 1))
	image.fill_rect(Rect2i(12, 12, 24, 24), Color.YELLOW)
	var sprite := _sprite(self, ImageTexture.create_from_image(image))
	sprite.position = Vector2(320, 32)
	var marker := FileAccess.open(stage_dir + "/budget-growth", FileAccess.WRITE)
	marker.store_line(str(frame))
	marker.close()

func _picture() -> void:
	if DisplayServer.get_name() == "headless":
		return
	await RenderingServer.frame_post_draw
	var image := get_viewport().get_texture().get_image()
	if image.save_png(pictures + "/step-%02d.png" % step) != OK:
		push_error("could not save one-shot reference picture")
		get_tree().quit(1)

func _process(_delta: float) -> void:
	frame += 1
	if frame == 3:
		print("extension status=", GDExtensionManager.load_extension(OS.get_environment("GRC_EXTENSION")))
	if frame == 12:
		_draw_step(1)
	if step != 0 and frame == drawn_at + 5:
		_free_inputs()
	if step != 0 and frame == drawn_at + 7:
		_picture()
	if step == 1 and frame == drawn_at + 65:
		var marker := FileAccess.open(stage_dir + "/late-go", FileAccess.WRITE)
		marker.store_line(str(frame))
		marker.close()
	if step == 1 and second_at == 0 and FileAccess.file_exists(stage_dir + "/late-ready"):
		second_at = frame + 12
	if step == 1 and frame == second_at:
		if budget_drop:
			_grow_budget()
		else:
			_draw_step(2)
	if budget_drop and second_at > 0 and frame == second_at + 24:
		get_tree().quit()
	if step == 2 and frame == drawn_at + 24:
		get_tree().quit()
	if frame > 1800:
		push_error("late viewer did not join")
		get_tree().quit(1)
