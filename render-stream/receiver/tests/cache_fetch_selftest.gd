extends SceneTree
## Drive the receiver's fetch loop against a local HTTP origin. Only the Rust core is simulated.
##   godot --headless --path receiver --script res://tests/cache_fetch_selftest.gd

const Receiver = preload("res://receiver.gd")
const SIZE := 64
const TIGHT := 96


## A texture already made for the previous picture needs no payload until it leaves and returns.
class Core extends RefCounted:
	var drawn: Array = []
	var picture: Array = []
	var supplied: Array = []
	var applied: Array = []
	var released := PackedStringArray()
	var upload_fallback := ""
	var refused_upload := ""
	var variants: Array = []
	var screened: Array = []
	var hint_selections: Dictionary = {}
	var fetch_refused: String = ""
	## Textures made before the apply that draws them.
	var uploaded: Array = []
	## Payloads whose staged copy an earlier apply took.
	var unstaged: Array = []
	var restaged: Array = []

	func stage(h: String, body: PackedByteArray) -> String:
		if unstaged.has(h):
			unstaged.erase(h)
			restaged.append(h)
		return "" if RsWire.sha256_hex(body) == h else "resource-hash-mismatch: wrong"

	func unstage(_h: String) -> void:
		pass

	func uploadable() -> String:
		var hashes: Array = needed()["hashes"]
		return ",".join(PackedStringArray(hashes)) if variants.is_empty() else ""

	func upload(h: String) -> bool:
		if unstaged.has(h):
			return false
		uploaded.append(h)
		return true

	func accept(_data: PackedByteArray, seq: int) -> Dictionary:
		return {"kind": "transaction", "record": {"meta": {"seq": seq}}}

	func needed() -> Dictionary:
		var hashes := picture.filter(func(h: String) -> bool: return not drawn.has(h))
		return {"hashes": hashes, "mesh_hashes": [], "shader_hashes": [], "rigid3d_meshes": [], "library": [],
			"ktx2_hashes": hashes if not variants.is_empty() else []}

	var transcodes := 0

	func pretranscode(h: String, body: PackedByteArray) -> bool:
		if not screened.has(h) or h != variants.back():
			transcodes += 1  # a made image is kept, a failed one is not
		if not screened.has(h):
			screened.append(h)
		return RsWire.sha256_hex(body) == h and h == variants.back()

	func refuse_variant(h: String) -> void:
		variants.erase(h)
		picture = [variants.front()] if not variants.is_empty() else []

	func check_fetch(h: String) -> String:
		return "inline-fetch-zero: refused" if h == fetch_refused else ""

	func hint_select(h: String) -> String:
		return JSON.stringify(hint_selections[h]) if hint_selections.has(h) else ""

	func provide(h: String, body: PackedByteArray) -> String:
		if RsWire.sha256_hex(body) != h:
			return "wrong payload"
		supplied.append(h)
		return ""

	func apply() -> Variant:
		if supplied != needed()["hashes"]:
			return "missing payload"
		supplied = []
		if upload_fallback != "":
			refused_upload = picture.front()
			picture = [upload_fallback]
			upload_fallback = ""
			variants.clear()
		else:
			drawn = picture.duplicate()
			applied.append(drawn)
		var resources := Receiver._empty_resources()
		for key: String in Receiver.BACKBUFFER_COUNTERS:
			resources[key] = 0
		return {"resources": resources, "mesh_resources": resources, "canvas_resources": resources,
			"material_resources": {}, "skipped_shaders": [], "mesh_uploads": [], "uploads": [],
			"unsupported_commands": [], "rs_calls": 0, "created": 0, "freed": 0, "reparented": 0,
			"commands_replayed": 0, "msdf_commands": 0, "mesh_commands": 0}

	func apply_timing() -> int:
		return 0

	func take_transcodes() -> String:
		return "[]"

	func take_refused_uploads() -> String:
		var out := refused_upload
		refused_upload = ""
		return out

	func take_released() -> PackedStringArray:
		var out := released
		released = PackedStringArray()
		return out

	func dynamic_sha256() -> String:
		return ""

	func counters() -> Dictionary:
		return {"rs_calls": 0, "created_rids": 0, "freed_by_apply": 0}

	func open(_viewport: RID, _canvas: RID, _options: String, _hsr: String) -> String:
		return ""

	func begin_session() -> void:
		drawn = []
		picture = []


