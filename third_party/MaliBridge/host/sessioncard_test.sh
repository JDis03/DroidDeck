#!/bin/bash
# The session card (server_report.c): per game process a "card" in malibridge-report.json
# and a "## Session card" table at the top of malibridge-report.md - the switches in effect for it with their source,
# the session state that can change between runs without a build change (env file hash, stuck pipelines applied at
# start, pipeline cache loaded), and its phases from the perf windows (card v2: a loading window = the bridge's load work
# in it, compile_ms + upload_ms >= 15 % of the window, NOT fps/busy; spans merged across gaps of <= 2 windows; the main
# load = the longest span; gameplay = the non-loading windows after it), fps p50/p10 and GPU MHz p50 per phase. Perf
# windows shortened (VKBRIDGE_TEST_PERF_PERIODS=0.5,2: a window every 2 s); GPU busy/clock are fakes (10 % / 850 MHz).
# hitch_check --slow-first-compile: ~6 s of frames that each wait for a pipeline compile slowed by the server's test hook
# (VKBRIDGE_TEST_CRASH_PIPELINE=slow, VKBRIDGE_TEST_SLOW_S=0.08: a loading screen that compiles), then ~60 fps.
#   1  <cache dir>/env with VKBRIDGE_PV_SUSPEND=0: card_version 2; state.env_hash = FNV-1a 64 of the file; the program's
#      card lists VKBRIDGE_PV_SUSPEND=0 from the env file; one loading span (fps p50 < 15) then gameplay (fps p50 >= 30,
#      GPU 850 MHz), first_gameplay_s after the first frame;
#   2  the md has "## Session card" with a hitch_check row naming the switch and both phases;
#   3  no env file and no stuck-pipelines file: state.env_hash "none", stuck_pipelines_at_start null + stuck_list "none",
#      no switches in the card;
#   4  slow frames that compile nothing (--slow-first: ~10 fps for 6 s, GPU 10 %; RE8's standing gameplay at 12 fps on the
#      S10+ was labelled loading by card v1): no loading span, gameplay from the first frame;
#   5  an empty stuck-pipelines file: stuck_pipelines_at_start 0, stuck_list "read" (card v1 printed -1 for both 3 and 5).
# Prints one line per step and "OK: ..." / "FAILED: ..." last.
cd "$(dirname "$0")"
out=${VKB_OUT:-$PWD/out}
icd=${VKB_CLIENT_ICD:-$out/vkbridge_icd.json}
work=$(mktemp -d)
sock=${XDG_RUNTIME_DIR:-/tmp}/vkbridge-card-$$.sock
srv=
fails=0
stop() { [ -n "$srv" ] && kill $srv 2>/dev/null && wait $srv 2>/dev/null; srv=; }
trap 'stop; rm -f "$sock"; [ -n "$KEEP" ] && echo "kept $work" || rm -rf "$work"' EXIT
root=$work/root
mkdir -p "$root/sys/kernel/gpu"
echo "10 %" >"$root/sys/kernel/gpu/gpu_busy"; echo 850000000 >"$root/sys/kernel/gpu/gpu_clock"
start() { # start <name> [env...]: a server with its own cache dir $work/<name>/c (an env file goes there before)
  local name=$1; shift
  stop; rm -f "$sock"
  sess=$work/$name
  mkdir -p "$sess/c"
  slog=$sess/vkbridge-server.log
  env -u VKBRIDGE_FAKE_MISSING -u VKBRIDGE_HIDE_EXTS -u VKBRIDGE_MODE -u VKBRIDGE_PERF_DIAG -u VKBRIDGE_PV_SUSPEND \
      VKBRIDGE_PROBE=0 VKBRIDGE_PROBE_BUDGET_S=0 VKBRIDGE_TEST_PERF_PERIODS=0.5,2 VKBRIDGE_GPU_SYSFS_ROOT="$root" "$@" \
      VK_DRIVER_FILES=${VKB_HOST_ICD:-/usr/share/vulkan/icd.d/radeon_icd.json} VK_ICD_FILENAMES= \
      "$out/vkbridge-server" --socket "$sock" --log "$slog" --cache-dir "$sess/c" >/dev/null 2>&1 &
  srv=$!
  for _ in $(seq 300); do [ -S "$sock" ] && break; kill -0 $srv 2>/dev/null || break; sleep 0.05; done
}
run() { timeout 120 env -u VKBRIDGE_HITCH_MS VKBRIDGE_SOCKET="$sock" VK_DRIVER_FILES="$icd" VK_ICD_FILENAMES= \
    VKBRIDGE_CLIENT_LOG="$sess/vkbridge-client.log" "$out/hitch_check" "$@" >"$sess/client.out" 2>&1; res=$?; }
