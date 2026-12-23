/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * Built-in per-game presets (server_presets.c), compiled into the server. One entry per Steam app:
 *
 *   {"<appid>", "<gpu>,<gpu>", "KEY=VALUE KEY=VALUE", "why, with the evidence (game, GPU, driver, date)"},
 *
 * <gpu>: the GPUs the entry was tested on, each a substring of the deviceName ("Mali-G720"). The
 * entry is applied only when a GPU the server drives has one of them in its name; on any other
 * GPU, or with "" (none listed), it is not, and the server says so once with the lines to copy
 * into <cache dir>/presets/<appid>.env to try them. KEY is one of the per-game keys
 * server_presets.c lists (the same names as in <cache dir>/env); values have no spaces. A user's
 * <cache dir>/presets/<appid>.env beats everything, then <cache dir>/env and the server's
 * environment beat an entry here key by key. Keep it to settings a test showed a game needs;
 * everything else stays the mode's default.
 *
 * Example (not active):
 *   {"413150", "Mali-G720,Mali-G925", "VKBRIDGE_BC_TRANSCODE_QUALITY=fast", "Stardew Valley: ..."},
 */

/* Untested here (no GPU listed: not applied anywhere yet, only said with the lines to try). From
 * community configs for Mali (2026-10-18): most good runs cap
 * the device memory at 4096 MB. Move a GPU into the list once a device run shows it. */
{"4000", "", "VKBRIDGE_HEAP_MAX_MB=4096",
 "Garry's Mod: 32 of 51 good Mali runs in community configs use a 4096 MB device memory cap (G925 5 stars); untested here"},
{"570940", "", "VKBRIDGE_HEAP_MAX_MB=4096 VKBRIDGE_BC_TRANSCODE_QUALITY=fast",
 "DARK SOULS: REMASTERED: community G720 runs at 4096 MB; stutter and slow area loads reported (fast BC transcode); untested here"},
{"1721470", "", "VKBRIDGE_HEAP_MAX_MB=4096 VKBRIDGE_BC_TRANSCODE_QUALITY=fast",
 "Poppy Playtime (UE4): 39 of 79 good Mali runs in community configs at 4096 MB; fast BC transcode for load times; untested here"},
{"242760", "", "VKBRIDGE_HEAP_MAX_MB=4096",
 "The Forest: missing textures and crashes in community Mali runs; a 4096 MB cap to try; untested here"},

/* RE Engine: compute shaders that write groupshared memory and read other threads' values with no
 * barrier, counting on 32-wide subgroups in lockstep (RE2's occlusion culling: Mesa MR 23408, the
 * flicker on Intel; vkd3d-proton carries subgroup-size quirks for re2.exe/re7.exe). Mali's
 * subgroups are 16 wide (G925: min = max = 16), so a 32-wide size cannot be required there;
 * shm_barrier puts the barriers in instead, level 2: also inside workgroup-uniform loops and ifs
 * and between a loop's iterations (DXVK's forceComputeLdsBarriers, top level and after writes
 * only, made RE2's flicker on the G925 steady but left the porch roof, gate pillars and
 * spindles culled). On the DX12 builds (vkd3d-proton) the shaders may also use wave operations
 * that count on 32 lanes, which no barrier fixes: wave32 emulates 32-lane subgroups in those
 * (D3D11 shaders have none, so it changes nothing on the DX11 builds). Untested here: G925 shows
 * flashing textures and vanishing geometry (DX11) and missing lighting (DX12 RT), G720 pink
 * objects (DX12 RT). */
