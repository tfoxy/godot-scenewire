extends SceneTree
## The receiver's own self-test since G7gd (gate 0's and gate 1's receiver-typecheck runs it under
## the mise editor, a debug build, so GDScript warnings are live):
##
##   godot --headless --path receiver --script res://tests/receiver_selftest.gd
## For the rendered card check alone, use a private 1260 x 720 window and pass
## -- --movement-pixels. The other window tests require headless, synchronous resizing.
## For a rendered SubViewport replay, pass -- --subviewport-scale=0.5 and the usual
## RS_RECEIVER_RECORDING, RS_RECEIVER_STORE_DIR, RS_RECEIVER_OUT and RS_RECEIVER_SHOT_SEQS.
##
##   1. every glue script at res:// loads and compiles (a parse error or a typed-GDScript warning,
##      which project.godot levels as an error, fails the load and prints a script diagnostic the
##      checker also greps for);
##   2. RsWire.split_records() frames the recordings in golden-24,
##      with record offsets and lengths checked against *.decoded.json;
##   3. every golden invalid/ vector whose index.json code is a framing code (bad-magic, truncated,
##      record-length) fails framing with that code;
##   4. (G8kz) RsResourceFetcher decodes a zstd and a gzip Content-Encoding body (frames made by
##      the zstd CLI and gzip, the same format the host's vendored zstd/zlib write) to the exact
##      identity bytes, and refuses a corrupted, content-size-less or unasked-for coding with
##      resource-invalid.
##   5. (P3-HX) RsRowLog keeps evidence rows as bytes (equal rows, keys in order) and writes the
##      report exactly as `JSON.stringify(report, "  ", false) + "\n"` would, rows streamed.
##   (Input echo) the shared matcher replay (rs-core/tests/input_echo_replay.json) through the
##      adapter's `input_echo` call, granted ready and echo records through the core, and the
##      view's run, tap tagging and presentation hooks, with no echo calls at run 0.
##   6. (P3-SP) RsResourceCache's memory budget: a running byte total and least-recently-used
##      eviction that never drops a needed hash, a re-touched hash moving to the back.
##   7. The connect timeout counts only time the receiver ran (a long gap is one step), and a
##      reconnect's refused retries share one total.
##   8. canvas2d global shader parameters and canvas texture maps in the adapter and engine
##      (canvas2d_checks.gd).
##
## Decoding, validation and resolution of the golden vectors are the Rust core's (rs-core's cargo
## tests) and the TypeScript checker decoder's (scripts/test/self-test-rs*.ts); G7gd removed the
## GDScript codec self-test (codec2_selftest.gd) with the GDScript decoder.
##
## RS_SELFTEST_GOLDEN_DIR overrides the golden-24 root. Prints "[receiver-selftest] ok"
## and quits 0 on success, or prints each failure and quits 1.

const Canvas2dChecks := preload("res://tests/canvas2d_checks.gd")
const FRAMING_CODES: Array[String] = ["bad-magic", "truncated", "record-length"]

var _failures: Array[String] = []
var _checked: int = 0


func _init() -> void:
	_run_checks.call_deferred()


func _run_checks() -> void:
	for arg: String in OS.get_cmdline_user_args():
		if arg.begins_with("--subviewport-scale="):
			var scale: float = arg.get_slice("=", 1).to_float()
			if DisplayServer.get_name() == "headless" or not is_finite(scale) or scale <= 0.0 or scale > 1.0:
				_fail("SubViewport replay requires rendering and a backing scale in (0, 1]")
				_report_checks()
				return
			var host := SubViewport.new()
			host.size = root.size
			host.world_2d = World2D.new()
			host.render_target_update_mode = SubViewport.UPDATE_ALWAYS
			root.add_child(host)
			var view := preload("res://receiver.gd").new()
			view.backing_scale = scale
			host.add_child(view)
			return
	if "--movement-pixels" in OS.get_cmdline_user_args():
		if DisplayServer.get_name() == "headless":
			_fail("movement pixels require a rendered window")
		else:
			await _check_wide_movement()
		_report_checks()
		return
	_check_scripts()
	_check_fetcher_coding()
	await _check_redirect_rejection()
	_check_resource_base()
	_check_tapped()
	_check_folded_full()
	_check_row_log()
	_check_cache_budget()
	_check_native_queries()
	_check_movement()
	await _check_wide_movement()
	_check_parameters_only()
	_check_static_shaders()
	_check_inline_budget()
	_check_inline_budget(false)
	_check_digest_policies()
	_check_summary_uploads()
	_check_protocol_helpers()
	_check_json_descriptor()
	_check_web_transport_descriptor()
	_check_view_tapped()
	_check_view_tap_presentation()
	_check_view_tap_presentation(true)
	_check_subviewport_presentation()
	_check_host_letterbox_presentation(false)
	_check_host_letterbox_presentation(true)
	_check_fractional_host_content(false)
	_check_fractional_host_content(true)
	_check_live_hello()
	_check_connect_clock()
	_check_reconnect_total()
	_check_native_hello_delivery()
	_check_pending_astc(false)
	_check_pending_astc(true)
	_check_refused_astc_upload(false)
	_check_refused_astc_upload(true)
	_check_astc_limit()
	_check_masked_astc_limit()
	_check_input_echo_replay()
	_check_input_echo_records()
	_check_input_echo_view()
	var golden_dir: String = OS.get_environment("RS_SELFTEST_GOLDEN_DIR").strip_edges()
	if golden_dir == "":
		golden_dir = ProjectSettings.globalize_path("res://../protocol/golden-24").simplify_path()
	_check_golden(golden_dir)
	_check_canvas2d(golden_dir)
	_report_checks()


func _report_checks() -> void:
	if _failures.is_empty():
		print("[receiver-selftest] ok (%d checks)" % _checked)
		quit(0)
		return
	for failure: String in _failures:
		print("[receiver-selftest] FAIL %s" % failure)
	quit(1)


func _fail(text: String) -> void:
	_failures.append(text)


const CODING_ZSTD_HEX: String = "28b52ffd64010a050100c0475254312d697368207061796c6f616420000102030405060100984b7e19031d82c33f"
const CODING_ZSTD_NO_SIZE_HEX: String = "28b52ffd0458050100c0475254312d697368207061796c6f616420000102030405060100984b7e19031d82c33f"
const CODING_GZIP_HEX: String = "1f8b0800000000000003730f0a31d4cd2cce502848acccc94f4c51606064626661651ba546a9516a941aa546a9516a941aa546a9614901001f7a420a010b0000"


## The identity bytes the three fixture bodies above decode to.
func _coding_plain() -> PackedByteArray:
	var plain: PackedByteArray = "GRT1-ish payload ".to_utf8_buffer()
	for _i: int in 400:
		plain.append_array(PackedByteArray([0, 1, 2, 3, 4, 5, 6]))
	return plain


func _coded_current(coding: String, body: PackedByteArray) -> Dictionary:
	return {
		"hash": "ab", "status": 200, "bytes": body.size(), "data": body, "start_us": 0, "end_us": 0,
		"delay_us": 0, "headers": {"Content-Encoding": coding}, "error": "", "wire_bytes": body.size(),
		"content_encoding": "identity", "decode_us": 0,
	}


func _check_fetcher_coding() -> void:
	var plain: PackedByteArray = _coding_plain()
	var zstd_body: PackedByteArray = CODING_ZSTD_HEX.hex_decode()
	var gzip_body: PackedByteArray = CODING_GZIP_HEX.hex_decode()
	_checked += 1
	if RsResourceFetcher.zstd_content_size(zstd_body) != plain.size():
		_fail("zstd_content_size of the CLI frame is %d, not %d" % [RsResourceFetcher.zstd_content_size(zstd_body), plain.size()])
	if RsResourceFetcher.zstd_content_size(CODING_ZSTD_NO_SIZE_HEX.hex_decode()) != -1:
		_fail("a frame without a content size must report -1")
	if RsResourceFetcher.zstd_content_size(PackedByteArray([1, 2, 3, 4, 5, 6])) != -1:
		_fail("a non-zstd body must report -1")
	var cases: Array[Array] = [
		# [name, coding, body, accept, expect_ok]
		["zstd", "zstd", zstd_body, "zstd, gzip", true],
		["gzip", "gzip", gzip_body, "zstd, gzip", true],
		["zstd upper case", "ZSTD", zstd_body, "zstd", true],
		["identity named", "identity", plain, "zstd, gzip", true],
		["zstd not asked for", "zstd", zstd_body, "gzip", false],
		["gzip not asked for", "gzip", gzip_body, "zstd", false],
		["br is never asked for", "br", zstd_body, "zstd, gzip", false],
		["zstd frame without a content size", "zstd", CODING_ZSTD_NO_SIZE_HEX.hex_decode(), "zstd", false],
		["zstd body that is gzip", "zstd", gzip_body, "zstd", false],
		["gzip body that is zstd", "gzip", zstd_body, "gzip", false],
	]
	for item: Array in cases:
		_checked += 1
		var fetcher := RsResourceFetcher.new("127.0.0.1", 1, "/resources/sha256/", 10000, 0)
		fetcher.accept_encoding = str(item[3])
		var case_body: PackedByteArray = item[2]
		var expect_ok: bool = item[4]
		var slot := RsResourceFetcher.FetchSlot.new()
		slot.configure(fetcher)
		slot._current = _coded_current(str(item[1]), case_body)
		var ok: bool = slot._decode_content_encoding()
		if ok != expect_ok:
			_fail("fetcher decode '%s': ok %s, expected %s" % [item[0], ok, expect_ok])
			continue
		if ok:
			var data: PackedByteArray = slot._current["data"]
			if data != plain or slot._current["bytes"] != plain.size():
				_fail("fetcher decode '%s': the decoded bytes are not the identity bytes" % item[0])
		elif not slot.error.begins_with("resource-invalid"):
			_fail("fetcher decode '%s': error '%s' is not resource-invalid" % [item[0], slot.error])
	# A flipped byte in the middle of a coded body: refused, or decoded to bytes that are not the identity.
	for corrupt_case: Array in [["zstd", zstd_body, "zstd"], ["gzip", gzip_body, "gzip"]]:
		_checked += 1
		var body: PackedByteArray = corrupt_case[1]
		body[body.size() / 2] ^= 0x5A
		var fetcher := RsResourceFetcher.new("127.0.0.1", 1, "/resources/sha256/", 10000, 0)
		var slot := RsResourceFetcher.FetchSlot.new()
		slot.configure(fetcher)
		slot._current = _coded_current(str(corrupt_case[0]), body)
		if slot._decode_content_encoding():
			var data: PackedByteArray = slot._current["data"]
			if data == plain:
				_fail("a corrupted %s body decoded to the identity bytes" % corrupt_case[0])


## G7rf: a fold holding the forced full and a later patch during a resync wait ends the wait.
func _check_folded_full() -> void:
	var script: GDScript = load("res://receiver.gd")
	var node: Node = script.new()
	node.set("_resync_step", 1)
	node.set("_awaiting_full", true)
	var before: Dictionary = {"seq": 6, "encoding": "patch"}
	var full: Dictionary = {"seq": 7, "encoding": "full"}
	var patch: Dictionary = {"seq": 8, "encoding": "patch"}
	var folded: Array[Dictionary] = [before, full]
	node.set("_coalesced", folded)
	node.call("_end_wait_on_folded_full", patch)
	_checked += 1
	if node.get("_awaiting_full") != false:
		_fail("a full folded with a later patch did not end the resync wait")
	var kept: Array = node.get("_coalesced")
	if kept.size() != 1 or kept[0]["seq"] != 7:
		_fail("the fold kept %s, expected only the full seq 7" % str(kept))
	if before.get("skipped", "") != "resync" or full.has("skipped"):
		_fail("only the entry before the folded full is refused")
	# No full in the fold: the wait stays.
	node.set("_awaiting_full", true)
	var only_patches: Array[Dictionary] = [{"seq": 9, "encoding": "patch"}]
	node.set("_coalesced", only_patches)
	node.call("_end_wait_on_folded_full", {"seq": 10, "encoding": "patch"})
	_checked += 1
	if node.get("_awaiting_full") != true:
		_fail("a fold with no full ended the resync wait")
	node.free()


func _row_log_rows(count: int) -> Array[Dictionary]:
	var rows: Array[Dictionary] = []
	for index: int in count:
		rows.append({
			"stream": 1, "seq": index, "hash": "ab%062d" % index, "source": "directory",
			"status": null, "bytes": 1 << 40 if index % 5 == 0 else index * 7, "start_us": 0.5 * index,
			"verified": index % 2 == 0, "kind": "mesh", "note": "café \"q\" \\ \n\t 世",
			"surfaces": [0, 1, index], "buffers": [], "nested": {"b": [{"x": 1}, []], "a": {}},
		})
	return rows


func _row_log_json(report: Dictionary) -> String:
	# Runners that run self-tests side by side give each its own file (RS_SELFTEST_ROW_LOG); a shared
	# user:// path would let concurrent runs overwrite one another's log mid-check.
	var path: String = OS.get_environment("RS_SELFTEST_ROW_LOG").strip_edges()
	if path == "":
		path = "user://receiver_selftest_row_log.json"
	var file: FileAccess = FileAccess.open(path, FileAccess.WRITE)
	RsRowLog.write_report_json(file, report)
	file.close()
	return FileAccess.get_file_as_string(path)


func _check_row_log() -> void:
	var rows: Array[Dictionary] = _row_log_rows(300)
	var log: RsRowLog = RsRowLog.new()
	for row: Dictionary in rows:
		log.append(row)
	_checked += 1
	if log.size() != 300:
		_fail("the row log holds %d rows, expected 300" % log.size())
	for index: int in rows.size():
		if JSON.stringify(log.at(index), "  ", false) != JSON.stringify(rows[index], "  ", false) or log.at(index).keys() != rows[index].keys():
			_fail("row %d does not decode to the row appended" % index)
			break
	var cases: Dictionary = {
		"populated": {"schema": "x/7", "empty_arr": [], "empty_obj": {}, "none": null, "tx": rows.slice(0, 3),
			"fetches": rows, "uploads": [], "f": 1.25, "nested": {"a": [1, 2, {"b": "c"}]}},
		"null log": {"schema": "x", "fetches": null, "uploads": []},
		"one row": {"fetches": rows.slice(0, 1)},
		"empty": {},
	}
	for name: String in cases:
		var report: Dictionary = cases[name]
		var logged: Dictionary = report.duplicate()
		for key: String in ["fetches", "uploads"]:
			if logged.has(key) and logged[key] is Array:
				var made: RsRowLog = RsRowLog.new()
				var list: Array = logged[key]
				for value: Variant in list:
					var row: Dictionary = value
					made.append(row)
				logged[key] = made
		_checked += 1
		if _row_log_json(logged) != JSON.stringify(report, "  ", false) + "\n":
			_fail("the streamed report differs from JSON.stringify's (%s)" % name)


