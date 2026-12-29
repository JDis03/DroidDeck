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

/* GTA V Enhanced on a 12 GB tablet (Mali-G720 r44p1, 11.5 GB shown, 12-11): the default cap's follow-free part showed it 3072 MB
 * ('heap cap: process ... (GTA5_Enhanced.e) shown ... at most 3072 MB, not 4096: 3170 MB free when it started') and the game warned
 * 'Your computer does not meet the minimum recommended Video Memory specification' at every start. Follow-free off for it: the RAM
 * class's cap (4096 on 8.5-12.8 GB devices, less below; none above), never more; the 'with only N MB free' line names the risk.
 * Legacy uses the same launcher and the same check. */
{"3240220", "Mali-G720,Mali-G925", "VKBRIDGE_HEAP_FOLLOW_FREE=0",
 "GTA V Enhanced: video-memory warning at start when the cap followed free memory below 4096 (Mali-G720, 12 GB)"},
{"271590", "Mali-G720,Mali-G925", "VKBRIDGE_HEAP_FOLLOW_FREE=0",
 "GTA V (Legacy): same launcher and video-memory check as Enhanced; follow-free off"},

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
/* 12-06: the
 * row's tested list is "subgroup<32" (server_presets.c tested_here): every GPU whose subgroups are narrower than 32 lanes, i.e. every
 * Mali (Valhall/5th gen 16 wide, Bifrost 8), whatever its name; a G610/G710/G57/G1-Ultra player had no row before. The race is the
 * subgroup width, not the GPU: shown on the G925 (RE2/RE3/DMC5/RE8) and the G720 (RE8); fps equal; the line costs nothing
 * where the lockstep rewrite takes no module (ONLY=lockstep: barriers on those modules only). The wave32 rewrite stays out of the
 * tested rows (0 modules on RE2 DX12 and RE Village; it adds barriers and shared memory). */
{"883710", "subgroup<32", "VKBRIDGE_SHARED_BARRIER=2 VKBRIDGE_SHARED_BARRIER_ONLY=lockstep VKBRIDGE_SHARED_BARRIER_LOCKSTEP=all",
 "Resident Evil 2 (DX11): draw-list compaction made for 32-wide waves races on 16-wide subgroups (flicker); barriers after the lockstep rewrite, on the two shaders"},
/* Mali-G615 (12-03: a G615 MC6 r44p1 phone, RE2 added as a non-Steam copy, texture flicker; log 'not tested on Mali-G615 MC6;
 * not applied'). The same RE Engine race and the same 16-wide subgroups as the G720/G925 rows; the lockstep line costs nothing
 * where it takes no module. Not shown on a G615 yet: the next log's 'shm_barrier: lockstep: module ...' lines say whether the
 * build (DX12 or DX11) takes it. VKBRIDGE_WAVE32=audit changes no module: it lists the compute modules that may count on a
 * subgroup size with their subgroup operations and places (11-17: on DX12 wave32 left 16 of RE2's modules, a subgroup
 * operation where the workgroup may not be together), so the next G615 log shows which shaders a DX12 flicker can come from. */
{"883710", "Mali-G615", "VKBRIDGE_WAVE32=audit",
 "Resident Evil 2: a list of the DX12 wave operations (no module changed; the flicker fix itself comes from the every-narrow-GPU row); a G615 phone's flicker report"},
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
{"952060", "subgroup<32", "VKBRIDGE_SHARED_BARRIER=2 VKBRIDGE_SHARED_BARRIER_ONLY=lockstep VKBRIDGE_SHARED_BARRIER_LOCKSTEP=all",
 "Resident Evil 3 (DX11): RE2's draw-list compaction races on 16-wide subgroups (box flicker); barriers after the lockstep rewrite, on the two shaders"},
