extends Node2D
## Canvas 2D globals fixture: flat areas coloured by global shader parameters and by a canvas
## texture's shininess, then one change to the globals at a time (../README.md).
##
## `rs_float` is set on every frame to frame / 64, so a recorded transaction says which frame it
## shows. The project's start values, the areas and their colours after the last change are in
## expected.json. RS_FIXTURE_STEP_LOG gets every RID the runner needs to name, and for each frame
## that changes what shaders see, the new values (null: no longer known).

const PIXEL_FRAME: int = 60
const QUIT_FRAME: int = 66

## Image sizes name the textures in a recording; sampler.tres is 6x6.
const DIFFUSE_SIZE: int = 4
const SPECULAR_SIZE: int = 5
const BY_OBJECT_SIZE: int = 16
const BY_RID_SIZE: int = 8
const FREED_SIZE: int = 32
const FINAL_SIZE: int = 12
const LOADED_SIZE: int = 20

## What each area's shader writes; `specular` and `shininess` are sprites of a canvas texture.
const FRAGMENTS: Dictionary[String, String] = {
	"color": "global uniform vec4 rs_color;\nvoid fragment() { COLOR = rs_color; }",
	"scalars":
	"""global uniform float rs_float;
global uniform int rs_int;
global uniform vec2 rs_vec2;
global uniform bool rs_bool;
void fragment() {
	COLOR = vec4(float(rs_int) / 8.0, rs_vec2.x, rs_bool ? 1.0 : 0.0, 1.0) + vec4(rs_float * 0.0);
}""",
	"matrix":
	"""global uniform mat3 rs_transform;
global uniform mat2 rs_mat2;
void fragment() { COLOR = vec4(rs_transform[2].x, rs_transform[2].y, rs_mat2[1].x, 1.0); }""",
	"sampler": "global uniform sampler2D rs_sampler;\nvoid fragment() { COLOR = texture(rs_sampler, UV); }",
	"held": "global uniform sampler2D rs_empty;\nvoid fragment() { COLOR = texture(rs_empty, UV); }",
	"added": "global uniform float rs_added;\nvoid fragment() { COLOR = vec4(rs_added, rs_added, 0.0, 1.0); }",
	"loaded":
	"global uniform sampler2D rs_by_loaded;\nvoid fragment() { COLOR = texture(rs_by_loaded, UV); }",
	"volume":
	"global uniform sampler3D rs_volume;\nvoid fragment() { COLOR = texture(rs_volume, vec3(0.5)); }",
	"specular": "void fragment() { COLOR = vec4(SPECULAR_SHININESS.rgb, 1.0); }",
	"shininess": "void fragment() { COLOR = vec4(vec3(SPECULAR_SHININESS.a), 1.0); }",
}

var _frame: int = 0
var _areas: Dictionary[String, Rect2] = {}
var _log: FileAccess

var _by_object: ImageTexture
var _by_rid: ImageTexture
var _freed: RID
var _final: ImageTexture


func _ready() -> void:
	if OS.has_environment("RS_FIXTURE_STEP_LOG"):
		_log = FileAccess.open(OS.get_environment("RS_FIXTURE_STEP_LOG"), FileAccess.WRITE)
	var layout: Dictionary = JSON.parse_string(FileAccess.get_file_as_string("res://expected.json"))
	var areas: Array = layout["areas"]
	for area: Dictionary in areas:
		var rect: Array = area["rect"]
		var x: float = rect[0]
		var y: float = rect[1]
		var width: float = rect[2]
		var height: float = rect[3]
		var name_of: String = area["name"]
		_areas[name_of] = Rect2(x, y, width, height)
	# The one whose global has a type the stream has no form for, so it has no colour to expect.
	_areas["volume"] = Rect2(140, 80, 40, 40)

	var project: Texture2D = load("res://sampler.tres")
	_note("project", project.get_rid())
	var white: ImageTexture = _texture(DIFFUSE_SIZE, Color.WHITE)
	for area_name: String in ["color", "scalars", "matrix", "sampler", "held", "loaded", "volume"]:
		_area(area_name, white)
	var canvas: CanvasTexture = CanvasTexture.new()
	canvas.diffuse_texture = white
	canvas.specular_texture = _texture(SPECULAR_SIZE, Color.WHITE)
	canvas.specular_color = Color(0.5, 0.25, 0.75)
	canvas.specular_shininess = 0.25
	_area("specular", canvas)
	_area("shininess", canvas)


func _process(_delta: float) -> void:
	_frame += 1
	RenderingServer.global_shader_parameter_set(&"rs_float", _frame / 64.0)
	_change()
	if _frame == PIXEL_FRAME:
		_read_pixels()
	if _frame == QUIT_FRAME:
		get_tree().quit()