/* RE2 DX11 on the G925 (r49p1, 2026-10-20, STORY screen): the flicker is cs.58af2d48 (app hash 2a0debecc286be40), a
 * 32-thread draw-list compaction whose ballot is done in shared memory with no barrier; cs.889d027a (e28ac7ddfa639dc4) is
 * the same kind. Their loops exit per thread, so the barriers need the lockstep rewrite first (spirv_lockstep.h): 231 blink
 * events / 10 s -> 0, geometry kept, fps the same (50.5). DXVK's forceComputeLdsBarriers also stops the flicker, but its
 * Subgroup-scope barriers inside cs.4605df31's `if (tid < 32)` (f9c93179c84d860f, a frustum/bounds reduction) cull the
 * porch roof, gate pillars and banner for good. The hashes are of DXVK 3.1.1's code for those shaders. */
{"883710", "Mali-G925", "VKBRIDGE_SHARED_BARRIER=2 VKBRIDGE_SHARED_BARRIER_ONLY=lockstep VKBRIDGE_SHARED_BARRIER_LOCKSTEP=all",
 "Resident Evil 2 (DX11): draw-list compaction made for 32-wide waves races on 16-wide subgroups (flicker); barriers after the lockstep rewrite, on the two shaders"},
{"883710", "", "VKBRIDGE_WAVE32=1",
 "Resident Evil 2 (DX12 builds): wave operations that may count on 32 lanes; untested here"},
/* Resident Evil 3 (DX11, G925, 11-09): the same two draw-list compaction shaders as RE2 (the lockstep rewrite
 * under SHARED_BARRIER_LOCKSTEP=all took exactly 2a0debecc286be40 and e28ac7ddfa639dc4); the hallway boxes flickered
 * without it and stopped with it (a tester played it, session 2026-11-09-45-steam). Narrowed to the pair like RE2: =all cost
 * gpu_busy 70-80 -> 87-93 there (barriers on every shared-memory module).
 * 11-14 (Poco X8 Pro Max G925 MC11, player logs, test58): the flicker was back with this entry applied, '0 of 308
 * module(s) rewritten, 7 left as they were by ..._ONLY': the game ran on Proton Experimental (Valve's DXVK 3.1.1-209), whose
 * SPIR-V for the same two shaders has other hashes than DroidDeck-Proton's. So the pair is named by its shape now:
 * ONLY=lockstep = the modules the lockstep rewrite takes (on DroidDeck-Proton exactly the pair, G925 tablet 11-14 sessions 07/08:
 * 'lockstep: 2 module(s)' with 12 shared-memory modules), barriers on those only; no hash, any DXVK build. RE2 the same. */
{"952060", "Mali-G925", "VKBRIDGE_SHARED_BARRIER=2 VKBRIDGE_SHARED_BARRIER_ONLY=lockstep VKBRIDGE_SHARED_BARRIER_LOCKSTEP=all",
 "Resident Evil 3 (DX11): RE2's draw-list compaction races on 16-wide subgroups (box flicker); barriers after the lockstep rewrite, on the two shaders"},
{"952060", "", "VKBRIDGE_SHARED_BARRIER=2 VKBRIDGE_WAVE32=1",
 "Resident Evil 3: RE Engine like RE2 (DXVK's RE2 profile covers it too); untested here"},
{"418370", "", "VKBRIDGE_SHARED_BARRIER=2 VKBRIDGE_WAVE32=1",
 "Resident Evil 7: RE Engine, subgroup-size quirk in vkd3d-proton like RE2's; untested here"},
/* Devil May Cry 5 (G925, test60, 11-14): a building flickered (session 2026-11-14-47-steam, this table had no G925
 * row, so nothing applied); with RE3's entry the lockstep rewrite took exactly the RE2/RE3 pair (2a0debecc286be40,
 * e28ac7ddfa639dc4) and a tester saw no flicker at the same building (session 48); fps median 44 vs 46 (not same-spot). */
{"601150", "Mali-G925", "VKBRIDGE_SHARED_BARRIER=2 VKBRIDGE_SHARED_BARRIER_ONLY=lockstep VKBRIDGE_SHARED_BARRIER_LOCKSTEP=all",
 "Devil May Cry 5: RE2's draw-list compaction races on 16-wide subgroups (building flicker); barriers after the lockstep rewrite, on the two shaders"},
