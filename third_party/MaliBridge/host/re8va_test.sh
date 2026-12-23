#!/bin/bash
# re8va (VKBRIDGE_RE8VA=count|guard, server_lowva.c + spirv_lowva.c): writes through raw device addresses below a
# limit counted per module, and skipped under guard. LAVAPIPE ONLY: step 5 hands the GPU a near-zero address
# (lavapipe crashes the server process on it, which is the point; never a real GPU's driver).
# A server of its own (its own socket and cache directory; the switches go in <cache dir>/env):
#   1  off: re8va_check's writes land (v0=42 v1=1005 r=1000 bad0=43), nothing of re8va logged;
#   2  count with VKBRIDGE_RE8VA_LIMIT=max (every address "low"): the same values (written anyway), the device's
#      line, the module's line (2 stores, 1 atomic), the end's total 3 for that module;
#   3  guard with the limit at max: no write lands (v0=7 v1=1000 bad0=9) and the atomic's result is 0 (r=0);
#      total 3;
#   4  guard, the default limit (1 MB), bad = 0x4280: no crash; the good writes land (v0=42 v1=1005 r=1000),
#      bad0 untouched (9); total 1 below 1 MB; with VKBRIDGE_RE8VA_PERIOD_S=1 and the check waiting 2.5 s:
#      the periodic line "raw-address writes below 1 MB (last 1 s, guard: skipped): 1 (module h-..., 1)";
#   5  off, bad = 0x4280 (the old behaviour): the write is done; lavapipe takes the server down with it, so the
#      check does not print OK (count mode would do the same: not run);
#   6  vkbridge-smoke with VKBRIDGE_RE8VA=guard: all pass, 0 modules tested (no raw-address writes, no counter buffer made);
#   7  probe B (VKBRIDGE_RE8VA=views; spec-invalid calls, lavapipe only): an image view made before its image's memory is
#      bound, a storage-buffer descriptor of a buffer with no memory, the image's memory freed under its live view: one
#      named line each (view, desc, free; made by the app's own call), the end's line "view 1, desc 1, bda 0, rebind 0,
#      free 1"; off: none of it;
#   8  the pass alone (lowva_corpus) over the check's shader, tests/lowva/*.spv (loops, branches, exchange and
#      compare-exchange results, the Vulkan memory model) and the modules in $VKB_RE8VA_CORPUS if set (a local dump of
#      a game's modules: never committed): both modes rewritten, deterministic, every output spirv-val clean
#      (vulkan1.3: vkd3d-proton's own modules are SPIR-V 1.6), the check's shader 2 stores + 1 atomic, 0 left.
# Prints one line per step and "OK: N steps" / "FAILED: ..." last.
cd "$(dirname "$0")"
out=${VKB_OUT:-$PWD/out}
work=$(mktemp -d)
cache=$work/c
mkdir -p "$cache"
sock=${XDG_RUNTIME_DIR:-/tmp}/vkbridge-re8va-$$.sock
log=$work/server.log
lvp=${VKB_LVP_ICD:-/usr/share/vulkan/icd.d/lvp_icd.json}
srv=
start() {
  [ -n "$srv" ] && kill $srv 2>/dev/null && wait $srv 2>/dev/null
  rm -f "$sock"
  env -u VKBRIDGE_FAKE_MISSING -u VKBRIDGE_HIDE_EXTS -u VKBRIDGE_ERRATA -u VKBRIDGE_ERRATA_IMITATE -u VKBRIDGE_MODE \
      -u VKBRIDGE_RE8VA -u VKBRIDGE_RE8VA_LIMIT -u VKBRIDGE_RE8VA_PERIOD_S -u VKBRIDGE_HANG_DETECT \
      VK_DRIVER_FILES=$lvp VK_ICD_FILENAMES= \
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
  local l; l=$(wc -l < "$log" 2>/dev/null || echo 0)
  timeout 120 "${prog[@]}" >$work/run.log 2>&1
  rc=$?
  res=$(grep '^RESULT' $work/run.log | tail -1)
  last=$(tail -1 $work/run.log)
  for _ in $(seq 40); do grep -q "device [0-9]* destroyed" <(tail -n +$((l+1)) "$log") 2>/dev/null && break; sleep 0.05; done
  new=$(tail -n +$((l+1)) "$log")
}
hash=$(python3 -c '
import re, struct, sys
w = [int(x, 16) for x in re.findall(r"0x[0-9a-fA-F]+", open(sys.argv[1]).read())]
h = 0xcbf29ce484222325
for b in struct.pack("<%dI" % len(w), *w): h = ((h ^ b) * 0x100000001b3) & 0xffffffffffffffff
print("%016x" % h)' ../tests/lowva_comp.inc)
total() { echo "$new" | grep -o 're8va [a-z]*: raw-address writes below .* in all: [^;]*' | tail -1; }

start
# 1
run "$out/re8va_check" good --
[ $rc = 0 ] && [ "$res" = "RESULT v0=42 v1=1005 r=1000 bad0=43" ] && ! echo "$new" | grep -qE "re8va (count|guard|views)|re8va:|raw-address writes"
step $? "off: $res; the probe's lines: $(echo "$new" | grep -cE "re8va (count|guard|views)|re8va:|raw-address writes")"
# 2
run "$out/re8va_check" good -- VKBRIDGE_RE8VA=count VKBRIDGE_RE8VA_LIMIT=0xffffffffffffffff
[ $rc = 0 ] && [ "$res" = "RESULT v0=42 v1=1005 r=1000 bad0=43" ] &&
  echo "$new" | grep -q "re8va count (VKBRIDGE_RE8VA=count): writes through raw device addresses below 0xffffffffffffffff done anyway, counted per module" &&
  echo "$new" | grep -q "re8va: module h-$hash: 2 store(s), 1 atomic(s), 0 copy(ies) tested, 0 left (in loop headers); slot 1" &&
  total | grep -q "re8va count: raw-address writes below 0xffffffffffffffff in all: 3 (module h-$hash, 3)"
step $? "count, limit max: $res; $(total)"
# 3
run "$out/re8va_check" good -- VKBRIDGE_RE8VA=guard VKBRIDGE_RE8VA_LIMIT=0xffffffffffffffff
[ $rc = 0 ] && [ "$res" = "RESULT v0=7 v1=1000 r=0 bad0=9" ] &&
  total | grep -q "re8va guard: raw-address writes below 0xffffffffffffffff in all: 3 (module h-$hash, 3)"
step $? "guard, limit max: $res; $(total)"
# 4
run "$out/re8va_check" near 2500 -- VKBRIDGE_RE8VA=guard VKBRIDGE_RE8VA_PERIOD_S=1
[ $rc = 0 ] && [ "$last" = OK ] && [ "$res" = "RESULT v0=42 v1=1005 r=1000 bad0=9" ] &&
  total | grep -q "re8va guard: raw-address writes below 1 MB in all: 1 (module h-$hash, 1)" &&
  echo "$new" | grep -q "raw-address writes below 1 MB (last 1 s, guard: skipped): 1 (module h-$hash, 1)"
step $? "guard, bad = 0x4280: rc $rc, $res; $(total); periodic: $(echo "$new" | grep -c 'raw-address writes below 1 MB (last')"
# 5
run "$out/re8va_check" near --
alive=1; kill -0 $srv 2>/dev/null || alive=0
[ "$last" != OK ]
step $? "off, bad = 0x4280 (old behaviour): rc $rc, last line '$last', server alive $alive"
start
# 6
run "$out/vkbridge-smoke" -- VKBRIDGE_RE8VA=guard
[ $rc = 0 ] && echo "$new" | grep -q "re8va guard: raw-address writes below 1 MB in all: none counted (no counter buffer); 0 module(s) tested"
step $? "vkbridge-smoke, guard: $last; $(total)"

# 7 probe B
run "$out/re8va_check" unbound --
off8=$(echo "$new" | grep -cE "re8va (count|guard|views)|re8va:|re8va views")
run "$out/re8va_check" unbound -- VKBRIDGE_RE8VA=views
[ $rc = 0 ] && [ "$off8" = 0 ] && [ "$last" = OK ] &&
  echo "$new" | grep -q "re8va views on (VKBRIDGE_RE8VA=views)" &&
  echo "$new" | grep -q "re8va views: view 1 of 8 named: image view 0x[0-9a-f]* made by the app's vkCreateImageView of 0x[0-9a-f]* (image 8x8x1 format 37 usage 0x8, made by the app) with no memory bound" &&
  echo "$new" | grep -q "re8va views: desc 1 of 8 named: type 7 descriptor written by the app's vkUpdateDescriptorSets into set 0x[0-9a-f]* binding 0 element 0: buffer 0x[0-9a-f]* (buffer 256 bytes usage 0x20, made by the app) with no memory bound" &&
  echo "$new" | grep -q "re8va views: free 1 of 8 named: memory 0x[0-9a-f]* freed by the app's vkFreeMemory under 1 image(s)/buffer(s) with 1 live view(s)" &&
  echo "$new" | grep -q "re8va views at the end: view 1, desc 1, bda 0, rebind 0, free 1, stale 0, bda-low 0, sparse 0"
step $? "probe B, unbound cases: off $off8 lines; on: $(echo "$new" | grep -o 're8va views at the end: [^(]*' | tail -1)"
# 8 the corpus
if command -v spirv-val >/dev/null; then
  val=spirv-val
else
  val=$(ls -d ~/Android/Sdk/ndk/*/shader-tools/linux-x86_64 2>/dev/null | tail -1)/spirv-val
fi
mkdir -p "$work/in" "$work/rw"
python3 -c '
import re, struct, sys
w = [int(x, 16) for x in re.findall(r"0x[0-9a-fA-F]+", open(sys.argv[1]).read())]
open(sys.argv[2], "wb").write(struct.pack("<%dI" % len(w), *w))' ../tests/lowva_comp.inc "$work/in/lowva_comp.spv"
cp ../tests/lowva/*.spv "$work/in/"
[ -n "$VKB_RE8VA_CORPUS" ] && cp "$VKB_RE8VA_CORPUS"/*.spv "$work/in/" 2>/dev/null
if [ -x "$out/lowva_corpus" ]; then "$out/lowva_corpus" "$work/rw" "$work"/in/*.spv > "$work/corpus.log"; crc=$?
else echo "FAIL: no $out/lowva_corpus (the pass is not in this tree)" > "$work/corpus.log"; crc=127; fi
grep "FAIL" "$work/corpus.log" | head -5
vok=0 vbad=0
for f in "$work"/rw/*.spv; do
  [ -e "$f" ] || continue
  if "$val" --target-env vulkan1.3 "$f" > "$work/val.err" 2>&1; then vok=$((vok+1)); else vbad=$((vbad+1)); echo "    invalid after the pass: ${f##*/}: $(head -2 "$work/val.err" | tr '\n' ' ')"; fi
done
nin=$(ls "$work"/in/*.spv | wc -l)
nrw=$(ls "$work"/rw/*.spv 2>/dev/null | wc -l)
nleft=$(grep -c "result 1.* [1-9][0-9]* left" "$work/corpus.log")
[ $crc = 0 ] && [ $vbad = 0 ] && [ $vok = $nrw ] && [ $nrw -ge 8 ] &&
  grep -q "^lowva_comp.spv count: 3 writes, result 1, 2 store(s) 1 atomic(s) 0 copy(ies) 0 left, deterministic$" "$work/corpus.log" &&
  grep -q "^lowva_comp.spv guard: 3 writes, result 1, 2 store(s) 1 atomic(s) 0 copy(ies) 0 left, deterministic$" "$work/corpus.log" &&
  [ "$(grep -c '^loops_.* result 1,' "$work/corpus.log")" = 6 ]
step $? "corpus: $(tail -1 "$work/corpus.log"), $nin module(s) in, $nrw rewritten, spirv-val $vok clean / $vbad invalid, $nleft with writes left in loop headers"
[ -n "$KEEP" ] && cp "$work/corpus.log" "${KEEP_DIR:-/tmp}/re8va-corpus.log" 2>/dev/null

if [ $fails = 0 ]; then echo "OK: $steps steps"; else echo "FAILED: $fails of $steps steps"; exit 1; fi
