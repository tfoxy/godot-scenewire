extends Node
## Gate 8 GPU particles fixture (PM5, README.md). Nine cells, each a GPUParticles2D with its own ParticleProcessMaterial and
## its own `amount` (the checker finds a cell's emitter in the hook log by its last
## particles_set_amount; GPUParticles2D's constructor first sets 8, so no cell uses 8). Every
## emitter has use_fixed_seed and its own seed.
##
##   A_BOX      (106,60)   box emitter, local coordinates, 3 particles; two emit_particle calls
##                         at each of steps 1 and 2 (the emit list)
##   B_SPHERE   (260..318,60) sphere emitter, global coordinates (local_coords = false), 5
##                         particles, under a Node2D moved 2 px a frame (back every 30)
##   C_RING     (533,60)   ring emitter, 6 particles; step 1 request_particles_process(0.5), step 2
##                         a new seed
##   D_ONESHOT  (106,180)  one-shot, emitting = false, 7 particles; restart() at steps 1 and 2
##   E_FLIP     (320,180)  9 particles, a 32x8 four-frame flipbook through a CanvasItemMaterial
##                         with particles_animation
##   F_CURVES   (533,180)  10 particles, scale_curve (CurveTexture) and color_ramp
##                         (GradientTexture1D, use_hdr: a float texture)
##   G_TURB     (106,300)  11 particles, turbulence
##   H_SUB      (320,300)  12 particles, sub_emitter_mode AT_END naming its child emitter (2
##                         particles, emitting = false)
##   I_TRAILS   (533,300)  13 particles, trails (4 sections: 5 bind poses)
##
## Timeline (fixture frames, --fixed-fps 60): checkpoint 0 is _ready's scene (applied 1, settles
## 4); step 1 at 20 (settles 27); step 2 at 40 (settles 47); quit at 90. The step log holds
## {"step", "applied_frame", "settle_frame"} per checkpoint. Environment (all optional):
## RS_FIXTURE_STEP_LOG, RS_FIXTURE_QUIT_FRAME (>= 90), RS_FIXTURE_SHOT_DIR (PM6a, rendered runs
## only: step-<k>.png at each settle frame, step-<k>-prev.png at the frame before it, and
## tail-<f>.png at each TAIL_FRAMES frame the run reaches: D_ONESHOT's second burst is alive at
## 95 and gone by 110, one lifetime after its restart at 40).

const CHECKPOINTS: Array[Array] = [[1, 4], [20, 27], [40, 47]]
const QUIT_DEFAULT: int = 90
## PM6a: the lifecycle shots after the last step (run-gate8.sh's g8pt legs quit at 120).
const TAIL_FRAMES: Array[int] = [95, 110]

var _frame: int = 0
var _quit_frame: int = QUIT_DEFAULT
var _step_log_file: FileAccess
var _shot_dir: String = ""
var _failed: bool = false
var _root: Node2D
var _dot: ImageTexture
var _a: GPUParticles2D
var _b_parent: Node2D
var _c: GPUParticles2D
var _d: GPUParticles2D
## FRZ-P: RS_FIXTURE_FREEZE=1 freezes A_BOX (the looping burst) and
## D_ONESHOT (the one-shot burst) with ProcessMode.Disabled, as the couch suspender does, and
## applies the end-of-burst nudge (clear `emitting` at lifetime*(2-explosiveness)+margin) so the
## one-shot still ends on the wire. The restart/emit events keep firing: they are explicit calls
## from this root node's _process, not the emitters' own processing.
var _freeze: bool = false
var _d_nudge_frames: Array[int] = []
## LATE-CMBT: RS_FIXTURE_LATE_SHADER=1 adds a post-arm cell whose process
## material reuses a pre-arm shader (the orphan below): its material_set_shader names a pre-arm
## shader RID. Rendered readback recovers its real code before builtin resolution; the synthetic
## fallback is unnecessary. The emitter keeps its authored seed and emitting state.
## Under RS_FIXTURE_ARM=deferred (LAR4) the orphan's shader is created under the hooks, so it is
## registered: J_LATE_SHADER's material_set_shader names a registered shader, adopted from the
## registry with its real code (no re-key).
var _late_shader: bool = false
var _orphan_pm: ParticleProcessMaterial
# PPM values: both emitters are created after arm; only the first material predates the hooks.
var _early_values_pm: ParticleProcessMaterial
var _compare_ppm_values := false


