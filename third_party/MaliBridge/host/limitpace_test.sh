#!/bin/bash
# Limit pacing (client/limitpace.c): Steam's frame limit held in a MAILBOX app's presents under gamescope (a player log:
# RE5 at limit 30 presented every 30.8 ms while gamescope showed every 33.2 ms on a refresh of 33.33 ms). A fake
# gamescope (tests/fake_nested_wayland.py --mailbox): one frame shown every --vblank-ms, a commit that comes while another
# waits replaces it (what an app that runs ahead sees in MAILBOX), commits taken 3 ms before the time it reports, and
# gamescope_limiter's state (1 = Steam's limit on). The app: present_path_check lat (a Godot-shaped loop, no limit of its
# own). Rates from the app's own frame starts (--starts), lag from the latency log (VKBRIDGE_LATLOG=1): queued -> shown
# and the frame's start -> shown (when it would have read its input), p50 over the shown frames of the measured part.
#   1  limit 30, the app as fast as it can (2 ms a frame): 30 fps within 2 % from the 4th second on (it engages after
#      two one-second windows), a 'limit pacing: fired' line (RED before the fix: ~490 fps presented, 1 in 16 shown);
#   2  limit 30, the player's shape (28 ms a frame, 1.19 x): the same;
#   3  the limit off (state 0): nothing held, the app as fast as before, no 'engaged' line;
#   4  limit 30, the limiter only in GAMESCOPE_LIMITER_FILE (no gamescope_limiter global): as 1;
#   5  limit 30, a FIFO swapchain: no 'engaged' line, nothing held;
#   6  limit 30, an app slower than the limit (40 ms a frame): no 'engaged' line, 'nothing to pace';
#   7  the limit changed mid-run, 30 -> 60 -> off: ~30 fps, then ~60 fps, then unheld (> 120 fps), 'let go';
#   9  the player's own cadence (vkbridge-client.log:100,159, RE5 'MAILBOX 4 images'): limit 60 on a
#      16.67 ms refresh, the app presenting every 15.8 ms ('app presents every 15.8 ms ... shown every 16.6 ms on a refresh of
#      16.67 ms'), then limit 30 with gamescope's limited cycle 33.33 ms, the app at 30.8 ms ('app presents every 30.8 ms ...
#      shown every 33.2 ms on a refresh of 33.33 ms'): RED before the fix 63.3 / 32.5 fps; with it 60 / 30 within 2 %.
#      (The log has NO 'Changed refresh to: 30': only 'Changed refresh to: 60' + 'Nested refresh follows the host: 60',
#      session.log:775-776; the 33.33 ms is the refresh gamescope gives the limited window, so the fake changes the refresh
#      it reports and its vblank, not a host mode.)
#   8  lag, steps 1-2's shapes with VKBRIDGE_LIMIT_PACE=0 against on: queued -> shown and start -> shown p50 lower with it on
#      at 28 ms a frame (the player's shape: measured 17.6 -> 4.6 ms); at 2 ms a frame (16 x the limit, where the unheld app's
#      shown frame is the newest of 16 and at most 2 ms old) within 1.5 ms (measured +0.2 to +1.1 ms: the margin held before
#      gamescope's vblank; said in the ledger, not hidden); on the screen: repeats (a vblank with no new frame) while on <= 2 %.
# Skipped without python3. One line per step, "OK: ..." / "FAILED: ..." last.
cd "$(dirname "$0")"
out=${VKB_OUT:-$PWD/out}
icd=${VKB_CLIENT_ICD:-$out/vkbridge_icd.json}
work=$(mktemp -d "${XDG_RUNTIME_DIR:-/tmp}/vkb-lp.XXXX") || { echo "FAILED: no work directory"; exit 1; }
sock=$work/s.sock
srv=
fake=
fails=0
stop() { [ -n "$srv" ] && kill $srv 2>/dev/null && wait $srv 2>/dev/null; srv=; }
stop_fake() { [ -n "$fake" ] && kill $fake 2>/dev/null && wait $fake 2>/dev/null; fake=; }
trap 'stop; stop_fake; [ -n "${VKB_KEEP:-}" ] && echo "kept $work" || rm -rf "$work"' EXIT
start() { # start <name>: a server of its own, its session folder $work/<name>.s (the latency log)
  stop
  rm -f "$sock"
  mkdir -p "$work/c" "$work/$1.s"
  env -u VKBRIDGE_FAKE_MISSING -u VKBRIDGE_HIDE_EXTS -u VKBRIDGE_ERRATA -u VKBRIDGE_ERRATA_IMITATE -u VKBRIDGE_MODE \
      -u VKBRIDGE_FRAME_QUEUE -u VKBRIDGE_LATLOG -u VKBRIDGE_HITCH_MS -u VKBRIDGE_PRESENT_WAIT -u VKBRIDGE_PACER \
      VKBRIDGE_PROBE_BUDGET_S=0 VKBRIDGE_TEST_SCANOUT=memfd \
      VK_DRIVER_FILES=${VKB_HOST_ICD:-/usr/share/vulkan/icd.d/radeon_icd.json} VK_ICD_FILENAMES= \
      "$out/vkbridge-server" --socket "$sock" --log "$work/$1.s/server.log" --cache-dir "$work/c" >/dev/null 2>&1 &
  srv=$!
  for _ in $(seq 300); do [ -S "$sock" ] && break; kill -0 $srv 2>/dev/null || break; sleep 0.05; done
}
fake_start() { # fake_start <name> [fake args...]
  local name=$1; shift
  stop_fake
  rm -f "$work/nested.sock" "$work/host.sock" "$work/fake.out"
  python3 -I ../tests/fake_nested_wayland.py --nested "$work/nested.sock" --host "$work/host.sock" --log "$work/$name.fake.jsonl" "$@" \
    > "$work/fake.out" 2>&1 &
  fake=$!
  for _ in $(seq 400); do grep -q ready "$work/fake.out" 2>/dev/null && break; kill -0 $fake 2>/dev/null || break; sleep 0.05; done
}
run() { # run <name> [env...] -- <present_path_check lat args>: $res, the client log at the default level
  local name=$1; shift
  local e=()
  while [ "$1" != -- ]; do e+=("$1"); shift; done
  shift
  clog=$work/$name.client.log
  : > "$clog"
  start "$name"
  timeout 180 env -u VKBRIDGE_WSI_AHB -u VKBRIDGE_WSI_SHM -u VKBRIDGE_PRESENT_WAIT -u VKBRIDGE_PACER -u VKBRIDGE_FRAME_QUEUE \
    -u VKBRIDGE_LATLOG -u VKBRIDGE_LOG_LEVEL -u VKBRIDGE_DEBUG -u VKBRIDGE_PRESENT_RELEASE_THREAD -u VKBRIDGE_ASYNC_ACQUIRE -u DISPLAY \
    -u VKBRIDGE_LIMIT_PACE -u GAMESCOPE_LIMITER_FILE \
    "${e[@]}" WAYLAND_DISPLAY="$work/nested.sock" VKBRIDGE_HOST_WAYLAND="$work/host.sock" VKBRIDGE_SOCKET="$sock" \
    VK_DRIVER_FILES="$icd" VK_ICD_FILENAMES= VKBRIDGE_CLIENT_LOG="$clog" \
    "$out/present_path_check" lat --starts "$work/$name.starts" "$@" >"$work/$name.out" 2>&1
  res=$?
  sleep 0.3
  stop
}
step() { if [ "$1" = 0 ]; then echo "ok   $2"; else echo "FAIL $2"; fails=$((fails+1)); fi; }
# rate <name> <from s> <to s>: frames started per second between those seconds after the first frame
rate() { awk -v a="$2" -v b="$3" 'NR==1 {t0=$2} { t=($2-t0)/1e9; if (t>=a && t<b) { n++; if (!f) f=$2; l=$2 } }
  END { if (n > 1) printf "%.2f", (n-1)/((l-f)/1e9); else print "0" }' "$work/$1.starts"; }
# lag <name> <from s>: "queued->shown p50 start->shown p50 shown frames" over the frames started after that second
lag() { python3 -I - "$work/$1.starts" "$work/$1.s/vkbridge-latency.log" "$2" <<'EOF'
import sys
starts = {}
t0 = None
for ln in open(sys.argv[1]):
    k, t = ln.split()
    t = int(t)
    t0 = t if t0 is None else t0
    starts[int(k) + 1] = t  # the latency log numbers presents from 1
frm = float(sys.argv[3])
qs, ss = [], []
try:
    lines = open(sys.argv[2]).read().split("\n")
except OSError:
    lines = []
for ln in lines:
    f = ln.split()
    if len(f) < 10 or f[0] != "F":
        continue
    n, queued, shown, flags = int(f[3]), int(f[4]), int(f[8]), int(f[9])
    if not shown or flags & 4 or n not in starts or (starts[n] - t0) / 1e9 < frm:
        continue
    qs.append((shown - queued) / 1e6)
    ss.append((shown - starts[n]) / 1e6)
qs.sort(); ss.sort()
p = lambda v: v[len(v) // 2] if v else 0
print("%.1f %.1f %d" % (p(qs), p(ss), len(qs)))
EOF
}
# repeats <name> <from s>: vblanks that showed no new frame, of all, after that second (the fake's clock)
repeats() { python3 -I - "$work/$1.fake.jsonl" "$2" <<'EOF'
import json, sys
ev = [json.loads(l) for l in open(sys.argv[1]) if '"vblank"' in l]
ev = [e for e in ev if e.get("buf")]
if not ev:
    print("0 0"); sys.exit()
t0 = ev[0]["t"]
ev = [e for e in ev if e["t"] - t0 >= float(sys.argv[2])]
print(sum(1 for e in ev if not e["new"]), len(ev))
EOF
}
within() { awk -v x="$1" -v a="$2" -v b="$3" 'BEGIN { exit !(x != "" && x + 0 >= a + 0 && x + 0 <= b + 0) }'; }
has() { grep -q "$2" "$work/$1.client.log"; }
lines() { grep -o 'limit pacing: .*' "$work/$1.client.log" | cut -c1-230 | sed 's/^/     /' | head -${2:-6}; }
show() { tail -3 "$work/$1.out" | sed 's/^/     /'; lines "$1" 8; }

if ! command -v python3 >/dev/null; then echo "SKIPPED: no python3"; exit 0; fi
GS="--vblank-ms 33.333 --presentation --mailbox --latch-offset-ms 3"
LAT=VKBRIDGE_LATLOG=1

# 1 limit 30, as fast as it can
fake_start fast $GS --limiter 1
run fast $LAT -- --frames 1500 --cpu-ms 2
r=$(rate fast 4 100); rp=$(repeats fast 4)
[ $res = 0 ] && within "$r" 29.4 30.6 && has fast 'limit pacing: fired [1-9]'
s=$?; step $s "1 limit 30, the app as fast as it can: $r fps from the 4th s (first 2 s: $(rate fast 0 2)), repeats $rp; $(grep -o 'limit pacing: fired [0-9]* frames held[^,]*' "$work/fast.client.log" | head -1)"
[ $s = 0 ] || show fast

# 2 limit 30, the player's shape
fake_start her $GS --limiter 1
run her $LAT -- --frames 300 --cpu-ms 28
r=$(rate her 4 100); rp=$(repeats her 4)
[ $res = 0 ] && within "$r" 29.4 30.6 && has her 'fired [1-9][0-9]* frames held'
s=$?; step $s "2 limit 30, 28 ms a frame (the player's 1.19 x): $r fps from the 4th s (first 2 s: $(rate her 0 2)), repeats $rp"
[ $s = 0 ] || show her

# 3 the limit off
fake_start off $GS --limiter 0
run off $LAT -- --frames 600 --cpu-ms 2
r=$(rate off 0 100)
[ $res = 0 ] && within "$r" 100 100000 && ! has off 'limit pacing: engaged' && ! has off 'limit pacing: fired'
s=$?; step $s "3 the limit off: $r fps, nothing held"
[ $s = 0 ] || show off

# 4 the limiter in GAMESCOPE_LIMITER_FILE only
fake_start file $GS --limiter 1 --no-limiter-global --limiter-file "$work/limiter"
run file GAMESCOPE_LIMITER_FILE="$work/limiter" -- --frames 1400 --cpu-ms 2
r=$(rate file 4 100)
[ $res = 0 ] && within "$r" 29.4 30.6 && has file 'limit pacing: fired [1-9]'
s=$?; step $s "4 the limit in GAMESCOPE_LIMITER_FILE only: $r fps from the 4th s"
[ $s = 0 ] || show file

# 5 FIFO
fake_start fifo $GS --limiter 1
run fifo -- --frames 200 --cpu-ms 2 --fifo
r=$(rate fifo 1 100)
[ $res = 0 ] && grep -q 'frame timing: swapchain [0-9x]* FIFO' "$work/fifo.client.log" && ! has fifo 'limit pacing: engaged' \
  && ! has fifo 'limit pacing: fired [1-9]'
s=$?; step $s "5 limit 30, a FIFO swapchain: untouched ($r fps, $(grep -o 'limit pacing: at the swapchain.s end: fired [0-9]*' "$work/fifo.client.log" | head -1))"
[ $s = 0 ] || show fifo

# 6 slower than the limit
fake_start slow $GS --limiter 1
run slow -- --frames 150 --cpu-ms 40
r=$(rate slow 1 100)
[ $res = 0 ] && ! has slow 'limit pacing: engaged' && has slow 'nothing to pace' && has slow 'at the swapchain.s end: fired 0 '
s=$?; step $s "6 limit 30, the app at 40 ms a frame: untouched ($r fps; $(grep -o 'the app presents every [0-9.]* ms: nothing to pace' "$work/slow.client.log" | head -1))"
[ $s = 0 ] || show slow

# 7 30 -> 60 -> off mid-run
fake_start chg $GS --limiter 1 --schedule "8:16.667:1,16:16.667:0"
run chg -- --frames 2600 --cpu-ms 2
r30=$(rate chg 4 7.5); r60=$(rate chg 12 15.5); roff=$(rate chg 17.5 100)
[ $res = 0 ] && within "$r30" 29.4 30.6 && within "$r60" 58.8 61.2 && within "$roff" 120 100000 && has chg 'let go (Steam.s frame limit is off)' \
  && has chg 'shows one frame every 33.33 ms' && has chg 'target 16.67 ms'
s=$?; step $s "7 the limit changed 30 -> 60 -> off: $r30 / $r60 / $roff fps"
[ $s = 0 ] || show chg 12

# 9 the player's own cadence: limit 60 (16.67 ms, app 15.8 ms), then limit 30 (33.33 ms, app 30.8 ms), 4 images
fake_start p60 --vblank-ms 16.667 --presentation --mailbox --latch-offset-ms 3 --limiter 1
run p60 -- --frames 500 --cpu-ms 15.8 --images 4
r60=$(rate p60 4 100)
fake_start p30 $GS --limiter 1
run p30 -- --frames 300 --cpu-ms 30.8 --images 4
r30=$(rate p30 4 100)
[ $res = 0 ] && within "$r60" 58.8 61.2 && within "$r30" 29.4 30.6 && grep -q 'MAILBOX 4 images' "$work/p30.client.log"
s=$?; step $s "9 the player's cadence (RE5 MAILBOX 4: 15.8 ms at limit 60, 30.8 ms at limit 30): $r60 fps at 60, $r30 fps at 30 (first 2 s: $(rate p60 0 2) / $(rate p30 0 2))"
[ $s = 0 ] || { show p60; show p30; }

# 8 lag, off against on, both shapes
for shape in "fast 2 1500 0.5 1.5" "her 28 300 4 0"; do  # the unheld fast app is done in ~1 s: its frames after 0.5 s
  set -- $shape
  fake_start "$1off" $GS --limiter 1
  run "$1off" $LAT VKBRIDGE_LIMIT_PACE=0 -- --frames $3 --cpu-ms $2
  read -r qoff soff noff <<<"$(lag "$1off" $4)"
  read -r qon son non <<<"$(lag "$1" 4)"
  read -r rep tot <<<"$(repeats "$1" 4)"
  ok=$(awk -v a="$qon" -v b="$qoff" -v c="$son" -v d="$soff" -v r="$rep" -v t="$tot" -v tol="$5" \
    'BEGIN { print (a <= b + tol && c <= d + tol && t > 0 && r <= 0.02 * t && a > 0 && b > 0) ? 0 : 1 }')
  step $ok "8 lag at $2 ms a frame, off -> on: queued->shown p50 $qoff -> $qon ms, start->shown p50 $soff -> $son ms ($noff / $non shown); repeats while on $rep of $tot vblanks"
done

if [ $fails = 0 ]; then echo "OK: Steam's frame limit is held in a MAILBOX app's presents, nothing else touched, no more lag"
else echo "FAILED: $fails step(s)"; exit 1; fi
