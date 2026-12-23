#!/bin/bash
# clampshape (11-26): the lockstep / shm_barrier counts must not depend on MaliBridge's heap clamp.
# RE Village's flicker fix got 0 control barriers on the G720 tablet because vkd3d-proton's dxil-spirv (MB_HEAP_CLAMP_ALL) wraps every
# descriptor-heap index in UMin(index, OpArrayLength(introspection buffer) - 1) and the uniformity analysis did not know
# OpArrayLength. A game later added to the HeapClampPin list gets the same shape; this is the guard:
#   every compute module of the corpora (tests/corpus, tests/shmbarrier, tests/lockstep, tests/lockstep_re8, tests/shlbarrier,
#   tests/wave32, the shm_barrier check's own shader) gets a clamped twin (tests/clampshape.py: each OpAccessChain into a descriptor
#   array has its first index wrapped as above), spirv-val clean; shmbarrier_corpus runs on original and twin in every mode
#   (level 1, 2, 2 -L, 3, 3 -L) and the barrier counts (the line up to its first ';', and the lockstep line) must be equal;
#   tests/clampshape.expect names the =all preset's (-3 -L) counts of the RE Village modules, which both must show.
# VKB_CLAMPSHAPE_CORPUS=<path of another shmbarrier_corpus binary> (red proof on the parent commit's pass).
# Prints one line per step and "OK: ..." / "FAILED: ..." last.
cd "$(dirname "$0")"
out=${VKB_OUT:-$PWD/out}
corpus=${VKB_CLAMPSHAPE_CORPUS:-$out/shmbarrier_corpus}
work=$(mktemp -d)
trap '[ -n "$KEEP" ] || rm -rf "$work"' EXIT
fails=0
step() { if [ "$1" = 0 ]; then echo "  ok   $2"; else echo "  FAIL $2"; fails=$((fails+1)); fi; }
if command -v spirv-val >/dev/null && command -v spirv-as >/dev/null; then
  run_t=
else
  docker image inspect vkb-spirv-tools >/dev/null 2>&1 ||
    printf 'FROM ubuntu:24.04\nRUN apt-get update && apt-get install -y --no-install-recommends spirv-tools\n' |
    docker build -q -t vkb-spirv-tools - >/dev/null
  run_t="docker run --rm -i -u $(id -u):$(id -g) -v $work:$work -v $PWD/..:$PWD/..:ro vkb-spirv-tools"
