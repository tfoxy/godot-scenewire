class_name RsResourceCache
extends RefCounted
## The receiver's payload sources:
## an in-memory map of verified payloads (inline resource records and every payload this process
## already obtained), the content-addressed cache directory RS_RECEIVER_CACHE_DIR
## (`sha256/<hash>.grt`), and, in file mode, the capture's store directory RS_RECEIVER_STORE_DIR
## as the origin for `fetch: "directory"` (reading from it counts as a fetch). In live mode the
## origin is HTTP (G2c2): RsResourceFetcher gets the bytes, add_fetched() verifies, decodes and
## caches them exactly as the directory branch of obtain() does.
##
## Every payload is verified against its name (SHA-256) and decoded before it is used and before
## it is written to the cache: by the Rust core as it arrives (`stager`, G7o3), else by its hash
## here and its decode in the core's frame. Memory keeps each payload's raw bytes (raw()); the
## core decodes them (G7gd removed the GDScript payload decoders). A payload this process
## obtained once is never read again from the cache or the origin. Fetched payloads are written to
## the cache with a temporary file and a rename; inline ones are not (the cache holds exactly what
## was fetched). Nothing here touches the RenderingServer.
##
## Errors are render-stream "<code>: <detail>" strings with the gate 2 replay-failure codes:
## resource-unavailable, resource-hash-mismatch, resource-invalid, cache-not-fresh.
##
## rigid3d version 3 keeps its world meshes, render-stream-mesh3d/1 (GRG1) payloads, as
## `sha256/<hash>.grg` (`mesh3d`); its world textures are ordinary `.grt` payloads.
##
## Since G5e (render-stream.md "Mesh payload") the same cache holds render-stream-mesh/1 (GRM1)
## surface payloads: their files are `sha256/<hash>.grm` (here and in the store) and the callers
## say which kind a hash is (`mesh`).
##
## Since G55d (render-stream.md "Shader payload") it also holds
## render-stream-shader/1 (GRP1) code payloads: `sha256/<hash>.grp`, the callers say a hash is a
## shader (`shader`).
## `library_dir` (RS_RECEIVER_SHADER_LIBRARY, D4) is the operator-local library a `withheld`
## shader's code comes from: library_code() reads `<library>/sha256/<hash>.grp`, verifies it
## against its name and decodes it. A library read is never a fetch and never written to the cache.
##
## Since both layers evict least-recently-used
## payloads once they grow past a byte budget (`memory_budget_bytes`, `cache_budget_bytes`; both
## default to unlimited -- off -- so every caller that never sets one keeps today's behaviour;
## receiver.gd's RS_RECEIVER_MEMORY_BUDGET_BYTES/_CACHE_BUDGET_BYTES are how a leg turns one on).
## "Least recently used" is one
## shared in-process counter (`_access_counter`), bumped on every touch of either layer, so a
## warm disk cache's files are seeded from their mtimes (oldest first) before the first touch and
## stay ordered consistently with everything touched at runtime after. Eviction never drops a
## payload needed for the last apply or the newest incoming picture. These two sets can exceed
## both budgets until the incoming picture replaces the drawn one. Each new set of incoming
## needs replaces the previous one, even when several pictures fold into a single apply.
## Disk eviction runs after each write and each successful picture apply. While fetches are
## pending the directory may stay over budget until apply. When payloads do not fit together,
## those evicted from both caches are fetched again each time they return.
## `no_evict` (RS_RECEIVER_SABOTAGE=no-evict)
## disables both budgets so a soak's residency-bounded check can fail on purpose.
## A rigid3d version 3 receiver also holds (hold()) every hash its incoming and drawn pictures
## name, until the retention rule releases it: neither budget evicts those, so both budgets may
## be exceeded by exactly these payloads.
## Inline payloads the core forbids fetching are also protected from memory eviction, including
## newly carried records that arrive before the next needed set. These pins can exceed the budget.
## `evictions_memory`, `evictions_disk` and `refetch_after_evict` count what happened.

const CACHE_SUBDIR: String = "sha256"
## render-stream-mesh/1's GRM1 magic (render-stream.md "Mesh payload").
const GRM1_MAGIC_HEX: String = "47524d310d0a1a0a"
## render-stream-mesh3d/1's GRG1 magic (render-stream.md "3D mesh payload").
const GRG1_MAGIC_HEX: String = "475247310d0a1a0a"

var dir: String = ""
var mode: String = "fresh"
var store_dir: String = ""
## The core still validates inline records. Keep their code out of playback storage.
var parameters_only: bool = false:
	set(value):
		if value and not parameters_only:
			for hash: String in _memory.keys():
				if is_shader_payload(raw(hash)):
					if stager != null:
						stager.unstage(hash)
					release(hash)
		parameters_only = value
