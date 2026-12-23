#!/bin/bash
# SVSIZE P1 (2026-11-23): VKBRIDGE_SV_SIZE=1 (acts only with VKBRIDGE_DESC_GROW=1) - learn and log only. vkd3d's shader-visible heap
# sets (layouts a pipeline layout names: made whole) are watched: per set the highest descriptor written or copied into (the
# zero-fill left out), whether and when it was first bound; a line per layout and <cache dir>/svsize-<program>.txt. No set is made
# any other size: everything the driver gets is as with the switch off. tests/descgrow_check with DESCGROW_SV=1 adds a heap of
# five type sets of 400,000 written to 300000 / 120000 / 5000 / 0 (zero-fill only) / 70000, and binds it.
#   T1a  DESC_GROW=1, switch off: every read right (7), no SV line, no file; the end line (made small / whole / held) = E0
#   T1b  DESC_GROW=1 VKBRIDGE_SV_SIZE=1: every read right; the end line and the growth lines = T1a's; the file holds the five
#        reaches (asked 400000) and bound 1, the main heap's three (asked 1000000, reach 300001); a layout line per type
#   T4a  new cache dir, ends halved, a session too short to count (VKBRIDGE_SV_SIZE_LONG_S=100000): 'long 0', reach 150000
#   T4b  same dir, full ends, every session long (LONG_S=0): 'long 1', reach 300000; the start line names 0 long sessions
#   T4c  same dir, halved again, long: 'long 2', reach stays 300000 (only grows); start line: 1 long session; sets as asked (= E0)
#   T4d  VKBRIDGE_SV_SIZE=1 without DESC_GROW: one line that it acts only with it, no file, no other line
# Prints one line per step and "OK: ..." / "FAILED: ..." last.
cd "$(dirname "$0")"
out=${VKB_OUT:-$PWD/out}
work=$(mktemp -d)
sock=${XDG_RUNTIME_DIR:-/tmp}/vkb-svsz-$$.sock
srv=
stop() { [ -n "$srv" ] && sleep 0.5 && kill -9 $srv 2>/dev/null && wait $srv 2>/dev/null; srv=; }
trap 'stop; rm -f "$sock"; [ -n "$KEEP" ] && echo "kept $work" || rm -rf "$work"' EXIT
trap 'exit 143' TERM INT HUP
start() { # start <name> <cache dir> [env...]
  local d=$work/$1 c=$2
  shift 2
  stop
  rm -f "$sock"
  mkdir -p "$d" "$c"
  log=$d/server.log
  env -u VKBRIDGE_FAKE_MISSING -u VKBRIDGE_FAKE_DRIVER -u VKBRIDGE_FAKE_DESCHEAP -u VKBRIDGE_FAKE_DESCGPU -u VKBRIDGE_DESC_LIMIT \
      -u VKBRIDGE_DESC_BUDGET_MB -u VKBRIDGE_DESC_LINES -u VKBRIDGE_HIDE_EXTS -u VKBRIDGE_MODE -u VKBRIDGE_DESC_CUT -u VKBRIDGE_DESC_GROW \
      -u VKBRIDGE_SV_SIZE -u VKBRIDGE_SV_SIZE_LONG_S "$@" \
      VK_DRIVER_FILES=${VKB_HOST_ICD:-/usr/share/vulkan/icd.d/lvp_icd.json} VK_ICD_FILENAMES= \
      "$out/vkbridge-server" --socket "$sock" --log "$log" --cache-dir "$c" >/dev/null 2>&1 &
  srv=$!
  for _ in $(seq 100); do [ -S "$sock" ] && break; kill -0 $srv 2>/dev/null || break; sleep 0.1; done
  cl=$d/client.out
}
check() { DESCGROW_SV=${1:-1} timeout 300 "$out/descgrow_check" >$cl 2>&1; }
reads() { # number of PASS read lines, and the OK line
  local p; p=$(grep -c "^PASS index\|^PASS late heap" $cl); grep -q "^OK:" $cl && echo "$p" || echo "0($p)"; }
endl() { grep -m1 -o "[0-9]* made small, [0-9]* whole from the start.*" "$log"; }
grows() { grep -o "grown from [0-9]* to [0-9]* descriptors of [0-9]* ([a-z ]*)" "$log" | sort | md5sum | cut -c1-8; }
file() { echo "$1/svsize-descgrow_check.txt"; }
row() { # row <file> <asked> <reach>: L lines with that asked and reach, bound 1
  grep -c "^L [0-9a-f]* asked $2 reach $3 bound 1$" "$1" 2>/dev/null; }
export VKBRIDGE_SOCKET=$sock VK_DRIVER_FILES=$out/vkbridge_icd.json VK_ICD_FILENAMES=
unset VKBRIDGE_HIDE_EXTS VKBRIDGE_MAX_API VKBRIDGE_SYNC
fails=0 steps=0
step() { steps=$((steps+1)); if [ "$1" = 0 ]; then echo "  ok   $2"; else echo "  FAIL $2"; fails=$((fails+1)); fi; }

# T1a
c0=$work/c0
start t1a $c0 VKBRIDGE_DESC_GROW=1
check; rc=$?; stop
r0=$(reads); e0=$(endl); g0=$(grows); n0=$(grep -c "VKBRIDGE_SV_SIZE" "$log")
[ $rc = 0 ] && [ "$r0" -ge 7 ] && [ -n "$e0" ] && [ "$n0" = 0 ] && [ ! -e "$(file $c0)" ]
step $? "T1a switch off: check rc $rc, reads $r0, SV lines $n0, end '$e0', growths $g0"

