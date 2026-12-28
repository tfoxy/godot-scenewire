#!/usr/bin/env bash
# The legs of the material scene. run-rigid3d.sh sources this file and calls
# these from run_leg, whose variables, processes, waits and cleanup they use.
# Each wait names the process whose record it waits for.

materials_legs=(direct local-reference no-send delay retire late-join pose)

# The fixture builds these two payloads, so their names are fixed. The judge takes
# the names from the stream: a stale name here makes a leg fail, never pass.
materials_mesh=f3487c725a07bd4e117f55141140a15b08ffcbb7356365065d59f14cbf685417
materials_texture=c5dc70c785c3bdadff313964190fb9fcdc00d47c51542b98e9fa90e8af86c6d3

materials_stage_host() {
	local file
	# Tracked fixture files only, as for version 1. The import builds the project's cache.
	git ls-files -z render-stream/fixtures/rigid3d-materials | tar -c --null -T - | tar -x -C "$secret/host" --strip-components=3
	# The scene's script extends version 1's and takes its loader.
	for file in rigid3d.gd loader.gd; do
		[[ -e "$secret/host/$file" ]] || cp -- "$root/render-stream/fixtures/rigid3d/$file" "$secret/host/"
	done
	cp -- "$root"/render-stream/fixtures/rigid3d-adapter/{adapter.gd,adapter_v2.gd} "$secret/host/"
}

materials_configure() {
	receiver_flag=--rigid3d=2 hook_log=on relayed=false
	case "$leg" in
		local-reference) host_args+=(--local-input); plan=observe relayed=true ;;
		no-send) plan=no-send relayed=true ;;
		pose) host_args+=("--camera-pose=$pose"); plan=observe ;;
		# T's answer is held until the receiver has drawn while waiting for it.
		delay) relay_args+=(--hold "response:$materials_texture" --release-file "$secret/control/release"
			--observations "$dir/receiver" --driver-log "$dir/driver.jsonl")
			relayed=true fetch_timeout=60000 ;;
		# The request for T is held until the host no longer uses T.
		retire) relay_args+=(--hold "request:$materials_texture" --release-file "$secret/control/release"
			--host-log "$dir/host/host.jsonl")
			relayed=true fetch_timeout=60000 ;;
	esac
	# Resource requests take their own connections to the relayed port.
	if "$relayed"; then relay_args+=(--resources); fi
}

materials_wait_hold() {
	wait_row "$dir/relay.jsonl" --match '{"event":"hold"}' --pid "$relay_pid"
}

# Sets picture_seq to the number of the first picture the host selected with a
# state version.
materials_wait_selected() {
	local selected
	await "$secret/helper.out" "$wait_python" -B "$wait_helper" "$host_log" --match "{\"event\":\"selected\",\"version\":$1}" --pid "$host_pid"
	selected="$(<"$secret/helper.out")"
	picture_seq="$(exec python3 -c 'import json,sys; print(json.load(sys.stdin)["seq"])' <<<"$selected")"
}

# The picture of one host version, selected by the host and ready at the receiver.
materials_wait_picture() {
	local picture_seq
	materials_wait_selected "$1"
	wait_row "$observations" --match "{\"event\":\"ready\",\"seq\":$picture_seq}" --pid "$receiver_pid"
}

# The picture of one host version, with its credited submitted acknowledgement in
# the host's own tap.
materials_wait_submitted() {
	local picture_seq
	materials_wait_selected "$1"
	wait_row "$dir/tap/live-1.jsonl" --match "{\"event\":\"ack\",\"stage\":\"submitted\",\"seq\":$picture_seq,\"credited\":true}" --pid "$host_pid"
}

materials_wait_driver() {
	wait_row "$driver_log" --match '{"event":"complete"}' --pid "$driver_pid"
	wait_exit "$driver_pid"
	reap driver_pid driver_status
	[[ "$driver_status" == 0 ]]
}

materials_wait_gestures() {
	wait_row "$host_log" --match '{"event":"closed","ok":true}' --count "$1" --pid "$host_pid"
}

# Once the host has retired T, what it answers for T and P, asked at the host
# itself while the receiver is still connected. Then the host's log has both.
materials_probe() {
	local log="$secret/evidence/resources.jsonl" retired digest
	retired="{\"op\":\"retire\",\"hash\":\"$materials_texture\"}"
	wait_row "$log" --match "$retired" --pid "$host_pid"
	local command=(python3 -B "$probe_script" probe --port "$port" --credential-file "$secret/evidence/live-token"
		--out "$dir/probe.jsonl" "$materials_texture" "$materials_mesh")
	record_command probe "${command[@]}"
	await /dev/null "${command[@]}"
	for digest in "$materials_texture:404" "$materials_mesh:200"; do
		wait_row "$log" --match "{\"op\":\"http-get\",\"hash\":\"${digest%:*}\",\"http_status\":${digest#*:}}" --after "$retired" --pid "$host_pid"
	done
}

# The host's resource log names more than the judge reads, and stays private. Its
# named rows and fields are copied out before the private directory is removed.
materials_reduce() {
	await /dev/null python3 -B "$reduce_script" reduce "$secret/evidence/resources.jsonl" "$dir/host-resources.jsonl" --texture "$materials_texture"
}

# A second receiver joins after two clicks and sees what continuous play left.
materials_late_join() {
	materials_wait_driver
	materials_wait_gestures 2
	barrier
	end_view
	join_second_receiver
	touch "$secret/control/finish"
}

# The end of the legs whose driver only observes, once the picture of the last
# state, host version 5, is ready.
materials_observed() {
	materials_wait_picture 5
	barrier
	stop_observer driver
	materials_probe
	end_view
	touch "$secret/control/finish"
}

# The end of the legs whose driver plays $1 clicks.
materials_played() {
	materials_wait_driver
	materials_wait_gestures "$1"
	barrier
	materials_probe
	end_view
	touch "$secret/control/finish"
}

materials_leg() {
	case "$leg" in
		direct) materials_played 4 ;;
		delay)
			materials_wait_hold
			wait_row "$observations" --match '{"event":"waiting_frame","same":true}' --count 30 --pid "$receiver_pid"
			wait_row "$driver_log" --match '{"event":"refused"}' --pid "$driver_pid"
			touch "$secret/control/release"
			materials_played 4
			;;
		retire)
			materials_wait_hold
			touch "$secret/control/retire"
			local retired='{"event":"state","cause":"retire"}'
			wait_row "$host_log" --match "$retired" --pid "$host_pid"
			wait_row "$host_log" --match '{"event":"sample"}' --after "$retired" --count 35 --pid "$host_pid"
			touch "$secret/control/release"
			materials_played 1
			;;
		late-join) materials_late_join ;;
		local-reference)
			# The initial registration and four clicks.
			materials_wait_gestures 4
			materials_observed
			;;
		no-send)
			wait_row "$driver_log" --match '{"event":"complete"}' --pid "$driver_pid"
			barrier
			stop_observer driver
			end_view
			touch "$secret/control/finish"
			;;
		pose)
			# No click can be planned for an unknown pose. The host goes one state further,
			# from 0 to 4, each time its own tap has the credited submitted acknowledgement
			# of the state before. The host takes each control before it selects a picture
			# of the next state, so no control is made while one is waiting.
			local version
			for version in 1 2 3 4; do
				materials_wait_submitted "$version"
				touch "$secret/control/advance"
			done
			materials_observed
			;;
		*)
			echo "rigid3d: no steps for leg $leg" >&2 || true
			return 1
			;;
	esac
}
