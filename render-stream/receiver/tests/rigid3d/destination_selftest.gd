extends SceneTree
## Offline tests of the standalone WebSocket destination authority.

func _initialize() -> void:
	var accepted: Array[Dictionary] = [
		{"url": "ws://127.0.0.1:1", "host": "127.0.0.1", "port": 1},
		{"url": "ws://127.0.0.1:65535/replay", "host": "127.0.0.1", "port": 65535},
		{"url": "ws://127.0.0.1:0080/path?query#fragment", "host": "127.0.0.1", "port": 80},
		{"url": "ws://[::1]:1/", "host": "::1", "port": 1},
		{"url": "ws://[::1]:65535", "host": "::1", "port": 65535},
		{"url": "ws://[::1]:80/@path?query#fragment", "host": "::1", "port": 80},
	]
	var rejected: Array[String] = [
		"", "wss://127.0.0.1:80/", "WS://127.0.0.1:80/", "127.0.0.1:80/",
		"ws://127.0.0.2:80/", "ws://192.0.2.1:80/", "ws://localhost:80/",
		"ws://127.0.0.1.example:80/", "ws://127.0.0.1.:80/", "ws://127.000.0.1:80/",
		"ws://::1:80/", "ws://[::ffff:127.0.0.1]:80/", "ws://[0:0:0:0:0:0:0:1]:80/",
		"ws://127.0.0.1:80@127.0.0.1:81/", "ws://[::1]:80@127.0.0.1:81/",
		"ws://127.0.0.1:80?query", "ws://[::1]:80?query/replay",
		"ws://127.0.0.1:80#fragment/replay", "ws://[::1]:80#fragment",
		"ws://127.0.0.1:", "ws://[::1]:/", "ws://127.0.0.1:0/",
		"ws://127.0.0.1:65536/", "ws://[::1]:999999999999999999999999/",
		"ws://127.0.0.1:+80/", "ws://[::1]:-80/", "ws://127.0.0.1:8.0/",
		"ws://127.0.0.1: 80/", "ws://[::1]:80 /", "ws://127.0.0.1:80 ",
		"ws://127.0.0.1:80\n", " ws://127.0.0.1:80/", "ws://127.0.0.1:８０/", "ws://127.0.0.1:80\\path",
	]
	var failures: int = 0
	for entry: Dictionary in accepted:
		var expected: Dictionary = {"host": entry["host"], "port": entry["port"]}
		var url: String = entry["url"]
		var actual: Dictionary = RsLiveClient.loopback_origin(url)
		if actual != expected:
			printerr("destination self-test: %s returned %s; expected %s" % [JSON.stringify(url), actual, expected])
			failures += 1
	for url: String in rejected:
		var actual: Dictionary = RsLiveClient.loopback_origin(url)
		if not actual.is_empty():
			printerr("destination self-test: %s unexpectedly returned %s" % [JSON.stringify(url), actual])
			failures += 1
	print("destination self-test: %d passed, %d failed" % [accepted.size() + rejected.size() - failures, failures])
	quit(1 if failures > 0 else 0)