class ApplyView extends "res://receiver.gd":
	var core := Core.new()

	func _init() -> void:
		_applier = RsRustApplier.new(RID(), RID())
		_applier._core = core
		_client = RsLiveClient.new()
		_credit_stage = "applied"

	func accept_picture(seq: int, hashes: Array) -> void:
		core.picture = hashes
		_applier.accept(PackedByteArray(), seq)

	func close() -> void:
		if _fetcher != null:
			_fetcher.cancel()
		_applier = null
		queue_free()


class Origin extends RefCounted:
	var server := TCPServer.new()
	var peers: Dictionary = {}
	var bodies: Dictionary = {}
	var gets: Dictionary = {}
	var first_bodies: Dictionary = {}
	var held_hash: String = ""
	var requests: Array[String] = []

	func poll() -> void:
		while server.is_connection_available():
			peers[server.take_connection()] = ""
		for peer: StreamPeerTCP in peers.keys():
			peer.poll()
			if peer.get_status() != StreamPeerTCP.STATUS_CONNECTED:
				peers.erase(peer)
				continue
			var count := peer.get_available_bytes()
			if count > 0:
				peers[peer] += peer.get_string(count)
			var request: String = peers[peer]
			if not request.contains("\r\n\r\n"):
				continue
			var h := request.get_slice(" ", 1).trim_prefix("/")
			if h == held_hash:
				continue
			gets[h] = gets.get(h, 0) + 1
			requests.append(h)
			var body: PackedByteArray = first_bodies.get(h, bodies[h]) if gets[h] == 1 else bodies[h]
			var response := "HTTP/1.1 200 OK\r\nContent-Type: application/octet-stream\r\nContent-Length: %d\r\n\r\n" % body.size()
			peer.put_data(response.to_ascii_buffer() + body)
			peers[peer] = ""


var _checks := 0
var _failed := 0
var _base: String
var _hashes: Dictionary = {}
var _bodies: Dictionary = {}
## Whether the cases use the live 2D path: files on a worker, checks and uploads by budget.
var background := false


func _check(label: String, ok: bool) -> void:
	_checks += 1
	if not ok:
		_failed += 1
		print("[cache-fetch-selftest] FAIL: " + label)


func _initialize() -> void:
	_run.call_deferred()


func _names(letters: String) -> Array:
	var out := []
	for letter: String in letters:
		out.append(_hashes[letter])
	return out


