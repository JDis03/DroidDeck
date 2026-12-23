#!/bin/bash
# The query mirror's memory per pool (client/query.c; tests/qslab_check). Every mirrored VkQueryPool used to get a VkBuffer +
# VkDeviceMemory + dma-buf fd + mmap of its own (128 timestamps = 1 KB of a page); the pools' 8-byte slots now come from shared
# 64 KB slabs. 200 pools of 128 queries = 200 KB.
#   1  engine "vkbridge" (mirror on), 200 pools: at most 8 fds and 12 mappings added (4 slabs, ~2 mappings each) (the old way: ~200 mappings, one a pool; the dma-buf fd is closed after the map), the mirror answered
#      the reads (> 0 'from the mirror'), every correctness line PASS: neighbours in a slab keep their results, destroy in a
#      shuffled order + create again, 4 threads creating/using/destroying, device destroyed with pools alive, final "OK"
#   2  the same with VKBRIDGE_QUERY_MIRROR=0: no mirror memory at all (<= 4 fds / mappings), same PASS lines
# One line per step, "OK: N steps" / "FAILED: ..." last.
cd "$(dirname "$0")"
out=${VKB_OUT:-$PWD/out}
icd=${VKB_CLIENT_ICD:-$out/vkbridge_icd.json}
work=$(mktemp -d "${TMPDIR:-/tmp}/vkb-qsl.XXXX")
sockdir=$(mktemp -d "${XDG_RUNTIME_DIR:-/tmp}/vkb-qsls.XXXX")
sock=$sockdir/s.sock
srv=
fails=0
steps=0
stop() { [ -n "$srv" ] && kill $srv 2>/dev/null && wait $srv 2>/dev/null; srv=; }
trap 'stop; rm -rf "$sockdir"; [ -n "${VKB_KEEP:-}" ] && echo "kept $work" || rm -rf "$work"' EXIT
mkdir -p "$work/c"
for f in "$out/vkbridge-server" "$out/qslab_check" "$icd"; do
  [ -e "$f" ] || { echo "FAILED: missing $f (build first)"; exit 1; }
done
run() {
  local name=$1; shift
  rm -f "$sock"
  env -u VKBRIDGE_FAKE_MISSING -u VKBRIDGE_HIDE_EXTS -u VKBRIDGE_MODE -u VKBRIDGE_LOG_LEVEL -u VKBRIDGE_QUERY_STATS VKBRIDGE_PROBE_BUDGET_S=0 \
      VK_DRIVER_FILES=${VKB_HOST_ICD:-/usr/share/vulkan/icd.d/radeon_icd.json} VK_ICD_FILENAMES= \
      "$out/vkbridge-server" --socket "$sock" --log "$work/$name.server.log" --cache-dir "$work/c" >/dev/null 2>&1 &
  srv=$!
  for _ in $(seq 300); do [ -S "$sock" ] && break; sleep 0.05; done
  env -u VKBRIDGE_LOG_LEVEL -u VKBRIDGE_QUERY_STATS -u VKBRIDGE_QUERY_MIRROR -u VKBRIDGE_QUERY_MIRROR_VKD3D_OFF -u QP_ENGINE "$@" \
      VKBRIDGE_QUERY_STATS=1 VKBRIDGE_SOCKET="$sock" VK_DRIVER_FILES="$icd" VK_ICD_FILENAMES= VKBRIDGE_CLIENT_LOG="$work/$name.client.log" \
      timeout 120 "$out/qslab_check" 200 >"$work/$name.out" 2>&1
  stop
  res=$(grep "^RESULT:" "$work/$name.out" | head -1)
  fds=$(echo "$res" | sed -n 's/.*fds_added=\(-\?[0-9]*\).*/\1/p'); fds=${fds:-999}
  maps=$(echo "$res" | sed -n 's/.*maps_added=\(-\?[0-9]*\).*/\1/p'); maps=${maps:-999}
  nfail=$(grep -c "^FAIL" "$work/$name.out"); npass=$(grep -c "^PASS" "$work/$name.out")
  okline=$(grep -c "^OK$" "$work/$name.out")
  mir=$(grep -o "from the mirror [0-9]*" "$work/$name.client.log" 2>/dev/null | awk '{s += $4} END {print s + 0}')
}
check() {
  steps=$((steps + 1))
  if [ "$3" = 1 ]; then echo "ok   $1: $2"; else echo "FAIL $1: $2"; fails=$((fails + 1)); fi
}
summary() { echo "(fds added $fds, mappings added $maps, PASS $npass, FAIL $nfail, OK line $okline, from the mirror $mir)"; }

run s1
ok=0; [ "$fds" -le 8 ] && [ "$maps" -le 12 ] && [ "$mir" -gt 0 ] && [ "$nfail" = 0 ] && [ "$npass" -ge 5 ] && [ "$okline" = 1 ] && ok=1
check "1 mirror on, 200 pools" "few mappings (one a pool before the slab), the mirror answered, all checks right $(summary)" $ok

run s2 VKBRIDGE_QUERY_MIRROR=0
ok=0; [ "$fds" -le 4 ] && [ "$maps" -le 4 ] && [ "$nfail" = 0 ] && [ "$npass" -ge 5 ] && [ "$okline" = 1 ] && ok=1
check "2 mirror off" "no mirror memory, all checks right $(summary)" $ok

if [ $fails = 0 ]; then echo "OK: $steps steps"; else echo "FAILED: $fails of $steps steps"; exit 1; fi
