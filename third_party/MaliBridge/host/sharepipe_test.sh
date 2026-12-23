#!/bin/bash
# SHAREPIPE (11-20): one driver pipeline for byte-identical creates. pipebound_check makes 8 compute
# pipelines from one create info, destroys pipeline 0 first (PB_DESTROY_FIRST=1), binds 1/4/6, dispatches and prints a checksum of the
# output. VKBRIDGE_SHARE_PIPES=1: 'shared pipelines, device N: 7 of 8 creates shared' and the same checksum as =0; with a second, identical
# layout for 4-7 (PB_TWO_LAYOUTS=1) only exact repeats are shared: 6 of 8. =0: no line. Prints "OK: ..." / "FAILED: ..." last.
cd "$(dirname "$0")"
out=${VKB_OUT:-$PWD/out}
work=$(mktemp -d)
sock=${XDG_RUNTIME_DIR:-/tmp}/vkbridge-sharepipe-$$.sock
srv=; fails=0
stop() { [ -n "$srv" ] && kill $srv 2>/dev/null && wait $srv 2>/dev/null; srv=; }
trap 'stop; rm -f "$sock"; [ -n "$KEEP" ] && echo "kept $work" || rm -rf "${work:?}"' EXIT
run() { # <name> [server env...]
  local name=$1; shift
  log=$work/$name.log; rm -f "$sock"; mkdir -p "$work/c-$name"
  env -u VKBRIDGE_HIDE_EXTS -u VKBRIDGE_MODE -u VKBRIDGE_SHARE_PIPES -u VKBRIDGE_LAZY_PIPES "$@" \
      VKBRIDGE_FAKE_MISSING=bc VK_DRIVER_FILES=${VKB_HOST_ICD:-/usr/share/vulkan/icd.d/radeon_icd.json} VK_ICD_FILENAMES= \
      "$out/vkbridge-server" --socket "$sock" --log "$log" --cache-dir "$work/c-$name" >/dev/null 2>&1 &
  srv=$!
  for _ in $(seq 100); do [ -S "$sock" ] && break; kill -0 $srv 2>/dev/null || break; sleep 0.1; done
  PB_DESTROY_FIRST=1 VKBRIDGE_SOCKET=$sock VK_DRIVER_FILES=$out/vkbridge_icd.json VK_ICD_FILENAMES= timeout 60 "$out/pipebound_check" >"$work/$name.out" 2>&1; rc=$?
  sum=$(grep -o 'checksum [0-9a-f]*' "$work/$name.out")
  for _ in $(seq 30); do grep -q 'shared pipelines, device' "$log" && break; sleep 0.1; done
  sleep 0.3; stop
}
run off VKBRIDGE_SHARE_PIPES=0; s0=$sum; r0=$rc
if [ "$r0" = 0 ] && [ -n "$s0" ] && ! grep -q 'shared pipelines' "$work/off.log"; then echo "  ok   SHARE=0: no line, $s0"; else echo "  FAIL SHARE=0 (rc $r0, $s0)"; fails=$((fails+1)); fi
run on VKBRIDGE_SHARE_PIPES=1
l=$(grep -o 'shared pipelines, device [0-9]*: .*' "$work/on.log" | tail -1)
if [ "$rc" = 0 ] && [ "$sum" = "$s0" ] && echo "$l" | grep -q ': 7 of 8 creates shared'; then echo "  ok   SHARE=1: $l; $sum = off"; else echo "  FAIL SHARE=1 (rc $rc, $sum vs $s0): ${l:-no line}"; fails=$((fails+1)); fi
PB_TWO_LAYOUTS=1 run two VKBRIDGE_SHARE_PIPES=1
l=$(grep -o 'shared pipelines, device [0-9]*: .*' "$work/two.log" | tail -1)
if [ "$rc" = 0 ] && [ "$sum" = "$s0" ] && echo "$l" | grep -q ': 6 of 8 creates shared'; then echo "  ok   two layouts: $l"; else echo "  FAIL two layouts (rc $rc, $sum): ${l:-no line}"; fails=$((fails+1)); fi
# vkd3d chains VkPipelineCreateFlags2CreateInfoKHR on maintenance5 drivers (RE8 S10+ 11-20: refused = 0 shared): flags 0 shares like
# no structure; a capture flag (statistics) is not shared and counted as 'flags2' on the line
PB_FLAGS2=0 run f2 VKBRIDGE_SHARE_PIPES=1
l=$(grep -o 'shared pipelines, device [0-9]*: .*' "$work/f2.log" | tail -1)
if grep -q '^SKIP' "$work/f2.out"; then echo "  skip flags2 0: $(grep -m1 SKIP "$work/f2.out")"
elif [ "$rc" = 0 ] && [ "$sum" = "$s0" ] && echo "$l" | grep -q ': 7 of 8 creates shared'; then echo "  ok   flags2 0: $l"; else echo "  FAIL flags2 0 (rc $rc, $sum vs $s0): ${l:-no line}"; fails=$((fails+1)); fi
PB_FLAGS2=stats run f2s VKBRIDGE_SHARE_PIPES=1
l=$(grep -o 'shared pipelines, device [0-9]*: .*' "$work/f2s.log" | tail -1)
if grep -q '^SKIP' "$work/f2s.out"; then echo "  skip flags2 stats: $(grep -m1 SKIP "$work/f2s.out")"
elif [ "$rc" = 0 ] && [ "$sum" = "$s0" ] && echo "$l" | grep -q ': 0 of 0 creates shared' && echo "$l" | grep -q ', 8 flags2'; then echo "  ok   flags2 stats: $l"; else echo "  FAIL flags2 stats (rc $rc, $sum vs $s0): ${l:-no line}"; fails=$((fails+1)); fi
[ $fails = 0 ] && echo "OK: 5 steps (identical creates share one driver pipeline; flags2 0 shares, capture flags2 not)" || { echo "FAILED: $fails of 5 steps"; exit 1; }
