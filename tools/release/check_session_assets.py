from pathlib import Path
import importlib.util
import re
import shutil
import sys
from zipfile import ZipFile


OVERLAY = Path(__file__).resolve().parents[1] / 'linuxfs/overlay'
SESSION_FILES = OVERLAY.parents[2] / 'app/src/main/java/com/droiddeck/launcher/session/SessionFiles.kt'

# MaliBridge game payloads shipped in assets/linuxfs (named one by one, never globbed, so a lost file is an error):
# RE5's FEX build (droiddeck-game-env re5_fex_swap, FIXES ledger 362), RE5's movie playback files (re5_movie_swap,
# ledger 378), and MaliBridge's FFmpeg n7.1.1 libraries for proton-cachyos 10 with their LGPL notice (mb_ffmpeg_patch,
# ledger 509).
MALIBRIDGE_PAYLOAD = [
    'usr/local/lib/droiddeck-fex/re5/libwow64fex.dll',
    'usr/local/lib/droiddeck-fex/re5/winedmo.dll',
    'usr/local/lib/droiddeck-fex/re5/winedmo.so',
    'usr/local/lib/mb-ffmpeg/libavcodec.so.61.19.101',
    'usr/local/lib/mb-ffmpeg/libavfilter.so.10.4.100',
    'usr/local/lib/mb-ffmpeg/libavformat.so.61.7.100',
    'usr/local/lib/mb-ffmpeg/libavutil.so.59.39.100',
    'usr/local/lib/mb-ffmpeg/libswresample.so.5.3.100',
    'usr/local/share/licenses/mb-ffmpeg/NOTICE',
    # MaliBridge's DXVK state-cache seed for Overwatch (hashes + pipeline state, no game code)
    'usr/local/share/malibridge/mbsc/2357570.mbsc',
]


def payload_for(overlay, payload=None):
    # The real overlay ships MALIBRIDGE_PAYLOAD; a test overlay names its own list (none by default).
    return list(payload) if payload is not None else (MALIBRIDGE_PAYLOAD if overlay == OVERLAY else [])


def missing_payload(overlay=OVERLAY, payload=None):
    return ['MaliBridge payload missing from the tree: ' + name for name in payload_for(overlay, payload)
            if not (overlay / name).is_file()]


def check_extraction(overlay, source):
    # Extracted into usr/local/bin under any name, or (droiddeck-steam-taskset, which PATH puts in
    # front of Steam's own taskset only for the client) into usr/local/libexec/droiddeck-steam.
    deployed = set(re.findall(
        r'"(usr/local/bin/droiddeck-[^"]+)"\s+to\s+"usr/local/(?:bin|libexec/droiddeck-steam)/[^"/]+"', source))
    return ['not extracted at session start: ' + path.relative_to(overlay).as_posix()
            for path in sorted((overlay / 'usr/local/bin').glob('droiddeck-*'))
            if path.relative_to(overlay).as_posix() not in deployed]


def source_assets(overlay=OVERLAY, payload=None):
    sources = list((overlay / 'usr/local/bin').glob('droiddeck-*'))
    sources += [path for path in [overlay / 'usr/local/bin/steam-compatibility'] if path.is_file()]
    sources += [path for path in (overlay / 'usr/bin').rglob('*') if path.is_file()]
    sources += [overlay / name for name in payload_for(overlay, payload) if (overlay / name).is_file()]
    result = {source: 'assets/linuxfs/' + source.relative_to(overlay).as_posix() for source in sources}
    if overlay == OVERLAY:
        desktop = overlay.parent / 'desktop'
        for name in ['droiddeck-desktop', 'droiddeck-gpu', 'droiddeck-desktop-gpu', 'droiddeck-device-info',
                     'kwin_wayland_wrapper']:
            result[desktop / name] = 'assets/linuxfs/usr/local/bin/' + name
        result[desktop / 'firefox-droiddeck.js'] = 'assets/linuxfs/usr/lib/firefox/defaults/pref/droiddeck.js'
        result[desktop / 'droiddeck-clipboard.desktop'] = 'assets/linuxfs/etc/xdg/autostart/droiddeck-clipboard.desktop'
        result[desktop / 'droiddeck-return-gaming.desktop'] = 'assets/linuxfs/usr/share/applications/droiddeck-return-gaming.desktop'
        result[desktop / 'fastfetch.jsonc'] = 'assets/linuxfs/etc/xdg/fastfetch/config.jsonc'
        result[overlay.parent.parent / 'mangoapp/mangoapp'] = 'assets/linuxfs/usr/local/bin/mangoapp'
    return result


def stage(target=OVERLAY.parents[2] / 'app/src/main', overlay=OVERLAY, payload=None):
    if missing_payload(overlay, payload):
        sys.exit('\n'.join(missing_payload(overlay, payload)))
    for source, asset in source_assets(overlay, payload).items():
        path = target / asset
        if not path.is_file() or path.read_bytes() != source.read_bytes():
            path.parent.mkdir(parents=True, exist_ok=True)
            shutil.copyfile(source, path)


def check(apk, overlay=OVERLAY, payload=None):
    errors = check_extraction(overlay, SESSION_FILES.read_text()) if overlay == OVERLAY else []
    errors += missing_payload(overlay, payload)
    with ZipFile(apk) as package:
        names = set(package.namelist())
    errors += ['MaliBridge payload missing from the APK: assets/linuxfs/' + name for name in payload_for(overlay, payload)
               if 'assets/linuxfs/' + name not in names]
    with ZipFile(apk) as package:
        for source, asset in source_assets(overlay, payload).items():
            try:
                content = package.read(asset)
            except KeyError:
                errors.append('missing ' + asset)
                continue
            if content != source.read_bytes():
                errors.append('stale ' + asset)
        if overlay == OVERLAY:
            spec = importlib.util.spec_from_file_location('powervr_fetch',
                    OVERLAY.parents[1] / 'powervr/fetch.py')
            runtime = importlib.util.module_from_spec(spec)
            spec.loader.exec_module(runtime)
            try:
                bundle = OVERLAY.parents[2] / 'app/src/main/assets/hybris'
                runtime.verify_archive((bundle / 'runtime.tzst').read_bytes(),
                                       (bundle / 'version.txt').read_text('ascii'))
            except (ValueError, OSError) as error:
                errors.append('invalid PowerVR runtime: ' + str(error))
    return errors


if __name__ == '__main__':
    if sys.argv[1:] == ['--stage']:
        stage()
        sys.exit()
    errors = check(sys.argv[1])
    if errors:
        sys.exit('\n'.join(errors))
    print('APK session helpers match source')
