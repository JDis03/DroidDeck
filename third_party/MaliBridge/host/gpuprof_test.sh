#!/bin/bash
# The GPU profiler's dispatch spans (server_gpuprof.c, VKBRIDGE_GPU_PROF). Consecutive dispatches shared one span, so
# under =2 the costliest span named its first pipeline only, whatever the others in it cost (idea seen in a fork of
# K11MCH1's, no PR: a span per dispatch; built here as a span per compute pipeline, so a run of one pipeline's
# dispatches stays one stamp and command buffers with hundreds of dispatches keep within the 512 stamps they get).
# tests/gpuprof_check.c against a server of its own per step:
#   1  =2, "runs" (A: 1 dispatch x 16384 workgroups; B: 600 dispatches x 1; a copy): two dispatch spans, one naming
#      16384 workgroups in 1 dispatch, one 600 in 600; the copy's span is in the report; nothing cut short;
#   2  =1, the same: one dispatch span (pipelines not told apart, as before), the copy's span in the report;
#   3  =2, "alternate" (A and B every dispatch, 600): every dispatch its own span, 601 stamps, nothing cut short (cut at
#      512 stamps until 11-22; cutting is step 6);
#   4  off: no profiler line at all.
#   5  =2, "passes" (700 empty render passes, then A's 16384 workgroups, then the copy: 1400+ stamps in one command buffer,
# The Witcher 3's shape on a Mali-G925 tablet, 11-22): every primary begun is ended, the pass line counts 700 a run,
#      the dispatch and the copy are in the report, nothing is cut short, the header names the most stamps in one buffer.
#      Red before the change: a command buffer past 512 stamps inside its passes was never ended nor read (the whole
#      buffer missing from the report, not counted as cut short).
#   6  =1, "passes" with GPUPROF_PASSES=5000 (10000+ stamps, past the most a buffer gets): read up to there, the
#      header says it was cut short, every primary begun is ended.
# Fails before the change: step 1 one dispatch span, B not named.
# Prints one line per step and "OK: ..." / "FAILED: ..." last.
cd "$(dirname "$0")"
out=${VKB_OUT:-$PWD/out}
work=$(mktemp -d)
sock=${XDG_RUNTIME_DIR:-/tmp}/vkbridge-gpuprof-$$.sock
srv=
log=
stop() { [ -n "$srv" ] && kill $srv 2>/dev/null && wait $srv 2>/dev/null; srv=; }
trap 'stop; rm -f "$sock"; [ -n "$KEEP" ] && echo "kept $work" || rm -rf "$work"' EXIT
start() { # start <name> [env...]
  local d=$work/$1
  shift
  stop
  rm -f "$sock"
  mkdir -p "$d/c"
  log=$d/server.log
  env -u VKBRIDGE_FAKE_MISSING -u VKBRIDGE_HIDE_EXTS -u VKBRIDGE_MODE -u VKBRIDGE_GPU_PROF "$@" \
      VK_DRIVER_FILES=${VKB_HOST_ICD:-/usr/share/vulkan/icd.d/radeon_icd.json} VK_ICD_FILENAMES= \
      "$out/vkbridge-server" --socket "$sock" --log "$log" --cache-dir "$d/c" >/dev/null 2>&1 &
  srv=$!
  for _ in $(seq 100); do [ -S "$sock" ] && break; kill -0 $srv 2>/dev/null || break; sleep 0.1; done
}
export VKBRIDGE_SOCKET=$sock VK_DRIVER_FILES=$out/vkbridge_icd.json VK_ICD_FILENAMES=
unset VKBRIDGE_HIDE_EXTS VKBRIDGE_MAX_API VKBRIDGE_SYNC
fails=0 steps=0
step() { steps=$((steps+1)); if [ "$1" = 0 ]; then echo "  ok   $2"; else echo "  FAIL $2"; fails=$((fails+1)); fi; }
run() { timeout 120 "$out/gpuprof_check" "$1" >"$work/client-$2.out" 2>&1 && grep -q '^OK:' "$work/client-$2.out"; }
# the first report only (later ones may hold the Begin after the loop alone)
report() { awk '/gpu prof [0-9.]+s:/{n++} n==1' "$log" | grep -v 'optimal-tiling'; }

# 1
start prof2 VKBRIDGE_GPU_PROF=2
run runs 1; rc=$?
r=$(report)
nd=$(grep -c 'between passes, dispatches' <<<"$r")
a=$(grep -c 'worst .*: pipeline .* 1 draws/dispatches 16384 prims/workgroups' <<<"$r")
b=$(grep -c 'worst .*: pipeline .* 600 draws/dispatches 600 prims/workgroups' <<<"$r")
cp=$(grep -c 'between passes, buffer copies/fills' <<<"$r")
cut=$(grep -c 'cut short' <<<"$r")
[ $rc = 0 ] && [ "$nd" = 2 ] && [ "$a" = 1 ] && [ "$b" = 1 ] && [ "$cp" = 1 ] && [ "$cut" = 0 ]
step $? "=2 runs: dispatch spans $nd (want 2), A named $a, B's 600 as one $b, copy seen $cp, cut short $cut"

