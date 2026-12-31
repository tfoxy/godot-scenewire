extends Node2D
## A Parallax2D that repeats on both axes and a mirrored ParallaxLayer, shown at two scroll
## positions (run-repeated-layers.sh). Only the scroll moves: the emitter is held still.

const BUILD_FRAME := 12
const SCROLLS: Array[Vector2] = [Vector2(-15, -10), Vector2(-87, -61)]

var frame := 0
var scrolled_at := 0
var layer: Parallax2D
var background: ParallaxBackground
var stage_dir := OS.get_environment("GRC_REPEAT_STAGE")
var pictures := OS.get_environment("GRC_REPEAT_PICTURES")

func _image_texture() -> ImageTexture:
	var image := Image.create_empty(32, 32, false, Image.FORMAT_RGBA8)
	image.fill(Color(0.2, 0.4, 0.9))
	image.fill_rect(Rect2i(0, 0, 16, 16), Color.WHITE)
	image.fill_rect(Rect2i(20, 24, 12, 8), Color(0.9, 0.2, 0.2))
	return ImageTexture.create_from_image(image)

func _node(parent: Node, at: Vector2, draw_with := Callable()) -> Node2D:
	var node := Node2D.new()
	node.position = at
	if draw_with.is_valid():
		node.draw.connect(draw_with.bind(node))
	parent.add_child(node)
	return node

func _sprite(parent: Node, at: Vector2, texture: Texture2D) -> void:
	var sprite := Sprite2D.new()
	sprite.centered = false
	sprite.texture = texture
	sprite.position = at
	parent.add_child(sprite)

# Its own draw transform, inside a turned and unevenly scaled item.
func _draw_turned(node: Node2D) -> void:
	node.draw_rect(Rect2(0, 0, 40, 16), Color(0.2, 0.8, 0.3))
	node.draw_set_transform(Vector2(4, 22), 0.4)
	node.draw_rect(Rect2(0, 0, 28, 10), Color.YELLOW)

func _draw_child(node: Node2D) -> void:
	node.draw_rect(Rect2(0, 0, 14, 14), Color(0.9, 0.3, 0.8))

func _draw_text(node: Node2D) -> void:
	node.draw_string(ThemeDB.fallback_font, Vector2(0, 16), "Layer 42", HORIZONTAL_ALIGNMENT_LEFT, -1, 16)

# Both bars stick out above the clipping parent. clip_ignore stays on after the list ends, so the
# engine clips the first bar in the first copy only.
func _draw_overflow(node: Node2D) -> void:
	node.draw_rect(Rect2(10, -20, 30, 50), Color(0.9, 0.2, 0.2))
	RenderingServer.canvas_item_add_clip_ignore(node.get_canvas_item(), true)
	node.draw_rect(Rect2(70, -20, 30, 50), Color(0.2, 0.9, 0.9))

func _emitter(parent: Node, at: Vector2) -> void:
	var material := ParticleProcessMaterial.new()
	material.emission_shape = ParticleProcessMaterial.EMISSION_SHAPE_BOX
	material.emission_box_extents = Vector3(24, 8, 1)
	material.direction = Vector3(0, -1, 0)
	material.spread = 70.0
	material.initial_velocity_min = 20.0
	material.initial_velocity_max = 40.0
	material.gravity = Vector3.ZERO
	material.scale_min = 6.0
	material.scale_max = 6.0
	material.color = Color(1.0, 0.55, 0.1)
	var emitter := GPUParticles2D.new()
	emitter.position = at
	emitter.process_material = material
	emitter.amount = 12
	emitter.lifetime = 4.0
	emitter.explosiveness = 1.0
	emitter.use_fixed_seed = true
	emitter.seed = 7
	# Emitted and moved by the preprocess, then still.
	emitter.preprocess = 0.6
	emitter.speed_scale = 0.0
	emitter.fixed_fps = 30
	emitter.interpolate = false
	emitter.fract_delta = false
	# In world coordinates the item uses the identity transform, which is never repeated.
	emitter.local_coords = true
	parent.add_child(emitter)

func _build() -> void:
	var texture := _image_texture()
	layer = Parallax2D.new()
	layer.repeat_size = Vector2(220, 130)
	layer.repeat_times = 3
	add_child(layer)
	_sprite(layer, Vector2(12, 14), texture)
	var turned := _node(layer, Vector2(84, 18), _draw_turned)
	turned.rotation = 0.5
	turned.scale = Vector2(1.25, 0.8)
	_node(turned, Vector2(42, -6), _draw_child).rotation = -0.8
	_node(layer, Vector2(20, 70), _draw_text)
	_emitter(layer, Vector2(170, 84))

	background = ParallaxBackground.new()
	background.layer = 1
	add_child(background)
	var mirrored := ParallaxLayer.new()
	mirrored.motion_mirroring = Vector2(250, 0)
	background.add_child(mirrored)
	var clipper := Control.new()
	clipper.position = Vector2(120, 262)
	clipper.size = Vector2(120, 40)
	clipper.clip_contents = true
	clipper.mouse_filter = Control.MOUSE_FILTER_IGNORE
	mirrored.add_child(clipper)
	_node(clipper, Vector2.ZERO, _draw_overflow)
	_sprite(mirrored, Vector2(200, 316), texture)
	_scroll(0)

func _scroll(step: int) -> void:
	layer.scroll_offset = SCROLLS[step]
	background.scroll_offset = SCROLLS[step]

func _picture(step: int) -> void:
	await RenderingServer.frame_post_draw
	var image := get_viewport().get_texture().get_image()
	if image.save_png(pictures + "/step-%02d.png" % step) != OK:
		push_error("could not save the reference picture")
		get_tree().quit(1)

func _process(_delta: float) -> void:
	frame += 1
	if frame == 3:
		print("extension status=", GDExtensionManager.load_extension(OS.get_environment("GRC_EXTENSION")))
	if frame == BUILD_FRAME:
		_build()
	if frame == BUILD_FRAME + 40:
		_picture(1)
	if frame == BUILD_FRAME + 45:
		FileAccess.open(stage_dir + "/late-go", FileAccess.WRITE).store_line(str(frame))
	if scrolled_at == 0 and frame > BUILD_FRAME + 45 and FileAccess.file_exists(stage_dir + "/late-ready"):
		scrolled_at = frame + 30
	if frame == scrolled_at:
		_scroll(1)
		print("repeated-layers scroll frame=", Engine.get_process_frames())
	if scrolled_at > 0 and frame == scrolled_at + 30:
		_picture(2)
	if scrolled_at > 0 and frame == scrolled_at + 40:
		get_tree().quit()
	if frame > 1800:
		push_error("late viewer did not join")
		get_tree().quit(1)