func _ready() -> void:
	if not _read_environment():
		_failed = true
		get_tree().quit(2)
		return
	_root = Node2D.new()
	add_child(_root)
	_dot = ImageTexture.create_from_image(_dot_image())
	if _compare_ppm_values:
		_early_values_pm = _values_material()

	# A_BOX: a box emitter, local coordinates.
	var a_pm := _process_material()
	a_pm.emission_shape = ParticleProcessMaterial.EMISSION_SHAPE_BOX
	a_pm.emission_box_extents = Vector3(40, 20, 0)
	_a = _particles(3, 1001, true, a_pm)
	_a.position = Vector2(106, 60)
	_root.add_child(_a)

	# B_SPHERE: a sphere emitter, global coordinates, under a moving parent.
	var b_pm := _process_material()
	b_pm.emission_shape = ParticleProcessMaterial.EMISSION_SHAPE_SPHERE
	b_pm.emission_sphere_radius = 15.0
	_b_parent = Node2D.new()
	_b_parent.position = Vector2(260, 60)
	_root.add_child(_b_parent)
	var b := _particles(5, 1002, false, b_pm)
	if OS.get_environment("RS_FIXTURE_VARIABLE_FPS") == "1":
		# Move on every invocation, even when the renderer supplies a zero delta.
		var shader := Shader.new()
		shader.code = """
shader_type particles;
void start() {
	TRANSFORM = mat4(1.0);
	COLOR = vec4(1.0);
}
void process() {
	TRANSFORM[3].x += 1.0;
}
"""
		# Capture resolves particle shaders through a ParticleProcessMaterial.
		# Keep that material and retain the test shader for the life of the cell.
		b.set_meta("variable_shader", shader)
		RenderingServer.material_set_shader(b_pm.get_rid(), shader.get_rid())
		b.local_coords = true
		b.fixed_fps = 0
	_b_parent.add_child(b)

	# C_RING: a ring emitter.
	var c_pm := _process_material()
	c_pm.emission_shape = ParticleProcessMaterial.EMISSION_SHAPE_RING
	c_pm.emission_ring_axis = Vector3(0, 0, 1)
	c_pm.emission_ring_height = 0.0
	c_pm.emission_ring_radius = 30.0
	c_pm.emission_ring_inner_radius = 20.0
	_c = _particles(6, 1003, true, c_pm)
	_c.position = Vector2(533, 60)
	_root.add_child(_c)

	# D_ONESHOT: one-shot, not emitting until restarted.
	var d_pm := _process_material()
	_d = _particles(7, 1004, true, d_pm)
	_d.one_shot = true
	_d.explosiveness = 1.0
	_d.emitting = false
	_d.position = Vector2(106, 180)
	_root.add_child(_d)

	# E_FLIP: a flipbook through a CanvasItemMaterial.
	var e_pm := _process_material()
	e_pm.anim_speed_min = 1.0
	e_pm.anim_speed_max = 1.0
	var e := _particles(9, 1005, true, e_pm)
	e.texture = ImageTexture.create_from_image(_flipbook())
	var e_material := CanvasItemMaterial.new()
	e_material.particles_animation = true
	e_material.particles_anim_h_frames = 4
	e_material.particles_anim_v_frames = 1
	e_material.particles_anim_loop = true
	e.material = e_material
	e.position = Vector2(320, 180)
	_root.add_child(e)

	# F_CURVES: a scale curve and a colour ramp (both float textures).
	var f_pm := _process_material()
	var curve := Curve.new()
	curve.add_point(Vector2(0, 1))
	curve.add_point(Vector2(1, 0.25))
	var scale_curve := CurveTexture.new()
	scale_curve.width = 64
	scale_curve.curve = curve
	f_pm.scale_curve = scale_curve
	var gradient := Gradient.new()
	gradient.set_color(0, Color(1.0, 0.9, 0.2, 1.0))
	gradient.set_color(1, Color(0.9, 0.1, 0.6, 0.0))
	var ramp := GradientTexture1D.new()
	ramp.width = 64
	ramp.use_hdr = true
	ramp.gradient = gradient
	f_pm.color_ramp = ramp
	var f := _particles(10, 1006, true, f_pm)
	f.position = Vector2(533, 180)
	_root.add_child(f)

	# G_TURB: turbulence.
	var g_pm := _process_material()
	g_pm.turbulence_enabled = true
	g_pm.turbulence_noise_strength = 2.0
	g_pm.turbulence_noise_scale = 4.0
	var g := _particles(11, 1007, true, g_pm)
	g.position = Vector2(106, 300)
	_root.add_child(g)

	# H_SUB: a sub-emitter at the end of each particle's life, naming the cell's child emitter.
	var h_pm := _process_material()
	h_pm.sub_emitter_mode = ParticleProcessMaterial.SUB_EMITTER_AT_END
	h_pm.sub_emitter_amount_at_end = 1
	var h := _particles(12, 1008, true, h_pm)
	h.position = Vector2(320, 300)
	var h_child := _particles(2, 1009, true, _process_material())
	h_child.name = "SubEmitter"
	h_child.emitting = false
	h.add_child(h_child)
	h.sub_emitter = NodePath("SubEmitter")
	_root.add_child(h)

	# I_TRAILS: trails.
	var i_pm := _process_material()
	var i := _particles(13, 1010, true, i_pm)
	i.trail_enabled = true
	i.trail_lifetime = 0.3
	i.trail_sections = 4
	i.trail_section_subdivisions = 2
	i.position = Vector2(533, 300)
	_root.add_child(i)

	# LATE-CMBT: a pre-arm process material on no tree node (deferred arm: registered, LAR4). Setting it on a temporary emitter forces
	# get_rid() (its shader is created and stays in the engine's shader_map while _orphan_pm is
	# alive); the temporary is never added to the tree. The post-arm binding must recover its shader.
	if _late_shader:
		_orphan_pm = _process_material()
		_orphan_pm.emission_shape = ParticleProcessMaterial.EMISSION_SHAPE_SPHERE_SURFACE
		var tmp := GPUParticles2D.new()
		tmp.process_material = _orphan_pm
		# tmp is a local: it is freed here, but _orphan_pm keeps the shared shader resident.

	# FRZ-P: freeze the burst emitters the way the couch suspender does (ProcessMode.Disabled).
	# A_BOX's per-frame loop and D_ONESHOT's internal one-shot timer stop; the explicit restart and
	# emit calls below still reach the RenderingServer, so the wire keeps the config + events.
	# ProcessMode.Disabled sends NOTIFICATION_PAUSED, whose GPUParticles2D handler writes
	# particles_set_speed_scale(0) — a PAUSE side effect, not the freeze. The freeze stops the script
	# sim only; the browser owns the particle sim, so restore the authored speed (1.0, the default).
	if _freeze:
		_a.process_mode = Node.PROCESS_MODE_DISABLED
		_d.process_mode = Node.PROCESS_MODE_DISABLED
		_a.speed_scale = 1.0
		_d.speed_scale = 1.0
		print("[fixture] gate8-pt freeze: A_BOX and D_ONESHOT frozen (ProcessMode.Disabled)")

	print("[fixture] gate8-pt ready: quit=%d" % _quit_frame)


