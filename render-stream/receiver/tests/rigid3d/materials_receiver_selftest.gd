extends SceneTree
## What a rigid3d version 2 receiver does differently, without a capture host or renderer: both
## cache budgets keep what a picture names, completed fetch bodies are dropped, a refused record
## advances no counter, and only version 2 keeps readback images. Each is checked against the
## other receivers, which must not change. Needs the built Rust adapter. Run:
##   godot --headless --path receiver --script res://tests/rigid3d/materials_receiver_selftest.gd

## Stands in for the Rust core behind RsRustApplier.
class FakeCore extends RefCounted:
	var need: Dictionary = {}
	var released: PackedStringArray = PackedStringArray()
	var reply: Dictionary = {}

	func needed() -> Dictionary:
		return need

	func take_released() -> PackedStringArray:
		var out: PackedStringArray = released
		released = PackedStringArray()
		return out

	func accept(_data: PackedByteArray, _offset: int) -> Dictionary:
		return reply

	func enable_rigid3d() -> bool:
		return true

	func enable_rigid3d_materials() -> bool:
		return true


class View extends "res://receiver.gd":
	func _begin_apply(_entry: Dictionary, _meta: Dictionary, _resources: Dictionary) -> void:
		pass


class Observer extends RsRigid3DObserver:
	func _frame_of(_viewport: Viewport) -> Image:
		return Image.create(RsRigid3DView.SIZE.x, RsRigid3DView.SIZE.y, false, Image.FORMAT_RGBA8)


var _checks: int = 0
var _failed: int = 0
var _base: String = ""


func _initialize() -> void:
	_run.call_deferred()


func _check(label: String, ok: bool) -> void:
	_checks += 1
	if not ok:
		_failed += 1
		print("[materials-receiver-selftest] FAIL: " + label)


static func _payload(size: int, value: int) -> PackedByteArray:
	var out := PackedByteArray()
	out.resize(size)
	out.fill(value)
	return out


func _applier() -> RsRustApplier:
	var applier := RsRustApplier.new(RID(), RID())
	applier._core = FakeCore.new()
	return applier


## The mesh and texture sizes of the replay, under budgets one picture alone does not fit.
func _check_budgets(version: int, budget: int) -> void:
	var label: String = "version %d, budgets %d" % [version, budget]
	var view := View.new()
	view._rigid3d_version = version
	view._cache.memory_budget_bytes = budget
	view._cache.cache_budget_bytes = budget
	_check(label + " opens", view._cache.open(_base.path_join("cache-%d-%d" % [version, budget]), "fresh", "") == "")
	var applier: RsRustApplier = _applier()
	var core: FakeCore = applier._core
	view._applier = applier
	view._fetcher = RsResourceFetcher.new("127.0.0.1", 1, "/", 1, 0)
	var mesh: PackedByteArray = _payload(224, 1)
	var texture: PackedByteArray = _payload(16496, 2)
	var third: PackedByteArray = _payload(100, 3)
	var fourth: PackedByteArray = _payload(101, 4)
	var mesh_hash: String = RsWire.sha256_hex(mesh)
	var texture_hash: String = RsWire.sha256_hex(texture)
	core.need = {"hashes": [mesh_hash, texture_hash], "mesh_hashes": [], "shader_hashes": []}
	var misses: Array[String] = view._http_misses()
	_check(label + " misses both", misses.size() == 2)
	_check(label + " adds the mesh", view._cache.add_fetched(mesh_hash, mesh, "selftest") == "")
	_check(label + " adds the texture", view._cache.add_fetched(texture_hash, texture, "selftest") == "")
	var held: bool = version == 2
	for hash_name: String in [mesh_hash, texture_hash]:
		_check(label + (" keeps" if held else " evicts") + " in memory", view._cache.has_in_memory(hash_name) == held)
		_check(label + (" keeps" if held else " evicts") + " on disk", view._cache.cache_has(hash_name) == held)
	if held:
		_check(label + " asks for neither again", view._http_misses().is_empty())
		# The core's release frees the mesh for the budgets; the texture stays held.
		core.released = PackedStringArray([mesh_hash])
		view._take_released()
		core.need = {"hashes": [RsWire.sha256_hex(third)], "mesh_hashes": [], "shader_hashes": []}
		view._applier._need = {}
		view._http_misses()
		view._cache.add_fetched(RsWire.sha256_hex(third), third, "selftest")
		_check(label + " evicts a released payload", not view._cache.cache_has(mesh_hash) and not view._cache.has_in_memory(mesh_hash))
		_check(label + " still keeps the named one", view._cache.cache_has(texture_hash) and view._cache.has_in_memory(texture_hash))
		view._cache.clear_held()
		view._cache.add_fetched(RsWire.sha256_hex(fourth), fourth, "selftest")
		_check(label + " a new session holds nothing", not view._cache.cache_has(texture_hash) and not view._cache.has_in_memory(texture_hash))
	view._applier = null
	view.free()