## RS_RECEIVER_SHADER_LIBRARY (G55d): the operator-local GRP1 library for `withheld` shaders.
var library_dir: String = ""
## RS_RECEIVER_SABOTAGE=ignore-cache: a cache hit is fetched from the origin anyway.
var ignore_cache: bool = false
## RS_RECEIVER_MEMORY_BUDGET_BYTES (G6s): evict in-memory payloads past this many bytes; negative
## (the default) is unlimited -- off. RS_RECEIVER_CACHE_BUDGET_BYTES (disk, default 0 = unlimited,
## also off): evict `.grt`/`.grm`/`.grp` files in `dir` past this many bytes. Neither ever evicts
## a hash in the needed set.
var memory_budget_bytes: int = -1
var cache_budget_bytes: int = 0
## RS_RECEIVER_SABOTAGE=no-evict (G6s): both budgets above are ignored.
var no_evict: bool = false
## G7o3 (D31): the Rust applier (RsRustApplier) whose core verifies and decodes each payload as
## it arrives (`stage`); the frame's provide then moves it into the apply without hashing it
## again. Every arrival path stages (add_inline, add_fetched, obtain()'s cache and store reads),
## every refusal is reported as resource-hash-mismatch or resource-invalid with this cache's own
## origin wording, and every eviction from memory (and clear_memory()) unstages, so the core holds
## at most what memory holds. Null (RS_RECEIVER_SABOTAGE=verify-in-frame, or no applier yet): only
## the SHA-256 is checked here, and the core verifies and decodes inside the frame.
var stager: RsRustApplier = null
## The shared core's fetch predicate also defines which inline payloads cannot be evicted.
## Independent of stager so verify-in-frame still honours protocol retention.
var retention_core: RsRustApplier = null
## G7o3: the time spent verifying payloads on arrival (stage, or the SHA-256 check), since the
## last take_verify_us(): receiver.gd's payload_verify_us, outside decode_us and apply_us.
var _verify_us: int = 0
var entries_before: int = 0
## G6s counters (Q5 "Resource budgets"): how many LRU evictions each layer made, and how many
## obtain() calls had to re-fetch from the origin a hash this process had and evicted before.
var evictions_memory: int = 0
var evictions_disk: int = 0
var refetch_after_evict: int = 0
## hash -> {ok: true, raw: the verified payload's bytes}.
var _memory: Dictionary[String, Dictionary] = {}
## hash -> the raw payload length, for the same entries.
var _lengths: Dictionary[String, int] = {}
## hash -> the access counter's value the last time this hash was added to or read from memory
## (G6s LRU). Entries are removed from both this and _memory/_lengths together. P3-SP: a touch
## erases and re-inserts the key, so the dictionary's own (insertion) order is the LRU order and
## eviction walks it from the front instead of sorting every entry.
var _memory_order: Dictionary[String, int] = {}
## P3-SP: the running sum of _lengths (memory_bytes()), kept on every add and eviction instead of
## summed over every entry on each add.
var _memory_total: int = 0
## hash -> the same, for the disk cache's files. Seeded from mtime for a warm cache's existing
## files (open()), updated on every write and cache-hit read.
var _disk_order: Dictionary[String, int] = {}
## Free hashes the last scan could not remove. Retry on a write or another hash becoming free.
var _disk_blocked: Dictionary[String, bool] = {}
## Payload-file totals, seeded at open and maintained on successful writes and deletions.
## The cache directory is owned by this instance while open.
var _disk_entries: int = 0
var _disk_bytes: int = 0
var _access_counter: int = 0
## Writes and reads of cache files run on a worker thread, and collect_files() accounts for them.
## Off, every file operation finishes inside the call that asks for it.
var background: bool = false
var _writes := RsDiskQueue.new()
var _prefetch_results: Array[Dictionary] = []
var _reads := RsDiskQueue.new()
## Payloads whose file is not known to be written yet: hash -> bytes.
var _writing: Dictionary[String, PackedByteArray] = {}
## Hashes being read: hash -> path.
var _reading: Dictionary[String, String] = {}
var _counted: Dictionary[String, bool] = {}
## This transaction's needed set (set_needed()): hashes eviction must not
## touch. Replaced, never accumulated, on every call.
var _needed: Dictionary[String, bool] = {}
## The newest accepted picture's needs until set_needed() takes over. Empty without budgets.
var _incoming: Dictionary[String, bool] = {}
## rigid3d version 3 only (hold()): hashes neither budget evicts until release(). Empty in every
## other receiver.
var _held: Dictionary[String, bool] = {}
## Every hash ever evicted from memory or disk, so a later re-fetch from the origin can be
## counted as a refetch_after_evict (not just an ordinary first-time fetch).
var _ever_evicted: Dictionary[String, bool] = {}
## Opens the cache directory. `cache_mode` is fresh (the directory must be absent or empty; it is
## created) or warm (it must exist). Returns "" or an error string (cache-not-fresh,
## resource-unavailable for a warm cache that is missing).
func open(cache_dir: String, cache_mode: String, origin_dir: String) -> String:
	_disk_blocked.clear()
	dir = cache_dir
	mode = cache_mode
	store_dir = origin_dir
	if dir == "":
		return ""
	if mode == "fresh":
		if DirAccess.dir_exists_absolute(dir) and _has_any_entry(dir):
			return RsWire.err("cache-not-fresh", "RS_RECEIVER_CACHE_DIR %s is not empty (mode fresh)" % dir)
	elif not DirAccess.dir_exists_absolute(dir):
		return RsWire.err("cache-not-fresh", "RS_RECEIVER_CACHE_DIR %s does not exist (mode warm)" % dir)
	var made: Error = DirAccess.make_dir_recursive_absolute(dir.path_join(CACHE_SUBDIR))
	if made != OK:
		return RsWire.err("resource-unavailable", "cannot create %s: %s" % [dir.path_join(CACHE_SUBDIR), error_string(made)])
	_seed_disk_order_from_mtime()
	entries_before = entries()
	return ""