func _process(_delta: float) -> void:
	if _failed:
		return
	_frame += 1
	# LATE-CMBT: the post-arm cell (frame 15, after the arm at 12): a fresh process material with the
	# orphan's key, so its material_set_shader names the pre-arm shader RID (read back on demand).
	if _late_shader and _frame == 15:
		var j_pm := _process_material()
		j_pm.emission_shape = ParticleProcessMaterial.EMISSION_SHAPE_SPHERE_SURFACE
		var j := _particles(14, 1011, true, j_pm)
		j.position = Vector2(106, 420)
		_root.add_child(j)
		print("[fixture] gate8-pt late-shader cell added at frame %d" % _frame)
	if _compare_ppm_values and _frame == 16:
		var early := _particles(15, 1012, true, _early_values_pm)
		var born := _particles(16, 1013, true, _values_material())
		early.position = Vector2(260, 420)
		born.position = Vector2(420, 420)
		_root.add_child(early)
		_root.add_child(born)
	# FRZ-P: the end-of-burst nudge. A frozen one-shot's internal timer (ProcessMode.Disabled)
	# never clears `emitting`, so the suspender clears it at lifetime*(2-explosiveness)+margin; do
	# the same here so the one-shot still ends on the wire.
	if _freeze and _d_nudge_frames.has(_frame):
		_d.emitting = false
		_d_nudge_frames.erase(_frame)
	# B_SPHERE: the parent moves 2 px a frame, back every 30 frames.
	_b_parent.position = Vector2(260.0 + 2.0 * float(_frame % 30), 60.0)
	for k: int in range(CHECKPOINTS.size()):
		var applied: int = CHECKPOINTS[k][0]
		var settle: int = CHECKPOINTS[k][1]
		if _frame == applied:
			if k == 1:
				_step_1()
			elif k == 2:
				_step_2()
			_log_step(k, applied, settle)
		if _frame == settle - 1:
			_maybe_take_shot("step-%d-prev.png" % k)
		if _frame == settle:
			_maybe_take_shot("step-%d.png" % k)
	if _frame in TAIL_FRAMES:
		_maybe_take_shot("tail-%d.png" % _frame)
	if _frame >= _quit_frame:
		print("[fixture] quitting frame=%d" % _frame)
		get_tree().quit(0)