# T1b
c1=$work/c1
start t1b $c1 VKBRIDGE_DESC_GROW=1 VKBRIDGE_SV_SIZE=1 VKBRIDGE_SV_SIZE_LONG_S=0
check; rc=$?; stop
r1=$(reads); e1=$(endl); g1=$(grows); f=$(file $c1)
ok5=0; for r in 300000 120000 5000 0 70000; do [ "$(row $f 400000 $r)" = 1 ] && ok5=$((ok5+1)); done
main=$(row $f 1000000 300001)
lines=$(grep -c "visible heap sets (VKBRIDGE_SV_SIZE): layout [0-9a-f]* type [0-9]*: [0-9]* sets ([0-9]* bound, first bind +[0-9.]* s), reach [0-9]* of [0-9]*; sized they would hold [0-9.]* of [0-9.]* MB" "$log")
l2=$(grep -c "type 2: 1 sets (1 bound, first bind +[0-9.]* s), reach 300000 of 400000; sized" "$log")
hd=$(head -2 "$f" 2>/dev/null | tr '\n' '|')
ho=$(grep -c "^H [0-9a-f]* 0 bound 1$" "$f" 2>/dev/null)
[ $rc = 0 ] && [ "$r1" = "$r0" ] && [ "$e1" = "$e0" ] && [ "$g1" = "$g0" ] && [ $ok5 = 5 ] && [ "$main" = 3 ] && [ "$lines" -ge 8 ] \
  && [ "$l2" -ge 1 ] && [ "$hd" = "v1|long 1 fired 0|" ] && [ "${ho:-0}" -ge 8 ]
step $? "T1b VKBRIDGE_SV_SIZE=1: check rc $rc, reads $r1, end same $([ "$e1" = "$e0" ] && echo yes || echo "NO '$e1'"), growths $g1, SV rows $ok5/5, main heap rows $main/3, layout lines $lines (type 2 right x$l2), head '$hd', bound ordinals ${ho:-0}"
grep -m3 "visible heap sets (VKBRIDGE_SV_SIZE)" "$log" | sed 's/^/        /'

# T4a
c4=$work/c4
start t4a $c4 VKBRIDGE_DESC_GROW=1 VKBRIDGE_SV_SIZE=1 VKBRIDGE_SV_SIZE_LONG_S=100000
check half; rc=$?; stop
f=$(file $c4); hd=$(sed -n 2p "$f" 2>/dev/null); ra=$(row $f 400000 150000); e4a=$(endl)
nofile=$(grep -c "VKBRIDGE_SV_SIZE=1: learn and log only.*no svsize file yet" "$log")
[ $rc = 0 ] && [ "$hd" = "long 0 fired 0" ] && [ "$ra" = 1 ] && [ "$nofile" = 1 ] && [ "$e4a" = "$e0" ]
step $? "T4a short session, ends halved: check rc $rc, '$hd', reach 150000 rows $ra, start line (no file) $nofile, sets as asked $([ "$e4a" = "$e0" ] && echo yes || echo NO)"

# T4b
start t4b $c4 VKBRIDGE_DESC_GROW=1 VKBRIDGE_SV_SIZE=1 VKBRIDGE_SV_SIZE_LONG_S=0
check; rc=$?; stop
hd=$(sed -n 2p "$f" 2>/dev/null); rb=$(row $f 400000 300000); e4b=$(endl)
said=$(grep -c "VKBRIDGE_SV_SIZE=1: learn and log only.*0 long sessions (2 needed" "$log")
[ $rc = 0 ] && [ "$hd" = "long 1 fired 0" ] && [ "$rb" = 1 ] && [ "$said" = 1 ] && [ "$e4b" = "$e0" ]
step $? "T4b long session, full ends: check rc $rc, '$hd', reach 300000 rows $rb, start line (0 long) $said, sets as asked $([ "$e4b" = "$e0" ] && echo yes || echo NO)"

# T4c
start t4c $c4 VKBRIDGE_DESC_GROW=1 VKBRIDGE_SV_SIZE=1 VKBRIDGE_SV_SIZE_LONG_S=0
check half; rc=$?; stop
hd=$(sed -n 2p "$f" 2>/dev/null); rc3=$(row $f 400000 300000); low=$(row $f 400000 150000); e4c=$(endl)
said=$(grep -c "VKBRIDGE_SV_SIZE=1: learn and log only.*1 long session (2 needed" "$log")
[ $rc = 0 ] && [ "$hd" = "long 2 fired 0" ] && [ "$rc3" = 1 ] && [ "$low" = 0 ] && [ "$said" = 1 ] && [ "$e4c" = "$e0" ]
step $? "T4c long, ends halved: check rc $rc, '$hd', reach still 300000 ($rc3, 150000 rows $low), start line (1 long) $said, sets as asked $([ "$e4c" = "$e0" ] && echo yes || echo NO)"

# T4d
c5=$work/c5
start t4d $c5 VKBRIDGE_SV_SIZE=1
check; rc=$?; stop
n=$(grep -c "VKBRIDGE_SV_SIZE" "$log"); only=$(grep -c "VKBRIDGE_SV_SIZE=1 acts only with VKBRIDGE_DESC_GROW=1" "$log")
[ $rc = 0 ] && [ "$n" = 1 ] && [ "$only" = 1 ] && [ ! -e "$(file $c5)" ]
step $? "T4d without DESC_GROW: check rc $rc, SV lines $n (the 'acts only with' line $only), file $([ -e "$(file $c5)" ] && echo yes || echo none)"

[ $fails = 0 ] && echo "OK: $steps steps" || echo "FAILED: $fails of $steps"
[ $fails = 0 ]
