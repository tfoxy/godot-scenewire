extends Node


func _enter_tree() -> void:
	var extension_path: String = OS.get_environment("GRC_EXTENSION")
	if extension_path.is_empty():
		print("[fixture] extension load skipped (GRC_EXTENSION not set)")
		return
	var status: GDExtensionManager.LoadStatus = GDExtensionManager.load_extension(extension_path)
	print("[fixture] extension load status=%d" % status)
