"""Captured frames of the real XMB (RPCS3) against the native renderer (dev/compare_console.py)."""
import os
import subprocess
import sys
import unittest
from pathlib import Path

FRAMES = Path(os.environ.get("MOYOU_CONSOLE_FRAMES", "/nonexistent"))
DIRECTORIES = sorted(p.parent for p in FRAMES.glob("*/frame.json"))


@unittest.skipUnless(DIRECTORIES and os.environ.get("MOYOU_PREVIEW"), "No captured console frames")
class ConsoleFrameTests(unittest.TestCase):
    def test_every_captured_frame_matches(self):
        script = Path(__file__).resolve().parents[1] / "dev/compare_console.py"
        for frame in DIRECTORIES:
            with self.subTest(frame.name):
                result = subprocess.run([sys.executable, str(script), str(frame), "--preview", os.environ["MOYOU_PREVIEW"]],
                                        capture_output=True, text=True, timeout=120)
                self.assertEqual(result.returncode, 0, result.stdout + result.stderr[-2000:])


if __name__ == "__main__":
    unittest.main()