func _step_1() -> void:
	_emit_two(Vector2(0, 0))
	_c.request_particles_process(0.5)
	_d.restart()
	_d_schedule_nudge()


func _step_2() -> void:
	_emit_two(Vector2(10, 5))
	_c.seed = 2003
	_d.restart()
	_d_schedule_nudge()


## FRZ-P: schedule the end-of-burst nudge for D_ONESHOT, at Godot's active_time (lifetime*(2-
## explosiveness)) plus a one-frame margin, the suspender's nudge.
func _d_schedule_nudge() -> void:
	if not _freeze:
		return
	var active_time: float = _d.lifetime * (2.0 - _d.explosiveness)
	var margin: float = 1.0 / 60.0
	_d_nudge_frames.append(_frame + roundi((active_time + margin) * 60.0))


## A_BOX: two emit_particle calls (position, velocity and colour flags).
func _emit_two(at: Vector2) -> void:
	var flags: int = GPUParticles2D.EMIT_FLAG_POSITION | GPUParticles2D.EMIT_FLAG_VELOCITY | GPUParticles2D.EMIT_FLAG_COLOR
	_a.emit_particle(Transform2D(0.0, at), Vector2(20, 0), Color(1, 0.2, 0.2, 1), Color(0, 0, 0, 0), flags)
	_a.emit_particle(Transform2D(0.5, at + Vector2(4, 4)), Vector2(0, 20), Color(0.2, 1, 0.2, 1), Color(0.25, 0, 0, 0), flags)


## A 2D ParticleProcessMaterial: disable_z and an explicit 2D gravity (so set_process_material
## does not rewrite it), a direction, a spread, velocities and a scale.
func _process_material() -> ParticleProcessMaterial:
	var pm := ParticleProcessMaterial.new()
	pm.particle_flag_disable_z = true
	pm.gravity = Vector3(0, 20, 0)
	pm.direction = Vector3(1, 0, 0)
	pm.spread = 30.0
	pm.initial_velocity_min = 30.0
	pm.initial_velocity_max = 60.0
	pm.scale_min = 3.0
	pm.scale_max = 3.0
	return pm


func _values_curve(index: int) -> CurveTexture:
	var curve := Curve.new()
	curve.add_point(Vector2(0.0, 0.2 + index * 0.01))
	curve.add_point(Vector2(1.0, 0.8 - index * 0.01))
	var texture := CurveTexture.new()
	texture.curve = curve
	return texture


## Force a real image at first allocation, including on the dummy renderer, which
## does not preserve the image of a texture created as a placeholder and then replaced.
func _values_ramp(index: int) -> GradientTexture1D:
	var gradient := Gradient.new()
	gradient.colors = PackedColorArray([Color(0.2, 0.4, 0.6, 0.8), Color(0.9, 0.1 * index, 0.3, 0.7)])
	var texture := GradientTexture1D.new()
	texture.gradient = gradient
	texture.get_image()
	return texture