## G6s: a warm cache's existing files start LRU-ordered by mtime (oldest first), continuing the
## same counter runtime touches use, so the two orderings never collide on scale. A fresh cache
## has no files yet, so this is a no-op for it.
func _seed_disk_order_from_mtime() -> void:
	_disk_entries = 0
	_disk_bytes = 0
	_disk_order.clear()
	if dir == "":
		return
	var base: String = dir.path_join(CACHE_SUBDIR)
	var by_mtime: Array[Dictionary] = []
	for file_name: String in DirAccess.get_files_at(base):
		if _is_payload_file(file_name):
			_disk_entries += 1
			_disk_bytes += _file_bytes(base.path_join(file_name))
			by_mtime.append({"hash": file_name.get_basename(), "mtime": FileAccess.get_modified_time(base.path_join(file_name))})
	by_mtime.sort_custom(func(a: Dictionary, b: Dictionary) -> bool: return a["mtime"] < b["mtime"])
	for entry: Dictionary in by_mtime:
		_disk_order[entry["hash"]] = _access_counter
		_access_counter += 1


static func _has_any_entry(path: String) -> bool:
	var listing: DirAccess = DirAccess.open(path)
	if listing == null:
		return false
	listing.include_hidden = true
	return listing.get_files().size() > 0 or listing.get_directories().size() > 0


## The number of payload files (.grt/.grm/.grg/.grp/.ktx2). Constant time; no filesystem I/O.
func entries() -> int:
	return _disk_entries


## The payload files' total byte length. Constant time; no filesystem I/O.
func bytes() -> int:
	return _disk_bytes


## Stat known payload paths without opening them, for seeding, replacement and eviction accounting.
## A failed stat contributes zero bytes; per-frame accessors never inspect the filesystem.
static func _file_bytes(path: String) -> int:
	return maxi(FileAccess.get_size(path), 0)


## Measure the closed staging file, so disk counters reflect even a short buffered write.
func _staged_bytes(path: String) -> int:
	return FileAccess.get_size(path)


static func _is_payload_file(file_name: String) -> bool:
	return file_name.ends_with(".grt") or file_name.ends_with(".grm") or file_name.ends_with(".grg") \
			or file_name.ends_with(".grp") or file_name.ends_with(".ktx2")


## G6s: the number of payloads held in memory, and their total decoded-source byte length
## (`_lengths`, the same figure obtain()/add_fetched()/add_inline() size the memory budget by).
func memory_entries() -> int:
	return _memory.size()


func memory_bytes() -> int:
	return _memory_total


## Protect the newest picture during variant screening and HTTP fetches, before set_needed().
func set_incoming(hashes: Array) -> void:
	_incoming.clear()
	if memory_budget_bytes < 0 and cache_budget_bytes <= 0:
		return
	for value: Variant in hashes:
		_incoming[value] = true


func _protected(hash: String) -> bool:
	return _needed.has(hash) or _incoming.has(hash) or _held.has(hash) or _reading.has(hash)


## Protect every hash returned by RsRustApplier.needed() from eviction by obtain()
## for the rest of this transaction.
## Callers (receiver.gd's _obtain_needed) set this once per transaction, before making any of
## those hashes available, so eviction pressure from adding one never drops another this same
## transaction still needs. Replaces the previous set; it is not a lifetime accumulation.
func set_needed(hashes: Array) -> void:
	_incoming.clear()
	_needed.clear()
	for value: Variant in hashes:
		_needed[value] = true


## rigid3d version 3: adds `hashes` to those neither budget evicts. The receiver calls it with
## what a picture needs before the first of those payloads is inserted; release() and
## clear_held() let them go.
func hold(hashes: Array) -> void:
	for value: Variant in hashes:
		_held[value] = true


## A new session drops incoming needs and any version 3 holds.
func clear_held() -> void:
	_incoming.clear()
	_held.clear()


## G6s LRU bookkeeping: bumps the shared counter and records `hash`'s new position in `order`.
func _touch(order: Dictionary, hash: String) -> void:
	order.erase(hash)
	order[hash] = _access_counter
	_access_counter += 1


## Keeps a verified payload in memory (replacing any copy), touches it and evicts over budget.
func _keep(hash: String, payload: PackedByteArray) -> void:
	var previous: int = _lengths[hash] if _lengths.has(hash) else 0
	_memory_total += payload.size() - previous
	_memory[hash] = _kept(payload)
	_lengths[hash] = payload.size()
	_touch(_memory_order, hash)
	_evict_memory_over_budget()


