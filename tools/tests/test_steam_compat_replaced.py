"""pick508: the app says so when it replaces a Proton the player picked (ledger 508). One record per change in
replaced.json, one compat-notice of kind "replaced", one session.log line; an arm64 tool that is only missing from the
catalog is adopted, not replaced."""
import contextlib
import io
import json
import os
from pathlib import Path
import runpy
import tempfile
import unittest
from unittest import mock

from test_steam_compat_respect import Fixture, C, TOOL, EXT, MAD_MAX

BIN = Path(__file__).resolve().parents[1] / "linuxfs/overlay/usr/local/bin"
X86_ELF = b"\x7fELF\x02\x01\x01" + b"\x00" * 9 + b"\x03\x00\x3e\x00" + b"\x00" * 40
ARM_ELF = b"\x7fELF\x02\x01\x01" + b"\x00" * 9 + b"\x03\x00\xb7\x00" + b"\x00" * 40


class Replaced(Fixture):
    def setUp(self):
        super().setUp()
        self.launch = Path(self.tmp.name) / "launch"
        self.launch.mkdir()
        patcher = mock.patch.dict(os.environ, {"DD_LAUNCH_DIR": str(self.launch)})
        patcher.start()
        self.addCleanup(patcher.stop)
        self.write_state(default=TOOL, auto={}, tools=self.catalog, own_proton=True, own_builds=[EXT])

    def records(self):
        path = self.state / "replaced.json"
        return json.loads(path.read_text())["games"] if path.exists() else {}

    def notice(self):
        path = self.launch / "compat-notice"
        return json.loads(path.read_text()) if path.exists() else None

    def tool_dir(self, name, arch=None, manifest=True):
        folder = self.steam / "compatibilitytools.d" / name
        (folder / "files/bin").mkdir(parents=True)
        (folder / "proton").write_text("#!/usr/bin/env python3\n")
        if manifest:
            (folder / "toolmanifest.vdf").write_text('"manifest" { "commandline" "/proton %verb%" }')
        if arch == "x86":
            (folder / "files/bin/wine64").write_bytes(X86_ELF)
        elif arch == "arm64":
            (folder / "files/lib/wine/aarch64-windows").mkdir(parents=True)
            (folder / "files/bin/wine64").write_bytes(ARM_ELF)
        return folder


