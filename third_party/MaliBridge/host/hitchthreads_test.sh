#!/bin/bash
# What a long frame's threads did (client/hitch.c's sampler, server/server_hitch.c's 'hitch threads:' line), so a hitch the
# bridge did not cause (cause=other/outside: a player's Naruto Storm Connections had 19 frames over 100 ms, mostly
# cause=other, 11-17) names its thread and whether it was busy on a core, asleep, or waiting for the disk. Each run a server
# of its own, tests/hitch_check --thread-name GameThread (as Wine names a game's threads), VKBRIDGE_HITCH_MS=100:
#   1  "spin": GameThread busy 400 ms in one frame: that frame's 'hitch threads:' line names GameThread first, ran >= 150 ms;
#   2  "sleep": GameThread asleep 400 ms: its line has GameThread ran < 40 ms, asleep in most samples;
#   3  "fault": GameThread reading a file just dropped from the page cache for 400 ms: the line counts >= 20 major page
#      faults, GameThread's among them;
#   3b the fault frame's line counts the process's storage reads (>= 1 MB), the spin frame's under 1 MB;
#   4  no slow frame: no 'hitch threads:' line; 5 VKBRIDGE_HITCH_MS=0: none either (nothing sampled).
# Prints one line per step and "OK: ..." / "FAILED: ..." last.
cd "$(dirname "$0")"
out=${VKB_OUT:-$PWD/out}
icd=${VKB_CLIENT_ICD:-$out/vkbridge_icd.json}
work=$(mktemp -d)
sock=${XDG_RUNTIME_DIR:-/tmp}/vkbridge-hthr-$$.sock
srv=
fails=0
stop() { [ -n "$srv" ] && kill $srv 2>/dev/null && wait $srv 2>/dev/null; srv=; }
trap 'stop; [ -n "${VKB_KEEP:-}" ] && echo "kept $work" || rm -rf "$work"; rm -f "$sock"' EXIT
start() { # start <name> [env...]
  local name=$1; shift
  stop
  rm -f "$sock"
  mkdir -p "$work/c"
  slog=$work/$name.server.log
  env -u VKBRIDGE_FAKE_MISSING -u VKBRIDGE_HIDE_EXTS -u VKBRIDGE_ERRATA -u VKBRIDGE_ERRATA_IMITATE -u VKBRIDGE_MODE \
      -u VKBRIDGE_HITCH_MS -u VKBRIDGE_HANG_DETECT VKBRIDGE_PROBE_BUDGET_S=0 "$@" \
      VK_DRIVER_FILES=${VKB_HOST_ICD:-/usr/share/vulkan/icd.d/radeon_icd.json} VK_ICD_FILENAMES= \
      "$out/vkbridge-server" --socket "$sock" --log "$slog" --cache-dir "$work/c" >/dev/null 2>&1 &
  srv=$!
  for _ in $(seq 300); do [ -S "$sock" ] && break; kill -0 $srv 2>/dev/null || break; sleep 0.05; done
}
run() { # run <name> [env...] -- <hitch_check args>
  local name=$1; shift
  local e=()
  while [ "$1" != -- ]; do e+=("$1"); shift; done
  shift
  timeout 120 env -u VKBRIDGE_HITCH_MS "${e[@]}" VKBRIDGE_SOCKET="$sock" VK_DRIVER_FILES="$icd" VK_ICD_FILENAMES= \
    VKBRIDGE_CLIENT_LOG="$work/$name.client.log" "$out/hitch_check" "$@" >"$work/$name.out" 2>&1
  res=$?
  for _ in $(seq 100); do grep -q "client process [0-9]* gone" "$slog" && break; sleep 0.05; done
}
step() { if [ "$1" = 0 ]; then echo "ok   $2"; else echo "FAIL $2"; fails=$((fails+1)); fi; }
frame_of() { grep -o "^action $2 frame [0-9]*" "$work/$1.out" | awk '{print $4}'; }
tline() { grep -m1 -o "hitch threads: frame=$1 .*" "$slog"; } # the frame's line
show() { sed 's/^/     /' "$work/$1.out" | tail -4; grep -h "hitch" "$slog" | sed 's/^/     /' | tail -8; }
# first <line>: the first thread named on it ("name tid N ran X ms ...")
ran_of() { echo "$1" | grep -o "$2 tid [0-9]* ran [0-9]* ms" | head -1 | awk '{print $5}'; }

