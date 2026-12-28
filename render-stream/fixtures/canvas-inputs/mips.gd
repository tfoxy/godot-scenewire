extends Node2D
## Canvas 2D mip level fixture: textures whose levels have different plain colours, each drawn
## reduced so that the colour on screen says which level was sampled (README.md).
##
## mips.json names the level colours, the textures and every draw with the level it shows. At
## LOAD_FRAME the scene loads the capture (GRC_EXTENSION), and at BUILD_FRAME, once it is armed, it
## makes the textures and the draws. A `late` draw starts with a plain filter and takes its own at
## LATE_FRAME, after a receiver has drawn its texture from level 0 alone. At PIXEL_FRAME a rendering
## engine reads the middle of each draw.
## RS_FIXTURE_STEP_LOG gets every RID the runner needs to name, and those colours.

const LOAD_FRAME: int = 4
const BUILD_FRAME: int = 14
const LATE_FRAME: int = 30
const PIXEL_FRAME: int = 36
const QUIT_FRAME: int = 42

const FILTERS: Dictionary[String, CanvasItem.TextureFilter] = {
	"nearest": CanvasItem.TEXTURE_FILTER_NEAREST,
	"nearest_mipmaps": CanvasItem.TEXTURE_FILTER_NEAREST_WITH_MIPMAPS,
	"linear_mipmaps": CanvasItem.TEXTURE_FILTER_LINEAR_WITH_MIPMAPS,
	"nearest_mipmaps_anisotropic": CanvasItem.TEXTURE_FILTER_NEAREST_WITH_MIPMAPS_ANISOTROPIC,
	"linear_mipmaps_anisotropic": CanvasItem.TEXTURE_FILTER_LINEAR_WITH_MIPMAPS_ANISOTROPIC,
}

## The hint is the only mipmap filter of this draw: its item's own filter has none.
const SAMPLER_SHADER: String = """shader_type canvas_item;
uniform sampler2D chain : filter_linear_mipmap;
void fragment() { COLOR = texture(chain, UV); }
"""

var _frame: int = 0
var _layout: Dictionary = {}
var _log: FileAccess
var _late: Dictionary[CanvasItem, CanvasItem.TextureFilter] = {}


func _ready() -> void:
	if OS.has_environment("RS_FIXTURE_STEP_LOG"):
		_log = FileAccess.open(OS.get_environment("RS_FIXTURE_STEP_LOG"), FileAccess.WRITE)
	_layout = JSON.parse_string(FileAccess.get_file_as_string("res://mips.json"))


func _process(_delta: float) -> void:
	_frame += 1
	if _frame == LOAD_FRAME:
		_load_extension()
	elif _frame == BUILD_FRAME:
		_build()
	elif _frame == LATE_FRAME:
		for item: CanvasItem in _late:
			item.texture_filter = _late[item]
	elif _frame == PIXEL_FRAME:
		_read_pixels()
	if _frame == QUIT_FRAME:
		get_tree().quit()


func _load_extension() -> void:
	if not OS.has_environment("GRC_EXTENSION"):
		print("[fixture] extension load status=skipped (GRC_EXTENSION not set)")
		return
	var path: String = OS.get_environment("GRC_EXTENSION")
	var status: GDExtensionManager.LoadStatus = GDExtensionManager.load_extension(path)
	print("[fixture] extension load status=%d frame=%d path=%s" % [status, _frame, path])


func _build() -> void:
	var textures: Dictionary[String, ImageTexture] = {}
	var entries: Array = _layout["textures"]
	for entry: Dictionary in entries:
		var name_of: String = entry["name"]
		var side: float = entry["size"]
		var format: String = entry["format"]
		var shift: float = entry["shift"]
		var image: Image = _chain(int(side), format, int(shift))
		var texture: ImageTexture = ImageTexture.create_from_image(image)
		textures[name_of] = texture
		_write({"name": name_of, "rid": str(texture.get_rid().get_id())})
	var draws: Array = _layout["draws"]
	for draw: Dictionary in draws:
		var texture_name: String = draw["texture"]
		var via: String = draw["via"]
		var filter: String = draw["filter"]
		var rect: Rect2 = _rect(draw)
		match via:
			"sprite":
				var sprite: Sprite2D = _sprite(textures[texture_name], rect)
				sprite.texture_filter = FILTERS[filter]
				if draw.get("late", false):
					_late[sprite] = sprite.texture_filter
					sprite.texture_filter = CanvasItem.TEXTURE_FILTER_NEAREST
			"surface":
				_surface(textures[texture_name], rect).texture_filter = FILTERS[filter]
			"sampler":
				_sampler(textures[texture_name], rect)


