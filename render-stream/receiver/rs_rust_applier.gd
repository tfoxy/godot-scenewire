class_name RsRustApplier
extends RefCounted
## The receiver's only core: decode, validation, resolve
## and apply run in the shared Rust core (render-stream/rs-core) through the native
## GDExtension adapter `RsCore` (receiver/ext/: rs-core-capi plus a C++ shim over raw
## gdextension_interface.h). It was
## the default from G7xd; G7gd (2026-10-21, user decision, D34 amended) removed the GDScript
## decoder and applier it once stood in for.
##
## receiver.gd keeps configuration, I/O, evidence and shots, and calls accept_session() / accept()
## per record (a {record, errors, kind} Dictionary, with record.meta carrying what receiver.gd
## reads), needed(), apply_state(), begin_session(), dispose() and the counters below. The core
## resolves every transaction and keeps the stream; this object only marshals. Apply for changed
## items runs in native code as RenderingServer ptrcalls: the core reconciles the resolved state
## with its own mirror of what it sent (rs-core-capi/src/plan.rs), visiting only what the accepted
## transactions touched.
##
## Payloads: RsResourceCache keeps each payload's raw bytes, and apply_state() hands the ones
## needed() names to the core, which verifies their SHA-256 and decodes them before use; a
## `withheld` shader's library code is looked up here (RsResourceCache.library_code()) and handed
## over the same way. Since G7o3 (D31) the cache stages each payload in the core as it arrives
## (stage(): a fetch completion, an inline record, a cache or store read), so the core verifies
## and decodes it then, ahead of the frame, and the frame's provide() only moves it into the
## apply. A payload with nothing staged (the core was replaced, or it was used once already, or
## the verify-in-frame sabotage) is still verified inside the frame.

## The adapter's .gdextension (RS_RECEIVER_CORE_EXT overrides it). receiver/ext/ carries a
## .gdignore, so the editor never registers the extension for the default path.
const DEFAULT_EXTENSION: String = "res://ext/rs_core.gdextension"
const CLASS_NAME: String = "RsCore"

## The apply sabotages the core implements (RS_RECEIVER_SABOTAGE; rs-core-capi's plan.rs).
const CORE_SABOTAGES: Array[String] = [
	"reupload", "ignore-clip", "clip-before-clear", "drop-msdf", "ignore-set-transform",
	"ignore-clip-ignore", "ignore-nine-patch-axis", "drop-mesh-surface", "stale-mesh",
	"refuse-canvas-texture", "ignore-material", "ignore-canvas-modulate", "stale-param",
	"stale-texture", "ignore-canvas-stacking", "screen-copy-per-reader", "vertex-flat-varyings",
	"drop-canvas-group", "full-backbuffer-copy", "shader-time-frozen",
	"skip-global-set",
	# PM2: the pre-PM2 planner (every add_multimesh undrawn).
	"undrawn-multimesh",
	# UIT: every /11 use_identity_transform ignored (the pre-UIT receiver).
	"ignore-identity-transform",
	# Particle draw suppression and emitter-replay faults.
	"undrawn-particles", "undrawn-particle-items", "ignore-particle-emits", "drop-particles-restart",
	# PFB: a particles material's colours set as given whatever the host's rendering method.
	"gl-particle-colors",
	# PSE: a particles shader's emit_subparticle calls left in on gl_compatibility (pre-PSE).
	"no-subparticle-stub", "no-process-variants",
	# W11d: the /11 receiver sabotages the core implements.
	"stale-dynamic-rx", "no-prune", "ignore-released",
	# W13d ("Sabotages"): a /13 full is un-predicted against
	# the history like a patch.
	"no-predict-reset",
	# Godot refuses every ASTC image, so each falls back after its upload failed.
	"short-astc-image",
]

## The seq of the last accepted transaction.
var last_seq: int = 0
## Transactions accepted on the current stream.
var transactions: int = 0
## RenderingServer calls made by the core since this applier was made.
var rs_calls: int = 0
## RIDs the last dispose() freed.
var disposed_frees: int = 0
## RIDs the core created, and freed while applying, since this applier was made. Before a
## dispose(), created_rids - freed_by_apply is what the core owns.
var created_rids: int = 0
var freed_by_apply: int = 0
## One of CORE_SABOTAGES, or "" (set before begin_session()).
var sabotage: String = ""