/* Mali-G720 (11-27, a player's Xiaomi 2407FPN8EG, Mali-G720-Immortalis MC12 r44p1, public v0.5.6, DX11): flicker with no
 * preset applied ('preset: none'); the G925 line, as RE Village got on Mali-G720 (S10+ A B B A: toggles 13.9/14.5 -> 0/0
 * per s, faults 0). Not shown on a G720 for this game yet: the player's test build decides. */
{"601150", "Mali-G720", "VKBRIDGE_SHARED_BARRIER=2 VKBRIDGE_SHARED_BARRIER_ONLY=lockstep VKBRIDGE_SHARED_BARRIER_LOCKSTEP=all",
 "Devil May Cry 5: RE2's draw-list compaction races on 16-wide subgroups (flicker); barriers after the lockstep rewrite, on the two shaders"},
{"601150", "", "VKBRIDGE_SHARED_BARRIER=2 VKBRIDGE_WAVE32=1",
 "Devil May Cry 5: RE Engine (DXVK groups it with RE2/RE3); untested here"},

/* The BC conversion budget (server_emu_bcn.c), off by default since v0.5.5: walking Firelink ->
 * High Wall, DS3 streams BC textures in and their transcodes froze 300-1000 ms on the G925 (GPU 98%
 * in compute); the budget decodes the ones over it instead. Off elsewhere: in Stray it decoded
 * 511 MB of textures and its mixed copies were skipped (sky and water; fixed by the copy fix,
 * fix/bc-budget-copy), and only a same-spot A/B shows what the decoded textures cost a GPU-bound
 * game. The S10+'s DS3 A/B (V055-D2-D3-S10plus.md) ran with the old per-second budget. */
{"374320", "Mali-G925,Mali-G720", "VKBRIDGE_BC_TX_BUDGET=32:4",
 "DARK SOULS III: BC transcodes froze 300-1000 ms while walking (G925); the conversion budget spreads them out"},

/* Variable-rate shading hidden (VKBRIDGE_HIDE_VRS, server_emu.c): a Mali-G925 r49p1 tablet, vkd3d-proton.
 * With VK_KHR_fragment_shading_rate offered: Elden Ring flickered and repeated frames (11-21 sessions 48-50; GROUP_ERROR_FATAL in 48);
 * Lies of P's 86 ms attachment-less passes (11-20, a stuck run). With it hidden (only ever the guest's VKBRIDGE_HIDE_EXTS on a
 * tablet): Elden Ring s57 0 GROUP_ERROR / repeats 0-4 vs s54/s55 hidden off 102-566 GROUP_ERROR a minute, repeats to 386, frozen picture;
 * Lies of P loads and renders (11-20 17:46, n=1). The games treat VRS as optional (vkd3d-proton then reports no shading-rate tier).
 * Other Malis: untested (said only). */
{"1245620", "Mali-G925", "VKBRIDGE_HIDE_VRS=1",
 "ELDEN RING: flicker and repeated frames with variable-rate shading offered (G925); runs right with it hidden"},
{"1245620", "", "VKBRIDGE_HIDE_VRS=1",
 "ELDEN RING: the Mali-G925 entry's variable-rate shading hide; untested on this GPU"},
/* RE Village on the G925 (a Mali-G925 tablet, 11-21, ABAB at the castle load, t84 in-app server 159507d4):
 * VRS hidden 2/2 played (repeats 0-10, 30-42 fps; server heap 1149-1238 MB, free 2146-2211 MB); VRS offered 2/2 crashed at the castle
 * load: 'pipeline creation failed (-1), stage 0x1 ... failed-re8_exe-2835-d231-0-vs.spv' (out of host memory) then SIGABRT in
 * vkb-compile (scudo <- malloc <- libGLES_mali.so), server heap 2473-2476 MB, free 1259-1426 MB, 60-68k live pipelines from 17,895
 * creates (32-42k from 31,877 hidden). Its title flicker is a separate issue (unchanged by the hide, 11-19). */
{"1196590", "Mali-G925", "VKBRIDGE_HIDE_VRS=1",
 "Resident Evil Village: the castle load runs the driver out of memory with variable-rate shading offered (G925); plays with it hidden"},
{"1196590", "", "VKBRIDGE_HIDE_VRS=1",
 "Resident Evil Village: the Mali-G925 entry's variable-rate shading hide; untested on this GPU"},
