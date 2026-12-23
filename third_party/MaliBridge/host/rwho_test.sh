#!/bin/bash
# RWHO (VKBRIDGE_RWHO=1, diagnostic, off by default; server_rwho.c): for a GPU READ fault the driver logs, which pipelines ran and
# which pushed values equal the faulting address. Why: the READ fault family on Mali r49p1 (G925 RE8 gameplay, RE4, Elden Ring;
# G720 MC7 Tokyo Xtreme Racer): 'sideband(<VA>), status(...2c1)' where <VA> is a float value (0x3dccccc0 ~ 0.1f), the hypothesis
# being a shader that loads a 64-bit address from the wrong slot (vkd3d-proton pushes every root CBV/SRV/UAV address at the start
# of the push block on Mali). The host has no such driver: VKBRIDGE_TEST_DRIVER_LOG=<list>:<tag>:<text> hands <text> to the
# server's log reader after the device's submissions in <list>; '{bda}' in <text> = the last buffer device address handed out
# + 0x40. LAVAPIPE ONLY. The program (rwho_check) pushes 0.1f with a zero high word at push byte 16 and a real device address at
# byte 8, in bytes its shader never reads.
#   1  READ at 0x3dccccc0 after the gated submission: one rwho record naming that submission as running, its command buffer's
#      compute pipeline with its stage hash, the push at byte 16 as a 'line' match (0x000000003dcccccd), a base rate line, a
#      buffers line (no buffer holds it), the install line; the program ends OK;
#   2  READ at {bda}: the buffer that holds it named (live), and the push at byte 8 as a 'base+off' match;
#   3  a WRITE status (...3c1) at the same address: no rwho record;
#   4  the switch off: no rwho line at all (and no install line);
#   5  bounded: 20 READ lines 0 ms apart with VKBRIDGE_RWHO_MAX=3: 3 records, then one line saying no more.
# 6 the game's device after other processes' (re8 R1 on the G925 tablet: Steam, steamwebhelper, gldriverquery, mangoapp and
#      explorer.exe made 50 devices before re8.exe's; the 16 slots were full and re8's device had no record): another program
#      (steamhelper, a symlink to rwho_check) makes and destroys 20 devices, then keeps 17; rwho_check's device then gets its
#      install line and its record as in step 1;
#   7  the same with VKBRIDGE_RWHO_PROC=other.exe,rwho_check: only rwho_check's device gets the hooks (one install line, a line
#      saying steamhelper's devices are not recorded), its record as in step 1.
# 8 a command buffer recorded once and submitted again (re8 RW2 on the G925 tablet: in all 64 READ records the same two
#      command buffers were in flight, '0 event(s) since its begin (its begin is older than the ring)' even with a 262144 ring):
#      rwho_check resub records the dispatch once, submits it 4 times, runs 1200 pushes (VKBRIDGE_RWHO_RING=1000: a 1024 ring),
#      then submits the dispatch a 5th time behind the gate, where the READ line comes. Its record names, for that command buffer,
#      its last recording: begun 1 time, submitted 5 times since (4 resubmissions without re-recording), made in the app's
#      vkAllocateCommandBuffers with its pool from the app's vkCreateCommandPool, 1 pipeline bind (its stage hash, made in the
#      app's vkCreateComputePipelines), 1 descriptor-set bind, 2 pushes of 32 bytes, the pushed device address at byte 8 inside
#      the buffer, and that a pushed value may lie on the VA's 64-byte line; the client's own timeline mirror command buffer in the
#      same submission (recorded once with SIMULTANEOUS_USE, resubmitted) is named as that.
# Prints one line per step and "OK: ..." / "FAILED: ..." last.
cd "$(dirname "$0")"
out=${VKB_OUT:-$PWD/out}
icd=${VKB_HOST_ICD:-/usr/share/vulkan/icd.d/lvp_icd.json}
work=$(mktemp -d)
srv=
trap '[ -n "$srv" ] && kill $srv 2>/dev/null; rm -f "$work"/*.sock; [ -n "$KEEP" ] && echo "kept $work" || rm -rf "$work"' EXIT
fails=0 steps=0
step() { steps=$((steps+1)); if [ "$1" = 0 ]; then echo "  ok   $2"; else echo "  FAIL $2"; fails=$((fails+1)); fi; }