func _change() -> void:
	match _frame:
		6:
			RenderingServer.global_shader_parameter_set_override(&"rs_int", 6)
			_changed("rs_int", 6)
		9:
			# Under the override, so what shaders see does not change.
			RenderingServer.global_shader_parameter_set(&"rs_int", 5)
		12:
			RenderingServer.global_shader_parameter_set_override(&"rs_int", null)
			_changed("rs_int", 5)
		15:
			# The values they already have.
			RenderingServer.global_shader_parameter_set(&"rs_vec2", Vector2(0.25, 0.5))
			RenderingServer.global_shader_parameter_set(&"rs_color", Color(0.25, 0.5, 0.75, 1))
		18:
			RenderingServer.global_shader_parameter_add(
				&"rs_added", RenderingServer.GLOBAL_VAR_TYPE_FLOAT, 0.75
			)
			_changed("rs_added", 0.75)
			_area("added", _texture(DIFFUSE_SIZE, Color.WHITE))
		21:
			RenderingServer.global_shader_parameter_remove(&"rs_removed")
			_changed("rs_removed", null)
		24:
			_by_object = _texture(BY_OBJECT_SIZE, Color8(224, 96, 32))
			RenderingServer.global_shader_parameter_set(&"rs_sampler", _by_object)
			_changed_texture("rs_sampler", "by_object", _by_object.get_rid())
		27:
			_by_rid = _texture(BY_RID_SIZE, Color8(32, 159, 96))
			RenderingServer.global_shader_parameter_set(&"rs_sampler", _by_rid.get_rid())
			_changed_texture("rs_sampler", "by_rid", _by_rid.get_rid())
		30:
			_freed = RenderingServer.texture_2d_create(_image(FREED_SIZE, Color.RED))
			RenderingServer.global_shader_parameter_set(&"rs_empty", _freed)
			_changed_texture("rs_empty", "freed", _freed)
		33:
			RenderingServer.free_rid(_freed)
			_changed("rs_empty", null)
		36:
			_final = _texture(FINAL_SIZE, Color8(159, 32, 223))
			RenderingServer.global_shader_parameter_set(&"rs_empty", _final)
			_changed_texture("rs_empty", "final", _final.get_rid())
		39:
			RenderingServer.global_shader_parameter_set(&"rs_color", Color(0.75, 0.25, 0.5, 1))
			_changed("rs_color", [0.75, 0.25, 0.5, 1.0])
		42:
			RenderingServer.global_shader_parameter_set(&"rs_bool", false)
			_changed("rs_bool", false)
		45:
			RenderingServer.global_shader_parameter_set(
				&"rs_transform", Transform2D(Vector2(1, 0), Vector2(0, 1), Vector2(0.75, 0.125))
			)
			_changed("rs_transform", [1.0, 0.0, 0.0, 1.0, 0.75, 0.125])
		48:
			RenderingServer.global_shader_parameter_set(
				&"rs_mat2", PackedFloat32Array([0.5, 0.25, 0.125, 1.0])
			)
			_changed("rs_mat2", [0.5, 0.25, 0.125, 1.0])
		51:
			# The texture it already has.
			RenderingServer.global_shader_parameter_set(&"rs_sampler", _by_rid.get_rid())
		54:
			# As an Object, so the capture can see its class.
			var loaded: Texture2D = load("res://loaded.tres")
			RenderingServer.global_shader_parameter_set(&"rs_by_loaded", loaded)
			_changed_texture("rs_by_loaded", "loaded", loaded.get_rid())


func _changed(global_name: String, value: Variant) -> void:
	_write({"frame": _frame, "global": global_name, "value": value})


func _changed_texture(global_name: String, texture_name: String, rid: RID) -> void:
	_note(texture_name, rid)
	_changed(global_name, {"texture": texture_name})


## A sprite over the area's rectangle that draws `texture` with the area's shader.
func _area(area_name: String, texture: Texture2D) -> void:
	var shader: Shader = Shader.new()
	shader.code = "shader_type canvas_item;\n" + FRAGMENTS[area_name]
	var material: ShaderMaterial = ShaderMaterial.new()
	material.shader = shader
	var sprite: Sprite2D = Sprite2D.new()
	sprite.centered = false
	sprite.texture = texture
	sprite.material = material
	sprite.position = _areas[area_name].position
	sprite.scale = _areas[area_name].size / texture.get_size()
	add_child(sprite)
	_note("shader_" + area_name, shader.get_rid())


## The colour the engine drew in the middle of each area. A headless engine draws nothing.
func _read_pixels() -> void:
	if DisplayServer.get_name() == "headless":
		return
	var image: Image = get_viewport().get_texture().get_image()
	for area_name: String in _areas:
		var at: Vector2i = Vector2i(_areas[area_name].get_center())
		var colour: Color = image.get_pixelv(at)
		_write({"pixel": area_name, "rgb": [colour.r8, colour.g8, colour.b8]})


func _note(name_of: String, rid: RID) -> void:
	_write({"name": name_of, "rid": str(rid.get_id())})


func _write(line: Dictionary) -> void:
	if _log != null:
		_log.store_line(JSON.stringify(line))
		_log.flush()


func _image(size: int, color: Color) -> Image:
	var image: Image = Image.create_empty(size, size, false, Image.FORMAT_RGBA8)
	image.fill(color)
	return image


func _texture(size: int, color: Color) -> ImageTexture:
	return ImageTexture.create_from_image(_image(size, color))
