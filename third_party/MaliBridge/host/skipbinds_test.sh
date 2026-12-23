#!/bin/bash
# VKBRIDGE_SKIP_REDUNDANT_BINDS (client/bindskip.c) on the desktop driver, with a server of its own (its own socket and cache
# directory; the switch goes in <cache dir>/env, read again at each device and sent to the client as a knob):
#   1  bindskip_unit: random programs of binds and forgetting commands against a model of what Vulkan keeps bound (no GPU);
#   2  skipbinds_check, switch off: every case passes, the client skips nothing;
#   3  switch on: the same passes, the same checksum of the destination as step 2, and the client skipped as many pipeline
#      and descriptor-set binds as the program expects ("skips: <pipelines> <sets>");
#   4  switch on with VKBRIDGE_ASYNC_COMPILE=1 on the server (a mode that drops draws until the next bind): vetoed, nothing skipped;
#   5  the guest's VKBRIDGE_SKIP_REDUNDANT_BINDS=0 beats the server's 1: nothing skipped;
#   6  switch on, the other checks that bind and draw (smoke, dynstate, vbstride, cullmode, vidyn, divisor, polygon) pass.
# Prints one line per step and "OK: ..." / "FAILED: ..." last.
cd "$(dirname "$0")"
out=${VKB_OUT:-$PWD/out}
work=$(mktemp -d)
cache=$work/c
mkdir -p "$cache"
sock=${XDG_RUNTIME_DIR:-/tmp}/vkbridge-skipbinds-$$.sock
log=$work/server.log
srv=
start() {
  [ -n "$srv" ] && kill $srv 2>/dev/null && wait $srv 2>/dev/null
  rm -f "$sock"
  env -u VKBRIDGE_FAKE_MISSING -u VKBRIDGE_HIDE_EXTS -u VKBRIDGE_ERRATA -u VKBRIDGE_ERRATA_IMITATE -u VKBRIDGE_MODE -u VKBRIDGE_ASYNC_COMPILE \
      -u VKBRIDGE_SKIP_REDUNDANT_BINDS "$@" \
      VK_DRIVER_FILES=${VKB_HOST_ICD:-/usr/share/vulkan/icd.d/radeon_icd.json} VK_ICD_FILENAMES= \
      "$out/vkbridge-server" --socket "$sock" --log "$log" --cache-dir "$cache" >/dev/null 2>&1 &
  srv=$!
  for _ in $(seq 50); do [ -S "$sock" ] && break; sleep 0.1; done
}
trap 'kill $srv 2>/dev/null; rm -f "$sock"; [ -n "$KEEP" ] || rm -rf "$work"' EXIT
export VKBRIDGE_SOCKET=$sock VK_DRIVER_FILES=$out/vkbridge_icd.json VK_ICD_FILENAMES=
unset VKBRIDGE_HIDE_EXTS VKBRIDGE_MAX_API VKBRIDGE_SKIP_REDUNDANT_BINDS VKBRIDGE_STATS
fails=0 steps=0
step() { steps=$((steps+1)); if [ "$1" = 0 ]; then echo "  ok   $2"; else echo "  FAIL $2"; fails=$((fails+1)); fi; }