/* Resident Evil 3 on the Mali-G720 class (measured on a Mali-G720 tablet, Dimensity 9300): a preset file (bf210631: the
 * lockstep barriers above + these two) measured best, 41.4-44.7 fps in the room at 1206-1294 (+10 %). The barriers come from the row
 * above; the G925 keeps that row alone (its flicker fix, presets_table step 2). */
{"952060", "Mali-G720", "VKBRIDGE_WAVE32=1 VKBRIDGE_MODE=performance",
 "Resident Evil 3: 32-lane subgroups in its compute shaders and the performance mode, best measured on a Mali-G720 (+10 % in a room)"},
{"952060", "", "VKBRIDGE_SHARED_BARRIER=2 VKBRIDGE_WAVE32=1",
 "Resident Evil 3: RE Engine like RE2 (DXVK's RE2 profile covers it too); untested here"},
{"418370", "", "VKBRIDGE_SHARED_BARRIER=2 VKBRIDGE_WAVE32=1",
 "Resident Evil 7: RE Engine, subgroup-size quirk in vkd3d-proton like RE2's; untested here"},
/* Devil May Cry 5 (G925, test60, 11-14): a building flickered (session 2026-11-14-47-steam, this table had no G925
 * row, so nothing applied); with RE3's entry the lockstep rewrite took exactly the RE2/RE3 pair (2a0debecc286be40,
 * e28ac7ddfa639dc4) and a tester saw no flicker at the same building (session 48); fps median 44 vs 46 (not same-spot). */
{"601150", "subgroup<32", "VKBRIDGE_SHARED_BARRIER=2 VKBRIDGE_SHARED_BARRIER_ONLY=lockstep VKBRIDGE_SHARED_BARRIER_LOCKSTEP=all",
 "Devil May Cry 5: RE2's draw-list compaction races on 16-wide subgroups (building flicker); barriers after the lockstep rewrite, on the two shaders"},
/* Mali-G720 (11-27, a player's Xiaomi 2407FPN8EG, Mali-G720-Immortalis MC12 r44p1, public v0.5.6, DX11): flicker with no
 * preset applied ('preset: none'); the G925 line, as RE Village got on Mali-G720 (S10+ A B B A: toggles 13.9/14.5 -> 0/0
 * per s, faults 0). Not shown on a G720 for this game yet: the player's test build decides. 12-06: that G720 row is folded into
 * the every-narrow-GPU row above (see RE2's note). */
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
/* Pipelines made at their first bind (VKBRIDGE_LAZY_PIPES=1, server_lazypipe.c): Elden Ring creates ~9,000 pipelines and binds about
 * 5 % of them in a session; with the bind history learned (any earlier launch), the found-but-never-bound ones are not handed to the
 * driver: the server held 185 MB less from the 2nd launch on, no hitch or fps cost (Mali-G925 r49p1 tablet, 11-30, an A/L/S/A run:
 * 8975 creates, 8539 deferred). A first launch with no history defers nothing (by construction). Other Malis: untested (said only). */
{"1245620", "Mali-G925", "VKBRIDGE_HIDE_VRS=1 VKBRIDGE_LAZY_PIPES=1",
 "ELDEN RING: flicker and repeated frames with variable-rate shading offered (G925); runs right with it hidden. Pipelines made at their first bind: 185 MB less server memory from the 2nd launch, no cost (G925)"},
