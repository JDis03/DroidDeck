#!/bin/bash
# The server's own CPU mappings of client memory and what its RSS is made of (server_memory.c smap_text; log only).
# ensure_server_map maps an allocation on the client's first flush/invalidate and keeps it until vkFreeMemory; the memory
# line counts those mappings ('server mappings XM/N'), and on low-memory lines (VKBRIDGE_MEM_RSS_SPLIT=1: every line, =0:
# never) adds their resident size and the server's RSS by backing from /proc/self/smaps. A server of its own per step,
# the desktop driver with the dma-buf strategy and cached readback for apps (cached_check's non-coherent type is flushed
# and invalidated, so the server maps it):
#   1  VKBRIDGE_MEM_RSS_SPLIT=1: cached_check reads back right; a line says 'server mappings 4M/1 (resident ..M) | rss by
#      backing: gpu device ..', and after the client's vkFreeMemory a line says 'server mappings 0M/0';
#   2  no switch, memory plenty: the count, no split (no smaps walk);
#   3  no switch, memory low (VKBRIDGE_FAKE_MEMAVAIL_MB=500 of 8000): the split;
#   4  VKBRIDGE_MEM_RSS_SPLIT=0 with memory low: no split;
#   5  no protocol errors.
# Prints one line per step and "OK: ..." / "FAILED: ..." last.
cd "$(dirname "$0")"
out=${VKB_OUT:-$PWD/out}
work=$(mktemp -d)
sock=${XDG_RUNTIME_DIR:-/tmp}/vkbridge-srvmap-$$.sock
srv=
log=
logs=
stop() { [ -n "$srv" ] && kill $srv 2>/dev/null && wait $srv 2>/dev/null; srv=; }
start() {
  local d=$work/$1
  shift
  stop
  rm -f "$sock"
  mkdir -p "$d"
  log=$d/server.log
  logs="$logs $log"
  : > "$log"
  env -u VKBRIDGE_FAKE_MISSING -u VKBRIDGE_HIDE_EXTS -u VKBRIDGE_MODE -u VKBRIDGE_CACHED_READBACK -u VKBRIDGE_MEMORY -u VKBRIDGE_MEM_STATS \
      -u VKBRIDGE_MEM_RSS_SPLIT VKBRIDGE_PROBE_BUDGET_S=0 VKBRIDGE_MEMORY=dmabuf VKBRIDGE_CACHED_READBACK=apps "$@" \
      VK_DRIVER_FILES=${VKB_HOST_ICD:-/usr/share/vulkan/icd.d/radeon_icd.json} VK_ICD_FILENAMES= \
      "$out/vkbridge-server" --socket "$sock" --log "$log" --cache-dir "$d" >/dev/null 2>&1 &
  srv=$!
  for _ in $(seq 300); do [ -S "$sock" ] && break; kill -0 $srv 2>/dev/null || break; sleep 0.05; done
}
trap 'stop; rm -f "$sock"; [ -n "$KEEP" ] && echo "kept $work" || rm -rf "$work"' EXIT
export VKBRIDGE_SOCKET=$sock VK_DRIVER_FILES=$out/vkbridge_icd.json VK_ICD_FILENAMES=
unset VKBRIDGE_HIDE_EXTS VKBRIDGE_MAX_API VKBRIDGE_FAKE_MISSING VKBRIDGE_MODE VKBRIDGE_CACHED_READBACK
fails=0 steps=0
step() { steps=$((steps+1)); if [ "$1" = 0 ]; then echo "  ok   $2"; else echo "  FAIL $2"; fails=$((fails+1)); fi; }
run() { CACHED_CHECK_HOLD_S=${HOLD:-8} timeout 120 "$out/cached_check" expect >"$work/$1.log" 2>&1; }
mapline() { grep -o 'server mappings [0-9]*M/[0-9]*.*' "$log" | sed 's/ | oom [0-9/-]*$//' | grep -v 'mappings 0M/0' | head -1; }  # t71: the oomscores tail ' | oom S/A' ends every mem line

# 1
start split VKBRIDGE_MEM_RSS_SPLIT=1
run c1; c=$?
l=$(mapline)
echo "$l" | grep -qE 'server mappings [4-9]M/1 \(resident [0-9]+M\) \| rss by backing: gpu device [0-9]+M/[0-9]+, dma-buf [0-9]+M, memfd [0-9]+M, files [0-9]+M, other [0-9]+M'; m=$?
z=$(grep -c 'server mappings 0M/0 (resident' "$log")
[ $c = 0 ] && [ $m = 0 ] && [ "$z" -ge 1 ]
step $? "VKBRIDGE_MEM_RSS_SPLIT=1: cached_check $(tail -1 "$work/c1.log" | cut -c1-24); '$(echo "$l" | cut -c1-150)'; after the free: $z line(s) with 0M/0"

# 2
start plenty VKBRIDGE_FAKE_MEMTOTAL_MB=8000 VKBRIDGE_FAKE_MEMAVAIL_MB=6000
run c2; c=$?
l=$(mapline)
[ $c = 0 ] && echo "$l" | grep -qE '^server mappings [4-9]M/1( \| outside apps.*)?$' && ! grep -q 'rss by backing' "$log"
step $? "no switch, memory plenty: '$(echo "$l" | cut -c1-60)', no split"

# 3
start low VKBRIDGE_FAKE_MEMTOTAL_MB=8000 VKBRIDGE_FAKE_MEMAVAIL_MB=500
run c3; c=$?
[ $c = 0 ] && grep -q 'mem: .*(low).*server mappings [0-9]*M/[0-9]* (resident [0-9]*M) | rss by backing: gpu device' "$log"
step $? "no switch, memory low: split on the low lines ($(grep -c 'rss by backing' "$log") line(s))"

# 4
start lowoff VKBRIDGE_FAKE_MEMTOTAL_MB=8000 VKBRIDGE_FAKE_MEMAVAIL_MB=500 VKBRIDGE_MEM_RSS_SPLIT=0
HOLD=6 run c4; c=$?
[ $c = 0 ] && grep -q 'mem: .*(low).*server mappings' "$log" && ! grep -q 'rss by backing' "$log"
step $? "VKBRIDGE_MEM_RSS_SPLIT=0, memory low: no split"

# 5
stop
bad=$(cat $logs | grep -cE "command stream:|malformed request|unknown command id|the driver has no |bad batch entry")
[ "${bad:-0}" = 0 ]
step $? "no protocol errors"

if [ $fails = 0 ]; then echo "OK: $steps steps"; else echo "FAILED: $fails of $steps steps"; exit 1; fi
