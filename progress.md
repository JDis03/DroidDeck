## 2027-01-02 14:06 — nexus
**Summary**: Nexus v0.1.0 ready to publish by the owner: APK from commit 3d9328c0d with DXVK 3.2.1-2, launcher F16 (fast key patch, 60 % render scale for new players) and Spanish first start; release notes written. Clean install done on the 15T Pro with the previous candidate; the newest build runs on the main phone.
**Verified**: publicar rc 0, lintVitalRelease and the selected unit tests pass; the published APK carries the same launcher exe as the one tested on the main phone. Clean install on the 15T Pro: runtime, Proton, WoW, ForeverTouch and about 15 min of play. Main phone: 60 % scale raised 28 to 33 fps. Not checked: this exact APK on a phone, a new player's 60 % start, Battle.net from a clean install.
**Completed**: none
---
## 2027-01-02 11:03 — nexus
**Summary**: DXVK 3.2.1-2 tested by the owner (three Battle.net sessions, 'todo va fluido') and pinned on `nexus` (f4437824e). Nexus v0.1.0 rebuilt with it by nexus.sh publicar, not published. Pending: Shift/Alt and the Forever Plus launcher in game, clean install on the 15T Pro (needs his permission to wipe), his Google registration (not a blocker today) and his own release command.
**Verified**: Phone logs: WoW loaded v3.2.1-23-gc8082f9 in all three sessions, 47 min in world, no crash recorded; last one 30.1 fps and 2.0 frames over 100 ms per min. Released DXVK archive has the tested sha256. 60 nexus/malibridge script tests pass. publicar ended rc 0 and its APK carries those d3d9, d3d11 and dxgi plus the launcher. GitHub run for f4437824e still in progress when this was written. The published APK itself was not installed on any phone.
**Completed**: none
---
## 2027-01-02 07:56 — nexus
**Summary**: Nexus v0.1.0 release candidate built by nexus.sh publicar (~/Nexus/publicar/v0.1.0, commit 74004dce5), not published and not installed. `nexus` is the default branch with everything merged; WoW touch has Shift and Alt; old PRs closed and inherited branches deleted with a full copy; README, CONTRIBUTING, issue templates and CI added. Test APK nexus-20270102-0755-9935bc6fe.apk ready. Pending: phone test, clean install on the 15T Pro, Google's registration.
**Verified**: publicar ran to the end with its own catalog, launcher, signature and pack checks (rc 0). Nexus tests pass on GitHub for commit 9935bc6fe. APK compared with the test APK: same linuxfs except the pipewire archive, same DXVK, bridge version and launcher; lineage goes from the test key to the Nexus key. Preset render checked by eye. Nothing tested on a phone.
**Completed**: none
---
## 2026-12-30 04:54 — nexus
**Summary**: PR #12 (branch nexus/gitlab-proton-19, on top of #11, draft): DroidDeck-Proton 11-19.12 for new installs, WoW Forever+ and Battle.net, and DroidDeck's GitLab as the fallback after GitHub in the app and in droiddeck-proton-extra. check_catalog_pins.py --online accepts GitLab's copy by sha256. Test APK ~/Nexus/apks/nexus-20261230-0452-d005c2202.apk built, not installed. Pending: phone test (Forever+ launcher on 11-19.12, clean install), and tools/nexus.sh publicar, which still needs files from the 404 repositories.
**Verified**: Selected app unit tests (DownloadBackup, DownloaderResume/Retry, ProtonExtras, ProtonPicker, ProtonMenuAuto, ForeverPlusBundle, DesktopLanguage and related) and the matching tools/tests modules pass; full suites not run. Real requests: the app's code found 11-19.12 and downloaded one pack from GitLab with its sha256, and refused a wrong one; the guest script resolved 11-19.12. check_catalog_pins.py --online passes. APK built and signed with the same key as the installed one. Nothing tested on the phone.
**Completed**: none
---
## 2026-12-29 16:43 — nexus
**Summary**: Updated Nexus's HANDOFF.md after the ForeverTouch stack was merged, so the owner's other agent can continue. PRs #9 and #10 stay open; the 0.5.8 test APK is not installed.
**Verified**: Documentation only; no code changed or tests run in this session.
**Completed**: none
---
## 2026-12-29 16:35 — nexus
**Summary**: The user tested the WoW touch controls in game and they work; merged PR #8 into nexus-pr1. The 0.5.8 test APK (b2fd14cf2) is still not installed: waiting for his word.
**Verified**: WowTouchPresetTest and InputSettingsTest pass on the merged base; user's report for the in-game test.
**Completed**: none
---
## 2026-12-29 10:29 — nexus
**Summary**: Reviewed DroidDeck PRs #9 (WoW settings before its first Battle.net start) and #10 (MaliBridge 0.5.8), opened by the owner's other agent. No blockers in either; reviews posted on the PRs. Built a test APK with #6, #8, #9 and #10; not installed.
**Verified**: PR #9: 186 Python tests and 40,000 damaged product.db files, no exception escaped. PR #10: archive downloaded, sha256 and contents match; 32 Python tests pass on its branch; combined APK built with NDK and Docker, versions read from the APK; 133 app tests pass. Phone not connected, nothing run in game.
**Completed**: none
---
## 2026-12-29 06:55 — nexus
**Summary**: Put the repo up to date for the owner's other agent: HANDOFF.md on nexus-pr1 with branches, state and next work, linked from AGENTS.md; draft PR for agy/controles-wow; feat/touchpad-hold-right-click pushed.
**Verified**: Documentation only on nexus-pr1, no code changed and no tests run. Compared local and remote branches of nexus, ForeverTouch, dxvk and the launcher; only prueba/* stays local, on purpose.
**Completed**: none
---
## 2026-12-28 22:53 — nexus
**Summary**: WoW touch on agy/controles-wow (pushed): native analog sticks in the owner's old place, bigger ESC, and stored presets are updated even with adaptive sticks off. APK nexus-20261228-2251-ae7fadc60 installed on the main phone; waiting for the user's in-game test before merging into nexus-pr1.
**Verified**: 1045 input unit tests pass; APK built with nexus.sh and installed with WoW closed; the phone's stored WoW touch layout and bindings read back after opening the controller settings show legacy:ls/legacy:rs native and wow-esc. Not tested in game.
**Completed**: none
---
## 2026-12-28 20:59 — nexus
**Summary**: WoW touch preset built by agy (branch agy/controles-wow, 5eda98ea6 + d484e2527), reviewed and merged into the local test branch prueba/controles-wow (2caa5c577, worktree nexus-puente, bridge 0.5.7 + DXVK 3.2.1). Buttons use ConsolePort art. Test APK nexus-20261228-2058-2caa5c577.apk saved, not installed: waiting for the user to install and try it. app/build had been deleted and was recovered from the installed APK.
**Verified**: Read both agy diffs and the 2772x1280 preview; agy reports 1079 tests passed and lintVitalRelease OK (not re-run by me). nexus.sh compilar OK; the new APK has every file of the installed one plus the 6 icons and the ConsolePort licence, same signing certificate, runtime_inputs.py apk says verified. Not installed, not run on a phone.
**Completed**: none
---
## 2026-12-28 20:55 — nexus
**Summary**: Completed TASK-2.md on branch agy/controles-wow (commit d484e2527): updated WowTouchPreset to the 7-element layout with gold tint (0xFFC79A4B) and aspect 2.1656; copied the 6 ConsolePort/Nexus round PNGs to drawable-nodpi and added ConsolePort Artistic License 2.0 + NOTICE.txt under assets/licenses/consoleport; resolved wow-* built-in images in InputButtonImages, drew them untinted/borderless (and 92% brighter when pressed, decoded once per size) in InputSurfaceView, added them to InputElementProperties with localized names across all 33 locales, exported button names as text in InputLayoutFile, restored initial TOUCH_AUTO in SessionActivity and FrontEndActivity, and rendered wow-touch.png / wow-touch-jump-pressed.png at 2772x1280.
**Verified**: Gradle :app:testDebugUnitTest (--tests '*WowTouchPresetTest*' --tests 'com.droiddeck.launcher.input.*' --tests '*InputSettingsTest*' --tests '*InputSurfaceViewTest*' --tests '*InputSurfaceTouchTest*' --tests '*InputSurfaceOwnershipTest*' --tests '*InputSurfaceGesturesTest*' --tests '*IdleStickRingTest*' --tests '*TranslationCoverageTest*'): 1079 tests across 96 classes passed (12 WowTouchPresetTest, 5 InputLayoutFileTest, 33 InputSettingsTest, 3 InputSurfaceViewTest, 17 InputSurfaceTouchTest, 5 InputSurfaceOwnershipTest, 4 InputSurfaceGesturesTest, 4 IdleStickRingTest, 2 TranslationCoverageTest, 994 other com.droiddeck.launcher.input.*), 0 failures, 0 errors, 0 skipped. Also ran :app:lintVitalRelease (BUILD SUCCESSFUL) and python3 tools/release/check_authorship.py HEAD~2..HEAD (verified 2 commits), and visually inspected app/build/preview-renders/wow-touch.png and wow-touch-jump-pressed.png.
**Completed**: none
---
## 2026-12-28 20:40 — nexus
**Summary**: Implemented the WoW touch input preset (wow-touch, wow-touch.layout, wow-touch.primary) for WoW-only builds on branch agy/controles-wow (commit 5eda98ea6): added WowTouchPreset, wired fresh/stored library installation and layout/profile resets in InputLibraries and InputLibrary, defaulted SessionPrefs.touchMode and touchBeforeOff to TOUCH_DIRECT when WowOnly.on (plus FrontEndActivity/SessionActivity initial state), and added Robolectric tests in WowTouchPresetTest.
**Verified**: Gradle :app:testDebugUnitTest --tests '*WowTouchPresetTest*' --tests 'com.droiddeck.launcher.input.*' --tests '*InputSettingsTest*': 1039 tests across 90 classes passed (9 WowTouchPresetTest, 998 other com.droiddeck.launcher.input.*, 32 InputSettingsTest), 0 failures, 0 errors, 0 skipped. Also ran :app:testDebugUnitTest --tests '*SettingsResetTest*': 8 tests passed, 0 failures. Committed on agy/controles-wow (5eda98ea6) without TASK.md.
**Completed**: none
---
## 2026-12-23 11:28 — nexus
**Summary**: Reviewed DroidDeck PR #6 and built a test APK with DXVK 3.2.1 compiled on this PC; waiting for the user's in-game A/B. nexus-pr1 unchanged.
**Verified**: nexus.sh compilar OK; the 5 DLLs inside the APK are identical to the local build; test_nexus* 30 tests pass; not installed (phone not connected), not run in game.
**Completed**: none
---
## 2026-12-23 09:44 — nexus
**Summary**: Todo 1718 confirmed in game: WoW started from Battle.net runs on DXVK v3.1.1-mali-arm64x with Nexus 9fc8c3470.
**Verified**: Main phone, session 2026-12-23-04-battle-net (09:21-09:28): Wow-arm64_dxgi.log says DXVK v3.1.1-mali-arm64x; sha256 of d3d11, dxgi, d3d9, d3d10core in Battle.net's system32 match our DLLs; Proton returned 0.
**Completed**: none
---
## 2026-12-23 09:11 — nexus
**Summary**: Todo 1718: WoW from Battle.net now gets DXVK for Mali through the launch component table (commit 9fc8c3470, pushed, installed on the main phone). Todo 1718 stays open: next, start WoW from Battle.net and check Wow-arm64_dxgi.log says v3.1.1-mali-arm64x.
**Verified**: DxvkPinTest (4 new tests) and Components/HeapClamp/FEX/ProtonExtras/BattleNet unit tests pass; test_battlenet 150, test_game_environment 285, components_launch_line, store_launch, proton_pin, log_audit pass; APK built and adb install Success; state shows apkCommit 9fc8c3470. NOT verified in game: phone was locked and no session started.
**Completed**: none
---
## 2026-12-23 07:32 — nexus
**Summary**: PRs #5 and #4 brought into nexus-pr1, launcher F14 bundled, APK installed on the main phone, ForeverTouch test copy (PRs #13+#14) deployed there.
**Verified**: APK 20261223-0729 installed (Success) and holds the F14 exe (sha256 match); nexus.sh found the phone through the saved tunnel by itself; the phone's Core.lua and Locale.lua match PR #14's. Not tested in game.
**Completed**: none
---
## 2026-12-23 07:19 — nexus
**Summary**: Reviewed Nexus PRs #4 and #5 and ForeverTouch PRs #13, #14, #15. Nothing merged or changed.
**Verified**: In a scratch worktree with #4+#5 merged: ForeverTouchUpdaterTest 10, WowAddonsTest 31, WowAddonsArchiveTest 4 pass under Gradle, plus the real 25-file zip through the updater; test_nexus_phone 27 pass; nexus.sh estado with the real adb 37.0.1 and phone: connected, disconnected without a saved tunnel, reconnected through the saved tunnel, closed port. ForeverTouch init.sh passes with the three merged (342 Lua). Not tested: wifi route with a real phone, the updater on a phone, the addon in game.
**Completed**: none
---
## 2026-12-23 06:21 — nexus
**Summary**: Closed PR #3 of JDis03/DroidDeck (its fixed change is 7abb92152 on nexus-pr1). The MaliBridge issue stays on hold by the user's choice.
**Verified**: gh pr list shows #3 CLOSED, #1 and #2 OPEN. No code changed.
**Completed**: none
---
## 2026-12-22 22:42 — nexus
**Summary**: The Battle.net Stop fix works on the main phone: WoW closed by itself and ForeverTouch's settings were saved. MaliBridge issue draft completed, not posted.
**Verified**: Session 2026-12-22-11-battle-net: game_close closed in 25199 ms (no-window in 160 ms before), taskkill ended with 0; ForeverTouch.lua written 22:38:35, between Stop (22:38:21) and close (22:38:46), with new positions. Not checked: the button position on reopening WoW.
**Completed**: none
---
## 2026-12-22 22:26 — nexus
**Summary**: Installed the APK with the Battle.net Stop fix on the main phone through the tunnel; waiting for the user's test.
**Verified**: adb install Success, lastUpdateTime 22:26:03, app IDLE; SessionFiles.stage read: scripts are copied at session start. The Stop itself is not tested on the phone yet.
**Completed**: none
---
## 2026-12-22 22:21 — nexus
**Summary**: Stop closes WoW from Battle.net (PR #3 fixed and moved to nexus-pr1), APK built; upstream patches and issue draft for MaliBridge prepared, not posted.
**Verified**: test_game_close 43 pass, test_droiddeck_agent* 76 pass; the real close_game against a test Wow-ARM64.exe in a Wine 11.23 virtual desktop: closed after its 3 s of saving; APK 20261222-2220 built and holds the new agent; both patches apply to the v0.5.7 import. Not tested on a phone or with Proton.
**Completed**: none
---
## 2026-12-22 22:15 — nexus
**Summary**: Reviewed DroidDeck PR #3: the taskkill close does not reach WoW as written; two causes found and a minimal fix proven in a scratch copy. Nothing changed in the PR or the branch.
**Verified**: PR's test_game_close.py 41 pass; its real close_game run against a test Wow.exe in a Wine 11.23 virtual desktop: timeout as written and with either fix alone, closed with both; git merge-tree: its commit alone merges clean into nexus-pr1, the whole branch conflicts in 5 files. Not tested on a phone or with Proton.
**Completed**: none
---
## 2026-12-22 18:05 — nexus
**Summary**: Reviewed the first WoW session on the second phone: install, login and world work; clean exit; frame pacing in the world is uneven.
**Verified**: Read the pulled logs of session 2026-12-22-03: client installed, key patch active, Child exited (0), no crash; one character folder in WTF; fps lines from vkbridge-server.log. No code changed.
**Completed**: none
---
## 2026-12-22 17:46 — nexus
**Summary**: Launcher F13 (install question inside the launcher, not a giant window) bundled and installed on the second phone.
**Verified**: ./init.sh OK (ARM64+x64 -Werror, 91/91); Wine x64 in Spanish: question, Back, clicks around it ignored, Install here starts the download; on the Xiaomi 15T Pro the panel shows at the right size after tapping INSTALL. Download and WoW not verified on that phone.
**Completed**: none
---
## 2026-12-22 17:42 — nexus
**Summary**: Fixed the launcher's install question being hidden on a fresh phone: owned dialogs stay on screen without Steam. Installed on the second phone.
**Verified**: test_nonsteam_focus 20 pass (5 new); the real launcher dialog under Wine/Xvfb is tagged and not hidden; on the Xiaomi 15T Pro the question stays on screen, full size, after tapping INSTALL. Client download and WoW itself not verified there.
**Completed**: none
---
## 2026-12-22 17:34 — nexus
**Summary**: Installed Nexus with launcher F12 on a second phone (Xiaomi 15T Pro, Mali-G925) from scratch; found that first run waits for a manual runtime install.
**Verified**: adb install Success; runtime ubuntu-r1-rc4 and DroidDeck-Proton 11-12.1 installed on the phone; session READY without Steam (mode run) with the Forever Plus launcher on screen, realm online. WoW client not installed yet and the game not tested there.
**Completed**: none
---
## 2026-12-22 17:14 — nexus
**Summary**: Launcher F12 approved by the user and merged; it is now the default launcher of local Nexus builds. Next APK is ready to install with tools/nexus.sh volver 1.
**Verified**: Launcher ./init.sh OK (ARM64 and x64 with -Werror, 91/91); Wine render of the button labels shows SINCRONIZANDO fitting; user approved the F12 look on the phone (before the label fix). New Nexus APK built with nexus.sh carries exe sha 4699a6a0 and has the same signing key; not installed.
**Completed**: none
---
## 2026-12-22 16:59 — nexus
**Summary**: Reviewed the launcher's F12 change (PLAY button and launch bar) and built a Nexus test APK with it; nothing merged or installed.
**Verified**: ARM64 and x64 builds with -Werror and 91/91 launcher tests pass; Wine x64 run in Spanish: slide-off starts nothing, a tap starts the game once, a second tap while loading does nothing, the launcher closes when the game exits. APK carries the new launcher and has the same signing key. Not seen on the phone; ARM64 exe not run.
**Completed**: none
---
## 2026-12-22 16:43 — nexus
**Summary**: Reviewed PR #2 (do not merge as is) and added tools/nexus.sh so the user can build, install, roll back and pull logs alone; corrected the wrong build_local.sh advice.
**Verified**: PR #2 in a temporary worktree: compile and 44 selected tests pass. nexus.sh: real compilar, estado, registros and versiones on the PC/phone; install, rollback, rejected install, no phone and open-game refusal only against a fake adb. New APK has the same file set and signing key as the installed one. NOT done: real install with the script, actualizar, captura. WoW Forever+ ran twice on 2026-12-22 per the phone's logs (mode run, Wow-ARM64.exe); a Battle.net tile without Steam is still untested.
**Completed**: none
---
## Pending (handoff 2026-12-22)
1. Do NOT run `tools/build_local.sh` yet: it deletes the prepared `assets/linuxfs` and then stops, because the published gamescope-3.16.29-p19 asset (sha256 e733...) does not match the pin in `tools/gamescope/release.env` (835c...). Decide the pin first. Until then build with `tools/nexus.sh`, which reuses the prepared runtime (only `build_local.sh` itself changed since it was prepared).
2. Test on the phone that a game installed through Battle.net starts without Steam (578f36182). WoW Forever+ from its own tab already ran on 2026-12-22 (mode run).
3. N4, trim Settings in WoW-only builds: not started; ask the user how much to hide first. Proposal: hide Smart glasses and the Steam-only rows (Steam account, Steam core choice, xalia, SteamGridDB key), in the settings search too; keep Performance, Controller and Diagnostics.
---
## 2026-12-22 15:41 — nexus
**Summary**: Merged b8fa26ea6 (build_local.sh cached() fix) into nexus-pr1 and pushed the 10 Nexus commits plus the merge (077de296b) to origin/claude/project-thread-650wmk, PR #1, so the user's other agent can continue. No feature work; N4 still open and not decided.
**Verified**: Remote head equals local HEAD 077de296b; merge clean; bash -n build_local.sh ok; test_proton_run_tool 2 and test_runtime_inputs* 35 pass; Gradle NoSteamLaunch, Onboarding, NavTabs, WowOnlyLibrary, LibraryVisibility, ForeverPlusBundle, DirectTouchHold, ProtonExtras tests BUILD SUCCESSFUL; no private files, keys or IPs found in the pushed commits. runtime_inputs verify fails until build_local.sh is rerun. No APK built or installed.
**Completed**: none
---
## 2026-12-21 09:28 — nexus
**Summary**: WoW-only Nexus: every game starts without Steam (GameEnvironment.gameNoSteam true under WowOnly, needs_steam no longer flips it, toggle hidden in game menu and session drawer). Commit 578f36182, installed on the phone.
**Verified**: NoSteamLaunchTest 9 (new aWowOnlyBuildStartsEveryGameWithoutSteamAndNeverSwitchesBack), GameEnvironmentTest 16, SelectedGameProfileTest 8, GameEnvironmentStoreTest, GameProfileManagerTest pass; assembleDebug RC=0; runtime_inputs verified; adb install Success (lastUpdateTime 09:28:06) with no game running. Phone logs 12-20 battle-net and 12-21 proton-run sessions were already MODE_RUN; no in-game test after the fix yet.
**Completed**: none
---
## 2026-12-21 09:23 — nexus
**Summary**: Installed the WoW-only Nexus APK (N1-N3, HEAD 346c7f0c7) on the phone over Wi-Fi ADB.
**Verified**: adb install -r Success; dumpsys lastUpdateTime 2026-12-21 09:23:22; checked no wow/wine process was running before install. Look on the phone not yet checked.
**Completed**: none