## P3-SP: the memory budget's running total and LRU order (no sum or sort per add).
func _check_cache_budget() -> void:
	var cache: RsResourceCache = RsResourceCache.new()
	cache.memory_budget_bytes = 300
	var payload: PackedByteArray = PackedByteArray()
	payload.resize(100)
	for name: String in ["a", "b", "c"]:
		cache.add_inline(name, payload)
	_checked += 1
	if cache.memory_bytes() != 300 or cache.memory_entries() != 3:
		_fail("three 100-byte payloads hold %d bytes in %d entries" % [cache.memory_bytes(), cache.memory_entries()])
	cache.obtain("a")  # a is now the most recently used
	cache.set_needed(["b"])
	cache.add_inline("d", payload)  # over budget: the oldest that is not needed (c) goes
	_checked += 1
	if cache.has_in_memory("c") or not cache.has_in_memory("a") or not cache.has_in_memory("b"):
		_fail("eviction dropped %s, expected only c" % str(["a", "b", "c"].filter(func(h: String) -> bool: return not cache.has_in_memory(h))))
	_checked += 1
	if cache.memory_bytes() != 300 or cache.evictions_memory != 1:
		_fail("after one eviction: %d bytes, %d evictions" % [cache.memory_bytes(), cache.evictions_memory])
	cache.add_inline("a", payload)  # a replaced in place: the total does not double count it
	_checked += 1
	if cache.memory_bytes() != 300:
		_fail("re-adding a held hash counts %d bytes" % cache.memory_bytes())
	cache.clear_memory()
	_checked += 1
	if cache.memory_bytes() != 0 or cache.memory_entries() != 0:
		_fail("clear_memory leaves %d bytes" % cache.memory_bytes())


## Inline records must survive budget pressure before the first apply, including records
## for a later scene while the needed set still belongs to the preceding apply.
func _check_inline_budget(staged: bool = true) -> void:
	var data: PackedByteArray = FileAccess.get_file_as_bytes("res://../protocol/golden-24/scene-inline.rs24")
	var records: Array[Dictionary] = RsWire.split_records(data)["records"]
	var view := InputView.new()
	root.add_child(view)
	view._new_applier()
	var applier: RsRustApplier = view.get("_applier")
	var cache: RsResourceCache = view.get("_cache")
	if not staged:
		cache.stager = null
	cache.memory_budget_bytes = 0
	var peak_bytes: int = 0
	var inline_hashes: Array[String] = []
	var fixture: Dictionary = JSON.parse_string(FileAccess.get_file_as_string("res://../protocol/golden-24/scene-inline.decoded.json"))
	var session_record: Dictionary = fixture["records"][0]
	var policy: Dictionary = session_record["meta"]["resources"]
	policy["inline_max_bytes"] = 4096
	policy["delivery"] = "mixed"
	policy["fetch"] = "directory"
	var session: Dictionary = applier.accept_session(_tap_record(session_record), 0)
	if session["kind"] != "session":
		_fail("inline budget session rejected: %s" % session["errors"])
		view.free()
		return
	applier.begin_session()
	for i: int in range(1, records.size()):
		var accepted: Dictionary = applier.accept(data, RsWire.as_int(records[i]["offset"]))
		var errors: PackedStringArray = accepted["errors"]
		if not errors.is_empty():
			_fail("inline budget record %d rejected: %s" % [i, errors])
			break
		if accepted["kind"] == "resource":
			var hash: String = accepted["record"]["meta"]["hash"]
			inline_hashes.append(hash)
			var error: String = cache.add_inline(hash, applier.resource_payload())
			peak_bytes = maxi(peak_bytes, cache.memory_bytes())
			_checked += 1
			if error != "":
				_fail("inline budget resource rejected: %s" % error)
			if applier.check_fetch(hash) != "" and not cache.has_in_memory(hash):
				_fail("inline budget evicted carried payload: %s" % applier.check_fetch(hash))
		elif accepted["kind"] == "transaction":
			for value: Variant in applier.take_released():
				var released_hash: String = value
				cache.release(released_hash)
				_checked += 1
				if cache.has_in_memory(released_hash):
					_fail("inline budget retained released payload %s" % released_hash)
			for hash: String in inline_hashes:
				_checked += 1
				if applier.check_fetch(hash) != "" and not cache.has_in_memory(hash):
					_fail("inline budget evicted named payload %s" % hash)
			# An apply may need none of the already resident resources. That must not
			# remove protocol retention protection from their source bytes.
			cache.set_needed([])
	print("[inline-budget] staged=%s records=%d peak_bytes=%d budget_bytes=0" % [staged, inline_hashes.size(), peak_bytes])
	cache.clear_memory()
	_checked += 1
	if cache.memory_entries() != 0 or cache.memory_bytes() != 0:
		_fail("inline pins survived session memory reset")
	view._dispose_applier()
	view.free()


func _check_redirect_rejection() -> void:
	var origin := TCPServer.new()
	var target := TCPServer.new()
	if origin.listen(0, "127.0.0.1") != OK or target.listen(0, "127.0.0.1") != OK:
		_fail("redirect test could not bind loopback sockets")
		return
	var fetcher := RsResourceFetcher.new("127.0.0.1", origin.get_local_port(), "/resources/", 3000, 0)
	fetcher.reject_redirects = true
	fetcher.start(["test"])
	var peer: StreamPeerTCP
	var request: String = ""
	var sent: bool = false
	while not fetcher.poll():
		if peer == null and origin.is_connection_available():
			peer = origin.take_connection()
		if peer != null and not sent:
			peer.poll()
			var available: int = peer.get_available_bytes()
			if available > 0:
				request += peer.get_utf8_string(available)
			if request.contains("\r\n\r\n"):
				# Leave the body outstanding. Strict mode must fail at headers.
				var response: String = "HTTP/1.1 307 Temporary Redirect\r\nLocation: http://127.0.0.1:%d/target\r\nContent-Length: 10\r\n\r\n" % target.get_local_port()
				sent = peer.put_data(response.to_ascii_buffer()) == OK
		await process_frame
	_checked += 1
	if not sent or not fetcher.error.contains("redirect rejected (HTTP 307)") or target.is_connection_available():
		_fail("resource redirect was not refused at headers: %s" % fetcher.error)
	origin.stop()
	target.stop()


func _check_parameters_only() -> void:
	var base: String = ProjectSettings.globalize_path("res://../protocol/golden-24").simplify_path()
	for name: String in ["draw-inline", "params"]:
		var data: PackedByteArray = FileAccess.get_file_as_bytes(base.path_join(name + ".rs24"))
		var records: Array[Dictionary] = RsWire.split_records(data)["records"]
		for warm: bool in [false, true]:
			var view := InputView.new()
			view.parameters_only = true
			root.add_child(view)
			var cache: RsResourceCache = view.get("_cache")
			if warm:
				cache.library_dir = base
				cache.dir = base
				if not cache.cache_has("2cddecf7b1807011d26b84efe026b9df11696cac8ee15cea238f4f90030d225b", false, true):
					_fail("missing warm shader fixture")
				for file: String in DirAccess.get_files_at(base.path_join("sha256")):
					if file.ends_with(".grp"):
						var hash: String = file.get_basename()
						var bytes: PackedByteArray = FileAccess.get_file_as_bytes(base.path_join("sha256").path_join(file))
						if cache.add_inline(hash, bytes) != "" or not cache.has_in_memory(hash):
							_fail("failed to seed warm cache")
			view._new_applier()
			if warm:
				var code_hash: String = "2cddecf7b1807011d26b84efe026b9df11696cac8ee15cea238f4f90030d225b"
				if cache.has_in_memory(code_hash) or cache.cache_has(code_hash, false, true) or cache.library_code(code_hash)["ok"]:
					_fail("parametersOnly exposed warm shader source")
			view._init_report("file")
			var applier: RsRustApplier = view.get("_applier")
			var session: Dictionary = view._accept_session(data, RsWire.as_int(records[0]["offset"]))
			if session["kind"] != "session":
				_fail("parametersOnly session failed: %s" % session["errors"])
				view.free()
				return
			applier.begin_session()
			var applied: int = 0
			var shader_sets: int = 0
			for i: int in range(1, records.size()):
				var accepted: Dictionary = applier.accept(data, RsWire.as_int(records[i]["offset"]))
				var errors: PackedStringArray = accepted["errors"]
				if not errors.is_empty():
					_fail("parametersOnly record failed: %s" % errors)
					break
				if accepted["kind"] == "resource":
					var record: Dictionary = accepted["record"]
					if not view._receive_resource(record):
						_fail("parametersOnly inline resource failed")
				elif accepted["kind"] == "transaction":
					var need: Dictionary = applier.needed()
					var shaders: Array = need["shader_hashes"]
					var library: Array = need["library"]
					if not shaders.is_empty() or not library.is_empty():
						_fail("parametersOnly requested shader code")
					var stats: Dictionary = applier.apply_state(cache)
					if stats.has("error"):
						_fail("parametersOnly apply failed: %s" % stats["error"])
						break
					shader_sets += RsWire.as_int(stats["material_resources"]["shader_code_sets"])
					applied += 1
			_checked += 1
			# `draw-inline` has one additive CanvasItemMaterial, drawn from local text. Every other
			# shader in the two recordings stays withheld.
			var local_shaders: int = 1 if name == "draw-inline" else 0
			if shader_sets != local_shaders:
				_fail("parametersOnly set %d shaders in %s, want %d" % [shader_sets, name, local_shaders])
			if applied == 0:
				_fail("parametersOnly replay applied no transactions")
			view._dispose_applier()
			view.free()


func _check_static_shaders() -> void:
	var view := InputView.new()
	view.static_shaders = true
	root.add_child(view)
	view._new_applier()
	var applier: RsRustApplier = view.get("_applier")
	for on: bool in [true, false]:
		_checked += 1
		view.static_shaders = on
		if not applier.set_static_shaders(on):
			_fail("the core refused static shaders %s" % on)
	view._dispose_applier()
	view.free()


func _check_scripts() -> void:
	for file_name: String in DirAccess.get_files_at("res://"):
		if file_name.get_extension() != "gd":
			continue
		_checked += 1
		var script: Script = load("res://" + file_name)
		if script == null or not script.can_instantiate():
			_fail("res://%s does not load and compile" % file_name)


func _check_golden(dir: String) -> void:
	var parsed: Variant = JSON.parse_string(FileAccess.get_file_as_string(dir.path_join("index.json")))
	if not (parsed is Dictionary):
		_fail("%s/index.json is unreadable" % dir)
		return
	var index: Dictionary = parsed
	if index.get("protocol") != "render-stream/24":
		_fail("%s: not a golden-24 index" % dir)
		return
	for entry: Dictionary in index["valid"]:
		var name: String = entry["file"]
		var decoded: Dictionary = JSON.parse_string(FileAccess.get_file_as_string(dir.path_join(str(entry["decoded"]["file"]))))
		var expected: Array = decoded["records"]
		var data: PackedByteArray = FileAccess.get_file_as_bytes(dir.path_join(name))
		var split: Dictionary = RsWire.split_records(data)
		var records: Array[Dictionary] = split["records"]
		_checked += 1
		var errors: PackedStringArray = split["errors"]
		if not errors.is_empty() or records.size() != expected.size():
			_fail("%s: framed %d records, expected %d (%s)" % [name, records.size(), expected.size(), split["errors"]])
			continue
		var offset: int = 8
		for i: int in records.size():
			var size: int = RsWire.as_int(records[i]["byte_length"])
			var want: Dictionary = expected[i]
			_checked += 1
			if offset != RsWire.as_int(records[i]["offset"]) or offset != RsWire.as_int(want["offset"]) or size != RsWire.as_int(want["byte_length"]) or RsWire.sha256_hex(data.slice(offset, offset + size)) != want["sha256"]:
				_fail("%s record %d: unexpected offset, length or digest" % [name, i])
			offset += size
		if offset != data.size():
			_fail("%s: framing left bytes" % name)
	for entry: Dictionary in index["invalid"]:
		var code: String = entry["error"]
		if not FRAMING_CODES.has(code):
			continue
		var path: String = dir.path_join(str(entry["file"]))
		var split: Dictionary = RsWire.split_records(FileAccess.get_file_as_bytes(path))
		var errors: PackedStringArray = split["errors"]
		_checked += 1
		if errors.is_empty() or RsWire.code_of(errors[0]) != code:
			_fail("%s: expected framing code %s, got %s" % [path, code, errors])


func _check_canvas2d(golden_dir: String) -> void:
	var result: Dictionary = Canvas2dChecks.new().run(golden_dir)
	var count: int = result["checks"]
	var failures: Array[String] = result["failures"]
	_checked += count
	for failure: String in failures:
		_fail(failure)


## Exercise the dynamic GDExtension boundary, including packed array argument/return types.
func _check_native_queries() -> void:
	_checked += 1
	var load_error: String = RsRustApplier.load_core(RsRustApplier.DEFAULT_EXTENSION)
	if load_error != "":
		_fail("native query adapter unavailable: " + load_error)
		return
	var core: RefCounted = ClassDB.instantiate("RsCore")
	for method: String in ["set_hit_filters", "hit_test", "to_game"]:
		if not core.has_method(method):
			_fail("native query adapter missing " + method)
			return
	if core.call("hit_test", 10.0, 20.0) != -1:
		_fail("native hit_test before a session must return -1")
	var point: Variant = core.call("to_game", 10.0, 20.0)
	if not point is PackedFloat64Array or point != PackedFloat64Array([-1.0, 10.0, 20.0]):
		_fail("native to_game before a session has the wrong packed result")
	if core.call("set_hit_filters", PackedInt32Array([1]), PackedByteArray([1])) != "":
		_fail("native set_hit_filters rejected INPUT")
	if core.call("set_hit_filters", PackedInt32Array([1]), PackedByteArray()) == "":
		_fail("native set_hit_filters accepted mismatched lengths")
	if core.call("set_hit_filters", PackedInt32Array([1]), PackedByteArray([0])) == "":
		_fail("native set_hit_filters accepted an invalid filter")


## The same vectors cross the native String ABI as the Rust and browser tests.
func _check_protocol_helpers() -> void:
	var client := RsLiveClient.new()
	var path: String = ProjectSettings.globalize_path("res://../rs-core/src/client/vectors.json")
	var parsed: Variant = JSON.parse_string(FileAccess.get_file_as_string(path))
	if not parsed is Array:
		_fail("shared client vectors are unreadable")
		return
	var vectors: Array = parsed
	for value: Variant in vectors:
		var vector: Dictionary = value
		var operation: String = vector["op"]
		var input: String = vector["input"]
		var output: String = client.protocol_call(operation, input)
		_checked += 1
		if vector.has("error"):
			var error: Dictionary = JSON.parse_string(output)
			if error.get("error") != vector["error"]:
				_fail("shared client vector %s: wrong error" % vector["name"])
		elif output != vector["output"]:
			_fail("shared client vector %s: wrong output" % vector["name"])