## G6s: evicts least-recently-used, non-needed entries from `_memory` until its total `_lengths`
## bytes are at or under `memory_budget_bytes` (never touched when no_evict is set, or the budget
## is negative -- unlimited). Called after every add to `_memory`.
func _evict_memory_over_budget() -> void:
	if no_evict or memory_budget_bytes < 0 or _memory_total <= memory_budget_bytes:
		return
	# Least recently used first: _memory_order's insertion order (P3-SP), needed hashes skipped.
	var victims: Array[String] = []
	var total: int = _memory_total
	for hash: String in _memory_order:
		if total <= memory_budget_bytes:
			break
		if _protected(hash) or _must_retain_inline(hash) or not _lengths.has(hash):
			continue
		victims.append(hash)
		total -= _lengths[hash]
	for hash: String in victims:
		_memory_total -= _lengths[hash]
		_memory.erase(hash)
		_lengths.erase(hash)
		_memory_order.erase(hash)
		_ever_evicted[hash] = true
		evictions_memory += 1
		if stager != null:
			stager.unstage(hash)


## Keep payloads the core says cannot be fetched under the session's delivery policy.
## release() drops them when they leave the protocol's retention set.
func _must_retain_inline(hash: String) -> bool:
	return retention_core != null and retention_core.check_fetch(hash) != ""


## A completed picture may have freed files without writing anything. Avoid directory I/O
## unless the maintained totals and the last scan leave a candidate for eviction.
func evict_after_apply() -> void:
	if no_evict or dir == "" or cache_budget_bytes <= 0 or _disk_bytes <= cache_budget_bytes:
		return
	for hash: String in _disk_order:
		if not _protected(hash) and not _disk_blocked.has(hash):
			_evict_disk_over_budget()
			return


## Every write with a disk budget scans, even when the last scan found nothing it could remove.
func _evict_disk_over_budget() -> void:
	if no_evict or dir == "" or cache_budget_bytes <= 0:
		return
	_disk_blocked.clear()
	_disk_entries = 0
	_disk_bytes = 0
	var base: String = dir.path_join(CACHE_SUBDIR)
	var sized: Array[Dictionary] = []
	for file_name: String in DirAccess.get_files_at(base):
		if not _is_payload_file(file_name):
			continue
		var path := base.path_join(file_name)
		var file_bytes := _file_bytes(path)
		_disk_entries += 1
		_disk_bytes += file_bytes
		var file := FileAccess.open(path, FileAccess.READ)
		if file == null:
			continue  # Unreadable files still count, but are never removed.
		file.close()
		sized.append({"hash": file_name.get_basename(), "name": file_name, "bytes": file_bytes})
	if _disk_bytes <= cache_budget_bytes:
		return
	sized.sort_custom(func(a: Dictionary, b: Dictionary) -> bool: return _disk_order.get(a["hash"], 0) < _disk_order.get(b["hash"], 0))
	for entry: Dictionary in sized:
		if _disk_bytes <= cache_budget_bytes:
			return
		var hash: String = entry["hash"]
		if _protected(hash):
			continue
		var victim_name: String = entry["name"]
		if DirAccess.remove_absolute(base.path_join(victim_name)) != OK:
			continue
		_disk_entries -= 1
		_disk_bytes -= RsWire.as_int(entry["bytes"])
		_disk_order.erase(hash)
		_ever_evicted[hash] = true
		evictions_disk += 1
	if _disk_bytes > cache_budget_bytes:
		# Include missing files still in the access order along with unreadable or failed ones.
		for hash: String in _disk_order:
			if not _protected(hash):
				_disk_blocked[hash] = true


## Whether a verified payload for `hash` is in memory already.
func has_in_memory(hash: String) -> bool:
	return _memory.has(hash)


## Records an inline resource record's payload (its SHA-256 already checked by the core's accept).
## Returns "" or a resource-invalid error. An inline record may also carry a render-stream-mesh/1
## (GRM1) payload (since G5d) or GRP1 shader code (since G55d).
func add_inline(hash: String, payload: PackedByteArray) -> String:
	if parameters_only and is_shader_payload(payload):
		return ""
	var decoded: Dictionary = _verified(hash, payload, "inline payload %s" % hash, false)
	if not decoded["ok"]:
		return decoded["error"]
	_keep(hash, payload)
	return ""


## True when `payload` starts with the GRM1 magic (a mesh surface).
static func is_mesh_payload(payload: PackedByteArray) -> bool:
	return payload.size() >= 8 and payload.slice(0, 8).hex_encode() == GRM1_MAGIC_HEX


## True when `payload` starts with the GRP1 magic (shader code, G55d).
static func is_shader_payload(payload: PackedByteArray) -> bool:
	return payload.size() >= 8 and payload.slice(0, 8).hex_encode() == RsShaderPayload.GRP1_MAGIC_HEX


## G8ku (render-stream.md "Texture payload"): a `uastc`/`etc1s` variant's KTX2 file, by its
## 12-byte identifier.
const KTX2_IDENTIFIER_HEX: String = "ab4b5458203230bb0d0a1a0a"


