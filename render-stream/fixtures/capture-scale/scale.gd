extends Node2D
## Capture-scale fixture (P3-CAP): a game-sized canvas built straight on the RenderingServer, so the
## capture's per-frame cost can be measured at the scale of a shipped game from the stock template.
## Every count is an environment knob (defaults in brackets, the shape C3 measured in a real game's
## combat scene):
##
##   RS_SCALE_ITEMS [4200]        canvas items, in chains of 10 (depth up to 10) under this node's item
##   RS_SCALE_TEXTURES [700]      resident ImageTextures, each a distinct solid colour (distinct
##                                content hash), RS_SCALE_TEX_W x RS_SCALE_TEX_H [640x512] RGBA8:
##                                about 0.9 GB decoded at the defaults
##   RS_SCALE_FLOAT_TEXTURES [800] small RGBH textures (64x8): unsupported-format table entries
##                                (RGBH needs an explicit GRC_RESOURCE_FORMATS opt-in)
##   RS_SCALE_DRAWN_TEXTURES [170] how many of them an item draws (add_texture_rect); the rest are
##                                resident but undrawn, like a preloaded atlas
##   RS_SCALE_MESHES [187]        meshes, each drawn by one item (add_mesh over a texture)
##   RS_SCALE_MESH_VERTS [24]     vertices per mesh (a 6x4 grid, two triangles per cell)
##   RS_SCALE_MESH_UPDATES [76]   meshes updated every frame (round robin), the way a skeletal
##                                animation runtime does: vertex region, attribute region, custom
##                                AABB, then the item's material set again -- one new mesh payload
##                                each (76 per frame is ~1,700 per second at 23 fps)
##   RS_SCALE_CMDS [4]            extra add_rect commands on every drawing item
##   RS_SCALE_SHADERS [32] RS_SCALE_MATERIALS [560]  canvas_item ShaderMaterials, set on the first
##                                drawing items; every other one also gets a String parameter
##                                (unsupported param-type)
##   RS_SCALE_PARAMS [64]         float uniforms per material (named like a particle material's,
##                                over 15 characters), each set with material_set_param
##   RS_SCALE_PARAM_UPDATES [8]   material_set_param calls per frame (round robin over materials)
##   RS_SCALE_MOVERS [100]        items whose transform changes every frame
##   RS_SCALE_REDRAWS [0]         drawing items cleared and re-recorded with identical commands every
##                                frame (round robin), as a game's CanvasItems redraw unchanged (W11b,
##                                STS2 redraws ~170 a frame)
##   RS_SCALE_REDRAW_VARY [0]     of those redraws, how many a frame record one float different from
##                                the item's last recording (its first add_rect's height toggles by
##                                0.5; needs RS_SCALE_CMDS >= 1): HC2's re-record that is a change
##   RS_SCALE_NODES [0]           TAG1: ColorRect nodes in the scene tree under a Node2D child, each
##                                tagged as a game would (every other one in group scale_tagged,
##                                meta scale_tag "n<i>" and scale_slot <i>): items whose identity the
##                                capture resolves
##   RS_SCALE_NODE_MATERIALS [0]  how many initial ColorRects get their own ShaderMaterial with tint
##                                and RS_SCALE_PARAMS float uniforms; every other one also gets a
##                                shader with an instance uniform and a per-item value
##   RS_SCALE_NODE_BURST [0] at RS_SCALE_NODE_BURST_FRAME [warmup + 30]  that many more such nodes
##                                added in one frame (a screen load)
##   RS_SCALE_NODE_CHURN [0]      such nodes added, and as many of the oldest freed, every frame
##   RS_SCALE_FILTER_FLIPS [0] from RS_SCALE_FILTER_FLIP_FRAME [warmup + 60]  ID3: that many of
##                                those nodes a frame, round robin, toggle set_mouse_filter between
##                                STOP and IGNORE (each a real change: one property_list_changed)
##   RS_SCALE_RESOURCE_CHURN [0]  LAR0 (registry-cost): that many resource triples (a mesh_create,
##                                a shader_create and a material_create; no texture, whose payload
##                                copy, hash and store write would drown the registry in I/O noise
##                                and the recording in bytes) made every frame, and as many of the
##                                oldest freed (4 frames' worth stay live), none drawn: the tracked
##                                creates and frees the late-arm registry records. The report's
##                                churn_us_p50/_mean time that block (the hook path, engine work
##                                included)
##   RS_SCALE_CPU_REPORT [0]      1: the report adds the main thread's CPU time per frame (from
##                                /proc/thread-self/schedstat, read at the top of each _process:
##                                cpu_us_mean/_p50/_p95) and each per-frame block's wall time
##                                (section_us: movers, redraws, mesh_updates, params, churn, mean
##                                us per frame), over the same window as the frame times;
##                               LS1: and rss_kb/hwm_kb, VmRSS and VmHWM at quit
##   RS_SCALE_VIEWER [0]          1: LS3 (swap-cycle): an in-process WebSocket viewer. Every frame, while
##                                the RenderStreamCapture singleton reports state "armed" with a listen
##                                address and no viewer is open, a WebSocketPeer connects to
##                                ws://<listen>/render-stream and sends its hello; its packets are drained
##                                every frame and it is dropped when the state leaves armed or the socket
##                                closes. The host serves a body to a connected viewer, so the served set
##                                holds the current bodies while it is open. Unset: no viewer, no state()
##                                call.
##   RS_SCALE_FRAME_LOG           LS3: absolute path (needs RS_SCALE_CPU_REPORT=1): one line per frame from
##                                the first, `process_frame,cpu_ns,<one column per SECTIONS entry, wall
##                                us>`. process_frame is Engine.get_process_frames(), cpu_ns the main
##                                thread's CPU over the PREVIOUS frame (the schedstat read at the top of
##                                _process; 0 on the first line). Buffered, flushed every 60 frames and
##                                at quit. Unlike the report, it covers every frame, warmup included.
##   RS_FIXTURE_QUIT_FRAME [600]  quit after this many frames
##   RS_SCALE_WARMUP [120]        frames before the frame-time window opens
##   RS_SCALE_PREALLOC_FRAMES [0] reserve this many sample slots up front (at least the quit frame);
##                                0 keeps append-based storage. Reports use only written samples.
##   RS_SCALE_REPORT              optional absolute path: the frame-time summary (JSON) at quit
##   RS_SCALE_GLOBAL [none]       canvas2d: float, same or sampler declares one global shader
##                                parameter with one item whose shader reads it, and sets it every
##                                frame: a float that changes, the float it already has, or the
##                                sampler's own texture
##
## The capture is loaded by loader.gd (RS_FIXTURE_ARM=born arms before any of this exists, the
## product's arm-at-init path; late arms at RS_FIXTURE_ARM_FRAME and adopts it). The scene does not
## know about the capture: armed and unarmed runs execute the same calls.