# run <env lines for <cache dir>/env...> -- <program>: $rc its status, $res its last line
run() {
  local envs=()
  while [ "$1" != -- ]; do envs+=("$1"); shift; done
  shift
  printf '%s\n' "${envs[@]}" > "$cache/env"
  case "$1" in /*) timeout 300 env VKBRIDGE_STATS=3600 $GUEST "$@" ;; *) timeout 300 env VKBRIDGE_STATS=3600 $GUEST "$out/$@" ;; esac >$work/run.log 2>&1
  rc=$?
  res=$(grep -E '^[0-9]+ checks, [0-9]+ failed' $work/run.log | tail -1)
  [ -n "$res" ] || res=$(tail -1 $work/run.log)
}
skipped() { grep -E "^(vkbridge error \[[^]]*\]: )? +$1 +[0-9]+ of" $work/run.log | tail -1 | awk '{print $(NF-2)}'; }
seen() { grep -E "^(vkbridge error \[[^]]*\]: )? +$1 +[0-9]+ of" $work/run.log | tail -1 | awk '{print $NF}'; }
sumline() { grep '^checksum' $work/run.log; }

"$out/bindskip_unit" 5 150000 >$work/unit.log 2>&1
step $? "bindskip_unit: $(tail -1 $work/unit.log)"

start
run -- skipbinds_check
off_sum=$(sumline); want=$(grep '^skips:' $work/run.log | cut -d' ' -f2-)
[ $rc = 0 ] && [ -z "$(skipped pipeline)" ] && [ -z "$(skipped 'descriptor set')" ]
step $? "switch off: $res; nothing skipped ($off_sum)"

run VKBRIDGE_SKIP_REDUNDANT_BINDS=1 -- skipbinds_check
sp=$(skipped pipeline); ss=$(skipped 'descriptor set')
[ $rc = 0 ] && [ "$(sumline)" = "$off_sum" ] && [ "$sp $ss" = "$want" ]
step $? "switch on: $res; same result as off; skipped $sp pipeline and $ss descriptor-set binds (the program expects $want of $(seen pipeline) and $(seen 'descriptor set'))"

run VKBRIDGE_SKIP_REDUNDANT_BINDS=1 VKBRIDGE_ASYNC_COMPILE=1 -- skipbinds_check
[ $rc = 0 ] && [ "$(sumline)" = "$off_sum" ] && [ -z "$(skipped pipeline)" ] && [ -z "$(skipped 'descriptor set')" ]
step $? "asynchronous compile (mode 1) on the server: vetoed, nothing skipped; $res"

run VKBRIDGE_SKIP_REDUNDANT_BINDS=1 VKBRIDGE_ASYNC_COMPILE=defer -- skipbinds_check
[ $rc = 0 ] && [ "$(sumline)" = "$off_sum" ] && [ "$(skipped pipeline) $(skipped 'descriptor set')" = "$want" ]
step $? "asynchronous compile in defer mode (no draw dropped): not vetoed, skipped $(skipped pipeline) / $(skipped 'descriptor set'); $res"

# 5b (Elden Ring piece 6 Step 0): the guest's VKBRIDGE_SKIP_REDUNDANT_BINDS=count: the same result as off, the would-skip counts the same
#    as step 3's skips, and the client's line 'binds over ... repeated ... would skip (VKBRIDGE_SKIP_REDUNDANT_BINDS=count) (at exit)'
GUEST="env VKBRIDGE_SKIP_REDUNDANT_BINDS=count"
run -- skipbinds_check
cl=$(grep -h "binds over .*pipeline [0-9]* of [0-9]* repeated.*would skip (VKBRIDGE_SKIP_REDUNDANT_BINDS=count) (at exit)" $work/run.log 2>/dev/null | tail -1)
[ $rc = 0 ] && [ "$(sumline)" = "$off_sum" ] && [ "$(skipped pipeline) $(skipped 'descriptor set')" = "$want" ] && [ -n "$cl" ]
step $? "count mode: $res; would skip $(skipped pipeline) / $(skipped 'descriptor set') (expected $want), same result; line: $(echo "$cl" | grep -o 'binds over.*' | cut -c1-160)"
GUEST=

GUEST="env VKBRIDGE_SKIP_REDUNDANT_BINDS=0"
run VKBRIDGE_SKIP_REDUNDANT_BINDS=1 -- skipbinds_check
[ $rc = 0 ] && [ -z "$(skipped pipeline)" ] && [ -z "$(skipped 'descriptor set')" ]
step $? "the guest's 0 beats the server's 1: nothing skipped; $res"
GUEST=

bad=
for t in vkbridge-smoke dynstate_check vbstride_check cullmode_check vidyn_check divisor_check polygon_check; do
  [ -x "$out/$t" ] || continue
  run VKBRIDGE_SKIP_REDUNDANT_BINDS=1 -- $t
  [ $rc = 0 ] || bad="$bad $t"
  echo "         $t: $res (skipped $(skipped pipeline)/$(skipped 'descriptor set')/$(skipped 'vertex buffer')/$(skipped 'index buffer') of $(seen pipeline)/$(seen 'descriptor set')/$(seen 'vertex buffer')/$(seen 'index buffer'))"
done
[ -z "$bad" ]
step $? "the other graphics and compute checks with the switch on${bad:+: failed$bad}"

if [ $fails = 0 ]; then echo "OK: $steps steps"; else echo "FAILED: $fails of $steps steps"; exit 1; fi
