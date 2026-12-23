#!/bin/bash
# vkAllocateCommandBuffers without a round trip each (tests/cballoc_check.c: Elden Ring's loader shape - 4 threads, own pools, one
# command buffer at a time, record + submit, a b2i upload load beside them; command buffer allocation, a player log's lines 642-645: 4.8-6.2 ms
# a call in the drop windows, 1.0-1.27 s of every 10.7 s a loader thread). A server of its own per step.
#   1  correctness + lifetimes (the check's own words: every recorded command buffer ran, free / pool reset / destroy with live
#      buffers, secondary through vkCmdExecuteCommands, 0 errors) and the client's memory flat over 300 pool create/destroy cycles
#   2  round trips a vkAllocateCommandBuffers (the client's own count, VKBRIDGE_STATS): <= 0.1
#   3  sync time a call (wall, under the load): <= 0.2 ms
#   4  VKBRIDGE_CBSPARE=0 (the old way): same correctness, one round trip each (the switch works)
#   5  on the Mali imitation server too (steps 1-3)
# One line per step, "OK: ..." / "FAILED: ..." last.
cd "$(dirname "$0")"
out=${VKB_OUT:-$PWD/out}
icd=${VKB_CLIENT_ICD:-$out/vkbridge_icd.json}
host_icd=${VKB_HOST_ICD:-/usr/share/vulkan/icd.d/lvp_icd.json}
work=$(mktemp -d "${XDG_RUNTIME_DIR:-/tmp}/vkb-cba.XXXX")
sock=$work/s.sock
srv=
stop() { [ -n "$srv" ] && kill $srv 2>/dev/null && wait $srv 2>/dev/null; srv=; rm -f "$sock"; }
trap 'stop; rm -rf "$work"' EXIT
MALI="VKBRIDGE_FAKE_MISSING=bc,clip,cull,divisor,maint5,depthclip,push,robustness2,dualsrc,fillmode,multiviewport,maint6,desclimits,opaquefd,lazymem,dmabuflinear,planarext"
run() {
  local n=$1
  shift
  stop
  mkdir -p "$work/$n.c"
  env -u VKBRIDGE_HIDE_EXTS -u VKBRIDGE_ERRATA -u VKBRIDGE_MODE VKBRIDGE_PROBE_BUDGET_S=0 "$@" \
      VK_DRIVER_FILES=$host_icd VK_ICD_FILENAMES= "$out/vkbridge-server" --socket "$sock" --log "$work/$n.slog" --cache-dir "$work/$n.c" >/dev/null 2>&1 &
  srv=$!
  for _ in $(seq 300); do [ -S "$sock" ] && break; kill -0 $srv 2>/dev/null || break; sleep 0.05; done
  env $CENV VKBRIDGE_SOCKET=$sock VK_DRIVER_FILES=$icd VK_ICD_FILENAMES= VKBRIDGE_STATS=3600 VKBRIDGE_STATS_MIN=1 VKB_CBALLOC_LIMIT_MS=${LIMIT:-0.2} \
      timeout 180 "$out/cballoc_check" $MODE >"$work/$n.out" 2>"$work/$n.err"
  rc=$?
  stop
}
val() { awk -v k="$2" '$1 == "T" && $2 == k {print $3}' "$work/$1.out"; }
rts() { grep -E "\]: +vkAllocateCommandBuffers +[0-9]+ sync" "$work/$1.err" | sed -E 's/.*vkAllocateCommandBuffers +([0-9]+) sync.*/\1/' | head -1; }
lt() { awk -v a="$1" -v b="$2" 'BEGIN{exit !(a+0 <= b+0)}'; }
fails=0
step() { if [ "$1" = 0 ]; then echo "  ok   $2"; else echo "  FAIL $2"; fails=$((fails+1)); fi; }
for cfg in dec mali; do
  extra=""
  [ $cfg = mali ] && extra="$MALI"
  CENV="" MODE=all run $cfg $extra
  e=$(val $cfg errors) g=$(val $cfg rss_growth_kb)
  [ "$e" = 0 ] && lt "${g:-99999}" 4096 && ! grep -q "^FAILED: .*\(errors\|memory\)" "$work/$cfg.out"
  step $? "$cfg 1 correctness: errors ${e:-none}, client memory growth ${g:-none} KB over 300 pool cycles (<= 4096)"
  CENV="" MODE=loaders run $cfg-l $extra
  a=$(val $cfg-l allocs) r=$(rts $cfg-l)
  ra=$(awk -v r="${r:-0}" -v a="${a:-1}" 'BEGIN{printf "%.3f", r/a}')
  lt "$ra" 0.1
  step $? "$cfg 2 round trips a vkAllocateCommandBuffers: ${ra} (${r:-none} of ${a:-none}; <= 0.1)"
  s=$(val $cfg-l sync_per_alloc)
  lt "${s:-9}" "${LIMIT:-0.2}"
  step $? "$cfg 3 sync time a call under load: ${s:-none} ms (<= ${LIMIT:-0.2})"
done
CENV="VKBRIDGE_CBSPARE=0" MODE=loaders LIMIT=1000 run off
e=$(val off errors) a=$(val off allocs) r=$(rts off)
[ "$e" = 0 ] && [ "${r:-0}" -ge "${a:-1}" ]
step $? "4 VKBRIDGE_CBSPARE=0: errors ${e:-none}, round trips ${r:-none} of ${a:-none} allocates (one each, at least)"
[ $fails = 0 ] && echo "OK: all steps passed" || echo "FAILED: $fails step(s)"
exit $((fails != 0))