func _case(label: String, pictures: Array, counts: Array, memory: int, disk: int, warm := "", version := 0, fold := false) -> void:
	var origin := Origin.new()
	origin.bodies = _bodies
	_check(label + " listen", origin.server.listen(0, "127.0.0.1") == OK)
	var view := ApplyView.new()
	view._rigid3d_version = version
	view._granted_window = 2 if fold else 1
	view._fetcher = RsResourceFetcher.new("127.0.0.1", origin.server.get_local_port(), "/", 1000, 0)
	var path := _base.path_join(label)
	var seed := RsResourceCache.new()
	_check(label + " seed", seed.open(path, "fresh", "") == "")
	for h: String in _names(warm):
		var body: PackedByteArray = _bodies[h]
		_check(label + " warm", seed.add_fetched(h, body, "seed") == "")
	view._cache.background = background
	view._load_budget_us = 0  # one payload a step
	view._cache.memory_budget_bytes = memory
	view._cache.cache_budget_bytes = disk
	_check(label + " open", view._cache.open(path, "warm", "") == "")
	var expected := []
	var seq := 0
	for letters: String in pictures:
		seq += 1
		var hashes := _names(letters)
		view.accept_picture(seq, hashes)
		var meta := {"unsupported": []}
		view._begin_apply({"seq": seq, "frame": seq}, meta, Receiver._empty_resources())
		if fold and letters == "B":
			_check(label + " B pending", not view._pending_apply.is_empty())
			seq += 1
			hashes = _names("C")
			view.accept_picture(seq, hashes)
			view._waiting.append({"entry": {"seq": seq, "frame": seq}, "meta": meta})
		expected.append(hashes)
		var before := origin.gets.duplicate()
		var deadline := Time.get_ticks_msec() + 500
		for frame: int in range(2000):
			if view._pending_apply.is_empty() or Time.get_ticks_msec() >= deadline:
				break
			origin.poll()
			if background:
				view._poll_load()
			else:
				view._poll_fetches()
			if origin.gets.keys().any(func(h: String) -> bool: return origin.gets[h] - before.get(h, 0) > 1):
				break
			OS.delay_usec(50)
		_check(label + " applied %d, GETs %s" % [seq, origin.gets], view.core.applied == expected and view._pending_apply.is_empty())
		if not view._pending_apply.is_empty():
			break
		if background:
			_check(label + " uploaded ahead %d" % seq, hashes.all(func(h: String) -> bool: return view.core.uploaded.has(h)))
			_check(label + " files", view._cache.flush_files() == "")
		if seq == 1 and warm.length() > 1:
			_check(label + " only A after first apply", view._cache.cache_hashes() == _names("A") and view._cache.bytes() == SIZE)
	if warm == "AB":
		var quiet := true
		for frame: int in range(120):
			origin.poll()
			if not view._pending_apply.is_empty() or not view._http_misses().is_empty():
				quiet = false
				break
		_check(label + " no further misses", quiet)
	var actual := []
	for h: String in _names("ABC"):
		actual.append(origin.gets.get(h, 0))
	_check(label + " GETs %s expected %s" % [actual, counts], actual == counts)
	view.close()
	origin.server.stop()


func _variant(label: String, disk: int, fallback: bool) -> void:
	var view := ApplyView.new()
	var path := _base.path_join(label)
	var seed := RsResourceCache.new()
	_check(label + " seed", seed.open(path, "fresh", "") == "")
	var choices := []
	for value: int in range(2 if fallback else 1):
		var body := RsResourceCache.KTX2_IDENTIFIER_HEX.hex_decode()
		body.append(value)
		var h := RsWire.sha256_hex(body)
		choices.append(h)
		_check(label + " seed file", seed.add_fetched(h, body, "seed") == "")
	view._cache.memory_budget_bytes = 1
	view._cache.cache_budget_bytes = disk
	_check(label + " open", view._cache.open(path, "warm", "") == "")
	view.core.variants = choices.duplicate()
	view.accept_picture(1, [choices.front()])
	if background:
		view._cache.background = true
		view._fetcher = RsResourceFetcher.new("127.0.0.1", 9, "/", 1000, 0)
	view._begin_apply({"seq": 1, "frame": 1}, {"unsupported": []}, Receiver._empty_resources())
	for frame: int in range(2000):
		if view._pending_apply.is_empty():
			break
		view._poll_load()
		OS.delay_usec(50)
	_check(label + " screened each choice", view.core.screened == choices)
	_check(label + " transcoded each once", not background or view.core.transcodes == choices.size())
	_check(label + " refused only the bad choice", view._variant_fallbacks.size() == int(fallback))
	_check(label + " applied healthy file", view.core.applied == [[choices.back()]])
	view.close()


