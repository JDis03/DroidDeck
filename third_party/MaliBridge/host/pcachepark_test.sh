#!/bin/bash
# The program's pipeline cache parked while memory is low and no pipeline is being made (RAMSPLIT-RE8: RE Village's
# cache is 117 MB on disk and 354-380 MB in the driver for the whole session, all of its 12.7k title pipelines found in it;
# its file loads in ~54 ms). A server of its own on the desktop driver (spec-valid calls only), told memory is low
# (VKBRIDGE_FAKE_MEMAVAIL_MB 500 of 8000), saving every 2 s, parking after 3 quiet seconds (VKBRIDGE_PCACHE_PARK_S=3):
#   1  run A makes 64 pipelines: saved to the program's file (64 new);
#   2  run B makes pipelines 0..31 (all found), holds 12 s, then makes 32..63 (the next burst):
#      a. the cache is parked in the quiet spell: 'pipeline cache ... parked' with the KB given back;
#      b. the next burst makes it again from its file first: 'made again from its file' with KB and ms;
#      c. the second burst is found in the cache all the same: the driver's creation feedback says 64 built, 64 found;
#      d. the file is not emptied by the park: run C finds all 64 again.
#   3  a second device of the same game starts during the first one's quiet spell (RE Village opens several devices on its
#      file; each start touches the file's time for the trim): the first device still parks (test77pr C2 on the S10+: device
#      52 started at 23:25, device 51's cache was never parked because its file 'changed' by time only).
# Without the park (the old server) a fails. Prints one line per step and "OK: ..." / "FAILED: ..." last.
cd "$(dirname "$0")"
out=${VKB_OUT:-$PWD/out}
work=$(mktemp -d)
sock=${XDG_RUNTIME_DIR:-/tmp}/vkbridge-pcpark-$$.sock
srv=
stop() { [ -n "$srv" ] && kill $srv 2>/dev/null; wait $srv 2>/dev/null; srv=; rm -f "$sock"; }
trap 'stop; [ -n "$KEEP" ] && echo "kept $work" || rm -rf "${work:?}"' EXIT
icd=${VKB_RADV_ICD:-/usr/share/vulkan/icd.d/radeon_icd.json}
[ -f "$icd" ] || { echo "OK: skipped (no desktop driver at $icd: the creation feedback needs one)"; exit 0; }
mkdir -p "$work/c"
log=$work/server.log
env -u VKBRIDGE_FAKE_MISSING -u VKBRIDGE_HIDE_EXTS -u VKBRIDGE_MODE -u VKBRIDGE_MEM_STATS \
    VKBRIDGE_PROBE=0 VKBRIDGE_CACHE_FEEDBACK=1 VKBRIDGE_FAKE_MEMAVAIL_MB=500 VKBRIDGE_FAKE_MEMTOTAL_MB=8000 \
    VKBRIDGE_PCACHE_SAVE_S=2 VKBRIDGE_PCACHE_PARK_S=3 VKBRIDGE_PCACHE_PARK_MIN_KB=0 \
    VK_DRIVER_FILES=$icd VK_ICD_FILENAMES= \
    "$out/vkbridge-server" --socket "$sock" --log "$log" --cache-dir "$work/c" >/dev/null 2>&1 &
srv=$!
for _ in $(seq 100); do [ -S "$sock" ] && break; kill -0 $srv 2>/dev/null || break; sleep 0.1; done
export VKBRIDGE_SOCKET=$sock VK_DRIVER_FILES=$out/vkbridge_icd.json VK_ICD_FILENAMES=
unset SteamAppId SteamGameId VKBRIDGE_PCACHE_KEY VKBRIDGE_HIDE_EXTS VKBRIDGE_MAX_API VKBRIDGE_SYNC
run() { SteamAppId=4290 timeout 120 "$out/pcache_check" --api13 "$@" >>"$work/runs.log" 2>&1; local r=$?; sleep 1; return $r; }
mark() { wc -l <"$log"; }
since() { tail -n +$(($1 + 1)) "$log"; }
fails=0
step() { if [ "$1" = 0 ]; then echo "  ok   $2"; else echo "  FAIL $2"; fails=$((fails + 1)); fi; }
run --first 0 --count 64
grep -q "steam4290.vkpc this session: 0 listed at the start, 0 of them found, 64 new" "$log"
step $? "1 run A: 64 pipelines made and saved"
m=$(mark); run --first 0 --count 32 --hold 12 --then 32
park=$(since $m | grep -o 'pipeline cache [^ ]*steam4290.vkpc parked[^(]*([^)]*)' | head -1)
[ -n "$park" ]
step $? "2a parked in the quiet spell${park:+: $park}"
again=$(since $m | grep -o 'pipeline cache [^ ]*steam4290.vkpc made again from its file[^;]*' | head -1)
[ -n "$again" ]
step $? "2b made again at the next burst${again:+: $again}"
since $m | grep -q "64 pipelines built, 64 of them found in the pipeline cache (the driver's creation feedback)"
step $? "2c the second burst found in the cache too ($(since $m | grep -o '[0-9]* pipelines built, [0-9]* of them found' | tail -1))"
m=$(mark); run --first 0 --count 64
since $m | grep -q "64 pipelines built, 64 of them found in the pipeline cache (the driver's creation feedback)"
step $? "2d the file still holds all 64 after the park ($(since $m | grep -o '[0-9]* pipelines built, [0-9]* of them found' | tail -1))"
stop
# 3: a second device touches the file during the first one's quiet spell
log=$work/server3.log
env -u VKBRIDGE_FAKE_MISSING -u VKBRIDGE_HIDE_EXTS -u VKBRIDGE_MODE -u VKBRIDGE_MEM_STATS \
    VKBRIDGE_PROBE=0 VKBRIDGE_FAKE_MEMAVAIL_MB=500 VKBRIDGE_FAKE_MEMTOTAL_MB=8000 \
    VKBRIDGE_PCACHE_SAVE_S=2 VKBRIDGE_PCACHE_PARK_S=8 VKBRIDGE_PCACHE_PARK_MIN_KB=0 \
    VK_DRIVER_FILES=$icd VK_ICD_FILENAMES= \
    "$out/vkbridge-server" --socket "$sock" --log "$log" --cache-dir "$work/c" >/dev/null 2>&1 &
srv=$!
for _ in $(seq 100); do [ -S "$sock" ] && break; kill -0 $srv 2>/dev/null || break; sleep 0.1; done
export VKBRIDGE_SOCKET=$sock VK_DRIVER_FILES=$out/vkbridge_icd.json VK_ICD_FILENAMES=
( SteamAppId=4290 timeout 120 "$out/pcache_check" --api13 --first 0 --count 16 --hold 16 >>"$work/runs.log" 2>&1 ) &
first=$!
sleep 4; SteamAppId=4290 timeout 60 "$out/pcache_check" --api13 --first 0 --count 1 >>"$work/runs.log" 2>&1
wait $first; sleep 1
n3=$(grep -c 'pipeline cache [^ ]*steam4290.vkpc parked' "$log")
[ "$n3" -ge 1 ]
step $? "3 a second device's start during the quiet spell: the first still parks ($n3 park line(s))"
stop
[ $fails = 0 ] && echo "OK: 6 steps" || { echo "FAILED: $fails of 6 steps"; exit 1; }
