#!/usr/bin/env python3
"""billy.sh (the Linux and macOS source build) with stand-in tools: its arguments, its
messages for a missing, moved or wrong disc, the compiler checks, and that a disc is
remembered only once the game is built from it. No compiler, CMake or game data is used:
cmake, the compilers, dpkg and the built programs are small shell scripts.

  python3 tools/tests/billy_sh_test.py      (needs a POSIX sh: Linux, macOS, Git Bash)
"""
import os
import pathlib
import shutil
import stat
import subprocess
import sys
import tempfile
import unittest

ROOT = pathlib.Path(__file__).resolve().parents[2]
SH = shutil.which("sh")

# cmake: a configure records its arguments and CC/CXX; a build of qilin or billyhatcher
# makes the program in the build folder.
FAKE_CMAKE = r"""#!/bin/sh
log="$FAKE_LOG"
if [ "$1" = --build ]; then
    build=$2
    target=""
    while [ $# -gt 0 ]; do [ "$1" = --target ] && target=$2; shift; done
    echo "build $target" >> "$log"
    [ -n "${FAKE_BUILD_FAILS:-}" ] && [ "$target" = billyhatcher ] && exit 1
    case "$target" in
        qilin) printf '#!/bin/sh\necho "qilin $*" >> "$FAKE_LOG"\nprintf "%%s\\n" "$FAKE_IDENTIFY"\nexit ${FAKE_IDENTIFY_CODE:-0}\n' > "$build/qilin"
               chmod +x "$build/qilin" ;;
        billyhatcher) printf '#!/bin/sh\necho "game $*" >> "$FAKE_LOG"\n' > "$build/billyhatcher"
               chmod +x "$build/billyhatcher" ;;
    esac
    exit 0
fi
echo "configure CC=$CC CXX=$CXX $*" >> "$log"
exit 0
"""
FAKE_COMPILER = """#!/bin/sh
case "$1" in
    -dumpversion) echo "${FAKE_VERSION:-14.2.0}" ;;
    --version) echo "$(basename "$0") (GCC) ${FAKE_VERSION:-14.2.0}" ;;
esac
"""
RIGHT = '{"ok": true, "title": "Billy Hatcher and the Giant Egg (USA)", "id": "GEZE8P", "version": "0", "checked": true, "message": "This is it: the right disc."}'


