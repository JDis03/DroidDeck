#!/bin/bash
# The self-arming GPU profile (server_gpuprof.c "auto", armed from server_perf.c's windows; VKBRIDGE_GPU_PROF_AUTO=0 turns
# it off). A player's upload of a slow GPU-bound scene says which render pass costs the GPU without an env file: after two
# windows in a row of one process under 12 fps with verdict GPU and gpu_busy >= 90 (or GPU-or-latency where gpu_busy is
# unreadable), the profiler's command hooks are written into that process's devices' dispatch tables for a while
# (VKBRIDGE_TEST_GPROF_AUTO_S here, 10 s in play), one summary is logged, and the hooks are taken out again.
# Windows shortened (VKBRIDGE_TEST_PERF_PERIODS=0.5,2); the GPU's busy file is a fake (VKBRIDGE_GPU_SYSFS_ROOT); the client is
# hitch_check --passes (each frame one render pass clearing 2048x2048 and four clearing 16x16, re-recorded every frame).
# VKBRIDGE_TEST_GPROF_DTSUM=1: at device end the server logs a fingerprint of the device's dispatch table (each pointer as
# its object's file name + offset, so it is the same across runs whatever the address layout).
#   1  slow (~10 fps, gpu_busy 97): exactly one arm line naming verdict GPU, exactly one summary whose costliest pass is the
#      2048x2048 one, one disarm line saying the table was restored;
#   2  fast (~60 fps, gpu_busy 97): no arm;
#   3  VKBRIDGE_GPU_PROF_AUTO=0, slow: no arm, the switch's line;
#   4  never armed = the same dispatch table: the fingerprints of steps 1 (armed, then disarmed), 2 and 3 are equal, and the
#      one taken while armed differs (the fingerprint sees the hooks);
#   5  gpu_busy unreadable, the present's driver wait held 90 ms (~9 fps): armed with verdict GPU-or-latency;
#   6  slow for 24 s with 1-s arms and no wait between them (VKBRIDGE_TEST_GPROF_AUTO_COOL_S=0): 3 arms and no more (the
#      line saying so), 3 summaries, the 2nd and 3rd saying the same scene as before (shapes not repeated).
#   8  VKBRIDGE_TEST_GPROF_AUTO_FPS=1000 (test knob): a fast (~60 fps) GPU-bound process arms; the threshold is logged.
# Fails before the change: step 1 (no auto profile exists).
# Prints one line per step and "OK: ..." / "FAILED: ..." last.
cd "$(dirname "$0")"
out=${VKB_OUT:-$PWD/out}
icd=${VKB_CLIENT_ICD:-$out/vkbridge_icd.json}
work=$(mktemp -d)
sock=${XDG_RUNTIME_DIR:-/tmp}/vkbridge-autoprof-$$.sock
srv=
fails=0 steps=0
stop() { [ -n "$srv" ] && kill $srv 2>/dev/null && wait $srv 2>/dev/null; srv=; }
trap 'stop; rm -f "$sock"; [ -n "$KEEP" ] && echo "kept $work" || rm -rf "$work"' EXIT
root=$work/root
mkdir -p "$root/sys/kernel/gpu" "$work/nogpu"
echo "97 %" >"$root/sys/kernel/gpu/gpu_busy"; echo 850000000 >"$root/sys/kernel/gpu/gpu_clock"
# two CPU clusters at their maximum (no THERMAL verdict from a capped cluster)
ncpu=$(nproc --all); half=$((ncpu / 2)); [ $half -ge 1 ] || half=1
cpu=$work/cpufreq
mkdir -p "$cpu/policy0" "$cpu/policy$half"
echo "$(seq -s ' ' 0 $((half - 1)))" >"$cpu/policy0/related_cpus"
echo "$(seq -s ' ' $half $((ncpu - 1)))" >"$cpu/policy$half/related_cpus"
for p in policy0 policy$half; do
  echo 2000000 >"$cpu/$p/scaling_cur_freq"; echo 2000000 >"$cpu/$p/scaling_max_freq"; echo 2000000 >"$cpu/$p/cpuinfo_max_freq"
