#!/bin/bash
# Forza Horizon 4's two vertex shaders that crash the Mali-G925 r49p1 compiler in every pipeline they are in (player logs,
# 11-30): the constant-colour stand-in replaces only the fragment shader, so it crashed too; three
# contained crashes in 0.36 s (a stand-in, a try, a stand-in) poisoned the device, twelve vkCreateShaderModule were refused and
# the game died ~90 s later on its own null write after vkd3d's 'Failed to create Vulkan graphics pipeline, vr -3'.
# Imitation (server_guard.c test_fault =vshash): a graphics pipeline whose vertex stage's code hash is listed faults at 0x40,
# whatever its fragment stage (the guard's stand-ins too). The real SPIR-V: tests/data/fh4-t140 (the code the player's driver got;
# its FNV-1a below is the hash the host server gives the client's modules). crash_contain_check --fh4vs DIR PHASE.
#   1 one run: both FH4 pipelines with two innocent 300 ms compiles in flight beside them, then both asked again:
#     every FH4 create VK_SUCCESS (a stand-in with the vertex stage replaced), the innocents built by the driver (real), the
#     device not poisoned, the strikes toward poisoning at most 2 (one per distinct crashing pipeline), the module and a plain
#     pipeline made; the stuck list holds the two FH4 pipelines only (every line names an FH4 vertex shader, 2 keys); bad-stages condemns neither FH4 fragment shader nor
#     an innocent's
#   2 the next start on the same cache: both FH4 pipelines VK_SUCCESS with no crash at all (their stand-in at once), and a new
#     pairing of a condemned vertex shader with another fragment shader VK_SUCCESS with no crash either
#   (steps 1-2 with VKBRIDGE_VS_STANDIN=1, the per-game switch; FH4's built-in preset row sets it on Mali-G925)
#   3 the switch off (the default, every other game): 0a9c1f16's path exactly: both FH4 creates fail -3, the 2nd ask of afbac fails
#     -3 and poisons the device (c40aa-again -4), 6 contained crashes, both FH4 fragment shaders condemned, nothing on the stuck
#     list, the plain pipeline -4 (the same results as the red run on 0a9c1f16)
#   4 the switch from a game's preset (VKBRIDGE_PRESET_FAKE_BUILTIN=<appid>@<host GPU>:VKBRIDGE_VS_STANDIN=1, the client's SteamAppId): step 1's
#     results; another app id on the same server: step 3's
# Prints "OK: ..." / "FAILED: ..." last.
cd "$(dirname "$0")"
out=${VKB_OUT:-$PWD/out}
data=${VKB_FH4_DATA:-$PWD/../tests/data/fh4-t140}
fails=0
sock=${XDG_RUNTIME_DIR:-/tmp}/vkbridge-vsstandin-$$.sock
work=$(mktemp -d)
trap 'rm -rf "$work"; rm -f "$sock"' EXIT
icd=${VKB_HOST_ICD:-/usr/share/vulkan/icd.d/radeon_icd.json}
VS_HASHES=c349de816690ed30,6db58382c6248c26 # afbac-vs.spv, c40aa-vs.spv (the player's h-afbac9374887776c / h-c40aa6547ed807de)
FS_HASHES="543cc16a53c8e6df b20d222a3e2d6a30" # afbac-fs.spv, c40aa-fs.spv
nrun=0
CLIENT_ENV=
# run <phase> [keep] [-- server env...]: a server of its own (a fresh cache unless keep), one client (CLIENT_ENV), the server gone
run() {
  local phase=$1 keep=
  shift
  [ "${1:-}" = keep ] && { keep=1; shift; }
  [ "${1:-}" = -- ] && shift
  rm -f "$sock"
  [ -n "$keep" ] || rm -rf "$work/c"
  : > "$work/server.log"
  env -u VKBRIDGE_VS_STANDIN -u SteamAppId -u SteamGameId VKBRIDGE_COMPILE_TIMEOUT_S=10 "$@" VKBRIDGE_TEST_CRASH_PIPELINE=vshash VKBRIDGE_TEST_CRASH_VS=$VS_HASHES VK_DRIVER_FILES=$icd VK_ICD_FILENAMES= \
    "$out/vkbridge-server" --socket "$sock" --log "$work/server.log" --cache-dir "$work/c" >/dev/null 2>&1 &
  srv=$!
  for _ in $(seq 50); do [ -S "$sock" ] && break; sleep 0.1; done
  env -u SteamAppId -u SteamGameId $CLIENT_ENV VKBRIDGE_SOCKET=$sock VK_DRIVER_FILES=$out/vkbridge_icd.json VK_ICD_FILENAMES= timeout 120 "$out/crash_contain_check" --fh4vs "$data" "$phase" >"$work/t.log" 2>&1
  sleep 0.3
  alive=0; kill -0 $srv 2>/dev/null && alive=1
  kill $srv 2>/dev/null; wait $srv 2>/dev/null
  nrun=$((nrun + 1))
  cp "$work/server.log" "$work/run-$nrun.log"; cp "$work/t.log" "$work/client-$nrun.log"
  L=$work/server.log
  fh4=$(grep '^RESULT fh4' "$work/t.log" | awk '{print $4}' | tr '\n' ' ')
  inn=$(grep '^RESULT innocent' "$work/t.log" | awk '{print $4}' | tr '\n' ' ')
  module=$(grep -m1 '^RESULT module' "$work/t.log" | awk '{print $3}')
  normal=$(grep -m1 '^RESULT normal' "$work/t.log" | awk '{print $3}')
  contained=$(grep -c 'CONTAINED driver crash' "$L")
  poisoned=$(grep -c 'device poisoned' "$L")
  strikes=$(grep -o '[0-9]* of 3 toward poisoning' "$L" | awk 'BEGIN {m = 0} $1 > m {m = $1} END {print m}')
  stuck=$(grep -c . "$work/c/stuck-pipelines.2" 2>/dev/null); stuck=${stuck:-0}
  stuck_keys=$(awk '{print $1}' "$work/c/stuck-pipelines.2" 2>/dev/null | sort -u | grep -c .)
  stuck_fh4=$(grep -c -E 'h-(afbac9374887776c|c40aa6547ed807de|c349de816690ed30|6db58382c6248c26)' "$work/c/stuck-pipelines.2" 2>/dev/null); stuck_fh4=${stuck_fh4:-0}
  fs_bad=0
  for h in $FS_HASHES; do grep -q "^h-$h" "$work/c/bad-stages" 2>/dev/null && fs_bad=$((fs_bad + 1)); done
  bad_lines=$(grep -c '^h-' "$work/c/bad-stages" 2>/dev/null); bad_lines=${bad_lines:-0}
  refused=$(grep -c 'vkCreateShaderModule failed' "$L")
}
step() { # step <n> <ok> <text>
  if [ "$2" = 1 ]; then echo "PASS step $1: $3"; else echo "FAIL step $1: $3"; fails=$((fails + 1)); fi
}
summary() { echo "fh4 [$fh4] innocents [$inn] module=$module normal=$normal contained=$contained poisoned=$poisoned max_strikes=$strikes stuck_lines=$stuck stuck_fh4_lines=$stuck_fh4 stuck_keys=$stuck_keys bad_stage_lines=$bad_lines fh4_fs_condemned=$fs_bad modules_refused=$refused alive=$alive"; }

