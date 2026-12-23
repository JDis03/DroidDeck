#!/bin/bash
# Idle BC decode scratch given back while memory is low (server_emu_bcn.c scratch_trim; a player log, a 7.2 GB phone
# killed at its lowest memory, held 19-33 MB of it, most of it idle between level loads). tests/bcupload_check.c
# --idle: 3 frames of 100 BC textures, the command buffers reset after each (DXVK recycles them so) and 11 s of
# nothing before the next, each run with a server of its own that converts BC (VKBRIDGE_FAKE_MISSING=bc):
#   1  told 6000 MB are free of 8000: every level read back right; no scratch freed (idle scratch is kept as before);
#   2  told 500 MB are free (memory low), VKBRIDGE_BC_SCRATCH_IDLE_S=1: the idle scratch is freed in the pauses
#      (said, with chunks and KiB, and the scratch alive after it 0 KiB), the frames after a pause convert
#      again (made again), every level read back right and the same texels as step 1 (hash);
#   3  the same as 2 with VKBRIDGE_BC_SCRATCH_TRIM=0: nothing freed (the switch), the same texels.
# 5 told 1200 MB are free of 8000 (memory tight: under a sixth, not low: over an eighth; Overwatch on the G720 tablet sits
#      there, 1.4-1.6 GB of 12 GB, and kept 30-32 MB of idle scratch 80 s and more, OWMEM row 4): the idle scratch is
# freed in the pauses ("memory tight", to 0 KiB), the same texels (before it nothing was freed here);
# 6 the same as 5 with VKBRIDGE_BC_SCRATCH_TRIM=1 (only at low, as before the tight level): nothing freed, the same texels.
# Run on lavapipe (VKB_HOST_ICD=.../lvp_icd.json). Prints one line per step and "OK: ..." / "FAILED: ..." last.
cd "$(dirname "$0")"
out=${VKB_OUT:-$PWD/out}
icd=${VKB_CLIENT_ICD:-$out/vkbridge_icd.json}
work=$(mktemp -d)
sock=${XDG_RUNTIME_DIR:-/tmp}/vkbridge-bcscratch-$$.sock
srv=
fails=0 steps=0
stop() { [ -n "$srv" ] && kill $srv 2>/dev/null && wait $srv 2>/dev/null; srv=; }
trap 'stop; rm -f "$sock"; [ -n "$KEEP" ] && echo "kept $work" || rm -rf "$work"' EXIT
# run <name> [server env...]: $res, $slog, $o
run() {
  local name=$1; shift
  stop
  rm -f "$sock"
  rm -rf "$work/c"; mkdir -p "$work/c"
  slog=$work/$name.server.log; o=$work/$name.out
  env -u VKBRIDGE_FAKE_MISSING -u VKBRIDGE_HIDE_EXTS -u VKBRIDGE_ERRATA -u VKBRIDGE_MODE -u VKBRIDGE_BC_SCRATCH_IDLE_S -u VKBRIDGE_BC_SCRATCH_TRIM \
      -u VKBRIDGE_FAKE_MEMAVAIL_MB -u VKBRIDGE_FAKE_MEMTOTAL_MB -u VKBRIDGE_MEM_STATS -u WAYLAND_DISPLAY -u DISPLAY \
      VKBRIDGE_PROBE_BUDGET_S=0 VKBRIDGE_FAKE_MISSING=bc "$@" \
      VK_DRIVER_FILES=${VKB_HOST_ICD:-/usr/share/vulkan/icd.d/lvp_icd.json} VK_ICD_FILENAMES= \
      "$out/vkbridge-server" --socket "$sock" --log "$slog" --cache-dir "$work/c" >/dev/null 2>&1 &
  srv=$!
  for _ in $(seq 300); do [ -S "$sock" ] && break; kill -0 $srv 2>/dev/null || break; sleep 0.05; done
  timeout 300 env -u WAYLAND_DISPLAY -u DISPLAY VKBRIDGE_SOCKET="$sock" VK_DRIVER_FILES="$icd" VK_ICD_FILENAMES= \
    VKBRIDGE_CLIENT_LOG="$work/$name.client.log" "$out/bcupload_check" --frames 3 --count 100 --idle 11000 >"$o" 2>&1
  res=$?
  for _ in $(seq 200); do grep -q "BC uploads so far" "$slog" && break; sleep 0.05; done
  stop
}
step() { steps=$((steps+1)); if [ "$1" = 0 ]; then echo "  ok   $2"; else echo "  FAIL $2"; fails=$((fails+1)); fi; }
hash() { grep -o "hash=[0-9a-f]*" "$o" | cut -d= -f2; }
freed() { grep -c "BC emulation: memory low and decode scratch idle" "$slog"; }

