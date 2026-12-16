"""MaliBridge comp711, kept as checks of upstream's code (DroidDeck #3076 is in 0.7.11; our own rewrite of it was dropped on the
0.7.11 rebase in favour of upstream's): layer pool buffers are imported as AHardwareBuffers only on the phone's own Vulkan driver,
and a format whose last tier failed to import is not allocated again every frame (source-level checks: these files need the
Android NDK to build)."""
from pathlib import Path
import unittest

SRC = Path(__file__).resolve().parents[2] / "app/src/main/cpp/waylandcomp/src"


def function_body(text, signature):
    start = text.index(signature)
    return text[start:text.index("\n}\n", start)]


class LayerAhbGateTest(unittest.TestCase):
    def test_ahb_import_needs_the_phones_own_driver(self):
        body = function_body((SRC / "vk_present.c").read_text(), "int vkp_can_import_ahb(void)")
        self.assertIn("!g_library_name", body, "a loaded driver library (Turnip) must not be offered AHardwareBuffers")

    def test_failed_format_is_not_retried_every_frame(self):
        text = (SRC / "sc_layer.c").read_text()
        self.assertIn("!(l->import_failed_fmts & fmt_bit)", text, "a format that failed at the last tier must not be allocated again")
        self.assertIn("l->import_failed_fmts |= fmt_bit", text, "the last-tier failure must be recorded per format")


if __name__ == "__main__":
    unittest.main()
