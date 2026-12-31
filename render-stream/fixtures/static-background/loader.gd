extends Node


func _enter_tree() -> void:
	var path := OS.get_environment("GRC_EXTENSION")
	if not path.is_empty() and GDExtensionManager.load_extension(path) != GDExtensionManager.LOAD_STATUS_OK:
		printerr("[fixture] capture extension failed to load")
		get_tree().quit(1)
