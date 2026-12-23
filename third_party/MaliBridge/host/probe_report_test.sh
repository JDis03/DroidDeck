#!/bin/bash
# The startup probe (server_probe.c) and the session report (server_report.c), on the desktop
# driver with a server of its own (socket, cache directory, session folder), failures imitated
# with VKBRIDGE_PROBE_FAKE:
#   1  every probe passes natively: nothing switched on (the emulation mask stays as detected),
#      the device profile is written, complete;
#   2  the next start reads the profile instead of probing;
#   3  imitated failures heal themselves: a wrong divisor and a faulting push descriptor get their
#      emulations, a layer geometry stage drawn wrong gets the fold, a hanging LUT-shaped compile
#      gets the stand-in at once - checked through the bridge by divisor_check, gsfold_check (fold
#      up front) and gsfold_check --lut (stand-in texels, no timeout);
#   4  VKBRIDGE_PROBE_APPLY=0: the same failures recorded, nothing switched on (negative control);
#   5  a start that ends inside a probe without a word (_exit): run again, and recorded as died
#      when it ends so 3 starts in a row (the separate server marks its aborts; a kill does not
#      count at once), the rest finished (probe_end_test.sh: stops, kills, aborts, hangs);
#   6  a start budget too small for the probes: the rest runs in the background, the profile
#      completes;
#   7  the session report: summary with the probe's issues, the clients (smoke, vkcube with its
#      frames), JSON that parses; the diff tool tells step 1's profile from step 3's;
#  13  Wine lock wait timeouts (err:sync:RtlpWaitForCriticalSection) in session.log: a Summary item per lock and thread.
#  14  a video decoder that could not be made (winegstreamer transform) in session.log: a Summary item per game.
#  15  Android's thermal status from the clock log's '| thermal N' field, not a zone name ('soc_thermal 58.0').
#  16  the HUD process (mangoapp, capped at 12 fps) is no low frame rate issue; a game at 11.9 fps still is.
#  17  a frozen session (the app suspends it: server and game stopped together) is no "presents stopped" issue; a game that stops
#      alone while the bridge runs on (a real hang) still is.
# Prints one line per step and "OK: ..." / "FAILED: ..." last.
cd "$(dirname "$0")"
out=${VKB_OUT:-$PWD/out}
tools=$PWD/../tools
work=$(mktemp -d)
sock=${XDG_RUNTIME_DIR:-/tmp}/vkbridge-probe-$$.sock
srv=
start() { # start <cache dir> <session dir> [env...]
  local cache=$1 sess=$2
  shift 2
  stop
  rm -f "$sock"
  mkdir -p "$cache" "$sess"
  env VKBRIDGE_PROBE_TIMEOUT_S=1 "$@" VK_DRIVER_FILES=${VKB_HOST_ICD:-/usr/share/vulkan/icd.d/radeon_icd.json} VK_ICD_FILENAMES= \
    "$out/vkbridge-server" --socket "$sock" --log "$sess/vkbridge-server.log" --cache-dir "$cache" >/dev/null 2>&1 &
  srv=$!
  for _ in $(seq 150); do [ -S "$sock" ] && break; kill -0 $srv 2>/dev/null || break; sleep 0.1; done
}
stop() { [ -n "$srv" ] && kill $srv 2>/dev/null && wait $srv 2>/dev/null; srv=; }
trap 'stop; rm -f "$sock"; [ -n "$KEEP" ] && echo "kept $work" || rm -rf "$work"' EXIT
export VKBRIDGE_SOCKET=$sock VK_DRIVER_FILES=$out/vkbridge_icd.json VK_ICD_FILENAMES=
unset VKBRIDGE_HIDE_EXTS VKBRIDGE_FAKE_MISSING
fails=0
step() { if [ "$1" = 0 ]; then echo "  ok   $2"; else echo "  FAIL $2"; fails=$((fails+1)); fi; }
emu_of() { grep -m1 -o 'emulating 0x[0-9a-f]*' "$1" | tail -1 | cut -d' ' -f2; }
fake=divisor:fail,push_descriptor:crash,layer_gs:fail,compile_aces:hang

