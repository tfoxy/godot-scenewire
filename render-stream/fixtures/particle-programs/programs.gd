extends Node2D

# Every emitter is frozen from its creation (speed scale zero), so its picture is
# the authored preprocess alone and every viewer reaches it on its own.
var frame := 0
var restart_at := 0
var materials: Array[ShaderMaterial] = []
var emitters: Array[GPUParticles2D] = []
var stage_dir := OS.get_environment("GRC_PROGRAMS_STAGE")
var pictures := OS.get_environment("GRC_PROGRAMS_PICTURES")

func _block(size: int) -> ImageTexture:
	var image := Image.create_empty(size, size, false, Image.FORMAT_RGBA8)
	image.fill(Color.WHITE)
	return ImageTexture.create_from_image(image)

# A preprocess of this many steps at 30 a second, just short of the last one's end. Godot 4.5.1 runs
# whole steps until it is past the time, 4.8 cuts the last one there: so both do the same work.
func _warm(steps: int) -> float:
	return steps / 30.0 - 0.0001

func _emitter(shader: String, at: Vector2, amount: int, lifetime: float, preprocess: float,
		local: bool, texture: Texture2D) -> GPUParticles2D:
	var material := ShaderMaterial.new()
	material.shader = load("res://%s.gdshader" % shader)
	materials.append(material)
	var particles := GPUParticles2D.new()
	particles.speed_scale = 0.0
	particles.use_fixed_seed = true
	particles.seed = 1234 + emitters.size()
	particles.fixed_fps = 30
	particles.amount = amount
	particles.lifetime = lifetime
	particles.preprocess = preprocess
	# Grids sit in the node's space; the sprites take the default, global, path.
	particles.local_coords = local
	particles.position = at
	particles.visibility_rect = Rect2(-50, -50, 720, 420)
	particles.texture = texture
	particles.texture_filter = CanvasItem.TEXTURE_FILTER_NEAREST
	particles.process_material = material
	emitters.append(particles)
	return particles

func _half_texture(k: int) -> ImageTexture:
	var image := Image.create_empty(4, 3, false, Image.FORMAT_RGBAH)
	for y in 3:
		for x in 4:
			image.set_pixel(x, y, Color(x - 1.0 + 0.2 * k, y * 1.5 - 0.5, ((x + 2 * y) % 5) * 0.5, 2.5 - x * 0.75))
	return ImageTexture.create_from_image(image)

func _tall_texture(k: int) -> ImageTexture:
	var image := Image.create_empty(3, 7, false, Image.FORMAT_RF)
	for y in 7:
		for x in 3:
			image.set_pixel(x, y, Color(((x * 3 + y * 5) % 11) * 0.2 + 0.12 * k, 0, 0))
	return ImageTexture.create_from_image(image)

func _create() -> void:
	var block := _block(8)
	add_child(_emitter("hashes", Vector2(16, 16), 64, 0.73, _warm(61), true, block))
	add_child(_emitter("floats", Vector2(112, 16), 64, 1.0, _warm(31), true, block))
	var textures := _emitter("textures", Vector2(208, 16), 128, 1.0, _warm(31), true, block)
	# A texture a uniform: OpenGL keeps filter and repeat on the texture object, so
	# uniforms sharing one would all read with the last one's hints. Their contents differ, so
	# that a texture bound to the wrong uniform shows. Only the tall ones of one repeat mode are
	# equal: the browser then reads one float body both unfiltered and filtered.
	for filter in 2:
		for repeat in 2:
			var hints := "%s_%s" % [["nearest", "linear"][filter], ["repeat", "clamp"][repeat]]
			materials[-1].set_shader_parameter("half_" + hints, _half_texture(filter * 2 + repeat))
			materials[-1].set_shader_parameter("tall_" + hints, _tall_texture(repeat))
	add_child(textures)
	var state := _emitter("state", Vector2(384, 16), 64, 0.73, _warm(61), true, block)
	state.amount_ratio = 0.75
	state.randomness = 0.5
	add_child(state)
	add_child(_emitter("motion", Vector2(10, 130), 12, 2.0, _warm(76), false, _block(9)))

func _restart() -> void:
	materials[3].set_shader_parameter("shift", 0.25)
	materials[4].set_shader_parameter("shift", 12.0)
	for particles in emitters:
		particles.restart(true)
	print("particle-programs restart frame=", frame)

func _picture(step: int) -> void:
	if DisplayServer.get_name() == "headless":
		return
	await RenderingServer.frame_post_draw
	var image := get_viewport().get_texture().get_image()
	if image.save_png(pictures + "/step-%02d.png" % step) != OK:
		push_error("could not save the reference picture")
		get_tree().quit(1)

func _process(_delta: float) -> void:
	frame += 1
	if frame == 3:
		print("extension status=", GDExtensionManager.load_extension(OS.get_environment("GRC_EXTENSION")))
	if frame == 12:
		_create()
	if frame == 36:
		_picture(1)
		var marker := FileAccess.open(stage_dir + "/late-go", FileAccess.WRITE)
		marker.store_line(str(frame))
		marker.close()
	if restart_at == 0 and FileAccess.file_exists(stage_dir + "/late-ready"):
		restart_at = frame + 30
	if frame == restart_at:
		_restart()
	if restart_at > 0 and frame == restart_at + 24:
		_picture(2)
	if restart_at > 0 and frame == restart_at + 36:
		get_tree().quit()
	if frame > 1800:
		push_error("late viewer did not join")
		get_tree().quit(1)
