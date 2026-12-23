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
# FAKE_PEAK=k: the pictures grow darker away from the k-th (a window's moment, a run late or early).
peak = int(os.environ.get("FAKE_PEAK", "-1"))
lines = ["file,vi_retrace,game_seconds,phase,window"]
# BILLY_DUMP_AT=<seconds>:<count>[:<every>],...: several windows in one run, numbered on.
windows = [(float(f.split(":")[0]), int(f.split(":")[1])) for f in os.environ["BILLY_DUMP_AT"].split(",")] if "BILLY_DUMP_AT" in os.environ \
    else [(float(os.environ["BILLY_DUMP_FROM"]), int(os.environ.get("BILLY_DUMP_COUNT", "1")))]
with open(dump / "windows.txt", "w") as f:
    f.write(os.environ.get("BILLY_DUMP_AT", ""))
number = 0
for k, (start, count) in enumerate(windows):
    for n in range(count):
        px = bytearray([max(0, level - 30 * abs(n - peak)) if peak >= 0 else level]) * (w * h * 3)
        for i in range(spot):
            px[3 * i] = 255
        number += 1
        name = "frame%05d.ppm" % number
        (dump / name).write_bytes(b"P6\n%d %d\n255\n" % (w, h) + bytes(px))
        lines.append("%s,%d,%s,1.000,%d" % (name, n, start, k))
(dump / "frames.csv").write_text("\n".join(lines) + "\n")
# BILLY_MENU's shots: menu_<name>.ppm, a grey of MENU_LEVEL; the script kept beside them.
if "BILLY_MENU" in os.environ:
    (dump / "menu.txt").write_text(os.environ["BILLY_MENU"])
    for step in os.environ["BILLY_MENU"].split(";"):
        if step.startswith("shot:"):
            px = bytes([int(os.environ.get("MENU_LEVEL", "50"))]) * (w * h * 3)
            (dump / ("menu_" + step[5:] + ".ppm")).write_bytes(b"P6\n%d %d\n255\n" % (w, h) + px)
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
        # The ignored box (the top-left 2x2 of the 10x10) leaves out the 100-off pixel's row part:
        # pixel 5 is outside it, pixel 0 inside; shares are of the 96 pixels kept.
        o8, o48, _, (_, _, diff) = frame_dump.compare((w, h, base), (w, h, bytes(changed)), [[0, 0, 0.2, 0.2]])
        self.assertAlmostEqual(o8, 100.0 / 96)
        self.assertAlmostEqual(o48, 100.0 / 96)
        self.assertEqual(diff[0], 64)
        if frame_dump.numpy is not None:  # (the same without numpy)
            saved, frame_dump.numpy = frame_dump.numpy, None
            try:
                self.assertAlmostEqual(frame_dump.compare((w, h, base), (w, h, bytes(changed)), [[0, 0, 0.2, 0.2]])[0], 100.0 / 96)
            finally:
                frame_dump.numpy = saved