# 1
start $work/c1 $work/s1 VKBRIDGE_PROBE_BUDGET_S=0
log=$work/s1/vkbridge-server.log
prof=$(ls $work/c1/probe-*.json 2>/dev/null | head -1)
[ -S "$sock" ] && grep -q "probe: probing .* a fresh run" $log && ! grep -q "probe: emulations switched on" $log &&
  [ -n "$prof" ] && grep -q '"complete": true' "$prof" && [ "$(grep -c '"status": "pass"' "$prof")" -ge 15 ] &&
  ! grep -q '"status": "\(fail\|crash\|hang\|died\)"' "$prof"
step $? "every probe passes on the desktop driver: nothing switched on ($(emu_of $log); $(grep -c '"status": "pass"' "$prof" 2>/dev/null) passed, $(grep -m1 -o 'probe: [0-9]* ms at start' $log))"
# 2
start $work/c1 $work/s2 VKBRIDGE_PROBE_BUDGET_S=0
grep -q "probe: device profile .* not passed" $work/s2/vkbridge-server.log && ! grep -q "probe: probing" $work/s2/vkbridge-server.log
step $? "next start: the cached profile, no probing ($(grep -m1 -o 'device profile .*' $work/s2/vkbridge-server.log | cut -c1-60)...)"
# 3
start $work/c3 $work/s3 VKBRIDGE_PROBE_BUDGET_S=0 VKBRIDGE_PROBE_FAKE=$fake
log=$work/s3/vkbridge-server.log
emu=$(emu_of $log)
prof3=$(ls $work/c3/probe-*.json 2>/dev/null | head -1)
grep -q "probe: divisor fail .*vertex attribute divisor EMULATED instead" $log &&
  grep -q "probe: push_descriptor crash .*push descriptors EMULATED instead" $log &&
  grep -q '"name": "compile_aces", "status": "hang"' "$prof3" && grep -q '"name": "push_descriptor", "status": "crash"' "$prof3" &&
  [ $(( ${emu:-0} & 0x4002 )) = $((0x4002)) ]
step $? "imitated failures: divisor and push descriptors emulated (emulating $emu), the crash and the hang recorded"
timeout 60 "$out/divisor_check" >$work/3a.log 2>&1 && timeout 60 "$out/vkbridge-smoke" >>$work/3a.log 2>&1
step $? "  the emulated divisor draws right, smoke passes on emulated push descriptors ($(grep -m1 'checks, ' $work/3a.log); $(tail -1 $work/3a.log))"
timeout 60 "$out/gsfold_check" >$work/3b.log 2>&1 && grep -q "pass-through geometry stage folded into the vertex shader) for stages .*: built" $log
step $? "  layer geometry stage folded up front, picture right ($(tail -1 $work/3b.log))"
timeout 60 "$out/gsfold_check" --lut >$work/3c.log 2>&1 && grep -q "LUT pipeline built with its neutral stand-in at once" $log && ! grep -q "TIMED OUT" $log
step $? "  UE4 LUT shape: the stand-in at once, no timeout, its texels ($(tail -1 $work/3c.log))"
# 4
start $work/c4 $work/s4 VKBRIDGE_PROBE_BUDGET_S=0 VKBRIDGE_PROBE_FAKE=$fake VKBRIDGE_PROBE_APPLY=0
log=$work/s4/vkbridge-server.log
emu=$(emu_of $log)
grep -q "would be emulated (VKBRIDGE_PROBE_APPLY=0)" $log && ! grep -q "probe: emulations switched on" $log && [ $(( ${emu:-0} & 0x4002 )) = 0 ]
step $? "VKBRIDGE_PROBE_APPLY=0: recorded, nothing switched on (emulating $emu)"
# 5
start $work/c5 $work/s5 VKBRIDGE_PROBE_BUDGET_S=0 VKBRIDGE_PROBE_FAKE=waits:die
sleep 0.5
died=0; kill -0 $srv 2>/dev/null || died=1
srv=
grep -q '"running": "waits"' $work/c5/probe-*.json 2>/dev/null; marked=$?
# (each GPU ends there 3 times: a desktop with two takes seven starts)
for k in 1 2 3 4 5 6 7 8; do
  start $work/c5 $work/s5$k VKBRIDGE_PROBE_BUDGET_S=0 VKBRIDGE_PROBE_FAKE=waits:die
  [ -S "$sock" ] && break
  srv=
