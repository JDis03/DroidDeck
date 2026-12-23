#!/bin/bash
# Player logs (Pixel 10 Pro XL, PowerVR D-Series DXT-48-1536, three installs): Steam's web helper faulted in the driver's
# template update ('CONTAINED driver crash: signal 11 (address 0x50) in vkbDescUpdateRaw ... vulkan.powervr.so+0x192420',
# also 0x70, 0x90) and the line could not say what the update held. Now the crash line names the update's set and
# template and each descriptor: NULL, a view destroyed N ms before, or a view not in the records (server_descrec.c).
# VKBRIDGE_TEST_CRASH_CMD=vkUpdateDescriptorSetWithTemplate VKBRIDGE_TEST_CRASH_ONCE=1: a client's template update reads 0x50
# at the driver boundary (server_crashctx.c). descrec_check writes 3 combined image samplers: live, NULL, destroyed.
#   1  the server lives and says it contained the fault in vkbDescUpdateRaw; the program sees its device lost;
#   2  the crash line says 'descriptor update: set ..., template ...: made ... 1 entry; 3 descriptor(s): 1 null, 1 destroyed view(s), 0 view(s) not in the records';
#   3  it names element 1 'view NULL' and element 2 'DESTROYED ... ms ago', and element 0 as live;
#   4  A/B: VKBRIDGE_DESCREC=0 - the same fault, no 'descriptor update:' line;
#   5  without a fault a valid template update goes on (no crash line).
# Prints one line per step and "OK: ..." / "FAILED: ..." last.
cd "$(dirname "$0")"
out=${VKB_OUT:-$PWD/out}
work=$(mktemp -d)
srv=
trap '[ -n "$srv" ] && kill $srv 2>/dev/null; rm -f "$work"/*.sock; [ -n "$KEEP" ] && echo "kept $work" || rm -rf "$work"' EXIT
fails=0 steps=0
step() { steps=$((steps+1)); if [ "$1" = 0 ]; then echo "  ok   $2"; else echo "  FAIL $2"; fails=$((fails+1)); fi; }
start() {
  local name=$1; shift
  sock=$work/$name.sock
  env VKBRIDGE_PROBE=0 "$@" VK_DRIVER_FILES=${VKB_HOST_ICD:-/usr/share/vulkan/icd.d/radeon_icd.json} VK_ICD_FILENAMES= \
      "$out/vkbridge-server" --socket "$sock" --log "$work/$name.log" --cache-dir "$work/c-$name" >/dev/null 2>&1 &
  srv=$!
  for _ in $(seq 50); do [ -S "$sock" ] && break; sleep 0.1; done
}
run() { VKBRIDGE_SOCKET=$sock VK_DRIVER_FILES=$out/vkbridge_icd.json VK_ICD_FILENAMES= timeout ${T:-60} "$out/descrec_check" "$@"; }
stop() { kill $srv 2>/dev/null; wait $srv 2>/dev/null; srv=; }
crash="VKBRIDGE_TEST_CRASH_ONCE=1 VKBRIDGE_TEST_CRASH_CMD=vkUpdateDescriptorSetWithTemplate"

start rec $crash
run lost >"$work/lost.out" 2>&1; r=$?
sleep 0.3
line=$(grep -m1 'CONTAINED driver crash: .* in vkbDescUpdateRaw' "$work/rec.log" | sed 's/.*vkbridge-server E //')
kill -0 $srv 2>/dev/null && [ -n "$line" ] && ! grep -q 'crashed with signal' "$work/rec.log" && [ $r = 0 ]
step $? "1 contained, device lost (exit $r): ${line:0:160}; $(tail -1 "$work/lost.out")"
d=$(grep -m1 'descriptor update: set' "$work/rec.log" | sed 's/.*vkbridge-server E *//')
echo "$d" | grep -q 'template 0x[0-9a-f]*: made [0-9]* ms ago by pid [0-9]*, 1 entry; 3 descriptor(s): 1 null, 1 destroyed view(s), 0 view(s) not in the records'
step $? "2 the update is described: ${d:-none}"
grep -q 'entry 0 binding 0 element 1 (type 1): view NULL' "$work/rec.log" &&
  grep -q 'entry 0 binding 0 element 2 (type 1): view 0x[0-9a-f]* of image 0x[0-9a-f]* .*DESTROYED [0-9]* ms ago' "$work/rec.log" &&
  grep -q 'entry 0 binding 0 element 0 (type 1): view 0x[0-9a-f]* of image .*, live' "$work/rec.log"
step $? "3 per element: $(grep 'entry 0 binding 0 element' "$work/rec.log" | sed 's/.*vkbridge-server E *//' | cut -c1-120 | tr '\n' '|')"
stop

start off $crash VKBRIDGE_DESCREC=0
run lost >"$work/off.out" 2>&1
sleep 0.3
grep -q 'CONTAINED driver crash: .* in vkbDescUpdateRaw' "$work/off.log" && ! grep -q 'descriptor update: set' "$work/off.log"
step $? "4 VKBRIDGE_DESCREC=0: contained, no update line ($(grep -c 'descriptor update' "$work/off.log") lines)"
stop

start ok
run ok >"$work/ok.out" 2>&1; r=$?
! grep -q 'CONTAINED driver crash' "$work/ok.log" && [ $r = 0 ]
step $? "5 a valid update goes on: $(tail -1 "$work/ok.out")"
stop

[ $fails = 0 ] && echo "OK: descrec_test $steps steps" || { echo "FAILED: descrec_test $fails of $steps"; }
[ $fails = 0 ]
