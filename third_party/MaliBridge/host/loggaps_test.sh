#!/bin/bash
#!/bin/bash
# Always-on log lines a single upload needs (11-21, 'never in any log'), each from an existing line, no new
# thread: 1 the 10 s 'perf:' window names the game's own memory (game_rss_mb, game_swap_mb from /proc/<pid>/status);
# 2 the 1 s 'frames:' window has ft_p90_ms; 3 the 'instance N created' line has the engine's version (DXVK / vkd3d-proton put
# their release there); 4 the client log names each swapchain's size without VKBRIDGE_CLIENT_LOG_LEVEL (two swapchains -> two
# lines). One server, tests/hitch_check --steady 5000 (60 fps), VKBRIDGE_TEST_PERF_PERIODS=0.5,2.
cd "$(dirname "$0")"
out=${VKB_OUT:-$PWD/out}
icd=${VKB_CLIENT_ICD:-$out/vkbridge_icd.json}
work=$(mktemp -d)
sock=${XDG_RUNTIME_DIR:-/tmp}/vkbridge-hthr-$$.sock
srv=
fails=0
stop() { [ -n "$srv" ] && kill $srv 2>/dev/null && wait $srv 2>/dev/null; srv=; }
trap 'stop; [ -n "${VKB_KEEP:-}" ] && echo "kept $work" || rm -rf "$work"; rm -f "$sock"' EXIT
start() { # start <name> [env...]
  local name=$1; shift
  stop
  rm -f "$sock"
  mkdir -p "$work/c"
  slog=$work/$name.server.log
  env -u VKBRIDGE_FAKE_MISSING -u VKBRIDGE_HIDE_EXTS -u VKBRIDGE_ERRATA -u VKBRIDGE_ERRATA_IMITATE -u VKBRIDGE_MODE \
      -u VKBRIDGE_HITCH_MS -u VKBRIDGE_HANG_DETECT VKBRIDGE_PROBE_BUDGET_S=0 "$@" \
      VK_DRIVER_FILES=${VKB_HOST_ICD:-/usr/share/vulkan/icd.d/radeon_icd.json} VK_ICD_FILENAMES= \
      "$out/vkbridge-server" --socket "$sock" --log "$slog" --cache-dir "$work/c" >/dev/null 2>&1 &
  srv=$!
  for _ in $(seq 300); do [ -S "$sock" ] && break; kill -0 $srv 2>/dev/null || break; sleep 0.05; done
}
run() { # run <name> [env...] -- <hitch_check args>
  local name=$1; shift
  local e=()
  while [ "$1" != -- ]; do e+=("$1"); shift; done
  shift
  timeout 120 env -u VKBRIDGE_HITCH_MS "${e[@]}" VKBRIDGE_SOCKET="$sock" VK_DRIVER_FILES="$icd" VK_ICD_FILENAMES= \
    VKBRIDGE_CLIENT_LOG="$work/$name.client.log" "$out/hitch_check" "$@" >"$work/$name.out" 2>&1
  res=$?
  for _ in $(seq 100); do grep -q "client process [0-9]* gone" "$slog" && break; sleep 0.05; done
}
step() { if [ "$1" = 0 ]; then echo "ok   $2"; else echo "FAIL $2"; fails=$((fails+1)); fi; }
frame_of() { grep -o "^action $2 frame [0-9]*" "$work/$1.out" | awk '{print $4}'; }
tline() { grep -m1 -o "hitch threads: frame=$1 .*" "$slog"; } # the frame's line
show() { sed 's/^/     /' "$work/$1.out" | tail -4; grep -h "hitch" "$slog" | sed 's/^/     /' | tail -8; }
# first <line>: the first thread named on it ("name tid N ran X ms ...")
ran_of() { echo "$1" | grep -o "$2 tid [0-9]* ran [0-9]* ms" | head -1 | awk '{print $5}'; }

start g VKBRIDGE_TEST_PERF_PERIODS=0.5,2
run g -- --engine DXVK --steady 5000
pl=$(grep -m1 -o 'perf: pid=[0-9]* .*' "$slog")
rss=$(echo "$pl" | grep -o 'game_rss_mb=[-0-9]*' | cut -d= -f2)
[ $res = 0 ] && [ -n "$rss" ] && [ "$rss" -gt 0 ] && echo "$pl" | grep -qE 'game_swap_mb=-?[0-9]+'
s=$?; step $s "1 perf window: game_rss_mb=${rss:-none} $(echo "$pl" | grep -o 'game_swap_mb=[-0-9]*')"; [ $s = 0 ] || show g
fl=$(grep -m1 -o 'frames: pid=[0-9]* .*' "$slog")
p9=$(echo "$fl" | grep -o 'ft_p90_ms=[0-9.]*' | cut -d= -f2)
[ -n "$p9" ] && awk -v v="$p9" 'BEGIN { exit !(v > 5 && v < 100) }'
s=$?; step $s "2 frames window: ft_p90_ms=${p9:-none} (want 5-100 at about 60 fps)"; [ $s = 0 ] || show g
il=$(grep -m1 -o 'instance [0-9]* created (app .*' "$slog")
echo "$il" | grep -qE 'engine "DXVK" [0-9]+\.[0-9]+\.[0-9]+, Vulkan'
s=$?; step $s "3 ${il:-no instance line}"; [ $s = 0 ] || show g
sc=$(grep -cE 'swapchain [0-9]+x[0-9]+ format' "$work/g.client.log" 2>/dev/null)
[ "${sc:-0}" -ge 1 ]
s=$?; step $s "4 client log swapchain lines: ${sc:-0} (want >= 1 at the default log level)"; [ $s = 0 ] || show g

if [ $fails = 0 ]; then echo "OK: always-on lines: game memory per window, frame p90 per second, engine version, swapchain sizes"
else echo "FAILED: $fails step(s)"; exit 1; fi
