#!/usr/bin/env python3
"""Package the cross-built Android runtime; no game data or generated code."""
import argparse
import hashlib
from pathlib import Path
import shutil
import tempfile
import zipfile


ZIG_ARM64_SHA256 = "e7eef14c4b674845fa65bbd6ad0dbf82037f6cb4364db7973ed23579a5fc26c0"


def package_device_builder(kit, build, compiler, ndk):
    with compiler.open("rb") as source:
        if hashlib.file_digest(source, "sha256").hexdigest() != ZIG_ARM64_SHA256:
            raise ValueError("Use the unmodified Zig 0.17.1 Linux AArch64 executable.")
    if "Pkg.Revision = 29.0.14206865" not in (ndk / "source.properties").read_text():
        raise ValueError("The device builder requires the Android NDK r29 used for the game runtime.")
    prebuilt, = (ndk / "toolchains/llvm/prebuilt").iterdir()
    sysroot = prebuilt / "sysroot"
    clang = prebuilt / "lib/clang/21"
    triple = "aarch64-linux-android"
    lib = sysroot / "usr/lib" / triple
    builder = kit / "device-builder"
    native = builder / "jniLibs/arm64-v8a"
    native.mkdir(parents=True)
    shutil.copy2(compiler, native / "libqilin_clang.so")
    for source, bundled in (("qilin", "lift"), ("qilin-disc", "disc"), ("qilin-dsp", "dsp")):
        shutil.copy2(build / source, native / f"libqilin_{bundled}.so")
    assets = builder / "assets"
    assets.mkdir()
    shutil.copytree(kit / "LICENSES", assets / "licenses")
    shutil.copy2(kit / "LICENSE.txt", assets / "licenses/Project.txt")
    shutil.copy2(compiler.with_name("LICENSE"), assets / "licenses/Zig.txt")
    shutil.copy2(ndk / "NOTICE.toolchain", assets / "licenses/NDK.txt")
    with zipfile.ZipFile(assets / "device-kit.zip", "w", compression=zipfile.ZIP_DEFLATED) as archive:
        for source, prefix in ((kit / "include", "include"),
                               (clang / "include", "clang/include"),
                               (sysroot / "usr/include", "sysroot/usr/include")):
            for path in sorted(source.rglob("*")):
                if path.is_file():
                    archive.write(path, prefix + "/" + path.relative_to(source).as_posix())
        archive.write(kit / "plan.tsv", "plan.tsv")
        archive.write(kit / "lib/libbilly_android_kit.a", "runtime.a")
        archive.write(clang / "lib/linux/libclang_rt.builtins-aarch64-android.a", "builtins.a")
        prefix = f"sysroot/usr/lib/{triple}"
        archive.write(clang / "lib/linux/aarch64/libunwind.a", f"{prefix}/libunwind.a")
        for name in ("libc++_static.a", "libc++abi.a"):
            archive.write(lib / name, f"{prefix}/{name}")
        for name in ("crtbegin_so.o", "crtend_so.o", "libandroid.so", "liblog.so",
                     "libOpenSLES.so", "libdl.so", "libm.so", "libc.so"):
            archive.write(lib / "33" / name, f"{prefix}/33/{name}")


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("build", type=Path)
    p.add_argument("--sdl", type=Path, required=True)
    p.add_argument("--licenses", type=Path, required=True)
    p.add_argument("--output", type=Path, required=True)
    p.add_argument("--device-zig", type=Path, help="stage the on-device builder with this Zig executable")
    p.add_argument("--ndk", type=Path, help="NDK r29 used to build the Android runtime")
    a = p.parse_args()
    if (a.device_zig is None) != (a.ndk is None):
        p.error("--device-zig and --ndk must be supplied together")
    root = Path(__file__).resolve().parents[2]
    import re
    version = re.search(r"project\(BillyHatcherQilinRecomp VERSION ([0-9.]+)", (root / "CMakeLists.txt").read_text())[1]
    with tempfile.TemporaryDirectory() as temporary:
        kit = Path(temporary) / f"BillyHatcher--QilinRecomp-{version}-android-arm64"
        shutil.copytree(root / "tools/player-kit/android", kit, ignore=shutil.ignore_patterns(
            "__pycache__", ".gradle", "build", "generated", "local.properties", "*.apk", "*.aab", "*.keystore", "*.jks"))
        (kit / "lib").mkdir()
        shutil.copy2(a.build / "android-kit/lib/libbilly_android_kit.a", kit / "lib")
        shutil.copytree(root / "runtime/include", kit / "include")
        shutil.copy2(root / "host/src/dsp_core.hpp", kit / "include")
        shutil.copy2(root / "data/GEZE8P/plan.tsv", kit)
        shutil.copytree(a.sdl / "android-project/app/src/main/java/org", kit / "app/src/main/java/org")
        for name in ("gradlew", "gradlew.bat", "gradle"):
            src, dst = a.sdl / "android-project" / name, kit / name
            shutil.copytree(src, dst) if src.is_dir() else shutil.copy2(src, dst)
        properties = kit / "gradle/wrapper/gradle-wrapper.properties"
        properties.write_text("distributionBase=GRADLE_USER_HOME\ndistributionPath=wrapper/dists\n"
                              "distributionUrl=https\\://services.gradle.org/distributions/gradle-8.12-bin.zip\n"
                              "distributionSha256Sum=7a00d51fb93147819aab76024feece20b6b84e420694101f276be952e08bef03\n"
                              "zipStoreBase=GRADLE_USER_HOME\nzipStorePath=wrapper/dists\n")
        shutil.copytree(a.licenses, kit / "LICENSES")
        shutil.copy2(root / "LICENSE", kit / "LICENSE.txt")
        (kit / "VERSION").write_text(version + "\n")
        if a.device_zig:
            package_device_builder(kit, a.build, a.device_zig, a.ndk)
        a.output.parent.mkdir(parents=True, exist_ok=True)
        with tempfile.TemporaryDirectory(prefix=".qilin-package-", dir=a.output.parent) as archive_dir:
            archive = Path(archive_dir) / "package.zip"
            with zipfile.ZipFile(archive, "w", compression=zipfile.ZIP_DEFLATED) as z:
                for path in sorted(kit.rglob("*")):
                    if path.is_file():
                        z.write(path, path.relative_to(kit.parent))
            archive.replace(a.output)
    print(a.output)


if __name__ == "__main__":
    main()
