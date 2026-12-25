extends Node2D
## Canvas inputs fixture: what a canvas draws from resources the capture first sees late.
##
## `_ready` creates two texture placeholders and their source textures before the capture loads.
## At fixture frame LOAD_FRAME `_process` loads the extension (GRC_EXTENSION), which arms with
## GRC_ADOPT=arm, and replaces both placeholders in the same call, before the first adoption drain:
## one after a material names it, one before. One more texture is created after them.

const LOAD_FRAME: int = 6
const QUIT_FRAME_DEFAULT: int = 40

const SHADER_CODE: String = """shader_type canvas_item;
uniform sampler2D picture;
void fragment() { COLOR = texture(picture, UV); }
"""

var _frame: int = 0
var _quit_frame: int = QUIT_FRAME_DEFAULT

var _placeholder_named: RID
var _placeholder_replaced: RID
var _source_named: RID
var _source_replaced: RID
var _owned: Array[RID] = []
var _items: int = 0


func _ready() -> void:
	if OS.has_environment("RS_FIXTURE_QUIT_FRAME"):
		_quit_frame = OS.get_environment("RS_FIXTURE_QUIT_FRAME").to_int()
	_placeholder_named = _own(RenderingServer.texture_2d_placeholder_create())
	_placeholder_replaced = _own(RenderingServer.texture_2d_placeholder_create())
	# texture_replace frees its source, so the sources are not owned here.
	_source_named = RenderingServer.texture_2d_create(_image(4, Color.RED))
	_source_replaced = RenderingServer.texture_2d_create(_image(8, Color.GREEN))


func _process(_delta: float) -> void:
	_frame += 1
	if _frame == LOAD_FRAME:
		_load_extension()
		_replace_and_draw()
	if _frame == _quit_frame:
		for index: int in range(_owned.size() - 1, -1, -1):
			RenderingServer.free_rid(_owned[index])
		get_tree().quit()


func _load_extension() -> void:
	if not OS.has_environment("GRC_EXTENSION"):
		print("[fixture] extension load status=skipped (GRC_EXTENSION not set)")
		return
	var path: String = OS.get_environment("GRC_EXTENSION")
	var status: GDExtensionManager.LoadStatus = GDExtensionManager.load_extension(path)
	print("[fixture] extension load status=%d frame=%d path=%s" % [status, _frame, path])


func _replace_and_draw() -> void:
	var shader: RID = _own(RenderingServer.shader_create())
	RenderingServer.shader_set_code(shader, SHADER_CODE)

	var material_named: RID = _material(shader)
	RenderingServer.material_set_param(material_named, "picture", _placeholder_named)
	RenderingServer.texture_replace(_placeholder_named, _source_named)

	RenderingServer.texture_replace(_placeholder_replaced, _source_replaced)
	var material_replaced: RID = _material(shader)
	RenderingServer.material_set_param(material_replaced, "picture", _placeholder_replaced)

	var later: RID = _own(RenderingServer.texture_2d_create(_image(2, Color.BLUE)))

	_draw_with(material_named, Rect2(16, 16, 128, 128))
	_draw_with(material_replaced, Rect2(176, 16, 128, 128))
	var item: RID = _item()
	RenderingServer.canvas_item_add_texture_rect(item, Rect2(336, 16, 128, 128), later)

	_log_step({
		"placeholder_named": str(_placeholder_named.get_id()),
		"placeholder_replaced": str(_placeholder_replaced.get_id()),
		"material_named": str(material_named.get_id()),
		"material_replaced": str(material_replaced.get_id()),
		"later": str(later.get_id()),
	})


func _own(rid: RID) -> RID:
	_owned.append(rid)
	return rid


func _image(size: int, color: Color) -> Image:
	var image: Image = Image.create_empty(size, size, false, Image.FORMAT_RGBA8)
	image.fill(color)
	return image


func _material(shader: RID) -> RID:
	var material: RID = _own(RenderingServer.material_create())
	RenderingServer.material_set_shader(material, shader)
	return material


func _item() -> RID:
	var item: RID = _own(RenderingServer.canvas_item_create())
	RenderingServer.canvas_item_set_parent(item, get_canvas_item())
	RenderingServer.canvas_item_set_draw_index(item, _items)
	_items += 1
	return item


func _draw_with(material: RID, rect: Rect2) -> void:
	var item: RID = _item()
	RenderingServer.canvas_item_set_material(item, material)
	RenderingServer.canvas_item_add_rect(item, rect, Color.WHITE)


func _log_step(entry: Dictionary) -> void:
	if not OS.has_environment("RS_FIXTURE_STEP_LOG"):
		return
	var path: String = OS.get_environment("RS_FIXTURE_STEP_LOG")
	var file: FileAccess = FileAccess.open(path, FileAccess.WRITE)
	if file == null:
		printerr("[fixture] error: cannot write %s" % path)
		return
	file.store_line(JSON.stringify(entry))
	file.close()
