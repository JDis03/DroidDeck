#!/bin/bash
# DGFAST (2026-11-23): what VKBRIDGE_DESC_GROW=1 (server_descgrow.c) costs per vkUpdateDescriptorSets through the whole bridge on
# lavapipe, in the calls vkd3d-proton makes all the time (RE Village: B arms with only DESC_GROW were 0.5-1 fps lower on the
# G925 tablet and the G720 tablet). tests/dgspeed_check: one CPU-only heap set (tracked, small, not full) and one shader-visible set
# (never tracked); each case 2,000,000 calls of one descriptor (c-mt: 4 threads x 2,000,000).
#   1  balanced pairs (off on on off off on, a server each): client wall per call (to the last call's completion) and the
#      server's CPU per call (utime+stime, setup-only run subtracted), medians of 3; DESC_GROW=1 over off at most +10 % on c-cpu (copy from
#      the CPU heap, vkd3d's CopyDescriptors) and w-cpu (write into it, CreateShaderResourceView) wall, +5 % on w-gpu (no tracked
#      set in the call), +15 % server CPU on c-mt (its runs swing +-12 % here; before DGFAST +25..36 %)
#   2  race: c-mt while a 5th thread grows the CPU heap set to 1,000,000 by writes past its size: rc 0, grown to 1000000, no
#      'could not grow' (descgrow_unit step 2 checks the contents under a race; its ThreadSanitizer build the races)
# Prints one line per step and "OK: ..." / "FAILED: ..." last.
cd "$(dirname "$0")"
out=${VKB_OUT:-$PWD/out}
work=$(mktemp -d)
sock=${XDG_RUNTIME_DIR:-/tmp}/vkb-dgspd-$$.sock
srv=
stop() { [ -n "$srv" ] && kill -9 $srv 2>/dev/null && wait $srv 2>/dev/null; srv=; }
trap 'stop; rm -f "$sock"; [ -n "$KEEP" ] && echo "kept $work" || rm -rf "$work"' EXIT
trap 'exit 143' TERM INT HUP
start() { # start <name> [env...]
  local d=$work/$1
  shift
  stop
  rm -f "$sock"
  mkdir -p "$d/c"
  log=$d/server.log
  env -u VKBRIDGE_FAKE_MISSING -u VKBRIDGE_DESC_GROW -u VKBRIDGE_HIDE_EXTS -u VKBRIDGE_MODE "$@" \
      VK_DRIVER_FILES=${VKB_HOST_ICD:-/usr/share/vulkan/icd.d/lvp_icd.json} VK_ICD_FILENAMES= \
      "$out/vkbridge-server" --socket "$sock" --log "$log" --cache-dir "$d/c" >/dev/null 2>&1 &
  srv=$!
  for _ in $(seq 100); do [ -S "$sock" ] && break; kill -0 $srv 2>/dev/null || break; sleep 0.1; done
}
cpu() { awk '{print $14+$15}' /proc/$srv/stat 2>/dev/null || echo 0; }
export VKBRIDGE_SOCKET=$sock VK_DRIVER_FILES=$out/vkbridge_icd.json VK_ICD_FILENAMES=
unset VKBRIDGE_HIDE_EXTS VKBRIDGE_MAX_API VKBRIDGE_SYNC
fails=0 steps=0
step() { steps=$((steps+1)); if [ "$1" = 0 ]; then echo "  ok   $2"; else echo "  FAIL $2"; fails=$((fails+1)); fi; }
N=${DGS_N:-2000000}
CASES="w-gpu w-cpu c-cpu c-mt"
res=$work/res.txt
: >$res
# 1
i=0
for arm in off on on off off on; do
  i=$((i+1))
  if [ $arm = on ]; then start $arm$i VKBRIDGE_DESC_GROW=1; else start $arm$i; fi
  a=$(cpu); timeout 120 "$out/dgspeed_check" none >/dev/null 2>&1; b=$(cpu); base=$((b-a))
  for c in $CASES; do
    a=$(cpu)
    t=$(timeout 300 "$out/dgspeed_check" $c $N 2>/dev/null | grep -o "^TIME $c [0-9]* calls [0-9]* ns/call")
    b=$(cpu)
    calls=$(echo "$t" | awk '{print $3}'); ns=$(echo "$t" | awk '{print $5}')
    echo "$arm $c ${ns:-0} $((b-a-base)) ${calls:-0}" >>$res
  done
  stop
done
med() { sort -n | awk '{v[NR]=$1} END{print (NR ? v[int((NR+1)/2)] : 0)}'; }
summary=
ok1=0
for c in $CASES; do
  woff=$(awk -v c=$c '$1=="off"&&$2==c{print $3}' $res | med); won=$(awk -v c=$c '$1=="on"&&$2==c{print $3}' $res | med)
  # server CPU per call in ns (CLK_TCK 100), the median of the 3 runs (one run of the 4-thread case swings 70-90 ns/call here)
  soff=$(awk -v c=$c '$1=="off"&&$2==c&&$5{printf "%.0f\n", $4*1e7/$5}' $res | med)
  son=$(awk -v c=$c '$1=="on"&&$2==c&&$5{printf "%.0f\n", $4*1e7/$5}' $res | med)
  pw=$(awk -v a=$woff -v b=$won 'BEGIN{printf "%+.0f", a ? (b-a)*100/a : 999}'); ps=$(awk -v a=$soff -v b=$son 'BEGIN{printf "%+.0f", a ? (b-a)*100/a : 999}')
  echo "TIME $c wall off $woff on $won ns/call ($pw %), server CPU off $soff on $son ns/call ($ps %)"
  summary="$summary $c ${pw}%/${ps}%"
  case $c in
    c-cpu|w-cpu) [ "${pw#+}" -le 10 ] 2>/dev/null || ok1=1 ;;
    w-gpu) [ "${pw#+}" -le 5 ] 2>/dev/null || ok1=1 ;;
    c-mt) [ "${ps#+}" -le 15 ] 2>/dev/null || ok1=1 ;;
  esac
  [ "$woff" -gt 0 ] && [ "$won" -gt 0 ] || ok1=1
done
step $ok1 "DESC_GROW=1 over off, wall/server CPU:$summary (bounds: c-cpu, w-cpu wall +10 %, w-gpu +5 %, c-mt server CPU +15 %)"

# 2
start race VKBRIDGE_DESC_GROW=1
timeout 300 "$out/dgspeed_check" race 500000 >$work/race.out 2>&1; rc=$?
sleep 0.3; stop
g=$(grep -c "grown from [0-9]* to [0-9]* descriptors of 1000000 (written past its size)" "$log")
full=$(grep -c "grown from [0-9]* to 1000000 descriptors of 1000000" "$log")
cant=$(grep -c "could not grow" "$log")
[ $rc = 0 ] && grep -q "^OK: race" $work/race.out && [ "$g" -ge 5 ] && [ "$full" -ge 1 ] && [ "$cant" = 0 ]
step $? "race: rc $rc, growths $g (to 1000000: $full), could not grow $cant"

[ $fails = 0 ] && echo "OK: $steps steps" || echo "FAILED: $fails of $steps"
[ $fails = 0 ]
