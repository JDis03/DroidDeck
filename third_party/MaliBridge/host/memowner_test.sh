#!/bin/bash
# memowner (server_memory.c): while memory is low, the server says per bridge client what its GPU memory is made of, so a player
# log can split a game's buffers (a player's RE Village on a 12 GB phone, killed in the foreground at ~0.5 GB free: 'buffers 3402M'
# with no owner or kind, 1.44 GB of device-local buffers unexplained). One 'memowner:' line per client holding 16 MB or more:
#   memowner: <comm>(<pid>): memory plain <P>M dmaheap <D>M export <E>M other <O>M | images <I>M: BC <b>M target <t>M other <o>M |
#             buffers <B>M: general <g>M storage <s>M uniform <u>M vertex/index <v>M indirect <n>M transfer <x>M other <r>M |
#             image-chunks <c>M (same memory as the images)   (TRANSFER_DST-only: vkd3d's clear-only buffers over image chunks; not in <B>)
# ('general' = three or more of storage/uniform/vertex-index/indirect at once: vkd3d's heap and placed-resource buffers)
# A server of its own (VKBRIDGE_FAKE_MISSING=bc: images are accounted where the emulation layer runs, as on Mali);
# imgstat_check IMGSTAT_BUFS=1 makes 5 images (1 colour attachment) + 4 buffers (storage 8 MiB bound to memory, uniform 2,
# vertex+index 4, staging 16 transfer-source only, a 6 MiB transfer-destination-only 'image chunk') and holds them.
#   1  told 500 MB free of 8000: the line names imgstat_check, its buffers by kind (8/2/4/16), its target and other images in MB
#      from the sizes the driver gave the checker, and plain memory >= 8M;
#   2  told 6000 MB free: no memowner line;
#   3  VKBRIDGE_MEMOWNER=0 with memory low: no memowner line.
# Prints one line per step and "OK: ..." / "FAILED: ..." last.
cd "$(dirname "$0")"
out=${VKB_OUT:-$PWD/out}
work=$(mktemp -d)
sock=${XDG_RUNTIME_DIR:-/tmp}/vkbridge-memowner-$$.sock
srv=
stop() { [ -n "$srv" ] && kill $srv 2>/dev/null && wait $srv 2>/dev/null; srv=; }
trap 'stop; rm -f "$sock"; [ -n "$KEEP" ] && echo "kept $work" || rm -rf "${work:?}"' EXIT
fails=0
step() { if [ "$1" = 0 ]; then echo "  ok   $2"; else echo "  FAIL $2"; fails=$((fails+1)); fi; }
run() { # run <name> <MemAvailable MB> [env...]
  local name=$1 avail=$2; shift 2
  log=$work/$name.log; rm -f "$sock"; mkdir -p "$work/c-$name"
  env -u VKBRIDGE_HIDE_EXTS -u VKBRIDGE_MODE -u VKBRIDGE_MEM_STATS -u VKBRIDGE_TEX_MAXDIM -u VKBRIDGE_MEMOWNER "$@" \
      VKBRIDGE_FAKE_MEMTOTAL_MB=8000 VKBRIDGE_FAKE_MEMAVAIL_MB=$avail \
      VKBRIDGE_FAKE_MISSING=bc VK_DRIVER_FILES=${VKB_HOST_ICD:-/usr/share/vulkan/icd.d/radeon_icd.json} VK_ICD_FILENAMES= \
      "$out/vkbridge-server" --socket "$sock" --log "$log" --cache-dir "$work/c-$name" >/dev/null 2>&1 &
  srv=$!
  for _ in $(seq 100); do [ -S "$sock" ] && break; kill -0 $srv 2>/dev/null || break; sleep 0.1; done
  VKBRIDGE_SOCKET=$sock VK_DRIVER_FILES=$out/vkbridge_icd.json VK_ICD_FILENAMES= IMGSTAT_BUFS=1 \
      timeout 60 "$out/imgstat_check" 7 >"$work/$name.out" 2>&1; rc=$?
  stop
}
mb() { echo $(( $1 >> 20 )); }
run low 500
sz() { awk -v n="$1" '$1=="size" && $2==n {print $3}' "$work/low.out"; }
tgt=$(sz target); oth=$(( $(sz big_mipped) + $(sz small_mipped) + $(sz flat) + $(sz half) ))
line=$(grep -o 'memowner: imgstat_check([0-9]*): .*' "$log" | tail -1)
want_b="buffers 30M: general 0M storage 8M uniform 2M vertex/index 4M indirect 0M transfer 16M other 0M | image-chunks 6M (same memory as the images)"
want_i="target $(mb $tgt)M other $(mb $oth)M"
plain=$(sed -n 's/.*memory plain \([0-9]*\)M.*/\1/p' <<<"$line")
[ "$rc" = 0 ] && [ -n "$line" ] && grep -qF "$want_b" <<<"$line" && grep -qF "$want_i" <<<"$line" && [ "${plain:-0}" -ge 8 ]
step $? "low: rc $rc; want '$want_b' and '$want_i', plain >= 8: ${line:-no memowner line}"
run plenty 6000
n=$(grep -c 'memowner:' "$log")
[ "$rc" = 0 ] && [ "$n" = 0 ]
step $? "plenty: rc $rc, $n memowner line(s) (want 0)"
run off 500 VKBRIDGE_MEMOWNER=0
n=$(grep -c 'memowner:' "$log"); who=$(grep -c 'memory low, who holds it' "$log")
[ "$rc" = 0 ] && [ "$n" = 0 ] && [ "$who" -ge 1 ]
step $? "VKBRIDGE_MEMOWNER=0: rc $rc, $n memowner line(s) (want 0), low still said ($who 'who holds it')"
[ $fails = 0 ] && echo "OK: 3 steps (memowner: per client while memory is low)" || { echo "FAILED: $fails of 3"; exit 1; }
