#!/bin/bash
# A converter compile cut at the watchdog's limit is not lost for the session (server_emu_bcn.c pending / retry): a player's
# Mali-G76 (and a G68, G57, G720, G1-Ultra under load) had the 78-95 KB converters cut at 10 s, the family marked failed for the
# rest of the session, every later upload of that format left unconverted (the game on green), and the game thread waiting 35 s
# in the cuts. Now a cut family is pending: its uploads wait at most VKBRIDGE_BC_WAIT_MAX_S (12 s, from the compile's start) and
# are skipped after that (the textures of those uploads stay unconverted: no reconversion in this build), the converter is compiled
# again in the background with a long cap (VKBRIDGE_BC_BG_CAP_S) and the uploads after it lands convert. The converters' compile is
# slowed past the limit with VKBRIDGE_TEST_BC_SLOW_COMPILE=all (4 s in the "driver" against a 2 s limit); frames are 9 s apart.
# An upload waits for a converter under build or pending until VKBRIDGE_BC_WAIT_MAX_S (12 s) after its compile began or the compile limit + 1 s,
# whichever is longer, and is skipped after that:
#   0  reference (nothing slow): the texels of the frames after the first
#   1  every converter cut once: no 'failed to build', the family is not failed, frame 1 on is converted (texels of those frames
#      = the reference's), the first frame's uploads were skipped (counted), the retry built each converter
#   2  a converter that never ends (spin, cap 3 s): cut, retried, cut again: failed for the session, said; the run is not held up
#      by it (the uploads wait at most the bound for it, then every later one is skipped at once)
#   3  compiles slower than usual but inside the limit (2 s against 20 s): nothing is cut, nothing skipped, every upload waits for its
#      converter and converts (the wait bound never costs an upload that would have converted before)
# Needs a server GPU that samples ETC2/ASTC (VKB_BC_TX_ICD, else RADV). Prints one line per step and "OK:"/"FAILED:" last.
cd "$(dirname "$0")"
out=${VKB_OUT:-$PWD/out}
icd=${VKB_CLIENT_ICD:-$out/vkbridge_icd.json}
work=$(mktemp -d)
sock=${XDG_RUNTIME_DIR:-/tmp}/vkbridge-bcretry-$$.sock
srv=; fails=0
stop() { [ -n "$srv" ] && kill $srv 2>/dev/null && wait $srv 2>/dev/null; srv=; }
trap 'stop; rm -rf "$work" "$sock"' EXIT
txicd=${VKB_BC_TX_ICD:-}
if [ -z "$txicd" ] && [ -f /usr/share/vulkan/icd.d/radeon_icd.json ] && ! pgrep -f '\.exe|steam_app|wine|Roblox' >/dev/null; then
  txicd=/usr/share/vulkan/icd.d/radeon_icd.json
fi
[ -z "$txicd" ] && { echo "OK: skipped (no GPU that samples ETC2/ASTC here: set VKB_BC_TX_ICD; RADV not used while a game or Wine runs)"; exit 0; }
# run <name> [server env...]: a fresh cache directory each; $res $slog $o $secs
run() {
  local name=$1; shift
  stop; rm -f "$sock"; rm -rf "$work/c-$name"; mkdir -p "$work/c-$name"
  slog=$work/$name.server.log; o=$work/$name.out
  env -u VKBRIDGE_FAKE_MISSING -u VKBRIDGE_PROBE -u VKBRIDGE_PROBE_BCV_FAKE -u VKBRIDGE_BC_FAST -u VKBRIDGE_TEST_BC_GPU -u VKBRIDGE_BC_ONE_DISPATCH \
      -u VKBRIDGE_BC_PALETTE -u VKBRIDGE_BC_SMALL_DECODE -u VKBRIDGE_BC_TRANSCODE -u VKBRIDGE_BC_BATCH -u VKBRIDGE_TEST_BC_FAST_HOLD -u VKBRIDGE_NO_PCACHE \
      -u VKBRIDGE_BC_COMPILE_CAP_S -u VKBRIDGE_TEST_BC_SLOW_COMPILE -u VKBRIDGE_TEST_CRASH_PIPELINE -u VKBRIDGE_COMPILE_TIMEOUT_S -u VKBRIDGE_TEST_SLOW_S \
      -u VKBRIDGE_PCACHE_RELOAD -u VKBRIDGE_BC_WAIT_MAX_S -u VKBRIDGE_BC_BG_CAP_S \
      -u WAYLAND_DISPLAY -u DISPLAY VKBRIDGE_PROBE_BUDGET_S=200 VKBRIDGE_FAKE_MISSING=bc vk_require_etc2=true vk_require_astc=true \
      VKBRIDGE_BC_TRANSCODE=1 VKBRIDGE_BC_SMALL_DECODE=0 VKBRIDGE_TEST_BC_GPU="Mali-G76" "$@" \
      VK_DRIVER_FILES="$txicd" VK_ICD_FILENAMES= "$out/vkbridge-server" --socket "$sock" --log "$slog" --cache-dir "$work/c-$name" >/dev/null 2>&1 &
  srv=$!
  for _ in $(seq 600); do [ -S "$sock" ] && break; kill -0 $srv 2>/dev/null || break; sleep 0.05; done
  local t0=$(date +%s)
  timeout 600 env -u WAYLAND_DISPLAY -u DISPLAY VKBRIDGE_SOCKET="$sock" VK_DRIVER_FILES="$icd" VK_ICD_FILENAMES= \
    "$out/bcupload_check" --pattern dxvk3 --size 128 --count 40 --frames 3 --pause "${PAUSE:-9000}" --judge-from 1 >"$o" 2>&1
  res=$?
  secs=$(( $(date +%s) - t0 ))
  for _ in $(seq 200); do grep -q "BC uploads so far" "$slog" && break; sleep 0.05; done
  sleep 0.3
  stop
  [ -n "${VKB_KEEP:-}" ] && cp "$slog" "$o" "$VKB_KEEP/" 2>/dev/null && cp "$slog" "$VKB_KEEP/bcretry-$name.server.log" 2>/dev/null
}
step() { if [ "$1" = 0 ]; then echo "  ok   $2"; else echo "  FAIL $2"; fails=$((fails+1)); grep -h "failed to build\|TIMED OUT\|skipped\|pending\|retry" "$slog" | head -5 | cut -c1-200 | sed 's/^/     /'; fi; }
val() { grep -o "$1=[0-9a-z.]*" "$o" | head -1 | cut -d= -f2; }
nfail() { grep -c "BC emulation: decoder pipeline .* failed to build" "$slog"; }
ncut() { grep -c "TIMED OUT: vkCreateComputePipelines" "$slog"; }
SLOW="VKBRIDGE_TEST_BC_SLOW_COMPILE=all VKBRIDGE_TEST_CRASH_PIPELINE=slow VKBRIDGE_TEST_SLOW_S=4 VKBRIDGE_COMPILE_TIMEOUT_S=2"

