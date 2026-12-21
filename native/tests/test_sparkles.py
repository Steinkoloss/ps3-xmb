"""Sparkles keep real time at any frame rate, and the amount setting scales how many there are."""
import os
import statistics
import struct
import subprocess
import tempfile
import unittest
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path


def particles(frames, rate=60, amount=1):
    """Live particles by slot, (x, y, z, age), after this many frames."""
    with tempfile.TemporaryDirectory() as directory:
        dump = Path(directory, "particles")
        subprocess.run([os.environ["MOYOU_PREVIEW"], "--shaders", os.environ["MOYOU_NATIVE_SHADERS"],
            "--reference", os.environ["MOYOU_REFERENCE"], "--cpu", os.environ["MOYOU_CPU_CORE"], "--preset", "day",
            "--month", "8", "--hour", "18", "--width", "320", "--height", "180", "--output", str(Path(directory, "f.png")),
            "--frames", str(frames), "--rate", str(rate), "--sparkle-amount", str(amount)],
            check=True, capture_output=True, env={**os.environ, "MOYOU_PARTICLE_DUMP": str(dump)})
        data = dump.read_bytes()
    system = struct.unpack_from("<2I", data)[1]
    records = 8 + system + 8 + 0x200 + 8
    slots = [struct.unpack_from(">4f", data, at) for at in range(records, len(data) - 0x2f, 0x30)]
    return struct.unpack_from(">I", data, 8 + 0x16fc)[0], {i: s for i, s in enumerate(slots) if s[3] != -666}


class Sparkles(unittest.TestCase):
    def test_real_time_at_any_frame_rate(self):
        # Ten seconds in, then 0.2 s later.
        runs = [(rate * n // 10, rate) for rate in (60, 45, 30, 20) for n in (100, 102)]
        with ThreadPoolExecutor(4) as pool:
            results = list(pool.map(lambda run: particles(*run), runs))
        moved, count = [], []
        for (alive, before), (_, after) in zip(results[::2], results[1::2]):
            count.append(alive)
            moved.append(statistics.median(sum((a - b) ** 2 for a, b in zip(after[i][:3], before[i][:3])) ** 0.5
                for i in before if i in after and after[i][3] > before[i][3]))
        for i in range(1, 4):
            self.assertAlmostEqual(moved[i] / moved[0], 1, delta=0.15)
            self.assertAlmostEqual(count[i] / count[0], 1, delta=0.05)

    def test_amount(self):
        amounts = (0, 0.5, 1, 2)
        with ThreadPoolExecutor(4) as pool:
            counts = [alive for alive, _ in pool.map(lambda amount: particles(1200, amount=amount), amounts)]
        for amount, alive in zip(amounts, counts):
            self.assertLessEqual(alive, 2048 * amount)
            self.assertGreaterEqual(alive, 2048 * amount * 0.9)


if __name__ == "__main__":
    unittest.main()