/* RE Village on the G720 (Galaxy Tab S10+, Mali-G720-Immortalis MC12, 11-23 A B B A at the garden spot):
 * the blocky bush/garden flicker comes from two compute shaders of the dxil-spirv strided-loop shape; with the
 * lockstep rewrite (the RE2/RE3/DMC5 G925 line) modules 4a33354eda2e8825 (3 control barriers) and 01586355362fd0b9 (9) were
 * rewritten, block toggles 13.90/14.47 -> 0.00/0.00 per s, fps 23.6/22.3 vs 22.6/22.4 (thermal), faults 0 in all four; a tester
 * played it: no flicker, no frame repeats. The G925 (r49p1, 11-24 A B B A A B at the garden/castle spots, pair
 * 1042-gbd72fe2a): fps 34.7/34.0/34.4 without vs 34.4/34.3/34.0 with, 'lockstep: 2 module(s), 2 loop(s)', and the load-end fault
 * bursts came in 3 of 3 runs without it vs 1 of 3 with it, so they are not the rewrite's; a tester played it so (11-23): no flicker. */
{"1196590", "Mali-G720", "VKBRIDGE_SHARED_BARRIER=2 VKBRIDGE_SHARED_BARRIER_ONLY=lockstep VKBRIDGE_SHARED_BARRIER_LOCKSTEP=all",
 "Resident Evil Village: blocky flicker in the garden (two compute shaders' strided loops); gone with the lockstep rewrite (G720)"},
{"1196590", "Mali-G925", "VKBRIDGE_SHARED_BARRIER=2 VKBRIDGE_SHARED_BARRIER_ONLY=lockstep VKBRIDGE_SHARED_BARRIER_LOCKSTEP=all",
 "Resident Evil Village: the G720's garden flicker fix (lockstep rewrite on its two compute shaders); fps equal on the G925"},
{"1627720", "Mali-G925", "VKBRIDGE_HIDE_VRS=1",
 "Lies of P: stuck loading (86 ms attachment-less passes) with variable-rate shading offered (G925); loads and renders with it hidden"},
{"1627720", "", "VKBRIDGE_HIDE_VRS=1",
 "Lies of P: the Mali-G925 entry's variable-rate shading hide; untested on this GPU"},

/* Overwatch (G720 cold cache, OW1 f86-recipe 11-29: compile-hitch windows 31 -> 3, compile ms 16370 -> 1081, spot fps equal): first-time pipeline compiles are the stutter left
 * (G720 sessions 79-81: 23-90 new pipelines a session at ~90 ms each, bursts of 21 compiles to 1004 ms; a player's G925
 * log: 47 'cause=compile' hitch lines in 15.6 min, worst 5.8 s). Pipeline recipes record them and compile them ahead in the
 * background of the next session (server_recipe_layer.c). On the two GPUs of the device test; <cache dir>/env
 * VKBRIDGE_RECIPE=0 (off) or =2 (record only, the A arm) beats it. */
{"2357570", "Mali-G720,Mali-G925", "VKBRIDGE_RECIPE=1 VKBRIDGE_BC_SPLIT_SUBMIT=1",
 "Overwatch: shader pre-compile, replays recorded pipelines at start (a G720 tablet cold: compile stutter windows 31 -> 3); the bridge's BC conversions in their own submit (Practice Range load GPU loss with them in one submit with the frame)"},
/* Forza Horizon 4: two vertex shaders crash the Mali-G925 r49p1 compiler in every pipeline they are in, the constant-colour
 * stand-in's too (player logs 11-30: 3 contained crashes in 0.36 s poisoned the device, the game died ~90 s later);
 * host-proven only (host/vsstandin_test.sh with his SPIR-V). Off for every other game. */
{"1293830", "Mali-G925", "VKBRIDGE_VS_STANDIN=1",
 "Forza Horizon 4: two vertex shaders crash the G925 r49p1 compiler even as the stand-in (player log 11-30); host-proven"},
