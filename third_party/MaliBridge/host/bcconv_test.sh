#!/bin/bash
# One converter cache for the driver, shared by every program (server_pcache.c vkb_pcache_conv_*): the BC converters are
# game-independent (the same SPIR-V, the same layout), but each program's pipeline cache held its own compiles of them, so a
# second game on the phone compiled every converter again (a Mali takes 1-10 s over each; the biggest ones were cut by the compile
# watchdog under load). The converters now compile through <cache dir>/<vendor>-<device>-<cacheUUID>-bcconv-<driver version>-<hash
# of our converter SPIR-V>.vkpc: another program, a start after a bridge update that changed a converter, or a driver update
# finds a file of its own name or none (a stale one is never loaded, and goes). Each run is a server of its own on one cache
# directory; the client's program key (VKBRIDGE_PCACHE_KEY) names the "game". The files' sizes are what the driver wrote:
#   1  game A: the converter cache file is written, game A's own file holds no converters
#   2  game B on the same cache directory: the converter cache does not grow (every converter a hit), B's own file stays small,
#      the texels are those of A's run
#   3  our converters changed (VKBRIDGE_TEST_BCCONV_SALT): game C starts a converter cache of its own and the old file goes
#   4  the driver changed (VKBRIDGE_TEST_BCCONV_DRV): the same
#   5  the converters of step 3 again, another game: the file of step 3 is found, it does not grow
#   6  a driver that cannot reload its caches (VKBRIDGE_PCACHE_RELOAD=0, as PowerVR): no converter cache file, none read
# Needs a server GPU that samples ETC2/ASTC (VKB_BC_TX_ICD, else RADV). Prints one line per step and "OK:"/"FAILED:" last.
cd "$(dirname "$0")"
out=${VKB_OUT:-$PWD/out}
icd=${VKB_CLIENT_ICD:-$out/vkbridge_icd.json}
work=$(mktemp -d)
sock=${XDG_RUNTIME_DIR:-/tmp}/vkbridge-bcconv-$$.sock
srv=; fails=0
stop() { [ -n "$srv" ] && kill $srv 2>/dev/null && wait $srv 2>/dev/null; srv=; }
trap 'stop; rm -rf "$work" "$sock"' EXIT
txicd=${VKB_BC_TX_ICD:-}
if [ -z "$txicd" ] && [ -f /usr/share/vulkan/icd.d/radeon_icd.json ] && ! pgrep -f '\.exe|steam_app|wine|Roblox' >/dev/null; then
  txicd=/usr/share/vulkan/icd.d/radeon_icd.json
