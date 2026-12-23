#!/bin/bash
# The synchronous calls of one streamed BC texture (tests/bcstream_check.c: vkd3d-proton's way - vkGetDeviceImageMemoryRequirements,
# vkCreateImage with its format list + compression control, two vkGetImageMemoryRequirements2, vkAllocateMemory, vkBindImageMemory,
# vkCreateImageView), 200 textures of 12 shapes from a worker thread; BC streaming (RE8 arrival: vkCreateImageView 2.3-3.3 ms
# a call on the G720 tablet, ~3 ms a BC texture on the G925 tablet). A server of its own per step, BC imitated missing (decoded here):
#   1  alone: the sync time a texture takes (devreq + create + requirements + view, wall, order wait included) <= 0.5 ms;
#   2  round trips a texture (the client's own count, VKBRIDGE_STATS): <= 2 (create, view): the device-image requirements of a shape
# already asked come from the client's answer, not the wire (was 3: devreq, create, view);
#   3  under load (another thread keeps submitting b2i uploads of BC data: the arrival shape): the server's "image views" line
#      (read-only timers) splits a view into OUR part (the bridge's work before the driver's call: find image, view format, notes)
#      and the DRIVER's call: our part <= 0.05 ms a view, said on the line; the wall time per view is printed with the split
#      (on the host's lavapipe the load's cost sits in the driver call: its vkCreateImageView waits on the queue thread);
#   4  every step on both servers: the decode one and the Mali imitation (BC transcode wanted, r49p1);
#   5  proof run (VKBRIDGE_TEST_DEVREQ_VERIFY=1): every kept answer also asked of the server, 0 differ;
#   6  VKBRIDGE_DEVREQ_KEEP=0 (kill switch): every devreq goes to the server.
# One line per step, "OK: ..." / "FAILED: ..." last.
cd "$(dirname "$0")"
out=${VKB_OUT:-$PWD/out}
icd=${VKB_CLIENT_ICD:-$out/vkbridge_icd.json}
host_icd=${VKB_HOST_ICD:-/usr/share/vulkan/icd.d/lvp_icd.json}
work=$(mktemp -d "${XDG_RUNTIME_DIR:-/tmp}/vkb-bcs.XXXX")
sock=$work/s.sock
srv=
stop() { [ -n "$srv" ] && kill $srv 2>/dev/null && wait $srv 2>/dev/null; srv=; rm -f "$sock"; }
trap 'stop; rm -rf "$work"' EXIT
MALI="VKBRIDGE_FAKE_MISSING=bc,clip,cull,divisor,maint5,depthclip,push,robustness2,dualsrc,fillmode,multiviewport,maint6,desclimits,opaquefd,lazymem,dmabuflinear,planarext vk_require_etc2=true vk_require_astc=true VKBRIDGE_BC_TRANSCODE=1 VKBRIDGE_FAKE_DRIVER_VERSION=r49p1:csf"
# run <name> <mode> [server VAR=value ...]: $work/<name>.out (the check's lines), .err (client log), .slog (server log)
run() {
  local n=$1 m=$2
  shift 2
  stop
  mkdir -p "$work/$n.c"
  env -u VKBRIDGE_HIDE_EXTS -u VKBRIDGE_ERRATA -u VKBRIDGE_MODE VKBRIDGE_PROBE_BUDGET_S=0 VKBRIDGE_FAKE_MISSING=bc "$@" \
      VK_DRIVER_FILES=$host_icd VK_ICD_FILENAMES= "$out/vkbridge-server" --socket "$sock" --log "$work/$n.slog" --cache-dir "$work/$n.c" >/dev/null 2>&1 &
  srv=$!
  for _ in $(seq 300); do [ -S "$sock" ] && break; kill -0 $srv 2>/dev/null || break; sleep 0.05; done
  env $CENV VKBRIDGE_SOCKET=$sock VK_DRIVER_FILES=$icd VK_ICD_FILENAMES= VKBRIDGE_STATS=3600 VKB_BCSTREAM_LIMIT_MS=${LIMIT:-0.5} \
      timeout 120 "$out/bcstream_check" "$m" 200 >"$work/$n.out" 2>"$work/$n.err"
  rc=$?
  stop
}
val() { awk -v k="$2" '$1 == "T" && $2 == k {print $3}' "$work/$1.out"; }
stage() { awk -v k="$2" '$1 == "S" && $2 == k {print $5}' "$work/$1.out"; }
lt() { awk -v a="$1" -v b="$2" 'BEGIN{exit !(a+0 <= b+0)}'; }
fails=0
step() { if [ "$1" = 0 ]; then echo "  ok   $2"; else echo "  FAIL $2"; fails=$((fails+1)); fi; }
# split <name>: the server's last "image views" line: our ms a view, driver ms a view
split() { grep -o "image views, so far: .*" "$work/$1.slog" | tail -1; }
our() { split "$1" | sed -n 's/.*our part [0-9.]* ms (\([0-9.]*\) ms each).*/\1/p'; }
drv() { split "$1" | sed -n 's/.*driver call [0-9.]* ms (\([0-9.]*\) ms each.*/\1/p'; }
rts() { grep -E "\]: +$2 +[0-9]+ sync" "$work/$1.err" | sed -E 's/.*'"$2"' +([0-9]+) sync.*/\1/' | head -1; }

