#!/bin/bash
# VKBRIDGE_LARGEBLOCK_CACHE (server_memory.c vkb_lbcache_apply; Elden Ring piece 1): the host's glibc has no M_CACHE_* options, so this shows
# the switch is read and said, with its bound, and that the low-memory purge still runs with it on (the device keeps its blocks there):
#   1  switch on, 8000 MB of RAM: '... not bionic: skipped (would keep up to 64 freed blocks of up to 256 KB, at most 16 MB held ...'
#   2  switch on, 5000 MB of RAM (under 6 GB): 32 blocks (half)
#   3  COUNT=16 KB=8192 from <cache dir>/env (the droiddeck-env passthrough path): 16 x 8 MB
#   4  switch on and memory low (500 MB free of 8000): 'memory low' and 'large-block cache: emptied with the heap purge'
#   5  switch off (unset): no 'large-block cache' line at all
# Prints one line per step and "OK: ..." / "FAILED: ..." last.
cd "$(dirname "$0")"
out=${VKB_OUT:-$PWD/out}
work=$(mktemp -d)
sock=${XDG_RUNTIME_DIR:-/tmp}/vkbridge-lbcache-$$.sock
srv=
stop() { [ -n "$srv" ] && kill $srv 2>/dev/null && wait $srv 2>/dev/null; srv=; }
trap 'stop; rm -f "$sock"; [ -n "$KEEP" ] && echo "kept $work" || rm -rf "$work"' EXIT
start() { # start <name> [env...]
  local d=$work/$1
  shift
  stop
  rm -f "$sock"
  mkdir -p "$d/c"
  [ -n "${CENV:-}" ] && printf '%s\n' $CENV > "$d/c/env"
  log=$d/server.log
  env -u VKBRIDGE_LARGEBLOCK_CACHE -u VKBRIDGE_LARGEBLOCK_CACHE_COUNT -u VKBRIDGE_LARGEBLOCK_CACHE_KB "$@" \
      VK_DRIVER_FILES=${VKB_HOST_ICD:-/usr/share/vulkan/icd.d/radeon_icd.json} VK_ICD_FILENAMES= \
      "$out/vkbridge-server" --socket "$sock" --log "$log" --cache-dir "$d/c" >/dev/null 2>&1 &
  srv=$!
  for _ in $(seq 100); do [ -S "$sock" ] && break; kill -0 $srv 2>/dev/null || break; sleep 0.1; done
}
fails=0 steps=0
step() { steps=$((steps+1)); if [ "$1" = 0 ]; then echo "  ok   $2"; else echo "  FAIL $2"; fails=$((fails+1)); fi; }
line() { grep -o "large-block cache[^\"]*" "$log" | head -1 | cut -c1-200; }

# 1
start on8 VKBRIDGE_LARGEBLOCK_CACHE=1 VKBRIDGE_FAKE_MEMTOTAL_MB=8000 VKBRIDGE_FAKE_MEMAVAIL_MB=6000
sleep 0.5; stop
grep -q "large-block cache (VKBRIDGE_LARGEBLOCK_CACHE=1): not bionic: skipped (would keep up to 64 freed blocks of up to 256 KB, at most 16 MB held; RAM 8000 MB)" "$log"
step $? "on, 8000 MB RAM: $(line)"
# 2
start on5 VKBRIDGE_LARGEBLOCK_CACHE=1 VKBRIDGE_FAKE_MEMTOTAL_MB=5000 VKBRIDGE_FAKE_MEMAVAIL_MB=4000
sleep 0.5; stop
grep -q "not bionic: skipped (would keep up to 32 freed blocks of up to 256 KB, at most 8 MB held; RAM 5000 MB)" "$log"
step $? "on, 5000 MB RAM (half): $(line)"
# 3
CENV="VKBRIDGE_LARGEBLOCK_CACHE=1 VKBRIDGE_LARGEBLOCK_CACHE_COUNT=16 VKBRIDGE_LARGEBLOCK_CACHE_KB=8192" start envfile VKBRIDGE_FAKE_MEMTOTAL_MB=8000 VKBRIDGE_FAKE_MEMAVAIL_MB=6000
sleep 0.5; stop
n=$(grep -c "large-block cache (VKBRIDGE_LARGEBLOCK_CACHE=1)" "$log")
grep -q "would keep up to 16 freed blocks of up to 8192 KB, at most 128 MB held" "$log" && [ "$n" = 1 ]
step $? "from <cache dir>/env 16 x 8192 KB, said $n time(s): $(line)"
# 4
start low VKBRIDGE_LARGEBLOCK_CACHE=1 VKBRIDGE_FAKE_MEMTOTAL_MB=8000 VKBRIDGE_FAKE_MEMAVAIL_MB=500
VKBRIDGE_SOCKET=$sock VK_DRIVER_FILES=$out/vkbridge_icd.json VK_ICD_FILENAMES= timeout 60 "$out/vkbridge-smoke" >$work/smoke.out 2>&1 &
cl=$!
for _ in $(seq 80); do grep -q "emptied with the heap purge" "$log" && break; sleep 0.25; done
stop
grep -q "memory low" "$log" && grep -q "large-block cache: emptied with the heap purge (memory low)" "$log"
step $? "memory low: purge with the cache on: $(grep -o 'large-block cache: emptied[^"]*' "$log" | head -1 | cut -c1-120)"
wait $cl 2>/dev/null
# 5
start off VKBRIDGE_FAKE_MEMTOTAL_MB=8000 VKBRIDGE_FAKE_MEMAVAIL_MB=500
sleep 6; stop
! grep -q "large-block cache" "$log"
step $? "off: no large-block cache line ($(grep -c 'large-block cache' "$log"))"

[ $fails = 0 ] && echo "OK: large-block cache switch read (env + <cache dir>/env), bound 64 x 256 KB (32 under 6 GB), purged at low memory; off says nothing" || echo "FAILED: $fails of $steps"
[ $fails = 0 ]
