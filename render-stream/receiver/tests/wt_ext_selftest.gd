extends SceneTree
## The adapter's RsWebTransport class without a host: the shapes it answers with, and no network
## thread left once an object is freed or the extension is deinitialised. Linux only (it counts
## the threads in /proc). Needs the built adapter (scripts/build-rs-core-ext.sh).
##
##   godot --headless --path render-stream/receiver --script res://tests/wt_ext_selftest.gd

const EXTENSION: String = "res://ext/rs_core.gdextension"
const CONNECTING: int = 0
const CLOSED: int = 3

var _checks: int = 0
var _failures: int = 0
## Takes datagrams and never answers, so a connection to it stays connecting.
var _silent := PacketPeerUDP.new()


func _initialize() -> void:
	_run.call_deferred()


## `ok` is a Variant because call() answers one.
func _check(ok: Variant, what: String) -> void:
	_checks += 1
	if ok != true:
		_failures += 1
		print("[wt-ext-selftest] FAIL: %s" % what)


func _threads() -> int:
	var count: int = 0
	for task: String in DirAccess.get_directories_at("/proc/self/task"):
		var comm: FileAccess = FileAccess.open("/proc/self/task/%s/comm" % task, FileAccess.READ)
		if comm != null and comm.get_line() == "rs-wt-client":
			count += 1
	return count


## The kernel may list a joined thread for a moment more.
func _settles_at(count: int) -> bool:
	var deadline: int = Time.get_ticks_msec() + 3000
	while _threads() != count:
		if Time.get_ticks_msec() > deadline:
			return false
		OS.delay_msec(2)
	return true


func _open(client: Object, url: String, timeout_ms: int) -> String:
	return client.call("open", url, "ab".repeat(32), 1 << 20, timeout_ms, "")


func _run() -> void:
	_check(RsRustApplier.load_core(EXTENSION) == "", "the adapter loads")
	if _failures > 0 or not ClassDB.class_exists("RsWebTransport"):
		_check(false, "RsWebTransport is registered")
		_finish()
		return
	_check(_silent.bind(0, "127.0.0.1") == OK, "a silent UDP port")
	var url: String = "https://127.0.0.1:%d/render-stream" % _silent.get_local_port()
	_answers(url)
	_check(_settles_at(0), "freeing the object ends its thread: %d left" % _threads())
	_unload(url)
	_finish()


func _answers(url: String) -> void:
	var client: Object = ClassDB.instantiate("RsWebTransport")
	_check(client.call("state") == CLOSED and client.call("close_code") == -1, "a new object is closed")
	_check(client.call("close_reason") == "", "and has no close reason")
	_check(str(_open(client, "https://localhost:1/x", 0)).contains("not a name"), "a host name is refused")
	_check(str(client.call("open", url, "", 1024, 0, "")).contains("needs a certificate"), "a hash is required")
	for prefix: String in ["0".repeat(31), "0".repeat(33), "g" + "0".repeat(31)]:
		var reason: String = client.call("open", url, "ab".repeat(32), 1024, 0, prefix)
		_check(reason == "the connection ID prefix is not 32 hex digits", "prefix %s: %s" % [prefix, reason])
	_check(client.call("state") == CLOSED and _threads() == 0, "a refused open starts nothing")

	_check(_open(client, url, 0) == "", "open")
	_check(client.call("state") == CONNECTING, "connecting")
	_check(_settles_at(1), "one network thread: %d" % _threads())
	_check(client.call("available") == 0 and client.call("take_message") == null, "no message")
	_check(client.call("take_response") == null, "no response")
	_check(client.call("send_text", "x") == false, "nothing is sent before the session is open")
	var first: int = client.call("request_resource", "/resource/x", "", "zstd, gzip", 0)
	_check(first > 0, "a request id")

	_check(_open(client, url, 100) == "", "a second open replaces the connection")
	var answer: Variant = client.call("take_response")
	_check(answer == {"id": first, "error": "session closed"}, "the replaced request: %s" % str(answer))
	var second: int = client.call("request_resource", "/resource/y", "", "", 0)
	_check(second > first, "ids are not reused")
	client.call("cancel_resource", second)

	var deadline: int = Time.get_ticks_msec() + 5000
	while client.call("state") != CLOSED and Time.get_ticks_msec() < deadline:
		OS.delay_msec(5)
	_check(client.call("close_code") == 1006, "the connect timeout closes: %s" % str(client.call("close_code")))
	_check(client.call("close_reason") == "connect timed out", str(client.call("close_reason")))
	_check(client.call("connect_outcome") == 2, "no answer: %s" % str(client.call("connect_outcome")))
	_check(client.call("take_response") == null, "a cancelled request is never answered")

	_check(_open(client, url, 0) == "", "open again")
	client.call("close", 4000, "bye")
	while client.call("state") != CLOSED and Time.get_ticks_msec() < deadline:
		OS.delay_msec(5)
	_check(client.call("close_code") == 4000 and client.call("close_reason") == "bye", "close")

	var other: Object = ClassDB.instantiate("RsWebTransport")
	_check(_open(client, url, 0) == "" and _open(other, url, 0) == "", "two connections")
	_check(_settles_at(2), "two network threads: %d" % _threads())
	# Both are freed on return.


## An object that is never freed must not keep its thread past deinitialisation: the library goes
## away under it.
func _unload(url: String) -> void:
	var leaked: RefCounted = ClassDB.instantiate("RsWebTransport")
	_check(_open(leaked, url, 0) == "", "open, never freed")
	_check(_settles_at(1), "its network thread: %d" % _threads())
	leaked.reference()
	leaked = null
	_check(_threads() == 1, "the object outlives its variable")
	var started: int = Time.get_ticks_msec()
	var status: GDExtensionManager.LoadStatus = GDExtensionManager.unload_extension(EXTENSION)
	var took: int = Time.get_ticks_msec() - started
	_check(status == GDExtensionManager.LOAD_STATUS_OK, "the extension unloads: %d" % status)
	_check(took < 1500, "joining is bounded: %d ms" % took)
	_check(_settles_at(0), "deinitialisation ends the thread: %d left" % _threads())


func _finish() -> void:
	print("[wt-ext-selftest] %d checks, %d failed" % [_checks, _failures])
	quit(0 if _failures == 0 else 1)