static func is_ktx2_payload(payload: PackedByteArray) -> bool:
	return payload.size() >= 12 and payload.slice(0, 12).hex_encode() == KTX2_IDENTIFIER_HEX


## True when `payload` starts with the GRG1 magic (a rigid3d version 3 world mesh).
static func is_mesh3d_payload(payload: PackedByteArray) -> bool:
	return payload.size() >= 8 and payload.slice(0, 8).hex_encode() == GRG1_MAGIC_HEX


## A payload's kind by its magic: "mesh" (GRM1), "mesh3d" (GRG1), "shader" (GRP1) or "texture".
static func payload_kind(payload: PackedByteArray) -> String:
	if is_mesh_payload(payload):
		return "mesh"
	if is_mesh3d_payload(payload):
		return "mesh3d"
	if is_shader_payload(payload):
		return "shader"
	return "texture"


## The file name a payload has in a cache or store directory: `<hash>.grm` for a mesh surface,
## `<hash>.grp` for shader code (G55d), `<hash>.ktx2` for a KTX2 variant (G8ku), `<hash>.grg` for a
## rigid3d world mesh, `<hash>.grt` for a texture.
static func file_name(hash: String, mesh: bool, shader: bool = false, ktx2: bool = false, mesh3d: bool = false) -> String:
	if mesh3d:
		return hash + ".grg"
	if shader:
		return hash + ".grp"
	if ktx2:
		return hash + ".ktx2"
	return hash + (".grm" if mesh else ".grt")


## Whether the cache directory holds a file for `hash` (a hit for obtain(), unless ignore_cache).
## `mesh`: the hash names a mesh surface (G5e); `shader`: GRP1 shader code (G55d).
func cache_has(hash: String, mesh: bool = false, shader: bool = false, ktx2: bool = false, mesh3d: bool = false) -> bool:
	if parameters_only and shader:
		return false
	if _writing.has(hash):
		return true
	return dir != "" and FileAccess.file_exists(dir.path_join(CACHE_SUBDIR).path_join(file_name(hash, mesh, shader, ktx2, mesh3d)))


## A `withheld` shader's code from the operator-local library:
## `<library_dir>/sha256/<hash>.grp`, verified against its name and decoded. Returns {ok: bool,
## code: String, detail: String ("" when ok)}. Never an error of the replay: a shader whose code
## is not in the library is skipped and recorded `shader-withheld` by the caller.
func library_code(hash: String) -> Dictionary:
	if parameters_only:
		return {"ok": false, "code": "", "detail": "parametersOnly"}
	if library_dir == "":
		return {"ok": false, "code": "", "detail": "RS_RECEIVER_SHADER_LIBRARY is unset"}
	var path: String = library_dir.path_join(CACHE_SUBDIR).path_join(file_name(hash, false, true))
	if not FileAccess.file_exists(path):
		return {"ok": false, "code": "", "detail": "the library has no %s" % path}
	var bytes: PackedByteArray = FileAccess.get_file_as_bytes(path)
	if RsWire.sha256_hex(bytes) != hash:
		return {"ok": false, "code": "", "detail": "%s does not hash to its name" % path}
	var decoded_payload: Dictionary = RsShaderPayload.decode(bytes)
	if not decoded_payload["ok"]:
		return {"ok": false, "code": "", "detail": "%s: %s" % [path, decoded_payload["detail"]]}
	var code: String = decoded_payload["code"]
	return {"ok": true, "code": code, "detail": ""}


## The hashes held in memory, sorted (G6l: live.reconnect's record of what survives).
func memory_hashes() -> Array[String]:
	var out: Array[String] = []
	for hash: String in _memory:
		out.append(hash)
	out.sort()
	return out


## The hashes the cache directory holds a payload file for, sorted (G6l).
func cache_hashes() -> Array[String]:
	var out: Array[String] = []
	if dir == "":
		return out
	for file_name: String in DirAccess.get_files_at(dir.path_join(CACHE_SUBDIR)):
		if _is_payload_file(file_name):
			out.append(file_name.get_basename())
	out.sort()
	return out


## When `hash` leaves the retention set, the core drops its staged copy and this forgets its
## bytes (RsRustApplier.take_released()). The disk cache still serves returning out-of-band hashes.
## Returning inline-sized hashes arrive inline again. Nothing per hash is remembered, so memory is
## bounded by H for as long as the stream runs. `released`/`released_bytes` count the drops.
var released: int = 0
var released_bytes: int = 0


func release(hash: String) -> void:
	_held.erase(hash)
	# A read still under way has no taker: kept, nothing would release it again.
	_reading.erase(hash)
	if not _memory.has(hash):
		return
	_memory_total -= _lengths[hash]
	released_bytes += _lengths[hash]
	_memory.erase(hash)
	_lengths.erase(hash)
	_memory_order.erase(hash)
	released += 1