var _items: Array[RID] = []
var _meshes: Array[RID] = []
var _textures: Array[ImageTexture] = []
var _shaders: Array[RID] = []
var _materials: Array[RID] = []
var _mesh_points: Array[PackedVector2Array] = []
var _movers: int = 100
var _mesh_updates: int = 76
var _mesh_items: Array[RID] = []
var _mesh_materials: Array[RID] = []
var _mesh_uvs: Array[PackedByteArray] = []
var _mesh_cursor: int = 0
var _param_updates: int = 8
var _redraws: int = 0
var _redraw_vary: int = 0
var _vary_toggle: PackedByteArray = PackedByteArray()
var _redraws_varied: int = 0
var _cmds: int = 4
var _n_textures: int = 0
var _n_float: int = 0
# per drawing item: [item RID, mesh index or -1, drawn texture index or -1, float texture index or -1]
var _draws: Array[Array] = []
var _redraw_cursor: int = 0
var _frame: int = 0
var _quit_frame: int = 600
var _node_root: Node2D = null
var _node_serial: int = 0
var _node_burst: int = 0
var _node_burst_frame: int = 0
var _node_churn: int = 0
var _filter_flips: int = 0
const GLOBAL_NAME: StringName = &"scale_global"
var _global: String = "none"
var _global_texture: ImageTexture = null
var _global_rids: Array[RID] = []
var _filter_flip_frame: int = 0
var _flip_cursor: int = 0
var _warmup: int = 120
var _window_start_us: int = 0
var _last_us: int = 0
var _deltas_us: PackedInt64Array = PackedInt64Array()
var _prealloc_frames: int = 0
var _delta_count: int = 0
var _cpu_count: int = 0
var _churn_count: int = 0
var _setup_ms: float = 0.0
var _churn: int = 0
var _churn_rids: Array[RID] = []
var _churn_us: PackedInt64Array = PackedInt64Array()
var _cpu_report: bool = false
var _last_cpu_ns: int = -1
var _frame_log: FileAccess = null
var _frame_log_lines: PackedStringArray = PackedStringArray()
var _frame_cpu_ns: int = 0
var _frame_sec: PackedInt64Array = PackedInt64Array([0, 0, 0, 0, 0])
var _viewer_on: bool = false
var _viewer: WebSocketPeer = null
var _viewer_hello: bool = false
var _cpu_ns: PackedInt64Array = PackedInt64Array()
const _VIEWER_SUBPROTOCOL: String = "render-stream.24"
const _VIEWER_HELLO: Dictionary = {"type": "hello", "protocol": "render-stream/24", "receiver": "scale-viewer",
	"receiver_kind": "gsw-canvas", "credit_stage": "submitted", "credit_window": 1, "inbound_buffer_bytes": 16777216,
	"token": null, "manifest_sha256": null, "presentation_backing_w": 1920, "presentation_backing_h": 1080,
	"presentation_css_w": 1920, "presentation_css_h": 1080, "dpr_milli": 1000,
	"texture_encodings": "decoded", "gpu_formats": "none"}