func _rect(draw: Dictionary) -> Rect2:
	var rect: Array = draw["rect"]
	var x: float = rect[0]
	var y: float = rect[1]
	var width: float = rect[2]
	var height: float = rect[3]
	return Rect2(x, y, width, height)


## A texture of `side` whose level n is the plain colour n + `shift` of mips.json's list, built byte
## for byte so that nothing between the list and the texture can filter or recompress it. Each
## texture has its own shift: two textures of equal bytes would share one payload.
func _chain(side: int, format: String, shift: int) -> Image:
	var colours: Array = _layout["levels"]
	var data: PackedByteArray = PackedByteArray()
	var width: int = side
	var level: int = 0
	while width >= 1:
		var colour: Array = colours[(level + shift) % colours.size()]
		if format == "dxt1":
			var blocks: int = ceili(width / 4.0)
			for _block: int in blocks * blocks:
				data.append_array(_dxt1_block(colour))
		else:
			var red: float = colour[0]
			var green: float = colour[1]
			var blue: float = colour[2]
			for _texel: int in width * width:
				data.append_array(PackedByteArray([int(red), int(green), int(blue), 255]))
		level += 1
		width = floori(width / 2.0)
	var image_format: Image.Format = (
		Image.FORMAT_DXT1 if format == "dxt1" else Image.FORMAT_RGBA8
	)
	return Image.create_from_data(side, side, true, image_format, data)


## A BC1 block of one colour: both endpoints that colour in RGB565, every index the first one. A
## channel of 0 or 255 is exact in 565.
func _dxt1_block(colour: Array) -> PackedByteArray:
	var red: float = colour[0]
	var green: float = colour[1]
	var blue: float = colour[2]
	var packed: int = (int(red) >> 3 << 11) | (int(green) >> 2 << 5) | (int(blue) >> 3)
	var low: int = packed & 0xff
	var high: int = packed >> 8
	return PackedByteArray([low, high, low, high, 0, 0, 0, 0])


func _sprite(texture: Texture2D, rect: Rect2) -> Sprite2D:
	var sprite: Sprite2D = Sprite2D.new()
	sprite.centered = false
	sprite.texture = texture
	sprite.position = rect.position
	sprite.scale = rect.size / texture.get_size()
	add_child(sprite)
	return sprite


## A quad surface of the rectangle's size over the whole texture.
func _surface(texture: Texture2D, rect: Rect2) -> MeshInstance2D:
	var size: Vector2 = rect.size
	var arrays: Array = []
	arrays.resize(Mesh.ARRAY_MAX)
	arrays[Mesh.ARRAY_VERTEX] = PackedVector2Array(
		[Vector2.ZERO, Vector2(size.x, 0), size, Vector2(0, size.y)]
	)
	arrays[Mesh.ARRAY_TEX_UV] = PackedVector2Array(
		[Vector2.ZERO, Vector2(1, 0), Vector2.ONE, Vector2(0, 1)]
	)
	arrays[Mesh.ARRAY_INDEX] = PackedInt32Array([0, 1, 2, 0, 2, 3])
	var mesh: ArrayMesh = ArrayMesh.new()
	mesh.add_surface_from_arrays(Mesh.PRIMITIVE_TRIANGLES, arrays)
	var instance: MeshInstance2D = MeshInstance2D.new()
	instance.mesh = mesh
	instance.texture = texture
	instance.position = rect.position
	add_child(instance)
	return instance


## A white sprite over the rectangle whose shader samples `texture` through its own hinted uniform.
func _sampler(texture: Texture2D, rect: Rect2) -> void:
	var shader: Shader = Shader.new()
	shader.code = SAMPLER_SHADER
	var material: ShaderMaterial = ShaderMaterial.new()
	material.shader = shader
	material.set_shader_parameter(&"chain", texture)
	var image: Image = Image.create_empty(4, 4, false, Image.FORMAT_RGBA8)
	image.fill(Color.WHITE)
	var sprite: Sprite2D = _sprite(ImageTexture.create_from_image(image), rect)
	sprite.texture_filter = CanvasItem.TEXTURE_FILTER_NEAREST
	sprite.material = material


## The colour the engine drew in the middle of each draw. A headless engine draws nothing.
func _read_pixels() -> void:
	if DisplayServer.get_name() == "headless":
		return
	var image: Image = get_viewport().get_texture().get_image()
	var draws: Array = _layout["draws"]
	for draw: Dictionary in draws:
		var name_of: String = draw["name"]
		var colour: Color = image.get_pixelv(Vector2i(_rect(draw).get_center()))
		_write({"pixel": name_of, "rgb": [colour.r8, colour.g8, colour.b8]})


func _write(line: Dictionary) -> void:
	if _log != null:
		_log.store_line(JSON.stringify(line))
		_log.flush()
