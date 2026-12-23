#!/bin/bash
# DRAWSIG: with VKBRIDGE_DRAWSIG=1 the server writes vkbridge-drawsig.log (session folder; here the
# server log's folder) with one 'S' line per submit, each command buffer as [r<rec> A=<shape> a=<shape w/o args> B=<bytes> d= i= ic= ...].
# tests/drawsig_check records 40 frames that alternate two pipelines and move the indirect offset every frame:
#   1  off (no VKBRIDGE_DRAWSIG): no S lines;
#   2  on: a D line names the check, >= 40 S lines for its device, every entry d=1 ic=1/8 rp=1 cs=1;
#   3  on: exactly 2 different A values (the shape repeats) and more than 2 B values (the bytes move);
#   4  VKBRIDGE_DRAWSIG_S=1 and 300 frames: the window closes with an E line and fewer S lines than frames.
# Tier 2 (VKBRIDGE_DRAWSIG=2: the GPU copies each indirect-count call's count + first args into the server's ring after the pass;
# 'V <dev> r<rec> <ns> p<pass> n=<calls> ctl=<ok|BAD> c=<counts>' lines; the check's GPU writes count 3, 3, 0, 0, ...):
#   5  =1 gives no V lines; =2 gives V lines for the check's device whose counts include BOTH 3 and 0 (the positive control: a read
#      that can't see a change is broken), every V line ctl=ok (a value the GPU fills, then copies the same way), no lost batches;
#   6  'susp' (a rendering suspended and resumed in one command buffer, a call in each part): every batch holds both calls (n=2),
#      none with n=1 (a copy between the parts would be invalid).
# Lavapipe by default (VKB_HOST_ICD overrides). Prints one line per step and "OK: ..." / "FAILED: ..." last.
cd "$(dirname "$0")"
out=${VKB_OUT:-$PWD/out}
work=$(mktemp -d)
cache=$work/c
mkdir -p "$cache"
sock=${XDG_RUNTIME_DIR:-/tmp}/vkbridge-drawsig-$$.sock
log=$work/server.log
dl=$work/vkbridge-drawsig.log  # the session folder = the server log's folder (server_report.c vkb_report_session), as on the device
srv=
start() {
  [ -n "$srv" ] && kill $srv 2>/dev/null && wait $srv 2>/dev/null
  rm -f "$sock" "$dl"
  : > "$log"
  : > "$cache/env"
  for kv in "$@"; do printf '%s\n' "$kv" >> "$cache/env"; done
  env -u VKBRIDGE_FAKE_MISSING -u VKBRIDGE_HIDE_EXTS -u VKBRIDGE_FAKE_API -u VKBRIDGE_MODE -u VKBRIDGE_DRAWSIG -u VKBRIDGE_DRAWSIG_S -u VKBRIDGE_DISPATCH_BARRIER -u VKBRIDGE_DISPATCH_BARRIER_PROC -u VKBRIDGE_DISPATCH_BARRIER_HASHES -u VKBRIDGE_DISPATCH_STATS_S \
      VK_DRIVER_FILES=${VKB_HOST_ICD:-/usr/share/vulkan/icd.d/lvp_icd.json} VK_ICD_FILENAMES= \
      "$out/vkbridge-server" --socket "$sock" --log "$log" --cache-dir "$cache" >/dev/null 2>&1 &
  srv=$!
  for _ in $(seq 50); do [ -S "$sock" ] && break; sleep 0.1; done
}
stop() { [ -n "$srv" ] && kill $srv 2>/dev/null && wait $srv 2>/dev/null; srv=; }
trap 'kill $srv 2>/dev/null; rm -f "$sock"; [ -n "$KEEP" ] && echo "kept $work" || rm -rf "$work"' EXIT
export VKBRIDGE_SOCKET=$sock VK_DRIVER_FILES=$out/vkbridge_icd.json VK_ICD_FILENAMES=
unset VKBRIDGE_HIDE_EXTS VKBRIDGE_MAX_API VKBRIDGE_DRAWSIG VKBRIDGE_DRAWSIG_S
fails=0 steps=0
step() { steps=$((steps+1)); if [ "$1" = 0 ]; then echo "  ok   $2"; else echo "  FAIL $2"; fails=$((fails+1)); fi; }
run() { timeout 120 "$out/drawsig_check" "$@" >$work/run.log 2>&1; rc=$?; res=$(tail -1 $work/run.log); stop; }
# the check's device: its D line
dev_of() { awk '$1=="D" && $4 ~ /drawsig/ {print $2; exit}' "$dl" 2>/dev/null; }
# entries of the check's device, one per line
entries() { local d=$(dev_of); [ -n "$d" ] && awk -v d="$d" '$1=="S" && $3==d' "$dl" | grep -o '\[r[^]]*\]'; }

