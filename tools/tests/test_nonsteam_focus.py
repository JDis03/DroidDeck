from importlib.machinery import SourceFileLoader
from importlib.util import module_from_spec, spec_from_loader
from pathlib import Path
import unittest

HELPER = Path(__file__).resolve().parents[1] / 'linuxfs/overlay/usr/local/bin/droiddeck-nonsteam-focus'


def load():
    loader = SourceFileLoader('droiddeck_nonsteam_focus', str(HELPER))
    module = module_from_spec(spec_from_loader(loader.name, loader))
    loader.exec_module(module)
    return module


def win(wid, width, height, comm='diva.exe', cls='diva.exe', tag=0, viewable=True, override=False):
    return dict(id=wid, w=width, h=height, comm=comm, cls=cls, tag=tag, viewable=viewable, override=override)


# The window list of the Project DIVA report: the console on top of the game's three zink windows.
CONSOLE = win(0x2400030, 673, 400, comm='conhost.exe', cls='ConsoleWindowClass')
DESKTOP = win(0xc00004, 1564, 720, comm='explorer.exe', cls='explorer.exe')
GAME_A = win(0x2400020, 1564, 720)
GAME_B = win(0x2400027, 1564, 720)
TINY = win(0x240001b, 1, 1)
DIVA = [CONSOLE, GAME_B, GAME_A, TINY, DESKTOP]  # top of the stack first


class NonSteamFocusTest(unittest.TestCase):
    def setUp(self):
        self.m = load()

    def test_the_games_windows_are_tagged_and_the_console_is_not(self):
        tag, untag = self.m.choose(DIVA)
        self.assertEqual({0x2400020, 0x2400027}, set(tag))
        self.assertEqual([], untag)

    def test_the_console_is_found_by_its_window_class_alone(self):
        console = win(0x2400030, 673, 400, comm='wine64-preloader', cls='ConsoleWindowClass')
        tag, _ = self.m.choose([console, GAME_A])
        self.assertEqual([0x2400020], tag)

    def test_a_console_is_never_tagged_not_even_alone(self):
        tag, _ = self.m.choose([CONSOLE])
        self.assertEqual([], tag)

    def test_a_game_in_a_wine_desktop_keeps_the_desktop_window(self):
        tag, _ = self.m.choose([CONSOLE, DESKTOP])
        self.assertEqual([0xc00004], tag)

    def test_steam_games_are_untouched(self):
        steam = win(0x2400020, 1564, 720, tag=3690820870 & 0xffffffff)
        for windows in ([CONSOLE, steam], [steam, CONSOLE, GAME_B]):
            self.assertEqual(([], []), self.m.choose(windows))

    def test_our_own_tag_is_moved_when_the_console_wears_it(self):
        old = win(0x2400030, 673, 400, comm='conhost.exe', cls='ConsoleWindowClass', tag=self.m.OUR_ID)
        tag, untag = self.m.choose([old, GAME_A])
        self.assertEqual([0x2400020], tag)
        self.assertEqual([0x2400030], untag)

    def test_nothing_changes_when_the_tags_are_right(self):
        a = dict(GAME_A, tag=self.m.OUR_ID)
        self.assertEqual(([], []), self.m.choose([CONSOLE, a]))

    def test_unmapped_windows_are_ignored(self):
        hidden = win(0x2400099, 1564, 720, viewable=False)
        tag, _ = self.m.choose([hidden, CONSOLE, GAME_A])
        self.assertEqual([0x2400020], tag)


class OwnedDialogTest(unittest.TestCase):
    """The Forever Plus launcher's install question (317x154 over 1280x720) was hidden and could not be answered."""

    def setUp(self):
        self.m = load()
        self.main = win(0x2400001, 1280, 720, comm='ForeverPlus-Mal', cls='steam_app_0', tag=self.m.OUR_ID)
        self.dialog = dict(win(0x2400004, 317, 154, comm='ForeverPlus-Mal', cls='steam_app_0'), owner=0x2400001)

    def test_a_dialog_the_game_owns_is_tagged_and_not_hidden(self):
        self.assertEqual(([0x2400004], [], [], []), self.m.plan([self.dialog, self.main], set()))

    def test_a_dialog_that_was_hidden_comes_back(self):
        self.assertEqual(([0x2400004], [], [], [0x2400004]), self.m.plan([self.dialog, self.main], {0x2400004}))

    def test_a_dialog_of_the_dialog_counts_too(self):
        second = dict(self.dialog, id=0x2400009, owner=0x2400004)
        self.assertEqual({0x2400004, 0x2400009}, set(self.m.choose([second, self.dialog, self.main])[0]))

    def test_a_small_window_with_another_owner_or_none_stays_hidden(self):
        for owner in (0, 0x1c00001):
            small = dict(self.dialog, owner=owner)
            self.assertEqual(([], [], [0x2400004], []), self.m.plan([small, self.main], set()))

    def test_owned_tool_windows_tiny_windows_and_consoles_stay_hidden(self):
        console = dict(self.dialog, comm='conhost.exe', cls='ConsoleWindowClass')
        for other in (dict(self.dialog, exstyle=0x80), dict(self.dialog, exstyle=0x08000000), dict(self.dialog, w=40, h=20), console):
            self.assertEqual(([], [], [0x2400004], []), self.m.plan([other, self.main], set()))