## The worker's files: complete after a flush, dropped by a close, read back checked.
func _files() -> void:
	background = true
	var path := _base.path_join("files")
	var cache := RsResourceCache.new()
	cache.background = true
	_check("files open", cache.open(path, "fresh", "") == "")
	for h: String in _names("ABC"):
		var body: PackedByteArray = _bodies[h]
		_check("files add", cache.add_fetched(h, body, "test") == "")
		_check("files known while written", cache.cache_has(h) and cache.has_in_memory(h))
	_check("files flush", cache.flush_files() == "" and cache.entries() == 3 and cache.bytes() == 3 * SIZE)
	_check("files on disk", cache.cache_hashes().size() == 3)
	cache.clear_memory()
	for h: String in _names("ABC"):
		_check("files read once", cache.read_ahead(h) and not cache.read_ahead(h) and cache.reading(h))
	for i: int in range(3):
		var before := cache.memory_entries()
		for wait: int in range(2000):
			_check("files collect", cache.collect_files(0) == "")
			if cache.memory_entries() > before:
				break
			OS.delay_usec(500)
		_check("files one payload a step", cache.memory_entries() == before + 1)
	cache.clear_memory()
	var bad: String = _names("A")[0]
	var file := FileAccess.open(path.path_join("sha256").path_join(bad + ".grt"), FileAccess.WRITE)
	file.store_string("not the payload")
	file.close()
	cache.read_ahead(bad)
	var error := ""
	for wait: int in range(2000):
		error = cache.collect_files(0)
		if error != "":
			break
		OS.delay_usec(500)
	_check("files refuse a changed file", error.begins_with("resource-hash-mismatch"))
	cache.close_files()
	# A directory that is gone: the error arrives with the write, as it does without a worker.
	cache.dir = _base.path_join("nowhere")
	var body: PackedByteArray = _bodies[bad]
	cache.add_fetched(bad, body, "test")
	_check("files report a failed write", cache.flush_files().begins_with("resource-unavailable: cannot write"))
	cache.close_files()
	background = false


func _prefetch_files() -> void:
	var path := _base.path_join("prefetch-files")
	var cache := RsResourceCache.new()
	cache.background = true
	_check("prefetch cache open", cache.open(path, "fresh", "") == "")
	var h: String = _names("A")[0]
	var body: PackedByteArray = _bodies[h]
	_check("queue verified prefetch", cache.add_prefetched(h, body))
	_check("prefetch is not exposed as demand write", not cache._writing.has(h) and not cache.has_in_memory(h))
	_check("prefetch flush", cache.flush_files() == "" and cache.cache_has(h) and cache.memory_entries() == 0 and cache.bytes() == body.size())
	var answers := cache.take_prefetch_results()
	_check("successful prefetch recorded", answers.size() == 1 and str(answers[0]["error"]) == "")

	h = _names("B")[0]
	cache.add_prefetched(h, body)
	_check("unchecked hash is never a cache hit", not cache.cache_has(h))
	_check("wrong hash is silent", cache.flush_files() == "" and not cache.cache_has(h))
	answers = cache.take_prefetch_results()
	_check("wrong hash is counted", answers.size() == 1 and str(answers[0]["error"]).begins_with("resource-hash-mismatch"))

	var base := path.path_join("sha256")
	var temp := base.path_join(".%s.tmp" % h)
	body = _bodies[h]
	var job := {"hash": h, "payload": body, "base": base, "prefetch": true, "measure": func(file_path: String) -> int:
		var f := FileAccess.open(file_path, FileAccess.WRITE)
		f.store_buffer(body.slice(0, 2))
		f.close()
		return FileAccess.get_size(file_path)}
	cache._writes.add(RsResourceCache._write_file, job)
	_check("short prefetch write leaves no file", cache.flush_files() == "" and not FileAccess.file_exists(temp) and not cache.cache_has(h))
	answers = cache.take_prefetch_results()
	_check("short write is counted", answers.size() == 1 and str(answers[0]["error"]) != "")
	cache.parameters_only = true
	var shader := RsShaderPayload.GRP1_MAGIC_HEX.hex_decode()
	var shader_hash := RsWire.sha256_hex(shader)
	cache.add_prefetched(shader_hash, shader)
	_check("hinted shader is silently refused", cache.flush_files() == "" and not FileAccess.file_exists(base.path_join(shader_hash + ".grp")))
	answers = cache.take_prefetch_results()
	_check("hinted shader refusal is counted", answers.size() == 1 and str(answers[0]["error"]) != "")
	cache.dir = _base.path_join("nowhere")
	cache.add_prefetched(h, body)
	_check("failed prefetch write is silent", cache.flush_files() == "" and not cache.cache_has(h))
	answers = cache.take_prefetch_results()
	_check("failed write is counted", answers.size() == 1 and str(answers[0]["error"]).begins_with("resource-unavailable"))
	cache.close_files()


