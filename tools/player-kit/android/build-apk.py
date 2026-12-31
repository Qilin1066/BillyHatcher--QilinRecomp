#!/usr/bin/env python3
"""Build a personal APK from an Android kit, desktop kit, and player's disc."""
import argparse
import contextlib
import json
import hashlib
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile


def run(args, **kwargs):
    print("Running:", args[0], flush=True)
    subprocess.run([str(a) for a in args], check=True, **kwargs)


def file_path(path):
    value = str(Path(path).absolute())
    if os.name == "nt" and not value.startswith("\\\\?\\"):
        value = "\\\\?\\UNC\\" + value[2:] if value.startswith("\\\\") else "\\\\?\\" + value
    return Path(value)


DISC_TYPES = (".iso", ".gcm", ".ciso", ".gcz", ".rvz", ".wia", ".zip", ".7z", ".tgc", ".gz", ".xz", ".zst", ".bz2", ".001", ".part1", ".z01")


def fingerprint(kit, disc, tools):
    kit = file_path(kit)
    h = hashlib.sha256()
    for name in ("app", "gradle", "lib", "include", "plans"):
        for path in sorted((kit / name).rglob("*")):
            if path.is_file():
                h.update(path.relative_to(kit).as_posix().encode("utf-8"))
                h.update(path.read_bytes())
    for name in ("VERSION", "build.gradle", "settings.gradle", "gradle.properties"):
        h.update((kit / name).read_bytes())
    stat = disc.stat()
    return dict(schema=1, kit=h.hexdigest(), disc=str(disc), size=stat.st_size,
                modified=stat.st_mtime_ns, tools=str(tools))


def unpacked_images(tools):
    """The disc images the kit's readers have unpacked from archives into their cache (qilin-disc unpacked)."""
    tool = tools / ("qilin-disc.exe" if os.name == "nt" else "qilin-disc")
    try:
        listed = subprocess.run([str(tool), "unpacked"], capture_output=True, text=True, encoding="utf-8", errors="replace",
                                creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))
    except OSError:  # (an incomplete kit: said where the disc is checked)
        return set()
    return {m[1] for line in listed.stdout.splitlines() if (m := re.fullmatch(r"(.+\.image) \(\d+ MB\)", line))}


@contextlib.contextmanager
def without_leftovers(tools):
    """What is unpacked meanwhile goes again: only the build reads it, and it is 1.4 GB. One that was there stays."""
    before = unpacked_images(tools)
    try:
        yield
    finally:
        for image in unpacked_images(tools) - before:
            with contextlib.suppress(OSError):  # (in use: by the desktop game, say)
                os.unlink(image)


def generated_hash(folder):
    h = hashlib.sha256()
    for path in sorted(folder.rglob("*")):
        if path.is_file():
            h.update(path.relative_to(folder).as_posix().encode("utf-8"))
            h.update(path.read_bytes())
    return h.hexdigest()


def remove_generated(folder, work):
    # Only this builder's generated directory, never a junction out of it.
    if (folder.name != "generated" or folder.parent.resolve() != work.resolve() or
            folder.is_symlink() or (hasattr(folder, "is_junction") and folder.is_junction()) or
            not folder.resolve().is_relative_to(work.resolve())):
        raise RuntimeError("Refusing to remove a generated folder outside this build.")
    shutil.rmtree(folder)


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("disc", type=Path, help="your GEZE8P, GEZP8P or GEZJ8P .iso/.gcm/.ciso/.gcz/.rvz/.wia/.tgc, also in an archive or in parts; USA revision 0 is verified")
    p.add_argument("--tools", required=True, type=Path, help="kit/ from the matching desktop download")
    p.add_argument("--work", required=True, type=Path, help="a new, writable folder for the Android project")
    p.add_argument("--jobs", type=int, default=2, help="parallel compiles (about 1.5 GB RAM each; default 2)")
    p.add_argument("--resume", action="store_true", help="resume only a build created by this version of the script")
    p.add_argument("--ndk", type=Path, help="optional standalone NDK r29 folder (otherwise SDK Manager's NDK)")
    a = p.parse_args()
    kit = Path(__file__).resolve().parent
    tools, disc, work = a.tools.resolve(), a.disc.resolve(), a.work.resolve()
    # The kit's qilin-disc and qilin, and the game on the phone, read each of these by their contents.
    if not disc.is_file() or disc.suffix.lower() not in DISC_TYPES:
        p.error("choose your disc image (.iso, .gcm, .ciso, .gcz, .rvz, .wia or .tgc, also in an archive or in parts)")
    if a.jobs < 1:
        p.error("--jobs must be at least 1")
    if work.is_relative_to(kit):
        p.error("choose a build folder outside the downloaded kit")
    suffix = ".exe" if os.name == "nt" else ""
    executables = [tools / (n + suffix) for n in ("qilin", "qilin-disc", "qilin-dsp")]
    if any(not x.is_file() for x in executables):
        p.error("--tools must contain qilin, qilin-disc and qilin-dsp from the desktop kit")
    if not (tools / "VERSION").is_file() or not (kit / "VERSION").is_file():
        p.error("use the complete Android and desktop kits, including their VERSION files")
    if (tools / "VERSION").read_text().strip() != (kit / "VERSION").read_text().strip():
        p.error("the desktop and Android kits must have the same version")
    with without_leftovers(tools):
        create(p, a, kit, tools, disc, work, executables)