const SECTIONS: Array[String] = ["movers", "redraws", "mesh_updates", "params", "churn"]
var _section_us: PackedInt64Array = PackedInt64Array([0, 0, 0, 0, 0])
var _section_frames: int = 0


func _env_int(name: String, fallback: int) -> int:
	if not OS.has_environment(name):
		return fallback
	var text: String = OS.get_environment(name).strip_edges()
	if not text.is_valid_int() or text.to_int() < 0:
		printerr("[scale] error: %s must be a non-negative integer (got %s)" % [name, JSON.stringify(text)])
		return fallback
	return text.to_int()


func _ready() -> void:
	var t0: int = Time.get_ticks_usec()
	var n_items: int = _env_int("RS_SCALE_ITEMS", 4200)
	var n_textures: int = _env_int("RS_SCALE_TEXTURES", 700)
	var tex_w: int = maxi(1, _env_int("RS_SCALE_TEX_W", 640))
	var tex_h: int = maxi(1, _env_int("RS_SCALE_TEX_H", 512))
	var n_drawn: int = mini(_env_int("RS_SCALE_DRAWN_TEXTURES", 170), n_textures)
	var n_meshes: int = _env_int("RS_SCALE_MESHES", 187)
	var mesh_verts: int = maxi(4, _env_int("RS_SCALE_MESH_VERTS", 24))
	var n_shaders: int = maxi(1, _env_int("RS_SCALE_SHADERS", 32))
	var n_materials: int = _env_int("RS_SCALE_MATERIALS", 560)
	_mesh_updates = mini(_env_int("RS_SCALE_MESH_UPDATES", 76), n_meshes)
	_movers = _env_int("RS_SCALE_MOVERS", 100)
	_redraws = _env_int("RS_SCALE_REDRAWS", 0)
	_redraw_vary = _env_int("RS_SCALE_REDRAW_VARY", 0)
	var n_float: int = _env_int("RS_SCALE_FLOAT_TEXTURES", 800)
	var cmds: int = _env_int("RS_SCALE_CMDS", 4)
	var n_params: int = _env_int("RS_SCALE_PARAMS", 64)
	_param_updates = _env_int("RS_SCALE_PARAM_UPDATES", 8)
	_quit_frame = maxi(2, _env_int("RS_FIXTURE_QUIT_FRAME", 600))
	_warmup = mini(_env_int("RS_SCALE_WARMUP", 120), _quit_frame - 1)
	_prealloc_frames = _env_int("RS_SCALE_PREALLOC_FRAMES", 0)
	if _prealloc_frames > 0:
		if _prealloc_frames < _quit_frame:
			printerr("[scale] error: RS_SCALE_PREALLOC_FRAMES must cover RS_FIXTURE_QUIT_FRAME")
			get_tree().quit(1)
			return
		_deltas_us.resize(_prealloc_frames)
		_cpu_ns.resize(_prealloc_frames)
		_churn_us.resize(_prealloc_frames)
	_node_burst = _env_int("RS_SCALE_NODE_BURST", 0)
	_node_burst_frame = _env_int("RS_SCALE_NODE_BURST_FRAME", _warmup + 30)
	_node_churn = _env_int("RS_SCALE_NODE_CHURN", 0)
	_filter_flips = _env_int("RS_SCALE_FILTER_FLIPS", 0)
	_filter_flip_frame = _env_int("RS_SCALE_FILTER_FLIP_FRAME", _warmup + 60)
	_churn = _env_int("RS_SCALE_RESOURCE_CHURN", 0)
	_cpu_report = _env_int("RS_SCALE_CPU_REPORT", 0) != 0
	if _cpu_report and not FileAccess.file_exists("/proc/thread-self/schedstat"):
		printerr("[scale] error: RS_SCALE_CPU_REPORT: no /proc/thread-self/schedstat")
		_cpu_report = false
	_viewer_on = _env_int("RS_SCALE_VIEWER", 0) != 0
	if OS.has_environment("RS_SCALE_FRAME_LOG"):
		if not _cpu_report:
			printerr("[scale] error: RS_SCALE_FRAME_LOG needs RS_SCALE_CPU_REPORT=1")
		else:
			_frame_log = FileAccess.open(OS.get_environment("RS_SCALE_FRAME_LOG"), FileAccess.WRITE)
			if _frame_log == null:
				printerr("[scale] error: RS_SCALE_FRAME_LOG: cannot open %s" % OS.get_environment("RS_SCALE_FRAME_LOG"))
	var n_nodes: int = _env_int("RS_SCALE_NODES", 0)
	if n_nodes > 0 or _node_burst > 0 or _node_churn > 0:
		_node_root = Node2D.new()
		_node_root.name = "Nodes"
		add_child(_node_root)
		_add_nodes(n_nodes, _env_int("RS_SCALE_NODE_MATERIALS", 0), n_params)

	for i: int in n_textures:
		var image: Image = Image.create_empty(tex_w, tex_h, false, Image.FORMAT_RGBA8)
		image.fill(Color8(i & 255, (i >> 8) & 255, 91, 255))
		_textures.append(ImageTexture.create_from_image(image))
	for i: int in n_float:
		var fimage: Image = Image.create_empty(64, 8, false, Image.FORMAT_RGBH)
		fimage.fill(Color(i / 1024.0, 0.5, 0.25, 1.0))
		_textures.append(ImageTexture.create_from_image(fimage))

	for s: int in n_shaders:
		var shader: RID = RenderingServer.shader_create()
		RenderingServer.shader_set_code(shader, _shader_code(s, n_params))
		_shaders.append(shader)
	for m: int in n_materials:
		var material: RID = RenderingServer.material_create()
		RenderingServer.material_set_shader(material, _shaders[m % n_shaders])
		RenderingServer.material_set_param(material, "tint", Color8(255, m & 255, 200, 255))
		for q: int in n_params:
			RenderingServer.material_set_param(material, "particle_param_%02d" % q, float(q + m))
		if m % 2 == 1:
			RenderingServer.material_set_param(material, "label", "material %d" % m)
		_materials.append(material)

	var cols: int = 6
	var rows: int = maxi(1, mesh_verts / cols - 1)
	var indices: PackedInt32Array = PackedInt32Array()
	for r: int in rows:
		for c: int in cols - 1:
			var a: int = r * cols + c
			indices.append_array([a, a + 1, a + cols, a + 1, a + cols + 1, a + cols])
	for k: int in n_meshes:
		var points: PackedVector2Array = PackedVector2Array()
		var uvs: PackedVector2Array = PackedVector2Array()
		for r: int in rows + 1:
			for c: int in cols:
				points.append(Vector2(c * 8.0, r * 8.0))
				uvs.append(Vector2(c / float(cols - 1), r / float(rows)))
		var arrays: Array = []
		arrays.resize(Mesh.ARRAY_MAX)
		arrays[Mesh.ARRAY_VERTEX] = points
		arrays[Mesh.ARRAY_TEX_UV] = uvs
		arrays[Mesh.ARRAY_INDEX] = indices
		var mesh: RID = RenderingServer.mesh_create()
		RenderingServer.mesh_add_surface_from_arrays(mesh, RenderingServer.PRIMITIVE_TRIANGLES, arrays, [], {}, RenderingServer.ARRAY_FLAG_USE_DYNAMIC_UPDATE)
		_meshes.append(mesh)
		_mesh_points.append(points)
		_mesh_uvs.append(uvs.to_byte_array())

	_cmds = cmds
	_n_textures = n_textures
	_n_float = n_float
	# Items: chains of 10 (each item the previous one's child) under this node's item; the first draw.
	var root: RID = get_canvas_item()
	var parent: RID = root
	var drawn: int = 0
	var mesh_i: int = 0
	var material_i: int = 0
	for i: int in n_items:
		var item: RID = RenderingServer.canvas_item_create()
		if i % 10 == 0:
			RenderingServer.canvas_item_set_parent(item, root)
			parent = item
		else:
			RenderingServer.canvas_item_set_parent(item, parent)
			parent = item
		RenderingServer.canvas_item_set_transform(item, Transform2D(0.0, Vector2((i * 37) % 600, (i * 23) % 330)))
		var draws: bool = false
		var rec: Array = [item, -1, -1, -1]
		if mesh_i < n_meshes:
			rec[1] = mesh_i
			_mesh_items.append(item)
			mesh_i += 1
			draws = true
		elif drawn < n_drawn:
			rec[2] = drawn
			drawn += 1
			draws = true
		if draws:
			if n_float > 0 and i % 50 == 0:
				rec[3] = n_textures + (i / 50) % n_float
			_record(rec)
			_draws.append(rec)
		var material: RID = RID()
		if draws and material_i < n_materials:
			material = _materials[material_i]
			RenderingServer.canvas_item_set_material(item, material)
			material_i += 1
		if _mesh_items.size() > _mesh_materials.size():
			_mesh_materials.append(material)
		_items.append(item)
	if OS.has_environment("RS_SCALE_GLOBAL"):
		_global = OS.get_environment("RS_SCALE_GLOBAL")
	if _global != "none":
		_add_global()
	_setup_ms = (Time.get_ticks_usec() - t0) / 1000.0
	_cmds = cmds
	print("[scale] setup items=%d textures=%d float_textures=%d drawn_textures=%d meshes=%d materials=%d shaders=%d setup_ms=%.1f" % [n_items, n_textures, n_float, drawn, n_meshes, n_materials, n_shaders, _setup_ms])


