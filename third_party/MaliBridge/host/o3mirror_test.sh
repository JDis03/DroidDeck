#!/bin/bash
# No query mirror in vkd3d-proton processes on the listed drivers (client/query.c vkd3d_mirror_off). Players' logs (Xiaomi XRing O3,
# Mali-G2-Ultra r56 beta): every DX12 game died 20-44 s in, the driver failing vkEndCommandBuffer (-1, then a SIGSEGV at 0x18 inside
# it) on vkd3d-proton's query-reset / timestamp command buffers that carried the mirror's barrier + fill / copy; DXVK games ran.
# vkd3d-proton reads no query results from the host, so the mirror only adds commands there. The host GPU stands in for the listed
# one through VKBRIDGE_QUERY_MIRROR_VKD3D_OFF ("any"); querypoll_check's engine name comes from QP_ENGINE.
#   1  engine "vkd3d", list "any": one 'query mirror: off in this vkd3d-proton process' line whose reason names the override
#      (never 'this driver fails': only a listed GPU's line says that), the mirror answered 0 reads,
#      reads went to the server with reason 'mirror off'
#   2  engine "vkd3d", default (every GPU, qmirror): one off line (default rule), the mirror answered 0, reads from the server correct
#   2b engine "vkd3d", list "none": the mirror stays (the escape switch)
#   3  engine "DXVK", list "any": not vkd3d -> no line, the mirror answered > 0
#   4  engine unset ("vkbridge"), list "any": no line, the mirror answered > 0
#   5  engine "vkd3d", list "none": the rule is off -> no line, the mirror answered > 0
# querypoll_check's own exit code is not judged (on some host drivers its concurrent-read checks fail by themselves,
# querypoll_test step 0); its RESULT line must be there. One line per step, "OK: N steps" / "FAILED: ..." last.
cd "$(dirname "$0")"
out=${VKB_OUT:-$PWD/out}
icd=${VKB_CLIENT_ICD:-$out/vkbridge_icd.json}
work=$(mktemp -d "${TMPDIR:-/tmp}/vkb-o3m.XXXX")
sockdir=$(mktemp -d "${XDG_RUNTIME_DIR:-/tmp}/vkb-o3s.XXXX")
sock=$sockdir/s.sock
srv=
fails=0
steps=0
stop() { [ -n "$srv" ] && kill $srv 2>/dev/null && wait $srv 2>/dev/null; srv=; }
trap 'stop; rm -rf "$sockdir"; [ -n "${VKB_KEEP:-}" ] && echo "kept $work" || rm -rf "$work"' EXIT
mkdir -p "$work/c"
for f in "$out/vkbridge-server" "$out/querypoll_check" "$icd"; do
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
      timeout 120 "$out/querypoll_check" 40 400000 >"$work/$name.out" 2>&1
  stop
  log=$work/$name.client.log
  offl=$(grep -c "query mirror: off in this vkd3d-proton process" "$log" 2>/dev/null); offl=${offl:-0}
  nlines=$(grep -c "query reads over " "$log" 2>/dev/null); nlines=${nlines:-0}
  mir=$(grep -o "from the mirror [0-9]*" "$log" 2>/dev/null | awk '{s += $4} END {print s + 0}')
  srvn=$(grep -o "to the server [0-9]*" "$log" 2>/dev/null | awk '{s += $4} END {print s + 0}')
  moff=$(grep -o "mirror off [0-9]*" "$log" 2>/dev/null | awk '{s += $3} END {print s + 0}')
  hasres=$(grep -c "^RESULT:" "$work/$name.out" 2>/dev/null); hasres=${hasres:-0}
}
check() {  # name, condition text, 0/1
  steps=$((steps + 1))
  if [ "$3" = 1 ]; then echo "ok   $1: $2"; else echo "FAIL $1: $2"; fails=$((fails + 1)); fi
}
summary() { echo "($1: off-line $offl, reads lines $nlines, from the mirror $mir, to the server $srvn, reason 'mirror off' $moff, RESULT $hasres)"; }

