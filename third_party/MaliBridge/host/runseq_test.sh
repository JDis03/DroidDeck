#!/bin/bash
# VKBRIDGE_RUNNING_SEQ (server_conn.c vkb_conn_since; Elden Ring piece 2): no clock read per request, the stall lines still age requests.
#   1  the clock: desc_traffic_check (many async requests) against a server with an LD_PRELOAD shim counting clock_gettime
#      (CLOCK_MONOTONIC_COARSE) calls: switch off = at least one per request (>= 20000); switch on = under a tenth of that, and the
#      server says 'running requests: VKBRIDGE_RUNNING_SEQ=1'
#   2  a request held 2.5 s in the server (VKBRIDGE_TEST_DELAY: the existing stall hook) is still named with its age by the report's
#      longest-call line with the switch on (the beat stamps it): covered by report_stall / report_stuck / memfault in the whole
#      suite run with the switch forced on; here: the micro cost of the old store (coarse clock) vs the new one (plain store)
# Prints one line per step and "OK: ..." / "FAILED: ..." last.
cd "$(dirname "$0")"
out=${VKB_OUT:-$PWD/out}
work=$(mktemp -d)
sock=${XDG_RUNTIME_DIR:-/tmp}/vkbridge-runseq-$$.sock
srv=
stop() { [ -n "$srv" ] && kill $srv 2>/dev/null && wait $srv 2>/dev/null; srv=; }
trap 'stop; rm -f "$sock"; [ -n "$KEEP" ] && echo "kept $work" || rm -rf "$work"' EXIT
cc -O2 -shared -fPIC -o $work/shim.so ../tests/clockcount_shim.c -ldl -lpthread || { echo "FAILED: shim did not build"; exit 1; }
start() { # start <name> [env...]
  local d=$work/$1
  shift
  stop
  rm -f "$sock"
  mkdir -p "$d/c"
  log=$d/server.log
  env -u VKBRIDGE_RUNNING_SEQ "$@" CLOCKCOUNT_OUT=$d/count LD_PRELOAD=$work/shim.so \
      VK_DRIVER_FILES=${VKB_HOST_ICD:-/usr/share/vulkan/icd.d/radeon_icd.json} VK_ICD_FILENAMES= \
      "$out/vkbridge-server" --socket "$sock" --log "$log" --cache-dir "$d/c" >/dev/null 2>&1 &
  srv=$!
  for _ in $(seq 100); do [ -S "$sock" ] && break; kill -0 $srv 2>/dev/null || break; sleep 0.1; done
}
export VKBRIDGE_SOCKET=$sock VK_DRIVER_FILES=$out/vkbridge_icd.json VK_ICD_FILENAMES=
unset VKBRIDGE_HIDE_EXTS VKBRIDGE_MAX_API VKBRIDGE_SYNC VKBRIDGE_RUNNING_SEQ
fails=0 steps=0
step() { steps=$((steps+1)); if [ "$1" = 0 ]; then echo "  ok   $2"; else echo "  FAIL $2"; fails=$((fails+1)); fi; }
run() { # run <name> [server env...] -> sets cnt, msgs, rc
  local n=$1; shift
  start $n "$@"
  VKBRIDGE_STATS=100000 timeout 120 "$out/desc_traffic_check" ${DRAWS:-400} ${FRAMES:-50} >$work/$n.out 2>&1; rc=$?
  sleep 0.3
  stop
  cnt=$(cat $work/$n/count 2>/dev/null || echo 0)
  msgs=$(grep -o '[0-9]* messages' $work/$n.out | tail -1 | cut -d' ' -f1)
}
run off
offc=$cnt offm=${msgs:-?} offrc=$rc
run on VKBRIDGE_RUNNING_SEQ=1
onc=$cnt onm=${msgs:-?} onrc=$rc
said=$(grep -c "running requests: VKBRIDGE_RUNNING_SEQ=1" $work/on/server.log)
[ $offrc = 0 ] && [ $onrc = 0 ] && [ "$offc" -ge 20000 ] && [ $((onc * 10)) -lt "$offc" ] && [ "$said" = 1 ]
step $? "coarse clock reads in the server: off $offc ($offm messages, rc $offrc), on $onc ($onm messages, rc $onrc), said $said"
# 2 (piece 2 b-d): =count and =1 say the batch shape every VKBRIDGE_RUNNING_SEQ_LINE_MS: 'running requests (VKBRIDGE_RUNNING_SEQ=count)
#   over ... s: B batches, E entries (x a batch), S entries with the previous entry's table (y %), N single requests', B > 0, E > B
for m in count 1; do
  DRAWS=400 FRAMES=1000 run line$m VKBRIDGE_RUNNING_SEQ=$m VKBRIDGE_RUNNING_SEQ_LINE_MS=200   # a few seconds: lines every ~200 ms
  l=$(grep -o "running requests (VKBRIDGE_RUNNING_SEQ=$m) over [0-9.]* s: [0-9]* batches, [0-9]* entries ([0-9.]* a batch), [0-9]* entries with the previous entry's table ([0-9.]* %), [0-9]* single requests" $work/line$m/server.log | awk '{b=$7; if (b>0) print}' | tail -1)
  b=$(echo "$l" | awk '{print $7}'); e=$(echo "$l" | awk '{print $9}')
  [ $rc = 0 ] && [ -n "$l" ] && [ "${e:-0}" -gt "${b:-0}" ]
  step $? "=$m: rc $rc, $(echo "$l" | cut -c1-200)"
done
# 3: the micro cost, shown, not judged
cat > $work/mb.c <<'C'
#include <stdio.h>
#include <stdint.h>
#include <time.h>
static double now(void){struct timespec t;clock_gettime(CLOCK_MONOTONIC,&t);return t.tv_sec+t.tv_nsec/1e9;}
int main(void){volatile uint64_t slot;uint64_t seq=0;const int N=10000000;struct timespec ts;
double a=now();for(int i=0;i<N;i++){clock_gettime(CLOCK_MONOTONIC_COARSE,&ts);__atomic_store_n(&slot,(uint64_t)ts.tv_sec*1000000000ull+ts.tv_nsec,__ATOMIC_RELAXED);}
double b=now();for(int i=0;i<N;i++){__atomic_store_n(&slot,++seq,__ATOMIC_RELAXED);}
double c=now();printf("coarse clock + store %.1f ns, plain store %.2f ns per request\n",(b-a)*1e9/N,(c-b)*1e9/N);return 0;}
C
cc -O2 -o $work/mb $work/mb.c && echo "  info $($work/mb)"
[ $fails = 0 ] && echo "OK: VKBRIDGE_RUNNING_SEQ=1: coarse clock reads $offc -> $onc for the same requests" || echo "FAILED: $fails of $steps"
[ $fails = 0 ]
