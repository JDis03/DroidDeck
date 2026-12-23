#!/bin/bash
# dtest_never (MK-52, server_errata_cmd.c): a depth test that is off must not apply its compare op
# (Mali drivers reported to discard every fragment with test off + NEVER, Zink's "no depth test"; reported
# in DroidDeck PR #3102). On the desktop driver with a server of its own (its own socket and cache
# directory; the switches go in <cache dir>/env, re-read at each device), dtestnever_check:
#     1  the bug imitated beneath, fix off: the 6 cases whose draw reaches the driver with test off + NEVER fail;
#     2  the bug imitated, fix on (an Arm driver imitated, r44p1): all pass; what reached the driver: 1 pipeline created
#        with ALWAYS (static test off + NEVER; test on + NEVER and test off + LESS left alone), 1 pipeline made with the op dynamic (test dynamic, NEVER static), 5 dynamic compare ops
#        sent as ALWAYS, NEVER sent again 7 times when the test turned on or a pipeline was bound, 0 draws discarded;
#        one INFO line at the first rewrite;
#     3  the fix on, no imitation: all pass (spec-neutral on a correct driver), the same counts;
#     4  VKBRIDGE_DTEST_NEVER_FIX=0, bug imitated: as step 1 (everything verbatim), the switch logged;
#     5  not an Arm driver (the desktop one as it is), bug imitated: not on, as step 1;
#     6  performance mode: on as well;
#     7  stacked with dyn_reemit (MK-04) and cull_nontri over their imitations: dynstate_check, cullmode_check, dtestnever_check pass;
#     8  the protocol hash is unchanged (server-side only).
# Prints one line per step and "OK: ..." / "FAILED: ..." last.
cd "$(dirname "$0")"
out=${VKB_OUT:-$PWD/out}
work=$(mktemp -d)
cache=$work/c
mkdir -p "$cache"
sock=${XDG_RUNTIME_DIR:-/tmp}/vkbridge-dtestnever-$$.sock
log=$work/server.log
srv=
start() {
  [ -n "$srv" ] && kill $srv 2>/dev/null && wait $srv 2>/dev/null
  rm -f "$sock"
  env -u VKBRIDGE_FAKE_MISSING -u VKBRIDGE_HIDE_EXTS -u VKBRIDGE_ERRATA -u VKBRIDGE_ERRATA_IMITATE -u VKBRIDGE_MODE \
      -u VKBRIDGE_FAKE_DRIVER_VERSION -u VKBRIDGE_ERRATA_PROBE "$@" \
      VK_DRIVER_FILES=${VKB_HOST_ICD:-/usr/share/vulkan/icd.d/radeon_icd.json} VK_ICD_FILENAMES= \
      "$out/vkbridge-server" --socket "$sock" --log "$log" --cache-dir "$cache" >/dev/null 2>&1 &
  srv=$!
  for _ in $(seq 50); do [ -S "$sock" ] && break; sleep 0.1; done
}
trap 'kill $srv 2>/dev/null; rm -f "$sock"; [ -n "$KEEP" ] || rm -rf "$work"' EXIT
export VKBRIDGE_SOCKET=$sock VK_DRIVER_FILES=$out/vkbridge_icd.json VK_ICD_FILENAMES=
unset VKBRIDGE_HIDE_EXTS VKBRIDGE_MAX_API
fails=0 steps=0
step() { steps=$((steps+1)); if [ "$1" = 0 ]; then echo "  ok   $2"; else echo "  FAIL $2"; fails=$((fails+1)); fi; }

# run <env lines...> -- <program args...>: $rc, $res (last line), $new (the server's log lines),
# $out_log (the program's output)
run() {
  local envs=()
  while [ "$1" != -- ]; do envs+=("$1"); shift; done
  shift
  printf '%s\n' "${envs[@]}" > "$cache/env"
  local l; l=$(wc -l < "$log")
  timeout 120 "$out/$@" >$work/run.log 2>&1
  rc=$?
  res=$(tail -1 $work/run.log)
  new=$(tail -n +$((l+1)) "$log")
}
on_set() { echo "$new" | grep -o 'errata: device .*: on [^;]*' | tail -1 | sed 's/.*: on //'; }
has() { case ",$1," in *",$2,"*) return 0 ;; esac; return 1; }


counts='1 pipeline(s) created with compare op ALWAYS for NEVER while the depth test is off, 1 with the compare op made dynamic (test dynamic, NEVER static), 5 dynamic compare op(s) sent as ALWAYS, 7 sent at a test or pipeline change; imitated: 0 draw(s) discarded'
ARM='VKBRIDGE_FAKE_DRIVER_VERSION=r44p1 VKBRIDGE_DTEST_NEVER_FIX=1' # an Arm driver, the fix forced on
G610='VKBRIDGE_FAKE_DRIVER_VERSION=r44p1@Mali-G610 MC6'
G720='VKBRIDGE_FAKE_DRIVER_VERSION=r44p1@Mali-G720'

start
# 1
run VKBRIDGE_ERRATA=-dtest_never VKBRIDGE_ERRATA_IMITATE=dtest_never VKBRIDGE_FAKE_DRIVER_VERSION=r44p1@Mali-G610 -- dtestnever_check
[ $rc != 0 ] && echo "$res" | grep -q "^FAIL: 6 of 9 checks failed" && grep -q "^PASS vkCreateDevice" $work/run.log &&
  grep -q "^PASS static pipeline, test ON, compare op NEVER" $work/run.log && grep -q "^PASS static pipeline, test off, compare op LESS" $work/run.log &&
  echo "$new" | grep -q "errata: dtest_never bug imitated beneath the fix"
