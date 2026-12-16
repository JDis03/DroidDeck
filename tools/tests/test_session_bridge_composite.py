import os
import re
import subprocess
import unittest
from pathlib import Path

SESSION = Path(__file__).resolve().parents[1] / "linuxfs/overlay/usr/local/bin/droiddeck-session"
KEYS = ("DD_VKBRIDGE", "DD_VKBRIDGE_COMPOSITE", "gamescope_composite_force", "DD_BRIDGE_COMPOSITE",
        "DROIDDECK_GAMESCOPE_PASSTHROUGH", "DD_GAMESCOPE_PASSTHROUGH_GPU")


def function(name):
    match = re.search(r"^%s\(\) \{\n.*?^\}\n" % name, SESSION.read_text(), re.M | re.S)
    return match.group(0) if match else None


class BridgeCompositeTest(unittest.TestCase):
    def run_fn(self, name, *args, **settings):
        body = function(name)
        self.assertIsNotNone(body, "droiddeck-session lacks %s()" % name)
        env = {k: v for k, v in os.environ.items() if k not in KEYS}
        env.update(settings)
        script = "set -u\n" + body + name + " " + " ".join("'%s'" % a for a in args) + "\n"
        return subprocess.run(["bash", "-c", script], env=env, capture_output=True, text=True, check=True).stdout.strip()

    def mode(self, mode="steam", **settings):
        return self.run_fn("dd_bridge_composite_mode", mode, **settings)

    def test_menus_only_by_default_on_the_bridge(self):
        self.assertEqual(self.mode(DD_VKBRIDGE="1"), "ui")
        self.assertEqual(self.mode(DD_VKBRIDGE="1", DD_VKBRIDGE_COMPOSITE="auto"), "ui")

    def test_the_apps_choice(self):
        self.assertEqual(self.mode(DD_VKBRIDGE="1", DD_VKBRIDGE_COMPOSITE="always"), "always")
        self.assertEqual(self.mode(DD_VKBRIDGE="1", DD_VKBRIDGE_COMPOSITE="off"), "off")

    def test_off_without_the_bridge_outside_steam_or_with_gamescopes_own_setting(self):
        self.assertEqual(self.mode(), "off")
        self.assertEqual(self.mode(DD_VKBRIDGE="0", DD_VKBRIDGE_COMPOSITE="always"), "off")
        self.assertEqual(self.mode("desktop", DD_VKBRIDGE="1"), "off")
        self.assertEqual(self.mode(DD_VKBRIDGE="1", gamescope_composite_force="0"), "off")

    def test_composited_for_steams_menus_and_nothing_in_front_not_for_games(self):
        for app in ("769", "", "none", "0"):
            self.assertEqual(self.run_fn("dd_bridge_composite_for", app), "1", app)
        for app in ("1245620", "570", "2147483649"):
            self.assertEqual(self.run_fn("dd_bridge_composite_for", app), "0", app)

    def test_the_steam_block_uses_it(self):
        text = SESSION.read_text()
        self.assertIn('dd_composite=$(dd_bridge_composite_mode "$mode")', text)
        self.assertIn("export gamescope_composite_force=1 DD_BRIDGE_COMPOSITE=ui", text)
        self.assertIn('dd_xprop_set_all GAMESCOPE_COMPOSITE_FORCE "$want"', text)
        self.assertNotIn('[ "${DD_VKBRIDGE:-0}" = 1 ] && [ -z "${gamescope_composite_force:-}" ]; then\n    export gamescope_composite_force=1', text)

    def passthrough(self, composite, **settings):
        return self.run_fn("dd_gamescope_passthrough", composite, **settings)

    def test_single_layer_passthrough_only_when_asked_and_menus_only(self):
        # off unless DROIDDECK_GAMESCOPE_PASSTHROUGH=1
        self.assertEqual(self.passthrough("ui"), "0")
        self.assertEqual(self.passthrough("ui", DROIDDECK_GAMESCOPE_PASSTHROUGH="0"), "0")
        # on where the bridge's menus are composited
        self.assertEqual(self.passthrough("ui", DROIDDECK_GAMESCOPE_PASSTHROUGH="1"), "1")
        # "always" (the player's choice) and nothing forced stay as they are
        self.assertEqual(self.passthrough("always", DROIDDECK_GAMESCOPE_PASSTHROUGH="1"), "0")
        self.assertEqual(self.passthrough("off", DROIDDECK_GAMESCOPE_PASSTHROUGH="1"), "0")
        # a GPU the app rules out (Mali-G76: the menu flicker the composite rule came from)
        self.assertEqual(self.passthrough("ui", DROIDDECK_GAMESCOPE_PASSTHROUGH="1", DD_GAMESCOPE_PASSTHROUGH_GPU="0"), "0")

    def test_the_steam_block_sets_gamescopes_switch(self):
        text = SESSION.read_text()
        self.assertIn('if [ "$(dd_gamescope_passthrough "$dd_composite")" = 1 ]; then', text)
        self.assertIn("export gamescope_composite_force_single_passthrough=1", text)


if __name__ == "__main__":
    unittest.main()