# 1-3 one run, three slow frames
start s VKBRIDGE_HITCH_MS=100
run s -- --thread-name GameThread --ms 400 spin sleep fault
fs=$(frame_of s spin); fz=$(frame_of s sleep); ff=$(frame_of s fault)
ls_=$(tline "$fs"); lz=$(tline "$fz"); lf=$(tline "$ff")
r=$(ran_of "$ls_" GameThread)
[ $res = 0 ] && [ -n "$ls_" ] && echo "$ls_" | grep -q "threads: GameThread tid" && [ "${r:-0}" -ge 150 ]
s=$?; step $s "1 spin 400 ms: ${ls_:-no 'hitch threads' line for frame $fs}"; [ $s = 0 ] || show s
r=$(ran_of "$lz" GameThread)
asleep=$(echo "$lz" | grep -o "GameThread tid [0-9]* ran [0-9]* ms[^;]*" | grep -o 'asleep [0-9]*/[0-9]*' | head -1)
[ -n "$lz" ] && [ "${r:-999}" -lt 40 ] && [ -n "$asleep" ] && awk -v a="${asleep#asleep }" 'BEGIN { split(a, x, "/"); exit !(x[1] * 2 > x[2]) }'
s=$?; step $s "2 sleep 400 ms: ${lz:-no 'hitch threads' line for frame $fz}"; [ $s = 0 ] || show s
mf=$(echo "$lf" | grep -o 'major faults [0-9]*' | head -1 | awk '{print $3}')
[ -n "$lf" ] && [ "${mf:-0}" -ge 20 ] && echo "$lf" | grep -qE "GameThread tid [0-9]* ran [0-9]* ms[^;]* majflt [1-9]"
s=$?; step $s "3 fault 400 ms: ${lf:-no 'hitch threads' line for frame $ff}"; [ $s = 0 ] || show s
# 3b storage reads (a player's Naruto hitches: the main thread with 19252 major faults and 4 GB free; file pages read from
#    storage, or pages coming back from swap?): the line says what the PROCESS read from storage over the sampled time
#    (/proc/self/io read_bytes): the fault frame >= 1 MB (64 MB file, a page every 28 KB), the spin frame under 1 MB
kf=$(echo "$lf" | grep -o 'process storage reads [0-9]* KB' | awk '{print $4}'); ks=$(echo "$ls_" | grep -o 'process storage reads [0-9]* KB' | awk '{print $4}')
[ -n "$kf" ] && [ "$kf" -ge 1024 ] && [ -n "$ks" ] && [ "$ks" -lt 1024 ]
s=$?; step $s "3b storage reads: fault frame ${kf:-?} KB (want >= 1024), spin frame ${ks:-?} KB (want < 1024)"; [ $s = 0 ] || show s

# 4 no slow frame
start q VKBRIDGE_HITCH_MS=100
run q -- --thread-name GameThread
[ $res = 0 ] && ! grep -q 'hitch threads:' "$slog"
s=$?; step $s "4 no slow frame: $(grep -c 'hitch threads:' "$slog") 'hitch threads' lines"; [ $s = 0 ] || show q

# 5 off
start o VKBRIDGE_HITCH_MS=0
run o -- --thread-name GameThread --ms 400 spin
[ $res = 0 ] && ! grep -q 'hitch threads:' "$slog"
s=$?; step $s "5 VKBRIDGE_HITCH_MS=0: $(grep -c 'hitch threads:' "$slog") 'hitch threads' lines"; [ $s = 0 ] || show o

# 6 a process that stops presenting (11-21: vkb-hitchsamp at 15-20 % of a core in every top -H sample on a Mali-G925 tablet):
#   after its one capped window (TS_LONGEST_NS, 10 s) the sampler waits for the next present instead of sampling every
#   SAMPLE_MS again: 14 s without a present (64 idle threads), the sampler's CPU over the last 3 s under 5 ms, one
#   'hitch threads:' line for that frame
start i VKBRIDGE_HITCH_MS=100
run i -- --thread-name GameThread --idle-after 14000
ims=$(grep -o 'IDLE sampler ran [-0-9.]* ms' "$work/i.out" | awk '{print $4}')
fl=$(grep -c 'hitch threads:' "$slog")
[ $res = 0 ] && [ -n "$ims" ] && awk -v v="$ims" 'BEGIN { exit !(v >= 0 && v < 5) }' && [ "$fl" -le 1 ]
s=$?; step $s "6 no present for 14 s: sampler ran ${ims:-?} ms in the last 3 s (want < 5), $fl 'hitch threads' lines (want <= 1)"; [ $s = 0 ] || show i

# 7 nonstop long frames (a save load: every frame long for 20 s, a game's 64 threads; the sampler took 21 % of a core): the
#   server says 64 lines and then 'the rest not'; the client must stop sampling once it has sent that many windows, so over the
#   last 3 s of 14 s of 90 ms frames (the budget is spent at about 6 s) the sampler runs under 5 ms; the server's lines are the same
start n VKBRIDGE_HITCH_MS=40
run n -- --thread-name GameThread --nonstop 14000
nms=$(grep -o 'NONSTOP sampler ran [-0-9.]* ms' "$work/n.out" | awk '{print $4}')
nl=$(grep -c 'hitch threads: frame=' "$slog"); nr=$(grep -c 'hitch threads: 64 lines said; the rest not' "$slog")
[ $res = 0 ] && [ -n "$nms" ] && awk -v v="$nms" 'BEGIN { exit !(v >= 0 && v < 5) }' && [ "$nl" = 64 ] && [ "$nr" = 1 ]
s=$?; step $s "7 nonstop long frames: sampler ran ${nms:-?} ms in the last 3 s (want < 5), $nl lines + $nr 'the rest not' (want 64 + 1)  [$(grep -o 'NONSTOP.*' "$work/n.out")]"; [ $s = 0 ] || show n

if [ $fails = 0 ]; then echo "OK: a long frame's threads named (busy, asleep, waiting for the disk)"
else echo "FAILED: $fails step(s)"; exit 1; fi