# 2
start prof1 VKBRIDGE_GPU_PROF=1
run runs 2; rc=$?
r=$(report)
nd=$(grep -c 'between passes, dispatches' <<<"$r")
cp=$(grep -c 'between passes, buffer copies/fills' <<<"$r")
[ $rc = 0 ] && [ "$nd" = 1 ] && [ "$cp" = 1 ]
step $? "=1 runs: dispatch spans $nd (want 1, as before), copy seen $cp"

# 3 (601 stamps: cut short at 512 until 11-22, within the pools now; cutting is step 6)
start alt VKBRIDGE_GPU_PROF=2
run alternate 3; rc=$?
r=$(report)
cut=$(grep -c 'cut short' <<<"$r")
nd=$(grep -c 'between passes, dispatches' <<<"$r")
most=$(grep -o 'most stamps in one command buffer [0-9]*' <<<"$r" | grep -o '[0-9]*$')
[ $rc = 0 ] && [ "$cut" = 0 ] && [ "$nd" = 2 ] && [ "${most:-0}" -ge 601 ]
step $? "=2 alternate: cut short $cut (want 0), dispatch span shapes $nd (want 2), most stamps ${most:-none} (want >= 601)"

# 4
start off
GPUPROF_S=1 run runs 4; rc=$?
lines=$(grep -c 'gpu prof' "$log")
[ $rc = 0 ] && [ "$lines" = 0 ]
step $? "off: profiler lines $lines"

# 5
start passes VKBRIDGE_GPU_PROF=2
run passes 5; rc=$?
r=$(report)
beg=$(grep -o '[0-9]* primary begun, [0-9]* ended' <<<"$r" | head -1)
b1=${beg%% primary*}; e1=${beg##*begun, }; e1=${e1%% ended}
px=$(grep -o 'pass 16x16 c[0-9].* x[0-9]*:' <<<"$r" | grep -o ' x[0-9]*:' | tr -dc 0-9)
nd=$(grep -c 'between passes, dispatches' <<<"$r")
a=$(grep -c 'worst .*: pipeline .* 1 draws/dispatches 16384 prims/workgroups' <<<"$r")
cp=$(grep -c 'between passes, buffer copies/fills' <<<"$r")
cut=$(grep -c 'cut short' <<<"$r")
most=$(grep -o 'most stamps in one command buffer [0-9]*' <<<"$r" | grep -o '[0-9]*$')
read_n=$(grep -o 'in [0-9]* command buffers' <<<"$r" | head -1 | tr -dc 0-9)
# every read buffer but the client's last (empty) one holds 700 passes
[ $rc = 0 ] && [ -n "$b1" ] && [ "$b1" = "$e1" ] && [ -n "$px" ] && [ -n "$read_n" ] && [ "$read_n" -gt 1 ] && [ $((px % 700)) = 0 ] &&
  [ $((px / 700)) -ge $((read_n - 1)) ] &&
  [ "$nd" = 1 ] && [ "$a" = 1 ] && [ "$cp" = 1 ] && [ "$cut" = 0 ] && [ "${most:-0}" -ge 1400 ]
step $? "=2 passes: begun/ended '${beg:-none}', pass x${px:-none} for ${read_n:-0} buffers read (want 700 each but the last, empty one), dispatch spans $nd, A named $a, copy seen $cp, cut short $cut, most stamps ${most:-none}"

# 6
start passes6 VKBRIDGE_GPU_PROF=1
GPUPROF_PASSES=5000 run passes 6; rc=$?
r=$(report)
beg=$(grep -o '[0-9]* primary begun, [0-9]* ended' <<<"$r" | head -1)
b1=${beg%% primary*}; e1=${beg##*begun, }; e1=${e1%% ended}
cut=$(grep -o '[0-9]* cut short' <<<"$r" | head -1)
px=$(grep -o 'pass 16x16 c[0-9].* x[0-9]*:' <<<"$r" | grep -o ' x[0-9]*:' | tr -dc 0-9)
[ $rc = 0 ] && [ -n "$b1" ] && [ "$b1" = "$e1" ] && [ "${cut%% *}" -gt 0 ] 2>/dev/null && [ "${px:-0}" -gt 0 ]
step $? "=1 passes x5000: begun/ended '${beg:-none}', header '${cut:-nothing cut short}', passes read x${px:-none}"

stop
[ $fails = 0 ] && echo "OK: $steps steps" || echo "FAILED: $fails of $steps steps"
[ $fails = 0 ]
