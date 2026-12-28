extends SceneTree
## All versions protect incoming payloads. Version 2 also holds named payloads until release,
## drops completed fetch bodies, counts only accepted records and keeps readback images.
## Needs the built Rust adapter. Run:
##   godot --headless --path receiver --script res://tests/rigid3d/materials_receiver_selftest.gd

const FetchTest = preload("res://tests/cache_fetch_selftest.gd")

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
	for hash_name: String in [mesh_hash, texture_hash]:
		_check(label + " keeps in memory", view._cache.has_in_memory(hash_name))
		_check(label + " keeps on disk", view._cache.cache_has(hash_name))
	_check(label + " asks for neither again", view._http_misses().is_empty())
	if version == 2:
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


func _incoming_is(cache: RsResourceCache, expected: Dictionary) -> bool:
	var incoming: Variant = cache.get("_incoming")
	return incoming is Dictionary and incoming == expected


func _check_incoming(version: int, limited: bool) -> void:
	var label := "incoming-%d-%s" % [version, limited]
	var view := FetchTest.ApplyView.new()
	view._rigid3d_version = version
	view._fetcher = RsResourceFetcher.new("127.0.0.1", 1, "/", 1, 0)
	var cache := view._cache
	if limited:
		cache.memory_budget_bytes = 1
		cache.cache_budget_bytes = 1
	_check(label + " opens", cache.open(_base.path_join(label), "fresh", "") == "")
	var first := ""
	var previous := ""
	for seq: int in range(1, 33):
		var body := _payload(64, seq)
		var h := RsWire.sha256_hex(body)
		view.accept_picture(seq, [h])
		_check(label + " misses new payload", view._http_misses() == [h])
		_check(label + " only newest incoming", _incoming_is(cache, {h: true} if limited else {}))
		_check(label + " adds", cache.add_fetched(h, body, "test") == "")
		if not cache.has_in_memory(h) or not cache.cache_has(h):
			_check(label + " lost incoming payload", false)
			view.close()
			return
		if seq == 1:
			first = h
			var first_ok: bool = view._fetch_and_apply(1, seq)["ok"]
			_check(label + " draws first", first_ok)
			_check(label + " clears incoming", _incoming_is(cache, {}))
		else:
			_check(label + " keeps drawn", cache.has_in_memory(first) and cache.cache_has(first))
			_check(label + " keeps replacement", cache.has_in_memory(h) and cache.cache_has(h))
			if seq > 2:
				_check(label + " folded memory", cache.has_in_memory(previous) != limited)
				_check(label + " folded disk", cache.cache_has(previous) != limited)
		previous = h
	var newest_ok: bool = view._fetch_and_apply(1, 32)["ok"]
	_check(label + " applies newest", newest_ok)
	var next := _payload(64, 33)
	cache.add_fetched(RsWire.sha256_hex(next), next, "test")
	_check(label + " old memory after write", cache.has_in_memory(first) != limited)
	_check(label + " old disk after write", cache.cache_has(first) != limited)
	_check(label + " newest survives", cache.has_in_memory(previous) and cache.cache_has(previous))
	if not limited:
		_check(label + " no evictions", cache.evictions_memory == 0 and cache.evictions_disk == 0)
	view.close()


func _check_sessions(version: int) -> void:
	var view := FetchTest.ApplyView.new()
	view._rigid3d_version = version
	view._cache.memory_budget_bytes = 1
	view._presentation_done = true
	view._live = true
	view._report["receiver"] = {}
	# A reconnect opens a new socket and clears _session_seen. Its first packet passes
	# through the same _begin_session as the initial connection.
	for connection: int in [1, 2]:
		var label := "version %d connection %d" % [version, connection]
		view._conn_index = connection
		view._reconnecting = connection == 2
		view._fetcher = RsResourceFetcher.new("127.0.0.1", 1, "/", 1, 0)
		view.accept_picture(1, ["old"])
		view._http_misses()
		_check(label + " incoming before session", _incoming_is(view._cache, {"old": true}))
		var meta := {"session_id": "test", "stream": {"stream_id": "test", "connection": connection,
			"transport": "ws", "encoding": "full"}, "publication": {"credit_window": 1},
			"viewport": {"logical_size": [1, 1]}, "resources": {"delivery": "inline", "fetch": "none"}}
		var blocks := [null, null, PackedFloat32Array([0, 0, 1, 1]), PackedFloat32Array([1, 0, 0, 1, 0, 0])]
		_check(label + " session", view._begin_session({"kind": "session", "errors": PackedStringArray(),
			"record": {"meta": meta, "blocks": blocks}}))
		_check(label + " clears incoming", _incoming_is(view._cache, {}))
	view.close()


