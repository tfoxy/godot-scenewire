# The release template expects a pack next to its executable.
extends SceneTree

func _initialize() -> void:
	var pack := PCKPacker.new()
	if pack.pck_start(OS.get_cmdline_user_args()[0]) != OK:
		quit(1)
		return
	var cache := OS.get_cmdline_user_args()[0] + ".cfg"
	var config := ConfigFile.new()
	config.set_value("", "list", [])
	config.save(cache)
	pack.add_file("res://.godot/global_script_class_cache.cfg", cache)
	for file in ["project.godot", "reference.tscn", "reference.gd"]:
		if pack.add_file("res://" + file, "res://" + file) != OK:
			quit(1)
			return
	quit(pack.flush())