class ReplacedNoticeTest(Replaced):
    def test_x86_valve_proton_pick_is_replaced_with_a_replaced_record(self):
        self.write_config({"0": TOOL, MAD_MAX: "proton_10"})
        _, out = self.start()
        self.assertEqual(self.mapping()[MAD_MAX], EXT)
        entry = self.records()[MAD_MAX]["proton"]
        self.assertEqual((entry["pick"], entry["to"], entry["reason"]), ("proton_10", EXT, "x86"))
        note = self.notice()
        self.assertEqual((note["kind"], note["app"], note["from"], note["to"], note["reason"]),
                         ("replaced", MAD_MAX, "proton_10", EXT, "x86"))
        self.assertIn("app %s" % MAD_MAX, out)
        self.assertIn("your pick proton_10 (x86) cannot run on this device", out)

    def test_replaced_notice_is_written_once_per_pick(self):
        self.write_config({"0": TOOL, MAD_MAX: "proton_10"})
        _, first = self.start()
        (self.launch / "compat-notice").unlink()
        _, second = self.start()
        self.assertIsNone(self.notice())
        self.assertNotIn("your pick", second)
        self.write_config({"0": TOOL, MAD_MAX: "proton_9"})
        _, third = self.start()
        self.assertEqual(self.notice()["from"], "proton_9")
        self.assertIn("your pick proton_9", third)
        self.assertIn("your pick proton_10", first)

    def test_a_pick_given_again_after_the_replacement_is_told_again(self):
        self.write_config({"0": TOOL, MAD_MAX: "proton_10"})
        self.start()
        (self.launch / "compat-notice").unlink()
        self.write_config({"0": TOOL, MAD_MAX: TOOL})
        self.start()
        self.assertNotIn(MAD_MAX, self.records())
        self.write_config({"0": TOOL, MAD_MAX: "proton_10"})
        self.start()
        self.assertEqual(self.notice()["from"], "proton_10")

    def test_titles_that_follow_the_default_are_not_noticed(self):
        self.write_state(default=TOOL, auto={MAD_MAX: TOOL}, tools=self.catalog, own_proton=True, own_builds=[EXT])
        self.write_config({"0": TOOL, MAD_MAX: TOOL})
        self.start()
        self.assertEqual(self.records(), {})
        self.assertIsNone(self.notice())

    def test_arch_check_marks_a_tool_without_bin_arm64_unrunnable(self):
        x86 = self.tool_dir("Some-x86", "x86")
        arm = self.tool_dir("Some-arm", "arm64")
        bare = self.tool_dir("Some-bare")
        self.assertEqual(C["tool_runnable"](str(x86)), (False, "x86"))
        self.assertEqual(C["tool_runnable"](str(arm)), (True, None))
        self.assertEqual(C["tool_runnable"](str(bare)), (True, None))

    def test_adoptable_arm64_tool_not_in_catalog_is_adopted_not_replaced(self):
        self.tool_dir("proton-arm-test", "arm64", manifest=False)
        self.write_config({"0": TOOL, MAD_MAX: "proton-arm-test"})
        self.start()
        self.assertEqual(self.mapping()[MAD_MAX], "proton-arm-test")
        self.assertEqual(self.records(), {})
        self.assertTrue((self.steam / "compatibilitytools.d/proton-arm-test" / C["EXTRA_WRAPPER"]).is_file())

    def test_x86_named_differently_than_proton_is_also_caught(self):
        self.tool_dir("GE-Legacy-x86", "x86")
        self.write_config({"0": TOOL, MAD_MAX: "GE-Legacy-x86"})
        self.start()
        self.assertEqual(self.mapping()[MAD_MAX], EXT)
        entry = self.records()[MAD_MAX]["proton"]
        self.assertEqual((entry["pick"], entry["reason"]), ("GE-Legacy-x86", "x86"))

    def test_x86_tool_is_never_adopted(self):
        self.tool_dir("proton-x86-only", "x86")
        self.assertEqual(C["adopt_extras"](str(self.steam / "compatibilitytools.d")).get("proton-x86-only"), None)

    def test_pick_forgotten_line_names_the_replacement(self):
        self.write_config({"0": TOOL, MAD_MAX: "proton_10"})
        self.write_state(default=TOOL, auto={}, tools=self.catalog, own_proton=True, own_builds=[EXT],
                         chosen={MAD_MAX: {"name": "proton_10", "at": C["now_ms"]() - 60000}})
        self.start()
        to = self.mapping()[MAD_MAX]
        self.write_config({"0": TOOL, MAD_MAX: to})
        _, out = self.start()
        self.assertIn("forgot your pick proton_10", out)
        self.assertIn("replaced by %s" % to, out)

    def test_a_removed_tool_is_told_as_removed(self):
        gone = "DroidDeck-Proton-11-10.1"
        tools = self.catalog + [{"name": gone, "display": "x", "dir": "DroidDeck-Proton 11-10.1", "valve": False}]
        self.write_state(default=TOOL, auto={}, tools=tools, own_proton=True, own_builds=[EXT, gone])
        self.write_config({"0": TOOL, MAD_MAX: gone})
        self.start()
        entry = self.records()[MAD_MAX]["proton"]
        self.assertEqual((entry["pick"], entry["reason"]), (gone, "removed"))

    def unvalidated_setup(self, version="11-14.8"):
        newer = self.steam / ("compatibilitytools.d/DroidDeck-Proton " + version)
        newer.mkdir(parents=True)
        (newer / "toolmanifest.vdf").write_text('"manifest" { "commandline" "/proton %verb%" }')
        (newer / "compatibilitytool.vdf").write_text(C["EXTRA_COMPAT_TOOL_VDF"] % ("DroidDeck-Proton-" + version, "DroidDeck-Proton " + version))
        (newer / C["EXTRA_WRAPPER"]).write_text("#!/bin/sh\n")
        catalog = C["tool_catalog"](str(self.steam))
        self.catalog, self.names = catalog, [t["name"] for t in catalog]
        return catalog

    def test_an_unrecorded_pick_of_an_unvalidated_build_is_kept_without_a_notice(self):
        # no unvalidated build is moved back on a missing record any more, 11-14.8 included (device runs showed no
        # harm on Mali or PowerVR; its first start only compiles shaders once)
        for version in ("11-13.2", "11-14.8", "11-14.8b"):
            self.setUp()
            catalog = self.unvalidated_setup(version)
            self.write_state(default=EXT, auto={}, tools=catalog, own_proton=True, own_builds=[EXT])
            self.write_config({"0": EXT, MAD_MAX: "DroidDeck-Proton-" + version})
            with mock.patch.dict(os.environ, {"DD_PROTON_VALIDATED_FILE": str(self.steam / "no-such-file")}):
                _, out = self.start()
            self.assertEqual(self.mapping()[MAD_MAX], "DroidDeck-Proton-" + version, version)
            self.assertNotIn("moved back", out, version)
            self.assertEqual(self.records(), {}, version)
            self.assertIsNone(self.notice(), version)

    def test_a_move_the_app_made_itself_off_an_unvalidated_build_is_still_made_and_told(self):
        catalog = self.unvalidated_setup()
        self.write_state(default=EXT, auto={}, tools=catalog, own_proton=True, own_builds=[EXT],
                         new_title_tools={MAD_MAX: "DroidDeck-Proton-11-14.8"})
        self.write_config({"0": EXT, MAD_MAX: "DroidDeck-Proton-11-14.8"})
        with mock.patch.dict(os.environ, {"DD_PROTON_VALIDATED_FILE": str(self.steam / "no-such-file")}):
            self.start()
        self.assertEqual(self.mapping()[MAD_MAX], EXT)
        entry = self.records()[MAD_MAX]["proton"]
        self.assertEqual((entry["pick"], entry["to"], entry["reason"]), ("DroidDeck-Proton-11-14.8", EXT, "unvalidated"))

    def test_the_notice_names_the_tool_used_and_why_the_pick_cannot_run(self):
        self.write_config({"0": TOOL, MAD_MAX: "proton_10"})
        _, out = self.start()
        self.assertIn("it runs on %s instead" % EXT, out)
        self.assertIn("no ARM64 build", out)

    def test_a_proton_cachyos_pick_on_a_gpu_without_pipeline_library_is_warned_not_moved(self):
        # warn only. The app writes gpu-caps.json next to the state.
        cachy = "proton-cachyos-10.0-arm64"
        self.tool_dir(cachy, "arm64")
        (self.state / "gpu-caps.json").write_text(json.dumps({"pipeline_library": False}))
        self.write_config({"0": TOOL, MAD_MAX: cachy})
        self.start()
        self.assertEqual(self.mapping()[MAD_MAX], cachy)
        entry = self.records()[MAD_MAX]["proton"]
        self.assertEqual((entry["pick"], entry["to"], entry["reason"]), (cachy, cachy, "pipeline_library"))
        self.assertEqual(self.notice()["reason"], "pipeline_library")

    def test_a_proton_cachyos_pick_is_not_warned_where_the_gpu_has_pipeline_library(self):
        cachy = "proton-cachyos-10.0-arm64"
        self.tool_dir(cachy, "arm64")
        (self.state / "gpu-caps.json").write_text(json.dumps({"pipeline_library": True}))
        self.write_config({"0": TOOL, MAD_MAX: cachy})
        self.start()
        self.assertEqual(self.records(), {})

    def test_a_game_pick_that_is_not_installed_is_told(self):
        (self.state / "games.json").write_text(json.dumps({"version": 1, "games": {MAD_MAX: {"valve": False, "dir": "Gone Tool"}}}))
        self.write_config({"0": TOOL, MAD_MAX: TOOL})
        self.start()
        entry = self.records()[MAD_MAX]["proton"]
        self.assertEqual((entry["pick"], entry["reason"]), ("Gone Tool", "not_installed"))

    def test_the_x64_repoint_names_each_replaced_app(self):
        root = Path(self.tmp.name) / "x64"
        (root / "config").mkdir(parents=True)
        (root / "config/config.vdf").write_text(
            '"InstallConfigStore" { "Software" { "Valve" { "Steam" { "CompatToolMapping" { '
            '"0" { "name" "proton_9" } "550" { "name" "proton_9" } } } } } }')
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            moved = C["x64_repoint"](str(root), "GE-Proton11-7-a64")
        self.assertEqual(moved, ["550"])
        self.assertIn("550", out.getvalue().split("point at")[0] + out.getvalue())
        self.assertEqual(self.records()["550"]["proton"]["pick"], "proton_9")
        self.assertEqual(self.records()["550"]["proton"]["reason"], "x86")