func _values_material() -> ParticleProcessMaterial:
	var pm := ParticleProcessMaterial.new()
	pm.direction = Vector3(0.7, 0.3, 0.1)
	pm.spread = 27.25
	pm.flatness = 0.125
	pm.velocity_pivot = Vector3(0.5, 0.25, 0.125)
	# The Parameter enum is shared by the two engine versions. Each range
	# differs from the constructor's value; each sampled curve has its own contents.
	var default_range := OS.get_environment("RS_FIXTURE_PPM_DEFAULT_RANGE") == "1"
	for parameter: int in range(ParticleProcessMaterial.PARAM_MAX):
		if parameter != ParticleProcessMaterial.PARAM_TURB_INFLUENCE_OVER_LIFE and not (
				default_range and parameter == ParticleProcessMaterial.PARAM_SCALE_OVER_VELOCITY):
			pm.set_param_min(parameter, 0.25 + parameter * 0.125)
			pm.set_param_max(parameter, 0.75 + parameter * 0.125)
		if parameter not in [ParticleProcessMaterial.PARAM_INITIAL_LINEAR_VELOCITY,
				ParticleProcessMaterial.PARAM_TURB_VEL_INFLUENCE, ParticleProcessMaterial.PARAM_TURB_INIT_DISPLACEMENT]:
			pm.set_param_texture(parameter, _values_curve(parameter))
	pm.color = Color(0.3, 0.5, 0.7, 0.9)
	pm.color_ramp = _values_ramp(1)
	pm.color_initial_ramp = _values_ramp(2)
	pm.alpha_curve = _values_curve(18)
	pm.emission_curve = _values_curve(19)
	pm.velocity_limit_curve = _values_curve(20)
	pm.emission_shape = ParticleProcessMaterial.EMISSION_SHAPE_DIRECTED_POINTS
	pm.emission_sphere_radius = 2.5
	pm.emission_box_extents = Vector3(2.0, 3.0, 4.0)
	pm.emission_ring_axis = Vector3(0.3, 0.4, 0.5)
	pm.emission_ring_height = 2.25
	pm.emission_ring_radius = 3.5
	pm.emission_ring_inner_radius = 1.5
	pm.emission_ring_cone_angle = 75.0
	pm.emission_shape_offset = Vector3(0.5, 0.75, 0.25)
	pm.emission_shape_scale = Vector3(1.5, 1.75, 2.0)
	pm.emission_point_count = 2
	var emission_textures: Array[String] = ["emission_point_texture", "emission_normal_texture", "emission_color_texture"]
	for i: int in range(emission_textures.size()):
		var image := Image.create_empty(2, 1, false, Image.FORMAT_RGBAF)
		image.set_pixel(0, 0, Color(0.125 + i * 0.125, 0.25, 0.5, 0.75))
		image.set_pixel(1, 0, Color(0.5, 0.125, 0.25, 0.75))
		pm.set(emission_textures[i], ImageTexture.create_from_image(image))
	pm.inherit_velocity_ratio = 0.123456789
	pm.turbulence_enabled = true
	pm.turbulence_noise_strength = 0.75
	pm.turbulence_noise_scale = 2.25
	pm.turbulence_noise_speed_random = 0.375
	pm.turbulence_noise_speed = Vector3(0.7, 0.5, 0.3)
	pm.gravity = Vector3.ZERO
	pm.lifetime_randomness = 0.234567891
	pm.sub_emitter_mode = ParticleProcessMaterial.SUB_EMITTER_AT_END
	pm.sub_emitter_frequency = 3.25
	pm.sub_emitter_amount_at_end = 2
	pm.sub_emitter_amount_at_collision = 3
	pm.sub_emitter_amount_at_start = 4
	pm.sub_emitter_keep_velocity = true
	pm.attractor_interaction_enabled = false
	pm.collision_mode = ParticleProcessMaterial.COLLISION_RIGID
	pm.collision_bounce = 0.25
	pm.collision_friction = 0.375
	pm.collision_use_scale = true
	pm.particle_flag_disable_z = true
	pm.particle_flag_align_y = true
	pm.particle_flag_rotate_y = true
	pm.particle_flag_damping_as_friction = true
	if pm.has_method("set_scale_3d_min"):
		pm.set("scale_3d_min", Vector3(1.25, 1.5, 1.75))
		pm.set("scale_3d_max", Vector3(2.0, 2.25, 2.5))
		pm.set("rotation_3d_min", Vector3(0.25, 0.5, 0.75))
		pm.set("rotation_3d_max", Vector3(1.0, 1.25, 1.5))
		pm.set("rotation_velocity_3d_min", Vector3(0.5, 0.75, 1.0))
		pm.set("rotation_velocity_3d_max", Vector3(1.25, 1.5, 1.75))
		pm.set("rotation_velocity_3d_curve", _values_curve(21))
	return pm


func _particles(amount: int, particle_seed: int, local: bool, pm: ParticleProcessMaterial) -> GPUParticles2D:
	var p := GPUParticles2D.new()
	p.amount = amount
	p.lifetime = 1.0
	p.use_fixed_seed = true
	p.seed = particle_seed
	p.local_coords = local
	p.process_material = pm
	p.texture = _dot
	return p


## A 4x4 opaque white dot.
static func _dot_image() -> Image:
	var image: Image = Image.create_empty(4, 4, false, Image.FORMAT_RGBA8)
	image.fill(Color(1, 1, 1, 1))
	return image


