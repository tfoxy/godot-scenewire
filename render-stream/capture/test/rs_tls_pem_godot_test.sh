#!/usr/bin/env bash
# wss from the consumer's TLS pair given as PEM text (GRC_LIVE_TLS_CERT_PEM / GRC_LIVE_TLS_KEY_PEM),
# on the cached calibrated Godot release template, over two API arms. The pair is a test CA and a
# leaf it signs, generated here; the leaf PEM carries the CA as its chain.
set -euo pipefail
here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
binary="$HOME/.cache/godot-render-stream/templates/4.5.1-stable/linux_release.x86_64"
extension="$1"
module="$(dirname "$extension")/librender_stream_net.so"
if [[ ! -x "$binary" ]]; then
	echo 'SKIP: the TLS PEM test requires the cached 4.5.1 release template'
	exit 77
fi
if [[ ! -f "$module" ]]; then
	echo 'SKIP: the TLS PEM test requires the net module (scripts/build-rs-net.sh)'
	exit 77
fi
if ! command -v openssl > /dev/null; then
	echo 'SKIP: the TLS PEM test requires openssl'
	exit 77
fi

work="$(mktemp -d "$(dirname "$extension")/rs-tls-pem.XXXXXX")"
trap 'rm -rf -- "$work"' EXIT
mkdir -p "$work/project/.godot" "$work/pki" "$work/xdg"
printf 'config_version=5\n' > "$work/project/project.godot"
printf 'list=[]\n' > "$work/project/.godot/global_script_class_cache.cfg"
(
	cd "$work/pki"
	openssl req -x509 -newkey ec -pkeyopt ec_paramgen_curve:P-256 -nodes -days 2 \
		-subj '/CN=render-stream test CA' -keyout ca.key -out ca.pem 2> /dev/null
	openssl req -newkey ec -pkeyopt ec_paramgen_curve:P-256 -nodes -subj '/CN=localhost' \
		-keyout leaf.key -out leaf.csr 2> /dev/null
	printf 'subjectAltName=DNS:localhost,IP:127.0.0.1\n' > leaf.ext
	openssl x509 -req -in leaf.csr -CA ca.pem -CAkey ca.key -CAcreateserial -days 2 \
		-extfile leaf.ext -out leaf.pem 2> /dev/null
	cat leaf.pem ca.pem > chain.pem
)
clean_env=(env -u DISPLAY -u WAYLAND_DISPLAY)
while IFS= read -r name; do
	if [[ "$name" == GRC_* || "$name" == RSTEST_* ]]; then clean_env+=(-u "$name"); fi
done < <(compgen -e)
common=(XDG_DATA_HOME="$work/xdg" RSTEST_CA="$work/pki/ca.pem"
	GRC_MODE=standby GRC_EXTENSION="$extension" GRC_HOOK_LOG=off
	GRC_CALIBRATION="$here/../../calibration/godot-4.5.1-stable-linux-release.json"
	GRC_LIVE_LISTEN=127.0.0.1:0 GRC_LIVE_NET_MODULE="$module")
# refuse <leg> <expected reason text> [VAR=value...]: one API arm that must fail, the live listener
# refused with that reason (the capture's "[grc] live: refused (...)" line; the API reports
# only listen-refused).
refuse() {
	local leg="$1" want="$2"
	shift 2
	local log="$work/godot-$leg.log" rc=0
	"${clean_env[@]}" "${common[@]}" RSTEST_LEG=refuse "$@" \
		timeout 60 "$binary" --headless --path "$work/project" --script "$here/rs_tls_pem_godot_test.gd" \
		> "$log" 2>&1 || rc=$?
	if [[ "$rc" != 0 ]] || ! grep -q '^tls-pem-refused: armed=0 .*listen-refused' "$log" ||
			! grep -qF "[grc] live: refused ($want" "$log"; then
		cat "$log"
		echo "FAIL: TLS PEM leg $leg was not refused with: $want (exit $rc)"
		exit 1
	fi
}
marker="SCENEWIRE$(od -An -N8 -tx1 /dev/urandom | tr -d ' \n')MARKER"
refuse both 'tls-config-invalid: GRC_LIVE_TLS_CERT/KEY and GRC_LIVE_TLS_CERT_PEM/KEY_PEM are exclusive' \
	GRC_LIVE_TLS_CERT="$work/pki/chain.pem" GRC_LIVE_TLS_KEY="$work/pki/leaf.key" \
	GRC_LIVE_TLS_CERT_PEM="$(cat "$work/pki/chain.pem")" GRC_LIVE_TLS_KEY_PEM="$(cat "$work/pki/leaf.key")"
refuse half 'tls-config-invalid: GRC_LIVE_TLS_CERT_PEM and GRC_LIVE_TLS_KEY_PEM go together' \
	GRC_LIVE_TLS_CERT_PEM="$(cat "$work/pki/chain.pem")"
refuse marker 'tls-config-invalid: ' GRC_LIVE_TLS_CERT_PEM="$(cat "$work/pki/chain.pem")" \
	GRC_LIVE_TLS_KEY_PEM="$(printf -- '-----BEGIN PRIVATE KEY-----\n%s\n-----END PRIVATE KEY-----\n' "$marker")"
if grep -q "$marker" "$work/godot-marker.log"; then
	echo 'FAIL: the key text reached the output'
	exit 1
fi

status=0
"${clean_env[@]}" XDG_DATA_HOME="$work/xdg" \
	RSTEST_CA="$work/pki/ca.pem" \
	GRC_LIVE_TLS_CERT_PEM="$(cat "$work/pki/chain.pem")" GRC_LIVE_TLS_KEY_PEM="$(cat "$work/pki/leaf.key")" \
	GRC_MODE=standby GRC_EXTENSION="$extension" GRC_HOOK_LOG=off \
	GRC_CALIBRATION="$here/../../calibration/godot-4.5.1-stable-linux-release.json" \
	GRC_LIVE_LISTEN=127.0.0.1:0 GRC_LIVE_NET_MODULE="$module" \
	timeout 60 "$binary" --headless --path "$work/project" --script "$here/rs_tls_pem_godot_test.gd" \
	> "$work/godot.log" 2>&1 || status=$?
if [[ "$status" != 0 ]] || grep -qE 'SCRIPT ERROR|Parse Error' "$work/godot.log" ||
		! grep -q '^tls-pem-check: arms=2 failures=\[\]$' "$work/godot.log"; then
	cat "$work/godot.log"
	echo "FAIL: TLS PEM check (exit $status)"
	exit 1
fi
if grep -q 'PRIVATE KEY' "$work/godot.log"; then
	echo 'FAIL: key text reached the log'
	exit 1
fi
echo 'tls pem: 2 arms served wss from the PEM environment; both-pairs, half-pair and bad-key arms refused without the key text'
