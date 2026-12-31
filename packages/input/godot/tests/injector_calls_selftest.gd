extends SceneTree
## Calls into GswInputInjector from handlers of its own events and signals run one after another.
##   - Random check, fixed seeds: two sources drive every kind of held control while handlers call
##     back in. After each outermost call, what was sent equals what is held. The same calls made in
##     the same order without handlers send the same events and end in the same state.
##   - Directed cases: the code of a queued message, the limit, a listener that closes the channel of
##     the pad just attached, one that finds a detached pad gone, and the node leaving the tree.
##
## Prints "[injector-calls-selftest] ok N cases" and quits 0, or prints each failure and quits 1.

const TAG: String = "[injector-calls-selftest]"
const CASES: int = 400
const KINDS: Array[String] = ["key", "action", "joypad_button", "joypad_motion", "mouse_button", "screen_touch"]
const ACTIONS: Array[String] = ["gsw_test_jump", "gsw_test_right"]
const KEYS: Array[int] = [87, 68, 69]

var _rng: RandomNumberGenerator = RandomNumberGenerator.new()
var _injector: GswInputInjector
var _failures: int = 0
## Controls the events sent so far leave pressed.
var _down: Dictionary = {}
var _sent: Array[String] = []
## Every call, in the order it was made: [method, arguments].
var _calls: Array[Array] = []
## Number of the handler run -> how many calls it makes.
var _plan: Dictionary = {}
var _handled: int = 0
var _now: int = 0
## Per source: epoch, seq and channel of its last hello.
var _epochs: Dictionary = {}
var _seqs: Dictionary = {}
var _channels: Dictionary = {}


func _process(_delta: float) -> bool:
	var bad: Dictionary = {}
	var nested: int = 0
	for index in CASES:
		nested += _random_case(index + 1, bad)
	if not bad.is_empty() or nested < CASES:
		_fail("random check", "%s of %d cases, %d nested calls" % [str(bad), CASES, nested])
	_queued_message()
	_limit()
	_reassert_limit()
	_attached_listener_closes()
	_detached_listener_reads()
	_timeout_turned_off()
	_node_leaves()
	if _failures == 0:
		print("%s ok %d cases" % [TAG, CASES + 7])
	quit(1 if _failures > 0 else 0)
	return true


func _fail(where: String, detail: String) -> void:
	_failures += 1
	print("%s FAIL: %s: %s" % [TAG, where, detail])


# --- random check ------------------------------------------------------------------------------

func _random_case(case_seed: int, bad: Dictionary) -> int:
	_rng.seed = case_seed
	_calls.clear()
	_now = 0
	_epochs.clear()
	_seqs.clear()
	_channels.clear()
	var share: bool = _rng.randi() % 2 == 0
	_start(share)
	for plan_index in 1 + _rng.randi() % 5:
		_plan[1 + _rng.randi() % 25] = 1 + _rng.randi() % 3
	var outermost: int = 12
	for call_index in outermost:
		_call(_random_call())
		if not _same(_down, _held()):
			bad["sent is not held"] = bad.get("sent is not held", 0) + 1
			break
	var calls: Array[Array] = _calls.duplicate()
	var down: Dictionary = _down.duplicate()
	var sent: Array[String] = _sent.duplicate()
	var stats: Dictionary = _injector.stats()
	var pads: Array[int] = _injector.remote_joypads()

	_start(share)
	for item in calls:
		_call(item)
	if not _same(_down, down) or _injector.stats() != stats or _injector.remote_joypads() != pads:
		bad["other end state"] = bad.get("other end state", 0) + 1
	elif _sent != sent:
		bad["other events"] = bad.get("other events", 0) + 1
	return calls.size() - outermost


func _start(share: bool) -> void:
	_down = {}
	_sent = []
	_plan = {}
	_handled = 0
	_injector = GswInputInjector.new()
	_injector.configure({
		"accept_kinds": KINDS, "allowed_actions": ACTIONS, "share_devices": share, "lease_ms": 50,
		"stale_timeout_ms": 200, "missing_target": "drop",
	})
	_injector.event_sink = _sink
	_injector.source_opened.connect(_on_two)
	_injector.source_closed.connect(_on_one)
	_injector.rejected.connect(_on_three)
	_injector.joypad_attached.connect(_on_three)
	_injector.joypad_detached.connect(_on_three)
	_injector.target_missing.connect(_on_two)