func _check_resource_base() -> void:
	for value: Array in [
		["http://example.test", "http", "example.test", 80, "/resources/sha256/"],
		["https://example.test", "https", "example.test", 443, "/resources/sha256/"],
		["https://example.test:8443/prefix", "https", "example.test", 8443, "/prefix/resources/sha256/"],
		["http://[::1]:8080/prefix", "http", "::1", 8080, "/prefix/resources/sha256/"],
	]:
		var fetcher := RsResourceFetcher.new("", 0, "/resources/sha256/", 1000, 0)
		_checked += 1
		var base: String = value[0]
		if fetcher.configure_base(base) != OK or [fetcher.scheme, fetcher.host, fetcher.port, fetcher.path_prefix] != value.slice(1):
			_fail("resourceBase HTTPClient adaptation: " + base)
	for base: String in ["ws://example.test", "https://example.test:0", "https://example.test:65536", "/relative"]:
		var fetcher := RsResourceFetcher.new("", 0, "/resources/sha256/", 1000, 0)
		_checked += 1
		if fetcher.configure_base(base) == OK:
			_fail("resourceBase accepted invalid HTTPClient address")
		if fetcher.host != "" or fetcher.port != 0:
			_fail("resourceBase failure changed the fetcher")


class TapCore extends RefCounted:
	var point := PackedFloat64Array()
	var dispose_calls: int = 0

	func to_game(_x: float, _y: float) -> PackedFloat64Array:
		return point

	func counters() -> Dictionary:
		var out: Dictionary = {"rs_calls": 0, "created_rids": 0, "freed_by_apply": 0}
		for key: String in ["staged", "refused", "unstaged", "provided_staged", "provided_in_frame", "provided_in_frame_bytes", "staged_now"]:
			out["payloads_" + key] = 0
		return out

	func dispose() -> int:
		dispose_calls += 1
		return 0


func _check_tapped() -> void:
	var client := RsLiveClient.new()
	var core := TapCore.new()
	var events: Array[Dictionary] = []
	client.tapped.connect(func(screen: Vector2, item: int, game: Vector2) -> void:
		events.append({"screen": screen, "item": item, "game": game})
	)
	_checked += 1
	client.tap(Vector2(2, 3), core)
	if not events.is_empty():
		_fail("an empty coordinate mapping emitted tapped")
	_checked += 1
	core.point = PackedFloat64Array([7, 10, 20])
	client.tap(Vector2(2, 3), core)
	if events != [{"screen": Vector2(2, 3), "item": 7, "game": Vector2(10, 20)}]:
		_fail("tapped did not carry the mapped point and item")
	_checked += 1
	core.point = PackedFloat64Array([-1, 2, 3])
	client.tap(Vector2(2, 3), core)
	if events.size() != 2 or events[1]["item"] != -1:
		_fail("a bare point must emit tapped with item -1")


## Packs receive JSON numbers as FLOATs; the native boundary must accept and normalize them.
func _check_json_descriptor() -> void:
	var client := RsLiveClient.new()
	client.origin = "http://127.0.0.1:5190"
	var descriptor: Dictionary = JSON.parse_string('{"url":"/rs","resourceBase":"","token":null,"protocol":24,"presentation":[640,360]}')
	_checked += 1
	if typeof(descriptor["protocol"]) != TYPE_FLOAT:
		_fail("JSON descriptor fixture must exercise Godot FLOAT numbers")
	var result: Error = client.connect_descriptor(descriptor)
	_checked += 1
	if result != OK or client.descriptor != JSON.parse_string('{"url":"ws://127.0.0.1:5190/rs","resourceBase":"http://127.0.0.1:5190","token":null,"protocol":24,"presentation":[640,360]}'):
		_fail("JSON-parsed descriptor failed to resolve: " + client.last_error)
	_checked += 1
	var hello: Variant = JSON.parse_string(client._descriptor_hello)
	if not hello is Dictionary:
		_fail("JSON-parsed descriptor failed to construct hello")
		return
	var hello_dict: Dictionary = hello
	if hello_dict.get("protocol") != "render-stream/24" or hello_dict.get("credit_window") != 2:
		_fail("JSON-parsed descriptor failed to construct hello")
	if client.peer != null:
		client.peer.close()
	descriptor["protocol"] = 23
	_checked += 1
	if client.connect_descriptor(descriptor) != ERR_INVALID_PARAMETER:
		_fail("native descriptor accepted protocol 23")
		if client.peer != null:
			client.peer.close()


## WebTransport is opt-in: the descriptor's webTransport alone changes nothing. Nothing listens on
## the port; no check here waits for the connection.
func _check_web_transport_descriptor() -> void:
	var hash: String = "ab".repeat(32)
	var endpoint: Dictionary = {"url": "https://127.0.0.1:1/render-stream", "certificateHashes": [hash]}
	var descriptor: Dictionary = {"url": "ws://127.0.0.1:1/rs", "resourceBase": "", "token": null, "protocol": 24, "webTransport": endpoint}
	var plain := RsLiveClient.new()
	_checked += 1
	if plain.connect_descriptor(descriptor) != OK or plain.peer == null or plain.web_transport() != null:
		_fail("a descriptor with webTransport did not stay on WebSocket: " + plain.last_error)
	if plain.peer != null:
		plain.peer.close()

	var client := RsLiveClient.new()
	client.use_web_transport = true
	_checked += 1
	if client.connect_descriptor(descriptor) != OK or client.peer != null or client.web_transport() == null:
		_fail("opting in did not open WebTransport: " + client.last_error)
		return
	_checked += 1
	if client.url != endpoint["url"] or client.certificate_sha256 != hash or client.state() != WebSocketPeer.STATE_CONNECTING:
		_fail("WebTransport open: url %s, state %d" % [client.url, client.state()])
	_checked += 1
	if RsLiveClient.web_transport_url("https://h:1/p?a=1&protocol=old&b#f", "render-stream.24") != "https://h:1/p?a=1&b&protocol=render-stream.24":
		_fail("the subprotocol query")

	# A reconnect calls open() directly and stays on the same session object.
	var session: RefCounted = client.web_transport()
	var view := InputView.new()
	view.set("_client", client)
	view.set("_url", client.url)
	view.set("_inbound_bytes", client.inbound_buffer_bytes)
	_checked += 1
	if view._reopen_live_client() != OK or client.web_transport() != session or client.peer != null \
			or client.state() != WebSocketPeer.STATE_CONNECTING or client._descriptor_hello == "":
		_fail("a reconnect did not stay on WebTransport: " + client.last_error)
	view.free()

	# A standalone session (RS_RECEIVER_WT_URL) has no descriptor: its reopen must not hold the
	# https URL to RS_RECEIVER_URL's ws:// rules.
	var standalone := RsLiveClient.new()
	standalone.use_web_transport = true
	standalone.certificate_sha256 = hash
	_checked += 1
	var standalone_url: String = endpoint["url"]
	if standalone.open(standalone_url, client.inbound_buffer_bytes) != OK:
		_fail("opening WebTransport without a descriptor: " + standalone.last_error)
		return
	var standalone_view := InputView.new()
	standalone_view.set("_client", standalone)
	standalone_view.set("_url", standalone.url)
	standalone_view.set("_inbound_bytes", standalone.inbound_buffer_bytes)
	_checked += 1
	if standalone_view._reopen_live_client() != OK or standalone.web_transport() == null \
			or standalone.peer != null or standalone.state() != WebSocketPeer.STATE_CONNECTING:
		_fail("a standalone WebTransport session did not reopen: " + standalone.last_error)
	standalone_view.free()

	for refused: Dictionary in [{}, {"url": "https://127.0.0.1:1/render-stream"}]:
		var lacking: Dictionary = descriptor.duplicate()
		if refused.is_empty():
			lacking.erase("webTransport")
		else:
			lacking["webTransport"] = refused
		var client_without := RsLiveClient.new()
		client_without.use_web_transport = true
		_checked += 1
		if client_without.connect_descriptor(lacking) != ERR_INVALID_PARAMETER or not client_without.last_error.contains("certificateHashes") \
				or client_without.peer != null or client_without.web_transport() != null:
			_fail("opting in without hashes was not refused: " + client_without.last_error)

	var named := RsLiveClient.new()
	named.use_web_transport = true
	descriptor["webTransport"] = {"url": "https://localhost:1/render-stream", "certificateHashes": [hash]}
	_checked += 1
	if named.connect_descriptor(descriptor) == OK or not named.last_error.contains("not a name") or named.state() != WebSocketPeer.STATE_CLOSED:
		_fail("a host name was not refused at open: " + named.last_error)


## An applier whose renderer reports `limit`.
class LimitedApplier extends RsRustApplier:
	var limit: int = 0

	func max_texture_side() -> int:
		return limit


class InputView extends "res://receiver.gd":
	func _ready() -> void:
		set_process(false)


## A live socket the test drives: it stays in `socket`, and every open is accepted.
class ScriptedLiveClient extends RsLiveClient:
	var socket: WebSocketPeer.State = WebSocketPeer.STATE_CLOSED
	var opens: int = 0

	func open(_target_url: String, _inbound_bytes: int) -> Error:
		opens += 1
		return OK

	func poll() -> void:
		pass

	func state() -> WebSocketPeer.State:
		return socket

	func queue_descriptor_hello(_facts: Dictionary) -> void:
		pass


## Keep a failure instead of writing the report and quitting.
class ConnectView extends InputView:
	var failures: Array[String] = []

	func _fail(_seq: Variant, reason: String, _detail: String) -> void:
		failures.append(reason)
		_finished = true


## Leave the real _begin_apply HTTP transaction open without starting a network request.
class HeldHttpFetcher extends RsResourceFetcher:
	func poll() -> bool:
		return false


## Re-encode the /24 query fixture after changing its session and custom hit rects.
func _tap_meta(value: Variant) -> Variant:
	if value is Dictionary:
		var dict: Dictionary = value
		for key: String in dict:
			dict[key] = _tap_meta(dict[key])
	elif value is Array:
		var array: Array = value
		for index: int in array.size():
			array[index] = _tap_meta(array[index])
	elif RsWire.is_int(value):
		return RsWire.as_int(value)
	return value


func _tap_record(record: Dictionary) -> PackedByteArray:
	var meta: Dictionary = _tap_meta(record["meta"])
	var text: PackedByteArray = JSON.stringify(meta, "", false).to_utf8_buffer()
	var bytes := PackedByteArray()
	bytes.resize(8)
	bytes.encode_u32(4, text.size())
	bytes.append_array(text)
	var blocks: Array = record["blocks"]
	var count := PackedByteArray()
	count.resize(4)
	count.encode_u32(0, blocks.size())
	bytes.append_array(count)
	for index: int in blocks.size():
		var kind: String = meta["blocks"][index]["type"]
		var values: Array = [] if kind == "u8" and blocks[index] is Dictionary else blocks[index]
		assert(values.size() == RsWire.as_int(meta["blocks"][index]["count"]))
		var width: int = 8 if kind == "f64" else (1 if kind == "u8" else 4)
		var block := PackedByteArray()
		block.resize(4 + values.size() * width)
		block.encode_u32(0, values.size() * width)
		for at: int in values.size():
			var value: float = values[at]
			if kind == "f64":
				block.encode_double(4 + at * width, value)
			elif kind == "i32":
				block.encode_s32(4 + at * width, RsWire.as_int(values[at]))
			elif kind == "u8":
				block[4 + at] = RsWire.as_int(values[at])
			else:
				block.encode_float(4 + at * width, value)
		bytes.append_array(block)
	bytes.encode_u32(0, bytes.size() - 4)
	return bytes


## Localized input must use the host's presentation transform, even in a smaller receiver.
func _check_view_tap_presentation(fitted: bool = false) -> void:
	var path: String = ProjectSettings.globalize_path("res://../protocol/golden-24/draw-full.decoded.json")
	var fixture: Dictionary = JSON.parse_string(FileAccess.get_file_as_string(path))
	var session: Dictionary = fixture["records"][0]
	var viewport: Dictionary = session["meta"]["viewport"]
	viewport["logical_size"] = [1920, 1080]
	viewport["presentation_size"] = [960, 540]
	viewport["host_window_size"] = [960, 540]
	viewport["root_size_policy"] = "presentation"
	viewport["stretch"] = {"mode": "canvas_items", "aspect": "keep", "scale_mode": "fractional"}
	session["blocks"][2] = [0, 0, 1920, 1080]
	session["blocks"][3] = [0.5, 0, 0, 0.5, 0, 0]
	var transaction: Dictionary = fixture["records"][1]
	var items: Array = transaction["meta"]["items"]
	for index: int in items.size():
		transaction["meta"]["items"][index]["custom_rect"] = true
		var floats: Array = transaction["blocks"][0]
		# Only item 1 covers logical (120, 30); the faulty (80, 20) misses it.
		floats[18 * index + 14] = 110 if index == 0 else 1000
		floats[18 * index + 15] = 20
		floats[18 * index + 16] = 20
		floats[18 * index + 17] = 20
	var view := InputView.new()
	view.fit_presentation = fitted
	root.add_child(view)
	var saved_size: Vector2i = root.size
	root.size = Vector2i(640, 480) if fitted else Vector2i(640, 360)
	var applier := RsRustApplier.new(RID(), RID())
	var accepted: Dictionary = applier.accept_session(_tap_record(session), 0)
	var applied: Dictionary = applier.accept(_tap_record(transaction), 0)
	var session_errors: PackedStringArray = accepted["errors"]
	var apply_errors: PackedStringArray = applied["errors"]
	_checked += 1
	if not session_errors.is_empty() or not apply_errors.is_empty():
		_fail("tap presentation fixture rejected: %s / %s" % [accepted["errors"], applied["errors"]])
	else:
		view.set("_applier", applier)
		view.set("_last_applied_frame", 1)
		var blocks: Array = accepted["record"]["blocks"]
		view._adopt_presentation(viewport, blocks)
		var native: Object = applier.get("_core")
		native.call("set_hit_filters", PackedInt32Array([1, 2, 3, 4, 5]), PackedByteArray([1, 1, 1, 1, 1]))
		var events: Array[Dictionary] = []
		view.live_client().tapped.connect(func(screen: Vector2, item: int, game: Vector2) -> void:
			events.append({"screen": screen, "item": item, "game": game})
		)
		# Godot localizes receiver pixels (40, 10) to logical coordinates before dispatch.
		var local: Vector2 = root.get_final_transform().affine_inverse() * (Vector2(40, 70) if fitted else Vector2(40, 10))
		_checked += 1
		if not local.is_equal_approx(Vector2(120, 30)):
			_fail("tap fixture receiver transform did not localize (40, 10) to (120, 30): %s" % local)
		for touch: bool in [true, false]:
			var event: InputEvent
			if touch:
				var release := InputEventScreenTouch.new()
				release.position = local
				event = release
			else:
				var release := InputEventMouseButton.new()
				release.position = local
				release.button_index = MOUSE_BUTTON_LEFT
				event = release
			view._unhandled_input(event)
			_checked += 1
			var tapped: Dictionary = events.back() if not events.is_empty() else {}
			var screen: Vector2 = tapped.get("screen", Vector2.ZERO)
			var game: Vector2 = tapped.get("game", Vector2.ZERO)
			if events.size() != (1 if touch else 2) or tapped.get("item") != 1 or not screen.is_equal_approx(Vector2(60, 15)) or not game.is_equal_approx(Vector2(60, 15)):
				_fail("tap with different host/receiver presentations: %s" % str(events))
		if fitted:
			_checked += 1
			if root.content_scale_size != Vector2i(960, 540) or view.get_viewport() != root:
				_fail("fitted receiver must draw in the Window at host presentation size")
			var outside := InputEventScreenTouch.new()
			outside.position = root.get_final_transform().affine_inverse() * Vector2(40, 10)
			view._unhandled_input(outside)
			_checked += 1
			if events.size() != 2:
				_fail("letterbox release emitted tapped")
			root.size = Vector2i(1000, 360)
			var wide_local: Vector2 = root.get_final_transform().affine_inverse() * Vector2(220, 10)
			_checked += 1
			if not wide_local.is_equal_approx(Vector2(120, 30)):
				_fail("resized fitted receiver did not preserve host coordinates: %s" % wide_local)
			root.size = Vector2i(640, 480)
		# Accept another state, then hold its resource GETs while frame 1 remains on screen.
		transaction["meta"]["seq"] = 2
		transaction["meta"]["frame"] = 2
		applied = applier.accept(_tap_record(transaction), 0)
		apply_errors = applied["errors"]
		var fetcher := HeldHttpFetcher.new("127.0.0.1", 9, "/resources/sha256/", 1000, 60000)
		view.set("_fetcher", fetcher)
		var next_meta: Dictionary = transaction["meta"]
		view._begin_apply({"seq": 2}, next_meta, {})
		var pending: Dictionary = view.get("_pending_apply")
		_checked += 1
		if not apply_errors.is_empty() or pending.is_empty() or fetcher.done():
			_fail("tap fixture did not leave an HTTP apply pending")
		var before: int = events.size()
		var touch := InputEventScreenTouch.new()
		touch.position = local
		view._unhandled_input(touch)
		var mouse := InputEventMouseButton.new()
		mouse.position = local
		mouse.button_index = MOUSE_BUTTON_LEFT
		view._unhandled_input(mouse)
		_checked += 1
		if events.size() != before:
			_fail("pending HTTP apply emitted %d taps" % (events.size() - before))
		fetcher.cancel()
	root.global_canvas_transform = Transform2D.IDENTITY
	root.content_scale_mode = Window.CONTENT_SCALE_MODE_DISABLED
	root.content_scale_size = Vector2i.ZERO
	root.size = saved_size
	view.free()


