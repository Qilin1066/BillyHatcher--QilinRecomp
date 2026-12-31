#!/usr/bin/env python3
"""Local Android build tools and the desktop builder's JSON-lines protocol.

Only dependencies are downloaded. Disc images and generated code stay local.
The Windows window bootstraps Python; no pip packages or administrator install.
"""
import argparse
import hashlib
import importlib.util
import json
import os
from pathlib import Path
import re
import shutil
import stat
import subprocess
import sys
import tempfile
import urllib.request
import zipfile

NDK = "29.0.14206865"
CMAKE = "3.31.6"
PACKAGES = ["platforms;android-35", "build-tools;35.0.0", "ndk;" + NDK,
            "cmake;" + CMAKE, "platform-tools"]
KIT = Path(__file__).resolve().parent
DISC_TYPES = (".iso", ".gcm", ".ciso", ".gcz", ".rvz", ".wia", ".zip", ".7z", ".tgc", ".gz", ".xz", ".zst", ".bz2", ".001", ".part1", ".z01")


def emit(kind, **fields):
    print(json.dumps(dict(type=kind, **fields), ensure_ascii=False), flush=True)


def default_root():
    base = os.environ.get("LOCALAPPDATA") if os.name == "nt" else os.environ.get("XDG_DATA_HOME")
    return Path(base or Path.home() / ".local/share") / "qilin/billy-android-builder"


def java17(home):
    if not home:
        return False
    exe = Path(home) / "bin" / ("java.exe" if os.name == "nt" else "java")
    if not exe.is_file():
        return False
    try:
        result = subprocess.run([str(exe), "-version"], capture_output=True, text=True,
                                timeout=15, creationflags=hidden())
        return result.returncode == 0 and bool(re.search(r'version "17(?:\.|\")', result.stderr + result.stdout))
    except (OSError, subprocess.TimeoutExpired):
        return False


def hidden():
    return subprocess.CREATE_NO_WINDOW if os.name == "nt" else 0


def choose_paths(root):
    java = root / "jdk"
    if not java17(java) and java17(os.environ.get("JAVA_HOME")):
        java = Path(os.environ["JAVA_HOME"])
    sdk = root / "sdk"
    # Reuse a complete SDK, but leave a partial external SDK untouched.
    if sdk_missing(sdk):
        for variable in ("ANDROID_HOME", "ANDROID_SDK_ROOT"):
            external = os.environ.get(variable)
            if external and not sdk_missing(Path(external)):
                sdk = Path(external)
                break
    return java, sdk


def sdk_missing(sdk):
    requirements = [("Android SDK Platform 35", "platforms/android-35/android.jar"),
                    ("Android Build Tools 35.0.0", "build-tools/35.0.0/" + ("aapt2.exe" if os.name == "nt" else "aapt2")),
                    ("Android NDK " + NDK, "ndk/" + NDK + "/build/cmake/android.toolchain.cmake"),
                    ("CMake " + CMAKE, "cmake/" + CMAKE + "/bin/" + ("cmake.exe" if os.name == "nt" else "cmake")),
                    ("Android platform tools (USB install)", "platform-tools/" + ("adb.exe" if os.name == "nt" else "adb"))]
    missing = [name for name, relative in requirements if not (sdk / relative).is_file()]
    compiler = "clang++.exe" if os.name == "nt" else "clang++"
    if not list((sdk / "ndk" / NDK / "toolchains/llvm/prebuilt").glob("*/bin/" + compiler)) and "Android NDK " + NDK not in missing:
        missing.append("Android NDK " + NDK)
    return missing


def check(root, tools):
    java, sdk = choose_paths(root)
    missing = ([] if java17(java) else ["Java 17"]) + sdk_missing(sdk)
    suffix = ".exe" if os.name == "nt" else ""
    if any(not (tools / (name + suffix)).is_file() for name in ("qilin", "qilin-disc", "qilin-dsp")):
        missing.append("matching desktop tools (use the complete Android Windows download)")
    try:
        version = (KIT / "VERSION").read_text(encoding="utf-8").strip()
        tools_version = (tools / "VERSION").read_text(encoding="utf-8").strip()
        if not version or tools_version != version:
            missing.append("desktop tools matching this kit's version")
    except (OSError, UnicodeError):
        missing.append("kit version files")
    if not (KIT / "lib/libbilly_android_kit.a").is_file():
        missing.append("Android runtime (use a packaged kit, not the source folder)")
    return dict(ready=not missing, missing=missing, java=str(java), sdk=str(sdk))


