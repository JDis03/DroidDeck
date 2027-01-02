# HANDOFF: Nexus, for agents without the memory server

Nexus is the owner's DroidDeck fork for playing World of Warcraft (WoW) on an Arm Mali phone. The project's memory
lives in a local server that is not in this repo; this file copies what another agent needs. Read it with `AGENTS.md`.
`progress.md` is the session log, newest first. This repo is public: no keys, addresses, account names or private code here.

## Where things are (2027-01-02)

`nexus` is the default branch and holds everything: MaliBridge 0.5.8, DXVK 3.2.1-2, Proton 11-19.12, WoW touch with Shift and Alt,
the Battle.net fixes and publishing (PRs #6 and #8 to #13, merged on the owner's word). Base all new work on it. It was called
`claude/project-thread-650wmk` before, and `nexus-pr1` on the owner's PC.

`main` is upstream DroidDeck as of 2026-12-09. Do not base work on it. `malibridge-v0.5.7` is the MaliBridge release Nexus started from.
The roughly 370 branches inherited from upstream were deleted on 2027-01-02; the owner's PC has a full copy.

`README.md` and `CONTRIBUTING.md` are for people from outside. `.github/workflows/nexus.yml` runs Nexus's tests on each pull request.

The addon is a separate public repo, JDis03/ForeverTouch, with its own `HANDOFF.md`. The Forever Plus launcher is
a closed program: never copy its source or its exe into this repo. Every published APK carries the exe (owner, 2026-12-29).

ForeverTouch v0.2.0 is out (2027-01-02): Nexus's updater and the launcher download it.

## "WoW touch"

Code: `input/WowTouchPreset.kt`; tests: `WowTouchPresetTest.kt` (also renders a preview).

- It is the default on a fresh WoW-only install. On an existing one it is only added to the list.
- The sticks are the game's own analog LS/RS. Keys (WASD, arrows) were tried and made walking bad.
- The buttons send keys: jump = Space, hand = `F`, auto-run = Num Lock, ESC = Escape, Shift and Alt held like the real ones. ForeverTouch binds `F` to interact
  (in its `main` since 2026-12-29), so players set up nothing.
- Icons are ConsolePort 3.3.20 art (Artistic License 2.0, notice included), referenced by `image` name. Do not add new
  `InputButtonIcons` codes: an older build rejects the whole input library when it reads an unknown one.
- `upgrade()` moves a stored preset to the new version only when the player did not edit it. If you change positions or
  keys again, it must still recognise the versions stored before.
- Physical controller play must stay as it is.

Not checked: native sticks on an account that never had ConsolePort.

## Next, in order

1. Checked on phones on 2027-01-02: Shift and Alt, the Forever Plus launcher on 11-19.12, DXVK 3.2.1-2 (needs ARMv8.2), and a clean
   install on a 15T Pro up to playing WoW Forever+ with ForeverTouch. To check with the newest launcher: the first login works (it
   used to take two), and a new player starts at render scale 60 %. Battle.net from a clean install was not tried; the owner does
   not want to wait for it.
2. Publish Nexus on GitHub Releases, launcher included (the owner's decision). `docs/nexus-release.md` says how, and
   `tools/nexus.sh publicar` prepares the APK. Publishing and tagging are the owner's own steps. The key exists on the owner's PC
   and its public fingerprint is in `keystore/nexus-signer.sha256`. Before the first version: the phone tests
   of item 1 and, soon after at the latest, Google's developer registration:
   not needed to publish on 2027-01-02, but without it installs and updates will need Android's advanced flow once Google enforces it. Nexus sends nothing to MaliBridge's author (the
   owner's decision, `LogUpload.offered`): no "Send logs", no score question after playing, no "Report result" link. Players use
   Share logs. When a newer MaliBridge or DroidDeck is brought in, check that it adds no other upload.
3. Battle.net's Proton, to test on the phone with this build. It ignored the Proton picked in Nexus because only
   `steam-compatibility` applied the pick, and that runs in a Steam session or after a Proton install. `droiddeck-proton-run`
   (`app_picks`) now reads it at each launch. Battle.net and WoW start on 11-12.1 on the owner's phone (one session of about 8
   minutes, 2026-12-29); an earlier note here that they did not was a misreading. That session converted the prefix to 11-12.1's
   format (`11.0-100`). A converted prefix goes back to 11-11.x only on Battle.net's own pick, with a warning
   (`converted_prefix_tool`). WoW opened from Battle.net runs on Battle.net's Proton, so a pick on the WoW tile has no effect.

   **11-19.12 for everything (the owner's words, 2026-12-30).** One WoW session on his phone against five on 11-11.10 and 11-12.1:
   total CPU 206% of a core instead of 277-282%, frames over 100 ms 0.7 per minute instead of 3.5-9.4, same fps (the GPU limits).
   It writes the same prefix version as 11-12.1. It is first in the validated list, WoW Forever+ asks for it, and Battle.net moves
   to it once it is installed unless the player picked another (`PROGRAM_TOOLS` in `droiddeck-proton-run`). Not tested yet: a
   11-11 prefix going straight to 11-19.12, and the Forever Plus launcher on it.

   **GitHub's Droid-Deck repositories have been 404 since 2026-12-28.** DroidDeck's own GitLab (`gitlab.com/droiddeck`) has the
   files, and of Proton only 11-19.12. `DownloadSource.backup` and `droiddeck-proton-extra` try it after GitHub (taken from
   DroidDeck 0.9.1, without its website that can change the addresses). `check_catalog_pins.py --online` accepts GitLab's copy when
   its sha256 is the pinned one. The esync pack index (`EsyncPacks`) still asks only GitHub: 11-19.12 has esync built in.

   **`tools/nexus.sh publicar` no longer needs GitHub's Droid-Deck.** The APK carries its add-on packs (`assets/packs`) and pins
   their own digests, and the build takes DroidDeck's files from GitLab when GitHub lacks them (`tools/fetch.sh`).
4. First run now installs the Linux runtime by itself on Wi-Fi (`RuntimeAutoUpdate.mayRun`). Not tested on a phone yet.
5. WoW in a window smaller than the session runs at about 1.4 fps (CPU copy). Keep its size equal to the session's.
6. `tools/build_local.sh` takes gamescope from MaliBridge 0.5.7's public APK (`tools/gamescope/unpack.sh`), the same bytes the
   phone runs. The step was tried with the real APK; a full build was not. It also downloads nine packages from Valve's servers
   (`tools/mangoapp`, `tools/pipewire`), not checked from the cloud.

5 can be worked on without the phone. The rest needs the owner.

## Working here

- One feature at a time, on a new branch from `nexus`, with a draft PR against that branch.
  Merge only when the owner says so.
- The owner writes in Spanish and plays in English.
- Tests: `./gradlew -PskipRust=true -PallowStaleRuntime=true :app:testDebugUnitTest --tests '<class>'`. For input changes run
  `com.droiddeck.launcher.input.*` and `*InputSettingsTest*`.
- APKs are built on the owner's PC with `tools/nexus.sh compilar`. A fresh clone lacks the prepared runtime, so leave the
  APK to him and say in the PR that it was not built.
- Never install on the phone while WoW is open. `tools/nexus.sh versiones` lists the saved APKs and `volver N` installs one.
- Say what was tested in game and what was not. A passing unit test is not a phone test.
- Before you stop, push your branch and update this file.