done
log=$work/s5$k/vkbridge-server.log
ok=1
for f in $work/c5/probe-*.json; do grep -q '"name": "waits", "status": "died"' $f && grep -q '"complete": true' $f || ok=0; done
[ $died = 1 ] && [ $marked = 0 ] && [ -S "$sock" ] && grep -q 'ended inside the "waits" probe (ended after [0-9]* ms without a word.*1 of 3' $work/s5*/vkbridge-server.log &&
  grep -q 'died inside the "waits" probe (.*on 3 starts in a row' $work/s5*/vkbridge-server.log && [ $ok = 1 ]
step $? "a start that ended inside a probe without a word: run again, died on the 3rd in a row, profile completed ($k starts)"
# 6
start $work/c6 $work/s6 VKBRIDGE_PROBE_BUDGET_S=0.000001
log=$work/s6/vkbridge-server.log
for _ in $(seq 100); do grep -q "background probes done" $log && break; sleep 0.1; done
[ -S "$sock" ] && grep -q "probe(s) continue in the background" $log && grep -q "background probes done" $log &&
  grep -q '"complete": true' $(ls $work/c6/probe-*.json | head -1)
step $? "start budget exceeded: the rest probed in the background, profile complete"
# 7 (with test switches left on: SPIR-V evidence mode and an env override, flagged at the top)
mkdir -p $work/c3/dump-spirv
echo "VKBRIDGE_REPORT_TEST_SWITCH=1" >$work/c3/env
start $work/c3 $work/s7 VKBRIDGE_PROBE_BUDGET_S=0 VKBRIDGE_PROBE_FAKE=$fake
export VKBRIDGE_CLIENT_LOG=$work/s7/vkbridge-client.log
timeout 60 "$out/vkbridge-smoke" >$work/7a.log 2>&1
vk=0
if command -v vkcube-wayland >/dev/null && [ -n "$WAYLAND_DISPLAY" ]; then timeout 30 vkcube-wayland --c 150 >/dev/null 2>&1; vk=1; fi
unset VKBRIDGE_CLIENT_LOG
for _ in $(seq 120); do grep -q '"name": "vkbridge-smoke"' $work/s7/malibridge-report.json 2>/dev/null && { [ $vk = 0 ] || grep -q 'fps_avg=[1-9]' $work/s7/malibridge-report.json; } && break; sleep 0.1; done
rep=$work/s7/malibridge-report.md
python3 -c "import json,sys; r=json.load(open(sys.argv[1])); assert r['issue_count'] >= 3 and len(r['processes']) >= 1 and r['probe'][0]['results']" \
  $work/s7/malibridge-report.json 2>$work/7j.log &&
  grep -q "^## Summary: [0-9]* issues" $rep && grep -q "probe divisor\( (GPU 0)\)\?: fail -> vertex attribute divisor emulated" $rep &&
  grep -q "probe compile_aces\( (GPU 0)\)\?: hang -> UE4 LUT pipelines get their stand-in at once" $rep && grep -q "### vkbridge-smoke" $rep &&
  grep -q "pipelines: [0-9]* built" $rep && { [ $vk = 0 ] || grep -q "frames: \`pid=.*presents=" $rep; } &&
  [ $(grep -n -m1 "^> \*\*Warning, test switch on: SPIR-V evidence mode" $rep | cut -d: -f1) -lt $(grep -n -m1 "^## Summary" $rep | cut -d: -f1) ] &&
  grep -q "^> \*\*Warning, test switch on: overrides from .*VKBRIDGE_REPORT_TEST_SWITCH=1" $rep && grep -q "test switch on: SPIR-V evidence mode" $work/s7/malibridge-report.json
