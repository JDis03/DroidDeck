# HANDOFF: Nexus, for agents without the memory server

Nexus is the owner's DroidDeck fork for playing World of Warcraft (WoW) on an Arm Mali phone. The project's memory
lives in a local server that is not in this repo; this file copies what another agent needs. Read it with `AGENTS.md`.
`progress.md` is the session log, newest first. This repo is public: no keys, addresses, account names or private code here.

## Where things are (2026-12-29)

| What | Branch | State |
| --- | --- | --- |
| Nexus itself (base for all new work) | `claude/project-thread-650wmk` (PR #1), called `nexus-pr1` on the owner's PC | current |
| "WoW touch" on-screen controls | merged (PR #8) | tested in game by the owner on 2026-12-29: works |
| MaliBridge 0.5.7 | PR #7 | the owner has not decided whether it stays |
| DXVK 3.2.1 | PR #6, and PR #1 of JDis03/dxvk | in-game comparison pending; needs a published dxvk release first |
| ForeverTouch updater, `nexus.sh` phone search | PRs #4 and #5 | their commits are already in the base; the owner has not said to close them |
| Publishing Nexus and its updates | `claude/project-thread-3n6k0g` (PR #11) | written, not built; nothing published |
| Older single-screen attempt | PR #2 | do not merge |
| "Touch and hold" choice for the touchpad | `feat/touchpad-hold-right-click` | one commit on an old upstream `main`, not in Nexus |

`main` follows upstream DroidDeck. Do not base Nexus work on it.

The owner's phone runs the base with MaliBridge 0.5.7 and DXVK 3.2.1. That build comes from the local branch
`prueba/controles-wow`, which is never pushed: its MaliBridge commit exists only on the owner's PC. PRs #6 and #7 hold
the public version of those two parts.

The addon is a separate public repo, JDis03/ForeverTouch, with its own `HANDOFF.md`. The Forever Plus launcher is
a closed program: never copy its source or its exe into this repo. Every published APK carries the exe (owner, 2026-12-29).

ForeverTouch's PR #15 publishes its first release, which Nexus's updater and the launcher download from. Merge it only when
the owner says "publica".

## "WoW touch"

Code: `input/WowTouchPreset.kt`; tests: `WowTouchPresetTest.kt` (also renders a preview).

- It is the default on a fresh WoW-only install. On an existing one it is only added to the list.
- The sticks are the game's own analog LS/RS. Keys (WASD, arrows) were tried and made walking bad.
- The buttons send keys: jump = Space, hand = `F`, auto-run = Num Lock, ESC = Escape. ForeverTouch binds `F` to interact
  (in its `main` since 2026-12-29), so players set up nothing.
- Icons are ConsolePort 3.3.20 art (Artistic License 2.0, notice included), referenced by `image` name. Do not add new
  `InputButtonIcons` codes: an older build rejects the whole input library when it reads an unknown one.
- `upgrade()` moves a stored preset to the new version only when the player did not edit it. If you change positions or
  keys again, it must still recognise the versions stored before.
- Physical controller play must stay as it is.

Not checked: native sticks on an account that never had ConsolePort.

## Next, in order

1. The owner's phone test of MaliBridge 0.5.8 (PR #10) against 0.5.7. PRs #9 and #10 are reviewed, with no blockers.
2. Publish Nexus on GitHub Releases, launcher included (the owner's decision). `docs/nexus-release.md` says how, and
   `tools/nexus.sh publicar` prepares the APK. Publishing and tagging are the owner's own steps. The key exists on the owner's PC
   and its public fingerprint is in `keystore/nexus-signer.sha256`. Before the first version: the phone test of item 3, a full
   `publicar` on the owner's PC (item 6) and Google's developer registration. Nexus sends nothing to MaliBridge's author (the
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

   **`tools/nexus.sh publicar` cannot work until this is fixed.** It sets `DROIDDECK_PUBLISHED_PACKS=1`, which downloads the pinned
   proot (`172bb48b`) and DirectAudio (`fd65f0c1`) packs from the 404 repositories, and GitLab does not have those two digests. That
   flag also leaves the packs out of the APK. A normal build carries them in `assets/packs` and `AddonPack.bundled` checks their
   digest, so a Nexus release can carry its own and does not need published ones: drop the flag, and make `check_pack_pins.py`
   accept a proot or DirectAudio pack that is inside the APK with the digest it pins. The rest of a clean `build_local.sh` still has
   to be tried without DroidDeck's CI and release files (the esync bundle is on GitLab with the same tag).
4. First run now installs the Linux runtime by itself on Wi-Fi (`RuntimeAutoUpdate.mayRun`). Not tested on a phone yet.
5. WoW in a window smaller than the session runs at about 1.4 fps (CPU copy). Keep its size equal to the session's.
6. `tools/build_local.sh` takes gamescope from MaliBridge 0.5.7's public APK (`tools/gamescope/unpack.sh`), the same bytes the
   phone runs. The step was tried with the real APK; a full build was not. It also downloads nine packages from Valve's servers
   (`tools/mangoapp`, `tools/pipewire`), not checked from the cloud.

5 can be worked on without the phone. The rest needs the owner.

## Working here

- One feature at a time, on a new branch from `claude/project-thread-650wmk`, with a draft PR against that branch.
  Merge only when the owner says so.
- The owner writes in Spanish and plays in English.
- Tests: `./gradlew -PskipRust=true -PallowStaleRuntime=true :app:testDebugUnitTest --tests '<class>'`. For input changes run
  `com.droiddeck.launcher.input.*` and `*InputSettingsTest*`.
- APKs are built on the owner's PC with `tools/nexus.sh compilar`. A fresh clone lacks the prepared runtime, so leave the
  APK to him and say in the PR that it was not built.
- Never install on the phone while WoW is open. `tools/nexus.sh versiones` lists the saved APKs and `volver N` installs one.
- Say what was tested in game and what was not. A passing unit test is not a phone test.
- Before you stop, push your branch and update this file.
