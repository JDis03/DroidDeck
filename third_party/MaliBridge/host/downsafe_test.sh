#!/bin/bash
# Downgrade safety of the pipeline-compile state (0.5.7 -> v0.5.6 keeps files/vkbridge-pipelines): a v0.5.6 server read a stuck-pipelines
# list a newer build wrote (m=6/m=7: modes it did not know, taken as 'fails at once') and lost its device at load (11-25).
# The list of this build is written under its own name; v0.5.6's reader (host/stuckold_reader.c = its parse, as it was) is pointed at
# the cache directory after a run and must find nothing it misreads. Steps (VKBRIDGE_TEST_CRASH_PIPELINE=spinicb gives m=7 and m=0):
#   1  a run that writes m=7 / m=0 lines: the new list has them; the old reader finds no list at all (not stuck-pipelines)
#   2  an old-name list of v0.5.6 (the int-index pipeline m=0 t=3, as v0.5.6 wrote it) is still read by this build (that pipeline gets its
#      fallback at once, no TIMED OUT naming it), carried into the new list, and the old file itself is not changed by this build
#   3  the old reader on that directory: 0 misread (it sees only its own file, as it was)
# Prints one line per step and "OK: ..." / "FAILED: ..." last.
cd "$(dirname "$0")"
out=${VKB_OUT:-$PWD/out}
work=$(mktemp -d)
sock=${XDG_RUNTIME_DIR:-/tmp}/vkbridge-downsafe-$$.sock
srv=
stop() { [ -n "$srv" ] && kill $srv 2>/dev/null && wait $srv 2>/dev/null; srv=; }
trap 'stop; rm -f "$sock"; [ -n "$KEEP" ] && echo "kept $work" || rm -rf "$work"' EXIT
reader=$work/stuckold_reader
cc -Wall -Wextra -o "$reader" "$PWD/stuckold_reader.c" || { echo "FAILED: reader build"; exit 1; }
startk() { # startk <name> <cache dir> [env...]
  local d=$work/$1 c=$2; shift 2; stop; rm -f "$sock"; mkdir -p "$d" "$c"; sess=$d
  env -u VKBRIDGE_FAKE_MISSING -u VKBRIDGE_HIDE_EXTS -u VKBRIDGE_MODE "$@" VKBRIDGE_PROBE=0 VKBRIDGE_COMPILE_WARN_S=1 VKBRIDGE_COMPILE_TIMEOUT_S=3 \
      VK_DRIVER_FILES=${VKB_HOST_ICD:-/usr/share/vulkan/icd.d/radeon_icd.json} VK_ICD_FILENAMES= \
      "$out/vkbridge-server" --socket "$sock" --log "$d/vkbridge-server.log" --cache-dir "$c" >/dev/null 2>&1 &
  srv=$!
  for _ in $(seq 100); do [ -S "$sock" ] && break; kill -0 $srv 2>/dev/null || break; sleep 0.1; done
}
export VKBRIDGE_SOCKET=$sock VK_DRIVER_FILES=$out/vkbridge_icd.json VK_ICD_FILENAMES=
fails=0 steps=0
step() { steps=$((steps+1)); if [ "$1" = 0 ]; then echo "  ok   $2"; else echo "  FAIL $2"; fails=$((fails+1)); fi; }
run() { timeout 180 "$out/crash_contain_check" "$1" >"$sess/client.out" 2>&1; rc=$?; sleep 1; stop; log="$sess/vkbridge-server.log"; }
cl() { grep -E '^(PASS|FAIL)' "$sess/client.out" | cut -c1-70 | tr '\n' '|'; }
newlist() { find "$1" -name 'stuck-pipelines.2' | head -1; } # this build's list (v0.5.6 wrote and read only 'stuck-pipelines')
anylist() { find "$1" -name 'stuck-pipelines*' | sort | head -1; }
# 1
c=$work/c
startk r1 $c VKBRIDGE_TEST_CRASH_PIPELINE=spinicb; run --spinicb
f=$(newlist $c); [ -n "$f" ] || f=$(anylist $c)
m7=$(grep -c " m=7 " "$f" 2>/dev/null); m0=$(grep -c " m=0 " "$f" 2>/dev/null)
old=$("$reader" "$(dirname "${f:-$c/x}")"); orc=$?
[ $rc = 0 ] && [ "$m7" = 1 ] && [ "$m0" = 1 ] && [ "$(basename "${f:-x}")" = stuck-pipelines.2 ] && [ $orc = 0 ] && ! grep -q "^FAIL" "$sess/client.out"
step $? "1 run 1: list ${f##*/} (m=7 lines $m7, m=0 lines $m0), v0.5.6 reader: $(echo "$old" | tail -1) (misread $orc, want 0), client: $(cl)"
# 2
fh=$(grep " m=0 " "$f" | sed -n 's/.*stages 0x[0-9a-f]*=h-\([0-9a-f]*\).*/\1/p' | head -1)
c2=$work/c2; d2=$(dirname "$f" | sed "s|^$c|$c2|"); mkdir -p "$d2"
{ grep " m=7 " "$f" | sed 's/ m=7 v=\([0-9]*\) t=[0-9]*.*/ m=0 v=\1 t=3 # fails: v0.5.6 wrote it/'; grep " m=0 " "$f" | sed 's/ t=1 / t=3 /'; } > "$d2/stuck-pipelines" # as v0.5.6 wrote them: both m=0 t=3
key=$(grep " m=0 " "$f" | sed 's/^k-\([0-9a-f]*\).*/\1/' | head -1)
before=$(md5sum < "$d2/stuck-pipelines")
startk r2 $c2 VKBRIDGE_TEST_CRASH_PIPELINE=spinicb; run --spinicb2
f2=$(newlist $c2); after=$(md5sum < "$d2/stuck-pipelines")
to=$(grep "TIMED OUT" "$log" | grep -c "$fh")
carried=$(grep -c "^k-$key m=0 " "$f2" 2>/dev/null)
[ $rc = 0 ] && [ -n "$fh" ] && [ "$to" = 0 ] && [ "$before" = "$after" ] && [ "$carried" -ge 1 ] && ! grep -q "^FAIL" "$sess/client.out"
step $? "2 old-name list read (TIMED OUT naming h-$fh: $to, want 0), old file unchanged ($([ "$before" = "$after" ] && echo yes || echo NO)), carried into the new list ($carried line(s), want >= 1), client: $(cl)"
# 3
old=$("$reader" "$d2"); orc=$?
nl=$(grep -c " m=7 " "$f2" 2>/dev/null)
[ $orc = 0 ] && [ "${nl:-0}" -ge 0 ] && echo "$old" | grep -q "^2 entries, 0 misread"
step $? "3 v0.5.6 reader on the directory after the run: $(echo "$old" | tr '\n' ' ')(want its own 2 entries, 0 misread); new list m=7 lines $nl"
if [ $fails = 0 ]; then echo "OK: $steps steps"; else echo "FAILED: $fails of $steps steps"; exit 1; fi