## Loads that a newer state, a budget or a missing fetcher changes while they run.
func _loads() -> void:
	background = true
	var names := _names("ABC")
	var path := _base.path_join("loads")
	var seed := RsResourceCache.new()
	_check("loads seed", seed.open(path, "fresh", "") == "")
	for h: String in names:
		var body: PackedByteArray = _bodies[h]
		seed.add_fetched(h, body, "seed")

	# A read whose payload is released before it is taken in: not kept, and never an error.
	var cache := RsResourceCache.new()
	cache.background = true
	cache.cache_budget_bytes = TIGHT
	_check("loads open", cache.open(path, "warm", "") == "")
	for h: String in names:
		cache.read_ahead(h)
	cache._evict_disk_over_budget()
	_check("loads keep a file being read", cache.cache_hashes().size() == 3)
	var gone: String = names[0]
	cache.release(gone)
	cache._reads.flush()
	_check("loads collect", cache.collect_files(0) == "" and cache.collect_files(0) == "" and cache.collect_files(0) == "")
	_check("loads count what was kept", cache.read_hashes.size() == 2)
	_check("loads drop a released read", not cache.has_in_memory(gone) and cache.memory_entries() == 2)
	cache.close_files()

	# One failed write of several: the rest is accounted for.
	var failing := RsResourceCache.new()
	failing.background = true
	_check("loads fresh", failing.open(_base.path_join("failing"), "fresh", "") == "")
	DirAccess.make_dir_absolute(failing.dir.path_join("sha256").path_join(".%s.tmp" % names[0]))
	for h: String in names:
		var body: PackedByteArray = _bodies[h]
		failing.add_fetched(h, body, "test")
	_check("loads report the failed write", failing.flush_files().begins_with("resource-unavailable"))
	_check("loads count the others", failing.entries() == 2 and failing.bytes() == 2 * SIZE and failing.cache_hashes().size() == 2)
	failing.close_files()

	# No fetcher (inline delivery), files only: applied, counted per transaction, staged again when
	# an earlier apply took the staged copy.
	var view := ApplyView.new()
	view._cache.background = true
	view._load_budget_us = 0
	view._cache.stager = view._applier
	seed.open(path, "warm", "")
	for h: String in names:
		var body: PackedByteArray = _bodies[h]
		seed.add_fetched(h, body, "seed")
	_check("loads view open", view._cache.open(path, "warm", "") == "")
	view.core.unstaged = [names[1]]
	view.core.uploaded = []
	view.accept_picture(1, names)
	var entry: Dictionary = {"seq": 1, "frame": 1}
	view._begin_apply(entry, {"unsupported": []}, Receiver._empty_resources())
	var steps := 0
	while not view._pending_apply.is_empty() and steps < 2000:
		steps += 1
		view._poll_load()
		OS.delay_usec(100)
	_check("loads without a fetcher", view.core.applied == [names])
	_check("loads upload each", view.core.uploaded.size() == 3)
	var resources: Dictionary = entry.get("resources", {})
	var hits: int = resources.get("cache_hits", -1)
	_check("loads count cache hits (%d)" % hits, hits == 3)
	view.close()
	background = false


func _hint(view: ApplyView, hash: String, priority: int, cause: String = "integrator", size: int = SIZE) -> void:
	view.core.hint_selections[hash] = {"hash": hash, "encoding": "decoded", "bytes": size}
	view._receive_hint({"type": "resource_hint", "hash": hash, "priority": priority, "cause": cause})


func _prefetch_step(view: ApplyView, origin: Origin) -> void:
	origin.poll()
	view._collect_files(0)
	view._prefetch_idle(WebSocketPeer.STATE_OPEN)
	OS.delay_usec(100)


