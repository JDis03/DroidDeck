#!/bin/bash
# The GPU's subgroup properties in the server log (G615 RE2 DX12 design): the
# G615 and the G720 are both believed 16 lanes wide and the same 16 RE2 compute modules draw right on the G720, so the next
# G615 upload must say what differs. One line per GPU at selftest:
#   <gpu>: subgroups N wide (size control A..B | no size control, compute full subgroups yes|no, required-size stages ...,
#   ops <supportedOperations>, stages <supportedStages>, quad ops in every stage yes|no)
#   1  the line is there with every field, A <= N <= B when size control is known
#   2  VKBRIDGE_TEST_SUBGROUP=16 (host tests) still sets the width the presets read; the other fields are the driver's
# One line per step, "OK:" / "FAILED:" last.
cd "$(dirname "$0")"
out=${VKB_OUT:-$PWD/out}
work=$(mktemp -d "${TMPDIR:-/tmp}/vkb-sg.XXXX")
sockdir=$(mktemp -d "${XDG_RUNTIME_DIR:-/tmp}/vkb-sgs.XXXX"); sock=$sockdir/s.sock
srv=; fails=0
stop() { [ -n "$srv" ] && kill $srv 2>/dev/null && wait $srv 2>/dev/null; srv=; }
trap 'stop; rm -rf "$sockdir" "$work"' EXIT
run() { # run <name> [server env...]: $line = the subgroup line
  local name=$1; shift
  stop; rm -f "$sock"; mkdir -p "$work/$name"
  env -u VKBRIDGE_TEST_SUBGROUP VKBRIDGE_PROBE_BUDGET_S=0 "$@" VK_DRIVER_FILES=${VKB_HOST_ICD:-/usr/share/vulkan/icd.d/radeon_icd.json} VK_ICD_FILENAMES= \
    "$out/vkbridge-server" --socket "$sock" --log "$work/$name/server.log" --cache-dir "$work/$name" >/dev/null 2>&1 &
  srv=$!
  for _ in $(seq 300); do [ -S "$sock" ] && break; kill -0 $srv 2>/dev/null || break; sleep 0.05; done
  VKBRIDGE_SOCKET=$sock VK_DRIVER_FILES=$out/vkbridge_icd.json VK_ICD_FILENAMES= timeout 120 "$out/vkbridge-smoke" >"$work/$name/smoke.out" 2>&1
  stop
  line=$(grep -o ": subgroups [0-9]* wide.*" "$work/$name/server.log" | head -1)
}
step() { if [ "$1" = 0 ]; then echo "ok   $2"; else echo "FAIL $2"; fails=$((fails+1)); fi; }
re='^: subgroups [0-9]+ wide \((size control [0-9]+\.\.[0-9]+|no size control), compute full subgroups (yes|no|unknown), required-size stages [a-z,]+, ops [a-z_,]+, stages [a-z,]+, quad ops in every stage (yes|no)\)$'
run plain
n=$(echo "$line" | sed -n 's/^: subgroups \([0-9]*\) wide.*/\1/p'); a=$(echo "$line" | sed -n 's/.*size control \([0-9]*\)\.\.\([0-9]*\).*/\1/p'); b=$(echo "$line" | sed -n 's/.*size control \([0-9]*\)\.\.\([0-9]*\).*/\2/p')
echo "$line" | grep -Eq "$re" && { [ -z "$a" ] || { [ "$a" -le "$n" ] && [ "$n" -le "$b" ]; }; }; st=$?
step $st "1 the subgroup line: '${line:-none}'"
run fake VKBRIDGE_TEST_SUBGROUP=16
echo "$line" | grep -Eq "$re" && echo "$line" | grep -q "^: subgroups 16 wide"; st=$?
step $st "2 VKBRIDGE_TEST_SUBGROUP=16: '${line:-none}'"
if [ $fails = 0 ]; then echo "OK: the GPU's subgroup properties are in the server log"; else echo "FAILED: $fails step(s)"; exit 1; fi
