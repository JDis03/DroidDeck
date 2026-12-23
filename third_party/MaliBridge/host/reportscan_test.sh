#!/bin/bash
# The session report's artefact scan (server_report.c artefacts(): the cache dir, stuck-spirv/, dump-spirv/) must not stat every
# old file at every rewrite. A Mali-G925 tablet, Elden Ring, 11-21 (server profile #2, plain test84, dwarf): 10 % of the
# server's cycles in fstatat + 3 % in getdents64, all from report_main -> write_report -> write_md/write_json -> artefacts() (a
# dump-spirv with thousands of earlier sessions' shaders, listed and stat'ed twice every 5 s). A server of its own with 2000 old
# files in dump-spirv/ and one 'failed-*' file in the cache dir, hitch_check presenting ~12 s (several report rewrites), the
# server under strace -c:
#   1  the report still names failed-* files (the scan's own job);
#   2  stat-family calls of the whole server <= 5500: each folder listed ONCE (the artefact list + the dump folder's size line, 2000 each; the cache dir's failed-* only until 40 are kept)
#      plus ~1500 of everything else; before, every rewrite listed it again (19068 in this run).
# Prints one line per step and "OK: ..." / "FAILED: ..." last. SKIP without strace.
cd "$(dirname "$0")"
out=${VKB_OUT:-$PWD/out}
command -v strace >/dev/null || { echo "OK: 0 steps (SKIP: no strace)"; exit 0; }
work=$(mktemp -d); sock=${XDG_RUNTIME_DIR:-/tmp}/vkbridge-rscan-$$.sock; srv=
trap 'kill $srv 2>/dev/null; wait $srv 2>/dev/null; rm -f "$sock"; [ -n "${KEEP:-}" ] && echo "kept $work" || rm -rf "$work"' EXIT
fails=0 steps=0
step() { steps=$((steps+1)); if [ "$1" = 0 ]; then echo "  ok   $2"; else echo "  FAIL $2"; fails=$((fails+1)); fi; }
c=$work/c; mkdir -p "$c/dump-spirv" "$work/r"
for i in $(seq 2000); do : > "$c/dump-spirv/h-$(printf %016x $i).spv"; done
# ... and 2000 old failed-*.spv in the cache dir itself (earlier sessions' failed shaders pile up there; the G925 tablet had no dump-spirv)
for i in $(seq 2000); do : > "$c/failed-old-$i-0-vs.spv"; done
touch -d '2 days ago' "$c"/dump-spirv/* "$c"/failed-old-*; echo x > "$c/failed-test-1-0-vs.spv"
rm -f "$sock"
strace -f -qq -c -o "$work/strace.txt" -e trace=stat,lstat,fstat,newfstatat,statx env -u VKBRIDGE_REPORT VKBRIDGE_PROBE_BUDGET_S=0 VKBRIDGE_REPORT_DIR="$work/r" \
    VK_DRIVER_FILES=${VKB_HOST_ICD:-/usr/share/vulkan/icd.d/radeon_icd.json} VK_ICD_FILENAMES= \
    "$out/vkbridge-server" --socket "$sock" --log "$work/s.log" --cache-dir "$c" >/dev/null 2>&1 &
srv=$!
for _ in $(seq 200); do [ -S "$sock" ] && break; sleep 0.1; done
VKBRIDGE_SOCKET=$sock VK_DRIVER_FILES=$out/vkbridge_icd.json VK_ICD_FILENAMES= timeout 60 "$out/hitch_check" --steady 12000 >/dev/null 2>&1
sleep 6
# the traced server: strace's child (by parent pid, never a name match); strace writes its summary when it exits
child=$(ps -o pid= --ppid $srv | head -1 | tr -d ' ')
[ -n "$child" ] && kill -TERM $child 2>/dev/null
for _ in $(seq 50); do kill -0 $srv 2>/dev/null || break; sleep 0.2; done
[ -n "$child" ] && kill -KILL $child 2>/dev/null; kill $srv 2>/dev/null; wait $srv 2>/dev/null; srv=
md=$(ls "$work"/r/*.md 2>/dev/null | head -1)
[ -n "$md" ] && grep -q 'failed-.*-0-vs.spv' "$md"
step $? "1 the report names the failed-* file (${md:-no report})"
n=$(awk '$NF ~ /^(stat|lstat|fstat|newfstatat|statx)$/ {s += $4} END {print s+0}' "$work/strace.txt")
[ "$n" -le 5500 ]
step $? "2 stat-family calls of the server: $n (want <= 5500: 2000 old dump files listed once per scanner, not per rewrite; old code 19068)"
if [ $fails = 0 ]; then echo "OK: $steps steps"; else echo "FAILED: $fails of $steps steps"; exit 1; fi
