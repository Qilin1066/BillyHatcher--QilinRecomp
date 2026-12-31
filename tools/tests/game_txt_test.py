#!/usr/bin/env python3
"""The disc files the launcher offers (kit/game.txt as game.sh writes it, the source launcher's own,
and recomplauncher.json for Recomp Launcher) are those the README names.

  python3 tools/tests/game_txt_test.py      (no build, no game data)
"""
import json
import pathlib
import re
import unittest

ROOT = pathlib.Path(__file__).resolve().parents[2]


def text(name):
    return (ROOT / name).read_text(encoding="utf-8")


def listed(name):
    found = re.findall(r"input_extensions=([a-z0-9;]+)", text(name))
    assert len(found) == 1, (name, found)
    return set(found[0].split(";"))


class FileTypes(unittest.TestCase):
    def test_the_file_types_the_readme_names_are_offered(self):
        line = next(l for l in text("README.md").splitlines() if l.startswith("- **File types:**"))
        promised = set(re.findall(r"`\.([a-z0-9]+)`", line))
        self.assertLessEqual({"iso", "7z", "part1", "z01"}, promised)
        for name in ("tools/player-kit/game.sh", "billyhatcher/billyhatcher.cmake", ".github/workflows/player-kit.yml"):
            self.assertEqual(promised ^ listed(name), set(), name)
        disc = json.loads(text("recomplauncher.json"))["inputs"][0]
        offered = {e for f in disc["formats"] for e in f.get("extensions", [])}
        self.assertEqual(promised - offered, set())


if __name__ == "__main__":
    unittest.main()