# 1
run plenty VKBRIDGE_FAKE_MEMTOTAL_MB=8000 VKBRIDGE_FAKE_MEMAVAIL_MB=6000
h1=$(hash) f1=$(freed)
[ $res = 0 ] && [ -n "$h1" ] && [ "$f1" = 0 ]
step $? "told 6000 MB free: $(tail -1 $o); scratch freed $f1 time(s); hash $h1"

# 2
run low VKBRIDGE_FAKE_MEMTOTAL_MB=8000 VKBRIDGE_FAKE_MEMAVAIL_MB=500 VKBRIDGE_BC_SCRATCH_IDLE_S=1
h2=$(hash) f2=$(freed)
last=$(grep -o "BC emulation: memory low and decode scratch idle.*" "$slog" | head -1)
chunks=$(echo "$last" | grep -o "freed [0-9]* chunk" | grep -o "[0-9]*")
zero=$(grep -c "BC emulation: memory low and decode scratch idle.*scratch alive now 0 KiB" "$slog")
[ $res = 0 ] && [ "$h2" = "$h1" ] && [ "$f2" -ge 2 ] && [ "${chunks:-0}" -ge 1 ] && [ "$zero" -ge 2 ]
step $? "told 500 MB free: $(tail -1 $o); scratch freed $f2 time(s) ($zero to 0 KiB), first: ${last:-none}; hash $h2"

# 3
run off VKBRIDGE_FAKE_MEMTOTAL_MB=8000 VKBRIDGE_FAKE_MEMAVAIL_MB=500 VKBRIDGE_BC_SCRATCH_IDLE_S=1 VKBRIDGE_BC_SCRATCH_TRIM=0
h3=$(hash) f3=$(freed)
[ $res = 0 ] && [ "$h3" = "$h1" ] && [ "$f3" = 0 ]
step $? "told 500 MB free, VKBRIDGE_BC_SCRATCH_TRIM=0: $(tail -1 $o); scratch freed $f3 time(s); hash $h3"

# 4  the same as 2 with Arm's errata layers on (VKBRIDGE_ERRATA=+dedicated_import: its vkDestroyBuffer hook finds its
#    device by the calling thread's current device) and a second client's device made and destroyed while the first
#    client's scratch is idle (that device's errata state was the last one made, then gone): the memory thread's trim
#    must free the scratch through the scratch's own device (a device log: the server crashed with signal 11 in the
#    errata layer's vkDestroyBuffer called from the trim, at a game's exit and mid-load, 2 of 2 low-memory sessions).
stop; rm -f "$sock"; rm -rf "$work/c"; mkdir -p "$work/c"
slog=$work/errata.server.log; o=$work/errata.out; o2=$work/errata2.out
env -u VKBRIDGE_FAKE_MISSING -u VKBRIDGE_HIDE_EXTS -u VKBRIDGE_ERRATA -u VKBRIDGE_MODE -u VKBRIDGE_BC_SCRATCH_IDLE_S -u VKBRIDGE_BC_SCRATCH_TRIM \
    -u VKBRIDGE_FAKE_MEMAVAIL_MB -u VKBRIDGE_FAKE_MEMTOTAL_MB -u VKBRIDGE_MEM_STATS -u WAYLAND_DISPLAY -u DISPLAY \
    VKBRIDGE_PROBE_BUDGET_S=0 VKBRIDGE_FAKE_MISSING=bc VKBRIDGE_ERRATA=+dedicated_import \
    VKBRIDGE_FAKE_MEMTOTAL_MB=8000 VKBRIDGE_FAKE_MEMAVAIL_MB=500 VKBRIDGE_BC_SCRATCH_IDLE_S=1 \
    VK_DRIVER_FILES=${VKB_HOST_ICD:-/usr/share/vulkan/icd.d/lvp_icd.json} VK_ICD_FILENAMES= \
    "$out/vkbridge-server" --socket "$sock" --log "$slog" --cache-dir "$work/c" >/dev/null 2>&1 &
