#!/bin/bash
# The session report's "limited by" line (server_limit.c, server_report.c) end to end on the host: no Mali here, so the counter thread's
# input is a file (VKBRIDGE_GPU_BUSY_FAKE: "<busy %> <MHz>") and the game's threads are a fake /proc tree (VKBRIDGE_PROC_DIR) that a
# helper keeps advancing, for a host program that holds a device and presents (its frames line written by the test).
#   1  GPU phase (busy 95 % at 1100 MHz, hottest thread 40 %, 16 s): report.md says "limited by: mostly GPU", names the median and
#      the clock; the .json has limit.verdict GPU; vkbridge-gpubusy.txt holds the window; the clock row falls back to the counters
#      when the host has no sysfs GPU clock;
#   2  CPU phase (busy 20 %, thread "Sekiro.exe" 78 %, 40 s): "mostly CPU" with the thread's name, the GPU phase still listed;
#   3  a background thread (dxvk-shader-1) at 100 % never counts as the CPU limit;
#   4  VKBRIDGE_GPU_BUSY unset (a second server): no "limited by" line, "limit": null, no gpubusy file.
# Prints one line per step and "OK: ..." / "FAILED: ..." last.
cd "$(dirname "$0")"
out=${VKB_OUT:-$PWD/out}
work=$(mktemp -d)
sess=$work/s
mkdir -p "$sess" "$work/proc"
fake=$work/fake_gpu
echo "95 1100" >"$fake"
sock=${XDG_RUNTIME_DIR:-/tmp}/vkbridge-lim-$$.sock
sock2=${XDG_RUNTIME_DIR:-/tmp}/vkbridge-lim2-$$.sock
common="VKBRIDGE_PROBE=0 VK_DRIVER_FILES=${VKB_HOST_ICD:-/usr/share/vulkan/icd.d/radeon_icd.json} VK_ICD_FILENAMES="
env VKBRIDGE_GPU_BUSY=1 VKBRIDGE_GPU_BUSY_FAKE=$fake VKBRIDGE_PROC_DIR=$work/proc $common \
    "$out/vkbridge-server" --socket "$sock" --log "$sess/vkbridge-server.log" --cache-dir "$work/c" >/dev/null 2>&1 &
srv=$!
for _ in $(seq 50); do [ -S "$sock" ] && break; sleep 0.1; done
trap 'kill $srv $srv2 $prog $prog2 $feed $thr 2>/dev/null; rm -f "$sock" "$sock2"; [ -n "$KEEP" ] && echo "kept $work" || rm -rf "$work"' EXIT
export VKBRIDGE_SOCKET=$sock VK_DRIVER_FILES=$out/vkbridge_icd.json VK_ICD_FILENAMES=
fails=0 steps=0
step() { steps=$((steps+1)); if [ "$1" = 0 ]; then echo "  ok   $2"; else echo "  FAIL $2"; fails=$((fails+1)); fi; }
mono() { python3 -c 'import time; print("%.3f" % time.monotonic())'; }

"$out/pcache_check" --count 2 --hold 90 >$work/a.log 2>&1 &
prog=$!
( while :; do t=$(mono); echo "pid=$prog comm=pcache_check presents=600 t_first=$t t_last=$t fps_avg=19.0 fps_p50=19.0 swapchains=1 external=0" \
    >"$sess/vkbridge-frames-$prog.txt"; sleep 0.5; done ) &
feed=$!
# the fake threads: main thread share and name from $work/shares ("<main name> <main %> <shader %>"), advanced twice a second
echo "Game.exe 40 100" >"$work/shares"
python3 -I - "$work/proc" "$prog" "$work/shares" <<'PY' &
import os, sys, time
root, pid, shares = sys.argv[1], int(sys.argv[2]), sys.argv[3]
d = f"{root}/{pid}/task"
os.makedirs(d, exist_ok=True)
t0 = time.monotonic(); last = t0; acc = {pid: 0.0, pid + 1: 0.0, pid + 2: 0.0}
while True:
    time.sleep(0.5)
    now = time.monotonic(); dt = now - last; last = now
    try:
        name, main, shader = open(shares).read().split()
    except Exception:
        continue
    rate = {pid: float(main), pid + 1: 15.0, pid + 2: float(shader)}
    names = {pid: name, pid + 1: "dxvk-submit", pid + 2: "dxvk-shader-1"}
    for tid, r in rate.items():
        acc[tid] += r / 100.0 * dt * 100  # clock ticks (100 Hz)
        p = f"{d}/{tid}"; os.makedirs(p, exist_ok=True)
        tmp = f"{p}/.stat.tmp"
        open(tmp, "w").write(f"{tid} ({names[tid]}) S 1 1 1 0 -1 0 0 0 0 0 {int(acc[tid])} 0 0 0 20 0 1 0 1 2 3\n")
        os.replace(tmp, f"{p}/stat")
