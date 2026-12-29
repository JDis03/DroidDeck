# HANDOFF: Nexus, for agents without the memory server

Nexus is the owner's DroidDeck fork for playing World of Warcraft (WoW) on an Arm Mali phone. The project's memory
lives in a local server that is not in this repo; this file copies what another agent needs. Read it with `AGENTS.md`.
`progress.md` is the session log, newest first. This repo is public: no keys, addresses, account names or private code here.

## Where things are (2026-12-29)

| What | Branch | State |
| --- | --- | --- |
| Nexus itself (base for all new work) | `claude/project-thread-650wmk` (PR #1), called `nexus-pr1` on the owner's PC | current |
| "WoW touch" on-screen controls | `agy/controles-wow` (PR #8) | on the owner's phone, waiting for his in-game test |
| WoW's settings before its first start from Battle.net | `claude/mando-forever-plus-wpjftg` (PR #9) | not tried on a phone |
| MaliBridge 0.5.7 | PR #7 | the owner has not decided whether it stays |
| MaliBridge 0.5.8 | PR #10, on top of PR #7's commit | APK not built yet, nothing run on a phone; it turns Performance Plus on, and WoW has no Steam id, so it does not turn itself off after a crash |
| DXVK 3.2.1 | PR #6, and PR #1 of JDis03/dxvk | in-game comparison pending; needs a published dxvk release first |
| ForeverTouch updater, `nexus.sh` phone search | PRs #4 and #5 | their commits are already in the base; the owner has not said to close them |
| Older single-screen attempt | PR #2 | do not merge |
| "Touch and hold" choice for the touchpad | `feat/touchpad-hold-right-click` | one commit on an old upstream `main`, not in Nexus |

`main` follows upstream DroidDeck. Do not base Nexus work on it.

The owner's phone runs `agy/controles-wow` with MaliBridge 0.5.7 and DXVK 3.2.1. That build comes from the local branch
`prueba/controles-wow`, which is never pushed: its MaliBridge commit exists only on the owner's PC. PRs #6 and #7 hold
the public version of those two parts.

The addon is a separate public repo, JDis03/ForeverTouch, with its own `HANDOFF.md`. The Forever Plus launcher is
private: never copy its source into this repo.

## "WoW touch"

Code: `input/WowTouchPreset.kt`; tests: `WowTouchPresetTest.kt` (also renders a preview).

- It is the default on a fresh WoW-only install. On an existing one it is only added to the list.
- The sticks are the game's own analog LS/RS. Keys (WASD, arrows) were tried and made walking bad.
- The buttons send keys: jump = Space, hand = `F`, auto-run = Num Lock, ESC = Escape. ForeverTouch binds `F` to interact
  (its PR #22, `claude/tecla-interactuar`), so players set up nothing.
- Icons are ConsolePort 3.3.20 art (Artistic License 2.0, notice included), referenced by `image` name. Do not add new
  `InputButtonIcons` codes: an older build rejects the whole input library when it reads an unknown one.
- `upgrade()` moves a stored preset to the new version only when the player did not edit it. If you change positions or
  keys again, it must still recognise the versions stored before.
- Physical controller play must stay as it is.

The sticks need `GamePadEnable "1"`. Battle.net starts WoW with `WTF/Config.wtf`, which `droiddeck-battlenet` writes
(`wow_settings`, and `new_wow_settings` for a game installed while Battle.net is open). The Forever Plus launcher does
this itself at every start, so Nexus has nothing to do there.

Not checked: the four controls in game, and native sticks on an account that never had ConsolePort.

## Next, in order

1. The owner's test of sticks, hand, auto-run and ESC. When he says it is good, merge `agy/controles-wow` into the base.
2. In-app updates. The updater exists (`update/MaliUpdater.kt`) but is off (`DROIDDECK_APP_UPDATES=0`). Blocked: the owner
   has not said where to publish the APK. A public APK would expose the private launcher inside it.
3. Battle.net ignores the Proton picked in Nexus. Honour it, or pin 11-11.10; 11-12.1 failed to start on the owner's
   phone. Check fresh installs too: `ProtonExtras.VALIDATED_OWN` lists 11-12.1 first. See `choose_tool` and
   `planned_tool` in `tools/linuxfs/overlay/usr/local/bin/droiddeck-proton-run`. Not reproduced on a copy yet.
4. First run: the Linux runtime is not installed by itself, yet the card says "Waiting" for ever
   (`FrontEndActivity.autoUpdateRuntime` returns when nothing is installed).
5. WoW in a window smaller than the session runs at about 1.4 fps (CPU copy). Keep its size equal to the session's.
6. Decide the gamescope pin in `release.env`; until then `tools/build_local.sh` fails.

3, 4 and 5 can be worked on without the phone. The rest needs the owner.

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