def build_environment(root, java, sdk):
    env = os.environ.copy()
    env.update(JAVA_HOME=str(java), ANDROID_HOME=str(sdk), ANDROID_SDK_ROOT=str(sdk),
               GRADLE_USER_HOME=str(root / "gradle"))
    # Keep Android's existing debug-signing key location. Changing it would
    # prevent a personal APK from updating the player's previous installation.
    env["PATH"] = str(java / "bin") + os.pathsep + env.get("PATH", "")
    return env


def sha256(path):
    with path.open("rb") as f:
        return hashlib.file_digest(f, "sha256").hexdigest() if hasattr(hashlib, "file_digest") else hash_stream(f)


def hash_stream(stream):
    h = hashlib.sha256()
    for chunk in iter(lambda: stream.read(1024 * 1024), b""):
        h.update(chunk)
    return h.hexdigest()


def download(spec, destination, report=emit):
    if not re.fullmatch(r"[0-9a-f]{64}", spec["sha256"]) or not spec["url"].startswith("https://"):
        raise RuntimeError("The dependency download information is invalid.")
    destination.parent.mkdir(parents=True, exist_ok=True)
    if destination.is_file() and sha256(destination) == spec["sha256"]:
        return destination
    with tempfile.TemporaryDirectory(prefix=".download-", dir=file_path(destination.parent)) as stage:
        temporary = Path(stage) / "archive.zip"
        request = urllib.request.Request(spec["url"], headers={"User-Agent": "Qilin-Android-Builder/1.0"})
        with urllib.request.urlopen(request, timeout=90) as source, temporary.open("wb") as out:
            try:
                total = max(0, int(source.headers.get("Content-Length", 0)))
            except ValueError:
                total = 0
            received, reported = 0, None
            for chunk in iter(lambda: source.read(1024 * 1024), b""):
                out.write(chunk)
                received += len(chunk)
                percent = min(100, received * 100 // total) if total else -1
                if percent != reported or not total:
                    report("download", received=received, total=max(total, received) if total else 0)
                    reported = percent
        if sha256(temporary) != spec["sha256"]:
            raise RuntimeError("The download could not be verified. Click Try again to download it again.")
        try:
            os.replace(temporary, file_path(destination))
        except PermissionError:
            # Windows can lock the archive while another builder extracts it.
            if not destination.is_file() or sha256(destination) != spec["sha256"]:
                raise
    return destination


def file_path(path):
    """Win32 extended paths work without changing the system's long-path policy."""
    value = str(Path(path).absolute())
    if os.name == "nt" and not value.startswith("\\\\?\\"):
        value = "\\\\?\\UNC\\" + value[2:] if value.startswith("\\\\") else "\\\\?\\" + value
    return Path(value)


def extract_zip(archive, destination):
    """Reject traversal, links, Windows drive paths and ZIP path ambiguity."""
    destination = file_path(destination)
    destination.mkdir(parents=True, exist_ok=True)
    base = destination.resolve()
    with zipfile.ZipFile(archive) as z:
        for entry in z.infolist():
            name = entry.filename.replace("\\", "/")
            path = Path(name)
            if (":" in name or name.startswith("/") or ".." in path.parts or
                    stat.S_ISLNK(entry.external_attr >> 16)):
                raise RuntimeError("The tool archive contains an unsafe path.")
            target = (base / path).resolve()
            if not target.is_relative_to(base):
                raise RuntimeError("The tool archive escapes its installation folder.")
            if entry.is_dir():
                target.mkdir(parents=True, exist_ok=True)
            else:
                target.parent.mkdir(parents=True, exist_ok=True)
                with z.open(entry) as source, target.open("wb") as out:
                    shutil.copyfileobj(source, out)


def install_archive(spec, cache_name, target, root, subfolder):
    archive = download(spec, root / "downloads" / cache_name)
    # Extract beside the target. A failed or cancelled extraction is never
    # mistaken for an installed dependency, and existing tools remain intact.
    target.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix=".install-", dir=file_path(root)) as temporary:
        stage = Path(temporary)
        extract_zip(archive, stage)
        source = stage / subfolder if subfolder else next(p for p in stage.iterdir() if p.is_dir())
        if target.exists():
            raise RuntimeError("An incomplete tools folder exists: " + str(target) +
                               ". Rename it and click Install dependencies again.")
        source.rename(target)