def create(p, a, kit, tools, disc, work, executables):
    # Validate the supported build before lifting or compiling anything.
    identified = subprocess.run([str(executables[0]), "identify", str(disc), "--json", "--build", "Billy Hatcher and the Giant Egg (USA)"],
                                capture_output=True, text=True, encoding="utf-8")
    try:
        result = json.loads(identified.stdout)
    except ValueError:
        result = None
    if not isinstance(result, dict):  # (no answer at all, a crash say: a message rather than a traceback)
        p.error("The disc-checking tool could not read the image. " + identified.stderr.strip()[-500:])
    if identified.returncode != 0 or not result.get("ok"):
        p.error(result.get("message", "this is not the supported disc"))
    env = os.environ.copy()
    env["CMAKE_BUILD_PARALLEL_LEVEL"] = str(a.jobs)
    java_home = env.get("JAVA_HOME")
    sdk = env.get("ANDROID_HOME") or env.get("ANDROID_SDK_ROOT")
    if not java_home or not sdk:
        raise RuntimeError("Open Set up Billy Hatcher for Android.exe to prepare this PC, or follow the manual setup in README.txt.")
    java = Path(java_home) / "bin" / ("java.exe" if os.name == "nt" else "java")
    if not java.is_file():
        raise RuntimeError("Java was not found. Click Install dependencies in the desktop builder.")
    identity = fingerprint(kit, disc, tools)
    marker = work / ".qilin-android-build.json"
    if work.exists() and any(work.iterdir()):
        if not a.resume or not marker.is_file():
            p.error("choose a new build folder, or use --resume with a folder created by this builder")
        if json.loads(marker.read_text(encoding="utf-8")) != identity:
            p.error("this build folder belongs to a different disc or kit; choose a new folder")
    else:
        work.mkdir(parents=True, exist_ok=True)
        marker.write_text(json.dumps(identity, sort_keys=True), encoding="utf-8")
    # Retry repairs a cancelled copy, without overwriting another kit's build.
    for name in ("app", "gradle", "lib", "include", "plans", "VERSION", "build.gradle",
                 "settings.gradle", "gradle.properties"):
        src, dst = kit / name, work / name
        if not dst.resolve().is_relative_to(work):
            raise RuntimeError("A project folder points outside this build. Choose a new build folder.")
        shutil.copytree(file_path(src), file_path(dst), dirs_exist_ok=True) if src.is_dir() else shutil.copy2(src, dst)
    generated = work / "generated"
    complete = work / ".qilin-generated.json"
    valid = (generated.is_dir() and complete.is_file() and
             complete.read_text(encoding="utf-8") == generated_hash(generated))
    if not valid:
        print("Reading and recompiling your disc (no upload)...", flush=True)
        dol = work / "main.dol"
        run([executables[1], "dol", disc, dol])
        with tempfile.TemporaryDirectory(prefix=".qilin-generated-", dir=work) as temporary:
            stage = Path(temporary)
            # As the desktop kit's steps (tools/player-kit/game.sh): main.dol, with the movie
            # module read from the disc and linked at its lifted placement, and the DSP's microcode.
            # --plans: the disc's own release's plan, or GEZE8P's moved to it by shape (builds.hpp).
            run([executables[0], "lift", dol, "-o", stage, "--plans", work / "plans", "--files", "32",
                 "--movie-disc", disc])
            run([executables[2], "lift", dol, "-o", stage / "dsp_ucode.cpp"])
            if not (stage / "dsp_ucode.cpp").is_file() or not list(stage.glob("*.hpp")):
                raise RuntimeError("The game could not be prepared. Click Create Android app to retry.")
            digest = generated_hash(stage)
            if generated.exists():
                remove_generated(generated, work)
            # TemporaryDirectory removes its old, now absent name on exit.
            stage.rename(generated)
            complete.write_text(digest, encoding="utf-8")
    else:
        print("Reusing the completed recompilation; resuming the Android build...", flush=True)
    version = (work / "VERSION").read_text().strip()
    # Java directly also works with the portable Python distribution and paths
    # containing spaces, ampersands or non-ASCII characters: no shell/.bat.
    command = [java, "-Dfile.encoding=UTF-8", "-Dorg.gradle.appname=gradlew", "-classpath",
               work / "gradle/wrapper/gradle-wrapper.jar", "org.gradle.wrapper.GradleWrapperMain",
               "--no-daemon", "--max-workers", str(a.jobs), "-PqilinJobs=" + str(a.jobs),
               "-PqilinVersion=" + version]
    if a.ndk:
        command.append("-PqilinNdk=" + str(a.ndk.resolve()))
    run(command + ["assembleRelease"], cwd=work, env=env)
    apk = work / "app/build/outputs/apk/release/app-release.apk"
    if not apk.is_file():
        raise RuntimeError("Gradle returned successfully but did not produce the APK")
    destination = work / "BillyHatcher-Android.apk"
    temporary = destination.with_suffix(".apk.new")
    shutil.copy2(apk, temporary)
    temporary.replace(destination)
    print(f"\nYour Android app: {destination}\nCopy this file to your phone and tap it to install.\nOpen Billy Hatcher, choose the same game image, then tap Play.")
    print("Keep the APK and generated sources private: they contain code from your disc.")


if __name__ == "__main__":
    try:
        main()
    except (OSError, ValueError, subprocess.CalledProcessError, RuntimeError) as e:
        sys.exit(str(e))