class FeatureLevelNoticeTest(unittest.TestCase):
    """D8: the Mali bridge caps VKD3D_FEATURE_LEVEL 12_1 / 12_2 at 12_0; a value the player set is now told, once."""

    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.home = Path(self.tmp.name) / "home"
        (self.home / ".local/share/droiddeck-compat").mkdir(parents=True)
        self.launch = Path(self.tmp.name) / "launch"
        self.launch.mkdir()
        self.env = runpy.run_path(str(BIN / "droiddeck-game-env"))

    def test_the_cap_is_told_once_per_change(self):
        note = self.env["note_replaced_env"]
        line = note("1196590", "featurelevel", "12_2", "12_0", "gpu_cap", home=self.home, launch_dir=str(self.launch))
        self.assertIn("VKD3D_FEATURE_LEVEL 12_2 is limited to 12_0", line)
        written = json.loads((self.launch / "compat-notice").read_text())
        self.assertEqual((written["kind"], written["what"], written["from"], written["to"], written["reason"]),
                         ("replaced", "featurelevel", "12_2", "12_0", "gpu_cap"))
        (self.launch / "compat-notice").unlink()
        self.assertIsNone(note("1196590", "featurelevel", "12_2", "12_0", "gpu_cap", home=self.home, launch_dir=str(self.launch)))
        self.assertFalse((self.launch / "compat-notice").exists())
        self.assertTrue(note("1196590", "featurelevel", "12_1", "12_0", "gpu_cap", home=self.home, launch_dir=str(self.launch)))
        record = json.loads((self.home / ".local/share/droiddeck-compat/replaced.json").read_text())
        self.assertEqual(record["games"]["1196590"]["featurelevel"]["pick"], "12_1")


