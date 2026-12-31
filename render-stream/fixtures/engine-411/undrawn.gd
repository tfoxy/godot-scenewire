extends SceneTree
## A headless Godot 4.1.1 host never draws. A body moves by physics, a HUD copies its position in
## _process and a marker copies it in frame_pre_draw, so one state holds one height three times.

const FRAMES := 240

class Shape:
	extends Node2D
	var color: Color
	func _draw():
		draw_rect(Rect2(0, 0, 8, 8), color)

class Body:
	extends RigidBody2D
	func _draw():
		draw_rect(Rect2(0, 0, 8, 8), Color.RED)

class Hud:
	extends Shape
	var body: Body
	var case: String
	func _process(_delta):
		if case == "force-sync":
			RenderingServer.force_sync()  # the body has moved and the HUD has not
		position.y = body.position.y
	func _physics_process(_delta):
		RenderingServer.force_sync()

var capture: Object
var case := OS.get_environment("RS_UNDRAWN_CASE")
var refused := []
var ended := false
var depth := 0


func _initialize():
	_run.call_deferred()


func _shape(shape: Shape, color: Color) -> Shape:
	shape.color = color
	root.add_child(shape)
	return shape


func _run():
	if GDExtensionManager.load_extension(OS.get_environment("GRC_EXTENSION")) != OK:
		quit(1)
		return
	capture = Engine.get_singleton("RenderStreamCapture")
	var body := Body.new()
	body.gravity_scale = 0
	body.can_sleep = false
	body.freeze = case == "still"
	body.linear_velocity = Vector2(0, 30)
	root.add_child(body)
	var hud: Hud = _shape(Hud.new(), Color.GREEN)
	hud.body = body
	hud.case = case
	var marker := _shape(Shape.new(), Color.BLUE)
	RenderingServer.frame_pre_draw.connect(func():
		depth += 1
		if depth == 1:
			marker.position.y = body.position.y
			# Both must return, whether a viewer is served right now or not.
			RenderingServer.force_sync()
			refused.append(capture.detach({}))
			if case.begins_with("handler-draws"):
				RenderingServer.force_draw()
		depth -= 1)
	capture.armed.connect(func(info): print("listening ", info.listen))
	capture.disarmed.connect(func(info):
		print("published ", info.published)
		ended = true)
	capture.arm_failed.connect(func(_reason): quit(1))
	if capture.arm({"GRC_SHADER_POLICY": "parametersOnly", "GRC_CAPTURE_FRAMES": "1"}) != OK:
		quit(1)
		return
	for tick in FRAMES:
		await process_frame
		if case == "still" and tick == 10:
			body.position.y = 77
	var drawn := Engine.get_frames_drawn()
	capture.disarm({"linger_ms": 500})
	while not ended:
		await process_frame
	print("drawn ", drawn, " handler ", refused.size(), " busy ", refused.count(44))
	quit()