class Points(unittest.TestCase):
    def test_shipped_points_read(self):
        points = frame_dump.load_points(HERE / "points.json")
        self.assertTrue(points)
        for p in points:
            env = frame_dump.environment(p, Path("dump"), Path("save"))
            window = p.get("window", 1)
            self.assertAlmostEqual(float(env["BILLY_DUMP_FROM"]), max(0.0, p["seconds"] - (window // 2) / 60.0))
            self.assertEqual(env["BILLY_DUMP_COUNT"], str(window if window > 1 else p.get("count", 1)))

    def test_bad_points(self):
        with tempfile.TemporaryDirectory() as d:
            f = Path(d) / "p.json"
            for points in ([{"name": "a"}], [{"name": "a", "seconds": 1}, {"name": "a", "seconds": 2}], [{"name": "a b", "seconds": 1}],
                           [{"name": "a", "seconds": -1}], [{"name": "a", "seconds": 1, "window": 4}],
                           [{"name": "a", "seconds": 1, "window": 3, "count": 2}],
                           [{"name": "a", "seconds": 1, "ignore": [[0.5, 0, 0.4, 1]]}],
                           [{"name": "a", "seconds": 1, "menu": "page:Game"}], [{"name": "a", "seconds": 1, "menu": "open@3;shot:x"}],
                           [{"name": "a", "seconds": 1, "menu": "shot:x", "window": 3}], [{"name": "a", "seconds": 1, "menu": "shot:x;shot:x"}],
                           [{"name": "a", "seconds": 1, "menu": "shot:x", "ignore_in": {"menu_y": [[0, 0, 1, 1]]}}],
                           [{"name": "a", "seconds": 1, "ignore_in": {"frame00001": [[0, 0.5, 1, 0.4]]}}],
                           [{"name": "a", "seconds": 1, "ignore_in": [[0, 0, 1, 1]]}]):
                f.write_text(json.dumps({"points": points}))
                with self.assertRaises(ValueError):
                    frame_dump.load_points(f)

    def test_ignore_in_one_picture(self):
        p = {"name": "m", "seconds": 1, "menu": "shot:game;shot:display", "ignore": [[0, 0, 0.1, 0.1]], "ignore_in": {"menu_game": [[0, 0.5, 1, 0.6]]}}
        self.assertEqual(frame_dump.ignore_for(p, "menu_game.ppm"), [[0, 0, 0.1, 0.1], [0, 0.5, 1, 0.6]])
        self.assertEqual(frame_dump.ignore_for(p, "menu_display.ppm"), [[0, 0, 0.1, 0.1]])
        self.assertEqual(frame_dump.ignore_for({"name": "n", "seconds": 1}, "frame00001.ppm"), [])
        with tempfile.TemporaryDirectory() as d:
            f = Path(d) / "p.json"
            f.write_text(json.dumps({"points": [p]}))
            self.assertEqual(frame_dump.load_points(f)[0]["ignore_in"], p["ignore_in"])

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

    def test_window_takes_the_closest_and_missing_pictures_fail(self):
        with tempfile.TemporaryDirectory() as d:
            d = Path(d)
            game, disc, refs, out = d / "game.py", d / "disc.iso", d / "refs", d / "out"
            game.write_text(FAKE_GAME)
            disc.write_bytes(b"")
            points = d / "points.json"
            points.write_text(json.dumps({"points": [{"name": "w", "seconds": 5, "window": 5, "size": "16x12"}]}))
            common = ["--game", game, "--disc", disc, "--refs", refs, "--points", points, "--out", out, "--timeout", 60]
            os.environ["FAKE_PEAK"] = "2"  # the reference: the middle picture of five
            try:
                code, text = self.run_tool(*common, "--update")
                self.assertEqual(code, 0, text)
                self.assertEqual(sorted(f.name for f in (refs / "w").iterdir()), ["frame00001.ppm"])
                os.environ["FAKE_PEAK"] = "0"  # a run two pictures early: its first is the reference's moment
                code, text = self.run_tool(*common)
                self.assertEqual(code, 0, text)
                self.assertIn("picture 1 of the window's 5", text)
            finally:
                del os.environ["FAKE_PEAK"]
            # A reference the run has no picture for (an old count) fails, and --update removes it.
            write = frame_dump.write_ppm
            write(refs / "w" / "frame00002.ppm", 16, 12, bytes(16 * 12 * 3))
            code, text = self.run_tool(*common)
            self.assertEqual(code, 1, text)
            self.assertIn("has no picture in this run", text)
            code, text = self.run_tool(*common, "--update")
            self.assertEqual(code, 0, text)
            self.assertFalse((refs / "w" / "frame00002.ppm").exists())

    def test_points_alike_share_a_run(self):
        # Two points of one script and settings at different times, and a third with other settings:
        # two runs, the first dumping both windows (BILLY_DUMP_AT), each point checked on its own pictures.
        a = {"name": "a", "seconds": 5, "window": 3, "size": "16x12", "input": "A@1"}
        b = {"name": "b", "seconds": 9, "count": 2, "size": "16x12", "input": "A@1"}
        c = {"name": "c", "seconds": 6, "size": "16x12", "input": "A@1", "settings": {"display": {"aspect": "16:9"}}}
        overlapping = {"name": "d", "seconds": 5, "size": "16x12", "input": "A@1"}
        runs = frame_dump.plan_runs([b, c, a])
        self.assertEqual([[p["name"] for p in r] for r in runs], [["a", "b"], ["c"]])
        self.assertEqual([[p["name"] for p in r] for r in frame_dump.plan_runs([a, overlapping])], [["a"], ["d"]])
        with tempfile.TemporaryDirectory() as d:
            d = Path(d)
            game, disc, refs, out = d / "game.py", d / "disc.iso", d / "refs", d / "out"
            game.write_text(FAKE_GAME)
            disc.write_bytes(b"")
            points = d / "points.json"
            points.write_text(json.dumps({"env": {"BILLY_DETERMINISTIC": "1"}, "points": [a, b, c]}))
            self.assertEqual(frame_dump.load_points(points)[0]["env"], {"BILLY_DETERMINISTIC": "1"})
            common = ["--game", game, "--disc", disc, "--refs", refs, "--points", points, "--out", out, "--timeout", 60]
            code, text = self.run_tool(*common, "--update")
            self.assertEqual(code, 0, text)
            self.assertEqual((out / "_run_a" / "dump" / "windows.txt").read_text(), "4.9833:3:1,9.0000:2:1")
            self.assertEqual(sorted(f.name for f in (out / "b" / "dump").iterdir()), ["frame00001.ppm", "frame00002.ppm"])
            self.assertTrue((refs / "b" / "frame00002.ppm").exists() and (refs / "a" / "frame00001.ppm").exists())
            code, text = self.run_tool(*common)
            self.assertEqual(code, 0, text)
            self.assertEqual(text.count("ok "), 4, text)

    def test_menu_points_add_and_jobs(self):
        # A menu point shares the run of a point alike (BILLY_MENU opens at its time and closes
        # after its steps), its shots are its pictures; --add records only the point without
        # references; --jobs runs the two runs at once, reporting in the plan's order.
        a = {"name": "a", "seconds": 5, "size": "16x12", "input": "A@1"}
        m = {"name": "m", "seconds": 8, "size": "16x12", "input": "A@1", "menu": "page:Game;shot:game;page:Display;shot:display"}
        c = {"name": "c", "seconds": 6, "size": "16x12", "input": "B@1"}
        self.assertEqual([[p["name"] for p in r] for r in frame_dump.plan_runs([a, m, c])], [["a", "m"], ["c"]])
        self.assertEqual(frame_dump.menu_shots(m), ["menu_game.ppm", "menu_display.ppm"])
        with tempfile.TemporaryDirectory() as d:
            d = Path(d)
            game, disc, refs, out = d / "game.py", d / "disc.iso", d / "refs", d / "out"
            game.write_text(FAKE_GAME)
            disc.write_bytes(b"")
            points = d / "points.json"
            points.write_text(json.dumps({"points": [a, m, c]}))
            common = ["--game", game, "--disc", disc, "--refs", refs, "--points", points, "--out", out, "--timeout", 60, "--jobs", 2]
            code, text = self.run_tool(*common, "--only", "a,c", "--update")
            self.assertEqual(code, 0, text)
            self.assertFalse((out / "a" / "dump" / "menu.txt").exists())  # (a alone: no menu in its run)
            code, text = self.run_tool(*common)
            self.assertEqual(code, 1, text)
            self.assertIn("m/menu_game.ppm: no reference", text)
            code, text = self.run_tool(*common, "--add")
            self.assertEqual(code, 0, text)
            self.assertIn("m: 2 reference picture(s) written", text)
            self.assertIn("a/frame00001.ppm: ok", text)
            self.assertEqual((out / "_run_a" / "dump" / "menu.txt").read_text(),
                             "open@8.0000;page:Game;shot:game;page:Display;shot:display;close")
            self.assertEqual(sorted(f.name for f in (refs / "m").iterdir()), ["menu_display.ppm", "menu_game.ppm"])
            self.assertLess(text.index("a/frame00001.ppm"), text.index("c/frame00001.ppm"))
            os.environ["MENU_LEVEL"] = "90"  # the menu drawn otherwise: its point fails, the rest pass
            try:
                code, text = self.run_tool(*common, "--add")
            finally:
                del os.environ["MENU_LEVEL"]
            self.assertEqual(code, 1, text)
            self.assertIn("m/menu_display.ppm: FAIL", text)
            self.assertIn("frame_dump: 2 of 3 points passed", text)
            with self.assertRaises(SystemExit), contextlib.redirect_stderr(io.StringIO()):
                self.run_tool(*common, "--add", "--update")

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
