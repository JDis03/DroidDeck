#!/bin/bash
# lockstep auto (server_spvfix.c + spirv_lockstep.c): the RE Engine draw-list compaction loop fixed with no preset.
#   1  the pass over fixtures (tests/lockstep/*.spvasm; shmbarrier_corpus -2 -A = what the server does: proof, level 2, barrier check):
#      rewritten with no preset: re_ballot, count_all_lanes_safe, re3_shape_1/2 (hand-written look-alikes of RE3's two modules: Vulkan
#      memory model, own-slot arrays, unmasked scratch OR, bool phi, count used by all lanes), ce1_slotgrab_ubo;
#      not proven: lockstep_unsafe_store, lockstep_escape, lockstep_ballot_unmasked and the review's ce2 (subgroup ops), ce3 (hoisted
#      pointer), ce4 (Function variable), ce5 (nested loop), ce6 (conditional continue); dropped: ce1_slotgrab_ssbo (n not group-uniform:
#      no control barriers in the loop); while_top untouched; the old pass (-L, a preset's modules) takes the refused shapes;
#      the barriers of a Vulkan-memory-model module carry 24840; the real RE3 modules (Capcom's: not in the repo, read from
#      $VKB_RE3_FIXTURES, default the artifacts dir; "SKIP" when absent) rewritten with the old path's bytes;
#   2  the corpus (tests/corpus, tests/shmbarrier, every .spv in the artifacts dir when VKB_SPV_CORPUS names a list): none of the
#      modules that are not RE's is rewritten (the count is printed);
#   3  a server with VKBRIDGE_SHARED_BARRIER_LOCKSTEP=auto and shmbarrier_check: the switch logged, 0 modules rewritten (the check's
#      loops are not that shape), the other fixes as they are; =0: no line; unset on this (non-Arm) driver: off.
#   4  Arm's driver imitated on lavapipe (subgroups under 32): =auto on; unset off (the switch ships off).
# spirv-as from PATH, else the vkb-spirv-tools docker image.
cd "$(dirname "$0")"
out=${VKB_OUT:-$PWD/out}
work=$(mktemp -d)
cache=$work/c
mkdir -p "$cache/presets"
sock=${XDG_RUNTIME_DIR:-/tmp}/vkbridge-lockstepauto-$$.sock
log=$work/server.log
srv=
start() {
  [ -n "$srv" ] && kill $srv 2>/dev/null && wait $srv 2>/dev/null
  rm -f "$sock"
  env -u VKBRIDGE_FAKE_MISSING -u VKBRIDGE_HIDE_EXTS -u VKBRIDGE_ERRATA -u VKBRIDGE_ERRATA_IMITATE -u VKBRIDGE_MODE \
      -u VKBRIDGE_FAKE_DRIVER_VERSION -u VKBRIDGE_ERRATA_PROBE -u VKBRIDGE_SHL_BARRIER -u VKBRIDGE_SPIRV_FIX -u VKBRIDGE_HANG_DETECT \
      -u VKBRIDGE_SHARED_BARRIER -u VKBRIDGE_PRESET_FAKE_BUILTIN \
      VK_DRIVER_FILES=${VKB_HOST_ICD:-/usr/share/vulkan/icd.d/radeon_icd.json} VK_ICD_FILENAMES= \
      "$out/vkbridge-server" --socket "$sock" --log "$log" --cache-dir "$cache" >/dev/null 2>&1 &
  srv=$!
  for _ in $(seq 50); do [ -S "$sock" ] && break; sleep 0.1; done
}
trap 'kill $srv 2>/dev/null; rm -f "$sock"; [ -n "$KEEP" ] || rm -rf "$work"' EXIT
export VKBRIDGE_SOCKET=$sock VK_DRIVER_FILES=$out/vkbridge_icd.json VK_ICD_FILENAMES=
unset VKBRIDGE_HIDE_EXTS VKBRIDGE_MAX_API SteamAppId SteamGameId VKBRIDGE_PCACHE_KEY
fails=0 steps=0
step() { steps=$((steps+1)); if [ "$1" = 0 ]; then echo "  ok   $2"; else echo "  FAIL $2"; fails=$((fails+1)); fi; }