var _viewport: RID
var _root_canvas: RID

var _core: Object = null
const Background = preload("rs_static_background.gd")
var _background: Background
var _rigid3d_enabled: bool = false
## rigid3d version 3 was offered: a refused record advances no counter.
var _rigid3d_materials: bool = false
## apply_state() leaves out the needed payloads that are not in memory.
var _omits_missing: bool = false
## needed()'s answer for the stream as it stands (receiver.gd asks before fetching and again at
## apply); dropped whenever a record is accepted or the applier changes residency.
var _need: Dictionary = {}
## G8kf: the variant hashes screen_variants() refused (their failed transcode rows are not errors).
var _refused: Dictionary = {}
var _counters: Dictionary = {}
var _counters_frame: int = -1
## G7o3: the last apply_state()'s split, in microseconds (receiver.gd's perf.json): the provide
## loop, the core's planner, the op stream's RenderingServer calls, and the stats Variant tree.
var last_provide_us: int = 0
var last_plan_us: int = 0
var last_execute_us: int = 0
var last_stats_us: int = 0


## Loads the adapter once per process. Returns "" or why it is unavailable.
static func load_core(path: String) -> String:
	if ClassDB.class_exists(CLASS_NAME):
		return ""
	if not FileAccess.file_exists(path):
		return "%s does not exist (build it with render-stream/scripts/build-rs-core-ext.sh)" % path
	var status: GDExtensionManager.LoadStatus = GDExtensionManager.load_extension(path)
	if status != GDExtensionManager.LOAD_STATUS_OK and status != GDExtensionManager.LOAD_STATUS_ALREADY_LOADED:
		return "GDExtensionManager.load_extension(%s) returned %d" % [path, status]
	if not ClassDB.class_exists(CLASS_NAME):
		return "%s loaded but registered no %s class" % [path, CLASS_NAME]
	return ""


func _init(viewport: RID, root_canvas: RID) -> void:
	_viewport = viewport
	_root_canvas = root_canvas
	var made: Variant = ClassDB.instantiate(CLASS_NAME)
	_core = made


func enable_movement() -> bool:
	return _core.has_method("movement") and _core.call("movement", "enable") == "true"


func movement(request: Dictionary) -> Variant:
	return JSON.parse_string(str(_core.call("movement", JSON.stringify(request, "", false, true))))


func enable_parameters_only() -> bool:
	return _core.has_method("enable_parameters_only") and _core.call("enable_parameters_only") == true


func set_static_background(on: bool, owner: Viewport) -> bool:
	if not _core.has_method("set_static_background") or owner.get_viewport_rid() != _viewport:
		return false
	if _background == null:
		_background = Background.new(_core, owner)
	return _core.call("set_static_background", on, _background) == true


func static_background_stats() -> Dictionary:
	if _background == null:
		return {}
	var text: String = _core.call("static_background_stats")
	return JSON.parse_string(text) if not text.is_empty() else {}


func set_static_shaders(on: bool) -> bool:
	return _core.has_method("set_static_shaders") and _core.call("set_static_shaders", on) == true


## Apply the new GPU particle mode on the next apply_state(). Older adapters return false.
func set_static_particles(on: bool) -> bool:
	return _core.has_method("set_static_particles") and _core.call("set_static_particles", on) == true


## The core's opt-in lasts for this applier. Each accept_session() starts a fresh
## validator, clears pending credit, and requires a new grant and initial full.
func enable_rigid3d() -> bool:
	if not _rigid3d_enabled:
		_rigid3d_enabled = _core.has_method("enable_rigid3d") and _core.call("enable_rigid3d") == true
	return _rigid3d_enabled


## Offers `version`, which a receiver keeps for its life. Version 3 also draws a picture without the
## resources that are not in memory.
func enable_rigid3d_version(version: int) -> bool:
	if version == 1:
		return enable_rigid3d()
	if not _rigid3d_enabled:
		_rigid3d_enabled = _core.has_method("enable_rigid3d_missing") and _core.call("enable_rigid3d_missing") == true
		_rigid3d_materials = _rigid3d_enabled
		_omits_missing = _rigid3d_enabled
	return _rigid3d_enabled


