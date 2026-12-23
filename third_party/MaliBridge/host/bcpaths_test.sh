#!/bin/bash
# The BC source sampler (server_emu_bcn.c sr_install, on by default) on a device made after other devices were made and destroyed
# (RCFIX 11-26): an RE8 run on the G720 tablet had 31 devices made in the server before the game's; the default sampler's submit hooks were
# never on the game's device, because a destroyed device's table (freed, so its address came back for a later device) was taken as
# 'already hooked'. tests/bcupload_check --repeat --multidev N, server on lavapipe, BC emulated (VKBRIDGE_FAKE_MISSING=bc), the
# default 1-in-4 shape sample, VKBRIDGE_TEST_TABLE_REUSE=1 (a destroyed device's table handed to the next device: the phone's reuse):
#   1  --multidev 6: the sampler's hook saw the copies: sampled + outside the shape sample > 0, and the 'same source' count = the
#      client's exact duplicate count where sampled (ratio within 0.15), as with no earlier devices
#   2  --multidev 6 with every sample taken (VKBRIDGE_BC_SRC_SAMPLE=1): same source copies = the client's exact duplicates
#   3  control, --multidev 0: the same lines (the sampler was always right on the first device)
# Prints one line per step and "OK: ..." / "FAILED: ..." last.
cd "$(dirname "$0")"
out=${VKB_OUT:-$PWD/out}
icd=${VKB_CLIENT_ICD:-$out/vkbridge_icd.json}
work=$(mktemp -d)
sock=${XDG_RUNTIME_DIR:-/tmp}/vkbridge-bcpaths-$$.sock
srv=; fails=0
stop() { [ -n "$srv" ] && kill $srv 2>/dev/null && wait $srv 2>/dev/null; srv=; }
trap 'stop; rm -f "$sock"; rm -rf "$work"' EXIT
run() { # run <name> <sample env or ''> <bcupload_check args...>: $slog $clog
  local name=$1 samp=$2; shift 2
  stop; rm -f "$sock"; mkdir -p "$work/c-$name"
  slog=$work/$name.server.log; clog=$work/$name.out
  env -u VKBRIDGE_FAKE_MISSING -u VKBRIDGE_BC_SRC_SAMPLE -u WAYLAND_DISPLAY -u DISPLAY VKBRIDGE_PROBE_BUDGET_S=0 VKBRIDGE_FAKE_MISSING=bc \
      VK_DRIVER_FILES=/usr/share/vulkan/icd.d/lvp_icd.json VK_ICD_FILENAMES= VKBRIDGE_TEST_TABLE_REUSE=1 $samp \
      "$out/vkbridge-server" --socket "$sock" --log "$slog" --cache-dir "$work/c-$name" >/dev/null 2>&1 &
  srv=$!
  for _ in $(seq 300); do [ -S "$sock" ] && break; kill -0 $srv 2>/dev/null || break; sleep 0.05; done
  timeout 300 env -u WAYLAND_DISPLAY -u DISPLAY VKBRIDGE_SOCKET="$sock" VK_DRIVER_FILES="$icd" VK_ICD_FILENAMES= \
    "$out/bcupload_check" --count 40 --size 64 --frames 3 "$@" >"$clog" 2>&1
  for _ in $(seq 200); do grep -q "BC conversions, so far" "$slog" && break; sleep 0.05; done
  stop
}
same_of() { grep -o "same source as an earlier upload [^:]*: [0-9]* copies" "$1" | tail -1 | grep -o "[0-9]* copies" | grep -o "^[0-9]*"; }
copies_of() { grep -o "bc_copies=[0-9]*" "$1" | head -1 | cut -d= -f2; }
dups_of() { grep -o "bc_dup_copies=[0-9]*" "$1" | head -1 | cut -d= -f2; }
step() { if [ "$1" = 0 ]; then echo "ok   $2"; else echo "FAIL $2"; fails=$((fails+1)); fi; }
sampled_of() { # sampled + outside the shape sample, from the server's line
  local l=$(grep "BC conversions, so far" "$slog" | tail -1)
  echo $(( $(echo "$l" | grep -o "Mtex of [0-9]* sampled" | grep -o "[0-9]*" | head -1 | sed 's/^$/0/') + $(echo "$l" | grep -o "outside the shape sample [0-9]*" | grep -o "[0-9]*$" | sed 's/^$/0/') ))
}

run multi "" --repeat --multidev 6
n1=$(sampled_of); s1=$(same_of "$slog"); d1=$(dups_of "$clog"); c1=$(copies_of "$clog")
n1s=$(grep -o "Mtex of [0-9]* sampled" "$slog" | tail -1 | grep -o "[0-9]*" | head -1)
ok1=$(awk -v s="${s1:-0}" -v n="${n1s:-0}" -v d="${d1:-0}" -v c="${c1:-1}" 'BEGIN{ if (n < 20) {print 0; exit} r=s/n; e=d/c; print ((r-e) < 0.15 && (e-r) < 0.15) ? 1 : 0 }')
[ "${n1:-0}" -gt 0 ] && [ "$ok1" = 1 ] && grep -q "^OK" "$clog"
step $? "1 --multidev 6, default sample: hook saw ${n1:-?} (sampled + outside, want > 0), sampled ${n1s:-?}, same ${s1:-?} vs client's exact ${d1:-?} of ${c1:-?} (ratio within 0.15)"
run multi_all VKBRIDGE_BC_SRC_SAMPLE=1 --repeat --multidev 6
s2=$(same_of "$slog"); d2=$(dups_of "$clog")
[ -n "$s2" ] && [ -n "$d2" ] && [ "$d2" -gt 0 ] && [ "$s2" = "$d2" ]
step $? "2 --multidev 6, every sample taken: same source ${s2:-?} copies = client's exact ${d2:-?}"
run one "" --repeat --multidev 0
n3=$(sampled_of)
[ "${n3:-0}" -gt 0 ] && grep -q "^OK" "$clog"
step $? "3 control --multidev 0: hook saw ${n3:-?} (want > 0)"
if [ $fails = 0 ]; then echo "OK: the default BC source sampler is on a device made after other devices were made and destroyed"; exit 0
else echo "FAILED: $fails step(s)"; exit 1; fi