step $? "session report: test switches flagged on top, $(grep -m1 -o 'Summary: [0-9]* issues' $rep), $(grep -c '^### ' $rep) processes$([ $vk = 1 ] && echo ", vkcube's frames: $(grep -o 'fps_avg=[0-9.]*' $rep | head -1)")"
python3 "$tools/malibridge_report_diff.py" "$prof" "$prof3" >$work/7d.log 2>&1
grep -q "probe divisor: pass -> fail, emu 0x0 -> 0x2" $work/7d.log && grep -q "probe compile_aces: pass -> hang" $work/7d.log &&
  ! python3 "$tools/malibridge_report_diff.py" "$prof" "$prof3" --regressions >/dev/null 2>&1 &&
  python3 "$tools/malibridge_report_diff.py" $work/s7/malibridge-report.json $work/s7/malibridge-report.json | grep -q "issues: \([0-9]*\) -> \1"
step $? "report diff: the imitated failures tell profile 3 from profile 1 ($(grep -c '^probe' $work/7d.log) probe differences)"
# 11 (a player's 0.5.6 report: the app's own Performance switches, written by the app into <cache dir>/env's passthrough
# block at every session start, were flagged "test switch on: overrides"; only lines outside that block are a tester's override)
mkdir -p $work/c11
printf '%s\n' '# >>> droiddeck-env passthrough (written by the app at session start; lines here come from droiddeck-env)' \
  'VKBRIDGE_HUD_FPS=12' 'VKBRIDGE_PACER=1' '# <<< droiddeck-env passthrough' 'VKBRIDGE_REPORT_TEST_SWITCH=1' >$work/c11/env
start $work/c11 $work/s11 VKBRIDGE_PROBE_BUDGET_S=0
export VKBRIDGE_CLIENT_LOG=$work/s11/vkbridge-client.log
timeout 60 "$out/vkbridge-smoke" >$work/11a.log 2>&1
unset VKBRIDGE_CLIENT_LOG
for _ in $(seq 120); do grep -q '"name": "vkbridge-smoke"' $work/s11/malibridge-report.json 2>/dev/null && break; sleep 0.1; done
rep=$work/s11/malibridge-report.md
grep -q "^> \*\*Warning, test switch on: overrides from .*: VKBRIDGE_REPORT_TEST_SWITCH=1\*\*" $rep &&
  ! grep -q "Warning, test switch on: overrides.*VKBRIDGE_PACER" $rep && grep -q "app settings for this session: VKBRIDGE_HUD_FPS=12 VKBRIDGE_PACER=1" $rep
step $? "session report: the app's passthrough lines are app settings, only the line outside the block is a test switch ($(grep -m1 -o 'app settings for this session: [^*]*' $rep))"