run ref
if grep -q "BC emulation: no transcoding" "$slog"; then echo "OK: skipped (the server's GPU, $txicd, samples neither ETC2 nor ASTC)"; exit 0; fi
hl=$(val hash_late); h0=$(val hash)
[ $res = 0 ] && [ -n "$hl" ] && [ "$(ncut)" = 0 ]
step $? "0 reference: texels of frames 1 on $hl (all $h0), no cut"

run cut $SLOW
nskip=$(grep -o "BC emulation: [0-9]* upload(s) skipped while a converter was cut or pending" "$slog" | grep -o "^[^0-9]*[0-9]*" | grep -o "[0-9]*$" | tail -1)
nrec=$(grep -c "BC emulation: converter .* built again in the background" "$slog")
[ $res = 0 ] && [ "$(nfail)" = 0 ] && [ "$(ncut)" -gt 0 ] && [ "$(val hash_late)" = "$hl" ] && [ "$(val hash)" != "$h0" ] && [ "${nskip:-0}" -gt 0 ] && [ "$nrec" -gt 0 ]
step $? "1 every converter cut once: $(ncut) cut(s), $(nfail) failed to build, $nrec built again in the background, $nskip upload(s) skipped; texels of frames 1 on $(val hash_late) ($hl), all $(val hash) (reference $h0: the first frame's are not converted)"

run spin VKBRIDGE_TEST_BC_SLOW_COMPILE=all VKBRIDGE_TEST_CRASH_PIPELINE=spin VKBRIDGE_COMPILE_TIMEOUT_S=2 VKBRIDGE_BC_BG_CAP_S=3 VKBRIDGE_COMPILE_PARK_FLOOR_S=2 PAUSE=1000
[ "$secs" -lt 120 ] && grep -q "BC emulation: converter .* failed for the session" "$slog"
step $? "2 a converter that never ends: cut, retried with a 3 s cap, failed for the session (said); the run took $secs s"

run under VKBRIDGE_TEST_BC_SLOW_COMPILE=all VKBRIDGE_TEST_CRASH_PIPELINE=slow VKBRIDGE_TEST_SLOW_S=2 VKBRIDGE_COMPILE_TIMEOUT_S=20 PAUSE=1000
nskip=$(grep -o "BC emulation: [0-9]* upload(s) skipped while a converter was cut or pending" "$slog" | grep -o "^[^0-9]*[0-9]*" | grep -o "[0-9]*$" | tail -1)
[ $res = 0 ] && [ "$(ncut)" = 0 ] && [ "$(nfail)" = 0 ] && [ "$(val hash)" = "$h0" ] && [ "${nskip:-0}" = 0 ]
step $? "3 converters that take 2 s against a 20 s limit (no cut): every upload waits for its converter and converts: texels $(val hash) ($h0), $(ncut) cut(s), ${nskip:-0} skipped"

if [ $fails = 0 ]; then echo "OK: a cut converter is retried in the background, uploads wait a bounded time, later frames convert (texels = the reference's)"; exit 0
else echo "FAILED: $fails step(s)"; exit 1; fi