func _sink(event: InputEvent) -> void:
	var control: String = ""
	var pressed: bool = false
	var value: String = "down"
	if event is InputEventKey:
		var key: InputEventKey = event
		control = "key %d" % key.physical_keycode
		pressed = key.pressed
	elif event is InputEventAction:
		var action: InputEventAction = event
		control = "action %s" % action.action
		pressed = action.pressed
	elif event is InputEventJoypadButton:
		var button: InputEventJoypadButton = event
		control = "button %d %d" % [button.device, button.button_index]
		pressed = button.pressed
	elif event is InputEventJoypadMotion:
		var motion: InputEventJoypadMotion = event
		control = "axis %d %d" % [motion.device, motion.axis]
		pressed = motion.axis_value != 0.0
		value = "%.2f" % motion.axis_value
	elif event is InputEventMouseButton:
		var mouse: InputEventMouseButton = event
		control = "mouse %d" % mouse.button_index
		pressed = mouse.pressed
	elif event is InputEventScreenTouch:
		var touch: InputEventScreenTouch = event
		control = "touch %d" % touch.index
		pressed = touch.pressed
	if pressed:
		_down[control] = true
	else:
		_down.erase(control)
	_sent.append("%s %s" % [control, value if pressed else "up"])
	_handler()


func _on_one(_a: Variant) -> void:
	_handler()


func _on_two(_a: Variant, _b: Variant) -> void:
	_handler()


func _on_three(_a: Variant, _b: Variant, _c: Variant) -> void:
	_handler()


func _handler() -> void:
	_handled += 1
	var count: int = _plan.get(_handled, 0)
	for call_index in count:
		_call(_random_call())


func _call(item: Array) -> void:
	_calls.append(item)
	var method: String = item[0]
	var arguments: Array = item[1]
	_injector.callv(method, arguments)


func _random_call() -> Array:
	_now += _rng.randi() % 80
	var channel: String = str(_rng.randi() % 2)
	var pick: int = _rng.randi() % 100
	if pick < 10:
		return ["on_focus_lost", []]
	if pick < 18:
		return ["reassert", []]
	if pick < 22:
		return ["release_all", []]
	if pick < 30:
		return ["tick", [_now]]
	if pick < 35:
		return ["close_channel", [channel, _now]]
	var source: String = ["a", "b"][_rng.randi() % 2]
	var message: Dictionary = {}
	if pick < 47 or not _epochs.has(source):
		_epochs[source] = _rng.randi() % 100000
		_seqs[source] = 0
		_channels[source] = channel
		message = {"type": "hello", "format": "gsw-input/1", "source": source, "epoch": _epochs[source]}
		return ["receive", [channel, JSON.stringify(message), _now]]
	var seq: int = _seqs[source]
	_seqs[source] = seq + 1
	message = {"epoch": _epochs[source], "seq": seq + 1}
	if pick < 62:
		_random_sync(message)
	elif pick < 66:
		message["type"] = "reset"
	elif pick < 69:
		message["type"] = "bye"
	else:
		message["type"] = "events"
		var records: Array = [{"event": "target", "handle": 1, "path": "/root/none"}]
		for record_index in 1 + _rng.randi() % 4:
			var pressed: bool = _rng.randi() % 5 < 3
			records.append(_record(KINDS[_rng.randi() % KINDS.size()], _rng.randi() % 2, pressed))
		message["events"] = records
	return ["receive", [_channels[source], JSON.stringify(message), _now]]


func _random_sync(message: Dictionary) -> void:
	var scope: int = _rng.randi() % 3
	var kind: String = ["key", "joypad_button", "screen_touch"][scope]
	message["type"] = "sync"
	message["scope"] = ["keyboard", "joypad", "pointer"][scope]
	if scope == 1:
		message["device"] = 0
	var held: Array = []
	for index in _rng.randi() % 4:
		var record: Dictionary = _record(kind, index, true)
		if _rng.randi() % 2 == 0:
			held.append(record)
		else:
			held.push_front(record)
	message["held"] = held


func _record(kind: String, index: int, pressed: bool) -> Dictionary:
	match kind:
		"key":
			return {"event": kind, "physical_keycode": KEYS[index], "pressed": pressed}
		"action":
			return {"event": kind, "action": ACTIONS[index], "pressed": pressed}
		"joypad_button":
			return {"event": kind, "button_index": index, "pressed": pressed}
		"joypad_motion":
			return {"event": kind, "axis": index, "axis_value": _rng.randf_range(-1.0, 1.0) if pressed else 0.0}
		"mouse_button":
			var target: int = _rng.randi() % 2
			return {"event": kind, "button_index": index + 1, "pressed": pressed, "position": [1, 1], "target": target}
	return {"event": kind, "index": index, "pressed": pressed, "position": [1, 1]}