VULKANINFO = """Vulkan Instance Version: 1.3.0

Device Extensions: count = 4
	VK_KHR_swapchain                       : extension revision 70
%s	VK_EXT_robustness2                     : extension revision 1

Device Properties:
"""


class GpuCapsTest(unittest.TestCase):
    def test_pipeline_library_is_read_from_the_device_extensions(self):
        caps = C["parse_gpu_caps"]
        self.assertEqual(caps(VULKANINFO % "\tVK_KHR_pipeline_library : extension revision 1\n")["pipeline_library"], True)
        self.assertEqual(caps(VULKANINFO % "")["pipeline_library"], False)
        self.assertIsNone(caps("nothing useful here"))

    def test_the_session_helper_writes_gpu_caps_json(self):
        with tempfile.TemporaryDirectory() as home:
            env = dict(os.environ, HOME=home)
            folder = Path(home, ".local/share/droiddeck-compat")
            folder.mkdir(parents=True)
            import subprocess
            subprocess.run([str(BIN / "steam-compatibility"), "--gpu-caps"], input=VULKANINFO % "", text=True, env=env, check=True)
            self.assertEqual(json.loads((folder / "gpu-caps.json").read_text())["pipeline_library"], False)

    def test_the_session_script_feeds_it(self):
        text = (BIN / "droiddeck-session").read_text()
        self.assertIn("steam-compatibility --gpu-caps", text)

    def test_vulkaninfo_runs_again_only_when_the_driver_changed(self):
        # weak phones: no second vulkaninfo per session. The key names the driver files (and their sizes and times).
        import subprocess
        with tempfile.TemporaryDirectory() as home:
            env = dict(os.environ, HOME=home)
            folder = Path(home, ".local/share/droiddeck-compat")
            folder.mkdir(parents=True)
            fresh = lambda key: subprocess.run([str(BIN / "steam-compatibility"), "--gpu-caps-fresh", key], env=env).returncode
            self.assertEqual(fresh("k1"), 1)  # nothing stored yet
            subprocess.run([str(BIN / "steam-compatibility"), "--gpu-caps", "k1"], input=VULKANINFO % "", text=True, env=env, check=True)
            self.assertEqual(json.loads((folder / "gpu-caps.json").read_text())["key"], "k1")
            self.assertEqual(fresh("k1"), 0)
            self.assertEqual(fresh("k2"), 1)  # a driver swap or update

    def test_the_extra_run_is_skipped_when_the_session_runs_the_full_one_anyway(self):
        text = (BIN / "droiddeck-session").read_text()
        self.assertIn("--gpu-caps-fresh", text)
        self.assertIn('< "$DD_DEBUG_DIR/vulkan-full.txt"', text)


