#!/bin/bash
# LAZYLOAD (server_pcache.c lazy_load_on): a device hands the driver its program's saved pipeline cache at its first use,
# not at its start. Every process of a Steam game shares the game's file; on the S10+ with an 8 GB imitation (
# a G720 8 GB run, RE Village, a 340852 KB file) Wine's explorer.exe (Zink, no pipeline all session) and the game's DXVK
# device (no pipeline, destroyed after 17 s) each took all of it (~393 MB of server heap each) in the launch burst the app
# was killed in. A server of its own on the desktop driver, VKBRIDGE_PCACHE_LAZY_LOAD=1, every file mapped (MMAP=all):
#   1  run A makes 64 pipelines: saved to the program's file;
#   2  run B, as explorer.exe's Zink: one EXTERNALLY_SYNCHRONIZED app cache, no pipeline: nothing of the file is handed to
#      the driver (no 'read and handed' line, 'not handed to the driver at the start', '0 KB of saved cache handed' at its
#      end; the old server hands all of it at the start);
#   3  run C makes the same 64: the file is handed at the first pipeline ('handed to the driver at its first use'), all 64
#      found by the driver's creation feedback, and the end line counts the file's KB as handed;
#   4  run D, an app that makes one plain empty cache (seeded from the program's): handed at that cache ('for a cache the
#      app made');
#   5  with VKBRIDGE_PCACHE_LAZY_LOAD unset the start hands it as before ('read and handed to the driver') on a device with
#      plenty of RAM (VKBRIDGE_FAKE_MEMTOTAL_MB=15500, a 16 GB tablet: nothing changes there);
#   6  unset on a phone under 14 GB of RAM (11269 MB = a player's 12 GB Poco: RE Village's probe devices each copied the 164 MB
#      file into ~190 MB of server heap, 'device 47 gone (destroyed): the server's heap -191 MB'): the file is NOT
#      handed at the start (lazy by default there), the line names the rule;
#   7  VKBRIDGE_PCACHE_LAZY_LOAD=0 on that phone: handed at the start (the switch wins).
# Prints one line per step and "OK: ..." / "FAILED: ..." last.
cd "$(dirname "$0")"
out=${VKB_OUT:-$PWD/out}
srvbin=${VKB_SERVER_BIN:-$out/vkbridge-server}
work=$(mktemp -d)
sock=${XDG_RUNTIME_DIR:-/tmp}/vkbridge-pclazy-$$.sock
srv=
stop() { [ -n "$srv" ] && kill $srv 2>/dev/null; wait $srv 2>/dev/null; srv=; rm -f "$sock"; }
trap 'stop; [ -n "$KEEP" ] && echo "kept $work" || rm -rf "${work:?}"' EXIT
icd=${VKB_RADV_ICD:-/usr/share/vulkan/icd.d/radeon_icd.json}
[ -f "$icd" ] || { echo "OK: skipped (no desktop driver at $icd: the creation feedback needs one)"; exit 0; }
mkdir -p "$work/c"
start() { # $1 log, $2 LAZY_LOAD value ("" = unset), $3 MemTotal in MB to imitate (default 15500: plenty)
  log=$1
  env -u VKBRIDGE_FAKE_MISSING -u VKBRIDGE_HIDE_EXTS -u VKBRIDGE_MODE -u VKBRIDGE_MEM_STATS -u VKBRIDGE_PCACHE_LAZY_LOAD \
      ${2:+VKBRIDGE_PCACHE_LAZY_LOAD=$2} VKBRIDGE_FAKE_MEMTOTAL_MB=${3:-15500} VKBRIDGE_PROBE=0 VKBRIDGE_CACHE_FEEDBACK=1 VKBRIDGE_PCACHE_MMAP=all \
      VKBRIDGE_PCACHE_SAVE_S=2 VKBRIDGE_PCACHE_PARK_MIN_KB=0 \
      VK_DRIVER_FILES=$icd VK_ICD_FILENAMES= \
      "$srvbin" --socket "$sock" --log "$log" --cache-dir "$work/c" >/dev/null 2>&1 &
  srv=$!
  for _ in $(seq 100); do [ -S "$sock" ] && break; kill -0 $srv 2>/dev/null || break; sleep 0.1; done
}
export VK_DRIVER_FILES=$out/vkbridge_icd.json VK_ICD_FILENAMES=
unset SteamAppId SteamGameId VKBRIDGE_PCACHE_KEY VKBRIDGE_HIDE_EXTS VKBRIDGE_MAX_API VKBRIDGE_SYNC
run() { VKBRIDGE_SOCKET=$sock SteamAppId=4291 timeout 120 "$out/pcache_check" --api13 "$@" >>"$work/runs.log" 2>&1; local r=$?; sleep 1; return $r; }
mark() { wc -l <"$log"; }
since() { tail -n +$(($1 + 1)) "$log"; }
fails=0
step() { if [ "$1" = 0 ]; then echo "  ok   $2"; else echo "  FAIL $2"; fails=$((fails + 1)); fi; }
start "$work/server.log" 1
run --first 0 --count 64
grep -q "steam4291.vkpc this session: 0 listed at the start, 0 of them found, 64 new" "$log"
step $? "1 run A: 64 pipelines made and saved ($(ls -l "$work"/c/*steam4291.vkpc 2>/dev/null | awk '{print $5}') bytes)"
m=$(mark); run --first 0 --count 0 --app-caches 1 --ext-sync --hold 3
b=$(since $m)
! grep -q "read and handed to the driver" <<<"$b" && grep -q "not handed to the driver at the start" <<<"$b" &&
  grep -q "steam4291.vkpc .*; 0 KB of saved cache handed to the driver this session" <<<"$b" && ! grep -q "handed to the driver at its first use" <<<"$b"