# 12 (a player's Prince of Persia: a launcher and its game under one Steam id: PrinceOfPersia.exe made a device and drew
# nothing, POP3.exe drew 600-4455 frames under the process name '-007' (its first argument); the report listed the launcher's
# 'exited ... (0 frames); a Proton log helps' as an issue and named the game '-007'): a launcher's empty exit is a note when a process
# of the same game drew, and a process named like an argument is shown by its Vulkan application name
mkdir -p $work/c12 $work/bin12
cp "$out/vkbridge-smoke" "$work/bin12/Launcher.exe"; cp "$out/present_late_check" "$work/bin12/-007"
start $work/c12 $work/s12 VKBRIDGE_PROBE_BUDGET_S=0
export VKBRIDGE_CLIENT_LOG=$work/s12/vkbridge-client.log
SteamAppId=4242 timeout 60 "$work/bin12/Launcher.exe" >$work/12a.log 2>&1
SteamAppId=4242 timeout 120 "$work/bin12/-007" ok --delay-ms 0 --frames 40 --sleep-ms 16 >$work/12b.log 2>&1
for _ in $(seq 150); do grep -q 'vkbridge-present-late-check' $work/s12/malibridge-report.json 2>/dev/null && [ $(grep -c 'gone' $work/s12/vkbridge-server.log) -ge 2 ] && break; sleep 0.1; done
sleep 6
stop
rep=$work/s12/malibridge-report.md
sum=$(sed -n '/^## Summary/,/^## [^S]/p' "$rep")
! echo "$sum" | grep -q 'Launcher.exe (steam4242): exited' && ! grep -q -e '-007 (steam4242)' -e '^### -007' "$rep" && grep -q 'vkbridge-present-late-check (steam4242)' "$rep"
step $? "launcher + game under one id: no 'exited ... (0 frames)' issue for the launcher ($(echo "$sum" | grep -c 'Launcher.exe') launcher line(s) in the summary), the game named by its application ($(grep -m1 -o '^### [^ ]* (steam4242)' $rep | tr '\n' ' '))"

# 13 (a player log, Tomb Raider: Legend: 4 of its 5 freezes were 5.03 s, each with the game's main thread 0140 in
# 'err:sync:RtlpWaitForCriticalSection section ... "xinput1_3\main.c: xinput_cs" wait timed out in thread 0140, blocked by 0000' in
# session.log, the bridge idle; nothing in the report named them): a Summary item per lock and thread on the game, with the count, the
# FEX TSO settings and the Proton (and esync pack) of its launch header
mkdir -p $work/c13 $work/s13
{
  echo 'droiddeck-game-env: launch header: app 7000 | Proton Proton Experimental (ARM64) (1793988133 experimental-11.0-20261105c-arm64) | exe trl.exe | launch options: none | app settings for this game: FEX_TSOENABLED=0 | shared: FEX_TSOENABLED=1 | in force: BL_VKBRIDGE=1 FEX_HALFBARRIERTSOENABLED=0 FEX_MEMCPYSETTSOENABLED=0 FEX_MULTIBLOCK=1 FEX_TSOENABLED=0 FEX_VECTORTSOENABLED=0 FEX_X87REDUCEDPRECISION=1 PROTON_LOG=1'
  echo 'droiddeck-esync: pack valve-experimental-11.0-20261105c-arm64-1793987529-67473fe5889d-r2 for Proton Experimental (ARM64) (1793988133 experimental-11.0-20261105c-arm64, exact match); droiddeck-ntsync off'
  for t in 57021.411 57056.417 57122.721 57167.991; do
    echo "$t:013c:0140:err:sync:RtlpWaitForCriticalSection section 7A059028 \"..\\\\src-wine\\\\dlls\\\\xinput1_3\\\\main.c: xinput_cs\" wait timed out in thread 0140, blocked by 0000, retrying (60 sec)"
  done
  echo '57170.000:013c:0144:err:sync:RtlpWaitForCriticalSection section 7A0590A0 "loader.c: loader_section" wait timed out in thread 0144, blocked by 0140, retrying (60 sec)'
} >$work/s13/session.log
start $work/c13 $work/s13 VKBRIDGE_PROBE_BUDGET_S=0
export VKBRIDGE_CLIENT_LOG=$work/s13/vkbridge-client.log
timeout 60 "$out/vkbridge-smoke" >$work/13a.log 2>&1
unset VKBRIDGE_CLIENT_LOG
for _ in $(seq 120); do grep -q 'xinput_cs' $work/s13/malibridge-report.md 2>/dev/null && break; sleep 0.1; done
rep=$work/s13/malibridge-report.md
sum=$(sed -n '/^## Summary/,/^## [^S]/p' "$rep")
echo "$sum" | grep 'xinput_cs' | grep -q 'app 7000 (trl.exe): a Wine lock wait timed out 4 times' &&
  echo "$sum" | grep 'xinput_cs' | grep 'thread 0140, blocked by 0000' | grep 'FEX TSO main 0, vector 0, memcpy 0, half-barrier 0' |
  grep 'Proton Experimental (ARM64) (1793988133 experimental-11.0-20261105c-arm64)' | grep -q 'esync pack valve-experimental-11.0-20261105c-arm64-1793987529-67473fe5889d-r2' &&
  echo "$sum" | grep 'loader_section' | grep -q 'timed out 1 time .*thread 0144, blocked by 0140'
