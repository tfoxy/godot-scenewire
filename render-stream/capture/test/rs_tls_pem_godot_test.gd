extends SceneTree
## Two API arms serving wss from GRC_LIVE_TLS_CERT_PEM / GRC_LIVE_TLS_KEY_PEM: each arm completes a
## TLS handshake and a WebSocket upgrade against the test CA, then disarms; the second arm reads the
## PEM pair from the environment again. RSTEST_LEG=refuse: one arm that must fail; its reason is
## printed as `tls-pem-refused: <reason>` for the shell to check.

var _api: Object = null
var _armed: Array[Dictionary] = []
var _disarmed := 0
var _failures: Array[String] = []


func _initialize() -> void:
	_run.call_deferred()


func _wait(condition: Callable, frames: int) -> bool:
	for i in range(frames):
		if condition.call():
			return true
		await process_frame
	return condition.call()


func _connect_wss(listen: String) -> bool:
	var ca := X509Certificate.new()
	if ca.load(OS.get_environment("RSTEST_CA")) != OK:
		_failures.append("test CA did not load")
		return false
	var ws := WebSocketPeer.new()
	ws.supported_protocols = PackedStringArray(["render-stream.24"])
	var port := listen.get_slice(":", listen.get_slice_count(":") - 1)
	if ws.connect_to_url("wss://127.0.0.1:%s/render-stream" % port, TLSOptions.client(ca, "localhost")) != OK:
		return false
	var open := await _wait(func() -> bool:
		ws.poll()
		return ws.get_ready_state() == WebSocketPeer.STATE_OPEN or ws.get_ready_state() == WebSocketPeer.STATE_CLOSED, 600)
	var ok := open and ws.get_ready_state() == WebSocketPeer.STATE_OPEN
	ws.close()
	for i in range(10):
		ws.poll()
		await process_frame
	return ok


func _run() -> void:
	if GDExtensionManager.load_extension(OS.get_environment("GRC_EXTENSION")) != OK:
		push_error("capture extension failed to load")
		quit(1)
		return
	var rect := ColorRect.new()
	rect.size = Vector2(16, 16)
	root.add_child(rect)
	for i in range(3):
		await process_frame
	_api = Engine.get_singleton("RenderStreamCapture")
	_api.connect("armed", func(info: Dictionary) -> void: _armed.append(info))
	_api.connect("disarmed", func(_info: Variant = null) -> void: _disarmed += 1)
	_api.connect("arm_failed", func(reason: String) -> void: _failures.append("arm failed: " + reason))
	if OS.get_environment("RSTEST_LEG") == "refuse":
		var code: int = _api.call("arm", {})
		if code == 0:
			await _wait(func() -> bool: return not _armed.is_empty() or not _failures.is_empty(), 600)
		var state: Dictionary = _api.call("state")
		var reason := String(state.get("last_reason", ""))
		if not _failures.is_empty():
			reason = _failures[0]
		print("tls-pem-refused: armed=%d code=%d %s" % [_armed.size(), code, reason])
		quit(0)
		return
	for arm in range(2):
		if _api.call("arm", {}) != 0:
			_failures.append("arm %d refused: %s" % [arm + 1, JSON.stringify(_api.call("state"))])
			break
		if not await _wait(func() -> bool: return _armed.size() > arm or not _failures.is_empty(), 600):
			_failures.append("arm %d never armed" % (arm + 1))
			break
		if not _failures.is_empty():
			break
		if not await _connect_wss(_armed[arm].get("listen", "")):
			_failures.append("arm %d: no wss session" % (arm + 1))
		_api.call("disarm", {})
		if not await _wait(func() -> bool: return _disarmed > arm, 600):
			_failures.append("arm %d never disarmed" % (arm + 1))
			break
	print("tls-pem-check: arms=%d failures=%s" % [_armed.size(), JSON.stringify(_failures)])
	quit(0 if _failures.is_empty() else 1)