srv=$!
for _ in $(seq 300); do [ -S "$sock" ] && break; kill -0 $srv 2>/dev/null || break; sleep 0.05; done
timeout 300 env -u WAYLAND_DISPLAY -u DISPLAY VKBRIDGE_SOCKET="$sock" VK_DRIVER_FILES="$icd" VK_ICD_FILENAMES= \
  VKBRIDGE_CLIENT_LOG="$work/errata.client.log" stdbuf -oL "$out/bcupload_check" --frames 3 --count 100 --idle 11000 >"$o" 2>&1 &
c1=$!
for _ in $(seq 600); do grep -q "^frame 1" "$o" 2>/dev/null && break; kill -0 $c1 2>/dev/null || break; sleep 0.05; done
timeout 120 env -u WAYLAND_DISPLAY -u DISPLAY VKBRIDGE_SOCKET="$sock" VK_DRIVER_FILES="$icd" VK_ICD_FILENAMES= \
  VKBRIDGE_CLIENT_LOG="$work/errata2.client.log" "$out/bcupload_check" --frames 1 --count 1 >"$o2" 2>&1
r2=$?
wait $c1; res=$?
for _ in $(seq 200); do grep -q "BC uploads so far" "$slog" && break; kill -0 $srv 2>/dev/null || break; sleep 0.05; done
alive=1; kill -0 $srv 2>/dev/null || alive=0
stop
h4=$(hash) f4=$(freed) crash=$(grep -c "crashed with signal" "$slog") on=$(grep -c "dedicated_import ON" "$slog")
[ "$on" -ge 1 ] && [ $r2 = 0 ] && [ $res = 0 ] && [ $alive = 1 ] && [ "$crash" = 0 ] && [ "$f4" -ge 1 ] && [ "$h4" = "$h1" ]
step $? "errata layer on ($on), a second client's device gone before the trim: client 1 rc $res, client 2 rc $r2, server alive $alive, crash lines $crash ($(grep -m1 -o 'crashed with signal.*' "$slog" | cut -c1-120)); scratch freed $f4 time(s); hash $h4"

# 5
run tight VKBRIDGE_FAKE_MEMTOTAL_MB=8000 VKBRIDGE_FAKE_MEMAVAIL_MB=1200 VKBRIDGE_BC_SCRATCH_IDLE_S=1
h5=$(hash) f5=$(grep -c "BC emulation: memory tight and decode scratch idle" "$slog") l5=$(freed)
z5=$(grep -c "BC emulation: memory tight and decode scratch idle.*scratch alive now 0 KiB" "$slog")
[ $res = 0 ] && [ "$h5" = "$h1" ] && [ "$f5" -ge 2 ] && [ "$z5" -ge 2 ] && [ "$l5" = 0 ]
step $? "told 1200 MB free of 8000 (tight, not low): $(tail -1 $o); scratch freed $f5 time(s) at tight ($z5 to 0 KiB), $l5 at low, first: $(grep -m1 -o 'BC emulation: memory tight and decode scratch idle.*' "$slog" | cut -c1-160); hash $h5"

# 6
run tightold VKBRIDGE_FAKE_MEMTOTAL_MB=8000 VKBRIDGE_FAKE_MEMAVAIL_MB=1200 VKBRIDGE_BC_SCRATCH_IDLE_S=1 VKBRIDGE_BC_SCRATCH_TRIM=1
h6=$(hash) f6=$(grep -c "and decode scratch idle" "$slog")
[ $res = 0 ] && [ "$h6" = "$h1" ] && [ "$f6" = 0 ]
step $? "told 1200 MB free, VKBRIDGE_BC_SCRATCH_TRIM=1 (low only, as before): $(tail -1 $o); scratch freed $f6 time(s); hash $h6"

if [ $fails = 0 ]; then echo "OK: $steps steps"; else echo "FAILED: $fails of $steps steps"; exit 1; fi