step $? "Wine lock timeouts in session.log: one Summary item per lock and thread ($(echo "$sum" | grep -c 'Wine lock wait timed out') item(s): $(echo "$sum" | grep -m1 -o 'app 7000 (trl.exe): a Wine lock[^;]*'))"
# 14 (a player log, XRing O3, Mystery Lover on Proton Experimental (ARM64): its videos played black; every run on Experimental logged
# 'ERROR WINE wg_transform.c:952:wg_transform_create: Failed to create winegstreamer transform.' (that Proton ships no libavcodec),
# none on DroidDeck-Proton; the report said nothing): a Summary item for the game with the count and its Proton
mkdir -p $work/c14 $work/s14
{
  echo 'droiddeck-game-env: launch header: app 1345740 | Proton Proton Experimental (ARM64) (1794497176 experimental-11.0-20261112-arm64) | exe MysteryLover.exe | launch options: none | app settings for this game: none | shared: FEX_TSOENABLED=1 | in force: BL_VKBRIDGE=1 FEX_TSOENABLED=1'
  echo '0:00:00.012823520  1799   0x78c00a7140 ERROR                   WINE wg_transform.c:952:wg_transform_create: Failed to create winegstreamer transform.'
  echo '0:00:03.512823520  1799   0x78c00a7140 ERROR                   WINE wg_transform.c:952:wg_transform_create: Failed to create winegstreamer transform.'
} >$work/s14/session.log
start $work/c14 $work/s14 VKBRIDGE_PROBE_BUDGET_S=0
export VKBRIDGE_CLIENT_LOG=$work/s14/vkbridge-client.log
timeout 60 "$out/vkbridge-smoke" >$work/14a.log 2>&1
unset VKBRIDGE_CLIENT_LOG
for _ in $(seq 120); do grep -q 'video decoder' $work/s14/malibridge-report.md 2>/dev/null && break; sleep 0.1; done
rep=$work/s14/malibridge-report.md
sum=$(sed -n '/^## Summary/,/^## [^S]/p' "$rep")
echo "$sum" | grep 'app 1345740 (MysteryLover.exe): a video decoder could not be made 2 times' | grep -q 'Proton Experimental (ARM64) (1794497176 experimental-11.0-20261112-arm64)'
step $? "a winegstreamer transform failure in session.log: one Summary item for the game ($(echo "$sum" | grep -m1 -o 'app 1345740[^;]*'))"
# 15 (a player log, HUAWEI Mate 30 Kirin 990: the report said 'Android thermal status reached 57/63/65' while the clock log said
# 'thermal 2': the last 'thermal ' of the line is inside the zone name 'soc_thermal 58.0'): the status is the '| thermal N' field, 0-6
mkdir -p $work/c15 $work/s15 $work/c15b $work/s15b $work/bin15
cp "$out/present_late_check" "$work/bin15/Kirin15.exe"
printf '%s\n' '23:00:55 p0 1076/1700(of 1863) p1 941/2088 p2 1652/2861 | batt 36.0C 42% bat | thermal 2' \
  '23:00:57 p0 903/1700(of 1863) p1 826/1584(of 2088) p2 2861/2861 | batt 36.0C 42% bat | thermal 2 | zones gpu 56.0 battery 37.0 soc_thermal 58.0 rfboard 34.5 thermal_zone1 44.6 usb_port 34.7 cluster0 56.0 cluster1 62.0' \
  >$work/s15/vkbridge-clocks.log
