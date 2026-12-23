#!/usr/bin/env python3
"""Frame-dump regression check: the game's pictures at fixed points, against references.

    tools/frame_dump/frame_dump.py --game <build>/billyhatcher --disc <your disc> --refs <folder>
                                   [--points points.json] [--only name,...] [--update | --add]
                                   [--out <folder>] [--timeout <seconds>] [--keep] [--jobs <n>]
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
pictures become the references (the folder is made, and references of pictures the point
no longer dumps are removed); without, a point with no reference, or a reference with no
picture in the run (the game left early), is said and counts as failed. With --add, points
with no references get them from this run (a new point) and the rest are checked as usual.

On the host's clock the game's animations stand a few retraces ahead or behind at the same
time from one run to the next (by how long its loads took). points.json's own `env` (every
point's) has BILLY_DETERMINISTIC: the game's clock is then its own, stepped by what it does,
and two runs of a build show the same pictures (BILLY_SPEED lets it run faster than the
console where the computer can). A point with a `window` of n pictures (odd) dumps the n
around its time; its reference is the middle one, and the run's closest picture to it is the
one compared. A point's `ignore` boxes ([left, top, right, bottom], shares of the picture)
are left out of its comparison; `ignore_in` gives boxes for one of its pictures alone, by name
({"menu_game": [boxes]}: the settings menu's Game page shows the run's own folders).

Points with the same input, size, settings and env whose pictures don't overlap share one
run of the game (BILLY_DUMP_AT: the windows of pictures it dumps), so a set of points along
one playthrough costs one run rather than one each. --jobs n runs n of those at once.

A point with a `menu` is the settings menu's pictures (BILLY_MENU, menu.hpp): the menu opens
at the point's `seconds`, the steps run (page:<name>, scroll:<0 to 1>, shot:<name> ...) and
it closes; each shot (menu_<name>.ppm) is compared with its reference. Such a point shares
its run with the others of its input, size, settings and env (the game stands still while
the menu is open, so the points after it see the same pictures).

The references are pictures of the game: they stay outside the repository, in the folder
--refs names (or BILLY_DUMP_REFS for --ctest). Nothing here is run by CI: it needs the disc.

--ctest: as run by CTest. The disc is QILIN_DISC_IMAGE or BILLY_DISC, the references
BILLY_DUMP_REFS; without either (or without the game) the test is skipped (exit code 77).

The exit code is 0 when every point passes, 1 when one fails, 2 when one couldn't be
captured, 77 for a skipped --ctest. Python 3.8 or newer, the standard library alone
(numpy is used where it is installed, for speed).
"""
import argparse
import concurrent.futures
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


def ignored_pixels(width, height, ignore):
    """The pixels (y, x0, x1 rows) inside a point's `ignore` boxes: [left, top, right, bottom] as
    shares of the picture (0 to 1), such as a stage's running clock, which no two runs agree on."""
    rows = {}
    for box in ignore or ():
        x0, y0, x1, y1 = (max(0.0, min(1.0, float(v))) for v in box)
        for y in range(int(y0 * height), int(round(y1 * height))):
            rows.setdefault(y, []).append((int(x0 * width), int(round(x1 * width))))
    return rows


