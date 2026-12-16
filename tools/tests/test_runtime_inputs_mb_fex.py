import importlib.util
import io
import pathlib
import unittest
import zipfile

ROOT = pathlib.Path(__file__).resolve().parents[2]
spec = importlib.util.spec_from_file_location("runtime_inputs", ROOT / "tools/release/runtime_inputs.py")
runtime_inputs = importlib.util.module_from_spec(spec)
spec.loader.exec_module(runtime_inputs)


class MaliBridgeFexDllsTest(unittest.TestCase):
    """MaliBridge's own FEX DLLs (the RE5 fix under usr/local/lib/droiddeck-fex/) stay in the APK, as in every MaliBridge
    build before the DroidDeck merge; any other Windows executable in the APK is still refused (it belongs in an add-on pack)."""

    def apk(self, names):
        data = io.BytesIO()
        with zipfile.ZipFile(data, "w") as z:
            for name in names:
                z.writestr(name, b"MZ\x90\x00rest")
        return zipfile.ZipFile(io.BytesIO(data.getvalue()))

    def test_fex_dlls_allowed_other_exes_refused(self):
        fex = "assets/linuxfs/usr/local/lib/droiddeck-fex/re5/libwow64fex.dll"
        other = "assets/linuxfs/usr/local/lib/droiddeck-ubisoft/droiddeck-upc.exe"
        self.assertEqual(runtime_inputs.windows_binaries(self.apk([fex])), [])
        self.assertEqual(runtime_inputs.windows_binaries(self.apk([fex, other])), [other])


if __name__ == "__main__":
    unittest.main()
