#!/bin/bash
# Idle command pools trimmed while memory is tight (server/server_cmdtrim.c, OWMEM row 1: an Overwatch run on the G720 tablet
# had 353 command pools alive and ~270-300 MB of the driver's own GPU pages with no owner, never trimmed).
#   1  cmdtrim_unit: the pool notes and the trim over a mock driver (never a pool in use; 4 threads racing the memory thread);
#   2  the whole server on lavapipe, told 1200 MB are free of 8000 (tight, not low): tests/bcupload_check --idle (3 frames of
#      100 BC textures, the command buffers reset after each, 11 s of nothing between) - idle pools trimmed in the pauses
#      ("command pools: memory tight ... trimmed N idle pool(s)"), every level read back right;
#   3  the same with VKBRIDGE_CMDPOOL_TRIM=0: no such line, the same texels as 2 (hash);
#   4  the same with VKBRIDGE_CMDPOOL_TRIM=2: "would trim (log only)", the same texels;
#   5  told 6000 MB are free: nothing trimmed (memory not tight: nothing changes), the same texels.
# Run on lavapipe (VKB_HOST_ICD=.../lvp_icd.json). Prints one line per step and "OK: ..." / "FAILED: ..." last.
cd "$(dirname "$0")"
out=${VKB_OUT:-$PWD/out}
icd=${VKB_CLIENT_ICD:-$out/vkbridge_icd.json}
work=$(mktemp -d)
sock=${XDG_RUNTIME_DIR:-/tmp}/vkbridge-cmdtrim-$$.sock
srv=
fails=0 steps=0
stop() { [ -n "$srv" ] && kill $srv 2>/dev/null && wait $srv 2>/dev/null; srv=; }
trap 'stop; rm -f "$sock"; [ -n "$KEEP" ] && echo "kept $work" || rm -rf "$work"' EXIT
step() { steps=$((steps+1)); if [ "$1" = 0 ]; then echo "  ok   $2"; else echo "  FAIL $2"; fails=$((fails+1)); fi; }

# 1
timeout 120 "$out/cmdtrim_unit" >"$work/unit.log" 2>&1
step $? "cmdtrim_unit: $(tail -1 "$work/unit.log")"

# run <name> [server env...]: $res, $slog, $o
run() {
  local name=$1; shift
  stop
  rm -f "$sock"
  rm -rf "$work/c"; mkdir -p "$work/c"
  slog=$work/$name.server.log; o=$work/$name.out
  env -u VKBRIDGE_FAKE_MISSING -u VKBRIDGE_HIDE_EXTS -u VKBRIDGE_ERRATA -u VKBRIDGE_MODE -u VKBRIDGE_CMDPOOL_TRIM -u VKBRIDGE_CMDPOOL_TRIM_IDLE_MS \
      -u VKBRIDGE_FAKE_MEMAVAIL_MB -u VKBRIDGE_FAKE_MEMTOTAL_MB -u VKBRIDGE_MEM_STATS -u WAYLAND_DISPLAY -u DISPLAY \
      VKBRIDGE_PROBE_BUDGET_S=0 VKBRIDGE_FAKE_MISSING=bc VKBRIDGE_CMDPOOL_TRIM_IDLE_MS=1000 "$@" \
      VK_DRIVER_FILES=${VKB_HOST_ICD:-/usr/share/vulkan/icd.d/lvp_icd.json} VK_ICD_FILENAMES= \
      "$out/vkbridge-server" --socket "$sock" --log "$slog" --cache-dir "$work/c" >/dev/null 2>&1 &
  srv=$!
  for _ in $(seq 300); do [ -S "$sock" ] && break; kill -0 $srv 2>/dev/null || break; sleep 0.05; done
  timeout 300 env -u WAYLAND_DISPLAY -u DISPLAY VKBRIDGE_SOCKET="$sock" VK_DRIVER_FILES="$icd" VK_ICD_FILENAMES= \
    VKBRIDGE_CLIENT_LOG="$work/$name.client.log" "$out/bcupload_check" --frames 3 --count 100 --idle 11000 >"$o" 2>&1
  res=$?
  for _ in $(seq 200); do grep -q "BC uploads so far" "$slog" && break; sleep 0.05; done
  alive=1; kill -0 $srv 2>/dev/null || alive=0
  stop
}
hash() { grep -o "hash=[0-9a-f]*" "$o" | cut -d= -f2; }
trimmed() { grep -c "command pools: memory tight .*: trimmed [0-9]* idle pool" "$slog"; }
first() { grep -m1 -o "command pools: memory tight.*" "$slog" | cut -c1-230; }

# 2
run tight VKBRIDGE_FAKE_MEMTOTAL_MB=8000 VKBRIDGE_FAKE_MEMAVAIL_MB=1200
h2=$(hash) t2=$(trimmed) crash=$(grep -c "crashed with signal" "$slog")
n2=$(grep -o "trimmed [0-9]* idle pool" "$slog" | grep -o "[0-9]*" | awk '{s+=$1} END {print s+0}')
[ $res = 0 ] && [ -n "$h2" ] && [ "$t2" -ge 1 ] && [ "$n2" -ge 1 ] && [ $alive = 1 ] && [ "$crash" = 0 ]
step $? "told 1200 MB free of 8000 (tight): $(tail -1 $o); $t2 round(s) trimmed $n2 pool(s), server alive $alive; first: $(first); hash $h2"

# 3
run off VKBRIDGE_FAKE_MEMTOTAL_MB=8000 VKBRIDGE_FAKE_MEMAVAIL_MB=1200 VKBRIDGE_CMDPOOL_TRIM=0
h3=$(hash) t3=$(grep -c "command pools: memory tight" "$slog")
[ $res = 0 ] && [ "$h3" = "$h2" ] && [ "$t3" = 0 ]
step $? "tight, VKBRIDGE_CMDPOOL_TRIM=0: $(tail -1 $o); $t3 trim line(s); hash $h3"

# 4
run logonly VKBRIDGE_FAKE_MEMTOTAL_MB=8000 VKBRIDGE_FAKE_MEMAVAIL_MB=1200 VKBRIDGE_CMDPOOL_TRIM=2
h4=$(hash) t4=$(grep -c "command pools: memory tight .*would trim (log only) [0-9]* idle pool" "$slog") r4=$(trimmed)
[ $res = 0 ] && [ "$h4" = "$h2" ] && [ "$t4" -ge 1 ] && [ "$r4" = 0 ]
step $? "tight, VKBRIDGE_CMDPOOL_TRIM=2: $(tail -1 $o); $t4 would-trim line(s), $r4 trimmed; hash $h4"

# 5
run plenty VKBRIDGE_FAKE_MEMTOTAL_MB=8000 VKBRIDGE_FAKE_MEMAVAIL_MB=6000
h5=$(hash) t5=$(grep -c "command pools: memory tight" "$slog")
[ $res = 0 ] && [ "$h5" = "$h2" ] && [ "$t5" = 0 ]
step $? "told 6000 MB free: $(tail -1 $o); $t5 trim line(s); hash $h5"

if [ $fails = 0 ]; then echo "OK: $steps steps"; else echo "FAILED: $fails of $steps steps"; exit 1; fi