## The host's black bars are outside its render target, even in a larger presentation.
func _check_host_letterbox_presentation(subviewport: bool) -> void:
	var fixture: Dictionary = JSON.parse_string(FileAccess.get_file_as_string("res://../protocol/golden-24/draw-full.decoded.json"))
	var session: Dictionary = fixture["records"][0]
	var declaration: Dictionary = session["meta"]["viewport"]
	declaration["logical_size"] = [640, 360]
	declaration["presentation_size"] = [960, 600]
	declaration["host_window_size"] = [960, 600]
	declaration["root_size_policy"] = "presentation"
	declaration["stretch"] = {"mode": "canvas_items", "aspect": "keep", "scale_mode": "fractional"}
	session["blocks"][2] = [0, 0, 640, 360]
	session["blocks"][3] = [1.5, 0, 0, 1.5, 0, 30]
	var transaction: Dictionary = fixture["records"][1]
	var items: Array = transaction["meta"]["items"]
	var floats: Array = transaction["blocks"][0]
	for index: int in items.size():
		items[index]["custom_rect"] = true
		floats[18 * index + 14] = 110 if index == 0 else 1000
		floats[18 * index + 15] = 20
		floats[18 * index + 16] = 20
		floats[18 * index + 17] = 20
	var saved_size: Vector2i = root.size
	root.size = Vector2i(960, 600)
	var target: Viewport = root
	if subviewport:
		var host := SubViewport.new()
		host.size = Vector2i(960, 600)
		root.add_child(host)
		target = host
	var view := InputView.new()
	view.fit_presentation = not subviewport
	target.add_child(view)
	var applier := RsRustApplier.new(RID(), RID())
	var accepted: Dictionary = applier.accept_session(_tap_record(session), 0)
	var errors: PackedStringArray = accepted["errors"]
	var applied: Dictionary = applier.accept(_tap_record(transaction), 0)
	var apply_errors: PackedStringArray = applied["errors"]
	errors.append_array(apply_errors)
	_checked += 1
	if not errors.is_empty():
		_fail("barred host fixture rejected: %s" % errors)
	else:
		view.set("_applier", applier)
		view.set("_last_applied_frame", 1)
		var blocks: Array = accepted["record"]["blocks"]
		var native: Object = applier.get("_core")
		native.call("set_hit_filters", PackedInt32Array([1, 2, 3, 4, 5]), PackedByteArray([1, 1, 1, 1, 1]))
		var events: Array[Dictionary] = []
		view.live_client().tapped.connect(func(screen: Vector2, item: int, game: Vector2) -> void:
			events.append({"screen": screen, "item": item, "game": game})
		)
		# Re-adoption on reconnect must retain the crop and margin-free canvas transform.
		view._adopt_presentation(declaration, blocks)
		for scale: float in [1.0, 0.5, 1.0]:
			view.backing_scale = scale
			_checked += 1
			var expected_target := Vector2i(Vector2(960, 540) * scale) if subviewport else Vector2i(960, 600)
			var actual_target: Vector2i = (target as SubViewport).size if subviewport else root.size
			if actual_target != expected_target:
				_fail("barred host target size at scale %s (SubViewport=%s): %s" % [scale, subviewport, actual_target])
			view._adopt_presentation(declaration, blocks)
			_checked += 1
			if target.get_visible_rect().size != Vector2(960, 540):
				_fail("barred host target includes host bars (SubViewport=%s, scale=%s): %s" % [subviewport, scale, target.get_visible_rect()])
			var outside: Vector2 = Vector2(100, -10)
			_checked += 1
			if target.get_visible_rect().has_point(target.global_canvas_transform * outside):
				_fail("barred host crop includes out-of-content geometry (SubViewport=%s)" % subviewport)
			_checked += 1
			if not (target.global_canvas_transform * Vector2(120, 30)).is_equal_approx(Vector2(180, 45)):
				_fail("barred host crop did not remove host margin (SubViewport=%s)" % subviewport)
			var input_pixel: Vector2 = Vector2(180, 45) * scale if subviewport else Vector2(180, 75)
			var inside: Vector2 = target.get_final_transform().affine_inverse() * input_pixel
			_checked += 1
			if not inside.is_equal_approx(Vector2(120, 30)):
				_fail("barred host input did not localize through the content target (SubViewport=%s): %s" % [subviewport, inside])
			for touch: bool in [true, false]:
				var release: InputEvent = InputEventScreenTouch.new() if touch else InputEventMouseButton.new()
				if release is InputEventMouseButton:
					var mouse: InputEventMouseButton = release
					mouse.button_index = MOUSE_BUTTON_LEFT
				release.set("position", outside) # Host presentation (150, 15), inside its upper bar.
				var before: int = events.size()
				view._unhandled_input(release)
				_checked += 1
				if events.size() != before:
					_fail("host-bar release emitted tapped (SubViewport=%s)" % subviewport)
				before = events.size()
				release.set("position", inside)
				view._unhandled_input(release)
				var tapped: Dictionary = events.back() if not events.is_empty() else {}
				var screen: Vector2 = tapped.get("screen", Vector2.ZERO)
				var game: Vector2 = tapped.get("game", Vector2.ZERO)
				_checked += 1
				if events.size() != before + 1 or tapped.get("item") != 1 or not screen.is_equal_approx(Vector2(180, 75)) or not game.is_equal_approx(Vector2(180, 75)):
					_fail("barred host tap lost full presentation coordinates (SubViewport=%s): %s" % [subviewport, events])
	view.free()
	if subviewport:
		target.free()
	root.global_canvas_transform = Transform2D.IDENTITY
	root.content_scale_mode = Window.CONTENT_SCALE_MODE_DISABLED
	root.content_scale_size = Vector2i.ZERO
	root.size = saved_size


## Wire float32 stretch products can fall on either side of the integer host target size.
func _check_fractional_host_content(subviewport: bool) -> void:
	for sizes: Array in [
		[Vector2i(1000, 600), Vector2i(1000, 562), Vector2(0, 19)],
		[Vector2i(733, 411), Vector2i(730, 411), Vector2(2, 0)],
	]:
		var window_size: Vector2i = sizes[0]
		var content_size: Vector2i = sizes[1]
		var margin: Vector2 = sizes[2]
		var fixture: Dictionary = JSON.parse_string(FileAccess.get_file_as_string("res://../protocol/golden-24/draw-full.decoded.json"))
		var session: Dictionary = fixture["records"][0]
		var declaration: Dictionary = session["meta"]["viewport"]
		declaration["logical_size"] = [1920, 1080]
		declaration["presentation_size"] = [window_size.x, window_size.y]
		declaration["host_window_size"] = [window_size.x, window_size.y]
		declaration["root_size_policy"] = "presentation"
		declaration["stretch"] = {"mode": "canvas_items", "aspect": "keep", "scale_mode": "fractional"}
		session["blocks"][2] = [0, 0, 1920, 1080]
		var wire_xform := PackedFloat32Array([content_size.x / 1920.0, 0, 0, content_size.y / 1080.0, margin.x, margin.y])
		session["blocks"][3] = Array(wire_xform)
		var saved_size: Vector2i = root.size
		root.size = window_size
		var target: Viewport = root
		if subviewport:
			var host := SubViewport.new()
			host.size = window_size
			root.add_child(host)
			target = host
		var view := InputView.new()
		view.fit_presentation = not subviewport
		target.add_child(view)
		var applier := RsRustApplier.new(RID(), RID())
		var accepted: Dictionary = applier.accept_session(_tap_record(session), 0)
		var errors: PackedStringArray = accepted["errors"]
		_checked += 1
		if not errors.is_empty():
			_fail("fractional host fixture rejected: %s" % errors)
		else:
			view.set("_applier", applier)
			view.set("_last_applied_frame", 1)
			var blocks: Array = accepted["record"]["blocks"]
			var events: Array[Dictionary] = []
			view.live_client().tapped.connect(func(screen: Vector2, _item: int, game: Vector2) -> void:
				events.append({"screen": screen, "game": game})
			)
			for adoption: int in 2:
				view._adopt_presentation(declaration, blocks)
				var visible_size: Vector2 = target.get_visible_rect().size
				_checked += 1
				if visible_size != Vector2(content_size):
					_fail("fractional host target size (SubViewport=%s, window=%s, adoption=%d): %s, expected %s" % [subviewport, window_size, adoption, visible_size, content_size])
				_checked += 1
				if not view.has_method("_expected_visible_size"):
					_fail("fractional host size check needs the receiver's expected-visible-size helper")
				elif view.call("_expected_visible_size", declaration, blocks) != visible_size:
					_fail("fractional host expected size differs from visible size (SubViewport=%s, window=%s)" % [subviewport, window_size])
				var release := InputEventScreenTouch.new()
				# Localize a pixel inside the content through the same transform as Godot input.
				var content_pixel: Vector2 = Vector2(100, 50)
				release.position = target.get_final_transform().affine_inverse() * (content_pixel if subviewport else content_pixel + margin)
				view._unhandled_input(release)
				var tapped: Dictionary = events.back() if not events.is_empty() else {}
				var screen: Vector2 = tapped.get("screen", Vector2.ZERO)
				var game: Vector2 = tapped.get("game", Vector2.ZERO)
				_checked += 1
				if events.size() != adoption + 1 or not screen.is_equal_approx(content_pixel + margin) or not game.is_equal_approx(content_pixel + margin):
					_fail("fractional host tap lost full presentation coordinates (SubViewport=%s, window=%s): %s" % [subviewport, window_size, events])
		view.free()
		if subviewport:
			target.free()
		root.global_canvas_transform = Transform2D.IDENTITY
		root.content_scale_mode = Window.CONTENT_SCALE_MODE_DISABLED
		root.content_scale_size = Vector2i.ZERO
		root.size = saved_size


## Touch input and its synthesized mouse event describe one physical release.
func _check_view_tapped() -> void:
	var view := InputView.new()
	root.add_child(view)
	var client: RsLiveClient = view.live_client()
	var core := TapCore.new()
	core.point = PackedFloat64Array([7, 10, 20])
	var applier := RsRustApplier.new(RID(), RID())
	applier.set("_core", core)
	view.set("_applier", applier)
	var events: Array[int] = []
	client.tapped.connect(func(_screen: Vector2, item: int, _game: Vector2) -> void:
		events.append(item)
	)
	var touch := InputEventScreenTouch.new()
	touch.position = Vector2(2, 3)
	touch.pressed = false
	view._unhandled_input(touch)
	_checked += 1
	if not events.is_empty():
		_fail("touch before first presented frame emitted tapped")
	events.clear()
	var early_mouse := InputEventMouseButton.new()
	early_mouse.position = touch.position
	early_mouse.button_index = MOUSE_BUTTON_LEFT
	view._unhandled_input(early_mouse)
	_checked += 1
	if not events.is_empty():
		_fail("mouse before first presented frame emitted tapped")
	events.clear()
	view.set("_last_applied_frame", 1)
	view._unhandled_input(touch)
	var mouse := InputEventMouseButton.new()
	mouse.position = touch.position
	mouse.button_index = MOUSE_BUTTON_LEFT
	mouse.pressed = false
	mouse.device = InputEvent.DEVICE_ID_EMULATION
	view._unhandled_input(mouse)
	_checked += 1
	if events != [7]:
		_fail("one touch plus emulated mouse must emit one tapped (got %d)" % events.size())
	mouse.device = 0
	view._unhandled_input(mouse)
	_checked += 1
	if events != [7, 7]:
		_fail("a real left mouse release must still emit one tapped (got %d total)" % events.size())
	view.free()
	_checked += 1
	if core.dispose_calls != 1:
		_fail("receiver tree exit must dispose its core once")


## The native receiver offers and announces /24 and refuses unsupported versions.
func _check_live_hello() -> void:
	var saved: Dictionary = {}
	for key: String in ["RS_RECEIVER_PROTOCOL", "RS_RECEIVER_CREDIT_WINDOW", "RS_RECEIVER_LIVE_CODING", "RS_RECEIVER_MANIFEST_SHA256"]:
		saved[key] = OS.get_environment(key) if OS.has_environment(key) else null
		OS.unset_environment(key)
	var view := InputView.new()
	var client: RsLiveClient = view.live_client()
	_checked += 1
	if not view._parse_wire_env() or view._native_hello_facts().get("protocol") != 24:
		_fail("native receiver must default to protocol 24")
	for version: String in ["11", "23", "25"]:
		OS.set_environment("RS_RECEIVER_PROTOCOL", version)
		_checked += 1
		if view._parse_wire_env():
			_fail("native receiver accepted unsupported protocol " + version)
	OS.set_environment("RS_RECEIVER_PROTOCOL", "24")
	_checked += 1
	if view._parse_wire_env():
		var opened: Error = client.open("ws://127.0.0.1:1/rs", 16777216)
		_checked += 1
		if opened != OK or client.peer.supported_protocols != PackedStringArray(["render-stream.24"]):
			_fail("live subprotocol disagrees with protocol 24")
		var hello: Dictionary = JSON.parse_string(client.protocol_call("client_hello", JSON.stringify(view._native_hello_facts())))
		_checked += 1
		if hello.get("protocol") != "render-stream/24":
			_fail("live hello for /24 sent %s" % str(hello.get("protocol")))
		client.peer.close()
	else:
		_fail("native receiver refused protocol 24")
	view.free()
	for key: String in saved:
		if saved[key] == null:
			OS.unset_environment(key)
		else:
			OS.set_environment(key, str(saved[key]))