start() {
  local name=$1; shift
  sock=$work/$name.sock
  mkdir -p "$work/r-$name"
  env VKBRIDGE_PROBE=0 VKBRIDGE_REPORT_DIR="$work/r-$name" "$@" VK_DRIVER_FILES="$icd" VK_ICD_FILENAMES= \
      "$out/vkbridge-server" --socket "$sock" --log "$work/$name.log" --cache-dir "$work/c-$name" >/dev/null 2>&1 &
  srv=$!
  for _ in $(seq 50); do [ -S "$sock" ] && break; sleep 0.1; done
}
client() { VKBRIDGE_SOCKET=$sock VK_DRIVER_FILES=$out/vkbridge_icd.json VK_ICD_FILENAMES= timeout 60 "$@"; }
stop() { kill $srv 2>/dev/null; wait $srv 2>/dev/null; srv=; }
rw() { grep "rwho, device" "$work/$1.log" | sed 's/.*vkbridge-server . //'; }
READ='==>[WARN] sideband(0x3dccccc0), status(0x10002c1)'

# 1 the pushed float named
start read VKBRIDGE_RWHO=1 "VKBRIDGE_TEST_DRIVER_LOG=2:mali:$READ"
client "$out/rwho_check" >"$work/read.out" 2>&1; r=$?
sleep 0.8
L=$work/read.log
pipe=$(grep -o 'compute pipeline 0x[0-9a-f]*' "$work/read.out" | grep -o '0x[0-9a-f]*')
nhead=$(grep -c "rwho, device [0-9]* (pid [0-9]*, rwho_check): READ fault at 0x3dccccc0" "$L")
echo "  step 1: $nhead record(s); $(rw read | grep -m1 'MATCH' | cut -c1-300)"
[ $r = 0 ] && kill -0 $srv 2>/dev/null && [ "$nhead" = 1 ] &&
  grep -q "device [0-9]*: rwho on (VKBRIDGE_RWHO=1)" "$L" &&
  grep -q "rwho, device [0-9]* (pid [0-9]*, rwho_check): READ fault at 0x3dccccc0 (status 0x10002c1, access read" "$L" &&
  rw read | grep -Eq "submission [0-9]+ \(running: its timeline [0-9a-fx]+ at 1, its signal 2 not reached\), command buffer 0x[0-9a-f]+: [0-9]+ event\(s\) since its begin, 2 push\(es\); pipelines: compute pipeline $pipe \(cs h-[0-9a-f]{16}, made (in|for) the app's vkCreateComputePipelines[^)]*\)" &&
  rw read | grep -Eq "MATCH line: push byte 16 holds 0x000000003dcccccd \(64-bit; a push of 24 bytes at byte 8, layout 0x[0-9a-f]+, stages 0x20\) while compute pipeline $pipe \(cs h-[0-9a-f]{16}, made (in|for) the app's vkCreateComputePipelines[^)]*\) was bound" &&
  rw read | grep -Eq "base rate: [0-9]+ of [0-9]+ push event\(s\) in the whole ring hold a matching value" &&
  rw read | grep -q "buffers: no buffer handed out holds 0x3dccccc0" &&
  ! grep -q "rwho, device .* WRITE" "$L"
step $? "1 READ at a pushed float: the running submission, its pipeline and the push named ($(tail -1 "$work/read.out"))"
stop

# 2 the address inside a real buffer
start bda VKBRIDGE_RWHO=1 "VKBRIDGE_TEST_DRIVER_LOG=2:mali:==>[WARN] sideband({bda}), status(0x10002c1)"
client "$out/rwho_check" >"$work/bda.out" 2>&1; r=$?
sleep 0.8
bda=$(grep -o 'at device address 0x[0-9a-f]*' "$work/bda.out" | grep -o '0x[0-9a-f]*')
buf=$(grep -o 'buffer 0x[0-9a-f]* at device' "$work/bda.out" | grep -o '0x[0-9a-f]*')
va=$(printf '%#x' $((bda + 0x40)))
echo "  step 2: bda $bda va $va: $(rw bda | grep -m1 'buffers:' | cut -c1-240)"
[ $r = 0 ] && [ -n "$bda" ] &&
  rw bda | grep -q "READ fault at $va " &&
  rw bda | grep -q "buffers: $va is inside buffer $buf (4096 bytes, usage 0x[0-9a-f]*, device address $bda + 0x40, live)" &&
  rw bda | grep -Eq "MATCH base\+off: push byte 8 holds $(printf '0x%016x' $bda) \(64-bit; a push of 24 bytes at byte 8"