done
start() { # start <name> [env...]
  local name=$1; shift
  stop
  rm -f "$sock"
  sess=$work/$name
  mkdir -p "$sess" "$sess/c"
  slog=$sess/vkbridge-server.log
  env -u VKBRIDGE_FAKE_MISSING -u VKBRIDGE_HIDE_EXTS -u VKBRIDGE_ERRATA -u VKBRIDGE_ERRATA_IMITATE -u VKBRIDGE_MODE -u VKBRIDGE_PERF_DIAG \
      -u VKBRIDGE_GPU_PROF -u VKBRIDGE_GPU_PROF_AUTO -u VKBRIDGE_HITCH_MS -u VKBRIDGE_HANG_DETECT \
      VKBRIDGE_PROBE_BUDGET_S=0 VKBRIDGE_TEST_PERF_PERIODS=0.5,2 VKBRIDGE_GPU_SYSFS_ROOT="$root" VKBRIDGE_CPUFREQ_DIR="$cpu" \
      VKBRIDGE_TEST_GPROF_AUTO_S=3 VKBRIDGE_TEST_GPROF_DTSUM=1 "$@" \
      VK_DRIVER_FILES=${VKB_HOST_ICD:-/usr/share/vulkan/icd.d/lvp_icd.json} VK_ICD_FILENAMES= \
      "$out/vkbridge-server" --socket "$sock" --log "$slog" --cache-dir "$sess/c" >/dev/null 2>&1 &
  srv=$!
  for _ in $(seq 300); do [ -S "$sock" ] && break; kill -0 $srv 2>/dev/null || break; sleep 0.05; done
}
run() { # run <hitch_check args>: $res its exit status
  timeout 120 env -u VKBRIDGE_HITCH_MS VKBRIDGE_SOCKET="$sock" VK_DRIVER_FILES="$icd" VK_ICD_FILENAMES= \
    VKBRIDGE_CLIENT_LOG="$sess/vkbridge-client.log" VKBRIDGE_LOG_LEVEL=2 "$out/hitch_check" "$@" >"$sess/client.out" 2>&1
  res=$?
}
gone() { for _ in $(seq 100); do grep -q "client process [0-9]* gone" "$slog" && return; sleep 0.05; done; sleep 0.3; }
step() { steps=$((steps+1)); if [ "$1" = 0 ]; then echo "ok   $2"; else echo "FAIL $2"; fails=$((fails+1)); fi; }
perf() { grep -o "perf: pid=[0-9]* comm=hitch_check .*" "$slog"; }
verdicts() { perf | grep -o ' verdict=[^ ]* ' | sort | uniq -c | awk '{printf "%s ", $2 ":" $1}'; }
fps() { perf | grep -o ' fps=[0-9.]*' | cut -d= -f2 | tr '\n' ' '; }
dtsum() { grep -o 'gprof dt sum 0x[0-9a-f]*' "$slog" | tail -1 | awk '{print $4}'; }
dump() { grep -E 'gpu prof auto|gprof|GPU profiler' "$slog" | cut -c1-300 | sed 's/^/     /' | head -24; tail -2 "$sess/client.out" | sed 's/^/     /'; }

# 1 slow and GPU-bound: one arm, one summary naming the 2048x2048 pass, one disarm
start slow
run --steady 16000 --slow-first 16000 --passes
gone; stop
arms=$(grep -c 'gpu prof auto #[0-9]*: armed' "$slog")
sums=$(grep -c 'gpu prof auto #[0-9]*: summary' "$slog")
first=$(awk '/gpu prof auto #1: summary/{on=1; next} on && / pass [0-9]+x[0-9]+ /{print; exit}' "$slog")
top=$(grep -o ' pass [0-9]*x[0-9]* ' <<<"$first" | tr -d ' ')
share=$(grep -o '[0-9.]*% pass' <<<"$first" | cut -d% -f1)
dis=$(grep -c 'gpu prof auto #1: disarmed .*dispatch table restored' "$slog")
why=$(grep -c 'gpu prof auto #1: armed .*verdict=GPU gpu_busy=97' "$slog")
s1=$(dtsum)
sa=$(grep -o 'gprof dt sum armed 0x[0-9a-f]*' "$slog" | head -1 | awk '{print $5}')
[ $res = 0 ] && [ "$arms" = 1 ] && [ "$sums" = 1 ] && [ "$top" = pass2048x2048 ] && [ "$dis" = 1 ] && [ "$why" = 1 ] && [ -n "$s1" ]
st=$?
step $st "1 slow GPU-bound: arms $arms (want 1, verdict GPU named $why), summaries $sums (want 1), costliest '${top:-none}' ${share:-?}% (want pass2048x2048), disarm with table restored $dis; fps $(fps); verdicts $(verdicts)"
[ $st = 0 ] || dump

# 2 fast: no arm
start fast
run --steady 10000 --passes
gone; stop
arms=$(grep -c 'gpu prof auto' "$slog")
s2=$(dtsum)
[ $res = 0 ] && [ "$arms" = 0 ] && [ -n "$s2" ]
st=$?
step $st "2 fast GPU-bound: auto lines $arms (want 0); fps $(fps); verdicts $(verdicts)"
[ $st = 0 ] || dump

# 3 switched off
start off VKBRIDGE_GPU_PROF_AUTO=0
run --steady 12000 --slow-first 12000 --passes
gone; stop
arms=$(grep -c 'gpu prof auto #' "$slog")
said=$(grep -c 'gpu prof auto: off (VKBRIDGE_GPU_PROF_AUTO=0)' "$slog")
s3=$(dtsum)
[ $res = 0 ] && [ "$arms" = 0 ] && [ "$said" = 1 ] && [ -n "$s3" ]
st=$?
step $st "3 VKBRIDGE_GPU_PROF_AUTO=0, slow: arms $arms (want 0), switch line $said; verdicts $(verdicts)"
[ $st = 0 ] || dump