# run <program> [args] -- <env lines for <cache dir>/env>
run() {
  local prog=("$1"); shift
  while [ "$1" != -- ]; do prog+=("$1"); shift; done; shift
  printf '%s\n' "$@" > "$cache/env"
  local l; l=$(wc -l < "$log")
  timeout 120 "${prog[@]}" >$work/run.log 2>&1
  rc=$?
  res=$(tail -1 $work/run.log)
  for _ in $(seq 20); do grep -q "shm_barrier: [0-9]* of\|lockstep auto: [0-9]" "$log" 2>/dev/null && [ "$(wc -l < "$log")" -gt "$l" ] && break; sleep 0.05; done
  new=$(tail -n +$((l+1)) "$log")
}
total() { echo "$new" | grep -o 'shm_barrier: [0-9]* of [0-9]* module(s) rewritten, [0-9]* control and [0-9]* memory barrier(s)' | tail -1; }

start

# 1
if command -v spirv-as >/dev/null; then run_t=; else run_t="docker run --rm -i -u $(id -u):$(id -g) -v $work:$work -v $PWD/..:$PWD/..:ro vkb-spirv-tools"; fi
mkdir -p "$work/in" "$work/rw" "$work/rwL" "$work/real" "$work/rwR" "$work/rwRL"
$run_t bash -c "for s in $PWD/../tests/lockstep/*.spvasm; do spirv-as --target-env vulkan1.3 -o $work/in/\$(basename \$s .spvasm).spv \$s; done"
ls "$work"/in/*.spv > "$work/in.list"
"$out/shmbarrier_corpus" -2 -A "$work/rw" @"$work/in.list" > "$work/fixA.log"; rcA=$?
"$out/shmbarrier_corpus" -2 -L "$work/rwL" @"$work/in.list" > "$work/fixL.log"
g() { grep -q "$2" "$1"; }
want_rw() { g "$work/fixA.log" "^$1.spv: lockstep: 1 loop(s)$" || { echo "    want $1 rewritten: $(grep "^$1" "$work/fixA.log" | head -2 | tr '\n' ' ')"; return 1; }; }
want_left() { g "$work/fixA.log" "^$1.spv: lockstep: $2$" && ! g "$work/fixA.log" "^$1.spv: lockstep: 1 loop" || { echo "    want $1 left ($2): $(grep "^$1" "$work/fixA.log" | head -2 | tr '\n' ' ')"; return 1; }; }
ok1=0
[ $rcA = 0 ] || ok1=1
for f in re_ballot count_all_lanes_safe re3_shape_1 re3_shape_2 ce1_slotgrab_ubo; do want_rw $f || ok1=1; done
g "$work/fixA.log" "^re_ballot.spv: 0 control, 3 inside, 0 entry, 0 memory" || ok1=1
for f in lockstep_unsafe_store lockstep_escape lockstep_ballot_unmasked ce2_subgroup_l0 ce3_hoisted_ptr ce4_function_var ce5_outer_phi ce6_continue_skips_zero; do
  want_left $f "1 candidate(s) not proven" || ok1=1
done
want_left ce1_slotgrab_ssbo "dropped (no control barriers around the loop's shared accesses)" || ok1=1
! g "$work/fixA.log" "^while_top.spv: lockstep" || ok1=1
grep -q FAIL "$work/fixA.log" && ok1=1
# the old pass (-L: a preset's modules, no proof) takes the shapes the proof refuses: the proof is the gate
for f in lockstep_unsafe_store ce1_slotgrab_ssbo ce3_hoisted_ptr ce4_function_var ce6_continue_skips_zero; do
  g "$work/fixL.log" "^$f.spv: lockstep: 1 loop(s)$" || { echo "    -L did not take $f"; ok1=1; }
done
step $ok1 "fixtures: 5 rewritten with no preset (RE3 look-alikes 1 and 2 included); lockstep_unsafe_store, lockstep_escape, lockstep_ballot_unmasked and the review's ce2-ce6 not proven; ce1_ssbo dropped (no control barriers); while_top untouched; -L takes the refused ones"
# the barriers of a rewritten Vulkan-memory-model module carry MakeAvailable|MakeVisible (24840 = 0x6108)
$run_t bash -c "spirv-dis $work/rw/re3_shape_1.spv" > "$work/shape1.dis" 2>/dev/null
c=$(grep -c "OpControlBarrier" "$work/shape1.dis"); k=$(grep -c "OpConstant %uint 24840" "$work/shape1.dis")
[ "$c" -ge 3 ] && [ "$k" = 1 ]
step $? "re3_shape_1 (Vulkan memory model): $c control barriers, semantics constant 24840 present ($k)"
# the real RE3 modules (Capcom's, never committed): from $VKB_RE3_FIXTURES when present
RE3=${VKB_RE3_FIXTURES:-}
if ls "$RE3"/2a0debecc286be40-*.spv "$RE3"/e28ac7ddfa639dc4-*.spv >/dev/null 2>&1; then
  cp "$RE3"/2a0debecc286be40-*.spv "$work/real/re3_2a0debec.spv"; cp "$RE3"/e28ac7ddfa639dc4-*.spv "$work/real/re3_e28ac7dd.spv"
  ls "$work"/real/*.spv > "$work/real.list"
  "$out/shmbarrier_corpus" -2 -A "$work/rwR" @"$work/real.list" > "$work/realA.log"; "$out/shmbarrier_corpus" -2 -L "$work/rwRL" @"$work/real.list" > "$work/realL.log"
  g "$work/realA.log" "^re3_2a0debec.spv: lockstep: 1 loop(s)$" && g "$work/realA.log" "^re3_2a0debec.spv: 0 control, 9 inside, 2 entry, 3 memory" &&
    g "$work/realA.log" "^re3_e28ac7dd.spv: lockstep: 1 loop(s)$" && g "$work/realA.log" "^re3_e28ac7dd.spv: 0 control, 3 inside, 0 entry, 0 memory" &&
    cmp -s "$work/rwR/re3_2a0debec.spv" "$work/rwRL/re3_2a0debec.spv" && cmp -s "$work/rwR/re3_e28ac7dd.spv" "$work/rwRL/re3_e28ac7dd.spv"
  step $? "the two real RE3 modules: rewritten with no preset, 9/2/3 and 3/0/0 barriers, same bytes as the old preset path"
  cp "$work"/rwR/*.spv "$work/rw/"
else
  echo "  SKIP re3 real modules (not present: $RE3)"
fi
# 2
( ls "$PWD"/../tests/corpus/*.spv; [ -n "$VKB_SPV_CORPUS" ] && cat "$VKB_SPV_CORPUS" ) > "$work/corpus.list" 2>/dev/null
mkdir -p "$work/rwC"
"$out/shmbarrier_corpus" -2 -A "$work/rwC" @"$work/corpus.list" > "$work/corpus.log"
n=$(grep -c "lockstep: " "$work/corpus.log"); tot=$(grep -o '[0-9]* modules' "$work/corpus.log" | tail -1)
[ "$n" = 0 ]; step $? "corpus ($tot): $n module(s) with a lockstep line (want 0)"
# 3
start
run "$out/shmbarrier_check" -- VKBRIDGE_SHARED_BARRIER_LOCKSTEP=auto
echo "$new" | grep -q "lockstep auto on" && echo "$new" | grep -q "lockstep auto: 0 module(s) rewritten, 0 loop(s) of the shape left as they are" &&
  ! echo "$new" | grep -q "lockstep (automatic)"
step $? "LOCKSTEP=auto: logged, the check's loops are not of the shape: 0 rewritten ($res)"
run "$out/shmbarrier_check" -- VKBRIDGE_SHARED_BARRIER_LOCKSTEP=0
! echo "$new" | grep -q "lockstep auto"
step $? "LOCKSTEP=0: no auto lockstep"
run "$out/shmbarrier_check" --
! echo "$new" | grep -q "lockstep auto"
step $? "unset on a driver that is not Arm's: off"
# 4 (t87: shipped off) Arm's driver imitated on lavapipe (subgroups under 32, where the commit had auto on by default): unset = off,
#   =auto = on (the switch still works there)
if [ -f "${VKB_LVP_ICD:-/usr/share/vulkan/icd.d/lvp_icd.json}" ]; then
  # VKBRIDGE_FAKE_DRIVER is read when the server starts (not from <cache dir>/env)
  VKBRIDGE_FAKE_DRIVER=arm VKB_HOST_ICD=${VKB_LVP_ICD:-/usr/share/vulkan/icd.d/lvp_icd.json} start
  run "$out/shmbarrier_check" -- VKBRIDGE_SHARED_BARRIER_LOCKSTEP=auto
  echo "$new" | grep -q "Arm GPU\|imitat\|lockstep" || echo "  (server log for step 4 has no lines of this run)"
  echo "$new" | grep -q "lockstep auto on"
  step $? "imitated Arm's driver (lavapipe), LOCKSTEP=auto: on"
  run "$out/shmbarrier_check" --
  ! echo "$new" | grep -q "lockstep auto"
  step $? "imitated Arm's driver (lavapipe), unset: off (ships off; =auto asks for it)"
else
  echo "  SKIP step 4 (no lavapipe ICD)"
fi
if [ $fails = 0 ]; then echo "OK: $steps steps"; else echo "FAILED: $fails of $steps steps"; exit 1; fi
