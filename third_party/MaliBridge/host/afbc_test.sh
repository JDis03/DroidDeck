#!/bin/bash
# The never-UAV audit and AFBC recovery (server/server_afbc.c). tests/afbc_check.c
# makes render targets as vkd3d-proton makes The Witcher 3's (COLOR_ATTACHMENT | STORAGE | SAMPLED | TRANSFER_SRC, committed):
# G only ever rendered to, M the same with MUTABLE_FORMAT, U written through a STORAGE view. One server per step, one cache
# dir for the recovery steps (the learned file lives there):
#   1  default (audit only): 'uav audit' at device end: G and M '-> never UAV', U '1 images' with a STORAGE view; no learned file
#   2  VKBRIDGE_UAV_AUDIT=0: no 'uav audit' line
#   3  RECOVER=1 start 1: learns (nothing stripped, '0 images made without STORAGE'), the file holds 3 signatures, G/M pictures
#   4  RECOVER=1 start 2: G and M made without STORAGE ('2 images made without STORAGE'), U kept (its compute write still lands:
#      26,159,255,255), G and M pictures byte-identical to start 1
#   5  RECOVER=1 start 3, 'late': a STORAGE view of the stripped G is refused (the client gets VK_ERROR_FORMAT_NOT_SUPPORTED),
#      'AFBC recover: LATE STORAGE view' logged, the file says G got a UAV
#   6  RECOVER=1 start 4: G keeps STORAGE now ('1 images made without STORAGE': M only), pictures as in start 1
#   7  RECOVER=2 start 5: M also without MUTABLE_FORMAT ('(1 also without MUTABLE_FORMAT)'), pictures as in start 1
#   8  RECOVER=2 start 6, 'other': an SRGB view of M (made without MUTABLE) refused and logged LATE; start 7 keeps MUTABLE on M
# Red before server_afbc.c: no audit line, nothing stripped. lavapipe/RADV have no AFBC: the fps and the compressed count are
# device-only; here the bookkeeping, the pictures and the UAV path.
# Prints one line per step and "OK: ..." / "FAILED: ..." last.
cd "$(dirname "$0")"
out=${VKB_OUT:-$PWD/out}
work=$(mktemp -d)
sock=${XDG_RUNTIME_DIR:-/tmp}/vkbridge-afbc-$$.sock
srv=
log=
stop() { [ -n "$srv" ] && kill $srv 2>/dev/null && wait $srv 2>/dev/null; srv=; }
trap 'stop; rm -f "$sock"; [ -n "$KEEP" ] && echo "kept $work" || rm -rf "$work"' EXIT
start() { # start <name> <cache dir> [env...]
  local d=$work/$1 c=$2
  shift 2
  stop
  rm -f "$sock"
  mkdir -p "$d" "$c"
  log=$d/server.log
  env -u VKBRIDGE_FAKE_MISSING -u VKBRIDGE_HIDE_EXTS -u VKBRIDGE_MODE -u VKBRIDGE_GPU_PROF -u VKBRIDGE_AFBC_RECOVER -u VKBRIDGE_UAV_AUDIT "$@" \
      VK_DRIVER_FILES=${VKB_HOST_ICD:-/usr/share/vulkan/icd.d/radeon_icd.json} VK_ICD_FILENAMES= \
      "$out/vkbridge-server" --socket "$sock" --log "$log" --cache-dir "$c" >/dev/null 2>&1 &
  srv=$!
  for _ in $(seq 100); do [ -S "$sock" ] && break; kill -0 $srv 2>/dev/null || break; sleep 0.1; done
}
export VKBRIDGE_SOCKET=$sock VK_DRIVER_FILES=$out/vkbridge_icd.json VK_ICD_FILENAMES=
unset VKBRIDGE_HIDE_EXTS VKBRIDGE_MAX_API VKBRIDGE_SYNC
fails=0 steps=0
step() { steps=$((steps+1)); if [ "$1" = 0 ]; then echo "  ok   $2"; else echo "  FAIL $2"; fails=$((fails+1)); fi; }
res=
run() { # run <mode> <tag>: the client's RESULT line in $res; the server is stopped after it (device end lines flushed)
  timeout 120 "$out/afbc_check" "$1" >"$work/client-$2.out" 2>&1
  local rc=$?
  res=$(grep '^RESULT' "$work/client-$2.out")
  sleep 0.3
  stop
  [ $rc = 0 ] && [ -n "$res" ]
}
field() { grep -o "$1=[^ ]*" <<<"$res" | cut -d= -f2; }
sigline() { grep "uav audit: fmt 37 $1 " "$log" | tail -1; }
stripped() { grep -o 'AFBC recover (VKBRIDGE_AFBC_RECOVER=[0-9], learned from [^)]*): [0-9]* images made without STORAGE ([0-9]* also' "$log" | tail -1 | grep -o '): [0-9]* images\|([0-9]* also' | tr -dc '0-9 ' | xargs; }
learned=$work/c/afbc/afbc_check.txt