step $? "2 READ inside a buffer: the buffer and the pushed address named ($(tail -1 "$work/bda.out"))"
stop

# 3 a WRITE status: not RWHO's
start write VKBRIDGE_RWHO=1 "VKBRIDGE_TEST_DRIVER_LOG=2:mali:==>[WARN] sideband(0x3dccccc0), status(0x10003c1)"
client "$out/rwho_check" >"$work/write.out" 2>&1; r=$?
sleep 0.5
[ $r = 0 ] && grep -q "rwho on (VKBRIDGE_RWHO=1)" "$work/write.log" && ! grep -q "rwho, device [0-9]* (pid" "$work/write.log"
step $? "3 WRITE status: no rwho record ($(tail -1 "$work/write.out"))"
stop

# 4 off
start off "VKBRIDGE_TEST_DRIVER_LOG=2:mali:$READ"
client "$out/rwho_check" >"$work/off.out" 2>&1; r=$?
sleep 0.5
[ $r = 0 ] && ! grep -Eq "rwho on|rwho, device|rwho summary|rwho: " "$work/off.log"
step $? "4 the switch off: no rwho line ($(tail -1 "$work/off.out"))"
stop

# 5 bounded
start many VKBRIDGE_RWHO=1 VKBRIDGE_RWHO_MAX=3 VKBRIDGE_TEST_FAULT_BURST_MS=0 "VKBRIDGE_TEST_DRIVER_LOG=1-20:mali:$READ"
client "$out/lost_check" 20 0 0 cb >"$work/many.out" 2>&1
sleep 1
nrec=$(grep -c "rwho, device [0-9]* (pid" "$work/many.log")
[ "$nrec" = 3 ] && [ "$(grep -c "rwho: 3 records written this run, no more" "$work/many.log")" = 1 ] && kill -0 $srv 2>/dev/null
step $? "5 bounded: $nrec records for 20 READ lines, then one line: $(grep -m1 'rwho: ' "$work/many.log" | sed 's/.*vkbridge-server . //')"
stop

