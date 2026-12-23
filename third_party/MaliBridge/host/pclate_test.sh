#!/bin/bash
# A pipeline compile that ends AFTER the pipeline-cache saver has already written (and cleared its dirty mark) must still get saved:
# the compile outlived the watchdog's limit (the caller got a failed create at the limit; the driver kept compiling on the runner and
# put its result into the device's pipeline cache when it ended, long after vkb_pcache_create_compute's own create-time dirty mark
# was cleared by a save). Without a mark from the runner's end that result is in the cache and never written, unless another
# pipeline is made later (player logs: the converters of a BC game cut at 10 s were rebuilt from nothing in every session).
#   1  the server saves every second (VKBRIDGE_PCACHE_SAVE_S=1), a marked compute pipeline takes 5 s in the "driver" against a 2 s limit
#      (cut at 2 s, nothing else is made after it; the saver has been through twice before the compile ends): the runner's end marks
#      the cache for the next save (the server says so). The injected slow compile adds no data to the driver's cache (a 36 byte
#      file), so the mark is judged from that line, not from a larger file
# Needs the desktop driver whose cache data grows with its pipelines (RADV, VKB_HOST_ICD to change). Prints "OK:" / "FAILED:" last.
cd "$(dirname "$0")"
out=${VKB_OUT:-$PWD/out}
fails=0
sock=${XDG_RUNTIME_DIR:-/tmp}/vkbridge-pclate-$$.sock
work=$(mktemp -d)
trap 'rm -rf "$work"; rm -f "$sock"' EXIT
icd=${VKB_HOST_ICD:-/usr/share/vulkan/icd.d/radeon_icd.json}
[ -f "$icd" ] || { echo "OK: skipped (no desktop driver with a growing pipeline cache: set VKB_HOST_ICD)"; exit 0; }
step() { if [ "$1" = 0 ]; then echo "  ok   $2"; else echo "  FAIL $2"; fails=$((fails+1)); fi; }
rm -f "$sock"
env VKBRIDGE_PCACHE_SAVE_S=1 VKBRIDGE_TEST_CRASH_PIPELINE=slow VKBRIDGE_TEST_SLOW_S=5 VKBRIDGE_COMPILE_TIMEOUT_S=2 VKBRIDGE_COMPILE_WARN_S=1 \
    VK_DRIVER_FILES=$icd VK_ICD_FILENAMES= "$out/vkbridge-server" --socket "$sock" --log "$work/server.log" --cache-dir "$work/c" >/dev/null 2>&1 &
srv=$!
for _ in $(seq 50); do [ -S "$sock" ] && break; sleep 0.1; done
env CC_PCLATE_S=9 VKBRIDGE_SOCKET=$sock VK_DRIVER_FILES=$out/vkbridge_icd.json VK_ICD_FILENAMES= timeout 150 "$out/crash_contain_check" --pclate >"$work/t.log" 2>&1
kill $srv 2>/dev/null; wait $srv 2>/dev/null
[ -n "${VKB_KEEP:-}" ] && cp "$work/server.log" "$VKB_KEEP/pclate.server.log"
grep -E "ended in the driver|marked for the next save|pipeline cache saved" "$work/server.log" | sed 's/^/    | /' | cut -c1-200
n_end=$(grep -c "compile runner: .*ended in the driver" "$work/server.log")
after=$(grep -c "marked for the next save" "$work/server.log")
[ "$n_end" -ge 1 ] && [ "$after" -ge 1 ]
step $? "1 a compile ended after the limit ($n_end runner end): the cache marked for the next save $after time(s) when it ended"
if [ $fails = 0 ]; then echo "OK: a compile that ends after a save marks the cache for the next one"; exit 0; else echo "FAILED: $fails step(s)"; exit 1; fi
