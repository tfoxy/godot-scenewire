# Run with --headless --path <disposable-project> --script <absolute-path-to-this-file>.
# Creates fixture files and a PCK only inside that runner-owned project.
# Compare the extension/sidecar interpretation against the engine's old listing API.
extends SceneTree
var extensions: PackedStringArray
var failures := 0
func iterated(path: String) -> PackedStringArray:
	var dir := DirAccess.open(path)
	dir.include_hidden = true
	dir.include_navigational = true
	dir.list_dir_begin()
	var names := {}
	var name := dir.get_next()
	while not name.is_empty():
		if dir.current_is_dir():
			if name != "." and name != "..": names[name + "/"] = true
		else:
			var imported := name.ends_with(".import")
			if imported or name.ends_with(".remap") or name.ends_with(".uid"): name = name.get_basename()
			if name.ends_with(".gdc"): name = name.get_basename() + ".gd"
			var recognized := imported
			for extension in extensions:
				if name.to_lower().ends_with("." + extension.trim_prefix(".").to_lower()): recognized = true
			if recognized: names[name] = true
		name = dir.get_next()
	dir.list_dir_end()
	var result := PackedStringArray(names.keys())
	result.sort()
	return result
func compare_tree(path: String) -> Array:
	var old := ResourceLoader.list_directory(path)
	var new := iterated(path)
	if old != new: failures += 1
	var rows := [{"path": path, "old": old, "new": new, "equal": old == new}]
	for name in old:
		if name.ends_with("/"): rows.append_array(compare_tree(path.path_join(name)))
	return rows
func _initialize():
	var files := ["unimported.png", "opaque.custom", "opaque.custom.import", "normal.ctex", "normal.ctex.uid", "script.gdc", "ignored.txt", ".hidden/hidden.tres", ".godot/imported/cached.ctex"]
	for name in files:
		var path: String = "res://seed/" + name
		DirAccess.make_dir_recursive_absolute(path.get_base_dir())
		var file := FileAccess.open(path, FileAccess.WRITE)
		file.store_string("fixture")
		file.close()
	var cached := ImageTexture.create_from_image(Image.create(1, 1, false, Image.FORMAT_RGBA8))
	cached.take_over_path("res://seed/unimported.png")
	extensions = ResourceLoader.get_recognized_extensions_for_type("")
	var resource := ResourceLoader.get_recognized_extensions_for_type("Resource")
	var unpacked_rows := compare_tree("res://seed")
	var pack := PCKPacker.new()
	assert(pack.pck_start("res://fixture.pck") == OK)
	for name in files: assert(pack.add_file("res://packed-seed/" + name, "res://seed/" + name) == OK)
	assert(pack.flush() == OK)
	assert(ProjectSettings.load_resource_pack("res://fixture.pck"))
	var pack_rows := compare_tree("res://packed-seed")
	print(JSON.stringify({"unpacked_project": unpacked_rows, "pck_project": pack_rows, "untyped_png": extensions.has("png"), "resource_png": resource.has("png"), "untyped_ctex": extensions.has("ctex"), "resource_ctex": resource.has("ctex"), "png_cached": ResourceLoader.has_cached("res://seed/unimported.png"), "failures": failures}))
	quit(1 if failures else 0)