func _check_connect_clock() -> void:
	var view := InputView.new()
	view._start_connect_clock(0)
	_checked += 1
	if view._connect_timed_out(11000):
		_fail("one 11 s gap used up the connect timeout")
	for case: Array in [[16, 10016], [60000, 660000]]:
		var step: int = case[0]
		var expected: int = case[1]
		view._start_connect_clock(0)
		var at: int = step
		while at < expected * 2 and not view._connect_timed_out(at):
			at += step
		_checked += 1
		if at != expected:
			_fail("callbacks %d ms apart timed out at %d, expected %d" % [step, at, expected])
	view.free()


## A view waiting for a reconnect, its socket refused.
func _reconnecting_view(client: ScriptedLiveClient) -> ConnectView:
	var view := ConnectView.new()
	# A descriptor connection sends its hello from the client, so no real socket is written.
	client.descriptor = {"url": "ws://127.0.0.1:1/rs"}
	client.peer = WebSocketPeer.new()
	view.set("_client", client)
	view.set("_live_phase", "connecting")
	view.set("_reconnecting", true)
	view.set("_reconnect_record", {"connect_attempts": 1, "opened_us": null})
	view._start_connect_clock(Time.get_ticks_msec())
	return view


## One frame callback a minute after the last, which counts as exactly one second.
func _slow_connect_frame(view: ConnectView) -> void:
	view.set("_connect_counted_msec", Time.get_ticks_msec() - 60000)
	view._process_live()


func _check_reconnect_total() -> void:
	var refused := ScriptedLiveClient.new()
	var view: ConnectView = _reconnecting_view(refused)
	for i: int in 10:
		_slow_connect_frame(view)
	_checked += 1
	if not view.failures.is_empty() or refused.opens != 10:
		_fail("ten refused seconds: failures %s, %d retries" % [str(view.failures), refused.opens])
	_slow_connect_frame(view)
	_checked += 1
	if view.failures != ["live-connect-failed"] or refused.opens != 10:
		_fail("refused retries did not share one timeout: failures %s, %d retries" % [str(view.failures), refused.opens])
	view.free()

	var late := ScriptedLiveClient.new()
	view = _reconnecting_view(late)
	var applier := RsRustApplier.new(RID(), RID())
	view.set("_applier", applier)
	for i: int in 9:
		_slow_connect_frame(view)
	late.socket = WebSocketPeer.STATE_OPEN
	_slow_connect_frame(view)
	_checked += 1
	if not view.failures.is_empty() or view.get("_live_phase") != "streaming" or late.opens != 9:
		_fail("a reconnect refused nine times did not then open: failures %s, phase %s, %d retries" % [str(view.failures), str(view.get("_live_phase")), late.opens])
	applier.dispose()
	view.free()


## A live texture whose ASTC is pending is loading: nothing is needed for it and its transaction
## applies. The settled variant then uploads, or (`refused`: a body its entry does not describe) falls
## back to decoded.
func _check_pending_astc(refused: bool) -> void:
	const DECODED := "524bb5df83fffab2bd29cd43f1a470032fbca3c70481bba9329e17ae4684a6a1"
	const ASTC := "9df8c6ef300618c4992f56bed1ef825632a143db1b960e8f50ce939b1c557156"
	var base: String = ProjectSettings.globalize_path("res://../protocol/golden-24").simplify_path()
	var data: PackedByteArray = FileAccess.get_file_as_bytes(base.path_join("astc-pending-ready.rs24"))
	var records: Array[Dictionary] = RsWire.split_records(data)["records"]
	var view := InputView.new()
	root.add_child(view)
	view._new_applier()
	view._init_report("file")
	var applier: RsRustApplier = view.get("_applier")
	var cache: RsResourceCache = view.get("_cache")
	_checked += 1
	if applier.set_delivery("block,astc,uastc,decoded", "etc2,astc") != "":
		_fail("the core refused the astc preference")
	var session: Dictionary = applier.accept_session(data, RsWire.as_int(records[0]["offset"]))
	if session["kind"] != "session":
		_fail("pending astc session failed: %s" % session["errors"])
	applier.begin_session()
	for seq: int in [1, 2]:
		var accepted: Dictionary = applier.accept(data, RsWire.as_int(records[seq]["offset"]))
		var errors: PackedStringArray = accepted["errors"]
		if not errors.is_empty():
			_fail("pending astc seq %d failed: %s" % [seq, errors])
			break
		var hashes: Array = applier.needed()["hashes"]
		_checked += 1
		if hashes.has(DECODED) or hashes.has(ASTC) != (seq == 2):
			_fail("pending astc seq %d needs %s" % [seq, hashes])
		for value: Variant in hashes:
			var hash: String = value
			cache.add_inline(hash, FileAccess.get_file_as_bytes(base.path_join("sha256").path_join(hash + ".grt")))
		if seq == 2 and refused:
			cache.add_inline(DECODED, FileAccess.get_file_as_bytes(base.path_join("sha256").path_join(DECODED + ".grt")))
			var memory: Dictionary = cache.get("_memory")
			memory[ASTC] = memory[DECODED]
		var rows: Array[Dictionary] = applier.screen_variants(cache)
		_checked += 1
		if rows.size() != (1 if seq == 2 and refused else 0):
			_fail("pending astc seq %d refused %s" % [seq, rows])
		if not rows.is_empty() and applier.needed()["hashes"] != [DECODED]:
			_fail("a refused astc variant needs %s" % [applier.needed()["hashes"]])
		var stats: Dictionary = applier.apply_state(cache)
		if stats.has("error"):
			_fail("pending astc seq %d did not apply: %s" % [seq, stats["error"]])
			break
		var unsupported: Array = stats["unsupported_commands"]
		var skipped: int = stats["resources"]["skipped_commands"]
		_checked += 1
		if not unsupported.is_empty() or skipped != 0:
			_fail("pending astc seq %d reported %d skipped commands: %s" % [seq, skipped, unsupported])
		var uploads: Array = stats["uploads"]
		var uploaded: Array = uploads.map(func(row: Dictionary) -> String: return str(row["hash"]))
		_checked += 1
		if uploaded != ([] if seq == 1 else [DECODED if refused else ASTC]):
			_fail("pending astc seq %d uploaded %s" % [seq, uploaded])
	view._dispose_applier()
	view.free()


## Godot refuses the settled variant's image: the texture is not resident from it (a creation), or
## keeps what it held (`replacement`), and one more apply of the same state uploads decoded.
func _check_refused_astc_upload(replacement: bool) -> void:
	const DECODED := "524bb5df83fffab2bd29cd43f1a470032fbca3c70481bba9329e17ae4684a6a1"
	const ASTC := "9df8c6ef300618c4992f56bed1ef825632a143db1b960e8f50ce939b1c557156"
	var base: String = ProjectSettings.globalize_path("res://../protocol/golden-24").simplify_path()
	var data: PackedByteArray = FileAccess.get_file_as_bytes(base.path_join("astc-pending-ready.rs24"))
	var records: Array[Dictionary] = RsWire.split_records(data)["records"]
	var view := InputView.new()
	root.add_child(view)
	view._new_applier()
	view._init_report("file")
	var applier: RsRustApplier = view.get("_applier")
	var cache: RsResourceCache = view.get("_cache")
	for hash: String in [DECODED, ASTC]:
		cache.add_inline(hash, FileAccess.get_file_as_bytes(base.path_join("sha256").path_join(hash + ".grt")))
	applier.sabotage = "short-astc-image"
	applier.accept_session(data, RsWire.as_int(records[0]["offset"]))
	applier.begin_session()
	# Decoded is resident before ASTC replaces it when the first transaction did not wait.
	applier.set_delivery("decoded" if replacement else "astc,decoded", "etc2,astc")
	for seq: int in [1, 2]:
		if seq == 2:
			applier.set_delivery("astc,decoded", "etc2,astc")
			applier.set_variant_upgrade(true)
		applier.accept(data, RsWire.as_int(records[seq]["offset"]))
		_checked += 1
		if not view._fetch_and_apply(0, seq)["ok"]:
			_fail("refused astc upload: seq %d did not apply" % seq)
	_checked += 2
	var fallbacks: Array = view.get("_variant_fallbacks")
	if not view.get("_fallback_due") or fallbacks.size() != 1 or fallbacks[0]["hash"] != ASTC:
		_fail("a refused astc upload asked for no fallback: %s" % [fallbacks])
	var needed: Array = applier.needed()["hashes"]
	if needed != [DECODED]:
		_fail("a refused astc upload needs %s" % [needed])
	var applied: Dictionary = view._fetch_and_apply(0, 2)
	var uploads: Array = applied["stats"]["uploads"]
	var rows: Array = uploads.map(func(row: Dictionary) -> Array: return [row["hash"], row["op"]])
	_checked += 2
	if rows != [[DECODED, "replace" if replacement else "create"]]:
		_fail("a refused astc upload (replacement %s) recovered with %s" % [replacement, rows])
	needed = applier.needed()["hashes"]
	if view.get("_fallback_due") or not needed.is_empty():
		_fail("a recovered texture still waits for %s" % [needed])
	view._dispose_applier()
	view.free()


## A 5000x3 image whose reduced 4096x2 variant settles before its full one. Each texture limit takes
## its own body, once, after waiting for nothing else; the drawn size stays 5000x3.
func _check_astc_limit() -> void:
	const DECODED := "f36bd04f4098d1faec24c05f89e56f7e9b14bb44bdda8e2808eaa421573d6df4"
	const FULL := "0ba9ae0765a2fce565f299e4d750341ab3ed83bcdde806d451dd635fb0f20246"
	const REDUCED := "dcb552fefe6d32ad558c728da2e9470955909aad5206a03b728f2505c4649586"
	var base: String = ProjectSettings.globalize_path("res://../protocol/golden-24").simplify_path()
	var data: PackedByteArray = FileAccess.get_file_as_bytes(base.path_join("astc4096-pending-both.rs24"))
	var records: Array[Dictionary] = RsWire.split_records(data)["records"]
	# The limit, then the uploads of each transaction.
	for row: Array in [[2048, [[DECODED], [], []]], [4096, [[], [REDUCED], []]], [8192, [[], [], [FULL]]]]:
		var limit: int = row[0]
		var view := InputView.new()
		root.add_child(view)
		view._new_applier()
		view._init_report("file")
		view.set("_gpu_formats", "etc2,astc")
		view.set("_max_texture_side", limit)
		var applier: RsRustApplier = view.get("_applier")
		var cache: RsResourceCache = view.get("_cache")
		var stated: String = view._hello_texture_encodings()
		_checked += 1
		if stated != "block,astc,astcmax%d,uastc,decoded" % limit or applier.set_delivery(stated, "etc2,astc") != "":
			_fail("limit %d stated %s" % [limit, stated])
		applier.accept_session(data, RsWire.as_int(records[0]["offset"]))
		applier.begin_session()
		for seq: int in [1, 2, 3]:
			applier.accept(data, RsWire.as_int(records[seq]["offset"]))
			var expected: Array = row[1][seq - 1]
			var hashes: Array = applier.needed()["hashes"]
			var known: Array = hashes.filter(func(hash: String) -> bool: return hash in [DECODED, FULL, REDUCED])
			_checked += 1
			if known != expected:
				_fail("limit %d, seq %d needs %s" % [limit, seq, hashes])
			for value: Variant in hashes:
				var hash: String = value
				cache.add_inline(hash, FileAccess.get_file_as_bytes(base.path_join("sha256").path_join(hash + ".grt")))
			_checked += 1
			if not applier.screen_variants(cache).is_empty():
				_fail("limit %d, seq %d refused a variant that fits" % [limit, seq])
			var stats: Dictionary = applier.apply_state(cache)
			if stats.has("error"):
				_fail("limit %d, seq %d did not apply: %s" % [limit, seq, stats["error"]])
				break
			var rows: Array = stats["uploads"]
			var uploaded: Array = rows.map(func(upload: Dictionary) -> String: return str(upload["hash"]))
			var refused: Array = stats["refused_uploads"]
			_checked += 1
			if uploaded.filter(func(hash: String) -> bool: return hash in [DECODED, FULL, REDUCED]) != expected or not refused.is_empty():
				_fail("limit %d, seq %d uploaded %s, refused %s" % [limit, seq, uploaded, refused])
		view._dispose_applier()
		view.free()


## With ASTC masked the hello states no limit, but the core still skips a block over it: the golden's
## 16x16 image lists a DXT5 block. The limit goes the receiver's own way, from the renderer's answer.
func _check_masked_astc_limit() -> void:
	const DECODED := "bcc010178a1b6a9be042937b35b5213d1062f6a456202704ba21d7a4a3172d8d"
	const BLOCK := "c5389bc4c39e22a05e572659b3a045dbc76d8d88bb19ce177a0cd61c3b8f48b6"
	var base: String = ProjectSettings.globalize_path("res://../protocol/golden-24").simplify_path()
	var data: PackedByteArray = FileAccess.get_file_as_bytes(base.path_join("astc-block.rs24"))
	var records: Array[Dictionary] = RsWire.split_records(data)["records"]
	for row: Array in [[8, DECODED], [16, BLOCK], [0, BLOCK]]:
		var view := InputView.new()
		root.add_child(view)
		var limit: int = row[0]
		var applier := LimitedApplier.new(root.get_viewport_rid(), root.find_world_2d().canvas)
		applier.limit = limit
		view.set("_applier", applier)
		view._apply_delivery()
		# Headless detects no GPU format.
		applier.set_delivery("block,decoded", "s3tc")
		applier.accept_session(data, RsWire.as_int(records[0]["offset"]))
		applier.begin_session()
		# Three carried bodies, then the transaction.
		for index: int in [1, 2, 3, 4]:
			applier.accept(data, RsWire.as_int(records[index]["offset"]))
		var hashes: Array = applier.needed()["hashes"]
		_checked += 1
		if not hashes.has(row[1]) or hashes.has(BLOCK if row[1] == DECODED else DECODED):
			_fail("a block under a limit of %d needs %s" % [limit, hashes])
		view._dispose_applier()
		view.free()