## A new session's limit: what is larger leaves memory, and a later need for it is fetched under it.
func drop_larger(max_bytes: int) -> void:
	for hash: String in _lengths.keys():
		if _lengths[hash] > max_bytes:
			release(hash)
			if stager != null:
				stager.unstage(hash)


## Forgets every payload held in memory (a live reconnect: the new session's payloads come from
## the stream's inline records, the cache directory or a fetch, never from the old session).
func clear_memory() -> void:
	drop_reads()
	if stager != null:
		for hash: String in _memory:
			stager.unstage(hash)
	_memory.clear()
	_lengths.clear()
	_memory_order.clear()
	_memory_total = 0


## A payload fetched over HTTP (G2c2, RsResourceFetcher): verified against its name, decoded,
## written to the cache, kept in memory -- obtain()'s directory branch, with the bytes already in
## hand. Returns "" or the error (resource-hash-mismatch, resource-invalid, resource-unavailable).
func add_fetched(hash: String, payload: PackedByteArray, origin: String) -> String:
	var fetched_decoded: Dictionary = _verified(hash, payload, origin, true)
	if not fetched_decoded["ok"]:
		return fetched_decoded["error"]
	if dir != "" and background:
		_writing[hash] = payload
		_writes.add(_write_file, {"hash": hash, "base": dir.path_join(CACHE_SUBDIR), "payload": payload})
	elif dir != "":
		var write_error: String = _write_cache(hash, payload)
		if write_error != "":
			return write_error
		_touch(_disk_order, hash)
		_evict_disk_over_budget()
	if _ever_evicted.has(hash):
		refetch_after_evict += 1
	_keep(hash, payload)
	return ""


## Store a speculative body on the same write worker. It must never become available
## via _writing or memory: only the verified, completely written file is a cache hit.
func add_prefetched(hash: String, payload: PackedByteArray) -> bool:
	if dir == "" or ignore_cache or not background:
		return false
	_writes.add(_write_file, {"hash": hash, "base": dir.path_join(CACHE_SUBDIR), "payload": payload, "prefetch": true})
	return true


func take_prefetch_results() -> Array[Dictionary]:
	var answers: Array[Dictionary] = _prefetch_results
	_prefetch_results = []
	return answers


## `background` only: starts reading a file that cache_has() found. collect_files() keeps the
## payload, and names it in read_hashes when `counted`. False when that file is being read already,
## or there is nothing to read.
func read_ahead(hash: String, mesh: bool = false, shader: bool = false, ktx2: bool = false, mesh3d: bool = false, counted: bool = true) -> bool:
	if _reading.has(hash) or _memory.has(hash):
		return false
	var path: String = dir.path_join(CACHE_SUBDIR).path_join(file_name(hash, mesh, shader, ktx2, mesh3d))
	_reading[hash] = path
	if counted:
		_counted[hash] = true
	else:
		_counted.erase(hash)
	if _writing.has(hash):
		_read_done.append({"hash": hash, "bytes": _writing[hash]})
		return true
	_reads.add(_read_file, {"hash": hash, "path": path})
	return true


## Read, and waiting for collect_files() to check them.
var _read_done: Array[Dictionary] = []
## Whether the last collect_files() checked a payload.
var collected: bool = false
## The payloads read from the directory and kept, until the caller has counted them.
var read_hashes: Array[String] = []


func reading(hash: String) -> bool:
	return _reading.has(hash)


## Takes in what the worker finished: accounts for written files, then checks and keeps read
## payloads until `deadline_us` has passed; with `force` at least one, which `collected` tells.
## Returns "" or the first error, worded as the same operation without a worker words it.
func collect_files(deadline_us: int, force: bool = true) -> String:
	var wrote: bool = false
	var write_error: String = ""
	collected = false
	for answer: Dictionary in _writes.take():
		var hash: String = answer["hash"]
		var error: String = answer["error"]
		if answer.get("prefetch", false):
			_prefetch_results.append(answer)
			if error != "":
				continue
		else:
			_writing.erase(hash)
			if error != "":
				# The others are in the directory all the same.
				write_error = error if write_error == "" else write_error
				continue
		wrote = true
		_disk_entries += RsWire.as_int(answer["entries"])
		_disk_bytes += RsWire.as_int(answer["bytes"])
		_touch(_disk_order, hash)
	if wrote:
		_evict_disk_over_budget()
	if write_error != "":
		return write_error
	_read_done.append_array(_reads.take())
	while not _read_done.is_empty():
		var answer: Dictionary = _read_done[0]
		var hash: String = answer["hash"]
		if not _reading.has(hash):
			_read_done.pop_front()
			continue
		if Time.get_ticks_usec() >= deadline_us and (collected or not force):
			break
		_read_done.pop_front()
		var path: String = _reading[hash]
		_reading.erase(hash)
		collected = true
		if not _memory.has(hash):
			var bytes: PackedByteArray = answer["bytes"]
			var decoded: Dictionary = _verified(hash, bytes, "cached %s" % path, true, "cached %s does not hash to its name" % path)
			if not decoded["ok"]:
				return decoded["error"]
			_touch(_disk_order, hash)
			_keep(hash, bytes)
			if _counted.has(hash):
				read_hashes.append(hash)
	return ""


