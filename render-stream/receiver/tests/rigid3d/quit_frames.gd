extends SceneTree
## Main loop of the replay runners' quit-after legs. It runs the receiver's main scene and saves,
## below RS_RECEIVER_RIGID3D_OBSERVATIONS, the last picture drawn before the receiver asked to
## quit (quit-before.png) and every one drawn after (quit-after-N.png). The peers judge them.
## With RS_RECEIVER_FRAMES it saves there instead every picture that differs from the one drawn
## before it, as N.png from 1, which rigid3d-native.ts judges.
## With RS_RECEIVER_SUBVIEWPORT_SCALE the receiver runs at that backing_scale in a SubViewport of
## another size than the stream's, and at full scale again once its connection is lost.

var _receiver: Node
var _directory: String
var _frames: String
var _host: SubViewport
var _before: Image
var _saved: int = 0
var _after: int = 0


func _initialize() -> void:
	_frames = OS.get_environment("RS_RECEIVER_FRAMES")
	_directory = _frames if _frames != "" else OS.get_environment("RS_RECEIVER_RIGID3D_OBSERVATIONS")
	var scene: PackedScene = load("res://main.tscn")
	_receiver = scene.instantiate()
	var scale: String = OS.get_environment("RS_RECEIVER_SUBVIEWPORT_SCALE")
	if scale == "":
		root.add_child(_receiver)
	else:
		_host = SubViewport.new()
		_host.size = Vector2i(320, 200)
		_host.render_target_update_mode = SubViewport.UPDATE_ALWAYS
		_receiver.set("backing_scale", scale.to_float())
		_host.add_child(_receiver)
		root.add_child(_host)
	RenderingServer.frame_post_draw.connect(_after_draw)


func _after_draw() -> void:
	if _host != null and _receiver.get("_live_phase") == "reconnect-waiting":
		_receiver.set("backing_scale", 1.0)
	var image: Image = (root if _host == null else _host).get_texture().get_image()
	if _frames != "":
		if _before == null or image.get_data() != _before.get_data():
			_saved += 1
			# A reader never finds half a picture under its name.
			_save(image, "next.png")
			DirAccess.rename_absolute(_frames.path_join("next.png"), _frames.path_join("%d.png" % _saved))
		_before = image
		return
	# Set by the receiver's _quit(), in the main loop iteration that calls SceneTree.quit().
	var quitting: bool = _receiver.get("_finished")
	if not quitting:
		_before = image
		return
	if _after == 0 and _before != null:
		_save(_before, "quit-before.png")
	_after += 1
	_save(image, "quit-after-%d.png" % _after)


func _save(image: Image, file_name: String) -> void:
	var failed: Error = image.save_png(_directory.path_join(file_name))
	if failed != OK:
		printerr("quit-frames: cannot save %s: %s" % [file_name, error_string(failed)])
