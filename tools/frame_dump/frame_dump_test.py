#!/usr/bin/env python3
"""frame_dump.py without the game or a disc: its PPM reading, the comparison's shares and
tolerances, the points file's checks, and a whole run through a stand-in game (a small
Python script that dumps pictures as BILLY_DUMP has the game do), with --update, a pass,
a failure, a missing reference and a --ctest run with nothing to run against.

  python3 tools/frame_dump/frame_dump_test.py
"""
import contextlib
import io
import json
import os
import sys
import tempfile
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import frame_dump  # noqa: E402

# The stand-in game: as main.cpp with --offscreen and BILLY_DUMP, BILLY_DUMP_COUNT pictures of
# BILLY_DUMP_SIZE, a grey whose level is FAKE_LEVEL, listed in frames.csv; and the billy.ini it
# was given copied beside them.
FAKE_GAME = r'''
import os, sys
from pathlib import Path
assert sys.argv[1] == "--offscreen"
dump = Path(os.environ["BILLY_DUMP"])
w, h = (int(v) for v in os.environ.get("BILLY_DUMP_SIZE", "64x48").split("x"))
level = int(os.environ.get("FAKE_LEVEL", "100"))
spot = int(os.environ.get("FAKE_SPOT", "0"))
lines = ["file,vi_retrace,game_seconds,phase"]
for n in range(int(os.environ.get("BILLY_DUMP_COUNT", "1"))):
    px = bytearray([level]) * (w * h * 3)
    for i in range(spot):
        px[3 * i] = 255
    name = "frame%05d.ppm" % (n + 1)
    (dump / name).write_bytes(b"P6\n%d %d\n255\n" % (w, h) + bytes(px))
    lines.append("%s,%d,%s,1.000" % (name, n, os.environ["BILLY_DUMP_FROM"]))
(dump / "frames.csv").write_text("\n".join(lines) + "\n")
ini = Path(os.environ["BILLY_SAVE_DIR"]) / "billy.ini"
if ini.exists():
    (dump / "ini.txt").write_text(ini.read_text())
'''


class Pictures(unittest.TestCase):
    def test_ppm_round_trip_and_header_comments(self):
        with tempfile.TemporaryDirectory() as d:
            p = Path(d) / "a.ppm"
            frame_dump.write_ppm(p, 2, 1, bytes([1, 2, 3, 4, 5, 6]))
            self.assertEqual(frame_dump.read_ppm(p), (2, 1, bytes([1, 2, 3, 4, 5, 6])))
            p.write_bytes(b"P6\n# a comment\n2 1\n255\n" + bytes(6))
            self.assertEqual(frame_dump.read_ppm(p)[:2], (2, 1))
            for bad in (b"P3\n2 1\n255\n" + bytes(6), b"P6\n2 1\n65535\n" + bytes(12), b"P6\n2 1\n255\n" + bytes(5), b"P6\n2"):
                p.write_bytes(bad)
                with self.assertRaises(ValueError):
                    frame_dump.read_ppm(p)

    def test_shares(self):
        w, h = 10, 10
        base = bytes([100]) * (w * h * 3)
        changed = bytearray(base)
        changed[0] = 100 + 9      # one pixel 9 off: over 8, not over 48
        changed[3 * 5 + 2] = 200  # another 100 off: over both
        o8, o48, largest, (dw, dh, diff) = frame_dump.compare((w, h, base), (w, h, bytes(changed)))
        self.assertAlmostEqual(o8, 2.0)
        self.assertAlmostEqual(o48, 1.0)
        self.assertEqual(largest, 100)
        self.assertEqual((dw, dh, len(diff)), (w, h, w * h * 3))
        self.assertEqual(diff[0], 36)
        self.assertEqual(diff[15], 255)
        with self.assertRaises(ValueError):
            frame_dump.compare((w, h, base), (w, h - 1, base[: w * (h - 1) * 3]))


class Points(unittest.TestCase):
    def test_shipped_points_read(self):
        points = frame_dump.load_points(HERE / "points.json")
        self.assertTrue(points)
        for p in points:
            env = frame_dump.environment(p, Path("dump"), Path("save"))
            self.assertEqual(env["BILLY_DUMP_FROM"], str(p["seconds"]))

    def test_bad_points(self):
        with tempfile.TemporaryDirectory() as d:
            f = Path(d) / "p.json"
            for points in ([{"name": "a"}], [{"name": "a", "seconds": 1}, {"name": "a", "seconds": 2}], [{"name": "a b", "seconds": 1}],
                           [{"name": "a", "seconds": -1}]):
                f.write_text(json.dumps({"points": points}))
                with self.assertRaises(ValueError):
                    frame_dump.load_points(f)

    def test_ini_and_ports(self):
        p = {"name": "x", "seconds": 3, "settings": {"display": {"aspect": "16:9"}}, "input": ["A@1", "", "B@2"]}
        self.assertEqual(frame_dump.settings_ini(p), "[display]\naspect = 16:9\n")
        env = frame_dump.environment(p, Path("d"), Path("s"))
        self.assertEqual((env["BILLY_INPUT"], env.get("BILLY_INPUT2"), env["BILLY_INPUT3"]), ("A@1", None, "B@2"))


class Runs(unittest.TestCase):
    def run_tool(self, *args):
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            code = frame_dump.main([str(a) for a in args])
        return code, out.getvalue()

    def test_update_pass_fail(self):
        with tempfile.TemporaryDirectory() as d:
            d = Path(d)
            game, disc, refs, out = d / "game.py", d / "disc.iso", d / "refs", d / "out"
            game.write_text(FAKE_GAME)
            disc.write_bytes(b"")
            points = d / "points.json"
            points.write_text(json.dumps({"points": [
                {"name": "one", "seconds": 5, "count": 2, "size": "32x24", "settings": {"display": {"aspect": "16:9"}}},
            ]}))
            common = ["--game", game, "--disc", disc, "--refs", refs, "--points", points, "--out", out, "--timeout", 60]
            code, text = self.run_tool(*common)
            self.assertEqual(code, 1, text)
            self.assertIn("no reference", text)
            code, text = self.run_tool(*common, "--update")
            self.assertEqual(code, 0, text)
            self.assertTrue((refs / "one" / "frame00002.ppm").exists())
            self.assertIn("aspect = 16:9", (out / "one" / "dump" / "ini.txt").read_text())
            code, text = self.run_tool(*common)
            self.assertEqual(code, 0, text)
            os.environ["FAKE_SPOT"] = "20"  # 20 of 768 pixels off: 2.6%, past the default 0.5
            try:
                code, text = self.run_tool(*common)
            finally:
                del os.environ["FAKE_SPOT"]
            self.assertEqual(code, 1, text)
            self.assertIn("FAIL", text)
            self.assertTrue((out / "one" / "frame00001_diff.ppm").exists())

    def test_ctest_skips_without_a_disc(self):
        saved = {k: os.environ.pop(k) for k in ("QILIN_DISC_IMAGE", "BILLY_DISC", "BILLY_DUMP_REFS") if k in os.environ}
        try:
            code, text = self.run_tool("--ctest", "--game", Path(sys.executable))
        finally:
            os.environ.update(saved)
        self.assertEqual(code, frame_dump.SKIPPED, text)
        self.assertIn("skipped", text)


if __name__ == "__main__":
    unittest.main()