## RS_SCALE_GLOBAL. Removed, then added: that is how a capture without GRC_GLOBALS knows the name.
func _add_global() -> void:
	var sampler: bool = _global == "sampler"
	var image: Image = Image.create_empty(4, 4, false, Image.FORMAT_RGBA8)
	_global_texture = ImageTexture.create_from_image(image)
	var value: Variant = _global_texture if sampler else 0.5
	RenderingServer.global_shader_parameter_remove(GLOBAL_NAME)
	RenderingServer.global_shader_parameter_add(GLOBAL_NAME,
			RenderingServer.GLOBAL_VAR_TYPE_SAMPLER2D if sampler else RenderingServer.GLOBAL_VAR_TYPE_FLOAT,
			value)
	var shader: RID = RenderingServer.shader_create()
	var kind: String = "sampler2D" if sampler else "float"
	var colour: String = "texture(scale_global, UV)" if sampler else "vec4(scale_global)"
	RenderingServer.shader_set_code(shader, "shader_type canvas_item;\nglobal uniform %s scale_global;\nvoid fragment() { COLOR = %s; }\n" % [kind, colour])
	var material: RID = RenderingServer.material_create()
	RenderingServer.material_set_shader(material, shader)
	var item: RID = RenderingServer.canvas_item_create()
	RenderingServer.canvas_item_set_parent(item, get_canvas_item())
	RenderingServer.canvas_item_set_material(item, material)
	RenderingServer.canvas_item_add_rect(item, Rect2(0, 0, 16, 12), Color(1, 1, 1, 1))
	_global_rids = [item, material, shader]