def compare(a, b, ignore=None):
    """The two pictures' differences: (share over 8, share over 48, largest, difference picture),
    leaving out the `ignore` boxes (shares of the picture; ignored_pixels)."""
    (wa, ha, pa), (wb, hb, pb) = a, b
    if (wa, ha) != (wb, hb):
        raise ValueError(f"the pictures are {wa}x{ha} and {wb}x{hb}")
    rows = ignored_pixels(wa, ha, ignore)
    count = wa * ha
    if numpy is not None:
        x = numpy.frombuffer(pa, dtype=numpy.uint8).reshape(count, 3).astype(numpy.int16)
        y = numpy.frombuffer(pb, dtype=numpy.uint8).reshape(count, 3).astype(numpy.int16)
        d = numpy.abs(x - y).max(axis=1)
        if rows:
            grid = d.reshape(ha, wa)
            for row, spans in rows.items():
                for x0, x1 in spans:
                    grid[row, x0:x1] = -1
        kept = int((d >= 0).sum())
        over8, over48, largest = int((d > 8).sum()), int((d > 48).sum()), int(d.max()) if count else 0
        shown = numpy.where(d < 0, 64, numpy.minimum(d.astype(numpy.int32) * 4, 255)).astype(numpy.uint8)
        diff = numpy.repeat(shown, 3).tobytes()
    else:
        over8 = over48 = largest = 0
        diff = bytearray(count * 3)
        skipped = set()
        for row, spans in rows.items():
            for x0, x1 in spans:
                skipped.update(row * wa + x for x in range(x0, x1))
        kept = count - len(skipped)
        for i in range(count):
            k = 3 * i
            if i in skipped:
                diff[k] = diff[k + 1] = diff[k + 2] = 64
                continue
            d = max(abs(pa[k] - pb[k]), abs(pa[k + 1] - pb[k + 1]), abs(pa[k + 2] - pb[k + 2]))
            if d:
                largest = max(largest, d)
                over8 += d > 8
                over48 += d > 48
                diff[k] = diff[k + 1] = diff[k + 2] = min(255, 4 * d)
    kept = max(kept, 1)
    return 100.0 * over8 / kept, 100.0 * over48 / kept, largest, (wa, ha, diff)


# ---- points

def load_points(path):
    with open(path, encoding="utf-8") as f:
        data = json.load(f)
    points = data["points"]
    # The file's own "env" is every point's, under the point's own (BILLY_DETERMINISTIC, say).
    shared = data.get("env", {})
    if not isinstance(shared, dict):
        raise ValueError(f"{path}: env is an object of variables")
    for p in points:
        p["env"] = {**shared, **p.get("env", {})}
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
        window = p.get("window", 1)
        if not isinstance(window, int) or window < 1 or window % 2 == 0 or window > 61:
            raise ValueError(f"{path}: {p['name']}: window is an odd number of pictures from 1 to 61")
        if window > 1 and (p.get("count", 1) != 1 or p.get("every", 1) != 1):
            raise ValueError(f"{path}: {p['name']}: a window is of one picture's neighbours (no count or every)")
        if "menu" in p:
            if not isinstance(p["menu"], str) or not menu_shots(p):
                raise ValueError(f"{path}: {p['name']}: a menu is BILLY_MENU's steps with a shot:<name> or more")
            if window > 1 or p.get("count", 1) != 1 or "burst" in p:
                raise ValueError(f"{path}: {p['name']}: a menu point's pictures are its shots (no window, count or burst)")
            if any(step.strip().split(":")[0].split("@")[0] in ("open", "close") for step in p["menu"].split(";")):
                raise ValueError(f"{path}: {p['name']}: the menu opens at the point's seconds and closes after its steps (no open or close)")
            if len(set(menu_shots(p))) != len(menu_shots(p)):
                raise ValueError(f"{path}: {p['name']}: a shot's name twice")
        ignore_in = p.get("ignore_in", {})
        if not isinstance(ignore_in, dict):
            raise ValueError(f"{path}: {p['name']}: ignore_in is {{picture name: [boxes]}}")
        if "menu" in p:
            for picture in ignore_in:
                if picture + ".ppm" not in menu_shots(p):
                    raise ValueError(f"{path}: {p['name']}: ignore_in names {picture}, not one of its shots")
        for box in p.get("ignore", []) + [b for boxes in ignore_in.values() for b in boxes]:
            if len(box) != 4 or not all(0 <= float(v) <= 1 for v in box) or box[0] >= box[2] or box[1] >= box[3]:
                raise ValueError(f"{path}: {p['name']}: an ignore box is [left, top, right, bottom], shares from 0 to 1")
    return points


def ignore_for(point, picture):
    """The boxes left out of one of a point's pictures (a file name): its `ignore` and its own `ignore_in`."""
    return list(point.get("ignore", [])) + list(point.get("ignore_in", {}).get(Path(picture).stem, []))


def menu_shots(point):
    """The pictures a menu point takes (menu_<name>.ppm), in its script's order."""
    shots = []
    for step in point.get("menu", "").split(";"):
        step = step.strip()
        if step == "shot" or step.startswith("shot:"):
            shots.append("menu_" + (step[5:] or "shot") + ".ppm")
    return shots