PY
thr=$!
sleep 22
md=$(cat "$sess/malibridge-report.md" 2>/dev/null)
js=$sess/malibridge-report.json
line=$(grep -m1 -o "limited by: .*" <<<"$md")
step $(grep -q "limited by: mostly GPU" <<<"$md"; echo $?) "1a GPU phase: ${line:0:150}"
step $(grep -q "GPU busy median 95%.*1100 MHz" <<<"$md"; echo $?) "1b busy median 95 % at 1100 MHz"
v=$(python3 -c 'import json,sys; d=json.load(open(sys.argv[1])); l=[p["limit"] for p in d["processes"] if p.get("limit")]; print(l[0]["verdict"] if l else "none")' "$js" 2>&1)
step $([ "$v" = GPU ]; echo $?) "1c json limit.verdict '$v'"
step $(grep -q '^busy= 95.0 mhz= 1100$' "$sess/vkbridge-gpubusy.txt" 2>/dev/null; echo $?) "1d vkbridge-gpubusy.txt: $(cat "$sess/vkbridge-gpubusy.txt" 2>/dev/null)"
if grep -q "GPU clock not readable\|the GPU counters" <<<"$md"; then
  step $(grep -q "GPU 1100-1100 MHz (from the GPU counters" <<<"$md" || ! grep -q "GPU clock not readable" <<<"$md"; echo $?) "1e clock row: $(grep -o 'GPU [0-9]*-[0-9]* MHz ([^)]*)\|GPU clock not readable' <<<"$md" | head -1)"
else step 0 "1e clock row: the host has a sysfs GPU clock, kept"; fi

echo "20 1100" >"$fake"
echo "Sekiro.exe 78 100" >"$work/shares"
sleep 42
md=$(cat "$sess/malibridge-report.md" 2>/dev/null)
line=$(grep -m1 -o "limited by: .*" <<<"$md")
step $(grep -q "limited by: mostly CPU" <<<"$md" && grep -q "thread Sekiro.exe (up to 7[0-9]% of a core)\|thread Sekiro.exe (up to 8[0-9]% of a core)" <<<"$md"; echo $?) "2a CPU phase: ${line:0:200}"
step $(grep -q "otherwise GPU" <<<"$md"; echo $?) "2b the GPU phase is still listed"
step $(! grep -q "thread dxvk-shader" <<<"$md"; echo $?) "3  the compile thread at 100 % is not the CPU limit"

# 4: the switch off
export VKBRIDGE_SOCKET=$sock2
sess2=$work/s2; mkdir -p "$sess2"
env $common "$out/vkbridge-server" --socket "$sock2" --log "$sess2/vkbridge-server.log" --cache-dir "$work/c2" >/dev/null 2>&1 &
srv2=$!
for _ in $(seq 50); do [ -S "$sock2" ] && break; sleep 0.1; done
"$out/pcache_check" --count 2 --hold 25 >$work/b.log 2>&1 &
prog2=$!
( while :; do t=$(mono); echo "pid=$prog2 comm=pcache_check presents=600 t_first=$t t_last=$t fps_avg=19.0 fps_p50=19.0 swapchains=1 external=0" \
    >"$sess2/vkbridge-frames-$prog2.txt"; sleep 0.5; done ) &
feed2=$!
sleep 17
kill $feed2 2>/dev/null
step $([ -s "$sess2/malibridge-report.md" ] && ! grep -q "limited by" "$sess2/malibridge-report.md" && grep -q '"limit": null' "$sess2/malibridge-report.json" && [ ! -e "$sess2/vkbridge-gpubusy.txt" ]; echo $?) "4  switch off: no line, limit null, no gpubusy file"

if [ $fails = 0 ]; then echo "OK: $steps steps"; else echo "FAILED: $fails of $steps steps"; fi
[ $fails = 0 ]
