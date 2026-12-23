extends Node
## Gate 8 ASTC fixture. Every texture is made at runtime from integer arithmetic and has its own size,
## which is how a checker names it. The first wave exists before the first viewer's first
## transaction. The second is created while viewers are connected. README.md has the table.
##
## Environment (all optional):
##   RS_FIXTURE_WAVE_FRAME  the second wave, and `updated`'s in-place update (default 90)
##   RS_FIXTURE_QUIT_FRAME  default wave + 210
##   RS_FIXTURE_STEP_LOG    absolute path: one JSONL line per wave
##   RS_FIXTURE_SHOT_DIR    absolute dir: step-<k>.png, 7 frames after each wave (rendered runs only)

const START_FRAME: int = 1
const SETTLE_OFFSET: int = 7

const TEXTURES: Array[Dictionary] = [
	{"name": "backdrop", "w": 320, "h": 180, "format": "RGBA8", "x": 0, "y": 0},
	{"name": "glass", "w": 160, "h": 128, "format": "RGBA8", "x": 24, "y": 24, "alpha": true},
	{"name": "rgb", "w": 192, "h": 96, "format": "RGB8", "x": 324, "y": 4},
	{"name": "bc1", "w": 136, "h": 124, "format": "DXT1", "x": 4, "y": 200},
	{"name": "npot", "w": 150, "h": 110, "format": "RGBA8", "x": 144, "y": 200},
	{"name": "mip", "w": 128, "h": 128, "format": "RGBA8", "x": 300, "y": 200, "mipmaps": true},
	{"name": "small", "w": 64, "h": 64, "format": "RGBA8", "x": 520, "y": 4},
	{"name": "gray", "w": 224, "h": 80, "format": "L8", "x": 324, "y": 104},
	{"name": "updated", "w": 136, "h": 136, "format": "RGBA8", "x": 500, "y": 200},
	{"name": "wide", "w": 4400, "h": 40, "format": "RGBA8", "x": 0, "y": 326},
	{"name": "late", "w": 176, "h": 104, "format": "RGBA8", "x": 120, "y": 60, "alpha": true, "wave": 1},
	{"name": "late_rgb", "w": 200, "h": 100, "format": "RGB8", "x": 430, "y": 90, "wave": 1},
]


## Drawn by nodes made after the capture armed, never by the main scene's own node.
class Board extends Node2D:
	var textures: Dictionary = {}

	func _draw() -> void:
		for t: Dictionary in TEXTURES:
			var texture: Texture2D = textures.get(t["name"])
			var x: int = t["x"]
			var y: int = t["y"]
			if texture != null:
				draw_texture(texture, Vector2(x, y))


var _frame: int = 0
var _wave_frame: int = 90
var _quit_frame: int = 300
var _textures: Dictionary = {}
var _board: Board
var _shot_dir: String = ""
var _step_log: FileAccess


func _ready() -> void:
	if OS.has_environment("RS_FIXTURE_WAVE_FRAME"):
		_wave_frame = maxi(int(OS.get_environment("RS_FIXTURE_WAVE_FRAME")), START_FRAME + SETTLE_OFFSET + 2)
	_quit_frame = _wave_frame + 210
	if OS.has_environment("RS_FIXTURE_QUIT_FRAME"):
		_quit_frame = maxi(int(OS.get_environment("RS_FIXTURE_QUIT_FRAME")), _wave_frame + SETTLE_OFFSET + 1)
	_shot_dir = OS.get_environment("RS_FIXTURE_SHOT_DIR")
	if OS.has_environment("RS_FIXTURE_STEP_LOG"):
		_step_log = FileAccess.open(OS.get_environment("RS_FIXTURE_STEP_LOG"), FileAccess.WRITE)
	_board = Board.new()
	add_child(_board)


func _process(_delta: float) -> void:
	_frame += 1
	if _frame == START_FRAME:
		_create(0)
	elif _frame == _wave_frame:
		var updated: ImageTexture = _textures["updated"]
		for t: Dictionary in TEXTURES:
			if t["name"] == "updated":
				updated.update(_make(t, 1))
		_create(1)
	if _frame == START_FRAME + SETTLE_OFFSET:
		_shot("step-0.png")
	elif _frame == _wave_frame + SETTLE_OFFSET:
		_shot("step-1.png")
	if _frame >= _quit_frame:
		print("[fixture] quitting frame=%d" % _frame)
		get_tree().quit(0)


func _create(wave: int) -> void:
	for t: Dictionary in TEXTURES:
		if t.get("wave", 0) == wave:
			_textures[t["name"]] = ImageTexture.create_from_image(_make(t, 0))
	_board.textures = _textures
	_board.queue_redraw()
	if _step_log != null:
		_step_log.store_line("{\"step\":%d,\"applied_frame\":%d}" % [wave, _frame])
		_step_log.flush()


## The source of `t`. `variant` 1 is `updated`'s second content.
static func _make(t: Dictionary, variant: int) -> Image:
	var w: int = t["w"]
	var h: int = t["h"]
	var format: String = t["format"]
	var data := PackedByteArray()
	if format == "DXT1":
		data.resize((w / 4) * (h / 4) * 8)
		var at: int = 0
		for by: int in h / 4:
			for bx: int in w / 4:
				var c0: int = 0x8000 | ((bx * 31 / (w / 4)) << 11) | ((by * 63 / (h / 4)) << 5) | (31 - bx * 31 / (w / 4))
				var c1: int = c0 >> 2
				data.encode_u16(at, c0)
				data.encode_u16(at + 2, c1)
				for row: int in 4:
					data[at + 4 + row] = (bx * 7 + by * 13 + row * 57) & 0xFF
				at += 8
		return Image.create_from_data(w, h, false, Image.FORMAT_DXT1, data)
	var channels: int = {"RGBA8": 4, "RGB8": 3, "L8": 1}[format]
	var translucent: bool = t.get("alpha", false)
	var x0: int = t["x"]
	data.resize(w * h * channels)
	var at2: int = 0
	for y: int in h:
		for x: int in w:
			var ramp: int = ((x * 160) / w + (y * 80) / h + x0 + variant * 101) % 200
			var rgba: Array[int] = [40 + ramp, 30 + ramp * 3 / 4, 220 - ramp, 255]
			if translucent:
				# Opaque on the left quarter, half covered in the middle, clear on the right quarter.
				rgba[3] = 255 if x < w / 4 else (0 if x >= w * 3 / 4 else 128)
			for c: int in channels:
				data[at2 + c] = rgba[c]
			at2 += channels
	var image_format: Image.Format = {4: Image.FORMAT_RGBA8, 3: Image.FORMAT_RGB8, 1: Image.FORMAT_L8}[channels]
	var image := Image.create_from_data(w, h, false, image_format, data)
	if t.get("mipmaps", false):
		image.generate_mipmaps()
	return image


func _shot(file_name: String) -> void:
	if _shot_dir == "" or DisplayServer.get_name() == "headless":
		return
	await RenderingServer.frame_post_draw
	var err: Error = get_viewport().get_texture().get_image().save_png(_shot_dir.path_join(file_name))
	print("[fixture] shot saved=%s err=%d" % [file_name, err])