printf '%s\n' '12:30:50 p0 1344/1700(of 1863) p1 826/826(of 2088) p2 1536/1536(of 2861) | thermal 4' \
  '12:30:52 p0 1344/1700(of 1863) p1 1488/2088 p2 1536/2861 | thermal 4' >$work/s15b/vkbridge-clocks.log
for v in 15 15b; do
  start $work/c$v $work/s$v VKBRIDGE_PROBE_BUDGET_S=0
  export VKBRIDGE_CLIENT_LOG=$work/s$v/vkbridge-client.log
  timeout 120 "$work/bin15/Kirin15.exe" ok --delay-ms 0 --frames 300 --sleep-ms 16 >$work/$v.out 2>&1
  unset VKBRIDGE_CLIENT_LOG
  sleep 6
  stop
done
r15=$work/s15/malibridge-report.md r15b=$work/s15b/malibridge-report.md
echo "  step 15 counts: zones line 'thermal status max 2' $(grep -c 'Android thermal status max 2 ' $r15), 'reached' $(grep -c 'Android thermal status reached' $r15), max over 6 $(grep -c 'thermal status max \([7-9]\|[1-9][0-9]\)' $r15); status 4 line 'max 4' $(grep -c 'Android thermal status max 4 ' $r15b), 'reached 4' $(grep -c 'Kirin15.exe: Android thermal status reached 4' $r15b)"
grep -q 'Android thermal status max 2 ' $r15 && ! grep -q 'Android thermal status reached' $r15 && ! grep -q 'thermal status max \([7-9]\|[1-9][0-9]\)' $r15 &&
  grep -q 'Android thermal status max 4 ' $r15b && grep -q 'Kirin15.exe: Android thermal status reached 4' $r15b
step $? "thermal status from the '| thermal N' field: 2 with 'soc_thermal 58.0' in the zones ($(grep -m1 -o 'Android thermal status [a-z]* [0-9]*' $r15)), 4 without zones still reported ($(grep -m1 -o 'Kirin15.exe: Android thermal status reached [0-9]*' $r15b))"
# 16 (a player log, Pixel 7a: '17. mangoapp: low frame rate, median 11.9 fps' while the game ran 58.6 fps: the HUD process's own swapchain,
# capped at 12 fps by the Performance setting VKBRIDGE_HUD_FPS=12): no low frame rate issue for mangoapp; a game at 11.9 fps keeps it
mkdir -p $work/c16 $work/s16
echo 'pid=990001 comm=mangoapp presents=5724 fps_avg=11.5 fps_p50=11.9 ft_p50=84 ft_p90=85 ft_p99=90 ft_max=7849 hitch100=23 hitch1000=4 swapchains=2 external=6' >$work/s16/vkbridge-frames-990001.txt
echo 'pid=990002 comm=SlowGame.exe presents=5724 fps_avg=11.5 fps_p50=11.9 ft_p50=84 ft_p90=85 ft_p99=90 ft_max=7849 hitch100=23 hitch1000=4 swapchains=1 external=0' >$work/s16/vkbridge-frames-990002.txt
start $work/c16 $work/s16 VKBRIDGE_PROBE_BUDGET_S=0
export VKBRIDGE_CLIENT_LOG=$work/s16/vkbridge-client.log
timeout 60 "$out/vkbridge-smoke" >$work/16a.log 2>&1
unset VKBRIDGE_CLIENT_LOG
for _ in $(seq 120); do grep -q 'SlowGame.exe: low frame rate' $work/s16/malibridge-report.md 2>/dev/null && break; sleep 0.1; done
rep=$work/s16/malibridge-report.md
sum=$(sed -n '/^## Summary/,/^## [^S]/p' "$rep")
notes=$(sed -n '/^## Notes (not problems)/,/^## [^N]/p' "$rep")
echo "  step 16 counts: summary 'mangoapp: low frame rate' $(echo "$sum" | grep -c 'mangoapp: low frame rate'), 'SlowGame.exe: low frame rate' $(echo "$sum" | grep -c 'SlowGame.exe: low frame rate, median 11.9 fps'), notes 'mangoapp' $(echo "$notes" | grep -c 'mangoapp: the performance overlay')"
! echo "$sum" | grep -q 'mangoapp: low frame rate' && echo "$sum" | grep -q 'SlowGame.exe: low frame rate, median 11.9 fps' &&
  echo "$notes" | grep -q 'mangoapp: the performance overlay draws at 11.9 fps'
