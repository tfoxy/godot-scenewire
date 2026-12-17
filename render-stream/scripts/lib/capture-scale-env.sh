#!/usr/bin/env bash

# Build the isolated capture-scale fixture environment. Overrides go last so env uses their values.
# capture_scale_env ARRAY DIR ARMED MODE FRAMES EXTENSION CALIBRATION PORT [NAME=value ...]
capture_scale_env() {
	local -n capture_env="$1"
	local dir="$2" armed="$3" mode="$4" frames="$5" extension="$6" calibration="$7" port="$8"
	shift 8
	capture_env=(HOME="$HOME" PATH="$PATH" RS_FIXTURE_ARM=born RS_FIXTURE_QUIT_FRAME="$frames"
		RS_SCALE_REPORT="$dir/scale-report.json")
	if [ "$armed" = 1 ]; then
		capture_env+=(GRC_EXTENSION="$extension" GRC_CALIBRATION="$calibration" GRC_MODE=arm
			GRC_EVIDENCE_DIR="$dir/evidence" GRC_STREAM_VERSION=24 GRC_ADOPT=arm GRC_UNKNOWN_ITEM=skip
			GRC_TEXTURE_DECODE=engine GRC_TEXTURE_WORKERS=2 GRC_ROOT_SIZE=presentation:1920x1080
			GRC_MIRROR_MAX_ITEMS=32768 GRC_MIRROR_MAX_COMMANDS=16384
			GRC_RESOURCE_MAX_PAYLOAD_BYTES=268435456 GRC_RESOURCE_BUDGET_BYTES=8589934592)
		if [ "$mode" = live ]; then
			capture_env+=(GRC_LIVE_LISTEN="127.0.0.1:$port")
		else
			capture_env+=(GRC_STREAM_PATCH_OUT="$dir/recording-patch.rs24" GRC_RESOURCE_STORE_DIR="$dir/store")
		fi
	fi
	capture_env+=("$@")
}
