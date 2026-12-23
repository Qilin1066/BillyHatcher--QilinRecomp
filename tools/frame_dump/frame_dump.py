#!/usr/bin/env python3
"""Frame-dump regression check: the game's pictures at fixed points, against references.

    tools/frame_dump/frame_dump.py --game <build>/billyhatcher --disc <your disc> --refs <folder>
                                   [--points points.json] [--only name,...] [--update]
                                   [--out <folder>] [--timeout <seconds>] [--keep]
    tools/frame_dump/frame_dump.py --ctest --game <build>/billyhatcher
    tools/frame_dump/frame_dump.py --compare <a.ppm> <b.ppm> [--over8 <percent>] [--over48 <percent>]

For each point in points.json (beside this script, or --points), the game runs with
--offscreen from a data folder of its own (BILLY_SAVE_DIR: a fresh memory card, and a
billy.ini of the point's own settings), driven there by the point's scripted input
(BILLY_INPUT ...), and dumps the pictures it shows from the point's `seconds` of game time
(BILLY_DUMP, BILLY_DUMP_FROM, BILLY_DUMP_EVERY, BILLY_DUMP_COUNT, BILLY_DUMP_SIZE,
BILLY_DUMP_BURST: billyhatcher/src/main.cpp). It leaves by itself once they are dumped.

Each picture is compared with the one of the same name in <refs>/<point>/: a point passes
when the share of pixels more than 8 of 255 off in any channel is within its `max_over8`
and the share more than 48 off within `max_over48` (percent). A difference picture is
written beside the pictures in --out for each that differs at all. With --update the
pictures become the references (the folder is made); without, a point with no reference
is said and counts as failed.

The references are pictures of the game: they stay outside the repository, in the folder
--refs names (or BILLY_DUMP_REFS for --ctest). Nothing here is run by CI: it needs the disc.

--ctest: as run by CTest. The disc is QILIN_DISC_IMAGE or BILLY_DISC, the references
BILLY_DUMP_REFS; without either (or without the game) the test is skipped (exit code 77).

The exit code is 0 when every point passes, 1 when one fails, 2 when one couldn't be
captured, 77 for a skipped --ctest. Python 3.8 or newer, the standard library alone
(numpy is used where it is installed, for speed).
"""
import argparse
import json
import os
import shutil
import subprocess
import sys
import tempfile
import time
from pathlib import Path

HERE = Path(__file__).resolve().parent
SKIPPED = 77

try:  # (optional: the comparison in C rather than Python, ten times as fast)
    import numpy
except ImportError:  # pragma: no cover - depends on the machine
    numpy = None


# ---- PPM pictures (what BILLY_DUMP writes: P6, 8 bits a channel)

def read_ppm(path):
    """(width, height, bytes of RGB) of a binary PPM; ValueError if it isn't one."""
    data = Path(path).read_bytes()
    fields, at = [], 0
    while len(fields) < 4:
        while at < len(data) and data[at:at + 1].isspace():
            at += 1
        if at < len(data) and data[at:at + 1] == b"#":  # a comment, to the end of its line
            while at < len(data) and data[at:at + 1] not in (b"\n", b"\r"):
                at += 1
            continue
        start = at
        while at < len(data) and not data[at:at + 1].isspace():
            at += 1
        if start == at:
            raise ValueError(f"{path}: not a whole PPM header")
        fields.append(data[start:at])
    if fields[0] != b"P6":
        raise ValueError(f"{path}: not a binary (P6) PPM")
    try:
        width, height, most = int(fields[1]), int(fields[2]), int(fields[3])
    except ValueError:
        raise ValueError(f"{path}: the PPM header's numbers don't read") from None
    if width <= 0 or height <= 0 or most != 255:
        raise ValueError(f"{path}: a {width}x{height} PPM of maximum {most} (8-bit pictures only)")
    at += 1  # (the single white space after the maximum)
    pixels = data[at:at + width * height * 3]
    if len(pixels) != width * height * 3:
        raise ValueError(f"{path}: {len(pixels)} bytes of pixels, not {width * height * 3}")
    return width, height, pixels


def write_ppm(path, width, height, pixels):
    Path(path).write_bytes(b"P6\n%d %d\n255\n" % (width, height) + bytes(pixels))


