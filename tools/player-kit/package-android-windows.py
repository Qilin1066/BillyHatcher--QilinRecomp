#!/usr/bin/env python3
"""One Windows download: Android runtime, native desktop tools and build UI."""
import argparse
from pathlib import Path
import shutil
import sys
import tempfile
import zipfile

sys.path.insert(0, str(Path(__file__).resolve().parent / "android"))
from android_setup import extract_zip


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("kit", type=Path)
    parser.add_argument("--tools", type=Path, required=True)
    parser.add_argument("--builder", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory() as temporary:
        root = Path(temporary)
        extract_zip(args.kit, root)
        folders = list(root.iterdir())
        if len(folders) != 1 or not folders[0].is_dir():
            raise RuntimeError("Expected one Android kit folder.")
        kit = folders[0]
        version = (kit / "VERSION").read_text().strip()
        desktop = kit / "desktop-tools"
        desktop.mkdir()
        for name in ("qilin.exe", "qilin-disc.exe", "qilin-dsp.exe"):
            shutil.copy2(args.tools / name, desktop / name)
        (desktop / "VERSION").write_text(version + "\n")
        shutil.copy2(args.builder, kit / "Set up Billy Hatcher for Android.exe")
        source = Path(__file__).resolve().parent / "android-builder"
        shutil.copytree(source, kit / "builder-source")
        name = "Billy Hatcher Android setup"
        args.output.parent.mkdir(parents=True, exist_ok=True)
        with tempfile.TemporaryDirectory(prefix=".qilin-package-", dir=args.output.parent) as archive_dir:
            archive = Path(archive_dir) / "package.zip"
            with zipfile.ZipFile(archive, "w", zipfile.ZIP_DEFLATED) as output:
                for path in sorted(kit.rglob("*")):
                    if path.is_file():
                        output.write(path, Path(name) / path.relative_to(kit))
            archive.replace(args.output)


if __name__ == "__main__":
    main()