## Version 3: the accepted world as it is drawn with the resources the core holds now: what is
## missing is left out or in its plain color, as the session says. {error} when a held resource was
## checked against another entry.
func rigid3d_drawn() -> Dictionary:
	var drawn: Variant = _core.call("rigid3d_drawn")
	return drawn if drawn is Dictionary else {"error": str(drawn)}


## Whether the newest accepted picture names a payload, also where nothing draws it.
func names(hash_name: String) -> bool:
	var named: bool = _core.call("names", hash_name)
	return named


## Version 3: the decoded arrays of one world resource, once. {} when the core does not hold it
## or it was already read.
func rigid3d_resource(hash_name: String) -> Dictionary:
	var out: Dictionary = _core.call("rigid3d_resource", hash_name)
	return out


## Takes the `canvas2d` grant in the sessions that follow. `found` is the Viewport that owns this
## applier's viewport RID: the session sets its cull mask and snap flags through RenderingServer,
## which leaves the node's properties as they were, and dispose() puts those back.
func enable_canvas2d(found: Viewport) -> void:
	_core.call("enable_canvas2d", found.canvas_cull_mask,
			found.snap_2d_transforms_to_pixel, found.snap_2d_vertices_to_pixel,
			_taken_global_instance())


## The highest `n` of the project's own shader globals named `gsw_g<n>_...`, or 0. The receiver's
## private names stay above it: Godot refuses to add a name that exists, and a set or a removal
## would then reach the project's global.
static func _taken_global_instance() -> int:
	var mine := RegEx.create_from_string("^shader_globals/gsw_g([0-9]+)_")
	var taken: int = 0
	for setting: Dictionary in ProjectSettings.get_property_list():
		var name: String = setting["name"]
		var found: RegExMatch = mine.search(name)
		if found != null:
			taken = maxi(taken, found.get_string(1).to_int())
	return taken


func rigid3d_submitted() -> void:
	_core.call("rigid3d_submitted")


## The first record of a stream (file mode: the recording's first record; live: the first
## message): a fresh core stream. A {record, errors, kind} Dictionary, record.meta parsed from
## the session's meta JSON and float blocks.
func accept_session(data: PackedByteArray, offset: int) -> Dictionary:
	last_seq = 0
	transactions = 0
	_need = {}
	var out: Dictionary = _core.call("session", data, offset, RsWire.VERSION)
	var record: Dictionary = out["record"]
	if out["kind"] == "session":
		var text: String = record["meta_json"]
		var parsed: Variant = JSON.parse_string(text)
		record["meta"] = parsed
	return out


## the receiver's texture_encodings and gpu_formats; the core
## then fetches and uploads each ok image texture's chosen payload. "" when accepted, else why not.
func set_delivery(texture_encodings: String, gpu_formats: String) -> String:
	var refused: String = _core.call("set_delivery", texture_encodings, gpu_formats)
	return refused


## The limit compressed textures are chosen under, whatever the hello states. 0: none.
func set_max_texture_side(side: int) -> void:
	_core.call("set_max_texture_side", side)


## The renderer's largest texture side, or 0 when it reports none.
func max_texture_side() -> int:
	var device: RenderingDevice = RenderingServer.get_rendering_device()
	if device != null:
		return device.limit_get(RenderingDevice.LIMIT_MAX_TEXTURE_SIZE_2D)
	return _core.call("max_texture_side")


## `upgrade` (true) refetches when a preferred variant appears
## at an equal version; `keep` (false, the default) holds what is resident.
func set_variant_upgrade(on: bool) -> void:
	_core.call("set_variant_upgrade", on)


## G8ku (D16 `transcode-oracle`): whether each KTX2 transcode's uploaded blocks are hashed into the
## transcode log (off by default: it hashes every transcoded texture).
func set_transcode_log(hash_uploads: bool) -> void:
	_core.call("set_transcode_log", hash_uploads)


## G7o2 (D31): whether the next session defers the per-record digest (record.sha256 is "" in every
## answer until record_digest fills it, after the frame).
func set_digest_deferred(on: bool) -> void:
	_core.call("set_digest_deferred", on)


## Counts replace unread upload evidence arrays in summary mode.
func set_summary_uploads(on: bool) -> void:
	_core.call("set_summary_uploads", on)


## The next session's evidence: 0 inline, 1 deferred, 2 never (validation stays enabled).
func set_digest_policy(policy: int) -> bool:
	return _core.call("set_digest_policy", policy)


