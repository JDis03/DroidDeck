#!/bin/bash
# A startup probe that faults inside the driver must not leave its abandoned device in the process that then serves the
# games (t127, OWINSTALLHANG 11-30). The device profile is keyed by the bridge build (server_probe.c profile_key), so the first
# start after every update probes again; on the G720 tablet (G720 r44p1) view3d_layers faults there each time (signal 11, the probe
# device abandoned, not destroyed: server_probe.c probe_one), and that first start's Overwatch range load hung the GPU twice
# (r6 L1, r7 R1) while 16 later starts from the cached profile did not. The server now starts itself again (execv, the same
# pid, the same arguments) before it listens whenever a startup probe abandoned a device; the run continues from the profile.
#   1  a fresh cache dir, VKBRIDGE_PROBE_FAKE=view3d_layers:crash: the fault is logged, then "starting again clean", the
#      second image logs "continuing an earlier run" and does not run view3d_layers again (one fault per GPU before it); one pid throughout; it listens;
#      the profile ends complete with view3d_layers recorded as crash;
#   2  the next start (the same cache dir): the cached profile, no restart (later starts are unchanged);
#   3  VKBRIDGE_PROBE_REEXEC=0: the fault, no restart (the switch);
#   4  no fault: no restart;
#   5  VKBRIDGE_PROBE_REEXEC=0 in <cache dir>/env (the app's override file, read as for every switch): the fault, no restart.
# Prints one line per step and "OK: ..." / "FAILED: ..." last.
cd "$(dirname "$0")"
out=${VKB_OUT:-$PWD/out}
work=$(mktemp -d)
sock=${XDG_RUNTIME_DIR:-/tmp}/vkbridge-probe-taint-$$.sock
srv=
fail=0
start() { # start <cache dir> <session dir> [env...]
  local cache=$1 sess=$2
  shift 2
  stop
  rm -f "$sock"
  mkdir -p "$cache" "$sess"
  env "$@" VK_DRIVER_FILES=${VKB_HOST_ICD:-/usr/share/vulkan/icd.d/radeon_icd.json} VK_ICD_FILENAMES= \
    "$out/vkbridge-server" --socket "$sock" --log "$sess/vkbridge-server.log" --cache-dir "$cache" >/dev/null 2>&1 &
  srv=$!
  for _ in $(seq 150); do [ -S "$sock" ] && break; kill -0 $srv 2>/dev/null || break; sleep 0.1; done
}
stop() { [ -n "$srv" ] && kill $srv 2>/dev/null && wait $srv 2>/dev/null; srv=; }
waitdone() { # every "continue in the background" has its "background probes done"
  local n
  for _ in $(seq ${2:-300}); do
    n=$(grep -c "probe(s) continue in the background" "$1" 2>/dev/null)
    [ "${n:-0}" -ge 1 ] && [ "$(grep -c 'probe: background probes done' "$1")" -ge "$n" ] && return 0
    sleep 0.1
  done
  return 1
}
bad() { echo "  FAILED step $1: $2"; fail=1; }
trap 'stop; rm -rf "$work" "$sock"' EXIT

# 1
c=$work/c1; s=$work/s1
start "$c" "$s" VKBRIDGE_PROBE_FAKE=view3d_layers:crash
L=$s/vkbridge-server.log
[ -S "$sock" ] || bad 1 "the server never listened"
waitdone "$L" || bad 1 "background probes not done"
grep -q "probe: view3d_layers faults on purpose" "$L" || bad 1 "the imitated fault did not run"
grep -q "starting again clean" "$L" || bad 1 "no restart after the abandoned probe device"
grep -q "continuing an earlier run" "$L" || bad 1 "the second image did not continue the profile"
[ "$(sed -n '/starting again clean/,$p' "$L" | grep -c 'probe: view3d_layers faults on purpose')" = 0 ] || bad 1 "view3d_layers ran again after the restart"
[ "$(grep -o 'starting (pid [0-9]*' "$L" | sort -u | wc -l)" = 1 ] || bad 1 "more than one pid (the restart must keep the app's child)"
[ "$(grep -c 'starting (pid' "$L")" = 2 ] || bad 1 "want two 'starting' lines (one per image), got $(grep -c 'starting (pid' "$L")"
[ "$(grep -c 'starting again clean' "$L")" = 1 ] || bad 1 "restarted more than once"
kill -0 $srv 2>/dev/null || bad 1 "the server is gone"
pj=$(ls "$c"/probe-*.json 2>/dev/null | head -1)
grep -q '"complete": *true' "$pj" 2>/dev/null || bad 1 "profile not complete"
grep '"view3d_layers"' "$pj" 2>/dev/null | grep -q '"crash"' || bad 1 "view3d_layers not recorded as crash"
echo "step 1: fault -> $(grep -c 'starting again clean' "$L") restart(s), $(grep -c 'starting (pid' "$L") start line(s), profile $(grep -o '"complete": *[a-z]*' "$pj" 2>/dev/null)"
stop

# 2
s=$work/s2
start "$c" "$s" VKBRIDGE_PROBE_FAKE=view3d_layers:crash
L=$s/vkbridge-server.log
sleep 1
grep -q "cached profile" "$L" || bad 2 "not the cached profile"
grep -q "starting again clean" "$L" && bad 2 "restarted on a cached profile (later starts must not change)"
echo "step 2: cached -> $(grep -c 'starting again clean' "$L") restart(s)"
stop

# 3
c=$work/c3; s=$work/s3
start "$c" "$s" VKBRIDGE_PROBE_FAKE=view3d_layers:crash VKBRIDGE_PROBE_REEXEC=0
L=$s/vkbridge-server.log
waitdone "$L" || bad 3 "background probes not done"
grep -q "probe: view3d_layers faults on purpose" "$L" || bad 3 "the imitated fault did not run"
grep -q "starting again clean" "$L" && bad 3 "restarted with VKBRIDGE_PROBE_REEXEC=0"
echo "step 3: REEXEC=0 -> $(grep -c 'starting again clean' "$L") restart(s)"
stop

# 4
c=$work/c4; s=$work/s4
start "$c" "$s"
L=$s/vkbridge-server.log
waitdone "$L" || bad 4 "background probes not done"
grep -q "starting again clean" "$L" && bad 4 "restarted without a fault"
echo "step 4: no fault -> $(grep -c 'starting again clean' "$L") restart(s)"
stop

# 5
c=$work/c5; s=$work/s5
mkdir -p "$c"; echo VKBRIDGE_PROBE_REEXEC=0 > "$c/env"
start "$c" "$s" VKBRIDGE_PROBE_FAKE=view3d_layers:crash
L=$s/vkbridge-server.log
waitdone "$L" || bad 5 "background probes not done"
grep -q "probe: view3d_layers faults on purpose" "$L" || bad 5 "the imitated fault did not run"
grep -q "starting again clean" "$L" && bad 5 "restarted with VKBRIDGE_PROBE_REEXEC=0 in <cache dir>/env"
grep -q "not starting again (VKBRIDGE_PROBE_REEXEC=0)" "$L" || bad 5 "the env file's switch not named"
echo "step 5: env-file REEXEC=0 -> $(grep -c 'starting again clean' "$L") restart(s)"
stop

if [ $fail = 0 ]; then echo "OK: a startup probe's abandoned device never stays in the serving process; later starts unchanged"; else echo "FAILED: probe_taint"; exit 1; fi