start
run 40
s=$(grep -c '^S ' "$dl" 2>/dev/null); s=${s:-0}
[ $rc = 0 ] && [ "$s" = 0 ]
step $? "off: $res; S lines ${s}"

start VKBRIDGE_DRAWSIG=1
run 40
d=$(dev_of)
n=$(entries | wc -l)
bad=$(entries | grep -vc 'd=1 i=0/0 ic=1/8 rp=1 cs=1 ')
[ $rc = 0 ] && [ -n "$d" ] && [ "$n" -ge 40 ] && [ "$bad" = 0 ]
step $? "on: $res; device ${d:-none}, $n entries, $bad without 'd=1 i=0/0 ic=1/8 rp=1 cs=1'; first: $(entries | head -1)"
na=$(entries | grep -o ' A=[0-9a-f]*' | sort -u | wc -l)
nb=$(entries | grep -o ' B=[0-9a-f]*' | sort -u | wc -l)
[ "$na" = 2 ] && [ "$nb" -gt 2 ]
step $? "shape: $na different A (want 2), $nb different B (want > 2)"
grep -q 'drawsig: .*VKBRIDGE_DRAWSIG' "$log"
step $? "server line: $(grep -o 'drawsig: .*' "$log" | head -1)"

start VKBRIDGE_DRAWSIG=1 VKBRIDGE_DRAWSIG_S=1
run 300
d=$(dev_of)
n=$(awk -v d="$d" '$1=="S" && $3==d' "$dl" 2>/dev/null | wc -l)
e=$(awk -v d="$d" '$1=="E" && $2==d' "$dl" 2>/dev/null | head -1)
[ $rc = 0 ] && [ -n "$e" ] && [ "$n" -lt 300 ] && [ "$n" -gt 0 ]
step $? "window 1 s: $res; $n S lines, end line: ${e:-none}"
start VKBRIDGE_DRAWSIG=1
run 8
v1=$(grep -c '^V ' "$dl" 2>/dev/null); v1=${v1:-0}
start VKBRIDGE_DRAWSIG=2
run 40
d=$(dev_of)
vl() { [ -n "$d" ] && awk -v d="$d" '$1=="V" && $2==d' "$dl"; }
nv=$(vl | wc -l); c3=$(vl | grep -c ' c=3$'); c0=$(vl | grep -c ' c=0$'); bad=$(vl | grep -vc ' ctl=ok '); lost=$(grep -c '^VL ' "$dl" 2>/dev/null)
[ "$v1" = 0 ] && [ $rc = 0 ] && [ "$nv" -ge 30 ] && [ "$c3" -ge 10 ] && [ "$c0" -ge 10 ] && [ "$bad" = 0 ] && [ "${lost:-0}" = 0 ]
step $? "tier 2: =1 V lines $v1 (want 0); =2 $res; $nv V lines, count 3 in $c3, count 0 in $c0, ctl not ok $bad, lost ${lost:-0}; first: $(vl | head -1 | cut -c1-160)"
start VKBRIDGE_DRAWSIG=2
run 20 susp
d=$(dev_of)
n2=$(vl | grep -c ' n=2 '); n1=$(vl | grep -c ' n=1 ')
[ $rc = 0 ] && [ "$n2" -ge 15 ] && [ "$n1" = 0 ]
step $? "tier 2 suspend/resume: $res; batches with both calls $n2, with one $n1 (want 0)"
# ARM B (VKBRIDGE_DISPATCH_BARRIER=1): a global barrier after every replayed dispatch
# (the check records one vkCmdDispatchBase a frame); lavapipe can't show the hazard, so the count is what is checked:
#   8  on, 40 frames: the server names the check's device and its end line says exactly 40 added (one per dispatch), first at 1;
#   9  on with VKBRIDGE_DISPATCH_BARRIER_PROC=<another process>: no barrier lines (filter works); off (step 1's run): none either.
start VKBRIDGE_DISPATCH_BARRIER=1
run 40
bd=$(grep -o 'dispatch barrier: device [0-9]* (drawsig_check)' "$log" | head -1 | awk '{print $4}')
ball=$(grep -o "dispatch barrier: device ${bd:-x}: [0-9]* added in all" "$log" | awk '{print $5}')
b1=$(grep -c "dispatch barrier: device ${bd:-x}: 1 added$" "$log")
[ $rc = 0 ] && [ -n "$bd" ] && [ "$ball" = 40 ] && [ "$b1" = 1 ]
step $? "dispatch barrier on: $res; device ${bd:-none}, end line ${ball:-none} added (want 40), first-barrier line $b1"
start VKBRIDGE_DISPATCH_BARRIER=1 VKBRIDGE_DISPATCH_BARRIER_PROC=nosuchgame.exe
run 8
nb=$(grep -c 'dispatch barrier' "$log")
start
run 8
n0=$(grep -c 'dispatch barrier' "$log")
[ $rc = 0 ] && [ "$nb" = 0 ] && [ "$n0" = 0 ]
step $? "dispatch barrier other process: $nb lines (want 0); off: $n0 lines (want 0); $res"
# ARM M (11-20; the G925 driver reads switches such as MALI_DFC_ALLOW_TRANSACTION_ELIMINATION from its process's environment, and
# the app starts the server with HOME only): MALI_* lines of <cache dir>/env go into the server's own environment BEFORE the driver loads:
#   10 a MALI_ line in the env file: the server sets it and getenv in the server reads it back (how the driver reads it), said in its
#      log line; a VKBRIDGE_ line next to it is not taken. (/proc/<pid>/environ shows only the START environment, never setenv.)
start MALI_DFC_ARMM_TEST=0 VKBRIDGE_ARMM_NOT_ENV=1
sleep 0.5
ml=$(grep -c 'driver env from .*: MALI_DFC_ARMM_TEST=0 (set before the driver loads; getenv reads it back)' "$log")
mv=$(grep -c 'driver env from .*VKBRIDGE_ARMM_NOT_ENV' "$log")
stop
[ "$ml" = 1 ] && [ "$mv" = 0 ]
step $? "driver env: read-back log line $ml (want 1), VKBRIDGE_ line taken $mv (want 0)"
# ARM B mode 2 (VKBRIDGE_DISPATCH_BARRIER=2, the narrowed B): no barrier after each dispatch; one barrier where the dispatches' writes are
# read next: before the next render pass begin (not a RESUMING one), before a vkCmdDispatchIndirect, or at the command buffer's end:
#   11 =2, dispatch after the pass (default order), 40 frames: end line '40 added in all (0 before a pass, 0 before an indirect dispatch,
#      40 at a command buffer end)'.
#   12 =2 'dfirst' (dispatch before the pass), 40 frames: '40 ... (40 before a pass, 0 ..., 0 at ...)'; and with 'susp' too (20 frames):
#      20 before a pass (the RESUMING begin gets none), rc 0.
start VKBRIDGE_DISPATCH_BARRIER=2
run 40
m11=$(grep -c 'dispatch barrier: device [0-9]*: 40 added in all (0 before a pass, 0 before an indirect dispatch, 40 at a command buffer end)' "$log")
[ $rc = 0 ] && [ "$m11" = 1 ]
step $? "dispatch barrier =2 default order: $res; end line: $(grep -o 'dispatch barrier: device [0-9]*: [0-9]* added in all.*' "$log" | head -1)"
start VKBRIDGE_DISPATCH_BARRIER=2
run 40 dfirst
m12=$(grep -c 'dispatch barrier: device [0-9]*: 40 added in all (40 before a pass, 0 before an indirect dispatch, 0 at a command buffer end)' "$log")
r12=$rc; s12=$res
start VKBRIDGE_DISPATCH_BARRIER=2
run 20 dfirst susp
m12s=$(grep -c 'dispatch barrier: device [0-9]*: 20 added in all (20 before a pass, 0 before an indirect dispatch, 0 at a command buffer end)' "$log")
[ $r12 = 0 ] && [ $rc = 0 ] && [ "$m12" = 1 ] && [ "$m12s" = 1 ]
step $? "dispatch barrier =2 dispatch first: $s12 / susp $res; lines $m12 / $m12s (want 1 / 1): $(grep -o 'dispatch barrier: device [0-9]*: [0-9]* added in all.*' "$log" | head -1)"
# Live (server_live.c): VKBRIDGE_DISPATCH_BARRIER and VKBRIDGE_DISPATCH_BARRIER_HASHES are taken from <cache dir>/live
# while the server runs (a VKBRIDGE_DISPATCH_BARRIER line in <cache dir>/env, any value, arms them); each recording takes the values once at
# its start (a command buffer is wholly one arm). Mode 3: a barrier only after dispatches whose compute pipeline's module hash is listed.
# 'dispatch hashes:' lines: per device, the compute hashes that ran (top 20 by dispatches, '/<barriers>' after them), every
# VKBRIDGE_DISPATCH_STATS_S seconds (default 10) and at the device's end ('in all').
#   13 env =0, live 0;1;0;1 over 40 frames: 20 added in all; 4 'live switch: VKBRIDGE_DISPATCH_BARRIER' lines; mode-change lines 0 -> 1 twice,
#      1 -> 0 once, each with a time.
#   14 env =0 'two': the end summary names 2 hashes, 40 dispatches each; =3 with HASHES=<the first>: 40 added, '<h>: 40 dispatches, 40
#      barriers after them', the other hash 40/0 in the summary.
#   15 env =3, no hashes; live HASHES=<h1>;<h1>,<h2> over 40 frames 'two': 20 + 40 = 60 added.
#   16 STATS_S=1, 300 frames: periodic 'last' summary lines with hashes; no env: no 'dispatch hashes' line at all.
lrun() { DRAWSIG_LIVE_FILE=$cache/live DRAWSIG_LIVE_SEQ="$1" run "${@:2}"; rm -f "$cache/live"; }
start VKBRIDGE_DISPATCH_BARRIER=0
lrun "VKBRIDGE_DISPATCH_BARRIER=0;VKBRIDGE_DISPATCH_BARRIER=1;VKBRIDGE_DISPATCH_BARRIER=0;VKBRIDGE_DISPATCH_BARRIER=1" 40
a13=$(grep -o 'dispatch barrier: device [0-9]*: [0-9]* added in all' "$log" | awk '{print $5}')
l13=$(grep -c 'live switch: VKBRIDGE_DISPATCH_BARRIER .* at [0-9:.]* ' "$log")
u13=$(grep -c 'dispatch barrier: device [0-9]*: mode 0 -> 1 at [0-9][0-9]:[0-9][0-9]:[0-9][0-9]\.[0-9][0-9][0-9]' "$log")
d13=$(grep -c 'dispatch barrier: device [0-9]*: mode 1 -> 0 at [0-9][0-9]:[0-9][0-9]:[0-9][0-9]\.[0-9][0-9][0-9]' "$log")
[ $rc = 0 ] && [ "$a13" = 20 ] && [ "$l13" = 4 ] && [ "$u13" = 2 ] && [ "$d13" = 1 ]
step $? "live flip ABAB: $res; ${a13:-none} added in all (want 20), live lines $l13 (want 4), mode 0->1 $u13 (want 2), 1->0 $d13 (want 1)"
start VKBRIDGE_DISPATCH_BARRIER=0
run 40 two
sum=$(grep -o 'dispatch hashes: device [0-9]*: in all: .*' "$log" | head -1)
h1=$(echo "$sum" | grep -o 'h-[0-9a-f]\{16\}(k-[0-9a-f]\{16\})=40/0' | sed -n 1p | cut -c1-18)
h2=$(echo "$sum" | grep -o 'h-[0-9a-f]\{16\}(k-[0-9a-f]\{16\})=40/0' | sed -n 2p | cut -c1-18)
start VKBRIDGE_DISPATCH_BARRIER=3 VKBRIDGE_DISPATCH_BARRIER_HASHES=${h1:-h-0}
run 40 two
a14=$(grep -o 'dispatch barrier: device [0-9]*: [0-9]* added in all' "$log" | awk '{print $5}')
c14=$(grep -c "dispatch barrier: device [0-9]*: ${h1:-x}: 40 dispatches, 40 barriers after them" "$log")
o14=$(grep -o 'dispatch hashes: device [0-9]*: in all: .*' "$log" | grep -c "${h2:-x}(k-[0-9a-f]*)=40/0")
[ $rc = 0 ] && [ -n "$h1" ] && [ -n "$h2" ] && [ "$a14" = 40 ] && [ "$c14" = 1 ] && [ "$o14" = 1 ]
step $? "mode 3: summary '${sum:-none}'; =3 ${h1:-?}: $res, ${a14:-none} added (want 40), count line $c14, other ${h2:-?} 40/0 $o14"
start VKBRIDGE_DISPATCH_BARRIER=3
lrun "VKBRIDGE_DISPATCH_BARRIER_HASHES=${h1:-h-0};VKBRIDGE_DISPATCH_BARRIER_HASHES=${h1:-h-0},${h2:-h-0}" 40 two
a15=$(grep -o 'dispatch barrier: device [0-9]*: [0-9]* added in all' "$log" | awk '{print $5}')
[ $rc = 0 ] && [ "$a15" = 60 ]
step $? "mode 3 live hashes: $res; ${a15:-none} added in all (want 60); $(grep -o 'live switch: VKBRIDGE_DISPATCH_BARRIER_HASHES.*' "$log" | tail -1 | cut -c1-120)"
start VKBRIDGE_DISPATCH_BARRIER=0 VKBRIDGE_DISPATCH_STATS_S=1
run 300 two
p16=$(grep -c 'dispatch hashes: device [0-9]*: last [0-9.]* s: [0-9]* dispatches, 2 hashes; top: h-' "$log")
start
run 8 two
n16=$(grep -c 'dispatch hashes' "$log")
[ $rc = 0 ] && [ "$p16" -ge 1 ] && [ "$n16" = 0 ]
step $? "summary every 1 s: $p16 lines (want >= 1): $(grep -o 'dispatch hashes: device [0-9]*: last.*' "$log" | head -1 | cut -c1-100); no env: $n16 lines (want 0)"
# 17 (WIDEN_CC): 'two cc' records a narrow compute->compute barrier between the dispatches; VKBRIDGE_WIDEN_CC=1 follows it with
#    a global one ('widen cc: ... 1 compute->compute barriers' at the first, the wrapper line once); no env: no 'widen cc' line.
#   18 mode 4 probe: =4 + HASHES=<h1>: no barrier added, a 'probe: device' line and the narrow barrier logged with its masks
#      ('probe: +1 vkCmdPipelineBarrier stages 0x800 -> 0x800 ... mem 1 [0x40 -> 0x20]').
start VKBRIDGE_WIDEN_CC=1
run 40 two cc
w17=$(grep -c 'widen cc: device [0-9]*: 1 compute->compute barriers followed by a global one' "$log")
t17=$(grep -c 'widen cc/probe: device [0-9]*: barrier commands go through the wrapper' "$log")
start
run 8 two cc
n17=$(grep -c 'widen cc' "$log")
[ $rc = 0 ] && [ "$w17" = 1 ] && [ "$t17" = 1 ] && [ "$n17" = 0 ]
step $? "widen cc: $res; first-count line $w17 (want 1), wrapper line $t17 (want 1); no env: $n17 lines (want 0)"
start VKBRIDGE_DISPATCH_BARRIER=4 VKBRIDGE_DISPATCH_BARRIER_HASHES=${h1:-h-0}
run 40 two cc
p18=$(grep -c 'probe: device [0-9]*: after vkCmdDispatchBase of h-' "$log")
b18=$(grep -c 'probe: +[0-9]* vkCmdPipelineBarrier stages 0x800 -> 0x800 dep 0x0 | mem 1 \[0x40 -> 0x20\]' "$log")
a18=$(grep -o 'dispatch barrier: device [0-9]*: [0-9]* added in all' "$log" | awk '{print $5}')
[ $rc = 0 ] && [ "$p18" -ge 1 ] && [ "$b18" -ge 1 ] && [ "${a18:-0}" = 0 ]
step $? "mode 4 probe: $res; probe lines $p18 (want >= 1), narrow barrier logged $b18 (want >= 1), added ${a18:-0} (want 0); $(grep -o 'probe: +1 .*' "$log" | head -1 | cut -c1-120)"
#   17p mode 3 from a game's built-in preset (server/presets_builtin.inc rows such as RE Village's on Mali-G925 name
#      VKBRIDGE_DISPATCH_BARRIER=3 + _HASHES with nothing in <cache dir>/env): the preset's app gets 40 added and the per-hash line,
#      another app id gets none, and the preset line names both keys (from built-in).
fk="4242@llvmpipe:VKBRIDGE_DISPATCH_BARRIER=3 VKBRIDGE_DISPATCH_BARRIER_HASHES=${h1:-h-0}"
VKBRIDGE_PRESET_FAKE_BUILTIN="$fk" start
SteamAppId=4242 run 40 two
a17=$(grep -o 'dispatch barrier: device [0-9]*: [0-9]* added in all' "$log" | awk '{print $5}')
c17=$(grep -c "dispatch barrier: device [0-9]*: ${h1:-x}: 40 dispatches, 40 barriers after them" "$log")
p17=$(grep -c "preset for steam4242: VKBRIDGE_DISPATCH_BARRIER=3 VKBRIDGE_DISPATCH_BARRIER_HASHES=${h1:-x} (from built-in)" "$log")
r17=$rc
VKBRIDGE_PRESET_FAKE_BUILTIN="$fk" start
SteamAppId=4343 run 40 two
o17=$(grep -o 'dispatch barrier: device [0-9]*: [0-9]* added in all' "$log" | awk '{print $5}')
[ $r17 = 0 ] && [ $rc = 0 ] && [ -n "$h1" ] && [ "$a17" = 40 ] && [ "$c17" = 1 ] && [ "$p17" -ge 1 ] && [ -z "$o17" -o "$o17" = 0 ]
step $? "mode 3 from a built-in preset: app 4242 ${a17:-none} added (want 40), count line $c17, preset line $p17; app 4343 ${o17:-none} added (want none)"
# 19 mode 5: 'rep' = 3 dispatches of one pipeline back to back, no barrier/bind: 2 added a frame (80 in 40), one chain a frame + its first
#    count line; 'two cc' (another pipeline, an app barrier between) and 'two' (another pipeline) add none.
start VKBRIDGE_DISPATCH_BARRIER=5 VKBRIDGE_DISPATCH_BARRIER_GPUS=llvmpipe
run 40 rep
a19=$(grep -o 'dispatch barrier: device [0-9]*: [0-9]* added in all' "$log" | awk '{print $5}')
c19=$(grep -c 'dispatch barrier: device [0-9]*: mode 5: [0-9]* added, 1 chains' "$log")
start VKBRIDGE_DISPATCH_BARRIER=5 VKBRIDGE_DISPATCH_BARRIER_GPUS=llvmpipe
run 40 two cc
b19=$(grep -o 'dispatch barrier: device [0-9]*: [0-9]* added in all' "$log" | awk '{print $5}')
start VKBRIDGE_DISPATCH_BARRIER=5 VKBRIDGE_DISPATCH_BARRIER_GPUS=llvmpipe
run 40 two
d19=$(grep -o 'dispatch barrier: device [0-9]*: [0-9]* added in all' "$log" | awk '{print $5}')
[ $rc = 0 ] && [ "$a19" = 80 ] && [ "$c19" = 1 ] && [ "${b19:-0}" = 0 ] && [ "${d19:-0}" = 0 ]
step $? "mode 5: rep ${a19:-none} added (want 80), first chain line $c19 (want 1); two+cc ${b19:-0} (want 0); two ${d19:-0} (want 0); $res"
if [ $fails = 0 ]; then echo "OK: $steps steps"; else echo "FAILED: $fails of $steps steps"; exit 1; fi
