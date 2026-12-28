extends Node2D
## Canvas inputs fixture: what a canvas draws from resources the capture does not see in the usual
## way (README.md).
##
## `_ready` creates two texture placeholders and their source textures before the capture loads.
## At fixture frame LOAD_FRAME `_process` loads the extension (GRC_EXTENSION), which arms with
## GRC_ADOPT=arm, and replaces both placeholders in the same call, before the first adoption drain:
## one after a material names it, one before. One more texture is created after them, and one quad is
## drawn twice: from a mesh in 2D format and from one in 3D format.

const LOAD_FRAME: int = 6
const QUIT_FRAME_DEFAULT: int = 40

const SHADER_CODE: String = """shader_type canvas_item;
uniform sampler2D picture;
void fragment() { COLOR = texture(picture, UV); }
"""

## Drawn under GRC_GLOBALS only, where the runner declares the project global it reads.
const GLOBAL_SHADER_CODE: String = """shader_type canvas_item;
global uniform vec4 rs_color;
void fragment() { COLOR = rs_color; }
"""

var _frame: int = 0
var _quit_frame: int = QUIT_FRAME_DEFAULT

var _placeholder_named: RID
var _placeholder_replaced: RID
var _source_named: RID
var _source_replaced: RID
var _owned: Array[RID] = []
var _items: Array[RID] = []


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
	# The items go a frame before what they name: a receiver that drops a material an item still
	# names prints an engine error.
	if _frame == _quit_frame - 1:
		_free_all(_items)
	if _frame == _quit_frame:
		_free_all(_owned)
		get_tree().quit()


func _free_all(rids: Array[RID]) -> void:
	for index: int in range(rids.size() - 1, -1, -1):
		RenderingServer.free_rid(rids[index])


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

	var mesh_flat: RID = _quad(false)
	var mesh_deep: RID = _quad(true)
	_draw_mesh(mesh_flat, Vector2(16, 176))
	_draw_mesh(mesh_deep, Vector2(176, 176))

	var entry: Dictionary = {
		"mesh_flat": str(mesh_flat.get_id()),
		"mesh_deep": str(mesh_deep.get_id()),
		# The engine's own format of the 3D surface, so the check cannot pass on a 2D one.
		"mesh_deep_format": str(RenderingServer.mesh_get_surface(mesh_deep, 0)["format"]),
		"placeholder_named": str(_placeholder_named.get_id()),
		"placeholder_replaced": str(_placeholder_replaced.get_id()),
		"material_named": str(material_named.get_id()),
		"material_replaced": str(material_replaced.get_id()),
		"later": str(later.get_id()),
	}
	if OS.has_environment("GRC_GLOBALS"):
		var global_shader: RID = _own(RenderingServer.shader_create())
		RenderingServer.shader_set_code(global_shader, GLOBAL_SHADER_CODE)
		_draw_with(_material(global_shader), Rect2(336, 176, 128, 128))
		entry["global_shader"] = str(global_shader.get_id())
	_log_step(entry)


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
	var item: RID = RenderingServer.canvas_item_create()
	RenderingServer.canvas_item_set_parent(item, get_canvas_item())
	RenderingServer.canvas_item_set_draw_index(item, _items.size())
	_items.append(item)
	return item


func _draw_with(material: RID, rect: Rect2) -> void:
	var item: RID = _item()
	RenderingServer.canvas_item_set_material(item, material)
	RenderingServer.canvas_item_add_rect(item, rect, Color.WHITE)


## One quad, from 2D vertices or from 3D vertices with the channels no canvas shader reads. The first
## vertex is the minimum corner: Godot pads the bounds of 2D vertices from the first one.
func _quad(deep: bool) -> RID:
	var corners: PackedVector2Array = PackedVector2Array(
		[Vector2(0, 0), Vector2(128, 0), Vector2(128, 128), Vector2(0, 128)]
	)
	var arrays: Array = []
	arrays.resize(RenderingServer.ARRAY_MAX)
	arrays[RenderingServer.ARRAY_VERTEX] = corners
	arrays[RenderingServer.ARRAY_COLOR] = PackedColorArray(
		[Color.RED, Color.GREEN, Color.BLUE, Color.WHITE]
	)
	arrays[RenderingServer.ARRAY_TEX_UV] = PackedVector2Array(
		[Vector2(0, 0), Vector2(1, 0), Vector2(1, 1), Vector2(0, 1)]
	)
	arrays[RenderingServer.ARRAY_INDEX] = PackedInt32Array([0, 1, 2, 0, 2, 3])
	if deep:
		var vertices: PackedVector3Array = PackedVector3Array()
		var normals: PackedVector3Array = PackedVector3Array()
		var tangents: PackedFloat32Array = PackedFloat32Array()
		var uv2: PackedVector2Array = PackedVector2Array()
		for index: int in range(corners.size()):
			vertices.append(Vector3(corners[index].x, corners[index].y, index * 3))
			normals.append(Vector3(0, 0, 1))
			tangents.append_array(PackedFloat32Array([1, 0, 0, 1]))
			uv2.append(Vector2(index, 1) / 4.0)
		arrays[RenderingServer.ARRAY_VERTEX] = vertices
		arrays[RenderingServer.ARRAY_NORMAL] = normals
		arrays[RenderingServer.ARRAY_TANGENT] = tangents
		arrays[RenderingServer.ARRAY_TEX_UV2] = uv2
	var mesh: RID = _own(RenderingServer.mesh_create())
	RenderingServer.mesh_add_surface_from_arrays(mesh, RenderingServer.PRIMITIVE_TRIANGLES, arrays)
	return mesh


func _draw_mesh(mesh: RID, at: Vector2) -> void:
	RenderingServer.canvas_item_add_mesh(_item(), mesh, Transform2D(0.0, at))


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