def compare(a, b):
    """The two pictures' differences: (share over 8, share over 48, largest, difference picture)."""
    (wa, ha, pa), (wb, hb, pb) = a, b
    if (wa, ha) != (wb, hb):
        raise ValueError(f"the pictures are {wa}x{ha} and {wb}x{hb}")
    count = wa * ha
    if numpy is not None:
        x = numpy.frombuffer(pa, dtype=numpy.uint8).reshape(count, 3).astype(numpy.int16)
        y = numpy.frombuffer(pb, dtype=numpy.uint8).reshape(count, 3).astype(numpy.int16)
        d = numpy.abs(x - y).max(axis=1)
        over8, over48, largest = int((d > 8).sum()), int((d > 48).sum()), int(d.max()) if count else 0
        shown = numpy.minimum(d.astype(numpy.int32) * 4, 255).astype(numpy.uint8)
        diff = numpy.repeat(shown, 3).tobytes()
    else:
        over8 = over48 = largest = 0
        diff = bytearray(count * 3)
        for i in range(count):
            k = 3 * i
            d = max(abs(pa[k] - pb[k]), abs(pa[k + 1] - pb[k + 1]), abs(pa[k + 2] - pb[k + 2]))
            if d:
                largest = max(largest, d)
                over8 += d > 8
                over48 += d > 48
                diff[k] = diff[k + 1] = diff[k + 2] = min(255, 4 * d)
    return 100.0 * over8 / count, 100.0 * over48 / count, largest, (wa, ha, diff)


# ---- points

def load_points(path):
    with open(path, encoding="utf-8") as f:
        points = json.load(f)["points"]
    names = set()
    for p in points:
        for key in ("name", "seconds"):
            if key not in p:
                raise ValueError(f"{path}: a point without its {key}")
        if p["name"] in names or not p["name"].replace("_", "").replace("-", "").isalnum():
            raise ValueError(f"{path}: point name {p['name']!r} twice, or not letters, digits, _ and -")
        names.add(p["name"])
        if not 0 <= float(p["seconds"]) < 3600:
            raise ValueError(f"{path}: {p['name']}: seconds is from 0 to 3600")
    return points


def settings_ini(point):
    """billy.ini for a point: its own [section] key = value lines (the rest at their defaults)."""
    lines = []
    for section, values in point.get("settings", {}).items():
        lines.append(f"[{section}]")
        lines += [f"{key} = {value}" for key, value in values.items()]
    return "\n".join(lines) + "\n" if lines else ""


def environment(point, dump, save):
    env = dict(os.environ)
    # (Nothing of the caller's run leaks in: another dump, a script, a profile.)
    for key in list(env):
        if key.startswith("BILLY_") and key not in ("BILLY_DUMP_REFS",):
            del env[key]
    env.update({
        "BILLY_SAVE_DIR": str(save),
        "BILLY_DUMP": str(dump),
        "BILLY_DUMP_FROM": str(point["seconds"]),
        "BILLY_DUMP_EVERY": str(point.get("every", 1)),
        "BILLY_DUMP_COUNT": str(point.get("count", 1)),
    })
    if "size" in point:
        env["BILLY_DUMP_SIZE"] = point["size"]
    if "burst" in point:
        env["BILLY_DUMP_BURST"] = str(point["burst"])
    scripts = point.get("input", [])  # (one port's script, or a list of the ports')
    for port, script in enumerate([scripts] if isinstance(scripts, str) else scripts):
        if script:
            env["BILLY_INPUT" if port == 0 else f"BILLY_INPUT{port + 1}"] = script
    env.update({k: str(v) for k, v in point.get("env", {}).items()})
    return env


def capture(game, disc, point, folder, timeout):
    """Runs the game to the point; the pictures it dumped (names, in order), or an error."""
    dump, save = folder / "dump", folder / "save"
    for f in (dump, save):
        shutil.rmtree(f, ignore_errors=True)
        f.mkdir(parents=True)
    ini = settings_ini(point)
    if ini:
        (save / "billy.ini").write_text(ini, encoding="utf-8")
    env = environment(point, dump, save)
    started = time.monotonic()
    try:
        # (A .py stands in for the game in the script's own test.)
        command = [sys.executable, str(game)] if str(game).endswith(".py") else [str(game)]
        run = subprocess.run(command + ["--offscreen", str(disc)], env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                             timeout=timeout)
    except subprocess.TimeoutExpired:
        return None, f"no pictures within {timeout} s (the log: {save / 'billy.log'})"
    index = dump / "frames.csv"
    names = []
    if index.exists():
        for line in index.read_text(encoding="utf-8").splitlines()[1:]:
            if line.strip():
                names.append(line.split(",")[0])
    if run.returncode != 0 or not names:
        tail = run.stdout.decode("utf-8", "replace").strip().splitlines()[-5:]
        return None, f"the game ended with {run.returncode} after {time.monotonic() - started:.0f} s, {len(names)} pictures: " + " | ".join(tail)
    return names, None


