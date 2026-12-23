#!/bin/bash
# Game pipeline caches are kept while storage is plentiful (server_pcache.c trim, total_limit). A Mali-G925 tablet 11-21: the cache
# folder sat at ~1 GB (RE8 341 MB, Lies of P 264 MB, ER 132 MB ...) with 59 GB free; our 1 GB least-recently-used trim had deleted
# Sekiro's 15 MB cache (its .vkpc.bc sibling of 11-13 survived), so his next Sekiro session started at '0 KB loaded' and stuttered at
# every new place; 6 player uploads show the same removals (up to 146 MB). A server of its own per case (trim runs at its start), files
# of 1 MB under VKBRIDGE_PCACHE_TOTAL_MB=2 (the base), free storage set by VKBRIDGE_TEST_FREE_MB:
#   A  plentiful (50000 MB free): four game files (4 MB) all kept; the limit said (grown with the free storage)
#   B  low (500 MB free): the limit is the base again: files go until 2 MB fit, and in this order: Steam's pre-caching leftovers
#      (<name>.dl.<pid>.vkpc), then system programs (vulkaninfo, gamescope, Xwayland, steam ...), games last, oldest first;
#      here the two games stay although they are the oldest
# Prints one line per step and "OK: ..." / "FAILED: ..." last.
cd "$(dirname "$0")"
out=${VKB_OUT:-$PWD/out}
work=$(mktemp -d); srv=
trap 'kill $srv 2>/dev/null; wait $srv 2>/dev/null; [ -n "${KEEP:-}" ] && echo "kept $work" || rm -rf "$work"' EXIT
fails=0 steps=0
step() { steps=$((steps+1)); if [ "$1" = 0 ]; then echo "  ok   $2"; else echo "  FAIL $2"; fails=$((fails+1)); fi; }
mk() { head -c 1048576 /dev/zero > "$1/$2"; touch -d "-$3 days" "$1/$2"; }
start() { # start <dir> <log> <free MB>
  local sock=${XDG_RUNTIME_DIR:-/tmp}/vkbridge-pck-$$-$(basename $1).sock; rm -f "$sock"
  env -u VKBRIDGE_PCACHE_TOTAL_MB VKBRIDGE_PCACHE_TOTAL_MB=2 VKBRIDGE_TEST_FREE_MB=$3 VKBRIDGE_PROBE=0 \
      VK_DRIVER_FILES=${VKB_HOST_ICD:-/usr/share/vulkan/icd.d/radeon_icd.json} VK_ICD_FILENAMES= \
      "$out/vkbridge-server" --socket "$sock" --log "$2" --cache-dir "$1" >/dev/null 2>&1 &
  srv=$!
  for _ in $(seq 50); do [ -S "$sock" ] && break; sleep 0.1; done
  sleep 0.5; kill $srv 2>/dev/null; wait $srv 2>/dev/null; srv=; rm -f "$sock"
}
a=$work/a; mkdir -p "$a"
for i in 1 2 3 4; do mk "$a" "13b5-0000-h-steam10$i.vkpc" $((10 - i)); done
start "$a" "$work/a.log" 50000
left=$(cd "$a" && ls *.vkpc | wc -l)
[ "$left" = 4 ] && ! grep -q "removed: the least recently used" "$work/a.log"
step $? "A plentiful storage: all 4 game caches kept ($left left; old code removes the 2 oldest at a 2 MB total)"
b=$work/b; mkdir -p "$b"
mk "$b" "13b5-0000-h-steam201.vkpc" 9; mk "$b" "13b5-0000-h-steam202.vkpc" 8
mk "$b" "13b5-0000-h-steam203.dl.1234.vkpc" 2; mk "$b" "13b5-0000-h-vulkaninfo.vkpc" 1
start "$b" "$work/b.log" 500
left=$(cd "$b" && ls *.vkpc | tr '\n' ' ')
[ "$left" = "13b5-0000-h-steam201.vkpc 13b5-0000-h-steam202.vkpc " ] && grep -q "2 removed, 2 MB freed" "$work/b.log"
step $? "B low storage: base limit again, pre-cache leftover + system program removed first, the 2 older games kept (left: $left)"
if [ $fails = 0 ]; then echo "OK: $steps steps"; else echo "FAILED: $fails of $steps steps"; exit 1; fi
