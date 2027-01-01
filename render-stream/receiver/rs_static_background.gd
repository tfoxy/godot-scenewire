extends RefCounted
## Executes the planner's private-canvas operations. The planner owns the canvas
## and the items on it. This object owns just the target and its presentation.

# Below every CanvasLayer, including negative layers.
const FIRST_LAYER := -2147483647
const SNAP_INHERIT := 2
const COPY_SHADER := "shader_type canvas_item; render_mode unshaded, blend_disabled;"

var _core: WeakRef
var _owner: Viewport
var _main: RID
var _source: RID
var _target: RID
var _display: RID
var _quad: RID
var _shader: RID
var _material: RID
var _live := false
var _ticket := 0
var _owner_size: Vector2i
var _owner_transform: Transform2D
var _transparent: bool
var _snap_transforms: bool
var _snap_vertices: bool


func _init(core: Object, owner: Viewport) -> void:
	_core = weakref(core)
	_owner = owner
	_main = owner.get_viewport_rid()


func _create(source: RID, size: Vector2i, stretch: Transform2D) -> bool:
	_target = RenderingServer.viewport_create()
	if not _target.is_valid():
		return false
	RenderingServer.viewport_set_disable_3d(_target, true)
	# Match the owner's alpha and precision. Compatibility uses RGB10_A2
	# for opaque viewports and RGBA8 for transparent ones.
	RenderingServer.viewport_set_transparent_background(_target, _owner.transparent_bg)
	RenderingServer.viewport_set_size(_target, size.x, size.y)
	RenderingServer.viewport_set_global_canvas_transform(_target, stretch)
	_source = source
	RenderingServer.viewport_attach_canvas(_target, _source)
	# A parentless target activated after the owner draws after it (children
	# first, then roots in activation order). On refresh the owner samples the
	# previous complete image before UPDATE_ONCE replaces it.
	RenderingServer.viewport_set_active(_target, true)
	var texture := RenderingServer.viewport_get_texture(_target)
	if not texture.is_valid():
		return false

	_shader = RenderingServer.shader_create()
	_material = RenderingServer.material_create()
	_display = RenderingServer.canvas_create()
	_quad = RenderingServer.canvas_item_create()
	if not (_shader.is_valid() and _material.is_valid() and _display.is_valid() and _quad.is_valid()):
		return false
	RenderingServer.shader_set_code(_shader, COPY_SHADER)
	RenderingServer.material_set_shader(_material, _shader)
	RenderingServer.canvas_item_set_parent(_quad, _display)
	RenderingServer.canvas_item_set_material(_quad, _material)
	RenderingServer.canvas_item_set_visibility_layer(_quad, 0xffffffff)
	RenderingServer.canvas_item_set_transform(_quad, stretch.affine_inverse())
	RenderingServer.canvas_item_set_default_texture_filter(_quad, RenderingServer.CANVAS_ITEM_TEXTURE_FILTER_NEAREST)
	RenderingServer.canvas_item_add_texture_rect(_quad, Rect2(Vector2.ZERO, Vector2(size)), texture)

	# Keep the real prefix visible until we have a completed image to show.
	RenderingServer.viewport_attach_canvas(_main, _source)
	RenderingServer.viewport_set_canvas_stacking(_main, _source, FIRST_LAYER, 0)
	_live = true
	_owner_size = size
	_owner_transform = _owner.get_final_transform()
	_transparent = _owner.transparent_bg
	_snap_transforms = _owner.snap_2d_transforms_to_pixel
	_snap_vertices = _owner.snap_2d_vertices_to_pixel
	_owner.size_changed.connect(_check_owner)
	return true


func _supports_owner() -> bool:
	return not _owner.use_hdr_2d and _owner.msaa_2d == Viewport.MSAA_DISABLED


func _check_owner() -> void:
	if not _target.is_valid():
		return
	if _supports_owner() and _owner.transparent_bg == _transparent \
			and _owner.snap_2d_transforms_to_pixel == _snap_transforms \
			and _owner.snap_2d_vertices_to_pixel == _snap_vertices \
			and _owner.get_final_transform() == _owner_transform \
			and Vector2i(_owner.get_texture().get_size()) == _owner_size:
		return
	# Restore live parenting and discard the target, including any pending draw.
	# Re-arm the option so only a fresh, eligible bake can replace live drawing.
	var core: Object = _core.get_ref()
	if core != null:
		core.call("set_static_background", false, self)
		core.call("set_static_background", true, self)


