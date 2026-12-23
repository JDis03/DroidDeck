#!/bin/bash
# The memory budget answered in the client: vkGetPhysicalDeviceMemoryProperties2 with a
# VkPhysicalDeviceMemoryBudgetPropertiesEXT went to the server on every call (a status poll), and UE's
# D3D12 RHI asks it ~6-12 times a frame (a Bright Memory Infinite DX12 run on a Mali-G720: its render
# thread 0.55-0.64 s of every 10 s in 3480-4296 of these). The client keeps the server's last answer for
# VKBRIDGE_BUDGET_CACHE_MS (default 100; 0 = every call asks) and adds the process's own vkAllocateMemory /
# vkFreeMemory since then, so usage moves at once; budget stays at most the heap the app is shown.
# budgetcache_check on the desktop driver, with a server of its own:
#   1  a burst of 2000 queries costs under 3 us each (no round trip; a round trip is tens of us);
#   2  a 64 MB allocation shows in the heap's usage at once (+64 MB or more), its free takes it away;
#   3  the first query after 300 ms idle asks the server again (slower than the burst's median);
#   4  every heap's budget at most the heap's size;
#   5  VKBRIDGE_BUDGET_CACHE_MS=0: every query asks the server (a round trip each), usage still right;
#   6  the bridge's own budget (driver extension hidden, engine DXVK, 8000 MB free): its usage is 0 on purpose
#      while memory is fine, and stays 0 after the process allocates (the cache adds nothing to a 0).
# Prints one line per step and "OK: ..." / "FAILED: ..." last.
cd "$(dirname "$0")"
out=${VKB_OUT:-$PWD/out}
work=$(mktemp -d)
sock=${XDG_RUNTIME_DIR:-/tmp}/vkbridge-budget-$$.sock
log=$work/server.log
VK_DRIVER_FILES=${VKB_HOST_ICD:-/usr/share/vulkan/icd.d/radeon_icd.json} VK_ICD_FILENAMES= \
  "$out/vkbridge-server" --socket "$sock" --log "$log" --cache-dir "$work/cache" >/dev/null 2>&1 &
srv=$!
for _ in $(seq 50); do [ -S "$sock" ] && break; sleep 0.1; done
trap 'kill $srv 2>/dev/null; rm -f "$sock"; [ -n "$KEEP" ] || rm -rf "$work"' EXIT
export VKBRIDGE_SOCKET=$sock VK_DRIVER_FILES=$out/vkbridge_icd.json VK_ICD_FILENAMES=
unset VKBRIDGE_BUDGET_CACHE_MS
fails=0 steps=0
step() { steps=$((steps+1)); if [ "$1" = 0 ]; then echo "  ok   $2"; else echo "  FAIL $2"; fails=$((fails+1)); fi; }
v() { grep "^$1:" "$2" | grep -oE "$3" | head -1 | grep -oE -- "-?[0-9.]+" | head -1; }
timeout 120 "$out/budgetcache_check" 2000 >$work/a.log 2>&1
if grep -q "^SKIP" $work/a.log; then echo "SKIP: $(cat $work/a.log)"; exit 0; fi
each=$(v burst $work/a.log "[0-9.]+ us each"); med=$(v burst $work/a.log "median [0-9.]+")
au=$(v alloc $work/a.log "usage [-+0-9.]+"); fu=$(v free $work/a.log "usage [-+0-9.]+")
ref=$(v refresh $work/a.log "^refresh: [0-9.]+")
awk "BEGIN{exit !($each < 3)}"
step $? "burst: $each us each (median $med)"
awk "BEGIN{exit !($au >= 63.5 && $fu <= -63.5)}"
step $? "alloc/free: usage $au MB at once, then $fu MB"
awk "BEGIN{exit !($ref > 3 * $med && $ref > 5)}"
step $? "refresh after 300 ms: $ref us (burst median $med)"
grep -q "^cap: budget <= heap size 1" $work/a.log
step $? "budget at most the heap's size"
VKBRIDGE_BUDGET_CACHE_MS=0 timeout 120 "$out/budgetcache_check" 500 >$work/b.log 2>&1
each0=$(v burst $work/b.log "[0-9.]+ us each"); au0=$(v alloc $work/b.log "usage [-+0-9.]+")
awk "BEGIN{exit !($each0 > 5 && $au0 >= 63.5)}"
step $? "VKBRIDGE_BUDGET_CACHE_MS=0: $each0 us each (a round trip), alloc usage $au0 MB"
kill -0 $srv 2>/dev/null || { echo "  FAIL server gone"; fails=$((fails+1)); }
kill $srv 2>/dev/null; wait $srv 2>/dev/null; rm -f "$sock"
echo 8000 > $work/avail
env VKBRIDGE_FAKE_MISSING=membudget VKBRIDGE_EMU_MEMBUDGET=1 VKBRIDGE_BUDGET_LOW_HOLD_MS=0 VKBRIDGE_PROBE_BUDGET_S=0 \
  VKBRIDGE_FAKE_MEMAVAIL_FILE=$work/avail VK_DRIVER_FILES=${VKB_HOST_ICD:-/usr/share/vulkan/icd.d/radeon_icd.json} VK_ICD_FILENAMES= \
  "$out/vkbridge-server" --socket "$sock" --log "$work/server6.log" --cache-dir "$work/cache6" >/dev/null 2>&1 &
srv=$!
for _ in $(seq 50); do [ -S "$sock" ] && break; sleep 0.1; done
BCC_ENGINE=DXVK timeout 120 "$out/budgetcache_check" 200 >$work/c.log 2>&1
au6=$(v alloc $work/c.log "usage [-+0-9.]+")
grep -q "^burst:" $work/c.log && awk "BEGIN{exit !($au6 == 0)}"
step $? "the bridge's own budget, memory fine: usage stays 0 after a 64 MB allocation ($au6 MB; $(tail -1 $work/c.log))"
if [ $fails = 0 ]; then echo "OK: $steps steps"; else echo "FAILED: $fails of $steps steps"; [ -n "$VERBOSE" ] && cat $work/a.log $work/b.log; exit 1; fi
