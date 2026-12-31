extends Node
## Hold the same pose on either side of a toggle so the replay can compare
## a live reference with the exact pixels of the following bake.

var _frame := 0
var _background: Node2D
var _figure: Node2D
var _burst: GPUParticles2D


func _rect(parent: Node2D, bounds: Rect2, color: Color) -> void:
	var rect := ColorRect.new()
	rect.position = bounds.position
	rect.size = bounds.size
	rect.color = color
	parent.add_child(rect)


func _ready() -> void:
	var scene := Node2D.new()
	# Each transform snaps separately. Together these offsets cross a pixel.
	scene.position = Vector2(4.375, 2)
	add_child(scene)
	_background = Node2D.new()
	_background.add_to_group("scenewire_background_root")
	scene.add_child(_background)
	_rect(_background, Rect2(0, 18, 126, 95), Color(0.2, 0.9, 0.3, 0.5))
	_rect(_background, Rect2(60, 42, 130, 90), Color(1.0, 0.2, 0.1, 0.75))
	_rect(_background, Rect2(-360, 174, 1100, 60), Color(0.3, 0.6, 0.8))

	_figure = Node2D.new()
	_figure.z_index = 1
	scene.add_child(_figure)
	_rect(_figure, Rect2(-10, -30, 20, 50), Color.YELLOW)
	_rect(_figure, Rect2(-16, -50, 32, 24), Color.WHITE)

	var dot := Image.create_empty(8, 8, false, Image.FORMAT_RGBA8)
	dot.fill(Color.WHITE)
	var pm := ParticleProcessMaterial.new()
	pm.particle_flag_disable_z = true
	pm.gravity = Vector3.ZERO
	pm.direction = Vector3(1, 0, 0)
	pm.initial_velocity_min = 50.0
	pm.initial_velocity_max = 70.0
	pm.spread = 15.0
	_burst = GPUParticles2D.new()
	_burst.texture = ImageTexture.create_from_image(dot)
	_burst.process_material = pm
	_burst.position = Vector2(160, 292)
	_burst.z_index = 2
	_burst.lifetime = 1.0
	_burst.amount = 7
	_burst.one_shot = true
	_burst.explosiveness = 1.0
	_burst.emitting = false
	scene.add_child(_burst)


func _process(_delta: float) -> void:
	_frame += 1
	_figure.position = Vector2(50 + 22 * _frame, 200)
	if _frame < 18:
		if _frame != 5:
			_background.position.x = 15 * _frame + 0.375
		if _frame == 7:
			_burst.restart()
		if _frame == 10:
			_rect(_background, Rect2(210, 30, 80, 80), Color.CYAN)
	elif _frame == 18:
		_background.queue_free()
	if _frame == 22:
		get_tree().quit()