/* The same lazy pipelines on Mali-G720: a Galaxy Tab S10+ (G720 r44p1, 11 GB shown, Steam offline, 12-11) walked 16 x 8 s with
 * and without it (the rest of the setup the same): without it the server had 1.5-1.76 GB in swap and 10.5-12.7 fps, with it about
 * 1.0 GB and 13-19 fps; the stock setup was killed for low memory after ~2 min standing. Without the G925's VRS hide (not tested).
 * Mali-G1-Ultra (a player's 11 GB phone: ER at 690-950 MB free with ~5 GB of it in swap; it binds ~500 of ~9235 created pipelines,
 * the G925's ratio): not shown, a lead row (VKBRIDGE_LEADS=1 takes it, server_presets.c). */
{"1245620", "Mali-G720", "VKBRIDGE_LAZY_PIPES=1",
 "ELDEN RING: pipelines made at their first bind: about 0.5-0.7 GB less server memory in swap and 3-5 fps more walking (Mali-G720, 11 GB)"},
{"1245620", "lead/Mali-G1-Ultra", "VKBRIDGE_LAZY_PIPES=1",
 "ELDEN RING: pipelines made at their first bind: less server memory from the 2nd launch (185 MB on a G925), no cost seen"},
{"1245620", "", "VKBRIDGE_HIDE_VRS=1",
 "ELDEN RING: the Mali-G925 entry's variable-rate shading hide; untested on this GPU (pipelines made at their first bind: Mali-G925 and Mali-G720; Mali-G1-Ultra as a lead row)"},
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
/* Mali-G615 (12-03: a G615 phone's added re8.exe; the G720/G925 garden flicker fix had never reached a G615). 12-06: one row for
 * every narrow-subgroup GPU (see RE2's note), the G720, G925 and G615 rows folded into it. */
{"1196590", "subgroup<32", "VKBRIDGE_SHARED_BARRIER=2 VKBRIDGE_SHARED_BARRIER_ONLY=lockstep VKBRIDGE_SHARED_BARRIER_LOCKSTEP=all",
 "Resident Evil Village: blocky flicker in the garden (two compute shaders' strided loops); gone with the lockstep rewrite (G720, G925: fps equal)"},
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
/* Pipeline recipes (VKBRIDGE_RECIPE=1, server_recipe_layer.c) for the games whose uploads show compile hitches most
 * (, 4611 sessions / 1480 codes): the first launch records the pipelines the game makes, later
 * launches replay them before they are asked for. Proven on Overwatch on the G720 tablet (compile stutter windows 31 -> 3,
 * worst 2.0 -> 0.6 s, fps the same, cold 11-30); on these GPUs only (the rows below are untested elsewhere and said, not taken).
 * Record cap: 256 MB default; RE2 and Lies of P make many more pipelines than OW (139 MB / 2879), so 512. Not proven per game yet:
 * lead rows ("lead/"), taken only with VKBRIDGE_LEADS=1 (server_presets.c); without it said as off, the game runs as before. */
{"883710", "lead/Mali-G720,Mali-G925", "VKBRIDGE_RECIPE=1 VKBRIDGE_RECIPE_MAX_MB=512",
 "Resident Evil 2: shader pre-compile, replays the pipelines recorded at earlier launches (uploads: 49 % of hitches are compiles)"},
{"387290", "lead/Mali-G720,Mali-G925", "VKBRIDGE_RECIPE=1",
 "Ori and the Blind Forest DE: shader pre-compile, replays the pipelines recorded at earlier launches (uploads: 38 compile hitches a session)"},
{"1627720", "lead/Mali-G720,Mali-G925", "VKBRIDGE_RECIPE=1 VKBRIDGE_RECIPE_MAX_MB=512",
 "Lies of P: shader pre-compile, replays the pipelines recorded at earlier launches (uploads: 50 compile hitches a session, later sessions worse)"},
{"292140", "lead/Mali-G720,Mali-G925", "VKBRIDGE_RECIPE=1",
 "Final Fantasy XIII-2: shader pre-compile, replays the pipelines recorded at earlier launches (uploads: 26 compile hitches a session)"},
{"220440", "lead/Mali-G720,Mali-G925", "VKBRIDGE_RECIPE=1",
 "DmC Devil May Cry: shader pre-compile, replays the pipelines recorded at earlier launches (uploads: 40 compile hitches a session)"},
/* Forza Horizon 4: two vertex shaders crash the Mali-G925 r49p1 compiler in every pipeline they are in, the constant-colour
 * stand-in's too (player logs 11-30: 3 contained crashes in 0.36 s poisoned the device, the game died ~90 s later);
 * host-proven only (host/vsstandin_test.sh with his SPIR-V). Off for every other game. */
