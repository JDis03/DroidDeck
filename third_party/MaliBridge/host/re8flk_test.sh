#!/bin/bash
# RE Village flicker: the per-hash chain probe, the descriptor tracking behind it, arms W-A..W-E
# (VKBRIDGE_DISPATCH_BARRIER 7-12) and the GPU gate of the repeat-dispatch family, on tests/drawsig_check 'bind' (vkd3d-proton's
# bindless shape: chain A = 4 dispatches of pipeline 1, each reading what the one before wrote (3 read-after-write edges); chain B =
# 4 dispatches of pipeline 2, independent; no barrier or bind inside either; 40 frames):
#   1  shapekey_unit: the k- key keeps through id renumbering / an added capability and type, moves with the body or workgroup;
#   2  VKBRIDGE_CHAIN_PROBE=1 + mode 6 (the old probe's mode): one sampled chain for EACH of the two compute hashes (the 11-20 probe:
#      one chain every 3 s a device, the first in the command buffer: chain B never); headers carry k- = the unit's keys;
#   3  the same, mode 0: chain A's end line '3 edge(s) with a hazard (RAW 3', chain B's '0 edge(s) ... 3 independent'; dispatch lines
#      name the uniform/storage buffers behind each push word (the copied, newest descriptor of each heap slot);
#   4  the SPIR-V file: VKBRIDGE_CHAIN_PROBE_SPV=k-<A> saves module A once (8 + 24 + 140 bytes); _SPV_MAX=100 saves nothing;
#   5  mode 7 (W-E, a barrier only on a seen hazard): 120 added (chain A's 3 a frame), 0 in chain B;
#   6  mode 8 (W-A exec-only) and 9 (W-B barrier2 storage-write -> sampled-read): 240 added each (mode 6's placement) + its shape line;
#   7  mode 10 (W-C light, listed only): HASHES=k-<A> 120, HASHES=h-<B> 120, no list 0; modes 11/12 with k-<A>: 120 each;
#   8  gate: mode 6 with no VKBRIDGE_DISPATCH_BARRIER_GPUS on lavapipe (default Mali-G925 only): 0 added + the 'not on this GPU' line;
#      =llvmpipe: 240; mode 10 + k-<A> on the default gate: 0;
#  10  mode 13/14 (see the step); run before step 9
#  11  mode 15 learn-then-stop (see the step)
#  12  VK_WHOLE_SIZE on placed buffers (see the step)
#   9  nothing named: no 'chain probe' / 'descriptor tracking' line (off = nothing installed).
# Lavapipe by default (VKB_HOST_ICD overrides). Prints one line per step and "OK: ..." / "FAILED: ..." last.
cd "$(dirname "$0")"
out=${VKB_OUT:-$PWD/out}
work=$(mktemp -d)
cache=$work/c
mkdir -p "$cache"
sock=${XDG_RUNTIME_DIR:-/tmp}/vkbridge-re8flk-$$.sock
log=$work/server.log
srv=
start() {
  [ -n "$srv" ] && kill $srv 2>/dev/null && wait $srv 2>/dev/null
  rm -f "$sock"
  : > "$log"
  : > "$cache/env"
  for kv in "$@"; do printf '%s\n' "$kv" >> "$cache/env"; done
  env -u VKBRIDGE_FAKE_MISSING -u VKBRIDGE_HIDE_EXTS -u VKBRIDGE_FAKE_API -u VKBRIDGE_MODE -u VKBRIDGE_DRAWSIG -u VKBRIDGE_DISPATCH_BARRIER \
      -u VKBRIDGE_DISPATCH_BARRIER_PROC -u VKBRIDGE_DISPATCH_BARRIER_HASHES -u VKBRIDGE_DISPATCH_STATS_S -u VKBRIDGE_DISPATCH_BARRIER_GPUS \
      -u VKBRIDGE_CHAIN_PROBE -u VKBRIDGE_CHAIN_PROBE_HASHES -u VKBRIDGE_CHAIN_PROBE_N -u VKBRIDGE_CHAIN_PROBE_SPV -u VKBRIDGE_CHAIN_PROBE_SPV_MAX \
      -u VKBRIDGE_DESC_TRACK \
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
added() { grep -o 'dispatch barrier: device [0-9]*: [0-9]* added in all' "$log" | awk '{s+=$5} END {print s+0}'; }
G=VKBRIDGE_DISPATCH_BARRIER_GPUS=llvmpipe

#   1
cc -O1 -I../server -o "$work/shapekey_unit" ../tests/shapekey_unit.c 2>"$work/cc.log" && "$work/shapekey_unit" >"$work/unit.log" 2>&1
u=$?
cc -O1 -I../server -I../tests -o "$work/spvaccess_unit" ../tests/spvaccess_unit.c 2>>"$work/cc.log" && "$work/spvaccess_unit" >"$work/acc.log" 2>&1 || u=1
ka=$(grep -o 'keys k-[0-9a-f]* k-[0-9a-f]*' "$work/unit.log" | awk '{print $2}')
kb=$(grep -o 'keys k-[0-9a-f]* k-[0-9a-f]*' "$work/unit.log" | awk '{print $3}')
[ $u = 0 ] && [ -n "$ka" ] && [ -n "$kb" ]
step $? "shapekey_unit: $(tail -1 "$work/unit.log") ($ka $kb); spvaccess_unit: $(tail -1 "$work/acc.log") ($(grep '^hangdisp:' "$work/acc.log"))"

#   2
start VKBRIDGE_CHAIN_PROBE=1 VKBRIDGE_DISPATCH_BARRIER=6 $G
run 40 bind
hd=$(grep -c 'chain probe: device [0-9]*: .*chain .*2nd dispatch\|chain probe: device [0-9]*: a chain of pipeline' "$log")
hA=$(grep -c "chain probe: device [0-9]*: h-[0-9a-f]* (${ka:-x}) pipeline" "$log")
hB=$(grep -c "chain probe: device [0-9]*: h-[0-9a-f]* (${kb:-x}) pipeline" "$log")
hBn=$(grep -o "chain probe: device [0-9]*: h-[0-9a-f]* (${kb:-x}) pipeline" "$log" | head -1 | grep -o 'h-[0-9a-f]*')
hAn=$(grep -o "chain probe: device [0-9]*: h-[0-9a-f]* (${ka:-x}) pipeline" "$log" | head -1 | grep -o 'h-[0-9a-f]*')
[ $rc = 0 ] && [ "$hd" = 2 ] && [ "$hA" = 1 ] && [ "$hB" = 1 ]
step $? "probe per hash (mode 6): $res; chain headers $hd (want 2: one per hash), A $hA (want 1), B $hB (want 1) ${hBn:-}"

#   3
start VKBRIDGE_CHAIN_PROBE=1 VKBRIDGE_DISPATCH_BARRIER=0
run 40 bind
eA=$(grep -c "chain probe: device [0-9]*: h-[0-9a-f]* (${ka:-x}) chain ended (.*) after 4 dispatches: 3 edge(s) with a hazard (RAW 3, WAR 0, WAW 0), 0 independent, 0 unknown; 0 image(s), 5 buffer(s)" "$log")
eB=$(grep -c "chain probe: device [0-9]*: h-[0-9a-f]* (${kb:-x}) chain ended (.*) after 4 dispatches: 0 edge(s) with a hazard (RAW 0, WAR 0, WAW 0), 3 independent, 0 unknown; 0 image(s), 5 buffer(s)" "$log")
dl=$(grep -c 'chain probe: device [0-9]*: h-[0-9a-f]* dispatch [0-9]*: groups [1-4] 1 1 | push 0x[0-9a-f]* 0x[0-9a-f]* | \[w0 0x[0-9a-f]*: set 0 b1 ubo buf 0x[0-9a-f]* off 0 size 256\] \[w1 0x[0-9a-f]*: set 0 b0 ssbo buf 0x[0-9a-f]* off 0 size 256 W\]' "$log")
ln=$(grep -c 'chain probe: device [0-9]*: 32 descriptor writes, 24 copies (0 from elements not seen)' "$log")
[ $rc = 0 ] && [ "$eA" = 1 ] && [ "$eB" = 1 ] && [ "$dl" = 8 ] && [ "$ln" -ge 1 ]
step $? "probe verdicts (mode 0): $res; A end line $eA (want 1: 3 RAW), B end line $eB (want 1: 3 independent), resolved dispatch lines $dl (want 8), count line $ln; $(grep -o 'chain probe: device [0-9]*: h-[0-9a-f]* dispatch 2: .*' "$log" | head -1 | cut -c1-230)"

#   4
start VKBRIDGE_CHAIN_PROBE=1 VKBRIDGE_CHAIN_PROBE_SPV=${ka:-k-0}
run 4 bind
f4=$(stat -c %s "$cache/chainprobe-spirv.bin" 2>/dev/null); m4=$(head -c 8 "$cache/chainprobe-spirv.bin" 2>/dev/null)
s4=$(grep -c "chain probe: module h-[0-9a-f]* (${ka:-x}) saved, 140 bytes" "$log")
rm -f "$cache/chainprobe-spirv.bin"
start VKBRIDGE_CHAIN_PROBE=1 VKBRIDGE_CHAIN_PROBE_SPV=${ka:-k-0} VKBRIDGE_CHAIN_PROBE_SPV_MAX=100
run 4 bind
g4=$(stat -c %s "$cache/chainprobe-spirv.bin" 2>/dev/null); w4=$(grep -c 'chain probe: module .* not saved' "$log")
[ $rc = 0 ] && [ "$f4" = 172 ] && [ "$m4" = VKBCPSV1 ] && [ "$s4" = 1 ] && [ -z "$g4" ] && [ "$w4" = 1 ]
step $? "SPIR-V file: ${f4:-none} bytes (want 172), magic '$m4', saved line $s4; cap 100: file ${g4:-none} (want none), not-saved line $w4"

#   5
start VKBRIDGE_DISPATCH_BARRIER=7 VKBRIDGE_DISPATCH_STATS_S=0 $G
run 40 bind
a5=$(added)
bA5=$(grep -c "dispatch hashes: device [0-9]*: in all: .*(${ka:-x})=160/120" "$log"); bB5=$(grep -c "dispatch hashes: device [0-9]*: in all: .*(${kb:-x})=160/0" "$log")
[ $rc = 0 ] && [ "$a5" = 120 ] && [ "$bA5" = 1 ] && [ "$bB5" = 1 ]
step $? "mode 7 (W-E): $res; $a5 added (want 120), A 160/120 $bA5, B 160/0 $bB5"

#   6
start VKBRIDGE_DISPATCH_BARRIER=8 $G
run 40 bind
a6=$(added); s6=$(grep -c 'dispatch barrier: device [0-9]*: mode 8 barrier: vkCmdPipelineBarrier compute -> compute, no memory barrier (execution only)' "$log")
start VKBRIDGE_DISPATCH_BARRIER=9 $G
run 40 bind
b6=$(added); t6=$(grep -c 'dispatch barrier: device [0-9]*: mode 9 barrier: vkCmdPipelineBarrier2 compute shader -> compute shader, memory shader-storage-write (0x400000000) -> shader-sampled-read (0x100000000)' "$log")
[ $rc = 0 ] && [ "$a6" = 240 ] && [ "$s6" = 1 ] && [ "$b6" = 240 ] && [ "$t6" = 1 ]
step $? "mode 8 (W-A): $a6 added (want 240), shape line $s6; mode 9 (W-B): $b6 added (want 240), shape line $t6"

#   7
start VKBRIDGE_DISPATCH_BARRIER=10 VKBRIDGE_DISPATCH_BARRIER_HASHES=${ka:-k-0} $G
run 40 bind
a7=$(added)
start VKBRIDGE_DISPATCH_BARRIER=10 VKBRIDGE_DISPATCH_BARRIER_HASHES=${hBn:-h-0} $G
run 40 bind
b7=$(added)
start VKBRIDGE_DISPATCH_BARRIER=10 $G
run 40 bind
c7=$(added)
start VKBRIDGE_DISPATCH_BARRIER=11 VKBRIDGE_DISPATCH_BARRIER_HASHES=${ka:-k-0} $G
run 40 bind
d7=$(added)
start VKBRIDGE_DISPATCH_BARRIER=12 VKBRIDGE_DISPATCH_BARRIER_HASHES=${ka:-k-0} $G
run 40 bind
e7=$(added)
[ $rc = 0 ] && [ "$a7" = 120 ] && [ "$b7" = 120 ] && [ "$c7" = 0 ] && [ "$d7" = 120 ] && [ "$e7" = 120 ]
step $? "mode 10 (W-C): k-A $a7 (want 120), h-B $b7 (want 120), no list $c7 (want 0); mode 11 k-A $d7, mode 12 k-A $e7 (want 120 each)"

#   8
start VKBRIDGE_DISPATCH_BARRIER=6
run 40 bind
a8=$(added); g8=$(grep -c 'dispatch barrier: device [0-9]*: mode 6 is for VKBRIDGE_DISPATCH_BARRIER_GPUS=Mali-G925 only: none added on llvmpipe' "$log")
start VKBRIDGE_DISPATCH_BARRIER=6 $G
run 40 bind
b8=$(added)
start VKBRIDGE_DISPATCH_BARRIER=10 VKBRIDGE_DISPATCH_BARRIER_HASHES=${ka:-k-0}
run 40 bind
c8=$(added)
[ $rc = 0 ] && [ "$a8" = 0 ] && [ "$g8" -ge 1 ] && [ "$b8" = 240 ] && [ "$c8" = 0 ]
step $? "gate: default $a8 added (want 0), gate line $g8; =llvmpipe $b8 (want 240); mode 10 k-A default gate $c8 (want 0)"

# 10 mode 13 (pattern: barrier2 only on a read-after-write / write-after-read in a repeat; RE Village flicker run 2): 'bind' 120 (chain A's 3 RAW a
#     frame); the test's modules are empty (no SPIR-V access to read), so a storage buffer counts as read AND written (the safe side):
#     'bind bindwaw' (chain B writes Y[0] every dispatch) then 240 under 13 as under 7 (the write-after-write-only skip needs the
#     module's own access, shown by spvaccess_unit in step 1); mode 14 (also across pipelines) 'bind bindwaw bindx' 280 = 13's 240
#     + 1 a frame (B's first dispatch reads what A's last wrote); the shape line is mode 9's barrier2; GPU gate: 0 on the default list
start VKBRIDGE_DISPATCH_BARRIER=13 $G
run 40 bind
a10=$(added); s10=$(grep -c 'dispatch barrier: device [0-9]*: mode 13 barrier: vkCmdPipelineBarrier2 compute shader -> compute shader, memory shader-storage-write (0x400000000) -> shader-sampled-read (0x100000000)' "$log")
start VKBRIDGE_DISPATCH_BARRIER=13 $G
run 40 bind bindwaw
b10=$(added)
start VKBRIDGE_DISPATCH_BARRIER=7 $G
run 40 bind bindwaw
c10=$(added)
start VKBRIDGE_DISPATCH_BARRIER=14 $G
run 40 bind bindwaw bindx
d10=$(added)
start VKBRIDGE_DISPATCH_BARRIER=13 $G
run 40 bind bindwaw bindx
e10=$(added)
start VKBRIDGE_DISPATCH_BARRIER=13
run 40 bind
f10=$(added)
[ $rc = 0 ] && [ "$a10" = 120 ] && [ "$s10" = 1 ] && [ "$b10" = 240 ] && [ "$c10" = 240 ] && [ "$d10" = 280 ] && [ "$e10" = 240 ] && [ "$f10" = 0 ]
step $? "mode 13/14: bind $a10 (want 120) shape $s10; bindwaw 13 $b10 / 7 $c10 (want 240 each: storage = read+write without module access); bindwaw+bindx 14 $d10 (want 280) vs 13 $e10 (want 240); default gate $f10 (want 0)"

# 11 mode 15 (learn, then stop; RE Village flicker run 3: tracking alone cost ~22 % fps): LEARN_S=0.3, LEARN_CHAINS=4, 300 frames 'bind': the
#     learning-ended line (1 hazard, 1 independent, 0 pending, tracking OFF), the file names H <A> and I <B>, 900 added (chain A's 3 a
#     frame in both phases); next start: the set loaded, NO 'descriptor tracking on' line, 120 in 40 frames; B's line taken out of the
#     file: B not learned -> its repeats barriered (240) + the line + 'P <B>' in the file; the start after loads P as a barrier and does
# NOT learn again (no tracking line, 240; run 4 on the G925 tablet: start B re-learned for 300 s); default
#     GPU list: 0 added, no tracking, no file.
L15="VKBRIDGE_DISPATCH_BARRIER=15 VKBRIDGE_LEARN_S=0.3 VKBRIDGE_LEARN_CHAINS=4"
start $L15 $G
run 300 bind
a11=$(added); e11=$(grep -c 'dispatch barrier: device [0-9]*: mode 15: learning ended after [0-9.]* s: 1 hazard, 1 independent, 0 pending (fewer than 4 chains); descriptor tracking OFF' "$log")
lf=$(ls "$cache"/mode15-*-drawsig_check.learn 2>/dev/null | head -1)
fh=$(grep -c "^H ${hAn:-x} " "$lf" 2>/dev/null); fi=$(grep -c "^I ${hBn:-x} " "$lf" 2>/dev/null)
start $L15 $G
run 40 bind
b11=$(added); l11=$(grep -c 'mode 15: learned set loaded from .*: 1 hazard, 1 independent, 0 pending (barrier) (no descriptor tracking this start' "$log"); t11=$(grep -c 'descriptor tracking on' "$log")
[ -n "$lf" ] && sed -i "/^I /d" "$lf"
start $L15 $G
run 40 bind
c11=$(added); n11=$(grep -c "mode 15: ${hBn:-x} not learned: the barrier; pending for the next start" "$log"); p11=$(grep -c "^P ${hBn:-x} " "$lf" 2>/dev/null)
start $L15 $G
run 40 bind
g11=$(grep -c 'mode 15: learned set loaded .*: 1 hazard, 0 independent, 1 pending (barrier) (no descriptor tracking this start' "$log"); r11=$(grep -c 'descriptor tracking on' "$log"); h11=$(added)
rm -f "$cache"/mode15-*.learn
start $L15
run 40 bind
d11=$(added); q11=$(grep -c 'descriptor tracking on' "$log"); f11=$(ls "$cache"/mode15-*.learn 2>/dev/null | wc -l)
[ $rc = 0 ] && [ "$a11" = 900 ] && [ "$e11" = 1 ] && [ "$fh" = 1 ] && [ "$fi" = 1 ] && [ "$b11" = 120 ] && [ "$l11" = 1 ] && [ "$t11" = 0 ] &&
  [ "$c11" = 240 ] && [ "$n11" -ge 1 ] && [ "$p11" = 1 ] && [ "$g11" = 1 ] && [ "$r11" = 0 ] && [ "$h11" = 240 ] && [ "$d11" = 0 ] && [ "$q11" = 0 ] && [ "$f11" = 0 ]
step $? "mode 15: learn run $a11 (want 900), ended line $e11, file H-A $fh I-B $fi; learned start $b11 (want 120) loaded $l11 tracking lines $t11 (want 0); B removed $c11 (want 240) not-learned $n11 P-B $p11; next start: pending kept as barrier, no relearn $g11 tracking $r11 (want 0) added $h11 (want 240); default gate $d11 added, tracking $q11, files $f11 (want 0 0 0)"

#  12 VK_WHOLE_SIZE ranges end at the buffer's end (run 4: open-ended ranges + buffers placed on one memory = false hazards, 7b34 H):
#     'bind bindwhole' = chain B's four Y buffers on ONE allocation, each written through a VK_WHOLE_SIZE storage descriptor: mode 13
#     120 (A only; B's writes are disjoint) - before the fix B's open ranges overlapped: 240
start VKBRIDGE_DISPATCH_BARRIER=13 $G
run 40 bind bindwhole
a12=$(added)
[ $rc = 0 ] && [ "$a12" = 120 ]
step $? "VK_WHOLE_SIZE on placed buffers: $res; mode 13 $a12 added (want 120)"

#   9
start
run 8 bind
n9=$(grep -c 'chain probe\|descriptor tracking' "$log")
[ $rc = 0 ] && [ "$n9" = 0 ]
step $? "nothing named: $res; chain probe lines $n9 (want 0)"

if [ $fails = 0 ]; then echo "OK: $steps steps"; else echo "FAILED: $fails of $steps steps"; exit 1; fi