## G7o2 (D31): the record at `offset` of `data`'s sha256 hex, what an inline record.sha256 would
## have been ("" when there is no record there).
func record_digest(data: PackedByteArray, offset: int) -> String:
	var hex: String = _core.call("record_digest", data, offset)
	return hex


## One record after the session (accept_session()'s shape).
func accept(data: PackedByteArray, offset: int) -> Dictionary:
	var out: Dictionary = _core.call("accept", data, offset)
	if out["kind"] == "transaction" and not (_rigid3d_materials and _has_errors(out)):
		var record: Dictionary = out["record"]
		var meta: Dictionary = record["meta"]
		var seq: int = meta["seq"]
		last_seq = seq
		transactions += 1
		_need = {}
	return out


static func _has_errors(out: Dictionary) -> bool:
	var errors: PackedStringArray = out["errors"]
	return not errors.is_empty()


## The last resource record's verified inline payload.
func resource_payload() -> PackedByteArray:
	var bytes: PackedByteArray = _core.call("resource_payload")
	return bytes


## The resolved state as a state dump's JSON text.
func state_json() -> String:
	var text: String = _core.call("state_json")
	return text


func begin_session() -> void:
	var base_sabotage: String = sabotage.get_slice(";", 0)
	var options: String = base_sabotage if CORE_SABOTAGES.has(base_sabotage) else ""
	if sabotage.contains(";ablate="):
		options += ";ablate=" + sabotage.get_slice(";ablate=", 1)
	elif sabotage.begins_with("ablate="):
		options = sabotage
	var opened: String = _core.call("open", _viewport, _root_canvas, options, RsConfig.get_env("RS_RECEIVER_HSR"))
	if opened != "":
		push_error(opened)
		return
	_core.call("begin_session")
	_refresh_counters()


## transcodes ahead of the apply every uastc file the stream
## as it stands needs and this process holds (in memory; `load_from_directory` also reads the
## persisted cache's), and checks each astc payload (in a session of mode astc, each compressed one)
## against the entries that chose it. A file Godot's KTX2 loader or that check refuses is
## `delivery-transcode-failed`: the core refuses that variant, so D3 chooses the entry's next preference (`decoded` at last) and
## needed() names its payload. Returns one {hash} per variant refused (empty: nothing changed),
## after which the caller fetches what needed() now lists. Idempotent: a file already transcoded
## is not transcoded again, and the executor takes the image from here.
func screen_variants(cache: RsResourceCache, load_from_directory: bool = false) -> Array[Dictionary]:
	var out: Array[Dictionary] = []
	var need: Dictionary = needed()
	var listed: Array = need["ktx2_hashes"] if need.has("ktx2_hashes") else []
	var variants: Array = need["variant_hashes"] if need.has("variant_hashes") else []
	for value: Variant in listed + variants.filter(func(hash: String) -> bool: return not listed.has(hash)):
		var hash: String = value
		var ktx2: bool = listed.has(hash)
		if not cache.has_in_memory(hash):
			if not load_from_directory or cache.ignore_cache or not cache.cache_has(hash, false, false, ktx2):
				continue
			var got: Dictionary = cache.obtain(hash, false, false, ktx2)
			var obtain_error: String = got["error"]
			if obtain_error != "":
				continue  # _obtain_needed reports it with the transaction's seq
		if _screened.has(hash):
			continue
		var body: PackedByteArray = cache.raw(hash)
		var ok: bool = not variants.has(hash) or _core.call("check_variant", hash, body)
		if ok and ktx2:
			ok = _core.call("pretranscode", hash, body)
		if ok:
			_screened[hash] = true
			continue
		_refuse(hash, out)
	if not out.is_empty():
		_need = {}
	return out


## What the stream as it stands needs: {hashes: Array (payload hashes), library: Array (withheld
## shaders' library hashes), ...} as rs-core-capi answers it.
func needed() -> Dictionary:
	if _need.is_empty():
		_screened.clear()
		var need: Dictionary = _core.call("needed")
		_need = need
	return _need


## Textures made by upload_ahead() since the last apply, and the ones it left for the apply.
var _ahead: Dictionary[String, bool] = {}
## Variants found fit for the entries of the state that `_need` describes.
var _screened: Dictionary[String, bool] = {}