def license_answer(text):
    emit("license", text=text)
    return sys.stdin.readline().strip() == "accept"


def stream_command(command, env, *, consent=None, report=emit):
    """Read prompts without newlines; never blanket-accept SDK licences."""
    with subprocess.Popen([str(x) for x in command], env=env, stdout=subprocess.PIPE,
                          stderr=subprocess.STDOUT, stdin=subprocess.PIPE, text=True,
                          encoding="utf-8", errors="replace", creationflags=hidden()) as child:
        line, terms = "", ""
        try:
            while char := child.stdout.read(1):
                line += char
                terms = (terms + char)[-100000:]
                if consent and re.search(r"\(y/N\)\s*[:?]?\s*$", line, re.I):
                    if not consent(terms):
                        raise RuntimeError("Installation stopped: the SDK licence was declined. Nothing was accepted automatically.")
                    child.stdin.write("y\n")
                    child.stdin.flush()
                    line, terms = "", ""
                elif char in "\n\r":
                    if line.strip():
                        report("log", message=line.strip())
                    line = ""
            if line.strip():
                report("log", message=line.strip())
            if child.wait():
                raise RuntimeError("The build tool stopped. See the log above for its message.")
        except BaseException:
            child.kill()
            child.wait()
            raise


def install(root, tools):
    initial = check(root, tools)
    kit_errors = [message for message in initial["missing"] if "kit" in message or "runtime" in message or "desktop" in message]
    if kit_errors:
        raise RuntimeError("Use the complete Android Windows download. " + ", ".join(kit_errors))
    java, sdk = choose_paths(root)
    if os.name != "nt" and (not java17(java) or sdk_missing(sdk)):
        raise RuntimeError("Automatic tool downloads currently support Windows x64. On Linux/macOS, use the README's SDK setup.")
    manifest = json.loads((KIT / "dependencies.json").read_text(encoding="utf-8"))
    if not java17(java):
        emit("status", message="Downloading Java 17…")
        java = root / "jdk"
        install_archive(manifest["jdk"], "jdk17.zip", java, root, None)
        if not java17(java):
            raise RuntimeError("Java 17 did not pass its installation check.")
    manager = sdk / "cmdline-tools/latest/lib/sdkmanager-classpath.jar"
    if sdk_missing(sdk):
        if not manager.is_file():
            emit("status", message="Downloading Android SDK tools…")
            install_archive(manifest["commandline"], "android-commandline.zip",
                            sdk / "cmdline-tools/latest", root, "cmdline-tools")
        emit("status", message="Installing Android build tools…")
        env = build_environment(root, java, sdk)
        env["ANDROID_USER_HOME"] = str(root / "sdk-user")
        # Invoke Java directly, avoiding .bat / shell quoting of user paths.
        stream_command([java / "bin/java.exe", "-Dfile.encoding=UTF-8",
                        "-Dcom.android.sdklib.toolsdir=" + str(manager.parent.parent), "-classpath", manager,
                        "com.android.sdklib.tool.sdkmanager.SdkManagerCli", "--sdk_root=" + str(sdk)] + PACKAGES,
                       env, consent=license_answer)
    result = check(root, tools)
    emit("check", **result)
    if not result["ready"]:
        raise RuntimeError("Still missing: " + ", ".join(result["missing"]))
    emit("status", message="This PC is ready to create your Android app.")


def build_script():
    spec = importlib.util.spec_from_file_location("qilin_android_build", KIT / "build-apk.py")
    build = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(build)
    return build


def managed_work(root, disc, tools):
    """Separate owned projects automatically when a game or kit changes."""
    identity = build_script().fingerprint(KIT, disc.resolve(), tools.resolve())
    key = hashlib.sha256(json.dumps(identity, sort_keys=True).encode()).hexdigest()[:24]
    return root / "builds" / key


def validate_disc(disc, tools):
    tool = tools / ("qilin.exe" if os.name == "nt" else "qilin")
    if not tool.is_file():
        raise RuntimeError("Extract the whole Android setup ZIP, then open Set up Billy Hatcher for Android.exe from that folder.")
    result = subprocess.run([str(tool), "identify", str(disc.resolve()), "--json", "--build", "Billy Hatcher and the Giant Egg (USA)"],
                            capture_output=True, text=True, encoding="utf-8", creationflags=hidden(), timeout=3600)  # (a .bz2 is unpacked whole first: minutes)
    try:
        identified = json.loads(result.stdout)
    except ValueError:
        identified = None
    if not isinstance(identified, dict):
        raise RuntimeError("The game image could not be read. Choose a complete ISO, GCM, CISO, GCZ, RVZ, WIA or TGC image, or an archive with one in it.")
    if result.returncode or not identified.get("ok"):
        raise RuntimeError(identified.get("message", "Choose your Billy Hatcher disc image (GEZE8P, GEZP8P or GEZJ8P). USA revision 0 is verified."))