## What the injector's own books say is pressed, named as `_sink` names it.
func _held() -> Dictionary:
	var out: Dictionary = {}
	var sources: Array = _injector._sources.values()
	for source_index in sources.size():
		var source: GswInputInjector._Source = sources[source_index]
		_add(out, "key", source.keys, 0)
		_add(out, "action", source.actions, 0)
		_add(out, "button", source.buttons, 7)
		_add(out, "axis", source.axes, 4)
	for bit in 9:
		if (_injector._pointer._held & (1 << bit)) != 0:
			out["mouse %d" % (bit + 1)] = true
	var touches: Array = _injector._pointer._touches.values()
	for touch_index in touches.size():
		var held: Dictionary = touches[touch_index]
		_add(out, "touch", held, 0)
	return out


## `bits`: how far the device is shifted in a pad control's id, 0 for the others.
static func _add(out: Dictionary, label: String, held: Dictionary, bits: int) -> void:
	var ids: Array = held.keys()
	for id_index in ids.size():
		if bits == 0:
			out["%s %s" % [label, str(ids[id_index])]] = true
		else:
			var id: int = ids[id_index]
			out["%s %d %d" % [label, id >> bits, id & ((1 << bits) - 1)]] = true


static func _same(a: Dictionary, b: Dictionary) -> bool:
	return a.size() == b.size() and a.has_all(b.keys())


# --- directed cases ----------------------------------------------------------------------------

## Handlers reach the injector through a `box` that is emptied at the end: one that captured the
## injector itself would keep it alive.
##
## A started injector whose source "a" said hello on channel "c"; `got` collects "87+" for a press.
func _directed(got: Array[String], handler: Callable) -> GswInputInjector:
	var injector := GswInputInjector.new()
	_hello(injector)
	injector.event_sink = func(event: InputEvent) -> void:
		var name: String = ""
		if event is InputEventKey:
			var key: InputEventKey = event
			name = "%d%s" % [key.physical_keycode, "+" if key.pressed else "-"]
		else:
			var button: InputEventJoypadButton = event
			name = "pad%s" % ("+" if button.pressed else "-")
		got.append(name)
		handler.call(name)
	return injector


func _hello(injector: GswInputInjector) -> void:
	injector.receive("c", '{"type":"hello","format":"gsw-input/1","source":"a","epoch":1}', 0)


func _events(seq: int, records: Array) -> String:
	return JSON.stringify({"type": "events", "epoch": 1, "seq": seq, "events": records})


func _key(code: int, pressed: bool) -> Dictionary:
	return {"event": "key", "physical_keycode": code, "pressed": pressed}


func _expect(where: String, got: Variant, want: Variant) -> void:
	if str(got) != str(want):
		_fail(where, "%s, expected %s" % [str(got), str(want)])


## A message fed by a handler waits for the whole running message.
func _queued_message() -> void:
	var got: Array[String] = []
	var codes: Array[String] = []
	var box: Array[GswInputInjector] = []
	box.append(_directed(got, func(name: String) -> void:
		if name == "87+":
			codes.append(box[0].receive("c", _events(2, [_key(87, false)]), 0))))
	codes.append(box[0].receive("c", _events(1, [_key(87, true), _key(68, true)]), 0))
	box.clear()
	_expect("queued message", [codes, got], [["queued", ""], ["87+", "68+", "87-"]])


## A handler that answers every event with a message is cut off; a close made then still runs.
func _limit() -> void:
	var got: Array[String] = []
	var codes: Dictionary = {}
	var seq: Array[int] = [1]
	var box: Array[GswInputInjector] = []
	box.append(_directed(got, func(name: String) -> void:
		seq[0] += 1
		var code: String = box[0].receive("c", _events(seq[0], [_key(87, name == "87-")]), 0)
		codes[code] = codes.get(code, 0) + 1
		if code != "queued":
			box[0].close_channel("c", 0)))
	box[0].max_events_per_second = 0
	box[0].receive("c", _events(1, [_key(87, true)]), 0)
	var injector: GswInputInjector = box[0]
	injector.event_sink = Callable()
	box.clear()
	var limit: int = GswInputInjector.MAX_QUEUED
	var refused: int = got.size() - limit
	_expect("limit", [codes, injector.stats()], [{"queued": limit, "reentrant-limit": refused}, {"reentrant-limit": refused}])
	_expect("limit, last event", got[got.size() - 1], "87-")
	_expect("limit, next call", injector.receive("c", _events(9999, [_key(87, true)]), 0), "no-hello")


