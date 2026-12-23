#!/bin/bash
# tools/malibridge_report_diff.py --card A.json B.json: the session card side by side: per game
# (matched by Steam key, else process name) the switches only in A / only in B / changed (the server card's switches + the
# app card's game-side env from launch.txt), the Proton and launch options, phases (time to first gameplay, loading spans),
# fps p50/p10 and GPU MHz per phase, the driver's fault lines per phase by counter and status family (app card), how the
# game ended, settings files that changed, and the session state (env file hash, stuck pipelines at start, Components).
# Fixtures modelled on two S10+ RE8 starts of 11-20 (G-D2 = default, G-B1 = option B): B has
# VKD3D_CONFIG=no_suspend_resume in the game's env, 52 MTK lines in A's gameplay vs 0 in B.
#   1  --card names VKD3D_CONFIG as only in B, the gameplay MTK lines 52 -> 0, gameplay fps p50 20.1 -> 19.0, first
#      gameplay 180 -> 175 s, the changed settings file, 'same' for what did not change;
#   2  a report without a card (card_version missing): --card says so and falls back to the plain diff (exit 0);
#   3  without --card: today's output (no 'card' lines).
# Prints one line per step and "OK: ..." / "FAILED: ..." last.
cd "$(dirname "$0")"
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
fails=0
step() { if [ "$1" = 0 ]; then echo "ok   $2"; else echo "FAIL $2"; fails=$((fails+1)); fi; }
python3 -I - "$work" <<'PY'
import json, os, sys
w = sys.argv[1]
def report(fps, mtk, first_game, extra_env, settings_md5, env_hash):
    return {
        "malibridge_report": 1, "final": True, "seconds": 600.0, "started": 1795168500, "card_version": 1,
        "mode": {"value": "safe", "source": "Setup"}, "issue_count": 0, "issues": [],
        "device": {"model": "TEST-TABLET", "soc": "MT6989"}, "bridge": {"build": "v0.5.5-677-g1fb7b2f"}, "gpus": [], "probe": [],
        "state": {"env_hash": env_hash, "stuck_pipelines_at_start": 0},
        "processes": [{
            "pid": 15581, "name": "re8.exe", "comm": "re8.exe", "key": "steam1196590", "app": "1196590", "fps_p50": fps,
            "t_connect": 10.0, "t_first_frame": 25.0, "t_exit": 480.0, "frames": 9000,
            "card": {"switches": [{"name": "VKBRIDGE_PV_SUSPEND", "value": "0", "source": "env file"}], "pcache_kb_loaded": 393632,
                     "windows": 40, "first_gameplay_s": first_game,
                     "phases": {"loading": [{"from_s": 25.0, "to_s": first_game, "windows": 15, "fps_p50": 9.0, "gpu_mhz_p50": 338}],
                                "loading_spans": 1,
                                "gameplay": {"windows": 25, "fps_p50": fps, "fps_p10": fps - 4, "gpu_mhz_p50": 975}}}}],
        "card_app": {
            "card_app_version": 1, "app": {"version": "0.5.6-test (5060)", "build": "int/t79-app at 14cee32"},
            "faults_total": {"GROUP_ERROR_FATAL": 0, "MTK_SUPPRESS_DEVICE_LOST": mtk, "needs_reinitialization": 0,
                             "DEVICE_LOST_not_MTK": 0, "source": "driver lines"},
            "fault_families": {"WRITE": 0, "READ": 0, "other": 0, "top_sideband": []},
            "launches": [{"app": "1196590", "exe": "re8.exe", "proton": "DroidDeck-Proton 11-11.10", "launch_options": "none",
                          "closed_after_s": 470, "frames": True, "exit": "exit code 0",
                          "game_env": dict({"DXVK_HDR": "0"}, **extra_env),
                          "settings_files": [{"path": "root/x/common/Resident Evil Village BIOHAZARD VILLAGE/config.ini",
                                              "md5": settings_md5, "mtime": 1795160000}]}],
            "processes": [{"pid": 15581, "comm": "re8.exe", "app": "1196590",
                           "faults": {"MTK_SUPPRESS_DEVICE_LOST": mtk},
                           "faults_by_phase": ({"gameplay": {"MTK_SUPPRESS_DEVICE_LOST": mtk, "WRITE": 0, "READ": 0}} if mtk else {})}],
            "faults_outside_games": {"MTK_SUPPRESS_DEVICE_LOST": 0},
            "state": {"components_state_md5": "0123456789abcdef"}}}
a = report(20.1, 52, 180.0, {}, "aaaaaaaaaaaaaaaa", "1ec4b994a0b1c2d3")
b = report(19.0, 0, 175.0, {"VKD3D_CONFIG": "no_suspend_resume"}, "bbbbbbbbbbbbbbbb", "1ec4b994a0b1c2d3")
json.dump(a, open(os.path.join(w, "a.json"), "w"))
json.dump(b, open(os.path.join(w, "b.json"), "w"))
old = dict(a); old.pop("card_version"); old.pop("card_app"); old["processes"] = [dict(a["processes"][0])]; old["processes"][0].pop("card")
json.dump(old, open(os.path.join(w, "old.json"), "w"))
PY
tool=../tools/malibridge_report_diff.py
python3 -I $tool --card "$work/a.json" "$work/b.json" >"$work/1.log" 2>&1; rc=$?
sed 's/^/    | /' "$work/1.log"
bad=
[ $rc = 0 ] || bad="$bad rc=$rc"
grep -q 'VKD3D_CONFIG.*only in B' "$work/1.log" || bad="$bad no-VKD3D_CONFIG-only-in-B"
grep -Eq 'gameplay.*MTK_SUPPRESS_DEVICE_LOST 52 -> 0' "$work/1.log" || bad="$bad no-gameplay-MTK-52-0"
grep -Eq 'gameplay fps p50:? 20\.1 -> 19\.0' "$work/1.log" || bad="$bad no-gameplay-fps"
grep -Eq 'first gameplay:? 180 s -> 175 s' "$work/1.log" || bad="$bad no-first-gameplay"
grep -q 'config.ini changed' "$work/1.log" || bad="$bad no-settings-change"
grep -Eq 'Proton.*same' "$work/1.log" || bad="$bad no-proton-same"
grep -Eq 'VKBRIDGE_PV_SUSPEND' "$work/1.log" && bad="$bad unchanged-switch-listed"
step $([ -z "$bad" ] && echo 0 || echo 1) "--card: switch only in B, gameplay faults 52 -> 0, fps and first gameplay per phase, settings change$bad"

python3 -I $tool --card "$work/old.json" "$work/b.json" >"$work/2.log" 2>&1; rc=$?
bad=
[ $rc = 0 ] || bad="$bad rc=$rc"
grep -q 'no session card in A' "$work/2.log" || bad="$bad no-missing-card-note"
grep -q '^issues:' "$work/2.log" || bad="$bad no-plain-diff"
step $([ -z "$bad" ] && echo 0 || echo 1) "--card with a report from before the card: says so, plain diff follows$bad"

python3 -I $tool "$work/a.json" "$work/b.json" >"$work/3.log" 2>&1; rc=$?
bad=
[ $rc = 0 ] || bad="$bad rc=$rc"
grep -qi 'card' "$work/3.log" && bad="$bad card-lines-without-flag"
step $([ -z "$bad" ] && echo 0 || echo 1) "without --card: today's output$bad"

if [ $fails = 0 ]; then echo "OK: 3 steps"; else echo "FAILED: $fails of 3 steps"; exit 1; fi
