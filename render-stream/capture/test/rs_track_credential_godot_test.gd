extends SceneTree
## Two API arms with an audio track grant and token auth and no evidence folder. At each `armed`
## the arm's view token reads its audio credential through the cue ABI (rs_track_credential_probe.c);
## the previous arm's token, a wrong token and a disarmed capture read nothing.
## RSTEST_LEG=ended: a born arm (GRC_MODE=arm) whose listener cannot bind comes up `ended`, and its
## view token reads no credential. RSTEST_LEG=hmac: an API arm with GRC_LIVE_TRACK_CAPS=hmac and no
## evidence folder fails (the shell checks the live refusal names track-caps-need-evidence-dir).

var _api: Object = null
var _arm := 0
var _tokens: Array[String] = []
var _credentials: Array[String] = []
var _failures: Array[String] = []
var _hmac_reasons: Array[String] = []


func _initialize() -> void:
	_run.call_deferred()


func _query(token: String) -> String:
	OS.set_environment("RSTEST_CREDENTIAL_QUERY", token)
	return OS.get_environment("RSTEST_CREDENTIAL_ANSWER")


func _check(ok: bool, what: String) -> void:
	if not ok:
		_failures.append(what)


func _is_hex64(text: String) -> bool:
	if text.length() != 64:
		return false
	for c in text:
		if not "0123456789abcdef".contains(c):
			return false
	return true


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
	if not Engine.has_singleton("RenderStreamCapture"):
		push_error("RenderStreamCapture singleton missing")
		quit(1)
		return
	_api = Engine.get_singleton("RenderStreamCapture")
	if OS.get_environment("RSTEST_LEG") == "hmac":
		_api.connect("arm_failed", _on_hmac_failed)
		var code: int = _api.call("arm", {})
		for i in range(600):
			if code != 0 or not _hmac_reasons.is_empty():
				break
			await process_frame
		var why := _hmac_reasons[0] if not _hmac_reasons.is_empty() else String(_api.call("state").get("last_reason", ""))
		_check(why.contains("listen-refused"), "hmac caps refused without a folder (%s)" % why)
		print("credential-hmac: failures=%s" % JSON.stringify(_failures))
		quit(0 if _failures.is_empty() else 1)
		return
	if OS.get_environment("RSTEST_LEG") == "ended":
		var state: Dictionary = _api.call("state")
		var token: String = state.get("token", "")
		_check(state.get("state") == "ended", "the arm ended (%s)" % state.get("state"))
		_check(_is_hex64(token), "the ended arm has a view token")
		_check(_query(token) == "-", "the ended arm serves no credential")
		print("credential-ended: failures=%s" % JSON.stringify(_failures))
		quit(0 if _failures.is_empty() else 1)
		return
	_api.connect("armed", _on_armed)
	_api.connect("disarmed", _on_disarmed)
	_api.connect("arm_failed", _on_arm_failed)
	_check(_query("") == "-", "no credential before the first arm")
	_check(_api.call("arm", {}) == 0, "arm 1 accepted")
	for i in range(600):
		await process_frame
		if _arm >= 3:
			break
	_check(_arm == 3, "two arms and disarms completed (stage %d)" % _arm)
	for credential in _credentials:
		# A digest only, so the shell can prove the credential itself never reached the log.
		print("credential-sha256: ", credential.sha256_text())
	print("credential-check: arms=%d failures=%s" % [_tokens.size(), JSON.stringify(_failures)])
	quit(0 if _failures.is_empty() else 1)


func _on_armed(info: Dictionary) -> void:
	var token: String = info.get("token", "")
	var credential := _query(token)
	_check(_is_hex64(token), "arm %d has a view token" % (_tokens.size() + 1))
	_check(_is_hex64(credential) and credential != token,
		"arm %d reads its audio credential (%s)" % [_tokens.size() + 1, credential.left(1)])
	_check(_query("0".repeat(64)) == "-", "a wrong view token reads nothing")
	_check(_query(token.left(63)) == "-", "a truncated view token reads nothing")
	for previous in _tokens:
		_check(_query(previous) == "-", "an earlier arm's view token reads nothing")
	_check(not _credentials.has(credential), "each arm rotates the credential")
	_tokens.append(token)
	_credentials.append(credential)
	_request.call_deferred("disarm")


func _on_disarmed(_info: Variant = null) -> void:
	_check(_query(_tokens[-1]) == "-", "disarm clears the credential")
	_arm += 1
	if _tokens.size() == 1:
		_request.call_deferred("arm")
	else:
		_arm = 3


func _request(method: String) -> void:
	_check(_api.call(method, {}) == 0, method + " accepted")


func _on_hmac_failed(reason: String) -> void:
	_hmac_reasons.append(reason)


func _on_arm_failed(reason: String) -> void:
	_failures.append("arm failed: " + reason)
	_arm = 3