func _warm_view(label: String, version: int, bodies: Array, budget: int) -> FetchTest.ApplyView:
	var path := _base.path_join(label)
	var seed := RsResourceCache.new()
	_check(label + " seed", seed.open(path, "fresh", "") == "")
	for body: PackedByteArray in bodies:
		_check(label + " seed file", seed.add_fetched(RsWire.sha256_hex(body), body, "test") == "")
	var view := FetchTest.ApplyView.new()
	view._rigid3d_version = version
	view._cache.memory_budget_bytes = 96
	view._cache.cache_budget_bytes = budget
	_check(label + " opens", view._cache.open(path, "warm", "") == "")
	view._fetcher = RsResourceFetcher.new("127.0.0.1", 1, "/", 1, 0)
	return view


func _apply(view: FetchTest.ApplyView, seq: int, label: String) -> void:
	var ok: bool = view._fetch_and_apply(1, seq)["ok"]
	_check(label + " applies %d" % seq, ok)


func _check_release(version: int, budget: int) -> void:
	var label := "release-%d-%d" % [version, budget]
	var first := _payload(64, 1)
	var second := _payload(64, 2)
	var a := RsWire.sha256_hex(first)
	var b := RsWire.sha256_hex(second)
	var view := _warm_view(label, version, [first, second], budget)
	view.accept_picture(1, [a, b])
	_apply(view, 1, label)
	_check(label + " both needed", view._cache.cache_has(a) and view._cache.cache_has(b))
	view.accept_picture(2, [b])
	view.core.released = PackedStringArray([a])
	view._take_released()
	_check(label + " release on accept keeps both files", view._cache.cache_has(a) and view._cache.cache_has(b))
	_apply(view, 2, label)
	_check(label + " last release without write", view._cache.cache_has(a) == (budget == 0) and view._cache.cache_has(b))
	_check(label + " no write", view._cache.entries() == (2 if budget == 0 else 1) and view._cache.evictions_disk == int(budget > 0))
	view.close()


func _check_replacement() -> void:
	var first := _payload(64, 1)
	var second := _payload(64, 2)
	var a := RsWire.sha256_hex(first)
	var b := RsWire.sha256_hex(second)
	var view := _warm_view("replacement", 2, [first], 1)
	view.accept_picture(1, [a])
	_apply(view, 1, "replacement")
	view.accept_picture(2, [b])
	_check("replacement misses B", view._http_misses() == [b])
	_check("replacement fetched B", view._cache.add_fetched(b, second, "test") == "")
	_check("drawn A and incoming B held", view._cache.cache_has(a) and view._cache.cache_has(b))
	view.core.released = PackedStringArray([a])
	_apply(view, 2, "replacement")
	_check("replacement apply removes released A only", view._cache.cache_hashes() == [b])
	view.close()

	view = _warm_view("other-held", 2, [first, second], 1)
	view._cache.hold([a])
	view.accept_picture(1, [b])
	_apply(view, 1, "other-held")
	_check("other picture's hold survives apply", view._cache.cache_has(a) and view._cache.cache_has(b))
	view.close()


func _check_warm_pair() -> void:
	var first := _payload(64, 1)
	var second := _payload(64, 2)
	var a := RsWire.sha256_hex(first)
	var b := RsWire.sha256_hex(second)
	var view := _warm_view("warm-pair", 0, [first, second], 96)
	view.accept_picture(1, [a])
	_apply(view, 1, "warm-pair")
	_check("warm A removes B", view._cache.cache_hashes() == [a])
	view.accept_picture(2, [a, b])
	var misses := view._http_misses()
	_check("warm pair misses B once", misses == [b])
	if misses == [b]:
		_check("warm pair fetches B", view._cache.add_fetched(b, second, "test") == "")
	_check("warm pair now complete", view._http_misses().is_empty())
	_apply(view, 2, "warm-pair")
	_check("warm pair quiet after apply", view._http_misses().is_empty() and view.core.applied == [[a], [a, b]])
	view.close()


func _check_refused_upload() -> void:
	var variant := RsResourceCache.KTX2_IDENTIFIER_HEX.hex_decode()
	var fallback := _payload(64, 2)
	var a := RsWire.sha256_hex(variant)
	var b := RsWire.sha256_hex(fallback)
	var view := _warm_view("refused-upload", 0, [variant, fallback], 64)
	view.core.variants = [a]
	view.core.upload_fallback = b
	view.accept_picture(1, [a])
	_apply(view, 1, "refused-upload")
	_check("refused upload preserves warm fallback", view._fallback_due and view._cache.cache_has(b))
	_check("fallback needs no GET or store", view._http_misses().is_empty() and view._cache.store_dir == "")
	if view._cache.cache_has(b):
		_apply(view, 1, "fallback")
		_check("fallback recovers", not view._fallback_due and view.core.applied == [[b]])
		_check("fallback returns to budget", view._cache.cache_hashes() == [b] and view._cache.bytes() == 64)
	view.close()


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
	for version: int in [0, 2]:
		_check_release(version, 96)
		_check_release(version, 0)
	_check_replacement()
	_check_warm_pair()
	_check_refused_upload()
	for version: int in [0, 1]:
		_check_incoming(version, true)
		_check_incoming(version, false)
		_check_sessions(version)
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
