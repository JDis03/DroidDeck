#!/usr/bin/env python3
"""Builds app/src/main/assets/wayland/layouts/<id>.xkb (full keymap, libxkbcommon text v1, the same producer as the
shipped keymap.xkb) and <id>.keys (char TAB evdev TAB level) for every keyboard layout the app offers.
Host tool only (needs libxkbcommon.so.0 + the system xkb data); the outputs are committed, nothing runs on the phone.
level: 0 plain, 1 Shift, 2 AltGr, 3 Shift+AltGr.  Usage: gen_layouts.py <out_dir>"""
import ctypes, os, sys

LAYOUTS = {  # app id -> xkb layout name; "us" is the shipped wayland/keymap.xkb and keeps today's key path, so it is not generated
    "gb": "gb", "fr": "fr", "be": "be", "de": "de", "ch": "ch", "es": "es", "it": "it", "pt": "pt",
    "br": "br", "se": "se", "no": "no", "dk": "dk", "fi": "fi", "pl": "pl", "cz": "cz", "tr": "tr", "ru": "ru",
    "ar": "ara", "jp": "jp",
}
KEY_LSHIFT, KEY_RALT = 42, 100  # evdev
x = ctypes.CDLL("libxkbcommon.so.0")

class Names(ctypes.Structure):
    _fields_ = [(n, ctypes.c_char_p) for n in ("rules", "model", "layout", "variant", "options")]

x.xkb_context_new.restype = ctypes.c_void_p
x.xkb_keymap_new_from_names.restype = ctypes.c_void_p
x.xkb_keymap_new_from_names.argtypes = [ctypes.c_void_p, ctypes.POINTER(Names), ctypes.c_int]
x.xkb_keymap_get_as_string.restype = ctypes.c_void_p
x.xkb_keymap_get_as_string.argtypes = [ctypes.c_void_p, ctypes.c_int]
x.xkb_state_new.restype = ctypes.c_void_p
x.xkb_state_new.argtypes = [ctypes.c_void_p]
x.xkb_state_update_key.argtypes = [ctypes.c_void_p, ctypes.c_uint32, ctypes.c_int]
x.xkb_state_key_get_utf32.restype = ctypes.c_uint32
x.xkb_state_key_get_utf32.argtypes = [ctypes.c_void_p, ctypes.c_uint32]
libc = ctypes.CDLL("libc.so.6")
libc.free.argtypes = [ctypes.c_void_p]

# the typing block: evdev codes of the printable keys (digits row, three letter rows, ISO key, space)
KEYS = list(range(2, 14)) + [41] + list(range(16, 28)) + [43] + list(range(30, 42)) + [86] + list(range(44, 54)) + [57, 124, 89, 115]

def build(ctx, layout):
    n = Names(b"evdev", b"pc105", layout.encode(), None, None)
    km = x.xkb_keymap_new_from_names(ctx, ctypes.byref(n), 0)
    if not km:
        raise SystemExit("libxkbcommon refused layout " + layout)
    s = x.xkb_keymap_get_as_string(km, 1)
    text = ctypes.string_at(s).decode()
    libc.free(s)
    return km, text

def table(km):
    out = {}
    for level, mods in enumerate(([], [KEY_LSHIFT], [KEY_RALT], [KEY_LSHIFT, KEY_RALT])):
        st = x.xkb_state_new(km)
        for m in mods:
            x.xkb_state_update_key(st, m + 8, 1)
        for evdev in KEYS:
            cp = x.xkb_state_key_get_utf32(st, evdev + 8)
            if cp >= 32 and cp != 127 and chr(cp) not in out:
                out[chr(cp)] = (evdev, level)
    return out

def main(out):
    os.makedirs(out, exist_ok=True)
    ctx = x.xkb_context_new(0)
    for ident, name in LAYOUTS.items():
        km, text = build(ctx, name)
        open(os.path.join(out, ident + ".xkb"), "w").write(text)
        with open(os.path.join(out, ident + ".keys"), "w") as f:
            for ch, (evdev, level) in sorted(table(km).items(), key=lambda kv: (kv[1][1], kv[1][0])):
                f.write("%d\t%d\t%d\n" % (ord(ch), evdev, level))
        print(ident, len(text))

if __name__ == "__main__":
    main(sys.argv[1])