def focus_after(m, steps):
    """gamescope 3.16.29 in non-Steam mode (steamcompmgr.cpp 5798/6029, 4122-4172, 4557): a mapped window gets its own
    window id as app id (again at every map), STEAM_GAME changes it, opacity 0 takes it out of the candidates; the
    candidate with an app id and the newest map wins. `steps` = ('map', id, w, h, comm, cls) or ('poll',). The
    helper runs on its 1 s poll between the events."""
    wins, seq, hidden = {}, 0, set()

    def poll():
        listing = [dict(id=i, w=v['w'], h=v['h'], comm=v['comm'], cls=v['cls'], tag=v['tag'], viewable=True, override=False)
                   for i, v in sorted(wins.items(), key=lambda kv: -kv[1]['seq'])]
        if hasattr(m, 'plan'):
            tag, untag, hide, unhide = m.plan(listing, hidden)
        else:
            (tag, untag), hide, unhide = m.choose(listing), [], []
        for i in untag:
            wins[i]['tag'] = 0
            wins[i]['app'] = 0  # the property is gone: PropertyNotify sets appID 0
        for i in tag:
            wins[i]['tag'] = wins[i]['app'] = m.OUR_ID
        hidden.update(hide)
        hidden.difference_update(unhide)
    for step in steps:
        if step[0] == 'poll':
            poll()
            continue
        _, wid, width, height, comm, cls = step
        seq += 1
        old = wins.get(wid, {})
        wins[wid] = dict(w=width, h=height, comm=comm, cls=cls, seq=seq, tag=old.get('tag', 0), app=wid)  # map: appID = id
        if wins[wid]['tag']:
            wins[wid]['app'] = wins[wid]['tag']  # STEAM_GAME is still set; the map resets it first, the property is read again
    cands = [(v['app'] != 0, v['seq'], i) for i, v in wins.items() if i not in hidden]
    return max(cands)[2] if cands else None


class Gamescope3_16_29Test(unittest.TestCase):
    """A player's sequence (v37z3, POCO X8 Pro): console 673x400 mapped first, then the game window, then the console again."""
    CON = ('conhost.exe', 'ConsoleWindowClass')

    def test_the_console_mapped_again_after_the_game_does_not_win(self):
        m = load()
        steps = [('map', 0x2400001, 673, 400) + self.CON, ('poll',), ('map', 0x2800001, 1564, 720, 'diva.exe', 'diva.exe'), ('poll',),
                 ('map', 0x2400001, 673, 400) + self.CON, ('poll',), ('poll',)]
        self.assertEqual(0x2800001, focus_after(m, steps))

    def test_the_console_alone_may_show_until_the_game_window_exists(self):
        m = load()
        self.assertEqual(0x2400001, focus_after(m, [('map', 0x2400001, 673, 400) + self.CON, ('poll',)]))

    def test_the_console_comes_back_when_the_game_window_goes(self):
        m = load()
        hidden = {0x2400001}
        con = dict(id=0x2400001, w=673, h=400, comm='conhost.exe', cls='ConsoleWindowClass', tag=0, viewable=True, override=False)
        self.assertEqual(([], [], [], [0x2400001]), m.plan([con], hidden))

    def test_with_a_steam_id_on_a_window_nothing_is_hidden_and_what_we_hid_returns(self):
        m = load()
        steam = win(0x2400020, 1564, 720, tag=3690820870 & 0xffffffff)
        self.assertEqual(([], [], [], []), m.plan([CONSOLE, steam], set()))
        self.assertEqual(([], [], [], [0x2400030]), m.plan([CONSOLE, steam], {0x2400030}))