func _set_global() -> void:
	match _global:
		"float":
			RenderingServer.global_shader_parameter_set(GLOBAL_NAME, float(_frame % 64) / 64.0)
		"same":
			RenderingServer.global_shader_parameter_set(GLOBAL_NAME, 0.5)
		"sampler":
			RenderingServer.global_shader_parameter_set(GLOBAL_NAME, _global_texture)


## One drawing item's commands (setup, and each identical redraw).
func _record(rec: Array, nudge: float = 0.0) -> void:
	var item: RID = rec[0]
	if rec[1] >= 0:
		RenderingServer.canvas_item_add_mesh(item, _meshes[rec[1]], Transform2D(), Color(1, 1, 1, 1), _textures[rec[1] % maxi(1, _n_textures)].get_rid() if _n_textures > 0 else RID())
	elif rec[2] >= 0:
		RenderingServer.canvas_item_add_texture_rect(item, Rect2(0, 0, 16, 12), _textures[rec[2]].get_rid())
	for c: int in _cmds:
		RenderingServer.canvas_item_add_rect(item, Rect2(c * 3.0, 14.0, 2.0, 2.0 + (nudge if c == 0 else 0.0)), Color8(c * 40, 200, 80, 255))
	if rec[3] >= 0:
		# an unsupported (RGBH) texture drawn: an item-level unsupported-texture entry
		RenderingServer.canvas_item_add_texture_rect(item, Rect2(0, 20, 8, 4), _textures[rec[3]].get_rid())


