#!/bin/bash
# Built-in preset table checks (server/presets_builtin.inc), data only; the matching itself is
# covered by shmbarrier_test/wave32_test (VKBRIDGE_PRESET_FAKE_BUILTIN).
#   1  Resident Evil 3 (952060) on Mali-G925: shared-memory barriers after the lockstep rewrite on
# the two RE Engine draw-list compaction shaders only (the RE2 pair). Shown on a Mali-G925 tablet
#      (G925, DX11 branch, 11-09 session 2026-11-09-45-steam): with VKBRIDGE_SHARED_BARRIER=2 and
#      LOCKSTEP=all the lockstep rewrite took exactly modules 2a0debecc286be40 and e28ac7ddfa639dc4
# and the hallway boxes stopped flickering (a tester played it).
#      11-14: named by shape (ONLY=lockstep + LOCKSTEP=all), not by hash: on Proton Experimental's DXVK the same two
#      shaders have other hashes and the hash entry rewrote nothing (Poco X8 Pro Max G925 MC11, flicker back).
#   2  no GPU-tested RE3 entry carries WAVE32 or barriers on every module (=all without ONLY cost gpu_busy 70-80 -> 87-93).
#   3  RE2's G925 entry unchanged.
# 4 Devil May Cry 5 (601150) on Mali-G925: the same entry as RE3. Shown on a tablet (G925, test60, 11-14 session
# 2026-11-14-48-steam): a tester saw a building flicker in session 47 (preset not applied: 'not tested on
#      Mali-G925'); with this entry from a preset file the lockstep rewrite took exactly 2a0debecc286be40 and
# e28ac7ddfa639dc4 (the RE2/RE3 pair) and the flicker was gone (a tester looked at the same building); fps 44 vs 46.
#   5  Hob (404680): NO built-in row. The DS3 BC budget (32:4) was added from the reporter's POCO X8 Pro (Mali-G720) words;
#      his own run then showed 1 of 71 hitches over 100 ms from BC (compile 0, bc 1, alloc 2, wait 22, other 46; GHSWEEP4
#      11-24), so the budget is not his lever and a guessed preset must not stay on a working path (nor reach non-Steam
#      copies once presets match by exe name).
#   6  RE Village rows: VKBRIDGE_HIDE_VRS=1 on Mali-G925 only (11-21 ABAB: VRS offered = castle-load out-of-memory crash 2/2,
# hidden = played 2/2) + an untested row; never a DISPATCH_BARRIER hash row again. (dropped 11-20,: the hash differs per vkd3d build) Resident Evil Village (1196590) on Mali-G925: VKBRIDGE_DISPATCH_BARRIER=3 with the one compute shader h-c26507271afdea65
# (arm B mode 3: a global barrier only after that shader's dispatches). Shown on a tablet (G925, 11-20 s81/s82,
#      title and spawn view): 7 hashes cut grid toggles 42.4 -> 2.0/s; this hash alone carries ~85 % of the cut at ~3-5 % fps.
#      An untested row (GPU "") so other GPUs are told the line to try.
#   7  RE Village (1196590) on Mali-G720 ONLY: the lockstep rewrite (VKBRIDGE_SHARED_BARRIER=2 ONLY=lockstep LOCKSTEP=all, the
# RE2/RE3/DMC5 G925 line). Shown on the Galaxy Tab S10+ (Mali-G720-Immortalis MC12, 11-23 A B B A at the
#      garden spot): the rewrite took modules 4a33354eda2e8825 (3 control barriers) and
#      01586355362fd0b9 (9) in B only; block toggles 13.90/14.47 -> 0.00/0.00 per s, fps 23.6/22.3 -> 22.6/22.4 (thermal), faults
# 0 in all four; a tester on the G720 tablet: no flicker, no frame repeats. Mali-G925 too since 11-24 (G925 r49p1, lockstep
#      A B B A A B, pair 1042-gbd72fe2a): fps 34.7/34.0/34.4 off vs 34.4/34.3/34.0 on, the load-end
#      GROUP_ERROR_FATAL bursts in 3 of 3 runs OFF vs 1 of 3 ON (not caused by the rewrite), 'lockstep: 2 module(s), 2 loop(s)'
# (LB3 srv:4034); a tester played RE8 with it on the G925 tablet (11-23): no flicker. Other GPUs see it only as the line to try;
#      the G925 VRS rows unchanged.
#   9  Devil May Cry 5 (601150) on Mali-G720: the lockstep rewrite as on G925 (row 4). A player's log (Xiaomi 2407FPN8EG,
#      Mali-G720-Immortalis MC12 r44p1, public v0.5.6, DX11): flicker with 'preset: none' (no G720 row; the "" row is never applied).
# Device proof owed: DMC5 is not on the G720 tablet; a test build to the player decides before any release line takes it.
set -u
cd "$(dirname "$0")/.."
inc=server/presets_builtin.inc
pair='e28ac7ddfa639dc4,2a0debecc286be40'
fail=0
step() { if [ "$1" = 0 ]; then echo "PASS $2"; else echo "FAIL $2"; fail=1; fi; }
grep -q "^{\"952060\", \"Mali-G925\", \"VKBRIDGE_SHARED_BARRIER=2 VKBRIDGE_SHARED_BARRIER_ONLY=lockstep VKBRIDGE_SHARED_BARRIER_LOCKSTEP=all\"," $inc
step $? "1 RE3 Mali-G925 entry: barriers only on the modules the lockstep rewrite takes"
! grep -E '^\{"952060", "[^"]+",' $inc | grep -qE 'WAVE32' && grep -E '^\{"952060", "[^"]+",' $inc | grep -q 'ONLY='
step $? "2 no GPU-tested RE3 entry with WAVE32 or without ONLY"
grep -q "^{\"883710\", \"Mali-G925\", \"VKBRIDGE_SHARED_BARRIER=2 VKBRIDGE_SHARED_BARRIER_ONLY=lockstep VKBRIDGE_SHARED_BARRIER_LOCKSTEP=all\"," $inc
step $? "3 RE2 Mali-G925 entry the same way"
grep -q "^{\"601150\", \"Mali-G925\", \"VKBRIDGE_SHARED_BARRIER=2 VKBRIDGE_SHARED_BARRIER_ONLY=lockstep VKBRIDGE_SHARED_BARRIER_LOCKSTEP=all\"," $inc
step $? "4 DMC5 Mali-G925 entry the same as RE3 (building flicker)"
[ "$(grep -c '^{"404680", ' $inc)" = 0 ]
step $? "5 Hob: no built-in row (his run's hitches were not BC: bc 1 of 71)"
! grep -E '^\{"1196590", ' $inc | grep -q 'DISPATCH_BARRIER' && grep -q '"VKBRIDGE_DISPATCH_BARRIER", "VKBRIDGE_DISPATCH_BARRIER_HASHES"' server/server_presets.c &&
  grep -q '^{"1196590", "Mali-G925", "VKBRIDGE_HIDE_VRS=1",' $inc && [ "$(grep -c '^{"1196590", ' $inc)" = 4 ]