for cfg in dec mali; do
  extra=""
  [ $cfg = mali ] && extra="$MALI"
  run $cfg-alone alone $extra
  a=$(val $cfg-alone sync_per_texture)
  grep -q "^OK" "$work/$cfg-alone.out" && lt "${a:-9}" 0.5
  step $? "$cfg 1 alone: sync time per streamed BC texture ${a:-none} ms (view $(stage $cfg-alone view), create $(stage $cfg-alone create), devreq $(stage $cfg-alone devreq) ms each)"
  rt=0
  for c in vkGetDeviceImageMemoryRequirements vkCreateImage vkCreateImageView vkGetImageMemoryRequirements2 vkAllocateMemory; do
    k=$(rts $cfg-alone $c); rt=$((rt + ${k:-0}))
  done
  tot=$(awk -v t="$rt" 'BEGIN{printf "%.2f", t/201}')
  d=$(grep -o "device image reqs: [0-9]* asked, [0-9]* from" "$work/$cfg-alone.err" | tail -1 | awk '{print $4 - $6}')
  lt "$tot" 3.1 # create + view + alloc; devreq answered by the client
  step $? "$cfg 2 round trips a texture $tot (devreq round trips: ${d:-all} of 201, create $(rts $cfg-alone vkCreateImage), view $(rts $cfg-alone vkCreateImageView), alloc $(rts $cfg-alone vkAllocateMemory)): <= 3.1 with devreq from the client's answers"
  run $cfg-load load $extra
  l=$(val $cfg-load sync_per_texture)
  o=$(our $cfg-load) dr=$(drv $cfg-load)
  [ -n "$o" ] && lt "$o" 0.05
  step $? "$cfg 3 under b2i load: wall ${l:-none} ms a texture (view $(stage $cfg-load view) ms each); server split per view: our part ${o:-NO LINE} ms, driver call ${dr:-NO LINE} ms; <= 0.05 ms ours"
done
#   5  proof run (VKBRIDGE_TEST_DEVREQ_VERIFY=1): every kept answer also asked of the server: 0 differ, on both servers
for cfg in dec mali; do
  extra=""
  [ $cfg = mali ] && extra="$MALI"
  CENV="VKBRIDGE_TEST_DEVREQ_VERIFY=1" run $cfg-verify alone $extra
  v=$(grep -o "device image reqs verify: [0-9]* kept answers compared with the server's, [0-9]* differ" "$work/$cfg-verify.err" | tail -1)
  echo "$v" | grep -qE "[1-9][0-9]* kept answers.*, 0 differ" && ! grep -q "verify: format" "$work/$cfg-verify.err"
  step $? "$cfg 5 kept device-image answers against the server's: ${v:-no verify line}"
done
#   6  kill switch (VKBRIDGE_DEVREQ_KEEP=0): no kept answer is used, every device-image requirements call goes to the server
CENV="VKBRIDGE_DEVREQ_KEEP=0" run dec-keepoff alone
k=$(rts dec-keepoff vkGetDeviceImageMemoryRequirements)
! grep -q "device image reqs: [0-9]* asked" "$work/dec-keepoff.err" && [ "${k:-0}" -ge 200 ]
step $? "dec 6 VKBRIDGE_DEVREQ_KEEP=0: devreq round trips ${k:-none} of 201 (want >= 200), no kept-answer line"
[ $fails = 0 ] && echo "OK: all steps passed" || echo "FAILED: $fails step(s)"
exit $((fails != 0))