# 1
run 1 -- VKBRIDGE_VS_STANDIN=1
ok=0
[ "$fh4" = "valid valid valid valid " ] && [ "$inn" = "real real " ] && [ "$module" = ok0 ] && [ "$normal" = real ] && [ "$poisoned" = 0 ] &&
  [ "$strikes" -le 2 ] && [ "$stuck" = "$stuck_fh4" ] && [ "$stuck_keys" = 2 ] && [ "$fs_bad" = 0 ] && [ "$alive" = 1 ] && ok=1
step 1 $ok "both FH4 vertex-shader crashers VK_SUCCESS (asked twice), innocents real and unmarked, not poisoned, <= 2 strikes ($(summary))"
[ $ok = 1 ] || { grep -E 'CONTAINED|retry after|fallback|toward poisoning|poisoned|stand-in|vertex' "$L" | cut -c1-260 | tail -40; }

# 2
run 2 keep -- VKBRIDGE_VS_STANDIN=1
ok=0
[ "$fh4" = "valid valid valid " ] && [ "$contained" = 0 ] && [ "$poisoned" = 0 ] && [ "$module" = ok0 ] && [ "$normal" = real ] && [ "$alive" = 1 ] && ok=1
step 2 $ok "the next start: both FH4 pipelines and a new pairing of a condemned vertex shader VK_SUCCESS with no crash ($(summary))"
[ $ok = 1 ] || { grep -E 'CONTAINED|retry after|fallback|toward poisoning|poisoned|stand-in|vertex' "$L" | cut -c1-260 | tail -30; }

# 3
base_ok() { # 0a9c1f16's results (the red run)
  [ "$fh4" = "failed-3 failed-3 failed-3 failed-4 " ] && [ "$inn" = "real real " ] && [ "$module" = ok0 ] && [ "$normal" = failed-4 ] &&
    [ "$poisoned" = 1 ] && [ "$contained" = 6 ] && [ "$strikes" = 3 ] && [ "$stuck" = 0 ] && [ "$fs_bad" = 2 ] && [ "$alive" = 1 ] &&
    ! grep -q 'stand-in vertex shader\|same pipeline as a crash already counted\|crashed the driver alone too' "$L"
}
run 1
ok=0; base_ok && ok=1
step 3 $ok "switch off (default): the old path exactly, as on 0a9c1f16 ($(summary))"

# 4
FAKE="VKBRIDGE_PRESET_FAKE_BUILTIN=1293831@RADV,llvmpipe:VKBRIDGE_VS_STANDIN=1" # tested on the host GPUs: applied
CLIENT_ENV="SteamAppId=1293831"
run 1 -- "$FAKE"
ok=0
[ "$fh4" = "valid valid valid valid " ] && [ "$inn" = "real real " ] && [ "$poisoned" = 0 ] && [ "$strikes" -le 2 ] && [ "$normal" = real ] && ok=1
s1="$(summary)"
CLIENT_ENV="SteamAppId=1293832"
run 1 -- "$FAKE"
base_ok || ok=0
CLIENT_ENV=
step 4 $ok "the switch from a game's preset: on for its app id ($s1), off for another app id ($(summary))"

if [ $fails = 0 ]; then echo "OK: vsstandin 4 of 4 steps"; else echo "FAILED: vsstandin $fails of 4 steps failed"; exit 1; fi
