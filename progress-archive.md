## 2026-12-21 08:53 — nexus
**Summary**: Read-only check of whether the Nexus test APK can be shared with a tester; no code changes. The APK carries the private ForeverPlus launcher, so the user must decide.
**Verified**: git status/log on nexus-pr1 (5 local commits unpushed, clean besides untracked images/); unzip -l of app-debug.apk (Dec 19 18:09, 264 MB) shows assets/foreverplus/ForeverPlus-Mali.exe and no WTF/log/account/cache files.
**Completed**: none
---
## 2026-12-21 08:55 — nexus
**Summary**: User dropped the 'launcher APK only for owner devices' rule; recorded decision. Pointed the user to the existing test APK to share.
**Verified**: sha256sum and size of app/build/outputs/apk/debug/app-debug.apk (3eb09c67…, 252M); unzip -l shows the ForeverPlus exe asset and no personal files. No new build.
**Completed**: none