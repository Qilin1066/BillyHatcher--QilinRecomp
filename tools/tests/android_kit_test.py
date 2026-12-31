#!/usr/bin/env python3
"""Audit the downloadable kit and cross-linked Android library."""
import argparse
from pathlib import Path, PurePosixPath
import re
import subprocess
import xml.etree.ElementTree as ET
import zipfile

p = argparse.ArgumentParser(description=__doc__)
p.add_argument('kit', type=Path)
p.add_argument('--library', type=Path, required=True)
p.add_argument('--readelf', type=Path, required=True)
a = p.parse_args()
with zipfile.ZipFile(a.kit) as z:
    names = z.namelist()
    tops = {PurePosixPath(n).parts[0] for n in names}
    assert len(tops) == 1, tops
    top = tops.pop() + '/'
    required = ['lib/libbilly_android_kit.a', 'include/qilin/rt/system.hpp', 'include/dsp_core.hpp',
                'app/src/main/java/org/libsdl/app/SDLActivity.java', 'app/src/main/java/io/github/qilin1066/billy/GameActivity.java',
                'gradlew', 'gradlew.bat', 'gradle/wrapper/gradle-wrapper.jar', 'build-apk.py', 'plan.tsv', 'plans/GEZE8P/plan.tsv', 'VERSION',
                'README.txt', 'android_setup.py', 'dependencies.json', 'LICENSE.txt', 'LICENSES/Gradle-LICENSE.txt']
    for n in required:
        assert len(z.read(top + n)) > 0, n
    for n in names:
        path = PurePosixPath(n)
        assert '..' not in path.parts and not path.is_absolute(), n
        # (Every disc image type the builders take: a compressed image is game data as much as an ISO.)
        assert path.suffix.lower() not in ('.dol', '.iso', '.gcm', '.ciso', '.gcz', '.rvz', '.wia', '.rel', '.apk'), n
        assert 'generated' not in path.parts and not path.name.startswith('lifted_'), n
    ns = '{http://schemas.android.com/apk/res/android}'
    manifest = ET.fromstring(z.read(top + 'app/src/main/AndroidManifest.xml'))
    vulkan = next(x for x in manifest.findall('uses-feature') if x.get(ns+'name') == 'android.hardware.vulkan.version')
    assert int(vulkan.get(ns+'version'), 0) == (1 << 22) | (3 << 12)
    assert vulkan.get(ns+'required') == 'true'
    gradle = z.read(top + 'app/build.gradle').decode()
    assert "getOrElse('arm64-v8a')" in gradle and 'minSdk 33' in gradle
symbols = subprocess.check_output([a.readelf, '--dyn-syms', '--wide', a.library], text=True)
for name in ('JNI_OnLoad', 'SDL_main', 'Java_io_github_qilin1066_billy_GameActivity_nativeTouch',
             'Java_io_github_qilin1066_billy_GameActivity_nativeConfigure', 'Java_io_github_qilin1066_billy_GameActivity_nativeResumed',
             'Java_io_github_qilin1066_billy_GameActivity_nativeUiState', 'Java_io_github_qilin1066_billy_GameActivity_nativeSettings',
             'Java_io_github_qilin1066_billy_GameActivity_nativeSurface'):
    assert re.search(r'\bGLOBAL\s+DEFAULT\s+(?!UND)\S+\s+' + name + r'\b', symbols), name
headers = subprocess.check_output([a.readelf, '--program-headers', '--wide', a.library], text=True)
for line in headers.splitlines():
    if line.lstrip().startswith('LOAD '):
        assert int(line.split()[-1], 16) >= 16384, line
print('Android kit: manifest, ARM64/API floor, JNI exports, 16 KB ELF alignment and no game payload: passed')
