#!/usr/bin/env python3
"""The toolchains pinned in more than one place are pinned the same everywhere.

- LLVM-MinGW: the Windows download bundles .github/workflows/player-kit.yml's, and
  tools/build-billy.ps1 fetches the same release for a source build (its comment: keep
  them the same). Out of step, a source build compiles with another compiler than the
  download, or the fetch fails its SHA-256 check and falls back to Visual Studio's.
- zig: the Linux downloads' and the Android APK's on-device compiler.
- The Android NDK: the APK's runtime, the PC setup's download, and the device builder's check.

  python3 tools/tests/pins_test.py
"""
import pathlib
import re
import sys

ROOT = pathlib.Path(__file__).resolve().parents[2]


def read(relative):
    return (ROOT / relative).read_text(encoding="utf-8")


def one(pattern, relative):
    found = re.findall(pattern, read(relative), re.M)
    if len(found) != 1:
        raise AssertionError(f"{relative}: expected one match of {pattern!r}, found {found}")
    return found[0]


def main():
    failures = []

    def same(what, values):
        if len(set(values.values())) != 1:
            failures.append(f"{what} differs: " + ", ".join(f"{k} has {v}" for k, v in values.items()))

    kit, android, android_pc = ".github/workflows/player-kit.yml", ".github/workflows/android-apk.yml", ".github/workflows/player-kit-android.yml"
    script = "tools/build-billy.ps1"
    same("LLVM-MinGW's release", {kit: one(r'^\s*LLVM_MINGW: "?([0-9]+)"?', kit), script: one(r'^\$llvmMingw = "([0-9]+)"', script)})
    same("LLVM-MinGW's Windows SHA-256", {kit: one(r"^\s*LLVM_MINGW_WINDOWS_SHA256: ([0-9a-f]{64})", kit),
                                          script: one(r'^\$llvmMingwSha256 = "([0-9a-f]{64})"', script)})
    for name in ("ZIG_VERSION", "ZIG_X86_64_SHA256", "ZIG_AARCH64_SHA256"):
        pattern = rf'^\s*{name}: "?([0-9a-f.]+)"?'
        same(f"zig's {name}", {kit: one(pattern, kit), android: one(pattern, android)})
    same("the Android NDK", {
        android: one(r"^\s*NDK_VERSION: ([0-9.]+)", android),
        android_pc: one(r"^\s*NDK_VERSION: ([0-9.]+)", android_pc),
        "tools/player-kit/android/android_setup.py": one(r'^NDK = "([0-9.]+)"', "tools/player-kit/android/android_setup.py"),
        "tools/player-kit/package-android.py": one(r'"Pkg\.Revision = ([0-9.]+)"', "tools/player-kit/package-android.py"),
        "tools/player-kit/android/README.txt": one(r"NDK ([0-9]+\.[0-9]+\.[0-9]+)", "tools/player-kit/android/README.txt"),
    })
    for failure in failures:
        print("pins_test:", failure, file=sys.stderr)
    if failures:
        return 1
    print("pins_test: LLVM-MinGW, zig and the NDK are pinned alike everywhere")
    return 0


if __name__ == "__main__":
    sys.exit(main())
