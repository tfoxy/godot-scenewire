#!/usr/bin/env bash
# Cross-build the manual lifecycle test and both benchmark arms. Copy the five
# files in alloc/bin together to Windows. Run rs_alloc_unload.exe first, then
# rs_alloc_bench_off.exe and rs_alloc_bench_on.exe under the same load.
set -euo pipefail
here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
capture="$here/../capture"
build="$capture/build-windows/alloc"

if [[ -z "${GRC_ALLOC_BUILD_WRAPPED:-}" ]]; then
	export GRC_ALLOC_BUILD_WRAPPED=1
	exec "$here/../../scripts/heavy.sh" windows-alloc --cpu 4 --mem 6144 -- bash "$0" "$@"
fi

. "$here/lib/llvm-mingw.sh"
llvm_mingw_ensure
cmake="${CMAKE:-cmake}"
"$cmake" -S "$capture" -B "$build" \
	-DCMAKE_TOOLCHAIN_FILE="$capture/cmake/llvm-mingw-x86_64.cmake" \
	-DGRC_LLVM_MINGW_ROOT="$LLVM_MINGW_ROOT" -DCMAKE_BUILD_TYPE=RelWithDebInfo \
	-DSCENEWIRE_DEV_PATHS=ON -DSCENEWIRE_CAPTURE_MIMALLOC=ON -DSCENEWIRE_CAPTURE_ALLOC_TOOLS=ON
"$cmake" --build "$build" -j4 --target rs_alloc_unload rs_alloc_bench_off rs_alloc_bench_on
bin="$build/bin"
for file in render_stream_capture.dll rs_alloc_probe.dll; do
	python3 -I "$here/w-alloc-check.py" "$LLVM_MINGW_ROOT/bin/llvm-nm" "$bin/$file" counted
done
python3 -I "$here/w-alloc-check.py" "$LLVM_MINGW_ROOT/bin/llvm-nm" "$bin/rs_alloc_bench_on.exe" on
python3 -I "$here/w-alloc-check.py" "$LLVM_MINGW_ROOT/bin/llvm-nm" "$bin/rs_alloc_bench_off.exe" off
python3 -I "$here/w-imports.py" --objdump "$LLVM_MINGW_ROOT/bin/llvm-objdump" \
	"$bin/rs_alloc_probe.dll" "$bin/rs_alloc_unload.exe" "$bin/rs_alloc_bench_"{off,on}.exe
echo "Windows allocator test and benchmarks built in $bin"