def menu_script(points):
    """BILLY_MENU for the menu points of a run, in order of time: each opens, runs and closes."""
    return ";".join(f"open@{float(p['seconds']):.4f};{p['menu'].strip(';')};close" for p in sorted(points, key=lambda p: float(p["seconds"]))
                    if p.get("menu"))


def window_of(point):
    """How many consecutive pictures stand for the point's one (its `window`, 1 without)."""
    return int(point.get("window", 1))


def settings_ini(point):
    """billy.ini for a point: its own [section] key = value lines (the rest at their defaults)."""
    lines = []
    for section, values in point.get("settings", {}).items():
        lines.append(f"[{section}]")
        lines += [f"{key} = {value}" for key, value in values.items()]
    return "\n".join(lines) + "\n" if lines else ""


def dumped_span(point):
    """(first, last) seconds of game time a point's pictures come from: its window around its time,
    or its count of pictures `every` apart from it (at 60 a second, as BILLY_DUMP counts them)."""
    window = window_of(point)
    if window > 1:
        start = max(0.0, float(point["seconds"]) - (window // 2) / 60.0)
        return start, start + window / 60.0
    start = float(point["seconds"])
    return start, start + point.get("count", 1) * point.get("every", 1) / 60.0


def run_key(point):
    """What a run is made of besides its pictures: points alike in it share one run (BILLY_DUMP_AT)."""
    scripts = point.get("input", [])
    scripts = [scripts] if isinstance(scripts, str) else list(scripts)
    while scripts and not scripts[-1]:
        scripts.pop()
    return json.dumps([scripts, point.get("settings", {}), point.get("env", {}), point.get("size"), point.get("burst")], sort_keys=True)


def plan_runs(points):
    """The points in runs: those of one run_key share a run, in order of time, as long as their
    pictures don't overlap (a point overlapping one before it starts a run of its own)."""
    runs = {}
    for point in sorted(points, key=lambda p: dumped_span(p)[0]):
        groups = runs.setdefault(run_key(point), [])
        if groups and dumped_span(groups[-1][-1])[1] <= dumped_span(point)[0]:
            groups[-1].append(point)
        else:
            groups.append([point])
    return [g for groups in runs.values() for g in groups]


def environment(point, dump, save):
    env = dict(os.environ)
    # (Nothing of the caller's run leaks in: another dump, a script, a profile.)
    for key in list(env):
        if key.startswith("BILLY_") and key not in ("BILLY_DUMP_REFS",):
            del env[key]
    # A window: the pictures from half of it before the point's time to half after (the game's
    # animations are a few retraces ahead or behind from one run to the next, by how long its
    # loads took: the same moment's picture is one of its neighbours, not the one at that time).
    window = window_of(point)
    start = point["seconds"] if window == 1 else max(0.0, float(point["seconds"]) - (window // 2) / 60.0)
    env.update({
        "BILLY_SAVE_DIR": str(save),
        "BILLY_DUMP": str(dump),
        "BILLY_DUMP_FROM": str(start),
        "BILLY_DUMP_EVERY": str(point.get("every", 1)),
        "BILLY_DUMP_COUNT": str(window if window > 1 else point.get("count", 1)),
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
    if point.get("menu"):
        env["BILLY_MENU"] = menu_script([point])
    return env


def capture(game, disc, point, folder, timeout, group=None):
    """Runs the game to the point; the pictures it dumped (names, in order), or an error. With a
    `group` (plan_runs), one run dumps each of its points' pictures (BILLY_DUMP_AT), and the names
    are a list for each point."""
    dump, save = folder / "dump", folder / "save"
    for f in (dump, save):
        shutil.rmtree(f, ignore_errors=True)
        f.mkdir(parents=True)
    ini = settings_ini(point)
    if ini:
        (save / "billy.ini").write_text(ini, encoding="utf-8")
    env = environment(point, dump, save)
    if group:
        for key in ("BILLY_DUMP_FROM", "BILLY_DUMP_EVERY", "BILLY_DUMP_COUNT"):
            env.pop(key, None)
        env["BILLY_DUMP_AT"] = ",".join(
            f"{dumped_span(p)[0]:.4f}:{window_of(p) if window_of(p) > 1 else p.get('count', 1)}:{1 if window_of(p) > 1 else p.get('every', 1)}"
            for p in group)
        env.pop("BILLY_MENU", None)
        if menu_script(group):
            env["BILLY_MENU"] = menu_script(group)
    started = time.monotonic()
    try:
        # (A .py stands in for the game in the script's own test.)
        command = [sys.executable, str(game)] if str(game).endswith(".py") else [str(game)]
        run = subprocess.run(command + ["--offscreen", str(disc)], env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                             timeout=timeout)
    except subprocess.TimeoutExpired:
        return None, f"no pictures within {timeout} s (the log: {save / 'billy.log'})"
    index = dump / "frames.csv"
    names, windows = [], []
    if index.exists():
        for line in index.read_text(encoding="utf-8").splitlines()[1:]:
            if line.strip():
                fields = line.split(",")
                names.append(fields[0])
                windows.append(int(fields[4]) if len(fields) > 4 and fields[4].strip() else 0)
    if run.returncode != 0 or not names:
        tail = run.stdout.decode("utf-8", "replace").strip().splitlines()[-5:]
        return None, f"the game ended with {run.returncode} after {time.monotonic() - started:.0f} s, {len(names)} pictures: " + " | ".join(tail)
    # A menu point's pictures are its shots (its window's one picture, the moment before the menu
    # opens, is left out); a shot the run didn't take is missing (said by check_point).
    def shots(point, dumped):
        return [n for n in menu_shots(point) if (dump / n).exists()] if point.get("menu") else dumped
    if group:
        return [shots(p, [n for n, w in zip(names, windows) if w == i]) for i, p in enumerate(group)], None
    return shots(point, names), None


def split_capture(run_folder, names, folder):
    """A shared run's pictures of one point, into the point's own folder, numbered from 1 as a run
    of its own would have them (frame00001.ppm, frame00001_1of4.ppm ...)."""
    dump = folder / "dump"
    shutil.rmtree(dump, ignore_errors=True)
    dump.mkdir(parents=True)
    numbers, renamed = {}, []
    for n in names:
        if n.startswith("menu_"):  # (a menu's shot: its own name)
            shutil.copyfile(run_folder / "dump" / n, dump / n)
            renamed.append(n)
            continue
        number = numbers.setdefault(n[:len("frame00000")], len(numbers) + 1)
        new = "frame%05d" % number + n[len("frame00000"):]
        shutil.copyfile(run_folder / "dump" / n, dump / new)
        renamed.append(new)
    return renamed


def check_point(game, disc, refs, out, point, update, timeout, captured=None):
    """(passed, lines to report, captured at all). `captured`: the point's pictures from a shared
    run, already in its folder (check_group), or the error that run ended with. `update`: True
    (--update), "add" (--add: only a point without references gets them) or False."""
    name = point["name"]
    folder = out / name
    names, error = captured if captured is not None else capture(game, disc, point, folder, timeout)
    if error:
        return False, [f"{name}: {error}"], False
    lines, passed = [], True
    ref_folder = refs / name
    if update == "add":
        update = not (ref_folder.is_dir() and any(ref_folder.glob("*.ppm")))
    if not names:
        return False, [f"{name}: the run took none of its pictures"], True
    window = window_of(point)
    # A window's pictures (each with its burst, if any) all stand for its one: the reference is
    # the middle one, and the run's closest to it is compared, its burst with the reference's.
    groups = group_window(names) if window > 1 else [names]
    if window > 1 and len(groups) < window:
        return False, [f"{name}: {len(groups)} of the window's {window} pictures were dumped"], False
    as_reference = (lambda n: "frame00001" + n[len("frame00000"):]) if window > 1 else (lambda n: n)
    wanted = [as_reference(n) for n in groups[len(groups) // 2]]
    if update:
        ref_folder.mkdir(parents=True, exist_ok=True)
        # (References of pictures this run no longer dumps would be missed by every later check.)
        for old in ref_folder.glob("*.ppm"):
            if old.name not in wanted:
                old.unlink()
        for n in groups[len(groups) // 2]:
            shutil.copyfile(folder / "dump" / n, ref_folder / as_reference(n))
        return True, [f"{name}: {len(wanted)} reference picture(s) written to {ref_folder}"], True
    over8_most, over48_most = float(point.get("max_over8", 0.5)), float(point.get("max_over48", 0.05))
    # A reference that this run dumped no picture for: the game left early, or the point changed.
    for ref in sorted(ref_folder.glob("*.ppm")) if ref_folder.is_dir() else []:
        if ref.name not in wanted:
            passed = False
            lines.append(f"{name}/{ref.name}: the reference has no picture in this run")
    chosen = 0
    if len(groups) > 1 and (ref_folder / wanted[0]).exists():
        try:  # (the window's picture closest to the reference's first)
            reference = read_ppm(ref_folder / wanted[0])
            scores = [compare(reference, read_ppm(folder / "dump" / g[0]), ignore_for(point, wanted[0]))[:2] for g in groups]
            chosen = min(range(len(groups)), key=lambda i: (scores[i][1], scores[i][0]))
        except ValueError:
            chosen = len(groups) // 2  # (said below, picture by picture)
    by_reference = {as_reference(n): n for n in groups[chosen]}
    for n in wanted:
        ref = ref_folder / n
        if not ref.exists():
            passed = False
            lines.append(f"{name}/{n}: no reference (record them with --update)")
            continue
        if n not in by_reference:
            passed = False
            lines.append(f"{name}/{n}: no such picture in the window's closest frame")
            continue
        try:
            o8, o48, largest, diff = compare(read_ppm(ref), read_ppm(folder / "dump" / by_reference[n]), ignore_for(point, n))
        except ValueError as e:
            passed = False
            lines.append(f"{name}/{n}: {e}")
            continue
        ok = o8 <= over8_most and o48 <= over48_most
        passed = passed and ok
        if largest:
            write_ppm(folder / (Path(n).stem + "_diff.ppm"), *diff)
        which = f" (picture {chosen + 1} of the window's {len(groups)})" if len(groups) > 1 else ""
        lines.append(f"{name}/{n}: {'ok  ' if ok else 'FAIL'} {o8:.3f}% over 8 (at most {over8_most}), {o48:.3f}% over 48 "
                     f"(at most {over48_most}), largest {largest}{which}")
    return passed, lines, True


def check_group(game, disc, refs, out, group, update, timeout):
    """Each point of a shared run (plan_runs): [(passed, lines, captured)] in the group's order."""
    if len(group) == 1:
        return [check_point(game, disc, refs, out, group[0], update, timeout)]
    run_folder = out / ("_run_" + group[0]["name"])
    per_point, error = capture(game, disc, group[0], run_folder, timeout, group)
    results = []
    for i, point in enumerate(group):
        if error:
            captured = (None, error)
        elif not per_point[i]:
            captured = (None, f"the shared run (with {group[0]['name']}) dumped none of its pictures")
        else:
            captured = (split_capture(run_folder, per_point[i], out / point["name"]), None)
        results.append(check_point(game, disc, refs, out, point, update, timeout, captured))
    return results


def group_window(names):
    """A window's dumped pictures by frame, in order: each frame's own picture first, then its burst."""
    groups = {}
    for n in names:
        groups.setdefault(n[:len("frame00000")], []).append(n)
    return [sorted(g, key=lambda n: (n != k + ".ppm", n)) for k, g in sorted(groups.items())]


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("--game", type=Path)
    ap.add_argument("--disc", type=Path)
    ap.add_argument("--refs", type=Path)
    ap.add_argument("--points", type=Path, default=HERE / "points.json")
    ap.add_argument("--only")
    ap.add_argument("--update", action="store_true")
    ap.add_argument("--add", action="store_true", help="references for points without any; the rest checked")
    ap.add_argument("--jobs", type=int, default=1, help="runs of the game at once")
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
    if args.update and args.add:
        ap.error("--update or --add, not both")
    update = True if args.update else "add" if args.add else False
    failed = uncaptured = 0
    groups = plan_runs(points)
    # (Several at once: each run is a process of its own, with its own folder; the lines come in
    # the plan's order whatever order the runs end in.)
    with concurrent.futures.ThreadPoolExecutor(max_workers=max(1, min(args.jobs, len(groups) or 1))) as pool:
        futures = [pool.submit(check_group, args.game, args.disc, args.refs, out, group, update, args.timeout) for group in groups]
        for future in futures:
            for passed, lines, captured in future.result():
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