fi
mkdir -p "$work/in" "$work/tw"
python3 -c '
import re, struct, sys
w = [int(x, 16) for x in re.findall(r"0x[0-9a-fA-F]+", open(sys.argv[1]).read())]
open(sys.argv[2], "wb").write(struct.pack("<%dI" % len(w), *w))' ../tests/shmbarrier_comp.inc "$work/in/shmbarrier_comp.spv"
cp ../tests/corpus/*.spv ../tests/wave32/*.spv ../tests/lockstep_re8/*.spv "$work/in/" 2>/dev/null
$run_t bash -c "for s in $PWD/../tests/corpus/*.spvasm $PWD/../tests/shmbarrier/*.spvasm $PWD/../tests/shlbarrier/*.spvasm $PWD/../tests/lockstep_re8/*.spvasm; do spirv-as --target-env vulkan1.1 -o $work/in/\$(basename \$s .spvasm).spv \$s; done; for s in $PWD/../tests/lockstep/*.spvasm; do spirv-as --target-env vulkan1.3 -o $work/in/\$(basename \$s .spvasm).spv \$s; done"
nin=$(ls "$work"/in/*.spv | wc -l)
# the twins
wrapped=0 nowrap=0 bad=0
for f in "$work"/in/*.spv; do
  b=$(basename "$f")
  r=$(python3 -I ../tests/clampshape.py "$f" "$work/tw/$b") || { echo "    twin of $b: tool failed"; bad=$((bad+1)); continue; }
  case "$r" in "no array"|"not compute") nowrap=$((nowrap+1));; *) wrapped=$((wrapped+1)); echo "$b" >> "$work/wrapped.list";; esac
done
vbad=0 vskip=0
for f in $(cat "$work/wrapped.list" 2>/dev/null); do
  $run_t spirv-val --target-env vulkan1.3 "$work/in/$f" >/dev/null 2>&1 || { echo "    $f: the original is not spirv-val clean (twin not checked)"; vskip=$((vskip+1)); continue; }
  $run_t spirv-val --target-env vulkan1.3 "$work/tw/$f" >"$work/val.log" 2>&1 || { echo "    twin of $f invalid: $(head -2 "$work/val.log" | tr '\n' ' ')"; vbad=$((vbad+1)); }
done
[ $bad = 0 ] && [ $vbad = 0 ] && [ $wrapped -ge 3 ]
step $? "$nin modules: $wrapped with a heap-indexed descriptor array got a clamped twin, $nowrap copied as they are; twins spirv-val clean: $((wrapped-vbad-vskip)), invalid: $vbad, not checked (hand-written original not valid itself): $vskip"
# the passes, original and twin
ls "$work"/in/*.spv > "$work/in.list"; ls "$work"/tw/*.spv > "$work/tw.list"
lines() { grep -v '^TOTAL' "$1" | sed -E 's/;.*//; s/^(.*: lockstep: .*)$/\1/' | sort; }
info=
for mode in "-1" "-2" "-2 -L" "-3" "-3 -L"; do
  flags=${mode#-1}; mkdir -p "$work/rwo" "$work/rwt"
  $corpus $flags "$work/rwo" @"$work/in.list" > "$work/o.log" 2>/dev/null
  $corpus $flags "$work/rwt" @"$work/tw.list" > "$work/t.log" 2>/dev/null
  lines "$work/o.log" > "$work/o.l"; lines "$work/t.log" > "$work/t.l"
  if [ "$mode" = "-2 -L" ]; then
    # level 2 does not take OpArrayLength by design (rejected: it would change DXVK games' barriers; the clamp is
    # vkd3d-proton's, whose lockstep modules go through level 3): the difference is shown, not failed
    diff "$work/o.l" "$work/t.l" > "$work/d.txt"; info="$(grep -c '^<' "$work/d.txt") module(s) differ at level 2 -L (by design)"
  elif diff "$work/o.l" "$work/t.l" > "$work/d.txt"; then step 0 "mode ${mode/-1/level 1}: $(grep -c . "$work/o.l") lines, original = clamped twin"
  else step 1 "mode ${mode/-1/level 1}: original and clamped twin differ: $(grep '^[<>]' "$work/d.txt" | head -6 | tr '\n' '|')"; fi
  [ "$mode" = "-3 -L" ] && { cp "$work/o.log" "$work/o3L.log"; cp "$work/t.log" "$work/t3L.log"; }
done
# the =all preset's counts for the RE Village modules, both
ok=0
while IFS= read -r l; do
  case "$l" in '#'*|'') continue;; esac
  name=${l%%:*}
  for k in o t; do
    grep -q "^$name: ${l#*: }\(;\|$\)" "$work/${k}3L.log" || { echo "    $name ($k): want '${l#*: }', got '$(grep "^$name:" "$work/${k}3L.log" | grep -v lockstep | cut -d';' -f1)'"; ok=1; }
  done
done < ../tests/clampshape.expect
step $ok "level 3 -L (the =all preset): the RE Village modules' control barriers as the 11-23 proof, original and clamped twin"
echo "  info level 2 -L: $info"
if [ $fails = 0 ]; then echo "OK: clampshape ($nin modules, $wrapped clamped twins, levels 1/2/3 and 3 -L equal)"; else echo "FAILED: clampshape ($fails step(s))"; exit 1; fi