step $? "2 run B (Zink-like, no pipeline): $(grep -o 'read and handed to the driver in [0-9.]* ms\|not handed to the driver at the start\|[0-9]* KB of saved cache handed[^;]*' <<<"$b" | paste -sd'|')"
m=$(mark); run --first 0 --count 64
c=$(since $m)
grep -q "steam4291.vkpc handed to the driver at its first use for a new pipeline" <<<"$c" &&
  grep -q "64 pipelines built, 64 of them found in the pipeline cache (the driver's creation feedback)" <<<"$c" &&
  grep -q "steam4291.vkpc .*; [1-9][0-9]* KB of saved cache handed to the driver this session" <<<"$c"
step $? "3 run C (64 pipelines): $(grep -o 'handed to the driver at its first use[^(]*\|[0-9]* pipelines built, [0-9]* of them found\|[0-9]* KB of saved cache handed[^;]*' <<<"$c" | paste -sd'|')"
m=$(mark); run --first 0 --count 0 --app-caches 1 --hold 1
grep -q "steam4291.vkpc handed to the driver at its first use for a cache the app made" <<<"$(since $m)"
step $? "4 run D (a plain empty app cache): $(since $m | grep -o 'handed to the driver at its first use [a-z ]*' | head -1)"
stop
start "$work/server2.log" ""
run --first 0 --count 0 --app-caches 1 --ext-sync --hold 1
grep -q "read and handed to the driver" "$log" && ! grep -q "not handed to the driver at the start" "$log"
step $? "5 switch unset: handed at the start as before"
stop
# 6 / 7  low-RAM default (a fresh no-pipeline run each, the program's file from run A)
start "$work/server6.log" "" 11269
run --first 0 --count 0 --app-caches 1 --ext-sync --hold 1
! grep -q "read and handed to the driver" "$log" && grep -q "not handed to the driver at the start" "$log" && grep -q "under 14 GB of RAM" "$log"
step $? "6 unset, 11269 MB RAM: $(grep -o 'read and handed to the driver in [0-9.]* ms\|not handed to the driver at the start[^;]*' "$log" | head -1)"
stop
start "$work/server7.log" 0 11269
run --first 0 --count 0 --app-caches 1 --ext-sync --hold 1
grep -q "read and handed to the driver" "$log" && ! grep -q "not handed to the driver at the start" "$log"
step $? "7 VKBRIDGE_PCACHE_LAZY_LOAD=0, 11269 MB RAM: handed at the start (the switch wins)"
stop
[ $fails = 0 ] && echo "OK: 7 steps" || { echo "FAILED: $fails of 7 steps"; exit 1; }
