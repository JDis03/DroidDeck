## 2026-12-21 08:53 — nexus
**Summary**: Read-only check of whether the Nexus test APK can be shared with a tester; no code changes. The APK carries the private ForeverPlus launcher, so the user must decide.
**Verified**: git status/log on nexus-pr1 (5 local commits unpushed, clean besides untracked images/); unzip -l of app-debug.apk (Dec 19 18:09, 264 MB) shows assets/foreverplus/ForeverPlus-Mali.exe and no WTF/log/account/cache files.
**Completed**: none
---
## 2026-12-21 08:55 — nexus
**Summary**: User dropped the 'launcher APK only for owner devices' rule; recorded decision. Pointed the user to the existing test APK to share.
**Verified**: sha256sum and size of app/build/outputs/apk/debug/app-debug.apk (3eb09c67…, 252M); unzip -l shows the ForeverPlus exe asset and no personal files. No new build.
**Completed**: none
---
## 2026-12-21 09:02 — nexus
**Summary**: N1 done: WoW-only build flag BuildConfig.WOW_ONLY; first run skips Steam client step/prefetch and no longer auto-starts Steam. Commit on nexus-pr1.
**Verified**: OnboardingTest + ProtonMenu*Test pass (31 tests incl. new aWowOnlyBuildHasNoSteamStep); assembleDebug RC=0; runtime_inputs apk verified; generated BuildConfig WOW_ONLY=true. Not installed on the phone and not tested on a fresh install.
**Completed**: none
---
## 2026-12-21 09:05 — nexus
**Summary**: N2 done: WoW-only Library (WowOnlyLibrary in LibraryPage.kt) shows Battle.net + WoW Forever+ entries/tabs only, no All tab or manager; core/WowOnly switch with droiddeck.fullApp for tests.
**Verified**: Unit tests pass: WowOnlyLibraryTest 4, LibraryVisibilityTest 12 (incl. new Compose test aWowOnlyBuildShowsTheBattleNetAndWowForeverTabsAlone), LibraryEntriesTest 20, GamesClientTagTest 4, OnboardingTest 9; assembleDebug RC=0. Not installed on the phone yet.
**Completed**: none
---
## 2026-12-21 09:08 — nexus
**Summary**: N3 done: WoW-only side rail = Library, Downloads, Settings, Updates (NavTabs.WOW_TABS fixed order, no More, no MaliBridge library tab); opens on Library. N1-N3 committed on nexus-pr1; not yet on the phone (ADB offline).
**Verified**: NavTabsTest 20 (incl. new aWowOnlyBuildHasLibraryDownloadsSettingsAndUpdatesAlone), MbLibraryRailTest 3, NavigationSelectionTest 4, UpdatesRailIconTest 2 all pass; assembleDebug RC=0; runtime_inputs apk verified; APK carries ForeverPlus exe sha 5d220acb. adb install not done: device 127.0.0.1:15555 not found.
**Completed**: none