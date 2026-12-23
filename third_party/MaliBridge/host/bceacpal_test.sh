#!/bin/bash
# BC4 / BC5 -> EAC palette search default (rnd1 EACPAL 11-26): VKBRIDGE_BC_PALETTE unset = BC1 -> ETC2 AND BC4 / BC5 -> EAC search the
# blocks' palettes (the same blocks as the texel search, tests/bcn_check.c test_palette: `bcn_check shaders`); =etc2 is the escape hatch
# (BC1 only, the old default); =0 off; =3 (both bits) is accepted as all, and an unknown value still warns. Checks the server's startup lines.
# Prints "ok"/"FAIL" per case and "OK:"/"FAILED:" last.
cd "$(dirname "$0")"
out=${VKB_OUT:-$PWD/out}
icd=${VKB_CLIENT_ICD:-$out/vkbridge_icd.json}
work=$(mktemp -d)
sock=${XDG_RUNTIME_DIR:-/tmp}/vkbridge-eacpal-$$.sock
srv=; fails=0
stop() { [ -n "$srv" ] && kill $srv 2>/dev/null && wait $srv 2>/dev/null; srv=; }
trap 'stop; rm -f "$sock"; rm -rf "$work"' EXIT
run() { # <name> [server env...]: $slog
  local name=$1; shift
  stop; rm -f "$sock"; rm -rf "$work/c"; mkdir -p "$work/c"
  slog=$work/$name.server.log
  env -u VKBRIDGE_FAKE_MISSING -u VKBRIDGE_PROBE -u VKBRIDGE_PROBE_BCV_FAKE -u VKBRIDGE_BC_FAST -u VKBRIDGE_TEST_BC_GPU -u VKBRIDGE_BC_ONE_DISPATCH -u VKBRIDGE_BC_PALETTE \
      -u WAYLAND_DISPLAY -u DISPLAY VKBRIDGE_PROBE_BUDGET_S=200 VKBRIDGE_FAKE_MISSING=bc "$@" \
      VK_DRIVER_FILES=${SRV_ICD:-${VKB_HOST_ICD:-/usr/share/vulkan/icd.d/radeon_icd.json}} VK_ICD_FILENAMES= \
      "$out/vkbridge-server" --socket "$sock" --log "$slog" --cache-dir "$work/c" >/dev/null 2>&1 &
  srv=$!
  for _ in $(seq 300); do [ -S "$sock" ] && break; kill -0 $srv 2>/dev/null || break; sleep 0.05; done
  timeout 120 env -u WAYLAND_DISPLAY -u DISPLAY VKBRIDGE_SOCKET="$sock" VK_DRIVER_FILES="$icd" VK_ICD_FILENAMES= \
    "$out/bcupload_check" --pattern dxvk3 --count 1 --frames 1 >"$work/$name.out" 2>&1
  for _ in $(seq 100); do grep -q "search the blocks' palettes\|VKBRIDGE_BC_PALETTE" "$slog" && break; sleep 0.1; done
  stop
}
both="BC1 -> ETC2 and BC4 / BC5 -> EAC search the blocks' palettes"
case_() { # <name> <expect> [env...]
  local name=$1 want=$2; shift 2
  run "$name" "$@"
  local ok=1 line; line=$(grep -o "BC emulation: .*search the blocks' palettes.*\|BC emulation: VKBRIDGE_BC_PALETTE.*" "$slog" | head -1)
  case $want in
    default) grep -q "$both (VKBRIDGE_BC_PALETTE default;" "$slog" || ok=0;;
    both)    grep -q "$both (VKBRIDGE_BC_PALETTE;" "$slog" && ! grep -q "BC_PALETTE=.*unknown" "$slog" || ok=0;;
    etc2)    grep -q "BC emulation: BC1 -> ETC2 search the blocks' palettes (VKBRIDGE_BC_PALETTE;" "$slog" && ! grep -q "BC4 / BC5 -> EAC search" "$slog" || ok=0;;
    off)     ! grep -q "search the blocks' palettes" "$slog" || ok=0;;
    unknown) grep -q "VKBRIDGE_BC_PALETTE=.*unknown" "$slog" || ok=0;;
  esac
  if [ $ok = 1 ]; then echo "ok   $name: $want; $line"; else echo "FAIL $name: wanted $want; $line"; fails=$((fails+1)); grep -h "BC_PALETTE\|palettes" "$slog" | head -3 | sed 's/^/     /'; fi
}
case_ unset default
case_ all both VKBRIDGE_BC_PALETTE=all
case_ one both VKBRIDGE_BC_PALETTE=1
case_ mask3 both VKBRIDGE_BC_PALETTE=3
case_ etc2 etc2 VKBRIDGE_BC_PALETTE=etc2
case_ zero off VKBRIDGE_BC_PALETTE=0
case_ junk unknown VKBRIDGE_BC_PALETTE=banana
[ $fails = 0 ] && echo "OK: bceacpal" || echo "FAILED: bceacpal ($fails)"
exit $((fails != 0))