if __name__ == '__main__':
    unittest.main()


@unittest.skipUnless(__import__('shutil').which('Xvfb') and __import__('shutil').which('xprop'), 'needs Xvfb and xprop')
class NonSteamFocusXvfbTest(unittest.TestCase):
    """The real X side: a console-class window above a game window, tagged and read back on a live X server."""

    def test_the_game_window_gets_the_tag_and_the_console_does_not(self):
        import ctypes, subprocess, time
        display = ':97'
        xvfb = subprocess.Popen(['Xvfb', display, '-screen', '0', '1600x800x24'], stderr=subprocess.DEVNULL)
        try:
            for _ in range(50):
                if subprocess.run(['xprop', '-display', display, '-root'], capture_output=True).returncode == 0:
                    break
                time.sleep(0.1)
            x = ctypes.CDLL('libX11.so.6')
            x.XOpenDisplay.restype = ctypes.c_void_p
            x.XOpenDisplay.argtypes = [ctypes.c_char_p]
            x.XDefaultRootWindow.restype = ctypes.c_ulong
            x.XDefaultRootWindow.argtypes = [ctypes.c_void_p]
            x.XCreateSimpleWindow.restype = ctypes.c_ulong
            x.XCreateSimpleWindow.argtypes = [ctypes.c_void_p, ctypes.c_ulong] + [ctypes.c_int] * 2 + [ctypes.c_uint] * 3 + [ctypes.c_ulong] * 2
            x.XMapWindow.argtypes = [ctypes.c_void_p, ctypes.c_ulong]
            x.XStoreName.argtypes = [ctypes.c_void_p, ctypes.c_ulong, ctypes.c_char_p]
            x.XSetClassHint.argtypes = [ctypes.c_void_p, ctypes.c_ulong, ctypes.c_void_p]
            x.XSync.argtypes = [ctypes.c_void_p, ctypes.c_int]
            d = x.XOpenDisplay(display.encode())
            root = x.XDefaultRootWindow(d)
            m = load()

            def make(width, height, res_class):
                w = x.XCreateSimpleWindow(d, root, 0, 0, width, height, 0, 0, 0)
                hint = m.XClassHint(ctypes.cast(ctypes.c_char_p(b'diva.exe'), ctypes.c_void_p), ctypes.cast(ctypes.c_char_p(res_class), ctypes.c_void_p))
                x.XSetClassHint(d, w, ctypes.byref(hint))
                x.XMapWindow(d, w)
                return w
            game = make(1564, 720, b'diva.exe')
            console = make(673, 400, b'ConsoleWindowClass')
            x.XSync(d, 0)
            server = m.Server(display)
            tag, untag = m.choose(server.windows())
            self.assertEqual([game], tag)
            for wid in tag:
                server.tag(wid, True)
            out = lambda w: subprocess.run(['xprop', '-display', display, '-id', hex(w), 'STEAM_GAME'], capture_output=True, text=True).stdout
            self.assertIn(str(m.OUR_ID), out(game))
            self.assertNotIn(str(m.OUR_ID), out(console))
            self.assertEqual(([], []), m.choose(server.windows()))
            server.close()
        finally:
            xvfb.terminate()
            xvfb.wait()


class ApplyOrderTest(unittest.TestCase):
    """Our gamescope (p19) re-picks focus when STEAM_GAME changes but NOT when _NET_WM_WINDOW_OPACITY changes (no #3031):
    the windows must be hidden BEFORE the game window's tag is written, and a hide on its own must re-write the tag,
    or the pick can run while the console is still a candidate and nothing triggers another."""

    class Rec:
        def __init__(self):
            self.calls = []

        def tag(self, wid, on):
            self.calls.append(("tag", wid, on))

        def hide(self, wid, on):
            self.calls.append(("hide", wid, on))

    def test_hides_land_before_the_tag(self):
        r = self.Rec()
        load().apply(r, tag=[0x2800001], untag=[], hide=[0x2400001], unhide=[], tagged=[])
        self.assertEqual([("hide", 0x2400001, True), ("tag", 0x2800001, True)], r.calls)

    def test_a_hide_alone_re_writes_the_game_tag(self):
        r = self.Rec()
        load().apply(r, tag=[], untag=[], hide=[0x2400001], unhide=[], tagged=[0x2800001])
        self.assertEqual([("hide", 0x2400001, True), ("tag", 0x2800001, False), ("tag", 0x2800001, True)], r.calls)
