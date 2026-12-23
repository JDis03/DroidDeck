#!/bin/bash
# Descriptor pools that are simply full vs sets no pool can hold (a server of its own):
#   poolfull_check passes (2048 sets a round, the oversized sets refused on fresh and grown pools),
#   and the client's log has exactly one info line for the full pools and no warning for them,
#   and one warning for each of the three oversized sets; the DXVK-shaped pool's shape is learned
#   (said once) and a pool made like it later fills by its sets; VKBRIDGE_DESC_POOL_LEARN=0: as before;
#   unset (t87: ships off; the first run sets =1): as before.
# Prints one line per step and "OK: ..." / "FAILED: ..." last.
cd "$(dirname "$0")"
out=${VKB_OUT:-$PWD/out}
work=$(mktemp -d)
sock=${XDG_RUNTIME_DIR:-/tmp}/vkbridge-poolfull-$$.sock
env -u VKBRIDGE_FAKE_MISSING -u VKBRIDGE_HIDE_EXTS -u VKBRIDGE_MODE \
    VKBRIDGE_TEST_STRICT_POOLS=1 \
    VK_DRIVER_FILES=${VKB_HOST_ICD:-/usr/share/vulkan/icd.d/radeon_icd.json} VK_ICD_FILENAMES= \
    "$out/vkbridge-server" --socket "$sock" --log "$work/server.log" --cache-dir "$work/c" >/dev/null 2>&1 &
srv=$!
for _ in $(seq 50); do [ -S "$sock" ] && break; sleep 0.1; done
trap 'kill $srv 2>/dev/null; rm -f "$sock"; [ -n "$KEEP" ] || rm -rf "$work"' EXIT
export VKBRIDGE_SOCKET=$sock VK_DRIVER_FILES=$out/vkbridge_icd.json VK_ICD_FILENAMES=
unset VKBRIDGE_HIDE_EXTS VKBRIDGE_MAX_API VKBRIDGE_SYNC
fails=0 steps=0
step() { steps=$((steps+1)); if [ "$1" = 0 ]; then echo "  ok   $2"; else echo "  FAIL $2"; fails=$((fails+1)); fi; }

VKBRIDGE_DESC_POOL_LEARN=1 VKBRIDGE_LOG_LEVEL=2 timeout 60 "$out/poolfull_check" >$work/out.log 2>$work/client.log
step $? "poolfull_check: $(tail -1 $work/out.log)"
full=$(grep -c "descriptor pool full after growing" $work/client.log)
step $([ "$full" = 1 ]; echo $?) "one info line for the full pools ($full)"
warned=$(grep -c "vkAllocateDescriptorSets refused" $work/client.log)
step $([ "$warned" = 3 ]; echo $?) "a warning for each oversized set, none for the full pools ($warned)"
# the overflow pools themselves (lavapipe never refuses past maxSets on its own: VKBRIDGE_TEST_STRICT_POOLS above)
grown=$(grep -c "goes to an overflow pool" $work/server.log)
step $([ "$grown" -ge 1 ]; echo $?) "the server made overflow pools ($grown info line)"

learned=$(grep -c "descriptor pools of 1024 sets: a type ran out" $work/client.log)
step $([ "$learned" = 1 ]; echo $?) "the DXVK-shaped pool's shape learned, said once ($learned)"
VKBRIDGE_DESC_POOL_LEARN=0 timeout 60 "$out/poolfull_check" nolearn >$work/out2.log 2>$work/client2.log
step $? "VKBRIDGE_DESC_POOL_LEARN=0: $(tail -1 $work/out2.log)"
# t87: the learning ships off: VKBRIDGE_DESC_POOL_LEARN unset = as before (1024 big sets, nothing learned)
env -u VKBRIDGE_DESC_POOL_LEARN VKBRIDGE_LOG_LEVEL=2 timeout 60 "$out/poolfull_check" nolearn >$work/out3.log 2>$work/client3.log
r=$?; l3=$(grep -c "descriptor pools of 1024 sets: a type ran out" $work/client3.log)
[ $r = 0 ] && [ "$l3" = 0 ]; step $? "VKBRIDGE_DESC_POOL_LEARN unset (ships off): as before, learned lines $l3: $(tail -1 $work/out3.log)"

if [ $fails = 0 ]; then echo "OK: $steps steps"; else echo "FAILED: $fails of $steps steps"; fi
[ $fails = 0 ]