func _process(_delta: float) -> void:
	_frame += 1
	_set_global()
	var now: int = Time.get_ticks_usec()
	if _frame == _warmup + 1:
		_window_start_us = now
	elif _frame > _warmup + 1:
		if _prealloc_frames > 0:
			_deltas_us[_delta_count] = now - _last_us
			_delta_count += 1
		else:
			_deltas_us.append(now - _last_us)
	_last_us = now
	var timed: bool = _cpu_report and _frame > _warmup + 1
	# The frame log covers every frame; the report's windows still open after the warmup.
	var measure: bool = _cpu_report and (_frame > _warmup + 1 or _frame_log != null)
	if _cpu_report:
		# Reopened every frame: a seek(0) re-reads stdio's stale buffer. The kernel advances the
		# figure at scheduler events, and the paced main thread sleeps once a frame, so a read at
		# the top of _process covers the previous frame exactly.
		var stat: FileAccess = FileAccess.open("/proc/thread-self/schedstat", FileAccess.READ)
		var cpu_ns: int = stat.get_line().get_slice(" ", 0).to_int() if stat != null else _last_cpu_ns
		if timed and _last_cpu_ns >= 0:
			if _prealloc_frames > 0:
				_cpu_ns[_cpu_count] = cpu_ns - _last_cpu_ns
				_cpu_count += 1
			else:
				_cpu_ns.append(cpu_ns - _last_cpu_ns)
		_frame_cpu_ns = (cpu_ns - _last_cpu_ns) if _last_cpu_ns >= 0 else 0
		_last_cpu_ns = cpu_ns
	if timed:
		_section_frames += 1
	if measure:
		_frame_sec.fill(0)
	var t: int = Time.get_ticks_usec()
	var n: int = _items.size()
	for j: int in mini(_movers, n):
		var i: int = (j * 29) % n
		var x: float = float((i * 37) % 600) + float((_frame + j) % 16)
		RenderingServer.canvas_item_set_transform(_items[i], Transform2D(0.0, Vector2(x, (i * 23) % 330)))
	if measure:
		t = _section(0, t)
	for r: int in (mini(_redraws, _draws.size()) if _draws.size() > 0 else 0):
		var d: int = (_redraw_cursor + r) % _draws.size()
		var rec: Array = _draws[d]
		RenderingServer.canvas_item_clear(rec[0])
		if r < _redraw_vary and _cmds > 0:
			if _vary_toggle.size() != _draws.size():
				_vary_toggle.resize(_draws.size())
			_vary_toggle[d] = 1 - _vary_toggle[d]
			_redraws_varied += 1
			_record(rec, 0.5 * _vary_toggle[d])
		else:
			_record(rec, 0.5 * (_vary_toggle[d] if d < _vary_toggle.size() else 0))
	if _draws.size() > 0:
		_redraw_cursor = (_redraw_cursor + _redraws) % _draws.size()
	if measure:
		t = _section(1, t)
	var m: int = _meshes.size()
	for u: int in _mesh_updates:
		var k: int = (_mesh_cursor + u) % m
		var points: PackedVector2Array = _mesh_points[k]
		for v: int in points.size():
			points[v] = Vector2(points[v].x, (v / 6) * 8.0 + float((_frame + v + k) % 5) + _frame * 0.001 + k * 0.37)
		_mesh_points[k] = points
		RenderingServer.mesh_surface_update_vertex_region(_meshes[k], 0, 0, points.to_byte_array())
		RenderingServer.mesh_surface_update_attribute_region(_meshes[k], 0, 0, _mesh_uvs[k])
		RenderingServer.mesh_set_custom_aabb(_meshes[k], AABB(Vector3(0, 0, 0), Vector3(48, 40 + (_frame % 5), 0)))
		if k < _mesh_materials.size() and _mesh_materials[k].is_valid():
			RenderingServer.canvas_item_set_material(_mesh_items[k], _mesh_materials[k])
	if m > 0:
		_mesh_cursor = (_mesh_cursor + _mesh_updates) % m
	if measure:
		t = _section(2, t)
	var nm: int = _materials.size()
	for u: int in (_param_updates if nm > 0 else 0):
		var mi: int = (_frame * _param_updates + u) % nm
		RenderingServer.material_set_param(_materials[mi], "particle_param_00", float(_frame + u))
	if measure:
		t = _section(3, t)
	if _churn > 0:
		var c0: int = Time.get_ticks_usec()
		for c: int in _churn:
			_churn_rids.append(RenderingServer.mesh_create())
			_churn_rids.append(RenderingServer.shader_create())
			_churn_rids.append(RenderingServer.material_create())
		while _churn_rids.size() > _churn * 3 * 4:
			RenderingServer.free_rid(_churn_rids.pop_front())
		if _frame > _warmup + 1:
			if _prealloc_frames > 0:
				_churn_us[_churn_count] = Time.get_ticks_usec() - c0
				_churn_count += 1
			else:
				_churn_us.append(Time.get_ticks_usec() - c0)
	if measure:
		t = _section(4, t)
	if _node_root != null:
		if _frame == _node_burst_frame:
			_add_nodes(_node_burst)
		if _node_churn > 0:
			for c: int in mini(_node_churn, _node_root.get_child_count()):
				_node_root.get_child(c).queue_free()
			_add_nodes(_node_churn)
		if _filter_flips > 0 and _frame >= _filter_flip_frame:
			var count: int = _node_root.get_child_count()
			for k: int in mini(_filter_flips, count):
				var rect := _node_root.get_child(_flip_cursor % count) as Control
				_flip_cursor += 1
				if rect.mouse_filter == Control.MOUSE_FILTER_STOP:
					rect.mouse_filter = Control.MOUSE_FILTER_IGNORE
				else:
					rect.mouse_filter = Control.MOUSE_FILTER_STOP
	if _frame_log != null:
		_log_frame()
	if _viewer_on:
		_viewer_step()
	if _frame >= _quit_frame:
		if _viewer != null:
			_viewer.close()
		_report()
		get_tree().quit()