## Waits for the writes, so that the directory holds every payload kept so far.
func flush_files() -> String:
	_writes.flush()
	return collect_files(0)


## Ends the worker's use of the directory. Payloads not written yet are fetched again next time.
func close_files() -> void:
	_writes.close()
	_writes.take()
	_prefetch_results.clear()
	_writing.clear()
	drop_reads()


## Forgets every read under way: a new connection names what it needs again.
func drop_reads() -> void:
	_reads.close()
	_reads.take()
	_reading.clear()
	_counted.clear()
	_read_done.clear()
	read_hashes.clear()


static func _read_file(job: Dictionary) -> Dictionary:
	var path: String = job["path"]
	return {"hash": job["hash"], "bytes": FileAccess.get_file_as_bytes(path)}


## A payload as it arrives, checked before anything keeps it: against its name (`check_hash`;
## an inline record's was checked by the core's accept already) and by decoding it. With a stager
## (G7o3) the Rust core does both and stages it; without one only the name is checked here and the
## core decodes it in the frame. Returns {ok: true}, or {ok: false, mismatch: bool, error}:
## resource-hash-mismatch ("<origin> (<n> bytes) does not hash to its name", or
## `mismatch_detail`), resource-invalid ("<origin>: <decoder detail>").
func _verified(hash: String, payload: PackedByteArray, origin: String, check_hash: bool, mismatch_detail: String = "") -> Dictionary:
	var t0: int = Time.get_ticks_usec()
	var out: Dictionary = _verify(hash, payload, origin, check_hash, mismatch_detail)
	_verify_us += Time.get_ticks_usec() - t0
	return out


func _verify(hash: String, payload: PackedByteArray, origin: String, check_hash: bool, mismatch_detail: String) -> Dictionary:
	var mismatch: String = mismatch_detail if mismatch_detail != "" else "%s (%d bytes) does not hash to its name" % [origin, payload.size()]
	if parameters_only and is_shader_payload(payload):
		return {"ok": false, "mismatch": false, "error": RsWire.err("resource-invalid", "unexpected shader payload")}
	if stager != null:
		var refused: String = stager.stage(hash, payload)
		if refused == "":
			return {"ok": true}
		if refused.begins_with("resource-hash-mismatch"):
			return {"ok": false, "mismatch": true, "error": RsWire.err("resource-hash-mismatch", mismatch)}
		# The core's "resource-invalid: payload <hash>: <decoder detail>": keep the decoder's part.
		var prefix: String = "resource-invalid: payload %s: " % hash
		var detail: String = refused.substr(prefix.length()) if refused.begins_with(prefix) else refused
		return {"ok": false, "mismatch": false, "error": RsWire.err("resource-invalid", "%s: %s" % [origin, detail])}
	if check_hash and RsWire.sha256_hex(payload) != hash:
		return {"ok": false, "mismatch": true, "error": RsWire.err("resource-hash-mismatch", mismatch)}
	return {"ok": true}


## G7o3: payload_verify_us since the last call (and zeroes it).
func take_verify_us() -> int:
	var us: int = _verify_us
	_verify_us = 0
	return us


## The raw payload for `hash` (in memory: has_in_memory() was true, or obtain() succeeded).
func raw(hash: String) -> PackedByteArray:
	var entry: Dictionary = _memory[hash]
	var bytes: PackedByteArray = entry["raw"]
	return bytes


## What memory keeps for a verified payload: its raw bytes (the core decodes them).
static func _kept(payload: PackedByteArray) -> Dictionary:
	return {"ok": true, "raw": payload}


