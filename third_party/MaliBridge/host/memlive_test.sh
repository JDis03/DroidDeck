#!/bin/bash
# The server's GPU-memory counter as a file the app reads (GPU memory): the Mali driver's pages are not in the process's
# smaps Rss, so the app's Memory line cannot see them; the server says them in a file next to its socket, 'mem-live', one line
#   live_kb=<n> dmaheap_kb=<n> export_kb=<n> t=<CLOCK_MONOTONIC seconds>
# memlive_check holds 4 x 64 MB of device memory, then frees it; while held, live_kb must be at least 262144; after it frees, a later
# write must show less. A server of its own, without BC (as imgstat_test). Prints "OK: ..." / "FAILED: ..." last.
cd "$(dirname "$0")"
out=${VKB_OUT:-$PWD/out}
work=$(mktemp -d)
sdir=$work/s
mkdir -p "$sdir" "$work/c"
sock=$sdir/server.sock
srv=
stop() { [ -n "$srv" ] && kill $srv 2>/dev/null && wait $srv 2>/dev/null; srv=; }
trap 'stop; [ -n "$KEEP" ] && echo "kept $work" || rm -rf "${work:?}"' EXIT
log=$work/server.log
env -u VKBRIDGE_HIDE_EXTS -u VKBRIDGE_MODE -u VKBRIDGE_MEM_STATS -u VKBRIDGE_TEX_MAXDIM \
    VK_DRIVER_FILES=${VKB_HOST_ICD:-/usr/share/vulkan/icd.d/radeon_icd.json} VK_ICD_FILENAMES= \
    "$out/vkbridge-server" --socket "$sock" --log "$log" --cache-dir "$work/c" >/dev/null 2>&1 &
srv=$!
for _ in $(seq 100); do [ -S "$sock" ] && break; kill -0 $srv 2>/dev/null || break; sleep 0.1; done
export VKBRIDGE_SOCKET=$sock VK_DRIVER_FILES=$out/vkbridge_icd.json VK_ICD_FILENAMES=
unset VKBRIDGE_HIDE_EXTS VKBRIDGE_MAX_API VKBRIDGE_SYNC
f=$sdir/mem-live
held=0
( timeout 60 "$out/memlive_check" 12 >"$work/check.out" 2>&1; echo $? >"$work/rc" ) &
chk=$!
for _ in $(seq 60); do
  sleep 0.5
  [ -f "$f" ] || continue
  v=$(sed -n 's/^live_kb=\([0-9]*\) .*/\1/p' "$f")
  [ -n "$v" ] && [ "$v" -gt "$held" ] && held=$v
  grep -q freed "$work/check.out" 2>/dev/null && break
done
wait $chk
want=$(awk '$1=="held_kb" {print $2}' "$work/check.out")
fails=0
if [ ! -f "$f" ]; then echo "  FAIL no mem-live file next to the socket"; fails=$((fails+1))
else
  [ "$(wc -l <"$f")" = 1 ] && grep -qE '^live_kb=[0-9]+ dmaheap_kb=[0-9]+ export_kb=[0-9]+ t=[0-9]+$' "$f" \
    && echo "  ok   format: $(cat "$f")" || { echo "  FAIL format: $(cat "$f")"; fails=$((fails+1)); }
  if [ -n "$want" ] && [ "$held" -ge "$want" ]; then echo "  ok   held: live_kb $held >= allocated $want"
  else echo "  FAIL held: live_kb $held, allocated ${want:-none}"; fails=$((fails+1)); fi
  sleep 11
  after=$(sed -n 's/^live_kb=\([0-9]*\) .*/\1/p' "$f")
  if [ -n "$after" ] && [ "$after" -lt $((held - want / 2)) ]; then echo "  ok   destroyed: live_kb $after"
  else echo "  FAIL destroyed: live_kb ${after:-none}, was $held"; fails=$((fails+1)); fi
fi
[ $fails = 0 ] && echo "OK: 3 steps" || { echo "FAILED: $fails of 3 steps"; exit 1; }