## RS_SCALE_CPU_REPORT: adds the wall time since `since` to section `index`; returns now.
func _section(index: int, since: int) -> int:
	var now: int = Time.get_ticks_usec()
	_frame_sec[index] = now - since
	if _frame > _warmup + 1:
		_section_us[index] += now - since
	return now


## RS_SCALE_FRAME_LOG: this frame's line (buffered; flushed every 60 frames and at quit).
func _log_frame() -> void:
	var line: String = "%d,%d" % [Engine.get_process_frames(), _frame_cpu_ns]
	for k: int in SECTIONS.size():
		line += ",%d" % _frame_sec[k]
	_frame_log_lines.append(line)
	if _frame_log_lines.size() >= 60 or _frame >= _quit_frame:
		_frame_log.store_string("\n".join(_frame_log_lines) + "\n")
		_frame_log.flush()
		_frame_log_lines = PackedStringArray()
		if _frame >= _quit_frame:
			_frame_log.close()
			_frame_log = null


## RS_SCALE_VIEWER: connect while the capture is armed and listening, drop when it is not.
func _viewer_step() -> void:
	var state: Dictionary = {}
	if Engine.has_singleton("RenderStreamCapture"):
		state = Engine.get_singleton("RenderStreamCapture").call("state")
	var armed: bool = state.get("state", "") == "armed" and str(state.get("listen", "")) != ""
	if _viewer != null:
		_viewer.poll()
		var ready: WebSocketPeer.State = _viewer.get_ready_state()
		if not armed or ready == WebSocketPeer.STATE_CLOSED:
			if ready != WebSocketPeer.STATE_CLOSED:
				_viewer.close()
			_viewer = null
			return
		if ready == WebSocketPeer.STATE_OPEN:
			if not _viewer_hello:
				_viewer_hello = true
				_viewer.send_text(JSON.stringify(_VIEWER_HELLO, "", false))
			while _viewer.get_available_packet_count() > 0:
				_viewer.get_packet()
	elif armed:
		_viewer = WebSocketPeer.new()
		_viewer.supported_protocols = PackedStringArray([_VIEWER_SUBPROTOCOL])
		_viewer_hello = false
		if _viewer.connect_to_url("ws://" + str(state.get("listen")) + "/render-stream") != OK:
			_viewer = null


func _shader_code(index: int, params: int, has_instance_uniform: bool = false) -> String:
	var code: String = "shader_type canvas_item;\nuniform vec4 tint : source_color = vec4(1.0);\n"
	for q: int in params:
		code += "uniform float particle_param_%02d = 0.0;\n" % q
	if has_instance_uniform:
		code += "instance uniform float instance_gain = 1.0;\n"
	var tint: String = "tint * instance_gain" if has_instance_uniform else "tint"
	return code + "void fragment() {\n\tCOLOR *= %s * %d.0 / %d.0;\n}\n" % [tint, index + 1, index + 1]


func _add_nodes(count: int, materials: int = 0, params: int = 0) -> void:
	for k: int in count:
		var i: int = _node_serial
		_node_serial += 1
		var rect := ColorRect.new()
		rect.position = Vector2(float((i * 13) % 1800), float((i * 7) % 1000))
		rect.size = Vector2(12, 12)
		rect.color = Color8(i & 255, 120, 60, 255)
		rect.set_meta("scale_tag", "n%d" % i)
		rect.set_meta("scale_slot", i)
		if i % 2 == 0:
			rect.add_to_group("scale_tagged")
		_node_root.add_child(rect)
		if k < materials:
			var has_instance_uniform: bool = k % 2 == 1
			var shader := Shader.new()
			shader.code = _shader_code(k, params, has_instance_uniform)
			var material := ShaderMaterial.new()
			material.shader = shader
			material.set_shader_parameter("tint", Color8(255, k & 255, 200, 255))
			for q: int in params:
				material.set_shader_parameter("particle_param_%02d" % q, float(q + k))
			rect.material = material
			if has_instance_uniform:
				rect.set_instance_shader_parameter("instance_gain", 0.5)


