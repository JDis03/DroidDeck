#!/bin/bash
# Query reads counted: one line per window (VKBRIDGE_QUERY_STATS seconds, default 10; 0 = off) at the client's default log level,
# and one at device end, saying how many vkGetQueryPoolResults calls the mirror answered, how many the client answered itself
# (the not-ready quiet window), how many went to the server (a round trip each), their rate a second, the time waited in them,
# and why each went (mirror off, not mirrored, WAIT, stuck, late probe, ...). A player's upload (Naruto Storm Connections,
# 30 fps flat, stutter clusters with cause=other) could not say whether query round trips held the render thread: the per-read
# WARN line stops after 20, and the 'waits over' lines are per thread, only above 1 % of a window, and do not say why.
# The server's count is checked against VKBRIDGE_TRACE's own 'trace: vkGetQueryPoolResults' lines (one per round trip).
#   1  mirror off (VKBRIDGE_QUERY_MIRROR=0), 1 s windows, default log level: >= 1 line (40 rounds take well under a second
#      here: the end line; a 600-round run gave 42 one-second lines, 2026-11-17); the server counts add up to the
#      trace's round trips exactly; every one has a reason and the reasons add up; the rate is count / window; waited ms > 0
#   2  mirror on (default), 1 s windows: the mirror answered > 0; server counts = the trace's round trips; reasons add up
#   3  VKBRIDGE_QUERY_STATS=0: no line (and the run did make round trips)
#   4  the default window (10 s) on a short run: one end line ('device end', or 'process end' when the app exits without
#      vkDestroyDevice, as querypoll_check and many games do), its window under 10 s; all counts = the trace's
# querypoll_check runs 40 rounds (~3 s; 600 rounds with the mirror off made 1.3 M traced round trips, ~870 MB of logs). Its own
# exit code is not judged: on lavapipe its concurrent-read checks fail by themselves (querypoll_test step 0); its RESULT line must be there.
# One line per step, "OK: ..." / "FAILED: ..." last.
cd "$(dirname "$0")"
out=${VKB_OUT:-$PWD/out}
icd=${VKB_CLIENT_ICD:-$out/vkbridge_icd.json}
# logs on TMPDIR (never /run/user: tmpfs = RAM, it also holds the session sockets), the socket in XDG_RUNTIME_DIR (path length)
work=$(mktemp -d "${TMPDIR:-/tmp}/vkb-qs.XXXX")
sockdir=$(mktemp -d "${XDG_RUNTIME_DIR:-/tmp}/vkb-qss.XXXX")
sock=$sockdir/s.sock
srv=
fails=0
stop() { [ -n "$srv" ] && kill $srv 2>/dev/null && wait $srv 2>/dev/null; srv=; }
trap 'stop; rm -rf "$sockdir"; [ -n "${VKB_KEEP:-}" ] && echo "kept $work" || rm -rf "$work"' EXIT
mkdir -p "$work/c"
run() {
  local name=$1; shift
  rm -f "$sock"
  env -u VKBRIDGE_FAKE_MISSING -u VKBRIDGE_HIDE_EXTS -u VKBRIDGE_MODE -u VKBRIDGE_LOG_LEVEL -u VKBRIDGE_QUERY_STATS VKBRIDGE_PROBE_BUDGET_S=0 \
      VK_DRIVER_FILES=${VKB_HOST_ICD:-/usr/share/vulkan/icd.d/radeon_icd.json} VK_ICD_FILENAMES= \
      "$out/vkbridge-server" --socket "$sock" --log "$work/$name.server.log" --cache-dir "$work/c" >/dev/null 2>&1 &
  srv=$!
  for _ in $(seq 300); do [ -S "$sock" ] && break; sleep 0.05; done
  env -u VKBRIDGE_LOG_LEVEL -u VKBRIDGE_QUERY_STATS -u VKBRIDGE_QUERY_MIRROR "$@" VKBRIDGE_TRACE=1 VKBRIDGE_SOCKET="$sock" \
      VK_DRIVER_FILES="$icd" VK_ICD_FILENAMES= VKBRIDGE_CLIENT_LOG="$work/$name.client.log" \
      timeout 120 "$out/querypoll_check" ${rounds:-40} ${rate:-400000} >"$work/$name.out" 2>&1
  res=$?
  stop
  log=$work/$name.client.log
  trips=$(grep -c "trace: vkGetQueryPoolResults$" "$log" 2>/dev/null); trips=${trips:-0}
  nlines=$(grep -c "query reads over " "$log" 2>/dev/null); nlines=${nlines:-0}
  # sums over every line: server count, mirror count, reasons, and each line's rate check (rate = server / window, 2 % or 0.1)
  read -r srvsum mirsum whysum ratebad waitsum endn endsecs <<<"$(grep "query reads over " "$log" 2>/dev/null | awk '
    { s = ""; for (i = 1; i <= NF; i++) s = s " " $i
      if (match(s, /over [0-9.]+s/)) secs = substr(s, RSTART + 5, RLENGTH - 6) + 0
      if (match(s, /to the server [0-9]+/)) n = substr(s, RSTART + 14, RLENGTH - 14) + 0; else n = -1
      if (match(s, /from the mirror [0-9]+/)) m = substr(s, RSTART + 16, RLENGTH - 16) + 0; else m = 0
      if (match(s, /= [0-9.]+ a second/)) r = substr(s, RSTART + 2, RLENGTH - 11) + 0; else r = -1
      if (match(s, /waiting [0-9.]+ ms/)) w = substr(s, RSTART + 8, RLENGTH - 11) + 0; else w = 0
      why = 0
      if (match(s, /why: [^)]*/)) { t = substr(s, RSTART + 5, RLENGTH - 5); k = split(t, a, ", ")
        for (j = 1; j <= k; j++) { c = a[j]; sub(/.* /, "", c); why += c + 0 } }
      S += n; M += m; W += why; WT += w
      if (n > 0 && secs > 0) { e = n / secs; d = r - e; if (d < 0) d = -d; if (d > 0.02 * e && d > 0.1) RB++ }
      if (n > 0 && r < 0) RB++
      if (s ~ /device end|process end/) { EN++; ES = secs }
    }
    END { printf "%d %d %d %d %.3f %d %s\n", S, M, W, RB + 0, WT, EN + 0, ES + 0 }')"
}
step() { if [ "$1" = 0 ]; then echo "ok   $2"; else echo "FAIL $2"; fails=$((fails+1)); fi; }
show() { grep -m4 "query reads over " "$work/$1.client.log" | cut -c1-300; grep -E "^(FAIL|RESULT)" "$work/$1.out" | cut -c1-200; }