/* 12-05: the 0.5.7 logs of 5 players show the crash is a race: 31 of 37 faults had
 * two or more compiles in flight, and after the first fault every compile faulted, the stand-ins too (no game shader in them).
 * VKBRIDGE_COMPILE_SERIAL=1: one compile at a time on FH4's devices (host/fh4serial_test.sh); the cost is a slower first
 * compile only. */
{"1293830", "Mali-G925", "VKBRIDGE_VS_STANDIN=1 VKBRIDGE_COMPILE_SERIAL=1",
 "Forza Horizon 4: the G925 r49p1 compiler faults with compiles in flight and then on every compile (seen in player logs); host-proven"},
/* Performance Plus (server_ssbo.c VKBRIDGE_SSBO_ALIGN=auto: 16 for DXVK and for a vkd3d-proton that shares the storage-buffer set,
 * where the probe passed; any other engine keeps the driver's value). Off by default since 12-06;
 * these games were played with it on the G925 tablet with no fault or regression
 * seen (12-05/12-06). Not here: Overwatch (a crash, cause unknown), No Man's Sky (no effect). SILENT HILL 2 has a row of its own below. Resident Evil 3 (left out for its open DX12 picture bug) is in the Resident Evil rows below since 12-07. The app's Performance Plus switch (global or per game) beats these rows. */
{"524220", "Mali-G925", "VKBRIDGE_SSBO_ALIGN=auto",
 "NieR:Automata: Performance Plus (played with it on the G925 tablet, no fault or regression seen)"},
/* NieR:Automata on the Mali-G720: no exception (its 12-09 off row went 12-10, ): 's G720 tablet ABBA with Eclipse Max, A2 =0
 * ~30.5 fps (GPU busy ~95 %) vs B1 16 ~37.5 (busy ~75 %) at similar clocks = +22.8 % (+- 1.5) with Performance Plus; the 12-08
 * -2.6 % (no fast cores, the frame set by the CPU's turn) is small next to it. */
/* EXCEPTION to Performance Plus on by default: Overwatch 2 off on every Mali. It crashed with Performance Plus on the G925 tablet (12-06,
 * cause unknown; left out of the tested rows then, bridge 415603bb, and never learned since). Off until a device row clears it (
 * 12-09). The player's own On beats this row. */
{"2357570", "Mali", "VKBRIDGE_SSBO_ALIGN=0",
 "Overwatch 2: Performance Plus off (a crash with it on the G925 tablet, cause unknown; until a device run clears it)"},
{"1332010", "Mali-G925", "VKBRIDGE_SSBO_ALIGN=auto",
 "Stray: Performance Plus (played with it on the G925 tablet, no fault or regression seen)"},
{"601150", "Mali-G925", "VKBRIDGE_SSBO_ALIGN=auto",
 "Devil May Cry 5: Performance Plus (played with it on the G925 tablet, no fault or regression seen)"},
{"1139900", "Mali-G925", "VKBRIDGE_SSBO_ALIGN=auto",
 "Ghostrunner: Performance Plus (played with it on the G925 tablet, no fault or regression seen)"},
{"1178830", "Mali-G925", "VKBRIDGE_SSBO_ALIGN=auto",
 "Bright Memory: Infinite: Performance Plus (played with it on the G925 tablet, no fault or regression seen)"},
{"814380", "Mali-G925", "VKBRIDGE_SSBO_ALIGN=auto",
 "Sekiro: Shadows Die Twice: Performance Plus (played with it on the G925 tablet, no fault or regression seen)"},