func _report() -> void:
	var sorted: PackedInt64Array = _deltas_us.slice(0, _delta_count) if _prealloc_frames > 0 else _deltas_us.duplicate()
	sorted.sort()
	var count: int = sorted.size()
	var window_s: float = (_last_us - _window_start_us) / 1000000.0
	var summary: Dictionary = {
		"frames": count,
		"window_s": window_s,
		"fps": (count / window_s) if window_s > 0.0 else 0.0,
		"frame_us_p50": sorted[count / 2] if count > 0 else 0,
		"frame_us_p95": sorted[mini(count - 1, (count * 95) / 100)] if count > 0 else 0,
		"frame_us_max": sorted[count - 1] if count > 0 else 0,
		"setup_ms": _setup_ms,
		"redraws_varied": _redraws_varied,
	}
	if _churn > 0:
		var churn_sorted: PackedInt64Array = _churn_us.slice(0, _churn_count) if _prealloc_frames > 0 else _churn_us.duplicate()
		churn_sorted.sort()
		var churn_total: int = 0
		for v: int in churn_sorted:
			churn_total += v
		summary["churn"] = _churn
		summary["churn_us_p50"] = churn_sorted[churn_sorted.size() / 2] if churn_sorted.size() > 0 else 0
		summary["churn_us_mean"] = (float(churn_total) / churn_sorted.size()) if churn_sorted.size() > 0 else 0.0
	if _cpu_report:
		var cpu_sorted: PackedInt64Array = _cpu_ns.slice(0, _cpu_count) if _prealloc_frames > 0 else _cpu_ns.duplicate()
		cpu_sorted.sort()
		var cpu_total: int = 0
		for v: int in cpu_sorted:
			cpu_total += v
		var cpu_count: int = cpu_sorted.size()
		summary["cpu_frames"] = cpu_count
		summary["cpu_us_mean"] = (cpu_total / 1000.0 / cpu_count) if cpu_count > 0 else 0.0
		summary["cpu_us_p50"] = (cpu_sorted[cpu_count / 2] / 1000.0) if cpu_count > 0 else 0.0
		summary["cpu_us_p95"] = (cpu_sorted[mini(cpu_count - 1, (cpu_count * 95) / 100)] / 1000.0) if cpu_count > 0 else 0.0
		var sections: Dictionary = {}
		for k: int in SECTIONS.size():
			sections[SECTIONS[k]] = (float(_section_us[k]) / _section_frames) if _section_frames > 0 else 0.0
		summary["section_us"] = sections
		summary["section_frames"] = _section_frames
		summary["param_updates"] = _param_updates if _materials.size() > 0 else 0
		# LS1 (idle-parity): the process's resident and peak resident set at quit, from a fresh open
		# of /proc/self/status read line by line (a procfs file reports length 0, so a whole-file read
		# gets nothing).
		var status: FileAccess = FileAccess.open("/proc/self/status", FileAccess.READ)
		while status != null and not status.eof_reached():
			var status_line: String = status.get_line()
			if status_line.begins_with("VmRSS:"):
				summary["rss_kb"] = status_line.substr(6).strip_edges().split(" ")[0].to_int()
			elif status_line.begins_with("VmHWM:"):
				summary["hwm_kb"] = status_line.substr(6).strip_edges().split(" ")[0].to_int()
	var line: String = JSON.stringify(summary)
	print("[scale] report " + line)
	if OS.has_environment("RS_SCALE_REPORT"):
		var file: FileAccess = FileAccess.open(OS.get_environment("RS_SCALE_REPORT"), FileAccess.WRITE)
		if file != null:
			file.store_line(line)
			file.close()


func _exit_tree() -> void:
	for rid: RID in _global_rids:
		RenderingServer.free_rid(rid)
	_global_rids.clear()
	for rid: RID in _churn_rids:
		RenderingServer.free_rid(rid)
	_churn_rids.clear()
	for item: RID in _items:
		RenderingServer.free_rid(item)
	for mesh: RID in _meshes:
		RenderingServer.free_rid(mesh)
	for material: RID in _materials:
		RenderingServer.free_rid(material)
	for shader: RID in _shaders:
		RenderingServer.free_rid(shader)