func _prefetch_case(label: String, budget: String) -> void:
	var previous := OS.get_environment("RS_RECEIVER_PREFETCH_BYTES")
	if budget == "":
		OS.unset_environment("RS_RECEIVER_PREFETCH_BYTES")
	else:
		OS.set_environment("RS_RECEIVER_PREFETCH_BYTES", budget)
	var origin := Origin.new()
	origin.bodies = _bodies
	_check(label + " listen", origin.server.listen(0, "127.0.0.1") == OK)
	var view := ApplyView.new()
	view._live = true
	view._session_seen = true
	_check(label + " config", view._parse_resource_env(true))
	if previous == "":
		OS.unset_environment("RS_RECEIVER_PREFETCH_BYTES")
	else:
		OS.set_environment("RS_RECEIVER_PREFETCH_BYTES", previous)
	view._cache.background = true
	view._cache.stager = view._applier
	_check(label + " cache", view._cache.open(_base.path_join("hint-" + label), "fresh", "") == "")
	view._fetcher = RsResourceFetcher.new("127.0.0.1", origin.server.get_local_port(), "/", 1000, 0)
	var a: String = _hashes["A"]
	var b: String = _hashes["B"]
	var c: String = _hashes["C"]
	_hint(view, a, 5)
	if label == "unhint":
		view._receive_hint({"type": "resource_unhint", "hash": a})
	elif label == "create":
		view._receive_hint({"type": "resource_unhint", "hash": a})
		_hint(view, a, 0, "create")
	elif label == "priority":
		_hint(view, b, 0)
		_hint(view, c, 0)
	elif label == "corrupt-joined":
		origin.first_bodies[a] = _bodies[b]
	elif label == "mismatch":
		view._receive_hint({"type": "resource_unhint", "hash": a})
		_hint(view, a, 0, "integrator", 0)
		_hint(view, b, 1)
	elif label == "refused":
		view.core.fetch_refused = a
	elif label == "deferred":
		view.core.hint_selections.erase(a)
	for i: int in 20:
		_prefetch_step(view, origin)
	_check(label + " waits for first picture", origin.gets.is_empty())
	view.accept_picture(1, [])
	view._begin_apply({"seq": 1, "frame": 1}, {"unsupported": []}, Receiver._empty_resources())
	_check(label + " first picture applied", view.core.applied == [[]])
	var seq: int = 2
	var applied: Array = [[]]
	if label == "deferred":
		_prefetch_step(view, origin)
		view.core.hint_selections[a] = {"hash": a, "encoding": "decoded", "bytes": SIZE}
		for i: int in 20:
			_prefetch_step(view, origin)
		_check("deferred selection waits for a transaction", origin.gets.is_empty() and not view._fetcher.background_running())
		view.accept_picture(seq, [])
		view._begin_apply({"seq": seq, "frame": seq}, {"unsupported": []}, Receiver._empty_resources())
		applied.append([])
		seq += 1
	if label == "corrupt-joined":
		# The origin has answered the speculative GET, but the fetcher has yet to read the body.
		for i: int in 2000:
			view._prefetch_idle(WebSocketPeer.STATE_OPEN)
			origin.poll()
			if origin.gets.has(a):
				break
			OS.delay_usec(100)
		_check(label + " speculative request in flight", RsWire.as_int(origin.gets.get(a, 0)) == 1 and view._fetcher.background_running())
	else:
		for i: int in 2000:
			_prefetch_step(view, origin)
			if view._prefetch_hints.is_empty() and not view._fetcher.background_running() and not view._prefetch_writing:
				break
		# Give a misqueued request a chance to reach the server even if no slot is reported.
		for i: int in 20:
			_prefetch_step(view, origin)
	var want: String = b if label == "priority" else a
	var prefetch_ok: bool = label in ["disk", "priority", "deferred"]
	if prefetch_ok:
		_check(label + " hinted file on disk before named", origin.requests == [want] and view._cache.cache_has(want) and not view._cache.has_in_memory(want))
		_check(label + " successful prefetch counted", RsWire.as_int(view._summary["prefetched_files"]) == 1 and RsWire.as_int(view._summary["prefetched_bytes"]) == SIZE)
	elif label == "mismatch":
		_check("size mismatch disables prefetch without storing", origin.requests == [a] and not view._cache.cache_has(a) and RsWire.as_int(view._summary["prefetch_failed"]) == 1)
	elif label != "corrupt-joined":
		_check(label + " no hint GET", origin.gets.is_empty())
	if prefetch_ok or label == "corrupt-joined":
		var picture: Array = [b, want] if label == "corrupt-joined" else [want]
		if label == "corrupt-joined":
			origin.held_hash = b
		view.accept_picture(seq, picture)
		view._begin_apply({"seq": seq, "frame": seq}, {"unsupported": []}, Receiver._empty_resources())
		if label == "corrupt-joined":
			for i: int in 2000:
				origin.poll()
				view._poll_load()
				if view._prefetch_reserved < 0:
					break
				OS.delay_usec(100)
			_check("joined body awaits verification before list done", view._prefetch_reserved < 0 and view._prefetch_log_pending and RsWire.as_int(view._summary["prefetch_failed"]) == 0)
			origin.held_hash = ""
		for i: int in 2000:
			if view._pending_apply.is_empty() or view._finished:
				break
			origin.poll()
			view._poll_load()
			OS.delay_usec(100)
		_check(label + " picture draws", view.core.applied == applied + [picture] and not view._finished)
		_check(label + " GET count", RsWire.as_int(origin.gets.get(want, 0)) == (1 if prefetch_ok else 2))
		_check(label + " counters", RsWire.as_int(view._summary["prefetched_needed"]) == 1 if prefetch_ok else RsWire.as_int(view._summary["prefetch_failed"]) == 1)
	view._cache.flush_files()
	view.close()
	origin.server.stop()