class TypedFeatureLevelTest(unittest.TestCase):
    """A VKD3D_FEATURE_LEVEL the player typed himself is not capped; the cap stays the default."""

    def setUp(self):
        self.env = runpy.run_path(str(BIN / "droiddeck-game-env"))

    def test_a_typed_value_is_kept_and_told(self):
        env = {"DD_VKBRIDGE": "1", "VKD3D_FEATURE_LEVEL": "12_2"}
        note = self.env["bridge_feature_level"](env, typed=True)
        self.assertEqual(env["VKD3D_FEATURE_LEVEL"], "12_2")
        self.assertIn("kept as you set it", note)

    def test_an_untyped_value_is_still_capped(self):
        env = {"DD_VKBRIDGE": "1", "VKD3D_FEATURE_LEVEL": "12_2"}
        self.assertIn("capped", self.env["bridge_feature_level"](env))
        self.assertEqual(env["VKD3D_FEATURE_LEVEL"], "12_0")

    def test_what_counts_as_typed(self):
        typed = self.env["typed_feature_level"]
        self.assertTrue(typed({"games": {"7": {"VKD3D_FEATURE_LEVEL": "12_1"}}}, "7", {}))
        self.assertTrue(typed({"shared": {"VKD3D_FEATURE_LEVEL": "12_1"}}, "7", {}))
        self.assertTrue(typed({}, "7", {"VKD3D_FEATURE_LEVEL": "12_1"}))
        self.assertFalse(typed({"games": {"8": {"VKD3D_FEATURE_LEVEL": "12_1"}}}, "7", {}))
        self.assertFalse(typed({}, "7", {}))


class LaunchToolTest(unittest.TestCase):
    def test_choose_tool_names_the_replaced_pick(self):
        run = runpy.run_path(str(BIN / "droiddeck-proton-run"))
        available = {TOOL: ("/x/" + TOOL, ["proton"])}
        name, why = run["choose_tool"]("7", {"7": "proton_10", "0": TOOL}, available)
        self.assertEqual(name, TOOL)
        self.assertIn("proton_10", why)


if __name__ == "__main__":
    unittest.main()
