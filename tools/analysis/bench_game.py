#!/usr/bin/env python3
"""Time the game's own work, the same work every run: for comparing two builds (a lifter change).

    bench_game.py <disc> <executable> [<executable> ...] [--from S] [--to S] [--repeats N]

Each executable plays the same scripted run headless (no window, GPU or sound) and deterministic
(BILLY_DETERMINISTIC: the game's clock its own, so every build does the same work at the same
game time) as fast as it can (BILLY_SPEED=16). The game logs, every 300 retraces, how long its
threads worked a retrace (vi.cpp's report: the host's time less the time they were idle); the
reports from --from to --to seconds of game time are averaged. The run stops at --to.

The default script is the one the frame-dump points use into Forest Village (the elder's
dialogue around 178 s): --from 100 --to 175 is the stage, walking. Runs alternate between the
executables (A B A B ...), so a machine that slows down as it warms shares it between them.

The answer is the mean and the spread of the runs' means, a retrace's work in milliseconds, and
of it the time spent waiting for the GPU thread (headless, its recording and decoding of the
game's commands). Python 3.8 or newer, the standard library alone.
"""
import argparse
import os
import re
import statistics
import subprocess
import sys
import tempfile
import time

FOREST_VILLAGE = "Start@30,A@32,A@37*44/2.5,Start@38*32/3.3,Walk:0@165+6,Walk:90@172+5,A@178*4/1.5"
RETRACE_HZ = 59.94
RETRACES = re.compile(r"\b(\d+) retraces: ")
WORK = re.compile(r"the game's threads: ([0-9.]+) ms of work a retrace .*?waiting for the GPU thread ([0-9.]+) ms")


def parse(lines, start, stop):
    """The (work, GPU wait) ms of each report from `start` to `stop` seconds of game time, and
    whether the log reached `stop`. A report's work line follows its "<n> retraces:" line."""
    found, retraces, reached = [], None, False
    for line in lines:
        m = RETRACES.search(line)
        if m:
            retraces = int(m.group(1))
            reached = reached or retraces >= stop * RETRACE_HZ
            continue
        m = WORK.search(line)
        # (A report covers the 5 s before it: one whose span starts at `start` or later.)
        if m and retraces is not None and (retraces - 300) >= start * RETRACE_HZ - 1 and retraces <= stop * RETRACE_HZ + 1:
            found.append((float(m.group(1)), float(m.group(2))))
    return found, reached


def run(exe, disc, args):
    with tempfile.TemporaryDirectory() as save:
        env = dict(os.environ, BILLY_DETERMINISTIC="1", BILLY_SPEED="16", BILLY_INPUT=args.input, BILLY_SAVE_DIR=save)
        for k in ("BILLY_AUDIO", "BILLY_PROFILE", "BILLY_DUMP", "BILLY_DUMP_AT", "BILLY_MENU"):
            env.pop(k, None)
        lines = []
        started = time.monotonic()
        p = subprocess.Popen([exe, "--headless", disc], env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, errors="replace")
        try:
            for line in p.stdout:
                lines.append(line)
                if parse(lines[-1:], args.start, args.stop)[1] or time.monotonic() - started > args.timeout:
                    break
        finally:
            p.kill()
            p.wait()
        found, reached = parse(lines, args.start, args.stop)
        if not reached:
            sys.exit(f"{exe}: the run ended before {args.stop} s of game time (its last lines:\n{''.join(lines[-5:])})")
        if not found:
            sys.exit(f"{exe}: no report of the game's work from {args.start} to {args.stop} s")
        return statistics.fmean(w for w, _ in found), statistics.fmean(g for _, g in found)


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("disc")
    ap.add_argument("exe", nargs="+")
    ap.add_argument("--from", dest="start", type=float, default=100.0)
    ap.add_argument("--to", dest="stop", type=float, default=175.0)
    ap.add_argument("--repeats", type=int, default=2)
    ap.add_argument("--input", default=FOREST_VILLAGE, help="BILLY_INPUT for the run (default: into Forest Village)")
    ap.add_argument("--timeout", type=float, default=300.0, help="seconds of the host's time a run may take")
    args = ap.parse_args()
    if not 0 <= args.start < args.stop:
        ap.error("--from is before --to")
    # (On Windows a path without a folder, as "base/billyhatcher.exe", isn't looked up from the
    # current folder by CreateProcess: the run stopped with a traceback, "file not found".)
    args.exe = [os.path.abspath(exe) for exe in args.exe]
    for path in [args.disc] + args.exe:
        if not os.path.isfile(path):
            ap.error(f"{path} isn't a file")
    results = {exe: [] for exe in args.exe}
    for i in range(args.repeats):
        for exe in args.exe:
            work, gpu = run(exe, args.disc, args)
            results[exe].append((work, gpu))
            print(f"run {i + 1} {exe}: {work:.3f} ms of work a retrace, {gpu:.3f} ms of it waiting for the GPU thread", flush=True)
    base = None
    for exe, rs in results.items():
        works = [w for w, _ in rs]
        mean = statistics.fmean(works)
        spread = (max(works) - min(works)) / 2
        against = f", {(mean / base - 1) * 100:+.1f}% against the first" if base else ""
        print(f"{exe}: {mean:.3f} ms a retrace (+-{spread:.3f} over {len(works)} runs), GPU thread {statistics.fmean(g for _, g in rs):.3f} ms{against}")
        base = base or mean
    return 0


if __name__ == "__main__":
    sys.exit(main())
