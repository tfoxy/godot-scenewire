extends SceneTree
## Disk counters match a real scan after every mutation, and getters never inspect the disk.

class CountingCache extends RsResourceCache:
	var scans := 0

	func _evict_disk_over_budget() -> void:
		scans += 1
		super()


func _seed(base: String, name: String, letters := "AB") -> CountingCache:
	var path := base.path_join(name)
	var seed := RsResourceCache.new()
	_check(name + " seed", seed.open(path, "fresh", "") == "")
	for letter: String in letters:
		_check(name + " write " + letter, seed.add_fetched(letter.sha256_text(), letter.to_utf8_buffer(), name) == "")
	var cache := CountingCache.new()
	cache.cache_budget_bytes = 1
	_check(name + " warm", cache.open(path, "warm", "") == "")
	return cache


func _after_apply(base: String) -> void:
	var a := "A".sha256_text()
	var b := "B".sha256_text()
	var cache := _seed(base, "protected")
	cache.set_needed([a, b])
	cache.evict_after_apply()
	_check("needed alone skips scan", cache.scans == 0)
	cache.set_needed([])
	cache.set_incoming([a, b])
	cache.evict_after_apply()
	_check("incoming alone skips scan", cache.scans == 0)
	cache.set_needed([])
	cache.hold([a, b])
	cache.evict_after_apply()
	_check("held alone skips scan", cache.scans == 0)
	cache.clear_held()
	cache.set_needed([a])
	cache.no_evict = true
	cache.evict_after_apply()
	_check("disabled skips scan", cache.scans == 0)
	cache.no_evict = false
	cache.evict_after_apply()
	_check("shrink removes only free file", cache.scans == 1 and cache.cache_has(a) and not cache.cache_has(b))
	cache.set_needed([])
	cache.evict_after_apply()
	_check("within budget skips scan", cache.scans == 1)
	_scan(cache)

	cache = _seed(base, "missing")
	_check("remove outside cache", DirAccess.remove_absolute(cache.dir.path_join("sha256").path_join(a + ".grt")) == OK)
	cache.evict_after_apply()
	_check("scan corrects both totals", cache.scans == 1 and cache.entries() == 1 and cache.bytes() == 1 and cache.cache_has(b))
	cache.evict_after_apply()
	_check("corrected totals skip scan", cache.scans == 1)

	cache = _seed(base, "missing-over", "ABC")
	cache.set_needed([b, "C".sha256_text()])
	_check("remove only free file", DirAccess.remove_absolute(cache.dir.path_join("sha256").path_join(a + ".grt")) == OK)
	cache.evict_after_apply()
	cache.evict_after_apply()
	_check("missing file does not trigger another scan", cache.scans == 1 and cache.entries() == 2 and cache.bytes() == 2)
	_check("write retries despite blocked hash", cache.add_fetched(b, "B".to_utf8_buffer(), "rewrite") == "" and cache.scans == 2)

	cache = _seed(base, "warm", "ABCD")
	cache.cache_budget_bytes = 2
	var order: Array[String] = cache._disk_order.keys()
	cache.set_needed([order[0]])
	cache.evict_after_apply()
	_check("first apply keeps needed and most recent", cache.scans == 1 and cache.cache_has(order[0]) and cache.cache_has(order[3]))
	_check("first apply evicts oldest free files", not cache.cache_has(order[1]) and not cache.cache_has(order[2]))
	_scan(cache)

	if OS.has_feature("linux") or OS.has_feature("macos"):
		_permissions(base, a, b)


func _permissions(base: String, a: String, b: String) -> void:
	var cache := _seed(base, "read-only")
	var folder := cache.dir.path_join("sha256")
	var mode := FileAccess.get_unix_permissions(folder)
	cache.set_needed([b])
	_check("make directory read-only", FileAccess.set_unix_permissions(folder, FileAccess.UNIX_READ_OWNER | FileAccess.UNIX_EXECUTE_OWNER) == OK)
	cache.evict_after_apply()
	_check("deletion failed", cache.scans == 1 and cache.cache_has(a) and cache.evictions_disk == 0 and cache.bytes() == 2)
	_check("restore directory", FileAccess.set_unix_permissions(folder, mode) == OK)
	cache.evict_after_apply()
	_check("failed deletion not retried", cache.scans == 1)
	cache.set_needed([])
	cache.evict_after_apply()
	_check("newly free file triggers retry", cache.scans == 2 and cache.evictions_disk == 1)
	_scan(cache)

	cache = _seed(base, "unreadable")
	var path := cache.dir.path_join("sha256").path_join(a + ".grt")
	mode = FileAccess.get_unix_permissions(path)
	_check("remove read permission", FileAccess.set_unix_permissions(path, 0) == OK)
	_check("payload unreadable", FileAccess.open(path, FileAccess.READ) == null and FileAccess.get_size(path) == 1)
	cache.set_needed([b])
	cache.evict_after_apply()
	_check("unreadable counts", cache.scans == 1 and cache.entries() == 2 and cache.bytes() == 2)
	cache.evict_after_apply()
	_check("unreadable skips second scan", cache.scans == 1)
	cache.set_needed([])
	cache.evict_after_apply()
	_check("readable file goes", cache.scans == 2 and not cache.cache_has(b) and cache.entries() == 1 and cache.bytes() == 1)
	_check("restore read permission", FileAccess.set_unix_permissions(path, mode) == OK)
	_scan(cache)