## Makes the textures of the next apply, and transcodes its KTX2 files, from the payloads that are
## in memory, until `deadline_us` has passed; with `force` at least one. The drawn picture does not
## change. A variant that fails is refused at once and added to `refused`: needed() then names its
## fallback. Returns whether nothing is left to do for the payloads in memory.
func upload_ahead(cache: RsResourceCache, deadline_us: int, force: bool, refused: Array[Dictionary]) -> bool:
	var need: Dictionary = needed()
	if not need.has("uploadable"):
		var listed: String = _core.call("uploadable")
		need["uploadable"] = listed.split(",", false)
	var variants: Array = need["variant_hashes"] if need.has("variant_hashes") else []
	var ktx2: Array = need["ktx2_hashes"] if need.has("ktx2_hashes") else []
	var made: bool = not force
	for hash: String in need["uploadable"]:
		if _ahead.has(hash) or not cache.has_in_memory(hash):
			continue
		if made and Time.get_ticks_usec() >= deadline_us:
			if not refused.is_empty():
				_need = {}
			return false
		made = true
		_ahead[hash] = true
		if variants.has(hash) and not _core.call("check_variant", hash, cache.raw(hash)):
			_refuse(hash, refused)
			continue
		_screened[hash] = true
		if not _core.call("upload", hash) and cache.stager != null and _core.call("stage", hash, cache.raw(hash)) == "":
			# An earlier apply took the staged copy, and another texture shows the same image now.
			_core.call("upload", hash)
	# The rest of what screen_variants() would check in one step: KTX2 files, whose transcoded image
	# the extension keeps, replacements, and what a newer state's entries must be checked against.
	for value: Variant in ktx2 + variants:
		var hash: String = value
		if _screened.has(hash) or _refused.has(hash) or not cache.has_in_memory(hash):
			continue
		if made and Time.get_ticks_usec() >= deadline_us:
			if not refused.is_empty():
				_need = {}
			return false
		made = true
		var body: PackedByteArray = cache.raw(hash)
		if (variants.has(hash) and not _core.call("check_variant", hash, body)) \
				or (ktx2.has(hash) and not _core.call("pretranscode", hash, body)):
			_refuse(hash, refused)
			continue
		_screened[hash] = true
	if not refused.is_empty():
		_need = {}
		return false
	return true


func _refuse(hash: String, refused: Array[Dictionary]) -> void:
	_core.call("refuse_variant", hash)
	_refused[hash] = true
	refused.append({"hash": hash})


