class_name RsConfig
extends RefCounted
## The receiver's one configuration reader. Every
## RS_RECEIVER_* value is read through get_env(): the process environment first, then
## `--rs-env=NAME=VALUE` from OS.get_cmdline_user_args() (the words after `--` on the command
## line).
##
## A name given twice in --rs-env keeps its last value. An empty environment value counts as
## unset (the receiver already treats "" as unset everywhere), so --rs-env can supply it.

const ARG_PREFIX: String = "--rs-env="

static var _args: Dictionary[String, String] = {}
static var _parsed: bool = false


## The value of `variable`: environment first, then --rs-env, else "".
static func get_env(variable: String) -> String:
	var value: String = OS.get_environment(variable)
	if value != "":
		return value
	_parse_args()
	var given: String = _args.get(variable, "")
	return given


static func _parse_args() -> void:
	if _parsed:
		return
	_parsed = true
	for arg: String in OS.get_cmdline_user_args():
		if not arg.begins_with(ARG_PREFIX):
			continue
		var pair: String = arg.substr(ARG_PREFIX.length())
		var equals: int = pair.find("=")
		if equals <= 0:
			continue
		var arg_name: String = pair.substr(0, equals)
		var arg_value: String = pair.substr(equals + 1)
		if arg_name == "RS_RECEIVER_HSR":
			# Android am --esa splits on commas, so command-line options can use semicolons.
			arg_value = arg_value.replace(";", ",")
		_args[arg_name] = arg_value
