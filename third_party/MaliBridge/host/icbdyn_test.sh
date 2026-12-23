#!/bin/bash
# FB_ICB (server_guard.c compute_icb, server/spirv_icbdyn.c): Lies of P's tone-mapping compute shaders never finish compiling on
# the Mali-G925 r49p1 (a uniform-array load by an index made from a float conversion). The server imitates that compiler with
# VKBRIDGE_TEST_CRASH_PIPELINE=spinicb: a marked compute pipeline spins while its code still has any uniform-array load by an index.
# One cache dir across server runs ('runs' of the game). Steps:
#   1  run 1: the float-index pipeline times out, is built from its select-chain copy (one 'compile fallback (icb: 1 ...) ... built'
#      line per create: the first after the time-out, the second at once) and dispatches right; stuck-pipelines gets m=7 for it; the int-index one (no select-chain copy
#      applies) fails as before (m=0, no icb line for it); unmarked pipelines of both build and dispatch right
#   2  run 2: the float one is built from its copy at once (no TIMED OUT naming it, the 'listed as built from their select-chain
#      copy' line once), the int one fails as before (its retry with twice the limit: the only TIMED OUT)
#   3  an older list (the float one m=0 t=3, as a build before FB_ICB wrote): its copy is asked once (line written first, i=1) and
#      built (m=7); run 4 then builds it at once; an m=0 line with i=1 is not asked that way again
#   4  without the test mode nothing changes: no 'compile fallback (icb' line and no stuck-pipelines file
# Prints one line per step and "OK: ..." / "FAILED: ..." last.
cd "$(dirname "$0")"
out=${VKB_OUT:-$PWD/out}
work=$(mktemp -d)
sock=${XDG_RUNTIME_DIR:-/tmp}/vkbridge-icbdyn-$$.sock
srv=
stop() { [ -n "$srv" ] && kill $srv 2>/dev/null && wait $srv 2>/dev/null; srv=; }
trap 'stop; rm -f "$sock"; [ -n "$KEEP" ] && echo "kept $work" || rm -rf "$work"' EXIT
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
sp() { find "$1" -name stuck-pipelines.2 | head -1; }
# 1
c=$work/c
startk r1 $c VKBRIDGE_TEST_CRASH_PIPELINE=spinicb; run --spinicb
built=$(grep -c "compile fallback (icb: 1 uniform-array loads by a float-made index made selects) for compute stage h-[0-9a-f]*: built" "$log")
icball=$(grep -c "compile fallback (icb" "$log"); f=$(sp $c)
m7=$(grep -c " m=7 " "$f" 2>/dev/null); m0=$(grep -c " m=0 " "$f" 2>/dev/null)
fh=$(grep -o "compile fallback (icb: 1 [^)]*) for compute stage h-[0-9a-f]*" "$log" | head -1 | grep -o "h-[0-9a-f]*$")
to1=$(grep "TIMED OUT" "$log" | grep -c "$fh")
[ $rc = 0 ] && [ "$built" = 2 ] && [ "$icball" = 2 ] && [ "$to1" = 1 ] && [ "$m7" = 1 ] && [ "$m0" = 1 ] && ! grep -q "^FAIL" "$sess/client.out"
step $? "1 run 1: icb built lines $built (want 2), icb lines $icball (want 2), float $fh timed out $to1 (want 1), m=7 $m7, m=0 $m0, client: $(cl)"
# 2
startk r2 $c VKBRIDGE_TEST_CRASH_PIPELINE=spinicb; run --spinicb2
to=$(grep "TIMED OUT" "$log" | grep -c "$fh"); once=$(grep -c "listed as built from their select-chain copy (stuck-pipelines m=7) are built that way at once" "$log")
[ $rc = 0 ] && [ "$to" = 0 ] && [ "$once" = 1 ] && ! grep -q "^FAIL" "$sess/client.out"
step $? "2 run 2: TIMED OUT naming $fh $to (want 0), at-once line $once, client: $(cl)"
# 3 an older list: the m=7 line turned back into m=0 t=3 (as written by a build without FB_ICB)
c3=$work/c3; mkdir -p $c3; f3=$(dirname "$f" | sed "s|^$c|$c3|"); mkdir -p "$f3"
grep " m=7 " "$f" | head -1 | sed 's/ m=7 v=\([0-9]*\) t=[0-9]*.*/ m=0 v=\1 t=3 # fails: an older build/' > "$f3/stuck-pipelines.2"
grep " m=0 " "$f" | grep -v " i=1" | head -1 >> "$f3/stuck-pipelines.2"
startk r3 $c3 VKBRIDGE_TEST_CRASH_PIPELINE=spinicb; run --spinicb2
asked=$(grep -c "select-chain copy asked once" "$f3/stuck-pipelines.2"); i1=$(grep -c " i=1" "$f3/stuck-pipelines.2"); m7b=$(grep -c " m=7 " "$f3/stuck-pipelines.2")
to3=$(grep "TIMED OUT" "$log" | grep -c "$fh")
[ $rc = 0 ] && [ "$asked" -ge 1 ] && [ "$m7b" -ge 1 ] && [ "$to3" = 0 ] && ! grep -q "^FAIL" "$sess/client.out"
step $? "3 older list m=0 t=3: copy asked once (lines $asked, i=1 lines $i1), m=7 now $m7b, TIMED OUT $to3, client: $(cl)"
startk r4 $c3 VKBRIDGE_TEST_CRASH_PIPELINE=spinicb; run --spinicb2
icb4=$(grep -c "select-chain copy asked once" "$f3/stuck-pipelines.2")
[ $rc = 0 ] && [ "$icb4" = "$asked" ] && ! grep -q "^FAIL" "$sess/client.out"
step $? "3b run 4: at once, not asked again (asked lines $icb4 = $asked), client: $(cl)"
# 4
c4=$work/c4
startk r5 $c4; run --spinicb2
n4=$(grep -c "compile fallback (icb" "$log"); f4=$(sp $c4)
[ "$n4" = 0 ] && [ -z "$f4" -o ! -s "$f4" ] && grep -q "^PASS spinicb: integer-index pipeline (not spinning)" "$sess/client.out" && grep -q "^PASS spinicb: float-index pipeline (not spinning)" "$sess/client.out"
step $? "4 no test mode: icb lines $n4 (want 0), stuck file '${f4:-none}', unmarked pipelines right"
if [ $fails = 0 ]; then echo "OK: $steps steps"; else echo "FAILED: $fails of $steps steps"; exit 1; fi