/* 12-07: Performance Plus on every Mali for every Resident Evil title by Steam app id. auto = DXVK (their DX11/DX9 paths) and a
 * vkd3d-proton with the shared storage-buffer set (the heap-clamp pin, or a player's such pick); an unmarked vkd3d-proton keeps the
 * driver's value (no FITS: their DX12 root signatures are not shown to fit 7 sets). The ssbo_align probe still decides per driver build;
 * a player's =0 wins. Shown with 16: RE2 DX11 (G925, played), RE3 DX12 on a shared-set vkd3d (G925, 12-05, starts) and DX11 (G925 DXVK);
 * RE7, RE4 (2023), RE0, RE HD, RE5, RE6, Revelations 1/2: not run with it on any Mali yet. */
{"883710", "Mali", "VKBRIDGE_SSBO_ALIGN=auto", "Resident Evil 2: Performance Plus on every Mali (DX11 played with it on the G925 tablet)"},
{"952060", "Mali", "VKBRIDGE_SSBO_ALIGN=auto", "Resident Evil 3: Performance Plus on every Mali (DX11 run with it on the G925 tablet)"},
{"418370", "Mali", "VKBRIDGE_SSBO_ALIGN=auto", "Resident Evil 7: Performance Plus on every Mali (not run with it yet)"},
{"2050650", "Mali", "VKBRIDGE_SSBO_ALIGN=auto", "Resident Evil 4 (2023): Performance Plus on every Mali where its vkd3d-proton shares the set (not run with it yet)"},
/* Resident Evil 4 (2023) on the Mali-G925 (r49p1), two fault classes, one switch each:
 * 1 (load, cutscenes) no robustness2 here, so the bridge reports it and only core robust buffer access is on: the material shaders read raw
 *   buffers past their range on purpose and count on 0 (D3D12's rule); the G925 returned other data, which became descriptor indices and
 *   addresses (float values). Every storage-buffer read past its descriptor's range gives 0 in the shader (spirv_robustssbo.c). Four of the
 *   game's compute shaders never finish compiling with that in: they are built without it (server_guard.c FB_UNGUARD).
 * 2 (the forest, by camera view) read faults at (low 24 bits of a float) x 32: a leftover register as a texture's handle. Data-driven
 *   textures are read by live pixels only (spirv_livesamples.c). */
{"2050650", "Mali-G925", "VKBRIDGE_SPV_ROBUST_SSBO=1 VKBRIDGE_SPV_LIVE_SAMPLES=1 VKBRIDGE_LAZY_PIPES=1 VKBRIDGE_LAZY_NEW=2", "Resident Evil 4 (2023): storage-buffer reads past their range give 0, and textures picked by data are read by visible pixels only (this GPU faults in the game without them); the pipelines it makes and never draws with are made only when first used (it makes about 28,000 and draws with under 1,000), new graphics ones included (about 90 % less compiling in play, no 10 s stretch under 15 fps)"},
{"339340", "Mali", "VKBRIDGE_SSBO_ALIGN=auto", "Resident Evil 0: Performance Plus on every Mali (not run with it yet)"},
{"304240", "Mali", "VKBRIDGE_SSBO_ALIGN=auto", "Resident Evil (HD): Performance Plus on every Mali (not run with it yet)"},
{"21690", "Mali", "VKBRIDGE_SSBO_ALIGN=auto", "Resident Evil 5: Performance Plus on every Mali (not run with it yet)"},
{"221040", "Mali", "VKBRIDGE_SSBO_ALIGN=auto", "Resident Evil 6: Performance Plus on every Mali (not run with it yet)"},
{"222480", "Mali", "VKBRIDGE_SSBO_ALIGN=auto", "Resident Evil Revelations: Performance Plus on every Mali (not run with it yet)"},
{"287290", "Mali", "VKBRIDGE_SSBO_ALIGN=auto", "Resident Evil Revelations 2: Performance Plus on every Mali (not run with it yet)"},
/* 12-07: RE Village's Performance Plus is also its family-109 repeated-frames fix (G925 tablet,
 * 12-06: 16 from a preset file on an unmarked vkd3d-proton, played). Phones >= 14 GB run it on an unmarked build
 * (no heap-clamp pin), where auto never applied: FITS lets auto take it there. Every Mali: the ssbo_align probe still decides per
 * driver build; only the G925 has run RE8 with it. */
{"1196590", "Mali", "VKBRIDGE_SSBO_ALIGN=auto VKBRIDGE_SSBO_VKD3D_FITS=1",
 "Resident Evil Village: Performance Plus, also its repeated-frames fix (G925 tablet, also on a vkd3d-proton without the shared set)"},
{"1245620", "Mali-G925", "VKBRIDGE_SSBO_ALIGN=auto",
 "ELDEN RING: Performance Plus (played with it on the G925 tablet, no fault or regression seen)"},
{"1091500", "Mali-G925", "VKBRIDGE_SSBO_ALIGN=auto",
 "Cyberpunk 2077: Performance Plus (played with it on the G925 tablet, no fault or regression seen)"},
{"292030", "Mali-G925", "VKBRIDGE_SSBO_ALIGN=auto",
 "The Witcher 3: Performance Plus (played with it on the G925 tablet, no fault or regression seen)"},
{"1627720", "Mali-G925", "VKBRIDGE_SSBO_ALIGN=auto",
 "Lies of P: Performance Plus (played with it on the G925 tablet, no fault or regression seen)"},
{"2864560", "Mali-G925", "VKBRIDGE_SSBO_ALIGN=auto",
 "Rune Factory: Guardians of Azuma: Performance Plus (played with it on the G925 tablet, no fault or regression seen)"},
