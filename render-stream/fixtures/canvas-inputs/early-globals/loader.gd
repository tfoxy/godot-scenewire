extends Node
## The only autoload. It loads the capture from `_enter_tree`, before any other script of the
## project runs, which is what GRC_GLOBALS=project states. With RS_FIXTURE_LISTED the project lists
## the extension itself and this does nothing.

## Loaded before the capture, and named by no project setting: only its class can tell the capture
## that it is a 2D texture, when a call gives it to a global.
const LOADED: Texture2D = preload("res://loaded.tres")


func _enter_tree() -> void:
	if OS.has_environment("RS_FIXTURE_LISTED") or not OS.has_environment("GRC_EXTENSION"):
		return
	var status: GDExtensionManager.LoadStatus = GDExtensionManager.load_extension(
		OS.get_environment("GRC_EXTENSION")
	)
	print("[fixture] extension load status=%d frame=%d" % [status, Engine.get_process_frames()])