func _check_native_hello_delivery() -> void:
	var saved: Dictionary = {}
	for key: String in ["RS_RECEIVER_TEXTURE_ENCODINGS", "RS_RECEIVER_GPU_FORMAT_MASK", "RS_RECEIVER_VARIANT_POLICY"]:
		saved[key] = OS.get_environment(key) if OS.has_environment(key) else null
	OS.set_environment("RS_RECEIVER_VARIANT_POLICY", "keep")
	OS.set_environment("RS_RECEIVER_TEXTURE_ENCODINGS", "etc1s,uastc,block,decoded")
	OS.set_environment("RS_RECEIVER_GPU_FORMAT_MASK", "s3tc,bptc,rgtc")
	var view := InputView.new()
	root.add_child(view)
	_checked += 1
	if not view._parse_delivery_env():
		_fail("native hello delivery configuration was refused")
	# Supply a partially masked result on headless renderers that detect no GPU formats.
	view.set("_gpu_formats", "etc2,astc")
	var facts: Dictionary = view._native_hello_facts()
	_checked += 1
	if facts.get("gpuFormats") != "etc2,astc":
		_fail("native hello GPU formats after masking: expected etc2,astc, got %s" % str(facts.get("gpuFormats")))
	_checked += 1
	if facts.get("textureEncodings") != "uastc,block,decoded":
		_fail("native hello texture preference: expected uastc,block,decoded, got %s" % str(facts.get("textureEncodings")))
	# The default offers astc exactly when the effective formats list it.
	OS.unset_environment("RS_RECEIVER_TEXTURE_ENCODINGS")
	for row: Array in [["etc2,astc", "block,astc,uastc,decoded", 0], ["etc2,astc", "block,astc,astcmax4096,uastc,decoded", 4096],
			["s3tc,bptc,rgtc", "block,uastc,decoded", 4096], ["none", "uastc,decoded", 4096]]:
		var formats_view := InputView.new()
		root.add_child(formats_view)
		formats_view.set("_gpu_formats", row[0])
		formats_view.set("_max_texture_side", row[2])
		_checked += 1
		var offered: Variant = formats_view._native_hello_facts().get("textureEncodings")
		if offered != row[1]:
			_fail("native hello default with %s: expected %s, got %s" % [row[0], row[1], offered])
		formats_view.free()
	OS.set_environment("RS_RECEIVER_TEXTURE_ENCODINGS", "decoded,block,uastc")
	_checked += 1
	if not view._parse_delivery_env() or view._native_hello_facts().get("textureEncodings") != "decoded":
		_fail("native hello must stop listing encodings at decoded")
	OS.set_environment("RS_RECEIVER_TEXTURE_ENCODINGS", "block")
	_checked += 1
	if not view._parse_delivery_env() or view._native_hello_facts().get("textureEncodings") != "block,decoded":
		_fail("native hello with block support must also advertise the decoded fallback")
	OS.set_environment("RS_RECEIVER_GPU_FORMAT_MASK", "s3tc,bptc,rgtc,etc2,astc")
	_checked += 1
	if not view._parse_delivery_env():
		_fail("native hello full GPU format mask was refused")
	view._new_applier()
	facts = view._native_hello_facts()
	_checked += 1
	if facts.get("gpuFormats") != "none" or facts.get("textureEncodings") != "decoded":
		_fail("native hello after masking every GPU format: expected decoded / none, got %s / %s" % [facts.get("textureEncodings"), facts.get("gpuFormats")])
	OS.set_environment("RS_RECEIVER_TEXTURE_ENCODINGS", "uastc")
	_checked += 1
	if not view._parse_delivery_env() or view._native_hello_facts().get("textureEncodings") != "uastc,decoded":
		_fail("native hello with uastc must also advertise the decoded fallback")
	view.free()

	var data: PackedByteArray = FileAccess.get_file_as_bytes("res://../protocol/golden-24/scene-inline.rs24")
	var records: Array[Dictionary] = RsWire.split_records(data)["records"]
	# Keep every GPU family masked so the default preference has no usable block path.
	for preference: String in ["decoded,block,uastc", ""]:
		if preference.is_empty():
			OS.unset_environment("RS_RECEIVER_TEXTURE_ENCODINGS")
		else:
			OS.set_environment("RS_RECEIVER_TEXTURE_ENCODINGS", preference)
		var report_view := InputView.new()
		root.add_child(report_view)
		var label: String = preference if not preference.is_empty() else "default"
		_checked += 1
		if not report_view._parse_delivery_env():
			_fail("texture delivery report configuration refused %s" % label)
			report_view.free()
			continue
		report_view._new_applier()
		report_view._init_report("file")
		var accepted: Dictionary = report_view._accept_session(data, RsWire.as_int(records[0]["offset"]))
		_checked += 1
		if accepted.get("kind") != "session":
			_fail("texture delivery report session rejected for %s: %s" % [label, accepted.get("errors")])
		var report: Dictionary = report_view.get("_report")
		var stated: String = report["receiver"]["texture_delivery"]["texture_encodings"]
		var hello: Dictionary = JSON.parse_string(report_view.live_client().protocol_call(
			"client_hello", JSON.stringify(report_view._native_hello_facts())))
		var offered: String = hello.get("texture_encodings", "")
		_checked += 1
		if stated != offered:
			_fail("texture delivery report for %s: %s, native hello: %s" % [label, stated, offered])
		report_view.free()
	for key: String in saved:
		if saved[key] == null:
			OS.unset_environment(key)
		else:
			OS.set_environment(key, str(saved[key]))


## Full evidence stays byte-identical; opting out crosses the GDScript/C++/C boundary.
func _check_digest_policies() -> void:
	var data: PackedByteArray = FileAccess.get_file_as_bytes("res://../protocol/golden-24/scene-full.rs24")
	var records: Array[Dictionary] = RsWire.split_records(data)["records"]
	var core: RefCounted = ClassDB.instantiate("RsCore")
	for policy: int in [0, 1, 2]:
		_checked += 1
		if not core.call("set_digest_policy", policy):
			_fail("digest policy %d rejected" % policy)
		if core.call("set_digest_policy", 3):
			_fail("invalid digest policy accepted")
		for i: int in range(records.size()):
			var offset: int = RsWire.as_int(records[i]["offset"])
			var out: Dictionary = core.call("session", data, offset, 24) if i == 0 else core.call("accept", data, offset)
			_checked += 1
			var errors: PackedStringArray = out["errors"]
			if not errors.is_empty():
				_fail("digest policy %d rejected golden-24 record %d" % [policy, i])
			var expected: String = RsWire.sha256_hex(data.slice(offset, offset + RsWire.as_int(records[i]["byte_length"]))) if policy == 0 else ""
			if out["record"]["sha256"] != expected:
				_fail("digest policy %d: record %d digest changed" % [policy, i])
	# The compatibility setter must replace Never in both directions.
	for deferred: bool in [true, false]:
		core.call("set_digest_deferred", deferred)
		var out: Dictionary = core.call("session", data, RsWire.as_int(records[0]["offset"]), 24)
		_checked += 1
		if (out["record"]["sha256"] == "") != deferred:
			_fail("legacy digest setter did not replace policy")
	var receiver_script: GDScript = load("res://receiver.gd")
	var receiver: Node = receiver_script.new()
	var old_log: String = OS.get_environment("RS_RECEIVER_LOG")
	var old_digest: String = OS.get_environment("RS_RECEIVER_DIGEST")
	for mode: String in ["full", "summary"]:
		OS.set_environment("RS_RECEIVER_LOG", mode)
		for digest: String in ["", "inline", "none"]:
			OS.set_environment("RS_RECEIVER_DIGEST", digest)
			for with_states: bool in [false, true]:
				var states: Array[int] = []
				if with_states:
					states.append(1)
				receiver.set("_state_seqs", states)
				_checked += 1
				var ok: bool = receiver.call("_parse_perf_env")
				var expected: bool = digest == "none" or (digest == "" and mode == "summary" and states.is_empty())
				if not ok or receiver.get("_digest_none") != expected:
					_fail("receiver digest selection %s/%s/%s" % [mode, digest, states])
	# Live shot windows request state dumps without populating the file-mode state seqs.
	var no_states: Array[int] = []
	var windows: Array[Dictionary] = [{"step": 1, "from": 1, "to": 2, "shot": false}]
	receiver.set("_state_seqs", no_states)
	receiver.set("_windows", windows)
	OS.set_environment("RS_RECEIVER_LOG", "summary")
	for digest: String in ["", "none"]:
		OS.set_environment("RS_RECEIVER_DIGEST", digest)
		_checked += 1
		var ok: bool = receiver.call("_parse_perf_env")
		if not ok or receiver.get("_digest_none") != (digest == "none"):
			_fail("receiver shot-window digest selection %s" % (digest if digest != "" else "default"))
	windows.clear()
	receiver.set("_windows", windows)
	OS.set_environment("RS_RECEIVER_LOG", old_log)
	OS.set_environment("RS_RECEIVER_DIGEST", old_digest)
	receiver.free()


## The receiver selects counts at creation; the native Variant tree preserves totals in both modes.
func _check_summary_uploads() -> void:
	var data: PackedByteArray = FileAccess.get_file_as_bytes("res://../protocol/golden-24/scene-inline.rs24")
	var records: Array[Dictionary] = RsWire.split_records(data)["records"]
	var full_stats: Array[Dictionary] = []
	var full_totals: Dictionary = {}
	var texture_rows: int = 0
	var mesh_rows: int = 0
	for mode: String in ["full", "summary"]:
		var view := InputView.new()
		root.add_child(view)
		view.set("_log_mode", mode)
		view._new_applier()
		var applier: RsRustApplier = view.get("_applier")
		var session: Dictionary = applier.accept_session(data, RsWire.as_int(records[0]["offset"]))
		_checked += 1
		if session["kind"] != "session":
			_fail("%s upload test session rejected" % mode)
			view.free()
			return
		applier.begin_session()
		var transaction: int = 0
		for i: int in range(1, records.size()):
			var accepted: Dictionary = applier.accept(data, RsWire.as_int(records[i]["offset"]))
			_checked += 1
			var errors: PackedStringArray = accepted["errors"]
			if not errors.is_empty():
				_fail("%s upload test record %d rejected: %s" % [mode, i, errors])
				break
			if accepted["kind"] == "resource":
				var record: Dictionary = accepted["record"]
				if not view._receive_resource(record):
					_fail("%s upload test resource rejected" % mode)
				continue
			if accepted["kind"] != "transaction":
				continue
			var applied: Dictionary = view._fetch_and_apply(1, applier.last_seq)
			_checked += 1
			if not applied["ok"]:
				_fail("%s upload test apply failed" % mode)
				break
			var stats: Dictionary = applied["stats"]
			if mode == "full":
				if not stats["uploads"] is Array or not stats["mesh_uploads"] is Array:
					_fail("full upload evidence must contain row arrays")
					break
				var uploads: Array = stats["uploads"]
				var meshes: Array = stats["mesh_uploads"]
				texture_rows += uploads.size()
				mesh_rows += meshes.size()
				var count: int = 0
				for upload: Dictionary in uploads:
					if upload["op"] != "placeholder":
						count += 1
				stats["uploads"] = uploads.size()
				stats["mesh_uploads"] = meshes.size()
				stats["upload_count"] = count
				full_stats.append(stats)
			elif transaction >= full_stats.size() or stats != full_stats[transaction]:
				_fail("summary apply %d must replace only upload rows with counts" % transaction)
			transaction += 1
		var totals: Dictionary = view.get("_summary")
		_checked += 1
		if mode == "full":
			full_totals = totals.duplicate()
		elif totals != full_totals or transaction != full_stats.size():
			_fail("summary upload totals must equal full-mode totals")
		applier.dispose()
		view.free()
	_checked += 1
	if texture_rows == 0 or mesh_rows == 0:
		_fail("upload count fixture must exercise texture and mesh uploads")


## A hosted receiver must never change the ancestor window's stretch or input mapping.
func _check_subviewport_presentation() -> void:
	var host := SubViewport.new()
	host.size = Vector2i(960, 540)
	root.add_child(host)
	var view := InputView.new()
	host.add_child(view)
	var before: Transform2D = root.get_final_transform()
	var before_size: Vector2i = root.content_scale_size
	var before_mode: Window.ContentScaleMode = root.content_scale_mode
	var session: Dictionary = {
		"logical_size": [1920, 1080], "presentation_size": [960, 540],
		"font_oversampling": 1.0,
		"stretch": {"mode": "canvas_items", "aspect": "keep", "scale_mode": "fractional"},
	}
	var blocks: Array = [PackedFloat32Array(), PackedFloat32Array(), PackedFloat32Array([0, 0, 1920, 1080]), PackedFloat32Array([0.5, 0, 0, 0.5, 0, 0]), PackedFloat32Array([1])]
	view._adopt_presentation(session, blocks)
	_checked += 1
	if root.get_final_transform() != before or root.content_scale_size != before_size or root.content_scale_mode != before_mode:
		_fail("SubViewport receiver changed ancestor window stretch")
	_checked += 1
	if not (host.get_final_transform() * Vector2(120, 30)).is_equal_approx(Vector2(60, 15)):
		_fail("SubViewport receiver did not apply the host presentation transform locally")
	# Also accept the scale before session adoption, including disabled stretch.
	for mode: String in ["canvas_items", "disabled"]:
		var scaled_host := SubViewport.new()
		scaled_host.size = Vector2i(960, 540)
		root.add_child(scaled_host)
		var scaled_view := InputView.new()
		scaled_view.backing_scale = 0.5
		if mode == "disabled":
			scaled_host.size = Vector2i(800, 450)
			scaled_host.size_2d_override = Vector2i(960, 540)
			scaled_host.size_2d_override_stretch = true
			scaled_host.global_canvas_transform = Transform2D(0.0, Vector2(12, 20))
			session["logical_size"] = [960, 540]
			session["stretch"]["mode"] = mode
			blocks[2] = PackedFloat32Array([0, 0, 960, 540])
			blocks[3] = PackedFloat32Array([1, 0, 0, 1, 0, 0])
		var unscaled_size: Vector2i = scaled_host.size
		var unscaled_override: Vector2i = scaled_host.size_2d_override
		var unscaled_stretch: bool = scaled_host.size_2d_override_stretch
		scaled_host.add_child(scaled_view)
		scaled_view._adopt_presentation(session, blocks)
		for scale: float in [0.5, 0.333, 0.999999999, 0.001, 1.0]:
			scaled_view.backing_scale = scale
			var expected := unscaled_size if scale == 1.0 else Vector2i(floori(960 * scale), floori(540 * scale)).maxi(2)
			_checked += 1
			if scaled_host.size != expected or scaled_host.get_visible_rect().size != Vector2(960, 540):
				_fail("SubViewport %s scale %s: incorrect target or visible rect %s / %s" % [mode, scale, scaled_host.size, scaled_host.get_visible_rect()])
		for invalid: float in [0.0, -1.0, 1.01, INF, NAN]:
			scaled_view.backing_scale = invalid
			_checked += 1
			if scaled_view.backing_scale != 1.0 or scaled_host.size != unscaled_size:
				_fail("SubViewport %s accepted invalid scale %s" % [mode, invalid])
		_checked += 1
		if scaled_host.size_2d_override != unscaled_override or scaled_host.size_2d_override_stretch != unscaled_stretch:
			_fail("SubViewport %s did not restore unscaled sizing" % mode)
		var unscaled_transform := scaled_host.global_canvas_transform
		var unscaled_oversampling := scaled_host.get_oversampling()
		scaled_view.backing_scale = 0.5
		scaled_view.free()
		_checked += 1
		if scaled_host.size != unscaled_size or scaled_host.size_2d_override != unscaled_override or scaled_host.size_2d_override_stretch != unscaled_stretch or scaled_host.global_canvas_transform != unscaled_transform or scaled_host.get_oversampling() != unscaled_oversampling:
			_fail("SubViewport %s did not restore owner on scaled receiver exit" % mode)
		for initial_scale: float in [1.0, 0.5]:
			var replacement := InputView.new()
			replacement.backing_scale = initial_scale
			scaled_host.add_child(replacement)
			replacement._adopt_presentation(session, blocks)
			replacement.backing_scale = 1.0
			_checked += 1
			if scaled_host.size != unscaled_size or scaled_host.size_2d_override != unscaled_override or scaled_host.size_2d_override_stretch != unscaled_stretch or scaled_host.get_oversampling() != unscaled_oversampling:
				_fail("SubViewport %s replacement at %s did not restore full resolution" % [mode, initial_scale])
			replacement.free()
		scaled_host.free()
	root.content_scale_mode = before_mode
	root.content_scale_size = before_size
	host.free()


