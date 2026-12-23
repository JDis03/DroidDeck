#!/bin/bash
# Pipelines made vs bound at least once in the server's memory line (RAMSPLIT-RE8: RE Village makes ~12.7k pipelines at
# its title and they hold 1.6-2.0 GB of driver memory; whether it binds them decides what can be given back).
# pipebound_check makes 8 compute pipelines, binds 3 of them (one twice) and holds them 7 s; the memory line must read
# 'bound at least once 3'. A server of its own on the desktop driver (spec-valid calls only). Prints "OK: ..." / "FAILED: ..." last.
cd "$(dirname "$0")"
out=${VKB_OUT:-$PWD/out}
work=$(mktemp -d)
sock=${XDG_RUNTIME_DIR:-/tmp}/vkbridge-pipebound-$$.sock
srv=
stop() { [ -n "$srv" ] && kill $srv 2>/dev/null && wait $srv 2>/dev/null; srv=; }
trap 'stop; rm -f "$sock"; [ -n "$KEEP" ] && echo "kept $work" || rm -rf "${work:?}"' EXIT
mkdir -p "$work/c"
log=$work/server.log
env -u VKBRIDGE_HIDE_EXTS -u VKBRIDGE_MODE -u VKBRIDGE_MEM_STATS \
    VKBRIDGE_FAKE_MISSING=bc VK_DRIVER_FILES=${VKB_HOST_ICD:-/usr/share/vulkan/icd.d/radeon_icd.json} VK_ICD_FILENAMES= \
    "$out/vkbridge-server" --socket "$sock" --log "$log" --cache-dir "$work/c" >/dev/null 2>&1 &
srv=$!
for _ in $(seq 100); do [ -S "$sock" ] && break; kill -0 $srv 2>/dev/null || break; sleep 0.1; done
export VKBRIDGE_SOCKET=$sock VK_DRIVER_FILES=$out/vkbridge_icd.json VK_ICD_FILENAMES=
unset VKBRIDGE_HIDE_EXTS VKBRIDGE_MAX_API VKBRIDGE_SYNC
timeout 60 "$out/pipebound_check" >"$work/check.out" 2>&1; rc=$?
stop
if [ $rc != 0 ] || ! grep -q '^made 8 bound 3' "$work/check.out"; then
  cat "$work/check.out"; echo "FAILED: pipebound_check rc $rc"; exit 1
fi
fails=0
lines=$(grep -c 'mem: rss' "$log")
if grep 'mem: rss' "$log" | grep -q 'bound at least once 3[,)]'; then
  echo "  ok   memory line: $(grep -o 'pipelines +[0-9]* ([^)]*)' "$log" | grep 'bound at least once 3' | head -1)"
else
  echo "  FAIL no memory line with 'bound at least once 3' ($lines memory lines; pipelines parts: $(grep -o 'pipelines +[0-9]* ([^)]*)' "$log" | tail -2 | tr '\n' ' '))"
  fails=$((fails+1))
fi
if grep 'mem: rss' "$log" | grep -oE 'pipelines \+[0-9]+ \([0-9]+' | awk '{gsub(/\(/,"",$3); if ($3+0 >= 8) f=1} END {exit !f}'; then
  echo "  ok   made: the total counts the 8 pipelines"
else
  echo "  FAIL made: no memory line with at least 8 pipelines made"; fails=$((fails+1))
fi
[ $fails = 0 ] && echo "OK: 2 steps ($lines memory lines)" || { echo "FAILED: $fails of 2 steps"; exit 1; }