run s1 QP_ENGINE=vkd3d VKBRIDGE_QUERY_MIRROR_VKD3D_OFF=any
# the line's reason names the override, never 'this driver fails' (the host GPU's driver fails nothing)
why_ovr=$(grep "query mirror: off in this vkd3d-proton process" "$work/s1.client.log" 2>/dev/null | grep -c "turned off by VKBRIDGE_QUERY_MIRROR_VKD3D_OFF=any")
why_drv=$(grep "query mirror: off in this vkd3d-proton process" "$work/s1.client.log" 2>/dev/null | grep -c "this driver fails")
ok=0; [ "$hasres" -ge 1 ] && [ "$offl" = 1 ] && [ "$nlines" -ge 1 ] && [ "$mir" = 0 ] && [ "$srvn" -gt 0 ] && [ "$moff" -gt 0 ] && [ "$why_ovr" = 1 ] && [ "$why_drv" = 0 ] && ok=1
check "1 vkd3d, list any" "one off line naming the override (not a driver failure), the mirror answered 0, reads went to the server as 'mirror off' $(summary s1) (reason override $why_ovr, driver-fails $why_drv)" $ok

run s2 QP_ENGINE=vkd3d
# qmirror (rnd1 P3): vkd3d-proton reads no query results from the host (0 'query reads' lines in every vkd3d process of the saved logs),
# so the default is off on every GPU, not only the listed one; the reason line says so, never 'this driver fails'
why_def=$(grep "query mirror: off in this vkd3d-proton process" "$work/s2.client.log" 2>/dev/null | grep -c "reads no query results from the host")
why_drv2=$(grep "query mirror: off in this vkd3d-proton process" "$work/s2.client.log" 2>/dev/null | grep -c "this driver fails")
bad2=$(grep -c "^FAIL \(host reset\|WAIT read\|GPU-reset\)" "$work/s2.out" 2>/dev/null); bad2=${bad2:-0}
ok=0; [ "$hasres" -ge 1 ] && [ "$offl" = 1 ] && [ "$mir" = 0 ] && [ "$srvn" -gt 0 ] && [ "$moff" -gt 0 ] && [ "$why_def" = 1 ] && [ "$why_drv2" = 0 ] && [ "$bad2" = 0 ] && ok=1
check "2 vkd3d, default list (any GPU)" "one off line (default rule, not a driver failure), the mirror answered 0, reads still correct from the server $(summary s2) (default-rule lines $why_def, driver-fails $why_drv2, wrong answers $bad2)" $ok

run s2b QP_ENGINE=vkd3d VKBRIDGE_QUERY_MIRROR_VKD3D_OFF=none
ok=0; [ "$hasres" -ge 1 ] && [ "$offl" = 0 ] && [ "$mir" -gt 0 ] && ok=1
check "2b vkd3d, list none = the old mirror-on way" "no off line, the mirror answered > 0 $(summary s2b)" $ok

run s3 QP_ENGINE=DXVK VKBRIDGE_QUERY_MIRROR_VKD3D_OFF=any
ok=0; [ "$hasres" -ge 1 ] && [ "$offl" = 0 ] && [ "$mir" -gt 0 ] && ok=1
check "3 DXVK, list any" "no off line, the mirror answered > 0 $(summary s3)" $ok

run s4 VKBRIDGE_QUERY_MIRROR_VKD3D_OFF=any
ok=0; [ "$hasres" -ge 1 ] && [ "$offl" = 0 ] && [ "$mir" -gt 0 ] && ok=1
check "4 no engine name, list any" "no off line, the mirror answered > 0 $(summary s4)" $ok

run s5 QP_ENGINE=vkd3d VKBRIDGE_QUERY_MIRROR_VKD3D_OFF=none
ok=0; [ "$hasres" -ge 1 ] && [ "$offl" = 0 ] && [ "$mir" -gt 0 ] && ok=1
check "5 vkd3d, list none" "no off line, the mirror answered > 0 $(summary s5)" $ok

if [ $fails = 0 ]; then echo "OK: $steps steps"; else echo "FAILED: $fails of $steps steps"; exit 1; fi