# 4 never armed (and armed then disarmed) = the dispatch table as with the switch off
[ -n "$s1" ] && [ "$s1" = "$s2" ] && [ "$s2" = "$s3" ] && [ -n "$sa" ] && [ "$sa" != "$s1" ]
step $? "4 dispatch table fingerprints: armed+disarmed ${s1:-none}, never armed ${s2:-none}, off ${s3:-none} (want all equal); while armed ${sa:-none} (want different)"

# 5 gpu_busy unreadable: GPU-or-latency arms
start gpulat VKBRIDGE_GPU_SYSFS_ROOT="$work/nogpu" VKBRIDGE_TEST_PRESENT_DRIVER_MS=90
run --steady 14000 --passes
gone; stop
arms=$(grep -c 'gpu prof auto #1: armed .*verdict=GPU-or-latency gpu_busy=?' "$slog")
sums=$(grep -c 'gpu prof auto #[0-9]*: summary' "$slog")
[ $res = 0 ] && [ "$arms" = 1 ] && [ "$sums" = 1 ]
st=$?
step $st "5 gpu_busy unreadable, driver wait 90 ms: armed as GPU-or-latency $arms (want 1), summaries $sums; fps $(fps); verdicts $(verdicts)"
[ $st = 0 ] || dump

# 6 at most 3 arms a process; one summary of shapes per scene
start cap VKBRIDGE_TEST_GPROF_AUTO_S=1 VKBRIDGE_TEST_GPROF_AUTO_COOL_S=0
run --steady 24000 --slow-first 24000 --passes
gone; stop
arms=$(grep -c 'gpu prof auto #[0-9]*: armed' "$slog")
used=$(grep -c 'gpu prof auto: pid [0-9]* comm hitch_check has used its 3 arms' "$slog")
sums=$(grep -c 'gpu prof auto #[0-9]*: summary' "$slog")
same=$(grep -c 'gpu prof auto #[23]: summary .*the same scene as an earlier arm' "$slog")
shapes=$(grep -c '% pass 2048x2048 ' "$slog")
[ $res = 0 ] && [ "$arms" = 3 ] && [ "$used" = 1 ] && [ "$sums" = 3 ] && [ "$same" = 2 ] && [ "$shapes" = 1 ]
st=$?
step $st "6 arms cap: arms $arms (want 3), 'used its 3 arms' $used, summaries $sums (want 3), same scene $same (want 2), 2048x2048 shape lines $shapes (want 1)"
[ $st = 0 ] || dump

# 7 an overlay beside the game (mangoapp, the fps HUD) sees the same system-wide gpu_busy and the same slow fps but does
# almost no GPU work: only the game is armed. The HUD is the same binary under another name (symlink), low work, no passes.
ln -sf "$out/hitch_check" "$work/mangoapp"
start hud
( timeout 120 env -u VKBRIDGE_HITCH_MS VKBRIDGE_SOCKET="$sock" VK_DRIVER_FILES="$icd" VK_ICD_FILENAMES= \
    VKBRIDGE_CLIENT_LOG="$sess/vkbridge-hud.log" VKBRIDGE_LOG_LEVEL=2 "$work/mangoapp" --steady 16000 --slow-first 16000 \
    >"$sess/hud.out" 2>&1 ) &
hudpid=$!
sleep 0.5
run --steady 16000 --slow-first 16000 --passes
wait $hudpid
gone; stop
game=$(grep -c 'gpu prof auto #[0-9]*: armed .*comm hitch_check' "$slog")
hud=$(grep -c 'gpu prof auto #[0-9]*: armed .*comm mangoapp' "$slog")
hudw=$(grep -c 'perf: pid=[0-9]* comm=mangoapp .*verdict=GPU' "$slog")
[ $res = 0 ] && [ "$game" -ge 1 ] && [ "$hud" = 0 ] && [ "$hudw" -ge 2 ]
st=$?
step $st "7 overlay beside the game: arms of the game $game (want >=1), arms of mangoapp $hud (want 0; it had $hudw slow GPU-verdict windows)"
[ $st = 0 ] || dump

stop
# 8 the test knob VKBRIDGE_TEST_GPROF_AUTO_FPS raises the arm threshold (a device check on a game above 12 fps): fast
#   (~60 fps) arms once with the knob at 1000, and the server says the threshold it uses
start knob VKBRIDGE_TEST_GPROF_AUTO_FPS=1000
run --steady 10000 --passes
gone; stop
arms=$(grep -c 'gpu prof auto #[0-9]*: armed' "$slog")
said=$(grep -c 'gpu prof auto: arm threshold 1000 fps (VKBRIDGE_TEST_GPROF_AUTO_FPS)' "$slog")
[ $res = 0 ] && [ "$arms" -ge 1 ] && [ "$said" = 1 ]
st=$?
step $st "8 VKBRIDGE_TEST_GPROF_AUTO_FPS=1000, fast: arms $arms (want >=1), threshold line $said (want 1); fps $(fps); verdicts $(verdicts)"
[ $st = 0 ] || dump

[ $fails = 0 ] && echo "OK: $steps steps" || echo "FAILED: $fails of $steps steps"