/* SILENT HILL 2: its UE5 shaders write SV_ViewportArrayIndex; with shaderOutputViewportIndex hidden (vs_vpindex, MK-50) vkd3d-proton
 * refuses them ('Shader compilation failures are Fatal') and the game dies at start (G925 tablet, 12-05). The same line from
 * a preset file on the G925 tablet (12-06 00:20): the start crash gone, in the world; vpreplay replayed 0 draws for it. The hide
 * stays the default elsewhere: The Witcher 3 DX12 drew wrong geometry once vpreplay replayed its 16 viewports (12-06).
 * 12-06: gated on the cause, not a name: the hide acts on every GPU whose driver lacks multiViewport (every Arm Mali).
 * The G720 tablet: with the G925-only row 'not tested on Mali-G720-Immortalis MC12; not applied' -> the same start crash (rel0571s2
 * player path); with the line from a preset file the title and the world (12-06 s39/s51, vpreplay 0 replays). */
{"2124490", "multiViewport=0", "VKBRIDGE_ERRATA=-vs_vpindex",
 "SILENT HILL 2: its shaders that pick a viewport are taken (they were refused and the game closed at start on the G925 and G720 tablets)"},
/* SILENT HILL 2's GPU faults while turning (12-07, G925 tablet): one of its compute shaders reads shared memory below the start of the
 * array, which Mali does not bound (addresses ending in 7c0); wls_guard keeps the index inside. With it and Performance Plus: two runs
 * of 5 minutes and more, then a longer play, no fault; with both off the same steps faulted. With the guard alone (one run) it
 * faulted once, at another kind of address. Performance Plus as auto, never a number: 16 hangs an unmarked vkd3d-proton at start, which is
 * what the game runs unless the player picks another, so there this row is the guard alone. */
{"2124490", "Mali", "VKBRIDGE_WLS_GUARD=1 VKBRIDGE_SSBO_ALIGN=auto",
 "SILENT HILL 2: shared-memory indices kept in range (GPU faults while turning, G925 tablet), and Performance Plus where its vkd3d-proton takes it"},
/* SILENT HILL 2 makes about 7,500 pipelines a session and draws with about 1,900; about 4,750 of those it makes come from the cache
 * and are never drawn with: made at their first bind instead (server_lazypipe.c), as Resident Evil 4's row. */
{"2124490", "Mali-G925", "VKBRIDGE_LAZY_PIPES=1",
 "SILENT HILL 2: the pipelines it makes and never draws with are made only when first used (it makes about 7,500 and draws with about 1,900)"},
/* MONSTER HUNTER RISE faults the GPU on Mali (G925, G720, G1-Ultra) at a descriptor index far past every heap (0x10000000), on the
 * vkd3d-proton it ships with and on ours: every bindless index is clamped to the largest count its set layouts declare
 * (server_spvfix.c, spirv_robustssbo.c heap_clamp), so such an index stays inside the descriptor memory. */
{"1446780", "Mali", "VKBRIDGE_SPV_HEAP_CLAMP=1",
 "MONSTER HUNTER RISE: a descriptor index far past the heap is kept inside it (the GPU faulted there)"},