func _check_bodies(version: int) -> void:
	var label: String = "version %d" % version
	var view := View.new()
	view._rigid3d_version = version
	view._fetcher = RsResourceFetcher.new("127.0.0.1", 1, "/", 1, 0)
	var body: PackedByteArray = _payload(1000, 5)
	var row: Dictionary = {
		"hash": RsWire.sha256_hex(body), "status": 200, "bytes": body.size(), "data": body,
		"start_us": 1, "end_us": 2, "delay_us": 0, "headers": {}, "error": "",
		"wire_bytes": body.size(), "content_encoding": "identity", "decode_us": 0,
	}
	view._fetcher.results.append(row)
	view._pending_apply = {"entry": {"seq": 1}, "meta": {}, "resources": View._empty_resources()}
	view._poll_fetches()
	var left: PackedByteArray = view._fetcher.results[0]["data"]
	_check(label + " cached the body", view._cache.raw(RsWire.sha256_hex(body)) == body)
	_check(label + " fetch row", view._fetches.size() == 1 and _is(view._fetches.at(0)["bytes"], body.size()))
	_check(label + " result keeps its metadata", _is(view._fetcher.results[0]["bytes"], body.size()))
	_check(label + (" drops" if version == 2 else " keeps") + " the consumed body", left.is_empty() == (version == 2))
	# A body the queue finished and nothing consumed, at teardown.
	view._fetcher.results[0]["data"] = body
	view._drop_rigid3d_bodies()
	var after: PackedByteArray = view._fetcher.results[0]["data"]
	_check(label + " teardown", after.is_empty() == (version == 2))
	view.free()


func _check_counters(version: int) -> void:
	var label: String = "version %d" % version
	var applier: RsRustApplier = _applier()
	var core: FakeCore = applier._core
	if version > 0:
		_check(label + " enables", applier.enable_rigid3d_materials() if version == 2 else applier.enable_rigid3d())
	var before_seq: int = applier.last_seq
	var before: int = applier.transactions
	core.reply = {"kind": "transaction", "errors": PackedStringArray(["rigid3d-credit-overrun: x"]), "record": {"meta": {"seq": 7}}}
	applier.accept(PackedByteArray(), 0)
	var moved: bool = applier.last_seq == 7 and applier.transactions == before + 1
	var still: bool = applier.last_seq == before_seq and applier.transactions == before
	_check(label + " refused record", still if version == 2 else moved)
	core.reply = {"kind": "transaction", "errors": PackedStringArray(), "record": {"meta": {"seq": 8}}}
	var count: int = applier.transactions
	applier.accept(PackedByteArray(), 0)
	_check(label + " accepted record", applier.last_seq == 8 and applier.transactions == count + 1)


func _check_images(keeps: bool) -> void:
	var label: String = "keeps_pictures %s" % keeps
	var observer := Observer.new()
	_check(label + " opens", observer.open(_base.path_join("observations-%s" % keeps)) == OK)
	_check(label + " is off by default", not observer.keeps_pictures)
	observer.keeps_pictures = keeps
	_check(label + " reads back", observer.readback(null, {"generation": 1, "seq": 1}) != "")
	_check(label + " read image", (observer._read != null) == keeps)
	observer.complete()
	_check(label + " complete image", (observer._complete != null) == keeps)


func _run() -> void:
	var problem: String = RsRustApplier.load_core(RsRustApplier.DEFAULT_EXTENSION)
	if problem != "":
		print("[materials-receiver-selftest] FAIL: " + problem)
		quit(1)
		return
	_base = ProjectSettings.globalize_path("res://../../.local/materials-receiver-%d" % OS.get_process_id())
	DirAccess.make_dir_recursive_absolute(_base)
	for budget: int in [16384, 1]:
		for version: int in [0, 1, 2]:
			_check_budgets(version, budget)
	for version: int in [0, 1, 2]:
		_check_bodies(version)
	for version: int in [0, 1, 2]:
		_check_counters(version)
	_check_images(false)
	_check_images(true)
	_remove(_base)
	print("[materials-receiver-selftest] %d checks, %d failed" % [_checks, _failed])
	quit(0 if _failed == 0 else 1)


static func _remove(path: String) -> void:
	for name: String in DirAccess.get_directories_at(path):
		_remove(path.path_join(name))
	for name: String in DirAccess.get_files_at(path):
		DirAccess.remove_absolute(path.path_join(name))
	DirAccess.remove_absolute(path)


## A Variant comparison as a bool: strict typing refuses the bare expression as an argument.
static func _is(value: Variant, expected: Variant) -> bool:
	var same: bool = value == expected
	return same