run off VKBRIDGE_QUERY_MIRROR=0 VKBRIDGE_QUERY_STATS=1
[ -n "$(grep '^RESULT:' "$work/off.out")" ] && [ "$nlines" -ge 1 ] && [ "$trips" -gt 0 ] && [ "$srvsum" = "$trips" ] && [ "$whysum" = "$srvsum" ] && [ "$ratebad" = 0 ] \
  && awk -v w="$waitsum" 'BEGIN {exit !(w > 0)}'; st=$?
step $st "1 mirror off, 1 s windows: $nlines line(s), server ${srvsum:-?} = trace ${trips} round trips, reasons ${whysum:-?}, rate mismatches ${ratebad:-?}, waited ${waitsum:-?} ms"
[ $st = 0 ] || show off

run on VKBRIDGE_QUERY_STATS=1
[ -n "$(grep '^RESULT:' "$work/on.out")" ] && [ "$nlines" -ge 1 ] && [ "${mirsum:-0}" -gt 0 ] && [ "$srvsum" = "$trips" ] && [ "$whysum" = "$srvsum" ] && [ "$ratebad" = 0 ]; st=$?
step $st "2 mirror on, 1 s windows: $nlines line(s), mirror ${mirsum:-?}, server ${srvsum:-?} = trace ${trips} round trips, reasons ${whysum:-?}"
[ $st = 0 ] || show on

run zero VKBRIDGE_QUERY_MIRROR=0 VKBRIDGE_QUERY_STATS=0
[ "$nlines" = 0 ] && [ "$trips" -gt 0 ]; st=$?
step $st "3 VKBRIDGE_QUERY_STATS=0: $nlines line(s) (must be 0) with $trips round trips"
[ $st = 0 ] || show zero

rounds=${short_rounds:-10} run def VKBRIDGE_QUERY_MIRROR=0
[ "$nlines" -ge 1 ] && [ "$endn" = 1 ] && [ "$trips" -gt 0 ] && [ "$srvsum" = "$trips" ] && awk -v s="$endsecs" 'BEGIN {exit !(s >= 0 && s < 10)}'; st=$?
step $st "4 default window on a short run: $nlines line(s), device-end ${endn:-?} over ${endsecs:-?} s, server ${srvsum:-?} = trace ${trips}"
[ $st = 0 ] || show def

if [ $fails = 0 ]; then echo "OK: query reads counted per window and at device end (mirror, client, server with rate, wait and reasons), = the trace's round trips"
else echo "FAILED: $fails step(s)"; exit 1; fi
