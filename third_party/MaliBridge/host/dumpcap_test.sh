#!/bin/bash
# SPIR-V evidence mode is capped (server_emu_shader.c vkb_emu_dumping / vkb_dump_take). A Mali-G925 tablet 11-21: a dump-spirv/ left
# by GPU_PROF=2 runs held 287,779 files; every later session ran in evidence mode and wrote thousands of files per Elden Ring load.
# A server of its own per case, compileburst_check as the client (modules + pipelines):
#   A  dump-spirv already holds VKBRIDGE_DUMP_CAP (10) files: evidence mode OFF, one warning, no file added;
#   B  empty dump-spirv, VKBRIDGE_DUMP_CAP=3: at most 3 files, one 'saving STOPPED' warning;
#   C  empty dump-spirv, default cap: evidence mode still saves (more than 3 files), no warning.
# D empty dump-spirv, VKBRIDGE_DUMP_CAP=3 in <cache dir>/env only (how a device run sets it, G925 tablet 11-24: the line was
#      read, 'override from .../env: VKBRIDGE_DUMP_CAP=400', and saving still said 'stops at 20000'): at most 3 files, one warning.
# Prints one line per step and "OK: ..." / "FAILED: ..." last.
cd "$(dirname "$0")"
out=${VKB_OUT:-$PWD/out}
# the emu layer (where driver modules are saved) runs under the Mali profile, as in run_tests.sh
[ -n "${VKB_MALI_PROFILE_CUR:-}" ] || . ./mali_profile.sh >/dev/null
work=$(mktemp -d); srv=
trap 'kill $srv 2>/dev/null; wait $srv 2>/dev/null; [ -n "${KEEP:-}" ] && echo "kept $work" || rm -rf "$work"' EXIT
fails=0 steps=0
step() { steps=$((steps+1)); if [ "$1" = 0 ]; then echo "  ok   $2"; else echo "  FAIL $2"; fails=$((fails+1)); fi; }
run() { # $1 case dir, rest: env for the server
    local c=$1; shift; local sock=${XDG_RUNTIME_DIR:-/tmp}/vkbridge-dcap-$$-$(basename $c).sock; rm -f "$sock"
    env -u VKBRIDGE_DUMP_CAP "$@" VKBRIDGE_PROBE_BUDGET_S=0 VKBRIDGE_REPORT_DIR="$c/r" \
        VK_DRIVER_FILES=${VKB_HOST_ICD:-/usr/share/vulkan/icd.d/radeon_icd.json} VK_ICD_FILENAMES= \
        "$out/vkbridge-server" --socket "$sock" --log "$c/s.log" --cache-dir "$c/cache" >/dev/null 2>&1 &
    srv=$!
    for _ in $(seq 200); do [ -S "$sock" ] && break; sleep 0.1; done
    VKBRIDGE_SOCKET=$sock VK_DRIVER_FILES=$out/vkbridge_icd.json VK_ICD_FILENAMES= timeout 60 "$out/compileburst_check" >/dev/null 2>&1
    kill -INT $srv 2>/dev/null; for _ in $(seq 50); do kill -0 $srv 2>/dev/null || break; sleep 0.1; done
    kill $srv 2>/dev/null; wait $srv 2>/dev/null; srv=; rm -f "$sock"
}
files() { ls "$1/cache/dump-spirv" 2>/dev/null | wc -l; }
for k in A B C D; do mkdir -p "$work/$k/cache/dump-spirv" "$work/$k/r"; done
for i in $(seq 10); do : > "$work/A/cache/dump-spirv/old-$i.spv"; done
run "$work/A" VKBRIDGE_DUMP_CAP=10
n=$(files "$work/A"); w=$(grep -c 'SPIR-V evidence mode OFF' "$work/A/s.log")
[ "$n" = 10 ] && [ "$w" = 1 ]
step $? "A folder at the cap: files $n (want 10, none added), 'evidence mode OFF' lines $w (want 1)"
run "$work/B" VKBRIDGE_DUMP_CAP=3
n=$(files "$work/B"); w=$(grep -c 'saving STOPPED' "$work/B/s.log")
[ "$n" -le 3 ] && [ "$w" = 1 ]
step $? "B cap 3: files $n (want <= 3), 'saving STOPPED' lines $w (want 1)"
run "$work/C"
n=$(files "$work/C"); w=$(grep -c 'evidence mode OFF\|saving STOPPED' "$work/C/s.log"); on=$(grep -c 'SPIR-V evidence mode: driver modules saved' "$work/C/s.log")
[ "$n" -gt 3 ] && [ "$w" = 0 ] && [ "$on" -ge 1 ]
step $? "C default cap: files $n (want > 3), warnings $w (want 0), evidence-mode line $on (want >= 1)"
echo VKBRIDGE_DUMP_CAP=3 > "$work/D/cache/env"
run "$work/D"
n=$(files "$work/D"); w=$(grep -c 'saving STOPPED' "$work/D/s.log")
[ "$n" -le 3 ] && [ "$w" = 1 ]
step $? "D cap 3 from <cache dir>/env: files $n (want <= 3), 'saving STOPPED' lines $w (want 1)"
if [ $fails = 0 ]; then echo "OK: $steps steps"; else echo "FAILED: $fails of $steps steps"; exit 1; fi