def install_apk(root, apk):
    _, sdk = choose_paths(root)
    adb = sdk / "platform-tools" / ("adb.exe" if os.name == "nt" else "adb")
    result = subprocess.run([str(adb), "devices"], capture_output=True, text=True, creationflags=hidden(), timeout=30)
    if result.returncode:
        raise RuntimeError("ADB could not connect: " + result.stderr.strip())
    lines = iter(result.stdout.splitlines())
    if not any(line.strip() == "List of devices attached" for line in lines):
        raise RuntimeError("ADB did not return its device list.")
    rows = [line.split() for line in lines if line.strip() and not line.lstrip().startswith("*")]
    if any(len(r) >= 2 and r[1] == "unauthorized" for r in rows):
        raise RuntimeError("Unlock your phone and accept its USB debugging prompt, then try again.")
    devices = [r[0] for r in rows if len(r) >= 2 and r[1] == "device"]
    if len(devices) != 1:
        raise RuntimeError("Connect one phone with USB debugging enabled. Disconnect other devices and emulators.")
    stream_command([adb, "-s", devices[0], "install", "-r", apk], os.environ.copy())
    emit("installed", message="Installed on your phone. Open Billy Hatcher, choose the same game image, then tap Play.")


def create(args, root, tools):
    if args.action == "create":
        emit("status", message="Checking your game image...")
        validate_disc(args.disc, tools)
    status = check(root, tools)
    if args.action == "create" and not status["ready"]:
        emit("status", message="Preparing this PC. Missing tools are installed automatically.")
        install(root, tools)
        status = check(root, tools)
    if not status["ready"]:
        raise RuntimeError("Click Install dependencies first. Missing: " + ", ".join(status["missing"]))
    emit("check", **status)
    env = build_environment(root, Path(status["java"]), Path(status["sdk"]))
    work = args.work.resolve() if args.work else managed_work(root, args.disc, tools)
    emit("project", work=str(work))
    emit("status", message="Creating your Android app. This can take several minutes; your game stays on this PC.")
    stream_command([sys.executable, "-X", "utf8", "-u", KIT / "build-apk.py", args.disc.resolve(),
                    "--tools", tools, "--work", work, "--jobs", str(args.jobs), "--resume"], env)
    apk = work / "BillyHatcher-Android.apk"
    if not apk.is_file():
        raise RuntimeError("The app file was not created. Open build details and try again.")
    emit("built", apk=str(apk))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("action", choices=["check", "install", "build", "create", "install-apk"])
    parser.add_argument("--root", type=Path, default=default_root())
    parser.add_argument("--tools", type=Path, default=KIT / "desktop-tools")
    parser.add_argument("--disc", type=Path)
    parser.add_argument("--work", type=Path)
    parser.add_argument("--apk", type=Path)
    parser.add_argument("--jobs", type=int, default=2)
    parser.add_argument("--handshake", action="store_true")
    args = parser.parse_args()
    if args.handshake and sys.stdin.readline().strip() != "start":
        raise RuntimeError("The desktop builder did not start the operation.")
    root, tools = args.root.resolve(), args.tools.resolve()
    if args.action == "check":
        emit("check", **check(root, tools))
    elif args.action == "install":
        install(root, tools)
    elif args.action == "install-apk":
        if not args.apk or not args.apk.is_file():
            raise RuntimeError("Build an APK first.")
        install_apk(root, args.apk.resolve())
    else:
        if not args.disc or not args.disc.is_file() or args.disc.suffix.lower() not in DISC_TYPES:
            raise RuntimeError("Choose your USA game image (.iso, .gcm, .ciso, .gcz, .rvz, .wia or .tgc, also in an archive or in parts) first.")
        with build_script().without_leftovers(tools):  # (from here, as the check may unpack an archive too)
            create(args, root, tools)


if __name__ == "__main__":
    try:
        main()
    except (OSError, ValueError, RuntimeError, subprocess.SubprocessError) as error:
        emit("error", message=str(error))
        sys.exit(1)