# 6, 7 the game's device after 37 of other processes
held() { # $1 name: steamhelper makes and destroys 20 devices, keeps 17 until rwho_check ended
  ln -sf "$out/rwho_check" "$work/steamhelper"; rm -f "$work/stop"
  client "$work/steamhelper" hold 17 20 "$work/stop" >"$work/$1-held.out" 2>&1 &
  hp=$!
  for _ in $(seq 100); do grep -q "^held" "$work/$1-held.out" && break; sleep 0.1; done
  client "$out/rwho_check" >"$work/$1.out" 2>&1; r=$?
  sleep 0.8
  touch "$work/stop"; wait $hp; hr=$?
}
rec_ok() { # $1 name: the target's record as in step 1
  local L=$work/$1.log pipe
  pipe=$(grep -o 'compute pipeline 0x[0-9a-f]*' "$work/$1.out" | grep -o '0x[0-9a-f]*')
  [ $r = 0 ] && [ $hr = 0 ] && grep -q "^held 17" "$work/$1-held.out" && kill -0 $srv 2>/dev/null &&
    [ "$(grep -c "rwho, device [0-9]* (pid [0-9]*, rwho_check): READ fault at 0x3dccccc0 (status 0x10002c1, access read" "$L")" = 1 ] &&
    rw $1 | grep -Eq "MATCH line: push byte 16 holds 0x000000003dcccccd \(64-bit; a push of 24 bytes at byte 8, layout 0x[0-9a-f]+, stages 0x20\) while compute pipeline $pipe \(cs h-[0-9a-f]{16}, made (in|for) the app's vkCreateComputePipelines[^)]*\) was bound"
}
start crowd VKBRIDGE_RWHO=1 "VKBRIDGE_TEST_DRIVER_LOG=2:mali:$READ"
held crowd
non=$(grep -c "rwho on (VKBRIDGE_RWHO=1)" "$work/crowd.log")
nrec=$(grep -c "rwho, device [0-9]* (pid [0-9]*, rwho_check): READ fault" "$work/crowd.log")
echo "  step 6: $non install line(s) (20 made-and-destroyed + 17 kept + rwho_check's), $nrec rwho_check record(s); $(grep -m1 'rwho: ' "$work/crowd.log" | sed 's/.*vkbridge-server . //' | cut -c1-200)"
rec_ok crowd && [ "$non" = 38 ] && ! grep -q "rwho: device past" "$work/crowd.log"
step $? "6 the game's device after 20 made-and-destroyed and 17 kept of another process: recorded ($non install lines; $(tail -1 "$work/crowd.out"))"
stop

start proc VKBRIDGE_RWHO=1 VKBRIDGE_RWHO_PROC=other.exe,rwho_check "VKBRIDGE_TEST_DRIVER_LOG=2:mali:$READ"
held proc
non=$(grep -c "rwho on (VKBRIDGE_RWHO=1)" "$work/proc.log")
nskip=$(grep -c "rwho: a device of steamhelper (pid [0-9]*) not recorded: not in VKBRIDGE_RWHO_PROC=other.exe,rwho_check" "$work/proc.log")
echo "  step 7: $non install line(s), $nskip not-recorded line(s)"
rec_ok proc && [ "$non" = 1 ] && [ "$nskip" -ge 1 ]
step $? "7 VKBRIDGE_RWHO_PROC=other.exe,rwho_check: only rwho_check's device hooked and recorded ($non install line(s), $nskip skip line(s); $(tail -1 "$work/proc.out"))"
stop

# 8 a command buffer recorded once, submitted 5 times; the READ line while the 5th runs
start resub VKBRIDGE_RWHO=1 VKBRIDGE_RWHO_RING=1000 "VKBRIDGE_TEST_DRIVER_LOG=7:mali:$READ"
client "$out/rwho_check" resub >"$work/resub.out" 2>&1; r=$?
sleep 0.8
pipe=$(grep -o 'compute pipeline 0x[0-9a-f]*' "$work/resub.out" | grep -o '0x[0-9a-f]*')
bda=$(grep -o 'at device address 0x[0-9a-f]*' "$work/resub.out" | grep -o '0x[0-9a-f]*')
buf=$(grep -o 'buffer 0x[0-9a-f]* at device' "$work/resub.out" | grep -o '0x[0-9a-f]*')
cbline=$(rw resub | grep -m1 "its begin is older than the ring")
cbh=$(echo "$cbline" | grep -o 'command buffer 0x[0-9a-f]*' | grep -o '0x[0-9a-f]*')
echo "  step 8: cb ${cbh:-none}; $(rw resub | grep -m1 'its last recording: begun' | sed 's/.*its last/its last/' | cut -c1-330)"
rw resub | grep -E "submission [0-9]+ .*command buffer|its last recording" | sed 's/^/          /' | cut -c1-400
[ $r = 0 ] && [ -n "$cbh" ] && kill -0 $srv 2>/dev/null &&
  [ "$(grep -c "rwho, device [0-9]* (pid [0-9]*, rwho_check): READ fault at 0x3dccccc0" "$work/resub.log")" = 1 ] &&
  rw resub | grep -A3 "command buffer $cbh: 0 event(s) since its begin (its begin is older than the ring)" | grep -Eq "its last recording: begun 1 time\(s\), the last [0-9.]+ s before the line, in the app's vk[A-Za-z0-9]+; submitted 5 time\(s\) since \(4 resubmission\(s\) without re-recording\), 5 in all; command buffer made in the app's vkAllocateCommandBuffers, its pool in the app's vkCreateCommandPool" &&
  rw resub | grep -A3 "command buffer $cbh: 0 event" | grep -Eq "its last recording holds: 1 pipeline bind\(s\) \(compute pipeline $pipe \(cs h-[0-9a-f]{16}, made (in|for) the app's vkCreateComputePipelines[^)]*\)\), 1 descriptor-set bind\(s\) \(set 0x[0-9a-f]+\), 2 push\(es\) of 32 byte\(s\)" &&
  rw resub | grep -q "the shape of the client's own fence/timeline mirror command buffer (client/syncmirror.c" &&
  rw resub | grep -A3 "command buffer $cbh: 0 event" | grep -Eq "its last recording's pushed device addresses \(1 in all\): $(printf '0x%016x' $bda) at byte 8 \(inside buffer $buf \+ 0x0, live\); the VA 0x3dccccc0: a pushed value may lie on its 64-byte line"
step $? "8 a command buffer recorded once, submitted 5 times: its last recording named while the 5th runs ($(tail -1 "$work/resub.out"))"
stop

if [ $fails = 0 ]; then echo "OK: $steps steps"; else echo "FAILED: $fails of $steps steps"; fi
[ $fails = 0 ]
