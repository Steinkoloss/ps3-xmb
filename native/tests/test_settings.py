"""The standalone app's settings window and update check (windows/SettingsWindow.h,
windows/UpdateCheck.h). Set MOYOU_SETTINGS_TEST to the built moyou-settings-test."""
import os
import subprocess
import tempfile
import unittest


@unittest.skipUnless(os.environ.get("MOYOU_SETTINGS_TEST"), "MOYOU_SETTINGS_TEST not set")
class SettingsTest(unittest.TestCase):
    def test_settings(self):
        with tempfile.TemporaryDirectory() as home:
            environment = dict(os.environ, QT_QPA_PLATFORM="offscreen", HOME=home, XDG_CONFIG_HOME=home)
            result = subprocess.run([os.environ["MOYOU_SETTINGS_TEST"]], capture_output=True, text=True, env=environment)
        self.assertEqual(result.returncode, 0, result.stderr)


if __name__ == "__main__":
    unittest.main()