## A handler that loses focus on every press and gets it back on every release is cut off too: nothing
## stays down, and the next `reassert()` still brings both keys back.
func _reassert_limit() -> void:
	const GUARD: int = 20000
	var got: Array[String] = []
	var box: Array[GswInputInjector] = []
	box.append(_directed(got, func(name: String) -> void:
		if got.size() > GUARD:
			return
		if name.ends_with("+"):
			box[0].on_focus_lost()
		else:
			box[0].reassert()))
	var injector: GswInputInjector = box[0]
	injector.receive("c", _events(1, [_key(87, true), _key(68, true)]), 0)
	box.clear()
	if got.size() > GUARD:
		_fail("reassert limit", "still running after %d events" % GUARD)
	_expect("reassert limit, counted", injector.stats().get("reentrant-limit", 0) > 0, true)
	_expect("reassert limit, last events", [got.count("87+") - got.count("87-"), got.count("68+") - got.count("68-")], [0, 0])
	got.clear()
	injector.event_sink = func(event: InputEventKey) -> void: got.append("%d%s" % [event.physical_keycode, "+" if event.pressed else "-"])
	injector.reassert()
	got.sort()
	_expect("reassert limit, next call", got, ["68+", "87+"])


## With default settings: the pad's first press still goes out, then the close releases it.
func _attached_listener_closes() -> void:
	var got: Array[String] = []
	var injector: GswInputInjector = _directed(got, func(_name: String) -> void: pass)
	var box: Array[GswInputInjector] = [injector]
	injector.joypad_attached.connect(func(_device: int, _source: String, _slot: int) -> void:
		box[0].close_channel("c", 0))
	injector.receive("c", _events(1, [{"event": "joypad_button", "button_index": 0, "pressed": true}]), 0)
	box.clear()
	_expect("attached listener closes", got, ["pad+", "pad-"])


func _detached_listener_reads() -> void:
	var got: Array[String] = []
	var seen: Array = []
	var injector: GswInputInjector = _directed(got, func(_name: String) -> void: pass)
	var box: Array[GswInputInjector] = [injector]
	injector.joypad_detached.connect(func(_device: int, source: String, slot: int) -> void:
		seen.append([box[0].device_for(source, slot), box[0].remote_joypads(), box[0].pointer_device_for(source)]))
	injector.receive("c", _events(1, [{"event": "joypad_button", "button_index": 0, "pressed": true}]), 0)
	injector.lease_ms = 0
	injector.close_channel("c", 0)
	# Asking for the block did not lease it again.
	injector.receive("c", '{"type":"hello","format":"gsw-input/1","source":"b","epoch":1}', 0)
	seen.append(injector.pointer_device_for("b"))
	box.clear()
	_expect("detached listener reads", seen, [[-1, [], 64], 64])


## Turning the timeout off in a handler ends the timeouts of the running tick.
func _timeout_turned_off() -> void:
	var got: Array[String] = []
	var box: Array[GswInputInjector] = []
	box.append(_directed(got, func(_name: String) -> void: box[0].stale_timeout_ms = 0))
	var injector: GswInputInjector = box[0]
	injector.receive("c", _events(1, [_key(87, true)]), 0)
	injector.receive("d", '{"type":"hello","format":"gsw-input/1","source":"b","epoch":1}', 1000)
	injector.receive("d", _events(1, [_key(68, true)]), 1000)
	got.clear()
	injector.stale_timeout_ms = 100
	injector.tick(1000)
	box.clear()
	_expect("timeout turned off", [got, injector.stats()], [["87-"], {"stale-timeout": 1}])


## A handler frees the node that hosts the injector in the middle of a message.
func _node_leaves() -> void:
	var got: Array[String] = []
	var box: Array[Node] = [GswInputInjectorNode.new()]
	var host: GswInputInjectorNode = box[0]
	host.injector = _directed(got, func(_name: String) -> void:
		if not box.is_empty():
			var node: Node = box.pop_back()
			root.remove_child(node)
			node.free())
	root.add_child(host)
	host.injector.receive("c", _events(1, [_key(87, true), _key(68, true)]), 0)
	_expect("node leaves", got, ["87+", "68+", "87-", "68-"])