# gone: the client left AND the server finished the session report it writes then (md, then json via .tmp + rename); reading the
# json in between read an earlier one (the same race perfdiag_test had, 11-24)
gone() {
  local seen=
  for _ in $(seq 100); do grep -q "client process [0-9]* gone" "$slog" && seen=1 && break; sleep 0.05; done
  [ -n "$seen" ] || sleep 6
  for _ in $(seq 60); do
    if [ ! -e "$sess/malibridge-report.json.tmp" ] && [ ! -e "$sess/malibridge-report.md.tmp" ] &&
       { [ ! -e "$sess/malibridge-report.md" ] || [ ! "$sess/malibridge-report.md" -nt "$sess/malibridge-report.json" ]; }; then return; fi
    sleep 0.05
  done
}
step() { if [ "$1" = 0 ]; then echo "ok   $2"; else echo "FAIL $2"; fails=$((fails+1)); fi; }
card() { # card <mode>: checks on the report json, prints a summary; exit 0 = as expected
  python3 -I - "$sess/malibridge-report.json" "$sess/c/env" "$1" <<'PY'
import json, os, sys
js, envf, mode = sys.argv[1:4]
try:
    d = json.load(open(js))
except Exception as e:
    print("unreadable report:", e); sys.exit(1)
def fnv(b):
    h = 0xcbf29ce484222325
    for c in b:
        h ^= c; h = (h * 0x100000001b3) & 0xffffffffffffffff
    return "%016x" % h
want_hash = fnv(open(envf, "rb").read()) if os.path.exists(envf) else "none"
st = d.get("state") or {}
procs = [p for p in d.get("processes", []) if p.get("comm") == "hitch_check"]
c = procs[0].get("card") if procs else None
print("card_version", d.get("card_version"), "env_hash", st.get("env_hash"), "want", want_hash, "card", json.dumps(c)[:400] if c else None)
ok = d.get("card_version") == 2 and st.get("env_hash") == want_hash and c is not None
if not ok: sys.exit(1)
sw = c.get("switches", [])
if mode == "env":
    ok = any(s.get("name") == "VKBRIDGE_PV_SUSPEND" and s.get("value") == "0" and "env" in s.get("source", "") for s in sw)
    ph = c.get("phases", {})
    ld = ph.get("loading", []); gp = ph.get("gameplay") or {}
    ok = ok and len(ld) >= 1 and ld[0].get("fps_p50", 99) < 15 and gp.get("fps_p50", 0) >= 30 and gp.get("gpu_mhz_p50") == 850 \
        and c.get("first_gameplay_s", -1) > procs[0].get("t_first_frame", 1e9) - 0.01
elif mode == "plain":
    ph = c.get("phases", {})
    ok = not ph.get("loading") and ph.get("loading_spans", -1) == 0 and (ph.get("gameplay") or {}).get("fps_p10", 99) < 15 \
        and abs(c.get("first_gameplay_s", -1) - procs[0].get("t_first_frame", -9)) < 0.15
elif mode == "stuck0":
    ok = st.get("stuck_pipelines_at_start") == 0 and st.get("stuck_list") == "read"
else:
    ok = not sw and st.get("stuck_pipelines_at_start") is None and st.get("stuck_list") == "none"
sys.exit(0 if ok else 1)
PY
}

# 1, 2
start env VKBRIDGE_TEST_CRASH_PIPELINE=slow VKBRIDGE_TEST_SLOW_S=0.08
printf 'VKBRIDGE_PV_SUSPEND=0\n' >"$sess/c/env"
run --steady 16000 --slow-first-compile 6000
gone
out1=$(card env); st=$?
step $st "1 env switch + phases: $out1"
md=$sess/malibridge-report.md
row=$(sed -n '/^## Session card/,/^## /p' "$md" | grep 'hitch_check')
echo "$row" | grep -q 'VKBRIDGE_PV_SUSPEND=0' && echo "$row" | grep -qi 'loading' && echo "$row" | grep -qi 'gameplay'
step $? "2 md Session card row: ${row:-none}" 
stop
# 3
start none
run --steady 6000
gone
out3=$(card none); st=$?
step $st "3 no env file, no stuck list: $out3"
stop
# 4
start plain
run --steady 16000 --slow-first 6000
gone
out4=$(card plain); st=$?
step $st "4 slow frames without compiles = no loading span: $out4"
stop
# 5
mkdir -p "$work/stuck0/c"; printf '# nothing stuck\n' >"$work/stuck0/c/stuck-pipelines"
start stuck0
run --steady 4000
gone
out5=$(card stuck0); st=$?
step $st "5 empty stuck list = 0 applied: $out5"
stop
[ $fails = 0 ] && echo "OK: session card" || echo "FAILED: $fails step(s)"
[ $fails = 0 ]