fi
[ -z "$txicd" ] && { echo "OK: skipped (no GPU that samples ETC2/ASTC here: set VKB_BC_TX_ICD; RADV not used while a game or Wine runs)"; exit 0; }
cache=$work/c; mkdir -p "$cache"
# run <name> <game key> [server env...]: $res $slog $o
run() {
  local name=$1 key=$2; shift 2
  stop; rm -f "$sock"
  slog=$work/$name.server.log; o=$work/$name.out
  env -u VKBRIDGE_FAKE_MISSING -u VKBRIDGE_PROBE -u VKBRIDGE_PROBE_BCV_FAKE -u VKBRIDGE_BC_FAST -u VKBRIDGE_TEST_BC_GPU -u VKBRIDGE_BC_ONE_DISPATCH \
      -u VKBRIDGE_BC_PALETTE -u VKBRIDGE_BC_SMALL_DECODE -u VKBRIDGE_BC_TRANSCODE -u VKBRIDGE_BC_BATCH -u VKBRIDGE_TEST_BC_FAST_HOLD -u VKBRIDGE_NO_PCACHE \
      -u VKBRIDGE_BC_COMPILE_CAP_S -u VKBRIDGE_TEST_BC_SLOW_COMPILE -u VKBRIDGE_TEST_CRASH_PIPELINE -u VKBRIDGE_COMPILE_TIMEOUT_S -u VKBRIDGE_TEST_SLOW_S \
      -u VKBRIDGE_PCACHE_RELOAD -u VKBRIDGE_TEST_BCCONV_SALT -u VKBRIDGE_TEST_BCCONV_DRV \
      -u WAYLAND_DISPLAY -u DISPLAY VKBRIDGE_PROBE_BUDGET_S=200 VKBRIDGE_FAKE_MISSING=bc vk_require_etc2=true vk_require_astc=true \
      VKBRIDGE_BC_TRANSCODE=1 VKBRIDGE_BC_SMALL_DECODE=0 VKBRIDGE_TEST_BC_GPU="Mali-G76" "$@" \
      VK_DRIVER_FILES="$txicd" VK_ICD_FILENAMES= "$out/vkbridge-server" --socket "$sock" --log "$slog" --cache-dir "$cache" >/dev/null 2>&1 &
  srv=$!
  for _ in $(seq 600); do [ -S "$sock" ] && break; kill -0 $srv 2>/dev/null || break; sleep 0.05; done
  timeout 600 env -u WAYLAND_DISPLAY -u DISPLAY VKBRIDGE_PCACHE_KEY="$key" VKBRIDGE_SOCKET="$sock" VK_DRIVER_FILES="$icd" VK_ICD_FILENAMES= \
    "$out/bcupload_check" --pattern dxvk3 --count 120 --frames 2 >"$o" 2>&1
  res=$?
  for _ in $(seq 200); do grep -q "BC uploads so far" "$slog" && break; sleep 0.05; done
  sleep 0.3
  stop
  [ -n "${VKB_KEEP:-}" ] && cp "$slog" "$VKB_KEEP/bcconv-$name.server.log" 2>/dev/null
}
step() { if [ "$1" = 0 ]; then echo "  ok   $2"; else echo "  FAIL $2"; fails=$((fails+1)); fi; }
val() { grep -o "$1=[0-9a-z.]*" "$o" | head -1 | cut -d= -f2; }
convfiles() { ls "$cache"/*-bcconv-*.vkpc 2>/dev/null; }
nconv() { convfiles | wc -l; }
sz() { [ -f "$1" ] && stat -c %s "$1" || echo 0; }
szconv() { local t=0 f; for f in $(convfiles); do t=$((t + $(stat -c %s "$f"))); done; echo $t; }
own() { sz "$(ls "$cache"/*-"$1".vkpc 2>/dev/null | grep -v bcconv | head -1)"; }

run a gameA
if grep -q "BC emulation: no transcoding" "$slog"; then echo "OK: skipped (the server's GPU, $txicd, samples neither ETC2 nor ASTC)"; exit 0; fi
h0=$(val hash); ca=$(szconv); oa=$(own gameA)
[ $res = 0 ] && [ -n "$h0" ] && [ "$(nconv)" = 1 ] && [ "$ca" -gt 2000 ]
step $? "1 game A: texels $h0, converter cache file(s) $(nconv) of $ca bytes (game A's own file $oa bytes)"

run b gameB
cb=$(szconv); ob=$(own gameB)
[ $res = 0 ] && [ "$(val hash)" = "$h0" ] && [ "$(nconv)" = 1 ] && [ "$cb" = "$ca" ] && [ "$ob" -lt $((oa / 2 + 1)) ]
step $? "2 game B: texels $(val hash) ($h0), converter cache $cb bytes ($ca: no growth = every converter found), B's own file $ob bytes (A's $oa)"

run c gameC VKBRIDGE_TEST_BCCONV_SALT=1
f1=$(convfiles | head -1); cc=$(szconv)
[ $res = 0 ] && [ "$(val hash)" = "$h0" ] && [ "$(nconv)" = 1 ] && [ "$cc" -gt 2000 ]
step $? "3 other converter code: texels $(val hash), $(nconv) converter cache file(s) of $cc bytes, the old one gone"
n3=$(basename "$f1")

run d gameD VKBRIDGE_TEST_BCCONV_SALT=1 VKBRIDGE_TEST_BCCONV_DRV=1
f2=$(convfiles | head -1); cd4=$(szconv)
[ $res = 0 ] && [ "$(val hash)" = "$h0" ] && [ "$(nconv)" = 1 ] && [ "$(basename "$f2")" != "$n3" ] && [ "$cd4" -gt 2000 ]
step $? "4 other driver build: texels $(val hash), $(nconv) converter cache file(s) of $cd4 bytes, a new name"

run e gameE VKBRIDGE_TEST_BCCONV_SALT=1 VKBRIDGE_TEST_BCCONV_DRV=1
ce=$(szconv)
[ $res = 0 ] && [ "$(val hash)" = "$h0" ] && [ "$(nconv)" = 1 ] && [ "$ce" = "$cd4" ]
step $? "5 the same converters and driver again, another game: converter cache $ce bytes ($cd4: no growth)"

rm -f "$cache"/*-bcconv-*.vkpc
run f gameF VKBRIDGE_PCACHE_RELOAD=0
[ $res = 0 ] && [ "$(val hash)" = "$h0" ] && [ "$(nconv)" = 0 ]
step $? "6 a driver that cannot reload its caches: texels $(val hash), $(nconv) converter cache file(s) (none)"

if [ $fails = 0 ]; then echo "OK: one converter cache for the driver, shared by games, keyed by the converters and the driver build"; exit 0
else echo "FAILED: $fails step(s)"; exit 1; fi
