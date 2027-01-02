# Contributing to Nexus

English or Spanish, both are fine. Puedes escribir en español.

## Report a bug

Open an [issue](https://github.com/JDis03/DroidDeck/issues/new/choose) with your phone model, the Nexus version and what you did. Attach
the zip from **Share logs** in Nexus if you can. Look inside first: issues are public.

ForeverTouch (the action ring, bags, chat in the game) has [its own repository](https://github.com/JDis03/ForeverTouch).

## Branches

| Branch | What it is |
| --- | --- |
| `nexus` | Nexus. Start here, and send pull requests here |
| `main` | DroidDeck as it was when Nexus last took it. Nothing is merged here |

One change per branch and pull request. Say what you tested, and on which phone: a passing unit test is not a phone test.

## Change something and test it

You need Java 17, the Android SDK with NDK 27.3.13750724, and Python 3.

```bash
git clone --recurse-submodules https://github.com/JDis03/DroidDeck.git nexus
cd nexus
# Kotlin tests: run the ones that cover your change
./gradlew -PskipRust=true -PallowStaleRuntime=true :app:testDebugUnitTest --tests '*WowTouchPresetTest'
# scripts
python3 -m unittest tools/tests/test_proton_run_tool.py
```

## Build an APK

Linux only, with Docker, Go, Rust, `zstd` and the GitHub CLI as well.

```bash
tools/build_local.sh        # once: prepares the Linux side; slow
tools/nexus.sh compilar     # after that: only the app
tools/nexus.sh instalar     # builds, installs on the phone connected by adb, and opens it
```

Your APK has the test key, so Android refuses it over a published Nexus. It also lacks the WoW Forever+ launcher, which is a closed
program: that card does nothing, and Battle.net works.

## Where things are

| Part | Place |
| --- | --- |
| On-screen controls for WoW | `app/src/main/java/com/droiddeck/launcher/input/WowTouchPreset.kt` |
| How Battle.net and WoW start | `tools/linuxfs/overlay/usr/local/bin/droiddeck-battlenet`, `droiddeck-proton-run` |
| Which Proton a new phone gets | `app/src/main/java/com/droiddeck/launcher/session/ProtonExtras.kt` |
| GPU bridge | `third_party/MaliBridge` (report its own bugs [upstream](https://github.com/ASEbrahim/MaliBridge)) |
| What is pending | [HANDOFF.md](HANDOFF.md) |
| How a version is published | [docs/nexus-release.md](docs/nexus-release.md) |

## Rules

- Nexus is GPL-3.0, and so is what you send. Only send code and art you may share, and say where it comes from.
- No game files, accounts, keys or logs with personal data in the repository.
- Nothing that automates play. Blizzard forbids it and it can cost players their accounts.