## Input echo: the rs-core matcher replay through the GDExtension's `input_echo` String call,
## one core per viewer, compared with the Rust and browser tests' expectations.
func _check_input_echo_replay() -> void:
	if RsRustApplier.load_core(RsRustApplier.DEFAULT_EXTENSION) != "":
		_fail("input echo: the adapter is unavailable")
		return
	var path: String = ProjectSettings.globalize_path("res://../rs-core/tests/input_echo_replay.json")
	var parsed: Variant = JSON.parse_string(FileAccess.get_file_as_string(path))
	if not parsed is Dictionary:
		_fail("input echo: the replay vectors are unreadable")
		return
	var doc: Dictionary = parsed
	for case_value: Variant in doc["cases"]:
		var case: Dictionary = case_value
		var viewers: Dictionary = {}
		var steps: Array = case["steps"]
		for index: int in steps.size():
			var step: Dictionary = steps[index]
			var at: String = "input echo replay %s step %d" % [case["name"], index]
			var viewer: String = step.get("viewer", "a")
			if not viewers.has(viewer):
				viewers[viewer] = RsRustApplier.new(RID(), RID())
			var applier: RsRustApplier = viewers[viewer]
			var op: String = step["op"]
			var answer: Dictionary = applier.input_echo({"op": "state"} if op == "capacity" else step)
			_checked += 1
			var got: Variant = null
			var want: Variant = null
			match op:
				"session", "run", "take_control":
					got = answer.get("control")
					want = step["control"]
				"ready":
					got = answer.get("ok")
					want = step["ok"]
				"mint":
					var tag: Variant = answer.get("tag")
					got = tag["seq"] if tag is Dictionary else null
					want = step["seq"]
				"present":
					got = answer.get("samples")
					want = step["samples"]
				"capacity":
					got = answer.get("capacity")
					want = step["capacity"]
				_:
					got = answer
					want = {}
			if JSON.stringify(got, "", true) != JSON.stringify(want, "", true):
				_fail("%s: got %s, want %s" % [at, JSON.stringify(got), JSON.stringify(want)])


func _echo_record(meta: String) -> PackedByteArray:
	var text: PackedByteArray = meta.to_utf8_buffer()
	var bytes := PackedByteArray()
	bytes.resize(8)
	bytes.encode_u32(0, 8 + text.size())
	bytes.encode_u32(4, text.size())
	bytes.append_array(text)
	bytes.append_array(PackedByteArray([0, 0, 0, 0]))
	return bytes


## Input echo: a granted session's ready and echo records reach the matcher through the core's
## own accept, as in a live stream.
func _check_input_echo_records() -> void:
	if RsRustApplier.load_core(RsRustApplier.DEFAULT_EXTENSION) != "":
		return
	var data: PackedByteArray = FileAccess.get_file_as_bytes(ProjectSettings.globalize_path("res://../protocol/golden-24/rate-window2.rs24"))
	var split: Dictionary = RsWire.split_records(data)
	var records: Array[Dictionary] = split["records"]
	var session: Dictionary = records[0]
	var offset: int = RsWire.as_int(session["offset"])
	var meta_len: int = data.decode_u32(offset + 4)
	var meta: String = data.slice(offset + 8, offset + 8 + meta_len).get_string_from_utf8()
	var stream_id: String = JSON.parse_string(meta)["stream"]["stream_id"]
	var at: int = meta.rfind("\"blocks\"")
	meta = meta.substr(0, at) + "\"input_echo\":true," + meta.substr(at)
	var text: PackedByteArray = meta.to_utf8_buffer()
	var body: PackedByteArray = data.slice(offset + 8 + meta_len, offset + RsWire.as_int(session["byte_length"]))
	var stream: PackedByteArray = data.slice(0, 8)
	var head := PackedByteArray()
	head.resize(8)
	head.encode_u32(0, 4 + text.size() + body.size())
	head.encode_u32(4, text.size())
	stream.append_array(head)
	stream.append_array(text)
	stream.append_array(body)
	var applier := RsRustApplier.new(RID(), RID())
	var accepted: Dictionary = applier.accept_session(stream, 8)
	_checked += 1
	if accepted["kind"] != "session":
		_fail("input echo: the granted session was refused: %s" % str(accepted["errors"]))
		return
	var control: Dictionary = applier.input_echo({"op": "run", "run": 1})
	_checked += 1
	if control.get("control") != '{"type":"input_echo","stream_id":"%s","run":1}' % stream_id:
		_fail("input echo: run 1 control %s" % str(control))
	var ready: Dictionary = applier.accept(_echo_record('{"type":"input_echo_ready","stream_id":"%s","run":1,"blocks":[]}' % stream_id), 0)
	_checked += 1
	if ready["kind"] != "input_echo":
		_fail("input echo: the ready record came back %s %s" % [ready["kind"], str(ready["errors"])])
	var client := RsLiveClient.new()
	client.input_echo_active = true
	client.tap(Vector2(1, 1), applier)
	var tag: Variant = client.take_tap_echo()
	_checked += 1
	if not tag is Dictionary or tag != {"stream_id": stream_id, "run": 1, "seq": 1}:
		_fail("input echo: take_tap_echo minted %s" % str(tag))
	_checked += 1
	if client.get("_echo_core") != null:
		_fail("input echo: a successful take retained the applier")
	_checked += 1
	if client.take_tap_echo() != null:
		_fail("input echo: one tap minted two tags")
	var tx: Dictionary = records[1]
	var tx_offset: int = RsWire.as_int(tx["offset"])
	_check_echo_coding_skip(stream, data.slice(tx_offset, tx_offset + RsWire.as_int(tx["byte_length"])))
	var tx_meta: Dictionary = JSON.parse_string(data.slice(tx_offset + 8, tx_offset + 8 + data.decode_u32(tx_offset + 4)).get_string_from_utf8())
	var seq: int = RsWire.as_int(tx_meta["seq"])
	var echo: Dictionary = applier.accept(_echo_record('{"type":"input_echo","seq_txn":%d,"frame":%d,"run":1,"ids":[1],"verified_ids":[1],"blocks":[]}' % [seq, RsWire.as_int(tx_meta["frame"])]), 0)
	var transaction: Dictionary = applier.accept(data.slice(tx_offset, tx_offset + RsWire.as_int(tx["byte_length"])), 0)
	_checked += 1
	if echo["kind"] != "input_echo" or transaction["kind"] != "transaction":
		_fail("input echo: echo %s / transaction %s" % [echo["kind"], str(transaction["errors"])])
	var presented: Dictionary = applier.input_echo({"op": "present", "through": seq, "present_us": 999999})
	var samples: Array = presented.get("samples", [])
	_checked += 1
	if samples.size() != 1 or samples[0]["basis"] != "presented" or RsWire.as_int(samples[0]["seq"]) != 1 or RsWire.as_int(samples[0]["present_us"]) != 999999:
		_fail("input echo: presented %s" % str(presented))
	var view := InputView.new()
	root.add_child(view)
	view.set("_applier", applier)
	client = view.live_client()
	view.set_input_echo(1)
	client.tap(Vector2.ONE, applier)
	view.set_input_echo(0)
	_checked += 1
	if client.get("_echo_core") != null or client.get("_echo_tap_us") != -1:
		_fail("input echo: run 0 retained the tap context")
	view.set_input_echo(2)
	ready = applier.accept(_echo_record('{"type":"input_echo_ready","stream_id":"%s","run":2,"blocks":[]}' % stream_id), 0)
	_checked += 1
	if ready["kind"] != "input_echo" or not applier.input_echo({"op": "state"}).get("ready"):
		_fail("input echo: run 2 did not become ready")
	_checked += 1
	if client.take_tap_echo() != null:
		_fail("input echo: run 2 minted a tag for the tap from run 1")
	client.tap(Vector2.ONE, applier)
	view.set_input_echo(3)
	_checked += 1
	if client.get("_echo_core") != null or client.get("_echo_tap_us") != -1:
		_fail("input echo: replacing an active run retained the tap context")
	client.tap(Vector2.ONE, applier)
	_checked += 1
	if client.take_tap_echo() != null or client.get("_echo_core") != null:
		_fail("input echo: a take before ready minted a tag or retained the applier")
	applier.accept(_echo_record('{"type":"input_echo_ready","stream_id":"%s","run":3,"blocks":[]}' % stream_id), 0)
	_checked += 1
	if not applier.input_echo({"op": "state"}).get("ready"):
		_fail("input echo: expected a ready stream before close")
	client.tap(Vector2.ONE, applier)
	client.close(1000, "reconnect")
	_checked += 1
	if client.get("_echo_core") != null or client.get("_echo_tap_us") != -1:
		_fail("input echo: close retained the tap context")
	_checked += 1
	if client.take_tap_echo() != null or applier.input_echo({"op": "state"}).get("ready"):
		_fail("input echo: connection close kept the old stream ready")
	view.free()


class CodingClient extends RsLiveClient:
	var packets: Array[Dictionary] = []
	var controls: Array[Dictionary] = []

	func take_packets() -> Array[Dictionary]:
		var batch := packets
		packets = []
		return batch

	func send(message: Dictionary) -> Error:
		controls.append(message)
		return OK

	# The first base is missing and later based envelopes are skipped before decompression.
	func queue_based(seq: int) -> void:
		var envelope := PackedByteArray()
		envelope.resize(24)
		envelope.encode_u32(0, 0x184D2A5B)
		envelope.encode_u32(4, 16)
		envelope.encode_u64(8, seq)
		envelope.encode_u64(16, seq - 1)
		packets.append({"binary": true, "data": envelope})


class CodingApplier extends RsRustApplier:
	var skips := 0

	func transport_skip() -> void:
		skips += 1
		super.transport_skip()


## Replay through the real validator, with both based envelopes handled by the live receiver.
func _check_echo_coding_skip(stream: PackedByteArray, first: PackedByteArray) -> void:
	var meta_len := first.decode_u32(4)
	var meta := first.slice(8, 8 + meta_len).get_string_from_utf8()
	var updated := meta.replace('"seq":1,"frame":1', '"seq":4,"frame":4').to_utf8_buffer()
	var recovery := first.slice(0, 8) + updated + first.slice(8 + meta_len)
	for with_echo: bool in [true, false]:
		var view := InputView.new()
		root.add_child(view)
		var client := CodingClient.new()
		var applier := CodingApplier.new(RID(), RID())
		view.set("_client", client)
		view.set("_applier", applier)
		view.set("_coding_on", true)
		applier.coding_open("zstd-base,zstd", 1048576)
		_checked += 1
		if applier.accept_session(stream, 8)["kind"] != "session" or applier.accept(first, 0)["kind"] != "transaction":
			_fail("input echo: could not start the coding replay")
			view.free()
			return
		client.queue_based(2)
		view._drain_packets()
		var echo := '{"type":"input_echo","seq_txn":%d,"frame":%d,"run":1,"ids":[1],"verified_ids":[],"blocks":[]}'
		_checked += 1
		if applier.accept(_echo_record(echo % [3, 3]), 0)["kind"] != "input_echo":
			_fail("input echo: refused the record before the skipped patch")
		client.queue_based(3)
		view._drain_packets()
		_checked += 1
		if applier.skips != 2 or client.controls.size() != 1 or client.controls[0]["type"] != "resync":
			_fail("input echo: expected two discards and one resync, got %d and %s" % [applier.skips, client.controls])
		var accepted: Dictionary
		if with_echo:
			accepted = applier.accept(_echo_record(echo % [4, 4]), 0)
		if not with_echo or (accepted["kind"] == "input_echo" and (accepted["errors"] == PackedStringArray())):
			accepted = applier.accept(recovery, 0)
		_checked += 1
		if accepted["kind"] != "transaction" or not (accepted["errors"] == PackedStringArray()):
			_fail("input echo: recovery full (echo %s) refused: %s" % [with_echo, accepted["errors"]])
		view.free()


class EchoCore extends TapCore:
	var echo_calls: Array[String] = []
	var pending: int = 0

	func input_echo(text: String) -> String:
		var op: Dictionary = JSON.parse_string(text)
		echo_calls.append(str(op["op"]))
		match str(op["op"]):
			"run":
				return '{"control":"ctl-%d"}' % RsWire.as_int(op["run"])
			"mint":
				return '{"tag":{"stream_id":"s","run":4,"seq":1}}'
			"state":
				return '{"pending":%d}' % pending
			"present":
				var samples: Array[Dictionary] = []
				for seq in range(1, pending + 1):
					samples.append({"run": 4, "seq": seq, "tap_us": 10, "send_us": null, "present_us": op["present_us"], "basis": "estimate"})
				return JSON.stringify({"samples": samples})
		return "{}"