def check_point(game, disc, refs, out, point, update, timeout):
    """(passed, lines to report, captured at all)."""
    name = point["name"]
    folder = out / name
    names, error = capture(game, disc, point, folder, timeout)
    if error:
        return False, [f"{name}: {error}"], False
    lines, passed = [], True
    ref_folder = refs / name
    if update:
        ref_folder.mkdir(parents=True, exist_ok=True)
        for n in names:
            shutil.copyfile(folder / "dump" / n, ref_folder / n)
        return True, [f"{name}: {len(names)} reference picture(s) written to {ref_folder}"], True
    over8_most, over48_most = float(point.get("max_over8", 0.5)), float(point.get("max_over48", 0.05))
    for n in names:
        ref = ref_folder / n
        if not ref.exists():
            passed = False
            lines.append(f"{name}/{n}: no reference (record them with --update)")
            continue
        try:
            o8, o48, largest, diff = compare(read_ppm(ref), read_ppm(folder / "dump" / n))
        except ValueError as e:
            passed = False
            lines.append(f"{name}/{n}: {e}")
            continue
        ok = o8 <= over8_most and o48 <= over48_most
        passed = passed and ok
        if largest:
            write_ppm(folder / (Path(n).stem + "_diff.ppm"), *diff)
        lines.append(f"{name}/{n}: {'ok  ' if ok else 'FAIL'} {o8:.3f}% over 8 (at most {over8_most}), {o48:.3f}% over 48 "
                     f"(at most {over48_most}), largest {largest}")
    return passed, lines, True


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("--game", type=Path)
    ap.add_argument("--disc", type=Path)
    ap.add_argument("--refs", type=Path)
    ap.add_argument("--points", type=Path, default=HERE / "points.json")
    ap.add_argument("--only")
    ap.add_argument("--update", action="store_true")
    ap.add_argument("--out", type=Path)
    ap.add_argument("--timeout", type=float, default=600)
    ap.add_argument("--keep", action="store_true", help="keep --out's pictures even when every point passes")
    ap.add_argument("--ctest", action="store_true")
    ap.add_argument("--compare", nargs=2, type=Path, metavar=("A", "B"))
    ap.add_argument("--over8", type=float, default=0.5)
    ap.add_argument("--over48", type=float, default=0.05)
    args = ap.parse_args(argv)

    if args.compare:
        try:
            o8, o48, largest, _ = compare(read_ppm(args.compare[0]), read_ppm(args.compare[1]))
        except (OSError, ValueError) as e:
            print(f"frame_dump: {e}")
            return 2
        ok = o8 <= args.over8 and o48 <= args.over48
        print(f"{'ok' if ok else 'FAIL'}: {o8:.3f}% over 8, {o48:.3f}% over 48, largest {largest}")
        return 0 if ok else 1

    if args.ctest:
        disc = args.disc or os.environ.get("QILIN_DISC_IMAGE") or os.environ.get("BILLY_DISC")
        refs = args.refs or os.environ.get("BILLY_DUMP_REFS")
        if not disc or not Path(disc).exists() or not refs or not args.game or not args.game.exists():
            print("frame_dump: skipped (needs the game, the disc in QILIN_DISC_IMAGE or BILLY_DISC, and references in BILLY_DUMP_REFS)")
            return SKIPPED
        args.disc, args.refs = Path(disc), Path(refs)
        if not args.refs.is_dir():
            print(f"frame_dump: skipped (no reference folder {args.refs}: record one with --update)")
            return SKIPPED
    for what in ("game", "disc", "refs"):
        if getattr(args, what) is None:
            ap.error(f"--{what} is needed")
    if not args.game.exists():
        print(f"frame_dump: there's no game at {args.game}")
        return 2
    try:
        points = load_points(args.points)
    except (OSError, ValueError, KeyError) as e:
        print(f"frame_dump: {e}")
        return 2
    if args.only:
        wanted = set(args.only.split(","))
        unknown = wanted - {p["name"] for p in points}
        if unknown:
            print(f"frame_dump: no point called {', '.join(sorted(unknown))}")
            return 2
        points = [p for p in points if p["name"] in wanted]

    made_out = args.out is None
    out = args.out or Path(tempfile.mkdtemp(prefix="billy-frame-dump-"))
    out.mkdir(parents=True, exist_ok=True)
    failed = uncaptured = 0
    for point in points:
        passed, lines, captured = check_point(args.game, args.disc, args.refs, out, point, args.update, args.timeout)
        for line in lines:
            print(line, flush=True)
        failed += not passed
        uncaptured += not captured
    print(f"frame_dump: {len(points) - failed} of {len(points)} points passed" + (f"; pictures in {out}" if failed or args.keep or not made_out else ""))
    if made_out and not failed and not args.keep:
        shutil.rmtree(out, ignore_errors=True)
    return 2 if uncaptured else 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