func bake(source: RID, size: Vector2i, stretch: Transform2D, canvas: Transform2D,
		clear: Color, mask: int, snap_transforms: int, snap_vertices: int,
		texture_filter: int, texture_repeat: int, ticket: int) -> bool:
	# Keep the full-resolution size and host-transform eligibility checks.
	if size.x < 2 or size.y < 2 or is_zero_approx(stretch.determinant()):
		return false
	# The core plans at full presentation size. A receiver backing stretch applies
	# to the whole picture, including the private canvas and its display quad.
	var scale: float = _owner.get_meta(&"_scenewire_backing_scale", 1.0)
	if scale < 1.0:
		var subviewport := _owner as SubViewport
		# The owner must cover the full host presentation (no cropped host bars).
		if subviewport == null or subviewport.size_2d_override != size:
			return false
		var scaled_size := Vector2i(floori(size.x * scale), floori(size.y * scale)).maxi(2)
		var ratio := Vector2(scaled_size) / Vector2(size)
		stretch = Transform2D.IDENTITY.scaled(ratio) * stretch
		size = scaled_size
	# At a tiny backing scale, a small determinant can still be invertible.
	var determinant := stretch.determinant()
	# Godot skips one-pixel targets. Never acknowledge a draw it cannot perform.
	if DisplayServer.get_name() == "headless" or not source.is_valid() \
			or determinant == 0.0 or not is_finite(1.0 / determinant) or not _supports_owner() \
			or not _owner.get_final_transform().is_equal_approx(stretch) \
			or Vector2i(_owner.get_texture().get_size()) != size:
		return false
	# Both opaque targets clear to the session colour set by the planner.
	# A transparent owner and its target both clear to transparent black.
	if not _owner.transparent_bg and not RenderingServer.get_default_clear_color().is_equal_approx(clear):
		return false
	if not _target.is_valid() and not _create(source, size, stretch):
		return false
	if _live:
		RenderingServer.viewport_set_canvas_transform(_main, _source, canvas)
	RenderingServer.viewport_set_canvas_transform(_target, _source, canvas)
	RenderingServer.viewport_set_canvas_cull_mask(_target, mask)
	RenderingServer.viewport_set_snap_2d_transforms_to_pixel(_target,
			_snap_transforms if snap_transforms == SNAP_INHERIT else bool(snap_transforms))
	RenderingServer.viewport_set_snap_2d_vertices_to_pixel(_target,
			_snap_vertices if snap_vertices == SNAP_INHERIT else bool(snap_vertices))
	RenderingServer.viewport_set_default_canvas_item_texture_filter(_target, texture_filter)
	RenderingServer.viewport_set_default_canvas_item_texture_repeat(_target, texture_repeat)
	_ticket = ticket
	RenderingServer.viewport_set_update_mode(_target, RenderingServer.VIEWPORT_UPDATE_ONCE)
	if not RenderingServer.frame_post_draw.is_connected(_drawn):
		RenderingServer.frame_post_draw.connect(_drawn, CONNECT_ONE_SHOT)
	return true


func before_apply() -> void:
	_check_owner()
	cancel_pending()


# A second apply can defer a refresh without issuing another Bake. Do not
# let the abandoned draw overwrite the complete image with that later state.
func cancel_pending() -> void:
	if _ticket == 0:
		return
	_ticket = 0
	RenderingServer.frame_post_draw.disconnect(_drawn)
	RenderingServer.viewport_set_update_mode(_target, RenderingServer.VIEWPORT_UPDATE_DISABLED)


func _drawn() -> void:
	# UPDATE_ONCE changes to DISABLED only after this viewport was drawn.
	var complete := RenderingServer.viewport_get_update_mode(_target) == RenderingServer.VIEWPORT_UPDATE_DISABLED
	var ticket := _ticket
	_ticket = 0
	var core: Object = _core.get_ref()
	if core != null:
		core.call("background_drawn", ticket, complete)


func show() -> void:
	if _live:
		RenderingServer.viewport_remove_canvas(_main, _source)
		RenderingServer.viewport_attach_canvas(_main, _display)
		RenderingServer.viewport_set_canvas_stacking(_main, _display, FIRST_LAYER, 0)
		_live = false


func release() -> void:
	if is_instance_valid(_owner) and _owner.size_changed.is_connected(_check_owner):
		_owner.size_changed.disconnect(_check_owner)
	cancel_pending()
	if _live:
		RenderingServer.viewport_remove_canvas(_main, _source)
	_live = false
	for rid: RID in [_quad, _display, _material, _shader, _target]:
		if rid.is_valid():
			RenderingServer.free_rid(rid)
	_quad = RID()
	_display = RID()
	_material = RID()
	_shader = RID()
	_target = RID()
	_source = RID()
