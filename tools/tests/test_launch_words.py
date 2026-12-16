"""A player log (Slay the Spire 646570): the player's launch options put FEX_SMCCHECKS=full (and Steam's whole launch command, a second
%command%) after the game, so javaw.exe got them as arguments ('javaw.exe -jar desktop-1.0.jar FEX_SMCCHECKS=full
/root/.local/share/Steam/linuxarm64/steam-launch-wrapper ...' in hang-1.txt) and the setting never applied; nothing said so.
droiddeck-game-env now says it in one line."""
import runpy
import unittest
from pathlib import Path

GE = runpy.run_path(str(Path(__file__).resolve().parents[1] / "linuxfs/overlay/usr/local/bin/droiddeck-game-env"))


class LaunchWordsTest(unittest.TestCase):
    def test_a_setting_after_the_game_is_named(self):
        command = ["/x/proton", "waitforexitandrun", "/s/jre/bin/javaw.exe", "-jar", "desktop-1.0.jar", "FEX_SMCCHECKS=full",
                   "/root/.local/share/Steam/linuxarm64/steam-launch-wrapper", "--", "/root/.local/share/Steam/steamrtarm64/reaper"]
        line = GE["misplaced_launch_words"](command)
        self.assertIn("FEX_SMCCHECKS=full", line)
        self.assertIn("as an argument", line)
        self.assertIn("before %command%", line)
        self.assertIn("%command% twice", line)

    def test_plain_game_arguments_say_nothing(self):
        for args in (["-dx11", "-skipintro"], ["-jar", "desktop-1.0.jar"], ["+set", "r_mode", "3"], ["--lang=en"], []):
            self.assertIsNone(GE["misplaced_launch_words"](["/x/proton", "waitforexitandrun", "game.exe", *args]), args)
        self.assertIsNone(GE["misplaced_launch_words"](["/bin/true"]))


if __name__ == "__main__":
    unittest.main()
