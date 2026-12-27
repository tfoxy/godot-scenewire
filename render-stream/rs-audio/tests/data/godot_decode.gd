# Writes what Godot 4.5.1 plays of sweep.mp3 and sweep.ogg beside them, as s16le in the file's
# own channels (`<name>.godot`), looping from 0.1 s: where the file ends and the loop begins
# again says its length and what a loop point in seconds means. `tests/sample_decode.rs` holds
# our decoders to it.
#
#   godot --headless --audio-driver Dummy --script <this file>
#
# The files are made by:
#   ffmpeg -f lavfi -i "aevalsrc='0.5*sin(2*PI*(200+3000*t)*t)':s=44100:d=0.3" \
#     -c:a libmp3lame -b:a 64k sweep.mp3
#   ffmpeg -f lavfi -i "aevalsrc='0.5*sin(2*PI*(200+3000*t)*t)|0.4*sin(2*PI*660*t)':s=44100:d=0.3" \
#     -c:a libvorbis -q:a 2 -page_duration 50000 -fflags +bitexact -flags:a +bitexact \
#     -map_metadata -1 sweep.ogg
extends SceneTree

# The frames of silence Godot's resampler puts before a stream played at its own rate.
const HISTORY := 2
# The frames written: the file's 0.3 s and some of its loop.
const FRAMES := 14730

func _init() -> void:
	var dir: String = get_script().resource_path.get_base_dir()
	assert(AudioServer.get_mix_rate() == 44100.0, "the files are 44100 Hz")
	_decode(AudioStreamMP3.load_from_file(dir.path_join("sweep.mp3")), dir.path_join("sweep.mp3"), 1)
	_decode(AudioStreamOggVorbis.load_from_file(dir.path_join("sweep.ogg")), dir.path_join("sweep.ogg"), 2)
	quit()

func _decode(stream: AudioStream, path: String, channels: int) -> void:
	stream.loop = true
	stream.loop_offset = 0.1
	var playback := stream.instantiate_playback()
	playback.start()
	var mixed := playback.mix_audio(1.0, HISTORY + FRAMES)
	var out := FileAccess.open(path + ".godot", FileAccess.WRITE)
	for i in range(HISTORY, mixed.size()):
		for channel in channels:
			out.store_16(clampi(roundi(mixed[i][channel] * 32768.0), -32768, 32767) & 0xffff)
	print(path.get_file(), " length_s=", stream.get_length(), " mixed=", mixed.size())