## Makes `hash` available in memory. Returns {error: "" or "<code>: <detail>", source:
## "memory" | "cache" | "directory", bytes: int, verified: bool, start_us: int, end_us: int}.
## A cache hit is a read of the cache; a miss (or ignore_cache) is a fetch from the store
## directory, verified, decoded and written to the cache. `mesh`: the hash names a mesh surface
## (G5e), whose files are `<hash>.grm`; `shader`: GRP1 shader code (G55d), `<hash>.grp`.
func obtain(hash: String, mesh: bool = false, shader: bool = false, ktx2: bool = false) -> Dictionary:
	if parameters_only and shader:
		return {"error": RsWire.err("resource-invalid", "unexpected shader lookup"), "verified": false, "source": "none", "bytes": 0, "start_us": 0, "end_us": 0}
	var out: Dictionary = {"error": "", "source": "memory", "bytes": 0, "verified": true, "start_us": 0, "end_us": 0}
	if _memory.has(hash):
		out["bytes"] = _lengths[hash]
		_touch(_memory_order, hash)
		return out
	var cached: String = dir.path_join(CACHE_SUBDIR).path_join(file_name(hash, mesh, shader, ktx2)) if dir != "" else ""
	if cached != "" and not ignore_cache and (_writing.has(hash) or FileAccess.file_exists(cached)):
		var cache_bytes: PackedByteArray = _writing[hash] if _writing.has(hash) else FileAccess.get_file_as_bytes(cached)
		out["source"] = "cache"
		out["bytes"] = cache_bytes.size()
		var cache_decoded: Dictionary = _verified(hash, cache_bytes, "cached %s" % cached, true, "cached %s does not hash to its name" % cached)
		if not cache_decoded["ok"]:
			out["verified"] = not cache_decoded["mismatch"]
			out["error"] = cache_decoded["error"]
			return out
		_touch(_disk_order, hash)
		_keep(hash, cache_bytes)
		return out
	# A fetch from the origin (file mode: the capture's store directory).
	out["source"] = "directory"
	out["start_us"] = Time.get_ticks_usec()
	if store_dir == "":
		out["end_us"] = Time.get_ticks_usec()
		out["verified"] = false
		out["error"] = RsWire.err("resource-unavailable", "payload %s is not in memory or the cache, and RS_RECEIVER_STORE_DIR is unset" % hash)
		return out
	var origin: String = store_dir.path_join(CACHE_SUBDIR).path_join(file_name(hash, mesh, shader, ktx2))
	if not FileAccess.file_exists(origin):
		out["end_us"] = Time.get_ticks_usec()
		out["verified"] = false
		out["error"] = RsWire.err("resource-unavailable", "the store has no %s" % origin)
		return out
	var fetched: PackedByteArray = FileAccess.get_file_as_bytes(origin)
	out["end_us"] = Time.get_ticks_usec()
	out["bytes"] = fetched.size()
	var fetched_decoded: Dictionary = _verified(hash, fetched, origin, true)
	if not fetched_decoded["ok"]:
		out["verified"] = not fetched_decoded["mismatch"]
		out["error"] = fetched_decoded["error"]
		return out
	if dir != "":
		var write_error: String = _write_cache(hash, fetched)
		if write_error != "":
			out["error"] = write_error
			return out
		_touch(_disk_order, hash)
		_evict_disk_over_budget()
	if _ever_evicted.has(hash):
		refetch_after_evict += 1
	_keep(hash, fetched)
	return out


## Writes a verified payload to the cache: a temporary file, then a rename (`.grm` for a GRM1
## payload, `.grg` for a GRG1 one, `.grp` for a GRP1 one, `.ktx2` for a KTX2 file (G8ku), `.grt`
## otherwise).
func _write_cache(hash: String, payload: PackedByteArray) -> String:
	var answer: Dictionary = _write_file({"hash": hash, "base": dir.path_join(CACHE_SUBDIR), "payload": payload, "measure": _staged_bytes})
	_disk_entries += RsWire.as_int(answer["entries"])
	_disk_bytes += RsWire.as_int(answer["bytes"])
	return answer["error"]


## Static, and only on its own arguments: a worker thread may run it.
static func _write_file(job: Dictionary) -> Dictionary:
	var hash: String = job["hash"]
	var base: String = job["base"]
	var payload: PackedByteArray = job["payload"]
	var answer: Dictionary = {"hash": hash, "error": "", "entries": 0, "bytes": 0}
	var prefetch: bool = job.get("prefetch", false)
	if prefetch:
		answer["prefetch"] = true
		answer["payload_bytes"] = payload.size()
		if RsWire.sha256_hex(payload) != hash:
			answer["error"] = RsWire.err("resource-hash-mismatch", "hinted payload does not hash to its name")
			return answer
		if payload_kind(payload) != "texture":
			answer["error"] = RsWire.err("resource-invalid", "unexpected hinted payload kind")
			return answer
	var final_path: String = base.path_join(file_name(hash, is_mesh_payload(payload), is_shader_payload(payload),
			is_ktx2_payload(payload), is_mesh3d_payload(payload)))
	var existed: bool = FileAccess.file_exists(final_path)
	var previous_bytes: int = _file_bytes(final_path) if existed else 0
	var temp_path: String = base.path_join(".%s.tmp" % hash)
	var file: FileAccess = FileAccess.open(temp_path, FileAccess.WRITE)
	if file == null:
		answer["error"] = RsWire.err("resource-unavailable", "cannot write %s: %s" % [temp_path, error_string(FileAccess.get_open_error())])
		if prefetch and FileAccess.file_exists(temp_path):
			DirAccess.remove_absolute(temp_path)
		return answer
	file.store_buffer(payload)
	file.close()
	var measure: Callable = job.get("measure", FileAccess.get_size)
	var stored: int = measure.call(temp_path)
	if prefetch and stored != payload.size():
		DirAccess.remove_absolute(temp_path)
		answer["error"] = RsWire.err("resource-unavailable", "incomplete write to %s" % temp_path)
		return answer
	var renamed: Error = DirAccess.rename_absolute(temp_path, final_path)
	if renamed != OK:
		answer["error"] = RsWire.err("resource-unavailable", "cannot rename %s: %s" % [temp_path, error_string(renamed)])
		if prefetch and FileAccess.file_exists(temp_path):
			DirAccess.remove_absolute(temp_path)
		return answer
	answer["entries"] = 0 if existed else 1
	answer["bytes"] = stored - previous_bytes
	return answer