step $? "the HUD's own frame rate is a note, not a low frame rate issue ($(echo "$notes" | grep -m1 -o 'mangoapp: the performance overlay[^;]*')); a game at 11.9 fps still is"
# 17 (player logs: 'presents stopped 1399 s before it exited' and 'no frame for the last 26099 s while it runs (presents stopped)' over
# sessions the app had suspended (events.jsonl session.suspended; the server's own log silent for the whole gap): a frozen session is
# no presents-stopped issue. Arm a: server and game stopped together 12 s after 3 s of frames, then the game is gone. Arm b (control,
# must not be hidden): only the game stops 12 s while the bridge runs on, then gone.
for v in a b; do
  mkdir -p $work/c17$v $work/s17$v $work/bin17
  cp "$out/present_late_check" "$work/bin17/Frozen17$v.exe"
  start $work/c17$v $work/s17$v VKBRIDGE_PROBE_BUDGET_S=0 VKBRIDGE_REPORT_STALL_S=3
  export VKBRIDGE_CLIENT_LOG=$work/s17$v/vkbridge-client.log
  "$work/bin17/Frozen17$v.exe" ok --delay-ms 0 --frames 100000 --sleep-ms 16 >$work/17$v.out 2>&1 &
  cpid=$!
  unset VKBRIDGE_CLIENT_LOG
  sleep 4
  if [ $v = a ]; then kill -STOP $srv $cpid; else kill -STOP $cpid; fi
  sleep 12
  kill -KILL $cpid; wait $cpid 2>/dev/null
  [ $v = a ] && kill -CONT $srv
  for _ in $(seq 150); do grep -q "Frozen17$v.exe.*exited\|Frozen17$v.exe: presents stopped\|frozen" $work/s17$v/malibridge-report.md 2>/dev/null && break; sleep 0.1; done
  sleep 6
  stop
done
ra=$work/s17a/malibridge-report.md rb=$work/s17b/malibridge-report.md
suma=$(sed -n '/^## Summary/,/^## [^S]/p' "$ra"); notesa=$(sed -n '/^## Notes (not problems)/,/^## [^N]/p' "$ra")
sumb=$(sed -n '/^## Summary/,/^## [^S]/p' "$rb")
echo "  step 17 counts: frozen arm summary 'presents stopped' $(echo "$suma" | grep -c 'Frozen17a.exe: presents stopped'), notes 'frozen' $(echo "$notesa" | grep -c 'Frozen17a.exe: .*frozen'); hang arm summary 'presents stopped' $(echo "$sumb" | grep -c 'Frozen17b.exe: presents stopped')"
! echo "$suma" | grep -q 'Frozen17a.exe: presents stopped' && echo "$notesa" | grep -q 'Frozen17a.exe: .*frozen' &&
  echo "$sumb" | grep -q 'Frozen17b.exe: presents stopped'
step $? "a frozen session is a note ($(echo "$notesa" | grep -m1 -o 'Frozen17a.exe: [^;]*')), a game that stops alone is still an issue ($(echo "$sumb" | grep -m1 -o 'Frozen17b.exe: presents stopped [0-9]* s'))"
if [ $fails = 0 ]; then echo "OK: 17 steps"; else echo "FAILED: $fails of 17 steps"; exit 1; fi