class ShortWriteCache extends RsResourceCache:
	var truncate_to: int = -1

	func _staged_bytes(path: String) -> int:
		if truncate_to >= 0:
			var payload: PackedByteArray = FileAccess.get_file_as_bytes(path)
			var file: FileAccess = FileAccess.open(path, FileAccess.WRITE)
			file.store_buffer(payload.slice(0, truncate_to))
			file.close()
		return FileAccess.get_size(path)

var _checks: int = 0
var _failed: int = 0


func _initialize() -> void:
	_run.call_deferred()


func _check(label: String, ok: bool) -> void:
	_checks += 1
	if not ok:
		_failed += 1
		print("[cache-counters-selftest] FAIL: " + label)


func _scan(cache: RsResourceCache) -> void:
	var entries: int = 0
	var bytes: int = 0
	for name: String in DirAccess.get_files_at(cache.dir.path_join("sha256")):
		if not RsResourceCache._is_payload_file(name):
			continue
		entries += 1
		var file: FileAccess = FileAccess.open(cache.dir.path_join("sha256").path_join(name), FileAccess.READ)
		bytes += file.get_length()
		file.close()
	_check("entries equal scan", cache.entries() == entries)
	_check("bytes equal scan", cache.bytes() == bytes)


func _run() -> void:
	var base: String = ProjectSettings.globalize_path("res://../../.local/cache-counters-%d" % OS.get_process_id())
	DirAccess.make_dir_recursive_absolute(base.path_join("sha256"))
	for name: String in ["a.grt", "b.grm", "c.grp", "d.ktx2", ".ignored.tmp", "ignored.txt"]:
		var file: FileAccess = FileAccess.open(base.path_join("sha256").path_join(name), FileAccess.WRITE)
		file.store_buffer(PackedByteArray([1, 2, 3]))
		file.close()
	var cache := ShortWriteCache.new()
	cache.dir = base
	cache.mode = "warm"
	_check("warm open", cache.open(base, "warm", "") == "")
	_check("warm entries_before", cache.entries_before == 4)
	_scan(cache)
	var payload: PackedByteArray = PackedByteArray([1, 2, 3, 4, 5])
	var hash: String = RsWire.sha256_hex(payload)
	_check("fetched add", cache.add_fetched(hash, payload, "selftest") == "")
	_scan(cache)
	_check("same-hash replacement", cache.add_fetched(hash, payload, "selftest") == "")
	_scan(cache)
	# Exercise changed-length replacement accounting directly (normal fetches verify hashes).
	_check("replace different length", cache._write_cache(hash, PackedByteArray([9])) == "")
	_scan(cache)
	cache.cache_budget_bytes = 1
	cache.set_needed([hash])
	cache._evict_disk_over_budget()
	_check("evicted all unneeded payloads", cache.evictions_disk == 4)
	_scan(cache)
	cache.set_needed([])
	cache.cache_budget_bytes = 0
	_check("another add", cache.add_fetched("payload".sha256_text(), "payload".to_utf8_buffer(), "selftest") == "")
	_scan(cache)
	cache.cache_budget_bytes = 1
	cache._evict_disk_over_budget()
	_scan(cache)
	_check("empty after eviction", cache.entries() == 0 and cache.bytes() == 0)
	cache.cache_budget_bytes = 0
	cache.truncate_to = 2
	_check("short disk write preserves success", cache.add_fetched(hash, payload, "selftest") == "")
	_scan(cache)
	_check("short disk write keeps complete payload in memory", cache.raw(hash) == payload)
	_check("short payload stored", FileAccess.get_size(base.path_join("sha256").path_join(hash + ".grt")) == 2)
	cache.truncate_to = 0
	_check("empty replacement preserves success", cache.add_fetched(hash, payload, "selftest") == "")
	_scan(cache)
	_check("empty replacement keeps complete payload in memory", cache.raw(hash) == payload)
	_check("empty replacement counted", cache.entries() == 1 and cache.bytes() == 0)
	cache.truncate_to = -1
	_check("add before detached getter check", cache.add_fetched(hash, payload, "selftest") == "")
	_check("detach cache directory", DirAccess.rename_absolute(base, base + "-detached") == OK)
	_check("getters retain totals without disk", cache.entries() == 1 and cache.bytes() == payload.size())
	DirAccess.rename_absolute(base + "-detached", base)
	for name: String in DirAccess.get_files_at(base.path_join("sha256")):
		DirAccess.remove_absolute(base.path_join("sha256").path_join(name))
	# get_files_at omits the hidden staging file.
	DirAccess.remove_absolute(base.path_join("sha256/.ignored.tmp"))
	DirAccess.remove_absolute(base.path_join("sha256"))
	_after_apply(base)
	for name: String in DirAccess.get_directories_at(base):
		var folder := base.path_join(name).path_join("sha256")
		for file: String in DirAccess.get_files_at(folder):
			DirAccess.remove_absolute(folder.path_join(file))
		DirAccess.remove_absolute(folder)
		DirAccess.remove_absolute(base.path_join(name))
	DirAccess.remove_absolute(base)
	if _failed == 0:
		print("[cache-counters-selftest] ok (%d checks)" % _checks)
	else:
		print("[cache-counters-selftest] %d checks, %d failed" % [_checks, _failed])
	quit(0 if _failed == 0 else 1)