## Hands the needed payloads (and library code) to the core, then applies. On a payload the core
## refuses, returns {"error": "<code>: <detail>"} (receiver.gd fails the replay with it).
func apply_state(cache: RsResourceCache) -> Dictionary:
	var provide_t0: int = Time.get_ticks_usec()
	var need: Dictionary = needed()
	_need = {}
	_ahead.clear()
	var hashes: Array = need["hashes"]
	for value: Variant in hashes:
		var hash: String = value
		if not cache.has_in_memory(hash) and _omits_missing:
			_core.call("mark_missing", hash)
			continue
		if not cache.has_in_memory(hash):
			return {"error": RsWire.err("resource-unavailable", "payload %s is needed and not in memory" % hash)}
		var provided: String = _core.call("provide", hash, cache.raw(hash))
		if provided != "":
			return {"error": provided}
	var library: Array = need["library"]
	for value: Variant in library:
		var library_hash: String = value
		var got: Dictionary = cache.library_code(library_hash)
		var ok: bool = got["ok"]
		var body: String = got["code"] if ok else got["detail"]
		_core.call("provide_library", library_hash, ok, body)
	last_provide_us = Time.get_ticks_usec() - provide_t0
	if _background != null:
		_background.before_apply()
	var result: Variant = _core.call("apply")
	var timing: int = _core.call("apply_timing")
	last_plan_us = timing & 0x1FFFFF
	last_execute_us = (timing >> 21) & 0x1FFFFF
	last_stats_us = (timing >> 42) & 0x1FFFFF
	if result is String:
		var error: String = result
		return {"error": error}
	var stats: Dictionary = result
	# G8ku: the KTX2 transcodes this apply ran (Image.load_ktx_from_buffer, D14). A failed one is
	# the typed `delivery-transcode-failed`.
	var transcodes_text: String = _core.call("take_transcodes")
	var transcodes: Variant = JSON.parse_string(transcodes_text)
	var transcode_rows: Array = transcodes if transcodes is Array else []
	for value: Variant in transcode_rows:
		var row: Dictionary = value
		var ok: bool = row["ok"]
		var row_hash: String = row["hash"]
		if not ok and not _refused.has(row_hash):
			return {"error": RsWire.err("delivery-transcode-failed", "Image.load_ktx_from_buffer refused KTX2 %s (error %s, %sx%s)" % [row["hash"], row["error"], row["width"], row["height"]])}
	stats["transcodes"] = transcode_rows
	# The variants Godot refused to upload: nothing draws from them, and needed() now names their
	# fallbacks, which the next apply_state() uploads.
	var refused_text: String = _core.call("take_refused_uploads")
	var refused_uploads: Array[Dictionary] = []
	for refused_hash: String in refused_text.split(",", false):
		_refused[refused_hash] = true
		refused_uploads.append({"hash": refused_hash})
	stats["refused_uploads"] = refused_uploads
	if not refused_uploads.is_empty():
		_need = {}
		if stats["uploads"] is Array:
			var uploads: Array = stats["uploads"]
			stats["uploads"] = uploads.filter(func(row: Dictionary) -> bool: return not _refused.has(row["hash"]))
	# receiver.gd's _note_applied() reads a typed Array[Dictionary] here; the adapter's Arrays are
	# untyped.
	var listed: Array = stats["unsupported_commands"]
	var unsupported_commands: Array[Dictionary] = []
	unsupported_commands.assign(listed)
	stats["unsupported_commands"] = unsupported_commands
	# G7b's web-only index-region refusals: the GDScript applier's (G7gd removed it); the core's
	# executor never refuses one, so always empty.
	rs_calls += RsWire.as_int(stats["rs_calls"])
	_counters_frame = -1
	return stats


## G7o3 (D31): a payload as it arrives (RsResourceCache's stager): the core verifies its SHA-256
## against `hash` and decodes it now, and holds it for the apply that first uses it. Returns "" or
## the refusal, "<code>: <detail>" (resource-hash-mismatch, resource-invalid).
func stage(hash: String, payload: PackedByteArray) -> String:
	var staged: String = _core.call("stage", hash, payload)
	return staged


## W11d (render-stream.md "Resource record"): the hashes the /11 retention rule dropped since
## the last call (the core ran it inside accept() and apply_state()); the cache forgets each.
## Always empty below /11.
func take_released() -> Array:
	var hashes: Array = _core.call("take_released")
	return hashes


## W11d: `inline-fetch-zero` before a fetch from the origin (HTTP, or the store directory in file
## mode): "" when `hash` may be fetched, else the refusal. Every fetch is allowed below /11.
func check_fetch(hash: String) -> String:
	var refused: String = _core.call("check_fetch", hash)
	return refused


## The selected hinted payload, if this adapter supports prefetch and a selection is ready.
func supports_hint_select() -> bool:
	return _core.has_method("hint_select")


func hint_select(hash: String) -> Dictionary:
	if not supports_hint_select():
		return {}
	var answer: String = _core.call("hint_select", hash)
	var selected: Variant = JSON.parse_string(answer) if answer != "" else null
	return selected if selected is Dictionary else {}


## W11d: the live coding skipped transactions (a `coding` resync): the next transaction is the
## full one the resync forces, at a later seq (rs-core Validator::transport_skip).
func transport_skip() -> void:
	_core.call("transport_skip")


## W11d evidence: GSW's `dynamic_sha256` (W11c): the SHA-256 over every dynamic mesh held, ascending
## by id, of each surface's (id, surface, body SHA-256); the resolved state's digest when right.
func dynamic_sha256() -> String:
	var digest: String = _core.call("dynamic_sha256")
	return digest


## W11d: the /11 retention and dynamic-geometry counters (rs-core-capi `counters`' `w11_*` keys,
## without the prefix); {} below /11.
func w11_counters() -> Dictionary:
	_refresh_counters()
	var out: Dictionary = {}
	for key: Variant in _counters:
		var name: String = key
		if name.begins_with("w11_"):
			out[name.trim_prefix("w11_")] = _counters[key]
	return out