step $? "the bug imitated, no fix: $res"
# 2
run VKBRIDGE_ERRATA_IMITATE=dtest_never $ARM -- dtestnever_check
[ $rc = 0 ] && echo "$new" | grep -q "errata: dtest_never ON (.*) - MK-52" && echo "$new" | grep -q "$counts" &&
  [ "$(echo "$new" | grep -c 'errata: dtest_never: first depth test off with compare op NEVER')" = 1 ]
step $? "the bug imitated, the fix over it: $res; $(echo "$new" | grep -o 'dtest_never: [0-9]* pipeline.*discarded' | cut -c1-150)"
# 3
run $ARM -- dtestnever_check
[ $rc = 0 ] && echo "$new" | grep -q "errata: dtest_never ON" && echo "$new" | grep -q "1 pipeline(s) created.* 5 dynamic compare op(s) sent as ALWAYS"
step $? "the fix, no imitation (spec-neutral): $res"
# 4
run VKBRIDGE_DTEST_NEVER_FIX=0 VKBRIDGE_ERRATA_IMITATE=dtest_never "$G610" -- dtestnever_check
[ $rc != 0 ] && echo "$res" | grep -q "^FAIL: 6 of 9 checks failed" && echo "$new" | grep -q "errata: dtest_never OFF (VKBRIDGE_DTEST_NEVER_FIX=0" &&
  ! echo "$new" | grep -q "[1-9][0-9]* pipeline(s) created with compare op ALWAYS"
step $? "VKBRIDGE_DTEST_NEVER_FIX=0, bug imitated: $res"
# 5
run VKBRIDGE_ERRATA_IMITATE=dtest_never -- dtestnever_check
[ $rc != 0 ] && echo "$res" | grep -q "^FAIL: 6 of 9 checks failed" && ! has "$(on_set)" dtest_never
step $? "not an Arm driver, bug imitated: not on ($res)"
# 5b the working Mali devices: an Arm driver named Mali-G720 (no VKBRIDGE_DTEST_NEVER_FIX): verbatim, nothing rewritten, no dynamic state
# added, no INFO line (with the bug imitated the cases that reach the driver as the app made them fail, as in step 1)
run VKBRIDGE_ERRATA_IMITATE=dtest_never "$G720" -- dtestnever_check
[ $rc != 0 ] && echo "$res" | grep -q "^FAIL: 6 of 9 checks failed" && ! has "$(on_set)" dtest_never &&
  ! echo "$new" | grep -q "errata: dtest_never ON" && ! echo "$new" | grep -q "first depth test off with compare op NEVER" &&
  ! echo "$new" | grep -q "[1-9][0-9]* \(pipeline(s) created\|with the compare op made dynamic\|dynamic compare op(s)\|sent at a test\)"
step $? "an Arm driver named Mali-G720: verbatim, not on ($res)"
run "$G720" -- dtestnever_check
[ $rc = 0 ] && ! echo "$new" | grep -q "errata: dtest_never"
step $? "Mali-G720, no imitation: $res, nothing logged for dtest_never"
# 5c the reported GPU: named Mali-G610 MC6, no switch: fixed, in both modes
run VKBRIDGE_ERRATA_IMITATE=dtest_never "$G610" -- dtestnever_check
[ $rc = 0 ] && has "$(on_set)" dtest_never && echo "$new" | grep -q "errata: dtest_never ON (.*G610" && echo "$new" | grep -q "$counts"
step $? "named Mali-G610 MC6: fixed ($res)"
# 6
run VKBRIDGE_MODE=performance VKBRIDGE_ERRATA_IMITATE=dtest_never "$G610" -- dtestnever_check
[ $rc = 0 ] && has "$(on_set)" dtest_never
step $? "performance mode: on, $res"
# 7
run VKBRIDGE_ERRATA_PROBE=dyn_state:none VKBRIDGE_ERRATA_IMITATE=dyn_reemit,cull_nontri,dtest_never $ARM -- dynstate_check
r7a=$rc res7a=$res
run VKBRIDGE_ERRATA_PROBE=dyn_state:none VKBRIDGE_ERRATA_IMITATE=dyn_reemit,cull_nontri,dtest_never $ARM -- cullmode_check
r7b=$rc
run VKBRIDGE_ERRATA_PROBE=dyn_state:none VKBRIDGE_ERRATA_IMITATE=dyn_reemit,cull_nontri,dtest_never $ARM -- dtestnever_check
[ $r7a = 0 ] && [ $r7b = 0 ] && [ $rc = 0 ]
step $? "with dyn_reemit and cull_nontri, all imitated: dynstate_check $res7a; cullmode_check ok; dtestnever_check $res"

# 8
grep -q "^#define VKB_PROTOCOL_HASH 0xe88f0e43c2b566b9ULL" ../common/gen/vkb_gen.h
step $? "protocol hash $(grep -o '0x[0-9a-f]*' ../common/gen/vkb_gen.h | head -1)"

if [ $fails = 0 ]; then echo "OK: $steps steps"; else echo "FAILED: $fails of $steps steps"; exit 1; fi