step $? "6 no RE Village hash row (h-c26507271afdea65 is not on the default vkd3d: S10+ title 47 hashes, none of the G925 tablet's), the arm B keys stay allowed for preset files; its VRS rows = the hide on Mali-G925 (castle-load out-of-memory crash with VRS offered, 11-21 ABAB) + the untested row, plus the G720 and G925 lockstep rows (7)"
lk='VKBRIDGE_SHARED_BARRIER=2 VKBRIDGE_SHARED_BARRIER_ONLY=lockstep VKBRIDGE_SHARED_BARRIER_LOCKSTEP=all'
grep -q "^{\"1196590\", \"Mali-G720\", \"$lk\"," $inc && grep -q "^{\"1196590\", \"Mali-G925\", \"$lk\"," $inc &&
  [ "$(grep -E '^\{"1196590", ' $inc | grep -c 'SHARED_BARRIER')" = 2 ] && ! grep -E '^\{"1196590", "",' $inc | grep -q 'SHARED_BARRIER'
step $? "7 RE Village lockstep on Mali-G720 (S10+ A B B A: toggles 13.9/14.5 -> 0/0 per s, faults 0) and Mali-G925 (G925 tablet A B B A A B: fps equal, fault bursts not caused by it): two SHARED_BARRIER rows, no untested-GPU one"
# 8  presets_exe.inc (non-Steam copies matched by exe): every exe once, no generic name (server_presets.c exe_deny), and every app id
#    it names has a row in presets_builtin.inc (an exe for a game with no built-in row would only apply a preset file)
exe_inc=server/presets_exe.inc
deny=$(sed -n '/exe_deny\[\] = {/,/NULL}/p' server/server_presets.c | grep -oE '"[^"]+"' | tr -d '"' | tr 'A-Z' 'a-z')
rows=$(grep -E '^\{"[^"]+", "[0-9]+"\}' $exe_inc)
n=$(echo "$rows" | grep -c .); dupe=$(echo "$rows" | grep -oE '^\{"[^"]+"' | tr 'A-Z' 'a-z' | sort | uniq -d | wc -l)
bad=0; noapp=0
for e in $(echo "$rows" | grep -oE '^\{"[^"]+"' | tr -d '{"' | tr 'A-Z' 'a-z'); do echo "$deny" | grep -qx "$e" && bad=$((bad+1)); done
for a in $(echo "$rows" | grep -oE '"[0-9]+"' | tr -d '"'); do grep -qE "^\{\"$a\"," $inc || noapp=$((noapp+1)); done
[ "$n" -ge 5 ] && [ "$dupe" = 0 ] && [ "$bad" = 0 ] && [ "$noapp" = 0 ]
step $? "8 presets_exe.inc: $n exes, duplicates $dupe, generic names $bad, app ids without a built-in row $noapp (want 0 0 0)"
lk='VKBRIDGE_SHARED_BARRIER=2 VKBRIDGE_SHARED_BARRIER_ONLY=lockstep VKBRIDGE_SHARED_BARRIER_LOCKSTEP=all'
grep -q "^{\"601150\", \"Mali-G720\", \"$lk\"," $inc && grep -q "^{\"601150\", \"Mali-G925\", \"$lk\"," $inc
step $? "9 Devil May Cry 5 lockstep on Mali-G720 as on Mali-G925 (a player's Xiaomi 2407FPN8EG Mali-G720-Immortalis MC12 r44p1, v0.5.6: flicker with 'preset: none'; the same RE Engine compaction race RE Village's G720 row fixed)"
# 10 Overwatch (2357570) on Mali-G720: VKBRIDGE_BC_SPLIT_SUBMIT=1 (server_qlock.c) beside its recipe; the key is one a preset may set
#    (server_presets.c keys[]), or vkb_srv_env would never see it from the row. Practice Range load GPU loss ~18 %% of G720-tablet loads with the
#    bridge's BC converter dispatches and the frame's cbs in one submit.
grep -q '^{"2357570", "Mali-G720,Mali-G925", "VKBRIDGE_RECIPE=1 VKBRIDGE_BC_SPLIT_SUBMIT=1",' $inc && \
  sed -n '/static const char \*const keys\[\] = {/,/};/p' server/server_presets.c | grep -q '"VKBRIDGE_BC_SPLIT_SUBMIT"'
step $? "10 Overwatch row sets VKBRIDGE_BC_SPLIT_SUBMIT=1 beside VKBRIDGE_RECIPE=1, and the key is in keys[]"
[ $fail = 0 ] && echo "presets_table: all pass" || echo "presets_table: FAIL"
exit $fail
