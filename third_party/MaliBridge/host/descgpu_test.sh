#!/bin/bash
# low-memory step 2 (2026-11-22): the driver's GPU pages of vkd3d-proton's descriptor heap sets, named in the log on every GPU.
# RE Village's start on the Mali-G720 (8 GB simulation): the server's pages outside every app
# allocation ('outside apps' memory') grew ~0.9-1.2 GB in 5 s, in steps of 15.26 MiB, while ~36-48 descriptor sets were
# allocated; vkAllocateDescriptorSets is not a measured kind (server_heapkind.c), so no line said whose they were. Without
# VK_EXT_mutable_descriptor_type vkd3d makes 5-6 update-after-bind sets as big as each D3D12 heap (shader-visible and CPU-only).
# The server imitates the cost (VKBRIDGE_FAKE_DESCGPU=16: 16 bytes of shared pages per variable descriptor, as kbase books GPU
# pages to the server's statm shared); tests/desc_limits_check makes vkd3d's sets (1,000,000 each, shader and host sets).
#   (every step: VKBRIDGE_FAKE_MISSING=desclimits = Mali r44's 500,000 limits, so the descriptor-limits layer is installed as on Mali)
#   1  imitation on, no PowerVR: every big set is logged with its GPU pages, the device's end line sums them, the writes' reach is followed (element 999,999), the check passes
#   2  VKBRIDGE_DESC_LINES=0: none of those lines (only where watched, as before), the check passes
#   3  no imitation: lavapipe's own sets (its descriptor memory is shared pages too); step 1's sum less this one's = the
#      imitation's 16 B x the variable descriptors (+-10 %), the check passes
# Prints one line per step and "OK: ..." / "FAILED: ..." last.
cd "$(dirname "$0")"
out=${VKB_OUT:-$PWD/out}
work=$(mktemp -d)
sock=${XDG_RUNTIME_DIR:-/tmp}/vkb-dgpu-$$.sock
srv=
stop() { [ -n "$srv" ] && kill -9 $srv 2>/dev/null && wait $srv 2>/dev/null; srv=; }
trap 'stop; rm -f "$sock"; [ -n "$KEEP" ] && echo "kept $work" || rm -rf "$work"' EXIT
trap 'exit 143' TERM INT HUP
start() { # start <name> [env...]
  local d=$work/$1
  shift
  stop
  rm -f "$sock"
  mkdir -p "$d/c"
  log=$d/server.log
  env -u VKBRIDGE_FAKE_MISSING -u VKBRIDGE_FAKE_DRIVER -u VKBRIDGE_FAKE_DESCHEAP -u VKBRIDGE_FAKE_DESCGPU -u VKBRIDGE_DESC_LIMIT \
      -u VKBRIDGE_DESC_BUDGET_MB -u VKBRIDGE_DESC_LINES -u VKBRIDGE_HIDE_EXTS -u VKBRIDGE_MODE -u VKBRIDGE_DESC_CUT -u VKBRIDGE_HEAPKIND "$@" \
      VK_DRIVER_FILES=${VKB_HOST_ICD:-/usr/share/vulkan/icd.d/lvp_icd.json} VK_ICD_FILENAMES= \
      "$out/vkbridge-server" --socket "$sock" --log "$log" --cache-dir "$d/c" >/dev/null 2>&1 &
  srv=$!
  for _ in $(seq 100); do [ -S "$sock" ] && break; kill -0 $srv 2>/dev/null || break; sleep 0.1; done
  cl=$d/client.out
}
check() { DESC_CHECK_ENGINE=vkd3d timeout 300 "$out/desc_limits_check" >$cl 2>&1; }
read_ok() { grep -q "^PASS dispatch reads index 2" $cl && grep -q "^PASS dispatch reads index 5" $cl && grep -q "^PASS dispatch reads index 7" $cl; }
export VKBRIDGE_SOCKET=$sock VK_DRIVER_FILES=$out/vkbridge_icd.json VK_ICD_FILENAMES=
unset VKBRIDGE_HIDE_EXTS VKBRIDGE_MAX_API VKBRIDGE_SYNC
fails=0 steps=0
step() { steps=$((steps+1)); if [ "$1" = 0 ]; then echo "  ok   $2"; else echo "  FAIL $2"; fails=$((fails+1)); fi; }

endline() { grep -m1 -o "big descriptor set(s) of [0-9]* variable descriptors made; the driver's GPU pages grew [0-9-]* MB" "$log"; }
# 1
start fake VKBRIDGE_FAKE_MISSING=desclimits VKBRIDGE_FAKE_DESCGPU=16
check; rc=$?; sleep 0.5; stop
sets1=$(grep -c "descriptor sets: [0-9]* with [0-9]* variable descriptors (layout .*GPU pages +[0-9]* MB" "$log")
end1=$(endline); desc1=$(echo "$end1" | sed -E 's/.* of ([0-9]+) variable.*/\1/'); g1=$(echo "$end1" | sed -E 's/.*grew ([0-9-]+) MB/\1/')
reach=$(grep -c "descriptor writes reach element 999999" "$log")
read_ok; ok=$?
[ "$sets1" -ge 2 ] && [ -n "$g1" ] && [ "$reach" -ge 1 ] && [ $ok = 0 ]
step $? "imitated 16 B a descriptor: $sets1 big-set line(s) with GPU pages, end line '$end1', reach lines $reach, check rc $rc reads ok $ok"

# 2
start off VKBRIDGE_FAKE_MISSING=desclimits VKBRIDGE_FAKE_DESCGPU=16 VKBRIDGE_DESC_LINES=0
check; rc=$?; sleep 0.5; stop
n2=$(grep -c "descriptor sets: \|big descriptor set(s)\|descriptor writes reach" "$log")
read_ok; ok=$?
[ "$n2" = 0 ] && [ $ok = 0 ]
step $? "VKBRIDGE_DESC_LINES=0: $n2 line(s), check rc $rc reads ok $ok"

# 3
start plain VKBRIDGE_FAKE_MISSING=desclimits
check; rc=$?; sleep 0.5; stop
end3=$(endline); g3=$(echo "$end3" | sed -E 's/.*grew ([0-9-]+) MB/\1/')
want=$(( ${desc1:-0} * 16 / 1048576 ))
diff=$(( ${g1:-0} - ${g3:-0} ))
read_ok; ok=$?
[ -n "$g3" ] && [ "$want" -gt 0 ] && [ $diff -ge $((want*9/10)) ] && [ $diff -le $((want*11/10+2)) ] && [ $ok = 0 ]
step $? "no imitation (lavapipe's own pages): end line '$end3'; step 1 less step 3 = $diff MB, the imitation's $want MB (+-10 %); check rc $rc reads ok $ok"

[ $fails = 0 ] && echo "OK: $steps steps" || echo "FAILED: $fails of $steps"
[ $fails = 0 ]