# 1
start audit "$work/c1"
run run 1; rc=$?
g=$(sigline 64x64); m=$(sigline 64x32); u=$(sigline 32x32)
[ $rc = 0 ] && grep -q 'never UAV' <<<"$g" && grep -q 'never UAV' <<<"$m" && grep -q 'STORAGE views 1 on 1 images' <<<"$u" &&
  ! grep -q 'never UAV' <<<"$u" && grep -q 'uav audit device .* at device end: 3 images made with STORAGE' "$log" && [ ! -e "$work/c1/afbc" ]
step $? "audit: G '${g#*: made}' / U '${u#*: made}' / no learned file $([ -e "$work/c1/afbc" ] && echo NO || echo yes)"
picture=$res

# 2
start off "$work/c2" VKBRIDGE_UAV_AUDIT=0
run run 2; rc=$?
[ $rc = 0 ] && ! grep -q 'uav audit' "$log"
step $? "VKBRIDGE_UAV_AUDIT=0: audit lines $(grep -c 'uav audit' "$log")"

# 3
start learn "$work/c" VKBRIDGE_AFBC_RECOVER=1
run run 3; rc=$?
s=$(stripped)
g1=$(field g); m1=$(field m); u1=$(field u)
nsig=$(grep -vc '^#' "$learned" 2>/dev/null)
[ $rc = 0 ] && [ "$s" = "0 0" ] && [ "$nsig" = 3 ] && [ "$u1" = 26,159,255,255 ] && [ "$g1" = "$(field g <<<"$picture")" ] 2>/dev/null
step $? "RECOVER=1 start 1 learns: stripped '$s' (want 0 0), learned signatures ${nsig:-none} (want 3), U $u1, G $g1 M $m1"

# 4
start strip "$work/c" VKBRIDGE_AFBC_RECOVER=1
run run 4; rc=$?
s=$(stripped)
[ $rc = 0 ] && [ "$s" = "2 0" ] && [ "$(field g)" = "$g1" ] && [ "$(field m)" = "$m1" ] && [ "$(field u)" = 26,159,255,255 ] &&
  grep -q 'AFBC recover: 3 signatures learned' "$log"
step $? "RECOVER=1 start 2 strips: '$s' (want 2 0), G $(field g) M $(field m) (want $g1 $m1), U $(field u)"

# 5
start late "$work/c" VKBRIDGE_AFBC_RECOVER=1
run late 5; rc=$?
gl=$(grep '^37 1 64 64 ' "$learned")
[ $rc = 0 ] && [ "$(field late)" = -11 ] && grep -q 'AFBC recover: LATE STORAGE view' "$log" && [ "$(awk '{print $13}' <<<"$gl")" -ge 1 ] 2>/dev/null &&
  [ "$(field u)" = 26,159,255,255 ]
step $? "RECOVER=1 late STORAGE view of stripped G: client rc $(field late) (want -11), LATE line $(grep -c 'AFBC recover: LATE STORAGE' "$log"), G learned '$gl'"

# 6
start after "$work/c" VKBRIDGE_AFBC_RECOVER=1
run run 6; rc=$?
s=$(stripped)
[ $rc = 0 ] && [ "$s" = "1 0" ] && [ "$(field g)" = "$g1" ] && [ "$(field m)" = "$m1" ]
step $? "RECOVER=1 after the late view: '$s' (want 1 0: M only), G $(field g) M $(field m)"

# 7
start mut "$work/c" VKBRIDGE_AFBC_RECOVER=2
run run 7; rc=$?
s=$(stripped)
[ $rc = 0 ] && [ "$s" = "1 1" ] && [ "$(field m)" = "$m1" ] && [ "$(field g)" = "$g1" ]
step $? "RECOVER=2: '$s' (want 1 1: M without MUTABLE too), M $(field m) (want $m1)"

# 8
start other "$work/c" VKBRIDGE_AFBC_RECOVER=2
run other 8; rc=$?
o=$(field other)
lt=$(grep -c 'AFBC recover: LATE other-format view' "$log")
start other2 "$work/c" VKBRIDGE_AFBC_RECOVER=2
run run 8b; rc2=$?
s=$(stripped)
[ $rc = 0 ] && [ $rc2 = 0 ] && [ "$o" = -11 ] && [ "$lt" = 1 ] && [ "$s" = "1 0" ] && [ "$(field m)" = "$m1" ]
step $? "RECOVER=2 other-format view of M without MUTABLE: client rc $o (want -11), LATE line $lt; next start '$s' (want 1 0: M keeps MUTABLE)"

stop
[ $fails = 0 ] && echo "OK: $steps steps" || echo "FAILED: $fails of $steps steps"
[ $fails = 0 ]