class BillySh(unittest.TestCase):
    def setUp(self):
        self.tmp = pathlib.Path(tempfile.mkdtemp(prefix="billy sh é "))  # (a space and a non-ASCII letter)
        self.root = self.tmp / "checkout"
        self.root.mkdir()
        shutil.copy2(ROOT / "billy.sh", self.root / "billy.sh")
        self.bin = self.tmp / "bin"
        self.bin.mkdir()
        self.tool("cmake", FAKE_CMAKE)
        self.tool("dpkg", "#!/bin/sh\nexit 0\n")
        self.tool("make", "#!/bin/sh\nexit 0\n")
        for name in ("g++-14", "c++"):
            self.tool(name, FAKE_COMPILER)
        self.log = self.tmp / "log.txt"
        self.disc = self.tmp / "my disc.iso"
        self.disc.write_bytes(b"not a real disc")

    def tearDown(self):
        shutil.rmtree(self.tmp, ignore_errors=True)

    def tool(self, name, text):
        path = self.bin / name
        path.write_text(text, newline="\n")
        path.chmod(path.stat().st_mode | stat.S_IXUSR | stat.S_IXGRP | stat.S_IXOTH)

    def run_billy(self, *args, **env):
        environment = {k: v for k, v in os.environ.items() if k not in ("CC", "CXX")}
        # Only the stand-ins are found as compilers: the real ones further on the PATH are hidden by
        # g++-14 coming first in billy.sh's list.
        environment["PATH"] = str(self.bin) + os.pathsep + environment.get("PATH", "")
        environment["FAKE_LOG"] = str(self.log)
        environment["FAKE_IDENTIFY"] = RIGHT
        environment.pop("CMAKE_GENERATOR", None)
        environment.update(env)
        return subprocess.run([SH, str(self.root / "billy.sh"), *args], cwd=self.tmp, env=environment,
                              capture_output=True, text=True, encoding="utf-8", errors="replace", timeout=300)

    def logged(self):
        return self.log.read_text(encoding="utf-8") if self.log.exists() else ""

    def test_help_prints_the_header(self):
        r = self.run_billy("--help")
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertIn("./billy.sh update", r.stdout)
        self.assertIn(".rvz, .wia or .tgc, also in an archive or in parts", r.stdout)
        self.assertNotIn("set -eu", r.stdout)

    def test_unknown_argument(self):
        r = self.run_billy("--dsic", "x")
        self.assertEqual(r.returncode, 2)
        self.assertIn("unknown argument: --dsic", r.stderr)

    def test_disc_option_needs_a_value(self):
        r = self.run_billy("--disc")
        self.assertEqual(r.returncode, 2)
        self.assertIn("--disc needs the disc image", r.stderr)

    def test_no_disc_yet(self):
        r = self.run_billy()
        self.assertEqual(r.returncode, 1)
        self.assertIn("which disc?", r.stderr)

    def test_a_folder_is_not_a_disc_image(self):
        r = self.run_billy("--disc", str(self.tmp))
        self.assertEqual(r.returncode, 1)
        self.assertIn("is a folder", r.stderr)
        self.assertEqual(self.logged(), "")

    def test_missing_disc(self):
        r = self.run_billy("--disc", str(self.tmp / "nothing.iso"))
        self.assertEqual(r.returncode, 1)
        self.assertIn("the disc image isn't there", r.stderr)

    def test_builds_remembers_and_starts(self):
        r = self.run_billy("--disc", str(self.disc))
        self.assertEqual(r.returncode, 0, r.stderr)
        log = self.logged()
        self.assertIn("build qilin", log)
        self.assertIn("build billyhatcher", log)
        # (Paths as the shell sees them: Git Bash writes C:\\... as /c/... or /tmp/...)
        self.assertRegex(log, r"-DQILIN_DISC_IMAGE=\S.*/my disc\.iso\n")
        self.assertRegex(log, r"(?m)^game .*/my disc\.iso$")
        self.assertTrue((self.root / "build-game/disc-image.txt").read_text(encoding="utf-8").endswith("/my disc.iso"))
        # The next start takes the remembered disc and goes straight to the game.
        self.log.unlink()
        r = self.run_billy()
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertRegex(self.logged(), r"\Agame .*/my disc\.iso\n\Z")

    @unittest.skipIf(shutil.which("git") is None, "no git")
    def test_a_new_commit_is_built_before_it_starts(self):
        git = ["git", "-C", str(self.root), "-c", "user.name=t", "-c", "user.email=t@example.invalid"]
        subprocess.run(git + ["init", "-q"], check=True)
        subprocess.run(git + ["add", "billy.sh"], check=True)
        subprocess.run(git + ["commit", "-q", "-m", "one"], check=True)
        self.assertEqual(self.run_billy("--disc", str(self.disc)).returncode, 0)
        self.log.unlink()
        self.assertEqual(self.run_billy().returncode, 0)
        self.assertNotIn("build billyhatcher", self.logged())  # (the same commit: started at once)
        # A `git pull` by hand: the next start builds what changed first.
        subprocess.run(git + ["commit", "-q", "--allow-empty", "-m", "two"], check=True)
        self.log.unlink()
        r = self.run_billy()
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertIn("build billyhatcher", self.logged())
        self.assertRegex(self.logged(), r"(?m)^game .*/my disc\.iso$")

    @unittest.skipIf(shutil.which("git") is None, "no git")
    def test_an_uncommitted_edit_is_built_before_it_starts(self):
        git = ["git", "-C", str(self.root), "-c", "user.name=t", "-c", "user.email=t@example.invalid"]
        subprocess.run(git + ["init", "-q"], check=True)
        (self.root / "source.cpp").write_text("int a;\n", newline="\n")
        subprocess.run(git + ["add", "billy.sh", "source.cpp"], check=True)
        subprocess.run(git + ["commit", "-q", "-m", "one"], check=True)
        self.assertEqual(self.run_billy("--disc", str(self.disc)).returncode, 0)
        self.log.unlink()
        self.assertEqual(self.run_billy().returncode, 0)
        self.assertNotIn("build billyhatcher", self.logged())
        # An edit, not committed: built before it starts (the commit is the same).
        (self.root / "source.cpp").write_text("int b;\n", newline="\n")
        self.log.unlink()
        r = self.run_billy()
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertIn("build billyhatcher", self.logged())
        # And then started at once again, until the next edit.
        self.log.unlink()
        self.assertEqual(self.run_billy().returncode, 0)
        self.assertNotIn("build billyhatcher", self.logged())

    def test_remembered_disc_that_moved(self):
        self.assertEqual(self.run_billy("--disc", str(self.disc)).returncode, 0)
        self.disc.rename(self.tmp / "elsewhere.iso")
        r = self.run_billy()
        self.assertEqual(r.returncode, 1)
        self.assertIn("the disc used last isn't there any more", r.stderr)

    def test_failed_build_does_not_remember_the_disc(self):
        r = self.run_billy("--disc", str(self.disc), FAKE_BUILD_FAILS="1")
        self.assertEqual(r.returncode, 1)
        self.assertIn("the build failed", r.stderr)
        self.assertFalse((self.root / "build-game/disc-image.txt").exists())

    def test_wrong_disc_says_why(self):
        r = self.run_billy("--disc", str(self.disc), FAKE_IDENTIFY_CODE="3",
                           FAKE_IDENTIFY='{"ok": false, "title": "", "id": "GALE01", "version": "0", "checked": false, '
                                         '"message": "This is \\"Melee\\" (GALE01), another game."}')
        self.assertEqual(r.returncode, 1)
        self.assertIn('Stopped: This is "Melee" (GALE01), another game.', r.stderr)
        self.assertNotIn("build billyhatcher", self.logged())

    def test_old_gcc_is_refused_before_building(self):
        r = self.run_billy("--disc", str(self.disc), CXX="g++-14", FAKE_VERSION="12.2.0")
        self.assertEqual(r.returncode, 1)
        self.assertIn("GCC 12", r.stderr)
        self.assertIn("GCC 14 or newer", r.stderr)
        self.assertEqual(self.logged(), "")

    def test_no_make(self):
        (self.bin / "make").unlink()
        if os.name == "nt":
            if shutil.which("make"):
                self.skipTest("a make on the PATH")
            path = None  # (Git Bash has no make of its own)
        else:
            # Only the stand-ins and the shell's own tools: a PATH without the system's make.
            tools = self.tmp / "tools"
            tools.mkdir()
            for name in ("sh", "cat", "sed", "tr", "awk", "dirname", "basename", "mkdir", "getconf", "uname", "cut", "grep",
                         "mv", "pwd", "git"):
                if found := shutil.which(name):
                    os.symlink(found, tools / name)
            path = str(self.bin) + os.pathsep + str(tools)
        r = self.run_billy("--disc", str(self.disc), **({"PATH": path} if path else {}))
        self.assertEqual(r.returncode, 1, r.stderr)
        self.assertIn("make isn't installed", r.stderr)
        self.assertEqual(self.logged(), "")

    def test_plain_cxx_gets_cc_as_its_c_compiler(self):
        r = self.run_billy("build", "--disc", str(self.disc), CXX="c++")
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertIn("configure CC=cc CXX=c++", self.logged())
        self.assertNotRegex(self.logged(), r"(?m)^game ")  # (build: not started)

    def test_gcc_name_gives_gcc(self):
        r = self.run_billy("build", "--disc", str(self.disc), CXX="g++-14")
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertIn("configure CC=gcc-14 CXX=g++-14", self.logged())


if __name__ == "__main__":
    if SH is None:
        print("billy_sh_test: no POSIX sh here: skipped")
        sys.exit(0)
    unittest.main()
