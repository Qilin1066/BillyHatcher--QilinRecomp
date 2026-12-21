#!/usr/bin/env python3
"""Compile billyhatcher/shaders/ to SPIR-V and write billyhatcher/src/shaders.inc;
likewise host/shaders/ (the window's picture) to host/src/shaders.inc and
host/shaders/post/ (SMAA and FSR 1, before the picture is shown) to
host/src/post_shaders.inc.

The generated files are committed, so building the game needs no shader
compiler; run this after changing a shader. It needs glslang
(glslangValidator): one on the PATH, the one named by --compiler or by
GLSLANG_VALIDATOR in the environment, or the one CMake builds with
-DQILIN_SHADER_COMPILER=ON (target qilin_shader_compiler), which is found in the
build folder.

Each header records a SHA-256 of every source in its folder. `--check` (CI)
fails if that hash doesn't match the sources, meaning someone changed a
shader without regenerating. It needs no compiler, because SPIR-V bytes
differ between glslang versions. If one is found, it also compiles each
shader, so a broken one fails too.

The post-processing shaders include their authors' own sources, which are
not in the repository: host/shaders/post/third_party.txt pins each by URL and
SHA-256. They are taken from a build folder that has fetched them (CMake does,
when it configures) or fetched here.
"""
import pathlib
import sys

from shader_build_common import main

ROOT = pathlib.Path(__file__).resolve().parent.parent
# (source, name in the generated file, extra glslang arguments)
SHADERS = [
    ("gx.vert", "kGxVert", []),
    ("gx.frag", "kGxFrag", []),
    # The same TEV, writing depth: for Z textures with the Z test after texturing.
    # A shader that writes depth turns off the GPU's early depth test, so only
    # the draws that need it use this one.
    ("gx.frag", "kGxFragDepth", ["-DZTEX_DEPTH"]),
    # The alpha test made for each sample (multisampling: renderer.cpp's
    # cover modules), for draws whose test can fail: the ubershader's, and
    # specialised to the stage counts such draws have (Billy Hatcher's: 1-3).
    ("gx.frag", "kGxFragCoverage", ["-DCOVERAGE"]),
    ("gx.frag", "kGxFragCoverStages1", ["-DSTAGES=1", "-DCOVERAGE"]),
    ("gx.frag", "kGxFragCoverStages2", ["-DSTAGES=2", "-DCOVERAGE"]),
    ("gx.frag", "kGxFragCoverStages3", ["-DSTAGES=3", "-DCOVERAGE"]),
    ("gx.frag", "kGxFragCoverStages4", ["-DSTAGES=4", "-DCOVERAGE"]),
    # Specialised to a draw's shape (renderer.cpp), one per TEV stage count, so
    # a driver compiles only the stages the draw has.
    ("gx.frag", "kGxFragStages1", ["-DSTAGES=1"]),
    ("gx.frag", "kGxFragStages2", ["-DSTAGES=2"]),
    ("gx.frag", "kGxFragStages3", ["-DSTAGES=3"]),
    ("gx.frag", "kGxFragStages4", ["-DSTAGES=4"]),
    ("gx.frag", "kGxFragStages5", ["-DSTAGES=5"]),
    ("gx.frag", "kGxFragStages6", ["-DSTAGES=6"]),
    ("gx.frag", "kGxFragStages7", ["-DSTAGES=7"]),
    ("gx.frag", "kGxFragStages8", ["-DSTAGES=8"]),
    ("gx.frag", "kGxFragStages9", ["-DSTAGES=9"]),
    ("gx.frag", "kGxFragStages10", ["-DSTAGES=10"]),
    ("gx.frag", "kGxFragStages11", ["-DSTAGES=11"]),
    ("gx.frag", "kGxFragStages12", ["-DSTAGES=12"]),
    ("gx.frag", "kGxFragStages13", ["-DSTAGES=13"]),
    ("gx.frag", "kGxFragStages14", ["-DSTAGES=14"]),
    ("gx.frag", "kGxFragStages15", ["-DSTAGES=15"]),
    ("gx.frag", "kGxFragStages16", ["-DSTAGES=16"]),
    ("fullscreen.vert", "kFullscreenVert", []),
    ("clear.frag", "kClearFrag", []),
    ("copy.frag", "kCopyFrag", []),
]
HOST_SHADERS = [
    ("present.vert", "kPresentVert", []),
    ("plain.frag", "kPlainFrag", []),
    ("crt.frag", "kCrtFrag", []),
]
# SMAA's three passes, each a vertex and a fragment shader from the one source; FSR's two.
POST_SHADERS = [
    ("smaa.glsl", f"kSmaa{p}{stage.capitalize()}", [f"-DPASS={p}", "-DVERTEX" if stage == "vert" else "-DFRAGMENT", "-S", stage])
    for p in (1, 2, 3) for stage in ("vert", "frag")
] + [
    ("fsr.comp", "kFsrEasu", ["-DEASU"]),
    ("fsr.comp", "kFsrRcas", ["-DRCAS"]),
]
# (sources, generated file, shaders)
GROUPS = [
    (ROOT / "billyhatcher/shaders", ROOT / "billyhatcher/src/shaders.inc", SHADERS),
    (ROOT / "host/shaders", ROOT / "host/src/shaders.inc", HOST_SHADERS),
    (ROOT / "host/shaders/post", ROOT / "host/src/post_shaders.inc", POST_SHADERS),
]

if __name__ == "__main__":
    sys.exit(main(ROOT, GROUPS))
