extends Node

const CHANGES = 200
const PHASES = ["process", "deferred", "physics_process", "frame_pre_draw"]
var capture
var item: RID
var log_file: FileAccess
var phase := 0
var counter := 0
var writes := 0


func _ready() -> void:
	if GDExtensionManager.load_extension(OS.get_environment("GRC_EXTENSION")) != OK:
		get_tree().quit(1)
		return
	capture = Engine.get_singleton("RenderStreamCapture")
	log_file = FileAccess.open(OS.get_environment("RS_DRAW_LOG"), FileAccess.WRITE)
	if not log_file or not capture or capture.state()["state"] != "armed":
		push_error("Expected an armed capture and a writable draw log")
		get_tree().quit(1)
		return
	item = RenderingServer.canvas_item_create()
	RenderingServer.canvas_item_set_parent(item, get_viewport().find_world_2d().canvas)
	RenderingServer.frame_pre_draw.connect(_pre_draw)
	RenderingServer.frame_post_draw.connect(_post_draw)


func _process(_delta: float) -> void:
	if phase == 0:
		_write()
	elif phase == 1:
		_write.call_deferred()


func _physics_process(_delta: float) -> void:
	if phase == 2:
		_write()


func _pre_draw() -> void:
	if phase == 3:
		_write()


func _write() -> void:
	# Several physics ticks can precede a draw. Don't start the next phase until it returns.
	if counter == (phase + 1) * CHANGES:
		return
	counter += 1
	writes += 1
	var col := counter % 32
	var row := counter >> 5
	RenderingServer.canvas_item_clear(item)
	RenderingServer.canvas_item_add_rect(
		item, Rect2(col * 16, row * 12, 16, 12), Color8(col * 8, row * 8, 255)
	)


func _pixels() -> int:
	var image := get_viewport().get_texture().get_image()
	if not image or image.get_size() != Vector2i(640, 360):
		return -1
	var found := -1
	for row in 26:
		for col in 32:
			var pixel := image.get_pixel(col * 16 + 8, row * 12 + 6)
			if pixel == Color.BLACK:
				continue
			if found != -1 or pixel.b8 != 255 or pixel.r8 != col * 8 or pixel.g8 != row * 8:
				return -1
			found = row * 32 + col
	return found


func _post_draw() -> void:
	var frame: int = capture.state()["frame_callbacks"] + 1
	var pixels := _pixels()
	log_file.store_line(JSON.stringify({
		"frame": frame, "phase": PHASES[phase], "writes": writes, "pixels": pixels
	}))
	if pixels < 1 or pixels > CHANGES * PHASES.size():
		push_error("Expected one matching rectangle position and color at frame %d" % frame)
		get_tree().quit(1)
		return
	writes = 0
	if counter == (phase + 1) * CHANGES:
		if phase + 1 == PHASES.size():
			get_tree().quit()
		else:
			phase += 1


func _exit_tree() -> void:
	# quit() can leave one more draw, which also needs a readback.
	if log_file:
		log_file.close()
	if item.is_valid():
		RenderingServer.free_rid(item)
