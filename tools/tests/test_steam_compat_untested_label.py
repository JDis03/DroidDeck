"""Steam's own Compatibility menu: a Proton build MaliBridge did not test is not called '(Compatible)'.

The guest gives every tool it adopts the app's label (steam-compatibility display_name). The app's Proton list already says
'Not tested with MaliBridge' for a DroidDeck-Proton build outside the validated list and for an imported build; the names the
guest writes into compatibilitytool.vdf (what Steam's menu shows) now say the same, from the app's own string."""
import os
from pathlib import Path
import runpy
import tempfile
import unittest
from unittest import mock

BIN = Path(__file__).resolve().parents[1] / "linuxfs/overlay/usr/local/bin"
COMPAT = runpy.run_path(str(BIN / "steam-compatibility"))
G = COMPAT["display_name"].__globals__
UNTESTED = "Not tested with MaliBridge"


class UntestedLabelTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.home = Path(self.tmp.name)
        (self.home / "label").write_text("Compatible\n")
        (self.home / "untested").write_text(UNTESTED + "\n")
        self.validated = self.home / "proton-validated"
        self.validated.write_text("DroidDeck-Proton-11-11.10\nDroidDeck-Proton-11-11.11\n")
        self.imported = self.home / "proton-imported"
        for key, value in (("LABEL_FILE", self.home / "label"), ("UNTESTED_LABEL_FILE", self.home / "untested"),
                           ("IMPORTED_FILE", self.imported)):
            self.addCleanup(G.__setitem__, key, G.get(key))
            G[key] = str(value)
        env = mock.patch.dict(os.environ, {"DD_PROTON_VALIDATED_FILE": str(self.validated)})
        env.start()
        self.addCleanup(env.stop)
        os.environ.pop("DD_PROTON_PIN", None)
        self.tools = self.home / "compatibilitytools.d"

    def build(self, folder, name):
        extra = self.tools / folder
        extra.mkdir(parents=True)
        (extra / "proton").write_text("")
        (extra / "toolmanifest.vdf").write_text('"manifest" { "version" "2" "commandline" "/proton %verb%" }')
        (extra / "compatibilitytool.vdf").write_text(
            '"compatibilitytools" { "compat_tools" { "%s" { "install_path" "." '
            '"display_name" "%s" "from_oslist" "windows" "to_oslist" "linux" } } }' % (name, folder))
        return extra

    def shown(self, extra):
        text = (extra / "compatibilitytool.vdf").read_text()
        return text.split('"display_name" "', 1)[1].split('"', 1)[0]

    def adopt_all(self):
        builds = {
            "old": self.build("DroidDeck-Proton 11-12.8", "DroidDeck-Proton-11-12.8"),
            "v10": self.build("DroidDeck-Proton 11-11.10", "DroidDeck-Proton-11-11.10"),
            "v11": self.build("DroidDeck-Proton 11-11.11", "DroidDeck-Proton-11-11.11"),
            "ge": self.build("GE-Proton11-12-aarch64", "GE-Proton11-12-aarch64"),
            "imp": self.build("my-proton", "my-proton"),
        }
        COMPAT["adopt_extras"](str(self.tools))
        return builds

    def test_an_untested_droiddeck_proton_build_says_so_in_steams_menu(self):
        b = self.adopt_all()
        self.assertEqual(self.shown(b["old"]), "DroidDeck-Proton 11-12.8 (%s)" % UNTESTED)
        self.assertEqual(self.shown(b["v10"]), "DroidDeck-Proton 11-11.10 (Compatible)")
        self.assertEqual(self.shown(b["v11"]), "DroidDeck-Proton 11-11.11 (Compatible)")
        self.assertEqual(self.shown(b["ge"]), "GE-Proton11-12-aarch64 (Compatible)")

    def test_an_imported_build_says_so_too(self):
        self.imported.write_text("my-proton\n")
        b = self.adopt_all()
        self.assertEqual(self.shown(b["imp"]), "my-proton (%s)" % UNTESTED)
        self.imported.unlink()
        COMPAT["adopt_extras"](str(self.tools))
        self.assertEqual(self.shown(b["imp"]), "my-proton (Compatible)")

    def test_the_catalog_names_match_the_menu(self):
        self.imported.write_text("my-proton\n")
        self.adopt_all()
        shown = {t["name"]: t["display"] for t in COMPAT["tool_catalog"](str(self.home), None) if not t["valve"]}
        self.assertEqual(shown["DroidDeck-Proton-11-12.8"], "DroidDeck-Proton 11-12.8 (%s)" % UNTESTED)
        self.assertEqual(shown["DroidDeck-Proton-11-11.11"], "DroidDeck-Proton 11-11.11 (Compatible)")
        self.assertEqual(shown["my-proton"], "my-proton (%s)" % UNTESTED)

    def test_without_the_apps_untested_text_an_untested_build_gets_no_label(self):
        G["UNTESTED_LABEL_FILE"] = str(self.home / "missing")
        b = self.adopt_all()
        self.assertEqual(self.shown(b["old"]), "DroidDeck-Proton 11-12.8")
        self.assertEqual(self.shown(b["v11"]), "DroidDeck-Proton 11-11.11 (Compatible)")

    def test_the_apps_validated_list_decides(self):
        self.validated.write_text("DroidDeck-Proton-11-12.8\n")
        b = self.adopt_all()
        self.assertEqual(self.shown(b["old"]), "DroidDeck-Proton 11-12.8 (Compatible)")
        self.assertEqual(self.shown(b["v11"]), "DroidDeck-Proton 11-11.11 (%s)" % UNTESTED)

    def test_with_the_pin_off_every_droiddeck_proton_build_keeps_the_label(self):
        with mock.patch.dict(os.environ, {"DD_PROTON_PIN": "0"}):
            b = self.adopt_all()
        self.assertEqual(self.shown(b["old"]), "DroidDeck-Proton 11-12.8 (Compatible)")

    def test_the_names_steam_maps_by_stay_the_same(self):
        b = self.adopt_all()
        text = (b["old"] / "compatibilitytool.vdf").read_text()
        self.assertIn('"DroidDeck-Proton-11-12.8"', text)


if __name__ == "__main__":
    unittest.main()
