#!/usr/bin/env python3
"""Run the actual Android overlay's pointer model on a desktop JVM."""
import argparse
from pathlib import Path
import subprocess
import tempfile

p = argparse.ArgumentParser(description=__doc__)
p.add_argument('--javac', default='javac')
p.add_argument('--java', default='java')
a=p.parse_args()
root=Path(__file__).resolve().parents[2]
with tempfile.TemporaryDirectory() as tmp:
    subprocess.run([a.javac,'-encoding','UTF-8','-d',tmp,
                    str(root/'tools/player-kit/android/app/src/main/java/io/github/qilin1066/billy/TouchLayout.java'),
                    str(root/'tools/player-kit/android/app/src/main/java/io/github/qilin1066/billy/DiscCheck.java'),
                    str(root/'tools/player-kit/android/app/src/main/java/io/github/qilin1066/billy/Focus.java'),
                    str(root/'tools/tests/android/FocusTest.java'),
                    str(root/'tools/player-kit/android/app/src/main/java/io/github/qilin1066/billy/ImportCopy.java'),
                    str(root/'tools/player-kit/android/app/src/main/java/io/github/qilin1066/billy/LostSource.java'),
                    str(root/'tools/player-kit/android/app/src/main/java/io/github/qilin1066/billy/SaveArchive.java'),
                    str(root/'tools/player-kit/android/app/src/main/java/io/github/qilin1066/billy/WholeZip.java'),
                    str(root/'tools/player-kit/android/app/src/main/java/io/github/qilin1066/billy/ObjectCache.java'),
                    str(root/'tools/player-kit/android/app/src/main/java/io/github/qilin1066/billy/VulkanSupport.java'),
                    str(root/'tools/tests/android/TouchLayoutTest.java'),
                    str(root/'tools/tests/android/ObjectCacheTest.java'),
                    str(root/'tools/tests/android/VulkanSupportTest.java'),
                    str(root/'tools/tests/android/SaveArchiveTest.java'),
                    str(root/'tools/tests/android/DiscCheckTest.java'),
                    str(root/'tools/tests/android/ImportCopyTest.java')],check=True)
    subprocess.run([a.java,'-cp',tmp,'io.github.qilin1066.billy.TouchLayoutTest'],check=True)
    # (The game in front again at a touch, while another window keeps the focus.)
    subprocess.run([a.java,'-cp',tmp,'io.github.qilin1066.billy.FocusTest'],check=True)
    # (And the other launcher logic with no Android classes: the disc check's message.)
    subprocess.run([a.java,'-cp',tmp,'io.github.qilin1066.billy.DiscCheckTest'],check=True)
    # (The disc image's copy into the app: Cancel, short streams, a full storage.)
    subprocess.run([a.java,'-cp',tmp,'io.github.qilin1066.billy.ImportCopyTest'],check=True)
    # (The compiled files a stopped build goes on from, and the phone's Vulkan version in words.)
    subprocess.run([a.java,'-cp',tmp,'io.github.qilin1066.billy.ObjectCacheTest'],check=True)
    # What a kept file is known by: never taken for other flags, another compiler, header or source (ObjectKeys).
    subprocess.run([a.javac,'-encoding','UTF-8','-cp',tmp,'-d',tmp,
                    str(root/'tools/player-kit/android/app/src/main/java/io/github/qilin1066/billy/ObjectKeys.java'),
                    str(root/'tools/tests/android/ObjectKeysTest.java')],check=True)
    subprocess.run([a.java,'-cp',tmp,'io.github.qilin1066.billy.ObjectKeysTest'],check=True)
    subprocess.run([a.java,'-cp',tmp,'io.github.qilin1066.billy.VulkanSupportTest'],check=True)
    # (The saves zip: written, read back, and what it refuses.)
    subprocess.run([a.java,'-cp',tmp,'io.github.qilin1066.billy.SaveArchiveTest'],check=True)
    # A card or drive taken out, told as that (LostSource).
    subprocess.run([a.javac,'-encoding','UTF-8','-d',tmp,
                    str(root/'tools/player-kit/android/app/src/main/java/io/github/qilin1066/billy/LostSource.java'),
                    str(root/'tools/tests/android/LostSourceTest.java')],check=True)
    subprocess.run([a.java,'-cp',tmp,'io.github.qilin1066.billy.LostSourceTest'],check=True)
    # What a power cut or a program Android ends would spoil (Durable, WorkNote).
    subprocess.run([a.javac,'-encoding','UTF-8','-d',tmp,
                    str(root/'tools/player-kit/android/app/src/main/java/io/github/qilin1066/billy/Durable.java'),
                    str(root/'tools/player-kit/android/app/src/main/java/io/github/qilin1066/billy/WorkNote.java'),
                    str(root/'tools/tests/android/DurableTest.java')],check=True)
    subprocess.run([a.java,'-Dqilin.pause=1','-cp',tmp,'io.github.qilin1066.billy.DurableTest'],check=True)
    # How many files are compiled at once (CompileRoom).
    subprocess.run([a.javac,'-encoding','UTF-8','-d',tmp,
                    str(root/'tools/player-kit/android/app/src/main/java/io/github/qilin1066/billy/CompileRoom.java'),
                    str(root/'tools/tests/android/CompileRoomTest.java')],check=True)
    subprocess.run([a.java,'-cp',tmp,'io.github.qilin1066.billy.CompileRoomTest'],check=True)