func _run() -> void:
	var problem := RsRustApplier.load_core(RsRustApplier.DEFAULT_EXTENSION)
	if problem != "":
		print("[cache-fetch-selftest] FAIL: " + problem)
		quit(1)
		return
	_base = ProjectSettings.globalize_path("res://../../.local/cache-fetch-%d" % OS.get_process_id())
	for letter: String in "ABC":
		var body := letter.repeat(SIZE).to_ascii_buffer()
		var h := RsWire.sha256_hex(body)
		_hashes[letter] = h
		_bodies[h] = body
	_files()
	_prefetch_files()
	for test: Array in [["disk", str(SIZE)], ["unset", ""], ["budget", str(SIZE - 1)], ["unhint", str(SIZE)],
		["create", str(SIZE)], ["priority", str(SIZE)], ["refused", str(SIZE)], ["deferred", str(SIZE)], ["mismatch", str(2 * SIZE)], ["corrupt-joined", str(SIZE)]]:
		_prefetch_case(str(test[0]), str(test[1]))
	_loads()
	_cases()
	background = true
	_remove(_base)
	_cases()
	_remove(_base)
	print("[cache-fetch-selftest] %d checks, %d failed" % [_checks, _failed])
	quit(0 if _failed == 0 else 1)


func _cases() -> void:
	for version: int in [0] if background else [0, 1]:
		_case("one-%d" % version, ["A"], [1, 0, 0], 1, 1, "", version)
		_case("pair-%d" % version, ["AB"], [1, 1, 0], TIGHT, TIGHT, "", version)
	_case("add", ["A", "AB"], [1, 1, 0], TIGHT, TIGHT)
	_case("warm-pair", ["A", "AB"], [0, 1, 0], TIGHT, TIGHT, "AB")
	_case("warm-three", ["A", "B", "C", "A"], [1, 1, 1], TIGHT, TIGHT, "ABC")
	_case("warm-B", ["A", "AB"], [1, 1, 0], TIGHT, TIGHT, "B")
	_case("fold", ["A", "B"], [1, 1, 1], TIGHT, TIGHT, "", 0, true)
	_case("alternate", ["A", "B", "A", "B", "A", "B", "A", "B", "A", "B"], [1, 1, 0], TIGHT, TIGHT)
	_case("unlimited", ["AB"], [1, 1, 0], -1, 0)
	_case("disk", ["AB"], [1, 1, 0], -1, TIGHT)
	_case("memory", ["AB"], [1, 1, 0], TIGHT, 0)
	_variant("uastc", 1, false)
	_variant("uastc-memory", 0, false)
	_variant("uastc-next", 1, true)


static func _remove(path: String) -> void:
	for name: String in DirAccess.get_directories_at(path):
		_remove(path.path_join(name))
	for name: String in DirAccess.get_files_at(path):
		DirAccess.remove_absolute(path.path_join(name))
	DirAccess.remove_absolute(path)
