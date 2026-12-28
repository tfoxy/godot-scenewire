extends Node2D
## Canvas 2D fixture: the root view and a canvas texture's maps and shading, changed one at a time
## (README.md).
##
## Before the capture loads, `_ready` sets the root cull mask and builds a canvas texture with both
## maps and its own shading, cached at a resource path as a loaded one is, and drawn by a sprite.
## At LOAD_FRAME `_process` loads the extension
## (GRC_EXTENSION). At STANDBY_FRAME, before a deferred arm, it builds a second canvas texture and
## calls two root setters on the RenderingServer, which the root Viewport node does not see. From
## FIRST_CHANGE_FRAME on, one value changes every CHANGE_STEP frames.

const LOAD_FRAME: int = 6
const STANDBY_FRAME: int = 8
const FIRST_CHANGE_FRAME: int = 20
const CHANGE_STEP: int = 3
const QUIT_FRAME_DEFAULT: int = 50

## Image sizes name the textures in the recording.
const DIFFUSE_SIZE: int = 4
const NORMAL_SIZE: int = 2
const SPECULAR_SIZE: int = 16
const NEW_NORMAL_SIZE: int = 8
const STANDBY_DIFFUSE_SIZE: int = 32
const STANDBY_SPECULAR_SIZE: int = 64

var _frame: int = 0
var _quit_frame: int = QUIT_FRAME_DEFAULT

var _canvas_texture: CanvasTexture
var _specular: Texture2D


func _ready() -> void:
	if OS.has_environment("RS_FIXTURE_QUIT_FRAME"):
		_quit_frame = OS.get_environment("RS_FIXTURE_QUIT_FRAME").to_int()
	get_viewport().canvas_cull_mask = 0x0f
	_specular = _texture(SPECULAR_SIZE, Color(0.5, 0.5, 0.5))
	_canvas_texture = _canvas(DIFFUSE_SIZE, _specular)
	_canvas_texture.specular_color = Color(0.5, 0.25, 0.75)
	_canvas_texture.specular_shininess = 0.25
	_cache(_canvas_texture, "res://adopted_canvas.tres")
	_sprite(_canvas_texture, Vector2(64, 64))


func _process(_delta: float) -> void:
	_frame += 1
	if _frame == LOAD_FRAME:
		_load_extension()
	elif _frame == STANDBY_FRAME:
		_stand_by()
	elif _frame >= FIRST_CHANGE_FRAME and (_frame - FIRST_CHANGE_FRAME) % CHANGE_STEP == 0:
		_change(floori((_frame - FIRST_CHANGE_FRAME) / float(CHANGE_STEP)))
	if _frame == _quit_frame:
		get_tree().quit()


func _load_extension() -> void:
	if not OS.has_environment("GRC_EXTENSION"):
		print("[fixture] extension load status=skipped (GRC_EXTENSION not set)")
		return
	var path: String = OS.get_environment("GRC_EXTENSION")
	var status: GDExtensionManager.LoadStatus = GDExtensionManager.load_extension(path)
	print("[fixture] extension load status=%d frame=%d path=%s" % [status, _frame, path])


func _stand_by() -> void:
	var standby: CanvasTexture = _canvas(
		STANDBY_DIFFUSE_SIZE, _texture(STANDBY_SPECULAR_SIZE, Color(0.5, 0.5, 0.5))
	)
	standby.specular_color = Color(0.25, 0.75, 0.125)
	standby.specular_shininess = 0.5
	_sprite(standby, Vector2(192, 64))
	var root: RID = get_viewport().get_viewport_rid()
	RenderingServer.viewport_set_canvas_cull_mask(root, 0x1f)
	RenderingServer.viewport_set_snap_2d_transforms_to_pixel(root, true)


func _change(index: int) -> void:
	match index:
		0:
			get_viewport().canvas_cull_mask = 0x03
		1:
			get_viewport().snap_2d_vertices_to_pixel = true
		2:
			RenderingServer.set_default_clear_color(Color(0.5, 0.25, 0.125))
		3:
			_canvas_texture.normal_texture = _texture(NEW_NORMAL_SIZE, Color(0.5, 0.5, 1.0))
		4:
			_canvas_texture.specular_color = Color(0.125, 0.5, 0.25)
		5:
			_canvas_texture.specular_shininess = 0.75
		6:
			# A float texture taller than four rows, which the default format policy refuses.
			_canvas_texture.specular_texture = ImageTexture.create_from_image(
				_image(8, Color.WHITE, Image.FORMAT_RF)
			)
		7:
			_canvas_texture.specular_texture = _specular


## A canvas texture with a diffuse of `size`, a normal map and `specular`.
func _canvas(size: int, specular: Texture2D) -> CanvasTexture:
	var canvas: CanvasTexture = CanvasTexture.new()
	canvas.diffuse_texture = _texture(size, Color.WHITE)
	canvas.normal_texture = _texture(NORMAL_SIZE, Color(0.5, 0.5, 1.0))
	canvas.specular_texture = specular
	return canvas


## Adoption finds a canvas texture among the cached resources of the project's files. The runner
## records a private copy of the project, so the file goes there.
func _cache(resource: Resource, path: String) -> void:
	var error: Error = ResourceSaver.save(resource, path)
	if error != OK:
		printerr("[fixture] error: cannot save %s: %d" % [path, error])
	resource.take_over_path(path)


func _sprite(texture: Texture2D, at: Vector2) -> void:
	var sprite: Sprite2D = Sprite2D.new()
	sprite.texture = texture
	sprite.position = at
	add_child(sprite)


func _image(size: int, color: Color, format: Image.Format) -> Image:
	var image: Image = Image.create_empty(size, size, false, format)
	image.fill(color)
	return image


func _texture(size: int, color: Color) -> ImageTexture:
	return ImageTexture.create_from_image(_image(size, color, Image.FORMAT_RGBA8))