## W13d: the /13 accept path's counters (rs-core-capi `counters`' `w13_*` keys, without the
## prefix: predict_failures, predict_dropped, no_predict_reset, history_units); {} below /13.
func w13_counters() -> Dictionary:
	_refresh_counters()
	var out: Dictionary = {}
	for key: Variant in _counters:
		var name: String = key
		if name.begins_with("w13_"):
			out[name.trim_prefix("w13_")] = _counters[key]
	return out


## W11t/W11d: a new connection's live-coding decoder; `offer` is the hello's live_coding value.
func coding_open(offer: String, max_bytes: int) -> void:
	_core.call("coding_open", offer, max_bytes)


## W11t/W11d: decodes one WebSocket message: 1 decoded (coding_output()), 2 uncoded (the message
## is its own bytes), 0 skipped (a based transaction while a coding resync is pending: no accept,
## no ack), -1 error (coding_error(); resync coding_seq() when it is not 0, else fail).
func coding_decode(message: PackedByteArray) -> int:
	var code: int = _core.call("coding_decode", message)
	return code


func coding_output() -> PackedByteArray:
	var bytes: PackedByteArray = _core.call("coding_output")
	return bytes


func coding_seq() -> int:
	var seq: int = _core.call("coding_seq")
	return seq


func coding_error() -> String:
	var text: String = _core.call("coding_error")
	return text


func coding_stats() -> Dictionary:
	var text: String = _core.call("coding_stats")
	var parsed: Variant = JSON.parse_string(text) if text != "" else null
	var out: Dictionary = parsed if parsed is Dictionary else {}
	return out


## G7o3: the cache evicted `hash` from memory; the core drops its staged copy, if any.
func unstage(hash: String) -> void:
	_core.call("unstage", hash)


## G7o3: where the core verified payloads, since it was made: {staged, refused, unstaged,
## provided_staged, provided_in_frame, provided_in_frame_bytes, staged_now}.
func payload_counters() -> Dictionary:
	_refresh_counters()
	var out: Dictionary = {}
	for key: String in ["staged", "refused", "unstaged", "provided_staged", "provided_in_frame", "provided_in_frame_bytes", "staged_now"]:
		out[key] = RsWire.as_int(_counters["payloads_" + key])
	return out


func dispose() -> int:
	_need = {}
	_ahead.clear()
	var freed: int = _core.call("dispose")
	_refresh_counters()
	disposed_frees = freed
	return freed


func _refresh_counters() -> void:
	var counters: Dictionary = _core.call("counters")
	_counters = counters
	_counters_frame = Engine.get_process_frames()
	rs_calls = RsWire.as_int(_counters["rs_calls"])
	created_rids = RsWire.as_int(_counters["created_rids"])
	freed_by_apply = RsWire.as_int(_counters["freed_by_apply"])


func _counter(key: String) -> int:
	if _counters_frame != Engine.get_process_frames():
		_refresh_counters()
	return RsWire.as_int(_counters[key])


func owned_rids() -> int:
	_refresh_counters()
	return _counter("owned_rids")


func resident_items() -> int:
	return _counter("items")


func resident_textures() -> int:
	return _counter("textures")


func resident_meshes() -> int:
	return _counter("meshes")


func resident_shaders() -> int:
	return _counter("shaders")


func resident_materials() -> int:
	return _counter("materials")


func root_canvas_xform() -> PackedFloat32Array:
	if _counters_frame != Engine.get_process_frames():
		_refresh_counters()
	var xform: PackedFloat32Array = _counters["root_canvas_xform"]
	return xform


func hit_test(x: float, y: float) -> int:
	var item: int = _core.call("hit_test", x, y)
	return item


func to_game(x: float, y: float) -> PackedFloat64Array:
	var point: PackedFloat64Array = _core.call("to_game", x, y)
	return point


## Input echo (render-stream.md "Input echo"): one operation on the core's matcher, as rs-core
## `input_echo::call` defines it (op, then its fields; integers on the receiver's microsecond
## clock). Answers a Dictionary; an `error` key on a malformed operation.
func input_echo(op: Dictionary) -> Dictionary:
	var parsed: Variant = JSON.parse_string(str(_core.call("input_echo", JSON.stringify(op))))
	if parsed is Dictionary:
		return parsed
	return {"error": "input_echo: the core answered no object"}
