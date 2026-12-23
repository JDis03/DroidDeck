#!/bin/bash
# vkd3d-proton-style descriptor copies and writes from several threads (tests/descmerge_check), through the bridge (11-21: Elden
# Ring's GXWorkers each made ~650k descriptor calls per 10 s through the async queue on a Mali-G925 tablet, test83):
#   1  default: every one of the 64 descriptors read back is the last write in guest order; the async-send lines count the descriptor
#      calls by shape ('desc: copies-only N (copies C, would fold F), writes-only N (writes W), mixed N'), F > 0 (runs of continuing copies)
#   2  VKBRIDGE_DESC_MERGE=1: the same order check passes, and the lines say copies-only calls were merged into the call queued before them
#      ('merged M') and folded ('folded F') with M > 0
#   3  VKBRIDGE_DESC_MERGE=1, 8 threads, 40000 ops: order check passes
# 4 (Elden Ring piece 3) VKBRIDGE_AQ_RING=1, 8 threads, 40000 ops: order check passes, the lines say 'ring', lock wait 0 in 0
#   5  VKBRIDGE_AQ_RING=1 + VKBRIDGE_DESC_MERGE=1, 4 threads: order passes, the client says DESC_MERGE is ignored, merged 0
# One line per step, "OK: ..." / "FAILED: ..." last.
cd "$(dirname "$0")"
out=${VKB_OUT:-$PWD/out}
icd=${VKB_CLIENT_ICD:-$out/vkbridge_icd.json}
work=$(mktemp -d "${TMPDIR:-/tmp}/vkb-dm.XXXX")
sock=$work/s.sock
srv=
fails=0
stop() { [ -n "$srv" ] && kill $srv 2>/dev/null && wait $srv 2>/dev/null; srv=; }
trap 'stop; [ -n "${VKB_KEEP:-}" ] && echo "kept $work" || rm -rf "$work"' EXIT
mkdir -p "$work/c"
run() { # run <name> <ops> <threads> [env...]
  local name=$1 ops=$2 th=$3; shift 3
  rm -f "$sock"
  env -u VKBRIDGE_FAKE_MISSING -u VKBRIDGE_HIDE_EXTS -u VKBRIDGE_MODE VKBRIDGE_PROBE_BUDGET_S=0 \
      VK_DRIVER_FILES=${VKB_HOST_ICD:-/usr/share/vulkan/icd.d/lvp_icd.json} VK_ICD_FILENAMES= \
      "$out/vkbridge-server" --socket "$sock" --log "$work/$name.server.log" --cache-dir "$work/c" >/dev/null 2>&1 &
  srv=$!
  for _ in $(seq 300); do [ -S "$sock" ] && break; sleep 0.05; done
  env -u VKBRIDGE_DESC_MERGE -u VKBRIDGE_AQ_RING "$@" VKBRIDGE_SOCKET="$sock" VK_DRIVER_FILES="$icd" VK_ICD_FILENAMES= VKBRIDGE_WAIT_STATS=1 VKBRIDGE_ASYNC_TIMER=1 \
      VKBRIDGE_CLIENT_LOG="$work/$name.client.log" VKBRIDGE_LOG_LEVEL=2 timeout 120 "$out/descmerge_check" $ops $th >"$work/$name.out" 2>&1
  res=$?
  stop
}
sum() { grep -o "$2 [0-9]*" "$work/$1.client.log" 2>/dev/null | awk '{s+=$NF} END {print s+0}'; }
step() { if [ "$1" = 0 ]; then echo "ok   $2"; else echo "FAIL $2"; fails=$((fails+1)); fi; }

run def 20000 4
cc=$(sum def 'desc: copies-only'); fo=$(sum def 'would fold')
[ $res = 0 ] && grep -q '^OK' "$work/def.out" && [ "$cc" -gt 0 ] && [ "$fo" -gt 0 ]
step $? "1 default: $(tail -1 "$work/def.out"); lines: copies-only calls $cc, would fold $fo, writes-only $(sum def 'writes-only')"
[ $res = 0 ] || grep MISMATCH "$work/def.out" | head -3

run merge 20000 4 VKBRIDGE_DESC_MERGE=1
mg=$(sum merge 'merged'); fd=$(sum merge 'folded')
[ $res = 0 ] && grep -q '^OK' "$work/merge.out" && [ "$mg" -gt 0 ]
step $? "2 VKBRIDGE_DESC_MERGE=1: $(tail -1 "$work/merge.out"); merged $mg, folded $fd (of copies-only calls $(sum merge 'desc: copies-only'))"
[ $res = 0 ] || grep MISMATCH "$work/merge.out" | head -3

run merge8 40000 8 VKBRIDGE_DESC_MERGE=1
[ $res = 0 ] && grep -q '^OK' "$work/merge8.out"
step $? "3 VKBRIDGE_DESC_MERGE=1, 8 threads: $(tail -1 "$work/merge8.out"); merged $(sum merge8 'merged')"

run ring8 40000 8 VKBRIDGE_AQ_RING=1
rl=$(grep -c "ring (VKBRIDGE_AQ_RING=1): full waits" "$work/ring8.client.log" 2>/dev/null)
lw=$(grep -o "lock wait [0-9.]* ms in [0-9]*" "$work/ring8.client.log" 2>/dev/null | awk '{s+=$3; n+=$6} END {printf "%.1f ms in %d", s, n}')
[ $res = 0 ] && grep -q '^OK' "$work/ring8.out" && [ "$rl" -gt 0 ] && [ "$lw" = "0.0 ms in 0" ]
step $? "4 VKBRIDGE_AQ_RING=1, 8 threads: $(tail -1 "$work/ring8.out"); ring lines $rl, lock wait $lw"
[ $res = 0 ] || grep MISMATCH "$work/ring8.out" | head -3

run ringmerge 20000 4 VKBRIDGE_AQ_RING=1 VKBRIDGE_DESC_MERGE=1
[ $res = 0 ] && grep -q '^OK' "$work/ringmerge.out" && grep -q "VKBRIDGE_DESC_MERGE ignored with it" "$work/ringmerge.client.log" && [ "$(sum ringmerge 'merged')" = 0 ]
step $? "5 VKBRIDGE_AQ_RING=1 + DESC_MERGE=1: $(tail -1 "$work/ringmerge.out"); merged $(sum ringmerge 'merged'), ignored said $(grep -c 'DESC_MERGE ignored' "$work/ringmerge.client.log")"

if [ $fails = 0 ]; then echo "OK: descriptor calls in guest order, counted by shape, merged when asked"
else echo "FAILED: $fails step(s)"; exit 1; fi