## Input echo in the view: nothing reaches the core at run 0; a run tags taps without changing
## the 3-argument `tapped` signal, and one presentation reports its tags once.
func _check_input_echo_view() -> void:
	var view := InputView.new()
	root.add_child(view)
	var client: RsLiveClient = view.live_client()
	var core := EchoCore.new()
	core.point = PackedFloat64Array([7, 10, 20])
	var applier := RsRustApplier.new(RID(), RID())
	applier.set("_core", core)
	view.set("_applier", applier)
	view.set("_last_applied_frame", 1)
	var taps: Array[int] = []
	client.tapped.connect(func(_screen: Vector2, item: int, _game: Vector2) -> void:
		taps.append(item)
	)
	var presented: Array[Array] = []
	view.input_presented.connect(func(run: int, seq: int, tap_us: int, present_us: int, basis: String) -> void:
		presented.append([run, seq, tap_us, present_us, basis])
	)
	var touch := InputEventScreenTouch.new()
	touch.position = Vector2(2, 3)
	touch.pressed = false
	# Run 0: taps, drops and a repeated stop make no echo call and keep no tap.
	view.set_input_echo(0)
	view._unhandled_input(touch)
	view.call("_echo_drop", 3)
	_checked += 1
	if taps != [7] or client.take_tap_echo() != null or not core.echo_calls.is_empty() or client.get("_echo_core") != null:
		_fail("input echo at run 0 did work: calls %s" % str(core.echo_calls))
	view.set_input_echo(4)
	_checked += 1
	if core.echo_calls != ["run"] or not client.input_echo_active:
		_fail("input echo run 4 made calls %s" % str(core.echo_calls))
	view._unhandled_input(touch)
	var tag: Variant = client.take_tap_echo()
	_checked += 1
	if taps != [7, 7] or tag != {"stream_id": "s", "run": 4, "seq": 1}:
		_fail("input echo tag %s after taps %s" % [str(tag), str(taps)])
	core.pending = 0
	var hook := Callable(view, "_echo_presented")
	view.call("_echo_applied", 5)
	_checked += 1
	if RenderingServer.frame_post_draw.is_connected(hook):
		_fail("input echo hooked a presentation with nothing pending")
	core.pending = 1
	view.call("_echo_applied", 6)
	view.call("_echo_applied", 7)
	_checked += 1
	if not RenderingServer.frame_post_draw.is_connected(hook) or view.get("_echo_through") != 7 or core.echo_calls.count("state") != 2:
		_fail("input echo presentation hook: calls %s" % str(core.echo_calls))
	view.call("_echo_presented")
	_checked += 1
	if presented.size() != 1 or presented[0][0] != 4 or presented[0][1] != 1 or presented[0][2] != 10 or presented[0][4] != "estimate":
		_fail("input echo presented %s" % str(presented))
	presented.clear()
	core.pending = 2
	view.input_presented.connect(func(_run: int, _seq: int, _tap_us: int, _present_us: int, _basis: String) -> void:
		view.set_input_echo(0)
	, CONNECT_ONE_SHOT)
	view.call("_echo_applied", 8)
	view.call("_echo_presented")
	_checked += 1
	if presented.size() != 1:
		_fail("input echo delivered %d samples when the first stopped the run" % presented.size())
	_checked += 1
	if RenderingServer.frame_post_draw.is_connected(hook) or client.input_echo_active or core.echo_calls.back() != "run":
		_fail("input echo stop left the hook or tagging on: %s" % str(core.echo_calls))
	var calls: int = core.echo_calls.size()
	view._unhandled_input(touch)
	view.call("_echo_drop", 8)
	client.take_tap_echo()
	_checked += 1
	if core.echo_calls.size() != calls:
		_fail("input echo after stop made calls %s" % str(core.echo_calls.slice(calls)))
	view.free()


## Same red card, receiver pixels and host point as the browser's movement pixel test.
## With a renderer, also sample the window's content texture after each draw.
func _check_wide_movement() -> void:
	var load_error: String = RsRustApplier.load_core(RsRustApplier.DEFAULT_EXTENSION)
	if load_error != "":
		_fail(load_error)
		return
	var saved_size: Vector2i = root.size
	root.size = Vector2i(1260, 720)
	var view := InputView.new()
	view.fit_presentation = true
	view.enable_movement()
	root.add_child(view)
	view._new_applier()
	view._init_report("file")
	await _wide_card(view)
	view._dispose_applier()
	view.free()
	root.global_canvas_transform = Transform2D.IDENTITY
	root.content_scale_mode = Window.CONTENT_SCALE_MODE_DISABLED
	root.content_scale_size = Vector2i.ZERO
	root.size = saved_size


func _wide_card(view: InputView) -> void:
	var fixture: Dictionary = JSON.parse_string(FileAccess.get_file_as_string("res://../protocol/golden-24/draw-full.decoded.json"))
	var session: Dictionary = fixture["records"][0]
	var viewport: Dictionary = session["meta"]["viewport"]
	viewport["logical_size"] = [2520, 1080]
	viewport["presentation_size"] = [2520, 1080]
	viewport["host_window_size"] = [1920, 1080]
	viewport["host_size_status"] = "degenerate-window"
	viewport["stretch"] = {"mode": "canvas_items", "aspect": "keep", "scale_mode": "fractional"}
	session["blocks"][2] = [0, 0, 2520, 1080]
	session["blocks"][3] = [1920.0 / 2520, 0, 0, 822.0 / 1080, 0, 129]
	var accepted: Dictionary = view._accept_session(_tap_record(session), 0)
	if accepted["kind"] != "session":
		_fail("wide movement session: %s" % accepted["errors"])
		return
	var blocks: Array = accepted["record"]["blocks"]
	view._adopt_presentation(viewport, blocks)
	_checked += 1
	if view._host_content_rect != Rect2(0, 0, 2520, 1080):
		_fail("wide picture content rect: %s" % view._host_content_rect)
	var applier: RsRustApplier = view.get("_applier")
	applier.begin_session()
	var metadata: Dictionary = {"meta": {"type": "item_meta", "form": "full",
		"grant": {"fields": ["instance_id", "mouse_filter"], "groups": [], "meta_keys": []},
		"strings_from": 0, "strings": [], "items": [[1, "1", 0]], "blocks": []}, "blocks": []}
	var tx: Dictionary = fixture["records"][1]
	var meta: Dictionary = tx["meta"]
	meta["frame"] = 7
	meta["canvases"][0]["items"] = [1]
	meta["items"] = [meta["items"][0]]
	meta["items"][0]["custom_rect"] = true
	meta["items"][0]["commands"] = [{"op": "add_rect", "aa": false, "f": 0}]
	for key: String in ["textures", "meshes", "shaders", "materials", "unsupported"]:
		meta[key] = []
	tx["blocks"][0] = [1, 0, 0, 1, 20, 30, 1, 1, 1, 1, 1, 1, 1, 1, 0, 0, 30, 40]
	tx["blocks"][2] = [0, 0, 30, 40, 1, 0, 0, 1]
	for i: int in [0, 2]:
		var values: Array = tx["blocks"][i]
		meta["blocks"][i]["count"] = values.size()
	accepted = applier.accept(_tap_record(metadata), 0)
	if accepted["kind"] == "item_meta":
		accepted = applier.accept(_tap_record(tx), 0)
	if accepted["kind"] != "transaction":
		_fail("wide card transaction: %s" % accepted["errors"])
		return
	var cache: RsResourceCache = view.get("_cache")
	var stats: Dictionary = applier.apply_state(cache)
	if stats.has("error"):
		_fail("wide card apply: %s" % stats["error"])
		return
	view._note_applied({"seq": 1, "frame": 7}, meta, stats)
	var native: Object = applier.get("_core")
	native.call("set_hit_filters", PackedInt32Array([1]), PackedByteArray([1]))
	var taps: Array = []
	view.live_client().tapped.connect(func(screen: Vector2, item: int, game: Vector2) -> void:
		taps.append([screen, item, game])
	)
	var row: Dictionary = {"instanceId": "1", "root": "1", "itemGeneration": 1, "generation": 1,
		"handle": "a", "order": 1, "flags": 3, "bounds": [0, 0, 30, 40], "pose": [1, 0, 0, 1, 20, 30]}
	# 1260 x 540 content, centered in 1260 x 720. The upper bar emits no tap.
	view._tap_local_point(root.get_final_transform().affine_inverse() * Vector2(15, 80))
	for lift: int in [0, 12]:
		row["drawn"] = [1, 0, 0, 1, 20, 30 - lift]
		row["raised"] = lift > 0
		if not view.movement_apply(7, [row]):
			_fail("wide movement pose refused")
			return
		var pixel := Vector2i(15, 108 if lift == 0 else 102)
		if DisplayServer.get_name() != "headless":
			await RenderingServer.frame_post_draw
			var image: Image = root.get_texture().get_image()
			_checked += 1
			if image.get_size() != Vector2i(1260, 540) or image.get_pixel(pixel.x, pixel.y - 90) != Color.RED:
				_fail("wide card missing at %s in %s" % [pixel, image.get_size()])
		var local: Vector2 = root.get_final_transform().affine_inverse() * Vector2(pixel)
		var hit: Dictionary = view.movement_pick(local)
		view._tap_local_point(local)
		_checked += 2
		if hit.get("handle") != "a" or hit.get("mapped") != [30.0, 36.0]:
			_fail("wide movement pick at %s: %s" % [pixel, hit])
		if taps != [[Vector2(30, 36 - lift), 1, Vector2(30, 36)]]:
			_fail("wide tap at %s: %s" % [pixel, taps])
		taps.clear()


## Real session, metadata and transaction records through the native adapter.
func _check_movement() -> void:
	var view := InputView.new()
	view.enable_movement()
	root.add_child(view)
	view._new_applier()
	view._init_report("file")
	var path: String = ProjectSettings.globalize_path("res://../rs-core/tests/data/movement-replay.json")
	var replay: Dictionary = JSON.parse_string(FileAccess.get_file_as_string(path))
	var base: String = ProjectSettings.globalize_path("res://../protocol/golden-24")
	var fixture: Dictionary = JSON.parse_string(FileAccess.get_file_as_string(base.path_join("draw-full.decoded.json")))
	var session_record: Dictionary = fixture["records"][0]
	var session: Dictionary = view._accept_session(_tap_record(session_record), 0)
	var applier: RsRustApplier = view.get("_applier")
	var cache: RsResourceCache = view.get("_cache")
	if session["kind"] != "session":
		_fail("movement session: %s" % session["errors"])
		view.free()
		return
	applier.begin_session()
	for file: String in DirAccess.get_files_at(base.path_join("sha256")):
		if file.ends_with(".grt"):
			var bytes: PackedByteArray = FileAccess.get_file_as_bytes(base.path_join("sha256").path_join(file))
			cache.add_inline(file.get_basename(), bytes)
	var rows: Array = replay["fixture"]["objects"]
	var ids: Array = [rows[0]["instanceId"], rows[1]["instanceId"]]
	var metadata: Dictionary = {"meta": {"type": "item_meta", "form": "full",
		"grant": {"fields": ["instance_id", "mouse_filter"], "groups": [], "meta_keys": []},
		"strings_from": 0, "strings": [], "items": [[1, ids[0], 0], [2, ids[1], 0], [3], [4], [5]],
		"blocks": []}, "blocks": []}
	var tx: Dictionary = fixture["records"][1]
	var meta: Dictionary = tx["meta"]
	meta["frame"] = 7
	meta["canvases"][0]["items"] = [1, 3, 4, 5]
	meta["items"][0]["children"] = [2]
	meta["items"][1]["parent"] = {"kind": "item", "id": 1}
	var transforms: Array = [[1, 0, 0, 1, 20, 30], [0, 1, -1, 0, 60, -10]]
	for i: int in 2:
		meta["items"][i]["custom_rect"] = true
		for j: int in 6:
			tx["blocks"][0][18 * i + j] = transforms[i][j]
		for j: int in 4:
			tx["blocks"][0][18 * i + 14 + j] = rows[i]["bounds"][j]
	var events: Array = []
	view.movement_applied.connect(func(frame: int, sequence: int) -> void: events.append([frame, sequence]))
	var invalidations: Array = []
	view.movement_invalidated.connect(func() -> void: invalidations.append(view.movement_poses(ids)))
	for seq: int in [1, 2, 3]:
		meta["seq"] = seq
		meta["frame"] = seq + 6
		if seq == 2:
			meta["canvases"][0]["items"] = [1, 2, 3, 4, 5]
			meta["items"][0]["children"] = []
			meta["items"][1]["parent"] = {"kind": "canvas", "id": 1}
		if seq == 3:
			metadata["meta"]["items"][1][1] = "101"
		var accepted: Dictionary = applier.accept(_tap_record(metadata), 0)
		if accepted["kind"] == "item_meta":
			accepted = applier.accept(_tap_record(tx), 0)
		if accepted["kind"] != "transaction":
			_fail("movement record: %s" % accepted["errors"])
			break
		if seq == 2 and view.movement_pick(Vector2(45, 18)).get("handle") != "b":
			_fail("an accepted but unapplied transaction changed picking")
		var stats: Dictionary = applier.apply_state(cache)
		if stats.has("error"):
			_fail("movement apply: %s" % stats["error"])
			break
		view._note_applied({"seq": seq, "frame": seq + 6}, meta, stats)
		var roots: Array = view.movement_roots(ids)
		_checked += 1
		if seq > 1:
			if view.movement_apply(seq + 6, rows) or not view.movement_pick(Vector2(45, 18)).is_empty():
				_fail("stale movement binding survived reparent or replacement")
			if seq == 3 and (roots.size() != 1 or roots[0]["instanceId"] != ids[0] or view.movement_poses(ids).size() != 1):
				_fail("replacement must keep only the unchanged instance")
			continue
		if roots.size() != 2:
			_fail("missing movement roots")
			break
		var cases: Array = replay["transforms"]
		if cases.is_empty():
			_fail("empty movement replay")
		for sample: Dictionary in cases:
			for i: int in 2:
				var row: Dictionary = rows[i]
				var binding: Dictionary = roots[i]
				row.merge(binding, true)
				var pose: Array = row["pose"]
				var drawn: Array = pose.duplicate()
				drawn[5] += sample["offset"][1]
				rows[i]["drawn"] = drawn
				rows[i]["raised"] = sample["offset"][1] != 0
			var x: float = sample["drawn"][0]
			var y: float = sample["drawn"][1]
			var point := Vector2(x, y)
			if not view.movement_apply(7, rows):
				_fail("movement replace: %s" % sample["name"])
			var hit: Dictionary = view.movement_pick(point)
			var poses: Array = view.movement_poses(ids)
			var bounds: Array = view.movement_bounds(ids)
			_checked += 2
			# The golden texture commands are 16 px squares, with the
			# rotated child's draw offset 32 px along its local X axis.
			if bounds.size() != 2 or bounds[0]["bounds"] != [20.0, 30.0, 60.0, 38.0] or bounds[1]["bounds"] != [64.0, 52.0, 16.0, 16.0]:
				_fail("movement host command bounds: %s" % [bounds])
			if poses.size() != 2 or poses[1]["pose"] != rows[1]["pose"] or "pose" in roots[1]:
				_fail("local redraw changed the host pose or the root schema")
			if hit.get("handle") != sample["pick"] or hit.get("local") != sample["local"] or hit.get("mapped") != sample["mapped"]:
				_fail("movement replay %s returned %s" % [sample["name"], hit])
			if events.size() != 1 or view.movement_picture().get("frame") != 7:
				_fail("movement redraw reported a new picture")
	view._transport_skip()
	view._transport_skip()
	if invalidations != [[]] or not view.movement_picture().is_empty() or not view.movement_roots(ids).is_empty():
		_fail("transport loss did not invalidate movement exactly once")
	view.movement_clear()
	if events != [[7, 1], [8, 2], [9, 3]]:
		_fail("movement applied events: %s" % [events])
	view._dispose_applier()
	view.free()