## A 32x8 RGBA8 flipbook of four 8x8 frames, one opaque colour each.
static func _flipbook() -> Image:
	var image: Image = Image.create_empty(32, 8, false, Image.FORMAT_RGBA8)
	var colors: Array[Color] = [Color8(230, 60, 40), Color8(60, 200, 60), Color8(50, 90, 230), Color8(240, 220, 50)]
	for y: int in range(8):
		for x: int in range(32):
			image.set_pixel(x, y, colors[x / 8])
	return image


func _read_environment() -> bool:
	if OS.has_environment("RS_FIXTURE_QUIT_FRAME"):
		var text: String = OS.get_environment("RS_FIXTURE_QUIT_FRAME").strip_edges()
		if not text.is_valid_int() or text.to_int() < QUIT_DEFAULT:
			_error("RS_FIXTURE_QUIT_FRAME must be an integer >= %d (got %s)" % [QUIT_DEFAULT, JSON.stringify(text)])
			return false
		_quit_frame = text.to_int()
	if OS.has_environment("RS_FIXTURE_SHOT_DIR"):
		_shot_dir = OS.get_environment("RS_FIXTURE_SHOT_DIR")
		if not _shot_dir.is_absolute_path():
			_error("RS_FIXTURE_SHOT_DIR must be an absolute path (got %s)" % JSON.stringify(_shot_dir))
			return false
	if OS.has_environment("RS_FIXTURE_STEP_LOG"):
		var step_log: String = OS.get_environment("RS_FIXTURE_STEP_LOG")
		if not step_log.is_absolute_path():
			_error("RS_FIXTURE_STEP_LOG must be an absolute path (got %s)" % JSON.stringify(step_log))
			return false
		_step_log_file = FileAccess.open(step_log, FileAccess.WRITE)
		if _step_log_file == null:
			_error("cannot open RS_FIXTURE_STEP_LOG=%s" % step_log)
			return false
	# FRZ-P: RS_FIXTURE_FREEZE=1 freezes the burst emitters (see the member comment).
	if OS.has_environment("RS_FIXTURE_FREEZE"):
		var freeze: String = OS.get_environment("RS_FIXTURE_FREEZE").strip_edges()
		if freeze != "0" and freeze != "" and freeze != "off":
			_freeze = true
	# LATE-CMBT: RS_FIXTURE_LATE_SHADER=1 adds the post-arm unknown-shader cell (see the member comment).
	if OS.has_environment("RS_FIXTURE_LATE_SHADER"):
		var late_shader: String = OS.get_environment("RS_FIXTURE_LATE_SHADER").strip_edges()
		if late_shader != "0" and late_shader != "" and late_shader != "off":
			_late_shader = true
	_compare_ppm_values = OS.get_environment("RS_FIXTURE_PPM_VALUES") == "1"
	return true


func _error(text: String) -> void:
	printerr("[fixture] error: " + text)


func _log_step(step: int, applied_frame: int, settle_frame: int) -> void:
	if _step_log_file == null:
		return
	# PM7: under a late arm (loader.gd RS_FIXTURE_ARM=late, or the deferred arm of LAR4: same arm
	# frame) a checkpoint that settles before the arm has no transaction to pair with, so the log
	# holds only the steps after it.
	var arm_mode: String = OS.get_environment("RS_FIXTURE_ARM")
	if arm_mode == "late" or arm_mode == "deferred":
		var arm: int = 12
		var text: String = OS.get_environment("RS_FIXTURE_ARM_FRAME").strip_edges()
		if text.is_valid_int():
			arm = text.to_int()
		if settle_frame <= arm:
			return
	_step_log_file.store_line("{\"step\":%d,\"applied_frame\":%d,\"settle_frame\":%d}" % [step, applied_frame, settle_frame])
	_step_log_file.flush()


## Rendered runs only: headless has no draw path, so frame_post_draw never fires there.
func _maybe_take_shot(file_name: String) -> void:
	if _shot_dir == "":
		return
	if DisplayServer.get_name() == "headless":
		print("[fixture] shot skipped (headless)")
		return
	var out_path: String = _shot_dir.path_join(file_name)
	await RenderingServer.frame_post_draw
	var image: Image = get_viewport().get_texture().get_image()
	var err: Error = image.save_png(out_path)
	print("[fixture] shot saved=%s err=%d" % [out_path, err])
